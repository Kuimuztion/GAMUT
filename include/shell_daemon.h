/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_DAEMON_H
#define MATERIAL_SHELL_DAEMON_H

#include <stdbool.h>

#include "config.h"
#include "palette.h"

/*
 * ms_shell_daemon_run - 启动 Material Shell 统一常驻壳层守护进程
 * @cfg:              初始用户配置，非 NULL
 * @pal:              初始 Material 3 动态色板，非 NULL
 * @auto_apply_icons: true 时合规图标生成后自动写入 ~/.local/share/applications
 *
 * 将原本分散的 5 个常驻进程（底部 Dock、预热启动器、Niri 工作区紧缩、
 * Wayland 护眼 Gamma、30 秒图标巡检）与新增预热大号日历整合到单一轻量化
 * GTK4 进程中，共享渲染管线、主题 CSS 与配置监听：
 *   - 收到 SIGHUP 或本地套接字 "calendar" 指令时毫秒级切换日历浮层；
 *   - 收到 SIGUSR1 或本地套接字 "launcher" 指令时毫秒级切换应用启动器；
 *   - 收到 SIGUSR2 或本地套接字 "reload" 指令时 45ms 防抖同步全局动态主题；
 *   - 收到本地套接字 "gamma" 指令时零延迟唤醒护眼线程刷新硬件 LUT；
 *   - 收到 SIGTERM / SIGINT 时优雅释放全部窗口、后台线程并恢复线性 Gamma。
 *
 * 返回值: 0 正常退出（含已有实例存活时直接返回）；非 0 启动异常。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_shell_daemon_run(const struct ms_config *cfg,
			const struct ms_palette *pal,
			bool auto_apply_icons);

#endif /* MATERIAL_SHELL_DAEMON_H */
