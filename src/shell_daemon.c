/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * shell_daemon.c - Material Shell 单进程常驻统一壳层守护 (--shell-daemon)
 *
 * 架构设计：将 Dock 任务栏、日历弹窗、应用启动器、左上角快捷面板、Niri 工作区
 * 紧缩线程、Wayland Gamma 护眼线程、应用图标巡检与定时换壁纸整合至单一 GTK4
 * 进程内，全局仅共享一份 CSS Provider 与 settings.ini 文件监视器，大幅降低常驻
 * 内存并实现毫秒级浮层弹出与互斥收起。
 * 通信接口：
 *   - Unix 套接字 ($XDG_RUNTIME_DIR/material-shell-daemon.sock) 接收控制命令。
 *   - SIGUSR1 / SIGHUP / SIGUSR2 与自管道 SIGRTMIN+1..4 供 Waybar 直呼。
 */
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bar_live.h"
#include "calendar.h"
#include "dock.h"
#include "i18n.h"
#include "icon_watch.h"
#include "launcher.h"
#include "niri_ws.h"
#include "quick_panel.h"
#include "render.h"
#include "right_panel.h"
#include "shell_daemon.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "theme_css.h"
#include "wall_fade.h"
#include "wall_lib.h"

#define SHELL_DAEMON_APP_ID	MS_APP_ID ".daemon"
#define RELOAD_DEBOUNCE_MS	15U
#define ICON_BOOT_DELAY_MS	1500U
#define POPUP_RECLAIM_SEC	45U
#define IPC_WAIT_US		50000

/* 自管道写端 fd：信号处理函数仅通过 async-signal-safe write() 唤醒主循环 */
static volatile sig_atomic_t g_rt_pipe_wr = -1;

/*
 * struct shell_daemon_state - 统一壳层守护的全局运行态（仅 GTK 主线程访问）
 *
 * 各子模块（dock/cal/launcher/panel）共享同一 GtkApplication 与 CSS Provider；
 * 后台线程（niri_ws/gamma/icon_w）在 cleanup_daemon_state 中按逆序安全回收。
 */
struct shell_daemon_state {
	GtkApplication			*app;
	GtkCssProvider			*css;
	GFileMonitor			*cfg_mon;
	GSocketService			*ipc_svc;
	struct ms_dock_handle		*dock;
	struct ms_cal_handle		*cal;
	struct ms_launcher_handle	*launcher;
	struct ms_panel_handle		*panel;
	struct ms_rpanel_handle		*rpanel;
	struct ms_bar_live		*bar_live;
	struct ms_niri_ws_worker	*niri_ws;
	struct ms_gamma_worker		*gamma;
	struct ms_icon_watcher		*icon_w;
	int				rt_pipe[2];
	guint				rt_src;
	guint				sig_usr1;
	guint				sig_hup;
	guint				sig_usr2;
	guint				sig_term;
	guint				sig_int;
	guint				reload_id;
	guint				icon_boot_id;
	guint				reclaim_id;
	guint				wall_rot_id;
	bool				wall_rot_on;
	int				wall_rot_min;
	bool				auto_apply_icons;
	bool				cleaned_up;
	char				sock_path[MS_PATH_MAX];
	char				pid_path[MS_PATH_MAX];
	struct ms_config		cfg;
	struct ms_palette		pal;
};

/*
 * 空闲浮层回收：日历/启动器/右上浮层收起超过 45 秒后自动卸载控件与缓存，
 * 并触发 ms_trim_heap() 归还堆页；左侧快捷面板因常驻剪贴板与通知监听不予卸载。
 */
static gboolean on_popup_reclaim_cb(gpointer data)
{
	struct shell_daemon_state *st = data;
	bool still_open = false;
	bool freed = false;

	if (st->cleaned_up) {
		st->reclaim_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (st->launcher) {
		if (ms_launcher_daemon_visible(st->launcher)) {
			still_open = true;
		} else {
			ms_launcher_detach(st->launcher);
			st->launcher = NULL;
			freed = true;
		}
	}
	if (st->cal) {
		if (ms_calendar_daemon_visible(st->cal)) {
			still_open = true;
		} else {
			ms_calendar_detach(st->cal);
			st->cal = NULL;
			freed = true;
		}
	}
	if (st->rpanel) {
		if (ms_rpanel_daemon_visible(st->rpanel)) {
			still_open = true;
		} else {
			ms_rpanel_detach(st->rpanel);
			st->rpanel = NULL;
			freed = true;
		}
	}
	if (freed)
		ms_trim_heap();
	if (still_open)
		return G_SOURCE_CONTINUE;
	st->reclaim_id = 0;
	return G_SOURCE_REMOVE;
}

static void schedule_popup_reclaim(struct shell_daemon_state *st)
{
	if (!st || st->cleaned_up)
		return;
	if (st->reclaim_id)
		g_source_remove(st->reclaim_id);
	st->reclaim_id = g_timeout_add_seconds(POPUP_RECLAIM_SEC,
					       on_popup_reclaim_cb, st);
}

/*
 * 按需懒挂载浮层（日历/启动器/右上快捷面板）：冷启动零多余控件与图标解码，
 * 首次按键/点击呼出时瞬间构建并复用全局共享 CSS Provider。
 */
static struct ms_cal_handle *ensure_calendar(struct shell_daemon_state *st)
{
	if (!st->cal && st->app && !st->cleaned_up)
		st->cal = ms_calendar_attach(st->app, &st->cfg, &st->pal);
	schedule_popup_reclaim(st);
	return st->cal;
}

static struct ms_launcher_handle *ensure_launcher(struct shell_daemon_state *st)
{
	if (!st->launcher && st->app && !st->cleaned_up)
		st->launcher = ms_launcher_attach(st->app, &st->cfg, &st->pal);
	schedule_popup_reclaim(st);
	return st->launcher;
}

static struct ms_panel_handle *ensure_panel(struct shell_daemon_state *st)
{
	if (!st->panel && st->app && !st->cleaned_up)
		st->panel = ms_panel_attach(st->app, &st->cfg, &st->pal);
	return st->panel;
}

static struct ms_rpanel_handle *ensure_rpanel(struct shell_daemon_state *st)
{
	if (!st->rpanel && st->app && !st->cleaned_up)
		st->rpanel = ms_rpanel_attach(st->app, &st->cfg, &st->pal);
	schedule_popup_reclaim(st);
	return st->rpanel;
}

/* 浮层互斥原则：弹出日历/启动器/快捷面板任一组件时先收起其余浮层防遮挡 */
static void toggle_calendar(struct shell_daemon_state *st)
{
	if (ms_launcher_daemon_visible(st->launcher))
		ms_launcher_daemon_hide(st->launcher);
	if (ms_panel_daemon_visible(st->panel))
		ms_panel_daemon_hide(st->panel);
	if (ms_rpanel_daemon_visible(st->rpanel))
		ms_rpanel_daemon_hide(st->rpanel);
	ms_calendar_daemon_toggle(ensure_calendar(st));
}

static void toggle_launcher(struct shell_daemon_state *st)
{
	if (ms_calendar_daemon_visible(st->cal))
		ms_calendar_daemon_hide(st->cal);
	if (ms_panel_daemon_visible(st->panel))
		ms_panel_daemon_hide(st->panel);
	if (ms_rpanel_daemon_visible(st->rpanel))
		ms_rpanel_daemon_hide(st->rpanel);
	ms_launcher_daemon_toggle(ensure_launcher(st));
}

static void toggle_panel(struct shell_daemon_state *st, enum ms_panel_tab tab)
{
	if (ms_calendar_daemon_visible(st->cal))
		ms_calendar_daemon_hide(st->cal);
	if (ms_launcher_daemon_visible(st->launcher))
		ms_launcher_daemon_hide(st->launcher);
	if (ms_rpanel_daemon_visible(st->rpanel))
		ms_rpanel_daemon_hide(st->rpanel);
	ms_panel_daemon_toggle(ensure_panel(st), tab);
}

static void toggle_rpanel(struct shell_daemon_state *st, enum ms_rpanel_tab tab)
{
	if (ms_calendar_daemon_visible(st->cal))
		ms_calendar_daemon_hide(st->cal);
	if (ms_launcher_daemon_visible(st->launcher))
		ms_launcher_daemon_hide(st->launcher);
	if (ms_panel_daemon_visible(st->panel))
		ms_panel_daemon_hide(st->panel);
	ms_rpanel_daemon_toggle(ensure_rpanel(st), tab);
}

/*
 * on_rt_panel_sig - 实时信号处理函数（仅写入单字节事件码到自管道）
 *
 * 严禁在信号上下文直接操作 GTK/GLib；事件码约定：
 *   1=通知面板, 2=剪贴板面板, 3=设备面板, 4=切换 Dock 显隐。
 */
static void on_rt_panel_sig(int sig)
{
	int fd = g_rt_pipe_wr;
	unsigned char code;

	if (fd < 0)
		return;
	if (sig == SIGRTMIN + 1)
		code = 1;
	else if (sig == SIGRTMIN + 2)
		code = 2;
	else if (sig == SIGRTMIN + 3)
		code = 3;
	else if (sig == SIGRTMIN + 4)
		code = 4;
	else
		return;
	{
		ssize_t n = write(fd, &code, 1);

		(void)n;
	}
}

static gboolean on_rt_pipe_readable(gint fd, GIOCondition cond, gpointer data)
{
	struct shell_daemon_state *st = data;
	unsigned char buf[32];
	ssize_t n;
	ssize_t i;

	(void)cond;
	if (st->cleaned_up)
		return G_SOURCE_REMOVE;
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		for (i = 0; i < n; ++i) {
			if (buf[i] == 1)
				toggle_panel(st, MS_PANEL_TAB_NOTIF);
			else if (buf[i] == 2)
				toggle_panel(st, MS_PANEL_TAB_CLIP);
			else if (buf[i] == 3)
				toggle_panel(st, MS_PANEL_TAB_DEVICES);
			else if (buf[i] == 4)
				ms_dock_toggle_visible(st->dock);
		}
	}
	return G_SOURCE_CONTINUE;
}

static void setup_rt_panel_signals(struct shell_daemon_state *st)
{
	struct sigaction sa;
	int i;

	st->rt_pipe[0] = -1;
	st->rt_pipe[1] = -1;
	if (pipe(st->rt_pipe) != 0)
		return;
	for (i = 0; i < 2; ++i) {
		int fl = fcntl(st->rt_pipe[i], F_GETFL, 0);

		if (fl >= 0)
			fcntl(st->rt_pipe[i], F_SETFL, fl | O_NONBLOCK);
		fcntl(st->rt_pipe[i], F_SETFD, FD_CLOEXEC);
	}
	g_rt_pipe_wr = st->rt_pipe[1];
	st->rt_src = g_unix_fd_add(st->rt_pipe[0], G_IO_IN,
				   on_rt_pipe_readable, st);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_rt_panel_sig;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGRTMIN + 1, &sa, NULL);
	sigaction(SIGRTMIN + 2, &sa, NULL);
	sigaction(SIGRTMIN + 3, &sa, NULL);
	sigaction(SIGRTMIN + 4, &sa, NULL);
}

static void teardown_rt_panel_signals(struct shell_daemon_state *st)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGRTMIN + 1, &sa, NULL);
	sigaction(SIGRTMIN + 2, &sa, NULL);
	sigaction(SIGRTMIN + 3, &sa, NULL);
	sigaction(SIGRTMIN + 4, &sa, NULL);
	g_rt_pipe_wr = -1;
	if (st->rt_src) {
		g_source_remove(st->rt_src);
		st->rt_src = 0;
	}
	if (st->rt_pipe[0] >= 0) {
		close(st->rt_pipe[0]);
		st->rt_pipe[0] = -1;
	}
	if (st->rt_pipe[1] >= 0) {
		close(st->rt_pipe[1]);
		st->rt_pipe[1] = -1;
	}
}

static gboolean on_wall_rotate_tick(gpointer data)
{
	struct shell_daemon_state *st = data;

	if (st->cleaned_up)
		return G_SOURCE_REMOVE;
	ms_config_load(&st->cfg);
	if (!st->cfg.wall_auto_rotate) {
		st->wall_rot_id = 0;
		st->wall_rot_on = false;
		return G_SOURCE_REMOVE;
	}
	ms_wall_rotate_once(&st->cfg, &st->pal, true);
	ms_trim_heap();
	return G_SOURCE_CONTINUE;
}

static void sync_wall_rotate_timer(struct shell_daemon_state *st)
{
	int mins = ms_wall_rotate_minutes_valid(st->cfg.wall_rotate_min);
	bool want = st->cfg.wall_auto_rotate;

	if (want == st->wall_rot_on && mins == st->wall_rot_min &&
	    (!want || st->wall_rot_id != 0))
		return;
	if (st->wall_rot_id) {
		g_source_remove(st->wall_rot_id);
		st->wall_rot_id = 0;
	}
	st->wall_rot_on = want;
	st->wall_rot_min = mins;
	if (want && !st->cleaned_up)
		st->wall_rot_id = g_timeout_add_seconds(
			(guint)(mins * 60), on_wall_rotate_tick, st);
}

static gboolean apply_reload_cb(gpointer data)
{
	struct shell_daemon_state *st = data;

	st->reload_id = 0;
	if (st->cleaned_up)
		return G_SOURCE_REMOVE;
	ms_config_load(&st->cfg);
	ms_i18n_set_lang(st->cfg.ui_lang);
	ms_palette_generate(&st->cfg, &st->pal);
	if (st->css)
		ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);
	ms_dock_apply_reload(st->dock, &st->cfg, &st->pal);
	ms_calendar_daemon_reload(st->cal, &st->cfg, &st->pal);
	ms_launcher_daemon_reload(st->launcher, &st->cfg, &st->pal);
	ms_panel_daemon_reload(st->panel, &st->cfg, &st->pal);
	ms_rpanel_daemon_reload(st->rpanel, &st->cfg, &st->pal);
	ms_bar_live_reload(st->bar_live, &st->cfg);
	ms_sys_gamma_worker_reload(st->gamma);
	ms_icon_watcher_update_cfg(st->icon_w, &st->cfg, &st->pal);
	sync_wall_rotate_timer(st);
	ms_trim_heap();
	return G_SOURCE_REMOVE;
}

static void schedule_reload(struct shell_daemon_state *st)
{
	if (st->cleaned_up)
		return;
	if (st->reload_id)
		g_source_remove(st->reload_id);
	st->reload_id = g_timeout_add(RELOAD_DEBOUNCE_MS,
				      apply_reload_cb, st);
}

static void on_cfg_changed(void *data)
{
	schedule_reload(data);
}

static gboolean on_sig_usr1(gpointer data)
{
	toggle_launcher(data);
	return G_SOURCE_CONTINUE;
}

static gboolean on_sig_hup(gpointer data)
{
	toggle_calendar(data);
	return G_SOURCE_CONTINUE;
}

static gboolean on_sig_usr2(gpointer data)
{
	schedule_reload(data);
	return G_SOURCE_CONTINUE;
}

static gboolean on_sig_term(gpointer data)
{
	struct shell_daemon_state *st = data;

	if (st->app)
		g_application_quit(G_APPLICATION(st->app));
	return G_SOURCE_REMOVE;
}

static const char *dispatch_ipc_cmd(struct shell_daemon_state *st,
				    const char *cmd)
{
	if (strcmp(cmd, "ping") == 0)
		return "ok\n";
	if (strcmp(cmd, "calendar") == 0) {
		toggle_calendar(st);
		return "ok\n";
	}
	if (strcmp(cmd, "launcher") == 0) {
		toggle_launcher(st);
		return "ok\n";
	}
	if (strcmp(cmd, "panel:notif") == 0) {
		toggle_panel(st, MS_PANEL_TAB_NOTIF);
		return "ok\n";
	}
	if (strcmp(cmd, "panel:clip") == 0) {
		toggle_panel(st, MS_PANEL_TAB_CLIP);
		return "ok\n";
	}
	if (strcmp(cmd, "panel:dev") == 0) {
		toggle_panel(st, MS_PANEL_TAB_DEVICES);
		return "ok\n";
	}
	if (strcmp(cmd, "rpanel:net") == 0) {
		toggle_rpanel(st, MS_RPANEL_NET);
		return "ok\n";
	}
	if (strcmp(cmd, "rpanel:bt") == 0) {
		toggle_rpanel(st, MS_RPANEL_BT);
		return "ok\n";
	}
	if (strcmp(cmd, "rpanel:audio") == 0) {
		toggle_rpanel(st, MS_RPANEL_AUDIO);
		return "ok\n";
	}
	if (strcmp(cmd, "dock:toggle") == 0) {
		ms_dock_toggle_visible(st->dock);
		return "ok\n";
	}
	if (strcmp(cmd, "bar:resync") == 0) {
		ms_bar_live_resync_signals();
		return "ok\n";
	}
	if (strcmp(cmd, "reload") == 0) {
		schedule_reload(st);
		return "ok\n";
	}
	if (strcmp(cmd, "gamma") == 0) {
		ms_sys_gamma_worker_reload(st->gamma);
		return "ok\n";
	}
	if (strcmp(cmd, "icons") == 0) {
		ms_icon_watcher_reload_verified(st->icon_w);
		ms_dock_refresh_icons(st->dock);
		if (st->launcher)
			ms_launcher_refresh_icons(st->launcher);
		return "ok\n";
	}
	if (strncmp(cmd, "wallfade:", 9) == 0 && cmd[9] != '\0') {
		ms_wall_fade_daemon_start(st->app, cmd + 9);
		return "ok\n";
	}
	if (strcmp(cmd, "wall:rotate") == 0) {
		ms_config_load(&st->cfg);
		ms_wall_rotate_once(&st->cfg, &st->pal, true);
		return "ok\n";
	}
	if (strcmp(cmd, "quit") == 0) {
		if (st->app)
			g_application_quit(G_APPLICATION(st->app));
		return "ok\n";
	}
	return "err\n";
}

static gboolean on_ipc_incoming(GSocketService *svc,
				GSocketConnection *conn,
				GObject *src, gpointer data)
{
	struct shell_daemon_state *st = data;
	GSocket *sock;
	char buf[MS_PATH_MAX + 32];
	gssize n;
	const char *reply;

	(void)svc;
	(void)src;
	sock = g_socket_connection_get_socket(conn);
	if (!sock)
		return TRUE;

	g_socket_set_blocking(sock, FALSE);
	if (!g_socket_condition_timed_wait(sock, G_IO_IN, IPC_WAIT_US,
					   NULL, NULL)) {
		g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
		return TRUE;
	}
	n = g_socket_receive(sock, buf, sizeof(buf) - 1, NULL, NULL);
	if (n > 0) {
		buf[n] = '\0';
		g_strstrip(buf);
		reply = dispatch_ipc_cmd(st, buf);
		g_socket_send(sock, reply, strlen(reply), NULL, NULL);
	}
	g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
	return TRUE;
}

static void start_ipc_server(struct shell_daemon_state *st)
{
	GSocketAddress *addr;
	gboolean ok;

	if (ms_shell_sock_path(st->sock_path, sizeof(st->sock_path)) != 0)
		return;
	unlink(st->sock_path);
	st->ipc_svc = g_socket_service_new();
	addr = g_unix_socket_address_new(st->sock_path);
	ok = g_socket_listener_add_address(G_SOCKET_LISTENER(st->ipc_svc),
					   addr, G_SOCKET_TYPE_STREAM,
					   G_SOCKET_PROTOCOL_DEFAULT,
					   NULL, NULL, NULL);
	g_object_unref(addr);
	if (!ok) {
		g_clear_object(&st->ipc_svc);
		st->sock_path[0] = '\0';
		return;
	}
	chmod(st->sock_path, 0600);
	g_signal_connect(st->ipc_svc, "incoming",
			 G_CALLBACK(on_ipc_incoming), st);
	g_socket_service_start(st->ipc_svc);
}

static void save_daemon_pid(struct shell_daemon_state *st)
{
	char buf[32];

	if (ms_shell_pid_path(st->pid_path, sizeof(st->pid_path)) != 0)
		return;
	snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	g_file_set_contents(st->pid_path, buf, -1, NULL);
}

static gboolean on_icon_boot_cb(gpointer data)
{
	struct shell_daemon_state *st = data;

	st->icon_boot_id = 0;
	if (st->cleaned_up)
		return G_SOURCE_REMOVE;
	st->icon_w = ms_icon_watcher_start(
		&st->cfg, &st->pal,
		st->cfg.icon_scan_interval > 0 ?
		(unsigned int)st->cfg.icon_scan_interval :
		MS_ICON_SCAN_INTERVAL,
		st->auto_apply_icons, NULL, NULL);
	return G_SOURCE_REMOVE;
}

static void clear_signal_sources(struct shell_daemon_state *st)
{
	if (st->reload_id) {
		g_source_remove(st->reload_id);
		st->reload_id = 0;
	}
	if (st->icon_boot_id) {
		g_source_remove(st->icon_boot_id);
		st->icon_boot_id = 0;
	}
	if (st->reclaim_id) {
		g_source_remove(st->reclaim_id);
		st->reclaim_id = 0;
	}
	if (st->wall_rot_id) {
		g_source_remove(st->wall_rot_id);
		st->wall_rot_id = 0;
	}
	if (st->sig_usr1) {
		g_source_remove(st->sig_usr1);
		st->sig_usr1 = 0;
	}
	if (st->sig_hup) {
		g_source_remove(st->sig_hup);
		st->sig_hup = 0;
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
}

static void cleanup_daemon_state(struct shell_daemon_state *st)
{
	if (st->cleaned_up)
		return;
	st->cleaned_up = true;

	clear_signal_sources(st);
	teardown_rt_panel_signals(st);
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->ipc_svc) {
		g_socket_service_stop(st->ipc_svc);
		g_socket_listener_close(G_SOCKET_LISTENER(st->ipc_svc));
		g_clear_object(&st->ipc_svc);
	}

	ms_bar_live_stop(st->bar_live);
	st->bar_live = NULL;
	ms_icon_watcher_stop(st->icon_w);
	st->icon_w = NULL;
	ms_niri_ws_worker_stop(st->niri_ws);
	st->niri_ws = NULL;
	ms_sys_gamma_worker_stop(st->gamma);
	st->gamma = NULL;

	ms_wallpaper_set_transition_hook(NULL, NULL);
	ms_wall_fade_daemon_cancel();

	ms_rpanel_detach(st->rpanel);
	st->rpanel = NULL;
	ms_panel_detach(st->panel);
	st->panel = NULL;
	ms_launcher_detach(st->launcher);
	st->launcher = NULL;
	ms_calendar_detach(st->cal);
	st->cal = NULL;
	ms_dock_detach(st->dock);
	st->dock = NULL;

	if (st->css) {
		gtk_style_context_remove_provider_for_display(
			gdk_display_get_default(),
			GTK_STYLE_PROVIDER(st->css));
		g_clear_object(&st->css);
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

static void on_daemon_wall_transition(const char *path, void *ud)
{
	struct shell_daemon_state *st = ud;

	if (!st || st->cleaned_up)
		return;
	ms_wall_fade_daemon_start(st->app, path);
}

static void on_daemon_activate(GtkApplication *app, gpointer data)
{
	struct shell_daemon_state *st = data;

	st->app = app;
	g_application_hold(G_APPLICATION(app));
	save_daemon_pid(st);
	ms_render_ensure_self_icon();

	/* 统一守护内仅注册一份全局 CSS Provider 与一份配置监听 */
	st->css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);

	/* 常驻挂载 Dock 与快捷中心（保活剪贴板/通知监听），其余浮层按需懒建 */
	st->dock = ms_dock_attach(app, &st->cfg, &st->pal);
	st->panel = ms_panel_attach(app, &st->cfg, &st->pal);
	st->bar_live = ms_bar_live_start(&st->cfg);
	st->niri_ws = ms_niri_ws_worker_start();
	st->gamma = ms_sys_gamma_worker_start();
	st->icon_boot_id = g_timeout_add(ICON_BOOT_DELAY_MS,
					 on_icon_boot_cb, st);
	if (st->cfg.wall_kind == MS_WALL_LIVE &&
	    st->cfg.live_wallpaper[0] != '\0' &&
	    (st->cfg.module_flags & MS_MOD_APPLY_WALL) &&
	    !ms_wall_daemon_is_running())
		ms_wall_daemon_apply_live(&st->cfg);
	else if (st->cfg.wall_kind == MS_WALL_STATIC &&
		 st->cfg.wallpaper[0] != '\0' &&
		 (st->cfg.module_flags & MS_MOD_APPLY_WALL) &&
		 g_file_test(st->cfg.wallpaper, G_FILE_TEST_IS_REGULAR))
		ms_wallpaper_apply_desktop(st->cfg.wallpaper);
	sync_wall_rotate_timer(st);

	start_ipc_server(st);
	ms_wallpaper_set_transition_hook(on_daemon_wall_transition, st);
	ms_trim_heap();
	setup_rt_panel_signals(st);
	st->cfg_mon = ms_theme_watch_settings(on_cfg_changed, st);
	st->sig_usr1 = g_unix_signal_add(SIGUSR1, on_sig_usr1, st);
	st->sig_hup = g_unix_signal_add(SIGHUP, on_sig_hup, st);
	st->sig_usr2 = g_unix_signal_add(SIGUSR2, on_sig_usr2, st);
	st->sig_term = g_unix_signal_add(SIGTERM, on_sig_term, st);
	st->sig_int = g_unix_signal_add(SIGINT, on_sig_term, st);

	ms_trim_heap();
}

static void on_daemon_shutdown(GApplication *app, gpointer data)
{
	(void)app;
	cleanup_daemon_state(data);
}

int ms_shell_daemon_run(const struct ms_config *cfg,
			const struct ms_palette *pal,
			bool auto_apply_icons)
{
	struct shell_daemon_state *st;
	GtkApplication *app;
	int status;

	if (!cfg || !pal)
		return 1;
	if (ms_shell_daemon_is_running())
		return 0;

	st = g_new0(struct shell_daemon_state, 1);
	st->rt_pipe[0] = -1;
	st->rt_pipe[1] = -1;
	st->cfg = *cfg;
	st->pal = *pal;
	ms_i18n_set_lang(st->cfg.ui_lang);
	st->auto_apply_icons = auto_apply_icons;

	app = gtk_application_new(SHELL_DAEMON_APP_ID,
				  G_APPLICATION_NON_UNIQUE);
	g_signal_connect(app, "activate", G_CALLBACK(on_daemon_activate), st);
	g_signal_connect(app, "shutdown", G_CALLBACK(on_daemon_shutdown), st);
	status = g_application_run(G_APPLICATION(app), 0, NULL);
	cleanup_daemon_state(st);
	g_object_unref(app);
	g_free(st);
	return status;
}
