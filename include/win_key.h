/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WIN_KEY_H
#define MATERIAL_SHELL_WIN_KEY_H

#include <stdbool.h>
#include <stdint.h>

/* 单按 Win 键判定阈值（微秒）：长按超过该时长不视作单击 */
#define MS_WINKEY_TAP_MAX_US		450000
/* 单击触发防抖间隔（微秒）：屏蔽多接口键盘重复上报 */
#define MS_WINKEY_DEBOUNCE_US		120000
/* 其他键计数超时复位阈值（微秒）：防设备热插拔导致计数残留 */
#define MS_WINKEY_STALE_OTHER_US	3000000

/*
 * struct ms_winkey_fsm - 纯状态机：识别独立轻按 Win (Super) 键
 * @meta_mask:        当前按下的 Win 键位图（bit0=左 Win，bit1=右 Win）
 * @dirty:            Win 键按下期间是否夹杂了其他按键、点击或滚轮
 * @other_keys_down:  当前同时按下的非 Win 键计数
 * @press_us:         本轮 Win 键按下的单调时间戳（微秒）
 * @last_other_us:    最近一次非 Win 键按下的时间戳（微秒）
 * @last_fire_us:     最近一次成功触发回调的时间戳（微秒）
 */
struct ms_winkey_fsm {
	uint8_t	meta_mask;
	bool	dirty;
	int	other_keys_down;
	int64_t	press_us;
	int64_t	last_other_us;
	int64_t	last_fire_us;
};

/*
 * ms_winkey_fsm_init - 初始化单按 Win 键判定状态机
 * @fsm: 目标状态机，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_winkey_fsm_init(struct ms_winkey_fsm *fsm);

/*
 * ms_winkey_fsm_feed - 向状态机喂入一条 Linux evdev 输入事件
 * @fsm:    状态机对象，非 NULL
 * @type:   输入事件类型（如 EV_KEY / EV_REL）
 * @code:   输入事件编码（如 KEY_LEFTMETA / REL_WHEEL）
 * @value:  输入事件值（按键 0=抬起/1=按下/2=重复；滚轮非 0）
 * @now_us: 当前单调时钟微秒值（g_get_monotonic_time）
 *
 * 仅在纯单独轻按并松开 Win 键（未组合任何其他键、鼠标点击或滚轮，
 * 且按住时长不超过 MS_WINKEY_TAP_MAX_US）时返回 true；不记录按键内容。
 *
 * 返回值: true 表示检测到一次独立 Win 键单击，false 表示未触发。
 * 线程安全: 是（仅操作传入对象）。
 */
bool ms_winkey_fsm_feed(struct ms_winkey_fsm *fsm, uint16_t type,
			uint16_t code, int32_t value, int64_t now_us);

struct ms_winkey_mon;

/*
 * ms_winkey_mon_start - 启动只读 evdev 单按 Win 键监听器（挂载主循环）
 * @cb:        每次检测到独立轻按 Win 键时在主线程触发的回调，非 NULL
 * @user_data: 透传给 @cb 的上下文指针，可为 NULL
 *
 * 以 O_RDONLY | O_NONBLOCK（绝不 EVIOCGRAB、不改写按键映射、不记录输入）
 * 监听 /dev/input/event* 键盘与鼠标滚轮事件，并监听 /dev/input 热插拔。
 * 若当前用户不在 input 组无权读取设备，静默降级返回空监听器而不报错。
 *
 * 返回值: 监听器句柄（由 ms_winkey_mon_stop 释放）；参数非法返回 NULL。
 * 线程安全: 否（须在 GLib 主循环线程调用）。
 */
struct ms_winkey_mon *ms_winkey_mon_start(void (*cb)(void *), void *user_data);

/*
 * ms_winkey_mon_stop - 停止监听器并关闭全部 evdev 文件描述符与监视源
 * @mon: ms_winkey_mon_start 返回的句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GLib 主循环线程调用）。
 */
void ms_winkey_mon_stop(struct ms_winkey_mon *mon);

#endif /* MATERIAL_SHELL_WIN_KEY_H */
