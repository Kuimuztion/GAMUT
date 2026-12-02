/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "calendar.h"
#include "dock.h"
#include "i18n.h"
#include "icon_watch.h"
#include "launcher.h"
#include "niri_ws.h"
#include "render.h"
#include "shell_daemon.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "theme_css.h"

#define SHELL_DAEMON_APP_ID	MS_APP_ID ".daemon"
#define RELOAD_DEBOUNCE_MS	45U
#define ICON_BOOT_DELAY_MS	1500U
#define IPC_WAIT_US		50000

struct shell_daemon_state {
	GtkApplication			*app;
	GtkCssProvider			*css;
	GFileMonitor			*cfg_mon;
	GSocketService			*ipc_svc;
	struct ms_dock_handle		*dock;
	struct ms_cal_handle		*cal;
	struct ms_launcher_handle	*launcher;
	struct ms_niri_ws_worker	*niri_ws;
	struct ms_gamma_worker		*gamma;
	struct ms_icon_watcher		*icon_w;
	guint				sig_usr1;
	guint				sig_hup;
	guint				sig_usr2;
	guint				sig_term;
	guint				sig_int;
	guint				reload_id;
	guint				icon_boot_id;
	bool				auto_apply_icons;
	bool				cleaned_up;
	char				sock_path[MS_PATH_MAX];
	char				pid_path[MS_PATH_MAX];
	struct ms_config		cfg;
	struct ms_palette		pal;
};

static void toggle_calendar(struct shell_daemon_state *st)
{
	if (ms_launcher_daemon_visible(st->launcher))
		ms_launcher_daemon_hide(st->launcher);
	ms_calendar_daemon_toggle(st->cal);
}

static void toggle_launcher(struct shell_daemon_state *st)
{
	if (ms_calendar_daemon_visible(st->cal))
		ms_calendar_daemon_hide(st->cal);
	ms_launcher_daemon_toggle(st->launcher);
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
	ms_sys_gamma_worker_reload(st->gamma);
	ms_icon_watcher_update_cfg(st->icon_w, &st->cfg, &st->pal);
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
	if (strcmp(cmd, "reload") == 0) {
		schedule_reload(st);
		return "ok\n";
	}
	if (strcmp(cmd, "gamma") == 0) {
		ms_sys_gamma_worker_reload(st->gamma);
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
	char buf[64];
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
	if (st->cfg_mon) {
		g_file_monitor_cancel(st->cfg_mon);
		g_clear_object(&st->cfg_mon);
	}
	if (st->ipc_svc) {
		g_socket_service_stop(st->ipc_svc);
		g_socket_listener_close(G_SOCKET_LISTENER(st->ipc_svc));
		g_clear_object(&st->ipc_svc);
	}

	ms_icon_watcher_stop(st->icon_w);
	st->icon_w = NULL;
	ms_niri_ws_worker_stop(st->niri_ws);
	st->niri_ws = NULL;
	ms_sys_gamma_worker_stop(st->gamma);
	st->gamma = NULL;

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

static void on_daemon_activate(GtkApplication *app, gpointer data)
{
	struct shell_daemon_state *st = data;

	st->app = app;
	g_application_hold(G_APPLICATION(app));
	ms_render_ensure_self_icon();

	/* 统一守护内仅注册一份全局 CSS Provider 与一份配置监听 */
	st->css = gtk_css_provider_new();
	gtk_style_context_add_provider_for_display(
		gdk_display_get_default(), GTK_STYLE_PROVIDER(st->css),
		GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
	ms_theme_css_apply(st->css, &st->pal, st->cfg.font_family);

	st->dock = ms_dock_attach(app, &st->cfg, &st->pal);
	st->cal = ms_calendar_attach(app, &st->cfg, &st->pal);
	st->launcher = ms_launcher_attach(app, &st->cfg, &st->pal);
	st->niri_ws = ms_niri_ws_worker_start();
	st->gamma = ms_sys_gamma_worker_start();
	st->icon_boot_id = g_timeout_add(ICON_BOOT_DELAY_MS,
					 on_icon_boot_cb, st);

	start_ipc_server(st);
	save_daemon_pid(st);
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
