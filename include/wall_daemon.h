/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WALL_DAEMON_H
#define MATERIAL_SHELL_WALL_DAEMON_H

#include "config.h"

/*
 * ms_wall_daemon_run - 运行自研 Wayland Layer-Shell 动态壁纸渲染守护主循环
 * @cfg: 初始配置，非 NULL
 *
 * 为每个显示器创建 LAYER_BACKGROUND 层窗口，设置 namespace="wallpaper"
 * 以便 Niri 通过 place-within-backdrop true 将动态壁纸同步呈现到 Overview。
 * 零外部壁纸工具依赖，支持 Video（GStreamer）与 Scene（OpenGL 3.3 Core）。
 *
 * 返回值: GTK 应用退出码（0 表示正常退出）。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_wall_daemon_run(const struct ms_config *cfg);

#endif /* MATERIAL_SHELL_WALL_DAEMON_H */
