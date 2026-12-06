/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_CONFIG_H
#define MATERIAL_SHELL_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MS_APP_NAME		"material-shell"	/* 应用目录与程序名 */
#define MS_APP_ID		"io.github.kuimuztion.material-shell"
#define MS_PATH_MAX		1024			/* 路径缓冲区上限 */
#define MS_FONT_MAX		128			/* 字体名缓冲区上限 */
#define MS_SEED_COUNT		3			/* 壁纸主色采样数量 */

/*
 * enum ms_theme_mode - 明暗主题偏好
 * @MS_THEME_DARK:  固定使用深色 Material 3 色板
 * @MS_THEME_LIGHT: 固定使用浅色 Material 3 色板
 * @MS_THEME_AUTO:  依据壁纸平均亮度自动决定深浅
 */
enum ms_theme_mode {
	MS_THEME_DARK	= 0,
	MS_THEME_LIGHT	= 1,
	MS_THEME_AUTO	= 2,
};

/*
 * enum ms_bar_style - Waybar 顶栏几何形态
 * @MS_BAR_ISLANDS: 左/中/右分离式悬浮胶囊岛（Android 17 Islands）
 * @MS_BAR_FULLBAR: 整条半透明磨砂通栏，内嵌 Material 3 胶囊芯片
 */
enum ms_bar_style {
	MS_BAR_ISLANDS	= 0,
	MS_BAR_FULLBAR	= 1,
};

/*
 * enum ms_ws_mode - 工作区模块后端模式
 * @MS_WS_AUTO:    存在 NIRI_SOCKET 时用原生 niri 模块，否则演示胶囊
 * @MS_WS_NIRI:    强制输出原生 niri/workspaces 与 niri/window
 * @MS_WS_PREVIEW: 强制输出 Plasma 调试用交互式演示工作区胶囊
 */
enum ms_ws_mode {
	MS_WS_AUTO	= 0,
	MS_WS_NIRI	= 1,
	MS_WS_PREVIEW	= 2,
};

/*
 * enum ms_ws_style - 顶栏左上角工作区显示样式
 * @MS_WS_STYLE_COMPACT: 收缩单胶囊（仅显示当前页，滚轮切页、点击概览）
 * @MS_WS_STYLE_FULL:    完整列表（横向展开所有工作区编号）
 * @MS_WS_STYLE_HIDDEN:  不显示工作区模块（释放左上角空间）
 */
enum ms_ws_style {
	MS_WS_STYLE_COMPACT	= 0,
	MS_WS_STYLE_FULL	= 1,
	MS_WS_STYLE_HIDDEN	= 2,
};

/*
 * enum ms_dock_mode - 底部任务栏显示与自动收起模式
 * @MS_DOCK_ALWAYS:   常驻显示（占据底部工作区空间，默认）
 * @MS_DOCK_AUTOHIDE: 自动收起（不占工作区，贴底滑出、离开收回）
 * @MS_DOCK_HIDDEN:   永远隐藏（不占工作区，仅单按 Win 键呼出/收回）
 */
enum ms_dock_mode {
	MS_DOCK_ALWAYS		= 0,
	MS_DOCK_AUTOHIDE	= 1,
	MS_DOCK_HIDDEN		= 2,
};

/*
 * enum ms_dock_pos - 任务栏屏幕停靠边缘位置
 * @MS_DOCK_POS_BOTTOM: 停靠屏幕底部居中（默认横向浮岛）
 * @MS_DOCK_POS_LEFT:   停靠屏幕左侧居中（Ubuntu 风格纵向浮岛）
 * @MS_DOCK_POS_RIGHT:  停靠屏幕右侧居中（纵向浮岛）
 */
enum ms_dock_pos {
	MS_DOCK_POS_BOTTOM	= 0,
	MS_DOCK_POS_LEFT	= 1,
	MS_DOCK_POS_RIGHT	= 2,
};

/*
 * enum ms_plate_style - 圆形图标底盘配色策略
 * @MS_PLATE_SMART:    依据 Logo 明暗自动选纯白或 Material 深灰底盘
 * @MS_PLATE_MATERIAL: 跟随当前壁纸动态生成的 Material 3 容器色
 * @MS_PLATE_WHITE:    固定经典纯白底盘 (#ffffff)
 * @MS_PLATE_DARK:     固定 Material 深灰底盘 (#202124)
 */
enum ms_plate_style {
	MS_PLATE_SMART		= 0,
	MS_PLATE_MATERIAL	= 1,
	MS_PLATE_WHITE		= 2,
	MS_PLATE_DARK		= 3,
};

/*
 * enum ms_icon_style - 应用圆形图标视觉风格
 * @MS_ICON_STYLE_COLOR:    原色圆形（保留原有色彩，4x SSAA 圆形化，默认）
 * @MS_ICON_STYLE_MATERIAL: Material 主题单色（随壁纸与深浅动态取色圆形图标）
 */
enum ms_icon_style {
	MS_ICON_STYLE_COLOR	= 0,
	MS_ICON_STYLE_MATERIAL	= 1,
};

/*
 * enum ms_ui_lang - Material Shell 自身界面语言（不影响系统语言）
 * @MS_LANG_ZH_CN: 简体中文（默认）
 * @MS_LANG_EN:    English
 */
enum ms_ui_lang {
	MS_LANG_ZH_CN	= 0,
	MS_LANG_EN	= 1,
};

/*
 * enum ms_wall_kind - 当前生效的壁纸类型
 * @MS_WALL_STATIC: 静态图片壁纸（~/Pictures/Wallpapers）
 * @MS_WALL_LIVE:   Steam Wallpaper Engine 动态壁纸（自研渲染器）
 */
enum ms_wall_kind {
	MS_WALL_STATIC	= 0,
	MS_WALL_LIVE	= 1,
};

/*
 * enum ms_center_col - Niri 聚焦列自动居中策略（center-focused-column）
 * @MS_CENTER_NEVER:    不自动居中（默认，保持当前滚动位置）
 * @MS_CENTER_OVERFLOW: 仅当目标列超出屏幕视口时自动居中
 * @MS_CENTER_ALWAYS:   切换窗口聚焦时始终将该列居中显示
 */
enum ms_center_col {
	MS_CENTER_NEVER		= 0,
	MS_CENTER_OVERFLOW	= 1,
	MS_CENTER_ALWAYS	= 2,
};

/* 顶栏功能模块与渲染特效位掩码 */
#define MS_MOD_WINDOW		(1U << 0)	/* 显示当前活动窗口标题 */
#define MS_MOD_MEDIA		(1U << 1)	/* 显示 MPRIS 媒体胶囊 */
#define MS_MOD_METRICS		(1U << 2)	/* 显示 CPU/内存状态胶囊 */
#define MS_MOD_NETWORK		(1U << 3)	/* 显示网络快捷胶囊 */
#define MS_MOD_AUDIO		(1U << 4)	/* 显示 PipeWire 音量胶囊 */
#define MS_MOD_TRAY		(1U << 5)	/* 显示系统托盘图标区 */
#define MS_MOD_NIRI_BLUR	(1U << 6)	/* 生成 Niri 原生模糊规则 */
#define MS_MOD_CLOCK_SECS	(1U << 7)	/* 顶栏时钟精确到秒 */
#define MS_MOD_APPLY_WALL	(1U << 8)	/* 选壁纸时同时更换桌面壁纸 */
#define MS_MOD_MIC		(1U << 9)	/* 显示 PipeWire 麦克风芯片 */
#define MS_MOD_BOTTOM_DOCK	(1U << 10)	/* 启用底部圆形图标任务栏 */
#define MS_MOD_NIGHT_LIGHT	(1U << 11)	/* 启用护眼暖色温滤镜 */
#define MS_MOD_NATURAL_SCROLL	(1U << 12)	/* 触控板自然滚动方向 */
#define MS_MOD_MOUSE_NAT_SCROLL	(1U << 13)	/* 鼠标滚轮自然滚动方向 */
#define MS_MOD_NOTIF		(1U << 14)	/* 左上角通知中心入口按钮 */
#define MS_MOD_CLIPBOARD	(1U << 15)	/* 左上角剪贴板历史入口按钮 */
#define MS_MOD_DEVICES		(1U << 16)	/* 左上角设备与分区入口按钮 */
#define MS_MOD_FOCUS_MOUSE	(1U << 17)	/* 鼠标悬停自动聚焦窗口 */
#define MS_MOD_WARP_MOUSE	(1U << 18)	/* 切换窗口时指针自动跟随 */
#define MS_MOD_BLUETOOTH	(1U << 19)	/* 顶栏右侧蓝牙快捷芯片 */
#define MS_MOD_UPDATES		(1U << 20)	/* 顶栏右侧软件管理快捷芯片 */

#define MS_MOD_DEFAULT		(MS_MOD_MEDIA | \
				 MS_MOD_METRICS | MS_MOD_NETWORK | \
				 MS_MOD_BLUETOOTH | MS_MOD_UPDATES | \
				 MS_MOD_AUDIO | MS_MOD_MIC | \
				 MS_MOD_TRAY | MS_MOD_NIRI_BLUR | \
				 MS_MOD_APPLY_WALL | MS_MOD_BOTTOM_DOCK | \
				 MS_MOD_NATURAL_SCROLL | MS_MOD_NOTIF | \
				 MS_MOD_CLIPBOARD | MS_MOD_DEVICES)

/*
 * struct ms_rgb - 8 位 sRGB 颜色三元组
 * @r: 红色通道，范围 0..255
 * @g: 绿色通道，范围 0..255
 * @b: 蓝色通道，范围 0..255
 */
struct ms_rgb {
	uint8_t	r;
	uint8_t	g;
	uint8_t	b;
};

/*
 * struct ms_config - material-shell 完整用户配置（值类型，无堆分配）
 * @theme_mode:      明暗主题模式（enum ms_theme_mode）
 * @bar_style:       顶栏形态（enum ms_bar_style）
 * @ws_mode:         工作区后端选择（enum ms_ws_mode）
 * @ws_style:        左上角工作区显示样式（enum ms_ws_style）
 * @dock_mode:       任务栏显示与自动收起模式（enum ms_dock_mode）
 * @dock_pos:        任务栏停靠边缘位置（enum ms_dock_pos）
 * @module_flags:    MS_MOD_* 功能开关位掩码
 * @wallpaper:       壁纸绝对路径（UTF-8，空串表示未指定）
 * @font_family:     顶栏 UI 主字体族名（默认 "Inter"）
 * @font_size:       顶栏正文字号，单位 px，范围 11..20
 * @icon_size:       Material Icons 图标字号，单位 px，范围 13..24
 * @bar_height:      顶栏高度，单位 px，范围 28..54
 * @dock_height:     任务栏尺寸（底为高、左右为宽），单位 px，范围 36..76
 * @margin_top:      顶栏距屏幕上边缘外边距，单位 px，范围 0..24
 * @margin_side:     顶栏距屏幕左右边缘外边距，单位 px，范围 0..36
 * @island_radius:   悬浮岛或通栏外框圆角，单位 px，范围 0..26
 * @chip_radius:     内嵌胶囊芯片圆角，单位 px，范围 4..22
 * @module_gap:      胶囊或模块间距，单位 px，范围 2..18
 * @chip_pad_x:      芯片水平内边距，单位 px，范围 6..20
 * @bar_alpha:       顶栏/悬浮岛背景不透明度，范围 0.25..1.00
 * @chip_alpha:      内嵌芯片背景不透明度，范围 0.30..1.00
 * @border_alpha:    Android 17 磨砂玻璃高光描边强度，范围 0.00..0.45
 * @chroma_boost:    动态色板饱和度倍率，范围 0.60..1.40
 * @surface_tint:    背景表面混入主色比例，范围 0.02..0.24
 * @blur_noise:      Niri 26.04 模糊噪点强度，范围 0.00..0.15
 * @blur_saturation: Niri 26.04 模糊饱和度倍率，范围 0.80..2.50
 * @seeds:           从壁纸采样的 3 个主/次/点缀种子色
 * @wall_luma:       壁纸平均相对亮度，范围 0.0..1.0（供自动明暗使用）
 * @icon_out_size:      图标工厂输出像素尺寸（默认 480，范围 128..1024）
 * @icon_plate:         圆形图标底盘配色策略（enum ms_plate_style）
 * @icon_style:         圆形图标视觉风格（原色圆形或 Material 主题单色）
 * @icon_scan_interval: 应用图标自动巡检刷新间隔秒数（仅 15/30/45/60，默认 30）
 * @ui_lang:            Material Shell 自身界面语言（默认 MS_LANG_ZH_CN）
 * @kbd_repeat_delay: 键盘按键重复延迟（默认 120 ms，范围 80..800）
 * @kbd_repeat_rate:  键盘按键重复速率（默认 25 次/秒，范围 10..80）
 * @mouse_accel:      鼠标灵敏度指针加速（范围 -1.00..1.00，默认 0.00）
 * @mouse_flat:       true 启用 flat 平坦无加速曲线，false 为 adaptive
 * @mouse_scroll:     鼠标滚轮滚动倍率（范围 0.30..3.00，默认 1.00）
 * @touchpad_accel:   触控板指针灵敏度（范围 -1.00..1.00，默认 0.00）
 * @disp_output:      已选 Niri 显示器名称（如 "HDMI-A-1"，空串表示默认）
 * @disp_mode:        显示器模式串（如 "1920x1080@75.000"，空串表示首选）
 * @disp_scale:       显示器缩放比例（范围 0.50..3.00，默认 1.00）
 * @disp_brightness:  屏幕亮度百分比（范围 10..100，默认 100）
 * @disp_contrast:    显示器硬件对比度（范围 0..100，默认 50）
 * @night_temp:       护眼模式色温（范围 2700..6500 K，默认 4200）
 * @disp_saturation:  画面色彩鲜艳/对比增强倍率（范围 0.50..1.80，默认 1.00）
 * @win_radius:       全局 Niri 应用窗口圆角（范围 0..28 px，默认 16）
 * @win_gaps:         Niri 窗口平铺间距（范围 0..32 px，默认 16）
 * @win_col_width:    Niri 默认新窗口列宽占比（范围 0.33..1.00，默认 0.50）
 * @win_center_col:   Niri 聚焦列自动居中策略（默认 MS_CENTER_NEVER）
 * @notify_timeout_sec: 通知显示时长秒数（0=不通知，3/5/8 秒，默认 3）
 * @wall_kind:          当前壁纸类型（MS_WALL_STATIC 或 MS_WALL_LIVE）
 * @static_wall_dir:    自定义静态壁纸目录（空串回退 ~/Pictures/Wallpapers）
 * @live_wallpaper:     当前选中的动态壁纸项目目录（空串表示未选择）
 * @live_preview:       当前动态壁纸的静态封面路径（供预览与单次静态取色）
 * @steam_we_dir:       已缓存的 Steam Wallpaper Engine 创意工坊 431960 路径
 * @steam_we_assets:    已缓存的 Wallpaper Engine 内置 assets 目录路径
 * @wall_auto_rotate:   是否开启定时随机自动更换壁纸
 * @wall_rotate_min:    定时随机更换壁纸间隔分钟数（2/6/10/20/30，默认 10）
 */
struct ms_config {
	enum ms_theme_mode	theme_mode;
	enum ms_bar_style	bar_style;
	enum ms_ws_mode		ws_mode;
	enum ms_ws_style	ws_style;
	enum ms_dock_mode	dock_mode;
	enum ms_dock_pos	dock_pos;
	unsigned int		module_flags;
	char			wallpaper[MS_PATH_MAX];
	char			font_family[MS_FONT_MAX];
	int			font_size;
	int			icon_size;
	int			bar_height;
	int			dock_height;
	int			margin_top;
	int			margin_side;
	int			island_radius;
	int			chip_radius;
	int			module_gap;
	int			chip_pad_x;
	double			bar_alpha;
	double			chip_alpha;
	double			border_alpha;
	double			chroma_boost;
	double			surface_tint;
	double			blur_noise;
	double			blur_saturation;
	struct ms_rgb		seeds[MS_SEED_COUNT];
	double			wall_luma;
	int			icon_out_size;
	enum ms_plate_style	icon_plate;
	enum ms_icon_style	icon_style;
	int			icon_scan_interval;
	enum ms_ui_lang		ui_lang;
	int			kbd_repeat_delay;
	int			kbd_repeat_rate;
	double			mouse_accel;
	bool			mouse_flat;
	double			mouse_scroll;
	double			touchpad_accel;
	char			disp_output[64];
	char			disp_mode[64];
	double			disp_scale;
	int			disp_brightness;
	int			disp_contrast;
	int			night_temp;
	double			disp_saturation;
	int			win_radius;
	int			win_gaps;
	double			win_col_width;
	enum ms_center_col	win_center_col;
	int			notify_timeout_sec;
	enum ms_wall_kind	wall_kind;
	char			static_wall_dir[MS_PATH_MAX];
	char			live_wallpaper[MS_PATH_MAX];
	char			live_preview[MS_PATH_MAX];
	char			steam_we_dir[MS_PATH_MAX];
	char			steam_we_assets[MS_PATH_MAX];
	bool			wall_auto_rotate;
	int			wall_rotate_min;
};

/*
 * ms_config_defaults - 用默认 Android 17 / Material 3 参数初始化配置
 * @cfg: 目标配置结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_config_defaults(struct ms_config *cfg);

/*
 * ms_config_clamp - 将配置中的所有数值与枚举钳位至合法安全区间
 * @cfg: 待校验并修正的配置结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_config_clamp(struct ms_config *cfg);

/*
 * ms_config_dir - 获取并确保创建 ~/.config/material-shell 目录路径
 * @buf: 接收目录路径的缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径截断；-EIO 创建失败。
 * 线程安全: 否（依赖 GLib 环境变量读取）。
 */
int ms_config_dir(char *buf, size_t cap);

/*
 * ms_config_load_from - 从指定 INI 文件加载配置（文件不存在则返回默认值）
 * @path: INI 文件路径，非 NULL
 * @cfg:  输出配置结构体，非 NULL
 *
 * 返回值: 0 成功（含文件缺失回退默认）；-EINVAL 参数非法；-EIO 读取异常。
 * 线程安全: 否（文件 I/O）。
 */
int ms_config_load_from(const char *path, struct ms_config *cfg);

/*
 * ms_config_save_to - 将配置原子保存到指定 INI 文件
 * @path: 目标 INI 文件路径，非 NULL
 * @cfg:  待保存的配置，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 写入失败。
 * 线程安全: 否（文件 I/O）。
 */
int ms_config_save_to(const char *path, const struct ms_config *cfg);

/*
 * ms_config_load - 从默认路径 ~/.config/material-shell/settings.ini 加载配置
 * @cfg: 输出配置结构体，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_config_load(struct ms_config *cfg);

/*
 * ms_config_save - 将配置保存到 ~/.config/material-shell/settings.ini
 * @cfg: 待保存的配置，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_config_save(const struct ms_config *cfg);

/*
 * ms_detect_plasma_wallpaper - 读取 KDE Plasma 当前桌面壁纸文件路径
 * @buf: 接收壁纸绝对路径的缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 解析 ~/.config/plasma-org.kde.plasma.desktop-appletsrc 中的 Image= 字段，
 * 自动剥离 file:// 前缀并做 URI 反转义（支持中文与空格路径）。
 *
 * 返回值: 0 找到有效常规文件；-ENOENT 未配置或文件不存在；-EINVAL 参数非法。
 * 线程安全: 否。
 */
int ms_detect_plasma_wallpaper(char *buf, size_t cap);

/*
 * ms_config_effective_dark - 解析当前配置实际生效的明暗状态
 * @cfg: 当前配置，非 NULL
 *
 * 当 theme_mode == MS_THEME_AUTO 时，依据 wall_luma < 0.52 选择深色，
 * 否则选择浅色。
 *
 * 返回值: true 表示深色模式，false 表示浅色模式。
 * 线程安全: 是。
 */
bool ms_config_effective_dark(const struct ms_config *cfg);

/*
 * ms_config_active_preview - 获取当前壁纸对应的静态预览图路径
 * @cfg: 当前配置，非 NULL
 *
 * 动态壁纸模式下优先返回 live_preview，静态模式或缺失时回退 wallpaper。
 *
 * 返回值: 指向 @cfg 内路径缓冲区的只读指针（可能为空串），NULL 返回 ""。
 * 线程安全: 是。
 */
const char *ms_config_active_preview(const struct ms_config *cfg);

/*
 * ms_strip_deleted_suffix - 剥离 Linux /proc/self/exe 末尾的 " (deleted)"
 * @path: 可写路径字符串缓冲区，可为 NULL
 *
 * 当程序运行期间磁盘上的可执行文件被重新编译或覆盖替换时，Linux 内核
 * readlink("/proc/self/exe") 会在路径末尾追加 " (deleted)"。仅在带后缀
 * 的完整路径本身不存在时剥离该后缀，避免将失效路径写入配置或用于拉起
 * 进程，同时不误伤真实存在且以该后缀命名的文件。
 *
 * 返回值: true 表示已剥离后缀，false 表示未改动。
 * 线程安全: 是（仅操作调用方缓冲区并执行只读 access）。
 */
bool ms_strip_deleted_suffix(char *path);

/*
 * ms_self_exe_path - 解析当前进程可执行文件的规范路径
 * @buf:            接收路径的输出缓冲区，非 NULL
 * @cap:            缓冲区容量（字节）
 * @avoid_test_bin: true 时若路径含 "test_core" 则回退写入 MS_APP_NAME
 *
 * 读取 /proc/self/exe 并自动清理内核在覆盖编译后附加的 " (deleted)" 后缀；
 * 若读取失败或被单元测试屏蔽，则安全回退为 MS_APP_NAME。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_self_exe_path(char *buf, size_t cap, bool avoid_test_bin);

#endif /* MATERIAL_SHELL_CONFIG_H */
