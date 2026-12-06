/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WALL_LIB_H
#define MATERIAL_SHELL_WALL_LIB_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "config.h"
#include "palette.h"

#define MS_WE_APP_ID		"431960"	/* Wallpaper Engine Steam ID */
#define MS_WALL_TITLE_MAX	256		/* 动态壁纸标题最大字节数 */
#define MS_WALL_ID_MAX		128		/* 创意工坊条目 ID 最大字节数 */

/*
 * enum ms_live_wall_type - Steam Wallpaper Engine 动态壁纸类别
 * @MS_LIVE_UNKNOWN: 未知或不支持类型
 * @MS_LIVE_VIDEO:   视频壁纸（MP4 / WebM / MKV 等）
 * @MS_LIVE_SCENE:   场景壁纸（scene.pkg / scene.json + 着色器特效与粒子）
 * @MS_LIVE_WEB:     网页壁纸（回退显示静态封面）
 */
enum ms_live_wall_type {
	MS_LIVE_UNKNOWN	= 0,
	MS_LIVE_VIDEO	= 1,
	MS_LIVE_SCENE	= 2,
	MS_LIVE_WEB	= 3,
};

/*
 * struct ms_static_wall_list - 静态壁纸递归扫描结果（值所有权归列表）
 * @paths: 动态分配的绝对路径字符串数组，可为 NULL（当 count == 0）
 * @count: 有效路径数量；不变量: count <= cap
 * @cap:   数组已分配容量（槽位数）
 *
 * 生命周期：成对调用 ms_static_wall_list_init / ms_static_wall_list_destroy。
 */
struct ms_static_wall_list {
	char	**paths;
	size_t	count;
	size_t	cap;
};

/*
 * struct ms_live_wall_item - 单条 Steam Wallpaper Engine 动态壁纸元数据
 * @id:               创意工坊目录名（UTF-8）
 * @title:            project.json 中的展示标题（缺失时回退 id）
 * @dir:              该壁纸项目目录的绝对路径
 * @preview:          静态封面图片绝对路径（preview.jpg/png/gif 等）
 * @media:            主媒体绝对路径（视频文件或 scene.pkg / scene.json）
 * @type:             壁纸类型（enum ms_live_wall_type）
 * @has_scheme_color: project.json 中是否解析出 schemecolor
 * @scheme_color:     project.json 提供的参考主色（作为静态取色回退）
 */
struct ms_live_wall_item {
	char			id[MS_WALL_ID_MAX];
	char			title[MS_WALL_TITLE_MAX];
	char			dir[MS_PATH_MAX];
	char			preview[MS_PATH_MAX];
	char			media[MS_PATH_MAX];
	enum ms_live_wall_type	type;
	bool			has_scheme_color;
	struct ms_rgb		scheme_color;
};

/*
 * struct ms_live_wall_list - 动态壁纸库扫描列表
 * @items:   动态分配的壁纸条目数组，可为 NULL（当 count == 0）
 * @count:   有效条目数；不变量: count <= cap
 * @cap:     数组已分配容量
 * @dir_sig: 基于条目 ID 与修改时间计算的 64 位目录指纹，用于增量变更检测
 *
 * 生命周期：成对调用 ms_live_wall_list_init / ms_live_wall_list_destroy。
 */
struct ms_live_wall_list {
	struct ms_live_wall_item	*items;
	size_t				count;
	size_t				cap;
	uint64_t			dir_sig;
};

/*
 * ms_wall_static_root - 解析当前用户的 ~/Pictures/Wallpapers 绝对路径
 * @buf: 接收目录路径的缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 运行时通过 g_get_home_dir() 拼接，绝不硬编码任何用户名或主目录。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径截断。
 * 线程安全: 是。
 */
int ms_wall_static_root(char *buf, size_t cap);

/*
 * ms_static_wall_list_init - 初始化空的静态壁纸列表
 * @list: 目标列表，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_static_wall_list_init(struct ms_static_wall_list *list);

/*
 * ms_static_wall_list_destroy - 释放静态壁纸列表占用的全部内存
 * @list: 目标列表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须由拥有者调用）。
 */
void ms_static_wall_list_destroy(struct ms_static_wall_list *list);

/*
 * ms_wall_scan_static_dir - 递归扫描指定目录及所有子目录中的全部壁纸图片
 * @root_dir: 根目录绝对路径，非 NULL
 * @out:      输出列表（函数内自动重置既有内容），非 NULL
 *
 * 深度上限 16 且通过 (st_dev, st_ino) 防止符号链接循环，不限制图片总数，
 * 结果按路径不区分大小写稳定排序。
 *
 * 返回值: 0 成功（目录不存在时返回空列表且 ret = 0）；-EINVAL 参数非法；
 *         -ENOMEM 内存不足。
 * 线程安全: 是（无共享可变状态）。
 */
int ms_wall_scan_static_dir(const char *root_dir,
			    struct ms_static_wall_list *out);

/*
 * ms_wall_scan_static - 递归扫描 ~/Pictures/Wallpapers 及全部子目录的图片
 * @out: 输出列表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_wall_scan_static(struct ms_static_wall_list *out);

/*
 * ms_wall_static_dir_for_cfg - 解析当前生效的静态壁纸根目录
 * @cfg: 当前用户配置，可为 NULL（为 NULL 或未配置时回退默认目录）
 * @buf: 接收目录绝对路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 若配置中记录的 static_wall_dir 非空且为有效目录则优先使用，否则自动回退
 * ~/Pictures/Wallpapers，绝不硬编码特定用户路径。
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_wall_static_dir_for_cfg(const struct ms_config *cfg,
			       char *buf, size_t cap);

/*
 * ms_wall_scan_static_cfg - 按配置中的静态壁纸目录递归扫描全部壁纸图片
 * @cfg: 当前用户配置，可为 NULL
 * @out: 输出列表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_wall_scan_static_cfg(const struct ms_config *cfg,
			    struct ms_static_wall_list *out);

/*
 * ms_live_wall_list_init - 初始化空的动态壁纸列表
 * @list: 目标列表，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_live_wall_list_init(struct ms_live_wall_list *list);

/*
 * ms_live_wall_list_destroy - 释放动态壁纸列表占用的全部内存
 * @list: 目标列表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_live_wall_list_destroy(struct ms_live_wall_list *list);

/*
 * ms_wall_parse_steam_vdf - 解析 Steam libraryfolders.vdf 中的全部库路径
 * @vdf_path:  libraryfolders.vdf 文件路径，非 NULL
 * @lib_paths: 追加解析结果的 GPtrArray（元素为 g_free 管理的字符串），非 NULL
 *
 * 支持新版 "path" 键值与旧版数字键路径，自动反转义双反斜杠并去重。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 文件不可读。
 * 线程安全: 是。
 */
int ms_wall_parse_steam_vdf(const char *vdf_path, GPtrArray *lib_paths);

/*
 * ms_wall_detect_steam_we - 快速自动检测 Steam Wallpaper Engine 创意工坊路径
 * @workshop_buf: 接收 workshop/content/431960 路径的缓冲区，非 NULL
 * @workshop_cap: @workshop_buf 容量（字节）
 * @assets_buf:   可选，接收 common/wallpaper_engine/assets 路径（可为 NULL）
 * @assets_cap:   @assets_buf 容量（字节）
 *
 * 按常规 Steam 安装位点（含 XDG/原生/Flatpak/Snap 及 STEAM_DIR 环境变量）
 * 与 libraryfolders.vdf 快速定向探测，不做全盘遍历。
 *
 * 返回值: 0 检测到有效创意工坊目录；-ENOENT 未找到；-EINVAL 参数非法；
 *         -ENAMETOOLONG 路径截断。
 * 线程安全: 是。
 */
int ms_wall_detect_steam_we(char *workshop_buf, size_t workshop_cap,
			    char *assets_buf, size_t assets_cap);

/*
 * ms_wall_ensure_steam_we - 优先复用已缓存的 Steam 路径，仅在缺失时检测一次
 * @cfg:          用户配置（首次检测成功后回写 steam_we_dir/steam_we_assets）
 * @detected_now: 可选输出，true 表示本次刚执行了路径自动检测并更新配置
 *
 * 若 cfg->steam_we_dir 已存在且磁盘目录仍有效，则直接复用不再探测 Steam。
 *
 * 返回值: 0 路径可用；-ENOENT 未检测到；-EINVAL 参数非法。
 * 线程安全: 否（写入 @cfg）。
 */
int ms_wall_ensure_steam_we(struct ms_config *cfg, bool *detected_now);

/*
 * ms_wall_load_live_item - 从单个创意工坊项目目录加载动态壁纸元数据
 * @item_dir: 创意工坊条目目录（包含 project.json），非 NULL
 * @out:      输出元数据结构体，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 缺少 project.json 或媒体文件；
 *         -EIO JSON 解析失败。
 * 线程安全: 是。
 */
int ms_wall_load_live_item(const char *item_dir,
			   struct ms_live_wall_item *out);

/*
 * ms_wall_scan_live_dir - 扫描 Steam 431960 创意工坊目录中的全部动态壁纸
 * @workshop_dir: workshop/content/431960 目录路径，非 NULL
 * @out:          输出列表（自动清空原有内容并计算 dir_sig），非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 目录不存在；-ENOMEM 内存不足。
 * 线程安全: 是。
 */
int ms_wall_scan_live_dir(const char *workshop_dir,
			  struct ms_live_wall_list *out);

/*
 * ms_wall_sample_live_palette - 为动态壁纸执行单次静态 Material 3 种子取色
 * @item:      动态壁纸元数据，非 NULL
 * @seeds_out: 输出 3 个 Material 3 种子色，非 NULL
 * @luma_out:  可选输出封面亮度 [0.0, 1.0]，可为 NULL
 *
 * 仅在切换壁纸时从静态封面（preview）采样一次，不随播放帧动态跳变；
 * 若封面为纯灰或不可解码，则回退使用 project.json 中的 schemecolor。
 *
 * 返回值: 0 采样成功；-EINVAL 参数非法；-ENODATA 无法提取有效种子色。
 * 线程安全: 是。
 */
int ms_wall_sample_live_palette(const struct ms_live_wall_item *item,
				struct ms_rgb seeds_out[MS_SEED_COUNT],
				double *luma_out);

/*
 * ms_wall_pick_random_idx - 从候选中均匀随机选取不同于当前项的索引
 * @count:   候选总数
 * @cur_idx: 当前生效索引（无当前项时传 -1）
 *
 * 返回值: [0, count) 内的合法索引；当 count == 0 时返回 -1。
 * 线程安全: 是（基于 GLib 线程安全随机数生成器）。
 */
ssize_t ms_wall_pick_random_idx(size_t count, ssize_t cur_idx);

/*
 * ms_wall_rotate_minutes_valid - 将轮换间隔规整至合法下拉选项（分钟）
 * @mins: 输入分钟数
 *
 * 合法集合为 {2, 6, 10, 20, 30}，非法值统一回退默认 10 分钟。
 *
 * 返回值: 合法的分钟数。
 * 线程安全: 是。
 */
int ms_wall_rotate_minutes_valid(int mins);

/*
 * ms_wall_display_path - 将主目录前缀折叠为 ~ 以便界面展示
 * @path: 原始绝对路径，非 NULL
 * @buf:  输出缓冲区，非 NULL
 * @cap:  缓冲区容量（字节）
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_wall_display_path(const char *path, char *buf, size_t cap);

/*
 * ms_wall_daemon_sock_path - 获取自研动态壁纸守护进程本地 Unix 套接字路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径截断。
 * 线程安全: 是。
 */
int ms_wall_daemon_sock_path(char *buf, size_t cap);

/*
 * ms_wall_daemon_pid_path - 获取自研动态壁纸守护进程 PID 文件路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 目录创建失败；-ENAMETOOLONG 截断。
 * 线程安全: 否。
 */
int ms_wall_daemon_pid_path(char *buf, size_t cap);

/*
 * ms_wall_daemon_is_running - 检测内置动态壁纸渲染守护是否存活
 *
 * 返回值: true 正在运行；false 未运行。
 * 线程安全: 是。
 */
bool ms_wall_daemon_is_running(void);

/*
 * ms_wall_stop_session_swaybg - 停止当前 Wayland/Niri 会话中的旧 swaybg
 *
 * 仅向同 UID 且同 NIRI_SOCKET/WAYLAND_DISPLAY 的 swaybg 发送 SIGTERM，
 * 防止静态壁纸进程与自研动态壁纸层重叠竞争。
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_wall_stop_session_swaybg(void);

/*
 * ms_wall_daemon_apply_live - 启动或零闪烁热切换自研动态壁纸守护
 * @cfg: 当前配置（含 live_wallpaper 目录），非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 目录缺失；-EIO 拉起失败。
 * 线程安全: 否。
 */
int ms_wall_daemon_apply_live(const struct ms_config *cfg);

/*
 * ms_wall_daemon_stop - 优雅停止自研动态壁纸守护进程并释放 GPU 资源
 *
 * 返回值: 0 成功。
 * 线程安全: 否。
 */
int ms_wall_daemon_stop(void);

/*
 * ms_wall_rotate_once - 按当前壁纸模式随机切换一张不同壁纸并同步配色
 * @cfg:           输入输出配置（原地更新选中壁纸、种子色与亮度），非 NULL
 * @pal:           输出重新生成的 Material 3 色板，非 NULL
 * @apply_desktop: true 时同步保存配置、部署并切换桌面壁纸与重载顶栏
 *
 * 静态模式下从 ~/Pictures/Wallpapers（含全部子目录）随机抽取；
 * 动态模式下从已检测的 Steam Wallpaper Engine 库随机抽取并执行单次静态取色。
 *
 * 返回值: 0 切换成功；-ENOENT 无可用壁纸；-EINVAL 参数非法。
 * 线程安全: 否。
 */
int ms_wall_rotate_once(struct ms_config *cfg, struct ms_palette *pal,
			bool apply_desktop);

#endif /* MATERIAL_SHELL_WALL_LIB_H */
