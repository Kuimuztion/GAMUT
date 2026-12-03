/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * niri_ws.c - Niri 动态工作区自动命名与空洞紧缩引擎
 *
 * 核心策略（仿 macOS / Android 动态桌面体验）：
 *   1. 始终保留 1..3 号具名基础工作区，从而保证 Niri 默认呈现 1..4 四个工作区。
 *   2. 任意 >=4 号工作区被占用后自动向后延伸空尾；若 >=4 号中间清空且后方仍有
 *      窗口，则自动把后方窗口前移填补空洞，并清除 >=4 号的历史持久化命名，
 *      让 Niri 自动回收尾部多余空页。
 * 运行形态：既可独立 `--niri-ws-daemon` 运行，也可作为后台线程嵌入
 * `--shell-daemon`，通过 `niri msg --json event-stream` 事件驱动零轮询唤醒。
 */
#include <errno.h>
#include <glib-unix.h>
#include <glib.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "niri_ws.h"

static volatile sig_atomic_t g_stop_ws_daemon;

/*
 * ms_niri_ws_target_count - 计算目标工作区总数：max(基础 4 页, 最末占用页 + 1)
 *
 * 示例：若 1、5 号页有窗口，则 last_occ=5，目标总数返回 6（保留 6 号空尾页）。
 */
int ms_niri_ws_target_count(const bool *occupied, int max_idx)
{
	int last_occ = 0;
	int target;
	int i;

	if (!occupied || max_idx < 0)
		return MS_NIRI_WS_BASE_COUNT;
	if (max_idx >= MS_NIRI_WS_MAX)
		max_idx = MS_NIRI_WS_MAX - 1;

	for (i = 1; i <= max_idx; ++i) {
		if (occupied[i])
			last_occ = i;
	}
	target = last_occ + 1;
	if (target < MS_NIRI_WS_BASE_COUNT)
		target = MS_NIRI_WS_BASE_COUNT;
	if (target > MS_NIRI_WS_MAX)
		target = MS_NIRI_WS_MAX;
	return target;
}

static bool extract_json_str(const char *obj, const char *key,
			     char *buf, size_t cap)
{
	char pat[64];
	const char *p;
	size_t i = 0;

	buf[0] = '\0';
	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t')
		++p;
	if (*p != '"')
		return false;
	++p;
	while (*p && *p != '"' && i + 1 < cap) {
		if (*p == '\\' && p[1] != '\0')
			++p;
		buf[i++] = *p++;
	}
	buf[i] = '\0';
	return true;
}

static bool extract_json_int(const char *obj, const char *key, int *out)
{
	char pat[64];
	const char *p;
	char *end = NULL;
	long v;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t')
		++p;
	v = strtol(p, &end, 10);
	if (end == p)
		return false;
	*out = (int)v;
	return true;
}

static bool json_key_is_non_null(const char *obj, const char *key)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t')
		++p;
	return strncmp(p, "null", 4) != 0;
}

static bool json_key_is_true(const char *obj, const char *key)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t')
		++p;
	return strncmp(p, "true", 4) == 0;
}

size_t ms_niri_ws_parse_json(const char *json, struct ms_niri_ws_item *out,
			     size_t max_out)
{
	const char *p = json;
	size_t cnt = 0;

	if (!json || !out || max_out == 0)
		return 0;
	while ((p = strchr(p, '{')) != NULL && cnt < max_out) {
		const char *end = strchr(p, '}');
		char *obj;
		struct ms_niri_ws_item it;

		if (!end)
			break;
		obj = g_strndup(p, (gsize)(end - p + 1));
		p = end + 1;

		memset(&it, 0, sizeof(it));
		if (extract_json_int(obj, "idx", &it.idx) && it.idx > 0) {
			extract_json_int(obj, "id", &it.id);
			extract_json_str(obj, "name",
					 it.name, sizeof(it.name));
			extract_json_str(obj, "output",
					 it.output, sizeof(it.output));
			it.occupied = json_key_is_non_null(obj,
							   "active_window_id");
			it.focused = json_key_is_true(obj, "is_focused");
			out[cnt++] = it;
		}
		g_free(obj);
	}
	return cnt;
}

static bool plan_find_compact_gap(const struct ms_niri_ws_item *const *by_idx,
				  int max_idx, struct ms_niri_ws_plan *plan)
{
	int i;
	int j;

	/* 检查 idx >= 4 是否存在空洞且后方仍有窗口，若有则将后方窗口前移 */
	for (i = MS_NIRI_WS_BASE_COUNT; i < max_idx; ++i) {
		if (!by_idx[i] || by_idx[i]->occupied)
			continue;
		for (j = i + 1; j <= max_idx; ++j) {
			if (!by_idx[j] || !by_idx[j]->occupied)
				continue;
			plan->compact_to_idx = i;
			plan->compact_from_idx = j;
			plan->compact_from_id = by_idx[j]->id;
			return true;
		}
	}
	return false;
}

int ms_niri_ws_plan_reconcile(const struct ms_niri_ws_item *items,
			      size_t count, struct ms_niri_ws_plan *plan)
{
	const char *target_out = NULL;
	bool occupied[MS_NIRI_WS_MAX];
	const struct ms_niri_ws_item *by_idx[MS_NIRI_WS_MAX];
	int max_idx = 0;
	int i;
	size_t k;

	if (!items || !plan)
		return -EINVAL;
	memset(plan, 0, sizeof(*plan));
	memset(occupied, 0, sizeof(occupied));
	memset(by_idx, 0, sizeof(by_idx));

	for (k = 0; k < count; ++k) {
		if (items[k].focused) {
			target_out = items[k].output;
			break;
		}
	}
	if (!target_out && count > 0)
		target_out = items[0].output;

	for (k = 0; k < count; ++k) {
		int idx = items[k].idx;

		if (target_out && strcmp(items[k].output, target_out) != 0)
			continue;
		if (idx <= 0 || idx >= MS_NIRI_WS_MAX)
			continue;
		by_idx[idx] = &items[k];
		occupied[idx] = items[k].occupied;
		if (idx > max_idx)
			max_idx = idx;
	}

	plan->target_count = ms_niri_ws_target_count(occupied, max_idx);

	/* 1. 清除 idx >= 4 的持久化命名，使 Niri 自动销毁多余空尾（如 9/10） */
	for (i = max_idx; i >= MS_NIRI_WS_BASE_COUNT; --i) {
		if (by_idx[i] && by_idx[i]->name[0] != '\0') {
			plan->unname_idx = i;
			snprintf(plan->unname_ref, sizeof(plan->unname_ref),
				 "%s", by_idx[i]->name);
			return 0;
		}
	}

	/* 2. 维护 1..3 固定基础命名，确保空桌面默认保留 1..4 */
	for (i = 1; i < MS_NIRI_WS_BASE_COUNT && i <= max_idx; ++i) {
		if (by_idx[i] && by_idx[i]->name[0] == '\0') {
			plan->name_idx = i;
			return 0;
		}
	}

	/* 3. 若 4+ 中间出现空工作区且后方有窗口，自动将后方窗口前移填洞 */
	plan_find_compact_gap(by_idx, max_idx, plan);
	return 0;
}

static const char *find_matching_brace(const char *start)
{
	int depth = 0;
	bool in_str = false;
	const char *p;

	for (p = start; *p; ++p) {
		if (*p == '\\' && in_str && p[1]) {
			++p;
			continue;
		}
		if (*p == '"') {
			in_str = !in_str;
			continue;
		}
		if (in_str)
			continue;
		if (*p == '{')
			++depth;
		else if (*p == '}') {
			--depth;
			if (depth == 0)
				return p;
		}
	}
	return NULL;
}

/*
 * compact_windows_from_ws - 将指定来源工作区的全部窗口无焦点迁移至前序空洞页
 *
 * 迁移时显式传入 `--focus false`，避免用户在当前工作区打字时焦点被意外抢走。
 */
static bool compact_windows_from_ws(const char *niri_bin, int from_ws_id,
				    int to_idx)
{
	char *argv[] = {
		(char *)niri_bin, (char *)"msg",
		(char *)"--json", (char *)"windows", NULL
	};
	char *json = NULL;
	gint status = 0;
	const char *p;
	bool moved = false;

	if (from_ws_id <= 0 || to_idx <= 0)
		return false;
	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, &json, NULL, &status, NULL) || !json) {
		g_free(json);
		return false;
	}

	p = json;
	while ((p = strchr(p, '{')) != NULL) {
		const char *end = find_matching_brace(p);
		char *obj;
		int wid = 0;
		int wsid = 0;

		if (!end)
			break;
		obj = g_strndup(p, (gsize)(end - p + 1));
		p = end + 1;

		if (extract_json_int(obj, "id", &wid) &&
		    extract_json_int(obj, "workspace_id", &wsid) &&
		    wid > 0 && wsid == from_ws_id) {
			char wid_s[24];
			char dst_s[16];
			char *margv[10];

			snprintf(wid_s, sizeof(wid_s), "%d", wid);
			snprintf(dst_s, sizeof(dst_s), "%d", to_idx);
			margv[0] = (char *)niri_bin;
			margv[1] = (char *)"msg";
			margv[2] = (char *)"action";
			margv[3] = (char *)"move-window-to-workspace";
			margv[4] = (char *)"--window-id";
			margv[5] = wid_s;
			margv[6] = (char *)"--focus";
			margv[7] = (char *)"false";
			margv[8] = dst_s;
			margv[9] = NULL;
			g_spawn_sync(NULL, margv, NULL,
				     G_SPAWN_STDOUT_TO_DEV_NULL |
				     G_SPAWN_STDERR_TO_DEV_NULL,
				     NULL, NULL, NULL, NULL, &status, NULL);
			moved = true;
		}
		g_free(obj);
	}
	g_free(json);
	return moved;
}

static bool run_niri_ws_action(const char *niri_bin,
			       const struct ms_niri_ws_plan *plan)
{
	char idx_s[16];
	gint status = 0;

	if (plan->unname_idx > 0) {
		char *argv[6];

		/* Niri 将纯数字参数按 1 基序号解析，故始终传 unname_idx */
		snprintf(idx_s, sizeof(idx_s), "%d", plan->unname_idx);
		argv[0] = (char *)niri_bin;
		argv[1] = (char *)"msg";
		argv[2] = (char *)"action";
		argv[3] = (char *)"unset-workspace-name";
		argv[4] = idx_s;
		argv[5] = NULL;
		g_spawn_sync(NULL, argv, NULL,
			     G_SPAWN_STDOUT_TO_DEV_NULL |
			     G_SPAWN_STDERR_TO_DEV_NULL,
			     NULL, NULL, NULL, NULL, &status, NULL);
		return true;
	}
	if (plan->name_idx > 0) {
		char *argv[8];

		snprintf(idx_s, sizeof(idx_s), "%d", plan->name_idx);
		argv[0] = (char *)niri_bin;
		argv[1] = (char *)"msg";
		argv[2] = (char *)"action";
		argv[3] = (char *)"set-workspace-name";
		argv[4] = (char *)"--workspace";
		argv[5] = idx_s;
		argv[6] = idx_s;
		argv[7] = NULL;
		g_spawn_sync(NULL, argv, NULL,
			     G_SPAWN_STDOUT_TO_DEV_NULL |
			     G_SPAWN_STDERR_TO_DEV_NULL,
			     NULL, NULL, NULL, NULL, &status, NULL);
		return true;
	}
	if (plan->compact_from_id > 0 && plan->compact_to_idx > 0)
		return compact_windows_from_ws(niri_bin, plan->compact_from_id,
					       plan->compact_to_idx);
	return false;
}

static void reconcile_once(const char *niri_bin)
{
	int step;

	/* 最多连续收敛 12 步，支持一次性清空历史残留命名并紧缩空洞 */
	for (step = 0; step < 12; ++step) {
		char *argv[] = {
			(char *)niri_bin, (char *)"msg",
			(char *)"--json", (char *)"workspaces", NULL
		};
		char *json = NULL;
		gint status = 0;
		struct ms_niri_ws_item items[64];
		struct ms_niri_ws_plan plan;
		size_t cnt;

		if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
				  NULL, NULL, &json, NULL, &status, NULL) ||
		    !json) {
			g_free(json);
			break;
		}
		cnt = ms_niri_ws_parse_json(json, items, 64);
		g_free(json);
		if (cnt == 0)
			break;
		if (ms_niri_ws_plan_reconcile(items, cnt, &plan) != 0)
			break;
		if (!run_niri_ws_action(niri_bin, &plan))
			break;
	}
}

static void on_ws_signal(int sig)
{
	(void)sig;
	g_stop_ws_daemon = 1;
}

static char *ws_daemon_pid_path(void)
{
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, NULL);
	char *path = g_build_filename(dir, "niri-ws-daemon.pid", NULL);

	g_mkdir_with_parents(dir, 0755);
	g_free(dir);
	return path;
}

static void install_stop_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_ws_signal;
	sigemptyset(&sa.sa_mask);
	/* 不设 SA_RESTART，使 SIGTERM/SIGINT 能立即中断阻塞中的 fgets() */
	sa.sa_flags = 0;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
}

int ms_niri_ws_daemon_run(void)
{
	char *niri_bin;
	char *pfile;
	char pidbuf[32];
	char *argv[5];
	GPid child = 0;
	gint out_fd = -1;
	FILE *fp;
	char line[2048];

	if (!g_getenv("NIRI_SOCKET"))
		return 0;
	niri_bin = g_find_program_in_path("niri");
	if (!niri_bin)
		return 1;

	g_stop_ws_daemon = 0;
	install_stop_signals();

	pfile = ws_daemon_pid_path();
	snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
	g_file_set_contents(pfile, pidbuf, -1, NULL);

	reconcile_once(niri_bin);

	argv[0] = niri_bin;
	argv[1] = (char *)"msg";
	argv[2] = (char *)"--json";
	argv[3] = (char *)"event-stream";
	argv[4] = NULL;
	if (!g_spawn_async_with_pipes(NULL, argv, NULL,
				      G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
				      &child, NULL, &out_fd, NULL, NULL)) {
		unlink(pfile);
		g_free(pfile);
		g_free(niri_bin);
		return 1;
	}

	fp = fdopen(out_fd, "r");
	if (!fp) {
		close(out_fd);
		kill(child, SIGTERM);
		g_spawn_close_pid(child);
		unlink(pfile);
		g_free(pfile);
		g_free(niri_bin);
		return 1;
	}

	while (!g_stop_ws_daemon && fgets(line, sizeof(line), fp) != NULL) {
		if (strstr(line, "WorkspacesChanged") ||
		    strstr(line, "WindowsChanged") ||
		    strstr(line, "WindowOpenedOrChanged") ||
		    strstr(line, "WindowClosed") ||
		    strstr(line, "WorkspaceActivated"))
			reconcile_once(niri_bin);
	}

	fclose(fp);
	kill(child, SIGTERM);
	g_spawn_close_pid(child);
	unlink(pfile);
	g_free(pfile);
	g_free(niri_bin);
	return 0;
}

/*
 * struct ms_niri_ws_worker - 进程内托管工作区守护线程句柄
 * @thread:   后台读取 event-stream 的工作线程
 * @lock:     保护 @child 子进程 PID，防止主线程 stop 与子线程 spawn 竞态
 * @child:    当前存活的 `niri msg --json event-stream` 子进程 PID
 * @stop:     原子停机标志，置 1 后由主线程向 @child 发 SIGTERM 打断阻塞读
 * @niri_bin: 解析好的 niri 可执行文件绝对路径
 */
struct ms_niri_ws_worker {
	GThread		*thread;
	GMutex		lock;
	GPid		child;
	gint		stop;
	char		*niri_bin;
};

static gpointer niri_ws_worker_main(gpointer data)
{
	struct ms_niri_ws_worker *w = data;
	char *argv[5];
	GPid child = 0;
	gint out_fd = -1;
	FILE *fp;
	char line[2048];

	reconcile_once(w->niri_bin);
	if (g_atomic_int_get(&w->stop))
		return NULL;

	argv[0] = w->niri_bin;
	argv[1] = (char *)"msg";
	argv[2] = (char *)"--json";
	argv[3] = (char *)"event-stream";
	argv[4] = NULL;
	if (!g_spawn_async_with_pipes(NULL, argv, NULL,
				      G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
				      &child, NULL, &out_fd, NULL, NULL))
		return NULL;

	g_mutex_lock(&w->lock);
	w->child = child;
	if (g_atomic_int_get(&w->stop))
		kill(child, SIGTERM);
	g_mutex_unlock(&w->lock);

	fp = fdopen(out_fd, "r");
	if (!fp) {
		close(out_fd);
		/* fdopen 失败，中止 event-stream 子进程并清理 */
		goto out_kill;
	}

	while (!g_atomic_int_get(&w->stop) &&
	       fgets(line, sizeof(line), fp) != NULL) {
		if (strstr(line, "WorkspacesChanged") ||
		    strstr(line, "WindowsChanged") ||
		    strstr(line, "WindowOpenedOrChanged") ||
		    strstr(line, "WindowClosed") ||
		    strstr(line, "WorkspaceActivated"))
			reconcile_once(w->niri_bin);
	}
	fclose(fp);

out_kill: /* 回收 niri event-stream 子进程句柄 */
	g_mutex_lock(&w->lock);
	if (w->child > 0) {
		kill(w->child, SIGTERM);
		g_spawn_close_pid(w->child);
		w->child = 0;
	}
	g_mutex_unlock(&w->lock);
	return NULL;
}

struct ms_niri_ws_worker *ms_niri_ws_worker_start(void)
{
	char *niri_bin;
	struct ms_niri_ws_worker *w;

	if (!g_getenv("NIRI_SOCKET"))
		return NULL;
	niri_bin = g_find_program_in_path("niri");
	if (!niri_bin)
		return NULL;
	w = g_new0(struct ms_niri_ws_worker, 1);
	g_mutex_init(&w->lock);
	w->niri_bin = niri_bin;
	w->thread = g_thread_new("ms-niri-ws", niri_ws_worker_main, w);
	return w;
}

void ms_niri_ws_worker_stop(struct ms_niri_ws_worker *w)
{
	if (!w)
		return;
	g_atomic_int_set(&w->stop, 1);
	g_mutex_lock(&w->lock);
	if (w->child > 0)
		kill(w->child, SIGTERM);
	g_mutex_unlock(&w->lock);
	if (w->thread) {
		g_thread_join(w->thread);
		w->thread = NULL;
	}
	g_mutex_clear(&w->lock);
	g_free(w->niri_bin);
	g_free(w);
}
