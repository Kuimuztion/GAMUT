/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_BAR_LIVE_H
#define MATERIAL_SHELL_BAR_LIVE_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>

#include "config.h"

/* Waybar 无闪热更新实时信号偏移（避开预览工作区使用的 SIGRTMIN+8） */
#define MS_BAR_SIG_STATIC	10	/* 通知/剪贴板/设备/蓝牙/更新/调色板 */
#define MS_BAR_SIG_CLOCK	11	/* 中央时钟（秒数开关即时切换） */
#define MS_BAR_SIG_METRICS	12	/* CPU / 内存监控胶囊 */
#define MS_BAR_SIG_NIRI		13	/* Niri 工作区（三形态）与窗题 */
#define MS_BAR_SIG_AUDIO	14	/* PipeWire 音量与麦克风 */
#define MS_BAR_SIG_NET		15	/* 有线 / Wi-Fi 网络状态 */
#define MS_BAR_SIG_MEDIA	16	/* MPRIS 媒体播放胶囊 */

#define MS_BAR_MAX_WS_SLOTS	12	/* 完整列表工作区最大无闪槽位数 */

struct ms_bar_live;

/*
 * ms_bar_live_dir - 获取并确保创建顶栏实时槽位目录（优先 tmpfs）
 * @buf: 接收目录绝对路径的缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 优先使用 $XDG_RUNTIME_DIR/material-shell/bar（内存盘零磁盘磨损），不可用时
 * 回退至 $XDG_CACHE_HOME/material-shell/bar。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径溢出；-EIO 创建失败。
 * 线程安全: 否（依赖 GLib 环境变量缓存）。
 */
int ms_bar_live_dir(char *buf, size_t cap);

/*
 * ms_bar_live_sync_static - 立即同步全部静态按钮槽位并可选通知 Waybar
 * @cfg:    当前有效配置，非 NULL
 * @notify: true 时向运行中的 Waybar 发送 SIGRTMIN+10 触发原地显隐刷新
 *
 * 同步写入 notif/clipboard/devices/bluetooth/updates/material-shell 六个槽位，
 * 关闭的模块写成空文件供 Waybar hide-empty-text 原地隐藏，零 SIGUSR2 闪烁。
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否（建议在主线程或写配置后调用）。
 */
int ms_bar_live_sync_static(const struct ms_config *cfg, bool notify);

/*
 * ms_bar_live_signal_waybar - 向当前用户全部存活 Waybar 发送实时模块信号
 * @sig_offset: 信号偏移量（对应 config.jsonc 中的 signal 字段，如 10..16）
 *
 * 仅发送 SIGRTMIN+sig_offset，不触发 Waybar 窗口重建，零闪烁更新指定模块。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_bar_live_signal_waybar(int sig_offset);

/*
 * ms_bar_live_waybar_ready - 检测是否存在已注册实时信号掩码的存活 Waybar
 *
 * 返回值: true 表示至少有一个当前用户的 waybar 已就绪可安全接收 SIGRTMIN+N。
 * 线程安全: 是。
 */
bool ms_bar_live_waybar_ready(void);

/*
 * ms_bar_live_resync_signals - 一次性广播全部实时模块信号 (SIGRTMIN+10..16)
 *
 * 用于 Waybar 新启动或热重启后消除与壳层守护并行初始化的竞态，确保全部槽位
 * 立即完整刷新。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_bar_live_resync_signals(void);

/*
 * ms_bar_live_start - 在常驻壳层守护主循环中启动顶栏无闪实时数据源
 * @cfg: 初始配置快照，非 NULL
 *
 * 在当前进程 GMainLoop 内挂接时钟、/proc 监控、sysfs 网络、$NIRI_SOCKET
 * 事件流以及异步 pactl/playerctl 监听器，零额外常驻进程即可驱动全顶栏模块。
 *
 * 返回值: 新建句柄（须由 ms_bar_live_stop 停止释放），失败返回 NULL。
 * 线程安全: 否（须在 GTK/GLib 主线程调用）。
 */
struct ms_bar_live *ms_bar_live_start(const struct ms_config *cfg);

/*
 * ms_bar_live_reload - 应用新配置并立即无闪刷新所有受影响顶栏模块
 * @bl:  实时数据源句柄（允许 NULL）
 * @cfg: 最新配置快照，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_bar_live_reload(struct ms_bar_live *bl, const struct ms_config *cfg);

/*
 * ms_bar_live_stop - 停止全部定时器、事件流与异步子进程并释放句柄
 * @bl: 待回收的句柄（允许 NULL）
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_bar_live_stop(struct ms_bar_live *bl);

/*
 * ms_bar_live_format_json - 构造供 Waybar custom 模块消费的单行 JSON
 * @out:  目标 GString（函数内先清空再写入），非 NULL
 * @text: Pango 文本内容（空串时输出空串触发 hide-empty-text 隐藏）
 * @cls:  可选 CSS 类名（NULL 或空串时省略 class 字段）
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入缓冲区）。
 */
void ms_bar_live_format_json(GString *out, const char *text, const char *cls);

/*
 * ms_bar_live_truncate_markup - 按显示列宽（CJK=2）截断并转义 Pango 特殊字符
 * @src:      原始文本（NULL 视为空串）
 * @max_cols: 最大保留显示列宽（超出时末尾附加省略号）
 * @out:      接收转义后文本的 GString（函数内先清空），非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_bar_live_truncate_markup(const char *src, size_t max_cols,
				 GString *out);

#endif
