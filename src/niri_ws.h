/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_NIRI_WS_H
#define MATERIAL_SHELL_NIRI_WS_H

#include <stdbool.h>
#include <stddef.h>

#define MS_NIRI_WS_BASE_COUNT	4	/* 默认展示的桌面会话数（1..4） */
#define MS_NIRI_WS_MAX		32	/* 单显示器支持跟踪的最大工作区索引 */

/*
 * struct ms_niri_ws_item - 解析自 `niri msg --json workspaces` 的单个工作区
 * @id:       Niri 内部工作区唯一 ID（用于匹配 window.workspace_id）
 * @idx:      当前显示器上的 1 基工作区序号
 * @name:     工作区命名（未命名动态工作区为空字符串）
 * @output:   所属显示器名称
 * @occupied: true 表示该工作区至少存在一个窗口（active_window_id 非 null）
 * @focused:  true 表示当前焦点位于此工作区
 */
struct ms_niri_ws_item {
	int	id;
	int	idx;
	char	name[64];
	char	output[64];
	bool	occupied;
	bool	focused;
};

/*
 * struct ms_niri_ws_plan - 单次工作区对账与紧缩动作计划
 * @target_count:     期望工作区总数（max(4, 最后一个有窗序号 + 1)）
 * @name_idx:         需恢复固定命名的基础工作区索引（仅 1..3，0 表示无需）
 * @unname_idx:       需取消持久化命名的动态工作区索引（>= 4，0 表示无需）
 * @unname_ref:       取消命名时传入 Niri 的准确名称引用
 * @compact_from_id:  需将窗口前移的源工作区内部 ID（0 表示无需搬移）
 * @compact_from_idx: 需将窗口前移的源工作区序号
 * @compact_to_idx:   接收前移窗口的空洞目标工作区序号（>= 4）
 */
struct ms_niri_ws_plan {
	int	target_count;
	int	name_idx;
	int	unname_idx;
	char	unname_ref[64];
	int	compact_from_id;
	int	compact_from_idx;
	int	compact_to_idx;
};

/*
 * ms_niri_ws_target_count - 计算期望显示的桌面会话总数（尾部仅留 1 个空位）
 * @occupied: 1 基布尔数组（下标 1..max_idx 表示对应工作区是否有窗口），非 NULL
 * @max_idx:  当前显示器最大工作区索引
 *
 * 规则：
 *   - 默认至少保留 4 个会话（1..4）；
 *   - 若最大有窗工作区序号为 K，则期望总数为 max(4, K + 1)，
 *     保证最后一个有窗工作区后永远仅保留 1 个空工作区（如 7 有窗仅显示 8）。
 *
 * 返回值: 期望工作区总数（>= 4，<= MS_NIRI_WS_MAX）。
 * 线程安全: 是。
 */
int ms_niri_ws_target_count(const bool *occupied, int max_idx);

/*
 * ms_niri_ws_parse_json - 解析 `niri msg --json workspaces` 输出列表
 * @json:    Niri 返回的 JSON 文本，非 NULL
 * @out:     输出工作区数组，非 NULL
 * @max_out: @out 数组最大容量
 *
 * 返回值: 实际解析到的工作区数量（>= 0）。
 * 线程安全: 是。
 */
size_t ms_niri_ws_parse_json(const char *json, struct ms_niri_ws_item *out,
			     size_t max_out);

/*
 * ms_niri_ws_plan_reconcile - 生成工作区去名回收与空洞紧缩计划
 * @items: 解析得到的工作区数组，非 NULL
 * @count: 数组长度
 * @plan:  输出对账计划，非 NULL
 *
 * 优先级：
 *   1. 清除所有 idx >= 4 的持久化命名，交由 Niri 原生消除多余空尾；
 *   2. 维护 1..3 基础固定命名（确保空桌面始终显示 1..4）；
 *   3. 若存在 idx >= 4 为空但后续 j > idx 有窗口，则规划把 j 的窗口搬移至 idx。
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是。
 */
int ms_niri_ws_plan_reconcile(const struct ms_niri_ws_item *items,
			      size_t count, struct ms_niri_ws_plan *plan);

/*
 * ms_niri_ws_daemon_run - 启动事件驱动的 Niri 工作区紧缩与单尾空守护进程
 *
 * 监听 `niri msg --json event-stream`，在窗口增删或工作区变化时实时执行：
 *   - 保持 1..3 固定基础会话，取消 >= 4 的持久化命名以杜绝多余尾空（如 9/10）；
 *   - 若 >= 4 出现中间空会话且后方有窗口，自动将后方窗口前移填补空洞。
 *
 * 返回值: 0 正常退出；非 0 启动失败或不在 Niri 会话中。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_niri_ws_daemon_run(void);

struct ms_niri_ws_worker;

/*
 * ms_niri_ws_worker_start - 在后台线程中启动可嵌入的 Niri 工作区紧缩服务
 *
 * 供统一常驻壳层守护进程 (--shell-daemon) 进程内托管，无需额外拉起独立进程；
 * 若当前非 Niri 会话或未安装 niri 可执行文件则返回 NULL。
 *
 * 返回值: 工作句柄（须由 ms_niri_ws_worker_stop 停止释放），失败返回 NULL。
 * 线程安全: 否（须在主线程调用）。
 */
struct ms_niri_ws_worker *ms_niri_ws_worker_start(void);

/*
 * ms_niri_ws_worker_stop - 安全停止并回收 Niri 工作区紧缩后台线程与子进程
 * @w: ms_niri_ws_worker_start 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在主线程调用）。
 */
void ms_niri_ws_worker_stop(struct ms_niri_ws_worker *w);

#endif /* MATERIAL_SHELL_NIRI_WS_H */
