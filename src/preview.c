/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * preview.c - 设置中心顶部实时桌面与顶栏矢量预览画布 (Cairo + Pango)
 *
 * 架构要点：
 *   - 按用户当前配置实时绘制缩小版壁纸背景、悬浮胶囊岛/磨砂通栏顶栏、芯片间距
 *     与工作区样式，保证拖动任意外观滑块时所见即所得。
 *   - 壁纸缩略图解码通过独立 GThread + 原子序列号 (@seq) 与存活守卫 (pv_guard)
 *     异步完成：快速连续切壁纸时旧线程产物自动丢弃，窗口销毁时零悬空回调。
 */
#include <cairo.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "preview.h"
#include "thumbs.h"

#define PV_THUMB_W	780
#define PV_THUMB_H	220
#define PV_MAX_PILLS	6

/* 后台异步解码线程与预览控件之间的引用计数守卫 */
struct pv_guard {
	gint			refcnt;
	gint			alive;
	struct ms_preview	*pv;
};

struct pv_thumb_job {
	struct pv_guard		*guard;
	unsigned int		seq;
	char			path[MS_PATH_MAX];
	GdkPixbuf		*pb;
};

static void pv_guard_unref(struct pv_guard *g)
{
	if (g && g_atomic_int_dec_and_test(&g->refcnt))
		g_free(g);
}

/*
 * pixbuf_to_surface - 将 GdkPixbuf 转换为 Cairo 预乘 Alpha ARGB32 图像表面
 *
 * Cairo 要求各通道按 (c * a + 127) / 255 预乘，直接拷贝非预乘 RGBA 会导致半透明
 * 边缘出现暗边或通道错位。
 */
static cairo_surface_t *pixbuf_to_surface(const GdkPixbuf *pb)
{
	int pw = gdk_pixbuf_get_width(pb);
	int ph = gdk_pixbuf_get_height(pb);
	int stride = gdk_pixbuf_get_rowstride(pb);
	int nch = gdk_pixbuf_get_n_channels(pb);
	const guchar *px = gdk_pixbuf_get_pixels(pb);
	cairo_surface_t *img;
	unsigned char *dst;
	int dstride;
	int x;
	int y;

	img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
	dst = cairo_image_surface_get_data(img);
	dstride = cairo_image_surface_get_stride(img);
	for (y = 0; y < ph; ++y) {
		uint32_t *row = (uint32_t *)(dst + y * dstride);
		const guchar *src = px + y * stride;

		for (x = 0; x < pw; ++x) {
			const guchar *s = src + x * nch;
			uint32_t a = nch >= 4 ? s[3] : 0xFFU;
			uint32_t r = (s[0] * a + 127U) / 255U;
			uint32_t g = (s[1] * a + 127U) / 255U;
			uint32_t b = (s[2] * a + 127U) / 255U;

			row[x] = (a << 24) | (r << 16) | (g << 8) | b;
		}
	}
	cairo_surface_mark_dirty(img);
	return img;
}

static cairo_surface_t *load_google_logo_surface(void)
{
	const char *cands[3];
	char *p_cfg = g_build_filename(g_get_user_config_dir(), "waybar",
				       "google-logo.svg", NULL);
	char *p_gen = g_build_filename(g_get_user_config_dir(), MS_APP_NAME,
				       "generated", "waybar",
				       "google-logo.svg", NULL);
	cairo_surface_t *surf = NULL;
	int i;

	cands[0] = p_cfg;
	cands[1] = p_gen;
	cands[2] = "data/google-logo.svg";
	for (i = 0; i < 3; ++i) {
		GdkPixbuf *pb;

		if (!g_file_test(cands[i], G_FILE_TEST_IS_REGULAR))
			continue;
		pb = gdk_pixbuf_new_from_file_at_scale(cands[i], 32, 32,
						       TRUE, NULL);
		if (pb) {
			surf = pixbuf_to_surface(pb);
			g_object_unref(pb);
			break;
		}
	}
	g_free(p_cfg);
	g_free(p_gen);
	return surf;
}

/* 单个预览芯片的测量与绘制参数 */
struct pv_pill {
	char		markup[256];
	struct ms_rgb	bg;
	double		bg_a;
	struct ms_rgb	fg;
	double		pad_x;
	double		min_w;
	double		radius;
	bool		has_bg;
	bool		is_ws_group;
	bool		is_logo;
	double		w;
	double		x;
};

static void draw_rounded_rect(cairo_t *cr, double x, double y,
			      double w, double h, double r)
{
	double max_r = (w < h ? w : h) * 0.5;

	if (r > max_r)
		r = max_r;
	if (r < 0.0)
		r = 0.0;
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
	cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
	cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
	cairo_close_path(cr);
}

static void set_rgba(cairo_t *cr, struct ms_rgb c, double alpha)
{
	cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0,
			      alpha);
}

static void draw_wallpaper_bg(cairo_t *cr, const struct ms_preview *pv,
			      int w, int h)
{
	const struct ms_palette *p = &pv->pal;

	if (pv->thumb_surf) {
		int pw = cairo_image_surface_get_width(pv->thumb_surf);
		int ph = cairo_image_surface_get_height(pv->thumb_surf);
		double sx = (double)w / (double)pw;
		double sy = (double)h / (double)ph;
		double sc = sx > sy ? sx : sy;
		double ox = ((double)w - pw * sc) * 0.5;
		double oy = ((double)h - ph * sc) * 0.5;

		cairo_save(cr);
		cairo_translate(cr, ox, oy);
		cairo_scale(cr, sc, sc);
		cairo_set_source_surface(cr, pv->thumb_surf, 0.0, 0.0);
		cairo_paint(cr);
		cairo_restore(cr);
		return;
	}

	cairo_pattern_t *pat = cairo_pattern_create_linear(0, 0, w, h);

	cairo_pattern_add_color_stop_rgb(pat, 0.0,
		p->primary_container.r / 255.0,
		p->primary_container.g / 255.0,
		p->primary_container.b / 255.0);
	cairo_pattern_add_color_stop_rgb(pat, 0.55,
		p->surface_container.r / 255.0,
		p->surface_container.g / 255.0,
		p->surface_container.b / 255.0);
	cairo_pattern_add_color_stop_rgb(pat, 1.0,
		p->tertiary_container.r / 255.0,
		p->tertiary_container.g / 255.0,
		p->tertiary_container.b / 255.0);
	cairo_set_source(cr, pat);
	cairo_paint(cr);
	cairo_pattern_destroy(pat);
}

static void draw_glass_box(cairo_t *cr, double x, double y, double w,
			   double h, double r, const struct ms_config *cfg,
			   const struct ms_palette *p)
{
	struct ms_rgb base = cfg->bar_style == MS_BAR_FULLBAR ?
			     p->surface_container_low : p->surface_container;

	draw_rounded_rect(cr, x, y, w, h, r);
	set_rgba(cr, base, cfg->bar_alpha);
	cairo_fill_preserve(cr);

	set_rgba(cr, p->dark ? p->outline : p->outline_variant,
		 cfg->border_alpha);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	draw_rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, r);
	set_rgba(cr, p->glass_highlight,
		 p->dark ? cfg->border_alpha * 0.45 : cfg->border_alpha);
	cairo_set_line_width(cr, 0.7);
	cairo_stroke(cr);
}

static PangoLayout *make_layout(cairo_t *cr, const PangoFontDescription *fd,
				const char *markup, int *w_out, int *h_out)
{
	PangoLayout *lo = pango_cairo_create_layout(cr);
	PangoRectangle logical;

	pango_layout_set_font_description(lo, fd);
	pango_layout_set_markup(lo, markup, -1);
	pango_layout_get_pixel_extents(lo, NULL, &logical);
	if (w_out)
		*w_out = logical.width;
	if (h_out)
		*h_out = logical.height;
	return lo;
}

static void measure_pill(cairo_t *cr, const PangoFontDescription *fd,
			 struct pv_pill *it)
{
	int tw = 0;
	PangoLayout *lo;

	if (it->is_ws_group) {
		/* 工作区组合胶囊固定包含 1 个拉伸胶囊 + 2 个圆点 */
		it->w = 78.0;
		return;
	}
	lo = make_layout(cr, fd, it->markup, &tw, NULL);
	g_object_unref(lo);
	it->w = (double)tw + it->pad_x * 2.0;
	if (it->w < it->min_w)
		it->w = it->min_w;
}

static void draw_ws_group(cairo_t *cr, const PangoFontDescription *fd,
			  const struct pv_pill *it, double y, double h,
			  const struct ms_palette *p)
{
	double dh = h - 6.0;
	double dy = y + 3.0;
	double cur = it->x + 4.0;
	int i;

	if (dh < 14.0)
		dh = 14.0;
	draw_rounded_rect(cr, it->x, y, it->w, h, it->radius);
	set_rgba(cr, it->bg, it->bg_a);
	cairo_fill(cr);

	for (i = 1; i <= 3; ++i) {
		char num[16];
		double pw = (i == 1) ? 28.0 : 18.0;
		struct ms_rgb bg = (i == 1) ? p->primary : p->outline_variant;
		struct ms_rgb fg = (i == 1) ? p->on_primary :
					      p->on_surface_variant;
		int tw = 0;
		int th = 0;
		PangoLayout *lo;

		draw_rounded_rect(cr, cur, dy, pw, dh, 99.0);
		set_rgba(cr, bg, 1.0);
		cairo_fill(cr);

		snprintf(num, sizeof(num), "<b>%d</b>", i);
		lo = make_layout(cr, fd, num, &tw, &th);
		set_rgba(cr, fg, 1.0);
		cairo_move_to(cr, cur + (pw - (double)tw) * 0.5,
			      dy + (dh - (double)th) * 0.5);
		pango_cairo_show_layout(cr, lo);
		g_object_unref(lo);
		cur += pw + 3.0;
	}
}

static void draw_pill(cairo_t *cr, const PangoFontDescription *fd,
		      const struct pv_pill *it, double y, double h,
		      const struct ms_palette *p, cairo_surface_t *logo)
{
	PangoLayout *lo;
	int tw = 0;
	int th = 0;

	if (it->is_ws_group) {
		draw_ws_group(cr, fd, it, y, h, p);
		return;
	}
	if (it->has_bg) {
		draw_rounded_rect(cr, it->x, y, it->w, h, it->radius);
		set_rgba(cr, it->bg, it->bg_a);
		cairo_fill(cr);
	}
	if (it->is_logo && logo) {
		double lw = (double)cairo_image_surface_get_width(logo);
		double lh = (double)cairo_image_surface_get_height(logo);
		double dst = h * 0.68;

		if (dst > 18.0)
			dst = 18.0;
		cairo_save(cr);
		cairo_translate(cr, it->x + (it->w - dst) * 0.5,
				y + (h - dst) * 0.5);
		cairo_scale(cr, dst / lw, dst / lh);
		cairo_set_source_surface(cr, logo, 0.0, 0.0);
		cairo_paint(cr);
		cairo_restore(cr);
		return;
	}
	lo = make_layout(cr, fd, it->markup, &tw, &th);
	set_rgba(cr, it->fg, 1.0);
	cairo_move_to(cr, it->x + (it->w - (double)tw) * 0.5,
		      y + (h - (double)th) * 0.5);
	pango_cairo_show_layout(cr, lo);
	g_object_unref(lo);
}

static double layout_row(struct pv_pill *arr, int cnt, double start_x,
			 double gap)
{
	double x = start_x;
	int i;

	for (i = 0; i < cnt; ++i) {
		arr[i].x = x;
		x += arr[i].w;
		if (i + 1 < cnt)
			x += gap;
	}
	return x - start_x;
}

static void fill_left_pills(const struct ms_config *cfg,
			    const struct ms_palette *p, double ch,
			    struct pv_pill *out, int *cnt)
{
	int n = 0;
	int ipt = (cfg->icon_size * 5) / 8;

	if (ipt < 9)
		ipt = 9;
	memset(out, 0, sizeof(*out) * PV_MAX_PILLS);

	/* 1. Google Logo 启动器胶囊 */
	snprintf(out[n].markup, sizeof(out[n].markup), "G");
	out[n].bg = p->surface_container_high;
	out[n].bg_a = cfg->chip_alpha;
	out[n].fg = p->on_surface;
	out[n].pad_x = 7.0;
	out[n].min_w = ch;
	out[n].radius = 99.0;
	out[n].has_bg = true;
	out[n].is_logo = true;
	++n;

	/* 1.5 左上角快捷工具胶囊（通知 / 剪贴板 / 设备） */
	if (cfg->module_flags &
	    (MS_MOD_NOTIF | MS_MOD_CLIPBOARD | MS_MOD_DEVICES)) {
		GString *lt = g_string_new(NULL);

		if (cfg->module_flags & MS_MOD_NOTIF)
			g_string_append_printf(
				lt,
				"<span font_family='Material Icons Round' "
				"font_size='%dpt'>notifications</span>", ipt);
		if (cfg->module_flags & MS_MOD_CLIPBOARD)
			g_string_append_printf(
				lt,
				"%s<span font_family='Material Icons Round' "
				"font_size='%dpt'>content_paste</span>",
				lt->len ? "  " : "", ipt);
		if (cfg->module_flags & MS_MOD_DEVICES)
			g_string_append_printf(
				lt,
				"%s<span font_family='Material Icons Round' "
				"font_size='%dpt'>devices</span>",
				lt->len ? "  " : "", ipt);
		snprintf(out[n].markup, sizeof(out[n].markup), "%s", lt->str);
		g_string_free(lt, TRUE);
		out[n].bg = p->surface_container_high;
		out[n].bg_a = cfg->chip_alpha;
		out[n].fg = p->on_surface;
		out[n].pad_x = 9.0;
		out[n].radius = (double)cfg->chip_radius;
		out[n].has_bg = true;
		++n;
	}

	/* 2. 工作区胶囊：按配置显示收缩单胶囊、完整三枚或隐藏 */
	if (cfg->ws_style == MS_WS_STYLE_COMPACT) {
		snprintf(out[n].markup, sizeof(out[n].markup), "<b>1/4</b>");
		out[n].bg = p->primary;
		out[n].bg_a = 1.0;
		out[n].fg = p->on_primary;
		out[n].pad_x = 10.0;
		out[n].radius = 99.0;
		out[n].has_bg = true;
		++n;
	} else if (cfg->ws_style == MS_WS_STYLE_FULL) {
		out[n].bg = p->surface_container_high;
		out[n].bg_a = cfg->chip_alpha;
		out[n].radius = (double)cfg->chip_radius;
		out[n].has_bg = true;
		out[n].is_ws_group = true;
		++n;
	}

	/* 3. 可选活动窗口标题 */
	if (cfg->module_flags & MS_MOD_WINDOW) {
		snprintf(out[n].markup, sizeof(out[n].markup), "Niri 桌面");
		out[n].fg = p->on_surface;
		out[n].pad_x = 4.0;
		out[n].has_bg = false;
		++n;
	}
	*cnt = n;
}

static void fill_right_pills(const struct ms_config *cfg,
			     const struct ms_palette *p, double ch,
			     struct pv_pill *out, int *cnt)
{
	int n = 0;
	int ipt = (cfg->icon_size * 5) / 8;
	double px = (double)cfg->chip_pad_x * 0.72;

	if (ipt < 9)
		ipt = 9;
	if (px < 6.0)
		px = 6.0;
	memset(out, 0, sizeof(*out) * PV_MAX_PILLS);

	if (cfg->module_flags & MS_MOD_MEDIA) {
		snprintf(out[n].markup, sizeof(out[n].markup),
			 "<span font_family='Material Icons Round' "
			 "font_size='%dpt'>music_note</span> 音乐", ipt);
		out[n].bg = p->tertiary_container;
		out[n].bg_a = cfg->chip_alpha;
		out[n].fg = p->on_tertiary_container;
		out[n].pad_x = px;
		out[n].radius = (double)cfg->chip_radius;
		out[n].has_bg = true;
		++n;
	}

	if (cfg->module_flags & MS_MOD_METRICS) {
		snprintf(out[n].markup, sizeof(out[n].markup),
			 "<span font_family='Material Icons Round' "
			 "font_size='%dpt'>memory</span> 6%%  "
			 "<span font_family='Material Icons Round' "
			 "font_size='%dpt'>speed</span> 12%%", ipt, ipt);
		out[n].bg = p->surface_container_high;
		out[n].bg_a = cfg->chip_alpha;
		out[n].fg = p->on_surface;
		out[n].pad_x = px;
		out[n].radius = (double)cfg->chip_radius;
		out[n].has_bg = true;
		++n;
	}

	if (cfg->module_flags & (MS_MOD_NETWORK | MS_MOD_AUDIO | MS_MOD_MIC)) {
		GString *qs = g_string_new(NULL);

		if (cfg->module_flags & MS_MOD_NETWORK)
			g_string_append_printf(qs,
				"<span font_family='Material Icons Round' "
				"font_size='%dpt'>settings_ethernet</span>",
				ipt);
		if (cfg->module_flags & MS_MOD_AUDIO)
			g_string_append_printf(qs,
				"%s<span font_family='Material Icons Round' "
				"font_size='%dpt'>volume_up</span> 95%%",
				qs->len ? "  " : "", ipt);
		if (cfg->module_flags & MS_MOD_MIC)
			g_string_append_printf(qs,
				"%s<span font_family='Material Icons Round' "
				"font_size='%dpt'>mic</span> 30%%",
				qs->len ? "  " : "", ipt);
		snprintf(out[n].markup, sizeof(out[n].markup), "%s", qs->str);
		g_string_free(qs, TRUE);
		out[n].bg = p->surface_container_high;
		out[n].bg_a = cfg->chip_alpha;
		out[n].fg = p->on_surface;
		out[n].pad_x = px;
		out[n].radius = (double)cfg->chip_radius;
		out[n].has_bg = true;
		++n;
	}

	/* 右端调色盘设置入口按钮 */
	snprintf(out[n].markup, sizeof(out[n].markup),
		 "<span font_family='Material Icons Round' "
		 "font_size='%dpt'>palette</span>", ipt);
	out[n].bg = p->primary_container;
	out[n].bg_a = cfg->chip_alpha;
	out[n].fg = p->on_primary_container;
	out[n].pad_x = 7.0;
	out[n].min_w = ch;
	out[n].radius = 99.0;
	out[n].has_bg = true;
	++n;

	*cnt = n;
}

/*
 * draw_preview_bar - 在设置页缩略壁纸画布上实时绘制顶栏微缩预览
 *
 * 同步反映当前 ms_config 中的岛屿/通栏形态、字号、圆角、毛玻璃透明度与启用
 * 模块，且在极窄窗口宽度下主动隐藏左侧窗口标题芯片以防左/中/右三岛碰撞重叠。
 */
static void draw_preview_bar(cairo_t *cr, const struct ms_preview *pv,
			     int w, int h)
{
	const struct ms_config *cfg = &pv->cfg;
	const struct ms_palette *p = &pv->pal;
	struct pv_pill left[PV_MAX_PILLS];
	struct pv_pill right[PV_MAX_PILLS];
	struct pv_pill center;
	int lcnt = 0;
	int rcnt = 0;
	double bh = (double)cfg->bar_height;
	double mt = (double)cfg->margin_top * 0.75 + 10.0;
	double ms = (double)cfg->margin_side * 0.75 + 10.0;
	double ch;
	double cy;
	double gap = (double)cfg->module_gap * 0.75;
	double pad_in = 6.0;
	double lw;
	double cw;
	double rw;
	double cx;
	double rx;
	int i;
	int ipt;
	PangoFontDescription *fd;

	if (bh > h - 22.0)
		bh = h - 22.0;
	ch = bh - 10.0;
	if (ch < 20.0)
		ch = 20.0;
	cy = mt + (bh - ch) * 0.5;
	if (gap < 4.0)
		gap = 4.0;

	fd = pango_font_description_new();
	pango_font_description_set_family(fd, cfg->font_family);
	pango_font_description_set_weight(fd, PANGO_WEIGHT_SEMIBOLD);
	pango_font_description_set_absolute_size(
		fd, ((double)cfg->font_size * 0.86) * PANGO_SCALE);

	fill_left_pills(cfg, p, ch, left, &lcnt);
	fill_right_pills(cfg, p, ch, right, &rcnt);

	memset(&center, 0, sizeof(center));
	ipt = (cfg->icon_size * 5) / 8;
	if (ipt < 9)
		ipt = 9;
	snprintf(center.markup, sizeof(center.markup),
		 "<span font_family='Material Icons Round' "
		 "font_size='%dpt'>schedule</span> <b>%s</b>",
		 ipt, (cfg->module_flags & MS_MOD_CLOCK_SECS) ?
		 ms_tr("09:30:18 12月01日", "09:30:18 Dec 01") :
		 ms_tr("09:30 12月01日", "09:30 Dec 01"));
	center.bg = p->primary_container;
	center.bg_a = cfg->chip_alpha;
	center.fg = cfg->bar_style == MS_BAR_ISLANDS ?
		    p->on_surface : p->on_primary_container;
	center.pad_x = 12.0;
	center.radius = (double)cfg->chip_radius;
	center.has_bg = cfg->bar_style == MS_BAR_FULLBAR;

	for (i = 0; i < lcnt; ++i)
		measure_pill(cr, fd, &left[i]);
	measure_pill(cr, fd, &center);
	for (i = 0; i < rcnt; ++i)
		measure_pill(cr, fd, &right[i]);

	lw = layout_row(left, lcnt, ms + pad_in, gap) + pad_in * 2.0;
	cw = center.w + pad_in * 2.0;
	rw = layout_row(right, rcnt, 0.0, gap) + pad_in * 2.0;

	/* 极窄窗口下优先隐藏左侧窗口标题，杜绝三岛相互重叠 */
	if (lcnt >= 3 && (cfg->module_flags & MS_MOD_WINDOW) &&
	    ms + lw + cw + rw + 20.0 > (double)w) {
		--lcnt;
		lw = layout_row(left, lcnt, ms + pad_in, gap) + pad_in * 2.0;
	}

	cx = ((double)w - cw) * 0.5;
	rx = (double)w - ms - rw;
	if (cx < ms + lw + 6.0)
		cx = ms + lw + 6.0;
	if (cx + cw + 6.0 > rx)
		cx = rx - cw - 6.0;

	center.x = cx + pad_in;
	layout_row(right, rcnt, rx + pad_in, gap);

	if (cfg->bar_style == MS_BAR_FULLBAR) {
		draw_glass_box(cr, ms, mt, (double)w - ms * 2.0, bh,
			       (double)cfg->island_radius, cfg, p);
	} else {
		draw_glass_box(cr, ms, mt, lw, bh,
			       (double)cfg->island_radius, cfg, p);
		draw_glass_box(cr, cx, mt, cw, bh,
			       (double)cfg->island_radius, cfg, p);
		draw_glass_box(cr, rx, mt, rw, bh,
			       (double)cfg->island_radius, cfg, p);
	}

	for (i = 0; i < lcnt; ++i)
		draw_pill(cr, fd, &left[i], cy, ch, p, pv->logo_surf);
	draw_pill(cr, fd, &center, cy, ch, p, NULL);
	for (i = 0; i < rcnt; ++i)
		draw_pill(cr, fd, &right[i], cy, ch, p, NULL);

	pango_font_description_free(fd);
}

static void on_canvas_draw(GtkDrawingArea *area, cairo_t *cr,
			   int width, int height, gpointer data)
{
	struct ms_preview *pv = data;

	(void)area;
	draw_rounded_rect(cr, 0.0, 0.0, (double)width, (double)height, 18.0);
	cairo_clip(cr);
	draw_wallpaper_bg(cr, pv, width, height);
	draw_preview_bar(cr, pv, width, height);
}

static gboolean on_pv_thumb_ready(gpointer data)
{
	struct pv_thumb_job *job = data;
	struct ms_preview *pv = job->guard->pv;

	if (g_atomic_int_get(&job->guard->alive) && pv &&
	    pv->req_seq == job->seq && job->pb) {
		g_clear_pointer(&pv->thumb_surf, cairo_surface_destroy);
		pv->thumb_surf = pixbuf_to_surface(job->pb);
		gtk_widget_queue_draw(pv->canvas);
	}
	if (job->pb)
		g_object_unref(job->pb);
	pv_guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer pv_thumb_worker(gpointer data)
{
	struct pv_thumb_job *job = data;

	if (g_atomic_int_get(&job->guard->alive))
		job->pb = ms_thumb_load_cached(job->path, PV_THUMB_W,
					       PV_THUMB_H, false);
	g_idle_add(on_pv_thumb_ready, job);
	return NULL;
}

static void on_preview_destroy(GtkWidget *widget, gpointer data)
{
	struct ms_preview *pv = data;

	(void)widget;
	if (pv->guard) {
		g_atomic_int_set(&pv->guard->alive, 0);
		pv->guard->pv = NULL;
		pv_guard_unref(pv->guard);
		pv->guard = NULL;
	}
	g_clear_pointer(&pv->thumb_surf, cairo_surface_destroy);
	g_clear_pointer(&pv->logo_surf, cairo_surface_destroy);
	g_free(pv);
}

static void append_swatch(GtkWidget *box, const char *name,
			  const char *css_cls, struct ms_rgb bg)
{
	char bg_hex[16];
	char *text;
	GtkWidget *lbl;

	ms_rgb_to_hex(bg, bg_hex, sizeof(bg_hex));
	text = g_strdup_printf("%s %s", name, bg_hex);
	lbl = gtk_label_new(text);
	gtk_widget_add_css_class(lbl, "ms-swatch");
	gtk_widget_add_css_class(lbl, css_cls);
	gtk_box_append(GTK_BOX(box), lbl);
	g_free(text);
}

static void refresh_swatches(struct ms_preview *pv)
{
	const struct ms_palette *p = &pv->pal;
	GtkWidget *child;
	char *meta;

	while ((child = gtk_widget_get_first_child(pv->swatch_box)))
		gtk_box_remove(GTK_BOX(pv->swatch_box), child);

	append_swatch(pv->swatch_box, "Primary", "ms-sw-pri", p->primary);
	append_swatch(pv->swatch_box, "Container", "ms-sw-pric",
		      p->primary_container);
	append_swatch(pv->swatch_box, "Secondary", "ms-sw-sec",
		      p->secondary_container);
	append_swatch(pv->swatch_box, "Tertiary", "ms-sw-ter",
		      p->tertiary_container);
	append_swatch(pv->swatch_box, "Surface", "ms-sw-surf",
		      p->surface_container_high);

	meta = g_strdup_printf(
		MS_TR("模式 %s   |   形态 %s   |   壁纸亮度 %.0f%%   |   "
		      "主色对比度 %.1f:1",
		      "Mode %s   |   Style %s   |   Luma %.0f%%   |   "
		      "Contrast %.1f:1"),
		p->dark ? ms_tr("深色 Dark", "Dark") :
			  ms_tr("浅色 Light", "Light"),
		pv->cfg.bar_style == MS_BAR_FULLBAR ?
		ms_tr("磨砂通栏", "Full Bar") :
		ms_tr("悬浮胶囊岛", "Islands"),
		pv->cfg.wall_luma * 100.0,
		ms_rgb_contrast_ratio(p->primary, p->on_primary));
	gtk_label_set_text(GTK_LABEL(pv->meta_label), meta);
	g_free(meta);
}

struct ms_preview *ms_preview_create(void)
{
	struct ms_preview *pv = g_new0(struct ms_preview, 1);

	pv->guard = g_new0(struct pv_guard, 1);
	pv->guard->refcnt = 1;
	pv->guard->alive = 1;
	pv->guard->pv = pv;
	pv->logo_surf = load_google_logo_surface();

	pv->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(pv->root, "ms-hero-card");

	pv->canvas = gtk_drawing_area_new();
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(pv->canvas), 116);
	gtk_widget_set_hexpand(pv->canvas, TRUE);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(pv->canvas),
				       on_canvas_draw, pv, NULL);

	pv->swatch_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_halign(pv->swatch_box, GTK_ALIGN_START);

	pv->meta_label = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(pv->meta_label), 0.0);
	gtk_widget_add_css_class(pv->meta_label, "ms-muted");

	gtk_box_append(GTK_BOX(pv->root), pv->canvas);
	gtk_box_append(GTK_BOX(pv->root), pv->swatch_box);
	gtk_box_append(GTK_BOX(pv->root), pv->meta_label);

	g_signal_connect(pv->root, "destroy",
			 G_CALLBACK(on_preview_destroy), pv);
	return pv;
}

void ms_preview_update(struct ms_preview *pv, const struct ms_config *cfg,
		       const struct ms_palette *pal)
{
	const char *prev_img;

	if (!pv || !cfg || !pal)
		return;
	pv->cfg = *cfg;
	pv->pal = *pal;
	prev_img = ms_config_active_preview(cfg);

	if (strcmp(pv->thumb_path, prev_img) != 0) {
		g_clear_pointer(&pv->thumb_surf, cairo_surface_destroy);
		snprintf(pv->thumb_path, sizeof(pv->thumb_path), "%s",
			 prev_img);
		++pv->req_seq;
		if (prev_img[0] != '\0' && pv->guard) {
			struct pv_thumb_job *job =
				g_new0(struct pv_thumb_job, 1);
			GThread *th;

			g_atomic_int_inc(&pv->guard->refcnt);
			job->guard = pv->guard;
			job->seq = pv->req_seq;
			snprintf(job->path, sizeof(job->path), "%s", prev_img);
			th = g_thread_new("ms-pv-thumb", pv_thumb_worker, job);
			g_thread_unref(th);
		}
	}

	refresh_swatches(pv);
	gtk_widget_queue_draw(pv->canvas);
}
