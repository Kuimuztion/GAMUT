/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_APP_H
#define MATERIAL_SHELL_APP_H

#include "config.h"

/*
 * ms_app_run - 启动 material-shell GTK4 设置中心 GUI 应用
 * @argc:      命令行参数个数
 * @argv:      命令行参数数组
 * @init_cfg:  已加载（或经命令行预处理）的初始配置，非 NULL
 * @init_page: 可选初始分页名（如 "icons"），为 NULL 时打开默认首页
 *
 * 返回值: GTK 应用退出状态码（0 表示正常退出）。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_app_run(int argc, char **argv, const struct ms_config *init_cfg,
	       const char *init_page);

#endif /* MATERIAL_SHELL_APP_H */
