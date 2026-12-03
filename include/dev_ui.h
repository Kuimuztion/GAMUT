/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_DEV_UI_H
#define MATERIAL_SHELL_DEV_UI_H

#include <gtk/gtk.h>

#include "config.h"

/*
 * struct ms_dev_ui_hooks - 开发者选项页与主窗口交互的回调表
 * @on_deploy: 手动触发「部署到 ~/.config」回调
 * @on_reset:  手动触发「恢复默认」参数回调
 * @on_status: 更新主窗口底部状态栏提示回调
 * @user_data: 透传给上述回调的宿主上下文指针
 */
struct ms_dev_ui_hooks {
	void	(*on_deploy)(void *user_data);
	void	(*on_reset)(void *user_data);
	void	(*on_status)(const char *msg, void *user_data);
	void	*user_data;
};

/*
 * ms_dev_ui_create - 构建「开发者选项」页面（部署/重置/检查/调试/日志）
 * @parent_win: 主设置窗口指针（用于二次确认对话框），非 NULL
 * @cfg:        当前用户配置指针，非 NULL
 * @hooks:      宿主动作回调表，非 NULL
 *
 * 将原本暴露在顶栏的「恢复默认」与「部署到 ~/.config」收纳至本页，并新增
 * 运行态健康自检（Niri 校验、IPC 延迟、实时 PSS/RSS 内存）、缓存与守护调试
 * 工具以及内置日志查看器（支持拉取 journalctl 用户会话日志）。
 *
 * 返回值: 新建的顶层页面 GtkWidget（可直接加入 GtkStack）。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_dev_ui_create(GtkWindow *parent_win,
			    const struct ms_config *cfg,
			    const struct ms_dev_ui_hooks *hooks);

/*
 * ms_dev_ui_on_enter - 首次进入「开发者选项」页时自动刷新一次运行态摘要
 * @page: ms_dev_ui_create() 返回的页面控件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_dev_ui_on_enter(GtkWidget *page);

#endif /* MATERIAL_SHELL_DEV_UI_H */
