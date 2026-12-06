/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * net_bt_ui.c - 可复用 Material 3 Expressive 网络与蓝牙图形化管理视图
 *
 * 被右上角快捷控制中心（right_panel.c）与 Win+H 独立控制/软件中心（hub_ui.c）
 * 共同挂载，所有 nmcli / bluetoothctl 调用均在后台 GThread 异步执行，搭配
 * M3 Expressive 动态波浪进度环反馈扫描与连接状态，主线程零阻塞。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "m3_widgets.h"
#include "net_bt_core.h"
#include "net_bt_ui.h"

struct ui_guard {
	gint	refcnt;
	gint	alive;
	void	*st;
};

static void guard_unref(struct ui_guard *g)
{
	if (g && g_atomic_int_dec_and_test(&g->refcnt))
		g_free(g);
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

static void set_ptr(GtkWidget *w)
{
	gtk_widget_set_cursor_from_name(w, "pointer");
}

static void clear_box(GtkWidget *box)
{
	GtkWidget *ch = gtk_widget_get_first_child(box);

	while (ch) {
		GtkWidget *next = gtk_widget_get_next_sibling(ch);

		gtk_box_remove(GTK_BOX(box), ch);
		ch = next;
	}
}

/* ==================== 网络管理视图 ==================== */

struct net_view_state {
	GtkWidget		*root;
	GtkWidget		*wifi_sw;
	GtkWidget		*status_lbl;
	GtkWidget		*ip_lbl;
	GtkWidget		*scan_btn;
	GtkWidget		*list_box;
	GtkWidget		*pw_card;
	GtkWidget		*pw_title;
	GtkWidget		*pw_entry;
	struct ms_wavy_spinner	*spinner;
	struct ui_guard		*guard;
	char			pending_ssid[128];
	bool			syncing;
	bool			busy;
};

struct net_job {
	struct ui_guard		*guard;
	int			kind;	/* 0=probe 1=wifi 2=conn 3=disc 4=del */
	bool			arg_b;
	char			arg1[128];
	char			arg2[128];
	char			err[192];
	int			ret;
	struct ms_net_snapshot	snap;
};

static void net_set_busy(struct net_view_state *st, bool busy,
			 const char *msg)
{
	st->busy = busy;
	if (st->spinner) {
		gtk_widget_set_visible(ms_wavy_spinner_widget(st->spinner),
				       busy);
		ms_wavy_spinner_set_active(st->spinner, busy);
	}
	if (st->scan_btn)
		gtk_widget_set_sensitive(st->scan_btn, !busy);
	if (msg && st->status_lbl)
		gtk_label_set_text(GTK_LABEL(st->status_lbl), msg);
}

static void launch_net_job(struct net_view_state *st, int kind, bool arg_b,
			   const char *a1, const char *a2, const char *msg);

static const char *wifi_sig_icon(int sig)
{
	if (sig >= 75)
		return "signal_wifi_4_bar";
	if (sig >= 50)
		return "network_wifi_3_bar";
	if (sig >= 25)
		return "network_wifi_2_bar";
	return "network_wifi_1_bar";
}

static void on_wifi_connect_clicked(GtkButton *btn, gpointer data)
{
	struct net_view_state *st = data;
	const char *ssid = g_object_get_data(G_OBJECT(btn), "ms-ssid");
	bool saved = GPOINTER_TO_INT(
		g_object_get_data(G_OBJECT(btn), "ms-saved")) != 0;
	bool secured = GPOINTER_TO_INT(
		g_object_get_data(G_OBJECT(btn), "ms-sec")) != 0;

	if (!ssid || st->busy)
		return;
	if (secured && !saved) {
		char title[192];

		snprintf(st->pending_ssid, sizeof(st->pending_ssid),
			 "%s", ssid);
		snprintf(title, sizeof(title),
			 ms_tr("输入「%s」密码", "Password for \"%s\""), ssid);
		gtk_label_set_text(GTK_LABEL(st->pw_title), title);
		gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
		gtk_widget_set_visible(st->pw_card, TRUE);
		gtk_widget_grab_focus(st->pw_entry);
		return;
	}
	gtk_widget_set_visible(st->pw_card, FALSE);
	launch_net_job(st, 2, false, ssid, "",
		       ms_tr("正在连接 Wi-Fi...", "Connecting to Wi-Fi..."));
}

static void on_wifi_disc_clicked(GtkButton *btn, gpointer data)
{
	struct net_view_state *st = data;
	const char *ssid = g_object_get_data(G_OBJECT(btn), "ms-ssid");

	if (!ssid || st->busy)
		return;
	launch_net_job(st, 3, false, ssid, "",
		       ms_tr("正在断开连接...", "Disconnecting..."));
}

static void on_wifi_forget_clicked(GtkButton *btn, gpointer data)
{
	struct net_view_state *st = data;
	const char *ssid = g_object_get_data(G_OBJECT(btn), "ms-ssid");

	if (!ssid || st->busy)
		return;
	launch_net_job(st, 4, false, ssid, "",
		       ms_tr("正在移除已存网络...", "Forgetting network..."));
}

static void on_pw_submit(GtkWidget *w, gpointer data)
{
	struct net_view_state *st = data;
	const char *pw = gtk_editable_get_text(GTK_EDITABLE(st->pw_entry));

	(void)w;
	if (st->pending_ssid[0] == '\0' || st->busy)
		return;
	gtk_widget_set_visible(st->pw_card, FALSE);
	launch_net_job(st, 2, false, st->pending_ssid, pw ? pw : "",
		       ms_tr("正在验证并连接 Wi-Fi...",
			     "Authenticating Wi-Fi..."));
}

static void on_pw_cancel(GtkButton *btn, gpointer data)
{
	struct net_view_state *st = data;

	(void)btn;
	gtk_widget_set_visible(st->pw_card, FALSE);
}

static GtkWidget *build_wifi_row(struct net_view_state *st,
				 const struct ms_wifi_ap *ap,
				 const char *pos_cls)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(wifi_sig_icon(ap->signal), 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(ap->ssid);
	GtkWidget *sl;
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	char sub[96];
	bool secured = ap->security[0] != '\0' &&
		       strcmp(ap->security, "--") != 0;

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos_cls);
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 34, 34);
	gtk_widget_set_size_request(ico, 34, 34);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	snprintf(sub, sizeof(sub), "%d%% · %s%s", ap->signal,
		 secured ? ap->security : ms_tr("开放", "Open"),
		 ap->in_use ? ms_tr(" · 已连接", " · Connected") :
		 (ap->saved ? ms_tr(" · 已保存", " · Saved") : ""));
	sl = gtk_label_new(sub);
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_box_append(GTK_BOX(txt), tl);
	gtk_box_append(GTK_BOX(txt), sl);

	if (ap->in_use) {
		GtkWidget *db = gtk_button_new_with_label(
			ms_tr("断开", "Disconnect"));

		gtk_widget_add_css_class(db, "ms-outlined");
		set_ptr(db);
		g_object_set_data_full(G_OBJECT(db), "ms-ssid",
				       g_strdup(ap->ssid), g_free);
		g_signal_connect(db, "clicked",
				 G_CALLBACK(on_wifi_disc_clicked), st);
		gtk_box_append(GTK_BOX(acts), db);
	} else {
		GtkWidget *cb = gtk_button_new_with_label(
			ms_tr("连接", "Connect"));

		gtk_widget_add_css_class(cb, "ms-tonal");
		set_ptr(cb);
		g_object_set_data_full(G_OBJECT(cb), "ms-ssid",
				       g_strdup(ap->ssid), g_free);
		g_object_set_data(G_OBJECT(cb), "ms-saved",
				  GINT_TO_POINTER(ap->saved ? 1 : 0));
		g_object_set_data(G_OBJECT(cb), "ms-sec",
				  GINT_TO_POINTER(secured ? 1 : 0));
		g_signal_connect(cb, "clicked",
				 G_CALLBACK(on_wifi_connect_clicked), st);
		gtk_box_append(GTK_BOX(acts), cb);
	}
	if (ap->saved) {
		GtkWidget *fb = gtk_button_new();

		gtk_button_set_child(GTK_BUTTON(fb), make_micon("delete", 12));
		gtk_widget_set_tooltip_text(fb, ms_tr("忘记网络", "Forget"));
		gtk_widget_add_css_class(fb, "ms-outlined");
		set_ptr(fb);
		g_object_set_data_full(G_OBJECT(fb), "ms-ssid",
				       g_strdup(ap->ssid), g_free);
		g_signal_connect(fb, "clicked",
				 G_CALLBACK(on_wifi_forget_clicked), st);
		gtk_box_append(GTK_BOX(acts), fb);
	}

	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), acts);
	return row;
}

static void render_net_snapshot(struct net_view_state *st,
				const struct ms_net_snapshot *snap,
				const char *err_msg)
{
	size_t i;

	st->syncing = true;
	gtk_widget_set_sensitive(st->wifi_sw,
				 snap->nm_available && snap->has_wifi);
	gtk_switch_set_active(GTK_SWITCH(st->wifi_sw), snap->wifi_enabled);
	st->syncing = false;

	if (err_msg && err_msg[0] != '\0') {
		gtk_label_set_text(GTK_LABEL(st->status_lbl), err_msg);
	} else if (!snap->nm_available) {
		gtk_label_set_text(GTK_LABEL(st->status_lbl),
				   ms_tr("未检测到 NetworkManager (nmcli)",
					 "NetworkManager (nmcli) not found"));
	} else if (snap->active_name[0] != '\0') {
		char s[220];

		snprintf(s, sizeof(s), ms_tr("已连接：%s (%s)",
					     "Connected: %s (%s)"),
			 snap->active_name, snap->active_type);
		gtk_label_set_text(GTK_LABEL(st->status_lbl), s);
	} else {
		gtk_label_set_text(GTK_LABEL(st->status_lbl),
				   ms_tr("当前未连接网络", "Disconnected"));
	}

	if (snap->active_ip[0] != '\0') {
		char ip[128];

		snprintf(ip, sizeof(ip), "IP: %s · %s",
			 snap->active_ip, snap->active_dev);
		gtk_label_set_text(GTK_LABEL(st->ip_lbl), ip);
		gtk_widget_set_visible(st->ip_lbl, TRUE);
	} else {
		gtk_widget_set_visible(st->ip_lbl, FALSE);
	}

	clear_box(st->list_box);
	if (!snap->wifi_enabled || snap->ap_cnt == 0) {
		GtkWidget *empty = gtk_label_new(
			snap->wifi_enabled ?
			ms_tr("未扫描到附近 Wi-Fi 热点，点击扫描重试",
			      "No Wi-Fi networks found; click Scan") :
			ms_tr("Wi-Fi 已关闭", "Wi-Fi is turned off"));

		gtk_widget_add_css_class(empty, "ms-muted");
		gtk_widget_set_margin_top(empty, 12);
		gtk_box_append(GTK_BOX(st->list_box), empty);
		return;
	}
	for (i = 0; i < snap->ap_cnt; ++i) {
		const char *cls = snap->ap_cnt == 1 ? "ms-tile-single" :
				  (i == 0 ? "ms-tile-top" :
				  (i + 1 == snap->ap_cnt ? "ms-tile-bot" :
				   "ms-tile-mid"));

		gtk_box_append(GTK_BOX(st->list_box),
			       build_wifi_row(st, &snap->aps[i], cls));
	}
}

static gboolean on_net_job_done(gpointer data)
{
	struct net_job *job = data;

	if (g_atomic_int_get(&job->guard->alive)) {
		struct net_view_state *st = job->guard->st;

		net_set_busy(st, false, NULL);
		render_net_snapshot(st, &job->snap,
				    job->ret != 0 ? job->err : NULL);
	}
	guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer net_worker(gpointer data)
{
	struct net_job *job = data;

	if (job->kind == 1)
		job->ret = ms_net_set_wifi_enabled(job->arg_b);
	else if (job->kind == 2)
		job->ret = ms_net_connect_wifi(job->arg1, job->arg2,
					       job->err, sizeof(job->err));
	else if (job->kind == 3)
		job->ret = ms_net_disconnect(job->arg1);
	else if (job->kind == 4)
		job->ret = ms_net_forget_wifi(job->arg1);

	ms_net_probe(&job->snap, job->kind == 0 && job->arg_b);
	g_idle_add(on_net_job_done, job);
	return NULL;
}

static void launch_net_job(struct net_view_state *st, int kind, bool arg_b,
			   const char *a1, const char *a2, const char *msg)
{
	struct net_job *job;
	GThread *th;

	if (st->busy)
		return;
	net_set_busy(st, true, msg);
	job = g_new0(struct net_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	job->kind = kind;
	job->arg_b = arg_b;
	if (a1)
		snprintf(job->arg1, sizeof(job->arg1), "%s", a1);
	if (a2)
		snprintf(job->arg2, sizeof(job->arg2), "%s", a2);
	th = g_thread_new("ms-net-job", net_worker, job);
	g_thread_unref(th);
}

static gboolean on_wifi_sw_set(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct net_view_state *st = data;

	(void)sw;
	if (st->syncing)
		return FALSE;
	launch_net_job(st, 1, state != FALSE, NULL, NULL,
		       state ? ms_tr("正在开启 Wi-Fi...", "Enabling Wi-Fi...") :
		       ms_tr("正在关闭 Wi-Fi...", "Disabling Wi-Fi..."));
	return FALSE;
}

static void on_net_scan_clicked(GtkButton *btn, gpointer data)
{
	struct net_view_state *st = data;

	(void)btn;
	launch_net_job(st, 0, true, NULL, NULL,
		       ms_tr("正在扫描附近 Wi-Fi...", "Scanning Wi-Fi..."));
}

static void on_net_view_destroy(GtkWidget *w, gpointer data)
{
	struct net_view_state *st = data;

	(void)w;
	g_atomic_int_set(&st->guard->alive, 0);
	st->guard->st = NULL;
	guard_unref(st->guard);
	g_free(st);
}

GtkWidget *ms_net_view_new(const struct ms_palette *pal)
{
	struct net_view_state *st;
	GtkWidget *hdr;
	GtkWidget *hdr_l;
	GtkWidget *hdr_r;
	GtkWidget *pw_row;
	GtkWidget *pw_ok;
	GtkWidget *pw_no;
	GtkWidget *scr;

	if (!pal)
		return NULL;
	st = g_new0(struct net_view_state, 1);
	st->guard = g_new0(struct ui_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	st->guard->st = st;

	st->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	g_object_set_data(G_OBJECT(st->root), "ms-net-st", st);
	g_signal_connect(st->root, "destroy",
			 G_CALLBACK(on_net_view_destroy), st);

	hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(hdr, "ms-tile");
	gtk_widget_add_css_class(hdr, "ms-tile-single");
	hdr_l = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand(hdr_l, TRUE);
	st->status_lbl = gtk_label_new(ms_tr("正在读取网络状态...",
					     "Loading network status..."));
	gtk_label_set_xalign(GTK_LABEL(st->status_lbl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(st->status_lbl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(st->status_lbl, "ms-tile-title");
	st->ip_lbl = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->ip_lbl), 0.0);
	gtk_widget_add_css_class(st->ip_lbl, "ms-tile-sub");
	gtk_widget_set_visible(st->ip_lbl, FALSE);
	gtk_box_append(GTK_BOX(hdr_l), st->status_lbl);
	gtk_box_append(GTK_BOX(hdr_l), st->ip_lbl);

	hdr_r = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	st->spinner = ms_wavy_spinner_new(28, pal);
	gtk_widget_set_visible(ms_wavy_spinner_widget(st->spinner), FALSE);
	st->scan_btn = gtk_button_new_with_label(ms_tr("扫描", "Scan"));
	gtk_widget_add_css_class(st->scan_btn, "ms-outlined");
	set_ptr(st->scan_btn);
	g_signal_connect(st->scan_btn, "clicked",
			 G_CALLBACK(on_net_scan_clicked), st);
	st->wifi_sw = gtk_switch_new();
	gtk_widget_set_valign(st->wifi_sw, GTK_ALIGN_CENTER);
	set_ptr(st->wifi_sw);
	g_signal_connect(st->wifi_sw, "state-set",
			 G_CALLBACK(on_wifi_sw_set), st);

	gtk_box_append(GTK_BOX(hdr_r), ms_wavy_spinner_widget(st->spinner));
	gtk_box_append(GTK_BOX(hdr_r), st->scan_btn);
	gtk_box_append(GTK_BOX(hdr_r), st->wifi_sw);
	gtk_box_append(GTK_BOX(hdr), hdr_l);
	gtk_box_append(GTK_BOX(hdr), hdr_r);

	/* 内联 Wi-Fi 密码输入卡片 */
	st->pw_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_add_css_class(st->pw_card, "ms-tile");
	gtk_widget_add_css_class(st->pw_card, "ms-tile-single");
	gtk_widget_set_visible(st->pw_card, FALSE);
	st->pw_title = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->pw_title), 0.0);
	gtk_widget_add_css_class(st->pw_title, "ms-tile-title");
	pw_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	st->pw_entry = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(st->pw_entry),
					      TRUE);
	gtk_widget_set_hexpand(st->pw_entry, TRUE);
	g_signal_connect(st->pw_entry, "activate",
			 G_CALLBACK(on_pw_submit), st);
	pw_ok = gtk_button_new_with_label(ms_tr("连接", "Connect"));
	gtk_widget_add_css_class(pw_ok, "ms-primary");
	set_ptr(pw_ok);
	g_signal_connect(pw_ok, "clicked", G_CALLBACK(on_pw_submit), st);
	pw_no = gtk_button_new_with_label(ms_tr("取消", "Cancel"));
	gtk_widget_add_css_class(pw_no, "ms-outlined");
	set_ptr(pw_no);
	g_signal_connect(pw_no, "clicked", G_CALLBACK(on_pw_cancel), st);
	gtk_box_append(GTK_BOX(pw_row), st->pw_entry);
	gtk_box_append(GTK_BOX(pw_row), pw_ok);
	gtk_box_append(GTK_BOX(pw_row), pw_no);
	gtk_box_append(GTK_BOX(st->pw_card), st->pw_title);
	gtk_box_append(GTK_BOX(st->pw_card), pw_row);

	scr = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	st->list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), st->list_box);

	gtk_box_append(GTK_BOX(st->root), hdr);
	gtk_box_append(GTK_BOX(st->root), st->pw_card);
	gtk_box_append(GTK_BOX(st->root), scr);
	return st->root;
}

void ms_net_view_refresh(GtkWidget *view, bool rescan)
{
	struct net_view_state *st;

	if (!view)
		return;
	st = g_object_get_data(G_OBJECT(view), "ms-net-st");
	if (st)
		launch_net_job(st, 0, rescan, NULL, NULL,
			       rescan ?
			       ms_tr("正在扫描附近 Wi-Fi...",
				     "Scanning Wi-Fi...") :
			       ms_tr("正在刷新网络状态...",
				     "Refreshing network..."));
}

void ms_net_view_set_palette(GtkWidget *view, const struct ms_palette *pal)
{
	struct net_view_state *st;

	if (!view || !pal)
		return;
	st = g_object_get_data(G_OBJECT(view), "ms-net-st");
	if (st && st->spinner)
		ms_wavy_spinner_set_palette(st->spinner, pal);
}

/* ==================== 蓝牙管理视图 ==================== */

struct bt_view_state {
	GtkWidget		*root;
	GtkWidget		*bt_sw;
	GtkWidget		*status_lbl;
	GtkWidget		*scan_btn;
	GtkWidget		*list_box;
	struct ms_wavy_spinner	*spinner;
	struct ui_guard		*guard;
	bool			syncing;
	bool			busy;
};

struct bt_job {
	struct ui_guard		*guard;
	/* 0=probe 1=power 2=scan 3=conn 4=disc 5=rm */
	int			kind;
	bool			arg_b;
	char			mac[32];
	char			err[192];
	int			ret;
	struct ms_bt_snapshot	snap;
};

static void bt_set_busy(struct bt_view_state *st, bool busy, const char *msg)
{
	st->busy = busy;
	if (st->spinner) {
		gtk_widget_set_visible(ms_wavy_spinner_widget(st->spinner),
				       busy);
		ms_wavy_spinner_set_active(st->spinner, busy);
	}
	if (st->scan_btn)
		gtk_widget_set_sensitive(st->scan_btn, !busy);
	if (msg && st->status_lbl)
		gtk_label_set_text(GTK_LABEL(st->status_lbl), msg);
}

static void launch_bt_job(struct bt_view_state *st, int kind, bool arg_b,
			  const char *mac, const char *msg);

static const char *bt_dev_icon(const struct ms_bt_dev *d)
{
	if (strstr(d->icon, "head") || strstr(d->icon, "audio"))
		return "headphones";
	if (strstr(d->icon, "mouse"))
		return "mouse";
	if (strstr(d->icon, "keyboard"))
		return "keyboard";
	if (strstr(d->icon, "phone"))
		return "smartphone";
	return d->connected ? "bluetooth_connected" : "bluetooth";
}

static void on_bt_conn_clicked(GtkButton *btn, gpointer data)
{
	struct bt_view_state *st = data;
	const char *mac = g_object_get_data(G_OBJECT(btn), "ms-mac");

	if (!mac || st->busy)
		return;
	launch_bt_job(st, 3, false, mac,
		      ms_tr("正在配对并连接蓝牙设备...",
			    "Connecting Bluetooth device..."));
}

static void on_bt_disc_clicked(GtkButton *btn, gpointer data)
{
	struct bt_view_state *st = data;
	const char *mac = g_object_get_data(G_OBJECT(btn), "ms-mac");

	if (!mac || st->busy)
		return;
	launch_bt_job(st, 4, false, mac,
		      ms_tr("正在断开蓝牙设备...", "Disconnecting..."));
}

static void on_bt_rm_clicked(GtkButton *btn, gpointer data)
{
	struct bt_view_state *st = data;
	const char *mac = g_object_get_data(G_OBJECT(btn), "ms-mac");

	if (!mac || st->busy)
		return;
	launch_bt_job(st, 5, false, mac,
		      ms_tr("正在移除蓝牙设备...", "Removing device..."));
}

static GtkWidget *build_bt_row(struct bt_view_state *st,
			       const struct ms_bt_dev *dev,
			       const char *pos_cls)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(bt_dev_icon(dev), 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(dev->name[0] ? dev->name : dev->mac);
	GtkWidget *sl;
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	char sub[128];

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos_cls);
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 34, 34);
	gtk_widget_set_size_request(ico, 34, 34);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	if (dev->battery >= 0) {
		snprintf(sub, sizeof(sub), "%s · %d%% · %s",
			 dev->connected ? ms_tr("已连接", "Connected") :
			 (dev->paired ? ms_tr("已配对", "Paired") :
			  ms_tr("附近设备", "Nearby")),
			 dev->battery, dev->mac);
	} else {
		snprintf(sub, sizeof(sub), "%s · %s",
			 dev->connected ? ms_tr("已连接", "Connected") :
			 (dev->paired ? ms_tr("已配对", "Paired") :
			  ms_tr("附近设备", "Nearby")),
			 dev->mac);
	}
	sl = gtk_label_new(sub);
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_box_append(GTK_BOX(txt), tl);
	gtk_box_append(GTK_BOX(txt), sl);

	if (dev->connected) {
		GtkWidget *db = gtk_button_new_with_label(
			ms_tr("断开", "Disconnect"));

		gtk_widget_add_css_class(db, "ms-outlined");
		set_ptr(db);
		g_object_set_data_full(G_OBJECT(db), "ms-mac",
				       g_strdup(dev->mac), g_free);
		g_signal_connect(db, "clicked",
				 G_CALLBACK(on_bt_disc_clicked), st);
		gtk_box_append(GTK_BOX(acts), db);
	} else {
		GtkWidget *cb = gtk_button_new_with_label(
			dev->paired ? ms_tr("连接", "Connect") :
			ms_tr("配对", "Pair"));

		gtk_widget_add_css_class(cb, "ms-tonal");
		set_ptr(cb);
		g_object_set_data_full(G_OBJECT(cb), "ms-mac",
				       g_strdup(dev->mac), g_free);
		g_signal_connect(cb, "clicked",
				 G_CALLBACK(on_bt_conn_clicked), st);
		gtk_box_append(GTK_BOX(acts), cb);
	}
	if (dev->paired) {
		GtkWidget *rb = gtk_button_new();

		gtk_button_set_child(GTK_BUTTON(rb), make_micon("delete", 12));
		gtk_widget_set_tooltip_text(rb, ms_tr("移除配对", "Remove"));
		gtk_widget_add_css_class(rb, "ms-outlined");
		set_ptr(rb);
		g_object_set_data_full(G_OBJECT(rb), "ms-mac",
				       g_strdup(dev->mac), g_free);
		g_signal_connect(rb, "clicked",
				 G_CALLBACK(on_bt_rm_clicked), st);
		gtk_box_append(GTK_BOX(acts), rb);
	}

	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), acts);
	return row;
}

static void render_bt_snapshot(struct bt_view_state *st,
			       const struct ms_bt_snapshot *snap,
			       const char *err_msg)
{
	size_t i;

	st->syncing = true;
	gtk_widget_set_sensitive(st->bt_sw, snap->has_bt);
	gtk_switch_set_active(GTK_SWITCH(st->bt_sw), snap->powered);
	st->syncing = false;

	if (err_msg && err_msg[0] != '\0') {
		gtk_label_set_text(GTK_LABEL(st->status_lbl), err_msg);
	} else if (!snap->has_bt) {
		gtk_label_set_text(GTK_LABEL(st->status_lbl),
				   ms_tr("未检测到蓝牙适配器",
					 "No Bluetooth adapter found"));
	} else if (snap->powered) {
		char s[192];

		snprintf(s, sizeof(s), ms_tr("蓝牙已开启 · %s",
					     "Bluetooth On · %s"),
			 snap->ctrl_name[0] ? snap->ctrl_name : "HCI");
		gtk_label_set_text(GTK_LABEL(st->status_lbl), s);
	} else {
		gtk_label_set_text(GTK_LABEL(st->status_lbl),
				   ms_tr("蓝牙已关闭", "Bluetooth Off"));
	}

	clear_box(st->list_box);
	if (!snap->powered || snap->dev_cnt == 0) {
		GtkWidget *empty = gtk_label_new(
			snap->powered ?
			ms_tr("暂无蓝牙设备，点击「扫描」发现附近设备",
			      "No Bluetooth devices; click Scan") :
			ms_tr("开启蓝牙后即可管理耳机、键鼠等设备",
			      "Turn on Bluetooth to manage devices"));

		gtk_widget_add_css_class(empty, "ms-muted");
		gtk_widget_set_margin_top(empty, 12);
		gtk_box_append(GTK_BOX(st->list_box), empty);
		return;
	}
	for (i = 0; i < snap->dev_cnt; ++i) {
		const char *cls = snap->dev_cnt == 1 ? "ms-tile-single" :
				  (i == 0 ? "ms-tile-top" :
				  (i + 1 == snap->dev_cnt ? "ms-tile-bot" :
				   "ms-tile-mid"));

		gtk_box_append(GTK_BOX(st->list_box),
			       build_bt_row(st, &snap->devs[i], cls));
	}
}

static gboolean on_bt_job_done(gpointer data)
{
	struct bt_job *job = data;

	if (g_atomic_int_get(&job->guard->alive)) {
		struct bt_view_state *st = job->guard->st;

		bt_set_busy(st, false, NULL);
		render_bt_snapshot(st, &job->snap,
				   job->ret != 0 ? job->err : NULL);
	}
	guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer bt_worker(gpointer data)
{
	struct bt_job *job = data;

	if (job->kind == 1)
		job->ret = ms_bt_set_power(job->arg_b);
	else if (job->kind == 2)
		job->ret = ms_bt_scan_once(5);
	else if (job->kind == 3)
		job->ret = ms_bt_connect(job->mac, job->err, sizeof(job->err));
	else if (job->kind == 4)
		job->ret = ms_bt_disconnect(job->mac);
	else if (job->kind == 5)
		job->ret = ms_bt_remove(job->mac);

	ms_bt_probe(&job->snap);
	g_idle_add(on_bt_job_done, job);
	return NULL;
}

static void launch_bt_job(struct bt_view_state *st, int kind, bool arg_b,
			  const char *mac, const char *msg)
{
	struct bt_job *job;
	GThread *th;

	if (st->busy)
		return;
	bt_set_busy(st, true, msg);
	job = g_new0(struct bt_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	job->kind = kind;
	job->arg_b = arg_b;
	if (mac)
		snprintf(job->mac, sizeof(job->mac), "%s", mac);
	th = g_thread_new("ms-bt-job", bt_worker, job);
	g_thread_unref(th);
}

static gboolean on_bt_sw_set(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct bt_view_state *st = data;

	(void)sw;
	if (st->syncing)
		return FALSE;
	launch_bt_job(st, 1, state != FALSE, NULL,
		      state ? ms_tr("正在开启蓝牙...", "Turning on...") :
		      ms_tr("正在关闭蓝牙...", "Turning off..."));
	return FALSE;
}

static void on_bt_scan_clicked(GtkButton *btn, gpointer data)
{
	struct bt_view_state *st = data;

	(void)btn;
	launch_bt_job(st, 2, false, NULL,
		      ms_tr("正在扫描附近蓝牙设备 (5s)...",
			    "Scanning Bluetooth devices (5s)..."));
}

static void on_bt_view_destroy(GtkWidget *w, gpointer data)
{
	struct bt_view_state *st = data;

	(void)w;
	g_atomic_int_set(&st->guard->alive, 0);
	st->guard->st = NULL;
	guard_unref(st->guard);
	g_free(st);
}

GtkWidget *ms_bt_view_new(const struct ms_palette *pal)
{
	struct bt_view_state *st;
	GtkWidget *hdr;
	GtkWidget *hdr_r;
	GtkWidget *scr;

	if (!pal)
		return NULL;
	st = g_new0(struct bt_view_state, 1);
	st->guard = g_new0(struct ui_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	st->guard->st = st;

	st->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	g_object_set_data(G_OBJECT(st->root), "ms-bt-st", st);
	g_signal_connect(st->root, "destroy",
			 G_CALLBACK(on_bt_view_destroy), st);

	hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(hdr, "ms-tile");
	gtk_widget_add_css_class(hdr, "ms-tile-single");
	st->status_lbl = gtk_label_new(ms_tr("正在读取蓝牙状态...",
					     "Loading Bluetooth..."));
	gtk_label_set_xalign(GTK_LABEL(st->status_lbl), 0.0);
	gtk_widget_set_hexpand(st->status_lbl, TRUE);
	gtk_widget_add_css_class(st->status_lbl, "ms-tile-title");

	hdr_r = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	st->spinner = ms_wavy_spinner_new(28, pal);
	gtk_widget_set_visible(ms_wavy_spinner_widget(st->spinner), FALSE);
	st->scan_btn = gtk_button_new_with_label(ms_tr("扫描", "Scan"));
	gtk_widget_add_css_class(st->scan_btn, "ms-outlined");
	set_ptr(st->scan_btn);
	g_signal_connect(st->scan_btn, "clicked",
			 G_CALLBACK(on_bt_scan_clicked), st);
	st->bt_sw = gtk_switch_new();
	gtk_widget_set_valign(st->bt_sw, GTK_ALIGN_CENTER);
	set_ptr(st->bt_sw);
	g_signal_connect(st->bt_sw, "state-set",
			 G_CALLBACK(on_bt_sw_set), st);

	gtk_box_append(GTK_BOX(hdr_r), ms_wavy_spinner_widget(st->spinner));
	gtk_box_append(GTK_BOX(hdr_r), st->scan_btn);
	gtk_box_append(GTK_BOX(hdr_r), st->bt_sw);
	gtk_box_append(GTK_BOX(hdr), st->status_lbl);
	gtk_box_append(GTK_BOX(hdr), hdr_r);

	scr = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	st->list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), st->list_box);

	gtk_box_append(GTK_BOX(st->root), hdr);
	gtk_box_append(GTK_BOX(st->root), scr);
	return st->root;
}

void ms_bt_view_refresh(GtkWidget *view, bool scan)
{
	struct bt_view_state *st;

	if (!view)
		return;
	st = g_object_get_data(G_OBJECT(view), "ms-bt-st");
	if (st)
		launch_bt_job(st, scan ? 2 : 0, false, NULL,
			      scan ?
			      ms_tr("正在扫描附近蓝牙设备 (5s)...",
				    "Scanning Bluetooth devices (5s)...") :
			      ms_tr("正在刷新蓝牙列表...",
				    "Refreshing Bluetooth..."));
}

void ms_bt_view_set_palette(GtkWidget *view, const struct ms_palette *pal)
{
	struct bt_view_state *st;

	if (!view || !pal)
		return;
	st = g_object_get_data(G_OBJECT(view), "ms-bt-st");
	if (st && st->spinner)
		ms_wavy_spinner_set_palette(st->spinner, pal);
}
