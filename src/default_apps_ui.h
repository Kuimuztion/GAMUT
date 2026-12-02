/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_DEFAULT_APPS_UI_H
#define MATERIAL_SHELL_DEFAULT_APPS_UI_H

#include <gtk/gtk.h>

/* 默认应用变更后的主窗口状态栏提示回调 */
typedef void (*ms_defapp_ui_notify_fn)(const char *status_msg,
				       void *user_data);

/*
 * ms_default_apps_ui_create - 构建「默认应用」独立设置页
 * @parent_win: 主设置窗口（供文件选择器挂载父窗口），非 NULL
 * @notify_cb:  默认应用变更后通知主窗口更新状态栏的回调，可为 NULL
 * @user_data:  回调透传指针
 *
 * 包含 7 类系统默认应用下拉选择框（浏览器、文本编辑器、图像、视频、
 * 音频、文档、文件管理器）：
 *   - 选择框与下拉列表均同时渲染应用图标与名称；
 *   - 自动扫描系统已安装候选应用并回显当前默认项；
 *   - 每个下拉框末项均为「其他...」，点击调用当前默认文件管理器/门户
 *     选择任意可执行文件或 .desktop 并绑定为该分类默认应用。
 *
 * 返回值: 新建的顶层页面 GtkWidget（可直接加入 GtkStack）。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_default_apps_ui_create(GtkWindow *parent_win,
				     ms_defapp_ui_notify_fn notify_cb,
				     void *user_data);

/*
 * ms_default_apps_ui_on_enter - 切换到「默认应用」页时刷新系统应用列表
 * @page: ms_default_apps_ui_create() 返回的页面组件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_default_apps_ui_on_enter(GtkWidget *page);

#endif /* MATERIAL_SHELL_DEFAULT_APPS_UI_H */
