/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_QUICK_PANEL_H
#define MATERIAL_SHELL_QUICK_PANEL_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"
#include "palette.h"
#include "panel_core.h"

/*
 * ms_panel_try_toggle_daemon - 通过本地套接字毫秒级切换左上角快捷面板
 * @tab: 目标功能标签页（通知中心 / 剪贴板 / 设备）
 *
 * 无需加载 GTK 或配置文件，直接向常驻 --shell-daemon 发送切换指令。
 *
 * 返回值: true 已通知常驻守护进程切换；false 未运行守护进程。
 * 线程安全: 是。
 */
bool ms_panel_try_toggle_daemon(enum ms_panel_tab tab);

/*
 * ms_panel_toggle - 弹出或切换左上角统一快捷面板（优先走常驻守护毫秒弹出）
 * @cfg: 当前用户配置，非 NULL
 * @pal: 当前动态 Material 3 色板，非 NULL
 * @tab: 初始打开的功能标签页
 *
 * 返回值: 0 正常退出；非 0 启动异常。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_panel_toggle(const struct ms_config *cfg, const struct ms_palette *pal,
		    enum ms_panel_tab tab);

struct ms_panel_handle;

/*
 * ms_panel_attach - 在统一常驻壳层内预热构建隐藏态左上角快捷面板
 * @app: 已激活的共享 GtkApplication，非 NULL
 * @cfg: 初始用户配置，非 NULL
 * @pal: 初始动态色板，非 NULL
 *
 * 启动时自动挂载 D-Bus 通知监听、wl-paste 剪贴板监听并后台预热设备快照，
 * 确保点击顶栏图标后实现毫秒级秒开且隐藏期间保持极低资源占用。
 *
 * 返回值: 面板句柄（由 ms_panel_detach 释放），失败返回 NULL。
 * 线程安全: 否（须在主线程调用）。
 */
struct ms_panel_handle *ms_panel_attach(GtkApplication *app,
					const struct ms_config *cfg,
					const struct ms_palette *pal);

/*
 * ms_panel_daemon_toggle - 毫秒级切换面板显隐或在同一浮层内切至目标标签
 * @h:   ms_panel_attach 返回的句柄，可为 NULL
 * @tab: 目标标签页（同标签再点收起，异标签直接原地切换不闪烁）
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_panel_daemon_toggle(struct ms_panel_handle *h, enum ms_panel_tab tab);

/*
 * ms_panel_daemon_hide - 立即收起嵌入式快捷面板并停止可见期刷新定时器
 * @h: ms_panel_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_panel_daemon_hide(struct ms_panel_handle *h);

/*
 * ms_panel_daemon_visible - 查询嵌入式快捷面板当前是否处于显示状态
 * @h: ms_panel_attach 返回的句柄，可为 NULL
 *
 * 返回值: true 当前可见；false 隐藏或句柄无效。
 * 线程安全: 否（须在主线程调用）。
 */
bool ms_panel_daemon_visible(const struct ms_panel_handle *h);

/*
 * ms_panel_daemon_reload - 同步最新顶栏高度/边距、语言与配色至快捷面板
 * @h:   ms_panel_attach 返回的句柄，可为 NULL
 * @cfg: 最新配置，非 NULL
 * @pal: 最新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_panel_daemon_reload(struct ms_panel_handle *h,
			    const struct ms_config *cfg,
			    const struct ms_palette *pal);

/*
 * ms_panel_detach - 安全停止后台监听并释放嵌入式快捷面板全部资源
 * @h: ms_panel_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_panel_detach(struct ms_panel_handle *h);

#endif /* MATERIAL_SHELL_QUICK_PANEL_H */
