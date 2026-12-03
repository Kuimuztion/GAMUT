/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_THEME_CSS_H
#define MATERIAL_SHELL_THEME_CSS_H

#include <gtk/gtk.h>

#include "palette.h"

/*
 * ms_theme_css_apply - 向 GTK4 CSS Provider 加载完整 Material 3 Expressive 样式
 * @provider:    已挂载到当前 GdkDisplay 的 GtkCssProvider，非 NULL
 * @pal:         由壁纸动态生成的 Material 3 色板，非 NULL
 * @font_family: 界面主字体族名（为 NULL 或空串时默认 Google "Roboto"）
 *
 * 生成并加载全套动态色彩变量、按钮悬停/按下状态层、自定义窗口控制按钮、
 * Android 17 分组卡片、Navigation Rail、Segmented Pill、图标管理卡片、
 * Material 3 大号日历弹窗以及 GtkDropDown/Popover 菜单样式。
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_theme_css_apply(GtkCssProvider *provider,
			const struct ms_palette *pal,
			const char *font_family);

/*
 * ms_theme_watch_settings - 监听 settings.ini 变更以自动触发浮层主题重载
 * @cb:        配置变更回调函数（在 GTK 主线程触发），非 NULL
 * @user_data: 透传给回调的上下文指针
 *
 * 监听 ~/.config/material-shell 目录并在 settings.ini 修改或原子替换时
 * 调用 @cb，兼容 GKeyFile 的临时文件 rename 落盘方式。调用方须在销毁时
 * 执行 g_file_monitor_cancel() 与 g_object_unref()。
 *
 * 返回值: 新建的 GFileMonitor 句柄；目录无效或监控失败时返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GFileMonitor *ms_theme_watch_settings(void (*cb)(void *), void *user_data);

/*
 * ms_ui_monitor_logical_size - 查询当前或主显示器的逻辑分辨率（独立于缩放）
 * @ref_win: 参考窗口（已映射到某个显示器时优先取该屏几何），可为 NULL
 * @out_w:   输出逻辑宽度（像素），可为 NULL
 * @out_h:   输出逻辑高度（像素），可为 NULL
 *
 * 用于主窗口、启动器、快捷抽屉与剪贴板大图灯箱在小屏（720p/1366x768）或
 * 高 HiDPI 缩放下自适应尺寸，避免写死 1080p 像素导致弹窗溢出屏幕边界。
 *
 * 返回值: true 成功查询到有效逻辑尺寸；false 无显示器信息。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
bool ms_ui_monitor_logical_size(GtkWidget *ref_win, int *out_w, int *out_h);

#endif /* MATERIAL_SHELL_THEME_CSS_H */
