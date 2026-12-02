/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_CALENDAR_H
#define MATERIAL_SHELL_CALENDAR_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"
#include "palette.h"

/*
 * ms_calendar_try_toggle_daemon - 快速通过本地套接字切换常驻日历浮层显隐
 *
 * 无需加载配置、色板或 GTK 运行时，若检测到 --shell-daemon 存活则毫秒级
 * 发送切换指令并返回 true。
 *
 * 返回值: true 已通知常驻守护进程切换；false 未运行常驻守护进程。
 * 线程安全: 是。
 */
bool ms_calendar_try_toggle_daemon(void);

/*
 * ms_calendar_toggle - 点击顶栏时钟后弹出（或再次点击关闭）大号 Material 3 日历
 * @cfg: 当前用户配置（用于定位顶部外边距、字体与主题色），非 NULL
 * @pal: 当前动态 Material 3 色板，非 NULL
 *
 * 优先复用常驻壳层守护中的预热日历窗口实现毫秒级弹出；若未运行守护进程则
 * 回退至独立层壳窗口模式。
 *
 * 返回值: 0 正常退出；非 0 启动异常。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_calendar_toggle(const struct ms_config *cfg,
		       const struct ms_palette *pal);

struct ms_cal_handle;

/*
 * ms_calendar_attach - 在统一常驻壳层内预热构建隐藏态大号日历浮层
 * @app: 已激活的共享 GtkApplication，非 NULL
 * @cfg: 初始用户配置，非 NULL
 * @pal: 初始动态色板，非 NULL
 *
 * 隐藏期间自动暂停 1 秒时钟定时器（空闲零唤醒），切换显示时瞬间刷新当日与时间。
 *
 * 返回值: 日历句柄（由 ms_calendar_detach 释放），失败返回 NULL。
 * 线程安全: 否（须在主线程调用）。
 */
struct ms_cal_handle *ms_calendar_attach(GtkApplication *app,
					 const struct ms_config *cfg,
					 const struct ms_palette *pal);

/*
 * ms_calendar_daemon_toggle - 毫秒级切换嵌入式预热日历浮层的显示与隐藏
 * @h: ms_calendar_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_calendar_daemon_toggle(struct ms_cal_handle *h);

/*
 * ms_calendar_daemon_hide - 立即收起嵌入式日历浮层并停止时钟定时器
 * @h: ms_calendar_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_calendar_daemon_hide(struct ms_cal_handle *h);

/*
 * ms_calendar_daemon_visible - 查询嵌入式日历浮层当前是否处于显示状态
 * @h: ms_calendar_attach 返回的句柄，可为 NULL
 *
 * 返回值: true 当前可见；false 隐藏或句柄无效。
 * 线程安全: 否（须在主线程调用）。
 */
bool ms_calendar_daemon_visible(const struct ms_cal_handle *h);

/*
 * ms_calendar_daemon_reload - 同步最新顶栏高度/边距与主题色板至嵌入式日历
 * @h:   ms_calendar_attach 返回的句柄，可为 NULL
 * @cfg: 最新用户配置，非 NULL
 * @pal: 最新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_calendar_daemon_reload(struct ms_cal_handle *h,
			       const struct ms_config *cfg,
			       const struct ms_palette *pal);

/*
 * ms_calendar_detach - 销毁并释放嵌入式日历浮层全部资源
 * @h: ms_calendar_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_calendar_detach(struct ms_cal_handle *h);

#endif /* MATERIAL_SHELL_CALENDAR_H */
