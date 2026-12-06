/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * icon_ui.c - 设置中心「应用图标」GTK4 管理页与单图标圆形化实验室
 *
 * 架构职责：
 *   - 概览页展示系统当前图标皮肤、巡检进度及输出尺寸/底盘策略/巡检间隔配置。
 *   - 实验室面板允许任选单个图标实时预览 4x SSAA 圆形化前后对比与形态诊断。
 *   - 应用列表按分类筛选并分批 idle 渲染（首批 12 条，后续每批 10 条），
 *     配合局部纹理缓存与 60ms 进度防抖，避免数百个桌面应用一次性撑爆 UI 帧率。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "icon_ui.h"
#include "icon_watch.h"
#include "icons.h"
#include "render.h"
#include "shell_ipc.h"
#include "thumbs.h"

#define IU_FILTER_ALL		0	/* 筛选全部已查验应用 */
#define IU_FILTER_CIRCLE	1	/* 仅看原生圆形图标 */
#define IU_FILTER_SQ_FIT	2	/* 仅看安全内切方图 */
#define IU_FILTER_SQ_CLIP	3	/* 仅看需留白缩入方图 */
#define IU_FILTER_BARE		4	/* 仅看无底盘纯 Logo */
#define IU_FILTER_APPLIED	5	/* 仅看已写用户 .desktop 生效项 */
#define IU_MAX_ROWS		200	/* 管理列表最大渲染行数防 UI 过长 */
#define IU_INITIAL_BATCH	12	/* 打开列表首批同步插入行数 */
#define IU_IDLE_BATCH		10	/* 空闲帧每批增量追加行数 */
#define IU_SUMMARY_DEBOUNCE_MS	60U	/* 统计栏合并刷新防抖时长（ms） */

struct icon_ui_ctx;

/* 界面与单图标异步测试线程共享的生命周期守卫 */
struct icon_ui_guard {
	gint			refcnt;
	gint			alive;
	struct icon_ui_ctx	*c;
};

/* 实验室单图标后台分析/渲染任务载荷，完成经 g_idle_add 回传主线程更新对比图 */
struct lab_job {
	struct icon_ui_guard	*guard;
	char			src[MS_PATH_MAX];
	char			out[MS_PATH_MAX];
	struct ms_config	cfg;
	struct ms_palette	pal;
	struct ms_icon_analysis	info;
	struct ms_rgb		plate;
	struct ms_rgb		ink;
	int			ret;
};

/* 图标管理页主上下文：协调托管 icon_watcher 线程、实验室预览与列表增量渲染 */
struct icon_ui_ctx {
	GtkWindow			*win;
	struct ms_config		*cfg;
	const struct ms_palette		*pal;
	ms_icon_ui_notify_fn		notify;
	void				*user_data;
	struct icon_ui_guard		*guard;
	struct ms_icon_watcher		*watcher;
	struct ms_icon_theme_info	theme;
	struct ms_icon_sched_stats	stats;
	GtkWidget			*stack;
	GtkWidget			*style_btns[2];
	GtkWidget			*size_btns[3];
	GtkWidget			*plate_btns[4];
	GtkWidget			*plate_row;
	GtkWidget			*interval_dd;
	bool				syncing_dd;
	GtkWidget			*theme_lbl;
	GtkWidget			*summary_lbl;
	GtkWidget			*overview_pbar;
	GtkWidget			*lab_orig_pic;
	GtkWidget			*lab_out_pic;
	GtkWidget			*lab_info_lbl;
	GtkWidget			*lab_path_lbl;
	char				lab_src[MS_PATH_MAX];
	char				lab_out[MS_PATH_MAX];
	bool				lab_ready;
	GtkWidget			*mgr_list_box;
	GtkWidget			*mgr_progress;
	GtkWidget			*mgr_pbar;
	GtkWidget			*filter_btns[6];
	int				filter;
	int				mgr_shown;
	size_t				render_cursor;
	guint				render_idle_id;
	guint				summary_timer_id;
	GHashTable			*tex_cache;
	bool				mgr_open;
	bool				mgr_dirty;
	struct ms_app_icon_list		apps;
};

static const int size_presets[3] = { 480, 256, 512 };
static const int interval_presets[4] = { 15, 30, 45, 60 };

static void guard_unref(struct icon_ui_guard *g)
{
	if (g && g_atomic_int_dec_and_test(&g->refcnt))
		g_free(g);
}

static void set_ptr(GtkWidget *w)
{
	gtk_widget_set_cursor_from_name(w, "pointer");
}

static void notify_msg(struct icon_ui_ctx *c, const char *msg, bool save)
{
	if (c->notify)
		c->notify(msg, save, c->user_data);
}

static GtkWidget *make_icon_lbl(const char *glyph, int pt)
{
	GtkWidget *lbl = gtk_label_new(NULL);
	char *mk = g_strdup_printf(
		"<span font_family='Material Icons Round' "
		"font_size='%dpt'>%s</span>", pt, glyph);

	gtk_label_set_markup(GTK_LABEL(lbl), mk);
	g_free(mk);
	return lbl;
}

static void set_active_btn(GtkWidget **btns, int cnt, int active)
{
	int i;

	for (i = 0; i < cnt; ++i) {
		if (!btns[i])
			continue;
		if (i == active)
			gtk_widget_add_css_class(btns[i], "active");
		else
			gtk_widget_remove_css_class(btns[i], "active");
	}
}

/*
 * load_picture_file_cached - 加载图标缩略图到 GtkPicture，46px 列表项走内存缓存
 *
 * 管理列表每行均展示原图与圆形图（46x46），筛选切换会重建行控件；缓存
 * 46px GdkTexture 后切筛选零磁盘解码，手动重生成时按路径精准失效单条。
 */
static void load_picture_file_cached(struct icon_ui_ctx *c, GtkWidget *pic,
				     const char *path, int sz)
{
	GdkTexture *tex;
	GdkPixbuf *pb;

	if (!path || path[0] == '\0') {
		gtk_picture_set_paintable(GTK_PICTURE(pic), NULL);
		return;
	}
	if (c && c->tex_cache && sz == 46) {
		tex = g_hash_table_lookup(c->tex_cache, path);
		if (tex) {
			gtk_picture_set_paintable(GTK_PICTURE(pic),
						  GDK_PAINTABLE(tex));
			return;
		}
	}
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
		gtk_picture_set_paintable(GTK_PICTURE(pic), NULL);
		return;
	}
	pb = ms_thumb_load_cached(path, sz, sz, true);
	if (!pb)
		return;
	G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	tex = gdk_texture_new_for_pixbuf(pb);
	G_GNUC_END_IGNORE_DEPRECATIONS
	g_object_unref(pb);
	gtk_picture_set_paintable(GTK_PICTURE(pic), GDK_PAINTABLE(tex));
	if (c && c->tex_cache && sz == 46)
		g_hash_table_insert(c->tex_cache, g_strdup(path), tex);
	else
		g_object_unref(tex);
}

static void load_picture_file(GtkWidget *pic, const char *path, int sz)
{
	load_picture_file_cached(NULL, pic, path, sz);
}

/* ---------- 1. 后台异步单图标工作台 ---------- */

static gboolean on_lab_done(gpointer data)
{
	struct lab_job *j = data;
	struct icon_ui_ctx *c = j->guard->c;
	char hex[16];
	char *info_txt;

	if (!g_atomic_int_get(&j->guard->alive) || !c)
		/* 界面已销毁，直接释放作业对象 */
		goto out_free;

	if (j->ret != 0) {
		notify_msg(c, "单图标 4x SSAA 圆形转换失败", false);
		/* 后台处理失败，保持界面可用并释放 */
		goto out_free;
	}

	snprintf(c->lab_src, sizeof(c->lab_src), "%s", j->src);
	snprintf(c->lab_out, sizeof(c->lab_out), "%s", j->out);
	c->lab_ready = true;
	load_picture_file(c->lab_orig_pic, c->lab_src, 88);
	load_picture_file(c->lab_out_pic, c->lab_out, 88);
	ms_rgb_to_hex(j->plate, hex, sizeof(hex));
	if (j->cfg.icon_style == MS_ICON_STYLE_MATERIAL) {
		char ink_hex[16];

		ms_rgb_to_hex(j->ink, ink_hex, sizeof(ink_hex));
		info_txt = g_strdup_printf(
			"视觉风格：Material 主题单色   |   原形态：%s\n"
			"圆盘底色 %s  前景主色 %s  输出 %dx%d",
			ms_icon_shape_label(j->info.shape),
			hex, ink_hex, j->cfg.icon_out_size,
			j->cfg.icon_out_size);
	} else {
		info_txt = g_strdup_printf(
			"检测结果：%s   |   执行策略：%s\n"
			"圆内占比 %.0f%%  四角占比 %.0f%%  "
			"底盘色 %s  输出 %dx%d",
			ms_icon_shape_label(j->info.shape),
			ms_icon_mode_label(j->info.recommended),
			j->info.inside_ratio * 100.0,
			j->info.corner_ratio * 100.0,
			hex, j->cfg.icon_out_size, j->cfg.icon_out_size);
	}
	gtk_label_set_text(GTK_LABEL(c->lab_info_lbl), info_txt);
	gtk_label_set_text(GTK_LABEL(c->lab_path_lbl), c->lab_out);
	g_free(info_txt);
	notify_msg(c,
		   j->cfg.icon_style == MS_ICON_STYLE_MATERIAL ?
		   "已完成单图标 Material 主题单色圆化预览" :
		   "已完成单图标智能检测与 4x SSAA 圆形预览",
		   false);

out_free:
	/* 释放守卫引用与单图标作业数据 */
	guard_unref(j->guard);
	g_free(j);
	return G_SOURCE_REMOVE;
}

/*
 * lab_worker - 后台线程执行单图标形态分析、底盘选色与 4x SSAA 圆形渲染
 *
 * 与主线程通过 lab_job 传值隔离（拷贝 cfg/pal 快照），避免读写共享配置竞态；
 * 无论成功或失败均投递 on_lab_done 归还 guard 引用并释放作业对象。
 */
static gpointer lab_worker(gpointer data)
{
	struct lab_job *j = data;
	char out_dir[MS_PATH_MAX];
	char *base;
	char *dot;
	char *fname;
	char *full;

	j->ret = ms_icon_analyze(j->src, &j->info);
	if (j->ret != 0)
		/* 像素解析失败，通知主线程 */
		goto out_notify;
	if (ms_icon_output_dir(out_dir, sizeof(out_dir)) != 0) {
		j->ret = -EIO;
		/* 创建输出目录失败 */
		goto out_notify;
	}

	base = g_path_get_basename(j->src);
	dot = strrchr(base, '.');
	if (dot)
		*dot = '\0';
	fname = g_strdup_printf("%s_circle.png", base);
	full = g_build_filename(out_dir, fname, NULL);
	snprintf(j->out, sizeof(j->out), "%s", full);
	g_free(full);
	g_free(fname);
	g_free(base);

	if (j->cfg.icon_style == MS_ICON_STYLE_MATERIAL) {
		ms_icon_pick_monochrome_colors(&j->pal, &j->plate, &j->ink);
		j->ret = ms_icon_process_styled(j->src, j->out,
						j->info.recommended,
						MS_ICON_STYLE_MATERIAL,
						j->plate, j->ink,
						j->cfg.icon_out_size);
	} else {
		j->plate = ms_icon_pick_plate(&j->info, j->info.recommended,
					      &j->cfg, &j->pal);
		j->ret = ms_icon_process(j->src, j->out, j->info.recommended,
					 j->plate, j->cfg.icon_out_size);
	}

out_notify:
	/* 投递结果回 GTK 主线程刷新预览图 */
	g_idle_add(on_lab_done, j);
	return NULL;
}

static void start_lab_icon_async(struct icon_ui_ctx *c, const char *path)
{
	struct lab_job *j;
	GThread *th;

	if (!path || !g_file_test(path, G_FILE_TEST_IS_REGULAR) || !c->guard)
		return;
	j = g_new0(struct lab_job, 1);
	g_atomic_int_inc(&c->guard->refcnt);
	j->guard = c->guard;
	snprintf(j->src, sizeof(j->src), "%s", path);
	j->cfg = *c->cfg;
	j->pal = *c->pal;
	th = g_thread_new("ms-icon-lab", lab_worker, j);
	g_thread_unref(th);
}

static void on_lab_file_chosen(GObject *src, GAsyncResult *res, gpointer data)
{
	struct icon_ui_guard *g = data;
	struct icon_ui_ctx *c = g ? g->c : NULL;
	GError *err = NULL;
	GFile *file;
	char *path;

	file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, &err);
	g_object_unref(src);
	if (!file) {
		g_clear_error(&err);
		/* 用户取消选择或弹窗异常关闭，释放守卫引用 */
		goto out_unref;
	}
	if (!g || !g_atomic_int_get(&g->alive) || !c) {
		g_object_unref(file);
		/* 页面已销毁，丢弃迟到的异步文件选择结果 */
		goto out_unref;
	}
	path = g_file_get_path(file);
	g_object_unref(file);
	if (path) {
		start_lab_icon_async(c, path);
		g_free(path);
	}

out_unref:
	guard_unref(g);
}

static void on_pick_lab_icon(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	GtkFileDialog *fd;
	GtkFileFilter *flt;
	GListStore *store;

	(void)btn;
	if (!c || !c->guard)
		return;
	fd = gtk_file_dialog_new();
	flt = gtk_file_filter_new();
	store = g_list_store_new(GTK_TYPE_FILE_FILTER);
	gtk_file_filter_set_name(flt, "图标图片 (PNG/SVG/WebP)");
	gtk_file_filter_add_suffix(flt, "png");
	gtk_file_filter_add_suffix(flt, "svg");
	gtk_file_filter_add_suffix(flt, "webp");
	g_list_store_append(store, flt);

	gtk_file_dialog_set_title(fd, "选择待测试与圆形化的图标");
	gtk_file_dialog_set_filters(fd, G_LIST_MODEL(store));
	g_atomic_int_inc(&c->guard->refcnt);
	gtk_file_dialog_open(fd, c->win, NULL, on_lab_file_chosen, c->guard);
	g_object_unref(store);
	g_object_unref(flt);
}

static void on_test_sample_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	char *p;

	(void)btn;
	ms_render_ensure_self_icon();
	p = g_build_filename(g_get_user_data_dir(), "icons", "hicolor",
			     "scalable", "apps", MS_APP_ID ".svg", NULL);
	if (g_file_test(p, G_FILE_TEST_IS_REGULAR))
		start_lab_icon_async(c, p);
	g_free(p);
}

/* ---------- 2. 动态皮肤 30 秒巡检 + 新应用抢占与管理器 ---------- */

static void rebuild_manager_list(struct icon_ui_ctx *c);

static bool entry_matches_filter(const struct ms_app_icon_entry *e, int flt)
{
	if (!e->analyzed)
		return false;
	switch (flt) {
	case IU_FILTER_CIRCLE:
		return e->info.shape == MS_ICON_SHAPE_CIRCLE;
	case IU_FILTER_SQ_FIT:
		return e->info.shape == MS_ICON_SHAPE_SQUARE_FIT;
	case IU_FILTER_SQ_CLIP:
		return e->info.shape == MS_ICON_SHAPE_SQUARE_CLIP;
	case IU_FILTER_BARE:
		return e->info.shape == MS_ICON_SHAPE_BARE_LOGO;
	case IU_FILTER_APPLIED:
		return e->applied;
	default:
		return true;
	}
}

static size_t upsert_app_entry(struct icon_ui_ctx *c,
			       const struct ms_app_icon_entry *e,
			       bool *is_new_out)
{
	size_t i;

	for (i = 0; i < c->apps.count; ++i) {
		if (strcmp(c->apps.items[i].desktop_id, e->desktop_id) == 0) {
			c->apps.items[i] = *e;
			if (is_new_out)
				*is_new_out = false;
			return i;
		}
	}
	if (c->apps.count >= c->apps.cap) {
		size_t ncap = c->apps.cap ? c->apps.cap * 2 : 64;
		struct ms_app_icon_entry *nb;

		nb = realloc(c->apps.items, ncap * sizeof(*nb));
		if (!nb)
			return c->apps.count;
		c->apps.items = nb;
		c->apps.cap = ncap;
	}
	c->apps.items[c->apps.count] = *e;
	if (is_new_out)
		*is_new_out = true;
	return c->apps.count++;
}

static void on_row_mode_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct icon_ui_ctx *c = data;
	size_t idx = (size_t)GPOINTER_TO_UINT(
		g_object_get_data(obj, "app-idx"));
	guint sel;

	(void)ps;
	if (idx >= c->apps.count)
		return;
	sel = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
	if (sel <= MS_ICON_MODE_SCALE_ONLY)
		c->apps.items[idx].mode = (enum ms_icon_mode)sel;
}

/*
 * on_row_gen_clicked - 手动按选定策略重生成单应用圆形图标并永久锁定
 *
 * 写入 manual 标记到 icon-verified.ini 后，后台周期巡检永不覆盖该应用；
 * 同时精准剔除局部纹理缓存并通过 IPC 通知 --shell-daemon 刷新 Dock 图标。
 */
static void on_row_gen_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	size_t idx = (size_t)GPOINTER_TO_UINT(
		g_object_get_data(G_OBJECT(btn), "app-idx"));
	struct ms_app_icon_entry *e;
	struct ms_rgb plate;
	struct ms_rgb ink = { 0, 0, 0 };
	const char *src;
	int ret;

	if (idx >= c->apps.count)
		return;
	e = &c->apps.items[idx];
	src = e->orig_icon_path[0] != '\0' ? e->orig_icon_path : e->icon_path;
	if (c->cfg->icon_style == MS_ICON_STYLE_MATERIAL) {
		ms_icon_pick_monochrome_colors(c->pal, &plate, &ink);
		ret = ms_icon_process_styled(src, e->out_path, e->mode,
					     MS_ICON_STYLE_MATERIAL,
					     plate, ink,
					     c->cfg->icon_out_size);
	} else {
		plate = ms_icon_pick_plate(&e->info, e->mode, c->cfg, c->pal);
		ret = ms_icon_process(src, e->out_path, e->mode, plate,
				      c->cfg->icon_out_size);
	}
	if (ret == 0) {
		e->analyzed = true;
		e->generated = true;
		e->manual = true;
		e->compliant = ms_icon_verify_compliant(
			e->out_path, c->cfg->icon_out_size, NULL);
		e->check_state = e->compliant ? MS_ICON_CHK_GENERATED :
						MS_ICON_CHK_FAILED;
		ms_icon_watcher_mark_manual(c->watcher, e, c->cfg, c->pal);
		if (c->tex_cache)
			g_hash_table_remove(c->tex_cache, e->out_path);
		ms_shell_ipc_send("icons");
		rebuild_manager_list(c);
		notify_msg(c, "已手动生成并锁定图标（后续巡检不再覆盖）",
			   false);
	} else {
		notify_msg(c, "图标生成失败", false);
	}
}

static void on_row_apply_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	size_t idx = (size_t)GPOINTER_TO_UINT(
		g_object_get_data(G_OBJECT(btn), "app-idx"));
	struct ms_app_icon_entry *e;

	if (idx >= c->apps.count)
		return;
	e = &c->apps.items[idx];
	if (e->applied) {
		if (ms_icon_restore_desktop(e) == 0) {
			e->manual = true;
			ms_icon_watcher_mark_manual(c->watcher, e,
						    c->cfg, c->pal);
			ms_shell_ipc_send("icons");
			rebuild_manager_list(c);
			notify_msg(c, "已还原原始图标并锁定（自动巡检不覆盖）",
				   false);
		}
		return;
	}
	if (!e->generated)
		ms_icon_auto_process_entry(e, c->cfg, c->pal, false);
	if (ms_icon_apply_desktop(e) == 0) {
		e->manual = true;
		ms_icon_watcher_mark_manual(c->watcher, e, c->cfg, c->pal);
		if (c->tex_cache)
			g_hash_table_remove(c->tex_cache, e->out_path);
		ms_shell_ipc_send("icons");
		rebuild_manager_list(c);
		notify_msg(c, "已写入 ~/.local/share/applications 生效并锁定",
			   false);
	} else {
		notify_msg(c, "应用图标失败", false);
	}
}

static GtkWidget *make_manager_row(struct icon_ui_ctx *c, size_t idx)
{
	static const char *const modes[] = {
		"直接切圆", "底盘+Logo", "提Logo+圆盘", "填镂空切圆",
		"仅放大调整", NULL
	};
	const struct ms_app_icon_entry *e = &c->apps.items[idx];
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *orig_pic = gtk_picture_new();
	GtkWidget *out_pic = gtk_picture_new();
	GtkWidget *info = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *name = gtk_label_new(e->app_name);
	GtkWidget *badge = gtk_label_new(ms_icon_shape_label(e->info.shape));
	GtkWidget *chk = gtk_label_new(ms_icon_check_label(e->check_state));
	GtkWidget *sub;
	GtkWidget *dd = gtk_drop_down_new_from_strings(modes);
	GtkWidget *gen_btn = gtk_button_new_with_label(
		e->generated ? "重生成" : "生成");
	GtkWidget *app_btn = gtk_button_new_with_label(
		e->applied ? "还原" : "应用");
	char *meta;

	gtk_widget_add_css_class(row, "ms-icon-row");
	gtk_widget_set_size_request(orig_pic, 46, 46);
	gtk_widget_set_size_request(out_pic, 46, 46);
	load_picture_file_cached(c, orig_pic,
				 e->orig_icon_path[0] != '\0' ?
				 e->orig_icon_path : e->icon_path, 46);
	if (e->generated)
		load_picture_file_cached(c, out_pic, e->out_path, 46);

	gtk_widget_add_css_class(name, "ms-tile-title");
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(name), 18);
	gtk_widget_add_css_class(badge, "ms-badge");
	gtk_widget_add_css_class(badge,
		e->info.shape == MS_ICON_SHAPE_CIRCLE ? "ms-badge-ter" :
		e->info.shape == MS_ICON_SHAPE_BARE_LOGO ? "ms-badge-pri" :
							   "ms-badge-sec");
	gtk_widget_add_css_class(chk, "ms-badge");
	gtk_widget_add_css_class(chk,
		e->compliant ? "ms-badge-ter" : "ms-badge-sec");

	gtk_box_append(GTK_BOX(top), name);
	gtk_box_append(GTK_BOX(top), badge);
	gtk_box_append(GTK_BOX(top), chk);
	if (e->manual) {
		GtkWidget *mb = gtk_label_new(ms_tr("手动锁定", "Manual"));

		gtk_widget_add_css_class(mb, "ms-badge");
		gtk_widget_add_css_class(mb, "ms-badge-pri");
		gtk_box_append(GTK_BOX(top), mb);
	}
	meta = g_strdup_printf("策略：%s · 圆内 %.0f%% · 四角 %.0f%%",
			       ms_icon_mode_label(e->info.recommended),
			       e->info.inside_ratio * 100.0,
			       e->info.corner_ratio * 100.0);
	sub = gtk_label_new(meta);
	g_free(meta);
	gtk_label_set_xalign(GTK_LABEL(sub), 0.0);
	gtk_widget_add_css_class(sub, "ms-tile-sub");

	gtk_widget_set_hexpand(info, TRUE);
	gtk_widget_set_valign(info, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(info), top);
	gtk_box_append(GTK_BOX(info), sub);

	gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), (guint)e->mode);
	gtk_widget_set_valign(dd, GTK_ALIGN_CENTER);
	set_ptr(dd);
	g_object_set_data(G_OBJECT(dd), "app-idx",
			  GUINT_TO_POINTER((guint)idx));
	g_signal_connect(dd, "notify::selected",
			 G_CALLBACK(on_row_mode_changed), c);

	gtk_widget_add_css_class(gen_btn, "ms-tonal");
	gtk_widget_add_css_class(app_btn,
				 e->applied ? "ms-outlined" : "ms-primary");
	gtk_widget_set_valign(gen_btn, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(app_btn, GTK_ALIGN_CENTER);
	set_ptr(gen_btn);
	set_ptr(app_btn);
	g_object_set_data(G_OBJECT(gen_btn), "app-idx",
			  GUINT_TO_POINTER((guint)idx));
	g_object_set_data(G_OBJECT(app_btn), "app-idx",
			  GUINT_TO_POINTER((guint)idx));
	g_signal_connect(gen_btn, "clicked",
			 G_CALLBACK(on_row_gen_clicked), c);
	g_signal_connect(app_btn, "clicked",
			 G_CALLBACK(on_row_apply_clicked), c);

	gtk_box_append(GTK_BOX(row), orig_pic);
	if (e->generated) {
		GtkWidget *arr = make_icon_lbl("chevron_right", 12);

		gtk_box_append(GTK_BOX(row), arr);
		gtk_box_append(GTK_BOX(row), out_pic);
	}
	gtk_box_append(GTK_BOX(row), info);
	gtk_box_append(GTK_BOX(row), dd);
	gtk_box_append(GTK_BOX(row), gen_btn);
	gtk_box_append(GTK_BOX(row), app_btn);
	return row;
}

static void update_summary_labels(struct icon_ui_ctx *c)
{
	size_t i;
	int analyzed = 0;
	int compliant = 0;
	int circ = 0;
	int sq = 0;
	int bare = 0;
	int applied = 0;
	double frac = 0.0;
	char *theme_txt;
	char *txt;

	for (i = 0; i < c->apps.count; ++i) {
		const struct ms_app_icon_entry *e = &c->apps.items[i];

		if (!e->analyzed)
			continue;
		++analyzed;
		if (e->compliant)
			++compliant;
		if (e->info.shape == MS_ICON_SHAPE_CIRCLE)
			++circ;
		else if (e->info.shape == MS_ICON_SHAPE_BARE_LOGO)
			++bare;
		else
			++sq;
		if (e->applied)
			++applied;
	}

	if (c->theme.theme_name[0] != '\0') {
		const char *watch_st;

		if (c->stats.preempting)
			watch_st = ms_tr("新应用抢占优先查验中",
					 "Preempting new apps");
		else if (c->stats.known_total > 0 &&
			 c->stats.normal_pending == 0 &&
			 c->stats.priority_pending == 0 &&
			 c->stats.verified_total >= c->stats.known_total)
			watch_st = ms_tr("已全部核验锁定（免重复扫描）",
					 "All verified & locked (no loops)");
		else
			watch_st = ms_tr("实时监听新应用",
					 "Live new-app watch");
		theme_txt = g_strdup_printf(
			MS_TR("当前图标皮肤：%s（%d 目录 · 索引 %d 图标）"
			      "· 每 %d 秒检查变更 · %s",
			      "Active icon theme: %s (%d dirs · %d icons) · "
			      "Check every %d s · %s"),
			c->theme.theme_name, c->theme.theme_dir_count,
			c->theme.indexed_icons, c->cfg->icon_scan_interval,
			watch_st);
		gtk_label_set_text(GTK_LABEL(c->theme_lbl), theme_txt);
		g_free(theme_txt);
	}

	txt = g_strdup_printf(
		MS_TR("已查验 %d / %zu 个系统应用  |  圆形+480 合规放行 %d  |  "
		      "圆形 %d · 方形 %d · 纯Logo %d  |  已应用 %d",
		      "Checked %d / %zu apps  |  Compliant %d  |  "
		      "Circle %d · Square %d · Logo %d  |  Applied %d"),
		analyzed,
		c->stats.known_total ? c->stats.known_total : c->apps.count,
		compliant, circ, sq, bare, applied);
	gtk_label_set_text(GTK_LABEL(c->summary_lbl), txt);
	gtk_label_set_text(GTK_LABEL(c->mgr_progress), txt);
	g_free(txt);

	if (c->stats.round_total > 0) {
		frac = (double)c->stats.round_done /
		       (double)c->stats.round_total;
		if (frac > 1.0)
			frac = 1.0;
	} else if (analyzed > 0) {
		frac = 1.0;
	}
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(c->overview_pbar), frac);
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(c->mgr_pbar), frac);
}

static gboolean on_summary_timer(gpointer data)
{
	struct icon_ui_ctx *c = data;

	c->summary_timer_id = 0;
	update_summary_labels(c);
	return G_SOURCE_REMOVE;
}

static void schedule_summary_update(struct icon_ui_ctx *c)
{
	if (!c || c->summary_timer_id != 0)
		return;
	c->summary_timer_id = g_timeout_add(IU_SUMMARY_DEBOUNCE_MS,
					    on_summary_timer, c);
}

static void cancel_manager_render(struct icon_ui_ctx *c)
{
	if (c && c->render_idle_id != 0) {
		g_source_remove(c->render_idle_id);
		c->render_idle_id = 0;
	}
}

static void append_manager_batch(struct icon_ui_ctx *c, int limit)
{
	int added = 0;

	while (c->render_cursor < c->apps.count &&
	       c->mgr_shown < IU_MAX_ROWS && added < limit) {
		size_t idx = c->render_cursor++;

		if (!entry_matches_filter(&c->apps.items[idx], c->filter))
			continue;
		gtk_box_append(GTK_BOX(c->mgr_list_box),
			       make_manager_row(c, idx));
		++c->mgr_shown;
		++added;
	}
}

static gboolean on_manager_render_idle(gpointer data)
{
	struct icon_ui_ctx *c = data;

	if (!c->mgr_open) {
		c->render_idle_id = 0;
		c->mgr_dirty = true;
		return G_SOURCE_REMOVE;
	}
	append_manager_batch(c, IU_IDLE_BATCH);
	if (c->render_cursor >= c->apps.count || c->mgr_shown >= IU_MAX_ROWS) {
		c->render_idle_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void rebuild_manager_list(struct icon_ui_ctx *c)
{
	GtkWidget *ch;

	cancel_manager_render(c);
	if (!c->mgr_open) {
		c->mgr_dirty = true;
		schedule_summary_update(c);
		return;
	}
	while ((ch = gtk_widget_get_first_child(c->mgr_list_box)))
		gtk_box_remove(GTK_BOX(c->mgr_list_box), ch);

	c->mgr_shown = 0;
	c->render_cursor = 0;
	c->mgr_dirty = false;
	/* 首帧仅构建铺满可视区的前 12 行，剩余条目空闲分帧无卡顿补齐 */
	append_manager_batch(c, IU_INITIAL_BATCH);
	if (c->render_cursor < c->apps.count && c->mgr_shown < IU_MAX_ROWS)
		c->render_idle_id = g_idle_add(on_manager_render_idle, c);
	update_summary_labels(c);
}

static void on_watch_event(const struct ms_icon_watch_event *ev, void *data)
{
	struct icon_ui_ctx *c = data;

	c->theme = ev->theme;
	c->stats = ev->stats;

	if (!ev->has_entry) {
		if (ev->new_apps > 0) {
			char msg[128];

			snprintf(msg, sizeof(msg),
				 "检测到 %d 个新应用，已暂停常规队列优先查验",
				 ev->new_apps);
			notify_msg(c, msg, false);
		}
		schedule_summary_update(c);
		return;
	}

	{
		bool is_new = false;
		bool round_done;
		size_t idx = upsert_app_entry(c, &ev->entry, &is_new);

		round_done = ev->stats.normal_pending == 0 &&
			     ev->stats.priority_pending == 0 &&
			     ev->stats.round_total > 0;
		if (!c->mgr_open) {
			c->mgr_dirty = true;
		} else if (is_new && c->render_idle_id == 0 &&
			   entry_matches_filter(&ev->entry, c->filter) &&
			   c->mgr_shown < IU_MAX_ROWS) {
			gtk_box_append(GTK_BOX(c->mgr_list_box),
				       make_manager_row(c, idx));
			++c->mgr_shown;
		} else if (!is_new && (round_done || ev->is_priority)) {
			if (c->tex_cache) {
				if (round_done)
					g_hash_table_remove_all(c->tex_cache);
				else if (ev->entry.out_path[0] != '\0')
					g_hash_table_remove(
						c->tex_cache,
						ev->entry.out_path);
			}
			rebuild_manager_list(c);
		}
		if (ev->is_priority) {
			char msg[256];

			snprintf(msg, sizeof(msg),
				 MS_TR("新应用优先查验完成：%s（%s）",
				       "Priority check done: %s (%s)"),
				 ev->entry.app_name,
				 ms_icon_check_label(ev->entry.check_state));
			notify_msg(c, msg, false);
		} else if (round_done) {
			char msg[160];

			if (c->tex_cache)
				g_hash_table_remove_all(c->tex_cache);
			ms_shell_ipc_send("icons");
			ms_trim_heap();
			snprintf(msg, sizeof(msg),
				 MS_TR("已完成本轮 %zu 个应用查验与圆形 480×480"
				       " 核验（每 %d 秒自动巡检）",
				       "Verified %zu apps (every %d s)"),
				 ev->stats.known_total,
				 c->cfg->icon_scan_interval);
			notify_msg(c, msg, false);
		}
	}
	schedule_summary_update(c);
}

static void ensure_watcher_running(struct icon_ui_ctx *c)
{
	if (c->watcher)
		return;
	c->watcher = ms_icon_watcher_start(
		c->cfg, c->pal,
		c->cfg->icon_scan_interval > 0 ?
		(unsigned int)c->cfg->icon_scan_interval :
		MS_ICON_SCAN_INTERVAL,
		false, on_watch_event, c);
}

static void on_open_manager(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;

	(void)btn;
	c->mgr_open = true;
	gtk_stack_set_visible_child_name(GTK_STACK(c->stack), "manager");
	ensure_watcher_running(c);
	if (c->mgr_dirty || c->mgr_shown == 0)
		rebuild_manager_list(c);
}

static void on_back_overview(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	GtkWidget *ch;

	(void)btn;
	c->mgr_open = false;
	cancel_manager_render(c);
	gtk_stack_set_visible_child_name(GTK_STACK(c->stack), "overview");
	while ((ch = gtk_widget_get_first_child(c->mgr_list_box)))
		gtk_box_remove(GTK_BOX(c->mgr_list_box), ch);
	c->mgr_shown = 0;
	c->mgr_dirty = true;
	if (c->tex_cache)
		g_hash_table_remove_all(c->tex_cache);
	ms_trim_heap();
}

static void on_force_regen_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;

	(void)btn;
	ensure_watcher_running(c);
	if (c->watcher) {
		ms_icon_watcher_update_cfg(c->watcher, c->cfg, c->pal);
		ms_icon_watcher_force_rescan(c->watcher);
		ms_shell_ipc_send("icons");
		notify_msg(c, "已解除核验锁定并启动全量重生成...", false);
	}
}

static void on_apply_all_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	int cnt = 0;
	char msg[128];

	(void)btn;
	ms_icon_batch_apply_all(&c->apps, &cnt);
	ms_icon_watcher_sync_entries(c->watcher, &c->apps,
				     c->cfg, c->pal, false);
	ms_shell_ipc_send("icons");
	rebuild_manager_list(c);
	snprintf(msg, sizeof(msg),
		 "已一键将 %d 个合规圆形图标应用至 ~/.local/share/applications",
		 cnt);
	notify_msg(c, msg, false);
}

static void on_restore_all_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	int cnt = 0;
	size_t i;
	char msg[128];

	(void)btn;
	ms_icon_batch_restore_all(&c->apps, &cnt);
	for (i = 0; i < c->apps.count; ++i) {
		if (c->apps.items[i].analyzed)
			c->apps.items[i].manual = true;
	}
	ms_icon_watcher_sync_entries(c->watcher, &c->apps,
				     c->cfg, c->pal, true);
	ms_shell_ipc_send("icons");
	rebuild_manager_list(c);
	snprintf(msg, sizeof(msg), "已一键还原 %d 个应用原始图标并锁定", cnt);
	notify_msg(c, msg, false);
}

static void on_filter_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;

	c->filter = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "flt"));
	set_active_btn(c->filter_btns, 6, c->filter);
	rebuild_manager_list(c);
}

static void on_style_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "val"));

	if (idx < 0 || idx >= 2)
		return;
	c->cfg->icon_style = (enum ms_icon_style)idx;
	set_active_btn(c->style_btns, 2, idx);
	if (c->plate_row)
		gtk_widget_set_sensitive(
			c->plate_row,
			c->cfg->icon_style == MS_ICON_STYLE_COLOR);
	if (c->tex_cache)
		g_hash_table_remove_all(c->tex_cache);
	ensure_watcher_running(c);
	if (c->watcher)
		ms_icon_watcher_update_cfg(c->watcher, c->cfg, c->pal);
	notify_msg(c,
		   c->cfg->icon_style == MS_ICON_STYLE_MATERIAL ?
		   ms_tr("已切换为 Material 主题单色圆标（随壁纸自动取色）",
			 "Switched to Material Monochrome circular icons") :
		   ms_tr("已切换为原色圆形图标（自动刷新中）",
			 "Switched to original color circular icons"),
		   true);
	ms_shell_ipc_send("reload");
	if (c->lab_ready)
		start_lab_icon_async(c, c->lab_src);
}

static void on_size_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "val"));

	if (idx < 0 || idx >= 3)
		return;
	c->cfg->icon_out_size = size_presets[idx];
	set_active_btn(c->size_btns, 3, idx);
	if (c->tex_cache)
		g_hash_table_remove_all(c->tex_cache);
	ensure_watcher_running(c);
	if (c->watcher)
		ms_icon_watcher_update_cfg(c->watcher, c->cfg, c->pal);
	notify_msg(c, ms_tr("已更新圆形图标输出尺寸",
			    "Updated circular icon output size"), true);
	ms_shell_ipc_send("reload");
	if (c->lab_ready)
		start_lab_icon_async(c, c->lab_src);
}

static void on_plate_clicked(GtkButton *btn, gpointer data)
{
	struct icon_ui_ctx *c = data;
	int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "val"));

	if (idx < 0 || idx >= 4)
		return;
	c->cfg->icon_plate = (enum ms_plate_style)idx;
	set_active_btn(c->plate_btns, 4, idx);
	if (c->tex_cache)
		g_hash_table_remove_all(c->tex_cache);
	ensure_watcher_running(c);
	if (c->watcher)
		ms_icon_watcher_update_cfg(c->watcher, c->cfg, c->pal);
	notify_msg(c, ms_tr("已更新原色模式底盘配色策略",
			    "Updated color-mode plate strategy"), true);
	ms_shell_ipc_send("reload");
	if (c->lab_ready)
		start_lab_icon_async(c, c->lab_src);
}

static void on_interval_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct icon_ui_ctx *c = data;
	guint idx;
	char msg[128];

	(void)obj;
	(void)ps;
	if (c->syncing_dd || !c->interval_dd)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(c->interval_dd));
	if (idx >= G_N_ELEMENTS(interval_presets))
		return;
	c->cfg->icon_scan_interval = interval_presets[idx];
	if (c->watcher)
		ms_icon_watcher_update_cfg(c->watcher, c->cfg, c->pal);
	snprintf(msg, sizeof(msg),
		 MS_TR("已将应用图标刷新检查间隔设为每 %d 秒",
		       "Icon auto-scan interval set to %d s"),
		 c->cfg->icon_scan_interval);
	notify_msg(c, msg, true);
	ms_shell_ipc_send("reload");
	update_summary_labels(c);
}

static void on_ctx_destroy(GtkWidget *w, gpointer data)
{
	struct icon_ui_ctx *c = data;

	(void)w;
	cancel_manager_render(c);
	if (c->summary_timer_id) {
		g_source_remove(c->summary_timer_id);
		c->summary_timer_id = 0;
	}
	if (c->watcher) {
		ms_icon_watcher_stop(c->watcher);
		c->watcher = NULL;
	}
	if (c->guard) {
		g_atomic_int_set(&c->guard->alive, 0);
		c->guard->c = NULL;
		guard_unref(c->guard);
		c->guard = NULL;
	}
	g_clear_pointer(&c->tex_cache, g_hash_table_destroy);
	ms_icon_list_destroy(&c->apps);
	g_free(c);
}

/* ---------- 3. 页面布局装配 ---------- */

static GtkWidget *make_seg(const char *const *labels, int cnt,
			   GtkWidget **out, GCallback cb,
			   struct icon_ui_ctx *c, const char *key)
{
	GtkWidget *grp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
	int i;

	gtk_widget_add_css_class(grp, "ms-seg-group");
	for (i = 0; i < cnt; ++i) {
		GtkWidget *b = gtk_button_new_with_label(labels[i]);

		gtk_widget_add_css_class(b, "ms-seg-btn");
		set_ptr(b);
		g_object_set_data(G_OBJECT(b), key, GINT_TO_POINTER(i));
		g_signal_connect(b, "clicked", cb, c);
		gtk_box_append(GTK_BOX(grp), b);
		out[i] = b;
	}
	return grp;
}

static GtkWidget *build_overview(struct icon_ui_ctx *c)
{
	static const char *const sz_lbl[] = { "480×480", "256×256", "512×512" };
	const char *st_lbl[2];
	const char *pl_lbl[4];
	const char *iv_lbl[5];
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *t0 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *t0_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *t1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *t2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *t3 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *mgr_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *mgr_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *mgr_btn = gtk_button_new_with_label(
		ms_tr("查看已查验应用列表", "View Checked Apps"));
	GtkWidget *regen_btn = gtk_button_new_with_label(
		ms_tr("全量重新生成", "Regenerate All"));
	GtkWidget *app_all = gtk_button_new_with_label(
		ms_tr("全部应用到菜单", "Apply All to Menu"));
	GtkWidget *res_all = gtk_button_new_with_label(
		ms_tr("全部还原", "Restore All"));
	GtkWidget *lab = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *lab_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *pick_btn = gtk_button_new_with_label(
		ms_tr("选择任意图标测试", "Pick Icon to Test"));
	GtkWidget *sample_btn = gtk_button_new_with_label(
		ms_tr("测试示例图标", "Test Sample Icon"));
	GtkWidget *cmp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	GtkWidget *l0;
	GtkWidget *l0_sub;
	GtkWidget *l1;
	GtkWidget *l2;
	GtkWidget *l3;
	GtkWidget *mt;
	GtkWidget *gtitle1 = gtk_label_new(ms_tr(
		"动态皮肤巡检与 480×480 圆形核验引擎（整合 maff 4x SSAA）",
		"Dynamic Icon Scan & 480×480 Circular Engine (4x SSAA)"));
	GtkWidget *gtitle2 = gtk_label_new(ms_tr(
		"单图标实时检测与 480×480 转换预览",
		"Single Icon Live Analysis & 480×480 Preview"));

	st_lbl[0] = ms_tr("原色圆形", "Color Circle");
	st_lbl[1] = ms_tr("Material 主题单色", "Material Mono");
	pl_lbl[0] = ms_tr("智能对比", "Smart");
	pl_lbl[1] = ms_tr("主题色盘", "Theme Plate");
	pl_lbl[2] = ms_tr("纯白", "White");
	pl_lbl[3] = ms_tr("深灰", "Dark");
	iv_lbl[0] = ms_tr("15 秒", "15 s");
	iv_lbl[1] = ms_tr("30 秒（默认）", "30 s (Default)");
	iv_lbl[2] = ms_tr("45 秒", "45 s");
	iv_lbl[3] = ms_tr("60 秒", "60 s");
	iv_lbl[4] = NULL;

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_margin_end(body, 6);

	gtk_label_set_xalign(GTK_LABEL(gtitle1), 0.0);
	gtk_widget_add_css_class(gtitle1, "ms-group-title");
	gtk_box_append(GTK_BOX(body), gtitle1);

	l0 = gtk_label_new(ms_tr("应用图标视觉风格", "App Icon Visual Style"));
	gtk_label_set_xalign(GTK_LABEL(l0), 0.0);
	gtk_widget_add_css_class(l0, "ms-tile-title");
	l0_sub = gtk_label_new(ms_tr(
		"原色圆形保留原有色彩；Material 单色随壁纸与深浅自动取色",
		"Color keeps original hues; Material Mono follows wallpaper"));
	gtk_label_set_xalign(GTK_LABEL(l0_sub), 0.0);
	gtk_widget_add_css_class(l0_sub, "ms-tile-sub");
	gtk_widget_set_hexpand(t0_box, TRUE);
	gtk_widget_set_valign(t0_box, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(t0_box), l0);
	gtk_box_append(GTK_BOX(t0_box), l0_sub);
	gtk_widget_add_css_class(t0, "ms-tile");
	gtk_widget_add_css_class(t0, "ms-tile-top");
	gtk_box_append(GTK_BOX(t0), t0_box);
	gtk_box_append(GTK_BOX(t0), make_seg(st_lbl, 2, c->style_btns,
					     G_CALLBACK(on_style_clicked),
					     c, "val"));
	gtk_box_append(GTK_BOX(body), t0);

	l1 = gtk_label_new(ms_tr("输出分辨率（默认 480×480 超清）",
				 "Output Resolution (480×480 HD Default)"));
	gtk_label_set_xalign(GTK_LABEL(l1), 0.0);
	gtk_widget_set_hexpand(l1, TRUE);
	gtk_widget_add_css_class(l1, "ms-tile-title");
	gtk_widget_add_css_class(t1, "ms-tile");
	gtk_widget_add_css_class(t1, "ms-tile-mid");
	gtk_box_append(GTK_BOX(t1), l1);
	gtk_box_append(GTK_BOX(t1), make_seg(sz_lbl, 3, c->size_btns,
					     G_CALLBACK(on_size_clicked),
					     c, "val"));
	gtk_box_append(GTK_BOX(body), t1);

	l2 = gtk_label_new(ms_tr("非圆图标底盘填充（仅原色模式）",
				 "Non-Circle Plate Fill (Color Mode)"));
	gtk_label_set_xalign(GTK_LABEL(l2), 0.0);
	gtk_widget_set_hexpand(l2, TRUE);
	gtk_widget_add_css_class(l2, "ms-tile-title");
	gtk_widget_add_css_class(t2, "ms-tile");
	gtk_widget_add_css_class(t2, "ms-tile-mid");
	gtk_box_append(GTK_BOX(t2), l2);
	gtk_box_append(GTK_BOX(t2), make_seg(pl_lbl, 4, c->plate_btns,
					     G_CALLBACK(on_plate_clicked),
					     c, "val"));
	c->plate_row = t2;
	gtk_box_append(GTK_BOX(body), t2);

	l3 = gtk_label_new(ms_tr("自动刷新检查间隔（默认 30 秒）",
				 "Auto-Refresh Check Interval (Default 30 s)"));
	gtk_label_set_xalign(GTK_LABEL(l3), 0.0);
	gtk_widget_set_hexpand(l3, TRUE);
	gtk_widget_add_css_class(l3, "ms-tile-title");
	c->interval_dd = gtk_drop_down_new_from_strings(iv_lbl);
	set_ptr(c->interval_dd);
	g_signal_connect(c->interval_dd, "notify::selected",
			 G_CALLBACK(on_interval_dd_changed), c);
	gtk_widget_add_css_class(t3, "ms-tile");
	gtk_widget_add_css_class(t3, "ms-tile-bot");
	gtk_box_append(GTK_BOX(t3), l3);
	gtk_box_append(GTK_BOX(t3), c->interval_dd);
	gtk_box_append(GTK_BOX(body), t3);

	/* 动态皮肤周期巡检 + 新应用抢占卡片 */
	mt = gtk_label_new(ms_tr("全系统应用图标动态巡检与合规放行",
				 "System-Wide App Icon Auto-Check"));
	gtk_label_set_xalign(GTK_LABEL(mt), 0.0);
	gtk_widget_add_css_class(mt, "ms-tile-title");
	c->theme_lbl = gtk_label_new(ms_tr(
		"动态查询当前用户图标皮肤 · 周期自动巡检 · 新应用即时抢占",
		"Auto-detects active icon theme · Periodic scan · "
		"Instant new-app preemption"));
	gtk_label_set_xalign(GTK_LABEL(c->theme_lbl), 0.0);
	gtk_widget_add_css_class(c->theme_lbl, "ms-tile-sub");
	c->summary_lbl = gtk_label_new(ms_tr(
		"优先查验是否圆形底盘 + 480×480，符合即放行；"
		"未合规自动转换并终检",
		"Checks circular 480×480 compliance first; "
		"auto-converts non-compliant icons"));
	gtk_label_set_xalign(GTK_LABEL(c->summary_lbl), 0.0);
	gtk_widget_add_css_class(c->summary_lbl, "ms-muted");
	c->overview_pbar = gtk_progress_bar_new();

	gtk_widget_add_css_class(mgr_btn, "ms-primary");
	gtk_widget_add_css_class(regen_btn, "ms-tonal");
	gtk_widget_add_css_class(app_all, "ms-tertiary");
	gtk_widget_add_css_class(res_all, "ms-outlined");
	set_ptr(mgr_btn);
	set_ptr(regen_btn);
	set_ptr(app_all);
	set_ptr(res_all);
	g_signal_connect(mgr_btn, "clicked", G_CALLBACK(on_open_manager), c);
	g_signal_connect(regen_btn, "clicked",
			 G_CALLBACK(on_force_regen_clicked), c);
	g_signal_connect(app_all, "clicked",
			 G_CALLBACK(on_apply_all_clicked), c);
	g_signal_connect(res_all, "clicked",
			 G_CALLBACK(on_restore_all_clicked), c);
	gtk_box_append(GTK_BOX(mgr_btns), mgr_btn);
	gtk_box_append(GTK_BOX(mgr_btns), regen_btn);
	gtk_box_append(GTK_BOX(mgr_btns), app_all);
	gtk_box_append(GTK_BOX(mgr_btns), res_all);

	gtk_widget_add_css_class(mgr_card, "ms-tile");
	gtk_widget_add_css_class(mgr_card, "ms-tile-single");
	gtk_box_append(GTK_BOX(mgr_card), mt);
	gtk_box_append(GTK_BOX(mgr_card), c->theme_lbl);
	gtk_box_append(GTK_BOX(mgr_card), c->summary_lbl);
	gtk_box_append(GTK_BOX(mgr_card), c->overview_pbar);
	gtk_box_append(GTK_BOX(mgr_card), mgr_btns);
	gtk_box_append(GTK_BOX(body), mgr_card);

	/* 单图标工作台 */
	gtk_label_set_xalign(GTK_LABEL(gtitle2), 0.0);
	gtk_widget_add_css_class(gtitle2, "ms-group-title");
	gtk_box_append(GTK_BOX(body), gtitle2);

	gtk_widget_add_css_class(pick_btn, "ms-tonal");
	gtk_widget_add_css_class(sample_btn, "ms-tertiary");
	set_ptr(pick_btn);
	set_ptr(sample_btn);
	g_signal_connect(pick_btn, "clicked", G_CALLBACK(on_pick_lab_icon), c);
	g_signal_connect(sample_btn, "clicked",
			 G_CALLBACK(on_test_sample_clicked), c);
	gtk_box_append(GTK_BOX(lab_btns), pick_btn);
	gtk_box_append(GTK_BOX(lab_btns), sample_btn);

	c->lab_orig_pic = gtk_picture_new();
	c->lab_out_pic = gtk_picture_new();
	gtk_widget_set_size_request(c->lab_orig_pic, 88, 88);
	gtk_widget_set_size_request(c->lab_out_pic, 88, 88);
	c->lab_info_lbl = gtk_label_new(
		"可测试任意图标的三分支检测与 480×480 输出效果");
	gtk_label_set_xalign(GTK_LABEL(c->lab_info_lbl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(c->lab_info_lbl), TRUE);
	gtk_widget_set_hexpand(c->lab_info_lbl, TRUE);
	gtk_widget_add_css_class(c->lab_info_lbl, "ms-tile-title");

	gtk_box_append(GTK_BOX(cmp), c->lab_orig_pic);
	gtk_box_append(GTK_BOX(cmp), make_icon_lbl("chevron_right", 18));
	gtk_box_append(GTK_BOX(cmp), c->lab_out_pic);
	gtk_box_append(GTK_BOX(cmp), c->lab_info_lbl);

	c->lab_path_lbl = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(c->lab_path_lbl), 0.0);
	gtk_label_set_selectable(GTK_LABEL(c->lab_path_lbl), TRUE);
	gtk_widget_add_css_class(c->lab_path_lbl, "ms-muted");

	gtk_widget_add_css_class(lab, "ms-tile");
	gtk_widget_add_css_class(lab, "ms-tile-single");
	gtk_box_append(GTK_BOX(lab), lab_btns);
	gtk_box_append(GTK_BOX(lab), cmp);
	gtk_box_append(GTK_BOX(lab), c->lab_path_lbl);
	gtk_box_append(GTK_BOX(body), lab);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	return scr;
}

static GtkWidget *build_manager(struct icon_ui_ctx *c)
{
	static const char *const flts[] = {
		"全部", "已是圆形", "方形直切", "提Logo", "纯Logo", "已应用"
	};
	GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *back = gtk_button_new_with_label("← 返回");
	GtkWidget *regen = gtk_button_new_with_label("全量重生成");
	GtkWidget *app_all = gtk_button_new_with_label("全部应用");
	GtkWidget *res_all = gtk_button_new_with_label("全部还原");
	GtkWidget *scr = gtk_scrolled_window_new();

	gtk_widget_add_css_class(back, "ms-outlined");
	gtk_widget_add_css_class(regen, "ms-tonal");
	gtk_widget_add_css_class(app_all, "ms-primary");
	gtk_widget_add_css_class(res_all, "ms-outlined");
	set_ptr(back);
	set_ptr(regen);
	set_ptr(app_all);
	set_ptr(res_all);
	g_signal_connect(back, "clicked", G_CALLBACK(on_back_overview), c);
	g_signal_connect(regen, "clicked",
			 G_CALLBACK(on_force_regen_clicked), c);
	g_signal_connect(app_all, "clicked",
			 G_CALLBACK(on_apply_all_clicked), c);
	g_signal_connect(res_all, "clicked",
			 G_CALLBACK(on_restore_all_clicked), c);

	gtk_box_append(GTK_BOX(top), back);
	gtk_box_append(GTK_BOX(top), make_seg(flts, 6, c->filter_btns,
					      G_CALLBACK(on_filter_clicked),
					      c, "flt"));
	set_active_btn(c->filter_btns, 6, 0);

	c->mgr_progress = gtk_label_new("准备动态查询皮肤并扫描系统应用...");
	gtk_label_set_xalign(GTK_LABEL(c->mgr_progress), 0.0);
	gtk_widget_set_hexpand(c->mgr_progress, TRUE);
	gtk_widget_add_css_class(c->mgr_progress, "ms-muted");
	gtk_box_append(GTK_BOX(acts), c->mgr_progress);
	gtk_box_append(GTK_BOX(acts), regen);
	gtk_box_append(GTK_BOX(acts), app_all);
	gtk_box_append(GTK_BOX(acts), res_all);

	c->mgr_pbar = gtk_progress_bar_new();
	c->mgr_list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr),
				      c->mgr_list_box);

	gtk_box_append(GTK_BOX(root), top);
	gtk_box_append(GTK_BOX(root), acts);
	gtk_box_append(GTK_BOX(root), c->mgr_pbar);
	gtk_box_append(GTK_BOX(root), scr);
	return root;
}

GtkWidget *ms_icon_ui_create(GtkWindow *parent_win,
			     struct ms_config *cfg,
			     const struct ms_palette *pal,
			     ms_icon_ui_notify_fn notify,
			     void *user_data)
{
	struct icon_ui_ctx *c = g_new0(struct icon_ui_ctx, 1);

	c->win = parent_win;
	c->cfg = cfg;
	c->pal = pal;
	c->notify = notify;
	c->user_data = user_data;
	c->guard = g_new0(struct icon_ui_guard, 1);
	c->guard->refcnt = 1;
	c->guard->alive = 1;
	c->guard->c = c;
	ms_icon_list_init(&c->apps);
	c->tex_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
					     g_free, g_object_unref);
	c->mgr_dirty = true;

	c->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(c->stack),
				      GTK_STACK_TRANSITION_TYPE_NONE);
	gtk_stack_add_named(GTK_STACK(c->stack), build_overview(c), "overview");
	gtk_stack_add_named(GTK_STACK(c->stack), build_manager(c), "manager");

	g_object_set_data(G_OBJECT(c->stack), "icon-ui-ctx", c);
	g_signal_connect(c->stack, "destroy", G_CALLBACK(on_ctx_destroy), c);
	ms_icon_ui_sync(c->stack);
	return c->stack;
}

void ms_icon_ui_sync(GtkWidget *page)
{
	struct icon_ui_ctx *c;
	int sidx = 0;
	guint iidx = 1;
	guint i;

	if (!page)
		return;
	c = g_object_get_data(G_OBJECT(page), "icon-ui-ctx");
	if (!c)
		return;
	if (c->cfg->icon_out_size == 256)
		sidx = 1;
	else if (c->cfg->icon_out_size == 512)
		sidx = 2;
	set_active_btn(c->style_btns, 2, (int)c->cfg->icon_style);
	if (c->plate_row)
		gtk_widget_set_sensitive(
			c->plate_row,
			c->cfg->icon_style == MS_ICON_STYLE_COLOR);
	set_active_btn(c->size_btns, 3, sidx);
	set_active_btn(c->plate_btns, 4, (int)c->cfg->icon_plate);
	for (i = 0; i < G_N_ELEMENTS(interval_presets); ++i) {
		if (c->cfg->icon_scan_interval == interval_presets[i]) {
			iidx = i;
			break;
		}
	}
	if (c->interval_dd) {
		c->syncing_dd = true;
		gtk_drop_down_set_selected(GTK_DROP_DOWN(c->interval_dd), iidx);
		c->syncing_dd = false;
	}
	if (c->watcher)
		ms_icon_watcher_update_cfg(c->watcher, c->cfg, c->pal);
}

void ms_icon_ui_on_enter(GtkWidget *page)
{
	struct icon_ui_ctx *c;

	if (!page)
		return;
	c = g_object_get_data(G_OBJECT(page), "icon-ui-ctx");
	if (!c)
		return;
	ensure_watcher_running(c);
}
