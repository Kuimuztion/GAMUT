/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * m3_widgets.c - Material 3 Expressive 原生 Cairo 自绘组件库
 *
 * 提供三类 Android 16/17 Expressive 标志性视觉控件：
 *   1. 动态波浪圆环进度指示器（Wavy Circular Progress Indicator）
 *   2. 动态波浪线性进度条（Wavy Linear Progress Indicator）
 *   3. 12 瓣花瓣/扇贝模拟时钟（Scalloped / Cookie Analog Clock）
 *
 * 所有组件均支持隐藏/非激活时自动注销帧回调与定时器，确保空闲零 CPU 唤醒。
 */
#include <cairo.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

#include "i18n.h"
#include "m3_widgets.h"

#ifndef M_PI
#define M_PI	3.14159265358979323846
#endif

static void set_rgb(cairo_t *cr, struct ms_rgb c, double a)
{
	cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, a);
}

/* ==================== 1. 动态波浪圆环进度指示器 ==================== */

struct ms_wavy_spinner {
	GtkWidget		*area;
	struct ms_palette	pal;
	double			progress;	/* < 0 表示不确定加载态 */
	double			phase;
	double			rot;
	gint64			last_us;
	guint			tick_id;
	bool			active;
};

static gboolean on_spinner_tick(GtkWidget *w, GdkFrameClock *clk,
				gpointer data)
{
	struct ms_wavy_spinner *sp = data;
	gint64 now = gdk_frame_clock_get_frame_time(clk);
	double dt;

	if (!sp->active) {
		sp->tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (sp->last_us == 0)
		dt = 0.016;
	else
		dt = (double)(now - sp->last_us) / 1000000.0;
	if (dt > 0.08)
		dt = 0.08;
	sp->last_us = now;

	sp->phase += dt * 7.5;
	sp->rot += dt * 2.1;
	if (sp->phase > 2.0 * M_PI * 100.0)
		sp->phase = fmod(sp->phase, 2.0 * M_PI);
	if (sp->rot > 2.0 * M_PI * 100.0)
		sp->rot = fmod(sp->rot, 2.0 * M_PI);
	gtk_widget_queue_draw(w);
	return G_SOURCE_CONTINUE;
}

static void draw_wavy_arc(cairo_t *cr, double cx, double cy, double r,
			  double a0, double sweep, double amp, double freq,
			  double phase)
{
	int steps;
	int i;

	if (sweep <= 0.01)
		return;
	steps = (int)(sweep * 36.0);
	if (steps < 24)
		steps = 24;
	if (steps > 240)
		steps = 240;

	for (i = 0; i <= steps; ++i) {
		double t = (double)i / (double)steps;
		double ang = a0 + sweep * t;
		/* 弧段两端柔顺收口，避免波峰截断产生毛刺 */
		double env = sin(t * M_PI);
		double rr = r + amp * env * sin(freq * ang - phase);
		double px = cx + rr * cos(ang);
		double py = cy + rr * sin(ang);

		if (i == 0)
			cairo_move_to(cr, px, py);
		else
			cairo_line_to(cr, px, py);
	}
	cairo_stroke(cr);
}

static void on_spinner_draw(GtkDrawingArea *area, cairo_t *cr,
			    int w, int h, gpointer data)
{
	struct ms_wavy_spinner *sp = data;
	double dim = (double)(w < h ? w : h);
	double cx = w * 0.5;
	double cy = h * 0.5;
	double stroke = dim * 0.095;
	double amp;
	double r;
	double start_a;
	double sweep;
	double gap = 0.20;

	(void)area;
	if (stroke < 2.6)
		stroke = 2.6;
	if (stroke > 5.5)
		stroke = 5.5;
	amp = stroke * 0.62;
	r = dim * 0.5 - stroke - amp - 1.5;
	if (r < 6.0)
		r = 6.0;

	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, stroke);

	if (sp->progress < 0.0) {
		double pulse = 0.5 + 0.5 * sin(sp->rot * 0.9);

		start_a = -M_PI * 0.5 + sp->rot;
		sweep = (0.28 + 0.44 * pulse) * 2.0 * M_PI;
	} else {
		double p = sp->progress;

		if (p < 0.0)
			p = 0.0;
		if (p > 1.0)
			p = 1.0;
		start_a = -M_PI * 0.5;
		sweep = p * 2.0 * M_PI;
	}

	/* 未完成平滑轨道（在进度弧段两端留出 M3 规范间隙） */
	set_rgb(cr, sp->pal.primary_container, sp->pal.dark ? 0.65 : 0.78);
	if (sweep < 2.0 * M_PI - gap * 2.0) {
		cairo_new_sub_path(cr);
		cairo_arc(cr, cx, cy, r,
			  start_a + sweep + gap,
			  start_a + 2.0 * M_PI - gap);
		cairo_stroke(cr);
	}

	/* 已完成动态流动波浪弧段 */
	set_rgb(cr, sp->pal.primary, 1.0);
	draw_wavy_arc(cr, cx, cy, r, start_a, sweep,
		      sp->active ? amp : amp * 0.45, 10.0, sp->phase);

	/* 确定进度且控件尺寸 >= 44px 时居中显示百分比 */
	if (sp->progress >= 0.0 && dim >= 44.0) {
		char buf[16];
		cairo_text_extents_t ext;
		int pct = (int)(sp->progress * 100.0 + 0.5);

		if (pct > 100)
			pct = 100;
		snprintf(buf, sizeof(buf), "%d%%", pct);
		cairo_select_font_face(cr, "Roboto", CAIRO_FONT_SLANT_NORMAL,
				       CAIRO_FONT_WEIGHT_BOLD);
		cairo_set_font_size(cr, dim * 0.22);
		cairo_text_extents(cr, buf, &ext);
		set_rgb(cr, sp->pal.on_surface, 0.92);
		cairo_move_to(cr, cx - ext.width * 0.5 - ext.x_bearing,
			      cy - ext.height * 0.5 - ext.y_bearing);
		cairo_show_text(cr, buf);
	}
}

static void on_spinner_destroy(GtkWidget *w, gpointer data)
{
	struct ms_wavy_spinner *sp = data;

	if (sp->tick_id) {
		gtk_widget_remove_tick_callback(w, sp->tick_id);
		sp->tick_id = 0;
	}
	g_free(sp);
}

struct ms_wavy_spinner *ms_wavy_spinner_new(int size_px,
					    const struct ms_palette *pal)
{
	struct ms_wavy_spinner *sp;

	if (!pal)
		return NULL;
	sp = g_new0(struct ms_wavy_spinner, 1);
	sp->pal = *pal;
	sp->progress = -1.0;
	sp->area = gtk_drawing_area_new();
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(sp->area),
					   size_px);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(sp->area),
					    size_px);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(sp->area),
				       on_spinner_draw, sp, NULL);
	g_signal_connect(sp->area, "destroy",
			 G_CALLBACK(on_spinner_destroy), sp);
	return sp;
}

GtkWidget *ms_wavy_spinner_widget(struct ms_wavy_spinner *sp)
{
	return sp ? sp->area : NULL;
}

void ms_wavy_spinner_set_progress(struct ms_wavy_spinner *sp, double progress)
{
	if (!sp)
		return;
	sp->progress = progress;
	if (sp->area)
		gtk_widget_queue_draw(sp->area);
}

void ms_wavy_spinner_set_active(struct ms_wavy_spinner *sp, bool active)
{
	if (!sp || !sp->area)
		return;
	if (sp->active == active)
		return;
	sp->active = active;
	if (active) {
		sp->last_us = 0;
		if (!sp->tick_id)
			sp->tick_id = gtk_widget_add_tick_callback(
				sp->area, on_spinner_tick, sp, NULL);
	} else if (sp->tick_id) {
		gtk_widget_remove_tick_callback(sp->area, sp->tick_id);
		sp->tick_id = 0;
	}
	gtk_widget_queue_draw(sp->area);
}

void ms_wavy_spinner_set_palette(struct ms_wavy_spinner *sp,
				 const struct ms_palette *pal)
{
	if (!sp || !pal)
		return;
	sp->pal = *pal;
	if (sp->area)
		gtk_widget_queue_draw(sp->area);
}

/* ==================== 2. 动态波浪线性进度条 ==================== */

struct ms_wavy_bar {
	GtkWidget		*area;
	struct ms_palette	pal;
	double			progress;
	double			phase;
	gint64			last_us;
	guint			tick_id;
	bool			active;
};

static gboolean on_bar_tick(GtkWidget *w, GdkFrameClock *clk, gpointer data)
{
	struct ms_wavy_bar *bar = data;
	gint64 now = gdk_frame_clock_get_frame_time(clk);
	double dt;

	if (!bar->active) {
		bar->tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	dt = bar->last_us ? (double)(now - bar->last_us) / 1000000.0 : 0.016;
	if (dt > 0.08)
		dt = 0.08;
	bar->last_us = now;
	bar->phase += dt * 8.0;
	if (bar->phase > 2.0 * M_PI * 100.0)
		bar->phase = fmod(bar->phase, 2.0 * M_PI);
	gtk_widget_queue_draw(w);
	return G_SOURCE_CONTINUE;
}

static void on_bar_draw(GtkDrawingArea *area, cairo_t *cr,
			int w, int h, gpointer data)
{
	struct ms_wavy_bar *bar = data;
	double cy = h * 0.5;
	double stroke = 4.0;
	double amp = (h >= 14) ? 3.2 : 2.2;
	double pad = 4.0;
	double span = (double)w - pad * 2.0;
	double x0;
	double x1;
	int steps;
	int i;

	(void)area;
	if (span <= 8.0)
		return;
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, stroke);

	if (bar->progress < 0.0) {
		double pos = fmod(bar->phase * 0.14, 1.35) - 0.35;
		double seg = 0.36;

		x0 = pad + (pos < 0.0 ? 0.0 : pos) * span;
		x1 = pad + ((pos + seg) > 1.0 ? 1.0 : (pos + seg)) * span;
	} else {
		double p = bar->progress;

		if (p < 0.0)
			p = 0.0;
		if (p > 1.0)
			p = 1.0;
		x0 = pad;
		x1 = pad + p * span;
	}

	/* 未完成轨道与末端圆点 */
	set_rgb(cr, bar->pal.primary_container, bar->pal.dark ? 0.65 : 0.80);
	if (x0 > pad + 6.0) {
		cairo_move_to(cr, pad, cy);
		cairo_line_to(cr, x0 - 6.0, cy);
		cairo_stroke(cr);
	}
	if (x1 + 6.0 < pad + span) {
		cairo_move_to(cr, x1 + 6.0, cy);
		cairo_line_to(cr, pad + span, cy);
		cairo_stroke(cr);
	}
	set_rgb(cr, bar->pal.primary, 0.85);
	cairo_arc(cr, pad + span, cy, 2.2, 0, 2.0 * M_PI);
	cairo_fill(cr);

	/* 已完成正弦波浪段 */
	if (x1 - x0 < 2.0)
		return;
	steps = (int)((x1 - x0) / 2.0);
	if (steps < 12)
		steps = 12;
	set_rgb(cr, bar->pal.primary, 1.0);
	for (i = 0; i <= steps; ++i) {
		double t = (double)i / (double)steps;
		double px = x0 + (x1 - x0) * t;
		double py = cy + amp * sin(px * 0.28 - bar->phase);

		if (i == 0)
			cairo_move_to(cr, px, py);
		else
			cairo_line_to(cr, px, py);
	}
	cairo_stroke(cr);
}

static void on_bar_destroy(GtkWidget *w, gpointer data)
{
	struct ms_wavy_bar *bar = data;

	if (bar->tick_id) {
		gtk_widget_remove_tick_callback(w, bar->tick_id);
		bar->tick_id = 0;
	}
	g_free(bar);
}

struct ms_wavy_bar *ms_wavy_bar_new(int height_px,
				    const struct ms_palette *pal)
{
	struct ms_wavy_bar *bar;

	if (!pal)
		return NULL;
	bar = g_new0(struct ms_wavy_bar, 1);
	bar->pal = *pal;
	bar->progress = 0.0;
	bar->area = gtk_drawing_area_new();
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(bar->area),
					    height_px);
	gtk_widget_set_hexpand(bar->area, TRUE);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(bar->area),
				       on_bar_draw, bar, NULL);
	g_signal_connect(bar->area, "destroy",
			 G_CALLBACK(on_bar_destroy), bar);
	return bar;
}

GtkWidget *ms_wavy_bar_widget(struct ms_wavy_bar *bar)
{
	return bar ? bar->area : NULL;
}

void ms_wavy_bar_set_progress(struct ms_wavy_bar *bar, double progress)
{
	if (!bar)
		return;
	bar->progress = progress;
	if (bar->area)
		gtk_widget_queue_draw(bar->area);
}

void ms_wavy_bar_set_active(struct ms_wavy_bar *bar, bool active)
{
	if (!bar || !bar->area)
		return;
	if (bar->active == active)
		return;
	bar->active = active;
	if (active) {
		bar->last_us = 0;
		if (!bar->tick_id)
			bar->tick_id = gtk_widget_add_tick_callback(
				bar->area, on_bar_tick, bar, NULL);
	} else if (bar->tick_id) {
		gtk_widget_remove_tick_callback(bar->area, bar->tick_id);
		bar->tick_id = 0;
	}
	gtk_widget_queue_draw(bar->area);
}

void ms_wavy_bar_set_palette(struct ms_wavy_bar *bar,
			     const struct ms_palette *pal)
{
	if (!bar || !pal)
		return;
	bar->pal = *pal;
	if (bar->area)
		gtk_widget_queue_draw(bar->area);
}

/* ==================== 3. 12 瓣花瓣/扇贝模拟时钟 ==================== */

struct ms_flower_clock {
	GtkWidget		*area;
	struct ms_palette	pal;
	guint			timer_id;
	bool			active;
};

static void draw_scalloped_path(cairo_t *cr, double cx, double cy,
				double r, int petals, double depth)
{
	const int segs = 240;
	int i;

	cairo_new_path(cr);
	for (i = 0; i <= segs; ++i) {
		double ang = (double)i / (double)segs * 2.0 * M_PI;
		double rr = r * (1.0 + depth * cos((double)petals * ang));
		double px = cx + rr * cos(ang);
		double py = cy + rr * sin(ang);

		if (i == 0)
			cairo_move_to(cr, px, py);
		else
			cairo_line_to(cr, px, py);
	}
	cairo_close_path(cr);
}

static void draw_clock_date_label(cairo_t *cr, const struct tm *lt,
				  double cx, double cy, double r,
				  const struct ms_palette *pal)
{
	static const char *const en_wday[7] = {
		"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
	};
	char buf[24];
	cairo_text_extents_t ext;
	double ang = -M_PI * 0.72;
	double dist = r * 0.67;

	snprintf(buf, sizeof(buf), "%s %d", en_wday[lt->tm_wday % 7],
		 lt->tm_mday);
	cairo_save(cr);
	cairo_translate(cr, cx + dist * cos(ang), cy + dist * sin(ang));
	cairo_rotate(cr, ang + M_PI * 0.5);
	cairo_select_font_face(cr, "Roboto", CAIRO_FONT_SLANT_NORMAL,
			       CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, r * 0.175);
	cairo_text_extents(cr, buf, &ext);
	set_rgb(cr, pal->on_surface, 0.88);
	cairo_move_to(cr, -ext.width * 0.5 - ext.x_bearing,
		      -ext.height * 0.5 - ext.y_bearing);
	cairo_show_text(cr, buf);
	cairo_restore(cr);
}

static void on_clock_draw(GtkDrawingArea *area, cairo_t *cr,
			  int w, int h, gpointer data)
{
	struct ms_flower_clock *clk = data;
	time_t now = time(NULL);
	struct tm lt;
	double dim = (double)(w < h ? w : h);
	double cx = w * 0.5;
	double cy = h * 0.5;
	double r = dim * 0.44;
	double hr_a;
	double min_a;
	double sec_a;
	double sec_r;
	double hand_w = r * 0.175;

	(void)area;
	localtime_r(&now, &lt);

	/* 12 瓣柔和波浪花瓣底盘 */
	draw_scalloped_path(cr, cx, cy, r, 12, 0.048);
	set_rgb(cr, clk->pal.surface_container_high, 1.0);
	cairo_fill_preserve(cr);
	set_rgb(cr, clk->pal.outline_variant, 0.72);
	cairo_set_line_width(cr, 1.2);
	cairo_stroke(cr);

	/* 左上角斜贴日期（复刻 Pixel 表盘 "Thu 3" 风格） */
	draw_clock_date_label(cr, &lt, cx, cy, r, &clk->pal);

	hr_a = ((double)(lt.tm_hour % 12) + (double)lt.tm_min / 60.0) /
	       12.0 * 2.0 * M_PI - M_PI * 0.5;
	min_a = ((double)lt.tm_min + (double)lt.tm_sec / 60.0) /
		60.0 * 2.0 * M_PI - M_PI * 0.5;
	sec_a = (double)lt.tm_sec / 60.0 * 2.0 * M_PI - M_PI * 0.5;

	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_width(cr, hand_w);

	/* 粗圆角胶囊时针（较短，使用次强调色） */
	set_rgb(cr, clk->pal.secondary, clk->pal.dark ? 0.72 : 0.78);
	cairo_move_to(cr, cx, cy);
	cairo_line_to(cr, cx + r * 0.44 * cos(hr_a),
		      cy + r * 0.44 * sin(hr_a));
	cairo_stroke(cr);

	/* 粗圆角胶囊分针（较长，使用主强调色） */
	set_rgb(cr, clk->pal.primary, 1.0);
	cairo_move_to(cr, cx, cy);
	cairo_line_to(cr, cx + r * 0.66 * cos(min_a),
		      cy + r * 0.66 * sin(min_a));
	cairo_stroke(cr);

	/* 独立圆点秒针（使用第三强调色，复刻图 3 边缘小圆点） */
	sec_r = r * 0.72;
	set_rgb(cr, clk->pal.tertiary, 1.0);
	cairo_arc(cr, cx + sec_r * cos(sec_a), cy + sec_r * sin(sec_a),
		  r * 0.095, 0, 2.0 * M_PI);
	cairo_fill(cr);
}

static gboolean on_clock_tick(gpointer data)
{
	struct ms_flower_clock *clk = data;

	if (!clk->active) {
		clk->timer_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (clk->area)
		gtk_widget_queue_draw(clk->area);
	return G_SOURCE_CONTINUE;
}

static void on_clock_destroy(GtkWidget *w, gpointer data)
{
	struct ms_flower_clock *clk = data;

	(void)w;
	if (clk->timer_id) {
		g_source_remove(clk->timer_id);
		clk->timer_id = 0;
	}
	g_free(clk);
}

struct ms_flower_clock *ms_flower_clock_new(int size_px,
					    const struct ms_palette *pal)
{
	struct ms_flower_clock *clk;

	if (!pal)
		return NULL;
	clk = g_new0(struct ms_flower_clock, 1);
	clk->pal = *pal;
	clk->area = gtk_drawing_area_new();
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(clk->area),
					   size_px);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(clk->area),
					    size_px);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(clk->area),
				       on_clock_draw, clk, NULL);
	g_signal_connect(clk->area, "destroy",
			 G_CALLBACK(on_clock_destroy), clk);
	return clk;
}

GtkWidget *ms_flower_clock_widget(struct ms_flower_clock *clk)
{
	return clk ? clk->area : NULL;
}

void ms_flower_clock_set_active(struct ms_flower_clock *clk, bool active)
{
	if (!clk || !clk->area)
		return;
	clk->active = active;
	if (active) {
		if (!clk->timer_id)
			clk->timer_id = g_timeout_add_seconds(
				1, on_clock_tick, clk);
		gtk_widget_queue_draw(clk->area);
	} else if (clk->timer_id) {
		g_source_remove(clk->timer_id);
		clk->timer_id = 0;
	}
}

void ms_flower_clock_set_palette(struct ms_flower_clock *clk,
				 const struct ms_palette *pal)
{
	if (!clk || !pal)
		return;
	clk->pal = *pal;
	if (clk->area)
		gtk_widget_queue_draw(clk->area);
}
