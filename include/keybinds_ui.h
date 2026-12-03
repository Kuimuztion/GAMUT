/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_KEYBINDS_UI_H
#define MATERIAL_SHELL_KEYBINDS_UI_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"

/* 快捷键页面状态通知回调：用于更新主窗口底部状态栏提示 */
typedef void (*ms_kb_ui_notify_fn)(const char *status_msg, void *user_data);

/*
 * ms_show_corner_toast - 在屏幕右上角弹出非抢焦 Material 3 通知卡片
 * @owner:    触发通知的宿主窗口（可为 NULL，不会抢夺其焦点）
 * @cfg:      当前配置（用于避开顶部 Waybar 高度），可为 NULL
 * @title:    通知标题，非 NULL
 * @detail:   通知详情说明，可为 NULL
 * @is_error: true 使用 Material 3 Error 容器警示配色；false 使用常规提示配色
 *
 * 在 Wayland Layer-Shell 环境下使用 KEYBOARD_MODE_NONE 锚定右上角，
 * 绝不抢占应用窗口焦点，约 3.6 秒后自动消失；非层壳环境回退 notify-send。
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_show_corner_toast(GtkWindow *owner, const struct ms_config *cfg,
			  const char *title, const char *detail,
			  bool is_error);

/*
 * ms_keybinds_ui_create - 构建「快捷键」管理页面
 * @parent_win: 主设置窗口指针（用于全局按键录制与文件选择父窗口），非 NULL
 * @cfg:        当前用户配置指针，非 NULL
 * @notify_cb:  底部状态栏提示回调，可为 NULL
 * @user_data:  回调透传上下文
 *
 * 支持查看与修改 Material Shell 全部默认预装快捷键（点击铅笔图标直接按键录制
 * 并自动保存）、手动输入或通过默认文件管理器选择目标进程、自动冲突检测与右上角
 * Material 3 非抢焦通知弹窗、增删任意快捷键以及附带注意说明的一键恢复默认。
 *
 * 返回值: 新建的顶层页面 GtkWidget（可直接加入 GtkStack）。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_keybinds_ui_create(GtkWindow *parent_win,
				 const struct ms_config *cfg,
				 ms_kb_ui_notify_fn notify_cb,
				 void *user_data);

/*
 * ms_keybinds_ui_on_enter - 切换到「快捷键」页面时加载或刷新当前 Niri 配置
 * @page: ms_keybinds_ui_create() 返回的页面控件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_keybinds_ui_on_enter(GtkWidget *page);

/*
 * ms_keybinds_ui_on_leave - 离开「快捷键」页面时立即退出录制状态
 * @page: ms_keybinds_ui_create() 返回的页面控件，可为 NULL
 *
 * 防止切换至其他导航页后窗口级按键录制控制器继续截获键盘输入。
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_keybinds_ui_on_leave(GtkWidget *page);

#endif /* MATERIAL_SHELL_KEYBINDS_UI_H */
