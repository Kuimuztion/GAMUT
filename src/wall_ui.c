/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * wall_ui.c - 设置中心「外观与壁纸」多视图选择页面 (静态壁纸 / 动态壁纸 Beta)
 *
 * 界面结构：
 *   - GtkStack 管理 home / static / live 三个子视图（关闭动画实现瞬切）。
 *   - 静态/动态壁纸目录扫描与 16:9 缩略图解码均通过工作线程池 + 取消令牌
 *     (thumb_batch) 异步完成，切页或关窗时安全取消并主动触发 ms_trim_heap()。
 *   - 切换动态壁纸仅对静态封面采样一次 Material 3 色板，并明确展示 Beta 徽章与
 *     场景壁纸兼容提示文案。
 */
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "palette.h"
#include "render.h"
#include "shell_ipc.h"
#include "thumbs.h"
#include "wall_lib.h"
#include "wall_ui.h"

#define WALL_UI_THUMB_W		240	/* 缩略图解码宽（16:9，清晰省内存） */
#define WALL_UI_THUMB_H		135	/* 缩略图解码高度（16:9） */
#define WALL_UI_WORKERS		2	/* 并发磁盘缩略图解码线程数 */

static const int rotate_mins_table[5] = { 2, 6, 10, 20, 30 };

/* 16:9 高度随宽度等比自适应布局回调 */
static GtkSizeRequestMode ratio_get_mode(GtkWidget *w)
{
	(void)w;
	return GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void ratio_measure(GtkWidget *w, GtkOrientation ori, int for_size,
			  int *min, int *nat, int *min_bl, int *nat_bl)
{
	(void)w;
	*min_bl = -1;
	*nat_bl = -1;
	if (ori == GTK_ORIENTATION_HORIZONTAL) {
		*min = 146;
		*nat = 220;
		return;
	}
	if (for_size > 0) {
		int h = (for_size * 9 + 8) / 16;

		if (h < 82)
			h = 82;
		if (h > 260)
			h = 260;
		*min = h;
		*nat = h;
	} else {
		*min = 82;
		*nat = 124;
	}
}

static void ratio_allocate(GtkWidget *w, int width, int height, int baseline)
{
	GtkWidget *ch = gtk_widget_get_first_child(w);

	if (ch && gtk_widget_should_layout(ch))
		gtk_widget_allocate(ch, width, height, baseline, NULL);
}

/* 单个壁纸缩略图卡片的按钮/图像槽位与去重键（静态为路径，动态为项目目录） */
struct wall_card_slot {
	GtkWidget	*btn;
	GtkWidget	*pic;
	char		key[MS_PATH_MAX];
};

/* 异步缩略图批次控制块：由主线程与工作线程共享，借原子 refcnt/cancelled 同步 */
struct thumb_batch {
	gint			refcnt;
	gint			cancelled;
	gint			next_idx;
	gint			remaining;
	size_t			total;
	bool			is_live;
	struct wall_ui_state	*st;
	char			**img_paths;
};

struct thumb_res {
	struct thumb_batch	*batch;
	size_t			idx;
	GdkPixbuf		*pb;
};

struct wall_alive_guard {
	gint	refcnt;
	gint	alive;
};

struct static_scan_job {
	struct wall_ui_state		*st;
	char				root_dir[MS_PATH_MAX];
	struct ms_static_wall_list	list;
	struct wall_alive_guard		*guard;
};

struct live_scan_job {
	struct wall_ui_state		*st;
	struct ms_config		cfg_snap;
	struct ms_live_wall_list	list;
	bool				detected_now;
	int				ret;
	struct wall_alive_guard		*guard;
};

struct wall_ui_state {
	GtkWidget			*root;
	GtkWidget			*stack;
	struct ms_config		*cfg;
	struct ms_wall_ui_hooks		hooks;
	struct wall_alive_guard		*guard;
	bool				syncing;

	/* 主页控件 */
	GtkWidget			*static_badge;
	GtkWidget			*live_badge;
	GtkWidget			*rot_dd;
	GtkWidget			*rot_sw;
	GtkWidget			*cur_kind_pill;
	GtkWidget			*cur_name_lbl;

	/* 静态壁纸子页 */
	GtkWidget			*static_flow;
	GtkWidget			*static_cnt_lbl;
	GtkWidget			*static_dir_sub;
	GtkWidget			*static_empty_lbl;
	struct wall_card_slot		*static_cards;
	size_t				static_cnt;
	struct thumb_batch		*static_batch;
	bool				static_scanning;
	bool				static_loaded;

	/* 动态壁纸子页 */
	GtkWidget			*live_flow;
	GtkWidget			*live_cnt_lbl;
	GtkWidget			*live_path_lbl;
	GtkWidget			*live_empty_lbl;
	struct ms_live_wall_list	live_list;
	struct wall_card_slot		*live_cards;
	size_t				live_cnt;
	struct thumb_batch		*live_batch;
	uint64_t			live_last_sig;
	bool				live_scanning;
	bool				live_loaded;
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

static void notify_status(struct wall_ui_state *st, const char *msg)
{
	if (st->hooks.on_status && msg)
		st->hooks.on_status(msg, st->hooks.user_data);
}

static void notify_apply(struct wall_ui_state *st, bool save_now,
			 bool reload_bar)
{
	if (st->hooks.on_apply)
		st->hooks.on_apply(save_now, reload_bar, st->hooks.user_data);
}

static void guard_unref(struct wall_alive_guard *g)
{
	if (g && g_atomic_int_dec_and_test(&g->refcnt))
		g_free(g);
}

static void batch_unref(struct thumb_batch *b)
{
	size_t i;

	if (!b || !g_atomic_int_dec_and_test(&b->refcnt))
		return;
	if (b->img_paths) {
		for (i = 0; i < b->total; ++i)
			g_free(b->img_paths[i]);
		g_free(b->img_paths);
	}
	g_free(b);
}

static void cancel_batch(struct thumb_batch **slot)
{
	if (*slot) {
		g_atomic_int_set(&(*slot)->cancelled, 1);
		(*slot)->st = NULL;
		batch_unref(*slot);
		*slot = NULL;
	}
}

static void clear_flowbox(GtkWidget *fb)
{
	GtkWidget *ch;

	if (!fb)
		return;
	while ((ch = gtk_widget_get_first_child(fb)) != NULL)
		gtk_flow_box_remove(GTK_FLOW_BOX(fb), ch);
}

static void refresh_card_highlights(struct wall_ui_state *st)
{
	size_t i;

	for (i = 0; i < st->static_cnt; ++i) {
		bool eq = (st->cfg->wall_kind == MS_WALL_STATIC) &&
			  strcmp(st->static_cards[i].key,
				 st->cfg->wallpaper) == 0;

		if (eq)
			gtk_widget_add_css_class(st->static_cards[i].btn,
						 "active");
		else
			gtk_widget_remove_css_class(st->static_cards[i].btn,
						    "active");
	}
	for (i = 0; i < st->live_cnt; ++i) {
		bool eq = (st->cfg->wall_kind == MS_WALL_LIVE) &&
			  strcmp(st->live_cards[i].key,
				 st->cfg->live_wallpaper) == 0;

		if (eq)
			gtk_widget_add_css_class(st->live_cards[i].btn,
						 "active");
		else
			gtk_widget_remove_css_class(st->live_cards[i].btn,
						    "active");
	}
}

/* ---------- 异步缩略图加载池 ---------- */

static gboolean on_thumb_ready(gpointer data)
{
	struct thumb_res *res = data;
	struct thumb_batch *b = res->batch;
	struct wall_ui_state *st = b->st;

	if (!g_atomic_int_get(&b->cancelled) && st && res->pb) {
		struct wall_card_slot *arr = b->is_live ? st->live_cards :
							  st->static_cards;
		size_t cnt = b->is_live ? st->live_cnt : st->static_cnt;

		if (res->idx < cnt && arr[res->idx].pic) {
			GdkTexture *tex;

			G_GNUC_BEGIN_IGNORE_DEPRECATIONS
			tex = gdk_texture_new_for_pixbuf(res->pb);
			G_GNUC_END_IGNORE_DEPRECATIONS
			gtk_picture_set_paintable(
				GTK_PICTURE(arr[res->idx].pic),
				GDK_PAINTABLE(tex));
			g_object_unref(tex);
		}
	}
	if (res->pb)
		g_object_unref(res->pb);
	if (g_atomic_int_dec_and_test(&b->remaining))
		ms_trim_heap();
	batch_unref(b);
	g_free(res);
	return G_SOURCE_REMOVE;
}

/*
 * thumb_worker - 异步缩略图工作池：原子抢占下标解码并回投主线程
 *
 * 利用 g_atomic_int_add(&b->next_idx, 1) 实现无锁负载均衡；若用户提前切页或
 * 关窗（cancelled != 0），立即中止剩余解码并在最后一个任务结束时 trim 堆页。
 */
static gpointer thumb_worker(gpointer data)
{
	struct thumb_batch *b = data;

	while (!g_atomic_int_get(&b->cancelled)) {
		size_t idx = (size_t)g_atomic_int_add(&b->next_idx, 1);
		GdkPixbuf *pb;
		struct thumb_res *res;

		if (idx >= b->total)
			break;
		pb = b->img_paths[idx] ?
		     ms_thumb_load_cached(b->img_paths[idx], WALL_UI_THUMB_W,
					  WALL_UI_THUMB_H, false) : NULL;
		if (!pb) {
			if (g_atomic_int_dec_and_test(&b->remaining))
				ms_trim_heap();
			continue;
		}
		if (g_atomic_int_get(&b->cancelled)) {
			g_object_unref(pb);
			break;
		}
		res = g_new0(struct thumb_res, 1);
		g_atomic_int_inc(&b->refcnt);
		res->batch = b;
		res->idx = idx;
		res->pb = pb;
		g_idle_add(on_thumb_ready, res);
	}
	batch_unref(b);
	return NULL;
}

static void launch_thumb_batch(struct wall_ui_state *st, bool is_live,
			       char **paths, size_t total)
{
	struct thumb_batch *b;
	int workers;
	int i;

	cancel_batch(is_live ? &st->live_batch : &st->static_batch);
	if (total == 0) {
		g_free(paths);
		return;
	}
	b = g_new0(struct thumb_batch, 1);
	b->refcnt = 1;
	b->remaining = (gint)total;
	b->total = total;
	b->is_live = is_live;
	b->st = st;
	b->img_paths = paths;
	if (is_live)
		st->live_batch = b;
	else
		st->static_batch = b;

	workers = total < WALL_UI_WORKERS ? (int)total : WALL_UI_WORKERS;
	for (i = 0; i < workers; ++i) {
		GThread *th;

		g_atomic_int_inc(&b->refcnt);
		th = g_thread_new("ms-wall-thumb", thumb_worker, b);
		g_thread_unref(th);
	}
}

/* ---------- 卡片点击应用：静态壁纸 / 动态壁纸 ---------- */

static void on_static_card_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;
	const char *path = g_object_get_data(G_OBJECT(btn), "wall-key");
	struct ms_rgb seeds[MS_SEED_COUNT];
	double luma = st->cfg->wall_luma;
	bool set_desk = (st->cfg->module_flags & MS_MOD_APPLY_WALL) != 0;
	char tpath[MS_PATH_MAX];
	const char *sample_src = path;
	int wret = 0;

	if (!path || path[0] == '\0')
		return;
	/* 先行触发桌面壁纸圆形扩张（<1ms IPC），与下方取色并行零停顿 */
	if (set_desk)
		wret = ms_wallpaper_apply_desktop(path);
	/* 优先从已生成的 240x135 缩略图高速取色（<3ms），免二次解码 4K 原图 */
	if (ms_thumb_cache_path(path, WALL_UI_THUMB_W, WALL_UI_THUMB_H, false,
				tpath, sizeof(tpath)) == 0 &&
	    g_file_test(tpath, G_FILE_TEST_IS_REGULAR))
		sample_src = tpath;
	if (ms_palette_sample_image(sample_src, seeds, &luma) == 0 ||
	    (sample_src != path &&
	     ms_palette_sample_image(path, seeds, &luma) == 0)) {
		memcpy(st->cfg->seeds, seeds, sizeof(seeds));
		st->cfg->wall_luma = luma;
	}
	st->cfg->wall_kind = MS_WALL_STATIC;
	snprintf(st->cfg->wallpaper, sizeof(st->cfg->wallpaper), "%s", path);
	ms_config_save(st->cfg);

	ms_wall_ui_sync(st->root);
	notify_apply(st, true, false);
	if (set_desk && wret == 0)
		notify_status(st, ms_tr(
			"已切换静态壁纸并同步 Material 3 配色",
			"Static wallpaper applied with Material 3 palette"));
	else if (set_desk)
		notify_status(st, ms_tr(
			"已切换静态壁纸配色（桌面壁纸工具不可用）",
			"Palette updated (desktop wallpaper backend missing)"));
	else
		notify_status(st, ms_tr(
			"已按静态壁纸更新 Material 3 配色",
			"Updated Material 3 palette from static wallpaper"));
}

/*
 * on_live_card_clicked - 应用选中的 Wallpaper Engine 动态壁纸
 *
 * 严格遵循单次静态取色策略：仅在切换瞬间对 preview 静态图采样 M3 种子色，
 * 随后保存配置并经 --wallpaper-daemon 热切渲染，播放期间绝不动态抖动配色。
 */
static void on_live_card_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;
	const char *dir = g_object_get_data(G_OBJECT(btn), "wall-key");
	const struct ms_live_wall_item *item = NULL;
	struct ms_rgb seeds[MS_SEED_COUNT];
	double luma = st->cfg->wall_luma;
	bool set_desk = (st->cfg->module_flags & MS_MOD_APPLY_WALL) != 0;
	size_t i;
	int wret = 0;

	if (!dir || dir[0] == '\0')
		return;
	for (i = 0; i < st->live_list.count; ++i) {
		if (strcmp(st->live_list.items[i].dir, dir) == 0) {
			item = &st->live_list.items[i];
			break;
		}
	}
	if (!item)
		return;

	st->cfg->wall_kind = MS_WALL_LIVE;
	snprintf(st->cfg->live_wallpaper, sizeof(st->cfg->live_wallpaper),
		 "%s", item->dir);
	snprintf(st->cfg->live_preview, sizeof(st->cfg->live_preview),
		 "%s", item->preview);

	/* 仅在选中该动态壁纸时单次静态取色，播放期间绝不动态采色 */
	if (ms_wall_sample_live_palette(item, seeds, &luma) == 0) {
		memcpy(st->cfg->seeds, seeds, sizeof(seeds));
		st->cfg->wall_luma = luma;
	}
	ms_config_save(st->cfg);

	if (set_desk)
		wret = ms_wall_daemon_apply_live(st->cfg);
	ms_wall_ui_sync(st->root);
	notify_apply(st, true, false);
	if (set_desk && wret == 0)
		notify_status(st, ms_tr(
			"已启用自研动态壁纸（桌面与 Overview）并同步配色",
			"Live wallpaper applied to desktop & Overview"));
	else if (set_desk)
		notify_status(st, ms_tr(
			"启动自研动态壁纸渲染守护失败",
			"Failed to start built-in live wallpaper daemon"));
	else
		notify_status(st, ms_tr(
			"已选择动态壁纸并完成单次静态 Material 配色",
			"Live wallpaper selected with static M3 palette"));
}

/* ---------- 静态壁纸异步递归扫描（~/Pictures/Wallpapers 子目录） ---------- */

static GtkWidget *make_wall_card_frame(GtkWidget **pic_out)
{
	GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *pic = gtk_picture_new();

	gtk_widget_set_layout_manager(
		frame, gtk_custom_layout_new(ratio_get_mode,
					     ratio_measure, ratio_allocate));
	gtk_widget_set_overflow(frame, GTK_OVERFLOW_HIDDEN);
	gtk_widget_set_hexpand(frame, TRUE);
	gtk_widget_add_css_class(frame, "ms-wall-thumb");

	gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_COVER);
	gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
	gtk_box_append(GTK_BOX(frame), pic);
	*pic_out = pic;
	return frame;
}

static void build_static_cards(struct wall_ui_state *st,
			       const struct ms_static_wall_list *list)
{
	char root[MS_PATH_MAX] = "";
	size_t rlen;
	char **paths = NULL;
	char cnt_buf[48];
	size_t i;

	ms_wall_static_dir_for_cfg(st->cfg, root, sizeof(root));
	rlen = strlen(root);

	cancel_batch(&st->static_batch);
	clear_flowbox(st->static_flow);
	free(st->static_cards);
	st->static_cards = NULL;
	st->static_cnt = 0;

	snprintf(cnt_buf, sizeof(cnt_buf), MS_TR("%zu 张", "%zu images"),
		 list->count);
	gtk_label_set_text(GTK_LABEL(st->static_cnt_lbl), cnt_buf);
	gtk_widget_set_visible(st->static_empty_lbl, list->count == 0);
	if (list->count == 0)
		return;

	st->static_cards = calloc(list->count, sizeof(*st->static_cards));
	paths = g_new0(char *, list->count);
	if (!st->static_cards) {
		g_free(paths);
		return;
	}

	for (i = 0; i < list->count; ++i) {
		const char *p = list->paths[i];
		const char *rel = p;
		GtkWidget *pic = NULL;
		GtkWidget *frame = make_wall_card_frame(&pic);
		GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		GtkWidget *lbl;
		GtkWidget *btn;
		char *base = g_path_get_basename(p);
		char *dir_rel = NULL;
		struct wall_card_slot *slot = &st->static_cards[i];

		if (rlen > 0 && strncmp(p, root, rlen) == 0 && p[rlen] == '/')
			rel = p + rlen + 1;
		if (strchr(rel, '/') != NULL)
			dir_rel = g_path_get_dirname(rel);

		lbl = gtk_label_new(base);
		gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(lbl), 20);
		gtk_widget_add_css_class(lbl, "ms-wall-name");
		gtk_box_append(GTK_BOX(vbox), frame);
		gtk_box_append(GTK_BOX(vbox), lbl);
		if (dir_rel && strcmp(dir_rel, ".") != 0) {
			GtkWidget *sub = gtk_label_new(dir_rel);

			gtk_label_set_ellipsize(GTK_LABEL(sub),
						PANGO_ELLIPSIZE_MIDDLE);
			gtk_widget_add_css_class(sub, "ms-wall-sub");
			gtk_box_append(GTK_BOX(vbox), sub);
		}
		g_free(dir_rel);
		g_free(base);

		btn = gtk_button_new();
		gtk_button_set_child(GTK_BUTTON(btn), vbox);
		gtk_widget_add_css_class(btn, "ms-wall-card");
		gtk_widget_set_valign(btn, GTK_ALIGN_START);
		set_pointer(btn);

		slot->btn = btn;
		slot->pic = pic;
		snprintf(slot->key, sizeof(slot->key), "%s", p);
		g_object_set_data(G_OBJECT(btn), "wall-key", slot->key);
		g_signal_connect(btn, "clicked",
				 G_CALLBACK(on_static_card_clicked), st);
		gtk_flow_box_append(GTK_FLOW_BOX(st->static_flow), btn);
		paths[i] = g_strdup(p);
	}
	st->static_cnt = list->count;
	refresh_card_highlights(st);
	launch_thumb_batch(st, false, paths, list->count);
}

static gboolean on_static_scan_done(gpointer data)
{
	struct static_scan_job *job = data;

	if (g_atomic_int_get(&job->guard->alive)) {
		struct wall_ui_state *st = job->st;

		st->static_scanning = false;
		st->static_loaded = true;
		build_static_cards(st, &job->list);
	}
	ms_static_wall_list_destroy(&job->list);
	guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer static_scan_worker(gpointer data)
{
	struct static_scan_job *job = data;

	ms_wall_scan_static_dir(job->root_dir, &job->list);
	g_idle_add(on_static_scan_done, job);
	return NULL;
}

static void start_static_scan(struct wall_ui_state *st)
{
	struct static_scan_job *job;
	GThread *th;

	if (st->static_scanning)
		return;
	st->static_scanning = true;
	job = g_new0(struct static_scan_job, 1);
	job->st = st;
	ms_wall_static_dir_for_cfg(st->cfg, job->root_dir,
				   sizeof(job->root_dir));
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	ms_static_wall_list_init(&job->list);
	th = g_thread_new("ms-static-scan", static_scan_worker, job);
	g_thread_unref(th);
}

static void on_static_dir_picked(GObject *src, GAsyncResult *res,
				 gpointer data)
{
	struct wall_ui_state *st = data;
	GtkFileDialog *dlg = GTK_FILE_DIALOG(src);
	GFile *folder = gtk_file_dialog_select_folder_finish(dlg, res, NULL);
	char *path;

	if (!folder)
		return;
	path = g_file_get_path(folder);
	g_object_unref(folder);
	if (!path || !g_file_test(path, G_FILE_TEST_IS_DIR)) {
		g_free(path);
		return;
	}
	snprintf(st->cfg->static_wall_dir, sizeof(st->cfg->static_wall_dir),
		 "%s", path);
	ms_config_save(st->cfg);
	if (st->static_dir_sub)
		gtk_label_set_text(GTK_LABEL(st->static_dir_sub), path);
	st->static_loaded = false;
	start_static_scan(st);
	notify_status(st, ms_tr(
		"已更新静态壁纸目录并写入用户配置，正在扫描...",
		"Static wallpaper directory saved to config, scanning..."));
	g_free(path);
}

static void on_choose_static_dir_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;
	GtkFileDialog *dlg = gtk_file_dialog_new();
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(btn));
	GtkWindow *win = GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL;
	char cur_dir[MS_PATH_MAX];

	gtk_file_dialog_set_title(dlg, ms_tr(
		"选择静态壁纸目录", "Select Static Wallpaper Directory"));
	if (ms_wall_static_dir_for_cfg(st->cfg, cur_dir,
				       sizeof(cur_dir)) == 0 &&
	    g_file_test(cur_dir, G_FILE_TEST_IS_DIR)) {
		GFile *init = g_file_new_for_path(cur_dir);

		gtk_file_dialog_set_initial_folder(dlg, init);
		g_object_unref(init);
	}
	gtk_file_dialog_select_folder(dlg, win, NULL,
				      on_static_dir_picked, st);
	g_object_unref(dlg);
}

/* ---------- 动态壁纸异步扫描（缓存 Steam 路径，后续仅检查新增） ---------- */

static const char *live_type_badge_text(enum ms_live_wall_type t)
{
	switch (t) {
	case MS_LIVE_VIDEO:
		return ms_tr("视频", "Video");
	case MS_LIVE_SCENE:
		return ms_tr("场景", "Scene");
	case MS_LIVE_WEB:
		return ms_tr("网页", "Web");
	default:
		return ms_tr("动态", "Live");
	}
}

static void build_live_cards(struct wall_ui_state *st)
{
	char **paths = NULL;
	char cnt_buf[48];
	size_t i;

	cancel_batch(&st->live_batch);
	clear_flowbox(st->live_flow);
	free(st->live_cards);
	st->live_cards = NULL;
	st->live_cnt = 0;

	snprintf(cnt_buf, sizeof(cnt_buf), MS_TR("%zu 个", "%zu items"),
		 st->live_list.count);
	gtk_label_set_text(GTK_LABEL(st->live_cnt_lbl), cnt_buf);
	gtk_widget_set_visible(st->live_empty_lbl, st->live_list.count == 0);
	if (st->live_list.count == 0)
		return;

	st->live_cards = calloc(st->live_list.count, sizeof(*st->live_cards));
	paths = g_new0(char *, st->live_list.count);
	if (!st->live_cards) {
		g_free(paths);
		return;
	}

	for (i = 0; i < st->live_list.count; ++i) {
		const struct ms_live_wall_item *it = &st->live_list.items[i];
		GtkWidget *pic = NULL;
		GtkWidget *frame = make_wall_card_frame(&pic);
		GtkWidget *ov = gtk_overlay_new();
		GtkWidget *chip = gtk_label_new(live_type_badge_text(it->type));
		GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		GtkWidget *lbl = gtk_label_new(it->title);
		GtkWidget *btn = gtk_button_new();
		struct wall_card_slot *slot = &st->live_cards[i];

		gtk_overlay_set_child(GTK_OVERLAY(ov), frame);
		gtk_widget_add_css_class(chip, "ms-wall-type-chip");
		gtk_widget_set_halign(chip, GTK_ALIGN_END);
		gtk_widget_set_valign(chip, GTK_ALIGN_START);
		gtk_widget_set_margin_top(chip, 6);
		gtk_widget_set_margin_end(chip, 6);
		gtk_overlay_add_overlay(GTK_OVERLAY(ov), chip);

		gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(lbl), 20);
		gtk_widget_add_css_class(lbl, "ms-wall-name");
		gtk_box_append(GTK_BOX(vbox), ov);
		gtk_box_append(GTK_BOX(vbox), lbl);

		gtk_button_set_child(GTK_BUTTON(btn), vbox);
		gtk_widget_add_css_class(btn, "ms-wall-card");
		gtk_widget_set_valign(btn, GTK_ALIGN_START);
		set_pointer(btn);

		slot->btn = btn;
		slot->pic = pic;
		snprintf(slot->key, sizeof(slot->key), "%s", it->dir);
		g_object_set_data(G_OBJECT(btn), "wall-key", slot->key);
		g_signal_connect(btn, "clicked",
				 G_CALLBACK(on_live_card_clicked), st);
		gtk_flow_box_append(GTK_FLOW_BOX(st->live_flow), btn);
		paths[i] = it->preview[0] != '\0' ? g_strdup(it->preview) :
						    NULL;
	}
	st->live_cnt = st->live_list.count;
	refresh_card_highlights(st);
	launch_thumb_batch(st, true, paths, st->live_list.count);
}

static gboolean on_live_scan_done(gpointer data)
{
	struct live_scan_job *job = data;

	if (g_atomic_int_get(&job->guard->alive)) {
		struct wall_ui_state *st = job->st;
		char disp[MS_PATH_MAX];

		st->live_scanning = false;
		if (job->ret == 0) {
			if (job->detected_now ||
			    strcmp(st->cfg->steam_we_dir,
				   job->cfg_snap.steam_we_dir) != 0 ||
			    strcmp(st->cfg->steam_we_assets,
				   job->cfg_snap.steam_we_assets) != 0) {
				snprintf(st->cfg->steam_we_dir,
					 sizeof(st->cfg->steam_we_dir), "%s",
					 job->cfg_snap.steam_we_dir);
				snprintf(st->cfg->steam_we_assets,
					 sizeof(st->cfg->steam_we_assets),
					 "%s", job->cfg_snap.steam_we_assets);
				ms_config_save(st->cfg);
			}
			ms_wall_display_path(st->cfg->steam_we_dir,
					     disp, sizeof(disp));
			gtk_label_set_text(GTK_LABEL(st->live_path_lbl), disp);

			/* 仅在首次加载或检测到新增/删除壁纸时重建卡片网格 */
			if (!st->live_loaded ||
			    job->list.dir_sig != st->live_last_sig) {
				ms_live_wall_list_destroy(&st->live_list);
				st->live_list = job->list;
				memset(&job->list, 0, sizeof(job->list));
				st->live_last_sig = st->live_list.dir_sig;
				st->live_loaded = true;
				build_live_cards(st);
			} else {
				refresh_card_highlights(st);
			}
		} else {
			gtk_label_set_text(
				GTK_LABEL(st->live_path_lbl),
				ms_tr("未检测到 Steam Wallpaper Engine 目录",
				      "Steam Wallpaper Engine not found"));
			gtk_label_set_text(GTK_LABEL(st->live_cnt_lbl),
					   ms_tr("0 个", "0 items"));
			gtk_widget_set_visible(st->live_empty_lbl, TRUE);
		}
	}
	ms_live_wall_list_destroy(&job->list);
	guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer live_scan_worker(gpointer data)
{
	struct live_scan_job *job = data;

	job->ret = ms_wall_ensure_steam_we(&job->cfg_snap, &job->detected_now);
	if (job->ret == 0)
		job->ret = ms_wall_scan_live_dir(job->cfg_snap.steam_we_dir,
						 &job->list);
	g_idle_add(on_live_scan_done, job);
	return NULL;
}

static void start_live_scan(struct wall_ui_state *st)
{
	struct live_scan_job *job;
	GThread *th;

	if (st->live_scanning)
		return;
	st->live_scanning = true;
	job = g_new0(struct live_scan_job, 1);
	job->st = st;
	job->cfg_snap = *st->cfg;
	g_atomic_int_inc(&st->guard->refcnt);
	job->guard = st->guard;
	ms_live_wall_list_init(&job->list);
	th = g_thread_new("ms-live-scan", live_scan_worker, job);
	g_thread_unref(th);
}

/* ---------- 导航与定时轮换回调 ---------- */

static void on_open_static_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;

	(void)btn;
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack), "static");
	start_static_scan(st);
}

static void on_open_live_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;

	(void)btn;
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack), "live");
	start_live_scan(st);
}

static void on_back_home_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;

	(void)btn;
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack), "home");
	/* 返回主页立即释放离屏壁纸卡片纹理与解码批次，降低常驻堆占用 */
	cancel_batch(&st->static_batch);
	cancel_batch(&st->live_batch);
	clear_flowbox(st->static_flow);
	g_clear_pointer(&st->static_cards, g_free);
	st->static_cnt = 0;
	st->static_loaded = false;
	clear_flowbox(st->live_flow);
	g_clear_pointer(&st->live_cards, g_free);
	st->live_cnt = 0;
	st->live_loaded = false;
	ms_trim_heap();
}

static void on_refresh_static_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	start_static_scan(data);
}

static void on_refresh_live_clicked(GtkButton *btn, gpointer data)
{
	(void)btn;
	start_live_scan(data);
}

static void on_rotate_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct wall_ui_state *st = data;
	guint idx;

	(void)obj;
	(void)ps;
	if (st->syncing)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->rot_dd));
	if (idx < G_N_ELEMENTS(rotate_mins_table)) {
		st->cfg->wall_rotate_min = rotate_mins_table[idx];
		ms_config_save(st->cfg);
		notify_apply(st, true, false);
		notify_status(st, ms_tr(
			"已更新定时随机更换壁纸间隔",
			"Updated wallpaper auto-rotate interval"));
	}
}

static gboolean on_rotate_sw_set(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct wall_ui_state *st = data;

	(void)sw;
	if (st->syncing)
		return FALSE;
	st->cfg->wall_auto_rotate = state ? true : false;
	ms_config_save(st->cfg);
	notify_apply(st, true, false);
	notify_status(st, state ?
		      ms_tr("已开启定时随机自动更换壁纸",
			    "Enabled scheduled random wallpaper rotation") :
		      ms_tr("已关闭定时随机自动更换壁纸",
			    "Disabled scheduled wallpaper rotation"));
	return FALSE;
}

static void on_rotate_now_clicked(GtkButton *btn, gpointer data)
{
	struct wall_ui_state *st = data;
	struct ms_palette pal;

	(void)btn;
	if (ms_wall_rotate_once(st->cfg, &pal, true) == 0) {
		ms_wall_ui_sync(st->root);
		notify_apply(st, false, false);
		notify_status(st, ms_tr(
			"已随机切换壁纸并同步 Material 3 配色",
			"Switched to a random wallpaper with M3 theme"));
	} else {
		notify_status(st, ms_tr(
			"未找到可轮换的壁纸文件",
			"No wallpapers found for rotation"));
	}
}

/* ---------- Material 3 页面构造 ---------- */

static GtkWidget *make_scroll_box(GtkWidget **body_out)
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

/* 构造独立 Material 3 Beta 徽章，明确标注动态壁纸仍处于测试迭代期 */
static GtkWidget *make_beta_badge(void)
{
	GtkWidget *lbl = gtk_label_new("Beta");

	gtk_widget_add_css_class(lbl, "ms-beta-badge");
	gtk_widget_set_valign(lbl, GTK_ALIGN_CENTER);
	return lbl;
}

static GtkWidget *make_tile_row_ex(const char *icon, const char *title,
				   GtkWidget *title_badge, const char *sub,
				   const char *note, const char *pos_cls,
				   GtkWidget *ctrl)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(icon, 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *trow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl = gtk_label_new(sub);

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos_cls);
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 36, 36);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_box_append(GTK_BOX(trow), tl);
	if (title_badge)
		gtk_box_append(GTK_BOX(trow), title_badge);

	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_widget_set_valign(txt, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(txt), trow);
	if (sub && sub[0] != '\0')
		gtk_box_append(GTK_BOX(txt), sl);
	if (note && note[0] != '\0') {
		GtkWidget *nl = gtk_label_new(note);

		gtk_label_set_xalign(GTK_LABEL(nl), 0.0);
		gtk_label_set_wrap(GTK_LABEL(nl), TRUE);
		gtk_widget_add_css_class(nl, "ms-compat-note");
		gtk_box_append(GTK_BOX(txt), nl);
	}

	gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), ctrl);
	return row;
}

static GtkWidget *make_tile_row(const char *icon, const char *title,
				const char *sub, const char *pos_cls,
				GtkWidget *ctrl)
{
	return make_tile_row_ex(icon, title, NULL, sub, NULL, pos_cls, ctrl);
}

static GtkWidget *make_nav_pill_btn(const char *label, GCallback cb,
				    struct wall_ui_state *st)
{
	GtkWidget *btn = gtk_button_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *lbl = gtk_label_new(label);
	GtkWidget *arr = make_micon("chevron_right", 13);

	gtk_box_append(GTK_BOX(row), lbl);
	gtk_box_append(GTK_BOX(row), arr);
	gtk_button_set_child(GTK_BUTTON(btn), row);
	gtk_widget_add_css_class(btn, "ms-tonal");
	set_pointer(btn);
	g_signal_connect(btn, "clicked", cb, st);
	return btn;
}

static GtkWidget *build_active_summary_bar(struct wall_ui_state *st)
{
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *cur_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *rot_now_btn = gtk_button_new_with_label(
		ms_tr("立即随机更换", "Shuffle Now"));

	gtk_widget_add_css_class(bar, "ms-tile");
	gtk_widget_add_css_class(bar, "ms-tile-single");
	st->cur_kind_pill = gtk_label_new("");
	gtk_widget_add_css_class(st->cur_kind_pill, "ms-badge");
	gtk_widget_add_css_class(st->cur_kind_pill, "ms-badge-sec");
	st->cur_name_lbl = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(st->cur_name_lbl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(st->cur_name_lbl),
				PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_set_hexpand(st->cur_name_lbl, TRUE);
	gtk_widget_add_css_class(st->cur_name_lbl, "ms-tile-title");

	gtk_widget_add_css_class(rot_now_btn, "ms-outlined");
	set_pointer(rot_now_btn);
	g_signal_connect(rot_now_btn, "clicked",
			 G_CALLBACK(on_rotate_now_clicked), st);
	gtk_box_append(GTK_BOX(cur_ctrl), rot_now_btn);

	gtk_box_append(GTK_BOX(bar), st->cur_kind_pill);
	gtk_box_append(GTK_BOX(bar), st->cur_name_lbl);
	gtk_box_append(GTK_BOX(bar), cur_ctrl);
	return bar;
}

static GtkWidget *build_home_view(struct wall_ui_state *st,
				  GtkWidget *top_content)
{
	GtkWidget *body;
	GtkWidget *page = make_scroll_box(&body);
	GtkWidget *grp = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *gtitle = gtk_label_new(
		ms_tr("壁纸选择与定时自动更换",
		      "Wallpapers & Scheduled Auto-Rotation"));
	GtkWidget *st_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *lv_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *rot_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	const char *dd_items[6];

	if (top_content)
		gtk_box_append(GTK_BOX(body), top_content);

	gtk_label_set_xalign(GTK_LABEL(gtitle), 0.0);
	gtk_widget_add_css_class(gtitle, "ms-group-title");
	gtk_box_append(GTK_BOX(grp), gtitle);

	st->static_badge = gtk_label_new(ms_tr("当前使用", "Active"));
	gtk_widget_add_css_class(st->static_badge, "ms-badge");
	gtk_widget_add_css_class(st->static_badge, "ms-badge-pri");
	gtk_box_append(GTK_BOX(st_ctrl), st->static_badge);
	{
		GtkWidget *dir_btn = gtk_button_new();
		GtkWidget *drow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

		gtk_box_append(GTK_BOX(drow), make_micon("folder_open", 12));
		gtk_box_append(GTK_BOX(drow), gtk_label_new(
			ms_tr("选择目录", "Folder")));
		gtk_button_set_child(GTK_BUTTON(dir_btn), drow);
		gtk_widget_add_css_class(dir_btn, "ms-outlined");
		set_pointer(dir_btn);
		g_signal_connect(dir_btn, "clicked",
				 G_CALLBACK(on_choose_static_dir_clicked), st);
		gtk_box_append(GTK_BOX(st_ctrl), dir_btn);
	}
	gtk_box_append(GTK_BOX(st_ctrl), make_nav_pill_btn(
		ms_tr("静态壁纸", "Static Wallpapers"),
		G_CALLBACK(on_open_static_clicked), st));
	gtk_box_append(GTK_BOX(grp), make_tile_row(
		"photo_library", ms_tr("静态壁纸", "Static Wallpapers"),
		ms_tr("预览并选择静态壁纸目录中的全部图片（支持自定义目录）",
		      "Preview & pick all images in your wallpaper directory"),
		"ms-tile-top", st_ctrl));

	st->live_badge = gtk_label_new(ms_tr("当前使用", "Active"));
	gtk_widget_add_css_class(st->live_badge, "ms-badge");
	gtk_widget_add_css_class(st->live_badge, "ms-badge-ter");
	gtk_box_append(GTK_BOX(lv_ctrl), st->live_badge);
	gtk_box_append(GTK_BOX(lv_ctrl), make_nav_pill_btn(
		ms_tr("动态壁纸", "Live Wallpapers"),
		G_CALLBACK(on_open_live_clicked), st));
	gtk_box_append(GTK_BOX(grp), make_tile_row_ex(
		"movie", ms_tr("动态壁纸", "Live Wallpapers"),
		make_beta_badge(),
		ms_tr("自动检测 Steam Wallpaper Engine，自研同步 Overview",
		      "Auto-detect Steam Wallpaper Engine with native render"),
		ms_tr("对于部分场景类型壁纸不一定完美兼容",
		      "Some Scene-type wallpapers may not be fully compatible"),
		"ms-tile-mid", lv_ctrl));

	dd_items[0] = ms_tr("2 分钟", "2 min");
	dd_items[1] = ms_tr("6 分钟", "6 min");
	dd_items[2] = ms_tr("10 分钟", "10 min");
	dd_items[3] = ms_tr("20 分钟", "20 min");
	dd_items[4] = ms_tr("30 分钟", "30 min");
	dd_items[5] = NULL;
	st->rot_dd = gtk_drop_down_new_from_strings(dd_items);
	set_pointer(st->rot_dd);
	g_signal_connect(st->rot_dd, "notify::selected",
			 G_CALLBACK(on_rotate_dd_changed), st);

	st->rot_sw = gtk_switch_new();
	set_pointer(st->rot_sw);
	gtk_widget_set_valign(st->rot_sw, GTK_ALIGN_CENTER);
	g_signal_connect(st->rot_sw, "state-set",
			 G_CALLBACK(on_rotate_sw_set), st);

	gtk_box_append(GTK_BOX(rot_ctrl), st->rot_dd);
	gtk_box_append(GTK_BOX(rot_ctrl), st->rot_sw);
	gtk_box_append(GTK_BOX(grp), make_tile_row(
		"shuffle", ms_tr("定时随机自动更换壁纸",
				 "Scheduled Random Wallpaper"),
		ms_tr("按设定间隔随机切换壁纸，仅在切换时静态取色一次",
		      "Rotate wallpaper on schedule with static M3 colors"),
		"ms-tile-bot", rot_ctrl));
	gtk_box_append(GTK_BOX(body), grp);
	gtk_box_append(GTK_BOX(body), build_active_summary_bar(st));
	return page;
}

static GtkWidget *make_subpage_header(struct wall_ui_state *st,
				      const char *title, bool show_beta,
				      const char *sub_init,
				      GtkWidget **cnt_out, GtkWidget **sub_out,
				      GCallback refresh_cb)
{
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *back_btn = gtk_button_new();
	GtkWidget *back_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *trow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *cnt = gtk_label_new("");
	GtkWidget *sl = gtk_label_new(sub_init);
	GtkWidget *ref_btn = gtk_button_new_with_label(
		ms_tr("刷新", "Refresh"));

	gtk_widget_add_css_class(bar, "ms-tile");
	gtk_widget_add_css_class(bar, "ms-tile-single");

	gtk_box_append(GTK_BOX(back_row), make_micon("arrow_back", 12));
	gtk_box_append(GTK_BOX(back_row), gtk_label_new(ms_tr("返回", "Back")));
	gtk_button_set_child(GTK_BUTTON(back_btn), back_row);
	gtk_widget_add_css_class(back_btn, "ms-tonal");
	gtk_widget_set_valign(back_btn, GTK_ALIGN_CENTER);
	set_pointer(back_btn);
	g_signal_connect(back_btn, "clicked",
			 G_CALLBACK(on_back_home_clicked), st);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_add_css_class(tl, "ms-brand-title");
	gtk_widget_add_css_class(cnt, "ms-badge");
	gtk_widget_add_css_class(cnt, "ms-badge-pri");
	gtk_box_append(GTK_BOX(trow), tl);
	if (show_beta)
		gtk_box_append(GTK_BOX(trow), make_beta_badge());
	gtk_box_append(GTK_BOX(trow), cnt);

	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(sl), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_box_append(GTK_BOX(txt), trow);
	gtk_box_append(GTK_BOX(txt), sl);

	gtk_widget_add_css_class(ref_btn, "ms-outlined");
	gtk_widget_set_valign(ref_btn, GTK_ALIGN_CENTER);
	set_pointer(ref_btn);
	g_signal_connect(ref_btn, "clicked", refresh_cb, st);

	gtk_box_append(GTK_BOX(bar), back_btn);
	gtk_box_append(GTK_BOX(bar), txt);
	gtk_box_append(GTK_BOX(bar), ref_btn);

	*cnt_out = cnt;
	if (sub_out)
		*sub_out = sl;
	return bar;
}

static GtkWidget *make_wall_flowbox(void)
{
	GtkWidget *fb = gtk_flow_box_new();

	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(fb), GTK_SELECTION_NONE);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(fb), 10);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(fb), 10);
	gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(fb), 3);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(fb), 4);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(fb), TRUE);
	return fb;
}

static GtkWidget *build_static_view(struct wall_ui_state *st)
{
	GtkWidget *body;
	GtkWidget *page = make_scroll_box(&body);
	char dir_buf[MS_PATH_MAX];
	GtkWidget *hdr;
	GtkWidget *dir_btn = gtk_button_new();
	GtkWidget *drow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

	if (ms_wall_static_dir_for_cfg(st->cfg, dir_buf,
				       sizeof(dir_buf)) != 0)
		snprintf(dir_buf, sizeof(dir_buf), "~/Pictures/Wallpapers");
	hdr = make_subpage_header(
		st, ms_tr("静态壁纸", "Static Wallpapers"), false, dir_buf,
		&st->static_cnt_lbl, &st->static_dir_sub,
		G_CALLBACK(on_refresh_static_clicked));

	gtk_box_append(GTK_BOX(drow), make_micon("folder_open", 12));
	gtk_box_append(GTK_BOX(drow), gtk_label_new(
		ms_tr("选择目录", "Folder")));
	gtk_button_set_child(GTK_BUTTON(dir_btn), drow);
	gtk_widget_add_css_class(dir_btn, "ms-outlined");
	gtk_widget_set_valign(dir_btn, GTK_ALIGN_CENTER);
	set_pointer(dir_btn);
	g_signal_connect(dir_btn, "clicked",
			 G_CALLBACK(on_choose_static_dir_clicked), st);
	gtk_box_append(GTK_BOX(hdr), dir_btn);

	st->static_flow = make_wall_flowbox();
	st->static_empty_lbl = gtk_label_new(ms_tr(
		"未在当前壁纸目录中找到图片文件，可点击「选择目录」切换",
		"No images found in current directory; choose another folder"));
	gtk_widget_add_css_class(st->static_empty_lbl, "ms-muted");
	gtk_widget_set_visible(st->static_empty_lbl, FALSE);

	gtk_box_append(GTK_BOX(body), hdr);
	gtk_box_append(GTK_BOX(body), st->static_empty_lbl);
	gtk_box_append(GTK_BOX(body), st->static_flow);
	return page;
}

static GtkWidget *build_live_view(struct wall_ui_state *st)
{
	GtkWidget *body;
	GtkWidget *page = make_scroll_box(&body);
	GtkWidget *hdr = make_subpage_header(
		st, ms_tr("动态壁纸", "Live Wallpapers"), true,
		ms_tr("正在检测 Steam Wallpaper Engine 动态壁纸...",
		      "Detecting Steam Wallpaper Engine library..."),
		&st->live_cnt_lbl, &st->live_path_lbl,
		G_CALLBACK(on_refresh_live_clicked));
	GtkWidget *notice = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *n_lbl = gtk_label_new(ms_tr(
		"对于部分场景类型壁纸不一定完美兼容",
		"Some Scene-type wallpapers may not be fully compatible"));

	gtk_widget_add_css_class(notice, "ms-compat-banner");
	gtk_label_set_xalign(GTK_LABEL(n_lbl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(n_lbl), TRUE);
	gtk_widget_set_hexpand(n_lbl, TRUE);
	gtk_box_append(GTK_BOX(notice), make_micon("info", 13));
	gtk_box_append(GTK_BOX(notice), n_lbl);

	st->live_flow = make_wall_flowbox();
	st->live_empty_lbl = gtk_label_new(ms_tr(
		"未找到 Steam Wallpaper Engine 创意工坊动态壁纸",
		"No Steam Wallpaper Engine workshop items found"));
	gtk_widget_add_css_class(st->live_empty_lbl, "ms-muted");
	gtk_widget_set_visible(st->live_empty_lbl, FALSE);

	gtk_box_append(GTK_BOX(body), hdr);
	gtk_box_append(GTK_BOX(body), notice);
	gtk_box_append(GTK_BOX(body), st->live_empty_lbl);
	gtk_box_append(GTK_BOX(body), st->live_flow);
	return page;
}

static void on_wall_ui_destroy(GtkWidget *w, gpointer data)
{
	struct wall_ui_state *st = data;

	(void)w;
	g_atomic_int_set(&st->guard->alive, 0);
	guard_unref(st->guard);
	st->guard = NULL;
	cancel_batch(&st->static_batch);
	cancel_batch(&st->live_batch);
	free(st->static_cards);
	free(st->live_cards);
	ms_live_wall_list_destroy(&st->live_list);
	g_free(st);
	ms_trim_heap();
}

GtkWidget *ms_wall_ui_create(GtkWidget *top_content, struct ms_config *cfg,
			     const struct ms_wall_ui_hooks *hooks)
{
	struct wall_ui_state *st;

	if (!cfg || !hooks)
		return NULL;
	st = g_new0(struct wall_ui_state, 1);
	st->cfg = cfg;
	st->hooks = *hooks;
	st->guard = g_new0(struct wall_alive_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	ms_live_wall_list_init(&st->live_list);

	st->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(st->stack),
				      GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_widget_set_vexpand(st->stack, TRUE);
	st->root = st->stack;

	gtk_stack_add_named(GTK_STACK(st->stack),
			    build_home_view(st, top_content), "home");
	gtk_stack_add_named(GTK_STACK(st->stack),
			    build_static_view(st), "static");
	gtk_stack_add_named(GTK_STACK(st->stack),
			    build_live_view(st), "live");
	gtk_stack_set_visible_child_name(GTK_STACK(st->stack), "home");

	g_object_set_data(G_OBJECT(st->root), "ms-wall-ui-state", st);
	g_signal_connect(st->root, "destroy",
			 G_CALLBACK(on_wall_ui_destroy), st);
	ms_wall_ui_sync(st->root);
	return st->root;
}

void ms_wall_ui_sync(GtkWidget *page)
{
	struct wall_ui_state *st;
	guint i;
	guint sel = 2; /* 默认 10 分钟 */

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "ms-wall-ui-state");
	if (!st)
		return;

	st->syncing = true;
	gtk_widget_set_visible(st->static_badge,
			       st->cfg->wall_kind == MS_WALL_STATIC);
	gtk_widget_set_visible(st->live_badge,
			       st->cfg->wall_kind == MS_WALL_LIVE);

	for (i = 0; i < G_N_ELEMENTS(rotate_mins_table); ++i) {
		if (rotate_mins_table[i] == st->cfg->wall_rotate_min) {
			sel = i;
			break;
		}
	}
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->rot_dd), sel);
	gtk_switch_set_active(GTK_SWITCH(st->rot_sw),
			      st->cfg->wall_auto_rotate ? TRUE : FALSE);

	if (st->cfg->wall_kind == MS_WALL_LIVE &&
	    st->cfg->live_wallpaper[0] != '\0') {
		struct ms_live_wall_item it;

		gtk_label_set_text(GTK_LABEL(st->cur_kind_pill),
				   ms_tr("动态壁纸", "Live"));
		if (ms_wall_load_live_item(st->cfg->live_wallpaper, &it) == 0)
			gtk_label_set_text(GTK_LABEL(st->cur_name_lbl),
					   it.title);
		else {
			char *b = g_path_get_basename(st->cfg->live_wallpaper);

			gtk_label_set_text(GTK_LABEL(st->cur_name_lbl), b);
			g_free(b);
		}
	} else {
		char *b = st->cfg->wallpaper[0] != '\0' ?
			  g_path_get_basename(st->cfg->wallpaper) :
			  g_strdup(ms_tr("未选择（默认 Material 种子色）",
					 "None (default Material seed)"));

		gtk_label_set_text(GTK_LABEL(st->cur_kind_pill),
				   ms_tr("静态壁纸", "Static"));
		gtk_label_set_text(GTK_LABEL(st->cur_name_lbl), b);
		g_free(b);
	}

	refresh_card_highlights(st);
	st->syncing = false;
}

void ms_wall_ui_show_home(GtkWidget *page)
{
	struct wall_ui_state *st;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "ms-wall-ui-state");
	if (st && st->stack)
		gtk_stack_set_visible_child_name(GTK_STACK(st->stack), "home");
}
