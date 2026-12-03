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
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "thumbs.h"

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
		pb = gdk_pixbuf_new_from_file(cpath, NULL);
		if (pb)
			return pb;
	}

	if (preserve_alpha)
		pb = gdk_pixbuf_new_from_file_at_scale(path, w, h, TRUE, NULL);
	else
		pb = scale_cover(path, w, h);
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
			saved = gdk_pixbuf_save(pb, tmp, "png", NULL, NULL);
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
