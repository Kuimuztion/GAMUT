/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_RIGHT_PANEL_H
#define MATERIAL_SHELL_RIGHT_PANEL_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"
#include "palette.h"

/*
 * enum ms_rpanel_tab - 右上角控制中心功能页签索引
 * @MS_RPANEL_NET:   网络与 Wi-Fi 管理页
 * @MS_RPANEL_BT:    蓝牙设备管理页
 * @MS_RPANEL_AUDIO: PipeWire 声音与麦克风控制页
 */
enum ms_rpanel_tab {
	MS_RPANEL_NET	= 0,
	MS_RPANEL_BT	= 1,
	MS_RPANEL_AUDIO	= 2,
};

/*
 * struct ms_rpanel_handle - 右上角控制中心常驻守护句柄（不透明类型）
 */
struct ms_rpanel_handle;

/*
 * ms_rpanel_attach - 将右上角控制中心挂载至统一壳层守护 (--shell-daemon)
 * @app: 共享的 GtkApplication 实例，非 NULL
 * @cfg: 当前用户配置，非 NULL
 * @pal: 当前动态 Material 3 色板，非 NULL
 *
 * 返回值: 新建句柄指针，失败返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
struct ms_rpanel_handle *ms_rpanel_attach(GtkApplication *app,
					  const struct ms_config *cfg,
					  const struct ms_palette *pal);

/*
 * ms_rpanel_detach - 从统一守护安全卸载并释放右上角控制中心
 * @h: 控制中心句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_rpanel_detach(struct ms_rpanel_handle *h);

/*
 * ms_rpanel_daemon_toggle - 切换显隐右上角控制中心或切至指定功能页签
 * @h:   控制中心句柄，可为 NULL
 * @tab: 目标页签（若当前已显示且为同一页签则收起）
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_rpanel_daemon_toggle(struct ms_rpanel_handle *h,
			     enum ms_rpanel_tab tab);

/*
 * ms_rpanel_daemon_hide - 立即隐藏右上角控制中心（用于与其他浮层互斥）
 * @h: 控制中心句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_rpanel_daemon_hide(struct ms_rpanel_handle *h);

/*
 * ms_rpanel_daemon_visible - 查询右上角控制中心当前是否可见
 * @h: 控制中心句柄，可为 NULL
 *
 * 返回值: true 当前可见，false 已隐藏或无效句柄。
 * 线程安全: 否（GTK 主线程）。
 */
bool ms_rpanel_daemon_visible(struct ms_rpanel_handle *h);

/*
 * ms_rpanel_daemon_reload - 热重载配置与壁纸动态 Material 3 配色
 * @h:   控制中心句柄，可为 NULL
 * @cfg: 新配置，非 NULL
 * @pal: 新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_rpanel_daemon_reload(struct ms_rpanel_handle *h,
			     const struct ms_config *cfg,
			     const struct ms_palette *pal);

/*
 * ms_rpanel_run - 独立进程模式运行右上角控制中心（无统一守护时回退）
 * @cfg: 当前用户配置，非 NULL
 * @pal: 当前色板，非 NULL
 * @tab: 初始打开的功能页签
 *
 * 返回值: 进程退出码（0 正常）。
 * 线程安全: 否。
 */
int ms_rpanel_run(const struct ms_config *cfg,
		  const struct ms_palette *pal,
		  enum ms_rpanel_tab tab);

#endif /* MATERIAL_SHELL_RIGHT_PANEL_H */
