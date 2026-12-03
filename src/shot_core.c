/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * shot_core.c - 原生 Wayland wlr-screencopy 零外部工具截屏与像素管线
 *
 * 核心能力：
 *   1. 直连 Wayland 合成器绑定 zwlr_screencopy_manager_v1，通过 memfd 共享内存
 *      完成静默帧抓取（不弹窗、不抢焦点、不打断悬停浮层）。
 *   2. 统一将合成器可能返回的 8 种 32-bit wl_shm 像素布局与 Y_INVERT 倒置行序
 *      归一化为非透明 ARGB32 (0xFFRRGGBB)，支持拖拽映射、裁剪与 PNG 落盘。
 */
#define _GNU_SOURCE
#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "shot_core.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

/* Wayland 输出节点元数据：用于在多屏环境下按连接器名精准定位目标屏 */
struct wl_out_item {
	struct wl_output	*output;
	uint32_t		global_name;
	int			scale;
	char			name[64];
};

/* 单次 Wayland screencopy 协议往返上下文（栈上创建、抓取结束后立即销毁） */
struct shot_wl_ctx {
	struct wl_display			*display;
	struct wl_registry			*registry;
	struct wl_shm				*shm;
	struct zwlr_screencopy_manager_v1	*mgr;
	uint32_t				mgr_ver;
	struct wl_out_item			outs[MS_SHOT_MAX_OUTPUTS];
	int					out_count;
	struct zwlr_screencopy_frame_v1		*frame;
	struct wl_shm_pool			*pool;
	struct wl_buffer			*buffer;
	int					shm_fd;
	void					*shm_data;
	size_t					shm_size;
	uint32_t				fmt;
	uint32_t				w;
	uint32_t				h;
	uint32_t				stride;
	uint32_t				flags;
	bool					has_shm;
	bool					copy_sent;
	bool					done;
	bool					ok;
};

void ms_shot_image_free(struct ms_shot_image *img)
{
	if (!img)
		return;
	free(img->pixels);
	memset(img, 0, sizeof(*img));
}

static bool shm_format_supported(uint32_t fmt)
{
	switch (fmt) {
	case WL_SHM_FORMAT_ARGB8888:
	case WL_SHM_FORMAT_XRGB8888:
	case WL_SHM_FORMAT_ABGR8888:
	case WL_SHM_FORMAT_XBGR8888:
	case WL_SHM_FORMAT_RGBA8888:
	case WL_SHM_FORMAT_RGBX8888:
	case WL_SHM_FORMAT_BGRA8888:
	case WL_SHM_FORMAT_BGRX8888:
		return true;
	default:
		return false;
	}
}

/*
 * pixel_to_argb32 - 将小端主存中的 32 位 wl_shm 像素转换为 0xFFRRGGBB
 *
 * 强制置 Alpha 为 0xFF：部分合成器 XRGB/XBGR 缓冲的未使用高位字节含随机脏值，
 * 若直接写入 Cairo/PNG 会出现局部半透明或全黑伪影。
 */
static uint32_t pixel_to_argb32(uint32_t px, uint32_t fmt)
{
	uint32_t r;
	uint32_t g;
	uint32_t b;

	switch (fmt) {
	case WL_SHM_FORMAT_ARGB8888:
	case WL_SHM_FORMAT_XRGB8888:
		return px | 0xFF000000u;
	case WL_SHM_FORMAT_ABGR8888:
	case WL_SHM_FORMAT_XBGR8888:
		r = px & 0xFFu;
		g = (px >> 8) & 0xFFu;
		b = (px >> 16) & 0xFFu;
		return 0xFF000000u | (r << 16) | (g << 8) | b;
	case WL_SHM_FORMAT_RGBA8888:
	case WL_SHM_FORMAT_RGBX8888:
		r = (px >> 24) & 0xFFu;
		g = (px >> 16) & 0xFFu;
		b = (px >> 8) & 0xFFu;
		return 0xFF000000u | (r << 16) | (g << 8) | b;
	case WL_SHM_FORMAT_BGRA8888:
	case WL_SHM_FORMAT_BGRX8888:
		b = (px >> 24) & 0xFFu;
		g = (px >> 16) & 0xFFu;
		r = (px >> 8) & 0xFFu;
		return 0xFF000000u | (r << 16) | (g << 8) | b;
	default:
		return 0xFF000000u;
	}
}

int ms_shot_convert_shm_to_argb32(const struct ms_shot_shm_desc *desc,
				  struct ms_shot_image *out)
{
	uint64_t total;
	uint32_t *dst;
	int y;

	if (!desc || !out || !desc->src)
		return -EINVAL;
	if (desc->width <= 0 || desc->height <= 0)
		return -EINVAL;
	if (desc->stride < desc->width * 4)
		return -EINVAL;
	if (!shm_format_supported(desc->format))
		return -EINVAL;

	total = (uint64_t)desc->width * (uint64_t)desc->height;
	if (total > (uint64_t)(SIZE_MAX / sizeof(uint32_t)))
		return -ENOMEM;

	dst = calloc((size_t)total, sizeof(uint32_t));
	if (!dst)
		return -ENOMEM;

	for (y = 0; y < desc->height; ++y) {
		int sy = desc->y_invert ? (desc->height - 1 - y) : y;
		const uint8_t *row = desc->src + (size_t)sy *
				     (size_t)desc->stride;
		uint32_t *drow = dst + (size_t)y * (size_t)desc->width;
		int x;

		for (x = 0; x < desc->width; ++x) {
			uint32_t px = 0;

			memcpy(&px, row + (size_t)x * 4, sizeof(px));
			drow[x] = pixel_to_argb32(px, desc->format);
		}
	}

	memset(out, 0, sizeof(*out));
	out->pixels = dst;
	out->width = desc->width;
	out->height = desc->height;
	out->scale = 1;
	return 0;
}

static void on_out_geometry(void *data, struct wl_output *o,
			    int32_t x, int32_t y, int32_t pw, int32_t ph,
			    int32_t sub, const char *make,
			    const char *model, int32_t transform)
{
	(void)data;
	(void)o;
	(void)x;
	(void)y;
	(void)pw;
	(void)ph;
	(void)sub;
	(void)make;
	(void)model;
	(void)transform;
}

static void on_out_mode(void *data, struct wl_output *o, uint32_t flags,
			int32_t w, int32_t h, int32_t refresh)
{
	(void)data;
	(void)o;
	(void)flags;
	(void)w;
	(void)h;
	(void)refresh;
}

static void on_out_done(void *data, struct wl_output *o)
{
	(void)data;
	(void)o;
}

static void on_out_scale(void *data, struct wl_output *o, int32_t factor)
{
	struct wl_out_item *item = data;

	(void)o;
	item->scale = factor > 0 ? (int)factor : 1;
}

static void on_out_name(void *data, struct wl_output *o, const char *name)
{
	struct wl_out_item *item = data;

	(void)o;
	if (name)
		snprintf(item->name, sizeof(item->name), "%s", name);
}

static void on_out_desc(void *data, struct wl_output *o, const char *desc)
{
	(void)data;
	(void)o;
	(void)desc;
}

static const struct wl_output_listener g_out_listener = {
	.geometry = on_out_geometry,
	.mode = on_out_mode,
	.done = on_out_done,
	.scale = on_out_scale,
	.name = on_out_name,
	.description = on_out_desc,
};

static void on_reg_global(void *data, struct wl_registry *reg, uint32_t name,
			  const char *iface, uint32_t ver)
{
	struct shot_wl_ctx *ctx = data;

	if (strcmp(iface, wl_shm_interface.name) == 0) {
		ctx->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) ==
		   0) {
		uint32_t v = ver < 3 ? ver : 3;

		ctx->mgr = wl_registry_bind(
			reg, name, &zwlr_screencopy_manager_v1_interface, v);
		ctx->mgr_ver = v;
	} else if (strcmp(iface, wl_output_interface.name) == 0 &&
		   ctx->out_count < MS_SHOT_MAX_OUTPUTS) {
		uint32_t v = ver < 4 ? ver : 4;
		struct wl_out_item *it = &ctx->outs[ctx->out_count++];

		memset(it, 0, sizeof(*it));
		it->global_name = name;
		it->scale = 1;
		it->output = wl_registry_bind(reg, name,
					      &wl_output_interface, v);
		if (it->output)
			wl_output_add_listener(it->output, &g_out_listener, it);
	}
}

static void on_reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data;
	(void)reg;
	(void)name;
}

static const struct wl_registry_listener g_reg_listener = {
	.global = on_reg_global,
	.global_remove = on_reg_remove,
};

static void start_shm_copy(struct shot_wl_ctx *ctx)
{
	uint64_t sz;
	int fd;
	void *map;

	if (ctx->copy_sent || !ctx->has_shm || !ctx->shm || !ctx->frame)
		return;
	ctx->copy_sent = true;

	sz = (uint64_t)ctx->stride * (uint64_t)ctx->h;
	if (sz == 0 || sz > (uint64_t)INT32_MAX) {
		ctx->done = true;
		return;
	}

	fd = memfd_create("material-shell-shot", MFD_CLOEXEC);
	if (fd < 0) {
		ctx->done = true;
		return;
	}
	if (ftruncate(fd, (off_t)sz) != 0) {
		close(fd);
		ctx->done = true;
		return;
	}
	map = mmap(NULL, (size_t)sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		ctx->done = true;
		return;
	}

	ctx->shm_fd = fd;
	ctx->shm_data = map;
	ctx->shm_size = (size_t)sz;
	ctx->pool = wl_shm_create_pool(ctx->shm, fd, (int32_t)sz);
	if (!ctx->pool) {
		ctx->done = true;
		return;
	}
	ctx->buffer = wl_shm_pool_create_buffer(
		ctx->pool, 0, (int32_t)ctx->w, (int32_t)ctx->h,
		(int32_t)ctx->stride, ctx->fmt);
	if (!ctx->buffer) {
		ctx->done = true;
		return;
	}
	zwlr_screencopy_frame_v1_copy(ctx->frame, ctx->buffer);
}

static void on_frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *f,
			    uint32_t fmt, uint32_t w, uint32_t h,
			    uint32_t stride)
{
	struct shot_wl_ctx *ctx = data;

	(void)f;
	if (!ctx->has_shm && shm_format_supported(fmt)) {
		ctx->fmt = fmt;
		ctx->w = w;
		ctx->h = h;
		ctx->stride = stride;
		ctx->has_shm = true;
	}
	if (ctx->mgr_ver < 3)
		start_shm_copy(ctx);
}

static void on_frame_flags(void *data, struct zwlr_screencopy_frame_v1 *f,
			   uint32_t flags)
{
	struct shot_wl_ctx *ctx = data;

	(void)f;
	ctx->flags = flags;
}

static void on_frame_ready(void *data, struct zwlr_screencopy_frame_v1 *f,
			   uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec)
{
	struct shot_wl_ctx *ctx = data;

	(void)f;
	(void)sec_hi;
	(void)sec_lo;
	(void)nsec;
	ctx->ok = true;
	ctx->done = true;
}

static void on_frame_failed(void *data, struct zwlr_screencopy_frame_v1 *f)
{
	struct shot_wl_ctx *ctx = data;

	(void)f;
	ctx->ok = false;
	ctx->done = true;
}

static void on_frame_damage(void *data, struct zwlr_screencopy_frame_v1 *f,
			    uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	(void)data;
	(void)f;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
}

static void on_frame_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *f,
			    uint32_t fmt, uint32_t w, uint32_t h)
{
	(void)data;
	(void)f;
	(void)fmt;
	(void)w;
	(void)h;
}

static void on_frame_buffer_done(void *data,
				 struct zwlr_screencopy_frame_v1 *f)
{
	struct shot_wl_ctx *ctx = data;

	(void)f;
	if (!ctx->has_shm) {
		ctx->ok = false;
		ctx->done = true;
		return;
	}
	start_shm_copy(ctx);
}

static const struct zwlr_screencopy_frame_v1_listener g_frame_listener = {
	.buffer = on_frame_buffer,
	.flags = on_frame_flags,
	.ready = on_frame_ready,
	.failed = on_frame_failed,
	.damage = on_frame_damage,
	.linux_dmabuf = on_frame_dmabuf,
	.buffer_done = on_frame_buffer_done,
};

/* 多显示器场景下通过 niri IPC 获取当前聚焦输出名，单屏直接跳过零开销 */
static void detect_focused_output_name(char *buf, size_t cap)
{
	char *out = NULL;
	char *p;
	size_t i = 0;
	static char arg0[] = "niri";
	static char arg1[] = "msg";
	static char arg2[] = "-j";
	static char arg3[] = "focused-output";
	char *argv[] = { arg0, arg1, arg2, arg3, NULL };

	buf[0] = '\0';
	if (!g_spawn_sync(NULL, argv, NULL,
			  G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, &out, NULL, NULL, NULL) || !out)
		return;
	p = strstr(out, "\"name\"");
	if (p)
		p = strchr(p + 6, '"');
	if (p) {
		++p;
		while (*p && *p != '"' && i + 1 < cap)
			buf[i++] = *p++;
		buf[i] = '\0';
	}
	g_free(out);
}

static int pick_target_output(const struct shot_wl_ctx *ctx)
{
	char focused[64];
	int i;

	if (ctx->out_count <= 1)
		return 0;
	detect_focused_output_name(focused, sizeof(focused));
	if (focused[0] == '\0')
		return 0;
	for (i = 0; i < ctx->out_count; ++i) {
		if (strcmp(ctx->outs[i].name, focused) == 0)
			return i;
	}
	return 0;
}

static void cleanup_wl_ctx(struct shot_wl_ctx *ctx)
{
	int i;

	if (ctx->frame)
		zwlr_screencopy_frame_v1_destroy(ctx->frame);
	if (ctx->buffer)
		wl_buffer_destroy(ctx->buffer);
	if (ctx->pool)
		wl_shm_pool_destroy(ctx->pool);
	if (ctx->shm_data && ctx->shm_data != MAP_FAILED)
		munmap(ctx->shm_data, ctx->shm_size);
	if (ctx->shm_fd >= 0)
		close(ctx->shm_fd);
	for (i = 0; i < ctx->out_count; ++i) {
		if (ctx->outs[i].output)
			wl_output_destroy(ctx->outs[i].output);
	}
	if (ctx->mgr)
		zwlr_screencopy_manager_v1_destroy(ctx->mgr);
	if (ctx->shm)
		wl_shm_destroy(ctx->shm);
	if (ctx->registry)
		wl_registry_destroy(ctx->registry);
	if (ctx->display)
		wl_display_disconnect(ctx->display);
}

/*
 * ms_shot_capture_output - 经 wlr-screencopy 协议同步抓取当前聚焦显示器原始帧
 *
 * 建立独立的轻量 wl_display 连接（零 GTK 依赖，毫秒级完成）：通过两次
 * roundtrip 收集全部 wl_output 名称与缩放比，锁定 Niri 当前聚焦显示器发起
 * SHM 截帧，随后根据 y_invert 标志与像素格式统一转换为 Cairo 兼容 ARGB32。
 */
int ms_shot_capture_output(bool overlay_cursor, struct ms_shot_image *out)
{
	struct shot_wl_ctx ctx;
	struct ms_shot_shm_desc desc;
	int idx;
	int ret = -EIO;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	memset(&ctx, 0, sizeof(ctx));
	ctx.shm_fd = -1;

	ctx.display = wl_display_connect(NULL);
	if (!ctx.display)
		return -ENOTCONN;
	ctx.registry = wl_display_get_registry(ctx.display);
	if (!ctx.registry)
		goto out_clean; /* 统一释放 Wayland 连接 */

	wl_registry_add_listener(ctx.registry, &g_reg_listener, &ctx);
	wl_display_roundtrip(ctx.display);
	wl_display_roundtrip(ctx.display);

	if (!ctx.shm || !ctx.mgr || ctx.out_count <= 0) {
		ret = -ENOTSUP;
		goto out_clean; /* 合成器缺少必需协议或输出 */
	}

	idx = pick_target_output(&ctx);
	ctx.frame = zwlr_screencopy_manager_v1_capture_output(
		ctx.mgr, overlay_cursor ? 1 : 0, ctx.outs[idx].output);
	if (!ctx.frame)
		goto out_clean; /* 创建帧句柄失败 */

	zwlr_screencopy_frame_v1_add_listener(ctx.frame, &g_frame_listener,
					      &ctx);
	while (!ctx.done) {
		if (wl_display_dispatch(ctx.display) < 0)
			break;
	}
	if (!ctx.ok || !ctx.shm_data)
		goto out_clean; /* 捕获失败或未返回 SHM 像素 */

	desc.src = (const uint8_t *)ctx.shm_data;
	desc.format = ctx.fmt;
	desc.width = (int)ctx.w;
	desc.height = (int)ctx.h;
	desc.stride = (int)ctx.stride;
	desc.y_invert = (ctx.flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) !=
			0;
	ret = ms_shot_convert_shm_to_argb32(&desc, out);
	if (ret == 0) {
		out->scale = ctx.outs[idx].scale;
		snprintf(out->output_name, sizeof(out->output_name), "%s",
			 ctx.outs[idx].name);
	}

out_clean: /* 清理 SHM 映射与全部 Wayland 代理对象 */
	cleanup_wl_ctx(&ctx);
	return ret;
}

static int clamp_i(long v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return (int)v;
}

/*
 * ms_shot_calc_crop - 将逻辑画布拖拽框按比例映射并钳制到物理像素矩形
 *
 * 允许任意方向拖拽（从右下往左上亦可），过滤小于 MS_SHOT_MIN_DRAG_PX 的误触；
 * 使用 buf_w/area_w 直接换算而非整型 scale 乘法，兼容小数倍（如 1.25x/1.5x）
 * HiDPI 缩放而不产生边缘越界。
 */
bool ms_shot_calc_crop(const struct ms_shot_drag *drag, int buf_w, int buf_h,
		       struct ms_shot_rect *out)
{
	double lx;
	double ly;
	double lw;
	double lh;
	int px0;
	int py0;
	int px1;
	int py1;

	if (!drag || !out || buf_w <= 0 || buf_h <= 0)
		return false;
	if (drag->area_w <= 0.0 || drag->area_h <= 0.0)
		return false;

	lx = drag->x0 < drag->x1 ? drag->x0 : drag->x1;
	ly = drag->y0 < drag->y1 ? drag->y0 : drag->y1;
	lw = fabs(drag->x1 - drag->x0);
	lh = fabs(drag->y1 - drag->y0);
	if (lw < MS_SHOT_MIN_DRAG_PX || lh < MS_SHOT_MIN_DRAG_PX)
		return false;

	px0 = clamp_i(lround(lx * (double)buf_w / drag->area_w), 0, buf_w);
	py0 = clamp_i(lround(ly * (double)buf_h / drag->area_h), 0, buf_h);
	px1 = clamp_i(lround((lx + lw) * (double)buf_w / drag->area_w),
		      0, buf_w);
	py1 = clamp_i(lround((ly + lh) * (double)buf_h / drag->area_h),
		      0, buf_h);
	if (px1 - px0 < 2 || py1 - py0 < 2)
		return false;

	out->x = px0;
	out->y = py0;
	out->w = px1 - px0;
	out->h = py1 - py0;
	return true;
}

int ms_shot_crop_image(const struct ms_shot_image *src,
		       const struct ms_shot_rect *rect,
		       struct ms_shot_image *dst)
{
	uint64_t total;
	uint32_t *buf;
	int y;

	if (!src || !src->pixels || !rect || !dst)
		return -EINVAL;
	if (rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0)
		return -EINVAL;
	if (rect->x + rect->w > src->width || rect->y + rect->h > src->height)
		return -EINVAL;

	total = (uint64_t)rect->w * (uint64_t)rect->h;
	if (total > (uint64_t)(SIZE_MAX / sizeof(uint32_t)))
		return -ENOMEM;

	buf = calloc((size_t)total, sizeof(uint32_t));
	if (!buf)
		return -ENOMEM;

	for (y = 0; y < rect->h; ++y) {
		const uint32_t *srow = src->pixels +
			(size_t)(rect->y + y) * (size_t)src->width +
			(size_t)rect->x;
		uint32_t *drow = buf + (size_t)y * (size_t)rect->w;

		memcpy(drow, srow, (size_t)rect->w * sizeof(uint32_t));
	}

	memset(dst, 0, sizeof(*dst));
	dst->pixels = buf;
	dst->width = rect->w;
	dst->height = rect->h;
	dst->scale = src->scale;
	snprintf(dst->output_name, sizeof(dst->output_name), "%s",
		 src->output_name);
	return 0;
}

int ms_shot_make_path(const char *dir, char *out, size_t cap)
{
	char def_dir[PATH_MAX];
	const char *base_dir = dir;
	time_t now;
	struct tm tm_now;
	char stamp[32];
	int seq;

	if (!out || cap < 32)
		return -EINVAL;
	if (!base_dir || base_dir[0] == '\0') {
		const char *pics = g_get_user_special_dir(
			G_USER_DIRECTORY_PICTURES);
		int n;

		if (pics && pics[0] != '\0')
			n = snprintf(def_dir, sizeof(def_dir), "%s/%s",
				     pics, MS_SHOT_SUBDIR);
		else
			n = snprintf(def_dir, sizeof(def_dir),
				     "%s/Pictures/%s",
				     g_get_home_dir(), MS_SHOT_SUBDIR);
		if (n < 0 || (size_t)n >= sizeof(def_dir))
			return -ENOSPC;
		base_dir = def_dir;
	}
	if (g_mkdir_with_parents(base_dir, 0755) != 0)
		return -EIO;

	now = time(NULL);
	if (!localtime_r(&now, &tm_now))
		return -EIO;
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_now);

	for (seq = 0; seq < 100; ++seq) {
		int n;

		if (seq == 0)
			n = snprintf(out, cap, "%s/shot-%s.png",
				     base_dir, stamp);
		else
			n = snprintf(out, cap, "%s/shot-%s-%d.png",
				     base_dir, stamp, seq + 1);
		if (n < 0 || (size_t)n >= cap)
			return -ENOSPC;
		if (access(out, F_OK) != 0)
			return 0;
	}
	return -EEXIST;
}

/*
 * ms_shot_save_png - 通过同目录临时文件 + rename() 原子写出截屏 PNG
 *
 * 避免剪贴板读取进程或文件管理器在写入半途中读到截断的损坏 PNG。
 */
int ms_shot_save_png(const struct ms_shot_image *img, const char *path)
{
	cairo_surface_t *surf;
	cairo_status_t st;
	char *tmp;
	int stride;

	if (!img || !img->pixels || !path || path[0] == '\0')
		return -EINVAL;
	if (img->width <= 0 || img->height <= 0)
		return -EINVAL;

	stride = img->width * 4;
	surf = cairo_image_surface_create_for_data(
		(unsigned char *)img->pixels, CAIRO_FORMAT_ARGB32,
		img->width, img->height, stride);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surf);
		return -EIO;
	}

	tmp = g_strdup_printf("%s.tmp.%ld", path, (long)getpid());
	st = cairo_surface_write_to_png(surf, tmp);
	cairo_surface_destroy(surf);
	if (st != CAIRO_STATUS_SUCCESS) {
		unlink(tmp);
		g_free(tmp);
		return -EIO;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		g_free(tmp);
		return -EIO;
	}
	g_free(tmp);
	return 0;
}

int ms_shot_copy_clipboard(const char *png_path)
{
	static char arg0[] = "wl-copy";
	static char arg1[] = "--type";
	static char arg2[] = "image/png";
	char *argv[] = { arg0, arg1, arg2, NULL };
	int in_fd;
	int null_fd;
	gboolean ok;

	if (!png_path || png_path[0] == '\0')
		return -EINVAL;
	in_fd = open(png_path, O_RDONLY | O_CLOEXEC);
	if (in_fd < 0)
		return -errno;
	null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (null_fd < 0) {
		int err = errno;

		close(in_fd);
		return -err;
	}
	ok = g_spawn_async_with_fds(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
				    NULL, NULL, NULL, in_fd, null_fd,
				    null_fd, NULL);
	close(in_fd);
	close(null_fd);
	return ok ? 0 : -EIO;
}
