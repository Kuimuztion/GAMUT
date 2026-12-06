/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_ICONS_H
#define MATERIAL_SHELL_ICONS_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>

#include "config.h"
#include "palette.h"

#define MS_ICON_NAME_MAX	128	/* 应用显示名缓冲上限 */
#define MS_ICON_ID_MAX		128	/* desktop 文件 ID 上限 */
#define MS_ICON_THEME_MAX	128	/* 图标皮肤主题名缓冲上限 */
#define MS_ICON_DEFAULT_SIZE	480	/* 默认超清图标输出尺寸（像素） */
#define MS_ICON_SCAN_INTERVAL	30	/* 周期巡检默认间隔（秒） */

/*
 * enum ms_icon_shape - 原图标几何形态自动检测结果
 * @MS_ICON_SHAPE_CIRCLE:      已是标准圆形图标
 * @MS_ICON_SHAPE_SQUARE_FIT:  方形/圆角方形，且内部 Logo 可完整落入直接切圆
 * @MS_ICON_SHAPE_SQUARE_CLIP: 方形/圆角方形，直接切圆会裁掉 Logo 边缘
 * @MS_ICON_SHAPE_BARE_LOGO:   仅独立 Logo，无圆形或方形外圈底盘（如 grok）
 */
enum ms_icon_shape {
	MS_ICON_SHAPE_CIRCLE		= 0,
	MS_ICON_SHAPE_SQUARE_FIT	= 1,
	MS_ICON_SHAPE_SQUARE_CLIP	= 2,
	MS_ICON_SHAPE_BARE_LOGO		= 3,
};

/*
 * enum ms_icon_mode - 图标转换处理模式（整合自本机 maff 4x SSAA 方案）
 * @MS_ICON_MODE_CROP_CIRCLE:   模式 1：直接裁剪为正圆
 * @MS_ICON_MODE_PLATE_LOGO:    模式 2：绘制圆形底盘 + 居中覆盖 Logo
 * @MS_ICON_MODE_EXTRACT_PLATE: 增强模式 2：提取方形内高清 Logo 后重绘圆盘
 * @MS_ICON_MODE_FILL_HOLLOW:   模式 3：仅填充 Logo 内部镂空后切圆
 * @MS_ICON_MODE_SCALE_ONLY:    模式 4：仅放大/调整图标至标准圆形规格
 */
enum ms_icon_mode {
	MS_ICON_MODE_CROP_CIRCLE	= 0,
	MS_ICON_MODE_PLATE_LOGO		= 1,
	MS_ICON_MODE_EXTRACT_PLATE	= 2,
	MS_ICON_MODE_FILL_HOLLOW	= 3,
	MS_ICON_MODE_SCALE_ONLY		= 4,
};

/*
 * struct ms_icon_analysis - 单个图标文件的几何与色彩检测结果
 * @shape:           自动判定的图标形态（enum ms_icon_shape）
 * @recommended:     自动推荐的处理模式（enum ms_icon_mode）
 * @inside_ratio:    标准内切圆内不透明像素占比（0.0..1.0）
 * @ring_ratio:      圆周外缘环带不透明像素占比（0.0..1.0）
 * @corner_ratio:    内切圆外四角区域不透明像素占比（0.0..1.0）
 * @edge_uniformity: 方形外缘与主底色一致的比例（0.0..1.0）
 * @logo_max_radius: 去除底板后内部 Logo 最大归一化半径（0.0..1.414）
 * @logo_luma:       前景 Logo 平均相对亮度（0.0..1.0）
 * @logo_sat:        前景 Logo 平均 HSV 饱和度（0.0..1.0）
 * @logo_pale_ratio: 高亮低饱和（近纯白）像素占比（0.0..1.0）
 * @disk_ratio:      最大内切圆面积占总不透明像素面积比（0.0..1.0）
 * @rim_ratio:       沿最大内切圆 360° 贴合圆边的角度占比（0.0..1.0）
 * @edge_color:      外缘主色（方形底盘原色或边缘主导色）
 */
struct ms_icon_analysis {
	enum ms_icon_shape	shape;
	enum ms_icon_mode	recommended;
	double			inside_ratio;
	double			ring_ratio;
	double			corner_ratio;
	double			edge_uniformity;
	double			logo_max_radius;
	double			logo_luma;
	double			logo_sat;
	double			logo_pale_ratio;
	double			disk_ratio;
	double			rim_ratio;
	struct ms_rgb		edge_color;
};

/*
 * enum ms_icon_check_state - 单个应用图标的查验与放行状态（防死循环）
 * @MS_ICON_CHK_PENDING:    尚未完成查验
 * @MS_ICON_CHK_PASSED_SRC: 源图标本身已是圆形底盘 + 480x480，直接放行
 * @MS_ICON_CHK_PASSED_OUT: 既有成品已复检为圆形底盘 + 480x480，直接放行
 * @MS_ICON_CHK_GENERATED:  本次已自动转换并通过圆形 + 480x480 终检放行
 * @MS_ICON_CHK_FAILED:     解析或渲染失败（记录跳过避免无限重试）
 */
enum ms_icon_check_state {
	MS_ICON_CHK_PENDING	= 0,
	MS_ICON_CHK_PASSED_SRC	= 1,
	MS_ICON_CHK_PASSED_OUT	= 2,
	MS_ICON_CHK_GENERATED	= 3,
	MS_ICON_CHK_FAILED	= 4,
};

/*
 * struct ms_icon_theme_info - 动态查询到的当前用户图标皮肤与目录统计
 * @theme_name:      当前激活的图标皮肤名称（如 Tela-circle-dracula-dark）
 * @theme_dir_count: 沿当前皮肤与继承链动态发现的有效图标目录总数
 * @app_dir_count:   按 XDG 规范动态发现的应用菜单目录总数
 * @indexed_icons:   当前皮肤及继承目录中成功索引的图标名称总数
 */
struct ms_icon_theme_info {
	char	theme_name[MS_ICON_THEME_MAX];
	int	theme_dir_count;
	int	app_dir_count;
	int	indexed_icons;
};

/*
 * struct ms_app_icon_entry - 单个已扫描桌面应用的图标管理条目
 * @desktop_id:     .desktop 文件名（如 "google-chrome.desktop"）
 * @app_name:       应用显示名称（UTF-8）
 * @desktop_path:   .desktop 文件绝对路径
 * @icon_raw:       .desktop 当前 Icon= 字段值
 * @icon_path:      当前 .desktop Icon= 解析得到的真实文件路径
 * @orig_icon_path: 若已应用过替换则指向备份的原图标路径，否则同 icon_path
 * @out_path:       material-shell 生成的 480x480 圆形成品图标路径
 * @info:           该图标的自动检测结果
 * @mode:           当前生效的处理模式（默认等于 info.recommended，可手改）
 * @check_state:    查验放行状态（enum ms_icon_check_state）
 * @analyzed:       是否已完成像素形态查验
 * @compliant:      最终是否已通过「圆形底盘 + 目标尺寸」合规核验
 * @generated:      是否存在可用 480x480 圆形成品
 * @applied:        是否已写入 ~/.local/share/applications 生效
 * @manual:         是否在设置中手动调整锁定（后台自动巡检不覆盖）
 */
struct ms_app_icon_entry {
	char				desktop_id[MS_ICON_ID_MAX];
	char				app_name[MS_ICON_NAME_MAX];
	char				desktop_path[MS_PATH_MAX];
	char				icon_raw[MS_PATH_MAX];
	char				icon_path[MS_PATH_MAX];
	char				orig_icon_path[MS_PATH_MAX];
	char				out_path[MS_PATH_MAX];
	struct ms_icon_analysis		info;
	enum ms_icon_mode		mode;
	enum ms_icon_check_state	check_state;
	bool				analyzed;
	bool				compliant;
	bool				generated;
	bool				applied;
	bool				manual;
};

/*
 * struct ms_app_icon_list - 已扫描应用列表（配对使用 init / destroy）
 * @items: 动态分配的条目数组，由本结构持有所有权
 * @count: 当前有效条目数；不变量: count <= cap
 * @cap:   数组已分配容量
 */
struct ms_app_icon_list {
	struct ms_app_icon_entry	*items;
	size_t				count;
	size_t				cap;
};

/*
 * ms_icon_list_init - 初始化空的应用图标列表
 * @list: 待初始化列表，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_icon_list_init(struct ms_app_icon_list *list);

/*
 * ms_icon_list_destroy - 释放应用图标列表内部分配的内存
 * @list: 待销毁列表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（需独占访问）。
 */
void ms_icon_list_destroy(struct ms_app_icon_list *list);

/*
 * ms_icon_shape_label - 获取图标形态检测结果的简明中文标签
 * @shape: 形态枚举值
 *
 * 返回值: 静态只读中文字符串，永不为 NULL。
 * 线程安全: 是。
 */
const char *ms_icon_shape_label(enum ms_icon_shape shape);

/*
 * ms_icon_mode_label - 获取图标处理模式的简明中文名称
 * @mode: 处理模式枚举值
 *
 * 返回值: 静态只读中文字符串，永不为 NULL。
 * 线程安全: 是。
 */
const char *ms_icon_mode_label(enum ms_icon_mode mode);

/*
 * ms_icon_check_label - 获取图标合规查验与放行状态的中文说明
 * @state: 查验状态枚举值
 *
 * 返回值: 静态只读中文字符串，永不为 NULL。
 * 线程安全: 是。
 */
const char *ms_icon_check_label(enum ms_icon_check_state state);

/*
 * ms_icon_style_label - 获取应用图标视觉风格的简明中文标签
 * @style: 视觉风格枚举值（原色圆形或 Material 主题单色）
 *
 * 返回值: 静态只读中文字符串，永不为 NULL。
 * 线程安全: 是。
 */
const char *ms_icon_style_label(enum ms_icon_style style);

/*
 * ms_icon_theme_detect - 动态查询当前桌面用户正在使用的图标皮肤名称
 * @buf: 接收皮肤名称缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 依次检查 KDE kdeglobals、GTK4/GTK3 settings.ini、qt6ct/qt5ct 与
 * gsettings，避免任何硬编码皮肤名；全部缺失时回退为 "hicolor"。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 截断。
 * 线程安全: 是（仅执行只读文件与子进程查询）。
 */
int ms_icon_theme_detect(char *buf, size_t cap);

/*
 * ms_icon_collect_app_dirs - 按 XDG 规范动态收集所有存在的应用菜单目录
 *
 * 依次收集 $XDG_DATA_HOME/applications 与 $XDG_DATA_DIRS 中各数据目录下
 * 的 applications 目录（自动去重且过滤不存在路径）。调用者负责通过
 * g_ptr_array_unref() 释放返回数组。
 *
 * 返回值: 包含 char * 路径的 GPtrArray（带 g_free 析构），永不为 NULL。
 * 线程安全: 是。
 */
GPtrArray *ms_icon_collect_app_dirs(void);

/*
 * ms_icon_verify_compliant - 终检图标文件是否同时满足「圆形底盘 + 目标尺寸」
 * @path:        待核验图标文件绝对路径，非 NULL
 * @target_size: 期望正方形像素边长（<= 0 时默认 480）
 * @info_out:    可选输出像素几何分析结果，可为 NULL
 *
 * 用于优先放行已经合规的图标以及转换后的最终验收，从根源杜绝死循环。
 *
 * 返回值: true 已满足精确 target_size x target_size 且为圆形底盘；false 否。
 * 线程安全: 是。
 */
bool ms_icon_verify_compliant(const char *path, int target_size,
			      struct ms_icon_analysis *info_out);

/*
 * ms_icon_analyze - 自动检测图标几何形态并决定最优圆形化处理模式
 * @path: 图标文件绝对路径（支持 PNG / SVG / WebP / JPG），非 NULL
 * @out:  输出检测结构体，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 文件无法解码；-EIO 渲染异常。
 * 线程安全: 否（可能调用外部 magick 栅格化 SVG）。
 */
int ms_icon_analyze(const char *path, struct ms_icon_analysis *out);

/*
 * ms_icon_pick_plate - 按底盘策略、检测结果与壁纸色板计算圆形底盘颜色
 * @info: 图标分析结果，非 NULL
 * @mode: 实际采用的处理模式
 * @cfg:  当前用户配置（含 icon_plate），非 NULL
 * @pal:  当前 Material 3 动态色板，非 NULL
 *
 * 返回值: 选定的底盘 RGB 颜色（保证与前景 Logo 具备清晰对比度）。
 * 线程安全: 是。
 */
struct ms_rgb ms_icon_pick_plate(const struct ms_icon_analysis *info,
				 enum ms_icon_mode mode,
				 const struct ms_config *cfg,
				 const struct ms_palette *pal);

/*
 * ms_icon_pick_monochrome_colors - 从当前动态色板派生 Material 单色圆标双色
 * @pal:       当前 Material 3 动态色板（含深浅模式），可为 NULL（回退默认）
 * @plate_out: 可选输出圆形底盘容器色，可为 NULL
 * @ink_out:   可选输出高对比单色前景轮廓色，可为 NULL
 *
 * 浅色模式采用明快 primary_container 圆形底盘 + 深色 on_primary_container
 * 前景；深色模式采用深邃 primary_container 圆形底盘 + 柔亮高饱和主色前景。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_icon_pick_monochrome_colors(const struct ms_palette *pal,
				    struct ms_rgb *plate_out,
				    struct ms_rgb *ink_out);

/*
 * ms_icon_process - 参照 maff 4x SSAA 算法生成标准圆形 Material 图标 PNG
 * @src_path:    源图标绝对路径，非 NULL
 * @dst_path:    输出 PNG 绝对路径（自动建目录），非 NULL
 * @mode:        处理模式（enum ms_icon_mode）
 * @plate_rgb:   圆形底盘颜色（模式 1/4 忽略）
 * @target_size: 输出正方形像素边长（<= 0 时默认 480）
 *
 * 严格遵循 maff 的 4x 超采样 (SSAA)、浮点圆心 (ss-1)/2.0、
 * 444.84/480 直径占比与 Mitchell 抗锯齿下采样，输出 8-bit RGBA PNG。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 缺少 magick 或源文件；
 *         -EIO 处理失败。
 * 线程安全: 否（外部进程与文件 I/O）。
 */
int ms_icon_process(const char *src_path, const char *dst_path,
		    enum ms_icon_mode mode, struct ms_rgb plate_rgb,
		    int target_size);

/*
 * ms_icon_process_styled - 按指定视觉风格生成原色圆形或 Material 单色圆形 PNG
 * @src_path:    源图标绝对路径，非 NULL
 * @dst_path:    输出 PNG 绝对路径（自动建目录），非 NULL
 * @mode:        原色圆形模式下的几何处理策略（单色模式忽略）
 * @style:       目标视觉风格（MS_ICON_STYLE_COLOR / MS_ICON_STYLE_MATERIAL）
 * @plate_rgb:   圆形底盘颜色
 * @ink_rgb:     Material 单色模式前景轮廓颜色（原色模式忽略）
 * @target_size: 输出正方形像素边长（<= 0 时默认 480）
 *
 * 当 @style == MS_ICON_STYLE_MATERIAL 时，以纯 C 像素引擎自动分离前景图形并
 * 经 Cairo 抗锯齿绘制标准 444.84/480 圆形底盘与单色前景，写入 ms4 指纹。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 源文件缺失；-EIO 渲染或落盘失败。
 * 线程安全: 是（针对互不冲突的 @dst_path 可多线程并发调用）。
 */
int ms_icon_process_styled(const char *src_path, const char *dst_path,
			   enum ms_icon_mode mode, enum ms_icon_style style,
			   struct ms_rgb plate_rgb, struct ms_rgb ink_rgb,
			   int target_size);

/*
 * ms_icon_output_dir - 获取并创建 ~/.local/share/icons/material-shell 路径
 * @buf: 接收目录路径缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 截断；-EIO 创建失败。
 * 线程安全: 否。
 */
int ms_icon_output_dir(char *buf, size_t cap);

/*
 * ms_icon_scan_apps - 动态查询当前图标皮肤并扫描全部系统菜单可启动应用
 * @list: 输出应用列表（先清空再填充），非 NULL
 *
 * 等价于 ms_icon_scan_apps_ex(list, NULL)。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 否。
 */
int ms_icon_scan_apps(struct ms_app_icon_list *list);

/*
 * ms_icon_scan_apps_ex - 动态扫描当前图标皮肤目录与全部应用菜单
 * @list:      输出应用列表（先清空再填充），非 NULL
 * @theme_out: 可选输出本次查询到的活跃图标皮肤与目录统计，可为 NULL
 *
 * 不硬编码图标路径：自动查询当前用户图标皮肤及其 index.theme 继承链，
 * 在 XDG 图标根目录递归发现图标目录并建立哈希索引；随后遍历 XDG 全部
 * applications 目录，若 .desktop Icon= 为绝对路径则直接使用该文件，
 * 否则在动态索引中按当前皮肤优先级匹配。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是（针对不同 @list 实例可安全调用）。
 */
int ms_icon_scan_apps_ex(struct ms_app_icon_list *list,
			 struct ms_icon_theme_info *theme_out);

/*
 * ms_icon_apply_desktop - 将生成的圆形图标安全应用到用户 .desktop 文件
 * @entry: 目标应用条目（需已生成 out_path），非 NULL
 *
 * 首次应用前将原 Icon= 值备份至 ~/.config/material-shell/icon-backups.ini，
 * 再将修改后的 .desktop 写入 ~/.local/share/applications/<desktop_id>。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 成品图标不存在；-EIO 写盘失败。
 * 线程安全: 否。
 */
int ms_icon_apply_desktop(struct ms_app_icon_entry *entry);

/*
 * ms_icon_restore_desktop - 从备份还原应用的原始图标配置
 * @entry: 目标应用条目，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 无备份记录；-EIO 写盘失败。
 * 线程安全: 否。
 */
int ms_icon_restore_desktop(struct ms_app_icon_entry *entry);

/*
 * ms_icon_is_cached - 判断目标圆形图标是否已存在、尺寸一致且新于源文件
 * @entry:       应用图标条目（含 icon_path 与 out_path），非 NULL
 * @target_size: 期望输出尺寸（<= 0 时默认 480）
 *
 * 返回值: true 可直接复用缓存跳过重新渲染；false 需要重新生成。
 * 线程安全: 是（仅执行只读 stat 与 PNG 头部尺寸探测）。
 */
bool ms_icon_is_cached(const struct ms_app_icon_entry *entry, int target_size);

/*
 * ms_icon_auto_process_entry - 自动查验并生成单个应用的 480x480 圆形图标
 * @entry: 待处理的应用图标条目（原地更新分析结果与生成状态），非 NULL
 * @cfg:   当前配置快照（输出尺寸与底盘策略），非 NULL
 * @pal:   当前 Material 3 动态色板快照，非 NULL
 * @force: true 强制重新渲染；false 若已缓存且未过期则跳过渲染
 *
 * 自动执行三分支像素形态判定并调用 4x SSAA 渲染引擎原子写入 out_path。
 *
 * 返回值: 0 成功；负 errno 表示分析或渲染失败。
 * 线程安全: 是（针对互不重叠的 @entry 元素可多线程并行调用）。
 */
int ms_icon_auto_process_entry(struct ms_app_icon_entry *entry,
			       const struct ms_config *cfg,
			       const struct ms_palette *pal,
			       bool force);

/*
 * ms_icon_batch_apply_all - 将列表中所有已生成圆形图标一键应用到系统菜单
 * @list:        已扫描并生成图标的应用列表，非 NULL
 * @applied_out: 可选输出实际新应用成功的数量，可为 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 否（写入用户 .desktop 与备份索引）。
 */
int ms_icon_batch_apply_all(struct ms_app_icon_list *list, int *applied_out);

/*
 * ms_icon_batch_restore_all - 一键将所有已替换图标的应用还原为原始图标
 * @list:         已扫描应用列表，非 NULL
 * @restored_out: 可选输出实际还原成功的数量，可为 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 否。
 */
int ms_icon_batch_restore_all(struct ms_app_icon_list *list, int *restored_out);

#endif /* MATERIAL_SHELL_ICONS_H */
