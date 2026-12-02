/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_IPC_H
#define MATERIAL_SHELL_IPC_H

#include <stdbool.h>
#include <stddef.h>

/*
 * ms_shell_sock_path - 获取统一常驻壳层守护的本地 Unix 套接字路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 优先使用 $XDG_RUNTIME_DIR/material-shell-daemon.sock，
 * 若未设置则回退至 /tmp/material-shell-daemon-<uid>.sock。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径截断。
 * 线程安全: 是。
 */
int ms_shell_sock_path(char *buf, size_t cap);

/*
 * ms_shell_pid_path - 获取统一常驻壳层守护的 PID 文件路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 路径为 ~/.cache/material-shell/shell-daemon.pid，并确保父目录存在。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 创建目录失败；-ENAMETOOLONG 截断。
 * 线程安全: 否（依赖 GLib 缓存目录初始化）。
 */
int ms_shell_pid_path(char *buf, size_t cap);

/*
 * ms_shell_ipc_send_to - 向指定 Unix 套接字发送单行控制指令并等待短响应
 * @sock_path: 目标 Unix 流式套接字路径，非 NULL
 * @cmd:       指令字符串（如 "calendar"/"launcher"/"reload"/"gamma"/"ping"）
 * @resp:      可选响应接收缓冲区（可为 NULL）
 * @resp_cap:  响应缓冲区字节容量
 *
 * 内置 200ms 读写超时，防止异常僵尸套接字阻塞调用方。
 *
 * 返回值: true 指令发送且收到有效应答；false 守护未运行或通信失败。
 * 线程安全: 是。
 */
bool ms_shell_ipc_send_to(const char *sock_path, const char *cmd,
			  char *resp, size_t resp_cap);

/*
 * ms_shell_ipc_send - 向默认统一常驻壳层守护发送单行控制指令
 * @cmd: 指令字符串，非 NULL
 *
 * 返回值: true 成功送达常驻守护并获应答；false 守护未运行。
 * 线程安全: 是。
 */
bool ms_shell_ipc_send(const char *cmd);

/*
 * ms_shell_daemon_is_running - 毫秒级探测统一壳层守护是否存活
 *
 * 返回值: true 存活；false 未运行。
 * 线程安全: 是。
 */
bool ms_shell_daemon_is_running(void);

/*
 * ms_trim_heap - 通知 glibc 内存分配器将空闲堆页立即归还给操作系统
 *
 * 适用于图标扫描、缩略图批量解码或 4x SSAA 渲染结束后主动收缩常驻内存。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_trim_heap(void);

#endif /* MATERIAL_SHELL_IPC_H */
