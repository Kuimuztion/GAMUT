/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * screenshot.c - 静默全屏截屏、冻结框选覆盖层与 Material 3 截屏提示气泡
 *
 * 交互与并发设计：
 *   - 框选截屏先在打开任何 GTK 窗口前完成 screencopy 抓取，再将冻结帧绘于
 *     Layer-Shell OVERLAY 全屏画布上，避免自身遮罩污染截图并定格动态菜单。
 *   - 仅当存在先前框选实例时发送 SIGTERM 取消，防止连按快捷键叠出双层遮罩。
 *   - 提示气泡通过空 Cairo 输入区域实现完全点击穿透，不干扰用户后续操作。
 */
#include <cairo.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "i18n.h"
#include "palette.h"
#include "screenshot.h"
#include "shot_core.h"

#define SHOT_REGION_APP_ID	MS_APP_ID ".screenshot"
#define SHOT_TOAST_APP_ID	MS_APP_ID ".shot-toast"
#define SHOT_TOAST_DEFAULT_MS	3000U

/* 冻结框选全屏覆盖层的绘制与鼠标拖拽状态（仅主线程访问） */
struct region_ctx {
	struct ms_shot_image	frame;
	cairo_surface_t		*bg_surf;
	struct ms_palette	pal;
	int			notify_sec;
	int			top_margin;
	GtkWidget		*win;
	GtkWidget		*area;
	GApplication		*app;
	guint			sig_term;
	bool			dragging;
	bool			has_sel;
	bool			accepted;
	double			x0;
	double			y0;
	double			x1;
	double			y1;
	struct ms_shot_rect	crop;
};

/* 截屏完成后在屏幕右上角短暂浮现的点击穿透提示气泡状态 */
struct toast_ctx {
	const char		*title;
	const char		*detail;
	struct ms_palette	pal;
	GtkWidget		*win;
	GApplication		*app;
	guint			timer_id;
	guint			timeout_ms;
	int			top_margin;
	bool			input_cleared;
};

static char *region_pid_path(void)
{
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, NULL);
	char *path = g_build_filename(dir, "screenshot-region.pid", NULL);

	g_mkdir_with_parents(dir, 0755);
	g_free(dir);
	return path;
}

/* 若已有冻结框选覆盖层在运行则发送 SIGTERM 取消，防止双实例叠加 */
static bool try_cancel_existing_region(void)
{
	char *pfile = region_pid_path();
	char *txt = NULL;
	char cmd_path[64];
	char *cmd = NULL;
	gsize len = 0;
	long pid = 0;
	bool closed = false;

	if (g_file_get_contents(pfile, &txt, NULL, NULL)) {
		pid = strtol(txt, NULL, 10);
		g_free(txt);
	}
	if (pid > 1 && kill((pid_t)pid, 0) == 0) {
		snprintf(cmd_path, sizeof(cmd_path), "/proc/%ld/cmdline", pid);
		if (g_file_get_contents(cmd_path, &cmd, &len, NULL)) {
			gsize i;

			for (i = 0; i + 1 < len; ++i) {
				if (cmd[i] == '\0')
					cmd[i] = ' ';
			}
			if (strstr(cmd, "--screenshot-region") != NULL) {
				kill((pid_t)pid, SIGTERM);
				unlink(pfile);
				closed = true;
			}
			g_free(cmd);
		}
	}
	g_free(pfile);
	return closed;
}

static void save_region_pid(void)
{
	char *pfile = region_pid_path();
	char buf[32];

	snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	g_file_set_contents(pfile, buf, -1, NULL);
	g_free(pfile);
}

static void remove_region_pid(void)
{
	char *pfile = region_pid_path();

	unlink(pfile);
	g_free(pfile);
}

static void load_active_palette(struct ms_palette *pal, int *notify_sec_out,
				int *top_margin_out)
{
	struct ms_config cfg;

	ms_config_defaults(&cfg);
	ms_config_load(&cfg);
	ms_i18n_set_lang(cfg.ui_lang);
	ms_palette_generate(&cfg, pal);
	if (notify_sec_out)
		*notify_sec_out = cfg.notify_timeout_sec;
	if (top_margin_out)
		*top_margin_out = cfg.bar_height + cfg.margin_top + 10;
}

static GdkMonitor *find_gdk_monitor(const char *output_name)
{
	GdkDisplay *disp;
	GListModel *mons;
	guint i;
	guint n;

	if (!output_name || output_name[0] == '\0')
		return NULL;
	disp = gdk_display_get_default();
	if (!disp)
		return NULL;
	mons = gdk_display_get_monitors(disp);
	if (!mons)
		return NULL;

	n = g_list_model_get_n_items(mons);
	for (i = 0; i < n; ++i) {
		GdkMonitor *m = g_list_model_get_item(mons, i);
		const char *conn = m ? gdk_monitor_get_connector(m) : NULL;

		if (conn && strcmp(conn, output_name) == 0)
			return m;
		if (m)
			g_object_unref(m);
	}
	return NULL;
}

static void cairo_round_rect(cairo_t *cr, double x, double y,
			     double w, double h, double r)
{
	double rr = r;

	if (rr > w * 0.5)
		rr = w * 0.5;
	if (rr > h * 0.5)
		rr = h * 0.5;
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - rr, y + rr, rr, -M_PI * 0.5, 0.0);
	cairo_arc(cr, x + w - rr, y + h - rr, rr, 0.0, M_PI * 0.5);
	cairo_arc(cr, x + rr, y + h - rr, rr, M_PI * 0.5, M_PI);
	cairo_arc(cr, x + rr, y + rr, rr, M_PI, M_PI * 1.5);
	cairo_close_path(cr);
}

/* 使用 PangoCairo 排版以完整支持 Roboto + 中文 Noto Sans CJK 回退 */
static PangoLayout *make_text_layout(cairo_t *cr, const char *text,
				     const char *font_str,
				     int *out_w, int *out_h)
{
	PangoLayout *ly = pango_cairo_create_layout(cr);
	PangoFontDescription *fd = pango_font_description_from_string(font_str);

	pango_layout_set_font_description(ly, fd);
	pango_font_description_free(fd);
	pango_layout_set_text(ly, text, -1);
	pango_layout_get_pixel_size(ly, out_w, out_h);
	return ly;
}

/* ---------- 1. 鼠标完全穿透的 Material 3 截屏保存提示胶囊 ---------- */

static void apply_empty_input_region(GtkWidget *win)
{
	GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
	cairo_region_t *empty;

	if (!surf)
		return;
	empty = cairo_region_create();
	gdk_surface_set_input_region(surf, empty);
	cairo_region_destroy(empty);
}

static void on_toast_realize(GtkWidget *win, gpointer data)
{
	(void)data;
	apply_empty_input_region(win);
}

static void on_toast_map(GtkWidget *win, gpointer data)
{
	(void)data;
	apply_empty_input_region(win);
}

static gboolean on_toast_timeout(gpointer data)
{
	struct toast_ctx *tc = data;

	tc->timer_id = 0;
	if (tc->win)
		gtk_window_close(GTK_WINDOW(tc->win));
	if (tc->app)
		g_application_quit(tc->app);
	return G_SOURCE_REMOVE;
}

static void on_toast_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h,
			  gpointer data)
{
	struct toast_ctx *tc = data;
	struct ms_rgb bg = tc->pal.surface_container_high;
	struct ms_rgb pri = tc->pal.primary;
	struct ms_rgb on_pri = tc->pal.on_primary;
	struct ms_rgb fg = tc->pal.on_surface;
	struct ms_rgb sub = tc->pal.on_surface_variant;
	struct ms_rgb bd = tc->pal.outline_variant;
	PangoLayout *ly_t;
	PangoLayout *ly_d;
	int tw = 0;
	int th = 0;
	int dw = 0;
	int dh = 0;
	double cy = (double)h * 0.5;

	(void)area;
	if (!tc->input_cleared && tc->win) {
		apply_empty_input_region(tc->win);
		tc->input_cleared = true;
	}
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	cairo_round_rect(cr, 2.0, 2.0, (double)w - 4.0, (double)h - 4.0,
			 (double)h * 0.5);
	cairo_set_source_rgba(cr, bg.r / 255.0, bg.g / 255.0,
			      bg.b / 255.0, 0.94);
	cairo_fill_preserve(cr);
	cairo_set_source_rgba(cr, bd.r / 255.0, bd.g / 255.0,
			      bd.b / 255.0, 0.72);
	cairo_set_line_width(cr, 1.2);
	cairo_stroke(cr);

	/* 左侧圆形主色徽标 + 对勾 */
	cairo_arc(cr, 28.0, cy, 14.0, 0.0, 2.0 * M_PI);
	cairo_set_source_rgb(cr, pri.r / 255.0, pri.g / 255.0, pri.b / 255.0);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, on_pri.r / 255.0, on_pri.g / 255.0,
			     on_pri.b / 255.0);
	cairo_set_line_width(cr, 2.2);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_move_to(cr, 22.8, cy + 0.5);
	cairo_line_to(cr, 26.6, cy + 4.3);
	cairo_line_to(cr, 33.6, cy - 3.6);
	cairo_stroke(cr);

	ly_t = make_text_layout(cr, tc->title,
				"Roboto, Noto Sans CJK SC Bold 10", &tw, &th);
	ly_d = make_text_layout(cr, tc->detail,
				"Roboto, Noto Sans CJK SC 8.5", &dw, &dh);
	cairo_set_source_rgb(cr, fg.r / 255.0, fg.g / 255.0, fg.b / 255.0);
	cairo_move_to(cr, 52.0, cy - (double)(th + dh + 2) * 0.5);
	pango_cairo_show_layout(cr, ly_t);

	cairo_set_source_rgb(cr, sub.r / 255.0, sub.g / 255.0, sub.b / 255.0);
	cairo_move_to(cr, 52.0, cy - (double)(th + dh + 2) * 0.5 + th + 2.0);
	pango_cairo_show_layout(cr, ly_d);

	g_object_unref(ly_t);
	g_object_unref(ly_d);
}

static void on_toast_activate(GApplication *app, gpointer data)
{
	struct toast_ctx *tc = data;
	GtkWidget *win;
	GtkWidget *area;
	GtkCssProvider *css;

	tc->app = app;
	win = gtk_application_window_new(GTK_APPLICATION(app));
	tc->win = win;
	gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
	gtk_widget_set_can_target(win, FALSE);
	gtk_widget_set_focusable(win, FALSE);

	css = gtk_css_provider_new();
	gtk_css_provider_load_from_string(
		css, "window { background: transparent; box-shadow: none; }");
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	g_object_unref(css);

	gtk_layer_init_for_window(GTK_WINDOW(win));
	gtk_layer_set_namespace(GTK_WINDOW(win), "material-shell-toast");
	gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
	gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
	gtk_layer_set_keyboard_mode(GTK_WINDOW(win),
				    GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
	gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP,
			     tc->top_margin > 0 ? tc->top_margin : 54);
	gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, 18);

	area = gtk_drawing_area_new();
	gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(area), 348);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area), 56);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), on_toast_draw,
				       tc, NULL);
	gtk_widget_set_can_target(area, FALSE);
	gtk_window_set_child(GTK_WINDOW(win), area);

	g_signal_connect(win, "realize", G_CALLBACK(on_toast_realize), NULL);
	g_signal_connect(win, "map", G_CALLBACK(on_toast_map), NULL);
	gtk_window_present(GTK_WINDOW(win));

	tc->timer_id = g_timeout_add(
		tc->timeout_ms > 0 ? tc->timeout_ms : SHOT_TOAST_DEFAULT_MS,
		on_toast_timeout, tc);
}

static void show_passthrough_toast(const char *title, const char *detail,
				   const struct ms_palette *pal,
				   int notify_sec, int top_margin)
{
	struct toast_ctx tc;
	GtkApplication *app;
	static char arg0[] = "material-shell";
	char *argv_fake[] = { arg0, NULL };

	if (notify_sec == 0)
		return;
	memset(&tc, 0, sizeof(tc));
	tc.title = title;
	tc.detail = detail;
	tc.pal = *pal;
	tc.top_margin = top_margin;
	tc.timeout_ms = notify_sec > 0 ? (guint)notify_sec * 1000U :
					 SHOT_TOAST_DEFAULT_MS;

	app = gtk_application_new(SHOT_TOAST_APP_ID,
				  G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_toast_activate), &tc);
	g_application_run(G_APPLICATION(app), 1, argv_fake);
	if (tc.timer_id > 0)
		g_source_remove(tc.timer_id);
	g_object_unref(app);
}

/* ---------- 2. 冻结画面区域框选覆盖层（先捕获后展示） ---------- */

static void draw_frozen_surface(cairo_t *cr, struct region_ctx *rc,
				int area_w, int area_h)
{
	double sx = (double)area_w / (double)rc->frame.width;
	double sy = (double)area_h / (double)rc->frame.height;
	cairo_pattern_t *pat;

	cairo_save(cr);
	cairo_scale(cr, sx, sy);
	cairo_set_source_surface(cr, rc->bg_surf, 0.0, 0.0);
	pat = cairo_get_source(cr);
	if (fabs(sx - 1.0) < 0.001 && fabs(sy - 1.0) < 0.001)
		cairo_pattern_set_filter(pat, CAIRO_FILTER_NEAREST);
	else
		cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
	cairo_paint(cr);
	cairo_restore(cr);
}

static void draw_hint_pill(cairo_t *cr, const struct region_ctx *rc,
			   int area_w)
{
	const char *msg = ms_tr(
		"拖拽框选 · 松开自动保存 · 右键/Esc 取消",
		"Drag to select · Release to save · Right-click/Esc cancel");
	PangoLayout *ly;
	int tw = 0;
	int th = 0;
	double pw;
	double ph = 36.0;
	double px;
	double py = 20.0;
	struct ms_rgb bg = rc->pal.surface_container_high;
	struct ms_rgb fg = rc->pal.on_surface;
	struct ms_rgb bd = rc->pal.outline_variant;

	ly = make_text_layout(cr, msg, "Roboto, Noto Sans CJK SC Bold 10",
			      &tw, &th);
	pw = (double)tw + 32.0;
	px = ((double)area_w - pw) * 0.5;

	cairo_round_rect(cr, px, py, pw, ph, ph * 0.5);
	cairo_set_source_rgba(cr, bg.r / 255.0, bg.g / 255.0,
			      bg.b / 255.0, 0.90);
	cairo_fill_preserve(cr);
	cairo_set_source_rgba(cr, bd.r / 255.0, bd.g / 255.0,
			      bd.b / 255.0, 0.75);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	cairo_set_source_rgb(cr, fg.r / 255.0, fg.g / 255.0, fg.b / 255.0);
	cairo_move_to(cr, px + 16.0, py + (ph - (double)th) * 0.5);
	pango_cairo_show_layout(cr, ly);
	g_object_unref(ly);
}

static void draw_size_badge(cairo_t *cr, const struct region_ctx *rc,
			    double rx, double ry, int px_w, int px_h)
{
	char txt[48];
	PangoLayout *ly;
	int tw = 0;
	int th = 0;
	double bw;
	double bh = 26.0;
	double bx = rx;
	double by = ry - bh - 8.0;
	struct ms_rgb bg = rc->pal.primary;
	struct ms_rgb fg = rc->pal.on_primary;

	snprintf(txt, sizeof(txt), "%d × %d", px_w, px_h);
	ly = make_text_layout(cr, txt, "Roboto Bold 9.5", &tw, &th);
	bw = (double)tw + 18.0;
	if (by < 8.0)
		by = ry + 8.0;
	if (bx < 8.0)
		bx = 8.0;

	cairo_round_rect(cr, bx, by, bw, bh, bh * 0.5);
	cairo_set_source_rgba(cr, bg.r / 255.0, bg.g / 255.0,
			      bg.b / 255.0, 0.94);
	cairo_fill(cr);

	cairo_set_source_rgb(cr, fg.r / 255.0, fg.g / 255.0, fg.b / 255.0);
	cairo_move_to(cr, bx + 9.0, by + (bh - (double)th) * 0.5);
	pango_cairo_show_layout(cr, ly);
	g_object_unref(ly);
}

static void draw_selection_box(cairo_t *cr, struct region_ctx *rc,
			       int area_w, int area_h)
{
	double rx = rc->x0 < rc->x1 ? rc->x0 : rc->x1;
	double ry = rc->y0 < rc->y1 ? rc->y0 : rc->y1;
	double rw = fabs(rc->x1 - rc->x0);
	double rh = fabs(rc->y1 - rc->y0);
	struct ms_rgb pri = rc->pal.primary;
	int px_w;
	int px_h;

	if (rw < 1.0 || rh < 1.0)
		return;

	/* 选区内恢复原始冻结帧 100% 清晰亮度 */
	cairo_save(cr);
	cairo_rectangle(cr, rx, ry, rw, rh);
	cairo_clip(cr);
	draw_frozen_surface(cr, rc, area_w, area_h);
	cairo_restore(cr);

	/* 柔和内白线 + Material 3 主色外框 */
	cairo_rectangle(cr, rx + 1.0, ry + 1.0,
			rw > 2.0 ? rw - 2.0 : rw,
			rh > 2.0 ? rh - 2.0 : rh);
	cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.65);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	cairo_rectangle(cr, rx, ry, rw, rh);
	cairo_set_source_rgb(cr, pri.r / 255.0, pri.g / 255.0, pri.b / 255.0);
	cairo_set_line_width(cr, 2.0);
	cairo_stroke(cr);

	px_w = (int)lround(rw * (double)rc->frame.width / (double)area_w);
	px_h = (int)lround(rh * (double)rc->frame.height / (double)area_h);
	if (px_w > 0 && px_h > 0)
		draw_size_badge(cr, rc, rx, ry, px_w, px_h);
}

static void on_overlay_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h,
			    gpointer data)
{
	struct region_ctx *rc = data;

	(void)area;
	if (!rc->bg_surf || w <= 0 || h <= 0)
		return;

	draw_frozen_surface(cr, rc, w, h);

	/* 半透明暗色蒙版，突出未选与选中区域对比 */
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.36);
	cairo_paint(cr);

	if (rc->has_sel)
		draw_selection_box(cr, rc, w, h);
	else
		draw_hint_pill(cr, rc, w);
}

static void finish_overlay(struct region_ctx *rc)
{
	if (rc->win)
		gtk_window_close(GTK_WINDOW(rc->win));
	if (rc->app)
		g_application_quit(rc->app);
}

static void on_drag_begin(GtkGestureDrag *g, double sx, double sy,
			  gpointer data)
{
	struct region_ctx *rc = data;

	(void)g;
	rc->dragging = true;
	rc->has_sel = true;
	rc->x0 = sx;
	rc->y0 = sy;
	rc->x1 = sx;
	rc->y1 = sy;
	gtk_widget_queue_draw(rc->area);
}

static void on_drag_update(GtkGestureDrag *g, double ox, double oy,
			   gpointer data)
{
	struct region_ctx *rc = data;

	(void)g;
	if (!rc->dragging)
		return;
	rc->x1 = rc->x0 + ox;
	rc->y1 = rc->y0 + oy;
	gtk_widget_queue_draw(rc->area);
}

static void on_drag_end(GtkGestureDrag *g, double ox, double oy, gpointer data)
{
	struct region_ctx *rc = data;
	struct ms_shot_drag drag;

	(void)g;
	if (!rc->dragging)
		return;
	rc->dragging = false;
	rc->x1 = rc->x0 + ox;
	rc->y1 = rc->y0 + oy;

	drag.x0 = rc->x0;
	drag.y0 = rc->y0;
	drag.x1 = rc->x1;
	drag.y1 = rc->y1;
	drag.area_w = (double)gtk_widget_get_width(rc->area);
	drag.area_h = (double)gtk_widget_get_height(rc->area);

	if (ms_shot_calc_crop(&drag, rc->frame.width, rc->frame.height,
			      &rc->crop)) {
		rc->accepted = true;
		finish_overlay(rc);
		return;
	}
	rc->has_sel = false;
	gtk_widget_queue_draw(rc->area);
}

static void on_right_click(GtkGestureClick *g, int n_press, double x,
			   double y, gpointer data)
{
	struct region_ctx *rc = data;

	(void)g;
	(void)n_press;
	(void)x;
	(void)y;
	rc->accepted = false;
	finish_overlay(rc);
}

static gboolean on_overlay_key(GtkEventControllerKey *ctrl, guint keyval,
			       guint keycode, GdkModifierType state,
			       gpointer data)
{
	struct region_ctx *rc = data;

	(void)ctrl;
	(void)keycode;
	(void)state;
	if (keyval == GDK_KEY_Escape) {
		rc->accepted = false;
		finish_overlay(rc);
		return TRUE;
	}
	if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter ||
	    keyval == GDK_KEY_space) {
		rc->crop.x = 0;
		rc->crop.y = 0;
		rc->crop.w = rc->frame.width;
		rc->crop.h = rc->frame.height;
		rc->accepted = true;
		finish_overlay(rc);
		return TRUE;
	}
	return FALSE;
}

static gboolean on_overlay_sigterm(gpointer data)
{
	struct region_ctx *rc = data;

	rc->accepted = false;
	finish_overlay(rc);
	return G_SOURCE_REMOVE;
}

/*
 * on_region_activate - 构建绑定到原屏幕的 Layer-Shell OVERLAY 冻结框选窗口
 *
 * 独占键盘输入以捕获 Esc 取消，exclusive_zone=-1 确保铺满包含顶栏/Dock 的
 * 整块显示器；绑定捕获源显示器 monitor 防止多屏下框选画布错位。
 */
static void on_region_activate(GApplication *app, gpointer data)
{
	struct region_ctx *rc = data;
	GtkWidget *win;
	GtkWidget *area;
	GtkCssProvider *css;
	GdkMonitor *mon;
	GdkCursor *cur;
	GtkGesture *drag;
	GtkGesture *rclick;
	GtkEventController *key;

	rc->app = app;
	win = gtk_application_window_new(GTK_APPLICATION(app));
	rc->win = win;
	gtk_window_set_decorated(GTK_WINDOW(win), FALSE);

	css = gtk_css_provider_new();
	gtk_css_provider_load_from_string(
		css,
		"window { background: transparent; border: none; "
		"box-shadow: none; margin: 0; padding: 0; }");
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	g_object_unref(css);

	gtk_layer_init_for_window(GTK_WINDOW(win));
	gtk_layer_set_namespace(GTK_WINDOW(win), "material-shell-screenshot");
	gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
	gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
	gtk_layer_set_keyboard_mode(GTK_WINDOW(win),
				    GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM,
			     TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT,
			     TRUE);

	mon = find_gdk_monitor(rc->frame.output_name);
	if (mon) {
		gtk_layer_set_monitor(GTK_WINDOW(win), mon);
		g_object_unref(mon);
	}

	area = gtk_drawing_area_new();
	rc->area = area;
	gtk_widget_set_hexpand(area, TRUE);
	gtk_widget_set_vexpand(area, TRUE);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area),
				       on_overlay_draw, rc, NULL);
	cur = gdk_cursor_new_from_name("crosshair", NULL);
	if (cur) {
		gtk_widget_set_cursor(area, cur);
		g_object_unref(cur);
	}

	drag = gtk_gesture_drag_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 1);
	g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), rc);
	g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), rc);
	g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), rc);
	gtk_widget_add_controller(area, GTK_EVENT_CONTROLLER(drag));

	rclick = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rclick), 3);
	g_signal_connect(rclick, "pressed", G_CALLBACK(on_right_click), rc);
	gtk_widget_add_controller(area, GTK_EVENT_CONTROLLER(rclick));

	key = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_overlay_key), rc);
	gtk_widget_add_controller(win, key);

	gtk_window_set_child(GTK_WINDOW(win), area);
	gtk_window_present(GTK_WINDOW(win));
}

static int finalize_shot_output(const struct ms_shot_image *img,
				const struct ms_screenshot_opts *opts,
				const char *toast_title,
				const struct ms_palette *pal,
				int notify_sec, int top_margin)
{
	char path[MS_PATH_MAX];
	char detail[128];
	const char *base;
	int ret;

	if (opts && opts->out_path && opts->out_path[0] != '\0') {
		snprintf(path, sizeof(path), "%s", opts->out_path);
	} else {
		ret = ms_shot_make_path(NULL, path, sizeof(path));
		if (ret != 0)
			return ret;
	}
	ret = ms_shot_save_png(img, path);
	if (ret != 0)
		return ret;
	if (!opts || !opts->no_copy)
		ms_shot_copy_clipboard(path);

	if ((!opts || !opts->no_toast) && notify_sec != 0) {
		base = strrchr(path, '/');
		base = base ? base + 1 : path;
		snprintf(detail, sizeof(detail), "%d×%d · %.64s",
			 img->width, img->height, base);
		show_passthrough_toast(toast_title, detail, pal, notify_sec,
				       top_margin);
	}
	return 0;
}

int ms_screenshot_run_screen(const struct ms_screenshot_opts *opts)
{
	struct ms_shot_image img;
	struct ms_palette pal;
	int notify_sec = 3;
	int top_margin = 54;
	bool cursor = opts ? opts->overlay_cursor : false;
	int ret;

	/* 在加载任何配置或初始化 GTK 之前立即抓取原始帧，零打断悬停状态 */
	ret = ms_shot_capture_output(cursor, &img);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 全屏捕获失败 (%d)\n", ret);
		return 1;
	}
	load_active_palette(&pal, &notify_sec, &top_margin);
	ret = finalize_shot_output(
		&img, opts,
		ms_tr("全屏截屏已保存并复制", "Fullscreen saved & copied"),
		&pal, notify_sec, top_margin);
	ms_shot_image_free(&img);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 保存截屏失败 (%d)\n", ret);
		return 1;
	}
	return 0;
}

/*
 * ms_screenshot_run_region - 交互式区域截屏总控流程
 *
 * 关键时序不变量：
 *   1. 先通过 PID 文件检查是否有已打开的框选层——再次触发快捷键等价于取消。
 *   2. 必须在创建 GTK 应用或任何窗口前直接经 Wayland screencopy 冻结当前帧，
 *      确保下拉菜单、悬浮提示与动画画面不被焦点切换打断。
 *   3. 零拷贝将冻结像素包进 Cairo surface 作为底图；用户松手确认后按缩放比例
 *      映射到物理像素裁剪、原子写 PNG、异步推入 wl-copy 剪贴板并弹穿透提示。
 */
int ms_screenshot_run_region(const struct ms_screenshot_opts *opts)
{
	struct region_ctx rc;
	struct ms_shot_image cropped;
	GtkApplication *app;
	static char arg0[] = "material-shell";
	char *argv_fake[] = { arg0, NULL };
	bool cursor = opts ? opts->overlay_cursor : false;
	int ret;

	if (try_cancel_existing_region())
		return 0;

	memset(&rc, 0, sizeof(rc));
	/* 关键：必须在创建任何 GTK 窗口/遮罩之前静默捕获当前屏幕帧 */
	ret = ms_shot_capture_output(cursor, &rc.frame);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 冻结截屏失败 (%d)\n", ret);
		return 1;
	}

	rc.bg_surf = cairo_image_surface_create_for_data(
		(unsigned char *)rc.frame.pixels, CAIRO_FORMAT_ARGB32,
		rc.frame.width, rc.frame.height, rc.frame.width * 4);
	if (cairo_surface_status(rc.bg_surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(rc.bg_surf);
		ms_shot_image_free(&rc.frame);
		return 1;
	}

	load_active_palette(&rc.pal, &rc.notify_sec, &rc.top_margin);
	save_region_pid();

	app = gtk_application_new(SHOT_REGION_APP_ID,
				  G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_region_activate), &rc);
	rc.sig_term = g_unix_signal_add(SIGTERM, on_overlay_sigterm, &rc);
	g_application_run(G_APPLICATION(app), 1, argv_fake);
	if (rc.sig_term > 0)
		g_source_remove(rc.sig_term);
	g_object_unref(app);
	remove_region_pid();

	cairo_surface_destroy(rc.bg_surf);
	rc.bg_surf = NULL;

	if (!rc.accepted) {
		ms_shot_image_free(&rc.frame);
		return 0;
	}

	ret = ms_shot_crop_image(&rc.frame, &rc.crop, &cropped);
	ms_shot_image_free(&rc.frame);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 裁剪截屏失败 (%d)\n", ret);
		return 1;
	}

	ret = finalize_shot_output(
		&cropped, opts,
		ms_tr("区域截屏已保存并复制", "Region saved & copied"),
		&rc.pal, rc.notify_sec, rc.top_margin);
	ms_shot_image_free(&cropped);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 保存区域截屏失败 (%d)\n", ret);
		return 1;
	}
	return 0;
}
