/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * wall_daemon.c - 自研多屏 Wayland Layer-Shell 动态壁纸渲染守护进程
 *
 * 架构职责：
 *   - 为每台接入显示器在 wlr-layer-shell BACKGROUND 层创建 "wallpaper" 命名空间
 *     的独立 GtkGLArea 窗口，经 Niri place-within-backdrop 同步至 Overview。
 *   - 切换壁纸时采用“两阶段无卡顿切换”：视频后台预卷至首帧就绪再原子接管，
 *     场景在独立 GThread 完成磁盘解压/着色器转译，主线程仅执行快速 GL 上传。
 *   - 帧步长锁定 Wayland GdkFrameClock VSync 时间戳；静态封面按需绘制防空转。
 */
#include <epoxy/gl.h>
#include <errno.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "shell_ipc.h"
#include "wall_daemon.h"
#include "wall_lib.h"
#include "we_scene.h"
#include "we_video.h"

#define WALL_DAEMON_APP_ID	MS_APP_ID ".wallpaper"
#define WALL_IPC_WAIT_US	50000

/* 后台加载线程与主线程守护状态之间的原子引用计数存活守卫，防止退出期 UAF */
struct wall_daemon_guard {
	gint	refcnt;
	gint	alive;
};

/* 单台物理显示器独占的 Layer-Shell 窗口与 OpenGL 渲染上下文状态 */
struct wall_mon_view {
	struct wall_daemon_state	*st;
	GdkMonitor			*mon;
	GtkWidget			*win;
	GtkWidget			*gl_area;
	struct ms_we_video_gl		vid_gl;
	struct ms_we_scene		*scene;
	struct ms_we_scene_prep		*pending_prep;
	bool				clear_scene;
	bool				release_vid_gl;
	bool				static_drawn;
	int				static_w;
	int				static_h;
	int				fb_w;
	int				fb_h;
	guint				tick_id;
	gint64				last_frame_us;
	float				next_dt;
};

/* 动态壁纸守护进程全局状态：通过 load_gen 代际号自动丢弃过时的后台加载任务 */
struct wall_daemon_state {
	GtkApplication			*app;
	GSocketService			*ipc_svc;
	GListModel			*monitors;
	GPtrArray			*views;
	struct wall_daemon_guard	*guard;
	struct ms_config		cfg;
	struct ms_live_wall_item	item;
	bool				item_valid;
	struct ms_we_video		*video;
	struct ms_we_video		*pending_video;
	uint64_t			load_gen;
	guint				sig_usr2;
	guint				sig_term;
	guint				sig_int;
	char				sock_path[MS_PATH_MAX];
	char				pid_path[MS_PATH_MAX];
	bool				cleaned_up;
};

struct scene_prep_job {
	struct wall_daemon_state	*st;
	struct wall_daemon_guard	*guard;
	struct wall_mon_view		*view;
	uint64_t			gen;
	char				dir[MS_PATH_MAX];
	char				assets[MS_PATH_MAX];
	char				preview[MS_PATH_MAX];
	struct ms_we_scene_prep		*prep;
};

static void daemon_guard_unref(struct wall_daemon_guard *g)
{
	if (g && g_atomic_int_dec_and_test(&g->refcnt))
		g_free(g);
}

static bool view_is_alive(const struct wall_daemon_state *st,
			  const struct wall_mon_view *mv)
{
	guint i;

	if (!st || !st->views || !mv)
		return false;
	for (i = 0; i < st->views->len; ++i) {
		if (g_ptr_array_index(st->views, i) == mv)
			return true;
	}
	return false;
}

/* ---------- 后台线程预加载场景（主线程零磁盘/解压/解析卡顿） ---------- */

/*
 * on_scene_prep_done - 后台场景预加载完成后回到主线程交接结果
 *
 * 三重并发防线避免竞态与悬空指针：
 *   1. guard->alive 与 !cleaned_up 确认守护进程尚未退出；
 *   2. job->gen == st->load_gen 丢弃用户快速连切壁纸期间过期的旧加载任务；
 *   3. view_is_alive() 确认目标显示器未在加载途中被热拔出。
 * 通过校验后仅挂载 pending_prep 并标记 release_vid_gl，实际 GL 上传与销毁
 * 延迟至 on_gl_render() 合法上下文中执行。
 */
static gboolean on_scene_prep_done(gpointer data)
{
	struct scene_prep_job *job = data;
	struct wall_daemon_state *st = job->st;

	if (g_atomic_int_get(&job->guard->alive) && !st->cleaned_up &&
	    job->gen == st->load_gen && view_is_alive(st, job->view)) {
		struct wall_mon_view *mv = job->view;

		if (st->pending_video) {
			ms_we_video_destroy(st->pending_video);
			st->pending_video = NULL;
		}
		if (st->video) {
			guint k;

			ms_we_video_destroy(st->video);
			st->video = NULL;
			/* 多屏切离视频时通知全部显示器释放各自的 vid_gl 显存 */
			for (k = 0; st->views && k < st->views->len; ++k) {
				struct wall_mon_view *v =
					g_ptr_array_index(st->views, k);

				v->release_vid_gl = true;
			}
		}
		if (mv->pending_prep)
			ms_we_scene_prep_destroy(mv->pending_prep);
		mv->pending_prep = job->prep;
		mv->clear_scene = false;
		mv->release_vid_gl = true;
		mv->static_drawn = false;
		job->prep = NULL;
		if (mv->gl_area)
			gtk_gl_area_queue_render(GTK_GL_AREA(mv->gl_area));
	}
	if (job->prep)
		ms_we_scene_prep_destroy(job->prep);
	daemon_guard_unref(job->guard);
	g_free(job);
	return G_SOURCE_REMOVE;
}

static gpointer scene_prep_worker(gpointer data)
{
	struct scene_prep_job *job = data;

	job->prep = ms_we_scene_prep_create(job->dir, job->assets,
					    job->preview);
	g_idle_add(on_scene_prep_done, job);
	return NULL;
}

static void launch_scene_prep_for_view(struct wall_daemon_state *st,
				       struct wall_mon_view *mv)
{
	struct scene_prep_job *job;
	GThread *th;

	if (!st->item_valid || st->item.type == MS_LIVE_VIDEO || !mv)
		return;
	job = g_new0(struct scene_prep_job, 1);
	job->st = st;
	job->guard = st->guard;
	g_atomic_int_inc(&st->guard->refcnt);
	job->view = mv;
	job->gen = st->load_gen;
	snprintf(job->dir, sizeof(job->dir), "%s", st->item.dir);
	snprintf(job->assets, sizeof(job->assets), "%s",
		 st->cfg.steam_we_assets);
	snprintf(job->preview, sizeof(job->preview), "%s", st->item.preview);

	th = g_thread_new("ms-scene-prep", scene_prep_worker, job);
	g_thread_unref(th);
}

/* ---------- 守护进程内部：多屏 Layer-Shell 与 OpenGL 渲染 ---------- */

static void reload_media_source(struct wall_daemon_state *st)
{
	guint i;

	ms_config_load(&st->cfg);
	ms_wall_ensure_steam_we(&st->cfg, NULL);
	++st->load_gen;
	st->item_valid = false;
	if (st->pending_video) {
		ms_we_video_destroy(st->pending_video);
		st->pending_video = NULL;
	}

	if (st->cfg.live_wallpaper[0] != '\0' &&
	    ms_wall_load_live_item(st->cfg.live_wallpaper, &st->item) == 0) {
		st->item_valid = true;
		if (st->item.type == MS_LIVE_VIDEO &&
		    st->item.media[0] != '\0') {
			/* 后台预卷新视频首帧，旧壁纸平滑衔接直至首帧就绪 */
			st->pending_video = ms_we_video_create(st->item.media);
			return;
		}
		for (i = 0; st->views && i < st->views->len; ++i)
			launch_scene_prep_for_view(
				st, g_ptr_array_index(st->views, i));
		return;
	}

	if (st->video) {
		ms_we_video_destroy(st->video);
		st->video = NULL;
	}
	for (i = 0; st->views && i < st->views->len; ++i) {
		struct wall_mon_view *mv = g_ptr_array_index(st->views, i);

		mv->clear_scene = true;
		mv->release_vid_gl = true;
		mv->static_drawn = false;
		if (mv->gl_area)
			gtk_gl_area_queue_render(GTK_GL_AREA(mv->gl_area));
	}
	ms_trim_heap();
}

/*
 * promote_pending_video_if_ready - 等新视频首帧就绪后再平滑替换当前播放源
 *
 * 切换视频壁纸时先在 pending_video 中后台预卷解码；在首帧未就绪前继续保持旧
 * 壁纸渲染，首帧到达瞬间才销毁旧源并清场，彻底消除切壁纸时的短暂黑屏闪烁。
 */
static void promote_pending_video_if_ready(struct wall_daemon_state *st)
{
	guint i;

	if (!st->pending_video ||
	    !ms_we_video_has_new_frame(st->pending_video, 0))
		return;
	if (st->video)
		ms_we_video_destroy(st->video);
	st->video = st->pending_video;
	st->pending_video = NULL;

	for (i = 0; st->views && i < st->views->len; ++i) {
		struct wall_mon_view *mv = g_ptr_array_index(st->views, i);

		if (mv->pending_prep) {
			ms_we_scene_prep_destroy(mv->pending_prep);
			mv->pending_prep = NULL;
		}
		mv->clear_scene = true;
		mv->vid_gl.last_seq = 0;
		if (mv->gl_area)
			gtk_gl_area_queue_render(GTK_GL_AREA(mv->gl_area));
	}
}

static void on_gl_realize(GtkGLArea *area, gpointer data)
{
	struct wall_mon_view *mv = data;

	gtk_gl_area_make_current(area);
	if (gtk_gl_area_get_error(area))
		return;
	if (!mv->scene && !mv->pending_prep && mv->st->item_valid &&
	    mv->st->item.type != MS_LIVE_VIDEO)
		launch_scene_prep_for_view(mv->st, mv);
}

static void on_gl_unrealize(GtkGLArea *area, gpointer data)
{
	struct wall_mon_view *mv = data;

	gtk_gl_area_make_current(area);
	if (gtk_gl_area_get_error(area))
		return;
	if (mv->pending_prep) {
		ms_we_scene_prep_destroy(mv->pending_prep);
		mv->pending_prep = NULL;
	}
	if (mv->scene) {
		ms_we_scene_destroy(mv->scene);
		mv->scene = NULL;
	}
	ms_we_video_gl_destroy(&mv->vid_gl);
}

/*
 * on_gl_resize - 记录 GtkGLArea 实际物理帧缓冲像素宽高
 *
 * Wayland 小数缩放（1.25x/1.5x/1.75x）下 gtk_widget_get_scale_factor() 会向上
 * 取整导致估算尺寸偏大；通过 resize 回调直接缓存真实帧缓冲像素即可精确适配。
 */
static void on_gl_resize(GtkGLArea *area, gint width, gint height,
			 gpointer data)
{
	struct wall_mon_view *mv = data;

	(void)area;
	if (width > 0 && height > 0) {
		mv->fb_w = width;
		mv->fb_h = height;
		mv->static_drawn = false;
	}
}

static void resolve_view_fb_size(const struct wall_mon_view *mv,
				 int *w_out, int *h_out)
{
	int scale;

	if (mv->fb_w > 0 && mv->fb_h > 0) {
		*w_out = mv->fb_w;
		*h_out = mv->fb_h;
		return;
	}
	scale = gtk_widget_get_scale_factor(mv->gl_area);
	*w_out = gtk_widget_get_width(mv->gl_area) * scale;
	*h_out = gtk_widget_get_height(mv->gl_area) * scale;
}

/*
 * on_gl_render - GtkGLArea 帧回调：串行处理延迟 GL 资产切换并渲染当前帧
 *
 * 所有跨线程触发的 GPU 资源操作均汇聚到此处（确保持有当前 EGL 上下文）：
 *   1. release_vid_gl：切离视频壁纸时释放 NV12/PBO 显存。
 *   2. clear_scene：清空旧场景显存并重置静态帧缓存标记。
 *   3. pending_prep：消费后台预加载包生成新场景，并将首帧 dt 复位为 1/60s。
 */
static gboolean on_gl_render(GtkGLArea *area, GdkGLContext *ctx, gpointer data)
{
	struct wall_mon_view *mv = data;
	struct wall_daemon_state *st = mv->st;
	int w = 0;
	int h = 0;
	float dt;

	(void)area;
	(void)ctx;
	resolve_view_fb_size(mv, &w, &h);
	if (w <= 0 || h <= 0)
		return TRUE;

	dt = mv->next_dt > 0.0f ? mv->next_dt : (1.0f / 60.0f);
	mv->next_dt = 0.0f;

	if (mv->release_vid_gl && !st->video) {
		mv->release_vid_gl = false;
		ms_we_video_gl_destroy(&mv->vid_gl);
	}
	if (mv->clear_scene) {
		mv->clear_scene = false;
		mv->static_drawn = false;
		if (mv->scene) {
			ms_we_scene_destroy(mv->scene);
			mv->scene = NULL;
		}
	}
	if (mv->pending_prep) {
		struct ms_we_scene *next_sc =
			ms_we_scene_create_from_prep(mv->pending_prep);

		mv->pending_prep = NULL;
		if (mv->scene)
			ms_we_scene_destroy(mv->scene);
		mv->scene = next_sc;
		mv->static_drawn = false;
		dt = 1.0f / 60.0f;
	}

	if (st->video) {
		ms_we_video_render(st->video, &mv->vid_gl, w, h);
	} else if (mv->scene) {
		ms_we_scene_render(mv->scene, dt, w, h);
		if (ms_we_scene_is_static(mv->scene)) {
			mv->static_drawn = true;
			mv->static_w = w;
			mv->static_h = h;
		}
	} else {
		glViewport(0, 0, w, h);
		glClearColor(0.06f, 0.07f, 0.09f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	return TRUE;
}

static gboolean on_mon_tick(GtkWidget *w, GdkFrameClock *clk, gpointer data)
{
	struct wall_mon_view *mv = data;
	struct wall_daemon_state *st = mv->st;
	gint64 ft;

	(void)w;
	if (st->cleaned_up)
		return G_SOURCE_REMOVE;

	promote_pending_video_if_ready(st);

	/* 锁定 Wayland 合成器 VSync 呈现时间戳，消除动画步长抖动 */
	ft = clk ? gdk_frame_clock_get_frame_time(clk) :
		   g_get_monotonic_time();
	if (mv->last_frame_us > 0 && ft > mv->last_frame_us) {
		float dt = (float)(ft - mv->last_frame_us) / 1000000.0f;

		if (dt > 0.05f)
			dt = 1.0f / 60.0f;
		mv->next_dt = dt;
	} else {
		mv->next_dt = 1.0f / 60.0f;
	}
	mv->last_frame_us = ft;

	if (st->video) {
		if (ms_we_video_has_new_frame(st->video, mv->vid_gl.last_seq))
			gtk_gl_area_queue_render(GTK_GL_AREA(mv->gl_area));
	} else if (mv->pending_prep || mv->clear_scene || mv->release_vid_gl) {
		gtk_gl_area_queue_render(GTK_GL_AREA(mv->gl_area));
	} else if (mv->scene) {
		/* 静态回退封面仅在首次或视口变化时重绘，免去 60 FPS 空转 */
		if (ms_we_scene_is_static(mv->scene)) {
			int cw = 0;
			int ch = 0;

			resolve_view_fb_size(mv, &cw, &ch);
			if (!mv->static_drawn || cw != mv->static_w ||
			    ch != mv->static_h)
				gtk_gl_area_queue_render(
					GTK_GL_AREA(mv->gl_area));
		} else {
			gtk_gl_area_queue_render(GTK_GL_AREA(mv->gl_area));
		}
	}
	return G_SOURCE_CONTINUE;
}

static void destroy_mon_view(gpointer data)
{
	struct wall_mon_view *mv = data;

	if (!mv)
		return;
	if (mv->tick_id && mv->gl_area) {
		gtk_widget_remove_tick_callback(mv->gl_area, mv->tick_id);
		mv->tick_id = 0;
	}
	if (mv->pending_prep) {
		ms_we_scene_prep_destroy(mv->pending_prep);
		mv->pending_prep = NULL;
	}
	if (mv->win) {
		gtk_window_destroy(GTK_WINDOW(mv->win));
		mv->win = NULL;
	}
	g_clear_object(&mv->mon);
	g_free(mv);
}

static struct wall_mon_view *create_mon_view(struct wall_daemon_state *st,
					     GdkMonitor *mon)
{
	struct wall_mon_view *mv = g_new0(struct wall_mon_view, 1);

	mv->st = st;
	mv->mon = g_object_ref(mon);
	mv->win = gtk_application_window_new(st->app);
	gtk_window_set_decorated(GTK_WINDOW(mv->win), FALSE);

	/*
	 * 挂载到 Wayland wlr-layer-shell BACKGROUND 层并使用 "wallpaper"
	 * 命名空间：Niri 的 place-within-backdrop 规则将自动把该动态壁纸
	 * 同步展示到常规桌面底层与 Overview 概览背景中。
	 */
	if (gtk_layer_is_supported()) {
		gtk_layer_init_for_window(GTK_WINDOW(mv->win));
		gtk_layer_set_layer(GTK_WINDOW(mv->win),
				    GTK_LAYER_SHELL_LAYER_BACKGROUND);
		gtk_layer_set_namespace(GTK_WINDOW(mv->win), "wallpaper");
		gtk_layer_set_monitor(GTK_WINDOW(mv->win), mon);
		gtk_layer_set_exclusive_zone(GTK_WINDOW(mv->win), -1);
		gtk_layer_set_anchor(GTK_WINDOW(mv->win),
				     GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor(GTK_WINDOW(mv->win),
				     GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
		gtk_layer_set_anchor(GTK_WINDOW(mv->win),
				     GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_anchor(GTK_WINDOW(mv->win),
				     GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
		gtk_layer_set_keyboard_mode(
			GTK_WINDOW(mv->win),
			GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
	}

	mv->gl_area = gtk_gl_area_new();
	gtk_gl_area_set_allowed_apis(GTK_GL_AREA(mv->gl_area), GDK_GL_API_GL);
	gtk_gl_area_set_required_version(GTK_GL_AREA(mv->gl_area), 3, 3);
	gtk_gl_area_set_has_depth_buffer(GTK_GL_AREA(mv->gl_area), FALSE);
	gtk_gl_area_set_auto_render(GTK_GL_AREA(mv->gl_area), FALSE);
	gtk_widget_set_hexpand(mv->gl_area, TRUE);
	gtk_widget_set_vexpand(mv->gl_area, TRUE);

	g_signal_connect(mv->gl_area, "realize",
			 G_CALLBACK(on_gl_realize), mv);
	g_signal_connect(mv->gl_area, "unrealize",
			 G_CALLBACK(on_gl_unrealize), mv);
	g_signal_connect(mv->gl_area, "resize",
			 G_CALLBACK(on_gl_resize), mv);
	g_signal_connect(mv->gl_area, "render",
			 G_CALLBACK(on_gl_render), mv);

	gtk_window_set_child(GTK_WINDOW(mv->win), mv->gl_area);
	gtk_window_present(GTK_WINDOW(mv->win));
	mv->tick_id = gtk_widget_add_tick_callback(
		mv->gl_area, on_mon_tick, mv, NULL);
	return mv;
}

static void sync_monitor_views(struct wall_daemon_state *st)
{
	guint n;
	guint i;

	if (!st->monitors || !st->views)
		return;
	/* 移除已断开的显示器窗口 */
	for (i = st->views->len; i > 0; --i) {
		struct wall_mon_view *mv = g_ptr_array_index(st->views, i - 1);
		guint j;
		bool still = false;

		n = g_list_model_get_n_items(st->monitors);
		for (j = 0; j < n; ++j) {
			GdkMonitor *m = g_list_model_get_item(st->monitors, j);

			if (m == mv->mon)
				still = true;
			g_object_unref(m);
			if (still)
				break;
		}
		if (!still)
			g_ptr_array_remove_index(st->views, i - 1);
	}

	/* 为新接入的显示器创建背景窗口 */
	n = g_list_model_get_n_items(st->monitors);
	for (i = 0; i < n; ++i) {
		GdkMonitor *m = g_list_model_get_item(st->monitors, i);
		guint j;
		bool exists = false;

		for (j = 0; j < st->views->len; ++j) {
			struct wall_mon_view *mv =
				g_ptr_array_index(st->views, j);

			if (mv->mon == m) {
				exists = true;
				break;
			}
		}
		if (!exists)
			g_ptr_array_add(st->views, create_mon_view(st, m));
		g_object_unref(m);
	}
}

static void on_monitors_changed(GListModel *model, guint pos,
				guint rem, guint add, gpointer data)
{
	(void)model;
	(void)pos;
	(void)rem;
	(void)add;
	sync_monitor_views(data);
}

static gboolean on_wall_ipc_incoming(GSocketService *svc,
				     GSocketConnection *conn,
				     GObject *src, gpointer data)
{
	struct wall_daemon_state *st = data;
	GSocket *sock;
	char buf[64];
	gssize n;
	const char *reply = "err\n";

	(void)svc;
	(void)src;
	sock = g_socket_connection_get_socket(conn);
	if (!sock)
		return TRUE;
	g_socket_set_blocking(sock, FALSE);
	if (!g_socket_condition_timed_wait(sock, G_IO_IN, WALL_IPC_WAIT_US,
					   NULL, NULL)) {
		g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
		return TRUE;
	}
	n = g_socket_receive(sock, buf, sizeof(buf) - 1, NULL, NULL);
	if (n > 0) {
		buf[n] = '\0';
		g_strstrip(buf);
		if (strcmp(buf, "ping") == 0) {
			reply = "ok\n";
		} else if (strcmp(buf, "reload") == 0) {
			reload_media_source(st);
			reply = "ok\n";
		} else if (strcmp(buf, "quit") == 0) {
			reply = "ok\n";
			if (st->app)
				g_application_quit(G_APPLICATION(st->app));
		}
		g_socket_send(sock, reply, strlen(reply), NULL, NULL);
	}
	g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
	return TRUE;
}

static void start_wall_ipc(struct wall_daemon_state *st)
{
	GSocketAddress *addr;
	gboolean ok;
	char pid_buf[32];

	if (ms_wall_daemon_sock_path(st->sock_path,
				     sizeof(st->sock_path)) == 0) {
		unlink(st->sock_path);
		st->ipc_svc = g_socket_service_new();
		addr = g_unix_socket_address_new(st->sock_path);
		ok = g_socket_listener_add_address(
			G_SOCKET_LISTENER(st->ipc_svc), addr,
			G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
			NULL, NULL, NULL);
		g_object_unref(addr);
		if (ok) {
			chmod(st->sock_path, 0600);
			g_signal_connect(st->ipc_svc, "incoming",
					 G_CALLBACK(on_wall_ipc_incoming), st);
			g_socket_service_start(st->ipc_svc);
		} else {
			g_clear_object(&st->ipc_svc);
			st->sock_path[0] = '\0';
		}
	}
	if (ms_wall_daemon_pid_path(st->pid_path, sizeof(st->pid_path)) == 0) {
		snprintf(pid_buf, sizeof(pid_buf), "%d\n", (int)getpid());
		g_file_set_contents(st->pid_path, pid_buf, -1, NULL);
	}
}

static gboolean on_wall_sig_usr2(gpointer data)
{
	reload_media_source(data);
	return G_SOURCE_CONTINUE;
}

static gboolean on_wall_sig_term(gpointer data)
{
	struct wall_daemon_state *st = data;

	if (st->app)
		g_application_quit(G_APPLICATION(st->app));
	return G_SOURCE_REMOVE;
}

static void cleanup_wall_daemon(struct wall_daemon_state *st)
{
	if (st->cleaned_up)
		return;
	st->cleaned_up = true;
	if (st->guard)
		g_atomic_int_set(&st->guard->alive, 0);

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
	if (st->ipc_svc) {
		g_socket_service_stop(st->ipc_svc);
		g_socket_listener_close(G_SOCKET_LISTENER(st->ipc_svc));
		g_clear_object(&st->ipc_svc);
	}
	if (st->monitors) {
		g_signal_handlers_disconnect_by_data(st->monitors, st);
		st->monitors = NULL;
	}
	if (st->views) {
		g_ptr_array_unref(st->views);
		st->views = NULL;
	}
	if (st->pending_video) {
		ms_we_video_destroy(st->pending_video);
		st->pending_video = NULL;
	}
	if (st->video) {
		ms_we_video_destroy(st->video);
		st->video = NULL;
	}
	if (st->sock_path[0] != '\0') {
		unlink(st->sock_path);
		st->sock_path[0] = '\0';
	}
	if (st->pid_path[0] != '\0') {
		unlink(st->pid_path);
		st->pid_path[0] = '\0';
	}
}

static void on_wall_daemon_activate(GtkApplication *app, gpointer data)
{
	struct wall_daemon_state *st = data;
	GdkDisplay *disp;

	st->app = app;
	g_application_hold(G_APPLICATION(app));
	st->views = g_ptr_array_new_with_free_func(destroy_mon_view);

	disp = gdk_display_get_default();
	if (disp) {
		st->monitors = gdk_display_get_monitors(disp);
		g_signal_connect(st->monitors, "items-changed",
				 G_CALLBACK(on_monitors_changed), st);
		sync_monitor_views(st);
	}
	reload_media_source(st);

	start_wall_ipc(st);
	st->sig_usr2 = g_unix_signal_add(SIGUSR2, on_wall_sig_usr2, st);
	st->sig_term = g_unix_signal_add(SIGTERM, on_wall_sig_term, st);
	st->sig_int = g_unix_signal_add(SIGINT, on_wall_sig_term, st);
	ms_trim_heap();
}

static void on_wall_daemon_shutdown(GtkApplication *app, gpointer data)
{
	(void)app;
	cleanup_wall_daemon(data);
}

int ms_wall_daemon_run(const struct ms_config *cfg)
{
	struct wall_daemon_state *st;
	GtkApplication *app;
	int status;

	if (!cfg)
		return 1;
	if (ms_wall_daemon_is_running())
		return 0;

	st = g_new0(struct wall_daemon_state, 1);
	st->cfg = *cfg;
	st->guard = g_new0(struct wall_daemon_guard, 1);
	st->guard->refcnt = 1;
	st->guard->alive = 1;
	app = gtk_application_new(WALL_DAEMON_APP_ID,
				  G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate",
			 G_CALLBACK(on_wall_daemon_activate), st);
	g_signal_connect(app, "shutdown",
			 G_CALLBACK(on_wall_daemon_shutdown), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	cleanup_wall_daemon(st);
	daemon_guard_unref(st->guard);
	g_object_unref(app);
	g_free(st);
	return status;
}
