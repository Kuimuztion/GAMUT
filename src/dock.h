/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_DOCK_H
#define MATERIAL_SHELL_DOCK_H

#include <gtk/gtk.h>

#include "config.h"
#include "palette.h"

/*
 * ms_dock_run - 启动桌面底部真实已打开应用任务栏（Material 3 圆形图标 Dock）
 * @cfg: 当前用户配置（用于圆角、字体与不透明度），非 NULL
 * @pal: 当前随壁纸动态生成的 Material 3 色板，非 NULL
 *
 * 实时枚举当前桌面真实运行的应用窗口：
 *   - Niri 下读取 `niri msg -j windows` 并调用 focus-window / close-window；
 *   - KDE Plasma Wayland 下通过 `kdotool` 读取真实打开窗口并支持切窗/关窗；
 *   - 按 StartupWMClass / desktop_id 优先加载 480x480 圆形 Material 图标；
 *   - 图标下方圆点指示运行与聚焦；左键切窗，右键弹出「关闭此窗口」菜单；
 *   - 支持接收 SIGUSR2 零闪烁热重载壁纸动态配色。
 *
 * 返回值: 0 正常退出；非 0 启动失败。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_dock_run(const struct ms_config *cfg, const struct ms_palette *pal);

struct ms_dock_handle;

/*
 * ms_dock_attach - 将底部圆形图标任务栏挂载到统一常驻壳层的 GtkApplication
 * @app: 已激活的共享 GtkApplication，非 NULL
 * @cfg: 初始用户配置，非 NULL
 * @pal: 初始动态色板，非 NULL
 *
 * 复用宿主的 GtkCssProvider 与配置监听，消除重复 GTK4/渲染管线进程开销。
 *
 * 返回值: 任务栏句柄（由 ms_dock_detach 释放），失败返回 NULL。
 * 线程安全: 否（须在主线程调用）。
 */
struct ms_dock_handle *ms_dock_attach(GtkApplication *app,
				      const struct ms_config *cfg,
				      const struct ms_palette *pal);

/*
 * ms_dock_apply_reload - 向嵌入式任务栏推送最新配置与色板（毫秒级原位更新）
 * @h:   ms_dock_attach 返回的句柄，可为 NULL
 * @cfg: 最新配置，非 NULL
 * @pal: 最新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_dock_apply_reload(struct ms_dock_handle *h,
			  const struct ms_config *cfg,
			  const struct ms_palette *pal);

/*
 * ms_dock_detach - 关闭并释放嵌入式任务栏全部资源与后台线程
 * @h: ms_dock_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_dock_detach(struct ms_dock_handle *h);

#endif /* MATERIAL_SHELL_DOCK_H */
