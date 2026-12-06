/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_HUB_UI_H
#define MATERIAL_SHELL_HUB_UI_H

#include "config.h"
#include "palette.h"

/*
 * ms_hub_run - 运行独立 GTK4 软件与系统控制中心窗口（Win + H / --hub）
 * @cfg:      当前用户配置，非 NULL
 * @pal:      当前动态 Material 3 色板，非 NULL
 * @init_tab: 可选初始页名（"updates"/"search"/"remove"/"network"/
 *            "bluetooth"），可为 NULL（默认打开 "updates"）
 *
 * 自动检测当前 Linux 发行版的原生包管理器（DNF5 / DNF / Pacman / APT /
 * Zypper / Portage / APK / XBPS），并在同一 Material 3 Expressive 窗口内
 * 集成应用更新、搜索安装、卸载以及网络与蓝牙图形化管理。
 *
 * 返回值: 进程退出码（0 正常）。
 * 线程安全: 否（主线程运行 GTK4 事件循环）。
 */
int ms_hub_run(const struct ms_config *cfg, const struct ms_palette *pal,
	       const char *init_tab);

#endif /* MATERIAL_SHELL_HUB_UI_H */
