/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_PALETTE_H
#define MATERIAL_SHELL_PALETTE_H

#include <stdbool.h>
#include <stddef.h>

#include "config.h"

/*
 * struct ms_palette - Google Material 3 Expressive + Android 17 完整色板
 *
 * 所有颜色均已按 WCAG AA 对比度规则校验，供 GTK4 设置界面与 Waybar CSS
 * 共同消费，确保 Dark / Light 两种模式在任意壁纸下均保持清晰可读。
 *
 * @dark:                     实际生效是否为深色模式
 * @primary:                  主强调色（激活工作区胶囊 / 主按钮）
 * @on_primary:               主强调色前景文字与图标色
 * @primary_container:        主色调容器底色（选中态 / 时钟重点胶囊）
 * @on_primary_container:     主色调容器前景文字色
 * @secondary:                次强调色（状态高亮与次级指示器）
 * @on_secondary:             次强调色前景文字色
 * @secondary_container:      次级功能胶囊底色（系统监控 / 网络芯片）
 * @on_secondary_container:   次级功能胶囊前景文字色
 * @tertiary:                 点缀强调色（媒体播放 / Expressive 亮点）
 * @on_tertiary:              点缀强调色前景文字色
 * @tertiary_container:       点缀胶囊底色（媒体播放中 / 通知徽章）
 * @on_tertiary_container:    点缀胶囊前景文字色
 * @surface:                  基础表面色
 * @surface_container_low:    低层级表面容器（通栏底色基准）
 * @surface_container:        标准悬浮岛表面基准色
 * @surface_container_high:   内嵌芯片高亮容器底色
 * @surface_container_highest:悬停态 / 顶层交互表面色
 * @on_surface:               主文本与常规图标前景色
 * @on_surface_variant:       次要文本与弱化图标前景色
 * @outline:                  显式边框与分割线色
 * @outline_variant:          柔和发丝描边色
 * @glass_highlight:          Android 17 磨砂玻璃边缘高光基准色
 * @error:                    告警状态主色（静音 / 断网 / 低电量）
 * @on_error:                 告警主色前景
 * @error_container:          告警胶囊底色
 * @on_error_container:       告警胶囊前景
 */
struct ms_palette {
	bool		dark;
	struct ms_rgb	primary;
	struct ms_rgb	on_primary;
	struct ms_rgb	primary_container;
	struct ms_rgb	on_primary_container;
	struct ms_rgb	secondary;
	struct ms_rgb	on_secondary;
	struct ms_rgb	secondary_container;
	struct ms_rgb	on_secondary_container;
	struct ms_rgb	tertiary;
	struct ms_rgb	on_tertiary;
	struct ms_rgb	tertiary_container;
	struct ms_rgb	on_tertiary_container;
	struct ms_rgb	surface;
	struct ms_rgb	surface_container_low;
	struct ms_rgb	surface_container;
	struct ms_rgb	surface_container_high;
	struct ms_rgb	surface_container_highest;
	struct ms_rgb	on_surface;
	struct ms_rgb	on_surface_variant;
	struct ms_rgb	outline;
	struct ms_rgb	outline_variant;
	struct ms_rgb	glass_highlight;
	struct ms_rgb	error;
	struct ms_rgb	on_error;
	struct ms_rgb	error_container;
	struct ms_rgb	on_error_container;
};

/*
 * ms_palette_sample_image - 参考 lumigtk 方案从壁纸采样 3 个主色与平均亮度
 * @path:      壁纸图像文件路径（UTF-8），非 NULL
 * @seeds_out: 输出 3 个主/次/点缀种子色数组，非 NULL
 * @luma_out:  输出全图平均相对亮度（0.0..1.0），可为 NULL
 *
 * 算法：经 gdk-pixbuf 缩放至 64x64 后，过滤低饱和/过暗像素，以 sat*val
 * 加权累积到 12 个 30° 色相分箱，按权重选出色相间距 >= 60° 的 3 个主色，
 * 不足 3 色时以 120° 三分色环补齐并保障饱和度与明度。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 图像读取失败；-ENODATA 无有效色。
 * 线程安全: 是（依赖 gdk-pixbuf 线程安全解码）。
 */
int ms_palette_sample_image(const char *path,
			    struct ms_rgb seeds_out[MS_SEED_COUNT],
			    double *luma_out);

/*
 * ms_palette_generate - 由配置中的种子色与明暗偏好生成完整 Material 3 色板
 * @cfg: 当前用户配置（含 seeds/theme_mode/chroma_boost/surface_tint），非 NULL
 * @pal: 输出色板结构体，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是。
 */
int ms_palette_generate(const struct ms_config *cfg, struct ms_palette *pal);

/*
 * ms_rgb_contrast_ratio - 计算两颜色间的 WCAG 2.1 相对亮度对比度
 * @a: 前景色
 * @b: 背景色
 *
 * 返回值: 对比度比值，范围 1.0..21.0。
 * 线程安全: 是。
 */
double ms_rgb_contrast_ratio(struct ms_rgb a, struct ms_rgb b);

/*
 * ms_rgb_to_hex - 将 RGB 颜色格式化为 #rrggbb 字符串
 * @c:   颜色三元组
 * @buf: 输出缓冲区，至少 8 字节，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 返回值: 0 成功；-EINVAL 参数或容量不足。
 * 线程安全: 是。
 */
int ms_rgb_to_hex(struct ms_rgb c, char *buf, size_t cap);

#endif /* MATERIAL_SHELL_PALETTE_H */
