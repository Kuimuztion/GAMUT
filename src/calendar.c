/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * calendar.c - Material 3 顶栏下拉大号交互式日历弹窗
 *
 * 运行模式：
 *   - 统一壳层守护模式 (daemon_mode=true)：启动时预建 42 格 (6x7) 月历按钮，
 *     点击顶栏时钟经 Unix IPC 毫秒级显隐，关闭时仅隐藏不销毁且暂停每秒跳表。
 *   - 独立进程模式 (daemon_mode=false)：通过 calendar.pid 检测已有实例实现
 *     再次触发即关闭的 Toggle 行为，兼容无守护运行场景。
 */
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "calendar.h"
#include "i18n.h"
#include "m3_widgets.h"
#include "shell_ipc.h"
#include "theme_css.h"

#define CAL_APP_ID	MS_APP_ID ".calendar"

/*
 * struct cal_state - 交互式日历弹窗状态机
 * @day_btns:   固定 42 格（6 行 x 7 列，周日起始）复用按钮，翻月时不重建控件
 * @day_y/m/d:  各格子当前映射的真实公历年月日（含上下月补齐日期）
 * @view_*:     当前展示的年月
 * @sel_*:      用户点击高亮的选中日期
 * @tick_id:    每秒时钟跳表定时器；守护态隐藏窗口时移除以保空闲零唤醒
 * @daemon_mode:true 表示由 --shell-daemon 托管，关闭仅隐藏且复用全局 CSS
 */
struct cal_state {
	GtkWidget		*win;
	GtkCssProvider		*css;
	struct ms_flower_clock	*flower_clk;
	GtkWidget		*time_lbl;
	GtkWidget		*date_pill;
	GtkWidget		*wk_pill;
	GtkWidget		*month_pill;
	GtkWidget		*footer_lbl;
	GtkWidget		*today_btn;
	GtkWidget		*wday_lbls[7];
	GtkWidget		*day_btns[42];
	int			day_y[42];
	int			day_m[42];
	int			day_d[42];
	int			view_year;
	int			view_month;
	int			sel_year;
	int			sel_month;
	int			sel_day;
	guint			tick_id;
	guint			sig_usr2;
	GFileMonitor		*cfg_mon;
	bool			daemon_mode;
	bool			destroyed;
	struct ms_config	cfg;
	struct ms_palette	pal;
};

static const char *const zh_weekdays[7] = {
	"星期日", "星期一", "星期二", "星期三",
	"星期四", "星期五", "星期六"
};

static const char *const zh_wday_short[7] = {
	"日", "一", "二", "三", "四", "五", "六"
};

static const char *const en_wday_short[7] = {
	"Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"
};

static char *cal_pid_path(void)
{
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, NULL);
	char *path = g_build_filename(dir, "calendar.pid", NULL);

	g_mkdir_with_parents(dir, 0755);
	g_free(dir);
	return path;
}

/* 若已有日历弹窗在运行则发送 SIGTERM 关闭并返回 true */
static bool try_close_existing_calendar(void)
{
	char *pfile = cal_pid_path();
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
		snprintf(cmd_path, sizeof(cmd_path),
			 "/proc/%ld/cmdline", pid);
		if (g_file_get_contents(cmd_path, &cmd, &len, NULL)) {
			gsize i;

			for (i = 0; i + 1 < len; ++i) {
				if (cmd[i] == '\0')
					cmd[i] = ' ';
			}
			if (strstr(cmd, "--calendar") != NULL) {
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

static void save_cal_pid(void)
{
	char *pfile = cal_pid_path();
	char buf[32];

	snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	g_file_set_contents(pfile, buf, -1, NULL);
	g_free(pfile);
}

static void remove_cal_pid(void)
{
	char *pfile = cal_pid_path();

	unlink(pfile);
	g_free(pfile);
}

static GtkWidget *make_cal_icon(const char *glyph, int pt)
{
	GtkWidget *lbl = gtk_label_new(NULL);
	char *mk = g_strdup_printf(
		"<span font_family='Material Icons Round' "
		"font_size='%dpt'>%s</span>", pt, glyph);

	gtk_label_set_markup(GTK_LABEL(lbl), mk);
	g_free(mk);
	return lbl;
}

static int days_in_month(int y, int m)
{
	return (int)g_date_get_days_in_month((GDateMonth)m, (GDateYear)y);
}

static void update_footer(struct cal_state *st)
{
	GDateTime *dt = g_date_time_new_local(st->sel_year, st->sel_month,
					      st->sel_day, 12, 0, 0.0);
	int dow = dt ? g_date_time_get_day_of_week(dt) % 7 : 0;
	char *txt;

	static const char *const en_weekdays[7] = {
		"Sunday", "Monday", "Tuesday", "Wednesday",
		"Thursday", "Friday", "Saturday"
	};

	if (dt)
		g_date_time_unref(dt);
	if (ms_i18n_is_en())
		txt = g_strdup_printf("Selected: %04d-%02d-%02d  %s",
				      st->sel_year, st->sel_month, st->sel_day,
				      en_weekdays[dow]);
	else
		txt = g_strdup_printf("已选日期：%04d年 %02d月 %02d日  %s",
				      st->sel_year, st->sel_month, st->sel_day,
				      zh_weekdays[dow]);
	gtk_label_set_text(GTK_LABEL(st->footer_lbl), txt);
	g_free(txt);
}

/*
 * populate_grid - 按当前 view_year/view_month 刷新 42 格月历矩阵
 *
 * 布局计算示例：若当月 1 日为周三（first_dow == 3，周日为 0），则
 *   - 格 0..2 填充上月最后 3 天（标记 CSS 类 .other）；
 *   - 格 3..3+cur_days-1 填充本月日期（周末列 i%7==0|6 标记 .weekend）；
 *   - 剩余尾格填充下月 1 日起连续日期（标记 .other）。
 * 当天优先应用 .today 高亮，其余已选日期应用 .selected。
 */
static void populate_grid(struct cal_state *st)
{
	GDateTime *now = g_date_time_new_now_local();
	int ty = g_date_time_get_year(now);
	int tm = g_date_time_get_month(now);
	int td = g_date_time_get_day_of_month(now);
	GDateTime *first = g_date_time_new_local(st->view_year,
						 st->view_month,
						 1, 12, 0, 0.0);
	int first_dow = g_date_time_get_day_of_week(first) % 7;
	int cur_days = days_in_month(st->view_year, st->view_month);
	int py = st->view_month == 1 ? st->view_year - 1 : st->view_year;
	int pm = st->view_month == 1 ? 12 : st->view_month - 1;
	int ny = st->view_month == 12 ? st->view_year + 1 : st->view_year;
	int nm = st->view_month == 12 ? 1 : st->view_month + 1;
	int prev_days = days_in_month(py, pm);
	char mtxt[32];
	int i;

	g_date_time_unref(first);
	g_date_time_unref(now);

	snprintf(mtxt, sizeof(mtxt),
		 ms_i18n_is_en() ? "%04d-%02d" : "%04d年 %02d月",
		 st->view_year, st->view_month);
	gtk_label_set_text(GTK_LABEL(st->month_pill), mtxt);

	for (i = 0; i < 42; ++i) {
		GtkWidget *btn = st->day_btns[i];
		int y;
		int m;
		int d;
		bool other = false;
		char num[16];

		if (i < first_dow) {
			y = py;
			m = pm;
			d = prev_days - first_dow + i + 1;
			other = true;
		} else if (i < first_dow + cur_days) {
			y = st->view_year;
			m = st->view_month;
			d = i - first_dow + 1;
		} else {
			y = ny;
			m = nm;
			d = i - first_dow - cur_days + 1;
			other = true;
		}

		st->day_y[i] = y;
		st->day_m[i] = m;
		st->day_d[i] = d;
		snprintf(num, sizeof(num), "%d", d);
		gtk_button_set_label(GTK_BUTTON(btn), num);

		gtk_widget_remove_css_class(btn, "other");
		gtk_widget_remove_css_class(btn, "weekend");
		gtk_widget_remove_css_class(btn, "today");
		gtk_widget_remove_css_class(btn, "selected");

		if (other)
			gtk_widget_add_css_class(btn, "other");
		else if ((i % 7) == 0 || (i % 7) == 6)
			gtk_widget_add_css_class(btn, "weekend");

		if (y == ty && m == tm && d == td)
			gtk_widget_add_css_class(btn, "today");
		else if (y == st->sel_year && m == st->sel_month &&
			 d == st->sel_day)
			gtk_widget_add_css_class(btn, "selected");
	}
	update_footer(st);
}

static gboolean on_clock_tick(gpointer data)
{
	struct cal_state *st = data;
	GDateTime *now = g_date_time_new_now_local();
	int dow = g_date_time_get_day_of_week(now) % 7;
	char tbuf[32];
	char dbuf[48];

	static const char *const en_weekdays[7] = {
		"Sunday", "Monday", "Tuesday", "Wednesday",
		"Thursday", "Friday", "Saturday"
	};

	snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d",
		 g_date_time_get_hour(now),
		 g_date_time_get_minute(now),
		 g_date_time_get_second(now));
	snprintf(dbuf, sizeof(dbuf),
		 ms_i18n_is_en() ? "%04d-%02d-%02d" : "%04d年 %02d月 %02d日",
		 g_date_time_get_year(now),
		 g_date_time_get_month(now),
		 g_date_time_get_day_of_month(now));
	gtk_label_set_text(GTK_LABEL(st->time_lbl), tbuf);
	gtk_label_set_text(GTK_LABEL(st->date_pill), dbuf);
	gtk_label_set_text(GTK_LABEL(st->wk_pill),
			   ms_i18n_is_en() ? en_weekdays[dow] :
					     zh_weekdays[dow]);
	g_date_time_unref(now);
	return G_SOURCE_CONTINUE;
}

static void on_prev_month(GtkButton *btn, gpointer data)
{
	struct cal_state *st = data;

	(void)btn;
	if (--st->view_month < 1) {
		st->view_month = 12;
		--st->view_year;
	}
	populate_grid(st);
}

static void on_next_month(GtkButton *btn, gpointer data)
{
	struct cal_state *st = data;

	(void)btn;
	if (++st->view_month > 12) {
		st->view_month = 1;
		++st->view_year;
	}
	populate_grid(st);
}

static void on_jump_today(GtkButton *btn, gpointer data)
{
	struct cal_state *st = data;
	GDateTime *now = g_date_time_new_now_local();

	(void)btn;
	st->view_year = g_date_time_get_year(now);
	st->view_month = g_date_time_get_month(now);
	st->sel_year = st->view_year;
	st->sel_month = st->view_month;
	st->sel_day = g_date_time_get_day_of_month(now);
	g_date_time_unref(now);
	populate_grid(st);
}

static void on_day_clicked(GtkButton *btn, gpointer data)
{
	struct cal_state *st = data;
	int i = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "day-i"));

	if (i < 0 || i >= 42)
		return;
	st->sel_year = st->day_y[i];
	st->sel_month = st->day_m[i];
	st->sel_day = st->day_d[i];
	st->view_year = st->sel_year;
	st->view_month = st->sel_month;
	populate_grid(st);
}

/*
 * dismiss_calendar - 收起日历弹窗
 *
 * 守护态下仅隐藏窗口并立即停掉 1Hz 时钟跳表定时器，消除后台无谓重绘；
 * 独立进程模式下关闭主窗以正常退出进程并清理 calendar.pid。
 */
static void dismiss_calendar(struct cal_state *st)
{
	if (!st || !st->win)
		return;
	if (st->daemon_mode) {
		if (st->tick_id != 0) {
			g_source_remove(st->tick_id);
			st->tick_id = 0;
		}
		ms_flower_clock_set_active(st->flower_clk, false);
		gtk_widget_set_visible(st->win, FALSE);
		ms_trim_heap();
	} else {
		gtk_window_close(GTK_WINDOW(st->win));
	}
}

static void present_calendar(struct cal_state *st)
{
	GDateTime *now;

	if (!st || !st->win || st->destroyed)
		return;
	now = g_date_time_new_now_local();
	if (now) {
		st->view_year = g_date_time_get_year(now);
		st->view_month = g_date_time_get_month(now);
		st->sel_year = st->view_year;
		st->sel_month = st->view_month;
		st->sel_day = g_date_time_get_day_of_month(now);
		g_date_time_unref(now);
	}
	on_clock_tick(st);
	populate_grid(st);
	if (gtk_layer_is_supported()) {
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 10);
	}
	if (st->tick_id == 0)
		st->tick_id = g_timeout_add_seconds(1, on_clock_tick, st);
	ms_flower_clock_set_active(st->flower_clk, true);
	gtk_widget_set_visible(st->win, TRUE);
	gtk_window_present(GTK_WINDOW(st->win));
}

static gboolean on_cal_close_req(GtkWindow *win, gpointer data)
{
	(void)win;
	dismiss_calendar((struct cal_state *)data);
	return TRUE;
}

static void on_cal_close_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	dismiss_calendar((struct cal_state *)data);
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
			       guint keycode, GdkModifierType state,
			       gpointer data)
{
	struct cal_state *st = data;

	(void)ctrl;
	(void)keycode;
	(void)state;
	if (keyval == GDK_KEY_Escape) {
		dismiss_calendar(st);
		return TRUE;
	}
	return FALSE;
}

static void refresh_cal_i18n(struct cal_state *st)
{
	int i;

	if (!st || st->destroyed)
		return;
	if (st->win)
		gtk_window_set_title(
			GTK_WINDOW(st->win),
			ms_tr("Material Shell 日历",
			      "Material Shell Calendar"));
	if (st->today_btn)
		gtk_button_set_label(GTK_BUTTON(st->today_btn),
				     ms_tr("今天", "Today"));
	for (i = 0; i < 7; ++i) {
		if (st->wday_lbls[i])
			gtk_label_set_text(
				GTK_LABEL(st->wday_lbls[i]),
				ms_i18n_is_en() ? en_wday_short[i] :
						  zh_wday_short[i]);
	}
	populate_grid(st);
	on_clock_tick(st);
}

static void reload_cal_theme(void *data)
{
	struct cal_state *st = data;

	ms_config_load(&st->cfg);
	ms_i18n_set_lang(st->cfg.ui_lang);
	ms_palette_generate(&st->cfg, &st->pal);
	if (st->css)
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	ms_flower_clock_set_palette(st->flower_clk, &st->pal);
	if (st->win && gtk_layer_is_supported())
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 10);
	refresh_cal_i18n(st);
}

static gboolean on_cal_sigusr2(gpointer data)
{
	reload_cal_theme(data);
	return G_SOURCE_CONTINUE;
}

static void on_cal_destroy(GtkWidget *w, gpointer data)
{
	struct cal_state *st = data;

	(void)w;
	st->destroyed = true;
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->sig_usr2) {
		g_source_remove(st->sig_usr2);
		st->sig_usr2 = 0;
	}
	if (st->tick_id != 0) {
		g_source_remove(st->tick_id);
		st->tick_id = 0;
	}
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->css));
		g_object_unref(st->css);
		st->css = NULL;
	}
	if (!st->daemon_mode)
		remove_cal_pid();
}

static GtkWidget *build_hero_box(struct cal_state *st)
{
	GtkWidget *hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *pills = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *close_btn = gtk_button_new();

	gtk_widget_add_css_class(hero, "ms-cal-hero");

	/* 左侧 12 瓣花瓣/扇贝模拟表盘（M3 Expressive） */
	st->flower_clk = ms_flower_clock_new(112, &st->pal);
	gtk_widget_set_valign(ms_flower_clock_widget(st->flower_clk),
			      GTK_ALIGN_CENTER);

	st->time_lbl = gtk_label_new("00:00:00");
	gtk_label_set_xalign(GTK_LABEL(st->time_lbl), 0.0);
	gtk_widget_set_hexpand(st->time_lbl, TRUE);
	gtk_widget_add_css_class(st->time_lbl, "ms-cal-time");

	gtk_button_set_child(GTK_BUTTON(close_btn), make_cal_icon("close", 13));
	gtk_widget_add_css_class(close_btn, "ms-win-btn");
	gtk_widget_add_css_class(close_btn, "ms-win-close");
	gtk_widget_set_valign(close_btn, GTK_ALIGN_START);
	gtk_widget_set_cursor_from_name(close_btn, "pointer");
	g_signal_connect(close_btn, "clicked",
			 G_CALLBACK(on_cal_close_clicked), st);

	gtk_box_append(GTK_BOX(top), st->time_lbl);
	gtk_box_append(GTK_BOX(top), close_btn);

	/* 重点圆润色块包裹当前年月日与星期 */
	st->date_pill = gtk_label_new("");
	st->wk_pill = gtk_label_new("");
	gtk_widget_add_css_class(st->date_pill, "ms-cal-date-pill");
	gtk_widget_add_css_class(st->wk_pill, "ms-cal-wk-pill");
	gtk_box_append(GTK_BOX(pills), st->date_pill);
	gtk_box_append(GTK_BOX(pills), st->wk_pill);

	gtk_widget_set_hexpand(right, TRUE);
	gtk_widget_set_valign(right, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(right), top);
	gtk_box_append(GTK_BOX(right), pills);

	gtk_box_append(GTK_BOX(hero), ms_flower_clock_widget(st->flower_clk));
	gtk_box_append(GTK_BOX(hero), right);
	return hero;
}

static GtkWidget *build_calendar_grid(struct cal_state *st)
{
	GtkWidget *grid = gtk_grid_new();
	int i;

	gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 4);
	gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);

	for (i = 0; i < 7; ++i) {
		GtkWidget *wl = gtk_label_new(
			ms_i18n_is_en() ? en_wday_short[i] : zh_wday_short[i]);

		gtk_widget_add_css_class(wl, "ms-cal-wday");
		if (i == 0 || i == 6)
			gtk_widget_add_css_class(wl, "ms-cal-wday-end");
		gtk_grid_attach(GTK_GRID(grid), wl, i, 0, 1, 1);
		st->wday_lbls[i] = wl;
	}

	for (i = 0; i < 42; ++i) {
		GtkWidget *b = gtk_button_new_with_label("1");

		gtk_widget_add_css_class(b, "ms-cal-day");
		gtk_widget_set_cursor_from_name(b, "pointer");
		g_object_set_data(G_OBJECT(b), "day-i", GINT_TO_POINTER(i));
		g_signal_connect(b, "clicked", G_CALLBACK(on_day_clicked), st);
		gtk_grid_attach(GTK_GRID(grid), b, i % 7, 1 + i / 7, 1, 1);
		st->day_btns[i] = b;
	}
	return grid;
}

static void init_calendar_window(GtkApplication *app, struct cal_state *st)
{
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
	GtkWidget *nav = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *prev = gtk_button_new();
	GtkWidget *next = gtk_button_new();
	GtkWidget *today = gtk_button_new_with_label(ms_tr("今天", "Today"));
	GtkEventController *key = gtk_event_controller_key_new();
	GDateTime *now = g_date_time_new_now_local();

	st->today_btn = today;

	st->view_year = g_date_time_get_year(now);
	st->view_month = g_date_time_get_month(now);
	st->sel_year = st->view_year;
	st->sel_month = st->view_month;
	st->sel_day = g_date_time_get_day_of_month(now);
	g_date_time_unref(now);

	if (!st->daemon_mode) {
		st->css = gtk_css_provider_new();
		gtk_style_context_add_provider_for_display(
			gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
			GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	}

	st->win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(st->win), "Material Shell 日历");
	gtk_window_set_decorated(GTK_WINDOW(st->win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(st->win), FALSE);
	gtk_widget_add_css_class(st->win, "ms-window");
	gtk_widget_add_css_class(st->win, "ms-cal-window");

	/* 使用 gtk4-layer-shell 紧贴顶部时钟正下方下拉呈现 */
	if (gtk_layer_is_supported()) {
		gtk_layer_init_for_window(GTK_WINDOW(st->win));
		gtk_layer_set_layer(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_LAYER_OVERLAY);
		gtk_layer_set_namespace(GTK_WINDOW(st->win),
					"material-shell-calendar");
		gtk_layer_set_anchor(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 10);
		gtk_layer_set_keyboard_mode(
			GTK_WINDOW(st->win),
			GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
	}

	g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), st);
	gtk_widget_add_controller(st->win, key);
	g_signal_connect(st->win, "destroy", G_CALLBACK(on_cal_destroy), st);
	if (st->daemon_mode)
		g_signal_connect(st->win, "close-request",
				 G_CALLBACK(on_cal_close_req), st);

	gtk_widget_add_css_class(root, "ms-cal-root");
	gtk_widget_set_size_request(root, 404, -1);

	gtk_button_set_child(GTK_BUTTON(prev),
			     make_cal_icon("chevron_left", 15));
	gtk_button_set_child(GTK_BUTTON(next),
			     make_cal_icon("chevron_right", 15));
	gtk_widget_add_css_class(prev, "ms-win-btn");
	gtk_widget_add_css_class(next, "ms-win-btn");
	gtk_widget_add_css_class(today, "ms-tonal");
	gtk_widget_set_cursor_from_name(prev, "pointer");
	gtk_widget_set_cursor_from_name(next, "pointer");
	gtk_widget_set_cursor_from_name(today, "pointer");
	g_signal_connect(prev, "clicked", G_CALLBACK(on_prev_month), st);
	g_signal_connect(next, "clicked", G_CALLBACK(on_next_month), st);
	g_signal_connect(today, "clicked", G_CALLBACK(on_jump_today), st);

	st->month_pill = gtk_label_new("");
	gtk_widget_add_css_class(st->month_pill, "ms-cal-month-pill");
	gtk_widget_set_hexpand(st->month_pill, TRUE);
	gtk_widget_set_halign(st->month_pill, GTK_ALIGN_CENTER);

	gtk_box_append(GTK_BOX(nav), prev);
	gtk_box_append(GTK_BOX(nav), st->month_pill);
	gtk_box_append(GTK_BOX(nav), next);
	gtk_box_append(GTK_BOX(nav), today);

	st->footer_lbl = gtk_label_new("");
	gtk_widget_add_css_class(st->footer_lbl, "ms-cal-footer");

	gtk_box_append(GTK_BOX(root), build_hero_box(st));
	gtk_box_append(GTK_BOX(root), nav);
	gtk_box_append(GTK_BOX(root), build_calendar_grid(st));
	gtk_box_append(GTK_BOX(root), st->footer_lbl);
	gtk_window_set_child(GTK_WINDOW(st->win), root);

	on_clock_tick(st);
	populate_grid(st);
	if (st->daemon_mode) {
		gtk_widget_set_visible(st->win, FALSE);
		ms_trim_heap();
	} else {
		st->tick_id = g_timeout_add_seconds(1, on_clock_tick, st);
		ms_flower_clock_set_active(st->flower_clk, true);
		st->sig_usr2 = g_unix_signal_add(SIGUSR2, on_cal_sigusr2, st);
		st->cfg_mon = ms_theme_watch_settings(reload_cal_theme, st);
		save_cal_pid();
		gtk_window_present(GTK_WINDOW(st->win));
	}
}

static void on_cal_activate(GtkApplication *app, gpointer data)
{
	init_calendar_window(app, data);
}

bool ms_calendar_try_toggle_daemon(void)
{
	return ms_shell_ipc_send("calendar");
}

int ms_calendar_toggle(const struct ms_config *cfg,
		       const struct ms_palette *pal)
{
	struct cal_state *st;
	GtkApplication *app;
	int status;

	if (ms_calendar_try_toggle_daemon())
		return 0;
	if (!cfg || !pal)
		return 1;
	if (try_close_existing_calendar())
		return 0;

	st = g_new0(struct cal_state, 1);
	st->cfg = *cfg;
	st->pal = *pal;
	app = gtk_application_new(CAL_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_cal_activate), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	g_object_unref(app);
	g_free(st);
	return status;
}

struct ms_cal_handle {
	struct cal_state	*st;
};

struct ms_cal_handle *ms_calendar_attach(GtkApplication *app,
					 const struct ms_config *cfg,
					 const struct ms_palette *pal)
{
	struct ms_cal_handle *h;

	if (!app || !cfg || !pal)
		return NULL;
	h = g_new0(struct ms_cal_handle, 1);
	h->st = g_new0(struct cal_state, 1);
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	h->st->daemon_mode = true;
	init_calendar_window(app, h->st);
	return h;
}

void ms_calendar_daemon_toggle(struct ms_cal_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->destroyed)
		return;
	if (gtk_widget_get_visible(h->st->win))
		dismiss_calendar(h->st);
	else
		present_calendar(h->st);
}

void ms_calendar_daemon_hide(struct ms_cal_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->destroyed)
		return;
	if (gtk_widget_get_visible(h->st->win))
		dismiss_calendar(h->st);
}

bool ms_calendar_daemon_visible(const struct ms_cal_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->destroyed)
		return false;
	return gtk_widget_get_visible(h->st->win);
}

void ms_calendar_daemon_reload(struct ms_cal_handle *h,
			       const struct ms_config *cfg,
			       const struct ms_palette *pal)
{
	if (!h || !h->st || h->st->destroyed || !cfg || !pal)
		return;
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	ms_flower_clock_set_palette(h->st->flower_clk, pal);
	if (h->st->win && gtk_layer_is_supported())
		gtk_layer_set_margin(GTK_WINDOW(h->st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     h->st->cfg.bar_height +
				     h->st->cfg.margin_top + 10);
	refresh_cal_i18n(h->st);
}

void ms_calendar_detach(struct ms_cal_handle *h)
{
	if (!h)
		return;
	if (h->st) {
		if (!h->st->destroyed && h->st->win)
			gtk_window_destroy(GTK_WINDOW(h->st->win));
		g_free(h->st);
	}
	g_free(h);
}
