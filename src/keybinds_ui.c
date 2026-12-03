/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * keybinds_ui.c - 设置中心「快捷键」可视化管理页与全项目右上角非抢焦 Toast
 *
 * 核心交互：
 *   1. ms_show_corner_toast() 提供全局统一通知气泡：在 Wayland Layer-Shell
 *      OVERLAY 层展示且不抢焦点，按 notify_timeout_sec 自动消失；
 *      非 Layer-Shell 环境自动降级调用 notify-send。
 *   2. 快捷键页支持实时录键捕获（处理 Super/Meta/Ctrl/Alt/Shift 与滚轮事件）、
 *      即刻查重告警、新增/编辑/删除与一键恢复默认，并热重载 Niri config.kdl。
 */
#include <errno.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "i18n.h"
#include "keybinds.h"
#include "keybinds_ui.h"

#define KB_TOAST_DEFAULT_MS	3000U	/* 未配置时默认 Toast 停留时长(ms) */
#define KB_ENTRY_WIDTH		300	/* 命令行输入框固定宽度（px） */
#define KB_ALL_MODS		(GDK_SUPER_MASK | GDK_META_MASK | \
				 GDK_CONTROL_MASK | GDK_ALT_MASK | \
				 GDK_SHIFT_MASK) /* 参与录制的全部修饰位 */

/* ---------- 1. 右上角非抢焦 Material 3 通知弹窗 ---------- */

/* 全局单实例通知气泡句柄与定时销毁源（新通知到来时先替换旧通知防堆叠） */
static GtkWidget *g_active_toast;
static guint g_toast_timer;

static void close_active_toast(void)
{
	if (g_toast_timer != 0) {
		g_source_remove(g_toast_timer);
		g_toast_timer = 0;
	}
	if (g_active_toast) {
		GtkWidget *w = g_active_toast;

		g_active_toast = NULL;
		gtk_window_destroy(GTK_WINDOW(w));
	}
}

static gboolean on_toast_timeout(gpointer data)
{
	(void)data;
	g_toast_timer = 0;
	close_active_toast();
	return G_SOURCE_REMOVE;
}

static void on_toast_clicked(GtkGestureClick *g, int n_press,
			     double x, double y, gpointer data)
{
	(void)g;
	(void)n_press;
	(void)x;
	(void)y;
	(void)data;
	close_active_toast();
}

static void on_toast_destroy(GtkWidget *w, gpointer data)
{
	(void)data;
	if (g_active_toast == w)
		g_active_toast = NULL;
	if (g_toast_timer != 0) {
		g_source_remove(g_toast_timer);
		g_toast_timer = 0;
	}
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

static void spawn_notify_send_fallback(const char *title, const char *detail,
				       bool is_error, guint timeout_ms)
{
	char *bin = g_find_program_in_path("notify-send");
	char ms_buf[16];
	char *argv[10];

	if (!bin)
		return;
	snprintf(ms_buf, sizeof(ms_buf), "%u", timeout_ms);
	argv[0] = bin;
	argv[1] = (char *)"-a";
	argv[2] = (char *)"Material Shell";
	argv[3] = (char *)"-t";
	argv[4] = ms_buf;
	argv[5] = (char *)"-u";
	argv[6] = (char *)(is_error ? "critical" : "normal");
	argv[7] = (char *)title;
	argv[8] = (char *)(detail ? detail : "");
	argv[9] = NULL;
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
	g_free(bin);
}

void ms_show_corner_toast(GtkWindow *owner, const struct ms_config *cfg,
			  const char *title, const char *detail,
			  bool is_error)
{
	GtkWidget *win;
	GtkWidget *card;
	GtkWidget *badge;
	GtkWidget *ico;
	GtkWidget *txt;
	GtkWidget *tl;
	GtkGesture *click;
	guint toast_ms = KB_TOAST_DEFAULT_MS;
	int top_margin;

	(void)owner;
	if (!title || title[0] == '\0')
		return;
	if (cfg) {
		if (cfg->notify_timeout_sec == 0)
			return;
		if (cfg->notify_timeout_sec > 0)
			toast_ms = (guint)cfg->notify_timeout_sec * 1000U;
	}
	if (!gtk_layer_is_supported()) {
		spawn_notify_send_fallback(title, detail, is_error, toast_ms);
		return;
	}
	close_active_toast();

	win = gtk_window_new();
	gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
	gtk_widget_set_focusable(win, FALSE);
	gtk_widget_set_can_focus(win, FALSE);
	gtk_widget_add_css_class(win, "ms-toast-win");

	top_margin = (cfg ? cfg->bar_height + cfg->margin_top : 46) + 12;
	gtk_layer_init_for_window(GTK_WINDOW(win));
	gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
	gtk_layer_set_namespace(GTK_WINDOW(win), "material-shell-toast");
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
	gtk_layer_set_margin(GTK_WINDOW(win),
			     GTK_LAYER_SHELL_EDGE_TOP, top_margin);
	gtk_layer_set_margin(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, 16);
	/* 绝不抢占应用窗口焦点，表现与正常桌面通知一致 */
	gtk_layer_set_keyboard_mode(GTK_WINDOW(win),
				    GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);

	card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(card, "ms-toast-card");
	if (is_error)
		gtk_widget_add_css_class(card, "ms-toast-err");

	badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(badge, "ms-toast-badge");
	gtk_widget_set_size_request(badge, 32, 32);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	ico = make_micon(is_error ? "warning" : "check_circle", 15);
	gtk_widget_set_size_request(ico, 32, 32);
	gtk_widget_set_halign(ico, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(ico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(badge), ico);

	txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_valign(txt, GTK_ALIGN_CENTER);
	tl = gtk_label_new(title);
	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_add_css_class(tl, "ms-toast-title");
	gtk_box_append(GTK_BOX(txt), tl);

	if (detail && detail[0] != '\0') {
		GtkWidget *dl = gtk_label_new(detail);

		gtk_label_set_xalign(GTK_LABEL(dl), 0.0);
		gtk_label_set_wrap(GTK_LABEL(dl), TRUE);
		gtk_label_set_max_width_chars(GTK_LABEL(dl), 34);
		gtk_widget_add_css_class(dl, "ms-toast-detail");
		gtk_box_append(GTK_BOX(txt), dl);
	}

	gtk_box_append(GTK_BOX(card), badge);
	gtk_box_append(GTK_BOX(card), txt);
	click = gtk_gesture_click_new();
	g_signal_connect(click, "pressed", G_CALLBACK(on_toast_clicked), NULL);
	gtk_widget_add_controller(card, GTK_EVENT_CONTROLLER(click));

	gtk_window_set_child(GTK_WINDOW(win), card);
	g_signal_connect(win, "destroy", G_CALLBACK(on_toast_destroy), NULL);
	g_active_toast = win;
	gtk_widget_set_visible(win, TRUE);
	g_toast_timer = g_timeout_add(toast_ms, on_toast_timeout, NULL);
}

/* ---------- 2. 快捷键页面状态与按键录制转换 ---------- */

/*
 * struct kb_portal_ctx - XDG Desktop Portal FileChooser 单次请求订阅上下文
 * @bus:      Session Bus 强引用
 * @sub_id:   portal Request::Response 信号订阅 ID（销毁或完成时退订）
 * @req_path: 预先推算的请求对象路径，用于发调用前防竞态先订阅
 * @row_idx:  目标回填行号（-1 表示新增卡片，>=0 表示已有快捷键行）
 */
struct kb_portal_ctx {
	GDBusConnection	*bus;
	guint		sub_id;
	char		*req_path;
	ssize_t		row_idx;
};

struct kb_pick_req {
	struct kb_ui_state	*st;
	ssize_t			row_idx;
};

/*
 * struct kb_ui_state - 快捷键管理页主状态机
 * @refcnt:          原子引用计数，覆盖异步对话框与 Portal D-Bus 回调生命周期
 * @rebuilding:      重建列表期间置 true，抑制失焦信号误触发写盘
 * @kdl_mtime_*:     config.kdl 磁盘快照指纹，切页无外部修改时跳过全量重建
 * @recording:       是否处于录键态；rec_idx == -1 为新增槽，-2 为空闲
 * @rec_held_mods:   当前仍按住的修饰键掩码
 * @rec_peak_mods:   本轮按键和弦曾经按下的最大修饰键并集
 * @rec_mod_kvs:     各修饰槽最后按下的具体 keyval（0:Mod 1:Ctrl 2:Alt 3:Shift）
 * @rec_chord_dirty: 本轮是否按过修饰键，用于抬起时判定纯修饰键和弦提交
 */
struct kb_ui_state {
	gint			refcnt;
	bool			destroyed;
	bool			loaded;
	bool			rebuilding;
	GtkWindow		*parent_win;
	GtkWidget		*page_root;
	gulong			active_sig_id;
	const struct ms_config	*cfg;
	ms_kb_ui_notify_fn	notify_cb;
	void			*user_data;
	GtkEventController	*key_ctrl;
	GCancellable		*cancellable;
	struct kb_portal_ctx	*portal;
	guint			token_seq;
	char			kdl_path[MS_PATH_MAX];
	int64_t			kdl_mtime_sec;
	int64_t			kdl_mtime_nsec;
	int64_t			kdl_size;
	struct ms_keybind_list	list;

	GtkWidget		*count_lbl;
	GtkWidget		*add_card;
	GtkWidget		*add_title_ent;
	GtkWidget		*add_combo_lbl;
	GtkWidget		*add_target_ent;
	GtkWidget		*list_box;
	GtkSizeGroup		*pill_group;
	GPtrArray		*pill_lbls;
	GPtrArray		*target_ents;

	bool			recording;
	ssize_t			rec_idx;	/* -1 新增卡片，>=0 行下标 */
	GdkModifierType		rec_held_mods;
	GdkModifierType		rec_peak_mods;
	guint			rec_last_mod_kv;
	guint			rec_mod_kvs[4];	/* 0:Mod 1:Ctrl 2:Alt 3:Shift */
	bool			rec_chord_dirty;
	char			add_combo[MS_KB_COMBO_MAX];
};

static void rebuild_kb_rows(struct kb_ui_state *st);
static void open_gtk_target_picker(struct kb_ui_state *st, ssize_t row_idx);

static struct kb_ui_state *kb_ref(struct kb_ui_state *st)
{
	if (st)
		g_atomic_int_inc(&st->refcnt);
	return st;
}

static void kb_unref(struct kb_ui_state *st)
{
	if (!st || !g_atomic_int_dec_and_test(&st->refcnt))
		return;
	g_clear_object(&st->cancellable);
	g_clear_object(&st->pill_group);
	g_clear_pointer(&st->pill_lbls, g_ptr_array_unref);
	g_clear_pointer(&st->target_ents, g_ptr_array_unref);
	ms_keybind_list_destroy(&st->list);
	g_free(st);
}

static void set_ptr(GtkWidget *w)
{
	gtk_widget_set_cursor_from_name(w, "pointer");
}

static void notify_host(struct kb_ui_state *st, const char *msg)
{
	if (st && !st->destroyed && st->notify_cb && msg)
		st->notify_cb(msg, st->user_data);
}

static void kb_portal_cleanup(struct kb_ui_state *st)
{
	struct kb_portal_ctx *p;

	if (!st || !st->portal)
		return;
	p = st->portal;
	st->portal = NULL;
	if (p->bus && p->sub_id != 0)
		g_dbus_connection_signal_unsubscribe(p->bus, p->sub_id);
	g_clear_object(&p->bus);
	g_free(p->req_path);
	g_free(p);
}

static bool save_and_reload(struct kb_ui_state *st)
{
	int ret = ms_keybinds_save_kdl(st->kdl_path, &st->list, true);

	if (ret != 0) {
		ms_show_corner_toast(
			st->parent_win, st->cfg,
			ms_tr("快捷键配置保存失败", "Failed to Save Shortcuts"),
			ms_tr("Niri 语法校验未通过或无写入权限，已保护原配置",
			      "Niri validation failed or file not writable; "
			      "original config preserved"),
			true);
		return false;
	}
	ms_keybinds_reload_niri();
	return true;
}

static bool is_bare_modifier_key(guint kv)
{
	switch (kv) {
	case GDK_KEY_Shift_L:
	case GDK_KEY_Shift_R:
	case GDK_KEY_Control_L:
	case GDK_KEY_Control_R:
	case GDK_KEY_Alt_L:
	case GDK_KEY_Alt_R:
	case GDK_KEY_Super_L:
	case GDK_KEY_Super_R:
	case GDK_KEY_Meta_L:
	case GDK_KEY_Meta_R:
	case GDK_KEY_Hyper_L:
	case GDK_KEY_Hyper_R:
	case GDK_KEY_Caps_Lock:
	case GDK_KEY_Num_Lock:
	case GDK_KEY_ISO_Level3_Shift:
	case GDK_KEY_Mode_switch:
		return true;
	default:
		return false;
	}
}

/*
 * map_shifted_symbol - 将 Shift 产生的上档符号 keyval 还原为物理基准键名
 *
 * 例：按下 Mod+Shift+1 时 GDK 上报 GDK_KEY_exclam（!），而 Niri KDL 要求
 * 写成 Mod+Shift+1；同理 ISO_Left_Tab 还原为 Tab，确保组合键规范且可复现。
 */
static const char *map_shifted_symbol(guint kv)
{
	switch (kv) {
	case GDK_KEY_question:
	case GDK_KEY_slash:
		return "Slash";
	case GDK_KEY_bar:
	case GDK_KEY_backslash:
		return "Backslash";
	case GDK_KEY_underscore:
	case GDK_KEY_minus:
		return "Minus";
	case GDK_KEY_plus:
	case GDK_KEY_equal:
		return "Equal";
	case GDK_KEY_less:
	case GDK_KEY_comma:
		return "Comma";
	case GDK_KEY_greater:
	case GDK_KEY_period:
		return "Period";
	case GDK_KEY_colon:
	case GDK_KEY_semicolon:
		return "Semicolon";
	case GDK_KEY_asciitilde:
	case GDK_KEY_grave:
		return "Grave";
	case GDK_KEY_braceleft:
	case GDK_KEY_bracketleft:
		return "BracketLeft";
	case GDK_KEY_braceright:
	case GDK_KEY_bracketright:
		return "BracketRight";
	case GDK_KEY_ISO_Left_Tab:
		return "Tab";
	case GDK_KEY_exclam:
		return "1";
	case GDK_KEY_at:
		return "2";
	case GDK_KEY_numbersign:
		return "3";
	case GDK_KEY_dollar:
		return "4";
	case GDK_KEY_percent:
		return "5";
	case GDK_KEY_asciicircum:
		return "6";
	case GDK_KEY_ampersand:
		return "7";
	case GDK_KEY_asterisk:
		return "8";
	case GDK_KEY_parenleft:
		return "9";
	case GDK_KEY_parenright:
		return "0";
	default:
		return NULL;
	}
}

static bool format_gdk_combo(guint keyval, GdkModifierType mods,
			     char *out, size_t cap)
{
	const char *mapped = map_shifted_symbol(keyval);
	const char *kname = mapped ? mapped : gdk_keyval_name(keyval);
	GString *raw;
	int ret;

	if (!kname || kname[0] == '\0')
		return false;
	raw = g_string_new(NULL);
	if (mods & (GDK_SUPER_MASK | GDK_META_MASK))
		g_string_append(raw, "Mod+");
	if (mods & GDK_CONTROL_MASK)
		g_string_append(raw, "Ctrl+");
	if (mods & GDK_ALT_MASK)
		g_string_append(raw, "Alt+");
	if (mods & GDK_SHIFT_MASK)
		g_string_append(raw, "Shift+");
	g_string_append(raw, kname);
	ret = ms_keybind_normalize_combo(raw->str, out, cap);
	g_string_free(raw, TRUE);
	return ret == 0;
}

static GdkModifierType mod_bit_from_keyval(guint kv, int *slot_out)
{
	switch (kv) {
	case GDK_KEY_Super_L:
	case GDK_KEY_Super_R:
	case GDK_KEY_Meta_L:
	case GDK_KEY_Meta_R:
	case GDK_KEY_Hyper_L:
	case GDK_KEY_Hyper_R:
		if (slot_out)
			*slot_out = 0;
		return GDK_SUPER_MASK;
	case GDK_KEY_Control_L:
	case GDK_KEY_Control_R:
		if (slot_out)
			*slot_out = 1;
		return GDK_CONTROL_MASK;
	case GDK_KEY_Alt_L:
	case GDK_KEY_Alt_R:
		if (slot_out)
			*slot_out = 2;
		return GDK_ALT_MASK;
	case GDK_KEY_Shift_L:
	case GDK_KEY_Shift_R:
		if (slot_out)
			*slot_out = 3;
		return GDK_SHIFT_MASK;
	default:
		if (slot_out)
			*slot_out = -1;
		return 0;
	}
}

static int count_mod_slots(GdkModifierType m)
{
	int n = 0;

	if (m & (GDK_SUPER_MASK | GDK_META_MASK))
		++n;
	if (m & GDK_CONTROL_MASK)
		++n;
	if (m & GDK_ALT_MASK)
		++n;
	if (m & GDK_SHIFT_MASK)
		++n;
	return n;
}

static void format_live_mods(GdkModifierType m, char *out, size_t cap)
{
	GString *s = g_string_new(NULL);

	if (m & (GDK_SUPER_MASK | GDK_META_MASK))
		g_string_append(s, "Mod+");
	if (m & GDK_CONTROL_MASK)
		g_string_append(s, "Ctrl+");
	if (m & GDK_ALT_MASK)
		g_string_append(s, "Alt+");
	if (m & GDK_SHIFT_MASK)
		g_string_append(s, "Shift+");
	g_string_append(s, "…");
	snprintf(out, cap, "%s", s->str);
	g_string_free(s, TRUE);
}

static void reset_rec_chord(struct kb_ui_state *st)
{
	st->rec_held_mods = 0;
	st->rec_peak_mods = 0;
	st->rec_last_mod_kv = 0;
	memset(st->rec_mod_kvs, 0, sizeof(st->rec_mod_kvs));
	st->rec_chord_dirty = false;
}

static GtkWidget *get_pill_label(struct kb_ui_state *st, ssize_t idx)
{
	if (idx == -1)
		return st->add_combo_lbl;
	if (idx >= 0 && (size_t)idx < st->pill_lbls->len)
		return g_ptr_array_index(st->pill_lbls, (guint)idx);
	return NULL;
}

static void refresh_pill_visual(struct kb_ui_state *st, ssize_t idx)
{
	GtkWidget *lbl = get_pill_label(st, idx);
	const char *txt = "";

	if (!lbl)
		return;
	if (idx == -1)
		txt = st->add_combo[0] != '\0' ?
		      st->add_combo : ms_tr("未录制", "Not set");
	else if (idx >= 0 && (size_t)idx < st->list.count)
		txt = st->list.items[idx].combo;

	if (st->recording && st->rec_idx == idx) {
		if (st->rec_held_mods != 0) {
			char live[64];

			format_live_mods(st->rec_held_mods, live, sizeof(live));
			gtk_label_set_text(GTK_LABEL(lbl), live);
		} else {
			gtk_label_set_text(
				GTK_LABEL(lbl),
				ms_tr("请按键… (Esc 取消)",
				      "Press keys… (Esc)"));
		}
		gtk_widget_add_css_class(lbl, "ms-kbd-recording");
	} else {
		gtk_label_set_text(GTK_LABEL(lbl), txt);
		gtk_widget_remove_css_class(lbl, "ms-kbd-recording");
	}
}

static void stop_recording(struct kb_ui_state *st)
{
	ssize_t prev;

	if (!st->recording)
		return;
	prev = st->rec_idx;
	st->recording = false;
	st->rec_idx = -2;
	reset_rec_chord(st);
	refresh_pill_visual(st, prev);
}

static void start_recording(struct kb_ui_state *st, ssize_t idx)
{
	if (st->recording && st->rec_idx == idx) {
		stop_recording(st);
		return;
	}
	if (st->recording)
		stop_recording(st);
	reset_rec_chord(st);
	st->recording = true;
	st->rec_idx = idx;
	if (st->parent_win)
		gtk_window_set_focus(st->parent_win, NULL);
	refresh_pill_visual(st, idx);
	notify_host(st, ms_tr(
		"正在录制快捷键：直接按下组合键（含 Win+Shift 等修饰键组合），"
		"按 Esc 取消",
		"Recording: press shortcut keys (including modifier chords), "
		"Esc to cancel"));
}

static void show_conflict_toast(struct kb_ui_state *st, const char *combo,
				ssize_t conflict_idx)
{
	const struct ms_keybind *other = &st->list.items[conflict_idx];
	const char *name = other->title[0] != '\0' ?
			   other->title : other->target;
	char detail[256];

	snprintf(detail, sizeof(detail),
		 MS_TR("快捷键 %s 已被「%s」占用，已自动清除本次重复输入。",
		       "Shortcut %s is already used by \"%s\". "
		       "Duplicate input has been cleared."),
		 combo, name);
	ms_show_corner_toast(st->parent_win, st->cfg,
			     ms_tr("检测到快捷键冲突", "Shortcut Conflict"),
			     detail, true);
	notify_host(st, detail);
}

static void commit_recorded_combo(struct kb_ui_state *st, const char *combo)
{
	ssize_t target_idx = st->rec_idx;
	ssize_t conflict = ms_keybinds_find_conflict(&st->list, combo,
						     target_idx);

	if (conflict >= 0) {
		/* 发现冲突：立即清除本次输入并弹出右上角 Material 3 通知 */
		if (target_idx == -1)
			st->add_combo[0] = '\0';
		stop_recording(st);
		show_conflict_toast(st, combo, conflict);
		return;
	}
	if (target_idx == -1) {
		snprintf(st->add_combo, sizeof(st->add_combo), "%s", combo);
		stop_recording(st);
		notify_host(st, ms_tr(
			"已录制新快捷键，请确认目标程序并点击添加",
			"Shortcut captured; confirm target and click Add"));
		return;
	}
	if (target_idx >= 0 && (size_t)target_idx < st->list.count) {
		char old_combo[MS_KB_COMBO_MAX];
		char msg[192];

		snprintf(old_combo, sizeof(old_combo), "%s",
			 st->list.items[target_idx].combo);
		snprintf(st->list.items[target_idx].combo,
			 sizeof(st->list.items[target_idx].combo),
			 "%s", combo);
		stop_recording(st);
		if (save_and_reload(st)) {
			snprintf(msg, sizeof(msg),
				 MS_TR("快捷键已更新为 %s 并自动保存生效",
				       "Shortcut updated to %s and saved"),
				 combo);
			notify_host(st, msg);
		} else {
			snprintf(st->list.items[target_idx].combo,
				 sizeof(st->list.items[target_idx].combo),
				 "%s", old_combo);
			refresh_pill_visual(st, target_idx);
		}
	}
}

/*
 * build_mod_chord_combo - 将纯修饰键和弦（如 Mod+Shift）规范化为 Niri 键串
 *
 * 从峰值修饰掩码 rec_peak_mods 中选定一个尾键 main_kv，其余修饰位转为前缀；
 * 当包含 Mod 且至少 2 个修饰键时优先让非 Mod 键作尾键，防止生成 Shift+Super。
 */
static bool build_mod_chord_combo(const struct kb_ui_state *st,
				  char *out, size_t cap)
{
	guint main_kv = st->rec_last_mod_kv;
	GdkModifierType prefix = st->rec_peak_mods;
	int main_slot = -1;
	int i;

	if (main_kv == 0)
		return false;
	mod_bit_from_keyval(main_kv, &main_slot);
	/* 含 Mod 且有其他修饰键时，固定以非 Mod 键为尾键保持规范唯一 */
	if (main_slot == 0 && count_mod_slots(prefix) >= 2) {
		for (i = 3; i >= 1; --i) {
			if (st->rec_mod_kvs[i] != 0) {
				main_kv = st->rec_mod_kvs[i];
				main_slot = i;
				break;
			}
		}
	}
	if (main_slot == 0)
		prefix &= ~(GDK_SUPER_MASK | GDK_META_MASK);
	else if (main_slot == 1)
		prefix &= ~GDK_CONTROL_MASK;
	else if (main_slot == 2)
		prefix &= ~GDK_ALT_MASK;
	else if (main_slot == 3)
		prefix &= ~GDK_SHIFT_MASK;
	return format_gdk_combo(main_kv, prefix, out, cap);
}

/*
 * on_win_key_capture - 宿主窗口捕获阶段录键回调
 *
 * 状态机规则：
 *   - 裸修饰键按下：记录 held/peak 掩码并实时刷新胶囊为 "Mod+…" 预览；
 *   - 无修饰键按 Esc：取消本次录制并还原旧文本；
 *   - 其余普通键按下：合并当前修饰掩码格式化并立即查重提交。
 */
static gboolean on_win_key_capture(GtkEventControllerKey *ctrl, guint keyval,
				   guint keycode, GdkModifierType state,
				   gpointer data)
{
	struct kb_ui_state *st = data;
	GdkModifierType mods = state & KB_ALL_MODS;
	char combo[MS_KB_COMBO_MAX];

	(void)ctrl;
	(void)keycode;
	if (!st->recording || st->destroyed)
		return FALSE;
	if (st->page_root && !gtk_widget_get_mapped(st->page_root)) {
		stop_recording(st);
		return FALSE;
	}
	if (is_bare_modifier_key(keyval)) {
		int slot = -1;
		GdkModifierType bit = mod_bit_from_keyval(keyval, &slot);

		if (bit != 0) {
			st->rec_held_mods |= bit | mods;
			st->rec_peak_mods |= st->rec_held_mods;
			st->rec_last_mod_kv = keyval;
			if (slot >= 0 && slot < 4)
				st->rec_mod_kvs[slot] = keyval;
			st->rec_chord_dirty = true;
			refresh_pill_visual(st, st->rec_idx);
		}
		return TRUE;
	}
	if (keyval == GDK_KEY_Escape && (mods | st->rec_held_mods) == 0) {
		stop_recording(st);
		notify_host(st, ms_tr("已取消快捷键录制",
				      "Shortcut recording cancelled"));
		return TRUE;
	}
	if (!format_gdk_combo(keyval, mods | st->rec_held_mods,
			      combo, sizeof(combo)))
		return TRUE;
	commit_recorded_combo(st, combo);
	return TRUE;
}

static void on_win_key_release(GtkEventControllerKey *ctrl, guint keyval,
			       guint keycode, GdkModifierType state,
			       gpointer data)
{
	struct kb_ui_state *st = data;
	GdkModifierType bit;
	char combo[MS_KB_COMBO_MAX];

	(void)ctrl;
	(void)keycode;
	(void)state;
	if (!st->recording || st->destroyed || !st->rec_chord_dirty)
		return;
	if (st->page_root && !gtk_widget_get_mapped(st->page_root)) {
		stop_recording(st);
		return;
	}
	bit = mod_bit_from_keyval(keyval, NULL);
	if (bit == 0)
		return;
	if (bit == GDK_SUPER_MASK)
		st->rec_held_mods &= ~(GDK_SUPER_MASK | GDK_META_MASK);
	else
		st->rec_held_mods &= ~bit;
	/* 多修饰键组合（如 Win+Shift）松开任一修饰键即落盘，单修饰键松开落盘 */
	if (count_mod_slots(st->rec_peak_mods) >= 2 ||
	    st->rec_held_mods == 0) {
		if (build_mod_chord_combo(st, combo, sizeof(combo)))
			commit_recorded_combo(st, combo);
		else
			stop_recording(st);
	}
}

/* ---------- 3. 默认文件管理器选取目标启动文件（门户 + GTK 回退） ---------- */

static void apply_picked_file(struct kb_ui_state *st, ssize_t row_idx,
			      const char *path)
{
	char *quoted;
	char msg[256];

	if (!st || st->destroyed || !path || path[0] == '\0')
		return;
	quoted = strchr(path, ' ') != NULL ?
		 g_strdup_printf("\"%s\"", path) : g_strdup(path);

	if (row_idx == -1) {
		if (st->add_target_ent)
			gtk_editable_set_text(GTK_EDITABLE(st->add_target_ent),
					      quoted);
		g_free(quoted);
		notify_host(st, ms_tr("已填入所选启动目标文件路径",
				      "Selected file path filled"));
		return;
	}
	if (row_idx >= 0 && (size_t)row_idx < st->list.count) {
		struct ms_keybind *kb = &st->list.items[row_idx];
		struct ms_keybind backup = *kb;

		if (ms_keybind_set_target(kb, quoted) == 0 &&
		    save_and_reload(st)) {
			if ((size_t)row_idx < st->target_ents->len) {
				GtkWidget *ent = g_ptr_array_index(
					st->target_ents, (guint)row_idx);

				gtk_editable_set_text(GTK_EDITABLE(ent),
						      kb->target);
			}
			snprintf(msg, sizeof(msg),
				 MS_TR("已将 %s 的启动目标更新并自动保存",
				       "Target for %s updated and saved"),
				 kb->combo);
			notify_host(st, msg);
		} else {
			*kb = backup;
		}
	}
	g_free(quoted);
}

static void on_gtk_target_chosen(GObject *src, GAsyncResult *res, gpointer data)
{
	struct kb_pick_req *req = data;
	struct kb_ui_state *st = req->st;
	GError *err = NULL;
	GFile *file;
	char *path;

	file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, &err);
	g_object_unref(src);
	if (st->destroyed || !file) {
		g_clear_error(&err);
		g_clear_object(&file);
		kb_unref(st);
		g_free(req);
		return;
	}
	path = g_file_get_path(file);
	g_object_unref(file);
	if (path) {
		apply_picked_file(st, req->row_idx, path);
		g_free(path);
	}
	kb_unref(st);
	g_free(req);
}

static void open_gtk_target_picker(struct kb_ui_state *st, ssize_t row_idx)
{
	GtkFileDialog *fd = gtk_file_dialog_new();
	GFile *home = g_file_new_for_path(g_get_home_dir());
	struct kb_pick_req *req = g_new0(struct kb_pick_req, 1);

	gtk_file_dialog_set_title(
		fd, ms_tr("选择快捷键要启动的程序或文件",
			  "Select Program or File to Launch"));
	gtk_file_dialog_set_initial_folder(fd, home);
	req->st = kb_ref(st);
	req->row_idx = row_idx;
	gtk_file_dialog_open(fd, st->parent_win, st->cancellable,
			     on_gtk_target_chosen, req);
	g_object_unref(home);
}

static void on_kb_portal_resp(GDBusConnection *bus, const char *sender,
			      const char *obj_path, const char *iface,
			      const char *sig_name, GVariant *params,
			      gpointer data)
{
	struct kb_ui_state *st = data;
	ssize_t row_idx;
	guint32 code = 1;
	GVariant *res = NULL;
	GVariant *uris = NULL;
	char *path = NULL;

	(void)bus;
	(void)sender;
	(void)obj_path;
	(void)iface;
	(void)sig_name;
	if (!st || st->destroyed || !st->portal)
		return;
	row_idx = st->portal->row_idx;
	g_variant_get(params, "(u@a{sv})", &code, &res);
	if (code == 0 && res) {
		uris = g_variant_lookup_value(res, "uris",
					      G_VARIANT_TYPE_STRING_ARRAY);
		if (uris && g_variant_n_children(uris) > 0) {
			const char *uri = NULL;

			g_variant_get_child(uris, 0, "&s", &uri);
			if (uri)
				path = g_filename_from_uri(uri, NULL, NULL);
		}
		g_clear_pointer(&uris, g_variant_unref);
	}
	g_clear_pointer(&res, g_variant_unref);
	kb_portal_cleanup(st);
	if (path) {
		apply_picked_file(st, row_idx, path);
		g_free(path);
	}
}

static void on_kb_portal_call_done(GObject *src, GAsyncResult *res,
				   gpointer data)
{
	struct kb_pick_req *req = data;
	struct kb_ui_state *st = req->st;
	GError *err = NULL;
	GVariant *reply;
	const char *handle = NULL;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src),
					      res, &err);
	if (st->destroyed || !st->portal) {
		g_clear_pointer(&reply, g_variant_unref);
		g_clear_error(&err);
		kb_unref(st);
		g_free(req);
		return;
	}
	if (!reply) {
		g_clear_error(&err);
		kb_portal_cleanup(st);
		open_gtk_target_picker(st, req->row_idx);
		kb_unref(st);
		g_free(req);
		return;
	}
	g_variant_get(reply, "(&o)", &handle);
	if (handle && st->portal->req_path &&
	    strcmp(handle, st->portal->req_path) != 0) {
		g_dbus_connection_signal_unsubscribe(st->portal->bus,
						     st->portal->sub_id);
		st->portal->sub_id = g_dbus_connection_signal_subscribe(
			st->portal->bus, "org.freedesktop.portal.Desktop",
			"org.freedesktop.portal.Request", "Response",
			handle, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
			on_kb_portal_resp, st, NULL);
	}
	g_variant_unref(reply);
	kb_unref(st);
	g_free(req);
}

static char *make_kb_req_path(GDBusConnection *bus, const char *token)
{
	const char *uniq = g_dbus_connection_get_unique_name(bus);
	char *clean;
	char *p;
	char *path;

	if (!uniq || uniq[0] != ':')
		return NULL;
	clean = g_strdup(uniq + 1);
	for (p = clean; *p; ++p) {
		if (*p == '.')
			*p = '_';
	}
	path = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s",
			       clean, token);
	g_free(clean);
	return path;
}

/*
 * open_target_file_picker - 经 XDG Desktop Portal 拉起系统默认文件选择器
 *
 * 遵循 Portal Request 防竞态规范：先根据本连接唯一名与自增 token 拼出预期
 * 对象路径并订阅 Response 信号，再异步调用 OpenFile；若服务端返回不同句柄
 * 则重订阅，若 Portal 不可用则无缝回退到 GTK4 原生 GtkFileDialog。
 */
static void open_target_file_picker(struct kb_ui_state *st, ssize_t row_idx)
{
	GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	GVariantBuilder opts;
	struct kb_portal_ctx *ctx;
	struct kb_pick_req *req;
	char token[64];
	char *req_path;

	if (!bus) {
		open_gtk_target_picker(st, row_idx);
		return;
	}
	snprintf(token, sizeof(token), "ms_kb_%u_%u",
		 (unsigned int)getpid(), ++st->token_seq);
	req_path = make_kb_req_path(bus, token);
	if (!req_path) {
		g_object_unref(bus);
		open_gtk_target_picker(st, row_idx);
		return;
	}

	kb_portal_cleanup(st);
	ctx = g_new0(struct kb_portal_ctx, 1);
	ctx->bus = bus;
	ctx->req_path = req_path;
	ctx->row_idx = row_idx;
	ctx->sub_id = g_dbus_connection_signal_subscribe(
		bus, "org.freedesktop.portal.Desktop",
		"org.freedesktop.portal.Request", "Response", req_path,
		NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_kb_portal_resp, st, NULL);
	st->portal = ctx;

	g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&opts, "{sv}", "handle_token",
			      g_variant_new_string(token));
	g_variant_builder_add(&opts, "{sv}", "modal",
			      g_variant_new_boolean(TRUE));
	g_variant_builder_add(&opts, "{sv}", "multiple",
			      g_variant_new_boolean(FALSE));

	req = g_new0(struct kb_pick_req, 1);
	req->st = kb_ref(st);
	req->row_idx = row_idx;
	g_dbus_connection_call(
		bus, "org.freedesktop.portal.Desktop",
		"/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.FileChooser", "OpenFile",
		g_variant_new("(ss@a{sv})", "",
			      ms_tr("选择快捷键要启动的程序或文件",
				    "Select Program or File to Launch"),
			      g_variant_builder_end(&opts)),
		G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1,
		st->cancellable, on_kb_portal_call_done, req);
}

/* ---------- 4. 行操作与新增/恢复默认回调 ---------- */

static void on_edit_btn_clicked(GtkButton *btn, gpointer data)
{
	struct kb_ui_state *st = data;
	ssize_t idx = (ssize_t)GPOINTER_TO_INT(
		g_object_get_data(G_OBJECT(btn), "kb-idx"));

	start_recording(st, idx);
}

static void on_folder_btn_clicked(GtkButton *btn, gpointer data)
{
	struct kb_ui_state *st = data;
	ssize_t idx = (ssize_t)GPOINTER_TO_INT(
		g_object_get_data(G_OBJECT(btn), "kb-idx"));

	stop_recording(st);
	open_target_file_picker(st, idx);
}

static void on_delete_btn_clicked(GtkButton *btn, gpointer data)
{
	struct kb_ui_state *st = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "kb-idx"));
	char combo[MS_KB_COMBO_MAX];
	char msg[192];

	if (idx < 0 || (size_t)idx >= st->list.count)
		return;
	stop_recording(st);
	snprintf(combo, sizeof(combo), "%s", st->list.items[idx].combo);
	ms_keybind_list_remove(&st->list, (size_t)idx);
	if (save_and_reload(st)) {
		snprintf(msg, sizeof(msg),
			 MS_TR("已删除快捷键 %s 并自动保存",
			       "Deleted shortcut %s and saved"), combo);
		notify_host(st, msg);
	} else {
		/* 写盘或校验失败，从磁盘回滚保持界面与实际配置一致 */
		ms_keybinds_load_kdl(st->kdl_path, &st->list);
	}
	rebuild_kb_rows(st);
}

static void commit_row_target(struct kb_ui_state *st, GtkEntry *ent)
{
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(ent), "kb-idx"));
	const char *txt = gtk_editable_get_text(GTK_EDITABLE(ent));
	struct ms_keybind backup;

	if (!st || st->destroyed || st->rebuilding)
		return;
	if (idx < 0 || (size_t)idx >= st->list.count || !txt)
		return;
	if (strcmp(txt, st->list.items[idx].target) == 0)
		return;
	backup = st->list.items[idx];
	if (ms_keybind_set_target(&st->list.items[idx], txt) != 0) {
		gtk_editable_set_text(GTK_EDITABLE(ent), backup.target);
		return;
	}
	if (save_and_reload(st)) {
		notify_host(st, ms_tr("快捷键目标命令已自动保存生效",
				      "Shortcut command saved and applied"));
	} else {
		st->list.items[idx] = backup;
		gtk_editable_set_text(GTK_EDITABLE(ent), backup.target);
	}
}

static void on_entry_focus_enter(GtkEventControllerFocus *ctrl, gpointer data)
{
	struct kb_ui_state *st = data;

	(void)ctrl;
	if (st && !st->destroyed && st->recording)
		stop_recording(st);
}

static void on_target_activate(GtkEntry *ent, gpointer data)
{
	commit_row_target(data, ent);
}

static void on_target_focus_leave(GtkEventControllerFocus *ctrl, gpointer data)
{
	struct kb_ui_state *st = data;
	GtkWidget *w = gtk_event_controller_get_widget(
		GTK_EVENT_CONTROLLER(ctrl));

	if (!st || st->destroyed || st->rebuilding)
		return;
	if (w && GTK_IS_ENTRY(w))
		commit_row_target(st, GTK_ENTRY(w));
}

static void on_toggle_add_card(GtkButton *btn, gpointer data)
{
	struct kb_ui_state *st = data;
	bool vis = gtk_widget_get_visible(st->add_card);

	(void)btn;
	stop_recording(st);
	gtk_widget_set_visible(st->add_card, !vis);
	if (!vis) {
		st->add_combo[0] = '\0';
		gtk_editable_set_text(GTK_EDITABLE(st->add_title_ent), "");
		gtk_editable_set_text(GTK_EDITABLE(st->add_target_ent), "");
		refresh_pill_visual(st, -1);
	}
}

static void on_add_confirm(GtkButton *btn, gpointer data)
{
	struct kb_ui_state *st = data;
	const char *title = gtk_editable_get_text(
		GTK_EDITABLE(st->add_title_ent));
	const char *target = gtk_editable_get_text(
		GTK_EDITABLE(st->add_target_ent));
	struct ms_keybind kb;
	ssize_t conflict;

	(void)btn;
	stop_recording(st);
	if (st->add_combo[0] == '\0') {
		ms_show_corner_toast(
			st->parent_win, st->cfg,
			ms_tr("请先录制快捷键", "Capture a Shortcut First"),
			ms_tr("请点击铅笔图标并在键盘上按下要绑定的组合键。",
			      "Click pencil icon and press keys."),
			true);
		return;
	}
	conflict = ms_keybinds_find_conflict(&st->list, st->add_combo, -1);
	if (conflict >= 0) {
		char dup[MS_KB_COMBO_MAX];

		snprintf(dup, sizeof(dup), "%s", st->add_combo);
		st->add_combo[0] = '\0';
		refresh_pill_visual(st, -1);
		show_conflict_toast(st, dup, conflict);
		return;
	}
	memset(&kb, 0, sizeof(kb));
	snprintf(kb.combo, sizeof(kb.combo), "%s", st->add_combo);
	snprintf(kb.title, sizeof(kb.title), "%s",
		 (title && title[0] != '\0') ? title : target);
	if (ms_keybind_set_target(&kb, target) != 0) {
		ms_show_corner_toast(
			st->parent_win, st->cfg,
			ms_tr("请填写目标进程或文件", "Target Required"),
			ms_tr("请输入命令或点击文件夹图标选择要启动的文件。",
			      "Type command or click folder to pick a file."),
			true);
		return;
	}
	if (ms_keybind_list_push(&st->list, &kb) != 0)
		return;
	if (save_and_reload(st)) {
		gtk_widget_set_visible(st->add_card, FALSE);
		notify_host(st, ms_tr("已新增快捷键并自动保存生效",
				      "Shortcut added and saved"));
		rebuild_kb_rows(st);
	} else {
		/* 保存失败回滚刚追加的新条目 */
		if (st->list.count > 0)
			--st->list.count;
	}
}

static void on_restore_confirm_done(GObject *src, GAsyncResult *res,
				    gpointer data)
{
	struct kb_ui_state *st = data;
	GError *err = NULL;
	int choice = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src),
						    res, &err);

	g_clear_error(&err);
	if (st->destroyed || choice != 1) {
		kb_unref(st);
		return;
	}
	stop_recording(st);
	ms_keybinds_load_defaults(&st->list);
	if (save_and_reload(st)) {
		notify_host(st, ms_tr(
			"已清除自定义项并恢复最初默认快捷键",
			"Custom shortcuts cleared; defaults restored"));
		ms_show_corner_toast(
			st->parent_win, st->cfg,
			ms_tr("快捷键已恢复默认", "Shortcuts Restored"),
			ms_tr("已恢复至 Material Shell 最初的默认快捷键配置。",
			      "Restored original default keybindings."),
			false);
	} else {
		ms_keybinds_load_kdl(st->kdl_path, &st->list);
	}
	rebuild_kb_rows(st);
	kb_unref(st);
}

static void on_restore_defaults_clicked(GtkButton *btn, gpointer data)
{
	struct kb_ui_state *st = data;
	GtkAlertDialog *dlg;
	const char *btns[3];

	(void)btn;
	stop_recording(st);
	btns[0] = ms_tr("取消", "Cancel");
	btns[1] = ms_tr("确认恢复默认", "Restore Defaults");
	btns[2] = NULL;
	dlg = gtk_alert_dialog_new(
		"%s", ms_tr("确认恢复默认快捷键？",
			    "Restore Default Shortcuts?"));
	gtk_alert_dialog_set_detail(
		dlg, ms_tr("注意：此操作将清除当前您已配置好的所有快捷键，"
			   "并恢复回到 Material Shell 最初的默认快捷键配置。",
			   "Warning: This will clear all custom shortcuts you "
			   "configured and restore the original defaults."));
	gtk_alert_dialog_set_buttons(dlg, btns);
	gtk_alert_dialog_set_cancel_button(dlg, 0);
	gtk_alert_dialog_set_default_button(dlg, 0);
	gtk_alert_dialog_choose(dlg, st->parent_win, st->cancellable,
				on_restore_confirm_done, kb_ref(st));
	g_object_unref(dlg);
}

/* ---------- 5. 行列表与页面构建 ---------- */

static const char *pick_row_icon(const struct ms_keybind *kb)
{
	if (strstr(kb->target, "screenshot") != NULL)
		return "photo_camera";
	if (kb->kind == MS_KB_ACTION)
		return "web_asset";
	if (strstr(kb->target, "kitty") != NULL)
		return "code";
	if (strstr(kb->target, "dolphin") != NULL ||
	    strstr(kb->target, "nautilus") != NULL)
		return "folder";
	if (strstr(kb->target, "chrome") != NULL)
		return "language";
	return "keyboard";
}

static GtkWidget *make_icon_action_btn(struct kb_ui_state *st,
				       const char *glyph, const char *tip,
				       ssize_t idx, GCallback cb)
{
	GtkWidget *b = gtk_button_new();

	gtk_button_set_child(GTK_BUTTON(b), make_micon(glyph, 14));
	gtk_widget_add_css_class(b, "ms-icon-btn");
	gtk_widget_set_tooltip_text(b, tip);
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	set_ptr(b);
	g_object_set_data(G_OBJECT(b), "kb-idx", GINT_TO_POINTER((int)idx));
	g_signal_connect(b, "clicked", cb, st);
	return b;
}

static GtkWidget *build_kb_row(struct kb_ui_state *st, size_t idx)
{
	const struct ms_keybind *kb = &st->list.items[idx];
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(pick_row_icon(kb), 13);
	GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *title = gtk_label_new(
		kb->title[0] != '\0' ? kb->title : kb->target);
	GtkWidget *tag = gtk_label_new(
		kb->is_default ? ms_tr("预装", "Default") :
				 ms_tr("自定义", "Custom"));
	GtkWidget *cmd_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *ent = gtk_entry_new();
	GtkEventController *foc = gtk_event_controller_focus_new();
	GtkWidget *pill = gtk_label_new(kb->combo);
	const char *pos = (st->list.count == 1) ? "ms-tile-single" :
			  (idx == 0) ? "ms-tile-top" :
			  (idx + 1 == st->list.count) ? "ms-tile-bot" :
							"ms-tile-mid";

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos);

	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 34, 34);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 34, 34);
	gtk_widget_set_halign(ico, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(ico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(title), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(title, "ms-tile-title");
	gtk_widget_add_css_class(tag, "ms-kb-tag");
	gtk_box_append(GTK_BOX(top), title);
	gtk_box_append(GTK_BOX(top), tag);

	gtk_editable_set_text(GTK_EDITABLE(ent), kb->target);
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(ent),
		ms_tr("输入目标进程/命令或点击右侧文件夹选择…",
		      "Enter command or pick file via folder icon…"));
	gtk_widget_set_size_request(ent, KB_ENTRY_WIDTH, -1);
	gtk_widget_set_hexpand(ent, FALSE);
	g_object_set_data(G_OBJECT(ent), "kb-idx", GINT_TO_POINTER((int)idx));
	g_signal_connect(ent, "activate", G_CALLBACK(on_target_activate), st);
	g_signal_connect(foc, "enter", G_CALLBACK(on_entry_focus_enter), st);
	g_signal_connect(foc, "leave", G_CALLBACK(on_target_focus_leave), st);
	gtk_widget_add_controller(ent, foc);

	gtk_widget_set_halign(cmd_box, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(cmd_box), ent);
	gtk_box_append(GTK_BOX(cmd_box), make_icon_action_btn(
		st, "folder_open",
		ms_tr("打开默认文件管理器选择要启动的文件",
		      "Choose target file with default file manager"),
		(ssize_t)idx, G_CALLBACK(on_folder_btn_clicked)));

	gtk_widget_set_hexpand(mid, TRUE);
	gtk_box_append(GTK_BOX(mid), top);
	gtk_box_append(GTK_BOX(mid), cmd_box);

	gtk_widget_add_css_class(pill, "ms-kbd-pill");
	gtk_label_set_xalign(GTK_LABEL(pill), 0.5f);
	gtk_widget_set_valign(pill, GTK_ALIGN_CENTER);
	if (st->pill_group)
		gtk_size_group_add_widget(st->pill_group, pill);

	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), mid);
	gtk_box_append(GTK_BOX(row), pill);
	gtk_box_append(GTK_BOX(row), make_icon_action_btn(
		st, "edit",
		ms_tr("点击后在键盘上直接按下新快捷键（自动保存）",
		      "Click then press new shortcut keys (auto-saves)"),
		(ssize_t)idx, G_CALLBACK(on_edit_btn_clicked)));
	{
		GtkWidget *del = make_icon_action_btn(
			st, "delete",
			ms_tr("删除此快捷键", "Delete shortcut"),
			(ssize_t)idx, G_CALLBACK(on_delete_btn_clicked));

		gtk_widget_add_css_class(del, "ms-icon-btn-del");
		gtk_box_append(GTK_BOX(row), del);
	}

	g_ptr_array_add(st->pill_lbls, pill);
	g_ptr_array_add(st->target_ents, ent);
	return row;
}

static void rebuild_kb_rows(struct kb_ui_state *st)
{
	GtkWidget *child;
	char buf[128];
	size_t i;

	if (!st || st->destroyed || !st->list_box)
		return;
	st->rebuilding = true;
	while ((child = gtk_widget_get_first_child(st->list_box)) != NULL)
		gtk_box_remove(GTK_BOX(st->list_box), child);
	g_ptr_array_set_size(st->pill_lbls, 0);
	g_ptr_array_set_size(st->target_ents, 0);
	g_clear_object(&st->pill_group);
	st->pill_group = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);

	for (i = 0; i < st->list.count; ++i)
		gtk_box_append(GTK_BOX(st->list_box), build_kb_row(st, i));
	st->rebuilding = false;

	snprintf(buf, sizeof(buf),
		 MS_TR("当前共 %zu 条快捷键 · 点击铅笔直接按键录制自动保存",
		       "%zu shortcuts · Click pencil to record & auto-save"),
		 st->list.count);
	gtk_label_set_text(GTK_LABEL(st->count_lbl), buf);
}

static GtkWidget *build_add_card(struct kb_ui_state *st)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *hdr = gtk_label_new(
		ms_tr("添加新的自定义快捷键", "Add New Custom Shortcut"));
	GtkWidget *r1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *r2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *r3 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *ok = gtk_button_new_with_label(
		ms_tr("保存并添加", "Save & Add"));
	GtkWidget *cancel = gtk_button_new_with_label(
		ms_tr("取消", "Cancel"));

	gtk_widget_add_css_class(card, "ms-tile");
	gtk_widget_add_css_class(card, "ms-tile-single");
	gtk_label_set_xalign(GTK_LABEL(hdr), 0.0);
	gtk_widget_add_css_class(hdr, "ms-tile-title");

	st->add_title_ent = gtk_entry_new();
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->add_title_ent),
		ms_tr("快捷键名称（如：打开终端）",
		      "Shortcut title (e.g. Launch Terminal)"));
	gtk_widget_set_size_request(st->add_title_ent, KB_ENTRY_WIDTH, -1);
	{
		GtkEventController *f1 = gtk_event_controller_focus_new();

		g_signal_connect(f1, "enter",
				 G_CALLBACK(on_entry_focus_enter), st);
		gtk_widget_add_controller(st->add_title_ent, f1);
	}

	st->add_combo_lbl = gtk_label_new(ms_tr("未录制", "Not set"));
	gtk_widget_add_css_class(st->add_combo_lbl, "ms-kbd-pill");
	gtk_label_set_xalign(GTK_LABEL(st->add_combo_lbl), 0.5f);
	gtk_widget_set_valign(st->add_combo_lbl, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(r1), st->add_title_ent);
	gtk_box_append(GTK_BOX(r1), st->add_combo_lbl);
	gtk_box_append(GTK_BOX(r1), make_icon_action_btn(
		st, "edit",
		ms_tr("点击后按下键盘组合键进行录制",
		      "Click then press keys to record"),
		-1, G_CALLBACK(on_edit_btn_clicked)));

	st->add_target_ent = gtk_entry_new();
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->add_target_ent),
		ms_tr("手动输入要启动的命令/程序，或点右侧文件夹选择文件…",
		      "Type target command or pick file via folder icon…"));
	gtk_widget_set_size_request(st->add_target_ent, KB_ENTRY_WIDTH, -1);
	{
		GtkEventController *f2 = gtk_event_controller_focus_new();

		g_signal_connect(f2, "enter",
				 G_CALLBACK(on_entry_focus_enter), st);
		gtk_widget_add_controller(st->add_target_ent, f2);
	}
	gtk_box_append(GTK_BOX(r2), st->add_target_ent);
	gtk_box_append(GTK_BOX(r2), make_icon_action_btn(
		st, "folder_open",
		ms_tr("打开默认文件管理器选择要启动的文件",
		      "Choose target file with default file manager"),
		-1, G_CALLBACK(on_folder_btn_clicked)));

	gtk_widget_add_css_class(ok, "ms-primary");
	gtk_widget_add_css_class(cancel, "ms-outlined");
	set_ptr(ok);
	set_ptr(cancel);
	g_signal_connect(ok, "clicked", G_CALLBACK(on_add_confirm), st);
	g_signal_connect(cancel, "clicked",
			 G_CALLBACK(on_toggle_add_card), st);
	gtk_box_append(GTK_BOX(r3), ok);
	gtk_box_append(GTK_BOX(r3), cancel);

	gtk_box_append(GTK_BOX(card), hdr);
	gtk_box_append(GTK_BOX(card), r1);
	gtk_box_append(GTK_BOX(card), r2);
	gtk_box_append(GTK_BOX(card), r3);
	gtk_widget_set_visible(card, FALSE);
	return card;
}

static void on_parent_active_changed(GObject *obj, GParamSpec *ps,
				     gpointer data)
{
	struct kb_ui_state *st = data;

	(void)ps;
	if (!st || st->destroyed || !st->recording)
		return;
	if (!gtk_window_is_active(GTK_WINDOW(obj)))
		stop_recording(st);
}

static void on_kb_page_destroy(GtkWidget *w, gpointer data)
{
	struct kb_ui_state *st = data;

	(void)w;
	st->destroyed = true;
	st->recording = false;
	if (st->cancellable)
		g_cancellable_cancel(st->cancellable);
	kb_portal_cleanup(st);
	if (st->parent_win && st->active_sig_id != 0) {
		g_signal_handler_disconnect(st->parent_win, st->active_sig_id);
		st->active_sig_id = 0;
	}
	if (st->parent_win && st->key_ctrl) {
		gtk_widget_remove_controller(GTK_WIDGET(st->parent_win),
					     st->key_ctrl);
		st->key_ctrl = NULL;
	}
	kb_unref(st);
}

GtkWidget *ms_keybinds_ui_create(GtkWindow *parent_win,
				 const struct ms_config *cfg,
				 ms_kb_ui_notify_fn notify_cb,
				 void *user_data)
{
	struct kb_ui_state *st = g_new0(struct kb_ui_state, 1);
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *gtitle = gtk_label_new(
		ms_tr("快捷键管理（实时同步 Niri 配置）",
		      "Keyboard Shortcuts (Live Niri Sync)"));
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *top_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *rst_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *add_btn = gtk_button_new_with_label(
		ms_tr("+ 添加快捷键", "+ Add Shortcut"));
	GtkWidget *rst_btn = gtk_button_new_with_label(
		ms_tr("恢复默认快捷键", "Restore Default Shortcuts"));
	GtkWidget *warn = gtk_label_new(
		ms_tr("注意：此操作将清除当前已配置好的所有快捷键，"
		      "并恢复回到最初默认快捷键配置。",
		      "Warning: This clears all currently configured custom "
		      "shortcuts and restores the original defaults."));

	st->refcnt = 1;
	st->parent_win = parent_win;
	st->page_root = scr;
	st->cfg = cfg;
	st->notify_cb = notify_cb;
	st->user_data = user_data;
	st->rec_idx = -2;
	st->cancellable = g_cancellable_new();
	st->pill_lbls = g_ptr_array_new();
	st->target_ents = g_ptr_array_new();
	ms_keybind_list_init(&st->list);
	ms_keybinds_niri_config_path(st->kdl_path, sizeof(st->kdl_path));

	st->active_sig_id = g_signal_connect(
		parent_win, "notify::is-active",
		G_CALLBACK(on_parent_active_changed), st);
	st->key_ctrl = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(st->key_ctrl,
						   GTK_PHASE_CAPTURE);
	g_signal_connect(st->key_ctrl, "key-pressed",
			 G_CALLBACK(on_win_key_capture), st);
	g_signal_connect(st->key_ctrl, "key-released",
			 G_CALLBACK(on_win_key_release), st);
	gtk_widget_add_controller(GTK_WIDGET(parent_win), st->key_ctrl);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_widget_set_margin_end(body, 6);
	gtk_widget_set_margin_bottom(body, 10);

	gtk_label_set_xalign(GTK_LABEL(gtitle), 0.0);
	gtk_widget_add_css_class(gtitle, "ms-group-title");
	gtk_box_append(GTK_BOX(body), gtitle);

	st->count_lbl = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->count_lbl), 0.0);
	gtk_widget_set_hexpand(st->count_lbl, TRUE);
	gtk_widget_add_css_class(st->count_lbl, "ms-muted");

	gtk_widget_add_css_class(add_btn, "ms-primary");
	set_ptr(add_btn);
	g_signal_connect(add_btn, "clicked",
			 G_CALLBACK(on_toggle_add_card), st);
	gtk_box_append(GTK_BOX(top_row), st->count_lbl);
	gtk_box_append(GTK_BOX(top_row), add_btn);

	gtk_widget_add_css_class(rst_btn, "ms-danger");
	set_ptr(rst_btn);
	g_signal_connect(rst_btn, "clicked",
			 G_CALLBACK(on_restore_defaults_clicked), st);
	gtk_label_set_xalign(GTK_LABEL(warn), 0.0);
	gtk_label_set_wrap(GTK_LABEL(warn), TRUE);
	gtk_widget_set_hexpand(warn, TRUE);
	gtk_widget_add_css_class(warn, "ms-warn-note");
	gtk_box_append(GTK_BOX(rst_row), rst_btn);
	gtk_box_append(GTK_BOX(rst_row), warn);

	gtk_widget_add_css_class(bar, "ms-tile");
	gtk_widget_add_css_class(bar, "ms-tile-single");
	gtk_box_append(GTK_BOX(bar), top_row);
	gtk_box_append(GTK_BOX(bar), rst_row);
	gtk_box_append(GTK_BOX(body), bar);

	st->add_card = build_add_card(st);
	gtk_box_append(GTK_BOX(body), st->add_card);

	st->list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	gtk_box_append(GTK_BOX(body), st->list_box);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	g_object_set_data(G_OBJECT(scr), "kb-ui-state", st);
	g_signal_connect(scr, "destroy", G_CALLBACK(on_kb_page_destroy), st);
	return scr;
}

/*
 * ms_keybinds_ui_on_enter - 切入快捷键页时按磁盘指纹增量同步 Niri 配置
 *
 * 仅当 config.kdl 的 (mtime_sec, mtime_nsec, size) 相对上次加载发生变化时
 * 才重新解析并重建行控件，切页零额外磁盘解析与 GTK 构树开销。
 */
void ms_keybinds_ui_on_enter(GtkWidget *page)
{
	struct kb_ui_state *st;
	struct stat sb;
	bool same_file = false;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "kb-ui-state");
	if (!st || st->destroyed)
		return;
	stop_recording(st);
	if (stat(st->kdl_path, &sb) == 0) {
		same_file = st->loaded &&
			    (int64_t)sb.st_mtim.tv_sec == st->kdl_mtime_sec &&
			    (int64_t)sb.st_mtim.tv_nsec == st->kdl_mtime_nsec &&
			    (int64_t)sb.st_size == st->kdl_size;
		if (same_file)
			return;
		st->kdl_mtime_sec = (int64_t)sb.st_mtim.tv_sec;
		st->kdl_mtime_nsec = (int64_t)sb.st_mtim.tv_nsec;
		st->kdl_size = (int64_t)sb.st_size;
	}
	ms_keybinds_load_kdl(st->kdl_path, &st->list);
	st->loaded = true;
	rebuild_kb_rows(st);
}

void ms_keybinds_ui_on_leave(GtkWidget *page)
{
	struct kb_ui_state *st;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "kb-ui-state");
	if (!st || st->destroyed)
		return;
	stop_recording(st);
}
