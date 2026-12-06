/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * shell_ipc.c - 统一壳层守护 Unix 套接字客户端与 glibc 堆内存调优工具
 *
 * 架构职责：
 *   - 定位 $XDG_RUNTIME_DIR/material-shell-daemon.sock（缺失时回退 /tmp）。
 *   - 提供带 200ms 读写超时的单行文本请求/应答原语，防止僵尸套接字卡死快捷键。
 *   - 统一封装 glibc mallopt() 启动调优与 malloc_trim(0) 主动归还空闲堆页。
 */
#include <errno.h>
#include <glib.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "config.h"
#include "shell_ipc.h"

#define SHELL_SOCK_NAME		"material-shell-daemon.sock"
#define SHELL_PID_NAME		"shell-daemon.pid"
#define SHELL_IPC_TIMEOUT_MS	200

int ms_shell_sock_path(char *buf, size_t cap)
{
	const char *rt;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	rt = g_getenv("XDG_RUNTIME_DIR");
	if (rt && rt[0] != '\0') {
		n = snprintf(buf, cap, "%s/%s", rt, SHELL_SOCK_NAME);
	} else {
		n = snprintf(buf, cap, "/tmp/material-shell-daemon-%u.sock",
			     (unsigned int)getuid());
	}
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

int ms_shell_pid_path(char *buf, size_t cap)
{
	char *dir;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	dir = g_build_filename(g_get_user_cache_dir(), MS_APP_NAME, NULL);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	n = snprintf(buf, cap, "%s/%s", dir, SHELL_PID_NAME);
	g_free(dir);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

/* 循环写满指定字节，屏蔽 SIGPIPE 并在被信号中断 (EINTR) 时自动续传 */
static bool write_all_fd(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t w = send(fd, buf + off, len - off, MSG_NOSIGNAL);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (w == 0)
			return false;
		off += (size_t)w;
	}
	return true;
}

bool ms_shell_ipc_send_to(const char *sock_path, const char *cmd,
			  char *resp, size_t resp_cap)
{
	struct sockaddr_un addr;
	struct timeval tv;
	char msg[MS_PATH_MAX + 32];
	char tmp[64];
	int fd;
	int n;
	ssize_t r;
	bool ok = false;

	if (!sock_path || sock_path[0] == '\0' || !cmd || cmd[0] == '\0')
		return false;
	if (strlen(sock_path) >= sizeof(addr.sun_path))
		return false;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;

	/* 显式设置收发超时，确保守护进程假死或僵死时客户端 200ms 内快速返回 */
	tv.tv_sec = 0;
	tv.tv_usec = SHELL_IPC_TIMEOUT_MS * 1000;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
		/* 守护进程未运行或套接字失效，关闭后返回 false */
		goto out_close;

	n = snprintf(msg, sizeof(msg), "%s\n", cmd);
	if (n <= 0 || (size_t)n >= sizeof(msg))
		/* 指令长度异常，放弃发送 */
		goto out_close;
	if (!write_all_fd(fd, msg, (size_t)n))
		/* 写入失败，关闭连接 */
		goto out_close;

	r = recv(fd, tmp, sizeof(tmp) - 1, 0);
	if (r > 0) {
		tmp[r] = '\0';
		g_strstrip(tmp);
		if (resp && resp_cap > 0)
			snprintf(resp, resp_cap, "%s", tmp);
		ok = tmp[0] != '\0';
	}

out_close: /* 关闭客户端套接字 */
	close(fd);
	return ok;
}

bool ms_shell_ipc_send(const char *cmd)
{
	char path[MS_PATH_MAX];

	if (ms_shell_sock_path(path, sizeof(path)) != 0)
		return false;
	return ms_shell_ipc_send_to(path, cmd, NULL, 0);
}

bool ms_shell_daemon_is_running(void)
{
	char resp[32] = "";
	char path[MS_PATH_MAX];

	if (ms_shell_sock_path(path, sizeof(path)) != 0)
		return false;
	return ms_shell_ipc_send_to(path, "ping", resp, sizeof(resp)) &&
	       strcmp(resp, "ok") == 0;
}

void ms_tune_allocator(void)
{
#ifdef __GLIBC__
	/*
	 * 遏制 glibc 每线程 64 MiB Arena 分裂并锁定 MMAP_THRESHOLD=64 KiB，
	 * 使 >=64 KiB 临时图标/缩略图/表面缓冲在 free 时立即 munmap 归还内核。
	 */
	(void)mallopt(M_ARENA_MAX, 2);
	(void)mallopt(M_MMAP_THRESHOLD, 64 * 1024);
	(void)mallopt(M_TRIM_THRESHOLD, 64 * 1024);
#endif
}

void ms_trim_heap(void)
{
#ifdef __GLIBC__
	(void)malloc_trim(0);
#endif
}

const char *ms_ascii_fmt_double(char *buf, size_t cap,
				const char *fmt, double val)
{
	if (!buf || cap == 0)
		return "";
	if (!fmt || !isfinite(val)) {
		g_strlcpy(buf, "0", cap);
		return buf;
	}
	g_ascii_formatd(buf, (gint)cap, fmt, val);
	return buf;
}

int ms_parse_ascii_floats(const char *s, float *out, int max_n)
{
	const char *p = s;
	int cnt = 0;

	if (!s || !out || max_n <= 0)
		return 0;
	while (*p && cnt < max_n) {
		char *end = NULL;
		double v;

		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			++p;
		if (*p == '\0')
			break;
		v = g_ascii_strtod(p, &end);
		if (end == p)
			break;
		out[cnt++] = (float)v;
		p = end;
	}
	return cnt;
}

void ms_fit_fbo_size(int want_w, int want_h, int max_dim,
		     int64_t max_pixels, int *out_w, int *out_h)
{
	double scale = 1.0;
	int w = want_w < 16 ? 16 : want_w;
	int h = want_h < 16 ? 16 : want_h;
	int64_t pixels = (int64_t)w * (int64_t)h;

	if (max_dim > 16) {
		int big = w > h ? w : h;

		if (big > max_dim)
			scale = (double)max_dim / (double)big;
	}
	if (max_pixels > 0 && pixels > max_pixels) {
		double s_area = sqrt((double)max_pixels / (double)pixels);

		if (s_area < scale)
			scale = s_area;
	}
	if (scale < 1.0) {
		w = (int)floor((double)w * scale + 0.5);
		h = (int)floor((double)h * scale + 0.5);
		if (w < 16)
			w = 16;
		if (h < 16)
			h = 16;
	}
	if (out_w)
		*out_w = w;
	if (out_h)
		*out_h = h;
}
