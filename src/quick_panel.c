/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * quick_panel.c - 左上角三合一快捷中心浮层（通知 / 剪贴板 / 设备与分区）
 *
 * 核心实现要点：
 *   - 通知标签页：经 D-Bus 监听 org.freedesktop.Notifications 截获桌面通知，
 *     同时联动 makoctl 勿扰模式开关与延迟 450ms 批量落盘。
 *   - 剪贴板标签页：常驻托管 wl-paste --watch 子进程实时捕获文本与图片剪贴板，
 *     以 self_copy_hash 防自身回写循环；关闭大图预览即释放原图位图缓存。
 *   - 设备标签页：仅在面板展开且切入设备页时按 3s 间隔后台异步探测块设备/USB，
 *     收起后立即停表以保持空闲零唤醒。
 */
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "i18n.h"
#include "quick_panel.h"
#include "shell_ipc.h"
#include "theme_css.h"
#include "thumbs.h"

#define PANEL_APP_ID		MS_APP_ID ".panel"
#define PANEL_WIDTH		440		/* 快捷抽屉固定逻辑宽度（px） */
#define PANEL_HEIGHT		548		/* 快捷抽屉固定逻辑高度（px） */
#define PANEL_CLIP_IMG_MAX_W	272		/* 卡片图片缩略最大宽(px) */
#define PANEL_CLIP_IMG_MAX_H	168		/* 卡片图片缩略最大高(px) */
#define PANEL_CLIP_DEC_MAX_W	544		/* 2x HiDPI 预缩放解码宽上限 */
#define PANEL_CLIP_DEC_MAX_H	336		/* 2x HiDPI 预缩放解码高上限 */
#define PANEL_VIEW_IMG_MAX_W	1200		/* 原图灯箱弹窗最大宽（px） */
#define PANEL_VIEW_IMG_MAX_H	740		/* 原图灯箱弹窗最大高（px） */
#define PANEL_DEV_POLL_SEC	3		/* 设备页可见时轮询周期(s) */
#define PANEL_DEV_MIN_GAP_US	1500000		/* 切入设备页防抖间隔(us) */
#define PANEL_CLIP_DEBOUNCE_MS	65		/* 合并 wl-paste 变更(ms) */
#define PANEL_SAVE_DELAY_MS	450		/* 历史记录防抖落盘延迟(ms) */

struct panel_state;

/*
 * struct panel_guard - 主线程状态与后台异步线程间的原子存活守卫
 * @refcnt: 原子引用计数，创建为 1，每个未完成任务/过滤器 +1，归零自释
 * @alive:  1 表示面板仍存活；on_panel_destroy 置 0 后回投回调须丢弃结果
 * @st:     仅在主线程且 alive == 1 时可解引用，销毁时置 NULL 防 UAF
 */
struct panel_guard {
	gint			refcnt;
	gint			alive;
	struct panel_state	*st;
};

/*
 * struct panel_state - 三合一快捷中心面板主状态机（仅主线程读写）
 * @clip_tex_cache:   原图全分辨率缓存（仅大图灯箱使用，关闭即全清防爆内存）
 * @clip_thumb_cache: 卡片 2x 预缩放缩略图缓存（低内存常驻，删除/清空时刷新）
 * @self_copy_hash:   面板主动触发 wl-copy 时的内容哈希，用于屏蔽回环捕获
 * @self_copy_until_us: 自写回环屏蔽窗口截止单调时钟（us，默认 1.2s）
 * @dev_sig:          最近一次设备快照 FNV-1a 签名，内容不变时跳过 UI 重建
 * @notif_dirty / @clip_dirty / @dev_dirty:
 *   面板隐藏或不在该页时延后重建列表，切回可见时按需一次性刷新。
 * @dev_inflight / @clip_inflight:
 *   防重入飞行标志，确保同一时刻最多仅有一个同类后台采集线程在跑。
 */
struct panel_state {
	GtkWidget		*win;
	GtkWidget		*root;
	GtkWidget		*img_win;
	GtkWidget		*img_pic;
	GtkWidget		*img_meta;
	GHashTable		*clip_tex_cache;
	GHashTable		*clip_thumb_cache;
	GtkCssProvider		*css;
	GtkWidget		*stack;
	GtkWidget		*tab_btns[3];
	GtkWidget		*notif_list;
	GtkWidget		*notif_summary;
	GtkWidget		*dnd_btn;
	GtkWidget		*clip_list;
	GtkWidget		*clip_search;
	GtkWidget		*clip_summary;
	GtkWidget		*dev_list;
	GtkWidget		*dev_summary;
	struct panel_guard	*guard;
	struct ms_notif_store	notif;
	struct ms_clip_store	clip;
	struct ms_dev_snapshot	dev;
	enum ms_panel_tab	active_tab;
	GDBusConnection		*dbus_mon;
	guint			dbus_filter_id;
	gulong			dbus_closed_id;
	guint			dbus_retry_id;
	GPid			clip_watch_pid;
	int			clip_watch_fd;
	guint			clip_watch_src;
	guint			clip_debounce_id;
	guint			notif_save_id;
	guint			clip_save_id;
	guint			dev_poll_id;
	guint			dev_boot_id;
	guint			sig_usr2;
	GFileMonitor		*cfg_mon;
	uint64_t		self_copy_hash;
	int64_t			self_copy_until_us;
	uint64_t		dev_sig;
	int64_t			dev_last_probe_us;
	bool			dnd_active;
	bool			mako_seeded;
	bool			mako_seed_inflight;
	bool			notif_dirty;
	bool			clip_dirty;
	bool			dev_dirty;
	bool			dev_inflight;
	bool			clip_inflight;
	bool			daemon_mode;
	bool			destroyed;
	struct ms_config	cfg;
	struct ms_palette	pal;
};

static void guard_unref(struct panel_guard *g)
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

static void clear_box_children(GtkWidget *box)
{
	GtkWidget *ch;

	while ((ch = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), ch);
}

static void format_time_short(int64_t ts, char *buf, size_t cap)
{
	GDateTime *dt = g_date_time_new_from_unix_local(ts);
	GDateTime *now = g_date_time_new_now_local();

	if (!dt || !now) {
		snprintf(buf, cap, "--:--");
		if (dt)
			g_date_time_unref(dt);
		if (now)
			g_date_time_unref(now);
		return;
	}
	if (g_date_time_get_year(dt) == g_date_time_get_year(now) &&
	    g_date_time_get_day_of_year(dt) ==
	    g_date_time_get_day_of_year(now)) {
		snprintf(buf, cap, "%02d:%02d",
			 g_date_time_get_hour(dt),
			 g_date_time_get_minute(dt));
	} else {
		snprintf(buf, cap, "%02d-%02d %02d:%02d",
			 g_date_time_get_month(dt),
			 g_date_time_get_day_of_month(dt),
			 g_date_time_get_hour(dt),
			 g_date_time_get_minute(dt));
	}
	g_date_time_unref(dt);
	g_date_time_unref(now);
}

static void spawn_detached_argv(char **argv)
{
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
		      G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
}

/*
 * open_uri_or_path - 统一用系统默认方式打开挂载点或 URI
 *
 * KDE KIO 风格的 MTP URI（单斜杠 mtp:/...）无法被 gio open 识别，须交由
 * dolphin 打开；其余本地路径与标准 URI（含 mtp://）统一走 gio open。
 */
static void open_uri_or_path(const char *target)
{
	char *argv[4];

	if (!target || target[0] == '\0')
		return;
	if (g_str_has_prefix(target, "mtp:/") &&
	    !g_str_has_prefix(target, "mtp://")) {
		argv[0] = (char *)"dolphin";
		argv[1] = (char *)target;
		argv[2] = NULL;
		spawn_detached_argv(argv);
		return;
	}
	argv[0] = (char *)"gio";
	argv[1] = (char *)"open";
	argv[2] = (char *)target;
	argv[3] = NULL;
	spawn_detached_argv(argv);
}

static GtkWidget *make_empty_card(const char *icon, const char *title,
				  const char *sub)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *ico = make_micon(icon, 26);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl = gtk_label_new(sub);

	gtk_widget_add_css_class(box, "ms-panel-empty");
	gtk_widget_set_halign(box, GTK_ALIGN_FILL);
	gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(ico, "ms-muted");
	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_label_set_wrap(GTK_LABEL(sl), TRUE);
	gtk_label_set_justify(GTK_LABEL(sl), GTK_JUSTIFY_CENTER);
	gtk_box_append(GTK_BOX(box), ico);
	gtk_box_append(GTK_BOX(box), tl);
	gtk_box_append(GTK_BOX(box), sl);
	return box;
}

static const char *tab_name_str(enum ms_panel_tab tab)
{
	switch (tab) {
	case MS_PANEL_TAB_CLIP:
		return "clip";
	case MS_PANEL_TAB_DEVICES:
		return "devices";
	default:
		return "notif";
	}
}

/* ---------- 1. 通知中心：D-Bus 实时监听 + 列表渲染 ---------- */

static void rebuild_notif_ui(struct panel_state *st);

static gboolean save_notif_debounced(gpointer data)
{
	struct panel_state *st = data;

	st->notif_save_id = 0;
	if (!st->destroyed)
		ms_notif_store_save(&st->notif);
	return G_SOURCE_REMOVE;
}

static void schedule_notif_save(struct panel_state *st)
{
	if (st->destroyed)
		return;
	if (st->notif_save_id)
		g_source_remove(st->notif_save_id);
	st->notif_save_id = g_timeout_add(PANEL_SAVE_DELAY_MS,
					  save_notif_debounced, st);
}

static void update_dnd_button_style(struct panel_state *st)
{
	GtkWidget *row;
	GtkWidget *ico;
	GtkWidget *lbl;

	if (!st->dnd_btn)
		return;
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
	ico = make_micon(st->dnd_active ? "notifications_off" :
					  "notifications", 12);
	lbl = gtk_label_new(st->dnd_active ?
			    ms_tr("勿扰已开", "DND On") :
			    ms_tr("勿扰", "DND"));
	gtk_box_append(GTK_BOX(row), ico);
	gtk_box_append(GTK_BOX(row), lbl);
	gtk_button_set_child(GTK_BUTTON(st->dnd_btn), row);
	if (st->dnd_active)
		gtk_widget_add_css_class(st->dnd_btn, "active");
	else
		gtk_widget_remove_css_class(st->dnd_btn, "active");
}

static void on_dnd_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	char *argv[5];

	(void)btn;
	st->dnd_active = !st->dnd_active;
	update_dnd_button_style(st);
	argv[0] = (char *)"makoctl";
	argv[1] = (char *)"mode";
	argv[2] = (char *)(st->dnd_active ? "-a" : "-r");
	argv[3] = (char *)"do-not-disturb";
	argv[4] = NULL;
	spawn_detached_argv(argv);
}

static void on_notif_clear_all(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	char *argv[] = { (char *)"makoctl", (char *)"dismiss",
			 (char *)"-a", NULL };

	(void)btn;
	st->mako_seeded = true;
	ms_notif_store_clear(&st->notif);
	schedule_notif_save(st);
	spawn_detached_argv(argv);
	rebuild_notif_ui(st);
}

static void on_notif_del_one(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	uint64_t *pid = g_object_get_data(G_OBJECT(btn), "notif-id");

	if (!pid)
		return;
	if (ms_notif_store_remove(&st->notif, *pid)) {
		schedule_notif_save(st);
		rebuild_notif_ui(st);
	}
}

static GtkWidget *make_notif_card(struct panel_state *st,
				  const struct ms_notif_item *it)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *app = gtk_label_new(it->app_name);
	GtkWidget *tm;
	GtkWidget *del = gtk_button_new();
	uint64_t *idp = g_new(uint64_t, 1);
	char tbuf[32];

	*idp = it->id;
	gtk_widget_add_css_class(card, "ms-panel-card");
	if (it->urgency >= 2)
		gtk_widget_add_css_class(card, "ms-notif-urg-high");

	gtk_widget_add_css_class(app, "ms-badge");
	gtk_widget_add_css_class(app, it->urgency >= 2 ?
				 "ms-badge-sec" : "ms-badge-pri");
	gtk_label_set_ellipsize(GTK_LABEL(app), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(app), 20);

	format_time_short(it->ts, tbuf, sizeof(tbuf));
	tm = gtk_label_new(tbuf);
	gtk_widget_add_css_class(tm, "ms-tile-sub");
	gtk_widget_set_hexpand(tm, TRUE);
	gtk_label_set_xalign(GTK_LABEL(tm), 1.0f);

	gtk_button_set_child(GTK_BUTTON(del), make_micon("close", 11));
	gtk_widget_add_css_class(del, "ms-panel-mini-btn");
	set_ptr(del);
	g_object_set_data_full(G_OBJECT(del), "notif-id", idp, g_free);
	g_signal_connect(del, "clicked", G_CALLBACK(on_notif_del_one), st);

	gtk_box_append(GTK_BOX(top), app);
	gtk_box_append(GTK_BOX(top), tm);
	gtk_box_append(GTK_BOX(top), del);
	gtk_box_append(GTK_BOX(card), top);

	if (it->summary[0] != '\0') {
		GtkWidget *sl = gtk_label_new(it->summary);

		gtk_label_set_xalign(GTK_LABEL(sl), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(sl), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(sl), PANGO_WRAP_WORD_CHAR);
		gtk_widget_add_css_class(sl, "ms-tile-title");
		gtk_box_append(GTK_BOX(card), sl);
	}
	if (it->body[0] != '\0') {
		GtkWidget *bl = gtk_label_new(it->body);

		gtk_label_set_xalign(GTK_LABEL(bl), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(bl), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(bl), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_lines(GTK_LABEL(bl), 5);
		gtk_label_set_ellipsize(GTK_LABEL(bl), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(bl, "ms-panel-body");
		gtk_box_append(GTK_BOX(card), bl);
	}
	return card;
}

static void rebuild_notif_ui(struct panel_state *st)
{
	char sum[64];
	size_t i;

	if (!st || st->destroyed || !st->notif_list)
		return;
	st->notif_dirty = false;
	clear_box_children(st->notif_list);

	snprintf(sum, sizeof(sum),
		 ms_i18n_is_en() ? "%zu notifications" : "共 %zu 条通知",
		 st->notif.count);
	gtk_label_set_text(GTK_LABEL(st->notif_summary), sum);

	if (st->notif.count == 0) {
		gtk_box_append(GTK_BOX(st->notif_list), make_empty_card(
			"notifications",
			ms_tr("暂无通知记录", "No Notifications"),
			ms_tr("所有弹出过的桌面通知都会自动归档保存在此处",
			      "All desktop notifications will appear here")));
		return;
	}
	for (i = 0; i < st->notif.count; ++i)
		gtk_box_append(GTK_BOX(st->notif_list),
			       make_notif_card(st, &st->notif.items[i]));
}

struct dbus_notif_msg {
	struct panel_guard	*guard;
	char			app[96];
	char			summary[256];
	char			body[1024];
	int			urgency;
	int64_t			ts;
};

static gboolean on_dbus_notif_idle(gpointer data)
{
	struct dbus_notif_msg *m = data;
	struct panel_state *st = m->guard->st;

	if (g_atomic_int_get(&m->guard->alive) && st && !st->destroyed) {
		if (ms_notif_store_push(&st->notif, m->app, m->summary,
					m->body, m->urgency, m->ts)) {
			schedule_notif_save(st);
			if (st->win && gtk_widget_get_visible(st->win) &&
			    st->active_tab == MS_PANEL_TAB_NOTIF)
				rebuild_notif_ui(st);
			else
				st->notif_dirty = true;
		}
	}
	guard_unref(m->guard);
	g_free(m);
	return G_SOURCE_REMOVE;
}

struct dbus_mon_ctx {
	struct panel_guard	*guard;
	gint			ready;
};

static void dbus_mon_ctx_free(gpointer data)
{
	struct dbus_mon_ctx *ctx = data;

	if (!ctx)
		return;
	guard_unref(ctx->guard);
	g_free(ctx);
}

static int parse_notif_urgency(GVariant *hints)
{
	GVariant *uv;
	int urg = 1;

	if (!hints)
		return urg;
	uv = g_variant_lookup_value(hints, "urgency", NULL);
	if (!uv)
		return urg;
	if (g_variant_is_of_type(uv, G_VARIANT_TYPE_BYTE))
		urg = (int)g_variant_get_byte(uv);
	else if (g_variant_is_of_type(uv, G_VARIANT_TYPE_UINT32))
		urg = (int)g_variant_get_uint32(uv);
	else if (g_variant_is_of_type(uv, G_VARIANT_TYPE_INT32))
		urg = (int)g_variant_get_int32(uv);
	g_variant_unref(uv);
	if (urg < 0)
		urg = 0;
	if (urg > 2)
		urg = 2;
	return urg;
}

/*
 * on_dbus_notif_filter - D-Bus 监控线程回调：截获桌面 Notify 并消费入站消息
 *
 * 运行线程：GDBus IO 线程（禁止触碰任何 GTK/panel_state 字段）。
 * 协议关键不变量：
 *   D-Bus Monitoring 规范严禁监控连接发送任何消息（含 GDBus 自动回发的
 *   UnknownMethod 错误），否则 dbus-broker 会立即强断连接。因此 BecomeMonitor
 *   生效后必须对入站/出站消息调用 g_object_unref(msg) 并返回 NULL 彻底消费，
 *   阻止 GDBus 继续派发；仅在 ready==0 握手阶段放行 BecomeMonitor 自身往返。
 */
static GDBusMessage *on_dbus_notif_filter(GDBusConnection *conn,
					  GDBusMessage *msg,
					  gboolean incoming,
					  gpointer data)
{
	struct dbus_mon_ctx *ctx = data;
	GDBusMessageType mtype;
	bool ready;

	(void)conn;
	if (!msg)
		return NULL;
	ready = g_atomic_int_get(&ctx->ready) != 0;
	mtype = g_dbus_message_get_message_type(msg);

	if (incoming && mtype == G_DBUS_MESSAGE_TYPE_METHOD_CALL) {
		if (g_atomic_int_get(&ctx->guard->alive) &&
		    g_strcmp0(g_dbus_message_get_member(msg), "Notify") == 0) {
			GVariant *body = g_dbus_message_get_body(msg);

			if (body && g_variant_is_of_type(
				    body,
				    G_VARIANT_TYPE("(susssasa{sv}i)"))) {
				const char *app = NULL;
				const char *summary = NULL;
				const char *text = NULL;
				GVariant *hints = NULL;
				struct dbus_notif_msg *nm;

				g_variant_get(body, "(&su&s&s&s@as@a{sv}i)",
					      &app, NULL, NULL, &summary,
					      &text, NULL, &hints, NULL);
				nm = g_new0(struct dbus_notif_msg, 1);
				g_atomic_int_inc(&ctx->guard->refcnt);
				nm->guard = ctx->guard;
				snprintf(nm->app, sizeof(nm->app), "%s",
					 app ? app : "");
				snprintf(nm->summary, sizeof(nm->summary),
					 "%s", summary ? summary : "");
				snprintf(nm->body, sizeof(nm->body), "%s",
					 text ? text : "");
				nm->urgency = parse_notif_urgency(hints);
				nm->ts = (int64_t)time(NULL);
				if (hints)
					g_variant_unref(hints);
				g_idle_add(on_dbus_notif_idle, nm);
			}
		}
		/* 消费全部入站 METHOD_CALL，杜绝 GDBus 回复 UnknownMethod */
		g_object_unref(msg);
		return NULL;
	}
	if (ready) {
		/* BecomeMonitor 生效后阻断一切残余入站/出站包，防总线断开 */
		g_object_unref(msg);
		return NULL;
	}
	return msg;
}

static void start_dbus_notif_monitor(struct panel_state *st);

static gboolean on_dbus_mon_retry(gpointer data)
{
	struct panel_state *st = data;

	st->dbus_retry_id = 0;
	if (!st->destroyed &&
	    (!st->dbus_mon || g_dbus_connection_is_closed(st->dbus_mon)))
		start_dbus_notif_monitor(st);
	return G_SOURCE_REMOVE;
}

static void schedule_dbus_mon_retry(struct panel_state *st)
{
	if (!st || st->destroyed || st->dbus_retry_id != 0)
		return;
	st->dbus_retry_id = g_timeout_add_seconds(2, on_dbus_mon_retry, st);
}

static void close_dbus_notif_monitor(struct panel_state *st)
{
	if (!st || !st->dbus_mon)
		return;
	if (st->dbus_closed_id) {
		g_signal_handler_disconnect(st->dbus_mon, st->dbus_closed_id);
		st->dbus_closed_id = 0;
	}
	if (st->dbus_filter_id) {
		g_dbus_connection_remove_filter(st->dbus_mon,
						st->dbus_filter_id);
		st->dbus_filter_id = 0;
	}
	if (!g_dbus_connection_is_closed(st->dbus_mon))
		g_dbus_connection_close_sync(st->dbus_mon, NULL, NULL);
	g_clear_object(&st->dbus_mon);
}

static void on_dbus_mon_closed(GDBusConnection *conn, gboolean vanished,
			       GError *err, gpointer data)
{
	struct panel_state *st = data;

	(void)vanished;
	(void)err;
	if (!st || st->destroyed || st->dbus_mon != conn)
		return;
	close_dbus_notif_monitor(st);
	schedule_dbus_mon_retry(st);
}

/*
 * start_dbus_notif_monitor - 建立独立 Session Bus 监控连接并支持断线重连
 *
 * 必须新建独立连接并在调用 BecomeMonitor 之前挂载过滤器：
 *   1. BecomeMonitor 会将连接切换为只读嗅探态，不能复用主进程默认总线；
 *   2. 预先挂载过滤器消除 BecomeMonitor 返回瞬间首条 Notify 竞态引发断连。
 */
static void start_dbus_notif_monitor(struct panel_state *st)
{
	char *addr;
	GDBusConnection *conn;
	struct dbus_mon_ctx *fctx;
	guint fid;
	GVariantBuilder b;
	GVariant *res;

	if (!st || st->destroyed || !st->guard)
		return;
	if (st->dbus_mon && !g_dbus_connection_is_closed(st->dbus_mon))
		return;
	close_dbus_notif_monitor(st);

	addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (!addr) {
		schedule_dbus_mon_retry(st);
		return;
	}
	conn = g_dbus_connection_new_for_address_sync(
		addr,
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
		G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
		NULL, NULL, NULL);
	g_free(addr);
	if (!conn) {
		schedule_dbus_mon_retry(st);
		return;
	}

	g_dbus_connection_set_exit_on_close(conn, FALSE);
	fctx = g_new0(struct dbus_mon_ctx, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	fctx->guard = st->guard;
	fid = g_dbus_connection_add_filter(conn, on_dbus_notif_filter,
					   fctx, dbus_mon_ctx_free);

	g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
	g_variant_builder_add(
		&b, "s",
		"type='method_call',interface='org.freedesktop.Notifications',"
		"member='Notify'");
	g_variant_builder_add(
		&b, "s",
		"type='method_call',path='/org/freedesktop/Notifications',"
		"member='Notify'");
	res = g_dbus_connection_call_sync(
		conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		"org.freedesktop.DBus.Monitoring", "BecomeMonitor",
		g_variant_new("(asu)", &b, 0U),
		NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
	if (!res) {
		g_dbus_connection_remove_filter(conn, fid);
		g_dbus_connection_close_sync(conn, NULL, NULL);
		g_object_unref(conn);
		schedule_dbus_mon_retry(st);
		return;
	}
	g_variant_unref(res);
	g_atomic_int_set(&fctx->ready, 1);

	st->dbus_mon = conn;
	st->dbus_filter_id = fid;
	st->dbus_closed_id = g_signal_connect(
		conn, "closed", G_CALLBACK(on_dbus_mon_closed), st);
}

struct mako_seed_job {
	struct panel_guard	*guard;
	char			*hist_json;
	char			*list_json;
	bool			seed_history;
	bool			mako_ok;
	bool			dnd;
};

static gboolean on_mako_seed_done(gpointer data)
{
	struct mako_seed_job *j = data;
	struct panel_state *st = j->guard->st;
	size_t added = 0;

	if (g_atomic_int_get(&j->guard->alive) && st && !st->destroyed) {
		st->mako_seed_inflight = false;
		if (j->mako_ok) {
			st->dnd_active = j->dnd;
			update_dnd_button_style(st);
			if (j->seed_history)
				st->mako_seeded = true;
		}
		if (j->seed_history) {
			if (j->hist_json)
				added += ms_notif_store_parse_mako_json(
					&st->notif, j->hist_json);
			if (j->list_json)
				added += ms_notif_store_parse_mako_json(
					&st->notif, j->list_json);
		}
		if (added > 0) {
			schedule_notif_save(st);
			if (st->win && gtk_widget_get_visible(st->win) &&
			    st->active_tab == MS_PANEL_TAB_NOTIF)
				rebuild_notif_ui(st);
			else
				st->notif_dirty = true;
		}
	}
	g_free(j->hist_json);
	g_free(j->list_json);
	guard_unref(j->guard);
	g_free(j);
	return G_SOURCE_REMOVE;
}

static gpointer mako_seed_worker(gpointer data)
{
	struct mako_seed_job *j = data;
	char *bin = g_find_program_in_path("makoctl");

	if (bin) {
		char *a_mode[] = { bin, (char *)"mode", NULL };
		char *modes = NULL;
		gint st = 0;

		if (g_spawn_sync(NULL, a_mode, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
				 NULL, NULL, &modes, NULL, &st, NULL) &&
		    st == 0 && modes) {
			j->mako_ok = true;
			j->dnd = strstr(modes, "do-not-disturb") != NULL;
			g_free(modes);
		}
		if (j->seed_history) {
			char *a_hist[] = { bin, (char *)"history",
					   (char *)"-j", NULL };
			char *a_list[] = { bin, (char *)"list",
					   (char *)"-j", NULL };

			st = 0;
			if (!g_spawn_sync(NULL, a_hist, NULL,
					  G_SPAWN_STDERR_TO_DEV_NULL, NULL,
					  NULL, &j->hist_json, NULL, &st,
					  NULL) || st != 0)
				g_clear_pointer(&j->hist_json, g_free);
			st = 0;
			if (!g_spawn_sync(NULL, a_list, NULL,
					  G_SPAWN_STDERR_TO_DEV_NULL, NULL,
					  NULL, &j->list_json, NULL, &st,
					  NULL) || st != 0)
				g_clear_pointer(&j->list_json, g_free);
		}
		g_free(bin);
	}
	g_idle_add(on_mako_seed_done, j);
	return NULL;
}

static void start_mako_sync_async(struct panel_state *st, bool seed_history)
{
	struct mako_seed_job *j;
	GThread *th;

	if (!st || st->destroyed || !st->guard || st->mako_seed_inflight)
		return;
	st->mako_seed_inflight = true;
	j = g_new0(struct mako_seed_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	j->guard = st->guard;
	j->seed_history = seed_history;
	th = g_thread_new("ms-notif-seed", mako_seed_worker, j);
	g_thread_unref(th);
}

/* ---------- 2. 剪贴板：wl-paste 实时监听 + 一键复制 ---------- */

static void rebuild_clip_ui(struct panel_state *st);

static gboolean save_clip_debounced(gpointer data)
{
	struct panel_state *st = data;

	st->clip_save_id = 0;
	if (!st->destroyed)
		ms_clip_store_save(&st->clip);
	return G_SOURCE_REMOVE;
}

static void schedule_clip_save(struct panel_state *st)
{
	if (st->destroyed)
		return;
	if (st->clip_save_id)
		g_source_remove(st->clip_save_id);
	st->clip_save_id = g_timeout_add(PANEL_SAVE_DELAY_MS,
					 save_clip_debounced, st);
}

struct copy_flash_ctx {
	GtkWidget	*btn;
};

static gboolean restore_copy_btn_cb(gpointer data)
{
	struct copy_flash_ctx *fc = data;

	if (fc->btn && GTK_IS_BUTTON(fc->btn)) {
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

		gtk_widget_remove_css_class(fc->btn, "copied");
		gtk_box_append(GTK_BOX(row), make_micon("content_copy", 11));
		gtk_box_append(GTK_BOX(row),
			       gtk_label_new(ms_tr("复制", "Copy")));
		gtk_button_set_child(GTK_BUTTON(fc->btn), row);
		g_object_remove_weak_pointer(G_OBJECT(fc->btn),
					     (gpointer *)&fc->btn);
	}
	g_free(fc);
	return G_SOURCE_REMOVE;
}

/*
 * flash_copy_button - 点击复制后将按钮切换为“已复制”态 900ms
 *
 * 使用 GObject weak pointer 追踪按钮：若 900ms 内列表被搜索/清空重建，
 * 回调触发时 fc->btn 自动归 NULL，避免悬空指针访问已销毁按钮。
 */
static void flash_copy_button(GtkWidget *btn)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	struct copy_flash_ctx *fc = g_new0(struct copy_flash_ctx, 1);

	gtk_widget_add_css_class(btn, "copied");
	gtk_box_append(GTK_BOX(row), make_micon("check", 11));
	gtk_box_append(GTK_BOX(row), gtk_label_new(ms_tr("已复制", "Copied")));
	gtk_button_set_child(GTK_BUTTON(btn), row);

	fc->btn = btn;
	g_object_add_weak_pointer(G_OBJECT(btn), (gpointer *)&fc->btn);
	g_timeout_add(900, restore_copy_btn_cb, fc);
}

struct wl_copy_job {
	char	*mime;
	char	*data;
	size_t	len;
};

/*
 * wl_copy_worker - 在独立线程通过管道向 wl-copy 写入剪贴板内容
 *
 * 所有权：接管 @data（struct wl_copy_job）及其内部 mime/data 缓冲并负责释放。
 * 为何异步：向 wl-copy 的 stdin 写入大图 PNG 可能短时阻塞，放后台防 UI 卡顿。
 */
static gpointer wl_copy_worker(gpointer data)
{
	struct wl_copy_job *j = data;
	GSubprocess *proc;
	const char *argv_txt[] = { "wl-copy", NULL };
	const char *argv_img[] = { "wl-copy", "-t", "image/png", NULL };
	GBytes *bytes;

	proc = g_subprocess_newv(
		j->mime ? argv_img : argv_txt,
		G_SUBPROCESS_FLAGS_STDIN_PIPE |
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
		G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
	if (proc) {
		bytes = g_bytes_new_static(j->data, j->len);
		g_subprocess_communicate(proc, bytes, NULL, NULL, NULL, NULL);
		g_bytes_unref(bytes);
		g_object_unref(proc);
	}
	g_free(j->mime);
	g_free(j->data);
	g_free(j);
	return NULL;
}

static void on_clip_copy_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	uint64_t *pid = g_object_get_data(G_OBJECT(btn), "clip-id");
	size_t i;

	if (!pid)
		return;
	for (i = 0; i < st->clip.count; ++i) {
		const struct ms_clip_item *it = &st->clip.items[i];
		struct wl_copy_job *j;
		GThread *th;

		if (it->id != *pid)
			continue;
		j = g_new0(struct wl_copy_job, 1);
		if (it->kind == MS_CLIP_TEXT && it->text) {
			j->data = g_memdup2(it->text, it->byte_len);
			j->len = it->byte_len;
		} else if (it->kind == MS_CLIP_IMAGE &&
			   it->img_path[0] != '\0') {
			gsize plen = 0;

			if (!g_file_get_contents(it->img_path, &j->data,
						 &plen, NULL) || plen == 0) {
				g_free(j->data);
				g_free(j);
				return;
			}
			j->len = (size_t)plen;
			j->mime = g_strdup("image/png");
		} else {
			g_free(j);
			return;
		}
		/*
		 * 写入剪贴板前登记 1.2s 自写指纹窗口：wl-paste --watch 随即会
		 * 收到本次回写事件，on_clip_fetch_done 比对哈希后跳过重复入库。
		 */
		st->self_copy_hash = it->hash;
		st->self_copy_until_us = g_get_monotonic_time() + 1200000;
		th = g_thread_new("ms-wl-copy", wl_copy_worker, j);
		g_thread_unref(th);
		flash_copy_button(GTK_WIDGET(btn));
		break;
	}
}

static void on_clip_pin_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	uint64_t *pid = g_object_get_data(G_OBJECT(btn), "clip-id");

	if (!pid)
		return;
	if (ms_clip_store_toggle_pin(&st->clip, *pid)) {
		schedule_clip_save(st);
		rebuild_clip_ui(st);
	}
}

static void on_clip_del_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	uint64_t *pid = g_object_get_data(G_OBJECT(btn), "clip-id");

	if (!pid)
		return;
	if (ms_clip_store_remove(&st->clip, *pid)) {
		if (st->clip_tex_cache)
			g_hash_table_remove_all(st->clip_tex_cache);
		if (st->clip_thumb_cache)
			g_hash_table_remove_all(st->clip_thumb_cache);
		schedule_clip_save(st);
		rebuild_clip_ui(st);
	}
}

static void on_clip_clear_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;

	(void)btn;
	ms_clip_store_clear(&st->clip, true);
	if (st->clip_tex_cache)
		g_hash_table_remove_all(st->clip_tex_cache);
	if (st->clip_thumb_cache)
		g_hash_table_remove_all(st->clip_thumb_cache);
	schedule_clip_save(st);
	rebuild_clip_ui(st);
}

static void on_clip_search_changed(GtkEditable *ed, gpointer data)
{
	(void)ed;
	rebuild_clip_ui((struct panel_state *)data);
}

static void make_clip_preview_text(const char *src, char *out, size_t cap)
{
	size_t i = 0;
	const char *p = src;
	bool prev_sp = true;

	if (!out || cap == 0)
		return;
	out[0] = '\0';
	if (!p)
		return;
	while (*p && i + 1 < cap) {
		unsigned char c = (unsigned char)*p;

		if (c == '\r' || c == '\n' || c == '\t') {
			if (!prev_sp) {
				out[i++] = ' ';
				prev_sp = true;
			}
			++p;
			continue;
		}
		if (c == ' ') {
			if (!prev_sp)
				out[i++] = ' ';
			prev_sp = true;
			++p;
			continue;
		}
		prev_sp = false;
		out[i++] = *p++;
	}
	out[i] = '\0';
	g_strstrip(out);
}

static bool clip_matches_query(const struct ms_clip_item *it, const char *q)
{
	char *lt;
	char *lq;
	bool hit;

	if (!q || q[0] == '\0')
		return true;
	if (it->kind == MS_CLIP_IMAGE)
		return g_ascii_strcasecmp(q, "png") == 0 ||
		       strstr("图片 image", q) != NULL;
	if (!it->text)
		return false;
	lt = g_utf8_strdown(it->text, -1);
	lq = g_utf8_strdown(q, -1);
	hit = strstr(lt, lq) != NULL;
	g_free(lt);
	g_free(lq);
	return hit;
}

struct clip_thumb_entry {
	GdkTexture	*tex;
	int		orig_w;
	int		orig_h;
};

static void clip_thumb_entry_free(gpointer data)
{
	struct clip_thumb_entry *e = data;

	if (!e)
		return;
	g_clear_object(&e->tex);
	g_free(e);
}

static GdkTexture *load_clip_texture(struct panel_state *st, const char *path)
{
	GdkTexture *tex = NULL;
	GdkPixbuf *pb;

	if (!st || !path || path[0] == '\0')
		return NULL;
	if (st->clip_tex_cache) {
		tex = g_hash_table_lookup(st->clip_tex_cache, path);
		if (tex)
			return tex;
	}
	pb = ms_png_load_pixbuf(path);
	if (pb) {
		G_GNUC_BEGIN_IGNORE_DEPRECATIONS
		tex = gdk_texture_new_for_pixbuf(pb);
		G_GNUC_END_IGNORE_DEPRECATIONS
		g_object_unref(pb);
	} else {
		tex = gdk_texture_new_from_filename(path, NULL);
	}
	if (!tex)
		return NULL;
	if (st->clip_tex_cache)
		g_hash_table_insert(st->clip_tex_cache, g_strdup(path), tex);
	return tex;
}

/*
 * 卡片预览使用 2x HiDPI 精准尺寸纹理：小图保持 1:1 原图零放糊，
 * 超大截屏（如 1080p/4K）按 2x 上限等比预缩放以大幅降低 Cairo 每帧重绘开销，
 * 点击后仍弹出完整 1:1 无压缩原图。
 */
static const struct clip_thumb_entry *load_clip_card_thumb(
	struct panel_state *st, const char *path)
{
	struct clip_thumb_entry *e;
	int ow = 0;
	int oh = 0;
	GdkTexture *tex = NULL;
	GdkPixbuf *pb = NULL;

	if (!st || !path || path[0] == '\0')
		return NULL;
	if (st->clip_thumb_cache) {
		e = g_hash_table_lookup(st->clip_thumb_cache, path);
		if (e)
			return e;
	}
	if (ms_png_probe_size(path, &ow, &oh)) {
		if (ow <= PANEL_CLIP_DEC_MAX_W && oh <= PANEL_CLIP_DEC_MAX_H)
			pb = ms_png_load_pixbuf(path);
		else
			pb = ms_png_load_scaled(path, PANEL_CLIP_DEC_MAX_W,
						PANEL_CLIP_DEC_MAX_H, true);
	} else if (!gdk_pixbuf_get_file_info(path, &ow, &oh)) {
		tex = gdk_texture_new_from_filename(path, NULL);
		if (!tex)
			return NULL;
		ow = gdk_texture_get_width(tex);
		oh = gdk_texture_get_height(tex);
	} else if (ow <= PANEL_CLIP_DEC_MAX_W && oh <= PANEL_CLIP_DEC_MAX_H) {
		tex = gdk_texture_new_from_filename(path, NULL);
	} else {
		pb = gdk_pixbuf_new_from_file_at_scale(
			path, PANEL_CLIP_DEC_MAX_W, PANEL_CLIP_DEC_MAX_H,
			TRUE, NULL);
	}
	if (pb) {
		G_GNUC_BEGIN_IGNORE_DEPRECATIONS
		tex = gdk_texture_new_for_pixbuf(pb);
		G_GNUC_END_IGNORE_DEPRECATIONS
		g_object_unref(pb);
	}
	if (!tex)
		return NULL;
	e = g_new0(struct clip_thumb_entry, 1);
	e->tex = tex;
	e->orig_w = ow;
	e->orig_h = oh;
	if (st->clip_thumb_cache)
		g_hash_table_insert(st->clip_thumb_cache, g_strdup(path), e);
	return e;
}

static void calc_img_fit_size(int tw, int th, int max_w, int max_h,
			      int *ow, int *oh)
{
	double sx;
	double sy;
	double sc;

	if (tw <= 0 || th <= 0) {
		*ow = max_w;
		*oh = max_h;
		return;
	}
	/* 原图不超限则保持 1:1 原像素尺寸，避免放大变糊 */
	if (tw <= max_w && th <= max_h) {
		*ow = tw;
		*oh = th;
		return;
	}
	sx = (double)max_w / (double)tw;
	sy = (double)max_h / (double)th;
	sc = sx < sy ? sx : sy;
	*ow = (int)((double)tw * sc + 0.5);
	*oh = (int)((double)th * sc + 0.5);
	if (*ow < 24)
		*ow = 24;
	if (*oh < 24)
		*oh = 24;
}

static void close_img_viewer(struct panel_state *st)
{
	if (!st)
		return;
	if (st->img_pic)
		gtk_picture_set_paintable(GTK_PICTURE(st->img_pic), NULL);
	if (st->img_win)
		gtk_widget_set_visible(st->img_win, FALSE);
	/* 释放原图全分辨率纹理缓存，避免常驻守护长期滞留数张 1080p/4K 位图 */
	if (st->clip_tex_cache)
		g_hash_table_remove_all(st->clip_tex_cache);
	ms_trim_heap();
}

static gboolean on_img_viewer_key(GtkEventControllerKey *ctrl, guint keyval,
				  guint keycode, GdkModifierType state,
				  gpointer data)
{
	(void)ctrl;
	(void)keycode;
	(void)state;
	if (keyval == GDK_KEY_Escape || keyval == GDK_KEY_Return ||
	    keyval == GDK_KEY_space) {
		close_img_viewer((struct panel_state *)data);
		return TRUE;
	}
	return FALSE;
}

static gboolean on_img_viewer_close_req(GtkWindow *win, gpointer data)
{
	(void)win;
	close_img_viewer((struct panel_state *)data);
	return TRUE;
}

static void on_img_viewer_close_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	close_img_viewer((struct panel_state *)data);
}

static void ensure_img_viewer(struct panel_state *st)
{
	GtkWidget *root;
	GtkWidget *hdr;
	GtkWidget *close_btn;
	GtkWidget *pic_btn;
	GtkEventController *key;

	if (st->img_win)
		return;
	st->img_win = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(st->img_win), "原图预览");
	gtk_window_set_decorated(GTK_WINDOW(st->img_win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(st->img_win), FALSE);
	gtk_widget_add_css_class(st->img_win, "ms-window");
	gtk_widget_add_css_class(st->img_win, "ms-cal-window");

	if (gtk_layer_is_supported()) {
		gtk_layer_init_for_window(GTK_WINDOW(st->img_win));
		gtk_layer_set_layer(GTK_WINDOW(st->img_win),
				    GTK_LAYER_SHELL_LAYER_OVERLAY);
		gtk_layer_set_namespace(GTK_WINDOW(st->img_win),
					"material-shell-panel");
		gtk_layer_set_keyboard_mode(
			GTK_WINDOW(st->img_win),
			GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
	}

	key = gtk_event_controller_key_new();
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_img_viewer_key), st);
	gtk_widget_add_controller(st->img_win, key);
	g_signal_connect(st->img_win, "close-request",
			 G_CALLBACK(on_img_viewer_close_req), st);

	root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(root, "ms-img-view-root");

	hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	st->img_meta = gtk_label_new("");
	gtk_widget_add_css_class(st->img_meta, "ms-tile-title");
	gtk_label_set_xalign(GTK_LABEL(st->img_meta), 0.0f);
	gtk_widget_set_hexpand(st->img_meta, TRUE);

	close_btn = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(close_btn), make_micon("close", 13));
	gtk_widget_add_css_class(close_btn, "ms-win-btn");
	gtk_widget_add_css_class(close_btn, "ms-win-close");
	set_ptr(close_btn);
	g_signal_connect(close_btn, "clicked",
			 G_CALLBACK(on_img_viewer_close_clicked), st);
	gtk_box_append(GTK_BOX(hdr), st->img_meta);
	gtk_box_append(GTK_BOX(hdr), close_btn);

	st->img_pic = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(st->img_pic),
				    GTK_CONTENT_FIT_CONTAIN);
	gtk_picture_set_can_shrink(GTK_PICTURE(st->img_pic), TRUE);
	gtk_widget_add_css_class(st->img_pic, "ms-img-view-pic");

	pic_btn = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(pic_btn), st->img_pic);
	gtk_widget_add_css_class(pic_btn, "ms-clip-img-btn");
	set_ptr(pic_btn);
	g_signal_connect(pic_btn, "clicked",
			 G_CALLBACK(on_img_viewer_close_clicked), st);

	gtk_box_append(GTK_BOX(root), hdr);
	gtk_box_append(GTK_BOX(root), pic_btn);
	gtk_window_set_child(GTK_WINDOW(st->img_win), root);
	gtk_widget_set_visible(st->img_win, FALSE);
}

static void open_clip_image_viewer(struct panel_state *st, const char *path)
{
	GdkTexture *tex;
	int tw;
	int th;
	int vw;
	int vh;
	int max_w = PANEL_VIEW_IMG_MAX_W;
	int max_h = PANEL_VIEW_IMG_MAX_H;
	int mon_w = 0;
	int mon_h = 0;
	char meta[96];

	if (!st || st->destroyed || !path || path[0] == '\0')
		return;
	tex = load_clip_texture(st, path);
	if (!tex)
		return;
	ensure_img_viewer(st);
	/* 按当前显示器逻辑分辨率动态缩放原图灯箱上限，防止小屏溢出 */
	if (ms_ui_monitor_logical_size(st->win, &mon_w, &mon_h)) {
		max_w = (mon_w * 84) / 100;
		max_h = (mon_h * 78) / 100;
		if (max_w < 320)
			max_w = 320;
		if (max_w > 1600)
			max_w = 1600;
		if (max_h < 240)
			max_h = 240;
		if (max_h > 1080)
			max_h = 1080;
	}
	tw = gdk_texture_get_width(tex);
	th = gdk_texture_get_height(tex);
	calc_img_fit_size(tw, th, max_w, max_h, &vw, &vh);
	snprintf(meta, sizeof(meta),
		 ms_i18n_is_en() ? "%d × %d · Full Image (Click / Esc)" :
				   "%d × %d · 原图预览（点击或按 Esc 关闭）",
		 tw, th);
	gtk_label_set_text(GTK_LABEL(st->img_meta), meta);
	gtk_picture_set_paintable(GTK_PICTURE(st->img_pic),
				  GDK_PAINTABLE(tex));
	gtk_widget_set_size_request(st->img_pic, vw, vh);
	gtk_window_set_default_size(GTK_WINDOW(st->img_win), -1, -1);
	gtk_widget_set_visible(st->img_win, TRUE);
	gtk_window_present(GTK_WINDOW(st->img_win));
}

static void on_clip_img_clicked(GtkButton *btn, gpointer data)
{
	const char *path = g_object_get_data(G_OBJECT(btn), "clip-img-path");

	open_clip_image_viewer((struct panel_state *)data, path);
}

static GtkWidget *make_clip_card(struct panel_state *st,
				 const struct ms_clip_item *it)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
	GtkWidget *meta = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
	GtkWidget *mini_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *copy_btn = gtk_button_new();
	GtkWidget *copy_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *pin_btn = gtk_button_new();
	GtkWidget *del_btn = gtk_button_new();
	char tbuf[32];
	char sbuf[48];
	char mbuf[96];

	gtk_widget_add_css_class(card, "ms-panel-card");
	if (it->pinned)
		gtk_widget_add_css_class(card, "ms-panel-card-pinned");
	gtk_widget_set_hexpand(left, TRUE);
	gtk_widget_set_valign(left, GTK_ALIGN_CENTER);

	if (it->kind == MS_CLIP_IMAGE) {
		GtkWidget *img_btn = gtk_button_new();
		GtkWidget *pic = gtk_picture_new();
		const struct clip_thumb_entry *te =
			load_clip_card_thumb(st, it->img_path);
		int pw = PANEL_CLIP_IMG_MAX_W;
		int ph = 84;

		gtk_picture_set_content_fit(GTK_PICTURE(pic),
					    GTK_CONTENT_FIT_CONTAIN);
		gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
		gtk_widget_add_css_class(pic, "ms-clip-thumb");
		if (te && te->tex) {
			calc_img_fit_size(te->orig_w, te->orig_h,
					  PANEL_CLIP_IMG_MAX_W,
					  PANEL_CLIP_IMG_MAX_H, &pw, &ph);
			gtk_picture_set_paintable(GTK_PICTURE(pic),
						  GDK_PAINTABLE(te->tex));
		}
		gtk_widget_set_size_request(pic, pw, ph);
		gtk_widget_set_halign(pic, GTK_ALIGN_START);

		gtk_button_set_child(GTK_BUTTON(img_btn), pic);
		gtk_widget_add_css_class(img_btn, "ms-clip-img-btn");
		gtk_widget_set_halign(img_btn, GTK_ALIGN_START);
		gtk_widget_set_tooltip_text(img_btn,
					    ms_tr("点击查看原图",
						  "Click to view full image"));
		set_ptr(img_btn);
		g_object_set_data_full(G_OBJECT(img_btn), "clip-img-path",
				       g_strdup(it->img_path), g_free);
		g_signal_connect(img_btn, "clicked",
				 G_CALLBACK(on_clip_img_clicked), st);
		gtk_box_append(GTK_BOX(left), img_btn);
	} else {
		char snippet[280];
		GtkWidget *lbl;

		make_clip_preview_text(it->text, snippet, sizeof(snippet));
		lbl = gtk_label_new(snippet);
		gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(lbl), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_lines(GTK_LABEL(lbl), 3);
		gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(lbl, "ms-panel-clip-txt");
		gtk_box_append(GTK_BOX(left), lbl);
	}

	format_time_short(it->ts, tbuf, sizeof(tbuf));
	if (it->kind == MS_CLIP_IMAGE) {
		ms_dev_format_bytes((uint64_t)it->byte_len, sbuf, sizeof(sbuf));
		snprintf(mbuf, sizeof(mbuf), "%s · %s · %s",
			 tbuf, ms_tr("图片", "Image"), sbuf);
	} else {
		glong chars = it->text ? g_utf8_strlen(it->text, -1) : 0;

		snprintf(mbuf, sizeof(mbuf),
			 ms_i18n_is_en() ? "%s · %ld chars" : "%s · %ld 字符",
			 tbuf, chars);
	}
	if (it->pinned) {
		GtkWidget *pb = gtk_label_new(ms_tr("已置顶", "Pinned"));

		gtk_widget_add_css_class(pb, "ms-badge");
		gtk_widget_add_css_class(pb, "ms-badge-pri");
		gtk_box_append(GTK_BOX(meta), pb);
	}
	{
		GtkWidget *ml = gtk_label_new(mbuf);

		gtk_widget_add_css_class(ml, "ms-tile-sub");
		gtk_label_set_xalign(GTK_LABEL(ml), 0.0f);
		gtk_box_append(GTK_BOX(meta), ml);
	}
	gtk_box_append(GTK_BOX(left), meta);

	gtk_box_append(GTK_BOX(copy_row), make_micon("content_copy", 11));
	gtk_box_append(GTK_BOX(copy_row),
		       gtk_label_new(ms_tr("复制", "Copy")));
	gtk_button_set_child(GTK_BUTTON(copy_btn), copy_row);
	gtk_widget_add_css_class(copy_btn, "ms-clip-copy-btn");
	set_ptr(copy_btn);
	{
		uint64_t *id1 = g_new(uint64_t, 1);
		uint64_t *id2 = g_new(uint64_t, 1);
		uint64_t *id3 = g_new(uint64_t, 1);

		*id1 = it->id;
		*id2 = it->id;
		*id3 = it->id;
		g_object_set_data_full(G_OBJECT(copy_btn), "clip-id",
				       id1, g_free);
		g_object_set_data_full(G_OBJECT(pin_btn), "clip-id",
				       id2, g_free);
		g_object_set_data_full(G_OBJECT(del_btn), "clip-id",
				       id3, g_free);
	}
	g_signal_connect(copy_btn, "clicked",
			 G_CALLBACK(on_clip_copy_clicked), st);

	gtk_button_set_child(GTK_BUTTON(pin_btn), make_micon("push_pin", 11));
	gtk_widget_add_css_class(pin_btn, "ms-panel-mini-btn");
	if (it->pinned)
		gtk_widget_add_css_class(pin_btn, "active");
	set_ptr(pin_btn);
	g_signal_connect(pin_btn, "clicked",
			 G_CALLBACK(on_clip_pin_clicked), st);

	gtk_button_set_child(GTK_BUTTON(del_btn), make_micon("delete", 11));
	gtk_widget_add_css_class(del_btn, "ms-panel-mini-btn");
	gtk_widget_add_css_class(del_btn, "ms-icon-btn-del");
	set_ptr(del_btn);
	g_signal_connect(del_btn, "clicked",
			 G_CALLBACK(on_clip_del_clicked), st);

	gtk_widget_set_halign(mini_row, GTK_ALIGN_END);
	gtk_box_append(GTK_BOX(mini_row), pin_btn);
	gtk_box_append(GTK_BOX(mini_row), del_btn);

	gtk_widget_set_valign(acts, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(acts), copy_btn);
	gtk_box_append(GTK_BOX(acts), mini_row);

	gtk_box_append(GTK_BOX(card), left);
	gtk_box_append(GTK_BOX(card), acts);
	return card;
}

static void rebuild_clip_ui(struct panel_state *st)
{
	const char *q;
	char sum[64];
	size_t i;
	size_t shown = 0;

	if (!st || st->destroyed || !st->clip_list)
		return;
	st->clip_dirty = false;
	clear_box_children(st->clip_list);

	q = st->clip_search ?
	    gtk_editable_get_text(GTK_EDITABLE(st->clip_search)) : "";
	for (i = 0; i < st->clip.count; ++i) {
		if (!clip_matches_query(&st->clip.items[i], q))
			continue;
		gtk_box_append(GTK_BOX(st->clip_list),
			       make_clip_card(st, &st->clip.items[i]));
		++shown;
	}
	snprintf(sum, sizeof(sum),
		 ms_i18n_is_en() ? "%zu / %zu items" : "共 %zu 条记录",
		 shown, st->clip.count);
	gtk_label_set_text(GTK_LABEL(st->clip_summary), sum);

	if (shown == 0) {
		gtk_box_append(GTK_BOX(st->clip_list), make_empty_card(
			"content_paste",
			ms_tr("剪贴板历史为空", "Clipboard Empty"),
			ms_tr("复制文字或截图后自动收录，点「复制」即可复用",
			      "Copied text or images appear here")));
	}
}

struct clip_fetch_msg {
	struct panel_guard	*guard;
	enum ms_clip_kind	kind;
	char			*data;
	size_t			len;
};

static gboolean on_clip_fetch_done(gpointer data)
{
	struct clip_fetch_msg *m = data;
	struct panel_state *st = m->guard->st;

	if (g_atomic_int_get(&m->guard->alive) && st && !st->destroyed) {
		st->clip_inflight = false;
		if (m->data && m->len > 0) {
			uint64_t h = ms_clip_hash_bytes(m->data, m->len);
			bool is_self = h == st->self_copy_hash &&
				       g_get_monotonic_time() <
				       st->self_copy_until_us;

			if (!is_self) {
				bool changed = false;

				if (m->kind == MS_CLIP_TEXT)
					changed = ms_clip_store_add_text(
						&st->clip, m->data, 0);
				else
					changed = ms_clip_store_add_image(
						&st->clip, m->data, m->len,
						NULL, 0);
				if (changed) {
					schedule_clip_save(st);
					if (st->win &&
					    gtk_widget_get_visible(st->win) &&
					    st->active_tab ==
					    MS_PANEL_TAB_CLIP)
						rebuild_clip_ui(st);
					else
						st->clip_dirty = true;
				}
			}
		}
	}
	g_free(m->data);
	guard_unref(m->guard);
	g_free(m);
	return G_SOURCE_REMOVE;
}

static bool run_wl_paste_bytes(char **argv, char **out_buf, size_t *out_len)
{
	GSubprocess *proc;
	GBytes *gb = NULL;
	gconstpointer raw;
	gsize len = 0;

	*out_buf = NULL;
	*out_len = 0;
	proc = g_subprocess_newv((const char *const *)argv,
				 G_SUBPROCESS_FLAGS_STDOUT_PIPE |
				 G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
	if (!proc)
		return false;
	if (!g_subprocess_communicate(proc, NULL, NULL, &gb, NULL, NULL) ||
	    !g_subprocess_get_successful(proc) || !gb) {
		g_clear_pointer(&gb, g_bytes_unref);
		g_object_unref(proc);
		return false;
	}
	raw = g_bytes_get_data(gb, &len);
	if (raw && len > 0) {
		*out_buf = g_malloc(len + 1);
		memcpy(*out_buf, raw, len);
		(*out_buf)[len] = '\0';
		*out_len = (size_t)len;
	}
	g_bytes_unref(gb);
	g_object_unref(proc);
	return *out_buf != NULL;
}

/*
 * clip_fetch_worker - 后台抓取当前 Wayland 剪贴板载荷
 *
 * 优先级策略：先查 --list-types，同时存在 text/plain（或 UTF8_STRING）与
 * image/png 时优先按文本收录（部分富文本应用会附带渲染截图）；仅含图片时
 * 再抓取原始 image/png 字节流。完成后经 g_idle_add 移交主线程去重落盘。
 */
static gpointer clip_fetch_worker(gpointer data)
{
	struct clip_fetch_msg *m = data;
	char *bin = g_find_program_in_path("wl-paste");

	if (bin) {
		char *a_list[] = { bin, (char *)"--list-types", NULL };
		char *types = NULL;
		size_t tlen = 0;
		bool has_text = false;
		bool has_png = false;

		if (run_wl_paste_bytes(a_list, &types, &tlen)) {
			has_text = strstr(types, "text/plain") != NULL ||
				   strstr(types, "UTF8_STRING") != NULL;
			has_png = strstr(types, "image/png") != NULL;
			g_free(types);
		}
		if (has_text) {
			char *a_txt[] = { bin, (char *)"--no-newline", NULL };

			m->kind = MS_CLIP_TEXT;
			run_wl_paste_bytes(a_txt, &m->data, &m->len);
		} else if (has_png) {
			char *a_png[] = { bin, (char *)"-t",
					  (char *)"image/png", NULL };

			m->kind = MS_CLIP_IMAGE;
			run_wl_paste_bytes(a_png, &m->data, &m->len);
		}
		g_free(bin);
	}
	g_idle_add(on_clip_fetch_done, m);
	return NULL;
}

static gboolean on_clip_debounce_cb(gpointer data)
{
	struct panel_state *st = data;
	struct clip_fetch_msg *m;
	GThread *th;

	st->clip_debounce_id = 0;
	if (st->destroyed || st->clip_inflight)
		return G_SOURCE_REMOVE;
	st->clip_inflight = true;
	m = g_new0(struct clip_fetch_msg, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	m->guard = st->guard;
	th = g_thread_new("ms-clip-fetch", clip_fetch_worker, m);
	g_thread_unref(th);
	return G_SOURCE_REMOVE;
}

/*
 * on_clip_watch_io - 消费 wl-paste --watch 的非阻塞通知管道
 *
 * 一次复制常触发多条连续 selection offer，循环读空至 EAGAIN 后统一重置
 * 65ms 防抖定时器，避免短时启动多个 wl-paste 子进程抓取同一份数据。
 */
static gboolean on_clip_watch_io(gint fd, GIOCondition cond, gpointer data)
{
	struct panel_state *st = data;
	char buf[256];
	bool got_ev = false;

	if (st->destroyed || fd != st->clip_watch_fd)
		return G_SOURCE_REMOVE;
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n > 0) {
			got_ev = true;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n == 0 || (n < 0 && errno != EAGAIN &&
			       errno != EWOULDBLOCK)) {
			st->clip_watch_src = 0;
			close(st->clip_watch_fd);
			st->clip_watch_fd = -1;
			return G_SOURCE_REMOVE;
		}
		break;
	}
	if (got_ev) {
		if (st->clip_debounce_id)
			g_source_remove(st->clip_debounce_id);
		st->clip_debounce_id = g_timeout_add(PANEL_CLIP_DEBOUNCE_MS,
						     on_clip_debounce_cb, st);
	}
	if (cond & (G_IO_HUP | G_IO_ERR)) {
		st->clip_watch_src = 0;
		close(st->clip_watch_fd);
		st->clip_watch_fd = -1;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/*
 * start_clip_watcher - 拉起常驻 wl-paste --watch 监听子进程
 *
 * 让 wl-paste 每次剪贴板变化时仅向 stdout 管道输出 "1\n"（不直接吐出大块
 * 剪贴板数据），再由主线程防抖后按需拉取，兼顾实时性与极低管道开销。
 */
static void start_clip_watcher(struct panel_state *st)
{
	char *bin = g_find_program_in_path("wl-paste");
	char *argv[5];
	gint out_fd = -1;
	int flags;

	if (!bin)
		return;
	argv[0] = bin;
	argv[1] = (char *)"--watch";
	argv[2] = (char *)"printf";
	argv[3] = (char *)"1\\n";
	argv[4] = NULL;
	if (!g_spawn_async_with_pipes(NULL, argv, NULL,
				      G_SPAWN_STDERR_TO_DEV_NULL,
				      NULL, NULL, &st->clip_watch_pid,
				      NULL, &out_fd, NULL, NULL)) {
		g_free(bin);
		return;
	}
	g_free(bin);
	flags = fcntl(out_fd, F_GETFL, 0);
	if (flags >= 0)
		fcntl(out_fd, F_SETFL, flags | O_NONBLOCK);
	st->clip_watch_fd = out_fd;
	st->clip_watch_src = g_unix_fd_add(out_fd,
					   G_IO_IN | G_IO_HUP | G_IO_ERR,
					   on_clip_watch_io, st);
}

/* ---------- 3. 设备与分区：异步预热快照 + 一键打开/弹出 ---------- */

static void rebuild_dev_ui(struct panel_state *st);
static void start_dev_refresh_async(struct panel_state *st);
static void dismiss_panel(struct panel_state *st);

struct udisks_job {
	struct panel_guard	*guard;
	char			dev[96];
	bool			do_mount;
};

static gboolean on_udisks_done(gpointer data)
{
	struct udisks_job *j = data;
	struct panel_state *st = j->guard->st;

	if (g_atomic_int_get(&j->guard->alive) && st && !st->destroyed)
		start_dev_refresh_async(st);
	guard_unref(j->guard);
	g_free(j);
	return G_SOURCE_REMOVE;
}

static gpointer udisks_worker(gpointer data)
{
	struct udisks_job *j = data;
	char *bin = g_find_program_in_path("udisksctl");

	if (bin) {
		char *argv[] = {
			bin, (char *)(j->do_mount ? "mount" : "unmount"),
			(char *)"-b", j->dev, NULL
		};
		gint st = 0;

		g_spawn_sync(NULL, argv, NULL,
			     G_SPAWN_STDOUT_TO_DEV_NULL |
			     G_SPAWN_STDERR_TO_DEV_NULL,
			     NULL, NULL, NULL, NULL, &st, NULL);
		g_free(bin);
	}
	g_idle_add(on_udisks_done, j);
	return NULL;
}

static void on_dev_open_clicked(GtkButton *btn, gpointer data)
{
	const char *target = g_object_get_data(G_OBJECT(btn), "open-target");

	(void)data;
	open_uri_or_path(target);
}

static void launch_adb_kitty(const char *serial, const char *model)
{
	static const char script[] =
		"ser=\"$1\"; mod=\"$2\"; "
		"printf '\\033[1;36m==> Material Shell ADB (%s)\\033[0m\\n' "
		"\"${mod:-Android}\"; "
		"if ! command -v adb >/dev/null 2>&1; then "
		"printf '\\033[1;33m未检测到 adb 工具，请先安装：\\033[0m\\n"
		"  sudo dnf install android-tools\\n\\n'; "
		"exec \"${SHELL:-/bin/bash}\" -i; fi; "
		"adb start-server >/dev/null 2>&1 || true; "
		"adb devices -l; echo; "
		"if [ -n \"$ser\" ]; then "
		"export ANDROID_SERIAL=\"$ser\"; "
		"printf '\\033[1;32m已连接目标序列号: %s\\033[0m\\n' "
		"\"$ser\"; "
		"adb -s \"$ser\" shell || true; "
		"else adb shell || true; fi; "
		"echo; exec \"${SHELL:-/bin/bash}\" -i";
	char *term = g_find_program_in_path("kitty");
	char title[160];
	const char *m = (model && model[0] != '\0') ? model : "Android";
	const char *s = serial ? serial : "";
	char *argv[10];

	if (!term)
		return;
	snprintf(title, sizeof(title), "ADB · %s", m);
	argv[0] = term;
	argv[1] = (char *)"--title";
	argv[2] = title;
	argv[3] = (char *)"sh";
	argv[4] = (char *)"-c";
	argv[5] = (char *)script;
	argv[6] = (char *)"--";
	argv[7] = (char *)s;
	argv[8] = (char *)m;
	argv[9] = NULL;
	spawn_detached_argv(argv);
	g_free(term);
}

static void on_dev_adb_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	const char *serial = g_object_get_data(G_OBJECT(btn), "adb-serial");
	const char *model = g_object_get_data(G_OBJECT(btn), "adb-model");

	launch_adb_kitty(serial, model);
	if (st && !st->destroyed)
		dismiss_panel(st);
}

static void on_dev_mount_toggle(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	const char *dev = g_object_get_data(G_OBJECT(btn), "dev-path");
	bool do_mount = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn),
							  "do-mount")) != 0;
	struct udisks_job *j;
	GThread *th;

	if (!dev || !st || st->destroyed)
		return;
	j = g_new0(struct udisks_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	j->guard = st->guard;
	snprintf(j->dev, sizeof(j->dev), "%s", dev);
	j->do_mount = do_mount;
	th = g_thread_new("ms-udisks", udisks_worker, j);
	g_thread_unref(th);
}

static void on_dev_refresh_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	start_dev_refresh_async((struct panel_state *)data);
}

static const char *phone_state_label(enum ms_phone_conn_state st)
{
	switch (st) {
	case MS_CONN_MTP_READY:
		return ms_tr("已连接成功 · 文件传输", "Connected · MTP");
	case MS_CONN_ADB_READY:
		return ms_tr("已连接成功 · USB 调试", "Connected · ADB");
	case MS_CONN_ADB_UNAUTH:
		return ms_tr("已接入 · 待手机确认授权", "Pending Auth");
	case MS_CONN_USB_ONLY:
		return ms_tr("已接入 USB · 仅充电/未开传输",
			     "USB Connected · Charge Only");
	default:
		return ms_tr("已连接", "Connected");
	}
}

static const char *usb_kind_icon(enum ms_usb_dev_kind kind)
{
	switch (kind) {
	case MS_USB_PHONE:
		return "smartphone";
	case MS_USB_STORAGE:
		return "storage";
	default:
		return "usb";
	}
}

static GtkWidget *make_usb_card(struct panel_state *st,
				const struct ms_usb_dev_info *u)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(usb_kind_icon(u->kind), 14);
	GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *tl = gtk_label_new(u->product);
	GtkWidget *st_lbl = gtk_label_new(phone_state_label(u->conn_state));
	char sub[256];
	GtkWidget *sl;

	gtk_widget_add_css_class(card, "ms-panel-card");
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 36, 36);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_label_set_xalign(GTK_LABEL(tl), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(tl, TRUE);

	gtk_widget_add_css_class(st_lbl, "ms-badge");
	if (u->conn_state == MS_CONN_MTP_READY ||
	    u->conn_state == MS_CONN_ADB_READY ||
	    u->conn_state == MS_CONN_ACTIVE)
		gtk_widget_add_css_class(st_lbl, "ms-dev-badge-ok");
	else
		gtk_widget_add_css_class(st_lbl, "ms-dev-badge-warn");

	gtk_box_append(GTK_BOX(top), tl);
	gtk_box_append(GTK_BOX(top), st_lbl);

	if (u->vendor[0] != '\0' && u->vid[0] != '\0')
		snprintf(sub, sizeof(sub), "%s · USB %s:%s",
			 u->vendor, u->vid, u->pid);
	else if (u->vendor[0] != '\0')
		snprintf(sub, sizeof(sub), "%s", u->vendor);
	else if (u->vid[0] != '\0')
		snprintf(sub, sizeof(sub), "USB %s:%s", u->vid, u->pid);
	else
		snprintf(sub, sizeof(sub), "MTP / USB");

	sl = gtk_label_new(sub);
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(sl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(sl, "ms-tile-sub");

	gtk_widget_set_hexpand(mid, TRUE);
	gtk_widget_set_valign(mid, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(mid), top);
	gtk_box_append(GTK_BOX(mid), sl);

	gtk_box_append(GTK_BOX(card), badge);
	gtk_box_append(GTK_BOX(card), mid);

	if (u->kind == MS_USB_PHONE && u->conn_state != MS_CONN_USB_ONLY) {
		GtkWidget *ab = gtk_button_new();
		GtkWidget *arow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

		gtk_box_append(GTK_BOX(arow), make_micon("code", 11));
		gtk_box_append(GTK_BOX(arow), gtk_label_new("adb"));
		gtk_button_set_child(GTK_BUTTON(ab), arow);
		gtk_widget_add_css_class(ab, "ms-tonal");
		gtk_widget_set_valign(ab, GTK_ALIGN_CENTER);
		set_ptr(ab);
		g_object_set_data_full(G_OBJECT(ab), "adb-serial",
				       g_strdup(u->serial), g_free);
		g_object_set_data_full(G_OBJECT(ab), "adb-model",
				       g_strdup(u->product), g_free);
		g_signal_connect(ab, "clicked",
				 G_CALLBACK(on_dev_adb_clicked), st);
		gtk_box_append(GTK_BOX(card), ab);
	} else if (u->mount_uri[0] != '\0') {
		GtkWidget *ob = gtk_button_new();
		GtkWidget *orow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

		gtk_box_append(GTK_BOX(orow), make_micon("folder_open", 11));
		gtk_box_append(GTK_BOX(orow),
			       gtk_label_new(ms_tr("打开", "Open")));
		gtk_button_set_child(GTK_BUTTON(ob), orow);
		gtk_widget_add_css_class(ob, "ms-tonal");
		gtk_widget_set_valign(ob, GTK_ALIGN_CENTER);
		set_ptr(ob);
		g_object_set_data_full(G_OBJECT(ob), "open-target",
				       g_strdup(u->mount_uri), g_free);
		g_signal_connect(ob, "clicked",
				 G_CALLBACK(on_dev_open_clicked), st);
		gtk_box_append(GTK_BOX(card), ob);
	}
	return card;
}

static GtkWidget *make_part_card(struct panel_state *st,
				 const struct ms_part_info *p)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(p->removable ? "usb" : "storage", 13);
	GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	const char *title = p->label[0] != '\0' ? p->label :
			    (p->mounted ? p->mountpoint : p->dev_path);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl;
	char sub[320];
	char s_used[32];
	char s_tot[32];
	char cap_line[384];

	gtk_widget_add_css_class(card, "ms-panel-card");
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 34, 34);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 34, 34);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_label_set_xalign(GTK_LABEL(tl), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);

	snprintf(sub, sizeof(sub), "%s%s%s · %s",
		 p->disk_model[0] != '\0' ? p->disk_model : p->dev_path,
		 p->fstype[0] != '\0' ? " · " : "",
		 p->fstype, p->dev_path);
	sl = gtk_label_new(sub);
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(sl), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(sl, "ms-tile-sub");

	gtk_widget_set_hexpand(mid, TRUE);
	gtk_widget_set_valign(mid, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(mid), tl);
	gtk_box_append(GTK_BOX(mid), sl);

	gtk_widget_set_valign(acts, GTK_ALIGN_CENTER);
	if (p->mounted) {
		GtkWidget *ob = gtk_button_new();

		gtk_button_set_child(GTK_BUTTON(ob),
				     make_micon("folder_open", 12));
		gtk_widget_add_css_class(ob, "ms-panel-mini-btn");
		set_ptr(ob);
		g_object_set_data_full(G_OBJECT(ob), "open-target",
				       g_strdup(p->mountpoint), g_free);
		g_signal_connect(ob, "clicked",
				 G_CALLBACK(on_dev_open_clicked), st);
		gtk_box_append(GTK_BOX(acts), ob);
	}
	if (p->removable) {
		GtkWidget *eb = gtk_button_new();

		gtk_button_set_child(GTK_BUTTON(eb), make_micon("eject", 12));
		gtk_widget_add_css_class(eb, "ms-panel-mini-btn");
		set_ptr(eb);
		g_object_set_data_full(G_OBJECT(eb), "dev-path",
				       g_strdup(p->dev_path), g_free);
		g_object_set_data(G_OBJECT(eb), "do-mount",
				  GINT_TO_POINTER(p->mounted ? 0 : 1));
		g_signal_connect(eb, "clicked",
				 G_CALLBACK(on_dev_mount_toggle), st);
		gtk_box_append(GTK_BOX(acts), eb);
	}

	gtk_box_append(GTK_BOX(top), badge);
	gtk_box_append(GTK_BOX(top), mid);
	gtk_box_append(GTK_BOX(top), acts);
	gtk_box_append(GTK_BOX(card), top);

	ms_dev_format_bytes(p->size_bytes, s_tot, sizeof(s_tot));
	if (p->mounted && p->use_pct >= 0) {
		GtkWidget *pb = gtk_progress_bar_new();
		GtkWidget *cl;

		ms_dev_format_bytes(p->used_bytes, s_used, sizeof(s_used));
		snprintf(cap_line, sizeof(cap_line),
			 "%s  ·  %s / %s (%d%%)",
			 p->mountpoint, s_used, s_tot, p->use_pct);
		gtk_progress_bar_set_fraction(
			GTK_PROGRESS_BAR(pb),
			(double)p->use_pct / 100.0);
		gtk_widget_add_css_class(pb, "ms-dev-bar");
		cl = gtk_label_new(cap_line);
		gtk_label_set_xalign(GTK_LABEL(cl), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(cl), PANGO_ELLIPSIZE_MIDDLE);
		gtk_widget_add_css_class(cl, "ms-tile-sub");
		gtk_box_append(GTK_BOX(card), pb);
		gtk_box_append(GTK_BOX(card), cl);
	} else {
		GtkWidget *cl;

		snprintf(cap_line, sizeof(cap_line), "%s · %s",
			 p->mounted ? p->mountpoint :
				      ms_tr("未挂载", "Unmounted"),
			 s_tot);
		cl = gtk_label_new(cap_line);
		gtk_label_set_xalign(GTK_LABEL(cl), 0.0f);
		gtk_widget_add_css_class(cl, "ms-tile-sub");
		gtk_box_append(GTK_BOX(card), cl);
	}
	return card;
}

static void append_dev_section_title(GtkWidget *box, const char *title)
{
	GtkWidget *lbl = gtk_label_new(title);

	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
	gtk_widget_add_css_class(lbl, "ms-group-title");
	gtk_box_append(GTK_BOX(box), lbl);
}

static void rebuild_dev_ui(struct panel_state *st)
{
	char sum[96];
	size_t i;
	size_t phone_cnt = 0;
	size_t other_usb_cnt = 0;

	if (!st || st->destroyed || !st->dev_list)
		return;
	st->dev_dirty = false;
	clear_box_children(st->dev_list);

	for (i = 0; i < st->dev.usb_count; ++i) {
		if (st->dev.usb[i].kind == MS_USB_PHONE)
			++phone_cnt;
		else
			++other_usb_cnt;
	}

	snprintf(sum, sizeof(sum),
		 ms_i18n_is_en() ? "%zu phones · %zu partitions · %zu USB" :
				   "%zu 台手机 · %zu 个分区 · %zu 个外设",
		 phone_cnt, st->dev.part_count, other_usb_cnt);
	gtk_label_set_text(GTK_LABEL(st->dev_summary), sum);

	/* 1. 手机与移动设备（含 Android USB 型号与连接状态） */
	append_dev_section_title(st->dev_list,
				 ms_tr("手机与移动设备", "Phones & Mobile"));
	if (phone_cnt == 0) {
		GtkWidget *hint = gtk_label_new(ms_tr(
			"暂未检测到手机（接入 Android USB 后自动识别型号）",
			"No phone connected (plug in via USB to detect)"));

		gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
		gtk_widget_add_css_class(hint, "ms-panel-hint");
		gtk_box_append(GTK_BOX(st->dev_list), hint);
	} else {
		for (i = 0; i < st->dev.usb_count; ++i) {
			if (st->dev.usb[i].kind == MS_USB_PHONE)
				gtk_box_append(GTK_BOX(st->dev_list),
					       make_usb_card(st,
							     &st->dev.usb[i]));
		}
	}

	/* 2. 计算机全部磁盘分区 */
	append_dev_section_title(st->dev_list,
				 ms_tr("磁盘与分区", "Disks & Partitions"));
	if (st->dev.part_count == 0) {
		gtk_box_append(GTK_BOX(st->dev_list), make_empty_card(
			"storage",
			ms_tr("正在读取分区信息", "Reading Partitions"),
			ms_tr("稍候片刻即可展示全部磁盘分区",
			      "Disk partitions will appear shortly")));
	} else {
		for (i = 0; i < st->dev.part_count; ++i)
			gtk_box_append(GTK_BOX(st->dev_list),
				       make_part_card(st, &st->dev.parts[i]));
	}

	/* 3. 其余已连接 USB 外设 */
	if (other_usb_cnt > 0) {
		append_dev_section_title(st->dev_list,
					 ms_tr("已连接 USB 外设",
					       "USB Peripherals"));
		for (i = 0; i < st->dev.usb_count; ++i) {
			if (st->dev.usb[i].kind != MS_USB_PHONE)
				gtk_box_append(GTK_BOX(st->dev_list),
					       make_usb_card(st,
							     &st->dev.usb[i]));
		}
	}
}

struct dev_probe_msg {
	struct panel_guard	*guard;
	struct ms_dev_snapshot	snap;
};

static uint64_t hash_str_mix(uint64_t h, const char *s)
{
	const unsigned char *p = (const unsigned char *)(s ? s : "");

	while (*p) {
		h ^= (uint64_t)(*p++);
		h *= 1099511628211ULL;
	}
	h ^= 0xffU;
	h *= 1099511628211ULL;
	return h;
}

/*
 * dev_snapshot_sig - 计算设备与分区快照的 64 位 FNV-1a 结构指纹
 *
 * 用于 3s 定时轮询前后比对：已用容量按 MiB（>> 20）取粗粒度，忽略微小
 * 字节抖动；仅当设备列表、挂载状态或容量百分比实质变化时才重建 GTK 卡片。
 */
static uint64_t dev_snapshot_sig(const struct ms_dev_snapshot *snap)
{
	uint64_t h = 1469598103934665603ULL;
	size_t i;

	if (!snap)
		return h;
	for (i = 0; i < snap->usb_count; ++i) {
		const struct ms_usb_dev_info *u = &snap->usb[i];

		h = hash_str_mix(h, u->bus_id);
		h = hash_str_mix(h, u->vid);
		h = hash_str_mix(h, u->pid);
		h = hash_str_mix(h, u->product);
		h = hash_str_mix(h, u->mount_uri);
		h ^= (uint64_t)u->kind * 31ULL + (uint64_t)u->conn_state;
		h *= 1099511628211ULL;
	}
	for (i = 0; i < snap->part_count; ++i) {
		const struct ms_part_info *p = &snap->parts[i];

		h = hash_str_mix(h, p->dev_path);
		h = hash_str_mix(h, p->mountpoint);
		h = hash_str_mix(h, p->label);
		h ^= (uint64_t)(p->mounted ? 1U : 0U) ^
		     ((uint64_t)(p->use_pct + 2) << 8) ^
		     (p->used_bytes >> 20);
		h *= 1099511628211ULL;
	}
	return h;
}

static gboolean on_dev_refresh_done(gpointer data)
{
	struct dev_probe_msg *m = data;
	struct panel_state *st = m->guard->st;

	if (g_atomic_int_get(&m->guard->alive) && st && !st->destroyed) {
		uint64_t nsig = dev_snapshot_sig(&m->snap);
		bool changed = (nsig != st->dev_sig) ||
			       (st->dev.part_count == 0 &&
				m->snap.part_count > 0);

		st->dev_inflight = false;
		st->dev_last_probe_us = g_get_monotonic_time();
		if (changed) {
			/* 移交快照内部数组所有权给主状态，置零原结构防重释 */
			st->dev_sig = nsig;
			ms_dev_snapshot_destroy(&st->dev);
			st->dev = m->snap;
			memset(&m->snap, 0, sizeof(m->snap));
			if (st->win && gtk_widget_get_visible(st->win) &&
			    st->active_tab == MS_PANEL_TAB_DEVICES)
				rebuild_dev_ui(st);
			else
				st->dev_dirty = true;
		}
	}
	ms_dev_snapshot_destroy(&m->snap);
	guard_unref(m->guard);
	g_free(m);
	return G_SOURCE_REMOVE;
}

static gpointer dev_refresh_worker(gpointer data)
{
	struct dev_probe_msg *m = data;

	ms_dev_snapshot_init(&m->snap);
	ms_dev_snapshot_collect(&m->snap);
	g_idle_add(on_dev_refresh_done, m);
	return NULL;
}

static void start_dev_refresh_async(struct panel_state *st)
{
	struct dev_probe_msg *m;
	GThread *th;

	if (!st || st->destroyed || st->dev_inflight)
		return;
	st->dev_inflight = true;
	m = g_new0(struct dev_probe_msg, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	m->guard = st->guard;
	th = g_thread_new("ms-dev-probe", dev_refresh_worker, m);
	g_thread_unref(th);
}

static gboolean on_dev_poll_tick(gpointer data)
{
	struct panel_state *st = data;

	if (st->destroyed || !st->win || !gtk_widget_get_visible(st->win) ||
	    st->active_tab != MS_PANEL_TAB_DEVICES) {
		st->dev_poll_id = 0;
		return G_SOURCE_REMOVE;
	}
	start_dev_refresh_async(st);
	return G_SOURCE_CONTINUE;
}

/* ---------- 4. 统一抽屉切换、隐藏与窗口装配 ---------- */

static void sync_dev_poll_timer(struct panel_state *st)
{
	bool need = !st->destroyed && st->win &&
		    gtk_widget_get_visible(st->win) &&
		    st->active_tab == MS_PANEL_TAB_DEVICES;

	if (need && st->dev_poll_id == 0) {
		st->dev_poll_id = g_timeout_add_seconds(
			PANEL_DEV_POLL_SEC, on_dev_poll_tick, st);
	} else if (!need && st->dev_poll_id != 0) {
		g_source_remove(st->dev_poll_id);
		st->dev_poll_id = 0;
	}
}

static void select_panel_tab(struct panel_state *st, enum ms_panel_tab tab)
{
	int i;

	st->active_tab = tab;
	for (i = 0; i < 3; ++i) {
		if (!st->tab_btns[i])
			continue;
		if (i == (int)tab)
			gtk_widget_add_css_class(st->tab_btns[i], "active");
		else
			gtk_widget_remove_css_class(st->tab_btns[i], "active");
	}
	if (st->stack)
		gtk_stack_set_visible_child_name(GTK_STACK(st->stack),
						 tab_name_str(tab));

	if (tab == MS_PANEL_TAB_NOTIF) {
		if (st->notif_dirty)
			rebuild_notif_ui(st);
		if (!st->dbus_mon || g_dbus_connection_is_closed(st->dbus_mon))
			start_dbus_notif_monitor(st);
		start_mako_sync_async(st, !st->mako_seeded);
	} else if (tab == MS_PANEL_TAB_CLIP && st->clip_dirty) {
		rebuild_clip_ui(st);
	} else if (tab == MS_PANEL_TAB_DEVICES) {
		int64_t now_us = g_get_monotonic_time();

		if (st->dev_dirty)
			rebuild_dev_ui(st);
		if (st->dev.part_count == 0 ||
		    now_us - st->dev_last_probe_us >= PANEL_DEV_MIN_GAP_US)
			start_dev_refresh_async(st);
	}
	sync_dev_poll_timer(st);
}

static void dismiss_panel(struct panel_state *st)
{
	if (!st || !st->win)
		return;
	close_img_viewer(st);
	if (st->dev_poll_id) {
		g_source_remove(st->dev_poll_id);
		st->dev_poll_id = 0;
	}
	if (st->daemon_mode) {
		gtk_widget_set_visible(st->win, FALSE);
		if (st->clip_list) {
			clear_box_children(st->clip_list);
			st->clip_dirty = true;
		}
		if (st->clip_thumb_cache)
			g_hash_table_remove_all(st->clip_thumb_cache);
	} else {
		gtk_window_close(GTK_WINDOW(st->win));
	}
	if (st->clip_tex_cache)
		g_hash_table_remove_all(st->clip_tex_cache);
	ms_trim_heap();
}

static void apply_panel_adaptive_size(struct panel_state *st)
{
	int pw = PANEL_WIDTH;
	int ph = PANEL_HEIGHT;
	int mon_w = 0;
	int mon_h = 0;

	if (!st || !st->root)
		return;
	if (ms_ui_monitor_logical_size(st->win, &mon_w, &mon_h)) {
		int avail_w = mon_w - st->cfg.margin_side - 16;
		int avail_h = mon_h - (st->cfg.bar_height +
				       st->cfg.margin_top + 10) - 24;

		if (avail_w > 0 && pw > avail_w)
			pw = avail_w < 300 ? 300 : avail_w;
		if (avail_h > 0 && ph > avail_h)
			ph = avail_h < 280 ? 280 : avail_h;
	}
	gtk_widget_set_size_request(st->root, pw, ph);
}

static void present_panel(struct panel_state *st, enum ms_panel_tab tab)
{
	if (!st || !st->win || st->destroyed)
		return;
	if (gtk_layer_is_supported()) {
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 10);
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_LEFT,
				     st->cfg.margin_side);
	}
	apply_panel_adaptive_size(st);
	select_panel_tab(st, tab);
	gtk_widget_set_visible(st->win, TRUE);
	gtk_window_present(GTK_WINDOW(st->win));
	sync_dev_poll_timer(st);
}

static void on_tab_btn_clicked(GtkButton *btn, gpointer data)
{
	struct panel_state *st = data;
	int tab = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "tab-id"));

	if (tab >= 0 && tab <= 2)
		select_panel_tab(st, (enum ms_panel_tab)tab);
}

static void on_panel_close_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	dismiss_panel((struct panel_state *)data);
}

static gboolean on_panel_close_req(GtkWindow *win, gpointer data)
{
	(void)win;
	dismiss_panel((struct panel_state *)data);
	return TRUE;
}

static gboolean on_panel_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
				     guint keycode, GdkModifierType state,
				     gpointer data)
{
	struct panel_state *st = data;

	(void)ctrl;
	(void)keycode;
	(void)state;
	if (keyval == GDK_KEY_Escape) {
		dismiss_panel(st);
		return TRUE;
	}
	return FALSE;
}

static GtkWidget *build_notif_tab(struct panel_state *st)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *clr = gtk_button_new();
	GtkWidget *clr_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *scr = gtk_scrolled_window_new();

	st->notif_summary = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->notif_summary), 0.0f);
	gtk_widget_set_hexpand(st->notif_summary, TRUE);
	gtk_widget_add_css_class(st->notif_summary, "ms-muted");

	st->dnd_btn = gtk_button_new();
	gtk_widget_add_css_class(st->dnd_btn, "ms-panel-pill-btn");
	set_ptr(st->dnd_btn);
	update_dnd_button_style(st);
	g_signal_connect(st->dnd_btn, "clicked",
			 G_CALLBACK(on_dnd_clicked), st);

	gtk_box_append(GTK_BOX(clr_row), make_micon("delete_sweep", 12));
	gtk_box_append(GTK_BOX(clr_row),
		       gtk_label_new(ms_tr("清空", "Clear")));
	gtk_button_set_child(GTK_BUTTON(clr), clr_row);
	gtk_widget_add_css_class(clr, "ms-panel-pill-btn");
	set_ptr(clr);
	g_signal_connect(clr, "clicked", G_CALLBACK(on_notif_clear_all), st);

	gtk_box_append(GTK_BOX(bar), st->notif_summary);
	gtk_box_append(GTK_BOX(bar), st->dnd_btn);
	gtk_box_append(GTK_BOX(bar), clr);

	st->notif_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr),
				      st->notif_list);

	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), scr);
	return page;
}

static GtkWidget *build_clip_tab(struct panel_state *st)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *srow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *clr = gtk_button_new();
	GtkWidget *clr_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *scr = gtk_scrolled_window_new();

	st->clip_search = gtk_entry_new();
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->clip_search),
		ms_tr("搜索剪贴板历史...", "Search clipboard history..."));
	gtk_widget_set_hexpand(st->clip_search, TRUE);
	g_signal_connect(st->clip_search, "changed",
			 G_CALLBACK(on_clip_search_changed), st);
	gtk_box_append(GTK_BOX(srow), st->clip_search);

	st->clip_summary = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->clip_summary), 0.0f);
	gtk_widget_set_hexpand(st->clip_summary, TRUE);
	gtk_widget_add_css_class(st->clip_summary, "ms-muted");

	gtk_box_append(GTK_BOX(clr_row), make_micon("delete_sweep", 12));
	gtk_box_append(GTK_BOX(clr_row),
		       gtk_label_new(ms_tr("清空未置顶", "Clear")));
	gtk_button_set_child(GTK_BUTTON(clr), clr_row);
	gtk_widget_add_css_class(clr, "ms-panel-pill-btn");
	set_ptr(clr);
	g_signal_connect(clr, "clicked", G_CALLBACK(on_clip_clear_clicked), st);

	gtk_box_append(GTK_BOX(bar), st->clip_summary);
	gtk_box_append(GTK_BOX(bar), clr);

	st->clip_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), st->clip_list);

	gtk_box_append(GTK_BOX(page), srow);
	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), scr);
	return page;
}

static GtkWidget *build_dev_tab(struct panel_state *st)
{
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *ref = gtk_button_new();
	GtkWidget *ref_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *scr = gtk_scrolled_window_new();

	st->dev_summary = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->dev_summary), 0.0f);
	gtk_widget_set_hexpand(st->dev_summary, TRUE);
	gtk_widget_add_css_class(st->dev_summary, "ms-muted");

	gtk_box_append(GTK_BOX(ref_row), make_micon("refresh", 12));
	gtk_box_append(GTK_BOX(ref_row),
		       gtk_label_new(ms_tr("刷新", "Refresh")));
	gtk_button_set_child(GTK_BUTTON(ref), ref_row);
	gtk_widget_add_css_class(ref, "ms-panel-pill-btn");
	set_ptr(ref);
	g_signal_connect(ref, "clicked",
			 G_CALLBACK(on_dev_refresh_clicked), st);

	gtk_box_append(GTK_BOX(bar), st->dev_summary);
	gtk_box_append(GTK_BOX(bar), ref);

	st->dev_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), st->dev_list);

	gtk_box_append(GTK_BOX(page), bar);
	gtk_box_append(GTK_BOX(page), scr);
	return page;
}

static GtkWidget *build_panel_header(struct panel_state *st)
{
	static const char *const icons[3] = {
		"notifications", "content_paste", "devices"
	};
	const char *labels[3];
	GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *tabs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *close_btn = gtk_button_new();
	int i;

	labels[0] = ms_tr("通知中心", "Notifications");
	labels[1] = ms_tr("剪贴板", "Clipboard");
	labels[2] = ms_tr("设备", "Devices");

	gtk_widget_add_css_class(tabs, "ms-panel-tabs");
	gtk_widget_set_hexpand(tabs, TRUE);
	for (i = 0; i < 3; ++i) {
		GtkWidget *b = gtk_button_new();
		GtkWidget *in = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);

		gtk_widget_set_halign(in, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(in), make_micon(icons[i], 12));
		gtk_box_append(GTK_BOX(in), gtk_label_new(labels[i]));
		gtk_button_set_child(GTK_BUTTON(b), in);
		gtk_widget_add_css_class(b, "ms-panel-tab");
		gtk_widget_set_hexpand(b, TRUE);
		set_ptr(b);
		g_object_set_data(G_OBJECT(b), "tab-id", GINT_TO_POINTER(i));
		g_signal_connect(b, "clicked",
				 G_CALLBACK(on_tab_btn_clicked), st);
		gtk_box_append(GTK_BOX(tabs), b);
		st->tab_btns[i] = b;
	}

	gtk_button_set_child(GTK_BUTTON(close_btn), make_micon("close", 13));
	gtk_widget_add_css_class(close_btn, "ms-win-btn");
	gtk_widget_add_css_class(close_btn, "ms-win-close");
	set_ptr(close_btn);
	g_signal_connect(close_btn, "clicked",
			 G_CALLBACK(on_panel_close_clicked), st);

	gtk_box_append(GTK_BOX(hdr), tabs);
	gtk_box_append(GTK_BOX(hdr), close_btn);
	return hdr;
}

/*
 * on_panel_destroy - 按严格依赖逆序回收全部资源与后台通道
 *
 * 销毁顺序不可随意调整：
 *   1. 先原子置 guard->alive = 0 并清 st 指针，阻断在途异步线程回写；
 *   2. 取消所有 GSource 定时器/IO 源，并在销毁前同步刷盘未落盘的防抖队列；
 *   3. 终止 wl-paste 子进程、注销 D-Bus 过滤器并关闭独立监控连接；
 *   4. 最后销毁灯箱窗口、纹理缓存、内存存储与守卫引用计数。
 */
static void on_panel_destroy(GtkWidget *w, gpointer data)
{
	struct panel_state *st = data;

	(void)w;
	st->destroyed = true;
	if (st->guard) {
		g_atomic_int_set(&st->guard->alive, 0);
		st->guard->st = NULL;
	}
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->sig_usr2) {
		g_source_remove(st->sig_usr2);
		st->sig_usr2 = 0;
	}
	if (st->notif_save_id) {
		g_source_remove(st->notif_save_id);
		st->notif_save_id = 0;
		ms_notif_store_save(&st->notif);
	}
	if (st->clip_save_id) {
		g_source_remove(st->clip_save_id);
		st->clip_save_id = 0;
		ms_clip_store_save(&st->clip);
	}
	if (st->clip_debounce_id) {
		g_source_remove(st->clip_debounce_id);
		st->clip_debounce_id = 0;
	}
	if (st->dev_poll_id) {
		g_source_remove(st->dev_poll_id);
		st->dev_poll_id = 0;
	}
	if (st->dev_boot_id) {
		g_source_remove(st->dev_boot_id);
		st->dev_boot_id = 0;
	}
	if (st->clip_watch_src) {
		g_source_remove(st->clip_watch_src);
		st->clip_watch_src = 0;
	}
	if (st->clip_watch_fd >= 0) {
		close(st->clip_watch_fd);
		st->clip_watch_fd = -1;
	}
	if (st->clip_watch_pid > 0) {
		kill(st->clip_watch_pid, SIGTERM);
		g_spawn_close_pid(st->clip_watch_pid);
		st->clip_watch_pid = 0;
	}
	if (st->dbus_retry_id) {
		g_source_remove(st->dbus_retry_id);
		st->dbus_retry_id = 0;
	}
	close_dbus_notif_monitor(st);
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->css));
		g_clear_object(&st->css);
	}
	if (st->img_win) {
		GtkWidget *iw = st->img_win;

		st->img_win = NULL;
		st->img_pic = NULL;
		st->img_meta = NULL;
		gtk_window_destroy(GTK_WINDOW(iw));
	}
	g_clear_pointer(&st->clip_tex_cache, g_hash_table_destroy);
	g_clear_pointer(&st->clip_thumb_cache, g_hash_table_destroy);
	ms_notif_store_destroy(&st->notif);
	ms_clip_store_destroy(&st->clip);
	ms_dev_snapshot_destroy(&st->dev);
	guard_unref(st->guard);
	st->guard = NULL;
}

static void init_panel_window(GtkApplication *app, struct panel_state *st)
{
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkEventController *key = gtk_event_controller_key_new();

	st->clip_watch_fd = -1;
	st->clip_tex_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
						   g_free, g_object_unref);
	st->clip_thumb_cache = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, clip_thumb_entry_free);
	st->guard = g_new0(struct panel_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	st->guard->st = st;

	ms_notif_store_init(&st->notif);
	ms_clip_store_init(&st->clip);
	ms_dev_snapshot_init(&st->dev);
	ms_notif_store_load(&st->notif);
	ms_clip_store_load(&st->clip);

	if (!st->daemon_mode) {
		st->css = gtk_css_provider_new();
		gtk_style_context_add_provider_for_display(
			gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
			GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	}

	st->win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(st->win), "Material Shell 快捷中心");
	gtk_window_set_decorated(GTK_WINDOW(st->win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(st->win), FALSE);
	gtk_widget_add_css_class(st->win, "ms-window");
	gtk_widget_add_css_class(st->win, "ms-cal-window");

	if (gtk_layer_is_supported()) {
		gtk_layer_init_for_window(GTK_WINDOW(st->win));
		gtk_layer_set_layer(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_LAYER_OVERLAY);
		gtk_layer_set_namespace(GTK_WINDOW(st->win),
					"material-shell-panel");
		gtk_layer_set_anchor(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 10);
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_LEFT,
				     st->cfg.margin_side);
		gtk_layer_set_keyboard_mode(
			GTK_WINDOW(st->win),
			GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
	}

	g_signal_connect(key, "key-pressed",
			 G_CALLBACK(on_panel_key_pressed), st);
	gtk_widget_add_controller(st->win, key);
	g_signal_connect(st->win, "destroy", G_CALLBACK(on_panel_destroy), st);
	if (st->daemon_mode)
		g_signal_connect(st->win, "close-request",
				 G_CALLBACK(on_panel_close_req), st);

	st->root = root;
	gtk_widget_add_css_class(root, "ms-panel-root");
	apply_panel_adaptive_size(st);

	st->stack = gtk_stack_new();
	/* Cairo 渲染下关闭双页离屏混叠过渡，标签切换 0ms 瞬切零掉帧 */
	gtk_stack_set_transition_type(GTK_STACK(st->stack),
				      GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_widget_set_vexpand(st->stack, TRUE);
	gtk_stack_add_named(GTK_STACK(st->stack), build_notif_tab(st), "notif");
	gtk_stack_add_named(GTK_STACK(st->stack), build_clip_tab(st), "clip");
	gtk_stack_add_named(GTK_STACK(st->stack), build_dev_tab(st), "devices");

	gtk_box_append(GTK_BOX(root), build_panel_header(st));
	gtk_box_append(GTK_BOX(root), st->stack);
	gtk_window_set_child(GTK_WINDOW(st->win), root);

	if (st->daemon_mode) {
		/*
		 * 守护冷启动仅保活剪贴板与通知后台监听，延后三页卡片与缩略图
		 * 渲染至首次点击展开时按需构建，节省约 18 MiB 常驻内存。
		 */
		st->notif_dirty = true;
		st->clip_dirty = true;
		st->dev_dirty = true;
		start_mako_sync_async(st, true);
		start_dbus_notif_monitor(st);
		start_clip_watcher(st);
		gtk_widget_set_visible(st->win, FALSE);
	} else {
		rebuild_notif_ui(st);
		rebuild_clip_ui(st);
		rebuild_dev_ui(st);
		select_panel_tab(st, st->active_tab);
		start_mako_sync_async(st, true);
		start_dbus_notif_monitor(st);
		start_clip_watcher(st);
		start_dev_refresh_async(st);
		present_panel(st, st->active_tab);
	}
}

static void on_panel_activate(GtkApplication *app, gpointer data)
{
	init_panel_window(app, data);
}

static const char *tab_ipc_cmd(enum ms_panel_tab tab)
{
	switch (tab) {
	case MS_PANEL_TAB_CLIP:
		return "panel:clip";
	case MS_PANEL_TAB_DEVICES:
		return "panel:dev";
	default:
		return "panel:notif";
	}
}

bool ms_panel_try_toggle_daemon(enum ms_panel_tab tab)
{
	return ms_shell_ipc_send(tab_ipc_cmd(tab));
}

int ms_panel_toggle(const struct ms_config *cfg, const struct ms_palette *pal,
		    enum ms_panel_tab tab)
{
	struct panel_state *st;
	GtkApplication *app;
	int status;

	if (ms_panel_try_toggle_daemon(tab))
		return 0;
	if (!cfg || !pal)
		return 1;

	st = g_new0(struct panel_state, 1);
	st->cfg = *cfg;
	st->pal = *pal;
	st->active_tab = tab;
	app = gtk_application_new(PANEL_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_panel_activate), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	g_object_unref(app);
	g_free(st);
	return status;
}

struct ms_panel_handle {
	struct panel_state	*st;
};

struct ms_panel_handle *ms_panel_attach(GtkApplication *app,
					const struct ms_config *cfg,
					const struct ms_palette *pal)
{
	struct ms_panel_handle *h;

	if (!app || !cfg || !pal)
		return NULL;
	h = g_new0(struct ms_panel_handle, 1);
	h->st = g_new0(struct panel_state, 1);
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	h->st->daemon_mode = true;
	h->st->active_tab = MS_PANEL_TAB_NOTIF;
	init_panel_window(app, h->st);
	return h;
}

void ms_panel_daemon_toggle(struct ms_panel_handle *h, enum ms_panel_tab tab)
{
	if (!h || !h->st || !h->st->win || h->st->destroyed)
		return;
	if (gtk_widget_get_visible(h->st->win)) {
		if (h->st->active_tab == tab)
			dismiss_panel(h->st);
		else
			select_panel_tab(h->st, tab);
	} else {
		present_panel(h->st, tab);
	}
}

void ms_panel_daemon_hide(struct ms_panel_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->destroyed)
		return;
	if (gtk_widget_get_visible(h->st->win))
		dismiss_panel(h->st);
}

bool ms_panel_daemon_visible(const struct ms_panel_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->destroyed)
		return false;
	return gtk_widget_get_visible(h->st->win);
}

void ms_panel_daemon_reload(struct ms_panel_handle *h,
			    const struct ms_config *cfg,
			    const struct ms_palette *pal)
{
	if (!h || !h->st || h->st->destroyed || !cfg || !pal)
		return;
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	if (h->st->win && gtk_layer_is_supported()) {
		gtk_layer_set_margin(GTK_WINDOW(h->st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     h->st->cfg.bar_height +
				     h->st->cfg.margin_top + 10);
		gtk_layer_set_margin(GTK_WINDOW(h->st->win),
				     GTK_LAYER_SHELL_EDGE_LEFT,
				     h->st->cfg.margin_side);
	}
	update_dnd_button_style(h->st);
	rebuild_notif_ui(h->st);
	rebuild_clip_ui(h->st);
	rebuild_dev_ui(h->st);
}

void ms_panel_detach(struct ms_panel_handle *h)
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
