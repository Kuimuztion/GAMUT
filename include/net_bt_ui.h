/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_NET_BT_UI_H
#define MATERIAL_SHELL_NET_BT_UI_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "palette.h"

/*
 * ms_net_view_new - 创建可复用的 Material 3 Expressive 网络/Wi-Fi 管理视图
 * @pal: 初始 Material 3 色板，非 NULL
 *
 * 内含 Wi-Fi 射频开关、当前活跃连接与 IP 摘要、扫描按钮（带动态波浪圆环）、
 * 附近热点信号列表、内联密码输入框以及连接/断开/忘记操作。
 *
 * 返回值: 根容器 GtkWidget（已绑定自动销毁清理），失败返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_net_view_new(const struct ms_palette *pal);

/*
 * ms_net_view_refresh - 触发网络视图异步探测与刷新
 * @view:   由 ms_net_view_new() 创建的控件，可为 NULL
 * @rescan: true 时强制执行无线热点扫描
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_net_view_refresh(GtkWidget *view, bool rescan);

/*
 * ms_net_view_set_palette - 更新网络视图内自绘波浪进度环的动态色板
 * @view: 由 ms_net_view_new() 创建的控件，可为 NULL
 * @pal:  新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_net_view_set_palette(GtkWidget *view, const struct ms_palette *pal);

/*
 * ms_bt_view_new - 创建可复用的 Material 3 Expressive 蓝牙管理视图
 * @pal: 初始 Material 3 色板，非 NULL
 *
 * 内含蓝牙电源开关、设备扫描按钮（带动态波浪圆环）、已连接/已配对/新发现
 * 设备分组卡片（支持电量徽章与连接/断开/移除操作）。
 *
 * 返回值: 根容器 GtkWidget，失败返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_bt_view_new(const struct ms_palette *pal);

/*
 * ms_bt_view_refresh - 触发蓝牙视图异步刷新或短时设备扫描
 * @view: 由 ms_bt_view_new() 创建的控件，可为 NULL
 * @scan: true 时先执行 5 秒蓝牙发现扫描再刷新列表
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_bt_view_refresh(GtkWidget *view, bool scan);

/*
 * ms_bt_view_set_palette - 更新蓝牙视图内自绘波浪进度环的动态色板
 * @view: 由 ms_bt_view_new() 创建的控件，可为 NULL
 * @pal:  新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_bt_view_set_palette(GtkWidget *view, const struct ms_palette *pal);

#endif /* MATERIAL_SHELL_NET_BT_UI_H */
