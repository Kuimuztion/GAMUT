/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WALL_UI_H
#define MATERIAL_SHELL_WALL_UI_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"

/*
 * struct ms_wall_ui_hooks - 壁纸管理子界面向主设置窗口回传状态与同步的回调集
 * @on_apply:  配置/配色更新回调（apply_palette=true 时重生成主题与防抖落盘）
 * @on_status: 更新窗口底部状态栏提示文本的回调
 * @user_data: 透传给回调的宿主上下文指针（即 struct ms_app_state *）
 */
struct ms_wall_ui_hooks {
	void	(*on_apply)(bool save_now, bool reload_bar, void *data);
	void	(*on_status)(const char *msg, void *data);
	void	*user_data;
};

/*
 * ms_wall_ui_create - 构建“外观与壁纸”页内的壁纸入口与静/动态双子页容器
 * @top_content: 放置在主视图顶部的“主题与动态取色”分组控件，非 NULL
 * @cfg:         宿主共享的可变配置指针，非 NULL
 * @hooks:       主窗口同步与状态回调表，非 NULL
 *
 * 内部以无过渡延迟的 GtkStack 承载三个视图：
 *   - "home":   主题取色 + 静态壁纸/动态壁纸入口 + 定时随机自动更换下拉与开关
 *   - "static": 仅预览并选择 ~/Pictures/Wallpapers 及全部子目录的图片
 *   - "live":   自动检测（首次后缓存路径、后续仅检新增）Steam Wallpaper Engine
 *               动态壁纸列表并应用自研原生渲染器与单次静态 Material 3 配色
 *
 * 返回值: 新建的顶层容器 GtkWidget（由 GTK 树管理生命周期）。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
GtkWidget *ms_wall_ui_create(GtkWidget *top_content, struct ms_config *cfg,
			     const struct ms_wall_ui_hooks *hooks);

/*
 * ms_wall_ui_sync - 根据最新配置刷新壁纸状态标签、下拉框、开关与卡片选中态
 * @page: ms_wall_ui_create 返回的容器控件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_wall_ui_sync(GtkWidget *page);

/*
 * ms_wall_ui_show_home - 将壁纸子页面切回“外观与壁纸”主视图
 * @page: ms_wall_ui_create 返回的容器控件，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_wall_ui_show_home(GtkWidget *page);

#endif /* MATERIAL_SHELL_WALL_UI_H */
