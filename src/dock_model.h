/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_DOCK_MODEL_H
#define MATERIAL_SHELL_DOCK_MODEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MS_DOCK_ID_MAX		96	/* 窗口 ID 缓冲区上限 */
#define MS_DOCK_APP_MAX		160	/* 应用 app_id 缓冲区上限 */
#define MS_DOCK_TITLE_MAX	256	/* 窗口标题缓冲区上限 */
#define MS_DOCK_KEY_MAX		168	/* 规范化分组键缓冲区上限 */
#define MS_DOCK_ORDER_MAX	512	/* 自定义顺序持久化最大条目数 */

/*
 * struct ms_dock_win - 桌面单个已打开窗口的轻量快照
 * @id:      合成器或窗口管理器分配的唯一窗口标识
 * @app_id:  应用标识（Wayland app_id 或 X11/KWin 窗口类名）
 * @title:   窗口当前标题文本
 * @focused: true 表示该窗口当前处于活动聚焦状态
 */
struct ms_dock_win {
	char	id[MS_DOCK_ID_MAX];
	char	app_id[MS_DOCK_APP_MAX];
	char	title[MS_DOCK_TITLE_MAX];
	bool	focused;
};

/*
 * struct ms_dock_group - 聚合后的单个任务栏应用卡片数据
 * @key:         规范化小写分组键（用于排序持久化与同应用归并）
 * @app_id:      代表性应用标识（用于图标查找与菜单标题展示）
 * @title:       代表性窗口标题（优先取当前聚焦窗口标题，否则首窗口）
 * @wins:        属于该应用组的全部窗口动态数组（按窗口 ID 稳定排序）
 * @count:       该应用当前打开的窗口总数
 * @focused_idx: 当前聚焦窗口在 wins 中的下标，无聚焦窗口时为 -1
 * @focused:     true 表示该应用组中至少有一个窗口处于聚焦状态
 */
struct ms_dock_group {
	char			key[MS_DOCK_KEY_MAX];
	char			app_id[MS_DOCK_APP_MAX];
	char			title[MS_DOCK_TITLE_MAX];
	struct ms_dock_win	*wins;
	size_t			count;
	int			focused_idx;
	bool			focused;
};

/*
 * struct ms_dock_group_list - 任务栏当前应渲染的应用卡片有序集合
 * @items: 应用分组动态数组，所有权归本结构体所有
 * @count: 应用分组数量
 */
struct ms_dock_group_list {
	struct ms_dock_group	*items;
	size_t			count;
};

/*
 * struct ms_dock_order - 用户自定义任务栏图标排序表
 * @keys:  规范化分组键字符串指针数组（每个元素均为堆分配）
 * @count: 当前已记录的分组键数量
 * @cap:   当前指针数组容量
 */
struct ms_dock_order {
	char	**keys;
	size_t	count;
	size_t	cap;
};

/*
 * ms_dock_group_key - 为单个窗口生成规范化应用分组键
 * @w:   源窗口快照，非 NULL
 * @out: 接收分组键的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 将非空 app_id 去除首尾空白并转为 ASCII 小写，保证同应用多实例
 * （如多个独立进程 kitty）归入同一卡片，而共享 xwayland-satellite
 * 的不同 XWayland 应用保持独立。若 app_id 为空则回退至 "win:<id>"。
 *
 * 返回值: 无。
 * 线程安全: 是（仅读写传入参数）。
 */
void ms_dock_group_key(const struct ms_dock_win *w, char *out, size_t cap);

/*
 * ms_dock_group_list_init - 初始化空的应用分组列表
 * @list: 目标列表结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dock_group_list_init(struct ms_dock_group_list *list);

/*
 * ms_dock_group_list_destroy - 释放分组列表及其内部所有窗口数组
 * @list: 目标列表结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dock_group_list_destroy(struct ms_dock_group_list *list);

/*
 * ms_dock_build_groups - 将扁平窗口列表按同应用聚合并依用户顺序排列
 * @wins:   输入窗口快照数组（n_wins 为 0 时可为 NULL）
 * @n_wins: 输入窗口数量
 * @order:  用户自定义顺序表（可为 NULL，表示按发现顺序排列）
 * @out:    输出分组列表（函数会先清空旧内容再填充），非 NULL
 *
 * 组内窗口按数字窗口 ID 升序稳定排列，避免焦点切换导致右键菜单会话跳动；
 * 组间按 order 中下标升序排列，未收录的新应用顺延排在末尾。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是（仅操作传入对象）。
 */
int ms_dock_build_groups(const struct ms_dock_win *wins, size_t n_wins,
			 const struct ms_dock_order *order,
			 struct ms_dock_group_list *out);

/*
 * ms_dock_group_show_badge - 判断应用卡片右上角是否应显示窗口数量角标
 * @grp: 应用分组指针，可为 NULL
 *
 * 规则：仅当同应用打开 2 个及以上窗口时显示数字角标，单窗口不显示。
 *
 * 返回值: true 表示需要显示数字角标，false 表示不显示。
 * 线程安全: 是。
 */
bool ms_dock_group_show_badge(const struct ms_dock_group *grp);

/*
 * ms_dock_group_pick_focus_id - 计算左键点击应用卡片时应激活的窗口 ID
 * @grp:     目标应用分组，可为 NULL
 * @last_id: 该应用组最近一次激活的窗口 ID（未知可传 NULL）
 *
 * 若仅 1 个窗口直接返回该窗口；若多窗口且组内已有聚焦窗口则循环切换至
 * 下一个窗口；若组内当前未聚焦则优先恢复 last_id，否则激活首窗口。
 *
 * 返回值: 指向 grp 内部窗口 ID 的只读指针，无窗口时返回 NULL。
 * 线程安全: 是。
 */
const char *ms_dock_group_pick_focus_id(const struct ms_dock_group *grp,
					const char *last_id);

/*
 * ms_dock_group_pick_close_id - 计算右键菜单「关闭此窗口」的目标窗口 ID
 * @grp:     目标应用分组，可为 NULL
 * @last_id: 该应用组最近一次激活的窗口 ID（未知可传 NULL）
 *
 * 优先关闭当前处于聚焦状态的窗口，否则关闭最近活跃窗口或首窗口。
 *
 * 返回值: 指向 grp 内部窗口 ID 的只读指针，无窗口时返回 NULL。
 * 线程安全: 是。
 */
const char *ms_dock_group_pick_close_id(const struct ms_dock_group *grp,
					const char *last_id);

/*
 * ms_dock_groups_visual_sig - 计算影响任务栏卡片外观的 64 位视觉签名
 * @groups: 分组列表，非 NULL
 *
 * 仅哈希顺序、分组键、窗口计数与聚焦态；纯窗口标题变更不触发 DOM 重建，
 * 既避免界面抖动，又能在右键打开菜单时直接展示最新会话标题。
 *
 * 返回值: 64 位 FNV-1a 哈希签名。
 * 线程安全: 是。
 */
uint64_t ms_dock_groups_visual_sig(const struct ms_dock_group_list *groups);

/*
 * ms_dock_order_init - 初始化空的自定义排序表
 * @ord: 目标排序表结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dock_order_init(struct ms_dock_order *ord);

/*
 * ms_dock_order_destroy - 释放排序表持有的全部内存
 * @ord: 目标排序表结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dock_order_destroy(struct ms_dock_order *ord);

/*
 * ms_dock_order_index - 查询指定分组键在排序表中的下标
 * @ord: 排序表指针，可为 NULL
 * @key: 分组键字符串，可为 NULL
 *
 * 返回值: 非负下标表示找到，-1 表示不存在或参数非法。
 * 线程安全: 是。
 */
int ms_dock_order_index(const struct ms_dock_order *ord, const char *key);

/*
 * ms_dock_order_sync - 将当前运行但未登记的新应用分组键追加至排序表末尾
 * @ord:    目标排序表，非 NULL
 * @groups: 当前已构建的应用分组列表，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是。
 */
int ms_dock_order_sync(struct ms_dock_order *ord,
		       const struct ms_dock_group_list *groups);

/*
 * ms_dock_order_move - 将源应用分组移动至目标应用分组所在位置
 * @ord:     目标排序表，非 NULL
 * @src_key: 被拖动的应用分组键，非 NULL
 * @dst_key: 目标槽位的应用分组键，非 NULL
 *
 * 返回值: true 表示顺序发生实际变化，false 表示无需移动或键不存在。
 * 线程安全: 是。
 */
bool ms_dock_order_move(struct ms_dock_order *ord, const char *src_key,
			const char *dst_key);

/*
 * ms_dock_order_apply_visible - 按当前可见图标的新顺序原地重排对应槽位
 * @ord:   目标排序表，非 NULL
 * @keys:  当前可见应用的新视觉顺序键数组，非 NULL
 * @count: 可见应用数量
 *
 * 仅重排可见键在排序表中占据的槽位，保留已关闭应用的原有相对位置。
 *
 * 返回值: true 表示顺序发生变化，false 表示顺序不变或参数非法。
 * 线程安全: 是。
 */
bool ms_dock_order_apply_visible(struct ms_dock_order *ord,
				 const char *const *keys, size_t count);

/*
 * ms_dock_order_load_from - 从指定纯文本文件加载自定义排序表
 * @path: 排序文件路径（每行一个分组键），非 NULL
 * @ord:  目标排序表（会先清空），非 NULL
 *
 * 文件不存在时返回 0 并保持空表，不视作错误。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足；-EIO 读取异常。
 * 线程安全: 否（文件 I/O）。
 */
int ms_dock_order_load_from(const char *path, struct ms_dock_order *ord);

/*
 * ms_dock_order_save_to - 将自定义排序表原子写入指定纯文本文件
 * @path: 目标文件路径，非 NULL
 * @ord:  待保存的排序表，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 写入失败。
 * 线程安全: 否（文件 I/O）。
 */
int ms_dock_order_save_to(const char *path, const struct ms_dock_order *ord);

/*
 * ms_dock_order_load - 从 ~/.config/material-shell/dock-order.txt 加载排序
 * @ord: 目标排序表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_dock_order_load(struct ms_dock_order *ord);

/*
 * ms_dock_order_save - 将排序表保存至 ~/.config/material-shell/dock-order.txt
 * @ord: 待保存排序表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_dock_order_save(const struct ms_dock_order *ord);

/*
 * ms_dock_calc_drag_slot - 依据各图标槽位中心与滞后阈值计算拖动目标槽位
 * @mids:     各槽位水平中心坐标数组（升序），非 NULL
 * @count:    槽位总数
 * @cur_slot: 被拖动图标当前所处槽位下标
 * @cur_x:    指针当前在图标行坐标系下的水平位置
 *
 * 引入 4px 边界滞后死区，避免指针停在两图标交界处时反复抖动换位。
 *
 * 返回值: 新的合法目标槽位下标（0 .. count-1）。
 * 线程安全: 是。
 */
int ms_dock_calc_drag_slot(const double *mids, size_t count,
			   int cur_slot, double cur_x);

/*
 * ms_dock_clamp_drag_x - 将被拖动图标的水平位置严格限制在任务栏边缘线内
 * @raw_x: 依据指针位移计算出的原始左边缘坐标
 * @min_x: 任务栏最左侧允许坐标（通常为首槽位左边缘 0.0）
 * @max_x: 任务栏最右侧允许坐标（通常为末槽位左边缘）
 *
 * 无论鼠标拖出任务栏多远，图标左/右边界绝不越出 [min_x, max_x] 范围。
 * 若 min_x > max_x（如仅单图标），直接返回 min_x。
 *
 * 返回值: 钳位后的合法水平坐标。
 * 线程安全: 是。
 */
double ms_dock_clamp_drag_x(double raw_x, double min_x, double max_x);

/*
 * ms_dock_anim_step - 帧率无关的指数平滑插值单步推进
 * @cur:      当前动画数值（像素偏移或缩放倍率）
 * @target:   目标静止数值
 * @dt_sec:   本帧间隔时长（秒，内部自动钳位至 [0, 0.05] 防卡顿过冲）
 * @rate:     指数衰减速率（1/s，越大响应越快，典型值 16..42）
 * @snap_eps: 收敛吸附阈值（与目标差值不超过该值时精确落定至 target）
 *
 * 返回值: 推进后的本帧动画数值。
 * 线程安全: 是。
 */
double ms_dock_anim_step(double cur, double target, double dt_sec,
			 double rate, double snap_eps);

/*
 * ms_dock_should_skip_window - 判断桌面窗口是否应从任务栏过滤隐藏
 * @app_id: 应用标识（可为 NULL）
 * @title:  窗口标题（可为 NULL）
 *
 * 过滤空标识且空标题的匿名辅助表面，以及顶栏/任务栏/输入法等壳层组件；
 * 具备有效 app_id 的新开窗口即便标题尚未填充也立即放行展示。
 *
 * 返回值: true 表示跳过不展示，false 表示正常展示。
 * 线程安全: 是。
 */
bool ms_dock_should_skip_window(const char *app_id, const char *title);

/*
 * ms_dock_niri_parse_windows - 解析 Niri 窗口列表 JSON 为窗口快照数组
 * @json:      支持裸数组 [...]、{"Ok":{"Windows":[...]}} 与 WindowsChanged
 * @wins_out:  输出堆分配窗口数组指针（调用方用 free 释放），非 NULL
 * @count_out: 输出有效窗口数量，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是。
 */
int ms_dock_niri_parse_windows(const char *json, struct ms_dock_win **wins_out,
			       size_t *count_out);

/*
 * ms_dock_niri_apply_event - 将单行 Niri EventStream JSON 增量合入窗口表
 * @line:  单行事件 JSON（不含或含尾部换行均可），可为 NULL
 * @wins:  输入/输出窗口数组指针（内部按需 realloc/free），非 NULL
 * @count: 输入/输出窗口数量指针，非 NULL
 *
 * 仅在窗口集合、标题/app_id 或聚焦态发生变化时返回 true，其余合成器事件
 * （如工作区、布局、键盘等）以 O(1) 立即忽略，避免无效重绘。
 *
 * 返回值: true 表示窗口状态已更新，false 表示无关事件或无变化。
 * 线程安全: 是（仅操作传入对象）。
 */
bool ms_dock_niri_apply_event(const char *line, struct ms_dock_win **wins,
			      size_t *count);

#endif /* MATERIAL_SHELL_DOCK_MODEL_H */
