/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_SCREENSHOT_H
#define MATERIAL_SHELL_SCREENSHOT_H

#include <stdbool.h>

/*
 * struct ms_screenshot_opts - 截屏执行选项
 * @out_path:       自定义保存路径；为 NULL 时默认保存至 ~/Pictures/Screenshots/
 * @overlay_cursor: 为 true 时在截屏中包含鼠标指针，默认 false
 * @no_copy:        为 true 时跳过写入 Wayland 剪贴板（便于测试隔离）
 * @no_toast:       为 true 时不显示穿透式保存提示气泡
 */
struct ms_screenshot_opts {
	const char	*out_path;
	bool		overlay_cursor;
	bool		no_copy;
	bool		no_toast;
};

/*
 * ms_screenshot_run_screen - 静默全屏截屏（不抢焦点、不打断悬停浮层）
 * @opts: 截屏选项，允许为 NULL（使用默认配置）
 *
 * 说明: 先通过只读 zwlr_screencopy_manager_v1 捕获原始帧，再落盘、写入
 * 剪贴板并展示空输入区（完全鼠标穿透）的 Material 3 提示胶囊。
 *
 * 返回值: 0 成功；非 0 表示捕获或写盘失败。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_screenshot_run_screen(const struct ms_screenshot_opts *opts);

/*
 * ms_screenshot_run_region - 先冻结再框选的区域截屏（松开左键即自动保存）
 * @opts: 截屏选项，允许为 NULL（使用默认配置）
 *
 * 说明: 在初始化 GTK4 与创建任何遮罩层之前，先通过 zwlr_screencopy 捕获
 * 当前完整画面到内存，再全屏展示该冻结帧供拖拽框选；松开鼠标左键后直接
 * 从冻结帧裁剪保存并复制剪贴板，彻底避免悬停浮层在框选前消失。
 *
 * 返回值: 0 成功或用户取消；非 0 表示捕获或写盘失败。
 * 线程安全: 否（须在主线程调用）。
 */
int ms_screenshot_run_region(const struct ms_screenshot_opts *opts);

#endif /* MATERIAL_SHELL_SCREENSHOT_H */
