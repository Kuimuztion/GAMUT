/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_KEYBINDS_H
#define MATERIAL_SHELL_KEYBINDS_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "config.h"

#define MS_KB_COMBO_MAX	128	/* 快捷键组合键串缓冲区容量 */
#define MS_KB_TITLE_MAX	128	/* 快捷键描述标题缓冲区容量 */
#define MS_KB_PROPS_MAX	128	/* Niri 附加属性缓冲区容量 */

/*
 * enum ms_kb_kind - Niri 快捷键动作类型
 * @MS_KB_ACTION:   Niri 原生窗口/工作区动作（如 close-window）
 * @MS_KB_SPAWN:    直接启动可执行文件或命令（KDL spawn "..."）
 * @MS_KB_SPAWN_SH: 通过 Shell 执行的复合命令（KDL spawn-sh "..."）
 */
enum ms_kb_kind {
	MS_KB_ACTION	= 0,
	MS_KB_SPAWN	= 1,
	MS_KB_SPAWN_SH	= 2,
};

/*
 * struct ms_keybind - 单条 Material Shell / Niri 快捷键定义
 * @combo:      规范化组合键串（如 "Mod+Return"、"Print"）
 * @title:      快捷键说明标题（对应 hotkey-overlay-title）
 * @props:      保留的 Niri 附加属性（如 "repeat=false"、"cooldown-ms=120"）
 * @action:     KDL 花括号内的完整动作语句（如 spawn "kitty";）
 * @target:     面向用户的可读目标命令/文件路径或原生动作名
 * @kind:       动作类型（enum ms_kb_kind）
 * @is_default: true 表示属于 Material Shell 默认预装快捷键
 */
struct ms_keybind {
	char		combo[MS_KB_COMBO_MAX];
	char		title[MS_KB_TITLE_MAX];
	char		props[MS_KB_PROPS_MAX];
	char		action[MS_PATH_MAX];
	char		target[MS_PATH_MAX];
	enum ms_kb_kind	kind;
	bool		is_default;
};

/*
 * struct ms_keybind_list - 快捷键动态顺序列表
 * @items: 快捷键数组指针
 * @count: 当前有效条目数量
 * @cap:   已分配数组容量
 */
struct ms_keybind_list {
	struct ms_keybind	*items;
	size_t			count;
	size_t			cap;
};

/*
 * ms_keybind_list_init - 初始化空快捷键列表
 * @list: 目标列表指针，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_keybind_list_init(struct ms_keybind_list *list);

/*
 * ms_keybind_list_destroy - 释放快捷键列表持有的堆内存
 * @list: 目标列表指针，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_keybind_list_destroy(struct ms_keybind_list *list);

/*
 * ms_keybind_list_push - 向列表末尾追加一条快捷键记录
 * @list: 目标列表，非 NULL
 * @item: 待追加的快捷键副本，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是（仅操作传入对象）。
 */
int ms_keybind_list_push(struct ms_keybind_list *list,
			 const struct ms_keybind *item);

/*
 * ms_keybind_list_remove - 删除指定下标的快捷键并保持其余顺序
 * @list: 目标列表，非 NULL
 * @idx:  待删除下标
 *
 * 返回值: 0 成功；-EINVAL 参数非法或下标越界。
 * 线程安全: 是（仅操作传入对象）。
 */
int ms_keybind_list_remove(struct ms_keybind_list *list, size_t idx);

/*
 * ms_keybind_normalize_combo - 规范化快捷键修饰键顺序与主键名
 * @raw: 原始快捷键串（如 "super+shift+e"），非 NULL
 * @out: 输出缓冲区，非 NULL
 * @cap: 输出缓冲区容量
 *
 * 统一将 Super/Meta 映射为 Mod，Control 映射为 Ctrl，并按
 * Mod+Ctrl+Alt+Shift+Key 的规范顺序排列，便于冲突比对与 Niri 解析。
 *
 * 返回值: 0 成功；-EINVAL 空串或无有效主键；-ENAMETOOLONG 截断。
 * 线程安全: 是。
 */
int ms_keybind_normalize_combo(const char *raw, char *out, size_t cap);

/*
 * ms_keybinds_find_conflict - 检查快捷键是否与列表中其他条目冲突
 * @list:       当前快捷键列表，非 NULL
 * @combo:      待检测快捷键串，非 NULL
 * @ignore_idx: 编辑既有条目时忽略的自身下标（新增条目传 -1）
 *
 * 返回值: 冲突条目的下标（>= 0）；-1 表示无冲突。
 * 线程安全: 是。
 */
ssize_t ms_keybinds_find_conflict(const struct ms_keybind_list *list,
				  const char *combo, ssize_t ignore_idx);

/*
 * ms_keybind_set_target - 根据用户输入的目标进程或文件路径生成合法 KDL 动作
 * @kb:     待更新的快捷键结构体，非 NULL
 * @target: 用户输入的命令/动作名，或由文件管理器选取的路径，非 NULL
 *
 * 自动处理带空格路径、.desktop Exec= 解析、复合 Shell 管道与 Niri 原生动作。
 *
 * 返回值: 0 成功；-EINVAL 参数为空或解析失败；-ENAMETOOLONG 截断。
 * 线程安全: 否（可能读取 .desktop 文件）。
 */
int ms_keybind_set_target(struct ms_keybind *kb, const char *target);

/*
 * ms_keybinds_load_defaults - 填充 Material Shell 默认预装的全部快捷键配置
 * @list: 输出列表（调用前自动清空），非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否（查询自身可执行路径）。
 */
int ms_keybinds_load_defaults(struct ms_keybind_list *list);

/*
 * ms_keybinds_niri_config_path - 获取用户 Niri 主配置文件路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区容量
 *
 * 路径固定为 ~/.config/niri/config.kdl。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 截断。
 * 线程安全: 否。
 */
int ms_keybinds_niri_config_path(char *buf, size_t cap);

/*
 * ms_keybinds_load_kdl - 从指定 Niri KDL 文件的 binds 块加载当前快捷键列表
 * @kdl_path: KDL 文件路径，非 NULL
 * @list:     输出列表（调用前自动清空），非 NULL
 *
 * 若文件不存在或不含 binds 块，自动回退填充默认预装快捷键。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 读取异常。
 * 线程安全: 否（文件 I/O）。
 */
int ms_keybinds_load_kdl(const char *kdl_path, struct ms_keybind_list *list);

/*
 * ms_keybinds_save_kdl - 将快捷键列表安全原子写回 Niri KDL 文件的 binds 块
 * @kdl_path:      目标 KDL 文件路径，非 NULL
 * @list:          待写入的快捷键列表，非 NULL
 * @validate_niri: true 时写回前先用 `niri validate -c` 校验临时文件
 *
 * 严格保留 binds { ... } 之外的全部 Niri 配置文本原样不动。
 *
 * 返回值: 0 成功；-EINVAL 参数非法或 KDL 校验未通过；-EIO 文件写入失败。
 * 线程安全: 否（文件 I/O 与可选子进程校验）。
 */
int ms_keybinds_save_kdl(const char *kdl_path,
			 const struct ms_keybind_list *list,
			 bool validate_niri);

/*
 * ms_keybinds_reload_niri - 在 Niri 会话中异步热重载已更新的快捷键配置
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_keybinds_reload_niri(void);

#endif /* MATERIAL_SHELL_KEYBINDS_H */
