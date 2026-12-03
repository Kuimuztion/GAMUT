/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_DEFAULT_APPS_H
#define MATERIAL_SHELL_DEFAULT_APPS_H

#include <stdbool.h>
#include <stddef.h>

#include "config.h"
#include "icons.h"

/*
 * enum ms_defapp_cat - 系统默认应用分类枚举
 * @MS_DEFAPP_BROWSER:      默认网页浏览器
 * @MS_DEFAPP_EDITOR:       默认纯文本与代码编辑器
 * @MS_DEFAPP_IMAGE:        默认图像查看器
 * @MS_DEFAPP_VIDEO:        默认视频播放器/查看器
 * @MS_DEFAPP_AUDIO:        默认音频播放器/查看器
 * @MS_DEFAPP_DOCUMENT:     默认文档查看器（PDF、Word、ODT、EPUB 等）
 * @MS_DEFAPP_FILE_MANAGER: 默认文件管理器
 * @MS_DEFAPP_COUNT:        分类总数哨兵值
 */
enum ms_defapp_cat {
	MS_DEFAPP_BROWSER	= 0,
	MS_DEFAPP_EDITOR	= 1,
	MS_DEFAPP_IMAGE		= 2,
	MS_DEFAPP_VIDEO		= 3,
	MS_DEFAPP_AUDIO		= 4,
	MS_DEFAPP_DOCUMENT	= 5,
	MS_DEFAPP_FILE_MANAGER	= 6,
	MS_DEFAPP_COUNT		= 7,
};

/*
 * struct ms_defapp_meta - 默认应用分类静态展示与图标元信息
 * @cat:           分类枚举值
 * @key:           稳定英文标识（用于自定义 desktop 文件命名）
 * @title:         界面主标题（中文）
 * @subtitle:      界面副标题说明（中文）
 * @micon:         Material Icons Round 图标连字名
 * @fallback_icon: 应用缺省时回退的系统图标主题名
 */
struct ms_defapp_meta {
	enum ms_defapp_cat	cat;
	const char		*key;
	const char		*title;
	const char		*subtitle;
	const char		*micon;
	const char		*fallback_icon;
};

/*
 * struct ms_defapp_entry - 单个可选默认应用条目
 * @desktop_id: 对应 .desktop 文件 ID（如 "google-chrome.desktop"）
 * @name:       应用显示名称（UTF-8）
 * @icon_str:   GIcon 序列化串（图标主题名或绝对文件路径，可为空）
 * @exec_path:  应用可执行文件路径或命令行（用于去重与展示提示）
 * @is_custom:  是否为通过「其他」选择的自定义启动文件条目
 */
struct ms_defapp_entry {
	char	desktop_id[MS_ICON_ID_MAX];
	char	name[MS_ICON_NAME_MAX];
	char	icon_str[MS_PATH_MAX];
	char	exec_path[MS_PATH_MAX];
	bool	is_custom;
};

/*
 * struct ms_defapp_list - 某分类下检测到的可选默认应用列表（配对 init/destroy）
 * @items:      动态分配的候选条目数组，由本结构持有所有权
 * @count:      有效条目数量；不变量: count <= cap
 * @cap:        数组已分配容量
 * @active_idx: 当前系统默认应用在 items 中的下标，未匹配时为 -1
 */
struct ms_defapp_list {
	struct ms_defapp_entry	*items;
	size_t			count;
	size_t			cap;
	int			active_idx;
};

/*
 * ms_defapp_meta_get - 获取指定默认应用分类的只读元信息
 * @cat: 分类枚举值
 *
 * 返回值: 静态只读元数据指针；参数越界时返回 NULL。
 * 线程安全: 是。
 */
const struct ms_defapp_meta *ms_defapp_meta_get(enum ms_defapp_cat cat);

/*
 * ms_defapp_list_init - 初始化空的默认应用候选列表
 * @list: 待初始化列表，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_defapp_list_init(struct ms_defapp_list *list);

/*
 * ms_defapp_list_destroy - 释放默认应用候选列表内部分配的内存
 * @list: 待销毁列表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（需独占访问）。
 */
void ms_defapp_list_destroy(struct ms_defapp_list *list);

/*
 * ms_defapp_scan - 自动探测系统已安装的对应分类应用及当前默认项
 * @cat:  目标分类枚举值
 * @list: 输出列表（调用前自动清空重置），非 NULL
 *
 * 依据 XDG 桌面分类与直接声明的 MIME 类型筛选合法应用，自动折叠
 * NoDisplay 辅助项（如 okularApplication_pdf -> org.kde.okular），
 * 并确保当前生效默认应用与通过「其他」绑定的自定义应用始终可见。
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 否（调用 GIO 桌面应用注册表）。
 */
int ms_defapp_scan(enum ms_defapp_cat cat, struct ms_defapp_list *list);

/*
 * ms_defapp_scan_all - 单次遍历系统应用并批量探测全部 7 类默认应用
 * @lists: 长度为 MS_DEFAPP_COUNT 的输出列表数组，非 NULL
 *
 * 相比逐类调用 7 次 ms_defapp_scan，仅调用 1 次 g_app_info_get_all()、
 * 读取 1 次 mimeapps.list 与遍历 1 次用户目录，大幅缩短扫描耗时。
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 否（需独占访问输出数组，可在单一后台工作线程调用）。
 */
int ms_defapp_scan_all(struct ms_defapp_list lists[MS_DEFAPP_COUNT]);

/*
 * ms_defapp_set - 将指定 desktop ID 设为某分类的系统默认应用
 * @cat:        目标分类枚举值
 * @desktop_id: 目标应用 desktop ID（如 "org.kde.dolphin.desktop"），非 NULL
 *
 * 写入 ~/.config/mimeapps.list 覆盖该分类全部对应 MIME 类型；
 * 当 cat == MS_DEFAPP_FILE_MANAGER 时同步更新 FileManager1 D-Bus 服务
 * 与 ~/.config/xdg-desktop-portal/niri-portals.conf 的 FileChooser 项。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 应用不存在；-EIO 写入失败。
 * 线程安全: 否（修改用户 XDG 配置文件）。
 */
int ms_defapp_set(enum ms_defapp_cat cat, const char *desktop_id);

/*
 * ms_defapp_set_from_file - 将用户选中的任意文件绑定并设为默认应用
 * @cat:       目标分类枚举值
 * @file_path: 用户通过文件管理器选中的可执行文件、脚本或 .desktop 路径，非 NULL
 * @out_id:    可选输出实际生效的 desktop ID 缓冲区，可为 NULL
 * @out_cap:   out_id 缓冲区容量（字节）
 *
 * 若 file_path 为 .desktop 文件则优先直接注册或导入用户应用目录；
 * 若为普通可执行文件/AppImage/脚本，先尝试匹配已有直启 .desktop，
 * 否则在 ~/.local/share/applications/ 下生成自定义启动器并绑定默认。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 文件不存在；-EIO 写入失败。
 * 线程安全: 否（文件 I/O 与 XDG 配置修改）。
 */
int ms_defapp_set_from_file(enum ms_defapp_cat cat, const char *file_path,
			    char *out_id, size_t out_cap);

/*
 * ms_defapp_fm_is_kde - 判断当前系统默认文件管理器是否为 KDE/Dolphin
 *
 * 用于「其他」选项打开文件选择器时优先联动 KDE FileChooser 门户。
 *
 * 返回值: true 表示当前默认文件管理器属于 Dolphin/KDE；false 表示其他。
 * 线程安全: 否（查询 GIO MIME 默认值）。
 */
bool ms_defapp_fm_is_kde(void);

/*
 * ms_defapp_fm_name - 获取当前系统默认文件管理器的显示名称
 * @buf: 接收名称的缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 未设置默认文件管理器。
 * 线程安全: 否。
 */
int ms_defapp_fm_name(char *buf, size_t cap);

#endif /* MATERIAL_SHELL_DEFAULT_APPS_H */
