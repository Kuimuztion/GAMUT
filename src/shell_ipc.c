/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <errno.h>
#include <glib.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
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
	char msg[128];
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

void ms_trim_heap(void)
{
#ifdef __GLIBC__
	(void)malloc_trim(0);
#endif
}
