/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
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
