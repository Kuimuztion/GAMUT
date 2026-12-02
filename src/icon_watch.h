/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_ICON_WATCH_H
#define MATERIAL_SHELL_ICON_WATCH_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>

#include "config.h"
#include "icons.h"
#include "palette.h"

/*
 * struct ms_icon_verified_rec - 单个应用的持久化核验锁定记录
 * @verified:    true 表示已完成校验并锁定，后续巡检直接跳过不做重复循环
 * @manual:      true 表示用户在设置中手动调整/还原，后台自动巡检绝不覆盖
 * @applied:     记录时刻该应用是否已写入 ~/.local/share/applications
 * @check_state: 上次查验放行状态（enum ms_icon_check_state）
 * @shape:       缓存的源图标几何形态（用于设置页免解码秒开展示）
 * @recommended: 缓存的自动推荐处理模式
 * @mode:        当前生效的处理模式（含用户手动选择）
 * @inside_pct:  缓存的圆内像素占比（0..100）
 * @corner_pct:  缓存的四角像素占比（0..100）
 * @sig:         源图标 stat + 成品 stat + 输出规格的 64 位 FNV-1a 指纹
 */
struct ms_icon_verified_rec {
	bool				verified;
	bool				manual;
	bool				applied;
	enum ms_icon_check_state	check_state;
	enum ms_icon_shape		shape;
	enum ms_icon_mode		recommended;
	enum ms_icon_mode		mode;
	int				inside_pct;
	int				corner_pct;
	char				sig[32];
};

/*
 * struct ms_icon_verified_store - 持久化核验状态表（icon-verified.ini）
 * @recs:         desktop_id -> struct ms_icon_verified_rec * 映射表
 * @all_verified: 全局「全部核验完成」锁标志；true 且环境未变时免全盘扫描
 * @env_sig:      全部核验完成时的皮肤与应用目录指纹
 * @cfg_sig:      全部核验完成时的输出尺寸与底盘配置指纹
 */
struct ms_icon_verified_store {
	GHashTable	*recs;
	bool		all_verified;
	char		env_sig[256];
	char		cfg_sig[64];
};

/*
 * struct ms_icon_sched_stats - 抢占式图标查验双队列的实时状态快照
 * @priority_pending: 当前待处理的新应用高优队列长度（>0 表示正在抢占常规队列）
 * @normal_pending:   常规巡检队列中尚未查验完成的剩余数量
 * @known_total:      已登记的系统菜单应用总数
 * @verified_total:   已通过核验并锁定跳过的系统应用数
 * @round_done:       本轮已查验完成数量
 * @round_total:      本轮计划查验总数
 * @new_detected:     本次运行期间累计捕获并抢占处理的新应用数
 * @preempting:       当前是否正暂停常规队列、优先处理新出现的应用
 */
struct ms_icon_sched_stats {
	size_t	priority_pending;
	size_t	normal_pending;
	size_t	known_total;
	size_t	verified_total;
	size_t	round_done;
	size_t	round_total;
	int	new_detected;
	bool	preempting;
};

/*
 * struct ms_icon_sched - 线程安全的「新应用抢占 + 常规续传」双队列调度器
 *
 * 规则：
 *   1. 首次同步将未锁定的菜单应用登记至 known_ids 并排入常规队列 normal_q；
 *   2. 后续任意时刻（GFileMonitor 实时或周期巡检）若出现未登记新应用，
 *      立即压入 priority_q，暂停 normal_q 剩余项并优先清空 priority_q；
 *   3. 已在 verified_ids 中锁定的应用跳过常规队列，不做无意义的重复循环。
 */
struct ms_icon_sched {
	GMutex		lock;
	GHashTable	*known_ids;
	GHashTable	*verified_ids;
	GHashTable	*entries_by_id;
	GHashTable	*in_priority;
	GHashTable	*in_normal;
	GQueue		*priority_q;
	GQueue		*normal_q;
	size_t		round_done;
	size_t		round_total;
	int		new_detected;
	bool		initialized;
	bool		force_round;
};

struct ms_icon_watcher;

/*
 * struct ms_icon_watch_event - 监听引擎投递至主线程的状态/进度事件
 * @entry:       刚完成查验的应用条目（若 @has_entry 为 true 则有效）
 * @theme:       最近一次动态查询到的当前用户图标皮肤与目录统计
 * @stats:       双队列调度器快照
 * @has_entry:   true 表示单个图标刚查验结束；false 表示周期扫描或新应用入队通知
 * @is_priority: true 表示该条目来自新应用高优抢占队列
 * @new_apps:    本次扫描新发现的应用数（>0 时提示发生抢占）
 */
struct ms_icon_watch_event {
	struct ms_app_icon_entry	entry;
	struct ms_icon_theme_info	theme;
	struct ms_icon_sched_stats	stats;
	bool				has_entry;
	bool				is_priority;
	int				new_apps;
};

/* 图标监听事件主线程回调函数原型 */
typedef void (*ms_icon_watch_cb)(const struct ms_icon_watch_event *ev,
				 void *user_data);

/*
 * ms_icon_verified_init - 初始化空的持久化图标核验状态表
 * @st: 待初始化状态表，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_icon_verified_init(struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_destroy - 销毁核验状态表并释放内部哈希表
 * @st: 待销毁状态表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（需独占访问）。
 */
void ms_icon_verified_destroy(struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_clear - 清空全部已核验锁定记录并复位全局完成标志
 * @st: 目标状态表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（调用方负责同步）。
 */
void ms_icon_verified_clear(struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_load_from - 从指定 INI 文件加载持久化核验锁定记录
 * @path: 源文件路径，非 NULL
 * @st:   目标状态表（会先清空旧记录），非 NULL
 *
 * 文件不存在时返回 0 并保持空表，不视作错误。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 读取解析失败。
 * 线程安全: 否（文件 I/O）。
 */
int ms_icon_verified_load_from(const char *path,
			       struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_save_to - 将核验锁定记录原子写入指定 INI 文件
 * @path: 目标文件路径（自动建父目录），非 NULL
 * @st:   待保存状态表，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 写盘失败。
 * 线程安全: 否（文件 I/O）。
 */
int ms_icon_verified_save_to(const char *path,
			     const struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_load - 从 ~/.config/material-shell/icon-verified.ini 加载
 * @st: 目标状态表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_icon_verified_load(struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_save - 保存至 ~/.config/material-shell/icon-verified.ini
 * @st: 待保存状态表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_icon_verified_save(const struct ms_icon_verified_store *st);

/*
 * ms_icon_verified_compute_sig - 计算单个应用图标的轻量 stat 核验指纹
 * @e:   应用图标条目（优先取 orig_icon_path 保证应用前后指纹一致），非 NULL
 * @cfg: 当前输出尺寸与底盘配置，非 NULL
 * @pal: 当前动态色板（MS_PLATE_MATERIAL 时纳入哈希），非 NULL
 * @out: 输出十六进制指纹缓冲区，非 NULL
 * @cap: 缓冲区容量（建议 >= 32）
 *
 * 同时兼容源图直通（PASSED_SRC，无成品文件）与成品图（PASSED_OUT/GENERATED）。
 *
 * 返回值: true 计算成功；false 源文件不存在或参数非法。
 * 线程安全: 是（仅执行只读 stat）。
 */
bool ms_icon_verified_compute_sig(const struct ms_app_icon_entry *e,
				  const struct ms_config *cfg,
				  const struct ms_palette *pal,
				  char *out, size_t cap);

/*
 * ms_icon_verified_check_and_hydrate - 检查条目是否已锁定并回填缓存元数据
 * @st:         持久化核验状态表，非 NULL
 * @e:          应用图标条目（命中时原地回填形态/模式等缓存），非 NULL
 * @cfg:        当前输出尺寸与底盘配置，非 NULL
 * @pal:        当前动态色板，非 NULL
 * @auto_apply: 调用方是否要求自动写入 .desktop
 *
 * 返回值: true 已核验锁定可直接跳过检查；false 需要重新分析/处理。
 * 线程安全: 是（对 @st 只读，对 @e 独占写）。
 */
bool ms_icon_verified_check_and_hydrate(
	const struct ms_icon_verified_store *st,
	struct ms_app_icon_entry *e,
	const struct ms_config *cfg,
	const struct ms_palette *pal,
	bool auto_apply);

/*
 * ms_icon_verified_record - 登记或更新单个应用的核验锁定记录
 * @st:     目标核验状态表，非 NULL
 * @e:      已完成处理或手动调整的应用条目，非 NULL
 * @cfg:    当前配置，非 NULL
 * @pal:    当前动态色板，非 NULL
 * @manual: true 表示用户手动调整/还原锁定，后台巡检永不覆盖
 *
 * 返回值: 无。
 * 线程安全: 否（调用方负责加锁）。
 */
void ms_icon_verified_record(struct ms_icon_verified_store *st,
			     const struct ms_app_icon_entry *e,
			     const struct ms_config *cfg,
			     const struct ms_palette *pal,
			     bool manual);

/*
 * ms_icon_verified_remove - 移除单个应用的核验锁定并清除全局完成标记
 * @st:         目标核验状态表，非 NULL
 * @desktop_id: 目标 .desktop ID，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（调用方负责加锁）。
 */
void ms_icon_verified_remove(struct ms_icon_verified_store *st,
			     const char *desktop_id);

/*
 * ms_icon_sched_init - 初始化双队列抢占式调度器
 * @s: 待初始化调度器指针，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_icon_sched_init(struct ms_icon_sched *s);

/*
 * ms_icon_sched_destroy - 销毁调度器并释放内部所有队列与哈希表
 * @s: 待销毁调度器指针，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（需确保无并发工作线程访问）。
 */
void ms_icon_sched_destroy(struct ms_icon_sched *s);

/*
 * ms_icon_sched_sync - 同步最新应用菜单列表并按新应用抢占规则入队
 * @s:             调度器实例，非 NULL
 * @list:          最新扫描得到的系统应用列表，非 NULL
 * @refill_normal: 若为 true 且常规队列已空，则开启新一轮全量常规巡检；
 *                 若常规队列仍有未完成项则绝不打断，保留断点续传
 * @new_cnt_out:   可选输出本次新发现并压入高优抢占队列的应用数，可为 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是（内部加锁）。
 */
int ms_icon_sched_sync(struct ms_icon_sched *s,
		       const struct ms_app_icon_list *list,
		       bool refill_normal, int *new_cnt_out);

/*
 * ms_icon_sched_force_all - 触发强制全量重生成轮次（忽略合规缓存跳过）
 * @s:    调度器实例，非 NULL
 * @list: 最新扫描得到的系统应用列表，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是（内部加锁）。
 */
int ms_icon_sched_force_all(struct ms_icon_sched *s,
			    const struct ms_app_icon_list *list);

/*
 * ms_icon_sched_pop_next - 按「新应用高优队列 > 常规未完成队列」顺序弹出下一项
 * @s:               调度器实例，非 NULL
 * @out:             输出待查验的应用条目副本，非 NULL
 * @is_priority_out: 可选输出该条目是否属于新应用抢占队列，可为 NULL
 * @force_out:       可选输出本轮是否要求强制重新生成，可为 NULL
 *
 * 返回值: true 成功弹出下一条待查验项；false 两队列均为空。
 * 线程安全: 是（内部加锁）。
 */
bool ms_icon_sched_pop_next(struct ms_icon_sched *s,
			    struct ms_app_icon_entry *out,
			    bool *is_priority_out, bool *force_out);

/*
 * ms_icon_sched_set_verified - 设定或取消单个应用的「已核验跳过」锁标记
 * @s:          调度器实例，非 NULL
 * @desktop_id: 应用 .desktop 文件 ID，非 NULL
 * @verified:   true 表示已核验锁定，常规巡检跳过不再入队；false 解除跳过
 *
 * 返回值: 无。
 * 线程安全: 是（内部加锁）。
 */
void ms_icon_sched_set_verified(struct ms_icon_sched *s,
				const char *desktop_id, bool verified);

/*
 * ms_icon_sched_clear_verified - 清空调度器内全部已核验跳过标记
 * @s: 调度器实例，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（内部加锁）。
 */
void ms_icon_sched_clear_verified(struct ms_icon_sched *s);

/*
 * ms_icon_sched_stats - 获取调度器当前队列与抢占状态快照
 * @s:   调度器实例，非 NULL
 * @out: 输出统计结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（内部加锁）。
 */
void ms_icon_sched_stats(struct ms_icon_sched *s,
			 struct ms_icon_sched_stats *out);

/*
 * ms_icon_watcher_start - 启动 30 秒周期 + GFileMonitor 实时抢占图标监听引擎
 * @cfg:          初始用户配置快照，非 NULL
 * @pal:          初始动态色板快照，非 NULL
 * @interval_sec: 周期巡检间隔秒数（<= 0 时默认 MS_ICON_SCAN_INTERVAL = 30）
 * @auto_apply:   true 表示查验合规后自动写入 ~/.local/share/applications
 * @cb:           主线程进度/状态回调，可为 NULL
 * @user_data:    透传给 @cb 的上下文指针
 *
 * 返回值: 新建的监听引擎句柄；失败返回 NULL。
 * 线程安全: 否（须在持有 GMainContext 的主线程调用）。
 */
struct ms_icon_watcher *ms_icon_watcher_start(const struct ms_config *cfg,
					      const struct ms_palette *pal,
					      unsigned int interval_sec,
					      bool auto_apply,
					      ms_icon_watch_cb cb,
					      void *user_data);

/*
 * ms_icon_watcher_update_cfg - 同步最新的尺寸、底盘配色与壁纸色板至监听引擎
 * @w:   监听引擎句柄，可为 NULL
 * @cfg: 最新配置，非 NULL
 * @pal: 最新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_icon_watcher_update_cfg(struct ms_icon_watcher *w,
				const struct ms_config *cfg,
				const struct ms_palette *pal);

/*
 * ms_icon_watcher_mark_manual - 登记用户在设置中的手动图标调整并立即落盘锁定
 * @w:     监听引擎句柄（允许为 NULL，仅更新磁盘记录）
 * @entry: 用户刚手动生成/应用/还原的应用条目，非 NULL
 * @cfg:   当前配置，非 NULL
 * @pal:   当前色板，非 NULL
 *
 * 写入 verified=1, manual=1 至 icon-verified.ini，后台巡检将尊重该调整。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_icon_watcher_mark_manual(struct ms_icon_watcher *w,
				 const struct ms_app_icon_entry *entry,
				 const struct ms_config *cfg,
				 const struct ms_palette *pal);

/*
 * ms_icon_watcher_sync_entries - 批量同步多个应用条目状态并单次原子落盘
 * @w:           监听引擎句柄（允许为 NULL，仅更新磁盘记录）
 * @list:        已更新状态的应用列表，非 NULL
 * @cfg:         当前配置，非 NULL
 * @pal:         当前色板，非 NULL
 * @force_manual: true 强制全部置为手动锁定；false 保留条目自身 manual 标志
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_icon_watcher_sync_entries(struct ms_icon_watcher *w,
				  const struct ms_app_icon_list *list,
				  const struct ms_config *cfg,
				  const struct ms_palette *pal,
				  bool force_manual);

/*
 * ms_icon_watcher_reload_verified - 从磁盘重新载入 icon-verified.ini
 * @w: 监听引擎句柄，可为 NULL
 *
 * 用于设置中心手动调整图标后，同步通知后台常驻守护进程刷新内存锁定表。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_icon_watcher_reload_verified(struct ms_icon_watcher *w);

/*
 * ms_icon_watcher_force_rescan - 立即重新查询皮肤并全量重生成应用图标
 * @w: 监听引擎句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_icon_watcher_force_rescan(struct ms_icon_watcher *w);

/*
 * ms_icon_watcher_stop - 安全停止监听引擎（取消定时器、目录监听并退出线程）
 * @w: 监听引擎句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_icon_watcher_stop(struct ms_icon_watcher *w);

/*
 * ms_icon_daemon_run - 作为后台常驻守护进程运行 30 秒周期 + 新应用抢占监听
 * @cfg:        用户配置，非 NULL
 * @pal:        当前动态色板，非 NULL
 * @auto_apply: true 时自动将合规圆形图标写入用户应用菜单
 *
 * 通过 ~/.cache/material-shell/icon-daemon.pid 防重复启动，支持 SIGTERM/SIGINT
 * 优雅退出，适合配置在 Niri spawn-at-startup 中随桌面常驻运行。
 *
 * 返回值: 0 正常退出；非 0 启动异常。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_icon_daemon_run(const struct ms_config *cfg,
		       const struct ms_palette *pal, bool auto_apply);

#endif /* MATERIAL_SHELL_ICON_WATCH_H */
