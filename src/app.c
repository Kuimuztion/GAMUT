/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * app.c - Material Shell GTK4 设置中心主窗口框架、9 大导航页调度与实时同步总线
 *
 * 架构与响应优化：
 *   - 左侧 Material 3 Navigation Rail 托管 9 大功能页（外观与壁纸/顶栏与任务栏/
 *     尺寸与圆角/磨砂与配色/应用图标/系统/默认应用/快捷键/开发与调试），启动时
 *     仅构建首个目标页，其余页面经低优先级 idle 分步预建或点击懒建实现秒开。
 *   - 统一防抖同步管线（CSS 120ms / 布局 260ms）：任意滑块或开关变更即时刷新
 *     实时预览画布与窗口配色，防抖后一次性落盘并热重载 Waybar / Niri / 守护。
 *   - 通过 last_self_save_us 过滤自身保存引发的配置变化通知防回环。
 */
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "default_apps_ui.h"
#include "dev_ui.h"
#include "i18n.h"
#include "icon_ui.h"
#include "keybinds_ui.h"
#include "palette.h"
#include "preview.h"
#include "render.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "sys_ui.h"
#include "theme_css.h"
#include "wall_lib.h"
#include "wall_ui.h"

#define MS_DEBOUNCE_CSS_MS	120	/* 仅配色/CSS 变更的轻防抖时长（ms） */
#define MS_DEBOUNCE_LAYOUT_MS	260	/* 涉及顶栏重启的布局变更防抖（ms） */
#define MS_MAX_SLIDERS		24	/* 通用绑定表最大滑块槽位数 */
#define MS_MAX_SWITCHES		24	/* 通用绑定表最大开关槽位数 */
#define MS_NAV_COUNT		9	/* 左侧导航栏固定页签总数 */

enum ms_val_unit {
	MS_UNIT_PX	= 0,
	MS_UNIT_PCT	= 1,
	MS_UNIT_MULT	= 2,
	MS_UNIT_DEC2	= 3,
};

enum ms_tile_pos {
	MS_TILE_SINGLE	= 0,
	MS_TILE_TOP	= 1,
	MS_TILE_MID	= 2,
	MS_TILE_BOT	= 3,
};

/* 通用滑块与配置字段双向绑定项（支持 int 或 double 指针及显示单位格式化） */
struct ms_slider_bind {
	GtkWidget		*scale;
	GtkWidget		*val_label;
	int			*int_ptr;
	double			*dbl_ptr;
	enum ms_val_unit	unit;
	bool			needs_restart;
};

/* 通用开关与 cfg.module_flags 指定位掩码的双向绑定项 */
struct ms_switch_bind {
	GtkWidget	*sw;
	unsigned int	bit;
	bool		needs_restart;
};

/* 设置中心窗口总控状态（仅 GTK 主线程访问，窗口销毁时统一取消全部定时源） */
struct ms_app_state {
	GtkWidget		*win;
	GtkCssProvider		*css;
	GFileMonitor		*cfg_mon;
	GtkWidget		*stack;
	GtkWidget		*nav_btns[MS_NAV_COUNT];
	GtkWidget		*page_slots[MS_NAV_COUNT];
	bool			page_built[MS_NAV_COUNT];
	struct ms_preview	*preview;
	GtkWidget		*theme_btns[3];
	GtkWidget		*style_btns[2];
	GtkWidget		*ws_btns[3];
	GtkWidget		*ws_style_btns[3];
	GtkWidget		*dock_mode_btns[3];
	GtkWidget		*dock_pos_btns[3];
	GtkWidget		*font_dd;
	GtkWidget		*font_entry;
	GtkWidget		*wall_page;
	GtkWidget		*status_label;
	GtkWidget		*rail_pill;
	GtkWidget		*launch_btn;
	GtkWidget		*icon_page;
	GtkWidget		*sys_page;
	GtkWidget		*defapp_page;
	GtkWidget		*kb_page;
	GtkWidget		*dev_page;
	const char		*init_page;
	int			init_idx;
	int			active_idx;
	struct ms_slider_bind	sliders[MS_MAX_SLIDERS];
	int			slider_cnt;
	struct ms_switch_bind	switches[MS_MAX_SWITCHES];
	int			switch_cnt;
	struct ms_config	cfg;
	struct ms_palette	pal;
	guint			sync_source;
	guint			boot_idle_id;
	guint			lang_idle_id;
	guint			local_rot_id;
	bool			local_rot_on;
	int			local_rot_min;
	guint			ext_reload_id;
	gint64			last_self_save_us;
	bool			pending_restart;
	bool			syncing_ui;
};

static const char *const font_presets[] = {
	"Roboto",
	"Noto Sans",
	"Inter",
	"Inter Display",
	"JetBrains Mono",
	NULL,
};

static const char *const nav_ids[MS_NAV_COUNT] = {
	"appearance", "layout", "metrics", "glass",
	"icons", "system", "defaults", "keybinds", "developer"
};

static void set_pointer(GtkWidget *w)
{
	gtk_widget_set_cursor_from_name(w, "pointer");
}

static GtkWidget *make_micon(const char *glyph, int pt)
{
	GtkWidget *lbl = gtk_label_new(NULL);
	char *mk = g_strdup_printf(
		"<span font_family='Material Icons Round' "
		"font_size='%dpt'>%s</span>", pt, glyph);

	gtk_label_set_markup(GTK_LABEL(lbl), mk);
	g_free(mk);
	return lbl;
}

static void set_status(struct ms_app_state *st, const char *msg)
{
	if (st->status_label)
		gtk_label_set_text(GTK_LABEL(st->status_label), msg);
}

static void update_bar_indicators(struct ms_app_state *st)
{
	bool live = ms_bar_is_running();
	bool in_niri = ms_is_niri_session();

	if (st->launch_btn) {
		const char *lbl;

		if (in_niri)
			lbl = live ? ms_tr("重启 Niri 顶栏",
					   "Restart Niri Bar") :
				     ms_tr("启动 Niri 顶栏",
					   "Start Niri Bar");
		else
			lbl = live ? ms_tr("重启预览顶栏",
					   "Restart Preview Bar") :
				     ms_tr("启动预览顶栏",
					   "Start Preview Bar");
		gtk_button_set_label(GTK_BUTTON(st->launch_btn), lbl);
	}
	if (st->rail_pill) {
		const char *txt;

		if (in_niri)
			txt = live ? ms_tr("Niri 顶栏运行中",
					   "Niri Bar Active") :
				     ms_tr("Niri 顶栏未启动",
					   "Niri Bar Stopped");
		else
			txt = live ? ms_tr("预览顶栏运行中",
					   "Preview Bar Active") :
				     ms_tr("预览顶栏未启动",
					   "Preview Bar Stopped");
		gtk_label_set_text(GTK_LABEL(st->rail_pill), txt);
		if (live)
			gtk_widget_add_css_class(st->rail_pill, "live");
		else
			gtk_widget_remove_css_class(st->rail_pill, "live");
	}
}

static void set_seg_active(GtkWidget **btns, int count, int active)
{
	int i;

	for (i = 0; i < count; ++i) {
		if (!btns[i])
			continue;
		if (i == active)
			gtk_widget_add_css_class(btns[i], "active");
		else
			gtk_widget_remove_css_class(btns[i], "active");
	}
}

static void sync_local_wall_timer(struct ms_app_state *st);

/* ---------- 1. 实时防抖渲染与控件同步 ---------- */

/*
 * on_debounced_apply - 防抖期满后的统一落盘、配置渲染与壳层热重载入口
 *
 * 记录 last_self_save_us 供文件监视器忽略自身写盘事件；Niri 会话下同步部署
 * ~/.config/waybar 与 ~/.config/niri/material-shell.kdl，非 Niri 仅同步色板。
 */
static gboolean on_debounced_apply(gpointer data)
{
	struct ms_app_state *st = data;
	bool restart = st->pending_restart;
	bool in_niri = ms_is_niri_session();
	bool live;
	int ret;

	st->sync_source = 0;
	st->pending_restart = false;

	st->last_self_save_us = g_get_monotonic_time();
	ms_config_save(&st->cfg);
	sync_local_wall_timer(st);
	ret = ms_render_apply(&st->cfg, &st->pal);
	if (ret == 0 && in_niri)
		ret = ms_render_deploy_user(&st->cfg, &st->pal);
	else if (ret == 0)
		ms_sys_apply_color_scheme(&st->pal, false);
	if (ret != 0) {
		set_status(st, "写入 Waybar / Niri 配置文件失败");
		return G_SOURCE_REMOVE;
	}

	live = ms_bar_is_running();
	ret = ms_bar_reload(live && restart);
	if (live) {
		set_status(st, ret == 0 ?
			   (restart ? "已同步布局并重启顶栏与任务栏" :
				      "已实时热重载顶栏、任务栏与浮层样式") :
			   "配置已生成，但热重载顶栏失败");
	} else {
		set_status(st, "配置已实时更新（左侧可启动顶部预览栏）");
	}
	update_bar_indicators(st);
	return G_SOURCE_REMOVE;
}

/*
 * schedule_apply - 立即刷新本窗口预览与 CSS，并合并后续磁盘写入与顶栏重载
 *
 * 仅改配色/透明度时采用 120ms 轻防抖；涉及高度/位置等结构性变更则置位
 * pending_restart 并延长至 260ms，避免拖动滑块期间反复重启 Waybar。
 */
static void schedule_apply(struct ms_app_state *st, bool needs_restart)
{
	guint delay;

	ms_config_clamp(&st->cfg);
	ms_palette_generate(&st->cfg, &st->pal);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	ms_preview_update(st->preview, &st->cfg, &st->pal);
	if (st->icon_page)
		ms_icon_ui_sync(st->icon_page);

	if (needs_restart)
		st->pending_restart = true;
	if (st->sync_source != 0)
		g_source_remove(st->sync_source);
	delay = st->pending_restart ? MS_DEBOUNCE_LAYOUT_MS :
				      MS_DEBOUNCE_CSS_MS;
	st->sync_source = g_timeout_add(delay, on_debounced_apply, st);
}

static void format_slider_val(const struct ms_slider_bind *b)
{
	char buf[32];

	switch (b->unit) {
	case MS_UNIT_PX:
		snprintf(buf, sizeof(buf), "%d px", *b->int_ptr);
		break;
	case MS_UNIT_PCT:
		snprintf(buf, sizeof(buf), "%.0f%%", (*b->dbl_ptr) * 100.0);
		break;
	case MS_UNIT_MULT:
		snprintf(buf, sizeof(buf), "%.2fx", *b->dbl_ptr);
		break;
	default:
		snprintf(buf, sizeof(buf), "%.2f", *b->dbl_ptr);
		break;
	}
	gtk_label_set_text(GTK_LABEL(b->val_label), buf);
}

static void sync_widgets_from_cfg(struct ms_app_state *st)
{
	int i;
	bool matched = false;

	st->syncing_ui = true;
	set_seg_active(st->theme_btns, 3, (int)st->cfg.theme_mode);
	set_seg_active(st->style_btns, 2, (int)st->cfg.bar_style);
	set_seg_active(st->ws_btns, 3, (int)st->cfg.ws_mode);
	set_seg_active(st->ws_style_btns, 3, (int)st->cfg.ws_style);
	set_seg_active(st->dock_mode_btns, 3, (int)st->cfg.dock_mode);
	set_seg_active(st->dock_pos_btns, 3, (int)st->cfg.dock_pos);

	if (st->font_dd) {
		for (i = 0; font_presets[i]; ++i) {
			if (strcmp(st->cfg.font_family, font_presets[i]) == 0) {
				gtk_drop_down_set_selected(
					GTK_DROP_DOWN(st->font_dd), (guint)i);
				matched = true;
				break;
			}
		}
	}
	(void)matched;
	if (st->font_entry)
		gtk_editable_set_text(GTK_EDITABLE(st->font_entry),
				      st->cfg.font_family);

	for (i = 0; i < st->slider_cnt; ++i) {
		struct ms_slider_bind *b = &st->sliders[i];
		double v = b->int_ptr ? (double)(*b->int_ptr) : *b->dbl_ptr;

		gtk_range_set_value(GTK_RANGE(b->scale), v);
		format_slider_val(b);
	}

	for (i = 0; i < st->switch_cnt; ++i) {
		struct ms_switch_bind *sw = &st->switches[i];
		bool active = (st->cfg.module_flags & sw->bit) != 0;

		gtk_switch_set_active(GTK_SWITCH(sw->sw), active);
	}

	if (st->wall_page)
		ms_wall_ui_sync(st->wall_page);
	if (st->sys_page)
		ms_sys_ui_sync(st->sys_page);
	st->syncing_ui = false;
}

/* ---------- 2. 导航与控件回调 ---------- */

static void ensure_page_built(struct ms_app_state *st, int idx);

static void on_nav_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "nav-idx"));

	if (idx < 0 || idx >= MS_NAV_COUNT)
		return;
	if (st->active_idx == 7 && idx != 7 && st->kb_page)
		ms_keybinds_ui_on_leave(st->kb_page);
	if (idx == 0 && st->active_idx == 0 && st->wall_page)
		ms_wall_ui_show_home(st->wall_page);
	st->active_idx = idx;
	ensure_page_built(st, idx);
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack), nav_ids[idx]);
	set_seg_active(st->nav_btns, MS_NAV_COUNT, idx);
	if (idx == 4 && st->icon_page)
		ms_icon_ui_on_enter(st->icon_page);
	else if (idx == 5 && st->sys_page)
		ms_sys_ui_on_enter(st->sys_page);
	else if (idx == 6 && st->defapp_page)
		ms_default_apps_ui_on_enter(st->defapp_page);
	else if (idx == 7 && st->kb_page)
		ms_keybinds_ui_on_enter(st->kb_page);
	else if (idx == 8 && st->dev_page)
		ms_dev_ui_on_enter(st->dev_page);
}

static void on_theme_seg_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing_ui)
		return;
	st->cfg.theme_mode = (enum ms_theme_mode)val;
	set_seg_active(st->theme_btns, 3, val);
	schedule_apply(st, false);
}

static void on_style_seg_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing_ui)
		return;
	st->cfg.bar_style = (enum ms_bar_style)val;
	set_seg_active(st->style_btns, 2, val);
	schedule_apply(st, false);
}

static void on_ws_seg_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing_ui)
		return;
	st->cfg.ws_mode = (enum ms_ws_mode)val;
	set_seg_active(st->ws_btns, 3, val);
	schedule_apply(st, false);
}

static void on_ws_style_seg_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing_ui)
		return;
	st->cfg.ws_style = (enum ms_ws_style)val;
	set_seg_active(st->ws_style_btns, 3, val);
	schedule_apply(st, false);
}

static void on_dock_mode_seg_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing_ui)
		return;
	st->cfg.dock_mode = (enum ms_dock_mode)val;
	st->cfg.module_flags |= MS_MOD_BOTTOM_DOCK;
	set_seg_active(st->dock_mode_btns, 3, val);
	schedule_apply(st, false);
}

static void on_dock_pos_seg_clicked(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing_ui)
		return;
	st->cfg.dock_pos = (enum ms_dock_pos)val;
	st->cfg.module_flags |= MS_MOD_BOTTOM_DOCK;
	set_seg_active(st->dock_pos_btns, 3, val);
	schedule_apply(st, false);
}

static void on_slider_changed(GtkRange *range, gpointer data)
{
	struct ms_app_state *st = data;
	int i;

	if (st->syncing_ui)
		return;
	for (i = 0; i < st->slider_cnt; ++i) {
		struct ms_slider_bind *b = &st->sliders[i];

		if (GTK_RANGE(b->scale) != range)
			continue;
		if (b->int_ptr)
			*b->int_ptr = (int)(gtk_range_get_value(range) + 0.5);
		else
			*b->dbl_ptr = gtk_range_get_value(range);
		format_slider_val(b);
		schedule_apply(st, b->needs_restart);
		break;
	}
}

static gboolean on_switch_set(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct ms_app_state *st = data;
	int i;

	if (st->syncing_ui)
		return FALSE;
	for (i = 0; i < st->switch_cnt; ++i) {
		struct ms_switch_bind *b = &st->switches[i];

		if (GTK_SWITCH(b->sw) != sw)
			continue;
		if (state)
			st->cfg.module_flags |= b->bit;
		else
			st->cfg.module_flags &= ~b->bit;
		schedule_apply(st, b->needs_restart);
		break;
	}
	return FALSE;
}

static void on_font_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct ms_app_state *st = data;
	guint idx;

	(void)obj;
	(void)ps;
	if (st->syncing_ui)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->font_dd));
	if (idx < 5) {
		snprintf(st->cfg.font_family, sizeof(st->cfg.font_family),
			 "%s", font_presets[idx]);
		st->syncing_ui = true;
		gtk_editable_set_text(GTK_EDITABLE(st->font_entry),
				      st->cfg.font_family);
		st->syncing_ui = false;
		schedule_apply(st, false);
	}
}

static void on_font_entry_activate(GtkEntry *entry, gpointer data)
{
	struct ms_app_state *st = data;
	const char *txt = gtk_editable_get_text(GTK_EDITABLE(entry));

	if (st->syncing_ui || !txt || txt[0] == '\0')
		return;
	snprintf(st->cfg.font_family, sizeof(st->cfg.font_family), "%s", txt);
	schedule_apply(st, false);
}

/* ---------- 3. 壁纸轮换回退定时器与后台配置同步 ---------- */

static gboolean on_local_wall_rotate(gpointer data)
{
	struct ms_app_state *st = data;

	if (!st->win || !st->cfg.wall_auto_rotate) {
		st->local_rot_id = 0;
		st->local_rot_on = false;
		return G_SOURCE_REMOVE;
	}
	/* 若统一壳层守护存活，则由其接管后台轮换，此处不重复触发 */
	if (ms_shell_daemon_is_running())
		return G_SOURCE_CONTINUE;

	st->last_self_save_us = g_get_monotonic_time();
	if (ms_wall_rotate_once(&st->cfg, &st->pal, true) == 0) {
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
		ms_preview_update(st->preview, &st->cfg, &st->pal);
		sync_widgets_from_cfg(st);
		set_status(st, ms_tr(
			"已按计划随机更换壁纸并同步 Material 3 配色",
			"Auto-rotated wallpaper with Material 3 theme"));
	}
	return G_SOURCE_CONTINUE;
}

static void sync_local_wall_timer(struct ms_app_state *st)
{
	int mins = ms_wall_rotate_minutes_valid(st->cfg.wall_rotate_min);
	bool want = st->cfg.wall_auto_rotate;

	if (want == st->local_rot_on && mins == st->local_rot_min &&
	    (!want || st->local_rot_id != 0))
		return;
	if (st->local_rot_id != 0) {
		g_source_remove(st->local_rot_id);
		st->local_rot_id = 0;
	}
	st->local_rot_on = want;
	st->local_rot_min = mins;
	if (want && st->win)
		st->local_rot_id = g_timeout_add_seconds(
			(guint)(mins * 60), on_local_wall_rotate, st);
}

/*
 * on_ext_cfg_reload_cb - 响应外部进程修改 settings.ini 的配置同步回调
 *
 * 例如后台 --shell-daemon 定时自动轮换壁纸后会改写 settings.ini；此处借助
 * 600ms 自写屏蔽窗口（last_self_save_us）过滤本窗口自身保存产生的回环事件。
 */
static gboolean on_ext_cfg_reload_cb(gpointer data)
{
	struct ms_app_state *st = data;

	st->ext_reload_id = 0;
	if (!st->win)
		return G_SOURCE_REMOVE;
	if (g_get_monotonic_time() - st->last_self_save_us < 600000)
		return G_SOURCE_REMOVE;

	ms_config_load(&st->cfg);
	ms_palette_generate(&st->cfg, &st->pal);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	ms_preview_update(st->preview, &st->cfg, &st->pal);
	sync_widgets_from_cfg(st);
	sync_local_wall_timer(st);
	return G_SOURCE_REMOVE;
}

static void on_ext_settings_changed(void *data)
{
	struct ms_app_state *st = data;

	if (!st->win)
		return;
	if (st->ext_reload_id != 0)
		g_source_remove(st->ext_reload_id);
	st->ext_reload_id = g_timeout_add(160, on_ext_cfg_reload_cb, st);
}

static void on_wall_ui_apply(bool save_now, bool reload_bar, void *data)
{
	struct ms_app_state *st = data;

	st->last_self_save_us = g_get_monotonic_time();
	if (save_now)
		ms_config_save(&st->cfg);
	sync_local_wall_timer(st);
	schedule_apply(st, reload_bar);
}

static void on_wall_ui_status(const char *msg, void *data)
{
	set_status(data, msg);
}

/* ---------- 4. 操作栏按钮回调 ---------- */

static void on_launch_bar(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int ret;

	(void)btn;
	ms_config_save(&st->cfg);
	ret = ms_render_apply(&st->cfg, &st->pal);
	if (ret == 0 && ms_is_niri_session())
		ret = ms_render_deploy_user(&st->cfg, &st->pal);
	if (ret == 0)
		ret = ms_bar_launch();
	if (ret == 0)
		set_status(st, ms_is_niri_session() ?
			   "Niri 顶栏与任务栏已按最新配置重启" :
			   "预览 Waybar 已在屏幕顶部运行");
	else if (ret == -ENOENT)
		set_status(st, "未找到 waybar，请先安装 waybar");
	else
		set_status(st, "启动 Waybar 失败");
	update_bar_indicators(st);
}

static void on_stop_bar(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;

	(void)btn;
	ms_bar_stop();
	update_bar_indicators(st);
	set_status(st, "已停止托管的预览 Waybar");
}

static void on_deploy_user(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	int ret;

	(void)btn;
	ms_config_save(&st->cfg);
	ms_render_apply(&st->cfg, &st->pal);
	ret = ms_render_deploy_user(&st->cfg, &st->pal);
	if (ret == 0)
		ms_bar_reload(false);
	set_status(st, ret == 0 ?
		   "已部署到 ~/.config/waybar 与 ~/.config/niri 并热重载" :
		   "部署配置失败，请检查目录权限");
}

static void on_reset_defaults(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	char wall[MS_PATH_MAX];
	char live[MS_PATH_MAX];
	char prev[MS_PATH_MAX];
	char we_dir[MS_PATH_MAX];
	char we_as[MS_PATH_MAX];
	enum ms_wall_kind kind = st->cfg.wall_kind;
	const char *sample_src;
	struct ms_rgb seeds[MS_SEED_COUNT];
	double luma;

	(void)btn;
	snprintf(wall, sizeof(wall), "%s", st->cfg.wallpaper);
	snprintf(live, sizeof(live), "%s", st->cfg.live_wallpaper);
	snprintf(prev, sizeof(prev), "%s", st->cfg.live_preview);
	snprintf(we_dir, sizeof(we_dir), "%s", st->cfg.steam_we_dir);
	snprintf(we_as, sizeof(we_as), "%s", st->cfg.steam_we_assets);

	ms_config_defaults(&st->cfg);
	st->cfg.wall_kind = kind;
	snprintf(st->cfg.wallpaper, sizeof(st->cfg.wallpaper), "%s", wall);
	snprintf(st->cfg.live_wallpaper, sizeof(st->cfg.live_wallpaper),
		 "%s", live);
	snprintf(st->cfg.live_preview, sizeof(st->cfg.live_preview),
		 "%s", prev);
	snprintf(st->cfg.steam_we_dir, sizeof(st->cfg.steam_we_dir),
		 "%s", we_dir);
	snprintf(st->cfg.steam_we_assets, sizeof(st->cfg.steam_we_assets),
		 "%s", we_as);

	sample_src = ms_config_active_preview(&st->cfg);
	luma = st->cfg.wall_luma;
	if (sample_src[0] != '\0' &&
	    ms_palette_sample_image(sample_src, seeds, &luma) == 0) {
		memcpy(st->cfg.seeds, seeds, sizeof(seeds));
		st->cfg.wall_luma = luma;
	}
	sync_widgets_from_cfg(st);
	schedule_apply(st, true);
	set_status(st, ms_tr("已恢复默认 Android 17 / Material 3 参数",
			     "Restored default Android 17 / Material 3"));
}

/* ---------- 5. Android 17 Expressive 列表瓦片构造器 ---------- */

static const char *tile_pos_class(enum ms_tile_pos pos)
{
	switch (pos) {
	case MS_TILE_TOP:
		return "ms-tile-top";
	case MS_TILE_MID:
		return "ms-tile-mid";
	case MS_TILE_BOT:
		return "ms-tile-bot";
	default:
		return "ms-tile-single";
	}
}

static GtkWidget *make_group_box(const char *title)
{
	GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *lbl = gtk_label_new(title);

	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
	gtk_widget_add_css_class(lbl, "ms-group-title");
	gtk_box_append(GTK_BOX(wrap), lbl);
	return wrap;
}

static GtkWidget *make_tile(const char *icon, const char *title,
			    const char *sub, enum ms_tile_pos pos,
			    GtkWidget *ctrl)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(icon, 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl = gtk_label_new(sub);

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, tile_pos_class(pos));
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
	gtk_widget_set_hexpand(badge, FALSE);
	gtk_widget_set_halign(badge, GTK_ALIGN_START);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 36, 36);
	gtk_widget_set_halign(ico, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(ico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_widget_set_valign(txt, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(txt), tl);
	if (sub && sub[0] != '\0')
		gtk_box_append(GTK_BOX(txt), sl);

	gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), ctrl);
	return row;
}

static GtkWidget *make_seg_group(const char *const *labels, int count,
				 GtkWidget **out_btns, GCallback cb,
				 struct ms_app_state *st)
{
	GtkWidget *grp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
	int i;

	gtk_widget_add_css_class(grp, "ms-seg-group");
	for (i = 0; i < count; ++i) {
		GtkWidget *b = gtk_button_new_with_label(labels[i]);

		gtk_widget_add_css_class(b, "ms-seg-btn");
		set_pointer(b);
		g_object_set_data(G_OBJECT(b), "seg-val", GINT_TO_POINTER(i));
		g_signal_connect(b, "clicked", cb, st);
		gtk_box_append(GTK_BOX(grp), b);
		out_btns[i] = b;
	}
	return grp;
}

static void add_int_tile(struct ms_app_state *st, GtkWidget *grp,
			 const char *icon, const char *title,
			 enum ms_tile_pos pos, int *target,
			 double lo, double hi, bool restart)
{
	GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *sc = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
						 lo, hi, 1.0);
	GtkWidget *val = gtk_label_new("");
	struct ms_slider_bind *b;

	if (st->slider_cnt >= MS_MAX_SLIDERS)
		return;
	gtk_scale_set_draw_value(GTK_SCALE(sc), FALSE);
	gtk_widget_set_size_request(sc, 190, -1);
	set_pointer(sc);
	gtk_widget_add_css_class(val, "ms-value");
	gtk_label_set_xalign(GTK_LABEL(val), 0.5);

	gtk_box_append(GTK_BOX(wrap), sc);
	gtk_box_append(GTK_BOX(wrap), val);
	gtk_box_append(GTK_BOX(grp), make_tile(icon, title, "", pos, wrap));

	b = &st->sliders[st->slider_cnt++];
	b->scale = sc;
	b->val_label = val;
	b->int_ptr = target;
	b->dbl_ptr = NULL;
	b->unit = MS_UNIT_PX;
	b->needs_restart = restart;
	g_signal_connect(sc, "value-changed",
			 G_CALLBACK(on_slider_changed), st);
}

static void add_dbl_tile(struct ms_app_state *st, GtkWidget *grp,
			 const char *icon, const char *title,
			 const char *sub, enum ms_tile_pos pos,
			 double *target, double lo, double hi, double step,
			 enum ms_val_unit unit, bool restart)
{
	GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *sc = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
						 lo, hi, step);
	GtkWidget *val = gtk_label_new("");
	struct ms_slider_bind *b;

	if (st->slider_cnt >= MS_MAX_SLIDERS)
		return;
	gtk_scale_set_draw_value(GTK_SCALE(sc), FALSE);
	gtk_widget_set_size_request(sc, 190, -1);
	set_pointer(sc);
	gtk_widget_add_css_class(val, "ms-value");
	gtk_label_set_xalign(GTK_LABEL(val), 0.5);

	gtk_box_append(GTK_BOX(wrap), sc);
	gtk_box_append(GTK_BOX(wrap), val);
	gtk_box_append(GTK_BOX(grp), make_tile(icon, title, sub, pos, wrap));

	b = &st->sliders[st->slider_cnt++];
	b->scale = sc;
	b->val_label = val;
	b->int_ptr = NULL;
	b->dbl_ptr = target;
	b->unit = unit;
	b->needs_restart = restart;
	g_signal_connect(sc, "value-changed",
			 G_CALLBACK(on_slider_changed), st);
}

static void add_switch_tile(struct ms_app_state *st, GtkWidget *grp,
			    const char *icon, const char *title,
			    const char *sub, enum ms_tile_pos pos,
			    unsigned int bit, bool restart)
{
	GtkWidget *sw = gtk_switch_new();
	struct ms_switch_bind *b;

	if (st->switch_cnt >= MS_MAX_SWITCHES)
		return;
	set_pointer(sw);
	gtk_box_append(GTK_BOX(grp), make_tile(icon, title, sub, pos, sw));

	b = &st->switches[st->switch_cnt++];
	b->sw = sw;
	b->bit = bit;
	b->needs_restart = restart;
	g_signal_connect(sw, "state-set", G_CALLBACK(on_switch_set), st);
}

static GtkWidget *make_scroll_page(GtkWidget **body_out)
{
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_widget_set_margin_end(body, 6);
	gtk_widget_set_margin_bottom(body, 8);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	*body_out = body;
	return scr;
}

/* ---------- 6. 四个 Material 3 Expressive 设置页 ---------- */

static GtkWidget *build_appearance_page(struct ms_app_state *st)
{
	const char *themes[3];
	GtkWidget *g1 = make_group_box(
		ms_tr("主题与动态取色", "Theme & Dynamic Color"));
	GtkWidget *seg;
	struct ms_wall_ui_hooks hooks = {
		.on_apply = on_wall_ui_apply,
		.on_status = on_wall_ui_status,
		.user_data = st,
	};

	themes[0] = ms_tr("深色", "Dark");
	themes[1] = ms_tr("浅色", "Light");
	themes[2] = ms_tr("自动", "Auto");
	seg = make_seg_group(themes, 3, st->theme_btns,
			     G_CALLBACK(on_theme_seg_clicked), st);
	gtk_box_append(GTK_BOX(g1), make_tile(
		"wb_sunny", ms_tr("明暗主题模式", "Theme Mode"),
		ms_tr("自动模式将依据壁纸平均亮度智能切换深浅",
		      "Auto switches dark/light based on wallpaper brightness"),
		MS_TILE_TOP, seg));
	add_switch_tile(st, g1, "wallpaper",
			ms_tr("选壁纸时同步更换系统壁纸",
			      "Apply Wallpaper to Desktop"),
			ms_tr("静态走桌面壁纸，动态走自研渲染并同步 Overview",
			      "Applies static or built-in live wallpaper"),
			MS_TILE_MID, MS_MOD_APPLY_WALL, false);
	add_dbl_tile(st, g1, "palette",
		     ms_tr("动态色板饱和度增强", "Dynamic Palette Chroma"),
		     ms_tr("调节 Material 3 主色与点缀色鲜艳程度",
			   "Adjust vividness of Material 3 accent colors"),
		     MS_TILE_MID, &st->cfg.chroma_boost, 0.60, 1.40, 0.05,
		     MS_UNIT_MULT, false);
	add_dbl_tile(st, g1, "tune",
		     ms_tr("表面混入壁纸主色强度", "Surface Wallpaper Tint"),
		     ms_tr("控制毛玻璃表面带入壁纸色调的比例",
			   "Tint ratio blended into frosted surfaces"),
		     MS_TILE_BOT, &st->cfg.surface_tint, 0.04, 0.45, 0.01,
		     MS_UNIT_PCT, false);

	st->wall_page = ms_wall_ui_create(g1, &st->cfg, &hooks);
	return st->wall_page;
}

static GtkWidget *build_layout_page(struct ms_app_state *st)
{
	const char *styles[2];
	const char *ws_style_labels[3];
	const char *ws_labels[3];
	const char *dock_labels[3];
	const char *dock_pos_labels[3];
	GtkWidget *body;
	GtkWidget *page = make_scroll_page(&body);
	GtkWidget *g1 = make_group_box(
		ms_tr("顶栏与任务栏形态", "Bar & Dock Style"));
	GtkWidget *g2 = make_group_box(
		ms_tr("顶栏功能模块开关", "Top Bar Modules"));
	GtkWidget *seg_style;
	GtkWidget *seg_ws_style;
	GtkWidget *seg_ws;
	GtkWidget *seg_dock;
	GtkWidget *seg_dock_pos;

	styles[0] = ms_tr("悬浮胶囊岛", "Islands");
	styles[1] = ms_tr("磨砂通栏", "Full Bar");
	ws_style_labels[0] = ms_tr("收缩胶囊", "Compact");
	ws_style_labels[1] = ms_tr("完整列表", "Full List");
	ws_style_labels[2] = ms_tr("不显示", "Hidden");
	ws_labels[0] = ms_tr("自动", "Auto");
	ws_labels[1] = ms_tr("Niri 原生", "Niri Native");
	ws_labels[2] = ms_tr("预览胶囊", "Preview");
	dock_labels[0] = ms_tr("常驻显示", "Always");
	dock_labels[1] = ms_tr("自动收起", "Auto-Hide");
	dock_labels[2] = ms_tr("永远隐藏", "Hidden");
	dock_pos_labels[0] = ms_tr("底部", "Bottom");
	dock_pos_labels[1] = ms_tr("左侧", "Left");
	dock_pos_labels[2] = ms_tr("右侧", "Right");

	seg_style = make_seg_group(styles, 2, st->style_btns,
				   G_CALLBACK(on_style_seg_clicked), st);
	seg_ws_style = make_seg_group(ws_style_labels, 3, st->ws_style_btns,
				      G_CALLBACK(on_ws_style_seg_clicked), st);
	seg_ws = make_seg_group(ws_labels, 3, st->ws_btns,
				G_CALLBACK(on_ws_seg_clicked), st);
	seg_dock = make_seg_group(dock_labels, 3, st->dock_mode_btns,
				  G_CALLBACK(on_dock_mode_seg_clicked), st);
	seg_dock_pos = make_seg_group(dock_pos_labels, 3, st->dock_pos_btns,
				      G_CALLBACK(on_dock_pos_seg_clicked), st);
	gtk_box_append(GTK_BOX(g1), make_tile(
		"dashboard", ms_tr("顶栏几何形态", "Bar Geometry"),
		ms_tr("在 Android 17 三岛悬浮与整条磨砂通栏间一键切换",
		      "Switch between floating islands and full frosted bar"),
		MS_TILE_TOP, seg_style));
	gtk_box_append(GTK_BOX(g1), make_tile(
		"view_carousel", ms_tr("左上角工作区显示", "Workspace Display"),
		ms_tr("收缩胶囊仅占单枚徽章（滚轮切页、点击概览），"
		      "也可切回完整列表或彻底隐藏",
		      "Compact single pill (scroll switch, click overview), "
		      "full list, or hidden"),
		MS_TILE_MID, seg_ws_style));
	gtk_box_append(GTK_BOX(g1), make_tile(
		"desktop_windows", ms_tr("工作区后端模式", "Workspace Mode"),
		ms_tr("自动模式：Niri 用原生工作区，Plasma 下用交互演示胶囊",
		      "Auto uses native Niri workspaces when in Niri"),
		MS_TILE_MID, seg_ws));
	gtk_box_append(GTK_BOX(g1), make_tile(
		"dock", ms_tr("任务栏显示模式", "Dock Display Mode"),
		ms_tr("自动收起不占工作区（贴边滑出）；永远隐藏不占空间，"
		      "单按 Win 键呼出 / 再按收回",
		      "Auto-hide reveals on edge; Hidden reserves 0px "
		      "and toggles on single Super tap"),
		MS_TILE_MID, seg_dock));
	gtk_box_append(GTK_BOX(g1), make_tile(
		"open_with", ms_tr("任务栏停靠位置", "Dock Position"),
		ms_tr("自定义任务栏停靠在屏幕底部、左侧（Ubuntu 风格）"
		      "或右侧",
		      "Dock at bottom, left (Ubuntu style), or right edge"),
		MS_TILE_BOT, seg_dock_pos));
	gtk_box_append(GTK_BOX(body), g1);

	add_switch_tile(st, g2, "notifications",
			ms_tr("通知中心入口按钮", "Notification Center Button"),
			ms_tr("位于启动器右侧，秒开查看全部历史通知与勿扰开关",
			      "Quick-open notification history & DND"),
			MS_TILE_TOP, MS_MOD_NOTIF, false);
	add_switch_tile(st, g2, "content_paste",
			ms_tr("剪贴板历史入口按钮", "Clipboard History Button"),
			ms_tr("收录复制过的文字与图片，点击复制按钮即可复用",
			      "Quick-open clipboard history with 1-click copy"),
			MS_TILE_MID, MS_MOD_CLIPBOARD, false);
	add_switch_tile(st, g2, "devices",
			ms_tr("设备与分区入口按钮", "Devices & Storage Button"),
			ms_tr("查看全部分区空间及 USB / Android 手机连接状态",
			      "View disk partitions and USB/Android status"),
			MS_TILE_MID, MS_MOD_DEVICES, false);
	add_switch_tile(st, g2, "desktop_windows",
			ms_tr("当前活动窗口标题", "Focused Window Title"),
			ms_tr("左侧显示当前焦点应用窗口名称",
			      "Show active window title on the left"),
			MS_TILE_MID, MS_MOD_WINDOW, false);
	add_switch_tile(st, g2, "music_note",
			ms_tr("媒体播放胶囊 (MPRIS)", "Media Pill (MPRIS)"),
			ms_tr("播放音乐/视频时自动高亮显示 tertiary 点缀胶囊",
			      "Display now-playing media pill"),
			MS_TILE_MID, MS_MOD_MEDIA, false);
	add_switch_tile(st, g2, "memory",
			ms_tr("系统监控胶囊 (CPU / 内存)",
			      "System Metrics (CPU / RAM)"),
			ms_tr("以等宽数字实时显示处理器与内存占用",
			      "Show live CPU & memory usage"),
			MS_TILE_MID, MS_MOD_METRICS, false);
	add_switch_tile(st, g2, "wifi",
			ms_tr("网络快捷状态芯片", "Network Status Chip"),
			ms_tr("显示有线 / Wi-Fi 连接状态，点击弹出网络管理",
			      "Show Ethernet / Wi-Fi status, click to manage"),
			MS_TILE_MID, MS_MOD_NETWORK, false);
	add_switch_tile(st, g2, "bluetooth",
			ms_tr("蓝牙快捷状态芯片", "Bluetooth Quick Chip"),
			ms_tr("点击弹出蓝牙控制中心，快速开关与配对连接设备",
			      "Click to open Bluetooth control & pairing"),
			MS_TILE_MID, MS_MOD_BLUETOOTH, false);
	add_switch_tile(st, g2, "volume_up",
			ms_tr("PipeWire 音量芯片", "PipeWire Volume Chip"),
			ms_tr("左键一键静音、滚轮调音量、右键弹出音频控制中心",
			      "Click mute, scroll volume, right audio panel"),
			MS_TILE_MID, MS_MOD_AUDIO, false);
	add_switch_tile(st, g2, "mic",
			ms_tr("麦克风状态芯片", "Microphone Status Chip"),
			ms_tr("左键一键静音、右键弹出音频控制中心、滚轮调增益",
			      "Click mute, right audio panel, scroll gain"),
			MS_TILE_MID, MS_MOD_MIC, false);
	add_switch_tile(st, g2, "system_update_alt",
			ms_tr("软件与控制中心入口芯片",
			      "Software & Control Hub Chip"),
			ms_tr("点击直接打开跨发行版软件更新/安装/卸载窗口",
			      "Click to open cross-distro Software Hub"),
			MS_TILE_MID, MS_MOD_UPDATES, false);
	add_switch_tile(st, g2, "apps",
			ms_tr("系统托盘图标区", "System Tray"),
			ms_tr("收纳后台常驻应用托盘图标",
			      "Host background application tray icons"),
			MS_TILE_MID, MS_MOD_TRAY, true);
	add_switch_tile(st, g2, "schedule",
			ms_tr("顶栏时钟显示秒数", "Show Seconds in Clock"),
			ms_tr("开启后以 HH:MM:SS 每秒刷新中央时钟胶囊",
			      "Display HH:MM:SS in center clock pill"),
			MS_TILE_BOT, MS_MOD_CLOCK_SECS, false);
	gtk_box_append(GTK_BOX(body), g2);
	return page;
}

static GtkWidget *build_metrics_page(struct ms_app_state *st)
{
	GtkWidget *body;
	GtkWidget *page = make_scroll_page(&body);
	GtkWidget *g1 = make_group_box(
		ms_tr("排版与字体", "Typography & Fonts"));
	GtkWidget *g2 = make_group_box(
		ms_tr("顶栏几何尺寸与间距", "Bar Metrics & Spacing"));
	GtkWidget *font_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

	st->font_dd = gtk_drop_down_new_from_strings(font_presets);
	set_pointer(st->font_dd);
	st->font_entry = gtk_entry_new();
	gtk_widget_set_size_request(st->font_entry, 145, -1);
	gtk_box_append(GTK_BOX(font_row), st->font_dd);
	gtk_box_append(GTK_BOX(font_row), st->font_entry);
	gtk_box_append(GTK_BOX(g1), make_tile(
		"tune", ms_tr("界面字体族", "UI Font Family"),
		ms_tr("可直接从下拉菜单选择或手动输入任意系统字体名并回车",
		      "Pick a preset or enter any installed font name"),
		MS_TILE_TOP, font_row));

	g_signal_connect(st->font_dd, "notify::selected",
			 G_CALLBACK(on_font_dd_changed), st);
	g_signal_connect(st->font_entry, "activate",
			 G_CALLBACK(on_font_entry_activate), st);

	add_int_tile(st, g1, "tune", ms_tr("正文字号", "Body Font Size"),
		     MS_TILE_MID, &st->cfg.font_size, 11, 20, false);
	add_int_tile(st, g1, "widgets",
		     ms_tr("Material 图标字号", "Material Icon Size"),
		     MS_TILE_BOT, &st->cfg.icon_size, 13, 24, false);
	gtk_box_append(GTK_BOX(body), g1);

	add_int_tile(st, g2, "dashboard", ms_tr("顶栏高度", "Top Bar Height"),
		     MS_TILE_TOP, &st->cfg.bar_height, 28, 54, true);
	add_int_tile(st, g2, "layers",
		     ms_tr("任务栏尺寸（高/宽）", "Dock Size (H / W)"),
		     MS_TILE_MID, &st->cfg.dock_height, 36, 76, false);
	add_int_tile(st, g2, "dashboard", ms_tr("顶部外边距", "Top Margin"),
		     MS_TILE_MID, &st->cfg.margin_top, 0, 24, true);
	add_int_tile(st, g2, "dashboard", ms_tr("左右外边距", "Side Margin"),
		     MS_TILE_MID, &st->cfg.margin_side, 0, 36, true);
	add_int_tile(st, g2, "widgets",
		     ms_tr("悬浮岛 / 通栏圆角", "Island / Bar Radius"),
		     MS_TILE_MID, &st->cfg.island_radius, 0, 26, false);
	add_int_tile(st, g2, "widgets",
		     ms_tr("内嵌胶囊圆角", "Chip Corner Radius"),
		     MS_TILE_MID, &st->cfg.chip_radius, 4, 22, false);
	add_int_tile(st, g2, "tune", ms_tr("模块间距", "Module Spacing"),
		     MS_TILE_MID, &st->cfg.module_gap, 2, 18, false);
	add_int_tile(st, g2, "tune",
		     ms_tr("芯片水平内边距", "Chip Horizontal Padding"),
		     MS_TILE_BOT, &st->cfg.chip_pad_x, 6, 20, false);
	gtk_box_append(GTK_BOX(body), g2);
	return page;
}

static GtkWidget *build_glass_page(struct ms_app_state *st)
{
	GtkWidget *body;
	GtkWidget *page = make_scroll_page(&body);
	GtkWidget *g1 = make_group_box(
		ms_tr("Android 17 磨砂玻璃层次", "Frosted Glass Layers"));
	GtkWidget *g2 = make_group_box(ms_tr(
		"Niri 26.04 原生高斯模糊联动", "Niri Native Backdrop Blur"));
	GtkWidget *hint;

	add_dbl_tile(st, g1, "widgets",
		     ms_tr("顶栏 / 悬浮岛背景不透明度", "Bar / Island Opacity"),
		     ms_tr("调低以透出底层壁纸与窗口模糊质感",
			   "Lower opacity reveals wallpaper & backdrop blur"),
		     MS_TILE_TOP, &st->cfg.bar_alpha, 0.25, 1.00, 0.02,
		     MS_UNIT_PCT, false);
	add_dbl_tile(st, g1, "widgets",
		     ms_tr("内嵌胶囊不透明度", "Inner Chip Opacity"),
		     ms_tr("控制时钟、媒体与快捷状态胶囊的实体感",
			   "Controls solidity of clock, media & status chips"),
		     MS_TILE_MID, &st->cfg.chip_alpha, 0.30, 1.00, 0.02,
		     MS_UNIT_PCT, false);
	add_dbl_tile(st, g1, "wb_sunny",
		     ms_tr("玻璃高光描边强度", "Glass Highlight Border"),
		     ms_tr("Android 17 顶边镜面发丝线与外框可见度",
			   "Specular rim and subtle border visibility"),
		     MS_TILE_BOT, &st->cfg.border_alpha, 0.00, 0.45, 0.02,
		     MS_UNIT_PCT, false);
	gtk_box_append(GTK_BOX(body), g1);

	add_switch_tile(st, g2, "palette",
			ms_tr("启用 Niri 26.04 原生毛玻璃模糊",
			      "Enable Niri Native Backdrop Blur"),
			ms_tr("写入 layer-rule background-effect blur 规则",
			      "Writes layer-rule background-effect blur rules"),
			MS_TILE_TOP, MS_MOD_NIRI_BLUR, false);
	add_dbl_tile(st, g2, "tune",
		     ms_tr("Niri 模糊噪点纹理", "Blur Noise Grain"),
		     ms_tr("添加细微颗粒噪点以消除毛玻璃色带",
			   "Adds subtle grain to avoid color banding"),
		     MS_TILE_MID, &st->cfg.blur_noise, 0.00, 0.15, 0.01,
		     MS_UNIT_DEC2, false);
	add_dbl_tile(st, g2, "palette",
		     ms_tr("Niri 模糊背景饱和度", "Blur Backdrop Saturation"),
		     ms_tr("放大透过毛玻璃呈现的壁纸色彩鲜明度",
			   "Boosts wallpaper vibrancy behind frosted blur"),
		     MS_TILE_BOT, &st->cfg.blur_saturation, 0.80, 2.50, 0.05,
		     MS_UNIT_MULT, false);
	gtk_box_append(GTK_BOX(body), g2);

	hint = gtk_label_new(ms_tr(
		"提示：整条磨砂通栏下 Niri 26.04 会对整条 Waybar 启用模糊；"
		"分离式悬浮岛模式下仅对弹出菜单模糊。\n"
		"在 ~/.config/niri/config.kdl 加入 include "
		"\"material-shell.kdl\" 即可同步焦点环颜色与模糊效果。",
		"Tip: Full-bar mode blurs the entire Waybar; island mode "
		"blurs popups and overlays.\n"
		"Include \"material-shell.kdl\" in ~/.config/niri/config.kdl "
		"to sync focus ring colors and backdrop blur."));
	gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
	gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
	gtk_widget_add_css_class(hint, "ms-tile");
	gtk_widget_add_css_class(hint, "ms-tile-single");
	gtk_widget_add_css_class(hint, "ms-muted");
	gtk_box_append(GTK_BOX(body), hint);
	return page;
}

/* ---------- 7. 左侧 Material 3 Navigation Rail 与主窗口装配 ---------- */

static GtkWidget *make_nav_button(struct ms_app_state *st, int idx,
				  const char *icon, const char *label)
{
	GtkWidget *btn = gtk_button_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *ico = make_micon(icon, 13);
	GtkWidget *lbl = gtk_label_new(label);

	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
	gtk_box_append(GTK_BOX(row), ico);
	gtk_box_append(GTK_BOX(row), lbl);
	gtk_button_set_child(GTK_BUTTON(btn), row);
	gtk_widget_add_css_class(btn, "ms-nav-btn");
	set_pointer(btn);
	g_object_set_data(G_OBJECT(btn), "nav-idx", GINT_TO_POINTER(idx));
	g_signal_connect(btn, "clicked", G_CALLBACK(on_nav_clicked), st);
	st->nav_btns[idx] = btn;
	return btn;
}

static GtkWidget *make_brand_logo_widget(void)
{
	const char *svg = ms_render_app_icon_svg();
	GInputStream *stream;
	GdkPixbuf *pb;
	GdkTexture *tex;
	GtkWidget *img;

	stream = g_memory_input_stream_new_from_data(svg, (gssize)strlen(svg),
						     NULL);
	pb = gdk_pixbuf_new_from_stream_at_scale(stream, 80, 80, TRUE,
						 NULL, NULL);
	g_object_unref(stream);
	if (!pb)
		return make_micon("settings", 20);
	G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	tex = gdk_texture_new_for_pixbuf(pb);
	G_GNUC_END_IGNORE_DEPRECATIONS
	g_object_unref(pb);
	if (!tex)
		return make_micon("settings", 20);
	img = gtk_image_new_from_paintable(GDK_PAINTABLE(tex));
	g_object_unref(tex);
	gtk_image_set_pixel_size(GTK_IMAGE(img), 40);
	return img;
}

static GtkWidget *build_nav_rail(struct ms_app_state *st)
{
	GtkWidget *rail = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *brand = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *bico_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *bico = make_brand_logo_widget();
	GtkWidget *btxt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
	GtkWidget *bt = gtk_label_new("Material Shell");
	GtkWidget *bs = gtk_label_new("Android 17 / Waybar");
	GtkWidget *nav_scr = gtk_scrolled_window_new();
	GtkWidget *nav_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *stop_btn = gtk_button_new_with_label(
		ms_tr("停止预览顶栏", "Stop Preview Bar"));

	gtk_widget_set_size_request(rail, 226, -1);
	gtk_widget_add_css_class(rail, "ms-rail");

	gtk_widget_add_css_class(bico_box, "ms-brand-icon");
	gtk_widget_set_size_request(bico_box, 40, 40);
	gtk_widget_set_hexpand(bico_box, FALSE);
	gtk_widget_set_halign(bico_box, GTK_ALIGN_START);
	gtk_widget_set_valign(bico_box, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(bico, 40, 40);
	gtk_widget_set_halign(bico, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(bico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(bico_box), bico);
	gtk_label_set_xalign(GTK_LABEL(bt), 0.0);
	gtk_label_set_xalign(GTK_LABEL(bs), 0.0);
	gtk_widget_add_css_class(bt, "ms-brand-title");
	gtk_widget_add_css_class(bs, "ms-brand-sub");
	gtk_box_append(GTK_BOX(btxt), bt);
	gtk_box_append(GTK_BOX(btxt), bs);
	gtk_box_append(GTK_BOX(brand), bico_box);
	gtk_box_append(GTK_BOX(brand), btxt);
	gtk_widget_set_margin_bottom(brand, 6);
	gtk_box_append(GTK_BOX(rail), brand);

	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 0, "palette", ms_tr("外观与壁纸", "Appearance")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 1, "dashboard", ms_tr("顶栏形态与模块", "Top Bar")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 2, "tune", ms_tr("字体与尺寸间距", "Typography")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 3, "widgets", ms_tr("透明与磨砂", "Glass & Blur")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 4, "category", ms_tr("应用图标风格", "App Icons")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 5, "settings", ms_tr("系统设置", "System")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 6, "apps", ms_tr("默认应用", "Default Apps")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 7, "keyboard", ms_tr("快捷键", "Keybindings")));
	gtk_box_append(GTK_BOX(nav_list), make_nav_button(
		st, 8, "code", ms_tr("开发者选项", "Developer")));

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(nav_scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(nav_scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(nav_scr), nav_list);
	gtk_box_append(GTK_BOX(rail), nav_scr);

	st->rail_pill = gtk_label_new(
		ms_tr("预览顶栏未启动", "Preview Bar Stopped"));
	gtk_widget_add_css_class(st->rail_pill, "ms-status-pill");
	gtk_box_append(GTK_BOX(rail), st->rail_pill);

	st->launch_btn = gtk_button_new_with_label(
		ms_tr("启动预览顶栏", "Start Preview Bar"));
	gtk_widget_add_css_class(st->launch_btn, "ms-primary");
	set_pointer(st->launch_btn);
	g_signal_connect(st->launch_btn, "clicked",
			 G_CALLBACK(on_launch_bar), st);
	gtk_box_append(GTK_BOX(rail), st->launch_btn);

	gtk_widget_add_css_class(stop_btn, "ms-tonal");
	set_pointer(stop_btn);
	g_signal_connect(stop_btn, "clicked", G_CALLBACK(on_stop_bar), st);
	gtk_box_append(GTK_BOX(rail), stop_btn);
	return rail;
}

static void on_win_minimize(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;

	(void)btn;
	gtk_window_minimize(GTK_WINDOW(st->win));
}

static void on_win_maximize(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;
	GtkWindow *w = GTK_WINDOW(st->win);

	(void)btn;
	if (gtk_window_is_maximized(w))
		gtk_window_unmaximize(w);
	else
		gtk_window_maximize(w);
}

static void on_win_close(GtkButton *btn, gpointer data)
{
	struct ms_app_state *st = data;

	(void)btn;
	gtk_window_close(GTK_WINDOW(st->win));
}

static GtkWidget *make_win_ctrl(const char *glyph, bool is_close,
				GCallback cb, struct ms_app_state *st)
{
	GtkWidget *b = gtk_button_new();

	gtk_button_set_child(GTK_BUTTON(b), make_micon(glyph, 12));
	gtk_widget_add_css_class(b, "ms-win-btn");
	if (is_close)
		gtk_widget_add_css_class(b, "ms-win-close");
	set_pointer(b);
	g_signal_connect(b, "clicked", cb, st);
	return b;
}

static GtkWidget *build_headerbar(struct ms_app_state *st)
{
	GtkWidget *hb = gtk_header_bar_new();
	GtkWidget *title = gtk_label_new(
		ms_tr("Material Shell 设置中心", "Material Shell Settings"));
	GtkWidget *wbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

	/*
	 * 禁用原生混叠的 Breeze 窗口按钮，改用自绘 Material 3 圆形按钮；
	 * 原顶栏「恢复默认」与「部署到 ~/.config」已收口至「开发者选项」页。
	 */
	gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(hb), FALSE);
	gtk_widget_add_css_class(hb, "ms-header");
	gtk_widget_add_css_class(title, "ms-brand-title");
	gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hb), title);

	gtk_box_append(GTK_BOX(wbox), make_win_ctrl(
		"remove", false, G_CALLBACK(on_win_minimize), st));
	gtk_box_append(GTK_BOX(wbox), make_win_ctrl(
		"crop_square", false, G_CALLBACK(on_win_maximize), st));
	gtk_box_append(GTK_BOX(wbox), make_win_ctrl(
		"close", true, G_CALLBACK(on_win_close), st));
	gtk_widget_set_margin_start(wbox, 8);

	gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), wbox);
	return hb;
}

static gboolean on_lang_rebuild_idle(gpointer data);

static void on_icon_ui_notify(const char *msg, bool save_cfg, void *data)
{
	struct ms_app_state *st = data;

	if (save_cfg)
		ms_config_save(&st->cfg);
	if (msg)
		set_status(st, msg);
}

static void on_sys_ui_notify(const char *msg, bool apply_niri, void *data)
{
	struct ms_app_state *st = data;

	if (st->cfg.ui_lang != ms_i18n_get_lang()) {
		ms_i18n_set_lang(st->cfg.ui_lang);
		ms_config_save(&st->cfg);
		ms_shell_ipc_send("reload");
		if (st->lang_idle_id == 0)
			st->lang_idle_id = g_idle_add(on_lang_rebuild_idle, st);
		return;
	}
	if (apply_niri)
		schedule_apply(st, false);
	else
		ms_config_save(&st->cfg);
	if (msg)
		set_status(st, msg);
}

static void on_defapp_ui_notify(const char *msg, void *data)
{
	struct ms_app_state *st = data;

	if (msg)
		set_status(st, msg);
}

static void on_dev_hook_deploy(void *data)
{
	on_deploy_user(NULL, data);
}

static void on_dev_hook_reset(void *data)
{
	struct ms_app_state *st = data;
	enum ms_ui_lang prev_lang = st->cfg.ui_lang;

	on_reset_defaults(NULL, st);
	if (st->cfg.ui_lang != prev_lang) {
		ms_i18n_set_lang(st->cfg.ui_lang);
		if (st->lang_idle_id == 0)
			st->lang_idle_id = g_idle_add(on_lang_rebuild_idle, st);
	}
}

static void on_dev_hook_status(const char *msg, void *data)
{
	set_status(data, msg);
}

static void on_window_destroy(GtkWidget *w, gpointer data)
{
	struct ms_app_state *st = data;

	(void)w;
	st->status_label = NULL;
	st->rail_pill = NULL;
	st->launch_btn = NULL;
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->local_rot_id != 0) {
		g_source_remove(st->local_rot_id);
		st->local_rot_id = 0;
	}
	if (st->ext_reload_id != 0) {
		g_source_remove(st->ext_reload_id);
		st->ext_reload_id = 0;
	}
	if (st->boot_idle_id != 0) {
		g_source_remove(st->boot_idle_id);
		st->boot_idle_id = 0;
	}
	if (st->lang_idle_id != 0) {
		g_source_remove(st->lang_idle_id);
		st->lang_idle_id = 0;
	}
	if (st->sync_source != 0) {
		g_source_remove(st->sync_source);
		st->sync_source = 0;
		/* 窗口关闭前立即落盘并热重载，防止防抖窗口内丢失主题切换 */
		on_debounced_apply(st);
	}
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->css));
		g_object_unref(st->css);
		st->css = NULL;
	}
}

/*
 * ensure_page_built - 按需懒构造指定索引的导航页并挂载到占位槽位
 *
 * 首次打开窗口仅构造当前页以压缩冷启动耗时，其余页面随后由空闲预建补齐。
 */
static void ensure_page_built(struct ms_app_state *st, int idx)
{
	GtkWidget *page = NULL;

	if (idx < 0 || idx >= MS_NAV_COUNT || st->page_built[idx])
		return;
	if (!st->page_slots[idx])
		return;
	st->page_built[idx] = true;

	switch (idx) {
	case 0:
		page = build_appearance_page(st);
		break;
	case 1:
		page = build_layout_page(st);
		break;
	case 2:
		page = build_metrics_page(st);
		break;
	case 3:
		page = build_glass_page(st);
		break;
	case 4:
		st->icon_page = ms_icon_ui_create(GTK_WINDOW(st->win),
						  &st->cfg, &st->pal,
						  on_icon_ui_notify, st);
		page = st->icon_page;
		break;
	case 5:
		st->sys_page = ms_sys_ui_create(&st->cfg,
						on_sys_ui_notify, st);
		page = st->sys_page;
		break;
	case 6:
		st->defapp_page = ms_default_apps_ui_create(
			GTK_WINDOW(st->win), on_defapp_ui_notify, st);
		page = st->defapp_page;
		break;
	case 7:
		st->kb_page = ms_keybinds_ui_create(
			GTK_WINDOW(st->win), &st->cfg,
			on_defapp_ui_notify, st);
		page = st->kb_page;
		break;
	case 8: {
		struct ms_dev_ui_hooks hooks = {
			.on_deploy = on_dev_hook_deploy,
			.on_reset = on_dev_hook_reset,
			.on_status = on_dev_hook_status,
			.user_data = st,
		};

		st->dev_page = ms_dev_ui_create(GTK_WINDOW(st->win),
						&st->cfg, &hooks);
		page = st->dev_page;
		break;
	}
	default:
		break;
	}
	if (!page)
		return;
	gtk_widget_set_vexpand(page, TRUE);
	gtk_box_append(GTK_BOX(st->page_slots[idx]), page);
	sync_widgets_from_cfg(st);
	if (idx == 4 && st->icon_page)
		ms_icon_ui_sync(st->icon_page);
}

static void trigger_page_enter(struct ms_app_state *st, int idx)
{
	if (idx == 4 && st->icon_page)
		ms_icon_ui_on_enter(st->icon_page);
	else if (idx == 5 && st->sys_page)
		ms_sys_ui_on_enter(st->sys_page);
	else if (idx == 6 && st->defapp_page)
		ms_default_apps_ui_on_enter(st->defapp_page);
	else if (idx == 7 && st->kb_page)
		ms_keybinds_ui_on_enter(st->kb_page);
	else if (idx == 8 && st->dev_page)
		ms_dev_ui_on_enter(st->dev_page);
}

static gboolean on_post_present_boot(gpointer data)
{
	struct ms_app_state *st = data;

	st->boot_idle_id = 0;
	update_bar_indicators(st);
	trigger_page_enter(st, st->active_idx);
	/* 其余导航页严格按需点击时构建，启动期零冗余控件与图标解码开销 */
	ms_trim_heap();
	return G_SOURCE_REMOVE;
}

static int resolve_init_page_idx(const char *init_page)
{
	int i;

	if (!init_page)
		return 0;
	for (i = 0; i < MS_NAV_COUNT; ++i) {
		if (strcmp(init_page, nav_ids[i]) == 0)
			return i;
	}
	return 0;
}

static GtkWidget *build_window_content(struct ms_app_state *st)
{
	GtkWidget *split = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *main_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	int i;

	gtk_box_append(GTK_BOX(split), build_nav_rail(st));

	gtk_widget_set_hexpand(main_col, TRUE);
	gtk_widget_set_margin_top(main_col, 14);
	gtk_widget_set_margin_bottom(main_col, 12);
	gtk_widget_set_margin_start(main_col, 16);
	gtk_widget_set_margin_end(main_col, 16);

	st->preview = ms_preview_create();
	gtk_box_append(GTK_BOX(main_col), st->preview->root);

	st->stack = gtk_stack_new();
	/* Cairo 渲染下关闭双页离屏混叠过渡，左侧导航切页 0ms 瞬切零卡顿 */
	gtk_stack_set_transition_type(GTK_STACK(st->stack),
				      GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_widget_set_vexpand(st->stack, TRUE);

	/* 各页面按需惰性构建，启动首帧仅装配当前展示页以缩短冷启耗时 */
	for (i = 0; i < MS_NAV_COUNT; ++i) {
		st->page_slots[i] = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		gtk_widget_set_vexpand(st->page_slots[i], TRUE);
		gtk_stack_add_named(GTK_STACK(st->stack),
				    st->page_slots[i], nav_ids[i]);
	}
	gtk_box_append(GTK_BOX(main_col), st->stack);

	st->status_label = gtk_label_new(
		ms_tr("就绪 — 所有修改实时同步预览",
		      "Ready — All changes sync live"));
	gtk_label_set_xalign(GTK_LABEL(st->status_label), 0.0);
	gtk_widget_add_css_class(st->status_label, "ms-muted");
	gtk_box_append(GTK_BOX(main_col), st->status_label);

	gtk_box_append(GTK_BOX(split), main_col);
	return split;
}

/*
 * on_lang_rebuild_idle - 切换中英文后在空闲帧安全重建整个设置中心界面树
 *
 * 不能在下拉框信号回调内同步销毁重建父容器（触发 GTK 重入崩溃），故通过
 * g_idle_add 延后一帧清空全部页面指针与绑定表，再按当前 active_idx 恢复视图。
 */
static gboolean on_lang_rebuild_idle(gpointer data)
{
	struct ms_app_state *st = data;

	st->lang_idle_id = 0;
	if (!st->win)
		return G_SOURCE_REMOVE;
	if (st->boot_idle_id != 0) {
		g_source_remove(st->boot_idle_id);
		st->boot_idle_id = 0;
	}
	memset(st->page_built, 0, sizeof(st->page_built));
	memset(st->theme_btns, 0, sizeof(st->theme_btns));
	memset(st->style_btns, 0, sizeof(st->style_btns));
	memset(st->ws_btns, 0, sizeof(st->ws_btns));
	memset(st->ws_style_btns, 0, sizeof(st->ws_style_btns));
	memset(st->dock_mode_btns, 0, sizeof(st->dock_mode_btns));
	memset(st->dock_pos_btns, 0, sizeof(st->dock_pos_btns));
	st->font_dd = NULL;
	st->font_entry = NULL;
	st->wall_page = NULL;
	st->icon_page = NULL;
	st->sys_page = NULL;
	st->defapp_page = NULL;
	st->kb_page = NULL;
	st->dev_page = NULL;
	st->slider_cnt = 0;
	st->switch_cnt = 0;

	gtk_window_set_titlebar(GTK_WINDOW(st->win), build_headerbar(st));
	gtk_window_set_child(GTK_WINDOW(st->win), build_window_content(st));
	ms_preview_update(st->preview, &st->cfg, &st->pal);
	ensure_page_built(st, st->active_idx);
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack),
					 nav_ids[st->active_idx]);
	set_seg_active(st->nav_btns, MS_NAV_COUNT, st->active_idx);
	update_bar_indicators(st);
	trigger_page_enter(st, st->active_idx);
	set_status(st, ms_tr("已切换至简体中文（仅对 Material Shell 生效）",
			     "Switched to English (Material Shell only)"));
	return G_SOURCE_REMOVE;
}

static void on_activate(GtkApplication *app, gpointer data)
{
	struct ms_app_state *st = data;

	if (st->win) {
		gtk_window_present(GTK_WINDOW(st->win));
		return;
	}

	ms_i18n_set_lang(st->cfg.ui_lang);
	ms_render_ensure_self_icon();
	{
		GtkIconTheme *theme =
			gtk_icon_theme_get_for_display(
				gdk_display_get_default());
		char *uicons = g_build_filename(g_get_user_data_dir(),
						"icons", NULL);

		gtk_icon_theme_add_search_path(theme, uicons);
		g_free(uicons);
	}
	gtk_window_set_default_icon_name(MS_APP_ID);

	st->css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);

	st->win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(st->win), "Material Shell");
	gtk_window_set_icon_name(GTK_WINDOW(st->win), MS_APP_ID);
	gtk_window_set_titlebar(GTK_WINDOW(st->win), build_headerbar(st));
	{
		int mon_w = 0;
		int mon_h = 0;
		int def_w = 1060;
		int def_h = 780;
		int min_w = 640;
		int min_h = 460;

		/* 按当前显示器逻辑分辨率自适应，兼顾小屏/高缩放与 4K 大屏 */
		if (ms_ui_monitor_logical_size(st->win, &mon_w, &mon_h)) {
			int cap_w = (mon_w * 88) / 100;
			int cap_h = (mon_h * 86) / 100;

			if (cap_w < def_w)
				def_w = cap_w;
			if (cap_h < def_h)
				def_h = cap_h;
			if (def_w < min_w)
				min_w = def_w > 480 ? def_w : 480;
			if (def_h < min_h)
				min_h = def_h > 360 ? def_h : 360;
			if (def_w < min_w)
				def_w = min_w;
			if (def_h < min_h)
				def_h = min_h;
		}
		gtk_window_set_default_size(GTK_WINDOW(st->win), def_w, def_h);
		gtk_widget_set_size_request(st->win, min_w, min_h);
	}
	gtk_widget_add_css_class(st->win, "ms-window");
	g_signal_connect(st->win, "destroy",
			 G_CALLBACK(on_window_destroy), st);

	gtk_window_set_child(GTK_WINDOW(st->win), build_window_content(st));

	ms_palette_generate(&st->cfg, &st->pal);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	ms_preview_update(st->preview, &st->cfg, &st->pal);

	st->init_idx = resolve_init_page_idx(st->init_page);
	st->active_idx = st->init_idx;
	ensure_page_built(st, st->active_idx);
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack),
					 nav_ids[st->active_idx]);
	set_seg_active(st->nav_btns, MS_NAV_COUNT, st->active_idx);

	/* 先完成首帧呈现，再在空闲帧执行 /proc 检测与后台预建 */
	gtk_window_present(GTK_WINDOW(st->win));
	st->cfg_mon = ms_theme_watch_settings(on_ext_settings_changed, st);
	sync_local_wall_timer(st);
	st->boot_idle_id = g_idle_add(on_post_present_boot, st);
}

int ms_app_run(int argc, char **argv, const struct ms_config *init_cfg,
	       const char *init_page)
{
	struct ms_app_state *st = g_new0(struct ms_app_state, 1);
	GtkApplication *app;
	int status;

	st->cfg = *init_cfg;
	st->init_page = init_page;
	app = gtk_application_new(MS_APP_ID, G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect(app, "activate", G_CALLBACK(on_activate), st);
	status = g_application_run(G_APPLICATION(app), argc, argv);
	g_object_unref(app);
	g_free(st);
	return status;
}
