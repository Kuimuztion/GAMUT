/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * dev_ui.c - 设置中心「开发与调试」诊断面板与运维工具页
 *
 * 核心能力：
 *   - 读取 /proc/<pid>/smaps_rollup 展示设置中心与 --shell-daemon 内存占用，
 *     以及磁盘缩略图和圆形图标缓存体积。
 *   - 提供安全的一键重启守护、重载 Waybar/Niri、清理缓存、手动触发 malloc_trim
 *     及带时间戳的滚动诊断日志，所有外部操作均异步执行并带引用计数保护。
 */
#include <errno.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dev_ui.h"
#include "i18n.h"
#include "icons.h"
#include "keybinds.h"
#include "keybinds_ui.h"
#include "render.h"
#include "shell_ipc.h"

/*
 * struct dev_ui_state - 开发调试页运行态
 * @refcnt:       原子引用计数（页面持有 1 份，异步确认框与延时重启各 +1）
 * @destroyed:    页面销毁标记，阻断在途异步回调继续写入 GtkTextBuffer
 * @restarting:   守护重启防重入锁，避免 220ms 窗口内重复拉起双守护
 * @cancellable:  页面销毁时统一取消未关闭的确认对话框，防回调悬空
 * @checked_once: 仅在首次切入本页时自动触发一次环境健康检查
 */
struct dev_ui_state {
	gint			refcnt;
	bool			destroyed;
	bool			restarting;
	GCancellable		*cancellable;
	GtkWindow		*parent_win;
	const struct ms_config	*cfg;
	struct ms_dev_ui_hooks	hooks;
	GtkWidget		*summary_lbl;
	GtkTextBuffer		*log_buf;
	bool			checked_once;
};

static struct dev_ui_state *dev_ref(struct dev_ui_state *st)
{
	if (st)
		g_atomic_int_inc(&st->refcnt);
	return st;
}

static void dev_unref(struct dev_ui_state *st)
{
	if (!st || !g_atomic_int_dec_and_test(&st->refcnt))
		return;
	g_clear_object(&st->cancellable);
	g_free(st);
}

/* 单进程常驻物理内存三维度快照（单位均为 MiB） */
struct proc_mem_info {
	double	rss_mb;		/* 含共享库的总常驻集（RSS） */
	double	pss_mb;		/* 共享页按进程均摊后的真实占比（PSS） */
	double	priv_mb;	/* Private_Clean + Private_Dirty 进程独占内存 */
};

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

static void dev_status(struct dev_ui_state *st, const char *msg)
{
	if (st->hooks.on_status && msg)
		st->hooks.on_status(msg, st->hooks.user_data);
}

static void dev_log(struct dev_ui_state *st, const char *line)
{
	GtkTextIter end;
	GDateTime *now;
	char *ts;
	char *full;

	if (!st || !st->log_buf || !line)
		return;
	now = g_date_time_new_now_local();
	ts = now ? g_date_time_format(now, "%H:%M:%S") : g_strdup("--:--:--");
	if (now)
		g_date_time_unref(now);
	full = g_strdup_printf("[%s] %s\n", ts, line);
	gtk_text_buffer_get_end_iter(st->log_buf, &end);
	gtk_text_buffer_insert(st->log_buf, &end, full, -1);
	g_free(full);
	g_free(ts);
}

/* 从 Linux 内核 /proc/<pid>/smaps_rollup 汇总单进程精确物理内存指标 (MiB) */
static bool read_proc_mem(pid_t pid, struct proc_mem_info *out)
{
	char path[64];
	char *txt = NULL;
	char **lines;
	double priv_c = 0.0;
	double priv_d = 0.0;
	int i;

	memset(out, 0, sizeof(*out));
	if (pid <= 1)
		return false;
	snprintf(path, sizeof(path), "/proc/%d/smaps_rollup", (int)pid);
	if (!g_file_get_contents(path, &txt, NULL, NULL))
		return false;
	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines[i]; ++i) {
		unsigned long kb = 0;

		if (sscanf(lines[i], "Rss: %lu kB", &kb) == 1)
			out->rss_mb = (double)kb / 1024.0;
		else if (sscanf(lines[i], "Pss: %lu kB", &kb) == 1)
			out->pss_mb = (double)kb / 1024.0;
		else if (sscanf(lines[i], "Private_Clean: %lu kB", &kb) == 1)
			priv_c = (double)kb / 1024.0;
		else if (sscanf(lines[i], "Private_Dirty: %lu kB", &kb) == 1)
			priv_d = (double)kb / 1024.0;
	}
	out->priv_mb = priv_c + priv_d;
	g_strfreev(lines);
	g_free(txt);
	return out->rss_mb > 0.0;
}

static pid_t read_shell_daemon_pid(void)
{
	char pfile[MS_PATH_MAX];
	char *txt = NULL;
	long pid = 0;

	if (ms_shell_pid_path(pfile, sizeof(pfile)) != 0)
		return -1;
	if (g_file_get_contents(pfile, &txt, NULL, NULL)) {
		pid = strtol(txt, NULL, 10);
		g_free(txt);
	}
	return pid > 1 ? (pid_t)pid : -1;
}

static void stat_dir_files(const char *dir, int *cnt_out, double *mb_out)
{
	GDir *d = g_dir_open(dir, 0, NULL);
	const char *name;
	guint64 bytes = 0;
	int cnt = 0;

	if (d) {
		while ((name = g_dir_read_name(d)) != NULL) {
			char *full = g_build_filename(dir, name, NULL);
			struct stat st;

			if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
				bytes += (guint64)st.st_size;
				++cnt;
			}
			g_free(full);
		}
		g_dir_close(d);
	}
	if (cnt_out)
		*cnt_out = cnt;
	if (mb_out)
		*mb_out = (double)bytes / (1024.0 * 1024.0);
}

static bool check_niri_config_valid(const char *kdl_path)
{
	char *bin = g_find_program_in_path("niri");
	char *argv[5];
	gint status = 0;
	gboolean ok;

	if (!bin || !g_file_test(kdl_path, G_FILE_TEST_IS_REGULAR)) {
		g_free(bin);
		return false;
	}
	argv[0] = bin;
	argv[1] = (char *)"validate";
	argv[2] = (char *)"-c";
	argv[3] = (char *)kdl_path;
	argv[4] = NULL;
	ok = g_spawn_sync(NULL, argv, NULL,
			  G_SPAWN_STDOUT_TO_DEV_NULL |
			  G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, NULL, NULL, &status, NULL);
	g_free(bin);
	return ok && g_spawn_check_wait_status(status, NULL);
}

/*
 * run_health_check - 汇总当前会话运行健康度并输出诊断日志
 *
 * 依次测量：--shell-daemon UNIX 套接字往返延迟、niri validate KDL 语法校验、
 * Waybar 配置存在性、当前进程与守护进程内存（PSS/RSS）、以及磁盘缓存体积。
 */
static void run_health_check(struct dev_ui_state *st)
{
	char kdl[MS_PATH_MAX];
	char icon_dir[MS_PATH_MAX];
	char *thumb_dir = g_build_filename(g_get_user_cache_dir(),
					   MS_APP_NAME, "thumbs", NULL);
	char *wb_cfg = g_build_filename(g_get_user_config_dir(),
					"waybar", "config.jsonc", NULL);
	struct proc_mem_info self_m;
	struct proc_mem_info dm;
	gint64 t0;
	double ping_ms = -1.0;
	bool ipc_ok;
	bool kdl_ok = false;
	bool wb_ok;
	pid_t dpid;
	int t_cnt = 0;
	int i_cnt = 0;
	double t_mb = 0.0;
	double i_mb = 0.0;
	const char *gsk = g_getenv("GSK_RENDERER");
	const char *wdisp = g_getenv("WAYLAND_DISPLAY");
	char line[256];

	t0 = g_get_monotonic_time();
	ipc_ok = ms_shell_daemon_is_running();
	if (ipc_ok)
		ping_ms = (double)(g_get_monotonic_time() - t0) / 1000.0;

	if (ms_keybinds_niri_config_path(kdl, sizeof(kdl)) == 0)
		kdl_ok = check_niri_config_valid(kdl);
	wb_ok = g_file_test(wb_cfg, G_FILE_TEST_IS_REGULAR);
	dpid = ipc_ok ? read_shell_daemon_pid() : -1;
	read_proc_mem(getpid(), &self_m);
	read_proc_mem(dpid, &dm);
	stat_dir_files(thumb_dir, &t_cnt, &t_mb);
	if (ms_icon_output_dir(icon_dir, sizeof(icon_dir)) == 0)
		stat_dir_files(icon_dir, &i_cnt, &i_mb);

	dev_log(st, ms_tr("=== 开始运行环境与配置健康检查 ===",
			  "=== Running Environment & Config Diagnostics ==="));
	snprintf(line, sizeof(line),
		 "GSK_RENDERER=%s | WAYLAND=%s | NIRI=%s | lang=%s | scan=%ds",
		 gsk ? gsk : "auto", wdisp ? wdisp : "none",
		 ms_is_niri_session() ? "active" : "no",
		 st->cfg->ui_lang == MS_LANG_EN ? "en" : "zh_CN",
		 st->cfg->icon_scan_interval);
	dev_log(st, line);

	snprintf(line, sizeof(line),
		 "shell-daemon: %s (PID %d, IPC %.2f ms, "
		 "PSS %.1f MB / RSS %.1f MB)",
		 ipc_ok ? "ONLINE" : "OFFLINE", (int)dpid,
		 ping_ms >= 0.0 ? ping_ms : 0.0, dm.pss_mb, dm.rss_mb);
	dev_log(st, line);

	snprintf(line, sizeof(line),
		 "settings-gui: PID %d | PSS %.1f MB | "
		 "Priv %.1f MB | RSS %.1f MB",
		 (int)getpid(), self_m.pss_mb, self_m.priv_mb, self_m.rss_mb);
	dev_log(st, line);

	snprintf(line, sizeof(line),
		 "niri validate: %s | waybar config: %s | "
		 "thumbs: %d (%.1f MB) | icons: %d (%.1f MB)",
		 kdl_ok ? "OK" : "WARN", wb_ok ? "OK" : "MISSING",
		 t_cnt, t_mb, i_cnt, i_mb);
	dev_log(st, line);

	snprintf(line, sizeof(line),
		 MS_TR("常驻壳层 %s (PSS %.1f MB) · 设置中心 PSS %.1f MB · "
		       "Niri 校验 %s · 缩略图 %d 项 (%.1f MB)",
		       "Daemon %s (PSS %.1f MB) · Settings PSS %.1f MB · "
		       "Niri %s · Thumbs %d (%.1f MB)"),
		 ipc_ok ? ms_tr("在线", "ONLINE") : ms_tr("离线", "OFFLINE"),
		 dm.pss_mb, self_m.pss_mb, kdl_ok ? "OK" : "WARN",
		 t_cnt, t_mb);
	gtk_label_set_text(GTK_LABEL(st->summary_lbl), line);

	g_free(thumb_dir);
	g_free(wb_cfg);
}

/* ---------- 1. 开发者操作按钮回调 ---------- */

static void on_dev_deploy_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;

	(void)btn;
	if (st->hooks.on_deploy)
		st->hooks.on_deploy(st->hooks.user_data);
	dev_log(st, ms_tr("已执行手动部署到 ~/.config/waybar 与 ~/.config/niri",
			  "Executed manual deploy to ~/.config/waybar & niri"));
}

static void on_reset_confirm_done(GObject *src, GAsyncResult *res,
				  gpointer data)
{
	struct dev_ui_state *st = data;
	GError *err = NULL;
	int choice = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(src),
						    res, &err);

	g_clear_error(&err);
	if (st->destroyed || choice != 1) {
		dev_unref(st);
		return;
	}
	if (st->hooks.on_reset)
		st->hooks.on_reset(st->hooks.user_data);
	if (!st->destroyed)
		dev_log(st, ms_tr("已恢复全部默认外观与布局参数",
				  "Restored all appearance and defaults"));
	dev_unref(st);
}

static void on_dev_reset_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	GtkAlertDialog *dlg;
	const char *btns[3];

	(void)btn;
	btns[0] = ms_tr("取消", "Cancel");
	btns[1] = ms_tr("确认恢复默认", "Restore Defaults");
	btns[2] = NULL;
	dlg = gtk_alert_dialog_new(
		"%s", ms_tr("确认恢复全部默认参数？",
			    "Restore All Factory Defaults?"));
	gtk_alert_dialog_set_detail(
		dlg, ms_tr("此操作会覆盖您已调校的顶栏形态、圆角、毛玻璃与"
			   "尺寸间距参数，回到出厂默认设置。",
			   "This overwrites your customized bar layout, "
			   "radius, glass opacity and metric settings."));
	gtk_alert_dialog_set_buttons(dlg, btns);
	gtk_alert_dialog_set_cancel_button(dlg, 0);
	gtk_alert_dialog_set_default_button(dlg, 0);
	gtk_alert_dialog_choose(dlg, st->parent_win, st->cancellable,
				on_reset_confirm_done, dev_ref(st));
	g_object_unref(dlg);
}

static void on_open_dir_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	const char *sub = g_object_get_data(G_OBJECT(btn), "cfg-sub");
	char *path;
	char *uri;

	if (!sub)
		return;
	path = g_build_filename(g_get_user_config_dir(), sub, NULL);
	g_mkdir_with_parents(path, 0755);
	uri = g_filename_to_uri(path, NULL, NULL);
	if (uri) {
		g_app_info_launch_default_for_uri(uri, NULL, NULL);
		dev_log(st, path);
		g_free(uri);
	}
	g_free(path);
}

static void on_health_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;

	(void)btn;
	run_health_check(st);
	dev_status(st, ms_tr("已完成运行态环境与配置健康检查",
			     "Diagnostics completed"));
}

static void on_reload_daemon_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	gint64 t0 = g_get_monotonic_time();
	bool ok = ms_shell_ipc_send("reload");
	double ms = (double)(g_get_monotonic_time() - t0) / 1000.0;
	char buf[160];

	(void)btn;
	ms_bar_reload(false);
	if (ok)
		snprintf(buf, sizeof(buf),
			 MS_TR("IPC reload 已送达守护 (%.2f ms) 并热重载顶栏",
			       "IPC reload sent to --shell-daemon (%.2f ms)"),
			 ms);
	else
		snprintf(buf, sizeof(buf), "%s",
			 ms_tr("--shell-daemon 未运行，已回退常规重载信号",
			       "--shell-daemon offline; sent fallback reload"));
	dev_log(st, buf);
	dev_status(st, buf);
}

static gboolean on_spawn_daemon_timer(gpointer data)
{
	struct dev_ui_state *st = data;
	char self[MS_PATH_MAX];
	char *argv[3];

	ms_self_exe_path(self, sizeof(self), false);
	argv[0] = self;
	argv[1] = (char *)"--shell-daemon";
	argv[2] = NULL;
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
	st->restarting = false;
	if (!st->destroyed) {
		dev_log(st, ms_tr("已重启统一常驻壳层守护进程 (--shell-daemon)",
				  "Restarted unified --shell-daemon"));
		dev_status(st, ms_tr("已重启统一常驻壳层守护进程",
				     "Restarted --shell-daemon"));
	}
	dev_unref(st);
	return G_SOURCE_REMOVE;
}

/*
 * on_restart_daemon_clicked - 两段式优雅重启 --shell-daemon
 *
 * 先经 IPC 发送 "quit" 令旧守护正常清理 UNIX 套接字与 PID 文件，再延迟
 * 220ms 拉起新进程，避免新旧守护抢占同一套接字路径导致启动失败。
 */
static void on_restart_daemon_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;

	(void)btn;
	if (st->restarting)
		return;
	st->restarting = true;
	ms_shell_ipc_send("quit");
	g_timeout_add(220, on_spawn_daemon_timer, dev_ref(st));
	dev_status(st, ms_tr("正在重启统一常驻壳层守护进程…",
			     "Restarting --shell-daemon…"));
}

static void on_test_toast_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;

	(void)btn;
	if (st->cfg && st->cfg->notify_timeout_sec == 0) {
		const char *msg = ms_tr(
			"当前系统设置已选择「不通知」，已跳过测试弹窗",
			"Notifications are set to Off in System Settings");

		dev_log(st, msg);
		dev_status(st, msg);
		return;
	}
	ms_show_corner_toast(
		st->parent_win, st->cfg,
		ms_tr("Material 3 右上角通知测试", "Material 3 Toast Test"),
		ms_tr("此通知锚定右上角且不抢占当前窗口焦点。",
		      "Anchored top-right without stealing window focus."),
		false);
	dev_log(st, ms_tr("已弹出右上角 Material 3 测试通知",
			  "Displayed test Material 3 corner toast"));
}

static void on_clear_thumbs_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, "thumbs", NULL);
	GDir *d = g_dir_open(dir, 0, NULL);
	const char *name;
	int removed = 0;
	char msg[160];

	(void)btn;
	if (d) {
		while ((name = g_dir_read_name(d)) != NULL) {
			char *full = g_build_filename(dir, name, NULL);

			if (unlink(full) == 0)
				++removed;
			g_free(full);
		}
		g_dir_close(d);
	}
	g_free(dir);
	snprintf(msg, sizeof(msg),
		 MS_TR("已清理 %d 个缩略图缓存文件",
		       "Cleared %d cached thumbnail files"), removed);
	dev_log(st, msg);
	dev_status(st, msg);
	run_health_check(st);
}

static void on_trim_mem_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	struct proc_mem_info before;
	struct proc_mem_info after;
	char msg[160];

	(void)btn;
	read_proc_mem(getpid(), &before);
	ms_trim_heap();
	read_proc_mem(getpid(), &after);
	snprintf(msg, sizeof(msg),
		 MS_TR("malloc_trim 完成：设置中心 PSS %.1f MB -> %.1f MB",
		       "malloc_trim done: Settings PSS %.1f MB -> %.1f MB"),
		 before.pss_mb, after.pss_mb);
	dev_log(st, msg);
	dev_status(st, msg);
}

static void on_fetch_journal_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	char *bin = g_find_program_in_path("journalctl");
	char *argv[9];
	char *out = NULL;
	char **lines;
	int shown = 0;
	int i;

	(void)btn;
	if (!bin) {
		dev_log(st, ms_tr("未检测到 journalctl 命令",
				  "journalctl not found in PATH"));
		return;
	}
	argv[0] = bin;
	argv[1] = (char *)"--user";
	argv[2] = (char *)"-n";
	argv[3] = (char *)"80";
	argv[4] = (char *)"--no-pager";
	argv[5] = (char *)"-o";
	argv[6] = (char *)"short";
	argv[7] = NULL;
	dev_log(st, ms_tr("=== 拉取用户会话最新相关日志 (journalctl) ===",
			  "=== Recent User Session Logs (journalctl) ==="));
	if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			 NULL, NULL, &out, NULL, NULL, NULL) && out) {
		lines = g_strsplit(out, "\n", -1);
		for (i = 0; lines[i]; ++i) {
			if (strstr(lines[i], "material-shell") ||
			    strstr(lines[i], "waybar") ||
			    strstr(lines[i], "niri")) {
				dev_log(st, lines[i]);
				++shown;
			}
		}
		g_strfreev(lines);
		g_free(out);
	}
	g_free(bin);
	if (shown == 0)
		dev_log(st, ms_tr(
			"近期日志中未出现 niri/waybar/material-shell 记录",
			"No recent niri/waybar/material-shell log entries"));
}

static void on_copy_log_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;
	GtkTextIter s;
	GtkTextIter e;
	char *txt;
	GdkClipboard *cb;

	(void)btn;
	gtk_text_buffer_get_bounds(st->log_buf, &s, &e);
	txt = gtk_text_buffer_get_text(st->log_buf, &s, &e, FALSE);
	cb = gdk_display_get_clipboard(gdk_display_get_default());
	if (cb && txt)
		gdk_clipboard_set_text(cb, txt);
	g_free(txt);
	dev_status(st, ms_tr("已复制全部诊断日志到剪贴板",
			     "Copied diagnostic logs to clipboard"));
}

static void on_clear_log_clicked(GtkButton *btn, gpointer data)
{
	struct dev_ui_state *st = data;

	(void)btn;
	gtk_text_buffer_set_text(st->log_buf, "", 0);
}

/* ---------- 2. 页面布局装配 ---------- */

static GtkWidget *make_dev_tile(const char *icon, const char *title,
				const char *sub, const char *pos_css,
				GtkWidget *ctrl)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(icon, 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl = gtk_label_new(sub);

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos_css);
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 36, 36);
	gtk_widget_set_halign(ico, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(ico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(sl), TRUE);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_widget_set_valign(txt, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(txt), tl);
	gtk_box_append(GTK_BOX(txt), sl);

	gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), ctrl);
	return row;
}

static GtkWidget *make_dev_btn(const char *label, const char *css,
			       GCallback cb, struct dev_ui_state *st)
{
	GtkWidget *b = gtk_button_new_with_label(label);

	gtk_widget_add_css_class(b, css);
	set_ptr(b);
	g_signal_connect(b, "clicked", cb, st);
	return b;
}

static void build_deploy_reset_group(GtkWidget *body, struct dev_ui_state *st)
{
	GtkWidget *gt = gtk_label_new(
		ms_tr("手动部署与出厂重置（高危操作）",
		      "Manual Deploy & Factory Reset (Advanced)"));
	GtkWidget *dirs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	const char *subs[3] = { "material-shell", "niri", "waybar" };
	int i;

	gtk_label_set_xalign(GTK_LABEL(gt), 0.0);
	gtk_widget_add_css_class(gt, "ms-group-title");
	gtk_box_append(GTK_BOX(body), gt);

	gtk_box_append(GTK_BOX(body), make_dev_tile(
		"publish",
		ms_tr("部署到 ~/.config", "Deploy to ~/.config"),
		ms_tr("立即将当前设置生成并覆盖写入 ~/.config/waybar、"
		      "~/.config/niri 与 ~/.config/mako",
		      "Generate and overwrite ~/.config/waybar, niri & mako"),
		"ms-tile-top",
		make_dev_btn(ms_tr("部署到 ~/.config", "Deploy to ~/.config"),
			     "ms-tertiary",
			     G_CALLBACK(on_dev_deploy_clicked), st)));

	gtk_box_append(GTK_BOX(body), make_dev_tile(
		"restore",
		ms_tr("恢复默认", "Restore Defaults"),
		ms_tr("清除全部自定义外观、顶栏形态与间距参数并恢复出厂默认值",
		      "Clear customized appearance/layout settings and reset"),
		"ms-tile-mid",
		make_dev_btn(ms_tr("恢复默认", "Restore Defaults"),
			     "ms-danger",
			     G_CALLBACK(on_dev_reset_clicked), st)));

	for (i = 0; i < 3; ++i) {
		GtkWidget *b = make_dev_btn(subs[i], "ms-outlined",
					    G_CALLBACK(on_open_dir_clicked),
					    st);

		g_object_set_data(G_OBJECT(b), "cfg-sub", (gpointer)subs[i]);
		gtk_box_append(GTK_BOX(dirs), b);
	}
	gtk_box_append(GTK_BOX(body), make_dev_tile(
		"folder_open",
		ms_tr("快速打开配置目录", "Open Config Directories"),
		ms_tr("直接定位并核对已生成的配置文件内容",
		      "Inspect generated configuration directories directly"),
		"ms-tile-bot", dirs));
}

static void build_diag_debug_group(GtkWidget *body, struct dev_ui_state *st)
{
	GtkWidget *gt = gtk_label_new(
		ms_tr("运行态检查与调试工具",
		      "Runtime Diagnostics & Debug Tools"));
	GtkWidget *dbg_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *cache_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

	gtk_label_set_xalign(GTK_LABEL(gt), 0.0);
	gtk_widget_add_css_class(gt, "ms-group-title");
	gtk_box_append(GTK_BOX(body), gt);

	st->summary_lbl = gtk_label_new(
		ms_tr("点击右侧按钮开始全面检查运行环境、内存与配置语法",
		      "Run diagnostics for runtime, memory & config syntax"));
	gtk_label_set_xalign(GTK_LABEL(st->summary_lbl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(st->summary_lbl), TRUE);
	gtk_widget_set_hexpand(st->summary_lbl, TRUE);
	gtk_widget_add_css_class(st->summary_lbl, "ms-tile-sub");

	{
		GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);

		gtk_widget_add_css_class(card, "ms-tile");
		gtk_widget_add_css_class(card, "ms-tile-top");
		gtk_box_append(GTK_BOX(card), st->summary_lbl);
		gtk_box_append(GTK_BOX(card), make_dev_btn(
			ms_tr("运行健康检查", "Run Health Check"),
			"ms-primary", G_CALLBACK(on_health_clicked), st));
		gtk_box_append(GTK_BOX(body), card);
	}

	gtk_box_append(GTK_BOX(dbg_row), make_dev_btn(
		ms_tr("热重载守护", "IPC Reload"), "ms-tonal",
		G_CALLBACK(on_reload_daemon_clicked), st));
	gtk_box_append(GTK_BOX(dbg_row), make_dev_btn(
		ms_tr("重启壳层守护", "Restart Daemon"), "ms-outlined",
		G_CALLBACK(on_restart_daemon_clicked), st));
	gtk_box_append(GTK_BOX(dbg_row), make_dev_btn(
		ms_tr("测试通知", "Test Toast"), "ms-outlined",
		G_CALLBACK(on_test_toast_clicked), st));
	gtk_box_append(GTK_BOX(body), make_dev_tile(
		"bug_report",
		ms_tr("常驻守护与通知调试", "Daemon & Toast Debugging"),
		ms_tr("通过 IPC 热重载、重启 --shell-daemon 或测试右上角弹窗",
		      "Send IPC reload, restart --shell-daemon or test toast"),
		"ms-tile-mid", dbg_row));

	gtk_box_append(GTK_BOX(cache_row), make_dev_btn(
		ms_tr("清空缩略图缓存", "Clear Thumbs"), "ms-outlined",
		G_CALLBACK(on_clear_thumbs_clicked), st));
	gtk_box_append(GTK_BOX(cache_row), make_dev_btn(
		ms_tr("回收空闲堆页", "Trim Heap"), "ms-tonal",
		G_CALLBACK(on_trim_mem_clicked), st));
	gtk_box_append(GTK_BOX(body), make_dev_tile(
		"memory",
		ms_tr("缓存与内存调试", "Cache & Memory Controls"),
		ms_tr("清理壁纸/图标缩略图磁盘缓存或立即触发 glibc malloc_trim",
		      "Purge thumbnail disk cache or run glibc malloc_trim"),
		"ms-tile-bot", cache_row));
}

static void build_log_group(GtkWidget *body, struct dev_ui_state *st)
{
	GtkWidget *gt = gtk_label_new(
		ms_tr("调试日志与会话记录", "Debug & Session Logs"));
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *tv = gtk_text_view_new();

	gtk_label_set_xalign(GTK_LABEL(gt), 0.0);
	gtk_widget_add_css_class(gt, "ms-group-title");
	gtk_box_append(GTK_BOX(body), gt);

	gtk_box_append(GTK_BOX(acts), make_dev_btn(
		ms_tr("拉取系统日志 (journalctl)", "Fetch journalctl Logs"),
		"ms-tonal", G_CALLBACK(on_fetch_journal_clicked), st));
	gtk_box_append(GTK_BOX(acts), make_dev_btn(
		ms_tr("复制日志", "Copy Logs"), "ms-outlined",
		G_CALLBACK(on_copy_log_clicked), st));
	gtk_box_append(GTK_BOX(acts), make_dev_btn(
		ms_tr("清空日志", "Clear"), "ms-outlined",
		G_CALLBACK(on_clear_log_clicked), st));

	gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
	gtk_widget_add_css_class(tv, "ms-log-view");
	st->log_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_EXTERNAL,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_size_request(scr, -1, 200);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), tv);

	gtk_widget_add_css_class(frame, "ms-log-frame");
	gtk_box_append(GTK_BOX(frame), scr);

	gtk_widget_add_css_class(card, "ms-tile");
	gtk_widget_add_css_class(card, "ms-tile-single");
	gtk_box_append(GTK_BOX(card), acts);
	gtk_box_append(GTK_BOX(card), frame);
	gtk_box_append(GTK_BOX(body), card);
}

static void on_dev_destroy(GtkWidget *w, gpointer data)
{
	struct dev_ui_state *st = data;

	(void)w;
	st->destroyed = true;
	if (st->cancellable)
		g_cancellable_cancel(st->cancellable);
	dev_unref(st);
}

GtkWidget *ms_dev_ui_create(GtkWindow *parent_win,
			    const struct ms_config *cfg,
			    const struct ms_dev_ui_hooks *hooks)
{
	struct dev_ui_state *st = g_new0(struct dev_ui_state, 1);
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *b_lbl = gtk_label_new(ms_tr(
		"开发者选项面向高级调试与排障：手动部署或恢复默认可能覆盖"
		"个人外观设置，普通日常使用无需操作本页。",
		"Developer options are for advanced diagnostics: manual deploy "
		"or reset may overwrite customized settings."));

	st->refcnt = 1;
	st->cancellable = g_cancellable_new();
	st->parent_win = parent_win;
	st->cfg = cfg;
	if (hooks)
		st->hooks = *hooks;

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_widget_set_margin_end(body, 6);
	gtk_widget_set_margin_bottom(body, 10);

	gtk_widget_add_css_class(banner, "ms-warn-banner");
	gtk_label_set_xalign(GTK_LABEL(b_lbl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(b_lbl), TRUE);
	gtk_widget_set_hexpand(b_lbl, TRUE);
	gtk_box_append(GTK_BOX(banner), make_micon("warning", 16));
	gtk_box_append(GTK_BOX(banner), b_lbl);
	gtk_box_append(GTK_BOX(body), banner);

	build_deploy_reset_group(body, st);
	build_diag_debug_group(body, st);
	build_log_group(body, st);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	g_object_set_data(G_OBJECT(scr), "dev-ui-state", st);
	g_signal_connect(scr, "destroy", G_CALLBACK(on_dev_destroy), st);
	return scr;
}

static gboolean on_dev_first_check_idle(gpointer data)
{
	struct dev_ui_state *st = data;

	if (st && !st->destroyed)
		run_health_check(st);
	dev_unref(st);
	return G_SOURCE_REMOVE;
}

void ms_dev_ui_on_enter(GtkWidget *page)
{
	struct dev_ui_state *st;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "dev-ui-state");
	if (!st || st->destroyed || st->checked_once)
		return;
	st->checked_once = true;
	g_idle_add(on_dev_first_check_idle, dev_ref(st));
}
