/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * dock.c - 底部圆形图标真实窗口任务栏（Niri 事件流 + 弹簧拖拽 + 自动收起）
 *
 * 架构与交互特性：
 *   1. 直连 $NIRI_SOCKET 订阅原生事件流（断线 1s 自动重连，非 Niri 环境回退
 *      600ms 轮询），零额外子进程开销实现窗口焦点与开关毫秒级同步。
 *   2. 自定义容器 (dock_row) 支持 60fps 阻尼位移动画与拖拽项置顶绘制，
 *      拖放结束持久化排序到 dock-order.txt。
 *   3. 三态显隐（常驻 / 自动收起 / 永远隐藏 + 单按 Win 键呼出），自动收起时
 *      使用独立 2px 透明底边感应条 (sensor_win) 触发平滑滑入。
 */
#include <errno.h>
#include <fcntl.h>
#include <gdk/wayland/gdkwayland.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "dock.h"
#include "dock_model.h"
#include "i18n.h"
#include "icons.h"
#include "shell_ipc.h"
#include "theme_css.h"
#include "thumbs.h"
#include "win_key.h"

#define DOCK_APP_ID		MS_APP_ID ".dock"
#define DOCK_POLL_MS		600		/* 非 Niri/断线回退轮询(ms) */
#define DOCK_NIRI_RECONN_MS	1000		/* Niri 事件流重连间隔(ms) */
#define DOCK_NIRI_BUF_LIMIT	(4 * 1024 * 1024) /* 事件流 4MiB 防膨胀上限 */
#define DOCK_TEX_SZ		72		/* 缓存图标纹理边长(px) */
#define DOCK_ROW_GAP		4		/* 图标行相邻按钮间距（px） */
#define DOCK_DRAG_SCALE		1.05		/* 拖拽浮起时的轻微放大倍率 */
#define DOCK_AUTOHIDE_LEAVE_MS	320U		/* 移出 Dock 收起延迟(ms) */
#define DOCK_AUTOHIDE_IDLE_MS	900U		/* 贴底滑出未进入兜底延迟 */
#define DOCK_SLIDE_IN_SEC	0.24		/* 呼出滑入动画时长(秒) */
#define DOCK_SLIDE_OUT_SEC	0.19		/* 收起滑出动画时长(秒) */
#define DOCK_EDGE_GAP		6		/* 浮岛与停靠边缘留白(px) */
#define DOCK_SLIDE_OVERSHOOT	22		/* 隐藏态越出屏边余量(px) */

/*
 * struct dock_btn_anim - 单个 Dock 图标的帧动画插值状态
 * @slot_x: 本次布局分配到的逻辑左坐标（px）
 * @slot_w: 本次布局分配到的逻辑宽度（px）
 * @dx:     视觉 X 偏移量（px），FLIP 换位或拖拽时按阻尼指数收敛至 0
 * @scale:  当前绘制缩放倍率（常规 1.0，拖拽浮起时缓动至 DOCK_DRAG_SCALE）
 */
struct dock_btn_anim {
	double	slot_x;
	double	slot_w;
	double	dx;
	double	scale;
};

struct dock_state;

/* 主线程 dock_state 与后台图标映射线程间的原子存活守卫，根除退出期 UAF */
struct dock_guard {
	gint			refcnt;
	gint			alive;
	struct dock_state	*st;
};

static void dock_guard_unref(struct dock_guard *g)
{
	if (g && g_atomic_int_dec_and_test(&g->refcnt))
		g_free(g);
}

/*
 * struct dock_state - 底部任务栏全局运行态（仅 GTK 主线程读写）
 * @sensor_win:      自动收起模式下的 3px 贴底透明感应条窗口
 * @icon_map:        小写 app_id/WMClass -> 圆形 PNG 路径哈希表（后台线程构建）
 * @tex_cache:       路径 -> GdkTexture 内存缓存，避免每次刷新重复解码磁盘图
 * @miss_refreshed:  记录已触发过补扫的未知 app_id，防新应用无图标时死循环重扫
 * @last_sig:        上次渲染的分组视觉签名，不变时跳过全量 DOM 重建
 * @drag_pop_err:    跨过拖拽阈值瞬间的起始位移差，60ms 内平滑衰减消除跳变
 * @suppress_click:  拖拽释放当帧屏蔽 button::clicked，防止拖完顺带切窗
 * @pending_refresh: 拖拽/落位/右键菜单展开期间暂存的延迟重绘标志
 */
struct dock_state {
	GtkWidget			*win;
	GtkWidget			*sensor_win;
	GtkWidget			*sensor_strip;
	GtkWidget			*root;
	GtkCssProvider			*css;
	GtkWidget			*row;
	GtkWidget			*empty_lbl;
	struct ms_winkey_mon		*winkey;
	GHashTable			*icon_map;
	GHashTable			*tex_cache;
	GHashTable			*last_focused;
	GHashTable			*miss_refreshed;
	GPtrArray			*windows;
	struct ms_dock_win		*niri_wins;
	size_t				niri_n_wins;
	struct ms_dock_group_list	groups;
	struct ms_dock_order		order;
	GCancellable			*cancellable;
	struct dock_guard		*guard;
	GString				*niri_ev_buf;
	int				niri_ev_fd;
	guint				niri_ev_src;
	guint				niri_reconn_id;
	uint64_t			last_sig;
	size_t				rendered_count;
	int				last_icon_sz;
	guint				poll_id;
	guint				quick_poll_id;
	guint				deferred_id;
	guint				suppress_id;
	guint				reload_id;
	guint				hide_timer_id;
	guint				slide_tick_id;
	guint				anim_tick_id;
	guint				sig_usr2;
	guint				sig_term;
	guint				sig_int;
	GFileMonitor			*cfg_mon;
	GtkWidget			*drag_btn;
	GtkWidget			*settle_btn;
	double				*drag_mids;
	size_t				drag_n_slots;
	int				drag_slot;
	double				drag_origin_x;
	double				drag_min_x;
	double				drag_max_x;
	double				drag_btn_w;
	double				drag_target_x;
	double				drag_visual_x;
	double				drag_pop_err;
	gint64				anim_last_us;
	gint64				slide_last_us;
	double				slide_p;
	double				slide_target;
	int				slide_last_margin;
	int				open_popovers;
	bool				drag_active;
	bool				drag_moved;
	bool				suppress_click;
	bool				pending_refresh;
	bool				pending_force;
	bool				is_niri;
	bool				poll_inflight;
	bool				map_inflight;
	bool				map_retry_needed;
	bool				embedded;
	bool				destroyed;
	bool				dock_visible;
	bool				pointer_inside;
	bool				summoned;
	bool				mode_initialized;
	enum ms_dock_mode		applied_mode;
	enum ms_dock_pos		applied_pos;
	struct ms_config		cfg;
	struct ms_palette		pal;
};

static void maybe_schedule_autohide(struct dock_state *st);
static void render_dock_windows(struct dock_state *st, GPtrArray *fresh,
				bool force);

static bool dock_is_vertical(const struct dock_state *st)
{
	return st && (st->cfg.dock_pos == MS_DOCK_POS_LEFT ||
		      st->cfg.dock_pos == MS_DOCK_POS_RIGHT);
}

/* ---------- 0a. 原生 Layer-Shell 边缘位移动画（零虚影） ---------- */

static double dock_slide_ease(double p, bool opening)
{
	if (p <= 0.0)
		return 0.0;
	if (p >= 1.0)
		return 1.0;
	if (opening)
		/* Material 3 Emphasized Decelerate：起步利落、落位如丝绒 */
		return 1.0 - pow(1.0 - p, 3.2);
	/* 收起时平滑加速滑回屏外 */
	return pow(p, 2.0);
}

static GtkLayerShellEdge dock_layer_edge(enum ms_dock_pos pos)
{
	if (pos == MS_DOCK_POS_LEFT)
		return GTK_LAYER_SHELL_EDGE_LEFT;
	if (pos == MS_DOCK_POS_RIGHT)
		return GTK_LAYER_SHELL_EDGE_RIGHT;
	return GTK_LAYER_SHELL_EDGE_BOTTOM;
}

static int dock_slide_extent(struct dock_state *st)
{
	int dim = 0;

	if (st->root) {
		dim = dock_is_vertical(st) ?
		      gtk_widget_get_width(st->root) :
		      gtk_widget_get_height(st->root);
		if (dim <= 0) {
			int min_s = 0;
			int nat_s = 0;

			gtk_widget_measure(
				st->root,
				dock_is_vertical(st) ?
				GTK_ORIENTATION_HORIZONTAL :
				GTK_ORIENTATION_VERTICAL,
				-1, &min_s, &nat_s, NULL, NULL);
			dim = nat_s > min_s ? nat_s : min_s;
		}
	}
	if (dim < st->cfg.dock_height)
		dim = st->cfg.dock_height;
	return dim > 0 ? dim : 64;
}

static void commit_dock_wl_surface(GtkWidget *win)
{
	GdkSurface *gs;
	GdkDisplay *gd;
	struct wl_surface *wls;
	struct wl_display *wld;

	if (!win)
		return;
	gs = gtk_native_get_surface(GTK_NATIVE(win));
	if (!gs || !GDK_IS_WAYLAND_SURFACE(gs))
		return;
	wls = gdk_wayland_surface_get_wl_surface(gs);
	if (!wls)
		return;
	wl_surface_commit(wls);
	gd = gdk_surface_get_display(gs);
	if (!gd || !GDK_IS_WAYLAND_DISPLAY(gd))
		return;
	wld = gdk_wayland_display_get_wl_display(gd);
	if (wld)
		wl_display_flush(wld);
}

/*
 * apply_dock_slide_margin - 驱动整张 Layer-Shell 表面负边距滑入/滑出
 *
 * 直接移动 Wayland layer surface 使 Niri 磨砂背景与投影与任务栏本体
 * 同步位移，彻底消除固定窗口内半透明平移带来的虚影与残影。
 */
static void apply_dock_slide_margin(struct dock_state *st, double p,
				    bool opening)
{
	int dim;
	double e;
	int m_hide;
	int m;

	if (!st || !st->win || !gtk_layer_is_supported())
		return;
	dim = dock_slide_extent(st);
	e = dock_slide_ease(p, opening);
	m_hide = -(dim + DOCK_SLIDE_OVERSHOOT);
	m = (int)lround((double)m_hide +
			e * (double)(DOCK_EDGE_GAP - m_hide));
	if (m == st->slide_last_margin)
		return;
	st->slide_last_margin = m;
	gtk_layer_set_margin(GTK_WINDOW(st->win),
			     dock_layer_edge(st->cfg.dock_pos), m);
	commit_dock_wl_surface(st->win);
}

/* ---------- 0b. 支持 GPU 平滑位移与顶层悬浮绘制的自定义图标行 ---------- */

struct dock_row {
	GtkWidget	parent_instance;
	GtkOrientation	orient;
	int		spacing;
	GtkWidget	*raised;
};

struct dock_row_class {
	GtkWidgetClass	parent_class;
};

static GtkWidgetClass *dock_row_parent_class;

static void dock_row_dispose(GObject *obj)
{
	GtkWidget *w = GTK_WIDGET(obj);
	struct dock_row *row = (struct dock_row *)obj;
	GtkWidget *ch;

	row->raised = NULL;
	while ((ch = gtk_widget_get_first_child(w)) != NULL)
		gtk_widget_unparent(ch);
	G_OBJECT_CLASS(dock_row_parent_class)->dispose(obj);
}

static void dock_row_measure(GtkWidget *w, GtkOrientation ori, int for_size,
			     int *min_out, int *nat_out,
			     int *min_base, int *nat_base)
{
	struct dock_row *row = (struct dock_row *)w;
	GtkWidget *ch;
	int count = 0;

	(void)for_size;
	*min_out = 0;
	*nat_out = 0;
	*min_base = -1;
	*nat_base = -1;

	for (ch = gtk_widget_get_first_child(w); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		int cmin = 0;
		int cnat = 0;

		if (!gtk_widget_should_layout(ch))
			continue;
		gtk_widget_measure(ch, ori, -1, &cmin, &cnat, NULL, NULL);
		if (ori == row->orient) {
			if (count > 0) {
				*min_out += row->spacing;
				*nat_out += row->spacing;
			}
			*min_out += cmin;
			*nat_out += cnat;
		} else {
			if (cmin > *min_out)
				*min_out = cmin;
			if (cnat > *nat_out)
				*nat_out = cnat;
		}
		++count;
	}
}

/*
 * dock_row_size_allocate - 自定义图标行排版与每项平滑位移/缩放变换
 *
 * 兼容横向（底部）与纵向（左侧/右侧）两种主轴：将各图标主轴槽位记录到
 * dock_btn_anim.slot_x，叠加阻尼偏移 dx 与拖拽缩放 scale 构造 GskTransform。
 */
static void dock_row_size_allocate(GtkWidget *w, int width, int height,
				   int baseline)
{
	struct dock_row *row = (struct dock_row *)w;
	bool vert = row->orient == GTK_ORIENTATION_VERTICAL;
	GtkWidget *ch;
	int pos = 0;

	(void)baseline;
	for (ch = gtk_widget_get_first_child(w); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		int min_w = 0;
		int nat_w = 0;
		int min_h = 0;
		int nat_h = 0;
		int cw;
		int ch_h;
		struct dock_btn_anim *an;
		double dx;
		double sc;
		float tx;
		float ty;
		GskTransform *tr;

		if (!gtk_widget_should_layout(ch))
			continue;
		gtk_widget_measure(ch, GTK_ORIENTATION_HORIZONTAL, -1,
				   &min_w, &nat_w, NULL, NULL);
		gtk_widget_measure(ch, GTK_ORIENTATION_VERTICAL, -1,
				   &min_h, &nat_h, NULL, NULL);
		if (vert) {
			cw = width > 0 ? width : (nat_w > 0 ? nat_w : min_w);
			ch_h = nat_h > 0 ? nat_h : min_h;
		} else {
			cw = nat_w > 0 ? nat_w : min_w;
			ch_h = height > 0 ? height :
					    (nat_h > 0 ? nat_h : min_h);
		}

		an = g_object_get_data(G_OBJECT(ch), "dock-anim");
		if (an) {
			an->slot_x = (double)pos;
			an->slot_w = (double)(vert ? ch_h : cw);
		}
		dx = an ? an->dx : 0.0;
		sc = (an && an->scale > 0.0) ? an->scale : 1.0;

		tx = vert ? 0.0f : (float)((double)pos + dx);
		ty = vert ? (float)((double)pos + dx) : 0.0f;
		tr = gsk_transform_translate(
			NULL, &GRAPHENE_POINT_INIT(tx, ty));
		if (fabs(sc - 1.0) > 0.001) {
			float cx = (float)cw * 0.5f;
			float cy = (float)ch_h * 0.5f;

			tr = gsk_transform_translate(
				tr, &GRAPHENE_POINT_INIT(cx, cy));
			tr = gsk_transform_scale(tr, (float)sc, (float)sc);
			tr = gsk_transform_translate(
				tr, &GRAPHENE_POINT_INIT(-cx, -cy));
		}
		gtk_widget_allocate(ch, cw, ch_h, -1, tr);
		pos += (vert ? ch_h : cw) + row->spacing;
	}
}

/*
 * dock_row_snapshot - 自定义绘制序：将正在拖拽/落位的 raised 图标置顶绘制
 *
 * 标准 GtkBox 严格按子链顺序绘制，左侧图标向右拖时会被右侧图标遮挡；此处
 * 跳过 row->raised 并在末尾单独 snapshot，实现无 z-fighting 的顶层浮起效果。
 */
static void dock_row_snapshot(GtkWidget *w, GtkSnapshot *snap)
{
	struct dock_row *row = (struct dock_row *)w;
	GtkWidget *ch;

	for (ch = gtk_widget_get_first_child(w); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		if (ch == row->raised)
			continue;
		gtk_widget_snapshot_child(w, ch, snap);
	}
	if (row->raised && gtk_widget_get_parent(row->raised) == w)
		gtk_widget_snapshot_child(w, row->raised, snap);
}

static void dock_row_class_init(gpointer klass, gpointer class_data)
{
	GObjectClass *ocls = G_OBJECT_CLASS(klass);
	GtkWidgetClass *wcls = GTK_WIDGET_CLASS(klass);

	(void)class_data;
	dock_row_parent_class = g_type_class_peek_parent(klass);
	ocls->dispose = dock_row_dispose;
	wcls->measure = dock_row_measure;
	wcls->size_allocate = dock_row_size_allocate;
	wcls->snapshot = dock_row_snapshot;
	gtk_widget_class_set_css_name(wcls, "box");
}

static void dock_row_init(GTypeInstance *inst, gpointer g_class)
{
	struct dock_row *row = (struct dock_row *)inst;

	(void)g_class;
	row->orient = GTK_ORIENTATION_HORIZONTAL;
	row->spacing = DOCK_ROW_GAP;
	row->raised = NULL;
}

static GType dock_row_get_type(void)
{
	static gsize type_id;

	if (g_once_init_enter(&type_id)) {
		GType tid = g_type_register_static_simple(
			GTK_TYPE_WIDGET, "MsDockRow",
			sizeof(struct dock_row_class),
			dock_row_class_init,
			sizeof(struct dock_row),
			dock_row_init, 0);

		g_once_init_leave(&type_id, tid);
	}
	return type_id;
}

static GtkWidget *dock_row_new(int spacing)
{
	GtkWidget *w = g_object_new(dock_row_get_type(), NULL);
	struct dock_row *row = (struct dock_row *)w;

	row->spacing = spacing;
	return w;
}

static void dock_row_set_orientation(GtkWidget *w, GtkOrientation ori)
{
	struct dock_row *row = (struct dock_row *)w;

	if (!row || row->orient == ori)
		return;
	row->orient = ori;
	gtk_widget_queue_resize(w);
}

static void dock_row_set_raised(GtkWidget *w, GtkWidget *child)
{
	struct dock_row *row = (struct dock_row *)w;

	if (!row || row->raised == child)
		return;
	row->raised = child;
	gtk_widget_queue_draw(w);
}

static void dock_row_append(GtkWidget *w, GtkWidget *child)
{
	gtk_widget_set_parent(child, w);
}

static void dock_row_clear(GtkWidget *w)
{
	struct dock_row *row = (struct dock_row *)w;
	GtkWidget *ch;

	if (!w)
		return;
	row->raised = NULL;
	while ((ch = gtk_widget_get_first_child(w)) != NULL)
		gtk_widget_unparent(ch);
}

struct icon_map_job {
	struct dock_guard	*guard;
	GHashTable		*map;
};

/* ---------- 1. 后台线程构建应用图标映射表（永不阻塞主循环） ---------- */

static void map_insert_lower(GHashTable *map, const char *key, const char *path)
{
	char *low;

	if (!key || key[0] == '\0' || !path || path[0] == '\0')
		return;
	low = g_ascii_strdown(key, -1);
	if (!g_hash_table_contains(map, low))
		g_hash_table_insert(map, low, g_strdup(path));
	else
		g_free(low);
}

static void index_desktop_wmclasses(GHashTable *map, const char *dir,
				    const char *circle_dir,
				    const struct ms_app_icon_list *apps)
{
	GDir *d = g_dir_open(dir, 0, NULL);
	const char *name;

	if (!d)
		return;
	while ((name = g_dir_read_name(d))) {
		char *full;
		GKeyFile *kf;
		char stem[MS_ICON_ID_MAX];
		char *dot;
		char *cpath;
		const char *icon_file = NULL;
		char *wm;
		char *ico;
		size_t i;

		if (!g_str_has_suffix(name, ".desktop"))
			continue;
		snprintf(stem, sizeof(stem), "%s", name);
		dot = strrchr(stem, '.');
		if (dot)
			*dot = '\0';

		cpath = g_strdup_printf("%s/%s.png", circle_dir, stem);
		if (g_file_test(cpath, G_FILE_TEST_IS_REGULAR)) {
			icon_file = cpath;
		} else {
			for (i = 0; i < apps->count; ++i) {
				if (strcmp(apps->items[i].desktop_id,
					   name) == 0) {
					icon_file = apps->items[i].icon_path;
					break;
				}
			}
		}
		if (!icon_file) {
			g_free(cpath);
			continue;
		}

		map_insert_lower(map, stem, icon_file);
		full = g_build_filename(dir, name, NULL);
		kf = g_key_file_new();
		if (g_key_file_load_from_file(kf, full, G_KEY_FILE_NONE,
					      NULL)) {
			char *dname = g_key_file_get_string(kf, "Desktop Entry",
							    "Name", NULL);
			char *lname = g_key_file_get_locale_string(
				kf, "Desktop Entry", "Name", NULL, NULL);

			wm = g_key_file_get_string(kf, "Desktop Entry",
						   "StartupWMClass", NULL);
			ico = g_key_file_get_string(kf, "Desktop Entry",
						    "Icon", NULL);
			if (wm)
				map_insert_lower(map, wm, icon_file);
			if (ico && ico[0] != '/')
				map_insert_lower(map, ico, icon_file);
			if (dname)
				map_insert_lower(map, dname, icon_file);
			if (lname)
				map_insert_lower(map, lname, icon_file);
			g_free(dname);
			g_free(lname);
			g_free(wm);
			g_free(ico);
		}
		g_key_file_free(kf);
		g_free(full);
		g_free(cpath);
	}
	g_dir_close(d);
}

static GHashTable *build_dock_icon_map(void)
{
	GHashTable *map = g_hash_table_new_full(g_str_hash, g_str_equal,
						g_free, g_free);
	struct ms_app_icon_list apps;
	GPtrArray *dirs;
	char circle_dir[MS_PATH_MAX] = "";
	guint i;

	ms_icon_list_init(&apps);
	ms_icon_output_dir(circle_dir, sizeof(circle_dir));
	ms_icon_scan_apps(&apps);

	dirs = ms_icon_collect_app_dirs();
	for (i = 0; i < dirs->len; ++i) {
		const char *adir = g_ptr_array_index(dirs, i);

		index_desktop_wmclasses(map, adir, circle_dir, &apps);
	}
	g_ptr_array_unref(dirs);
	ms_icon_list_destroy(&apps);
	ms_trim_heap();
	return map;
}

static void render_dock_windows(struct dock_state *st, GPtrArray *fresh,
				bool force);
static void start_icon_map_async(struct dock_state *st);

static gboolean on_icon_map_ready(gpointer data)
{
	struct icon_map_job *job = data;
	struct dock_state *st = job->guard ? job->guard->st : NULL;

	if (job->guard && g_atomic_int_get(&job->guard->alive) &&
	    st && !st->destroyed && st->win) {
		st->map_inflight = false;
		g_clear_pointer(&st->icon_map, g_hash_table_destroy);
		st->icon_map = job->map;
		job->map = NULL;
		if (st->tex_cache)
			g_hash_table_remove_all(st->tex_cache);
		if (st->windows) {
			GPtrArray *copy = g_ptr_array_ref(st->windows);

			render_dock_windows(st, copy, true);
			g_ptr_array_unref(copy);
		}
		if (st->map_retry_needed) {
			st->map_retry_needed = false;
			start_icon_map_async(st);
		}
	}
	if (job->map)
		g_hash_table_destroy(job->map);
	dock_guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer icon_map_worker(gpointer data)
{
	struct icon_map_job *job = data;

	if (g_atomic_int_get(&job->guard->alive))
		job->map = build_dock_icon_map();
	g_idle_add(on_icon_map_ready, job);
	return NULL;
}

static void start_icon_map_async(struct dock_state *st)
{
	struct icon_map_job *job;
	GThread *th;

	if (!st || st->destroyed || !st->guard)
		return;
	if (st->map_inflight) {
		st->map_retry_needed = true;
		return;
	}
	st->map_inflight = true;
	st->map_retry_needed = false;
	job = g_new0(struct icon_map_job, 1);
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	th = g_thread_new("ms-dock-imap", icon_map_worker, job);
	g_thread_unref(th);
}

static const char *lookup_compact_rdns(GHashTable *map, const char *low)
{
	static const char *const pfx[] = {
		"org.", "com.", "net.", "io.", "dev.", NULL
	};
	const char *s = low;
	char buf[160];
	size_t j = 0;
	int i;

	for (i = 0; pfx[i]; ++i) {
		size_t plen = strlen(pfx[i]);

		if (strncmp(s, pfx[i], plen) == 0) {
			s += plen;
			break;
		}
	}
	for (; *s && j + 1 < sizeof(buf); ++s) {
		if (*s != '.' && *s != '-' && *s != '_')
			buf[j++] = *s;
	}
	buf[j] = '\0';
	return j > 0 ? g_hash_table_lookup(map, buf) : NULL;
}

/*
 * lookup_window_icon - 多级回退解析 Wayland app_id / 标题对应的图标路径
 *
 * 查找顺序：完整小写 app_id -> 去反向域名及分隔符紧缩串（如 org.kde.dolphin
 * 匹配 kdedolphin） -> 末段短名（dolphin） -> 窗口标题兜底，兼容 Flatpak 与
 * XWayland 应用命名不一致场景。
 */
static const char *lookup_window_icon(GHashTable *map, const char *app_id,
				      const char *title)
{
	char *low;
	const char *res = NULL;
	const char *dot;

	if (!map)
		return NULL;
	if (app_id && app_id[0] != '\0') {
		low = g_ascii_strdown(app_id, -1);
		res = g_hash_table_lookup(map, low);
		if (!res)
			res = lookup_compact_rdns(map, low);
		if (!res) {
			dot = strrchr(low, '.');
			if (dot && dot[1] != '\0')
				res = g_hash_table_lookup(map, dot + 1);
		}
		g_free(low);
	}
	if (!res && title && title[0] != '\0') {
		low = g_ascii_strdown(title, -1);
		res = g_hash_table_lookup(map, low);
		g_free(low);
	}
	return res;
}

/* ---------- 2. Niri 实时 EventStream 监听与窗口列表解析 ---------- */

static void parse_niri_windows_json(const char *json, GPtrArray *out)
{
	struct ms_dock_win *wins = NULL;
	size_t n = 0;
	size_t i;

	if (ms_dock_niri_parse_windows(json, &wins, &n) != 0)
		return;
	for (i = 0; i < n; ++i) {
		struct ms_dock_win *w = g_new(struct ms_dock_win, 1);

		*w = wins[i];
		g_ptr_array_add(out, w);
	}
	free(wins);
}

static char *run_cmd_stdout(char **argv)
{
	char *out = NULL;
	gint status = 0;

	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, &out, NULL, &status, NULL)) {
		g_free(out);
		return NULL;
	}
	return out;
}

static void fetch_windows_kdotool(GPtrArray *out)
{
	char *bin = g_find_program_in_path("kdotool");
	char *ids_s = NULL;
	char *cls_s = NULL;
	char *nam_s = NULL;
	char *act_s = NULL;
	char **ids = NULL;
	char **cls = NULL;
	char **nam = NULL;
	char active[96] = "";
	int i;

	if (!bin)
		return;
	{
		char *a1[] = { bin, (char *)"search", (char *)"--name",
			       (char *)".*", NULL };
		char *a2[] = { bin, (char *)"search", (char *)"--name",
			       (char *)".*", (char *)"getwindowclassname",
			       (char *)"%@", NULL };
		char *a3[] = { bin, (char *)"search", (char *)"--name",
			       (char *)".*", (char *)"getwindowname",
			       (char *)"%@", NULL };
		char *a4[] = { bin, (char *)"getactivewindow", NULL };

		ids_s = run_cmd_stdout(a1);
		cls_s = run_cmd_stdout(a2);
		nam_s = run_cmd_stdout(a3);
		act_s = run_cmd_stdout(a4);
	}
	g_free(bin);
	if (!ids_s || !cls_s || !nam_s)
		/* kdotool 任一字段查询失败，统一释放已分配输出后返回 */
		goto out_free;

	if (act_s) {
		g_strstrip(act_s);
		snprintf(active, sizeof(active), "%s", act_s);
	}
	ids = g_strsplit(ids_s, "\n", -1);
	cls = g_strsplit(cls_s, "\n", -1);
	nam = g_strsplit(nam_s, "\n", -1);

	for (i = 0; ids[i] && cls[i] && nam[i]; ++i) {
		struct ms_dock_win *w;

		if (ids[i][0] == '\0' ||
		    ms_dock_should_skip_window(cls[i], nam[i]))
			continue;
		w = g_new0(struct ms_dock_win, 1);
		snprintf(w->id, sizeof(w->id), "%s", ids[i]);
		snprintf(w->app_id, sizeof(w->app_id), "%s", cls[i]);
		snprintf(w->title, sizeof(w->title), "%s",
			 nam[i][0] != '\0' ? nam[i] : cls[i]);
		w->focused = active[0] != '\0' && strcmp(w->id, active) == 0;
		g_ptr_array_add(out, w);
	}

out_free:
	g_strfreev(ids);
	g_strfreev(cls);
	g_strfreev(nam);
	g_free(ids_s);
	g_free(cls_s);
	g_free(nam_s);
	g_free(act_s);
}

/* ---------- 3. 应用分组索引、窗口激活与右键会话菜单 ---------- */

static const struct ms_dock_group *find_group_by_key(
	const struct dock_state *st, const char *key)
{
	size_t i;

	if (!st || !key || key[0] == '\0')
		return NULL;
	for (i = 0; i < st->groups.count; ++i) {
		if (strcmp(st->groups.items[i].key, key) == 0)
			return &st->groups.items[i];
	}
	return NULL;
}

static void record_last_focused(struct dock_state *st, const char *key,
				const char *win_id)
{
	if (!st || !st->last_focused || !key || !win_id ||
	    key[0] == '\0' || win_id[0] == '\0')
		return;
	g_hash_table_replace(st->last_focused, g_strdup(key),
			     g_strdup(win_id));
}

static void sync_last_focused_from_groups(struct dock_state *st)
{
	size_t i;

	for (i = 0; i < st->groups.count; ++i) {
		const struct ms_dock_group *g = &st->groups.items[i];

		if (g->focused && g->focused_idx >= 0) {
			record_last_focused(st, g->key,
					    g->wins[g->focused_idx].id);
		}
	}
}

static int rebuild_groups_from_windows(struct dock_state *st,
				       const GPtrArray *wins)
{
	struct ms_dock_win *arr = NULL;
	guint i;
	int rc;

	if (wins && wins->len > 0) {
		arr = g_new0(struct ms_dock_win, wins->len);
		for (i = 0; i < wins->len; ++i) {
			const struct ms_dock_win *w =
				g_ptr_array_index(wins, i);

			arr[i] = *w;
		}
	}
	rc = ms_dock_build_groups(arr, wins ? wins->len : 0,
				  &st->order, &st->groups);
	g_free(arr);
	if (rc < 0)
		return rc;
	ms_dock_order_sync(&st->order, &st->groups);
	sync_last_focused_from_groups(st);
	return 0;
}

static void run_window_action(struct dock_state *st, const char *win_id,
			      bool do_close)
{
	if (st->is_niri) {
		char *bin = g_find_program_in_path("niri");

		if (!bin)
			return;
		{
			char *argv[] = {
				bin, (char *)"msg", (char *)"action",
				(char *)(do_close ? "close-window" :
						    "focus-window"),
				(char *)"--id", (char *)win_id, NULL
			};

			g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT,
				      NULL, NULL, NULL, NULL);
		}
		g_free(bin);
	} else {
		char *bin = g_find_program_in_path("kdotool");

		if (!bin)
			return;
		{
			char *argv[] = {
				bin,
				(char *)(do_close ? "windowclose" :
						    "windowactivate"),
				(char *)win_id, NULL
			};

			g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT,
				      NULL, NULL, NULL, NULL);
		}
		g_free(bin);
	}
}

static gboolean poll_dock_windows(gpointer data);

static gboolean quick_poll_cb(gpointer data)
{
	struct dock_state *st = data;

	st->quick_poll_id = 0;
	if (!st->destroyed)
		poll_dock_windows(st);
	return G_SOURCE_REMOVE;
}

static void schedule_quick_poll(struct dock_state *st, guint delay_ms)
{
	if (st->destroyed || st->niri_ev_fd >= 0)
		return;
	if (st->quick_poll_id)
		g_source_remove(st->quick_poll_id);
	st->quick_poll_id = g_timeout_add(delay_ms, quick_poll_cb, st);
}

static gboolean deferred_refresh_cb(gpointer data)
{
	struct dock_state *st = data;
	bool force;

	st->deferred_id = 0;
	if (st->destroyed || st->drag_btn || st->settle_btn ||
	    st->open_popovers > 0)
		return G_SOURCE_REMOVE;
	force = st->pending_force;
	st->pending_refresh = false;
	st->pending_force = false;
	if (st->windows) {
		GPtrArray *copy = g_ptr_array_ref(st->windows);

		render_dock_windows(st, copy, force);
		g_ptr_array_unref(copy);
	}
	return G_SOURCE_REMOVE;
}

static void schedule_deferred_refresh(struct dock_state *st)
{
	if (st->destroyed || st->drag_btn || st->settle_btn ||
	    st->open_popovers > 0 || !st->pending_refresh || st->deferred_id)
		return;
	st->deferred_id = g_idle_add(deferred_refresh_cb, st);
}

static void on_dock_left_click(GtkButton *btn, gpointer data)
{
	struct dock_state *st = data;
	const char *key = g_object_get_data(G_OBJECT(btn), "group-key");
	const struct ms_dock_group *grp;
	const char *last_id;
	const char *id;

	if (st->destroyed || st->drag_active || st->suppress_click)
		return;
	grp = find_group_by_key(st, key);
	if (!grp)
		return;
	last_id = st->last_focused ?
		  g_hash_table_lookup(st->last_focused, grp->key) : NULL;
	id = ms_dock_group_pick_focus_id(grp, last_id);
	if (id) {
		record_last_focused(st, grp->key, id);
		run_window_action(st, id, false);
		schedule_quick_poll(st, 160);
	}
}

static void on_menu_session_clicked(GtkButton *btn, gpointer data)
{
	struct dock_state *st = data;
	const char *id = g_object_get_data(G_OBJECT(btn), "win-id");
	const char *key = g_object_get_data(G_OBJECT(btn), "group-key");
	GtkWidget *pop = g_object_get_data(G_OBJECT(btn), "dock-pop");

	if (pop)
		gtk_popover_popdown(GTK_POPOVER(pop));
	if (id) {
		record_last_focused(st, key, id);
		run_window_action(st, id, false);
		schedule_quick_poll(st, 160);
	}
}

static void on_menu_close_clicked(GtkButton *btn, gpointer data)
{
	struct dock_state *st = data;
	const char *id = g_object_get_data(G_OBJECT(btn), "win-id");
	GtkWidget *pop = g_object_get_data(G_OBJECT(btn), "dock-pop");

	if (pop)
		gtk_popover_popdown(GTK_POPOVER(pop));
	if (id) {
		run_window_action(st, id, true);
		schedule_quick_poll(st, 220);
	}
}

static void on_dock_popover_closed(GtkPopover *pop, gpointer data)
{
	struct dock_state *st = data;

	if (st && st->open_popovers > 0)
		--st->open_popovers;
	gtk_widget_unparent(GTK_WIDGET(pop));
	if (st && !st->destroyed) {
		schedule_deferred_refresh(st);
		maybe_schedule_autohide(st);
	}
}

static GtkWidget *make_session_button(struct dock_state *st, GtkWidget *pop,
				      const char *grp_key,
				      const struct ms_dock_win *w)
{
	GtkWidget *sbtn = gtk_button_new();
	GtkWidget *srow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	const char *txt = w->title[0] != '\0' ? w->title : w->app_id;
	GtkWidget *lbl = gtk_label_new(txt[0] != '\0' ? txt : w->id);

	gtk_widget_add_css_class(dot, "ms-dock-sess-dot");
	if (w->focused)
		gtk_widget_add_css_class(dot, "active");
	gtk_widget_set_halign(dot, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);

	gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(lbl), 28);
	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
	gtk_widget_set_hexpand(lbl, TRUE);

	gtk_box_append(GTK_BOX(srow), dot);
	gtk_box_append(GTK_BOX(srow), lbl);
	gtk_button_set_child(GTK_BUTTON(sbtn), srow);
	gtk_widget_add_css_class(sbtn, "ms-dock-sess-btn");
	if (w->focused)
		gtk_widget_add_css_class(sbtn, "active");
	gtk_widget_set_cursor_from_name(sbtn, "pointer");

	g_object_set_data_full(G_OBJECT(sbtn), "win-id",
			       g_strdup(w->id), g_free);
	g_object_set_data_full(G_OBJECT(sbtn), "group-key",
			       g_strdup(grp_key), g_free);
	g_object_set_data(G_OBJECT(sbtn), "dock-pop", pop);
	g_signal_connect(sbtn, "clicked",
			 G_CALLBACK(on_menu_session_clicked), st);
	return sbtn;
}

static void append_group_sessions(struct dock_state *st, GtkWidget *box,
				  GtkWidget *pop,
				  const struct ms_dock_group *grp)
{
	GtkWidget *sbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *sep;
	size_t i;

	for (i = 0; i < grp->count; ++i) {
		GtkWidget *sbtn = make_session_button(st, pop, grp->key,
						      &grp->wins[i]);

		gtk_box_append(GTK_BOX(sbox), sbtn);
	}
	if (grp->count > 6) {
		GtkWidget *sw = gtk_scrolled_window_new();

		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
					       GTK_POLICY_NEVER,
					       GTK_POLICY_EXTERNAL);
		gtk_scrolled_window_set_propagate_natural_width(
			GTK_SCROLLED_WINDOW(sw), TRUE);
		gtk_scrolled_window_set_propagate_natural_height(
			GTK_SCROLLED_WINDOW(sw), TRUE);
		gtk_scrolled_window_set_max_content_height(
			GTK_SCROLLED_WINDOW(sw), 260);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), sbox);
		gtk_box_append(GTK_BOX(box), sw);
	} else {
		gtk_box_append(GTK_BOX(box), sbox);
	}

	sep = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(sep, "ms-dock-sep");
	gtk_box_append(GTK_BOX(box), sep);
}

static GtkWidget *make_close_button(struct dock_state *st, GtkWidget *pop,
				    const char *close_id)
{
	GtkWidget *crow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *ico = gtk_label_new(NULL);
	GtkWidget *cbtn = gtk_button_new();

	gtk_label_set_markup(
		GTK_LABEL(ico),
		"<span font_family='Material Icons Round' "
		"font_size='12pt'>close</span>");
	gtk_box_append(GTK_BOX(crow), ico);
	gtk_box_append(GTK_BOX(crow),
		       gtk_label_new(ms_tr("关闭此窗口", "Close Window")));

	gtk_button_set_child(GTK_BUTTON(cbtn), crow);
	gtk_widget_add_css_class(cbtn, "ms-tonal");
	gtk_widget_set_cursor_from_name(cbtn, "pointer");
	g_object_set_data_full(G_OBJECT(cbtn), "win-id",
			       g_strdup(close_id), g_free);
	g_object_set_data(G_OBJECT(cbtn), "dock-pop", pop);
	g_signal_connect(cbtn, "clicked",
			 G_CALLBACK(on_menu_close_clicked), st);
	return cbtn;
}

static void on_dock_right_press(GtkGestureClick *g, int n_press,
				double x, double y, gpointer data)
{
	struct dock_state *st = data;
	GtkWidget *btn = gtk_event_controller_get_widget(
		GTK_EVENT_CONTROLLER(g));
	const char *key = g_object_get_data(G_OBJECT(btn), "group-key");
	const struct ms_dock_group *grp;
	const char *last_id;
	const char *close_id;
	GtkWidget *pop;
	GtkWidget *box;
	GtkWidget *tl;
	char hdr[320];

	(void)n_press;
	(void)x;
	(void)y;
	if (st->destroyed || st->drag_btn)
		return;
	grp = find_group_by_key(st, key);
	if (!grp || grp->count == 0)
		return;
	last_id = st->last_focused ?
		  g_hash_table_lookup(st->last_focused, grp->key) : NULL;
	close_id = ms_dock_group_pick_close_id(grp, last_id);
	if (!close_id)
		return;

	pop = gtk_popover_new();
	gtk_widget_set_parent(pop, btn);
	if (st->cfg.dock_pos == MS_DOCK_POS_LEFT)
		gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_RIGHT);
	else if (st->cfg.dock_pos == MS_DOCK_POS_RIGHT)
		gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_LEFT);
	else
		gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_TOP);
	gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_margin_top(box, 6);
	gtk_widget_set_margin_bottom(box, 6);
	gtk_widget_set_margin_start(box, 8);
	gtk_widget_set_margin_end(box, 8);

	if (grp->count >= 2) {
		const char *app = grp->app_id[0] != '\0' ? grp->app_id :
							   grp->title;

		snprintf(hdr, sizeof(hdr), "%s · %zu 个窗口", app, grp->count);
		tl = gtk_label_new(hdr);
	} else {
		tl = gtk_label_new(grp->title[0] != '\0' ? grp->title :
							   close_id);
	}
	gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(tl), 28);
	gtk_label_set_xalign(GTK_LABEL(tl), 0.0f);
	gtk_widget_add_css_class(tl, "ms-muted");
	gtk_widget_add_css_class(tl, "ms-dock-pop-hdr");

	gtk_box_append(GTK_BOX(box), tl);
	if (grp->count >= 2)
		append_group_sessions(st, box, pop, grp);
	gtk_box_append(GTK_BOX(box), make_close_button(st, pop, close_id));

	gtk_popover_set_child(GTK_POPOVER(pop), box);
	++st->open_popovers;
	g_signal_connect(pop, "closed",
			 G_CALLBACK(on_dock_popover_closed), st);
	gtk_popover_popup(GTK_POPOVER(pop));
}

/* ---------- 4. 任务栏图标 1:1 跟手丝滑拖拽与邻居让位动画 ---------- */

static void set_row_cursors(GtkWidget *row, const char *name)
{
	GtkWidget *ch;

	gtk_widget_set_cursor_from_name(row, name);
	for (ch = gtk_widget_get_first_child(row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		gtk_widget_set_cursor_from_name(ch, name ? name : "pointer");
	}
}

static void reorder_row_child_to_slot(GtkWidget *row, GtkWidget *btn,
				      int target_slot)
{
	GtkWidget *ch;
	GtkWidget *after = NULL;
	int seen = 0;

	if (target_slot <= 0) {
		gtk_widget_insert_after(btn, row, NULL);
		return;
	}
	for (ch = gtk_widget_get_first_child(row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		if (ch == btn)
			continue;
		if (seen == target_slot - 1) {
			after = ch;
			break;
		}
		++seen;
	}
	gtk_widget_insert_after(btn, row, after);
}

static void reorder_row_with_flip(struct dock_state *st, int target_slot)
{
	GtkWidget *ch;
	double nx = 0.0;

	/* FLIP 第一步：记录其余图标换位前的实时屏幕 X，换位零闪跳 */
	for (ch = gtk_widget_get_first_child(st->row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		struct dock_btn_anim *an =
			g_object_get_data(G_OBJECT(ch), "dock-anim");

		if (an && ch != st->drag_btn)
			an->dx = an->slot_x + an->dx;
	}

	reorder_row_child_to_slot(st->row, st->drag_btn, target_slot);

	/* FLIP 第二步：按新逻辑槽位重算目标 X，并转化为待衰减平滑偏移 */
	for (ch = gtk_widget_get_first_child(st->row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		struct dock_btn_anim *an =
			g_object_get_data(G_OBJECT(ch), "dock-anim");

		if (!an)
			continue;
		an->slot_x = nx;
		if (ch == st->drag_btn)
			an->dx = st->drag_visual_x - nx;
		else
			an->dx = an->dx - nx;
		nx += an->slot_w + DOCK_ROW_GAP;
	}
}

/*
 * on_dock_anim_tick - 绑定 Wayland GdkFrameClock 的 60fps 阻尼弹簧步进回调
 *
 * 推动拖拽目标误差 (drag_pop_err)、其余图标 FLIP 归位偏移 (dx) 及放大倍率
 * 指数收敛；全部子项静止后自动注销自身并触发挂起刷新/自动收起，保持空闲零唤醒。
 */
static gboolean on_dock_anim_tick(GtkWidget *w, GdkFrameClock *clock,
				  gpointer data)
{
	struct dock_state *st = data;
	gint64 now_us;
	double dt;
	bool any_active = false;
	GtkWidget *ch;

	(void)w;
	if (st->destroyed || !st->row) {
		st->anim_tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	now_us = gdk_frame_clock_get_frame_time(clock);
	if (st->anim_last_us <= 0 || now_us <= st->anim_last_us)
		dt = 1.0 / 60.0;
	else
		dt = (double)(now_us - st->anim_last_us) / 1000000.0;
	st->anim_last_us = now_us;

	if (st->drag_btn && st->drag_active) {
		struct dock_btn_anim *dan =
			g_object_get_data(G_OBJECT(st->drag_btn), "dock-anim");

		st->drag_pop_err = ms_dock_anim_step(st->drag_pop_err, 0.0,
						     dt, 42.0, 0.15);
		st->drag_visual_x = ms_dock_clamp_drag_x(
			st->drag_target_x + st->drag_pop_err,
			st->drag_min_x, st->drag_max_x);
		if (st->drag_pop_err != 0.0)
			any_active = true;
		if (dan) {
			dan->dx = st->drag_visual_x - dan->slot_x;
			dan->scale = ms_dock_anim_step(
				dan->scale, DOCK_DRAG_SCALE, dt, 26.0, 0.002);
			if (dan->scale != DOCK_DRAG_SCALE)
				any_active = true;
		}
	}

	for (ch = gtk_widget_get_first_child(st->row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		struct dock_btn_anim *an =
			g_object_get_data(G_OBJECT(ch), "dock-anim");

		if (!an || (ch == st->drag_btn && st->drag_active))
			continue;
		an->dx = ms_dock_anim_step(an->dx, 0.0, dt, 18.0, 0.25);
		an->scale = ms_dock_anim_step(an->scale, 1.0, dt, 22.0, 0.002);
		if (an->dx != 0.0 || an->scale != 1.0)
			any_active = true;
	}

	gtk_widget_queue_allocate(st->row);
	if (!any_active) {
		st->anim_tick_id = 0;
		st->anim_last_us = 0;
		if (!st->drag_active) {
			st->settle_btn = NULL;
			dock_row_set_raised(st->row, NULL);
			schedule_deferred_refresh(st);
			maybe_schedule_autohide(st);
		}
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void ensure_anim_tick(struct dock_state *st)
{
	if (st->destroyed || !st->row || st->anim_tick_id)
		return;
	st->anim_last_us = 0;
	st->anim_tick_id = gtk_widget_add_tick_callback(
		st->row, on_dock_anim_tick, st, NULL);
}

static gboolean clear_suppress_click_cb(gpointer data)
{
	struct dock_state *st = data;

	st->suppress_id = 0;
	st->suppress_click = false;
	return G_SOURCE_REMOVE;
}

static void commit_reordered_row(struct dock_state *st)
{
	GPtrArray *keys = g_ptr_array_new();
	GtkWidget *ch;

	for (ch = gtk_widget_get_first_child(st->row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		const char *k = g_object_get_data(G_OBJECT(ch), "group-key");

		if (k && k[0] != '\0')
			g_ptr_array_add(keys, (gpointer)k);
	}
	if (keys->len > 0 &&
	    ms_dock_order_apply_visible(&st->order,
					(const char *const *)keys->pdata,
					keys->len)) {
		ms_dock_order_save(&st->order);
		if (st->windows &&
		    rebuild_groups_from_windows(st, st->windows) == 0) {
			st->last_sig = ms_dock_groups_visual_sig(&st->groups);
			st->rendered_count = st->groups.count;
		}
	}
	g_ptr_array_unref(keys);
}

/*
 * finish_row_drag - 结束或取消拖拽，启动落位缓动并持久化新顺序
 *
 * 若曾越过拖拽阈值（was_active），经 g_idle_add 延后到下一次事件循环才清除
 * suppress_click，确保松手瞬间 GTK 派发的 clicked 信号不会误触发切窗。
 */
static void finish_row_drag(struct dock_state *st)
{
	GtkWidget *released;
	bool was_active;
	bool moved;

	if (!st->drag_btn)
		return;
	released = st->drag_btn;
	was_active = st->drag_active;
	moved = st->drag_moved;

	if (!st->destroyed) {
		gtk_widget_remove_css_class(released, "dragging");
		set_row_cursors(st->row, NULL);
	}
	st->drag_btn = NULL;
	st->settle_btn = NULL;
	g_clear_pointer(&st->drag_mids, g_free);
	st->drag_n_slots = 0;
	st->drag_slot = 0;
	st->drag_pop_err = 0.0;
	st->drag_active = false;
	st->drag_moved = false;

	if (was_active && !st->destroyed) {
		st->settle_btn = released;
		ensure_anim_tick(st);
		if (st->suppress_id)
			g_source_remove(st->suppress_id);
		st->suppress_id = g_idle_add(clear_suppress_click_cb, st);
	} else {
		st->suppress_click = false;
	}
	if (moved && !st->destroyed)
		commit_reordered_row(st);
	if (!st->destroyed) {
		schedule_deferred_refresh(st);
		maybe_schedule_autohide(st);
	}
}

static void on_row_drag_begin(GtkGestureDrag *g, double start_x,
			      double start_y, gpointer data)
{
	struct dock_state *st = data;
	bool vert = dock_is_vertical(st);
	GtkWidget *ch;
	GtkWidget *hit = NULL;
	size_t n = 0;
	size_t idx = 0;
	int hit_slot = -1;
	double *mids;
	double last_x = 0.0;
	double hit_origin_x = 0.0;
	double hit_w = 0.0;
	double main_pt;
	double cross_pt;
	double cross_dim;

	(void)g;
	if (st->destroyed || st->open_popovers > 0 || !st->row)
		return;
	main_pt = vert ? start_y : start_x;
	cross_pt = vert ? start_x : start_y;
	cross_dim = vert ? (double)gtk_widget_get_width(st->row) :
			   (double)gtk_widget_get_height(st->row);
	for (ch = gtk_widget_get_first_child(st->row); ch;
	     ch = gtk_widget_get_next_sibling(ch))
		++n;
	if (n <= 1)
		return;

	mids = g_new0(double, n);
	for (ch = gtk_widget_get_first_child(st->row); ch;
	     ch = gtk_widget_get_next_sibling(ch)) {
		struct dock_btn_anim *an =
			g_object_get_data(G_OBJECT(ch), "dock-anim");
		double sx = an ? an->slot_x : 0.0;
		double sw = an ? an->slot_w : 0.0;
		double vx = sx + (an ? an->dx : 0.0);

		mids[idx] = sx + sw * 0.5;
		last_x = sx;
		if (!hit && sw > 0.0 &&
		    main_pt >= vx && main_pt <= vx + sw &&
		    cross_pt >= 0.0 && cross_pt <= cross_dim) {
			hit = ch;
			hit_slot = (int)idx;
			hit_origin_x = vx;
			hit_w = sw;
		}
		++idx;
	}
	if (!hit || hit_slot < 0) {
		g_free(mids);
		return;
	}
	st->drag_btn = hit;
	st->drag_mids = mids;
	st->drag_n_slots = n;
	st->drag_slot = hit_slot;
	st->drag_origin_x = hit_origin_x;
	st->drag_min_x = 0.0;
	st->drag_max_x = last_x;
	st->drag_btn_w = hit_w;
	st->drag_target_x = hit_origin_x;
	st->drag_visual_x = hit_origin_x;
	st->drag_pop_err = 0.0;
	st->drag_active = false;
	st->drag_moved = false;
}

static void on_row_drag_update(GtkGestureDrag *g, double ox, double oy,
			       gpointer data)
{
	struct dock_state *st = data;
	struct dock_btn_anim *dan;
	double clamped;
	double icon_cx;
	int target;

	if (st->destroyed || !st->drag_btn)
		return;
	clamped = ms_dock_clamp_drag_x(
		st->drag_origin_x + (dock_is_vertical(st) ? oy : ox),
		st->drag_min_x, st->drag_max_x);
	if (!st->drag_active) {
		if (!gtk_drag_check_threshold(st->row, 0, 0,
					      (int)ox, (int)oy))
			return;
		st->drag_active = true;
		st->settle_btn = NULL;
		st->suppress_click = true;
		gtk_gesture_set_state(GTK_GESTURE(g),
				      GTK_EVENT_SEQUENCE_CLAIMED);
		gtk_widget_add_css_class(st->drag_btn, "dragging");
		set_row_cursors(st->row, "grabbing");
		dock_row_set_raised(st->row, st->drag_btn);
		/* 消除越过拖拽阈值瞬间的跳变，60ms 内融入 1:1 跟手 */
		st->drag_pop_err = st->drag_origin_x - clamped;
		ensure_anim_tick(st);
	}
	st->drag_target_x = clamped;
	st->drag_visual_x = ms_dock_clamp_drag_x(
		clamped + st->drag_pop_err, st->drag_min_x, st->drag_max_x);

	icon_cx = st->drag_visual_x + st->drag_btn_w * 0.5;
	target = ms_dock_calc_drag_slot(st->drag_mids, st->drag_n_slots,
					st->drag_slot, icon_cx);
	if (target != st->drag_slot) {
		reorder_row_with_flip(st, target);
		st->drag_slot = target;
		st->drag_moved = true;
	} else {
		dan = g_object_get_data(G_OBJECT(st->drag_btn), "dock-anim");
		if (dan)
			dan->dx = st->drag_visual_x - dan->slot_x;
	}
	ensure_anim_tick(st);
	gtk_widget_queue_allocate(st->row);
}

static void on_row_drag_end(GtkGestureDrag *g, double ox, double oy,
			    gpointer data)
{
	(void)g;
	(void)ox;
	(void)oy;
	finish_row_drag(data);
}

static void on_row_drag_cancel(GtkGesture *g, GdkEventSequence *seq,
			       gpointer data)
{
	(void)g;
	(void)seq;
	finish_row_drag(data);
}

/* ---------- 5. 内存纹理缓存、角标圆形图标与即时尺寸提交 ---------- */

static int dock_icon_size(const struct dock_state *st)
{
	int sz = st->cfg.dock_height - 18;

	if (sz < 20)
		sz = 20;
	if (sz > 58)
		sz = 58;
	return sz;
}

static GdkTexture *get_cached_texture(struct dock_state *st, const char *path)
{
	GdkTexture *tex;
	GdkPixbuf *pb;

	if (!path || path[0] == '\0' || !st->tex_cache)
		return NULL;
	tex = g_hash_table_lookup(st->tex_cache, path);
	if (tex)
		return g_object_ref(tex);
	pb = ms_thumb_load_cached(path, DOCK_TEX_SZ, DOCK_TEX_SZ, true);
	if (!pb)
		return NULL;
	G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	tex = gdk_texture_new_for_pixbuf(pb);
	G_GNUC_END_IGNORE_DEPRECATIONS
	g_object_unref(pb);
	if (!tex)
		return NULL;
	g_hash_table_insert(st->tex_cache, g_strdup(path), g_object_ref(tex));
	return tex;
}

static GtkWidget *make_dock_icon(struct dock_state *st,
				 const struct ms_dock_group *grp)
{
	const char *path = lookup_window_icon(st->icon_map, grp->app_id,
					      grp->title);
	int isz = dock_icon_size(st);
	GdkTexture *tex;
	GtkWidget *img;

	if (!path && grp->count > 0)
		path = lookup_window_icon(st->icon_map, grp->app_id,
					  grp->wins[0].title);
	if (!path && st->icon_map && st->miss_refreshed &&
	    grp->app_id[0] != '\0' &&
	    !g_hash_table_contains(st->miss_refreshed, grp->app_id)) {
		g_hash_table_add(st->miss_refreshed, g_strdup(grp->app_id));
		start_icon_map_async(st);
	}
	tex = get_cached_texture(st, path);
	if (tex) {
		img = gtk_image_new_from_paintable(GDK_PAINTABLE(tex));
		g_object_unref(tex);
	} else {
		img = gtk_image_new_from_icon_name(
			grp->app_id[0] != '\0' ? grp->app_id :
						 "application-x-executable");
	}
	gtk_image_set_pixel_size(GTK_IMAGE(img), isz);
	gtk_widget_set_size_request(img, isz, isz);
	gtk_widget_set_halign(img, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
	return img;
}

static GtkWidget *make_dock_button(struct dock_state *st,
				   const struct ms_dock_group *grp)
{
	bool vert = dock_is_vertical(st);
	GtkWidget *btn = gtk_button_new();
	GtkWidget *inner = gtk_box_new(
		vert ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL,
		4);
	GtkWidget *ov = gtk_overlay_new();
	GtkWidget *ico = make_dock_icon(st, grp);
	GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkGesture *rclick = gtk_gesture_click_new();

	gtk_overlay_set_child(GTK_OVERLAY(ov), ico);
	gtk_widget_set_halign(ov, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(ov, GTK_ALIGN_CENTER);

	if (ms_dock_group_show_badge(grp)) {
		char cnt_s[16];
		GtkWidget *badge;

		if (grp->count > 99)
			snprintf(cnt_s, sizeof(cnt_s), "99+");
		else
			snprintf(cnt_s, sizeof(cnt_s), "%zu", grp->count);
		badge = gtk_label_new(cnt_s);
		gtk_widget_add_css_class(badge, "ms-dock-badge");
		gtk_widget_set_halign(badge, GTK_ALIGN_END);
		gtk_widget_set_valign(badge, GTK_ALIGN_START);
		gtk_widget_set_can_target(badge, FALSE);
		gtk_overlay_add_overlay(GTK_OVERLAY(ov), badge);
	}

	gtk_widget_add_css_class(dot, "ms-dock-dot");
	if (vert)
		gtk_widget_add_css_class(dot, "vertical");
	if (grp->focused)
		gtk_widget_add_css_class(dot, "active");
	if (vert)
		gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
	else
		gtk_widget_set_halign(dot, GTK_ALIGN_CENTER);

	/* 左侧 Dock 指示条放左外侧（Ubuntu 风格），右侧放右外侧，底部放下方 */
	if (st->cfg.dock_pos == MS_DOCK_POS_LEFT) {
		gtk_box_append(GTK_BOX(inner), dot);
		gtk_box_append(GTK_BOX(inner), ov);
	} else {
		gtk_box_append(GTK_BOX(inner), ov);
		gtk_box_append(GTK_BOX(inner), dot);
	}
	gtk_button_set_child(GTK_BUTTON(btn), inner);
	gtk_widget_add_css_class(btn, "ms-dock-btn");
	if (grp->focused)
		gtk_widget_add_css_class(btn, "active");
	gtk_widget_set_cursor_from_name(btn, "pointer");

	/* 取消鼠标悬停提示，保持纯净桌面交互 */
	{
		struct dock_btn_anim *an = g_new0(struct dock_btn_anim, 1);

		an->scale = 1.0;
		g_object_set_data_full(G_OBJECT(btn), "dock-anim", an, g_free);
	}
	g_object_set_data(G_OBJECT(btn), "dock-icon-img", ico);
	g_object_set_data_full(G_OBJECT(btn), "group-key",
			       g_strdup(grp->key), g_free);
	g_signal_connect(btn, "clicked", G_CALLBACK(on_dock_left_click), st);

	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rclick), 3);
	g_signal_connect(rclick, "pressed",
			 G_CALLBACK(on_dock_right_press), st);
	gtk_widget_add_controller(btn, GTK_EVENT_CONTROLLER(rclick));
	return btn;
}

static void commit_dock_size_now(struct dock_state *st)
{
	GtkWidget *btn;
	int isz = dock_icon_size(st);

	if (!st->win || !st->root)
		return;
	if (st->last_icon_sz != isz) {
		st->last_icon_sz = isz;
		for (btn = gtk_widget_get_first_child(st->row); btn;
		     btn = gtk_widget_get_next_sibling(btn)) {
			GtkWidget *img = g_object_get_data(G_OBJECT(btn),
							   "dock-icon-img");

			if (img) {
				gtk_image_set_pixel_size(GTK_IMAGE(img), isz);
				gtk_widget_set_size_request(img, isz, isz);
			}
		}
	}
	if (dock_is_vertical(st))
		gtk_widget_set_size_request(st->root, st->cfg.dock_height, -1);
	else
		gtk_widget_set_size_request(st->root, -1, st->cfg.dock_height);
	/* 强制 GTK4 与 gtk4-layer-shell 立即重算尺寸，仅在显示态提交呈现 */
	gtk_window_set_default_size(GTK_WINDOW(st->win), -1, -1);
	gtk_widget_queue_resize(st->row);
	gtk_widget_queue_resize(st->root);
	gtk_widget_queue_resize(st->win);
	gtk_widget_queue_draw(st->win);
	if (st->dock_visible)
		gtk_window_present(GTK_WINDOW(st->win));
}

static void render_dock_windows(struct dock_state *st, GPtrArray *fresh,
				bool force)
{
	uint64_t sig;
	size_t i;

	if (st->destroyed || !st->row)
		return;
	if (fresh != st->windows) {
		g_clear_pointer(&st->windows, g_ptr_array_unref);
		st->windows = g_ptr_array_ref(fresh);
	}
	if (rebuild_groups_from_windows(st, st->windows) < 0)
		return;

	sig = ms_dock_groups_visual_sig(&st->groups);
	if (!force && sig == st->last_sig &&
	    st->groups.count == st->rendered_count)
		return;

	/* 拖拽换位、落位缓动或右键菜单展开期间暂缓重建 DOM，结束后自动补刷 */
	if (st->drag_btn || st->settle_btn || st->open_popovers > 0) {
		st->pending_refresh = true;
		if (force)
			st->pending_force = true;
		return;
	}

	st->last_sig = sig;
	st->rendered_count = st->groups.count;

	dock_row_clear(st->row);

	if (st->groups.count == 0) {
		gtk_widget_set_visible(st->empty_lbl, TRUE);
		commit_dock_size_now(st);
		return;
	}
	gtk_widget_set_visible(st->empty_lbl, FALSE);

	for (i = 0; i < st->groups.count; ++i) {
		const struct ms_dock_group *grp = &st->groups.items[i];

		dock_row_append(st->row, make_dock_button(st, grp));
	}
	st->last_icon_sz = dock_icon_size(st);
	commit_dock_size_now(st);
}

static void on_niri_windows_done(GObject *src, GAsyncResult *res, gpointer data)
{
	struct dock_state *st = data;
	char *out = NULL;
	GPtrArray *fresh;

	st->poll_inflight = false;
	if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res,
						  &out, NULL, NULL) ||
	    st->destroyed || !out) {
		g_free(out);
		return;
	}
	fresh = g_ptr_array_new_with_free_func(g_free);
	parse_niri_windows_json(out, fresh);
	g_free(out);
	render_dock_windows(st, fresh, false);
	g_ptr_array_unref(fresh);
}

static gboolean poll_dock_windows(gpointer data)
{
	struct dock_state *st = data;

	if (st->destroyed)
		return G_SOURCE_REMOVE;
	if (st->is_niri) {
		GSubprocess *proc;
		const char *argv[] = { "niri", "msg", "-j", "windows", NULL };

		if (st->poll_inflight)
			return G_SOURCE_CONTINUE;
		proc = g_subprocess_newv(
			argv,
			G_SUBPROCESS_FLAGS_STDOUT_PIPE |
			G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
		if (!proc)
			return G_SOURCE_CONTINUE;
		st->poll_inflight = true;
		g_subprocess_communicate_utf8_async(
			proc, NULL, st->cancellable,
			on_niri_windows_done, st);
		g_object_unref(proc);
		return G_SOURCE_CONTINUE;
	}

	{
		GPtrArray *fresh = g_ptr_array_new_with_free_func(g_free);

		fetch_windows_kdotool(fresh);
		render_dock_windows(st, fresh, false);
		g_ptr_array_unref(fresh);
	}
	return G_SOURCE_CONTINUE;
}

static bool start_niri_event_stream(struct dock_state *st);

static void sync_niri_wins_to_dock(struct dock_state *st)
{
	GPtrArray *fresh;
	size_t i;

	if (st->destroyed)
		return;
	fresh = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < st->niri_n_wins; ++i) {
		struct ms_dock_win *w = g_new(struct ms_dock_win, 1);

		*w = st->niri_wins[i];
		g_ptr_array_add(fresh, w);
	}
	render_dock_windows(st, fresh, false);
	g_ptr_array_unref(fresh);
}

static void close_niri_event_stream(struct dock_state *st)
{
	if (st->niri_ev_src) {
		g_source_remove(st->niri_ev_src);
		st->niri_ev_src = 0;
	}
	if (st->niri_ev_fd >= 0) {
		close(st->niri_ev_fd);
		st->niri_ev_fd = -1;
	}
	if (st->niri_ev_buf)
		g_string_truncate(st->niri_ev_buf, 0);
}

static gboolean on_niri_ev_reconnect(gpointer data)
{
	struct dock_state *st = data;

	if (st->destroyed) {
		st->niri_reconn_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (start_niri_event_stream(st)) {
		st->niri_reconn_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void schedule_niri_reconnect(struct dock_state *st)
{
	if (st->destroyed)
		return;
	if (!st->poll_id)
		st->poll_id = g_timeout_add(DOCK_POLL_MS,
					    poll_dock_windows, st);
	if (!st->niri_reconn_id)
		st->niri_reconn_id = g_timeout_add(DOCK_NIRI_RECONN_MS,
						   on_niri_ev_reconnect, st);
}

static bool write_all_fd(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		off += (size_t)n;
	}
	return true;
}

/*
 * on_niri_ev_io - 消费 Niri EventStream 非阻塞行协议（NDJSON）
 *
 * 一次读满至 EAGAIN，按 '\n' 逐行交给 ms_dock_niri_apply_event 增量更新窗口
 * 快照，整批消费完毕仅触发一次 UI 重绘；若对端关闭或缓冲超 4MiB 立即降级轮询
 * 并安排 1s 重连。
 */
static gboolean on_niri_ev_io(gint fd, GIOCondition cond, gpointer data)
{
	struct dock_state *st = data;
	char tmp[8192];
	bool any_changed = false;
	bool broken = false;

	if (st->destroyed || fd != st->niri_ev_fd)
		return G_SOURCE_REMOVE;

	for (;;) {
		ssize_t n = read(fd, tmp, sizeof(tmp));

		if (n > 0) {
			g_string_append_len(st->niri_ev_buf, tmp, n);
			if (st->niri_ev_buf->len > DOCK_NIRI_BUF_LIMIT) {
				broken = true;
				break;
			}
			continue;
		}
		if (n == 0) {
			broken = true;
			break;
		}
		if (errno == EINTR)
			continue;
		if (errno != EAGAIN && errno != EWOULDBLOCK)
			broken = true;
		break;
	}

	while (st->niri_ev_buf->len > 0) {
		char *nl = memchr(st->niri_ev_buf->str, '\n',
				  st->niri_ev_buf->len);
		gsize line_len;

		if (!nl)
			break;
		line_len = (gsize)(nl - st->niri_ev_buf->str);
		*nl = '\0';
		if (ms_dock_niri_apply_event(st->niri_ev_buf->str,
					     &st->niri_wins,
					     &st->niri_n_wins))
			any_changed = true;
		g_string_erase(st->niri_ev_buf, 0, (gssize)(line_len + 1));
	}

	if (any_changed)
		sync_niri_wins_to_dock(st);

	if (broken || (cond & (G_IO_HUP | G_IO_ERR))) {
		st->niri_ev_src = 0;
		close_niri_event_stream(st);
		schedule_niri_reconnect(st);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/*
 * start_niri_event_stream - 直连 $NIRI_SOCKET 订阅原生窗口事件流
 *
 * 握手成功后停掉 600ms 轮询与快速补询定时器，做到空闲零子进程、窗口切换零延迟。
 */
static bool start_niri_event_stream(struct dock_state *st)
{
	static const char req[] = "\"EventStream\"\n";
	const char *sock_path = g_getenv("NIRI_SOCKET");
	struct sockaddr_un addr;
	int fd;
	int flags;

	if (!sock_path || sock_path[0] == '\0' ||
	    strlen(sock_path) >= sizeof(addr.sun_path))
		return false;

	close_niri_event_stream(st);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
	    !write_all_fd(fd, req, sizeof(req) - 1)) {
		close(fd);
		return false;
	}

	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
		close(fd);
		return false;
	}

	st->niri_ev_fd = fd;
	st->niri_ev_src = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR,
					on_niri_ev_io, st);
	if (st->poll_id) {
		g_source_remove(st->poll_id);
		st->poll_id = 0;
	}
	if (st->quick_poll_id) {
		g_source_remove(st->quick_poll_id);
		st->quick_poll_id = 0;
	}
	return true;
}

/* ---------- 6. 任务栏三模式与单按 Win 键呼出/收回 ---------- */

static void cancel_hide_timer(struct dock_state *st)
{
	if (st->hide_timer_id) {
		g_source_remove(st->hide_timer_id);
		st->hide_timer_id = 0;
	}
}

static void cancel_slide_anim(struct dock_state *st)
{
	if (st->slide_tick_id) {
		g_source_remove(st->slide_tick_id);
		st->slide_tick_id = 0;
	}
	st->slide_last_us = 0;
}

/*
 * on_dock_slide_timer - 120Hz 单调时钟驱动 Layer-Shell 边缘位移动画
 *
 * 相比依赖 wl_surface.frame 的 tick 回调，固定 8ms 定时器在任务栏起止阶段
 * 位于屏幕外（负边距）时不会被 Wayland 合成器限频挂起，呼出/收回零卡顿。
 */
static gboolean on_dock_slide_timer(gpointer data)
{
	struct dock_state *st = data;
	gint64 now_us = g_get_monotonic_time();
	double dt;
	bool opening;

	if (st->destroyed || !st->win) {
		st->slide_tick_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (st->slide_last_us == 0 || now_us <= st->slide_last_us)
		dt = 0.008;
	else
		dt = (double)(now_us - st->slide_last_us) / 1000000.0;
	if (dt > 0.04)
		dt = 0.04;
	st->slide_last_us = now_us;

	opening = st->slide_target > 0.5;
	if (opening) {
		st->slide_p += dt / DOCK_SLIDE_IN_SEC;
		if (st->slide_p >= 1.0)
			st->slide_p = 1.0;
	} else {
		st->slide_p -= dt / DOCK_SLIDE_OUT_SEC;
		if (st->slide_p <= 0.0)
			st->slide_p = 0.0;
	}
	apply_dock_slide_margin(st, st->slide_p, opening);

	if (opening && st->slide_p >= 1.0) {
		st->slide_tick_id = 0;
		st->slide_last_us = 0;
		return G_SOURCE_REMOVE;
	}
	if (!opening && st->slide_p <= 0.0) {
		st->slide_tick_id = 0;
		st->slide_last_us = 0;
		gtk_widget_set_visible(st->win, FALSE);
		if (st->sensor_win) {
			bool show_s = st->applied_mode == MS_DOCK_AUTOHIDE;

			gtk_widget_set_visible(st->sensor_win, show_s);
		}
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void ensure_slide_tick(struct dock_state *st)
{
	if (st->destroyed || !st->win || st->slide_tick_id)
		return;
	st->slide_last_us = g_get_monotonic_time();
	st->slide_tick_id = g_timeout_add(8, on_dock_slide_timer, st);
}

static void dock_collapse_ex(struct dock_state *st, bool animate)
{
	if (st->destroyed || !st->win)
		return;
	cancel_hide_timer(st);
	st->dock_visible = false;
	st->summoned = false;
	st->pointer_inside = false;
	st->slide_target = 0.0;
	if (!animate || !gtk_layer_is_supported() ||
	    !gtk_widget_get_visible(st->win)) {
		cancel_slide_anim(st);
		st->slide_p = 0.0;
		st->slide_last_margin = INT_MIN;
		apply_dock_slide_margin(st, 0.0, false);
		gtk_widget_set_visible(st->win, FALSE);
		if (st->sensor_win) {
			bool show_s = st->applied_mode == MS_DOCK_AUTOHIDE;

			gtk_widget_set_visible(st->sensor_win, show_s);
		}
		return;
	}
	apply_dock_slide_margin(st, st->slide_p, false);
	ensure_slide_tick(st);
}

static void dock_collapse(struct dock_state *st)
{
	dock_collapse_ex(st, true);
}

static gboolean on_autohide_timeout(gpointer data)
{
	struct dock_state *st = data;

	st->hide_timer_id = 0;
	if (st->destroyed || st->applied_mode != MS_DOCK_AUTOHIDE ||
	    !st->dock_visible)
		return G_SOURCE_REMOVE;
	if (st->summoned || st->pointer_inside || st->drag_btn ||
	    st->settle_btn || st->open_popovers > 0)
		return G_SOURCE_REMOVE;
	dock_collapse(st);
	return G_SOURCE_REMOVE;
}

static void schedule_autohide_collapse(struct dock_state *st, guint delay_ms)
{
	if (st->destroyed || st->applied_mode != MS_DOCK_AUTOHIDE)
		return;
	cancel_hide_timer(st);
	st->hide_timer_id = g_timeout_add(delay_ms, on_autohide_timeout, st);
}

static void maybe_schedule_autohide(struct dock_state *st)
{
	if (!st || st->destroyed)
		return;
	if (st->applied_mode != MS_DOCK_AUTOHIDE || !st->dock_visible)
		return;
	if (st->summoned || st->pointer_inside || st->drag_btn ||
	    st->settle_btn || st->open_popovers > 0)
		return;
	schedule_autohide_collapse(st, DOCK_AUTOHIDE_LEAVE_MS);
}

static void dock_reveal(struct dock_state *st, bool by_hotkey)
{
	bool was_vis;

	if (st->destroyed || !st->win)
		return;
	cancel_hide_timer(st);
	if (st->sensor_win)
		gtk_widget_set_visible(st->sensor_win, FALSE);
	if (gtk_layer_is_supported() && st->applied_mode != MS_DOCK_ALWAYS) {
		gtk_layer_set_layer(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_LAYER_OVERLAY);
		gtk_layer_set_exclusive_zone(GTK_WINDOW(st->win), 0);
	}
	was_vis = gtk_widget_get_visible(st->win);
	st->dock_visible = true;
	st->summoned = by_hotkey;
	st->slide_target = 1.0;
	if (!was_vis) {
		st->slide_p = 0.0;
		st->slide_last_margin = INT_MIN;
		apply_dock_slide_margin(st, 0.0, true);
		gtk_widget_set_visible(st->win, TRUE);
		commit_dock_size_now(st);
	} else {
		apply_dock_slide_margin(st, st->slide_p, true);
	}
	ensure_slide_tick(st);
	/* 贴边滑出后若指针迅速移开未进入任务栏，兜底自动收起 */
	if (st->applied_mode == MS_DOCK_AUTOHIDE && !by_hotkey)
		schedule_autohide_collapse(st, DOCK_AUTOHIDE_IDLE_MS);
}

static void dock_toggle_by_hotkey(struct dock_state *st)
{
	if (!st || st->destroyed)
		return;
	if (st->applied_mode == MS_DOCK_ALWAYS)
		return;
	if (st->dock_visible)
		dock_collapse(st);
	else
		dock_reveal(st, true);
}

static void on_winkey_tap(void *data)
{
	dock_toggle_by_hotkey(data);
}

static void on_sensor_enter(GtkEventControllerMotion *ctrl,
			    double x, double y, gpointer data)
{
	struct dock_state *st = data;

	(void)ctrl;
	(void)x;
	(void)y;
	if (st->destroyed || st->applied_mode != MS_DOCK_AUTOHIDE)
		return;
	if (!st->dock_visible)
		dock_reveal(st, false);
}

static void on_dock_root_enter(GtkEventControllerMotion *ctrl,
			       double x, double y, gpointer data)
{
	struct dock_state *st = data;

	(void)ctrl;
	(void)x;
	(void)y;
	st->pointer_inside = true;
	cancel_hide_timer(st);
	/* 收起滑出中途鼠标移回任务栏：丝滑原位折返展开，绝不瞬断 */
	if (!st->dock_visible && st->applied_mode == MS_DOCK_AUTOHIDE)
		dock_reveal(st, false);
}

static void on_dock_root_leave(GtkEventControllerMotion *ctrl, gpointer data)
{
	struct dock_state *st = data;

	(void)ctrl;
	st->pointer_inside = false;
	maybe_schedule_autohide(st);
}

static void update_sensor_geometry(struct dock_state *st)
{
	GtkWindow *sw;
	bool was_vis;
	int top_clear;

	if (!st->sensor_win || !st->sensor_strip || !gtk_layer_is_supported())
		return;
	sw = GTK_WINDOW(st->sensor_win);
	was_vis = gtk_widget_get_visible(st->sensor_win);
	if (was_vis)
		gtk_widget_set_visible(st->sensor_win, FALSE);

	gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_TOP, FALSE);
	gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
	gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_LEFT, FALSE);
	gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
	gtk_layer_set_margin(sw, GTK_LAYER_SHELL_EDGE_TOP, 0);
	gtk_layer_set_margin(sw, GTK_LAYER_SHELL_EDGE_BOTTOM, 0);
	gtk_layer_set_margin(sw, GTK_LAYER_SHELL_EDGE_LEFT, 0);
	gtk_layer_set_margin(sw, GTK_LAYER_SHELL_EDGE_RIGHT, 0);

	top_clear = st->cfg.bar_height + st->cfg.margin_top + 4;
	if (st->cfg.dock_pos == MS_DOCK_POS_LEFT) {
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
		gtk_layer_set_margin(sw, GTK_LAYER_SHELL_EDGE_TOP, top_clear);
		gtk_widget_set_size_request(st->sensor_strip, 3, -1);
		gtk_widget_set_hexpand(st->sensor_strip, FALSE);
		gtk_widget_set_vexpand(st->sensor_strip, TRUE);
	} else if (st->cfg.dock_pos == MS_DOCK_POS_RIGHT) {
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
		gtk_layer_set_margin(sw, GTK_LAYER_SHELL_EDGE_TOP, top_clear);
		gtk_widget_set_size_request(st->sensor_strip, 3, -1);
		gtk_widget_set_hexpand(st->sensor_strip, FALSE);
		gtk_widget_set_vexpand(st->sensor_strip, TRUE);
	} else {
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_anchor(sw, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
		gtk_widget_set_size_request(st->sensor_strip, -1, 3);
		gtk_widget_set_hexpand(st->sensor_strip, TRUE);
		gtk_widget_set_vexpand(st->sensor_strip, FALSE);
	}
	gtk_window_set_default_size(sw, -1, -1);
	if (was_vis)
		gtk_widget_set_visible(st->sensor_win, TRUE);
}

static void ensure_sensor_window(struct dock_state *st)
{
	GtkWidget *sw;
	GtkWidget *strip;
	GtkEventController *motion;

	if (st->sensor_win || !gtk_layer_is_supported())
		return;
	sw = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(sw), "Material Shell Dock Sensor");
	gtk_window_set_decorated(GTK_WINDOW(sw), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(sw), FALSE);
	gtk_widget_add_css_class(sw, "ms-dock-sensor");

	gtk_layer_init_for_window(GTK_WINDOW(sw));
	gtk_layer_set_layer(GTK_WINDOW(sw), GTK_LAYER_SHELL_LAYER_OVERLAY);
	gtk_layer_set_namespace(GTK_WINDOW(sw), "material-shell-dock-sensor");
	gtk_layer_set_exclusive_zone(GTK_WINDOW(sw), 0);
	gtk_layer_set_keyboard_mode(GTK_WINDOW(sw),
				    GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);

	strip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(strip, "ms-dock-sensor-strip");
	motion = gtk_event_controller_motion_new();
	g_signal_connect(motion, "enter", G_CALLBACK(on_sensor_enter), st);
	gtk_widget_add_controller(strip, motion);

	gtk_window_set_child(GTK_WINDOW(sw), strip);
	gtk_widget_set_visible(sw, FALSE);
	st->sensor_win = sw;
	st->sensor_strip = strip;
	update_sensor_geometry(st);
}

static void apply_dock_edge(struct dock_state *st)
{
	bool vert = dock_is_vertical(st);
	GtkOrientation ori = vert ? GTK_ORIENTATION_VERTICAL :
				    GTK_ORIENTATION_HORIZONTAL;

	if (st->root) {
		gtk_orientable_set_orientation(GTK_ORIENTABLE(st->root), ori);
		gtk_widget_remove_css_class(st->root, "ms-dock-left");
		gtk_widget_remove_css_class(st->root, "ms-dock-right");
		if (st->cfg.dock_pos == MS_DOCK_POS_LEFT)
			gtk_widget_add_css_class(st->root, "ms-dock-left");
		else if (st->cfg.dock_pos == MS_DOCK_POS_RIGHT)
			gtk_widget_add_css_class(st->root, "ms-dock-right");
	}
	if (st->row)
		dock_row_set_orientation(st->row, ori);
	if (st->empty_lbl)
		gtk_label_set_text(GTK_LABEL(st->empty_lbl),
				   vert ? "空" : "当前无运行窗口");
	if (st->win && gtk_layer_is_supported()) {
		GtkWindow *w = GTK_WINDOW(st->win);

		gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_TOP, FALSE);
		gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
		gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_LEFT, FALSE);
		gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
		gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_TOP, 0);
		gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_BOTTOM, 0);
		gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_LEFT, 0);
		gtk_layer_set_margin(w, GTK_LAYER_SHELL_EDGE_RIGHT, 0);
		if (st->cfg.dock_pos == MS_DOCK_POS_LEFT) {
			gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_LEFT,
					     TRUE);
		} else if (st->cfg.dock_pos == MS_DOCK_POS_RIGHT) {
			gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_RIGHT,
					     TRUE);
		} else {
			gtk_layer_set_anchor(w, GTK_LAYER_SHELL_EDGE_BOTTOM,
					     TRUE);
		}
	}
	st->slide_last_margin = INT_MIN;
	apply_dock_slide_margin(st, st->slide_p, st->slide_target > 0.5);
}

static void sync_winkey_monitor(struct dock_state *st, bool want)
{
	if (want && !st->winkey) {
		st->winkey = ms_winkey_mon_start(on_winkey_tap, st);
	} else if (!want && st->winkey) {
		ms_winkey_mon_stop(st->winkey);
		st->winkey = NULL;
	}
}

/*
 * apply_dock_mode - 切换任务栏三态与三向停靠（底部 / 左侧 / 右侧）
 *
 * - 常驻模式：置于 TOP 层并启用 auto_exclusive_zone 预留停靠边工作区空间；
 * - 自动收起：置于 OVERLAY 层且 exclusive_zone=0，启用对应边 3px 感应条；
 * - 永远隐藏：隐藏感应窗，仅响应单按 Win 键或 IPC dock:toggle 呼出；
 * - 切换停靠边时先隐藏再重建 layer-surface 锚点与按钮排布，彻底避免残留尺寸。
 */
static void apply_dock_mode(struct dock_state *st, bool force)
{
	enum ms_dock_mode mode = st->cfg.dock_mode;
	enum ms_dock_pos pos = st->cfg.dock_pos;
	bool pos_changed;
	bool mode_changed;

	if (st->destroyed || !st->win)
		return;
	mode_changed = !st->mode_initialized || mode != st->applied_mode;
	pos_changed = !st->mode_initialized || pos != st->applied_pos;
	if (!force && !mode_changed && !pos_changed)
		return;

	if (pos_changed && gtk_widget_get_visible(st->win)) {
		st->dock_visible = false;
		gtk_widget_set_visible(st->win, FALSE);
	}

	st->mode_initialized = true;
	st->applied_mode = mode;
	st->applied_pos = pos;
	cancel_hide_timer(st);
	cancel_slide_anim(st);

	apply_dock_edge(st);
	if (st->sensor_win)
		update_sensor_geometry(st);
	if (pos_changed && st->windows)
		render_dock_windows(st, st->windows, true);

	if (mode == MS_DOCK_ALWAYS) {
		sync_winkey_monitor(st, false);
		if (st->sensor_win)
			gtk_widget_set_visible(st->sensor_win, FALSE);
		if (gtk_layer_is_supported()) {
			gtk_layer_set_layer(GTK_WINDOW(st->win),
					    GTK_LAYER_SHELL_LAYER_TOP);
			gtk_layer_auto_exclusive_zone_enable(
				GTK_WINDOW(st->win));
		}
		st->slide_p = 1.0;
		st->slide_target = 1.0;
		st->slide_last_margin = INT_MIN;
		apply_dock_slide_margin(st, 1.0, true);
		st->dock_visible = true;
		st->summoned = false;
		gtk_widget_set_visible(st->win, TRUE);
		commit_dock_size_now(st);
		return;
	}

	/* 自动收起 / 永远隐藏：零独占区，不挤压工作区窗口 */
	if (gtk_layer_is_supported()) {
		gtk_layer_set_layer(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_LAYER_OVERLAY);
		gtk_layer_set_exclusive_zone(GTK_WINDOW(st->win), 0);
	}
	if (mode == MS_DOCK_AUTOHIDE) {
		ensure_sensor_window(st);
		update_sensor_geometry(st);
	} else if (st->sensor_win) {
		gtk_widget_set_visible(st->sensor_win, FALSE);
	}

	sync_winkey_monitor(st, true);
	dock_collapse_ex(st, false);
}

static gboolean apply_dock_reload(gpointer data)
{
	struct dock_state *st = data;

	st->reload_id = 0;
	if (st->destroyed || !st->win)
		return G_SOURCE_REMOVE;
	ms_config_load(&st->cfg);
	ms_palette_generate(&st->cfg, &st->pal);
	if (st->css)
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	apply_dock_mode(st, false);
	/* 毫秒级原位更新高度与图标大小，绝不在主线程全盘重扫图标库 */
	commit_dock_size_now(st);
	return G_SOURCE_REMOVE;
}

static void schedule_dock_reload(void *data)
{
	struct dock_state *st = data;

	if (st->destroyed)
		return;
	if (st->reload_id)
		g_source_remove(st->reload_id);
	st->reload_id = g_timeout_add(45, apply_dock_reload, st);
}

static gboolean on_dock_sigusr2(gpointer data)
{
	schedule_dock_reload(data);
	return G_SOURCE_CONTINUE;
}

static gboolean on_dock_sigterm(gpointer data)
{
	struct dock_state *st = data;

	if (st->win)
		gtk_window_close(GTK_WINDOW(st->win));
	return G_SOURCE_REMOVE;
}

static void on_dock_destroy(GtkWidget *w, gpointer data)
{
	struct dock_state *st = data;

	(void)w;
	st->destroyed = true;
	if (st->guard) {
		g_atomic_int_set(&st->guard->alive, 0);
		st->guard->st = NULL;
		dock_guard_unref(st->guard);
		st->guard = NULL;
	}
	if (st->cancellable) {
		g_cancellable_cancel(st->cancellable);
		g_clear_object(&st->cancellable);
	}
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->poll_id) {
		g_source_remove(st->poll_id);
		st->poll_id = 0;
	}
	if (st->niri_reconn_id) {
		g_source_remove(st->niri_reconn_id);
		st->niri_reconn_id = 0;
	}
	close_niri_event_stream(st);
	if (st->quick_poll_id) {
		g_source_remove(st->quick_poll_id);
		st->quick_poll_id = 0;
	}
	if (st->deferred_id) {
		g_source_remove(st->deferred_id);
		st->deferred_id = 0;
	}
	if (st->suppress_id) {
		g_source_remove(st->suppress_id);
		st->suppress_id = 0;
	}
	if (st->reload_id) {
		g_source_remove(st->reload_id);
		st->reload_id = 0;
	}
	cancel_hide_timer(st);
	cancel_slide_anim(st);
	sync_winkey_monitor(st, false);
	if (st->sensor_win) {
		GtkWidget *sw = st->sensor_win;

		st->sensor_win = NULL;
		st->sensor_strip = NULL;
		gtk_window_destroy(GTK_WINDOW(sw));
	}
	if (st->anim_tick_id && st->row) {
		gtk_widget_remove_tick_callback(st->row, st->anim_tick_id);
		st->anim_tick_id = 0;
	}
	if (st->sig_usr2) {
		g_source_remove(st->sig_usr2);
		st->sig_usr2 = 0;
	}
	if (st->sig_term) {
		g_source_remove(st->sig_term);
		st->sig_term = 0;
	}
	if (st->sig_int) {
		g_source_remove(st->sig_int);
		st->sig_int = 0;
	}
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->css));
		g_object_unref(st->css);
		st->css = NULL;
	}
	st->drag_btn = NULL;
	st->settle_btn = NULL;
	g_clear_pointer(&st->drag_mids, g_free);
	ms_dock_group_list_destroy(&st->groups);
	ms_dock_order_destroy(&st->order);
	g_clear_pointer(&st->last_focused, g_hash_table_destroy);
	g_clear_pointer(&st->miss_refreshed, g_hash_table_destroy);
	g_clear_pointer(&st->windows, g_ptr_array_unref);
	free(st->niri_wins);
	st->niri_wins = NULL;
	st->niri_n_wins = 0;
	if (st->niri_ev_buf) {
		g_string_free(st->niri_ev_buf, TRUE);
		st->niri_ev_buf = NULL;
	}
	g_clear_pointer(&st->tex_cache, g_hash_table_destroy);
	g_clear_pointer(&st->icon_map, g_hash_table_destroy);
}

static void attach_row_drag_controller(struct dock_state *st)
{
	GtkGesture *drag = gtk_gesture_drag_new();

	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 1);
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag),
						   GTK_PHASE_CAPTURE);
	g_signal_connect(drag, "drag-begin",
			 G_CALLBACK(on_row_drag_begin), st);
	g_signal_connect(drag, "drag-update",
			 G_CALLBACK(on_row_drag_update), st);
	g_signal_connect(drag, "drag-end",
			 G_CALLBACK(on_row_drag_end), st);
	g_signal_connect(drag, "cancel",
			 G_CALLBACK(on_row_drag_cancel), st);
	gtk_widget_add_controller(st->row, GTK_EVENT_CONTROLLER(drag));
}

static void init_dock_window(GtkApplication *app, struct dock_state *st)
{
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

	st->is_niri = g_getenv("NIRI_SOCKET") != NULL;
	st->niri_ev_fd = -1;
	st->niri_ev_buf = g_string_sized_new(4096);
	st->cancellable = g_cancellable_new();
	st->guard = g_new0(struct dock_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	st->guard->st = st;
	st->tex_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
					      g_free, g_object_unref);
	st->last_focused = g_hash_table_new_full(g_str_hash, g_str_equal,
						 g_free, g_free);
	st->miss_refreshed = g_hash_table_new_full(g_str_hash, g_str_equal,
						   g_free, NULL);
	ms_dock_group_list_init(&st->groups);
	ms_dock_order_init(&st->order);
	ms_dock_order_load(&st->order);
	st->last_icon_sz = dock_icon_size(st);

	if (!st->embedded) {
		st->css = gtk_css_provider_new();
		gtk_style_context_add_provider_for_display(
			gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
			GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	}

	st->win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(st->win), "Material Shell 任务栏");
	gtk_window_set_decorated(GTK_WINDOW(st->win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(st->win), FALSE);
	gtk_widget_add_css_class(st->win, "ms-window");
	gtk_widget_add_css_class(st->win, "ms-cal-window");

	if (gtk_layer_is_supported()) {
		gtk_layer_init_for_window(GTK_WINDOW(st->win));
		gtk_layer_set_layer(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_LAYER_TOP);
		gtk_layer_set_namespace(GTK_WINDOW(st->win),
					"material-shell-dock");
		gtk_layer_auto_exclusive_zone_enable(GTK_WINDOW(st->win));
	}

	g_signal_connect(st->win, "destroy",
			 G_CALLBACK(on_dock_destroy), st);

	st->root = root;
	gtk_widget_add_css_class(root, "ms-dock-root");
	gtk_widget_set_size_request(root, -1, st->cfg.dock_height);
	{
		GtkEventController *mot = gtk_event_controller_motion_new();

		g_signal_connect(mot, "enter",
				 G_CALLBACK(on_dock_root_enter), st);
		g_signal_connect(mot, "leave",
				 G_CALLBACK(on_dock_root_leave), st);
		gtk_widget_add_controller(root, mot);
	}
	st->row = dock_row_new(DOCK_ROW_GAP);
	attach_row_drag_controller(st);
	st->empty_lbl = gtk_label_new("当前无运行窗口");
	gtk_widget_add_css_class(st->empty_lbl, "ms-muted");
	gtk_widget_set_visible(st->empty_lbl, FALSE);

	gtk_box_append(GTK_BOX(root), st->row);
	gtk_box_append(GTK_BOX(root), st->empty_lbl);
	st->slide_p = 1.0;
	st->slide_target = 1.0;
	st->slide_last_margin = INT_MIN;
	gtk_window_set_child(GTK_WINDOW(st->win), root);

	start_icon_map_async(st);
	if (st->is_niri) {
		if (!start_niri_event_stream(st)) {
			poll_dock_windows(st);
			schedule_niri_reconnect(st);
		}
	} else {
		poll_dock_windows(st);
		st->poll_id = g_timeout_add(DOCK_POLL_MS,
					    poll_dock_windows, st);
	}
	if (!st->embedded) {
		st->sig_usr2 = g_unix_signal_add(SIGUSR2, on_dock_sigusr2, st);
		st->sig_term = g_unix_signal_add(SIGTERM, on_dock_sigterm, st);
		st->sig_int = g_unix_signal_add(SIGINT, on_dock_sigterm, st);
		st->cfg_mon = ms_theme_watch_settings(schedule_dock_reload, st);
	}
	apply_dock_mode(st, true);
}

static void on_dock_activate(GtkApplication *app, gpointer data)
{
	init_dock_window(app, data);
}

struct ms_dock_handle {
	struct dock_state	*st;
};

struct ms_dock_handle *ms_dock_attach(GtkApplication *app,
				      const struct ms_config *cfg,
				      const struct ms_palette *pal)
{
	struct ms_dock_handle *h;

	if (!app || !cfg || !pal)
		return NULL;
	h = g_new0(struct ms_dock_handle, 1);
	h->st = g_new0(struct dock_state, 1);
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	h->st->embedded = true;
	init_dock_window(app, h->st);
	return h;
}

void ms_dock_apply_reload(struct ms_dock_handle *h,
			  const struct ms_config *cfg,
			  const struct ms_palette *pal)
{
	if (!h || !h->st || h->st->destroyed || !cfg || !pal)
		return;
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	apply_dock_mode(h->st, false);
	commit_dock_size_now(h->st);
}

void ms_dock_toggle_visible(struct ms_dock_handle *h)
{
	if (!h || !h->st || h->st->destroyed)
		return;
	dock_toggle_by_hotkey(h->st);
}

bool ms_dock_try_toggle_daemon(void)
{
	return ms_shell_ipc_send("dock:toggle");
}

void ms_dock_refresh_icons(struct ms_dock_handle *h)
{
	if (!h || !h->st || h->st->destroyed)
		return;
	if (h->st->miss_refreshed)
		g_hash_table_remove_all(h->st->miss_refreshed);
	start_icon_map_async(h->st);
}

void ms_dock_detach(struct ms_dock_handle *h)
{
	struct dock_state *st;

	if (!h)
		return;
	st = h->st;
	if (st) {
		if (!st->destroyed && st->win)
			gtk_window_destroy(GTK_WINDOW(st->win));
		st->destroyed = true;
		if (st->guard) {
			g_atomic_int_set(&st->guard->alive, 0);
			st->guard->st = NULL;
			dock_guard_unref(st->guard);
			st->guard = NULL;
		}
		g_free(st);
	}
	g_free(h);
}

int ms_dock_run(const struct ms_config *cfg, const struct ms_palette *pal)
{
	struct dock_state *st;
	GtkApplication *app;
	int status;

	if (!cfg || !pal)
		return 1;
	st = g_new0(struct dock_state, 1);
	st->cfg = *cfg;
	st->pal = *pal;
	app = gtk_application_new(DOCK_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_dock_activate), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	st->destroyed = true;
	if (st->guard) {
		g_atomic_int_set(&st->guard->alive, 0);
		st->guard->st = NULL;
		dock_guard_unref(st->guard);
		st->guard = NULL;
	}
	g_object_unref(app);
	g_free(st);
	return status;
}
