/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_SYS_CTRL_H
#define MATERIAL_SHELL_SYS_CTRL_H

#include <stdbool.h>
#include <stddef.h>

#include "config.h"
#include "palette.h"

#define MS_MAX_OUTPUTS		8	/* 最大探测显示器数量 */
#define MS_MAX_OUTPUT_MODES	64	/* 单显示器最大去重模式数量 */

/*
 * struct ms_output_mode - 单个显示器支持的分辨率与刷新率模式
 * @width:       水平像素分辨率
 * @height:      垂直像素分辨率
 * @refresh_mhz: 刷新率（单位 mHz，例如 75000 表示 75.000 Hz）
 * @preferred:   true 表示显示器 EDID 首选模式
 */
struct ms_output_mode {
	int	width;
	int	height;
	int	refresh_mhz;
	bool	preferred;
};

/*
 * struct ms_output_info - Niri 探测到的单个显示器硬件信息与模式区间
 * @name:            输出接口名（如 "HDMI-A-1" / "eDP-1"）
 * @make:            厂商名
 * @model:           显示器型号
 * @modes:           已去重并降序排列的模式列表
 * @mode_count:      有效模式数量（<= MS_MAX_OUTPUT_MODES）
 * @current_w:       当前生效水平分辨率
 * @current_h:       当前生效垂直分辨率
 * @current_mhz:     当前生效刷新率（mHz）
 * @current_scale:   当前逻辑缩放比例
 * @min_w:           支持的最小分辨率宽度（按像素面积）
 * @min_h:           支持的最小分辨率高度
 * @max_w:           支持的最大分辨率宽度（按像素面积）
 * @max_h:           支持的最大分辨率高度
 * @min_refresh_mhz: 支持的最低刷新率（mHz）
 * @max_refresh_mhz: 支持的最高刷新率（mHz）
 */
struct ms_output_info {
	char			name[64];
	char			make[96];
	char			model[96];
	struct ms_output_mode	modes[MS_MAX_OUTPUT_MODES];
	size_t			mode_count;
	int			current_w;
	int			current_h;
	int			current_mhz;
	double			current_scale;
	int			min_w;
	int			min_h;
	int			max_w;
	int			max_h;
	int			min_refresh_mhz;
	int			max_refresh_mhz;
};

/*
 * ms_sys_parse_outputs_json - 解析 `niri msg --json outputs` 输出文本
 * @json:    Niri 返回的 JSON 文本，非 NULL
 * @out:     输出显示器数组，非 NULL
 * @max_out: 数组最大容量
 *
 * 自动去重重复 EDID 模式并计算每个显示器的最小/最大分辨率与最小/最大刷新率。
 *
 * 返回值: 成功解析到的显示器数量（>= 0）。
 * 线程安全: 是。
 */
size_t ms_sys_parse_outputs_json(const char *json, struct ms_output_info *out,
				 size_t max_out);

/*
 * ms_sys_probe_outputs - 调用 Niri 实时探测当前连接的显示器及全部支持模式
 * @out:     输出显示器数组，非 NULL
 * @max_out: 数组最大容量
 *
 * 返回值: 探测到的显示器数量（>= 0）。
 * 线程安全: 否（执行子进程）。
 */
size_t ms_sys_probe_outputs(struct ms_output_info *out, size_t max_out);

/*
 * ms_sys_apply_color_scheme - 将深色/浅色模式同步到整个系统的全局主题
 * @pal:       当前 Material 3 动态色板（决定深浅及点缀色），非 NULL
 * @force_all: true 强制执行全套外部命令；false 仅在明暗状态变化时调用外部命令
 *
 * 同步范围：
 *   - gsettings org.gnome.desktop.interface color-scheme (prefer-light/dark)
 *   - ~/.config/gtk-3.0/{settings.ini,colors.css}
 *   - ~/.config/gtk-4.0/{settings.ini,colors.css}
 *   - plasma-apply-colorscheme (MacTahoeLight/Dark 或 BreezeLight/Dark)
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 否（文件与外部进程 I/O）。
 */
int ms_sys_apply_color_scheme(const struct ms_palette *pal, bool force_all);

/*
 * ms_sys_detect_brightness - 查询当前显示器硬件亮度百分比（优先内屏/DDC）
 * @out_pct: 接收亮度值（10..100），非 NULL
 *
 * 返回值: 0 成功读取；-ENOENT 未检测到硬件亮度接口。
 * 线程安全: 否。
 */
int ms_sys_detect_brightness(int *out_pct);

/*
 * ms_sys_set_brightness_async - 异步应用屏幕亮度（brightnessctl / ddcutil）
 * @pct: 目标亮度百分比（10..100）
 *
 * 自动去重防并发冲突；若存在硬件背光或 DDC/CI 显示器则直接调硬件亮度，
 * 同时向 --gamma-daemon 发信号保持软件兜底同步。
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_sys_set_brightness_async(int pct);

/*
 * ms_sys_set_contrast_async - 异步应用外接显示器 DDC/CI 硬件对比度（VCP 12）
 * @pct: 目标对比度百分比（0..100）
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_sys_set_contrast_async(int pct);

/*
 * ms_sys_signal_gamma_daemon - 通知后台护眼与色彩 Gamma 守护进程热重载配置
 *
 * 返回值: true 守护进程在线且已送达 SIGUSR1；false 守护进程未运行。
 * 线程安全: 是。
 */
bool ms_sys_signal_gamma_daemon(void);

/*
 * ms_sys_ensure_gamma_daemon - 确保护眼与色彩 Gamma 守护进程已在后台运行
 *
 * 若未运行则拉起 `material-shell --gamma-daemon`，已运行则发送 SIGUSR1 刷新。
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_sys_ensure_gamma_daemon(void);

/*
 * ms_sys_gamma_daemon_run - 运行 Wayland zwlr_gamma_control_manager_v1 守护
 *
 * 通过 libwayland-client 向 Niri 全部 wl_output 下发 16-bit 硬件 Gamma LUT，
 * 实现零依赖全局护眼色温（2700K..6500K）、画面对比鲜艳曲线及软件亮度兜底；
 * 监听 SIGUSR1 / SIGUSR2 实时热更新，收到 SIGTERM/SIGINT 自动恢复线性 Gamma。
 *
 * 返回值: 0 正常退出；非 0 启动失败。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_sys_gamma_daemon_run(void);

struct ms_gamma_worker;

/*
 * ms_sys_gamma_worker_start - 在后台线程启动可嵌入的 Wayland Gamma 护眼服务
 *
 * 供统一常驻壳层守护进程 (--shell-daemon) 进程内托管，通过自唤醒管道实现
 * 空闲零轮询唤醒与毫秒级色温/饱和度刷新，退出时自动恢复标准线性 Gamma。
 *
 * 返回值: 工作句柄（须由 ms_sys_gamma_worker_stop 停止），失败返回 NULL。
 * 线程安全: 否（须在主线程调用）。
 */
struct ms_gamma_worker *ms_sys_gamma_worker_start(void);

/*
 * ms_sys_gamma_worker_reload - 立即唤醒 Gamma 后台线程重载配置并下发新 LUT
 * @w: ms_sys_gamma_worker_start 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_sys_gamma_worker_reload(struct ms_gamma_worker *w);

/*
 * ms_sys_gamma_worker_stop - 安全停止 Gamma 后台线程并恢复显示器线性色彩
 * @w: ms_sys_gamma_worker_start 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_sys_gamma_worker_stop(struct ms_gamma_worker *w);

#endif /* MATERIAL_SHELL_SYS_CTRL_H */
