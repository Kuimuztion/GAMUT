/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_ICON_UI_H
#define MATERIAL_SHELL_ICON_UI_H

#include <gtk/gtk.h>

#include "config.h"
#include "palette.h"

/* 配置变更回调：通知主窗口保存设置并同步状态栏提示 */
typedef void (*ms_icon_ui_notify_fn)(const char *status_msg, bool save_cfg,
				     void *user_data);

/*
 * ms_icon_ui_create - 创建「应用图标风格」主页面与「已查验应用图标管理器」视图
 * @parent_win: 主应用窗口指针（用于文件选择对话框），非 NULL
 * @cfg:        主窗口持有的配置指针（用于读取/修改尺寸与底盘策略），非 NULL
 * @pal:        主窗口持有的当前 Material 3 色板指针，非 NULL
 * @notify:     状态与保存通知回调，可为 NULL
 * @user_data:  透传给 @notify 的上下文指针
 *
 * 返回值: 新建的顶层 GTK 控件（生命周期随父容器自动销毁）；失败返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_icon_ui_create(GtkWindow *parent_win,
			     struct ms_config *cfg,
			     const struct ms_palette *pal,
			     ms_icon_ui_notify_fn notify,
			     void *user_data);

/*
 * ms_icon_ui_sync - 当外部配置或主题色板更新时刷新图标风格页控件状态
 * @page: 由 ms_icon_ui_create() 返回的页面控件，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_icon_ui_sync(GtkWidget *page);

/*
 * ms_icon_ui_on_enter - 切换到「应用图标风格」页时触发后台全自动查验与生成
 * @page: 由 ms_icon_ui_create() 返回的页面控件，非 NULL
 *
 * 首次进入页面时自动扫描系统菜单全部可启动应用并在后台多线程生成
 * 480x480 圆形 Material 图标，同时异步加载单图标示例，避免拖慢软件启动。
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_icon_ui_on_enter(GtkWidget *page);

#endif /* MATERIAL_SHELL_ICON_UI_H */
