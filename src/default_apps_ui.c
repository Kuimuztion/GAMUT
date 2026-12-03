/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * default_apps_ui.c - 设置中心「默认应用」GTK4 页面与原生文件选择器集成
 *
 * 架构要点：
 *   - 首次进入页面时在后台线程一次性扫描 7 大类默认应用，通过原子引用计数
 *     (refcnt) 与 GCancellable 防止窗口提前关闭导致的悬空异步回调。
 *   - 下拉菜单末尾提供“其他...”选项：优先调用 XDG Desktop Portal FileChooser
 *     (遵循当前默认文件管理器 Dolphin/Nautilus)，失败时回退 GTK 对话框。
 */
#include <errno.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "default_apps.h"
#include "default_apps_ui.h"
#include "i18n.h"
#include "icons.h"
#include "thumbs.h"

#define DEFAPP_ICON_PX	22	/* 下拉选项行内图标固定像素尺寸（px） */

/* 下拉列表条目类型：真实应用 / 探测中占位符 / 末尾自定义“其他...”触发项 */
enum dd_item_kind {
	DD_ITEM_APP		= 0,
	DD_ITEM_PLACEHOLDER	= 1,
	DD_ITEM_OTHER		= 2,
};

/* 绑定到下拉列表模型中的单行展示数据（带优先圆形图标缓存与系统图标兜底） */
struct dd_item_info {
	enum dd_item_kind	kind;
	char			desktop_id[MS_ICON_ID_MAX];
	char			name[MS_ICON_NAME_MAX];
	char			icon_str[MS_PATH_MAX];
	char			fallback_icon[64];
};

struct defapp_ui_state;

/*
 * struct defapp_cat_row - 单个默认应用分类行的下拉控件与防抖恢复状态
 * @prev_idx:        最近一次有效应用的下拉下标；用户点“其他...”后用其恢复选中
 * @restore_idle_id: 选中“其他...”后延后一帧恢复 prev_idx，保证可反复点击“其他”
 * @syncing:         程序化重建下拉模型期间置 true，抑制 notify::selected 回调
 * @picker_busy:     当前分类已有文件选择器开启时防连点重入
 */
struct defapp_cat_row {
	struct defapp_ui_state	*st;
	enum ms_defapp_cat	cat;
	GtkWidget		*dd;
	struct ms_defapp_list	list;
	guint			prev_idx;
	guint			restore_idle_id;
	bool			syncing;
	bool			picker_busy;
};

/* 活跃中的 XDG Portal DBus 文件选择会话状态，用于取消或销毁时退订信号 */
struct portal_pick_ctx {
	enum ms_defapp_cat	cat;
	GDBusConnection		*bus;
	guint			sub_id;
	char			*req_path;
};

struct pick_async_req {
	struct defapp_ui_state	*st;
	enum ms_defapp_cat	cat;
};

struct defapp_ui_state {
	gint			refcnt;
	bool			destroyed;
	bool			loaded;
	bool			scan_inflight;
	GtkWindow		*parent_win;
	ms_defapp_ui_notify_fn	notify_cb;
	void			*user_data;
	char			circle_dir[MS_PATH_MAX];
	GHashTable		*icon_cache;
	GCancellable		*cancellable;
	struct portal_pick_ctx	*active_portal;
	guint			token_seq;
	struct defapp_cat_row	rows[MS_DEFAPP_COUNT];
};

static void refresh_cat_row(struct defapp_cat_row *row);
static void open_gtk_file_picker(struct defapp_cat_row *row);

static struct defapp_ui_state *state_ref(struct defapp_ui_state *st)
{
	if (st)
		g_atomic_int_inc(&st->refcnt);
	return st;
}

static void state_unref(struct defapp_ui_state *st)
{
	int i;

	if (!st || !g_atomic_int_dec_and_test(&st->refcnt))
		return;
	g_clear_pointer(&st->icon_cache, g_hash_table_destroy);
	g_clear_object(&st->cancellable);
	for (i = 0; i < MS_DEFAPP_COUNT; ++i)
		ms_defapp_list_destroy(&st->rows[i].list);
	g_free(st);
}

static void notify_host(struct defapp_ui_state *st, const char *msg)
{
	if (st && !st->destroyed && st->notify_cb && msg)
		st->notify_cb(msg, st->user_data);
}

static void set_ptr(GtkWidget *w)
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

static void portal_ctx_cleanup(struct defapp_ui_state *st)
{
	struct portal_pick_ctx *p;

	if (!st || !st->active_portal)
		return;
	p = st->active_portal;
	st->active_portal = NULL;
	if (p->cat >= 0 && p->cat < MS_DEFAPP_COUNT)
		st->rows[p->cat].picker_busy = false;
	if (p->bus && p->sub_id != 0)
		g_dbus_connection_signal_unsubscribe(p->bus, p->sub_id);
	g_clear_object(&p->bus);
	g_free(p->req_path);
	g_free(p);
}

/* ---------- 1. 下拉框图标 + 名称 ListItemFactory ---------- */

static bool load_circle_icon(struct defapp_ui_state *st, GtkImage *img,
			     const char *desktop_id)
{
	char stem[MS_ICON_ID_MAX];
	char *dot;
	char *cpath;
	GdkPixbuf *pb;
	GdkTexture *tex;

	if (!st || !desktop_id || desktop_id[0] == '\0' ||
	    st->circle_dir[0] == '\0')
		return false;
	if (st->icon_cache) {
		tex = g_hash_table_lookup(st->icon_cache, desktop_id);
		if (tex) {
			gtk_image_set_from_paintable(img, GDK_PAINTABLE(tex));
			return true;
		}
	}
	snprintf(stem, sizeof(stem), "%s", desktop_id);
	dot = strrchr(stem, '.');
	if (dot)
		*dot = '\0';
	cpath = g_strdup_printf("%s/%s.png", st->circle_dir, stem);
	if (!g_file_test(cpath, G_FILE_TEST_IS_REGULAR)) {
		g_free(cpath);
		return false;
	}
	pb = ms_thumb_load_cached(cpath, DEFAPP_ICON_PX, DEFAPP_ICON_PX, true);
	g_free(cpath);
	if (!pb)
		return false;

	G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	tex = gdk_texture_new_for_pixbuf(pb);
	G_GNUC_END_IGNORE_DEPRECATIONS
	g_object_unref(pb);
	gtk_image_set_from_paintable(img, GDK_PAINTABLE(tex));
	if (st->icon_cache)
		g_hash_table_insert(st->icon_cache, g_strdup(desktop_id), tex);
	else
		g_object_unref(tex);
	return true;
}

static void bind_item_icon(struct defapp_ui_state *st, GtkImage *img,
			   const struct dd_item_info *info)
{
	if (info->kind == DD_ITEM_OTHER) {
		gtk_image_set_from_icon_name(img, "folder-open-symbolic");
		return;
	}
	if (info->kind == DD_ITEM_APP &&
	    load_circle_icon(st, img, info->desktop_id))
		return;
	if (info->kind == DD_ITEM_APP && info->icon_str[0] != '\0') {
		GIcon *gicon = g_icon_new_for_string(info->icon_str, NULL);

		if (gicon) {
			gtk_image_set_from_gicon(img, gicon);
			g_object_unref(gicon);
			return;
		}
	}
	gtk_image_set_from_icon_name(img, info->fallback_icon[0] != '\0' ?
				     info->fallback_icon :
				     "application-x-executable");
}

static void on_factory_setup(GtkSignalListItemFactory *fac,
			     GtkListItem *item, gpointer data)
{
	bool is_popup = GPOINTER_TO_INT(data) != 0;
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
	GtkWidget *ico = gtk_image_new();
	GtkWidget *lbl = gtk_label_new("");

	(void)fac;
	gtk_widget_add_css_class(box, "ms-defapp-item");
	gtk_image_set_pixel_size(GTK_IMAGE(ico), DEFAPP_ICON_PX);
	gtk_widget_set_size_request(ico, DEFAPP_ICON_PX, DEFAPP_ICON_PX);
	gtk_widget_set_valign(ico, GTK_ALIGN_CENTER);

	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(lbl), is_popup ? 32 : 20);
	gtk_widget_set_hexpand(lbl, TRUE);
	gtk_widget_set_valign(lbl, GTK_ALIGN_CENTER);

	gtk_box_append(GTK_BOX(box), ico);
	gtk_box_append(GTK_BOX(box), lbl);
	g_object_set_data(G_OBJECT(box), "ms-ico", ico);
	g_object_set_data(G_OBJECT(box), "ms-lbl", lbl);
	gtk_list_item_set_child(item, box);
}

static void on_factory_bind(GtkSignalListItemFactory *fac,
			    GtkListItem *item, gpointer data)
{
	struct defapp_ui_state *st = data;
	GtkWidget *box = gtk_list_item_get_child(item);
	GObject *obj = gtk_list_item_get_item(item);
	struct dd_item_info *info;
	GtkWidget *ico;
	GtkWidget *lbl;

	(void)fac;
	if (!box || !obj || st->destroyed)
		return;
	info = g_object_get_data(obj, "ms-dd-info");
	ico = g_object_get_data(G_OBJECT(box), "ms-ico");
	lbl = g_object_get_data(G_OBJECT(box), "ms-lbl");
	if (!info || !ico || !lbl)
		return;

	bind_item_icon(st, GTK_IMAGE(ico), info);
	gtk_label_set_text(GTK_LABEL(lbl), info->name);
	if (info->kind == DD_ITEM_OTHER)
		gtk_widget_add_css_class(box, "ms-defapp-other");
	else
		gtk_widget_remove_css_class(box, "ms-defapp-other");
}

static GtkListItemFactory *make_dd_factory(struct defapp_ui_state *st,
					   bool is_popup)
{
	GtkListItemFactory *fac = gtk_signal_list_item_factory_new();

	g_signal_connect(fac, "setup", G_CALLBACK(on_factory_setup),
			 GINT_TO_POINTER(is_popup ? 1 : 0));
	g_signal_connect(fac, "bind", G_CALLBACK(on_factory_bind), st);
	return fac;
}

/* ---------- 2. 「其他...」文件选择流程（门户 + GTK 回退） ---------- */

static void apply_chosen_file(struct defapp_cat_row *row, const char *path)
{
	const struct ms_defapp_meta *meta = ms_defapp_meta_get(row->cat);
	char new_id[MS_ICON_ID_MAX];
	char msg[256];
	int ret;

	new_id[0] = '\0';
	ret = ms_defapp_set_from_file(row->cat, path, new_id, sizeof(new_id));
	refresh_cat_row(row);
	if (ret == 0) {
		const char *app_name = new_id;

		if (row->list.active_idx >= 0 &&
		    (size_t)row->list.active_idx < row->list.count)
			app_name = row->list.items[row->list.active_idx].name;
		snprintf(msg, sizeof(msg), "已将%s设为：%s",
			 meta ? meta->title : "默认应用", app_name);
		notify_host(row->st, msg);
	} else if (ret == -EACCES) {
		notify_host(row->st, "所选文件缺少可执行权限，"
				     "请选可执行程序或 .desktop");
	} else {
		notify_host(row->st, "绑定自定义应用失败，请确认文件有效");
	}
}

static void on_gtk_file_chosen(GObject *src, GAsyncResult *res, gpointer data)
{
	struct pick_async_req *req = data;
	struct defapp_ui_state *st = req->st;
	GError *err = NULL;
	GFile *file;
	char *path;

	file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, &err);
	g_object_unref(src);
	if (st->destroyed) {
		g_clear_error(&err);
		g_clear_object(&file);
		state_unref(st);
		g_free(req);
		return;
	}
	st->rows[req->cat].picker_busy = false;
	if (!file) {
		g_clear_error(&err);
		state_unref(st);
		g_free(req);
		return;
	}
	path = g_file_get_path(file);
	g_object_unref(file);
	if (path) {
		apply_chosen_file(&st->rows[req->cat], path);
		g_free(path);
	}
	state_unref(st);
	g_free(req);
}

static void open_gtk_file_picker(struct defapp_cat_row *row)
{
	const struct ms_defapp_meta *meta = ms_defapp_meta_get(row->cat);
	GtkFileDialog *fd = gtk_file_dialog_new();
	GtkFileFilter *f_all = gtk_file_filter_new();
	GtkFileFilter *f_desk = gtk_file_filter_new();
	GListStore *store = g_list_store_new(GTK_TYPE_FILE_FILTER);
	GFile *home = g_file_new_for_path(g_get_home_dir());
	struct pick_async_req *req = g_new0(struct pick_async_req, 1);
	char title[128];

	gtk_file_filter_set_name(f_all, "所有文件 (*)");
	gtk_file_filter_add_pattern(f_all, "*");
	gtk_file_filter_set_name(f_desk, "桌面应用 (*.desktop)");
	gtk_file_filter_add_suffix(f_desk, "desktop");
	g_list_store_append(store, f_all);
	g_list_store_append(store, f_desk);

	snprintf(title, sizeof(title), "选择%s要启动的文件",
		 meta ? meta->title : "默认应用");
	gtk_file_dialog_set_title(fd, title);
	gtk_file_dialog_set_filters(fd, G_LIST_MODEL(store));
	gtk_file_dialog_set_default_filter(fd, f_all);
	gtk_file_dialog_set_initial_folder(fd, home);

	req->st = state_ref(row->st);
	req->cat = row->cat;
	gtk_file_dialog_open(fd, row->st->parent_win, row->st->cancellable,
			     on_gtk_file_chosen, req);
	g_object_unref(home);
	g_object_unref(store);
	g_object_unref(f_all);
	g_object_unref(f_desk);
}

static void on_portal_response(GDBusConnection *bus, const char *sender,
			       const char *obj_path, const char *iface,
			       const char *sig_name, GVariant *params,
			       gpointer data)
{
	struct defapp_ui_state *st = data;
	enum ms_defapp_cat cat;
	guint32 code = 1;
	GVariant *res = NULL;
	GVariant *uris = NULL;
	char *path = NULL;

	(void)bus;
	(void)sender;
	(void)obj_path;
	(void)iface;
	(void)sig_name;
	if (!st || st->destroyed || !st->active_portal)
		return;
	cat = st->active_portal->cat;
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
	portal_ctx_cleanup(st);
	if (path && cat >= 0 && cat < MS_DEFAPP_COUNT)
		apply_chosen_file(&st->rows[cat], path);
	g_free(path);
}

static void on_portal_call_done(GObject *src, GAsyncResult *res, gpointer data)
{
	struct pick_async_req *req = data;
	struct defapp_ui_state *st = req->st;
	GError *err = NULL;
	GVariant *reply;
	const char *handle = NULL;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src),
					      res, &err);
	if (st->destroyed || !st->active_portal) {
		g_clear_pointer(&reply, g_variant_unref);
		g_clear_error(&err);
		state_unref(st);
		g_free(req);
		return;
	}
	if (!reply) {
		g_clear_error(&err);
		portal_ctx_cleanup(st);
		st->rows[req->cat].picker_busy = true;
		open_gtk_file_picker(&st->rows[req->cat]);
		state_unref(st);
		g_free(req);
		return;
	}
	g_variant_get(reply, "(&o)", &handle);
	if (handle && st->active_portal->req_path &&
	    strcmp(handle, st->active_portal->req_path) != 0) {
		/* 兼容不按 handle_token 拼接对象路径的旧版门户实现 */
		g_dbus_connection_signal_unsubscribe(
			st->active_portal->bus, st->active_portal->sub_id);
		st->active_portal->sub_id =
			g_dbus_connection_signal_subscribe(
				st->active_portal->bus,
				"org.freedesktop.portal.Desktop",
				"org.freedesktop.portal.Request", "Response",
				handle, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
				on_portal_response, st, NULL);
	}
	g_variant_unref(reply);
	state_unref(st);
	g_free(req);
}

static GVariant *build_portal_filters(void)
{
	GVariantBuilder flts;
	GVariantBuilder p_all;
	GVariantBuilder p_desk;

	g_variant_builder_init(&flts, G_VARIANT_TYPE("a(sa(us))"));

	g_variant_builder_init(&p_all, G_VARIANT_TYPE("a(us)"));
	g_variant_builder_add(&p_all, "(us)", (guint32)0, "*");
	g_variant_builder_add(&flts, "(sa(us))", "所有文件 (*)", &p_all);

	g_variant_builder_init(&p_desk, G_VARIANT_TYPE("a(us)"));
	g_variant_builder_add(&p_desk, "(us)", (guint32)0, "*.desktop");
	g_variant_builder_add(&flts, "(sa(us))", "桌面应用 (*.desktop)",
			      &p_desk);
	return g_variant_builder_end(&flts);
}

static char *make_portal_req_path(GDBusConnection *bus, const char *token)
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
 * open_portal_file_picker - 通过 XDG Desktop Portal 拉起系统风格文件选择框
 *
 * 当默认文件管理器为 KDE Dolphin 时优先走 Portal，使弹窗与 KDE/Dolphin 保持
 * 一致；严格先按预期 handle_token 订阅 Response 再调用 OpenFile 消除竞态。
 */
static bool open_portal_file_picker(struct defapp_cat_row *row)
{
	struct defapp_ui_state *st = row->st;
	const struct ms_defapp_meta *meta = ms_defapp_meta_get(row->cat);
	GDBusConnection *bus;
	GVariantBuilder opts;
	char token[64];
	char title[128];
	char *req_path;
	struct portal_pick_ctx *ctx;
	struct pick_async_req *req;

	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	if (!bus)
		return false;

	snprintf(token, sizeof(token), "ms_defapp_%u_%u",
		 (unsigned int)getpid(), ++st->token_seq);
	req_path = make_portal_req_path(bus, token);
	if (!req_path) {
		g_object_unref(bus);
		return false;
	}

	portal_ctx_cleanup(st);
	ctx = g_new0(struct portal_pick_ctx, 1);
	ctx->cat = row->cat;
	ctx->bus = bus;
	ctx->req_path = req_path;
	ctx->sub_id = g_dbus_connection_signal_subscribe(
		bus, "org.freedesktop.portal.Desktop",
		"org.freedesktop.portal.Request", "Response", req_path,
		NULL, G_DBUS_SIGNAL_FLAGS_NONE,
		on_portal_response, st, NULL);
	st->active_portal = ctx;

	g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&opts, "{sv}", "handle_token",
			      g_variant_new_string(token));
	g_variant_builder_add(&opts, "{sv}", "modal",
			      g_variant_new_boolean(TRUE));
	g_variant_builder_add(&opts, "{sv}", "multiple",
			      g_variant_new_boolean(FALSE));
	g_variant_builder_add(&opts, "{sv}", "current_folder",
			      g_variant_new_bytestring(g_get_home_dir()));
	g_variant_builder_add(&opts, "{sv}", "filters",
			      build_portal_filters());

	snprintf(title, sizeof(title), "选择%s要启动的文件",
		 meta ? meta->title : "默认应用");
	req = g_new0(struct pick_async_req, 1);
	req->st = state_ref(st);
	req->cat = row->cat;
	g_dbus_connection_call(
		bus, "org.freedesktop.portal.Desktop",
		"/org/freedesktop/portal/desktop",
		"org.freedesktop.portal.FileChooser", "OpenFile",
		g_variant_new("(ss@a{sv})", "", title,
			      g_variant_builder_end(&opts)),
		G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1,
		st->cancellable, on_portal_call_done, req);
	return true;
}

static void launch_other_picker(struct defapp_cat_row *row)
{
	char fm_name[MS_ICON_NAME_MAX];
	char msg[256];

	if (row->picker_busy)
		return;
	row->picker_busy = true;
	if (ms_defapp_fm_name(fm_name, sizeof(fm_name)) == 0) {
		snprintf(msg, sizeof(msg),
			 "已调用 %s 打开文件选择器，请选择要启动的应用文件",
			 fm_name);
		notify_host(row->st, msg);
	}
	if (ms_defapp_fm_is_kde() && open_portal_file_picker(row))
		return;
	open_gtk_file_picker(row);
}

/* ---------- 3. 下拉框模型装载与选中事件 ---------- */

static gboolean on_restore_prev_idle(gpointer data)
{
	struct defapp_cat_row *row = data;

	row->restore_idle_id = 0;
	if (row->st->destroyed)
		return G_SOURCE_REMOVE;
	row->syncing = true;
	gtk_drop_down_set_selected(GTK_DROP_DOWN(row->dd), row->prev_idx);
	row->syncing = false;
	return G_SOURCE_REMOVE;
}

static void on_dd_selected_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct defapp_cat_row *row = data;
	guint sel;
	GListModel *model;
	GObject *item;
	struct dd_item_info *info;
	const struct ms_defapp_meta *meta;
	char msg[256];
	int ret;

	(void)obj;
	(void)ps;
	if (row->syncing || row->st->destroyed)
		return;
	sel = gtk_drop_down_get_selected(GTK_DROP_DOWN(row->dd));
	model = gtk_drop_down_get_model(GTK_DROP_DOWN(row->dd));
	if (!model || sel >= g_list_model_get_n_items(model))
		return;
	item = g_list_model_get_item(model, sel);
	if (!item)
		return;
	info = g_object_get_data(item, "ms-dd-info");
	if (!info) {
		g_object_unref(item);
		return;
	}

	if (info->kind == DD_ITEM_OTHER) {
		g_object_unref(item);
		/* 立即在空闲回调恢复真实默认项，保证再次点击「其他」仍可触发 */
		if (row->restore_idle_id == 0)
			row->restore_idle_id = g_idle_add(on_restore_prev_idle,
							  row);
		launch_other_picker(row);
		return;
	}
	if (info->kind != DD_ITEM_APP) {
		g_object_unref(item);
		return;
	}

	meta = ms_defapp_meta_get(row->cat);
	ret = ms_defapp_set(row->cat, info->desktop_id);
	if (ret == 0) {
		row->prev_idx = sel;
		snprintf(msg, sizeof(msg), "已将%s切换为：%s",
			 meta ? meta->title : "默认应用", info->name);
		notify_host(row->st, msg);
	} else {
		notify_host(row->st, "写入默认应用配置失败，请检查权限");
		if (row->restore_idle_id == 0)
			row->restore_idle_id = g_idle_add(on_restore_prev_idle,
							  row);
	}
	g_object_unref(item);
}

static GtkStringObject *make_dd_item(enum dd_item_kind kind,
				     const char *id, const char *name,
				     const char *icon_str,
				     const char *fallback_icon)
{
	GtkStringObject *obj = gtk_string_object_new(name ? name : "");
	struct dd_item_info *d = g_new0(struct dd_item_info, 1);

	d->kind = kind;
	if (id)
		snprintf(d->desktop_id, sizeof(d->desktop_id), "%s", id);
	if (name)
		snprintf(d->name, sizeof(d->name), "%s", name);
	if (icon_str)
		snprintf(d->icon_str, sizeof(d->icon_str), "%s", icon_str);
	if (fallback_icon)
		snprintf(d->fallback_icon, sizeof(d->fallback_icon), "%s",
			 fallback_icon);
	g_object_set_data_full(G_OBJECT(obj), "ms-dd-info", d, g_free);
	return obj;
}

static void populate_cat_row_ui(struct defapp_cat_row *row)
{
	const struct ms_defapp_meta *meta = ms_defapp_meta_get(row->cat);
	GListStore *store = g_list_store_new(GTK_TYPE_STRING_OBJECT);
	guint sel_idx = 0;
	size_t i;

	if (row->list.count == 0) {
		GtkStringObject *ph = make_dd_item(
			DD_ITEM_PLACEHOLDER, "", "未检测到已安装应用", "",
			meta ? meta->fallback_icon : "");

		g_list_store_append(store, ph);
		g_object_unref(ph);
		sel_idx = 0;
	} else {
		for (i = 0; i < row->list.count; ++i) {
			const struct ms_defapp_entry *e = &row->list.items[i];
			GtkStringObject *it = make_dd_item(
				DD_ITEM_APP, e->desktop_id, e->name,
				e->icon_str,
				meta ? meta->fallback_icon : "");

			g_list_store_append(store, it);
			g_object_unref(it);
		}
		sel_idx = row->list.active_idx >= 0 ?
			  (guint)row->list.active_idx : 0U;
	}

	/* 末项始终追加「其他 (Other)...」以支持自由选取可执行文件 */
	{
		GtkStringObject *other = make_dd_item(
			DD_ITEM_OTHER, "", "其他 (Other)...", "",
			"folder-open-symbolic");

		g_list_store_append(store, other);
		g_object_unref(other);
	}

	row->syncing = true;
	gtk_drop_down_set_model(GTK_DROP_DOWN(row->dd), G_LIST_MODEL(store));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(row->dd), sel_idx);
	row->prev_idx = sel_idx;
	row->syncing = false;
	g_object_unref(store);
}

static void refresh_cat_row(struct defapp_cat_row *row)
{
	ms_defapp_scan(row->cat, &row->list);
	populate_cat_row_ui(row);
}

struct defapp_scan_job {
	struct defapp_ui_state	*st;
	struct ms_defapp_list	lists[MS_DEFAPP_COUNT];
	bool			notify_done;
};

static gboolean on_scan_all_done(gpointer data)
{
	struct defapp_scan_job *j = data;
	struct defapp_ui_state *st = j->st;
	int i;

	if (st && !st->destroyed) {
		st->scan_inflight = false;
		st->loaded = true;
		for (i = 0; i < MS_DEFAPP_COUNT; ++i) {
			ms_defapp_list_destroy(&st->rows[i].list);
			st->rows[i].list = j->lists[i];
			ms_defapp_list_init(&j->lists[i]);
			populate_cat_row_ui(&st->rows[i]);
		}
		if (j->notify_done)
			notify_host(st, "已重新扫描系统默认应用与已安装程序");
	}
	for (i = 0; i < MS_DEFAPP_COUNT; ++i)
		ms_defapp_list_destroy(&j->lists[i]);
	state_unref(st);
	g_free(j);
	return G_SOURCE_REMOVE;
}

static gpointer defapp_scan_worker(gpointer data)
{
	struct defapp_scan_job *j = data;

	ms_defapp_scan_all(j->lists);
	g_idle_add(on_scan_all_done, j);
	return NULL;
}

static void start_scan_all_async(struct defapp_ui_state *st, bool notify_done)
{
	struct defapp_scan_job *j;
	GThread *th;
	int i;

	if (!st || st->destroyed || st->scan_inflight)
		return;
	st->scan_inflight = true;
	j = g_new0(struct defapp_scan_job, 1);
	j->st = state_ref(st);
	j->notify_done = notify_done;
	for (i = 0; i < MS_DEFAPP_COUNT; ++i)
		ms_defapp_list_init(&j->lists[i]);
	th = g_thread_new("ms-defapp-scan", defapp_scan_worker, j);
	g_thread_unref(th);
}

static void on_refresh_clicked(GtkButton *btn, gpointer data)
{
	struct defapp_ui_state *st = data;

	(void)btn;
	if (st->icon_cache)
		g_hash_table_remove_all(st->icon_cache);
	start_scan_all_async(st, true);
}

/* ---------- 4. 页面装配与生命周期释放 ---------- */

static const char *row_pos_css(int idx)
{
	if (idx == 0)
		return "ms-tile-top";
	if (idx == MS_DEFAPP_COUNT - 1)
		return "ms-tile-bot";
	return "ms-tile-mid";
}

static const char *tr_defapp_title(int idx, const char *fallback)
{
	static const char *const en_titles[MS_DEFAPP_COUNT] = {
		"Default Browser", "Default Text Editor",
		"Default Image Viewer", "Default Video Player",
		"Default Audio Player", "Default Document Viewer",
		"Default File Manager"
	};

	if (ms_i18n_is_en() && idx >= 0 && idx < MS_DEFAPP_COUNT)
		return en_titles[idx];
	return fallback;
}

static const char *tr_defapp_sub(int idx, const char *fallback)
{
	static const char *const en_subs[MS_DEFAPP_COUNT] = {
		"Open HTTP/HTTPS links and web pages",
		"Edit plain text, Markdown, scripts & configs",
		"View PNG, JPG, WebP, GIF and SVG images",
		"Play MP4, MKV, WebM and AVI videos",
		"Play MP3, FLAC, OGG and WAV audio",
		"Open PDF, Word, ODT and EPUB documents",
		"Browse folders and handle file dialogs"
	};

	if (ms_i18n_is_en() && idx >= 0 && idx < MS_DEFAPP_COUNT)
		return en_subs[idx];
	return fallback;
}

static GtkWidget *make_cat_tile(struct defapp_ui_state *st, int idx)
{
	const struct ms_defapp_meta *meta =
		ms_defapp_meta_get((enum ms_defapp_cat)idx);
	struct defapp_cat_row *r = &st->rows[idx];
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(meta->micon, 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(tr_defapp_title(idx, meta->title));
	GtkWidget *sl = gtk_label_new(tr_defapp_sub(idx, meta->subtitle));
	GtkListItemFactory *btn_fac;
	GtkListItemFactory *list_fac;

	r->st = st;
	r->cat = (enum ms_defapp_cat)idx;
	ms_defapp_list_init(&r->list);

	r->dd = gtk_drop_down_new(NULL, NULL);
	btn_fac = make_dd_factory(st, false);
	list_fac = make_dd_factory(st, true);
	gtk_drop_down_set_factory(GTK_DROP_DOWN(r->dd), btn_fac);
	gtk_drop_down_set_list_factory(GTK_DROP_DOWN(r->dd), list_fac);
	g_object_unref(btn_fac);
	g_object_unref(list_fac);

	gtk_widget_add_css_class(r->dd, "ms-defapp-dd");
	gtk_widget_set_size_request(r->dd, 260, -1);
	gtk_widget_set_valign(r->dd, GTK_ALIGN_CENTER);
	set_ptr(r->dd);
	g_signal_connect(r->dd, "notify::selected",
			 G_CALLBACK(on_dd_selected_changed), r);

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, row_pos_css(idx));
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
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
	gtk_box_append(GTK_BOX(txt), sl);

	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), r->dd);
	return row;
}

static void defapp_ui_state_destroy(gpointer data)
{
	struct defapp_ui_state *st = data;
	int i;

	if (!st)
		return;
	st->destroyed = true;
	if (st->cancellable)
		g_cancellable_cancel(st->cancellable);
	portal_ctx_cleanup(st);
	for (i = 0; i < MS_DEFAPP_COUNT; ++i) {
		if (st->rows[i].restore_idle_id != 0) {
			g_source_remove(st->rows[i].restore_idle_id);
			st->rows[i].restore_idle_id = 0;
		}
	}
	state_unref(st);
}

GtkWidget *ms_default_apps_ui_create(GtkWindow *parent_win,
				     ms_defapp_ui_notify_fn notify_cb,
				     void *user_data)
{
	struct defapp_ui_state *st = g_new0(struct defapp_ui_state, 1);
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *grp = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *title = gtk_label_new(
		ms_tr("系统默认应用", "System Default Applications"));
	GtkWidget *ref_btn = gtk_button_new_with_label(
		ms_tr("重新扫描", "Rescan"));
	GtkWidget *hint;
	int i;

	st->refcnt = 1;
	st->parent_win = parent_win;
	st->notify_cb = notify_cb;
	st->user_data = user_data;
	st->cancellable = g_cancellable_new();
	st->icon_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
					       g_free, g_object_unref);
	ms_icon_output_dir(st->circle_dir, sizeof(st->circle_dir));

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_widget_set_margin_end(body, 6);
	gtk_widget_set_margin_bottom(body, 8);

	gtk_label_set_xalign(GTK_LABEL(title), 0.0);
	gtk_widget_set_hexpand(title, TRUE);
	gtk_widget_add_css_class(title, "ms-group-title");
	gtk_widget_add_css_class(ref_btn, "ms-outlined");
	set_ptr(ref_btn);
	g_signal_connect(ref_btn, "clicked",
			 G_CALLBACK(on_refresh_clicked), st);
	gtk_box_append(GTK_BOX(hdr), title);
	gtk_box_append(GTK_BOX(hdr), ref_btn);
	gtk_box_append(GTK_BOX(grp), hdr);

	for (i = 0; i < MS_DEFAPP_COUNT; ++i)
		gtk_box_append(GTK_BOX(grp), make_cat_tile(st, i));
	gtk_box_append(GTK_BOX(body), grp);

	hint = gtk_label_new(ms_tr(
		"提示：所有修改实时写入 ~/.config/mimeapps.list，"
		"切换默认文件管理器时同步更新 FileManager1 与门户配置。\n"
		"选择下拉框末项「其他 (Other)...」将通过当前默认文件管理器"
		"挑选任意可执行文件、AppImage、脚本或 .desktop 作为默认应用。",
		"Tip: Changes write directly to ~/.config/mimeapps.list and "
		"sync FileManager1 & portal settings.\n"
		"Choose \"Other...\" to pick any binary, AppImage, script or "
		".desktop file via your default file manager."));
	gtk_label_set_xalign(GTK_LABEL(hint), 0.0);
	gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
	gtk_widget_add_css_class(hint, "ms-tile");
	gtk_widget_add_css_class(hint, "ms-tile-single");
	gtk_widget_add_css_class(hint, "ms-muted");
	gtk_box_append(GTK_BOX(body), hint);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	g_object_set_data_full(G_OBJECT(scr), "ms-defapp-state", st,
			       defapp_ui_state_destroy);
	return scr;
}

void ms_default_apps_ui_on_enter(GtkWidget *page)
{
	struct defapp_ui_state *st;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "ms-defapp-state");
	if (!st || st->destroyed)
		return;
	if (!st->loaded)
		start_scan_all_async(st, false);
}
