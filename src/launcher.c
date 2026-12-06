/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * launcher.c - Material 3 居中浮层应用启动器（支持拼音/关键字过滤与毫秒弹出）
 *
 * 性能与交互设计：
 *   - 守护模式 (daemon_mode=true) 常驻预热应用列表与圆形图标，仅按需显隐窗口；
 *     监听系统/用户 applications 目录变化，在后台防抖增量刷新新装应用。
 *   - 图标采用分批空闲加载（首屏 16 枚同步，其余每批 12 枚 idle 加载）并在收尾
 *     触发 ms_trim_heap()，消除冷启动主线程掉帧与内存滞留。
 *   - 兼容中文输入法 preedit 组合态：处于候选态时 Enter/方向键交由输入法。
 */
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "i18n.h"
#include "icons.h"
#include "launcher.h"
#include "shell_ipc.h"
#include "theme_css.h"
#include "thumbs.h"

#define LAUNCH_APP_ID		MS_APP_ID ".launcher"
#define LAUNCH_DAEMON_APP_ID	MS_APP_ID ".launcher-daemon"
#define LAUNCH_PID_FILE		"launcher.pid"
#define LAUNCH_DAEMON_PID_FILE	"launcher-daemon.pid"
#define LAUNCH_ICON_BATCH	12U	/* 每次空闲回调最多解码加载的图标枚数 */
#define LAUNCH_INITIAL_SYNC	16U	/* 首屏（4x4）同步预加载图标上限 */
#define LAUNCH_COLS		4	/* 网格固定列数（键盘上下导航步长） */

/*
 * struct app_item - 单个桌面应用卡片元数据
 * @info:        持有一份 GAppInfo 强引用，由 app_item_free 统一 unref
 * @btn:         网格按钮本体（生命周期归 FlowBox 父容器所有）
 * @ico_slot:    52x52 图标占位盒，供分批懒加载无抖动塞入最终图标
 * @haystack:    预拼接并转小写的 "名称 描述 可执行名"，搜索时零分配匹配
 * @icon_loaded: 图标是否已解码挂载，防重复加载
 */
struct app_item {
	GAppInfo	*info;
	GtkWidget	*btn;
	GtkWidget	*ico_slot;
	char		*haystack;
	bool		icon_loaded;
};

/*
 * struct launcher_state - 启动器运行时状态机
 *
 * 兼容三种运行形态：
 *   1. daemon_mode=false, embedded=false: 独立一次性弹窗（关闭即退出进程）
 *   2. daemon_mode=true,  embedded=false: 独立守护（--launcher-daemon）
 *   3. daemon_mode=true,  embedded=true:  内嵌于 --shell-daemon（复用 IPC）
 *
 * 关键不变量：
 *   - vis_items 仅存指向 items 元素的借用指针，清空 items 前须先清 vis_items。
 *   - sel_idx 在 [-1, vis_items->len - 1] 范围内，-1 表示无选中项。
 */
struct launcher_state {
	GtkApplication		*app;
	GtkWidget		*win;
	GtkWidget		*root;
	GtkCssProvider		*css;
	GtkWidget		*entry;
	GtkWidget		*scr;
	GtkWidget		*flow;
	GtkWidget		*count_lbl;
	GPtrArray		*items;
	GPtrArray		*vis_items;
	GPtrArray		*app_mons;
	GFileMonitor		*cfg_mon;
	int			sel_idx;
	bool			preedit_active;
	guint			sig_usr1;
	guint			sig_usr2;
	guint			sig_term;
	guint			sig_int;
	guint			icon_idle_id;
	guint			refresh_id;
	guint			icon_next;
	guint			icon_target;
	bool			daemon_mode;
	bool			embedded;
	bool			apps_dirty;
	bool			cleaned_up;
	char			circle_dir[MS_PATH_MAX];
	struct ms_config	cfg;
	struct ms_palette	pal;
};

static char *launcher_pid_path(const char *fname)
{
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, NULL);
	char *path = g_build_filename(dir, fname, NULL);

	g_mkdir_with_parents(dir, 0755);
	g_free(dir);
	return path;
}

/*
 * pid_matches_arg - 校验目标 PID 存活且命令行包含指定参数
 *
 * 遍历 /proc/<pid>/cmdline 中以 NUL 分隔的 argv 数组，防止旧 PID 文件残留
 * 后因内核复用了相同 PID 而误发 SIGUSR1/SIGTERM 给其他进程。
 */
static bool pid_matches_arg(pid_t pid, const char *expected_arg)
{
	char cmd_path[64];
	char *buf = NULL;
	gsize len = 0;
	gsize pos = 0;
	bool matched = false;

	if (pid <= 1 || kill(pid, 0) != 0)
		return false;
	snprintf(cmd_path, sizeof(cmd_path), "/proc/%d/cmdline", (int)pid);
	if (!g_file_get_contents(cmd_path, &buf, &len, NULL) || len == 0) {
		g_free(buf);
		return false;
	}
	while (pos < len) {
		const char *tok = buf + pos;
		size_t slen = strnlen(tok, (size_t)(len - pos));

		if (strcmp(tok, expected_arg) == 0) {
			matched = true;
			break;
		}
		pos += slen + 1;
	}
	g_free(buf);
	return matched;
}

static pid_t read_live_pid(const char *fname, const char *expected_arg)
{
	char *pfile = launcher_pid_path(fname);
	char *txt = NULL;
	long val = 0;

	if (g_file_get_contents(pfile, &txt, NULL, NULL)) {
		val = strtol(txt, NULL, 10);
		g_free(txt);
	}
	g_free(pfile);
	if (val <= 1 || !pid_matches_arg((pid_t)val, expected_arg))
		return -1;
	return (pid_t)val;
}

static void save_pid_file(const char *fname)
{
	char *pfile = launcher_pid_path(fname);
	char buf[32];

	snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	g_file_set_contents(pfile, buf, -1, NULL);
	g_free(pfile);
}

static void remove_pid_file(const char *fname)
{
	char *pfile = launcher_pid_path(fname);

	unlink(pfile);
	g_free(pfile);
}

/*
 * ms_launcher_try_toggle_daemon - 尝试唤醒常驻启动器（优先统一 IPC）
 *
 * 优先向 --shell-daemon 投递 "launcher" 命令；若未启用统一守护，再回退到
 * 传统独立 --launcher-daemon 的 SIGUSR1 切换路径。
 */
bool ms_launcher_try_toggle_daemon(void)
{
	pid_t pid;

	if (ms_shell_ipc_send("launcher"))
		return true;
	pid = read_live_pid(LAUNCH_DAEMON_PID_FILE, "--launcher-daemon");
	if (pid <= 1)
		return false;
	return kill(pid, SIGUSR1) == 0;
}

static bool try_close_existing_launcher(void)
{
	pid_t pid = read_live_pid(LAUNCH_PID_FILE, "--launcher");

	if (pid <= 1)
		return false;
	kill(pid, SIGTERM);
	remove_pid_file(LAUNCH_PID_FILE);
	return true;
}

static void app_item_free(gpointer p)
{
	struct app_item *it = p;

	if (it->info)
		g_object_unref(it->info);
	g_free(it->haystack);
	g_free(it);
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

static GtkWidget *make_circle_icon_widget(const char *id,
					  const char *circle_dir)
{
	char stem[MS_ICON_ID_MAX];
	char *dot;
	char *cpath;
	GdkPixbuf *pb;
	GdkTexture *tex;
	GtkWidget *img;

	if (!id || circle_dir[0] == '\0')
		return NULL;
	snprintf(stem, sizeof(stem), "%s", id);
	dot = strrchr(stem, '.');
	if (dot)
		*dot = '\0';
	cpath = g_strdup_printf("%s/%s.png", circle_dir, stem);
	if (!g_file_test(cpath, G_FILE_TEST_IS_REGULAR)) {
		g_free(cpath);
		return NULL;
	}
	pb = ms_thumb_load_cached(cpath, 52, 52, true);
	g_free(cpath);
	if (!pb)
		return NULL;

	G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	tex = gdk_texture_new_for_pixbuf(pb);
	G_GNUC_END_IGNORE_DEPRECATIONS
	g_object_unref(pb);
	/* 锁定像素尺寸，避免随应用名长度伸缩 */
	img = gtk_image_new_from_paintable(GDK_PAINTABLE(tex));
	g_object_unref(tex);
	gtk_image_set_pixel_size(GTK_IMAGE(img), 52);
	gtk_widget_set_size_request(img, 52, 52);
	gtk_widget_set_halign(img, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(img, FALSE);
	gtk_widget_set_vexpand(img, FALSE);
	return img;
}

static GtkWidget *make_app_icon_widget(GAppInfo *info, const char *circle_dir)
{
	GtkWidget *img;
	GIcon *gicon;

	img = make_circle_icon_widget(g_app_info_get_id(info), circle_dir);
	if (img)
		return img;
	gicon = g_app_info_get_icon(info);
	if (gicon) {
		img = gtk_image_new_from_gicon(gicon);
		gtk_image_set_pixel_size(GTK_IMAGE(img), 52);
		gtk_widget_set_size_request(img, 52, 52);
		gtk_widget_set_halign(img, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
		return img;
	}
	return make_micon("apps", 26);
}

static void fill_item_icon(struct app_item *it, const char *circle_dir)
{
	GtkWidget *old;
	GtkWidget *ico;

	if (!it || it->icon_loaded || !it->ico_slot)
		return;
	while ((old = gtk_widget_get_first_child(it->ico_slot)) != NULL)
		gtk_box_remove(GTK_BOX(it->ico_slot), old);
	ico = make_app_icon_widget(it->info, circle_dir);
	gtk_widget_set_halign(ico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(it->ico_slot), ico);
	it->icon_loaded = true;
}

/*
 * load_icons_idle_cb - 主循环空闲时分批解码剩余应用图标
 *
 * 每帧仅解码 LAUNCH_ICON_BATCH (12) 枚图标，让出主线程处理键盘与滚动事件；
 * 全部目标图标就绪后调用 ms_trim_heap() 立即归还解码峰值堆页。
 */
static gboolean load_icons_idle_cb(gpointer data)
{
	struct launcher_state *st = data;
	guint loaded = 0;
	guint limit;

	if (!st->items) {
		st->icon_idle_id = 0;
		return G_SOURCE_REMOVE;
	}
	limit = st->icon_target < st->items->len ? st->icon_target
						 : st->items->len;
	while (st->icon_next < limit && loaded < LAUNCH_ICON_BATCH) {
		struct app_item *it = g_ptr_array_index(st->items,
							st->icon_next);

		++st->icon_next;
		if (!it->icon_loaded) {
			fill_item_icon(it, st->circle_dir);
			++loaded;
		}
	}
	if (st->icon_next >= limit) {
		st->icon_idle_id = 0;
		ms_trim_heap();
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void schedule_icon_loader(struct launcher_state *st, gint prio)
{
	guint limit;

	if (st->icon_idle_id) {
		g_source_remove(st->icon_idle_id);
		st->icon_idle_id = 0;
	}
	if (!st->items)
		return;
	limit = st->icon_target < st->items->len ? st->icon_target
						 : st->items->len;
	if (st->icon_next < limit)
		st->icon_idle_id = g_idle_add_full(prio, load_icons_idle_cb,
						   st, NULL);
}

static void ensure_initial_icons(struct launcher_state *st, guint limit)
{
	guint i;

	if (!st->items)
		return;
	if (limit > st->items->len)
		limit = st->items->len;
	for (i = 0; i < limit; ++i) {
		struct app_item *it = g_ptr_array_index(st->items, i);

		if (!it->icon_loaded)
			fill_item_icon(it, st->circle_dir);
	}
}

static void dismiss_launcher(struct launcher_state *st)
{
	if (!st->win)
		return;
	st->preedit_active = false;
	if (st->daemon_mode) {
		gtk_widget_set_visible(st->win, FALSE);
		ms_trim_heap();
	} else {
		gtk_window_close(GTK_WINDOW(st->win));
	}
}

static void detach_launch_session(gpointer user_data)
{
	(void)user_data;
	(void)setsid();
}

/*
 * launch_app_isolated - 在独立会话 cgroup 中启动桌面应用
 *
 * --shell-daemon 常经 systemd-run 托管运行；若直接调用 g_app_info_launch()，
 * 被拉起的应用（如 VMware、浏览器等）会继承守护进程 cgroup，导致重启壳层时
 * 被 systemd KillMode=control-group 连带终止。优先委托 Niri 合成器或独立
 * systemd transient scope 启动，不可用时再回退 g_app_info_launch()。
 */
static void launch_app_isolated(GAppInfo *info)
{
	const char *dfile;
	const char *niri_sock;
	char *gio;

	if (!info)
		return;
	if (!G_IS_DESKTOP_APP_INFO(info)) {
		g_app_info_launch(info, NULL, NULL, NULL);
		return;
	}
	dfile = g_desktop_app_info_get_filename(G_DESKTOP_APP_INFO(info));
	if (!dfile || dfile[0] == '\0') {
		g_app_info_launch(info, NULL, NULL, NULL);
		return;
	}
	gio = g_find_program_in_path("gio");
	if (!gio) {
		g_app_info_launch(info, NULL, NULL, NULL);
		return;
	}

	niri_sock = g_getenv("NIRI_SOCKET");
	if (niri_sock && niri_sock[0] != '\0') {
		char *niri = g_find_program_in_path("niri");

		if (niri) {
			char *argv[9];
			int status = 0;
			bool ok;

			argv[0] = niri;
			argv[1] = (char *)"msg";
			argv[2] = (char *)"action";
			argv[3] = (char *)"spawn";
			argv[4] = (char *)"--";
			argv[5] = gio;
			argv[6] = (char *)"launch";
			argv[7] = (char *)dfile;
			argv[8] = NULL;
			ok = g_spawn_sync(NULL, argv, NULL,
					  G_SPAWN_STDOUT_TO_DEV_NULL |
					  G_SPAWN_STDERR_TO_DEV_NULL,
					  NULL, NULL, NULL, NULL,
					  &status, NULL) && status == 0;
			g_free(niri);
			if (ok) {
				g_free(gio);
				return;
			}
		}
	}

	{
		char *sdrun = g_find_program_in_path("systemd-run");

		if (sdrun) {
			char *argv[9];
			bool ok;

			argv[0] = sdrun;
			argv[1] = (char *)"--user";
			argv[2] = (char *)"--scope";
			argv[3] = (char *)"--quiet";
			argv[4] = (char *)"--";
			argv[5] = gio;
			argv[6] = (char *)"launch";
			argv[7] = (char *)dfile;
			argv[8] = NULL;
			ok = g_spawn_async(NULL, argv, NULL,
					   G_SPAWN_STDOUT_TO_DEV_NULL |
					   G_SPAWN_STDERR_TO_DEV_NULL,
					   detach_launch_session, NULL,
					   NULL, NULL);
			g_free(sdrun);
			if (ok) {
				g_free(gio);
				return;
			}
		}
	}

	g_free(gio);
	g_app_info_launch(info, NULL, NULL, NULL);
}

static void launch_and_close(struct launcher_state *st, GAppInfo *info)
{
	launch_app_isolated(info);
	dismiss_launcher(st);
}

static void on_app_clicked(GtkButton *btn, gpointer data)
{
	struct launcher_state *st = data;
	GAppInfo *info = g_object_get_data(G_OBJECT(btn), "app-info");

	launch_and_close(st, info);
}

static void on_close_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	dismiss_launcher((struct launcher_state *)data);
}

static void clear_selected_style(struct launcher_state *st)
{
	if (!st->vis_items || st->sel_idx < 0 ||
	    (guint)st->sel_idx >= st->vis_items->len)
		return;
	{
		struct app_item *it = g_ptr_array_index(st->vis_items,
							(guint)st->sel_idx);

		if (it && it->btn)
			gtk_widget_remove_css_class(it->btn, "selected");
	}
}

static void scroll_selected_into_view(struct launcher_state *st)
{
	struct app_item *it;
	GtkWidget *parent;
	GtkAdjustment *vadj;
	graphene_rect_t r;
	double cur;
	double page;
	double top;
	double bot;

	if (!st->vis_items || !st->scr || !st->flow || st->sel_idx < 0 ||
	    (guint)st->sel_idx >= st->vis_items->len)
		return;
	it = g_ptr_array_index(st->vis_items, (guint)st->sel_idx);
	parent = it && it->btn ? gtk_widget_get_parent(it->btn) : NULL;
	if (!parent)
		return;
	if (!gtk_widget_compute_bounds(parent, st->flow, &r))
		return;
	vadj = gtk_scrolled_window_get_vadjustment(
		GTK_SCROLLED_WINDOW(st->scr));
	if (!vadj)
		return;
	cur = gtk_adjustment_get_value(vadj);
	page = gtk_adjustment_get_page_size(vadj);
	top = (double)r.origin.y;
	bot = top + (double)r.size.height;
	if (top - 8.0 < cur)
		gtk_adjustment_set_value(vadj, top > 8.0 ? top - 8.0 : 0.0);
	else if (page > 0.0 && bot + 8.0 > cur + page)
		gtk_adjustment_set_value(vadj, bot + 8.0 - page);
}

static void set_selected_idx(struct launcher_state *st, int idx, bool scroll_to)
{
	int n;
	struct app_item *it;

	clear_selected_style(st);
	n = st->vis_items ? (int)st->vis_items->len : 0;
	if (n <= 0 || idx < 0) {
		st->sel_idx = -1;
		return;
	}
	if (idx >= n)
		idx = n - 1;
	st->sel_idx = idx;
	it = g_ptr_array_index(st->vis_items, (guint)idx);
	if (!it)
		return;
	if (!it->icon_loaded)
		fill_item_icon(it, st->circle_dir);
	if (it->btn)
		gtk_widget_add_css_class(it->btn, "selected");
	if (scroll_to)
		scroll_selected_into_view(st);
}

/*
 * move_selection - 按 4 列网格步长移动键盘选中项
 *
 * 处理末行不满 4 列时的下移边界：若当前不在最后一行但 cur + 4 越界，则自动
 * 吸附到最后一项（n - 1），避免末行右侧列按方向下键毫无响应。
 */
static void move_selection(struct launcher_state *st, int delta)
{
	int n = st->vis_items ? (int)st->vis_items->len : 0;
	int cur = st->sel_idx;
	int next;

	if (n <= 0)
		return;
	if (cur < 0) {
		set_selected_idx(st, 0, true);
		return;
	}
	if (delta == LAUNCH_COLS) {
		if (cur + LAUNCH_COLS < n)
			next = cur + LAUNCH_COLS;
		else if ((cur / LAUNCH_COLS) < ((n - 1) / LAUNCH_COLS))
			next = n - 1;
		else
			next = cur;
	} else if (delta == -LAUNCH_COLS) {
		next = cur >= LAUNCH_COLS ? cur - LAUNCH_COLS : cur;
	} else {
		next = cur + delta;
		if (next < 0)
			next = 0;
		else if (next >= n)
			next = n - 1;
	}
	if (next != cur)
		set_selected_idx(st, next, true);
}

static void launch_selected_app(struct launcher_state *st)
{
	struct app_item *it;

	if (!st->vis_items || st->vis_items->len == 0)
		return;
	if (st->sel_idx < 0 || (guint)st->sel_idx >= st->vis_items->len)
		st->sel_idx = 0;
	it = g_ptr_array_index(st->vis_items, (guint)st->sel_idx);
	if (it)
		launch_and_close(st, it->info);
}

static void filter_apps(struct launcher_state *st, const char *query)
{
	char *q = g_utf8_strdown(query ? query : "", -1);
	GtkAdjustment *vadj;
	guint i;
	int visible = 0;
	char buf[128];

	clear_selected_style(st);
	st->sel_idx = -1;
	if (st->vis_items)
		g_ptr_array_set_size(st->vis_items, 0);

	g_strstrip(q);
	for (i = 0; i < st->items->len; ++i) {
		struct app_item *it = g_ptr_array_index(st->items, i);
		bool show = q[0] == '\0' || strstr(it->haystack, q) != NULL;
		GtkWidget *parent = gtk_widget_get_parent(it->btn);

		if (parent)
			gtk_widget_set_visible(parent, show);
		if (!show)
			continue;
		if (st->vis_items)
			g_ptr_array_add(st->vis_items, it);
		if (!it->icon_loaded && visible < (int)LAUNCH_INITIAL_SYNC)
			fill_item_icon(it, st->circle_dir);
		++visible;
	}
	g_free(q);
	if (st->scr) {
		vadj = gtk_scrolled_window_get_vadjustment(
			GTK_SCROLLED_WINDOW(st->scr));
		if (vadj)
			gtk_adjustment_set_value(vadj, 0.0);
	}
	if (visible > 0)
		set_selected_idx(st, 0, false);
	snprintf(buf, sizeof(buf),
		 MS_TR("共 %d 个应用 · 方向键选择 · Enter 启动 · Esc 关闭",
		       "%d apps · Arrows to pick · Enter launch · Esc close"),
		 visible);
	gtk_label_set_text(GTK_LABEL(st->count_lbl), buf);
}

static void on_search_changed(GtkEditable *ed, gpointer data)
{
	struct launcher_state *st = data;

	filter_apps(st, gtk_editable_get_text(ed));
}

static void on_search_activate(GtkEntry *ed, gpointer data)
{
	(void)ed;
	launch_selected_app((struct launcher_state *)data);
}

static void on_preedit_changed(GtkText *text, const char *preedit,
			       gpointer data)
{
	struct launcher_state *st = data;

	(void)text;
	st->preedit_active = preedit && preedit[0] != '\0';
}

static bool is_modifier_keyval(guint kv)
{
	return kv == GDK_KEY_Shift_L || kv == GDK_KEY_Shift_R ||
	       kv == GDK_KEY_Control_L || kv == GDK_KEY_Control_R ||
	       kv == GDK_KEY_Alt_L || kv == GDK_KEY_Alt_R ||
	       kv == GDK_KEY_Super_L || kv == GDK_KEY_Super_R ||
	       kv == GDK_KEY_Meta_L || kv == GDK_KEY_Meta_R ||
	       kv == GDK_KEY_Caps_Lock || kv == GDK_KEY_Num_Lock;
}

static bool entry_has_focus(struct launcher_state *st)
{
	GtkEditable *del;
	GtkWidget *foc;

	if (!st->win || !st->entry)
		return false;
	foc = gtk_window_get_focus(GTK_WINDOW(st->win));
	if (!foc)
		return false;
	if (foc == st->entry)
		return true;
	del = gtk_editable_get_delegate(GTK_EDITABLE(st->entry));
	return del && foc == GTK_WIDGET(del);
}

/*
 * on_key_pressed - 窗口捕获阶段（GTK_PHASE_CAPTURE）键盘分发器
 *
 * 为何必须在捕获阶段拦截：焦点常驻搜索框 GtkEntry，若等冒泡阶段处理，
 * 方向键/Tab 会被输入框吃掉；同时必须先检查 preedit_active，确保 fcitx5
 * 等中文输入法组合候选期间方向键与回车完整归输入法处理。
 */
static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
			       guint keycode, GdkModifierType state,
			       gpointer data)
{
	struct launcher_state *st = data;
	const char *txt = st->entry ?
			  gtk_editable_get_text(GTK_EDITABLE(st->entry)) : "";
	bool empty_q = !txt || txt[0] == '\0';
	bool has_mod = (state & (GDK_CONTROL_MASK | GDK_ALT_MASK |
				 GDK_SUPER_MASK | GDK_SHIFT_MASK)) != 0;
	int n = st->vis_items ? (int)st->vis_items->len : 0;

	(void)ctrl;
	(void)keycode;
	/* 输入法预编辑活跃时完整放行给 IME（如 fcitx5 选词/上屏） */
	if (st->preedit_active)
		return FALSE;

	if (keyval == GDK_KEY_Escape) {
		dismiss_launcher(st);
		return TRUE;
	}
	if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) &&
	    !has_mod) {
		launch_selected_app(st);
		return TRUE;
	}
	if (keyval == GDK_KEY_ISO_Left_Tab) {
		if (n > 0) {
			int cur = st->sel_idx >= 0 ? st->sel_idx : 0;

			set_selected_idx(st, (cur - 1 + n) % n, true);
		}
		return TRUE;
	}
	if (keyval == GDK_KEY_Tab && !has_mod) {
		if (n > 0) {
			int cur = st->sel_idx >= 0 ? st->sel_idx : 0;

			set_selected_idx(st, (cur + 1) % n, true);
		}
		return TRUE;
	}
	/* 未按修饰键时，方向键在全列表与搜索结果下均直接移动网格选中项 */
	if (!has_mod) {
		if (keyval == GDK_KEY_Down || keyval == GDK_KEY_KP_Down) {
			move_selection(st, n > LAUNCH_COLS ? LAUNCH_COLS : 1);
			return TRUE;
		}
		if (keyval == GDK_KEY_Up || keyval == GDK_KEY_KP_Up) {
			move_selection(st, n > LAUNCH_COLS ? -LAUNCH_COLS : -1);
			return TRUE;
		}
		if (keyval == GDK_KEY_Right || keyval == GDK_KEY_KP_Right) {
			move_selection(st, 1);
			return TRUE;
		}
		if (keyval == GDK_KEY_Left || keyval == GDK_KEY_KP_Left) {
			move_selection(st, -1);
			return TRUE;
		}
		if (keyval == GDK_KEY_Home && empty_q && n > 0) {
			set_selected_idx(st, 0, true);
			return TRUE;
		}
		if (keyval == GDK_KEY_End && empty_q && n > 0) {
			set_selected_idx(st, n - 1, true);
			return TRUE;
		}
	}
	if (st->entry && !is_modifier_keyval(keyval) && !entry_has_focus(st))
		gtk_entry_grab_focus_without_selecting(GTK_ENTRY(st->entry));
	return FALSE;
}

static gboolean on_daemon_close_req(GtkWindow *win, gpointer data)
{
	(void)win;
	dismiss_launcher((struct launcher_state *)data);
	return TRUE;
}

static gint cmp_app_info(gconstpointer a, gconstpointer b)
{
	GAppInfo *aa = (GAppInfo *)a;
	GAppInfo *bb = (GAppInfo *)b;

	return g_utf8_collate(g_app_info_get_display_name(aa),
			      g_app_info_get_display_name(bb));
}

static void append_app_tile(struct launcher_state *st, GAppInfo *info,
			    bool sync_icon)
{
	const char *name = g_app_info_get_display_name(info);
	const char *desc = g_app_info_get_description(info);
	const char *exe = g_app_info_get_executable(info);
	struct app_item *it;
	GtkWidget *vbox;
	GtkWidget *slot;
	GtkWidget *lbl;
	GtkWidget *btn;
	GtkWidget *child;
	char *joined;

	if (!name || name[0] == '\0')
		return;
	vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_halign(vbox, GTK_ALIGN_CENTER);

	slot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_size_request(slot, 52, 52);
	gtk_widget_set_halign(slot, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(slot, GTK_ALIGN_CENTER);

	lbl = gtk_label_new(name);
	gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(lbl), 14);
	gtk_widget_add_css_class(lbl, "ms-launch-name");

	gtk_box_append(GTK_BOX(vbox), slot);
	gtk_box_append(GTK_BOX(vbox), lbl);

	btn = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(btn), vbox);
	gtk_widget_add_css_class(btn, "ms-app-tile");
	gtk_widget_set_focusable(btn, FALSE);
	gtk_widget_set_valign(btn, GTK_ALIGN_START);
	gtk_widget_set_vexpand(btn, FALSE);
	gtk_widget_set_cursor_from_name(btn, "pointer");
	g_object_set_data(G_OBJECT(btn), "app-info", info);
	g_signal_connect(btn, "clicked", G_CALLBACK(on_app_clicked), st);
	gtk_flow_box_append(GTK_FLOW_BOX(st->flow), btn);

	child = gtk_widget_get_parent(btn);
	if (child) {
		gtk_widget_set_focusable(child, FALSE);
		gtk_widget_set_valign(child, GTK_ALIGN_START);
		gtk_widget_set_vexpand(child, FALSE);
	}

	it = g_new0(struct app_item, 1);
	it->info = g_object_ref(info);
	it->btn = btn;
	it->ico_slot = slot;
	joined = g_strdup_printf("%s %s %s", name,
				 desc ? desc : "", exe ? exe : "");
	it->haystack = g_utf8_strdown(joined, -1);
	g_free(joined);
	if (sync_icon)
		fill_item_icon(it, st->circle_dir);
	g_ptr_array_add(st->items, it);
}

static void populate_apps(struct launcher_state *st)
{
	GList *all = g_app_info_get_all();
	GList *l;
	guint idx = 0;

	st->circle_dir[0] = '\0';
	ms_icon_output_dir(st->circle_dir, sizeof(st->circle_dir));
	all = g_list_sort(all, cmp_app_info);

	for (l = all; l; l = l->next) {
		GAppInfo *info = G_APP_INFO(l->data);
		bool sync_icon;

		if (!g_app_info_should_show(info))
			continue;
		sync_icon = !st->daemon_mode && idx < LAUNCH_INITIAL_SYNC;
		append_app_tile(st, info, sync_icon);
		++idx;
	}
	g_list_free_full(all, g_object_unref);
	st->icon_next = 0;
	st->apps_dirty = false;
	filter_apps(st, "");
	/*
	 * 守护态隐藏期间仅预热首屏图标并立即回收临时堆页，避免常驻阶段
	 * 提前解码全部离屏应用纹理；首次弹出后再异步补齐其余图标。
	 */
	if (st->daemon_mode && (!st->win || !gtk_widget_get_visible(st->win))) {
		st->icon_target = LAUNCH_INITIAL_SYNC;
		ms_trim_heap();
	} else {
		st->icon_target = st->items->len;
		schedule_icon_loader(st, G_PRIORITY_DEFAULT_IDLE);
	}
}

static void repopulate_apps(struct launcher_state *st)
{
	GtkWidget *child;

	if (st->icon_idle_id) {
		g_source_remove(st->icon_idle_id);
		st->icon_idle_id = 0;
	}
	st->sel_idx = -1;
	st->preedit_active = false;
	if (st->vis_items)
		g_ptr_array_set_size(st->vis_items, 0);
	while ((child = gtk_widget_get_first_child(st->flow)) != NULL)
		gtk_flow_box_remove(GTK_FLOW_BOX(st->flow), child);
	g_ptr_array_set_size(st->items, 0);
	populate_apps(st);
}

static void apply_launcher_adaptive_size(struct launcher_state *st)
{
	int lw = 680;
	int lh = 520;
	int mon_w = 0;
	int mon_h = 0;

	if (!st || !st->root)
		return;
	if (ms_ui_monitor_logical_size(st->win, &mon_w, &mon_h)) {
		int avail_w = mon_w - 32;
		int avail_h = mon_h - (st->cfg.bar_height +
				       st->cfg.margin_top + 14) - 24;

		if (avail_w > 0 && lw > avail_w)
			lw = avail_w < 360 ? 360 : avail_w;
		if (avail_h > 0 && lh > avail_h)
			lh = avail_h < 280 ? 280 : avail_h;
	}
	gtk_widget_set_size_request(st->root, lw, lh);
}

static void present_launcher(struct launcher_state *st)
{
	GtkAdjustment *vadj;

	if (st->apps_dirty)
		repopulate_apps(st);
	ensure_initial_icons(st, LAUNCH_INITIAL_SYNC);
	st->icon_target = st->items->len;
	if (st->icon_next < st->items->len)
		schedule_icon_loader(st, G_PRIORITY_DEFAULT_IDLE);

	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->entry),
		ms_tr("搜索应用名称或命令...", "Search apps or commands..."));
	if (gtk_editable_get_text(GTK_EDITABLE(st->entry))[0] != '\0')
		gtk_editable_set_text(GTK_EDITABLE(st->entry), "");
	else
		filter_apps(st, "");

	vadj = gtk_scrolled_window_get_vadjustment(
		GTK_SCROLLED_WINDOW(st->scr));
	if (vadj)
		gtk_adjustment_set_value(vadj, 0.0);

	if (gtk_layer_is_supported()) {
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 14);
		gtk_layer_set_keyboard_mode(
			GTK_WINDOW(st->win),
			GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
	}
	apply_launcher_adaptive_size(st);
	st->preedit_active = false;
	gtk_widget_set_visible(st->win, TRUE);
	gtk_window_present(GTK_WINDOW(st->win));
	gtk_entry_grab_focus_without_selecting(GTK_ENTRY(st->entry));
}

static gboolean on_bg_refresh_timer(gpointer data)
{
	struct launcher_state *st = data;

	st->refresh_id = 0;
	if (!st->apps_dirty || !st->win)
		return G_SOURCE_REMOVE;
	if (!gtk_widget_get_visible(st->win))
		repopulate_apps(st);
	return G_SOURCE_REMOVE;
}

/*
 * on_apps_dir_changed - 监听 .desktop 目录增删改并防抖标记重建
 *
 * 安装/卸载软件常瞬间触发大量文件事件，合并至 1.2s 后且仅当窗口隐藏时
 * 在后台静默重建列表（可见期间延后至下次弹出），避免界面中途闪屏跳动。
 */
static void on_apps_dir_changed(GFileMonitor *mon, GFile *f, GFile *other,
				GFileMonitorEvent ev, gpointer data)
{
	struct launcher_state *st = data;

	(void)mon;
	(void)f;
	(void)other;
	if (ev != G_FILE_MONITOR_EVENT_CREATED &&
	    ev != G_FILE_MONITOR_EVENT_DELETED &&
	    ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT &&
	    ev != G_FILE_MONITOR_EVENT_MOVED_IN &&
	    ev != G_FILE_MONITOR_EVENT_MOVED_OUT)
		return;
	st->apps_dirty = true;
	if (!st->daemon_mode)
		return;
	if (st->refresh_id)
		g_source_remove(st->refresh_id);
	st->refresh_id = g_timeout_add(1200, on_bg_refresh_timer, st);
}

static void attach_app_dir_monitors(struct launcher_state *st)
{
	GPtrArray *dirs = ms_icon_collect_app_dirs();
	guint i;

	st->app_mons = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < dirs->len; ++i) {
		const char *path = g_ptr_array_index(dirs, i);
		GFile *gf = g_file_new_for_path(path);
		GFileMonitor *m = g_file_monitor_directory(
			gf, G_FILE_MONITOR_NONE, NULL, NULL);

		g_object_unref(gf);
		if (!m)
			continue;
		g_signal_connect(m, "changed",
				 G_CALLBACK(on_apps_dir_changed), st);
		g_ptr_array_add(st->app_mons, m);
	}
	g_ptr_array_unref(dirs);
}

static void reload_launcher_theme(void *data)
{
	struct launcher_state *st = data;

	ms_config_load(&st->cfg);
	ms_palette_generate(&st->cfg, &st->pal);
	if (st->css)
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	if (st->win && gtk_layer_is_supported())
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 14);
}

static gboolean on_daemon_sigusr1(gpointer data)
{
	struct launcher_state *st = data;

	if (!st->win)
		return G_SOURCE_CONTINUE;
	if (gtk_widget_get_visible(st->win))
		dismiss_launcher(st);
	else
		present_launcher(st);
	return G_SOURCE_CONTINUE;
}

static gboolean on_launcher_sigusr2(gpointer data)
{
	reload_launcher_theme(data);
	return G_SOURCE_CONTINUE;
}

static gboolean on_daemon_sigterm(gpointer data)
{
	struct launcher_state *st = data;

	if (st->app)
		g_application_quit(G_APPLICATION(st->app));
	return G_SOURCE_REMOVE;
}

static void cleanup_launcher_state(struct launcher_state *st)
{
	guint i;

	if (st->cleaned_up)
		return;
	st->cleaned_up = true;

	if (st->icon_idle_id) {
		g_source_remove(st->icon_idle_id);
		st->icon_idle_id = 0;
	}
	if (st->refresh_id) {
		g_source_remove(st->refresh_id);
		st->refresh_id = 0;
	}
	if (st->sig_usr1) {
		g_source_remove(st->sig_usr1);
		st->sig_usr1 = 0;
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
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->app_mons) {
		for (i = 0; i < st->app_mons->len; ++i)
			g_file_monitor_cancel(
				G_FILE_MONITOR(g_ptr_array_index(
					st->app_mons, i)));
		g_clear_pointer(&st->app_mons, g_ptr_array_unref);
	}
	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->css));
		g_object_unref(st->css);
		st->css = NULL;
	}
	g_clear_pointer(&st->vis_items, g_ptr_array_unref);
	g_clear_pointer(&st->items, g_ptr_array_unref);
	if (!st->embedded)
		remove_pid_file(st->daemon_mode ? LAUNCH_DAEMON_PID_FILE
						: LAUNCH_PID_FILE);
}

static void on_launcher_destroy(GtkWidget *w, gpointer data)
{
	(void)w;
	cleanup_launcher_state((struct launcher_state *)data);
}

static void on_app_shutdown(GApplication *app, gpointer data)
{
	(void)app;
	cleanup_launcher_state((struct launcher_state *)data);
}

static void build_launcher_window(GtkApplication *app,
				  struct launcher_state *st)
{
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *sbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *close_btn = gtk_button_new();
	GtkEventController *key = gtk_event_controller_key_new();

	st->win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(st->win), "Material Shell 启动器");
	gtk_window_set_decorated(GTK_WINDOW(st->win), FALSE);
	gtk_window_set_resizable(GTK_WINDOW(st->win), FALSE);
	gtk_widget_add_css_class(st->win, "ms-window");
	gtk_widget_add_css_class(st->win, "ms-cal-window");

	if (gtk_layer_is_supported()) {
		gtk_layer_init_for_window(GTK_WINDOW(st->win));
		gtk_layer_set_layer(GTK_WINDOW(st->win),
				    GTK_LAYER_SHELL_LAYER_OVERLAY);
		gtk_layer_set_namespace(GTK_WINDOW(st->win),
					"material-shell-launcher");
		gtk_layer_set_anchor(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_margin(GTK_WINDOW(st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     st->cfg.bar_height +
				     st->cfg.margin_top + 14);
		gtk_layer_set_keyboard_mode(
			GTK_WINDOW(st->win),
			GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
	}

	gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
	g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), st);
	gtk_widget_add_controller(st->win, key);
	g_signal_connect(st->win, "destroy",
			 G_CALLBACK(on_launcher_destroy), st);
	if (st->daemon_mode)
		g_signal_connect(st->win, "close-request",
				 G_CALLBACK(on_daemon_close_req), st);

	st->root = root;
	gtk_widget_add_css_class(root, "ms-launch-root");
	apply_launcher_adaptive_size(st);

	gtk_widget_add_css_class(sbar, "ms-search-bar");
	st->entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(
		GTK_ENTRY(st->entry),
		ms_tr("搜索应用名称或命令...", "Search apps or commands..."));
	gtk_widget_set_hexpand(st->entry, TRUE);
	gtk_widget_add_css_class(st->entry, "ms-search-entry");
	g_signal_connect(st->entry, "changed",
			 G_CALLBACK(on_search_changed), st);
	g_signal_connect(st->entry, "activate",
			 G_CALLBACK(on_search_activate), st);
	{
		GtkEditable *del =
			gtk_editable_get_delegate(GTK_EDITABLE(st->entry));

		if (del)
			g_signal_connect(del, "preedit-changed",
					 G_CALLBACK(on_preedit_changed), st);
	}

	gtk_button_set_child(GTK_BUTTON(close_btn), make_micon("close", 13));
	gtk_widget_set_focusable(close_btn, FALSE);
	gtk_widget_add_css_class(close_btn, "ms-win-btn");
	gtk_widget_add_css_class(close_btn, "ms-win-close");
	gtk_widget_set_cursor_from_name(close_btn, "pointer");
	g_signal_connect(close_btn, "clicked",
			 G_CALLBACK(on_close_clicked), st);

	gtk_box_append(GTK_BOX(sbar), make_micon("search", 16));
	gtk_box_append(GTK_BOX(sbar), st->entry);
	gtk_box_append(GTK_BOX(sbar), close_btn);

	st->count_lbl = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->count_lbl), 0.0);
	gtk_widget_add_css_class(st->count_lbl, "ms-muted");

	st->flow = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(st->flow),
					GTK_SELECTION_NONE);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(st->flow), 10);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(st->flow), 10);
	gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(st->flow),
					       LAUNCH_COLS);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(st->flow),
					       LAUNCH_COLS);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(st->flow), TRUE);
	/* 单行搜索结果置顶紧排，避免 FlowBox 纵向拉伸卡片高度 */
	gtk_widget_set_valign(st->flow, GTK_ALIGN_START);
	gtk_widget_set_vexpand(st->flow, FALSE);

	st->scr = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(st->scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(st->scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(st->scr), st->flow);

	gtk_box_append(GTK_BOX(root), sbar);
	gtk_box_append(GTK_BOX(root), st->count_lbl);
	gtk_box_append(GTK_BOX(root), st->scr);
	gtk_window_set_child(GTK_WINDOW(st->win), root);
}

static void on_launcher_activate(GtkApplication *app, gpointer data)
{
	struct launcher_state *st = data;

	st->app = app;
	st->items = g_ptr_array_new_with_free_func(app_item_free);
	st->vis_items = g_ptr_array_new();
	st->sel_idx = -1;
	st->css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);

	build_launcher_window(app, st);
	populate_apps(st);

	st->sig_usr2 = g_unix_signal_add(SIGUSR2, on_launcher_sigusr2, st);
	st->cfg_mon = ms_theme_watch_settings(reload_launcher_theme, st);

	if (st->daemon_mode) {
		g_application_hold(G_APPLICATION(app));
		attach_app_dir_monitors(st);
		st->sig_usr1 = g_unix_signal_add(SIGUSR1,
						 on_daemon_sigusr1, st);
		st->sig_term = g_unix_signal_add(SIGTERM,
						 on_daemon_sigterm, st);
		st->sig_int = g_unix_signal_add(SIGINT,
						on_daemon_sigterm, st);
		save_pid_file(LAUNCH_DAEMON_PID_FILE);
		gtk_widget_set_visible(st->win, FALSE);
	} else {
		save_pid_file(LAUNCH_PID_FILE);
		present_launcher(st);
	}
}

static int run_launcher_app(const struct ms_config *cfg,
			    const struct ms_palette *pal,
			    bool daemon_mode)
{
	struct launcher_state *st = g_new0(struct launcher_state, 1);
	GtkApplication *app;
	int status;

	st->cfg = *cfg;
	st->pal = *pal;
	st->daemon_mode = daemon_mode;
	app = gtk_application_new(daemon_mode ? LAUNCH_DAEMON_APP_ID
					      : LAUNCH_APP_ID,
				  G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate",
			 G_CALLBACK(on_launcher_activate), st);
	g_signal_connect(app, "shutdown",
			 G_CALLBACK(on_app_shutdown), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	cleanup_launcher_state(st);
	g_object_unref(app);
	g_free(st);
	return status;
}

int ms_launcher_toggle(const struct ms_config *cfg,
		       const struct ms_palette *pal)
{
	if (ms_launcher_try_toggle_daemon())
		return 0;
	if (!cfg || !pal)
		return 1;
	if (try_close_existing_launcher())
		return 0;
	return run_launcher_app(cfg, pal, false);
}

int ms_launcher_daemon_run(const struct ms_config *cfg,
			   const struct ms_palette *pal)
{
	if (!cfg || !pal)
		return 1;
	if (read_live_pid(LAUNCH_DAEMON_PID_FILE, "--launcher-daemon") > 1)
		return 0;
	return run_launcher_app(cfg, pal, true);
}

struct ms_launcher_handle {
	struct launcher_state	*st;
};

struct ms_launcher_handle *ms_launcher_attach(GtkApplication *app,
					      const struct ms_config *cfg,
					      const struct ms_palette *pal)
{
	struct ms_launcher_handle *h;
	struct launcher_state *st;

	if (!app || !cfg || !pal)
		return NULL;
	h = g_new0(struct ms_launcher_handle, 1);
	st = g_new0(struct launcher_state, 1);
	h->st = st;
	st->app = app;
	st->cfg = *cfg;
	st->pal = *pal;
	st->daemon_mode = true;
	st->embedded = true;
	st->items = g_ptr_array_new_with_free_func(app_item_free);
	st->vis_items = g_ptr_array_new();
	st->sel_idx = -1;
	build_launcher_window(app, st);
	populate_apps(st);
	attach_app_dir_monitors(st);
	gtk_widget_set_visible(st->win, FALSE);
	return h;
}

void ms_launcher_daemon_toggle(struct ms_launcher_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->cleaned_up)
		return;
	if (gtk_widget_get_visible(h->st->win))
		dismiss_launcher(h->st);
	else
		present_launcher(h->st);
}

void ms_launcher_daemon_hide(struct ms_launcher_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->cleaned_up)
		return;
	if (gtk_widget_get_visible(h->st->win))
		dismiss_launcher(h->st);
}

bool ms_launcher_daemon_visible(const struct ms_launcher_handle *h)
{
	if (!h || !h->st || !h->st->win || h->st->cleaned_up)
		return false;
	return gtk_widget_get_visible(h->st->win);
}

void ms_launcher_daemon_reload(struct ms_launcher_handle *h,
			       const struct ms_config *cfg,
			       const struct ms_palette *pal)
{
	if (!h || !h->st || h->st->cleaned_up || !cfg || !pal)
		return;
	h->st->cfg = *cfg;
	h->st->pal = *pal;
	if (h->st->win && gtk_layer_is_supported())
		gtk_layer_set_margin(GTK_WINDOW(h->st->win),
				     GTK_LAYER_SHELL_EDGE_TOP,
				     h->st->cfg.bar_height +
				     h->st->cfg.margin_top + 14);
	if (h->st->entry) {
		gtk_entry_set_placeholder_text(
			GTK_ENTRY(h->st->entry),
			ms_tr("搜索应用名称或命令...",
			      "Search apps or commands..."));
		filter_apps(h->st, gtk_editable_get_text(
				GTK_EDITABLE(h->st->entry)));
	}
}

void ms_launcher_refresh_icons(struct ms_launcher_handle *h)
{
	struct launcher_state *st;
	char *query = NULL;

	if (!h || !h->st || h->st->cleaned_up || !h->st->flow)
		return;
	st = h->st;
	if (st->entry) {
		const char *cur = gtk_editable_get_text(
			GTK_EDITABLE(st->entry));

		query = g_strdup(cur);
	}
	repopulate_apps(st);
	if (query && query[0] != '\0')
		filter_apps(st, query);
	g_free(query);
}

/*
 * ms_launcher_detach - 从统一 --shell-daemon 卸载启动器并释放全部资源
 *
 * 必须在 gtk_window_destroy 前先断开与 h->st 绑定的信号句柄，防止 destroy
 * 回调再次进入 cleanup_launcher_state 或访问已释放状态结构。
 */
void ms_launcher_detach(struct ms_launcher_handle *h)
{
	GtkWidget *win;

	if (!h)
		return;
	if (h->st) {
		win = h->st->win;
		h->st->win = NULL;
		cleanup_launcher_state(h->st);
		if (win) {
			g_signal_handlers_disconnect_by_data(win, h->st);
			gtk_window_destroy(GTK_WINDOW(win));
		}
		g_free(h->st);
	}
	g_free(h);
}
