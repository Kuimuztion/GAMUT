/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_SYS_UI_H
#define MATERIAL_SHELL_SYS_UI_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"

/* 系统设置变更通知回调：触发配置落盘、写入 Niri 配置与热重载 */
typedef void (*ms_sys_ui_notify_fn)(const char *status_msg, bool apply_niri,
				    void *user_data);

/*
 * ms_sys_ui_create - 构建「系统设置」独立设置页（写入并热重载 Niri 配置）
 * @cfg:       应用配置指针（生命周期覆盖窗口全程），非 NULL
 * @notify_cb: 参数变更后通知主窗口刷新并保存的回调，可为 NULL
 * @user_data: 回调透传指针
 *
 * 包含：
 *   - 显示器探测（动态解析 Niri outputs 最小/最大分辨率与刷新率 + 下拉选择）；
 *   - 屏幕亮度（DDC/CI 与背光）、硬件对比度、护眼模式与色温、画面鲜艳度；
 *   - 键盘输入延迟/重复速率、鼠标灵敏度/加速模式/滚轮速度、触控板设置；
 *   - Niri 全局窗口圆角、平铺间距与默认列宽占比。
 *
 * 返回值: 新建的顶层页面 GtkWidget（可直接加入 GtkStack）。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_sys_ui_create(struct ms_config *cfg,
			    ms_sys_ui_notify_fn notify_cb,
			    void *user_data);

/*
 * ms_sys_ui_sync - 根据最新配置刷新系统设置页全部控件状态
 * @page: ms_sys_ui_create() 返回的页面组件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_sys_ui_sync(GtkWidget *page);

/*
 * ms_sys_ui_on_enter - 切换到「系统设置」页时触发一次硬件显示器与亮度探测
 * @page: ms_sys_ui_create() 返回的页面组件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_sys_ui_on_enter(GtkWidget *page);

#endif /* MATERIAL_SHELL_SYS_UI_H */
