/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_LAUNCHER_H
#define MATERIAL_SHELL_LAUNCHER_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "config.h"
#include "palette.h"

/*
 * ms_launcher_try_toggle_daemon - 快速探测并通知常驻启动器守护进程切换显隐
 *
 * 无需加载配置、色板或 GTK 运行时：优先通过统一壳层套接字触发 --shell-daemon，
 * 若未运行则回退至旧版 --launcher-daemon 的 SIGUSR1 信号，实现毫秒级切换。
 *
 * 返回值: true 已成功通知守护进程切换；false 未运行守护进程。
 * 线程安全: 是。
 */
bool ms_launcher_try_toggle_daemon(void);

/*
 * ms_launcher_toggle - 弹出（或再次触发关闭）Material 3 动态配色应用启动器
 * @cfg: 当前用户配置（用于顶栏间距、字体与主题色），非 NULL
 * @pal: 当前随壁纸动态生成的 Material 3 色板，非 NULL
 *
 * 若后台 --launcher-daemon 正在运行，直接发送 SIGUSR1 毫秒级切换显隐；
 * 否则以独立窗口模式快速弹出（首屏即刻呈现，其余图标分批异步加载）。
 *
 * 返回值: 0 正常退出；非 0 启动异常。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_launcher_toggle(const struct ms_config *cfg,
		       const struct ms_palette *pal);

/*
 * ms_launcher_daemon_run - 常驻预热的应用启动器守护进程（毫秒级弹出）
 * @cfg: 初始用户配置，非 NULL
 * @pal: 初始 Material 3 动态色板，非 NULL
 *
 * 随 Niri 自启并在后台隐藏预构建应用网格与圆形图标纹理：
 *   - 收到 SIGUSR1 即刻切换显示/隐藏，消除冷启动延迟；
 *   - 监听 settings.ini 与 SIGUSR2 实时同步深浅色与壁纸动态配色；
 *   - 监听 XDG applications 目录，安装/卸载应用后自动惰性刷新列表。
 *
 * 返回值: 0 正常退出；非 0 启动异常。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_launcher_daemon_run(const struct ms_config *cfg,
			   const struct ms_palette *pal);

struct ms_launcher_handle;

/*
 * ms_launcher_attach - 在统一常驻壳层内预热构建隐藏态应用启动器浮层
 * @app: 已激活的共享 GtkApplication，非 NULL
 * @cfg: 初始用户配置，非 NULL
 * @pal: 初始动态色板，非 NULL
 *
 * 仅在空闲时预热首屏图标并在首次弹出后按需补齐剩余图标，极大降低常驻内存。
 *
 * 返回值: 启动器句柄（由 ms_launcher_detach 释放），失败返回 NULL。
 * 线程安全: 否（须在主线程调用）。
 */
struct ms_launcher_handle *ms_launcher_attach(GtkApplication *app,
					      const struct ms_config *cfg,
					      const struct ms_palette *pal);

/*
 * ms_launcher_daemon_toggle - 毫秒级切换嵌入式预热启动器浮层的显示与隐藏
 * @h: ms_launcher_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_launcher_daemon_toggle(struct ms_launcher_handle *h);

/*
 * ms_launcher_daemon_hide - 立即收起嵌入式启动器浮层
 * @h: ms_launcher_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_launcher_daemon_hide(struct ms_launcher_handle *h);

/*
 * ms_launcher_daemon_visible - 查询嵌入式启动器浮层当前是否处于显示状态
 * @h: ms_launcher_attach 返回的句柄，可为 NULL
 *
 * 返回值: true 当前可见；false 隐藏或句柄无效。
 * 线程安全: 否（须在主线程调用）。
 */
bool ms_launcher_daemon_visible(const struct ms_launcher_handle *h);

/*
 * ms_launcher_daemon_reload - 同步最新顶栏高度/边距与主题色板至嵌入式启动器
 * @h:   ms_launcher_attach 返回的句柄，可为 NULL
 * @cfg: 最新用户配置，非 NULL
 * @pal: 最新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_launcher_daemon_reload(struct ms_launcher_handle *h,
			       const struct ms_config *cfg,
			       const struct ms_palette *pal);

/*
 * ms_launcher_refresh_icons - 重新加载启动器中全部应用的圆形图标纹理
 * @h: ms_launcher_attach 返回的句柄，可为 NULL
 *
 * 用于切换图标风格（原色圆形 / Material 主题单色）或壁纸换色重绘图标后，
 * 立即刷新常驻启动器的图标缓存而无需重启壳层守护。
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_launcher_refresh_icons(struct ms_launcher_handle *h);

/*
 * ms_launcher_detach - 销毁并释放嵌入式启动器浮层全部资源
 * @h: ms_launcher_attach 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_launcher_detach(struct ms_launcher_handle *h);

#endif /* MATERIAL_SHELL_LAUNCHER_H */
