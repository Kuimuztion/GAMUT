/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * right_panel.c - 右上角三合一快捷控制中心浮层（网络 / 蓝牙 / 音频）
 *
 * 锚定于屏幕右上角（Waybar 顶栏下方），复用 net_bt_ui.c 的网络与蓝牙视图，
 * 并内置 PipeWire 音频输出/麦克风实时控制页及一键直达 Win+H 软件中心的入口。
 */
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "net_bt_ui.h"
#include "right_panel.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "theme_css.h"

#define RPANEL_APP_ID	MS_APP_ID ".rpanel"
#define RPANEL_WIDTH	440
#define RPANEL_HEIGHT	548

struct ms_rpanel_handle {
	GtkWidget		*win;
	GtkCssProvider		*css;
	GtkWidget		*stack;
	GtkWidget		*tab_btns[3];
	GtkWidget		*net_view;
	GtkWidget		*bt_view;
	GtkWidget		*sink_dd;
	GtkWidget		*sink_sc;
	GtkWidget		*sink_val;
	GtkWidget		*sink_mute;
	GtkWidget		*src_dd;
	GtkWidget		*src_sc;
	GtkWidget		*src_val;
	GtkWidget		*src_mute;
	struct ms_audio_snapshot audio;
	enum ms_rpanel_tab	active_tab;
	struct ms_config	cfg;
	struct ms_palette	pal;
	bool			daemon_mode;
	bool			syncing;
	bool			destroyed;
};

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

static void set_ptr(GtkWidget *w)
{
	gtk_widget_set_cursor_from_name(w, "pointer");
}

static void update_audio_mute_btn(GtkWidget *btn, bool is_mic, bool muted)
{
	const char *glyph;
	const char *tip;

	if (!btn)
		return;
	if (is_mic) {
		glyph = muted ? "mic_off" : "mic";
		tip = muted ? ms_tr("取消麦克风静音", "Unmute microphone")
			    : ms_tr("静音麦克风", "Mute microphone");
	} else {
		glyph = muted ? "volume_off" : "volume_up";
		tip = muted ? ms_tr("取消静音", "Unmute")
			    : ms_tr("静音输出", "Mute output");
	}
	gtk_button_set_child(GTK_BUTTON(btn), make_micon(glyph, 12));
	gtk_widget_set_tooltip_text(btn, tip);
}

static void refresh_audio_tab(struct ms_rpanel_handle *st)
{
	const char *sinks[MS_MAX_AUDIO_DEVS + 1];
	const char *srcs[MS_MAX_AUDIO_DEVS + 1];
	guint def_sink = 0;
	guint def_src = 0;
	size_t i;
	char vbuf[16];

	memset(&st->audio, 0, sizeof(st->audio));
	ms_sys_probe_audio(&st->audio);
	st->syncing = true;

	for (i = 0; i < st->audio.sink_cnt; ++i) {
		sinks[i] = st->audio.sinks[i].name;
		if (st->audio.sinks[i].is_default)
			def_sink = (guint)i;
	}
	if (st->audio.sink_cnt == 0)
		sinks[0] = ms_tr("无音频输出", "No output");
	sinks[st->audio.sink_cnt ? st->audio.sink_cnt : 1] = NULL;
	gtk_drop_down_set_model(GTK_DROP_DOWN(st->sink_dd),
				G_LIST_MODEL(gtk_string_list_new(sinks)));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->sink_dd), def_sink);
	if (st->audio.sink_cnt > 0) {
		int v = st->audio.sinks[def_sink].vol_pct;
		bool m = st->audio.sinks[def_sink].muted;

		gtk_range_set_value(GTK_RANGE(st->sink_sc), (double)v);
		snprintf(vbuf, sizeof(vbuf), "%d%%", v);
		gtk_label_set_text(GTK_LABEL(st->sink_val), vbuf);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->sink_mute),
					     m);
		update_audio_mute_btn(st->sink_mute, false, m);
	} else {
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->sink_mute),
					     FALSE);
		update_audio_mute_btn(st->sink_mute, false, false);
	}

	for (i = 0; i < st->audio.source_cnt; ++i) {
		srcs[i] = st->audio.sources[i].name;
		if (st->audio.sources[i].is_default)
			def_src = (guint)i;
	}
	if (st->audio.source_cnt == 0)
		srcs[0] = ms_tr("无麦克风", "No microphone");
	srcs[st->audio.source_cnt ? st->audio.source_cnt : 1] = NULL;
	gtk_drop_down_set_model(GTK_DROP_DOWN(st->src_dd),
				G_LIST_MODEL(gtk_string_list_new(srcs)));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->src_dd), def_src);
	if (st->audio.source_cnt > 0) {
		int v = st->audio.sources[def_src].vol_pct;
		bool m = st->audio.sources[def_src].muted;

		gtk_range_set_value(GTK_RANGE(st->src_sc), (double)v);
		snprintf(vbuf, sizeof(vbuf), "%d%%", v);
		gtk_label_set_text(GTK_LABEL(st->src_val), vbuf);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->src_mute),
					     m);
		update_audio_mute_btn(st->src_mute, true, m);
	} else {
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->src_mute),
					     FALSE);
		update_audio_mute_btn(st->src_mute, true, false);
	}
	st->syncing = false;
}

static void on_sink_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
	char vbuf[16];

	(void)ps;
	if (st->syncing || idx >= st->audio.sink_cnt)
		return;
	ms_sys_set_audio_default_async(st->audio.sinks[idx].id);
	st->syncing = true;
	gtk_range_set_value(GTK_RANGE(st->sink_sc),
			    (double)st->audio.sinks[idx].vol_pct);
	snprintf(vbuf, sizeof(vbuf), "%d%%", st->audio.sinks[idx].vol_pct);
	gtk_label_set_text(GTK_LABEL(st->sink_val), vbuf);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->sink_mute),
				     st->audio.sinks[idx].muted);
	update_audio_mute_btn(st->sink_mute, false, st->audio.sinks[idx].muted);
	st->syncing = false;
}

static void on_src_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
	char vbuf[16];

	(void)ps;
	if (st->syncing || idx >= st->audio.source_cnt)
		return;
	ms_sys_set_audio_default_async(st->audio.sources[idx].id);
	st->syncing = true;
	gtk_range_set_value(GTK_RANGE(st->src_sc),
			    (double)st->audio.sources[idx].vol_pct);
	snprintf(vbuf, sizeof(vbuf), "%d%%", st->audio.sources[idx].vol_pct);
	gtk_label_set_text(GTK_LABEL(st->src_val), vbuf);
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->src_mute),
				     st->audio.sources[idx].muted);
	update_audio_mute_btn(st->src_mute, true, st->audio.sources[idx].muted);
	st->syncing = false;
}

static void on_sink_vol_changed(GtkRange *rng, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	int v = (int)(gtk_range_get_value(rng) + 0.5);
	char buf[16];

	snprintf(buf, sizeof(buf), "%d%%", v);
	gtk_label_set_text(GTK_LABEL(st->sink_val), buf);
	if (!st->syncing)
		ms_sys_set_audio_volume_async(false, v);
}

static void on_src_vol_changed(GtkRange *rng, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	int v = (int)(gtk_range_get_value(rng) + 0.5);
	char buf[16];

	snprintf(buf, sizeof(buf), "%d%%", v);
	gtk_label_set_text(GTK_LABEL(st->src_val), buf);
	if (!st->syncing)
		ms_sys_set_audio_volume_async(true, v);
}

static void on_sink_mute_toggled(GtkToggleButton *btn, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	bool muted = gtk_toggle_button_get_active(btn) != FALSE;

	update_audio_mute_btn(GTK_WIDGET(btn), false, muted);
	if (!st->syncing)
		ms_sys_set_audio_mute_async(false, muted);
}

static void on_src_mute_toggled(GtkToggleButton *btn, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	bool muted = gtk_toggle_button_get_active(btn) != FALSE;

	update_audio_mute_btn(GTK_WIDGET(btn), true, muted);
	if (!st->syncing)
		ms_sys_set_audio_mute_async(true, muted);
}

static GtkWidget *build_audio_card(const char *icon, const char *title,
				   bool is_mic,
				   GtkWidget **dd_out, GtkWidget **sc_out,
				   GtkWidget **val_out, GtkWidget **mute_out)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *dd = gtk_drop_down_new(NULL, NULL);
	GtkWidget *sc = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
						 0.0, 150.0, 1.0);
	GtkWidget *vl = gtk_label_new("100%");
	GtkWidget *mb = gtk_toggle_button_new();

	gtk_widget_add_css_class(card, "ms-tile");
	gtk_widget_add_css_class(card, "ms-tile-single");
	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_set_hexpand(tl, TRUE);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mb), FALSE);
	update_audio_mute_btn(mb, is_mic, false);
	gtk_widget_add_css_class(mb, "ms-outlined");
	set_ptr(mb);
	gtk_box_append(GTK_BOX(top), make_micon(icon, 13));
	gtk_box_append(GTK_BOX(top), tl);
	gtk_box_append(GTK_BOX(top), mb);

	gtk_widget_set_hexpand(dd, TRUE);
	set_ptr(dd);
	gtk_scale_set_draw_value(GTK_SCALE(sc), FALSE);
	gtk_widget_set_hexpand(sc, TRUE);
	set_ptr(sc);
	gtk_widget_add_css_class(vl, "ms-value");
	gtk_box_append(GTK_BOX(row), sc);
	gtk_box_append(GTK_BOX(row), vl);

	gtk_box_append(GTK_BOX(card), top);
	gtk_box_append(GTK_BOX(card), dd);
	gtk_box_append(GTK_BOX(card), row);

	*dd_out = dd;
	*sc_out = sc;
	*val_out = vl;
	*mute_out = mb;
	return card;
}

static GtkWidget *build_audio_page(struct ms_rpanel_handle *st)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *out_card = build_audio_card(
		"volume_up", ms_tr("音频输出", "Output"), false,
		&st->sink_dd, &st->sink_sc, &st->sink_val, &st->sink_mute);
	GtkWidget *in_card = build_audio_card(
		"mic", ms_tr("麦克风输入", "Microphone"), true,
		&st->src_dd, &st->src_sc, &st->src_val, &st->src_mute);

	g_signal_connect(st->sink_dd, "notify::selected",
			 G_CALLBACK(on_sink_dd_changed), st);
	g_signal_connect(st->src_dd, "notify::selected",
			 G_CALLBACK(on_src_dd_changed), st);
	g_signal_connect(st->sink_sc, "value-changed",
			 G_CALLBACK(on_sink_vol_changed), st);
	g_signal_connect(st->src_sc, "value-changed",
			 G_CALLBACK(on_src_vol_changed), st);
	g_signal_connect(st->sink_mute, "toggled",
			 G_CALLBACK(on_sink_mute_toggled), st);
	g_signal_connect(st->src_mute, "toggled",
			 G_CALLBACK(on_src_mute_toggled), st);

	gtk_box_append(GTK_BOX(box), out_card);
	gtk_box_append(GTK_BOX(box), in_card);
	return box;
}

static void switch_rpanel_tab(struct ms_rpanel_handle *st,
			      enum ms_rpanel_tab tab, bool refresh)
{
	static const char *const names[3] = { "net", "bt", "audio" };
	int i;

	st->active_tab = tab;
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack), names[tab]);
	for (i = 0; i < 3; ++i) {
		if (i == (int)tab)
			gtk_widget_add_css_class(st->tab_btns[i], "active");
		else
			gtk_widget_remove_css_class(st->tab_btns[i], "active");
	}
	if (!refresh)
		return;
	if (tab == MS_RPANEL_NET)
		ms_net_view_refresh(st->net_view, false);
	else if (tab == MS_RPANEL_BT)
		ms_bt_view_refresh(st->bt_view, false);
	else
		refresh_audio_tab(st);
}

static void on_tab_clicked(GtkButton *btn, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "ms-rtab"));

	switch_rpanel_tab(st, (enum ms_rpanel_tab)idx, true);
}

static void on_open_hub_clicked(GtkButton *btn, gpointer data)
{
	struct ms_rpanel_handle *st = data;
	char exe[MS_PATH_MAX];
	char *argv[3];

	(void)btn;
	ms_rpanel_daemon_hide(st);
	ms_self_exe_path(exe, sizeof(exe), true);
	argv[0] = exe;
	argv[1] = (char *)"--hub";
	argv[2] = NULL;
	g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
		      NULL, NULL, NULL, NULL);
}

static gboolean on_rpanel_key(GtkEventControllerKey *ctrl, guint keyval,
			      guint keycode, GdkModifierType mods,
			      gpointer data)
{
	struct ms_rpanel_handle *st = data;

	(void)ctrl;
	(void)keycode;
	(void)mods;
	if (keyval == GDK_KEY_Escape) {
		if (st->daemon_mode)
			gtk_widget_set_visible(st->win, FALSE);
		else
			gtk_window_close(GTK_WINDOW(st->win));
		return TRUE;
	}
	return FALSE;
}

static void on_rpanel_close_clicked(GtkButton *btn, gpointer data)
{
	struct ms_rpanel_handle *st = data;

	(void)btn;
	if (st->daemon_mode)
		gtk_widget_set_visible(st->win, FALSE);
	else
		gtk_window_close(GTK_WINDOW(st->win));
}

static GtkWidget *make_tab_btn(struct ms_rpanel_handle *st, const char *icon,
			       const char *label, int idx)
{
	GtkWidget *btn = gtk_button_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);

	gtk_widget_set_halign(row, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), make_micon(icon, 12));
	gtk_box_append(GTK_BOX(row), gtk_label_new(label));
	gtk_button_set_child(GTK_BUTTON(btn), row);
	gtk_widget_add_css_class(btn, "ms-panel-tab");
	gtk_widget_set_hexpand(btn, TRUE);
	set_ptr(btn);
	g_object_set_data(G_OBJECT(btn), "ms-rtab", GINT_TO_POINTER(idx));
	g_signal_connect(btn, "clicked", G_CALLBACK(on_tab_clicked), st);
	return btn;
}

static void build_rpanel_window(struct ms_rpanel_handle *st,
				GtkApplication *app)
{
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *top_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *seg = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *hub_btn = gtk_button_new();
	GtkWidget *close_btn = gtk_button_new();
	GtkEventController *kctrl = gtk_event_controller_key_new();
	int top_m = st->cfg.bar_height + st->cfg.margin_top + 10;

	st->win = gtk_application_window_new(app);
	gtk_window_set_decorated(GTK_WINDOW(st->win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(st->win), FALSE);
	gtk_window_set_default_size(GTK_WINDOW(st->win),
				    RPANEL_WIDTH, RPANEL_HEIGHT);
	gtk_widget_set_size_request(st->win, RPANEL_WIDTH, RPANEL_HEIGHT);
	gtk_widget_add_css_class(st->win, "ms-window");
	gtk_widget_add_css_class(st->win, "ms-cal-window");

	gtk_layer_init_for_window(GTK_WINDOW(st->win));
	gtk_layer_set_namespace(GTK_WINDOW(st->win), "material-shell-rpanel");
	gtk_layer_set_layer(GTK_WINDOW(st->win), GTK_LAYER_SHELL_LAYER_OVERLAY);
	gtk_layer_set_keyboard_mode(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
	gtk_layer_set_anchor(GTK_WINDOW(st->win), GTK_LAYER_SHELL_EDGE_TOP,
			     TRUE);
	gtk_layer_set_anchor(GTK_WINDOW(st->win), GTK_LAYER_SHELL_EDGE_RIGHT,
			     TRUE);
	gtk_layer_set_margin(GTK_WINDOW(st->win), GTK_LAYER_SHELL_EDGE_TOP,
			     top_m);
	gtk_layer_set_margin(GTK_WINDOW(st->win), GTK_LAYER_SHELL_EDGE_RIGHT,
			     st->cfg.margin_side > 8 ? st->cfg.margin_side :
			     12);

	g_signal_connect(kctrl, "key-pressed", G_CALLBACK(on_rpanel_key), st);
	gtk_widget_add_controller(st->win, kctrl);

	gtk_widget_add_css_class(root, "ms-panel-root");
	gtk_widget_add_css_class(seg, "ms-panel-tabs");
	gtk_widget_set_hexpand(seg, TRUE);
	st->tab_btns[0] = make_tab_btn(st, "wifi", ms_tr("网络", "Wi-Fi"), 0);
	st->tab_btns[1] = make_tab_btn(st, "bluetooth",
				       ms_tr("蓝牙", "BT"), 1);
	st->tab_btns[2] = make_tab_btn(st, "volume_up",
				       ms_tr("音频", "Audio"), 2);
	gtk_box_append(GTK_BOX(seg), st->tab_btns[0]);
	gtk_box_append(GTK_BOX(seg), st->tab_btns[1]);
	gtk_box_append(GTK_BOX(seg), st->tab_btns[2]);

	gtk_button_set_child(GTK_BUTTON(hub_btn), make_micon("apps", 13));
	gtk_widget_set_tooltip_text(hub_btn, ms_tr(
		"打开软件与控制中心 (Win+H)", "Open Software & Hub (Win+H)"));
	gtk_widget_add_css_class(hub_btn, "ms-win-btn");
	set_ptr(hub_btn);
	g_signal_connect(hub_btn, "clicked",
			 G_CALLBACK(on_open_hub_clicked), st);

	gtk_button_set_child(GTK_BUTTON(close_btn), make_micon("close", 13));
	gtk_widget_add_css_class(close_btn, "ms-win-btn");
	gtk_widget_add_css_class(close_btn, "ms-win-close");
	set_ptr(close_btn);
	g_signal_connect(close_btn, "clicked",
			 G_CALLBACK(on_rpanel_close_clicked), st);

	gtk_box_append(GTK_BOX(top_bar), seg);
	gtk_box_append(GTK_BOX(top_bar), hub_btn);
	gtk_box_append(GTK_BOX(top_bar), close_btn);

	st->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(st->stack),
				      GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_widget_set_vexpand(st->stack, TRUE);
	st->net_view = ms_net_view_new(&st->pal);
	st->bt_view = ms_bt_view_new(&st->pal);
	gtk_stack_add_named(GTK_STACK(st->stack), st->net_view, "net");
	gtk_stack_add_named(GTK_STACK(st->stack), st->bt_view, "bt");
	gtk_stack_add_named(GTK_STACK(st->stack), build_audio_page(st),
			    "audio");

	gtk_box_append(GTK_BOX(root), top_bar);
	gtk_box_append(GTK_BOX(root), st->stack);
	gtk_window_set_child(GTK_WINDOW(st->win), root);
}

struct ms_rpanel_handle *ms_rpanel_attach(GtkApplication *app,
					  const struct ms_config *cfg,
					  const struct ms_palette *pal)
{
	struct ms_rpanel_handle *st;

	if (!app || !cfg || !pal)
		return NULL;
	st = g_new0(struct ms_rpanel_handle, 1);
	st->cfg = *cfg;
	st->pal = *pal;
	st->daemon_mode = true;
	build_rpanel_window(st, app);
	switch_rpanel_tab(st, MS_RPANEL_NET, false);
	gtk_widget_set_visible(st->win, FALSE);
	return st;
}

void ms_rpanel_detach(struct ms_rpanel_handle *h)
{
	if (!h)
		return;
	h->destroyed = true;
	if (h->win) {
		gtk_window_destroy(GTK_WINDOW(h->win));
		h->win = NULL;
	}
	if (h->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(), GTK_STYLE_PROVIDER(h->css));
		g_clear_object(&h->css);
	}
	g_free(h);
}

void ms_rpanel_daemon_toggle(struct ms_rpanel_handle *h,
			     enum ms_rpanel_tab tab)
{
	if (!h || !h->win || h->destroyed)
		return;
	if (gtk_widget_get_visible(h->win) && h->active_tab == tab) {
		gtk_widget_set_visible(h->win, FALSE);
		return;
	}
	switch_rpanel_tab(h, tab, true);
	gtk_window_present(GTK_WINDOW(h->win));
}

void ms_rpanel_daemon_hide(struct ms_rpanel_handle *h)
{
	if (h && h->win && !h->destroyed)
		gtk_widget_set_visible(h->win, FALSE);
}

bool ms_rpanel_daemon_visible(struct ms_rpanel_handle *h)
{
	return h && h->win && !h->destroyed && gtk_widget_get_visible(h->win);
}

void ms_rpanel_daemon_reload(struct ms_rpanel_handle *h,
			     const struct ms_config *cfg,
			     const struct ms_palette *pal)
{
	int top_m;

	if (!h || !cfg || !pal || h->destroyed)
		return;
	h->cfg = *cfg;
	h->pal = *pal;
	top_m = cfg->bar_height + cfg->margin_top + 8;
	if (h->win) {
		gtk_layer_set_margin(GTK_WINDOW(h->win),
				     GTK_LAYER_SHELL_EDGE_TOP, top_m);
		gtk_layer_set_margin(GTK_WINDOW(h->win),
				     GTK_LAYER_SHELL_EDGE_RIGHT,
				     cfg->margin_side > 8 ?
				     cfg->margin_side : 12);
	}
	ms_net_view_set_palette(h->net_view, pal);
	ms_bt_view_set_palette(h->bt_view, pal);
}

static void on_standalone_activate(GtkApplication *app, gpointer data)
{
	struct ms_rpanel_handle *st = data;

	st->css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	build_rpanel_window(st, app);
	switch_rpanel_tab(st, st->active_tab, true);
	gtk_window_present(GTK_WINDOW(st->win));
}

int ms_rpanel_run(const struct ms_config *cfg,
		  const struct ms_palette *pal,
		  enum ms_rpanel_tab tab)
{
	struct ms_rpanel_handle *st;
	GtkApplication *app;
	int status;

	if (!cfg || !pal)
		return 1;
	st = g_new0(struct ms_rpanel_handle, 1);
	st->cfg = *cfg;
	st->pal = *pal;
	st->active_tab = tab;
	st->daemon_mode = false;
	app = gtk_application_new(RPANEL_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate",
			 G_CALLBACK(on_standalone_activate), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css));
		g_clear_object(&st->css);
	}
	g_object_unref(app);
	g_free(st);
	return status;
}
