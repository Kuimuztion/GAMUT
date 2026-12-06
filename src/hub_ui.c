/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * hub_ui.c - Material 3 Expressive 独立软件与系统控制中心窗口 (Win + H)
 *
 * 核心结构：
 *   - 左侧 Material 3 Navigation Rail 托管 5 大页签：
 *     系统更新 / 搜索与安装 / 软件卸载 / 网络管理 / 蓝牙管理。
 *   - 顶部集成全局任务进度横幅（M3 Expressive 动态波浪圆环 + 波浪线性进度条），
 *     实时响应跨发行版包管理器安装、更新、卸载的流式进度与日志反馈。
 *   - 自动监听 settings.ini 变更，壁纸动态取色与深浅主题切换时瞬时同步换肤。
 */
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hub_ui.h"
#include "i18n.h"
#include "m3_widgets.h"
#include "net_bt_ui.h"
#include "pkg_core.h"
#include "theme_css.h"

#define HUB_APP_ID	MS_APP_ID ".hub"
#define HUB_NAV_CNT	5
#define HUB_MAX_SHOW	120

struct hub_guard {
	gint		refcnt;
	gint		alive;
	struct hub_st	*st;
};

struct hub_st {
	GtkWidget		*win;
	GtkCssProvider		*css;
	GFileMonitor		*cfg_mon;
	GtkWidget		*stack;
	GtkWidget		*nav_btns[HUB_NAV_CNT];
	GtkWidget		*task_banner;
	GtkWidget		*task_title;
	GtkWidget		*task_log;
	struct ms_wavy_spinner	*task_spin;
	struct ms_wavy_bar	*task_bar;

	/* 更新页 */
	GtkWidget		*upd_summary;
	GtkWidget		*upd_btn_all;
	GtkWidget		*upd_list;

	/* 搜索安装页 */
	GtkWidget		*search_entry;
	GtkWidget		*search_summary;
	GtkWidget		*search_list;

	/* 已装卸载页 */
	GtkWidget		*rm_entry;
	GtkWidget		*rm_summary;
	GtkWidget		*rm_list;
	struct ms_pkg_list	installed_cache;
	bool			installed_loaded;

	/* 网络 / 蓝牙复用视图 */
	GtkWidget		*net_view;
	GtkWidget		*bt_view;

	struct hub_guard	*guard;
	enum ms_pkg_backend	backend;
	struct ms_config	cfg;
	struct ms_palette	pal;
	const char		*init_tab;
	char			active_title[192];
	bool			busy;
	bool			destroyed;
};

static const char *const hub_tab_ids[HUB_NAV_CNT] = {
	"updates", "search", "remove", "network", "bluetooth"
};

static void guard_unref(struct hub_guard *g)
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

static void hub_set_busy(struct hub_st *st, bool busy,
			 const char *title, double progress)
{
	st->busy = busy;
	gtk_widget_set_visible(st->task_banner, busy);
	ms_wavy_spinner_set_active(st->task_spin, busy);
	ms_wavy_bar_set_active(st->task_bar, busy);
	if (busy) {
		snprintf(st->active_title, sizeof(st->active_title), "%s",
			 title ? title : "");
		ms_wavy_spinner_set_progress(st->task_spin, progress);
		ms_wavy_bar_set_progress(st->task_bar, progress);
		if (title)
			gtk_label_set_text(GTK_LABEL(st->task_title), title);
		gtk_label_set_text(GTK_LABEL(st->task_log), "");
	} else {
		st->active_title[0] = '\0';
	}
	if (st->upd_btn_all)
		gtk_widget_set_sensitive(st->upd_btn_all, !busy);
}

/* ---------- 异步包管理事务（安装 / 更新 / 卸载） ---------- */

struct pkg_act_job {
	struct hub_guard	*guard;
	enum ms_pkg_backend	backend;
	enum ms_pkg_action	act;
	char			pkg[128];
	char			last_line[256];
	int			ret;
};

struct pkg_prog_msg {
	struct hub_guard	*guard;
	double			progress;
	char			line[256];
};

static gboolean on_prog_idle(gpointer data)
{
	struct pkg_prog_msg *m = data;

	if (g_atomic_int_get(&m->guard->alive)) {
		struct hub_st *st = m->guard->st;

		if (m->progress >= 0.0) {
			int pct = (int)(m->progress * 100.0 + 0.5);
			char tbuf[224];

			if (pct > 100)
				pct = 100;
			ms_wavy_spinner_set_progress(st->task_spin,
						     m->progress);
			ms_wavy_bar_set_progress(st->task_bar, m->progress);
			if (st->active_title[0] != '\0') {
				snprintf(tbuf, sizeof(tbuf), "%s (%d%%)",
					 st->active_title, pct);
				gtk_label_set_text(GTK_LABEL(st->task_title),
						   tbuf);
			}
		}
		gtk_label_set_text(GTK_LABEL(st->task_log), m->line);
	}
	guard_unref(m->guard);
	g_free(m);
	return G_SOURCE_REMOVE;
}

static void on_pkg_progress_cb(double progress, const char *line, void *ud)
{
	struct pkg_act_job *job = ud;
	struct pkg_prog_msg *m = g_new0(struct pkg_prog_msg, 1);

	g_atomic_int_inc(&job->guard->refcnt);
	m->guard = job->guard;
	m->progress = progress;
	snprintf(m->line, sizeof(m->line), "%s", line ? line : "");
	if (line && line[0] != '\0')
		snprintf(job->last_line, sizeof(job->last_line), "%s", line);
	g_idle_add(on_prog_idle, m);
}

static void trigger_check_updates(struct hub_st *st);
static void trigger_load_installed(struct hub_st *st);
static void on_install_clicked(GtkButton *btn, gpointer data);

/*
 * update_search_pkg_btn - 同步搜索结果列表中指定包的按钮状态
 * @state: 0=可安装("安装"), 1=安装中("安装中..."), 2=已安装("已安装")
 */
static void update_search_pkg_btn(struct hub_st *st, const char *pkg,
				  int state)
{
	GtkWidget *row;

	if (!st || !st->search_list || !pkg || pkg[0] == '\0')
		return;
	for (row = gtk_widget_get_first_child(st->search_list); row;
	     row = gtk_widget_get_next_sibling(row)) {
		GtkWidget *btn = gtk_widget_get_last_child(row);
		const char *bpkg;

		if (!btn || !GTK_IS_BUTTON(btn))
			continue;
		bpkg = g_object_get_data(G_OBJECT(btn), "ms-pkg");
		if (!bpkg || strcmp(bpkg, pkg) != 0)
			continue;
		if (state == 2) {
			gtk_button_set_label(GTK_BUTTON(btn),
					     ms_tr("已安装", "Installed"));
			gtk_widget_remove_css_class(btn, "ms-tonal");
			gtk_widget_add_css_class(btn, "ms-outlined");
			gtk_widget_set_sensitive(btn, FALSE);
		} else if (state == 1) {
			gtk_button_set_label(GTK_BUTTON(btn),
					     ms_tr("安装中...",
						   "Installing..."));
			gtk_widget_set_sensitive(btn, FALSE);
		} else {
			gtk_button_set_label(GTK_BUTTON(btn),
					     ms_tr("安装", "Install"));
			gtk_widget_remove_css_class(btn, "ms-outlined");
			gtk_widget_add_css_class(btn, "ms-tonal");
			gtk_widget_set_sensitive(btn, TRUE);
		}
		break;
	}
}

static gboolean on_pkg_act_done(gpointer data)
{
	struct pkg_act_job *job = data;

	if (g_atomic_int_get(&job->guard->alive)) {
		struct hub_st *st = job->guard->st;
		char msg[320];

		hub_set_busy(st, false, NULL, 0.0);
		if (job->ret == 0) {
			if (job->act == MS_PKG_ACT_UPGRADE_ALL) {
				gtk_label_set_text(
					GTK_LABEL(st->upd_summary),
					ms_tr("系统更新已完成",
					      "System upgrade completed"));
				trigger_check_updates(st);
			} else if (job->act == MS_PKG_ACT_INSTALL) {
				snprintf(msg, sizeof(msg),
					 ms_tr("已成功安装 %s",
					       "Installed %s"),
					 job->pkg);
				gtk_label_set_text(
					GTK_LABEL(st->search_summary), msg);
				update_search_pkg_btn(st, job->pkg, 2);
				st->installed_loaded = false;
			} else {
				snprintf(msg, sizeof(msg),
					 ms_tr("已成功卸载 %s",
					       "Removed %s"),
					 job->pkg);
				gtk_label_set_text(
					GTK_LABEL(st->rm_summary), msg);
				update_search_pkg_btn(st, job->pkg, 0);
				st->installed_loaded = false;
				trigger_load_installed(st);
			}
		} else {
			if (job->last_line[0] != '\0')
				snprintf(msg, sizeof(msg),
					 ms_tr("操作失败：%s", "Failed: %s"),
					 job->last_line);
			else
				snprintf(msg, sizeof(msg), "%s",
					 ms_tr("操作未完成或已取消授权",
					       "Action failed or cancelled"));

			if (job->act == MS_PKG_ACT_UPGRADE_ALL) {
				gtk_label_set_text(
					GTK_LABEL(st->upd_summary), msg);
			} else if (job->act == MS_PKG_ACT_INSTALL) {
				update_search_pkg_btn(st, job->pkg, 0);
				gtk_label_set_text(
					GTK_LABEL(st->search_summary), msg);
			} else {
				gtk_label_set_text(
					GTK_LABEL(st->rm_summary), msg);
			}
		}
	}
	guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer pkg_act_worker(gpointer data)
{
	struct pkg_act_job *job = data;

	job->ret = ms_pkg_run_action(job->backend, job->act, job->pkg,
				     on_pkg_progress_cb, job);
	g_idle_add(on_pkg_act_done, job);
	return NULL;
}

static void start_pkg_action(struct hub_st *st, enum ms_pkg_action act,
			     const char *pkg, const char *title)
{
	struct pkg_act_job *job;
	GThread *th;

	if (st->busy)
		return;
	hub_set_busy(st, true, title, -1.0);
	job = g_new0(struct pkg_act_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	job->backend = st->backend;
	job->act = act;
	if (pkg)
		snprintf(job->pkg, sizeof(job->pkg), "%s", pkg);
	th = g_thread_new("ms-pkg-act", pkg_act_worker, job);
	g_thread_unref(th);
}

/* ---------- 通用包卡片构建 ---------- */

static GtkWidget *build_pkg_row(const struct ms_pkg_item *it,
				const char *pos_cls,
				const char *btn_lbl, const char *btn_cls,
				GCallback cb, struct hub_st *st)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(it->name);
	char sub_buf[340];
	GtkWidget *sl;

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos_cls);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	if (it->version[0] != '\0' && it->summary[0] != '\0')
		snprintf(sub_buf, sizeof(sub_buf), "%s · %s",
			 it->version, it->summary);
	else if (it->version[0] != '\0')
		snprintf(sub_buf, sizeof(sub_buf), "%s", it->version);
	else
		snprintf(sub_buf, sizeof(sub_buf), "%s", it->summary);
	sl = gtk_label_new(sub_buf);
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(sl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_box_append(GTK_BOX(txt), tl);
	gtk_box_append(GTK_BOX(txt), sl);

	gtk_box_append(GTK_BOX(row), txt);

	if (btn_lbl) {
		GtkWidget *btn = gtk_button_new_with_label(btn_lbl);

		gtk_widget_add_css_class(btn, btn_cls ? btn_cls : "ms-tonal");
		gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
		set_ptr(btn);
		g_object_set_data_full(G_OBJECT(btn), "ms-pkg",
				       g_strdup(it->name), g_free);
		if (cb)
			g_signal_connect(btn, "clicked", cb, st);
		if (it->installed && cb == G_CALLBACK(on_install_clicked))
			gtk_widget_set_sensitive(btn, FALSE);
		gtk_box_append(GTK_BOX(row), btn);
	}
	return row;
}

static const char *tile_pos_cls(size_t i, size_t total)
{
	if (total <= 1)
		return "ms-tile-single";
	if (i == 0)
		return "ms-tile-top";
	if (i + 1 == total)
		return "ms-tile-bot";
	return "ms-tile-mid";
}

/* ---------- 1. 系统更新页 ---------- */

struct pkg_query_job {
	struct hub_guard	*guard;
	enum ms_pkg_backend	backend;
	int			kind;	/* 0=updates 1=search 2=installed */
	bool			silent;
	char			query[128];
	struct ms_pkg_list	list;
};

static void on_install_clicked(GtkButton *btn, gpointer data)
{
	struct hub_st *st = data;
	const char *pkg = g_object_get_data(G_OBJECT(btn), "ms-pkg");
	char title[192];

	if (!pkg || st->busy)
		return;
	update_search_pkg_btn(st, pkg, 1);
	snprintf(title, sizeof(title),
		 ms_tr("正在安装 %s ...", "Installing %s ..."), pkg);
	start_pkg_action(st, MS_PKG_ACT_INSTALL, pkg, title);
}

static void on_remove_confirm_cb(GObject *src, GAsyncResult *res,
				 gpointer data)
{
	GtkAlertDialog *dlg = GTK_ALERT_DIALOG(src);
	int idx = gtk_alert_dialog_choose_finish(dlg, res, NULL);
	struct hub_st *st = data;
	const char *pkg = g_object_get_data(G_OBJECT(dlg), "ms-rm-pkg");

	if (idx == 1 && pkg) {
		char title[192];

		snprintf(title, sizeof(title),
			 ms_tr("正在卸载 %s ...", "Removing %s ..."), pkg);
		start_pkg_action(st, MS_PKG_ACT_REMOVE, pkg, title);
	}
}

static void on_remove_clicked(GtkButton *btn, gpointer data)
{
	struct hub_st *st = data;
	const char *pkg = g_object_get_data(G_OBJECT(btn), "ms-pkg");
	GtkAlertDialog *dlg;
	const char *btns[3];
	char msg[256];

	if (!pkg || st->busy)
		return;
	dlg = gtk_alert_dialog_new(ms_tr("确认卸载软件包？",
					 "Uninstall package?"));
	snprintf(msg, sizeof(msg),
		 ms_tr("即将通过 %s 卸载「%s」，确定继续吗？",
		       "Remove \"%s\" via %s?"),
		 ms_pkg_backend_name(st->backend), pkg);
	gtk_alert_dialog_set_detail(dlg, msg);
	btns[0] = ms_tr("取消", "Cancel");
	btns[1] = ms_tr("卸载", "Uninstall");
	btns[2] = NULL;
	gtk_alert_dialog_set_buttons(dlg, btns);
	gtk_alert_dialog_set_cancel_button(dlg, 0);
	gtk_alert_dialog_set_default_button(dlg, 0);
	g_object_set_data_full(G_OBJECT(dlg), "ms-rm-pkg",
			       g_strdup(pkg), g_free);
	gtk_alert_dialog_choose(dlg, GTK_WINDOW(st->win), NULL,
				on_remove_confirm_cb, st);
	g_object_unref(dlg);
}

static void render_installed_filtered(struct hub_st *st)
{
	const char *q = gtk_editable_get_text(GTK_EDITABLE(st->rm_entry));
	char *ql = q ? g_utf8_strdown(q, -1) : g_strdup("");
	size_t match_idx[HUB_MAX_SHOW];
	size_t i;
	size_t shown = 0;
	size_t matches = 0;
	char sbuf[128];

	clear_box(st->rm_list);
	for (i = 0; i < st->installed_cache.count; ++i) {
		const struct ms_pkg_item *it = &st->installed_cache.items[i];
		bool hit = (ql[0] == '\0');

		if (!hit) {
			char *nl = g_utf8_strdown(it->name, -1);
			char *sl = g_utf8_strdown(it->summary, -1);

			hit = (strstr(nl, ql) != NULL ||
			       strstr(sl, ql) != NULL);
			g_free(nl);
			g_free(sl);
		}
		if (!hit)
			continue;
		++matches;
		if (shown < HUB_MAX_SHOW)
			match_idx[shown++] = i;
	}
	for (i = 0; i < shown; ++i) {
		const struct ms_pkg_item *it =
			&st->installed_cache.items[match_idx[i]];

		gtk_box_append(GTK_BOX(st->rm_list),
			       build_pkg_row(it, tile_pos_cls(i, shown),
					     ms_tr("卸载", "Remove"),
					     "ms-outlined",
					     G_CALLBACK(on_remove_clicked),
					     st));
	}
	snprintf(sbuf, sizeof(sbuf),
		 ms_tr("共 %zu 个已安装软件包（匹配 %zu 个，展示前 %zu 个）",
		       "%zu installed (%zu matched, showing %zu)"),
		 st->installed_cache.count, matches, shown);
	gtk_label_set_text(GTK_LABEL(st->rm_summary), sbuf);
	g_free(ql);
}

static gboolean on_query_done(gpointer data)
{
	struct pkg_query_job *job = data;

	if (g_atomic_int_get(&job->guard->alive)) {
		struct hub_st *st = job->guard->st;
		size_t i;
		size_t lim;
		char buf[160];

		if (!job->silent)
			hub_set_busy(st, false, NULL, 0.0);
		if (job->kind == 0) {
			clear_box(st->upd_list);
			lim = job->list.count < HUB_MAX_SHOW ?
			      job->list.count : HUB_MAX_SHOW;
			if (lim == 0) {
				gtk_label_set_text(
					GTK_LABEL(st->upd_summary),
					ms_tr("当前系统已是最新状态",
					      "Your system is up to date"));
			} else {
				snprintf(buf, sizeof(buf),
					 ms_tr("发现 %zu 个可更新软件包",
					       "%zu updates available"),
					 job->list.count);
				gtk_label_set_text(
					GTK_LABEL(st->upd_summary), buf);
				for (i = 0; i < lim; ++i) {
					gtk_box_append(
						GTK_BOX(st->upd_list),
						build_pkg_row(
							&job->list.items[i],
							tile_pos_cls(i, lim),
							NULL, NULL, NULL, st));
				}
			}
		} else if (job->kind == 1) {
			clear_box(st->search_list);
			lim = job->list.count < HUB_MAX_SHOW ?
			      job->list.count : HUB_MAX_SHOW;
			snprintf(buf, sizeof(buf),
				 ms_tr("找到 %zu 个匹配软件包",
				       "Found %zu matching packages"),
				 job->list.count);
			gtk_label_set_text(GTK_LABEL(st->search_summary), buf);
			for (i = 0; i < lim; ++i) {
				const struct ms_pkg_item *it =
					&job->list.items[i];

				gtk_box_append(
					GTK_BOX(st->search_list),
					build_pkg_row(
						it, tile_pos_cls(i, lim),
						it->installed ?
						ms_tr("已安装", "Installed") :
						ms_tr("安装", "Install"),
						it->installed ?
						"ms-outlined" : "ms-tonal",
						G_CALLBACK(on_install_clicked),
						st));
			}
		} else if (job->kind == 2) {
			ms_pkg_list_destroy(&st->installed_cache);
			st->installed_cache = job->list;
			memset(&job->list, 0, sizeof(job->list));
			st->installed_loaded = true;
			render_installed_filtered(st);
		}
	}
	ms_pkg_list_destroy(&job->list);
	guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer query_worker(gpointer data)
{
	struct pkg_query_job *job = data;

	if (job->kind == 0)
		ms_pkg_check_updates(job->backend, &job->list);
	else if (job->kind == 1)
		ms_pkg_search(job->backend, job->query, &job->list);
	else
		ms_pkg_list_installed(job->backend, &job->list);
	g_idle_add(on_query_done, job);
	return NULL;
}

static void launch_query(struct hub_st *st, int kind, const char *q,
			 const char *banner_msg, bool silent)
{
	struct pkg_query_job *job;
	GThread *th;

	if (!silent && st->busy)
		return;
	if (!silent)
		hub_set_busy(st, true, banner_msg, -1.0);
	job = g_new0(struct pkg_query_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	job->backend = st->backend;
	job->kind = kind;
	job->silent = silent;
	if (q)
		snprintf(job->query, sizeof(job->query), "%s", q);
	ms_pkg_list_init(&job->list);
	th = g_thread_new("ms-pkg-query", query_worker, job);
	g_thread_unref(th);
}

static void trigger_check_updates(struct hub_st *st)
{
	launch_query(st, 0, NULL,
		     ms_tr("正在检查系统可用更新...",
			   "Checking for system updates..."), false);
}

static void trigger_load_installed(struct hub_st *st)
{
	launch_query(st, 2, NULL, NULL, true);
}

static void on_check_upd_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	trigger_check_updates(data);
}

static void on_upgrade_all_clicked(GtkButton *btn, gpointer data)
{
	struct hub_st *st = data;

	(void)btn;
	start_pkg_action(st, MS_PKG_ACT_UPGRADE_ALL, NULL,
			 ms_tr("正在更新全部系统软件包...",
			       "Upgrading system packages..."));
}

static void on_search_submit(GtkWidget *w, gpointer data)
{
	struct hub_st *st = data;
	const char *raw = gtk_editable_get_text(GTK_EDITABLE(st->search_entry));
	char *q;

	(void)w;
	if (!raw)
		return;
	q = g_strstrip(g_strdup(raw));
	if (q[0] != '\0')
		launch_query(st, 1, q,
			     ms_tr("正在搜索软件仓库...",
				   "Searching repositories..."), false);
	g_free(q);
}

static void on_rm_filter_changed(GtkEditable *ed, gpointer data)
{
	struct hub_st *st = data;

	(void)ed;
	if (st->installed_loaded)
		render_installed_filtered(st);
}

static void on_rm_refresh_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	trigger_load_installed(data);
}

/* ---------- 页面构造 ---------- */

static GtkWidget *make_scroll_list(GtkWidget **list_out)
{
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), box);
	*list_out = box;
	return scr;
}

static GtkWidget *build_updates_page(struct hub_st *st)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *chk = gtk_button_new_with_label(
		ms_tr("检查更新", "Check"));

	gtk_widget_add_css_class(bar, "ms-tile");
	gtk_widget_add_css_class(bar, "ms-tile-single");
	st->upd_summary = gtk_label_new(ms_tr("点击「检查更新」扫描可更新包",
					      "Click Check to scan updates"));
	gtk_label_set_xalign(GTK_LABEL(st->upd_summary), 0.0);
	gtk_widget_set_hexpand(st->upd_summary, TRUE);
	gtk_widget_add_css_class(st->upd_summary, "ms-tile-title");

	gtk_widget_add_css_class(chk, "ms-outlined");
	set_ptr(chk);
	g_signal_connect(chk, "clicked",
			 G_CALLBACK(on_check_upd_clicked), st);

	st->upd_btn_all = gtk_button_new_with_label(
		ms_tr("全部更新", "Upgrade All"));
	gtk_widget_add_css_class(st->upd_btn_all, "ms-primary");
	set_ptr(st->upd_btn_all);
	g_signal_connect(st->upd_btn_all, "clicked",
			 G_CALLBACK(on_upgrade_all_clicked), st);

	gtk_box_append(GTK_BOX(bar), st->upd_summary);
	gtk_box_append(GTK_BOX(bar), chk);
	gtk_box_append(GTK_BOX(bar), st->upd_btn_all);
	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), make_scroll_list(&st->upd_list));
	return page;
}

static GtkWidget *build_search_page(struct hub_st *st)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *go = gtk_button_new_with_label(ms_tr("搜索", "Search"));

	gtk_widget_add_css_class(bar, "ms-tile");
	gtk_widget_add_css_class(bar, "ms-tile-single");
	st->search_entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->search_entry),
		ms_tr("输入软件包名称或关键字并按回车...",
		      "Search package name or keyword..."));
	gtk_widget_set_hexpand(st->search_entry, TRUE);
	g_signal_connect(st->search_entry, "activate",
			 G_CALLBACK(on_search_submit), st);

	gtk_widget_add_css_class(go, "ms-primary");
	set_ptr(go);
	g_signal_connect(go, "clicked", G_CALLBACK(on_search_submit), st);

	gtk_box_append(GTK_BOX(bar), st->search_entry);
	gtk_box_append(GTK_BOX(bar), go);

	st->search_summary = gtk_label_new(ms_tr(
		"支持自动适配当前发行版官方仓库搜索与安装",
		"Search and install from your distro repositories"));
	gtk_label_set_xalign(GTK_LABEL(st->search_summary), 0.0);
	gtk_widget_add_css_class(st->search_summary, "ms-muted");

	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), st->search_summary);
	gtk_box_append(GTK_BOX(page), make_scroll_list(&st->search_list));
	return page;
}

static GtkWidget *build_remove_page(struct hub_st *st)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *ref = gtk_button_new_with_label(ms_tr("刷新", "Refresh"));

	gtk_widget_add_css_class(bar, "ms-tile");
	gtk_widget_add_css_class(bar, "ms-tile-single");
	st->rm_entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->rm_entry),
		ms_tr("过滤已安装的软件包...", "Filter installed packages..."));
	gtk_widget_set_hexpand(st->rm_entry, TRUE);
	g_signal_connect(st->rm_entry, "changed",
			 G_CALLBACK(on_rm_filter_changed), st);

	gtk_widget_add_css_class(ref, "ms-outlined");
	set_ptr(ref);
	g_signal_connect(ref, "clicked",
			 G_CALLBACK(on_rm_refresh_clicked), st);

	gtk_box_append(GTK_BOX(bar), st->rm_entry);
	gtk_box_append(GTK_BOX(bar), ref);

	st->rm_summary = gtk_label_new(ms_tr(
		"点击「刷新」加载本机已安装软件包列表",
		"Click Refresh to load installed packages"));
	gtk_label_set_xalign(GTK_LABEL(st->rm_summary), 0.0);
	gtk_widget_add_css_class(st->rm_summary, "ms-muted");

	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), st->rm_summary);
	gtk_box_append(GTK_BOX(page), make_scroll_list(&st->rm_list));
	return page;
}

static void switch_hub_tab(struct hub_st *st, int idx)
{
	int i;

	if (idx < 0 || idx >= HUB_NAV_CNT)
		idx = 0;
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack),
					 hub_tab_ids[idx]);
	for (i = 0; i < HUB_NAV_CNT; ++i) {
		if (i == idx)
			gtk_widget_add_css_class(st->nav_btns[i], "active");
		else
			gtk_widget_remove_css_class(st->nav_btns[i], "active");
	}
	/* 切换软件页默认不自动弹出波浪检查动画；仅网络/蓝牙页静默刷新 */
	if (idx == 2 && !st->installed_loaded)
		trigger_load_installed(st);
	else if (idx == 3)
		ms_net_view_refresh(st->net_view, false);
	else if (idx == 4)
		ms_bt_view_refresh(st->bt_view, false);
}

static void on_nav_clicked(GtkButton *btn, gpointer data)
{
	struct hub_st *st = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "ms-hnav"));

	switch_hub_tab(st, idx);
}

static void on_cfg_changed(void *data)
{
	struct hub_st *st = data;

	if (st->destroyed)
		return;
	ms_config_load(&st->cfg);
	ms_palette_generate(&st->cfg, &st->pal);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	ms_wavy_spinner_set_palette(st->task_spin, &st->pal);
	ms_wavy_bar_set_palette(st->task_bar, &st->pal);
	ms_net_view_set_palette(st->net_view, &st->pal);
	ms_bt_view_set_palette(st->bt_view, &st->pal);
}

static gboolean on_hub_key(GtkEventControllerKey *ctrl, guint keyval,
			   guint keycode, GdkModifierType mods, gpointer data)
{
	struct hub_st *st = data;

	(void)ctrl;
	(void)keycode;
	(void)mods;
	if (keyval == GDK_KEY_Escape) {
		gtk_window_close(GTK_WINDOW(st->win));
		return TRUE;
	}
	return FALSE;
}

static GtkWidget *make_nav_btn(struct hub_st *st, const char *icon,
			       const char *label, int idx)
{
	GtkWidget *btn = gtk_button_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);

	gtk_box_append(GTK_BOX(row), make_micon(icon, 13));
	gtk_box_append(GTK_BOX(row), gtk_label_new(label));
	gtk_button_set_child(GTK_BUTTON(btn), row);
	gtk_widget_add_css_class(btn, "ms-nav-btn");
	set_ptr(btn);
	g_object_set_data(G_OBJECT(btn), "ms-hnav", GINT_TO_POINTER(idx));
	g_signal_connect(btn, "clicked", G_CALLBACK(on_nav_clicked), st);
	return btn;
}

static void on_hub_activate(GtkApplication *app, gpointer data)
{
	struct hub_st *st = data;
	GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *rail = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *brand = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *btitle = gtk_label_new(ms_tr("软件与控制中心",
						"Software & Hub"));
	GtkWidget *bbadge = gtk_label_new(ms_pkg_backend_name(st->backend));
	GtkWidget *sbadge = gtk_label_new(
		ms_pkg_has_nopasswd_sudo(st->backend) ?
		ms_tr("免密已就绪", "No-Pass Sudo") :
		ms_tr("需密码授权", "Password Auth"));
	GtkWidget *b_pills = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *b_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *b_txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkEventController *kctrl = gtk_event_controller_key_new();
	int start_idx = 0;
	int i;

	st->css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);

	st->win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(st->win),
			     ms_tr("Material Shell · 软件与控制中心",
				   "Material Shell · Software & Hub"));
	gtk_window_set_default_size(GTK_WINDOW(st->win), 960, 660);
	gtk_widget_add_css_class(st->win, "ms-window");

	g_signal_connect(kctrl, "key-pressed", G_CALLBACK(on_hub_key), st);
	gtk_widget_add_controller(st->win, kctrl);

	/* 左侧 M3 Navigation Rail */
	gtk_widget_add_css_class(rail, "ms-rail");
	gtk_widget_set_size_request(rail, 210, -1);
	gtk_label_set_xalign(GTK_LABEL(btitle), 0.0);
	gtk_widget_add_css_class(btitle, "ms-brand-title");
	gtk_widget_add_css_class(bbadge, "ms-badge");
	gtk_widget_add_css_class(bbadge, "ms-badge-pri");
	gtk_widget_add_css_class(sbadge, "ms-badge");
	gtk_widget_add_css_class(sbadge,
				 ms_pkg_has_nopasswd_sudo(st->backend) ?
				 "ms-badge-ter" : "ms-badge-sec");
	gtk_widget_set_tooltip_text(
		sbadge,
		ms_tr("运行项目内 scripts/setup-pkg-sudo.sh 可配置免密管理",
		      "Run scripts/setup-pkg-sudo.sh for passwordless sudo"));
	gtk_box_append(GTK_BOX(b_pills), bbadge);
	gtk_box_append(GTK_BOX(b_pills), sbadge);
	gtk_widget_set_margin_bottom(brand, 12);
	gtk_box_append(GTK_BOX(brand), btitle);
	gtk_box_append(GTK_BOX(brand), b_pills);
	gtk_box_append(GTK_BOX(rail), brand);

	st->nav_btns[0] = make_nav_btn(st, "system_update_alt",
				       ms_tr("应用更新", "Updates"), 0);
	st->nav_btns[1] = make_nav_btn(st, "search",
				       ms_tr("搜索安装", "Install"), 1);
	st->nav_btns[2] = make_nav_btn(st, "delete_sweep",
				       ms_tr("应用卸载", "Uninstall"), 2);
	st->nav_btns[3] = make_nav_btn(st, "wifi",
				       ms_tr("网络管理", "Network"), 3);
	st->nav_btns[4] = make_nav_btn(st, "bluetooth",
				       ms_tr("蓝牙管理", "Bluetooth"), 4);
	for (i = 0; i < HUB_NAV_CNT; ++i)
		gtk_box_append(GTK_BOX(rail), st->nav_btns[i]);

	/* 右侧主区 + M3 Expressive 动态波浪进度横幅 */
	gtk_widget_set_hexpand(content, TRUE);
	gtk_widget_set_margin_top(content, 16);
	gtk_widget_set_margin_bottom(content, 16);
	gtk_widget_set_margin_start(content, 18);
	gtk_widget_set_margin_end(content, 18);

	st->task_banner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_add_css_class(st->task_banner, "ms-hero-card");
	gtk_widget_set_visible(st->task_banner, FALSE);
	st->task_spin = ms_wavy_spinner_new(46, &st->pal);
	st->task_bar = ms_wavy_bar_new(14, &st->pal);
	st->task_title = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->task_title), 0.0);
	gtk_widget_add_css_class(st->task_title, "ms-tile-title");
	st->task_log = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->task_log), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(st->task_log), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(st->task_log, "ms-tile-sub");
	gtk_widget_set_hexpand(b_txt, TRUE);
	gtk_box_append(GTK_BOX(b_txt), st->task_title);
	gtk_box_append(GTK_BOX(b_txt), st->task_log);
	gtk_box_append(GTK_BOX(b_row), ms_wavy_spinner_widget(st->task_spin));
	gtk_box_append(GTK_BOX(b_row), b_txt);
	gtk_box_append(GTK_BOX(st->task_banner), b_row);
	gtk_box_append(GTK_BOX(st->task_banner),
		       ms_wavy_bar_widget(st->task_bar));

	st->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(st->stack),
				      GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_widget_set_vexpand(st->stack, TRUE);
	st->net_view = ms_net_view_new(&st->pal);
	st->bt_view = ms_bt_view_new(&st->pal);
	gtk_stack_add_named(GTK_STACK(st->stack), build_updates_page(st),
			    "updates");
	gtk_stack_add_named(GTK_STACK(st->stack), build_search_page(st),
			    "search");
	gtk_stack_add_named(GTK_STACK(st->stack), build_remove_page(st),
			    "remove");
	gtk_stack_add_named(GTK_STACK(st->stack), st->net_view, "network");
	gtk_stack_add_named(GTK_STACK(st->stack), st->bt_view, "bluetooth");

	gtk_box_append(GTK_BOX(content), st->task_banner);
	gtk_box_append(GTK_BOX(content), st->stack);
	gtk_box_append(GTK_BOX(outer), rail);
	gtk_box_append(GTK_BOX(outer), content);
	gtk_window_set_child(GTK_WINDOW(st->win), outer);

	st->cfg_mon = ms_theme_watch_settings(on_cfg_changed, st);
	if (st->init_tab) {
		if (g_str_has_prefix(st->init_tab, "search:")) {
			start_idx = 1;
		} else {
			for (i = 0; i < HUB_NAV_CNT; ++i) {
				if (strcmp(st->init_tab, hub_tab_ids[i]) == 0) {
					start_idx = i;
					break;
				}
			}
		}
	}
	switch_hub_tab(st, start_idx);
	if (st->init_tab && g_str_has_prefix(st->init_tab, "search:") &&
	    st->init_tab[7] != '\0') {
		gtk_editable_set_text(GTK_EDITABLE(st->search_entry),
				      st->init_tab + 7);
		on_search_submit(st->search_entry, st);
	}
	gtk_window_present(GTK_WINDOW(st->win));
}

int ms_hub_run(const struct ms_config *cfg, const struct ms_palette *pal,
	       const char *init_tab)
{
	struct hub_st *st;
	GtkApplication *app;
	int status;

	if (!cfg || !pal)
		return 1;
	st = g_new0(struct hub_st, 1);
	st->cfg = *cfg;
	st->pal = *pal;
	st->init_tab = init_tab;
	st->backend = ms_pkg_detect_backend();
	ms_pkg_list_init(&st->installed_cache);
	st->guard = g_new0(struct hub_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	st->guard->st = st;

	app = gtk_application_new(HUB_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_hub_activate), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);

	st->destroyed = true;
	g_atomic_int_set(&st->guard->alive, 0);
	st->guard->st = NULL;
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css));
		g_clear_object(&st->css);
	}
	ms_pkg_list_destroy(&st->installed_cache);
	guard_unref(st->guard);
	g_object_unref(app);
	g_free(st);
	return status;
}
