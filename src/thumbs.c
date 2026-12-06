/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * thumbs.c - 线程安全的磁盘缩略图缓存与等比 Cover 裁切解码器
 *
 * 核心流程：
 *   1. 将源文件路径、纳秒级 mtime、文件大小、目标尺寸与透明通道标志拼装为键，
 *      经 FNV-1a 哈希映射到 ~/.cache/material-shell/thumbs/<hash>.{jpg|png}。
 *   2. 命中磁盘缓存直接读取；未命中则解码缩放并写入进程+线程隔离的 .tmp 文件，
 *      最后通过原子 rename() 落盘，防止多缩略图工作线程写坏同一缓存文件。
 */
#include <errno.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <inttypes.h>
#include <math.h>
#include <png.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "thumbs.h"

/* ---------- 0. 纯 C libpng 零沙盒高速 PNG 探测/解码/编码 ---------- */

static uint32_t png_be32(const unsigned char b[4])
{
	return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
	       ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

bool ms_png_probe_size(const char *path, int *w_out, int *h_out)
{
	static const unsigned char sig[8] = {
		0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a
	};
	unsigned char hdr[24];
	FILE *fp;
	uint32_t w;
	uint32_t h;

	if (!path || path[0] == '\0')
		return false;
	fp = fopen(path, "rb");
	if (!fp)
		return false;
	if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
		fclose(fp);
		return false;
	}
	fclose(fp);
	if (memcmp(hdr, sig, 8) != 0 || memcmp(hdr + 12, "IHDR", 4) != 0)
		return false;
	w = png_be32(hdr + 16);
	h = png_be32(hdr + 20);
	if (w == 0 || h == 0 || w > 32768U || h > 32768U)
		return false;
	if (w_out)
		*w_out = (int)w;
	if (h_out)
		*h_out = (int)h;
	return true;
}

struct png_dec_ctx {
	FILE		*fp;
	png_structp	png;
	png_infop	info;
	GdkPixbuf	*pb;
	png_bytep	*rows;
};

static void png_dec_cleanup(struct png_dec_ctx *c, bool drop_pb)
{
	g_free(c->rows);
	c->rows = NULL;
	if (drop_pb && c->pb) {
		g_object_unref(c->pb);
		c->pb = NULL;
	}
	if (c->png)
		png_destroy_read_struct(&c->png, c->info ? &c->info : NULL,
					NULL);
	if (c->fp) {
		fclose(c->fp);
		c->fp = NULL;
	}
}

GdkPixbuf *ms_png_load_pixbuf(const char *path)
{
	struct png_dec_ctx ctx;
	unsigned char sig[8];
	png_uint_32 w;
	png_uint_32 h;
	int bit_depth;
	int color_type;
	int stride;
	guchar *px;
	png_uint_32 y;

	if (!path || path[0] == '\0')
		return NULL;
	memset(&ctx, 0, sizeof(ctx));
	ctx.fp = fopen(path, "rb");
	if (!ctx.fp)
		return NULL;
	if (fread(sig, 1, 8, ctx.fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
		png_dec_cleanup(&ctx, true);
		return NULL;
	}
	ctx.png = png_create_read_struct(PNG_LIBPNG_VER_STRING,
					 NULL, NULL, NULL);
	if (!ctx.png) {
		png_dec_cleanup(&ctx, true);
		return NULL;
	}
	ctx.info = png_create_info_struct(ctx.png);
	if (!ctx.info) {
		png_dec_cleanup(&ctx, true);
		return NULL;
	}
	if (setjmp(png_jmpbuf(ctx.png))) {
		png_dec_cleanup(&ctx, true);
		return NULL;
	}

	png_init_io(ctx.png, ctx.fp);
	png_set_sig_bytes(ctx.png, 8);
	png_read_info(ctx.png, ctx.info);
	w = png_get_image_width(ctx.png, ctx.info);
	h = png_get_image_height(ctx.png, ctx.info);
	bit_depth = png_get_bit_depth(ctx.png, ctx.info);
	color_type = png_get_color_type(ctx.png, ctx.info);
	if (w == 0 || h == 0 || w > 16384U || h > 16384U) {
		png_dec_cleanup(&ctx, true);
		return NULL;
	}

	if (bit_depth == 16)
		png_set_strip_16(ctx.png);
	if (color_type == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(ctx.png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
		png_set_expand_gray_1_2_4_to_8(ctx.png);
	if (png_get_valid(ctx.png, ctx.info, PNG_INFO_tRNS))
		png_set_tRNS_to_alpha(ctx.png);
	if (color_type == PNG_COLOR_TYPE_RGB ||
	    color_type == PNG_COLOR_TYPE_GRAY ||
	    color_type == PNG_COLOR_TYPE_PALETTE)
		png_set_filler(ctx.png, 0xFF, PNG_FILLER_AFTER);
	if (color_type == PNG_COLOR_TYPE_GRAY ||
	    color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
		png_set_gray_to_rgb(ctx.png);
	png_read_update_info(ctx.png, ctx.info);

	ctx.pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, (int)w, (int)h);
	if (!ctx.pb) {
		png_dec_cleanup(&ctx, true);
		return NULL;
	}
	ctx.rows = g_new(png_bytep, h);
	stride = gdk_pixbuf_get_rowstride(ctx.pb);
	px = gdk_pixbuf_get_pixels(ctx.pb);
	for (y = 0; y < h; ++y)
		ctx.rows[y] = px + (size_t)y * (size_t)stride;

	png_read_image(ctx.png, ctx.rows);
	png_read_end(ctx.png, NULL);
	png_dec_cleanup(&ctx, false);
	return ctx.pb;
}

GdkPixbuf *ms_png_load_scaled(const char *path, int w, int h,
			      bool preserve_aspect)
{
	GdkPixbuf *raw;
	GdkPixbuf *scaled;
	int iw;
	int ih;
	int dw = w;
	int dh = h;

	if (!path || w <= 0 || h <= 0)
		return NULL;
	raw = ms_png_load_pixbuf(path);
	if (!raw)
		return NULL;
	iw = gdk_pixbuf_get_width(raw);
	ih = gdk_pixbuf_get_height(raw);
	if (preserve_aspect && iw > 0 && ih > 0) {
		double sx = (double)w / (double)iw;
		double sy = (double)h / (double)ih;
		double sc = sx < sy ? sx : sy;

		dw = (int)lround((double)iw * sc);
		dh = (int)lround((double)ih * sc);
		if (dw < 1)
			dw = 1;
		if (dh < 1)
			dh = 1;
	}
	if (iw == dw && ih == dh)
		return raw;
	scaled = gdk_pixbuf_scale_simple(raw, dw, dh, GDK_INTERP_BILINEAR);
	g_object_unref(raw);
	return scaled;
}

struct png_enc_ctx {
	FILE		*fp;
	png_structp	png;
	png_infop	info;
	png_bytep	*rows;
};

static void png_enc_cleanup(struct png_enc_ctx *c)
{
	g_free(c->rows);
	c->rows = NULL;
	if (c->png)
		png_destroy_write_struct(&c->png, c->info ? &c->info : NULL);
	if (c->fp) {
		fclose(c->fp);
		c->fp = NULL;
	}
}

bool ms_png_save_pixbuf(const GdkPixbuf *pb, const char *path,
			const char *comment)
{
	struct png_enc_ctx ctx;
	int w;
	int h;
	int nch;
	int stride;
	const guchar *px;
	int y;

	if (!pb || !path || path[0] == '\0')
		return false;
	w = gdk_pixbuf_get_width(pb);
	h = gdk_pixbuf_get_height(pb);
	nch = gdk_pixbuf_get_n_channels(pb);
	if (w <= 0 || h <= 0 || (nch != 3 && nch != 4))
		return false;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fp = fopen(path, "wb");
	if (!ctx.fp)
		return false;
	ctx.png = png_create_write_struct(PNG_LIBPNG_VER_STRING,
					  NULL, NULL, NULL);
	if (!ctx.png) {
		png_enc_cleanup(&ctx);
		return false;
	}
	ctx.info = png_create_info_struct(ctx.png);
	if (!ctx.info) {
		png_enc_cleanup(&ctx);
		return false;
	}
	if (setjmp(png_jmpbuf(ctx.png))) {
		png_enc_cleanup(&ctx);
		return false;
	}

	png_init_io(ctx.png, ctx.fp);
	png_set_compression_level(ctx.png, 4);
	png_set_IHDR(ctx.png, ctx.info, (png_uint_32)w, (png_uint_32)h, 8,
		     nch == 4 ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB,
		     PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
		     PNG_FILTER_TYPE_DEFAULT);
	if (comment && comment[0] != '\0') {
		png_text txt;

		memset(&txt, 0, sizeof(txt));
		txt.compression = PNG_TEXT_COMPRESSION_NONE;
		txt.key = (char *)"comment";
		txt.text = (char *)comment;
		png_set_text(ctx.png, ctx.info, &txt, 1);
	}
	png_write_info(ctx.png, ctx.info);

	ctx.rows = g_new(png_bytep, (size_t)h);
	stride = gdk_pixbuf_get_rowstride(pb);
	px = gdk_pixbuf_get_pixels(pb);
	for (y = 0; y < h; ++y)
		ctx.rows[y] = (png_bytep)(px + (size_t)y * (size_t)stride);
	png_write_image(ctx.png, ctx.rows);
	png_write_end(ctx.png, NULL);
	png_enc_cleanup(&ctx);
	return true;
}

/* 64 位 FNV-1a 哈希，用于生成确定性磁盘缩略图缓存键 */
static uint64_t fnv1a_hash(const char *s)
{
	uint64_t h = UINT64_C(14695981039346656037);

	while (*s) {
		h ^= (uint8_t)(*s++);
		h *= UINT64_C(1099511628211);
	}
	return h;
}

int ms_thumb_cache_path(const char *path, int w, int h, bool preserve_alpha,
			char *buf, size_t cap)
{
	struct stat st;
	char *dir;
	char key[MS_PATH_MAX + 96];
	uint64_t hash;
	int64_t mtime = 0;
	long nsec = 0;
	int64_t fsize = 0;
	int n;

	if (!path || w <= 0 || h <= 0 || !buf || cap == 0)
		return -EINVAL;
	if (stat(path, &st) == 0) {
		mtime = (int64_t)st.st_mtime;
		nsec = (long)st.st_mtim.tv_nsec;
		fsize = (int64_t)st.st_size;
	}

	dir = g_build_filename(g_get_user_cache_dir(), MS_APP_NAME,
			       "thumbs", NULL);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}

	/*
	 * 缓存键混入路径、纳秒 mtime 与字节大小：源文件原地更新后自动失效，
	 * 无需额外清理旧索引；不透明壁纸存 JPEG 压缩体积，带 Alpha 图标存 PNG。
	 */
	snprintf(key, sizeof(key),
		 "%s|%" PRId64 ".%09ld|%" PRId64 "|%dx%d|%d",
		 path, mtime, nsec, fsize, w, h, preserve_alpha ? 1 : 0);
	hash = fnv1a_hash(key);
	n = snprintf(buf, cap, "%s/%016" PRIx64 ".%s",
		     dir, hash, preserve_alpha ? "png" : "jpg");
	g_free(dir);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

/* 等比缩放并居中裁切到精确 w x h，避免壁纸缩略图拉伸变形 */
static GdkPixbuf *scale_cover(const char *path, int tw, int th)
{
	int iw = 0;
	int ih = 0;
	int sw;
	int sh;
	GdkPixbuf *scaled;
	GdkPixbuf *crop;

	/*
	 * 先仅解析图片头部尺寸计算 cover 放大目标，再由 gdk-pixbuf 一次性按需
	 * 缩放解码，避免将 4K/8K 原图完整解压到内存后再缩小造成峰值内存抖动。
	 */
	/* 优先纯 C libpng 探测与缩放，绕过外置沙盒解码器降低内存峰值 */
	if (ms_png_probe_size(path, &iw, &ih) && iw > 0 && ih > 0) {
		if ((double)iw / (double)ih > (double)tw / (double)th) {
			sh = th;
			sw = (int)((double)iw * th / (double)ih + 0.5);
		} else {
			sw = tw;
			sh = (int)((double)ih * tw / (double)iw + 0.5);
		}
		if (sw < tw)
			sw = tw;
		if (sh < th)
			sh = th;
		scaled = ms_png_load_scaled(path, sw, sh, false);
		if (scaled) {
			crop = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8,
					      tw, th);
			gdk_pixbuf_fill(crop, 0x181818FF);
			gdk_pixbuf_composite(scaled, crop, 0, 0, tw, th,
					     -(double)((sw - tw) / 2),
					     -(double)((sh - th) / 2),
					     1.0, 1.0, GDK_INTERP_BILINEAR,
					     255);
			g_object_unref(scaled);
			return crop;
		}
	}

	if (!gdk_pixbuf_get_file_info(path, &iw, &ih) || iw <= 0 || ih <= 0)
		return gdk_pixbuf_new_from_file_at_scale(path, tw, th,
							 FALSE, NULL);

	if ((double)iw / (double)ih > (double)tw / (double)th) {
		sh = th;
		sw = (int)((double)iw * th / (double)ih + 0.5);
	} else {
		sw = tw;
		sh = (int)((double)ih * tw / (double)iw + 0.5);
	}
	if (sw < tw)
		sw = tw;
	if (sh < th)
		sh = th;

	scaled = gdk_pixbuf_new_from_file_at_scale(path, sw, sh, FALSE, NULL);
	if (!scaled)
		return NULL;

	crop = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, tw, th);
	gdk_pixbuf_fill(crop, 0x181818FF);
	gdk_pixbuf_composite(scaled, crop, 0, 0, tw, th,
			     -(double)((sw - tw) / 2),
			     -(double)((sh - th) / 2),
			     1.0, 1.0, GDK_INTERP_BILINEAR, 255);
	g_object_unref(scaled);
	return crop;
}

GdkPixbuf *ms_thumb_load_cached(const char *path, int w, int h,
				bool preserve_alpha)
{
	char cpath[MS_PATH_MAX] = "";
	char tmp[MS_PATH_MAX + 32];
	GdkPixbuf *pb;
	gboolean saved;
	int cret;

	if (!path || w <= 0 || h <= 0)
		return NULL;
	cret = ms_thumb_cache_path(path, w, h, preserve_alpha,
				   cpath, sizeof(cpath));
	if (cret == 0 && g_file_test(cpath, G_FILE_TEST_IS_REGULAR)) {
		pb = preserve_alpha ? ms_png_load_pixbuf(cpath) : NULL;
		if (!pb)
			pb = gdk_pixbuf_new_from_file(cpath, NULL);
		if (pb)
			return pb;
	}

	if (preserve_alpha) {
		pb = ms_png_load_scaled(path, w, h, true);
		if (!pb)
			pb = gdk_pixbuf_new_from_file_at_scale(path, w, h,
							       TRUE, NULL);
	} else {
		pb = scale_cover(path, w, h);
	}
	if (!pb)
		return NULL;

	if (cret == 0 && cpath[0] != '\0') {
		/*
		 * 临时文件名带 PID 与线程指针，配合同目录原子 g_rename()，
		 * 确保多个后台缩略图线程并发生成同一路径时互不截断。
		 */
		snprintf(tmp, sizeof(tmp), "%s.%d.%p.tmp",
			 cpath, (int)getpid(), (void *)g_thread_self());
		if (preserve_alpha)
			saved = ms_png_save_pixbuf(pb, tmp, NULL);
		else
			saved = gdk_pixbuf_save(pb, tmp, "jpeg", NULL,
						"quality", "86", NULL);
		if (saved)
			g_rename(tmp, cpath);
		else
			unlink(tmp);
	}
	return pb;
}
