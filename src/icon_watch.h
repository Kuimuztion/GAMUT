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
 * struct ms_icon_sched_stats - 抢占式图标查验双队列的实时状态快照
 * @priority_pending: 当前待处理的新应用高优队列长度（>0 表示正在抢占常规队列）
 * @normal_pending:   常规巡检队列中尚未查验完成的剩余数量
 * @known_total:      已登记的系统菜单应用总数
 * @round_done:       本轮已查验完成数量
 * @round_total:      本轮计划查验总数
 * @new_detected:     本次运行期间累计捕获并抢占处理的新应用数
 * @preempting:       当前是否正暂停常规队列、优先处理新出现的应用
 */
struct ms_icon_sched_stats {
	size_t	priority_pending;
	size_t	normal_pending;
	size_t	known_total;
	size_t	round_done;
	size_t	round_total;
	int	new_detected;
	bool	preempting;
};

/*
 * struct ms_icon_sched - 线程安全的「新应用抢占 + 常规续传」双队列调度器
 *
 * 规则：
 *   1. 首次同步将全部菜单应用登记至 known_ids 并排入常规队列 normal_q；
 *   2. 后续任意时刻（GFileMonitor 实时或 30 秒巡检）若出现未登记新应用，
 *      立即压入 priority_q，暂停 normal_q 剩余项并优先清空 priority_q；
 *   3. 直至 priority_q 为空后，无缝续接 normal_q 中尚未查验完的条目。
 */
struct ms_icon_sched {
	GMutex		lock;
	GHashTable	*known_ids;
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
