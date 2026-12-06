/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * wall_fade.c - 零停顿、零常驻内存的右上角圆形扩张壁纸过渡（Wayland）
 *
 * 工作流：
 *   1. 后台线程仅解码新壁纸并按显示器中心裁剪（匹配 swaybg -m fill），
 *      旧壁纸直接由底层正在运行的 swaybg 透出，省去 50% 解码耗时与内存。
 *   2. 在每台显示器 LAYER_BOTTOM 层映射透明且输入穿透的幕布，以右上角 (w, 0)
 *      为圆心由极小一点平滑扩张至全屏对角线半径 hypot(w, h)，经右下角掠过全屏。
 *   3. 圆形完全覆盖全屏瞬间在幕布背后静默切换 swaybg，保持 260ms 待其首帧提交，
 *      随即销毁窗口、释放画布并调用 ms_trim_heap() 归还全部内存。
 */
#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <math.h>
#include <png.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "render.h"
#include "shell_ipc.h"
#include "thumbs.h"
#include "wall_fade.h"

#define WF_APP_ID	MS_APP_ID ".wallfade"
#define WF_WIPE_SEC	0.52		/* 圆形扩张扫过全屏总时长(秒) */
#define WF_HOLD_MS	260U		/* 全屏覆盖后等待 swaybg 提交(ms) */
#define WF_GUARD_MS	2600U		/* 异常兜底回收超时(ms) */
#define WF_INIT_RADIUS	10.0		/* 首帧右上角起笔小圆点半径(px) */

struct wf_mon_spec {
	GdkMonitor	*mon;		/* strong ref */
	int		w;
	int		h;
};

struct wf_decoded_mon {
	GdkMonitor	*mon;		/* strong ref */
	int		w;
	int		h;
	cairo_surface_t	*surf;		/* RGB24 覆盖裁剪位图 */
};

struct wf_output {
	GtkWidget	*win;
	GtkWidget	*area;
	cairo_surface_t	*new_surf;
	int		w;
	int		h;
};

struct wf_state {
	GtkApplication	*app;
	GtkCssProvider	*standalone_css;
	GPtrArray	*outputs;	/* struct wf_output * */
	guint		tick_id;
	guint		hold_id;
	guint		guard_id;
	guint		sig_term;
	guint		sig_int;
	gint64		start_us;
	double		progress;	/* 0.0 -> 1.0 */
	bool		standalone;
	bool		swaybg_swapped;
	bool		finishing;
	char		new_path[MS_PATH_MAX];
};

struct wf_decode_job {
	GtkApplication	*app;		/* unowned; daemon 主线程校验 gen */
	GPtrArray	*specs;		/* struct wf_mon_spec * */
	GPtrArray	*results;	/* struct wf_decoded_mon * */
	char		new_path[MS_PATH_MAX];
	guint		gen;
};

static struct wf_state *g_daemon_wf;
static guint g_daemon_gen;

/* Material Emphasized Out：首帧即高速涌出右上角，无迟滞感，平滑落屏 */
static double ease_out_circle(double t)
{
	if (t <= 0.0)
		return 0.0;
	if (t >= 1.0)
		return 1.0;
	return 1.0 - pow(1.0 - t, 2.25);
}

/* 仅扫 JPEG SOF 标记头读取宽高（0.02ms，省去 Glycin 210ms 沙盒探测） */
static bool probe_jpeg_size(const char *path, int *w_out, int *h_out)
{
	FILE *fp;
	unsigned char b[9];
	int c;

	fp = fopen(path, "rb");
	if (!fp)
		return false;
	if (fread(b, 1, 2, fp) != 2 || b[0] != 0xFF || b[1] != 0xD8) {
		fclose(fp);
		return false;
	}
	while ((c = fgetc(fp)) != EOF) {
		int m;
		unsigned int len;

		if (c != 0xFF)
			continue;
		do {
			m = fgetc(fp);
		} while (m == 0xFF);
		if (m == EOF || m == 0xD9 || m == 0xDA)
			break;
		if (m == 0x01 || (m >= 0xD0 && m <= 0xD8))
			continue;
		if (fread(b, 1, 2, fp) != 2)
			break;
		len = ((unsigned int)b[0] << 8) | (unsigned int)b[1];
		if (len < 2)
			break;
		if ((m >= 0xC0 && m <= 0xC3) || (m >= 0xC5 && m <= 0xC7) ||
		    (m >= 0xC9 && m <= 0xCB) || (m >= 0xCD && m <= 0xCF)) {
			if (len >= 7 && fread(b, 1, 5, fp) == 5) {
				int hh = ((int)b[1] << 8) | (int)b[2];
				int ww = ((int)b[3] << 8) | (int)b[4];

				fclose(fp);
				if (ww > 0 && hh > 0) {
					*w_out = ww;
					*h_out = hh;
					return true;
				}
				return false;
			}
			break;
		}
		if (fseek(fp, (long)(len - 2), SEEK_CUR) != 0)
			break;
	}
	fclose(fp);
	return false;
}

static bool probe_image_size(const char *path, int *w, int *h)
{
	if (ms_png_probe_size(path, w, h))
		return true;
	if (probe_jpeg_size(path, w, h))
		return true;
	return gdk_pixbuf_get_file_info(path, w, h) != NULL &&
	       *w > 0 && *h > 0;
}

static void calc_cover_size(int iw, int ih, int tw, int th, int *sw, int *sh)
{
	if ((double)iw / (double)ih > (double)tw / (double)th) {
		*sh = th;
		*sw = (int)((double)iw * th / (double)ih + 0.5);
	} else {
		*sw = tw;
		*sh = (int)((double)ih * tw / (double)iw + 0.5);
	}
	if (*sw < tw)
		*sw = tw;
	if (*sh < th)
		*sh = th;
}

struct png_stream_ctx {
	FILE		*fp;
	png_structp	png;
	png_infop	info;
	png_bytep	row;
	int		*x_lut;
	cairo_surface_t	*surf;
};

static void png_stream_cleanup(struct png_stream_ctx *c, bool free_surf)
{
	if (c->png)
		png_destroy_read_struct(&c->png, c->info ? &c->info : NULL,
					NULL);
	if (c->fp)
		fclose(c->fp);
	free(c->row);
	free(c->x_lut);
	if (free_surf && c->surf)
		cairo_surface_destroy(c->surf);
}

/*
 * load_png_cover_rgb24 - 纯 C libpng 流式逐行直译至目标 RGB24 表面
 *
 * 直接按 swaybg -m fill 中心裁剪比例边解码边写入 tw x th 目标画布，
 * 跳过全分辨率 GdkPixbuf 分配与二次缩放，4K PNG 仅耗时 ~45ms 且省 33 MiB。
 */
static cairo_surface_t *load_png_cover_rgb24(const char *path, int tw, int th)
{
	struct png_stream_ctx c;
	unsigned char sig[8];
	png_uint_32 iw;
	png_uint_32 ih;
	int depth;
	int ctype;
	double scale;
	double crop_x0;
	double crop_y0;
	unsigned char *dst;
	int dst_st;
	int y;
	int cur_sy;
	int x;

	memset(&c, 0, sizeof(c));
	c.fp = fopen(path, "rb");
	if (!c.fp)
		return NULL;
	if (fread(sig, 1, sizeof(sig), c.fp) != sizeof(sig) ||
	    png_sig_cmp(sig, 0, sizeof(sig)) != 0)
		goto err;
	c.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!c.png)
		goto err;
	c.info = png_create_info_struct(c.png);
	if (!c.info)
		goto err;
	if (setjmp(png_jmpbuf(c.png)))
		goto err;

	png_init_io(c.png, c.fp);
	png_set_sig_bytes(c.png, 8);
	png_read_info(c.png, c.info);
	png_get_IHDR(c.png, c.info, &iw, &ih, &depth, &ctype,
		     NULL, NULL, NULL);
	if (iw == 0 || ih == 0 || iw > 16384 || ih > 16384 ||
	    png_get_interlace_type(c.png, c.info) != PNG_INTERLACE_NONE)
		goto err;

	if (depth == 16)
		png_set_strip_16(c.png);
	if (ctype == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(c.png);
	if (ctype == PNG_COLOR_TYPE_GRAY && depth < 8)
		png_set_expand_gray_1_2_4_to_8(c.png);
	if (ctype == PNG_COLOR_TYPE_GRAY || ctype == PNG_COLOR_TYPE_GRAY_ALPHA)
		png_set_gray_to_rgb(c.png);
	if (ctype & PNG_COLOR_MASK_ALPHA)
		png_set_strip_alpha(c.png);
	png_read_update_info(c.png, c.info);

	c.row = malloc(png_get_rowbytes(c.png, c.info));
	c.x_lut = malloc((size_t)tw * sizeof(int));
	c.surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, tw, th);
	if (!c.row || !c.x_lut ||
	    cairo_surface_status(c.surf) != CAIRO_STATUS_SUCCESS)
		goto err;

	if ((double)iw / (double)ih > (double)tw / (double)th)
		scale = (double)ih / (double)th;
	else
		scale = (double)iw / (double)tw;
	crop_x0 = ((double)iw - (double)tw * scale) * 0.5;
	crop_y0 = ((double)ih - (double)th * scale) * 0.5;

	for (x = 0; x < tw; ++x) {
		int sx = (int)(crop_x0 + ((double)x + 0.5) * scale);

		if (sx < 0)
			sx = 0;
		if (sx >= (int)iw)
			sx = (int)iw - 1;
		c.x_lut[x] = sx * 3;
	}

	dst = cairo_image_surface_get_data(c.surf);
	dst_st = cairo_image_surface_get_stride(c.surf);
	cur_sy = -1;
	for (y = 0; y < th; ++y) {
		int target_sy = (int)(crop_y0 + ((double)y + 0.5) * scale);
		uint32_t *drow = (uint32_t *)(void *)(dst + y * dst_st);

		if (target_sy < 0)
			target_sy = 0;
		if (target_sy >= (int)ih)
			target_sy = (int)ih - 1;
		while (cur_sy < target_sy) {
			png_read_row(c.png, c.row, NULL);
			++cur_sy;
		}
		for (x = 0; x < tw; ++x) {
			const unsigned char *p = c.row + c.x_lut[x];

			drow[x] = ((uint32_t)p[0] << 16) |
				  ((uint32_t)p[1] << 8) | (uint32_t)p[2];
		}
	}
	cairo_surface_mark_dirty(c.surf);
	png_stream_cleanup(&c, false);
	return c.surf;

err:
	png_stream_cleanup(&c, true);
	return NULL;
}

/*
 * load_cover_rgb24 - 按 swaybg -m fill 等比中心裁剪加载单张壁纸为 RGB24
 *
 * 非隔行 PNG 走单遍流式 libpng 直译；JPEG 经 0.02ms SOF 头探测免除二次沙盒。
 */
static cairo_surface_t *load_cover_rgb24(const char *path, int tw, int th)
{
	GdkPixbuf *scaled = NULL;
	cairo_surface_t *surf;
	int iw = 0;
	int ih = 0;
	int sw = tw;
	int sh = th;
	int ox;
	int oy;
	int st;
	int nch;
	const guchar *px;
	unsigned char *dst;
	int dst_st;
	int y;
	int x;

	if (!path || path[0] == '\0' || tw <= 0 || th <= 0)
		return NULL;
	surf = load_png_cover_rgb24(path, tw, th);
	if (surf)
		return surf;
	if (probe_image_size(path, &iw, &ih)) {
		calc_cover_size(iw, ih, tw, th, &sw, &sh);
		scaled = ms_png_load_scaled(path, sw, sh, false);
		if (!scaled)
			scaled = gdk_pixbuf_new_from_file_at_scale(
				path, sw, sh, FALSE, NULL);
	}
	if (!scaled) {
		GdkPixbuf *src = ms_png_load_pixbuf(path);

		if (!src)
			src = gdk_pixbuf_new_from_file(path, NULL);
		if (!src)
			return NULL;
		iw = gdk_pixbuf_get_width(src);
		ih = gdk_pixbuf_get_height(src);
		if (iw <= 0 || ih <= 0) {
			g_object_unref(src);
			return NULL;
		}
		calc_cover_size(iw, ih, tw, th, &sw, &sh);
		scaled = gdk_pixbuf_scale_simple(src, sw, sh,
						 GDK_INTERP_BILINEAR);
		g_object_unref(src);
		if (!scaled)
			return NULL;
	}

	sw = gdk_pixbuf_get_width(scaled);
	sh = gdk_pixbuf_get_height(scaled);
	ox = sw > tw ? (sw - tw) / 2 : 0;
	oy = sh > th ? (sh - th) / 2 : 0;
	st = gdk_pixbuf_get_rowstride(scaled);
	nch = gdk_pixbuf_get_n_channels(scaled);
	px = gdk_pixbuf_get_pixels(scaled);

	surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, tw, th);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surf);
		g_object_unref(scaled);
		return NULL;
	}
	dst = cairo_image_surface_get_data(surf);
	dst_st = cairo_image_surface_get_stride(surf);

	for (y = 0; y < th; ++y) {
		int sy = oy + y < sh ? oy + y : sh - 1;
		const guchar *srow = px + sy * st;
		uint32_t *drow = (uint32_t *)(void *)(dst + y * dst_st);

		for (x = 0; x < tw; ++x) {
			int sx = ox + x < sw ? ox + x : sw - 1;
			const guchar *p = srow + sx * nch;

			drow[x] = ((uint32_t)p[0] << 16) |
				  ((uint32_t)p[1] << 8) | (uint32_t)p[2];
		}
	}
	cairo_surface_mark_dirty(surf);
	g_object_unref(scaled);
	return surf;
}

static void wf_mon_spec_free(gpointer p)
{
	struct wf_mon_spec *s = p;

	if (!s)
		return;
	g_clear_object(&s->mon);
	g_free(s);
}

static void wf_decoded_mon_free(gpointer p)
{
	struct wf_decoded_mon *d = p;

	if (!d)
		return;
	g_clear_object(&d->mon);
	if (d->surf)
		cairo_surface_destroy(d->surf);
	g_free(d);
}

static void wf_output_free(gpointer p)
{
	struct wf_output *out = p;

	if (!out)
		return;
	if (out->win)
		gtk_window_destroy(GTK_WINDOW(out->win));
	if (out->new_surf)
		cairo_surface_destroy(out->new_surf);
	g_free(out);
}

static void wf_decode_job_free(struct wf_decode_job *j)
{
	if (!j)
		return;
	if (j->specs)
		g_ptr_array_unref(j->specs);
	if (j->results)
		g_ptr_array_unref(j->results);
	g_free(j);
}

static void ensure_swaybg_swapped(struct wf_state *st)
{
	if (st->swaybg_swapped)
		return;
	st->swaybg_swapped = true;
	ms_wallpaper_apply_swaybg_now(st->new_path);
}

static void destroy_wf_state(struct wf_state *st, bool commit_swaybg)
{
	if (!st || st->finishing)
		return;
	st->finishing = true;
	if (commit_swaybg)
		ensure_swaybg_swapped(st);
	if (st->tick_id && st->outputs && st->outputs->len > 0) {
		struct wf_output *first = g_ptr_array_index(st->outputs, 0);

		if (first && first->area)
			gtk_widget_remove_tick_callback(first->area,
							st->tick_id);
		st->tick_id = 0;
	}
	if (st->hold_id) {
		g_source_remove(st->hold_id);
		st->hold_id = 0;
	}
	if (st->guard_id) {
		g_source_remove(st->guard_id);
		st->guard_id = 0;
	}
	if (st->sig_term) {
		g_source_remove(st->sig_term);
		st->sig_term = 0;
	}
	if (st->sig_int) {
		g_source_remove(st->sig_int);
		st->sig_int = 0;
	}
	if (st->outputs) {
		g_ptr_array_unref(st->outputs);
		st->outputs = NULL;
	}
	if (st->standalone_css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->standalone_css));
		g_clear_object(&st->standalone_css);
	}
	if (st->standalone) {
		if (st->app)
			g_application_quit(G_APPLICATION(st->app));
		return;
	}
	if (g_daemon_wf == st)
		g_daemon_wf = NULL;
	g_free(st);
	ms_trim_heap();
}

static gboolean on_hold_done(gpointer data)
{
	struct wf_state *st = data;

	st->hold_id = 0;
	destroy_wf_state(st, true);
	return G_SOURCE_REMOVE;
}

static gboolean on_guard_timeout(gpointer data)
{
	struct wf_state *st = data;

	st->guard_id = 0;
	destroy_wf_state(st, true);
	return G_SOURCE_REMOVE;
}

static gboolean on_sig_stop(gpointer data)
{
	struct wf_state *st = data;

	destroy_wf_state(st, false);
	return G_SOURCE_REMOVE;
}

static void on_win_map(GtkWidget *w, gpointer data)
{
	GdkSurface *surf;
	cairo_region_t *empty;

	(void)data;
	surf = gtk_native_get_surface(GTK_NATIVE(w));
	if (!surf)
		return;
	empty = cairo_region_create();
	gdk_surface_set_input_region(surf, empty);
	cairo_region_destroy(empty);
}

static void paint_new_surface(cairo_t *cr, cairo_surface_t *surf, int w, int h)
{
	int sw = cairo_image_surface_get_width(surf);
	int sh = cairo_image_surface_get_height(surf);

	cairo_save(cr);
	if (sw > 0 && sh > 0 && (sw != w || sh != h))
		cairo_scale(cr, (double)w / (double)sw, (double)h / (double)sh);
	cairo_set_source_surface(cr, surf, 0.0, 0.0);
	cairo_paint(cr);
	cairo_restore(cr);
}

/*
 * on_area_draw - 绘制从右上角 (w, 0) 向全屏平滑扩张的圆形壁纸揭示层
 *
 * 圆外区域保持完全透明 (CAIRO_OPERATOR_CLEAR)，实时透出底层 swaybg 旧壁纸；
 * 圆内区域裁切绘制新壁纸，随半径由 WF_INIT_RADIUS 扩张至 hypot(w, h)+4，
 * 经由右下角扫过整个屏幕。
 */
static void on_area_draw(GtkDrawingArea *area, cairo_t *cr,
			 int w, int h, gpointer data)
{
	struct wf_output *out = data;
	struct wf_state *st = g_object_get_data(G_OBJECT(area), "wf-state");
	double p = st ? st->progress : 1.0;
	double max_r;
	double r;

	if (!out || !out->new_surf || w <= 0 || h <= 0)
		return;
	if (p >= 0.999) {
		cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
		paint_new_surface(cr, out->new_surf, w, h);
		return;
	}
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);

	max_r = hypot((double)w, (double)h) + 4.0;
	r = WF_INIT_RADIUS + ease_out_circle(p) * (max_r - WF_INIT_RADIUS);
	if (r > 0.5) {
		cairo_save(cr);
		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
		cairo_arc(cr, (double)w, 0.0, r, 0.0, 2.0 * G_PI);
		cairo_clip(cr);
		paint_new_surface(cr, out->new_surf, w, h);
		cairo_restore(cr);
	}
}

static gboolean on_fade_tick(GtkWidget *w, GdkFrameClock *clk, gpointer data)
{
	struct wf_state *st = data;
	gint64 now_us = gdk_frame_clock_get_frame_time(clk);
	double elapsed;
	double t;
	guint i;

	(void)w;
	if (st->finishing) {
		st->tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (st->start_us == 0) {
		st->start_us = now_us;
		t = 0.02;
	} else {
		elapsed = (double)(now_us - st->start_us) / 1000000.0;
		t = elapsed / WF_WIPE_SEC;
		if (t < 0.02)
			t = 0.02;
		if (t >= 1.0)
			t = 1.0;
	}
	st->progress = t;

	for (i = 0; i < st->outputs->len; ++i) {
		struct wf_output *out = g_ptr_array_index(st->outputs, i);

		if (out->area)
			gtk_widget_queue_draw(out->area);
	}
	if (t >= 1.0) {
		st->tick_id = 0;
		/* 圆浪已 100% 不透明铺满全屏，立即在幕布背后静默切换 swaybg */
		ensure_swaybg_swapped(st);
		if (!st->hold_id)
			st->hold_id = g_timeout_add(WF_HOLD_MS,
						    on_hold_done, st);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void attach_decoded_output(struct wf_state *st,
				  struct wf_decoded_mon *dm)
{
	struct wf_output *out;
	GtkWidget *win;
	GtkWidget *area;

	if (!dm || !dm->mon || !dm->surf)
		return;
	out = g_new0(struct wf_output, 1);
	out->new_surf = dm->surf;
	dm->surf = NULL;
	out->w = dm->w;
	out->h = dm->h;

	win = gtk_application_window_new(st->app);
	gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
	gtk_widget_add_css_class(win, "ms-cal-window");
	gtk_layer_init_for_window(GTK_WINDOW(win));
	gtk_layer_set_monitor(GTK_WINDOW(win), dm->mon);
	gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_BOTTOM);
	gtk_layer_set_namespace(GTK_WINDOW(win), "material-shell-wall-fade");
	gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
	gtk_layer_set_keyboard_mode(GTK_WINDOW(win),
				    GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM,
			     TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);

	area = gtk_drawing_area_new();
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(area), out->w);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area), out->h);
	g_object_set_data(G_OBJECT(area), "wf-state", st);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area),
				       on_area_draw, out, NULL);
	gtk_window_set_child(GTK_WINDOW(win), area);
	g_signal_connect(win, "map", G_CALLBACK(on_win_map), NULL);

	out->win = win;
	out->area = area;
	g_ptr_array_add(st->outputs, out);
	gtk_widget_set_visible(win, TRUE);
}

static void start_wipe_with_results(struct wf_state *st, GPtrArray *results)
{
	guint i;

	for (i = 0; results && i < results->len; ++i) {
		struct wf_decoded_mon *dm = g_ptr_array_index(results, i);

		attach_decoded_output(st, dm);
	}
	if (st->outputs->len == 0) {
		destroy_wf_state(st, true);
		return;
	}
	{
		struct wf_output *first = g_ptr_array_index(st->outputs, 0);

		st->tick_id = gtk_widget_add_tick_callback(
			first->area, on_fade_tick, st, NULL);
	}
	st->guard_id = g_timeout_add(WF_GUARD_MS, on_guard_timeout, st);
}

static gboolean on_daemon_decode_done(gpointer data)
{
	struct wf_decode_job *j = data;
	struct wf_state *st;

	/* 若期间已有更新的壁纸切换请求或守护已退出，直接丢弃陈旧画布 */
	if (j->gen != g_daemon_gen || !j->app) {
		wf_decode_job_free(j);
		return G_SOURCE_REMOVE;
	}
	if (g_daemon_wf)
		destroy_wf_state(g_daemon_wf, false);

	st = g_new0(struct wf_state, 1);
	st->app = j->app;
	st->outputs = g_ptr_array_new_with_free_func(wf_output_free);
	snprintf(st->new_path, sizeof(st->new_path), "%s", j->new_path);
	g_daemon_wf = st;

	start_wipe_with_results(st, j->results);
	wf_decode_job_free(j);
	return G_SOURCE_REMOVE;
}

static gpointer decode_worker_fn(gpointer data)
{
	struct wf_decode_job *j = data;
	guint i;

	j->results = g_ptr_array_new_with_free_func(wf_decoded_mon_free);
	for (i = 0; i < j->specs->len; ++i) {
		struct wf_mon_spec *sp = g_ptr_array_index(j->specs, i);
		cairo_surface_t *surf = NULL;
		guint k;

		/* 同分辨率多屏直接复用首份解码结果，避免重复解码 */
		for (k = 0; k < j->results->len; ++k) {
			struct wf_decoded_mon *prev =
				g_ptr_array_index(j->results, k);

			if (prev->w == sp->w && prev->h == sp->h &&
			    prev->surf) {
				surf = cairo_surface_reference(prev->surf);
				break;
			}
		}
		if (!surf)
			surf = load_cover_rgb24(j->new_path, sp->w, sp->h);
		if (surf) {
			struct wf_decoded_mon *dm =
				g_new0(struct wf_decoded_mon, 1);

			dm->mon = g_object_ref(sp->mon);
			dm->w = sp->w;
			dm->h = sp->h;
			dm->surf = surf;
			g_ptr_array_add(j->results, dm);
		}
	}
	g_idle_add(on_daemon_decode_done, j);
	return NULL;
}

static GPtrArray *collect_monitor_specs(void)
{
	GdkDisplay *disp = gdk_display_get_default();
	GListModel *mons;
	GPtrArray *specs = g_ptr_array_new_with_free_func(wf_mon_spec_free);
	guint n;
	guint i;

	if (!disp || !gtk_layer_is_supported())
		return specs;
	mons = gdk_display_get_monitors(disp);
	n = mons ? g_list_model_get_n_items(mons) : 0;
	for (i = 0; i < n; ++i) {
		GdkMonitor *mon = g_list_model_get_item(mons, i);
		GdkRectangle geo;

		if (!mon)
			continue;
		gdk_monitor_get_geometry(mon, &geo);
		if (geo.width > 0 && geo.height > 0) {
			struct wf_mon_spec *sp = g_new0(struct wf_mon_spec, 1);

			sp->mon = mon;
			sp->w = geo.width;
			sp->h = geo.height;
			g_ptr_array_add(specs, sp);
		} else {
			g_object_unref(mon);
		}
	}
	return specs;
}

void ms_wall_fade_daemon_cancel(void)
{
	++g_daemon_gen;
	if (g_daemon_wf)
		destroy_wf_state(g_daemon_wf, false);
}

void ms_wall_fade_daemon_start(GtkApplication *app, const char *new_path)
{
	struct wf_decode_job *j;
	GPtrArray *specs;
	GThread *th;

	if (!new_path || new_path[0] == '\0' ||
	    !g_file_test(new_path, G_FILE_TEST_IS_REGULAR))
		return;
	if (!app || !gtk_layer_is_supported()) {
		ms_wallpaper_apply_swaybg_now(new_path);
		return;
	}
	specs = collect_monitor_specs();
	if (specs->len == 0) {
		g_ptr_array_unref(specs);
		ms_wallpaper_apply_swaybg_now(new_path);
		return;
	}
	j = g_new0(struct wf_decode_job, 1);
	j->app = app;
	j->specs = specs;
	j->gen = ++g_daemon_gen;
	snprintf(j->new_path, sizeof(j->new_path), "%s", new_path);

	th = g_thread_new("ms-wall-wipe", decode_worker_fn, j);
	g_thread_unref(th);
}

/* ---------- 独立进程回退模式 (--wall-fade，无守护时使用) ---------- */

static void write_pid_file(char *out_path, size_t cap)
{
	const char *cache = g_get_user_cache_dir();
	char buf[32];

	if (!cache || !out_path || cap == 0)
		return;
	snprintf(out_path, cap, "%s/material-shell/wall-fade.pid", cache);
	snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	g_file_set_contents(out_path, buf, -1, NULL);
}

static void on_standalone_activate(GtkApplication *app, gpointer data)
{
	struct wf_state *st = data;
	GPtrArray *specs;
	GPtrArray *res;
	guint i;

	st->app = app;
	st->standalone_css = gtk_css_provider_new();
	gtk_css_provider_load_from_string(
		st->standalone_css,
		"window.ms-cal-window, window.background.ms-cal-window {"
		" background-image: none; background-color: transparent;"
		" border: none; outline: none; }");
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(),
		GTK_STYLE_PROVIDER(st->standalone_css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);

	specs = collect_monitor_specs();
	res = g_ptr_array_new_with_free_func(wf_decoded_mon_free);
	for (i = 0; i < specs->len; ++i) {
		struct wf_mon_spec *sp = g_ptr_array_index(specs, i);
		cairo_surface_t *surf = load_cover_rgb24(st->new_path,
							 sp->w, sp->h);

		if (surf) {
			struct wf_decoded_mon *dm =
				g_new0(struct wf_decoded_mon, 1);

			dm->mon = g_object_ref(sp->mon);
			dm->w = sp->w;
			dm->h = sp->h;
			dm->surf = surf;
			g_ptr_array_add(res, dm);
		}
	}
	g_ptr_array_unref(specs);
	start_wipe_with_results(st, res);
	g_ptr_array_unref(res);
}

int ms_wall_fade_run(const char *old_path, const char *new_path)
{
	struct wf_state st;
	GtkApplication *app;
	char pid_file[MS_PATH_MAX] = "";

	(void)old_path;
	if (!new_path || new_path[0] == '\0' ||
	    !g_file_test(new_path, G_FILE_TEST_IS_REGULAR))
		return 1;
	if (!g_getenv("WAYLAND_DISPLAY"))
		return ms_wallpaper_apply_swaybg_now(new_path) == 0 ? 0 : 1;

	memset(&st, 0, sizeof(st));
	st.standalone = true;
	snprintf(st.new_path, sizeof(st.new_path), "%s", new_path);
	st.outputs = g_ptr_array_new_with_free_func(wf_output_free);
	write_pid_file(pid_file, sizeof(pid_file));

	app = gtk_application_new(WF_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate",
			 G_CALLBACK(on_standalone_activate), &st);
	st.sig_term = g_unix_signal_add(SIGTERM, on_sig_stop, &st);
	st.sig_int = g_unix_signal_add(SIGINT, on_sig_stop, &st);
	g_application_run(G_APPLICATION(app), 0, NULL);

	destroy_wf_state(&st, !st.finishing);
	g_object_unref(app);
	if (pid_file[0] != '\0')
		unlink(pid_file);
	return 0;
}
