/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_M3_WIDGETS_H
#define MATERIAL_SHELL_M3_WIDGETS_H

#include <gtk/gtk.h>
#include <stdbool.h>

#include "palette.h"

/*
 * struct ms_wavy_spinner - Material 3 Expressive 动态波浪圆环进度指示器句柄
 *
 * 复刻 Android 16/17 Expressive 波浪圆形进度环：已完成弧段以流动正弦波浪线
 * 绘制，未完成轨道为平滑圆弧，支持确定进度 (0.0..1.0) 与不确定加载态 (<0)。
 */
struct ms_wavy_spinner;

/*
 * struct ms_wavy_bar - Material 3 Expressive 动态波浪线性进度条句柄
 *
 * 已完成段以流动正弦波浪线呈现，未完成段为平滑轨道与末端圆点，用于软件
 * 更新、安装、卸载与扫描加载等长时间异步任务。
 */
struct ms_wavy_bar;

/*
 * struct ms_flower_clock - Material 3 Expressive 12 瓣花瓣/扇贝模拟时钟句柄
 *
 * 复刻 Pixel / Material You 12 瓣波浪圆角轮廓模拟表盘，含粗圆角胶囊时针、
 * 分针、独立圆点秒针以及表盘左上角斜贴日期，配色随壁纸动态取色实时切换。
 */
struct ms_flower_clock;

/*
 * ms_wavy_spinner_new - 创建动态波浪圆环进度指示器
 * @size_px: 控件宽高像素（建议 28..72）
 * @pal:     初始 Material 3 色板，非 NULL
 *
 * 初始状态为非激活（不占用帧回调）；控件销毁时自动释放内部状态。
 *
 * 返回值: 新建句柄指针，失败返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
struct ms_wavy_spinner *ms_wavy_spinner_new(int size_px,
					    const struct ms_palette *pal);

/*
 * ms_wavy_spinner_widget - 获取波浪圆环对应的 GTK4 绘图控件
 * @sp: 指示器句柄，非 NULL
 *
 * 返回值: GtkWidget 指针，供容器追加挂载。
 * 线程安全: 否。
 */
GtkWidget *ms_wavy_spinner_widget(struct ms_wavy_spinner *sp);

/*
 * ms_wavy_spinner_set_progress - 设置当前进度比例
 * @sp:       指示器句柄，可为 NULL
 * @progress: [0.0, 1.0] 表示确定进度；< 0.0 表示不确定旋转波浪加载态
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_wavy_spinner_set_progress(struct ms_wavy_spinner *sp, double progress);

/*
 * ms_wavy_spinner_set_active - 启停 60fps 波浪流动动画
 * @sp:     指示器句柄，可为 NULL
 * @active: true 开启动画帧回调；false 立即停止以保持空闲零 CPU 占用
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_wavy_spinner_set_active(struct ms_wavy_spinner *sp, bool active);

/*
 * ms_wavy_spinner_set_palette - 更新波浪圆环的动态 Material 3 色板
 * @sp:  指示器句柄，可为 NULL
 * @pal: 新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_wavy_spinner_set_palette(struct ms_wavy_spinner *sp,
				 const struct ms_palette *pal);

/*
 * ms_wavy_bar_new - 创建动态波浪线性进度条
 * @height_px: 控件逻辑高度（建议 12..20）
 * @pal:       初始 Material 3 色板，非 NULL
 *
 * 返回值: 新建句柄指针，失败返回 NULL。
 * 线程安全: 否（GTK 主线程）。
 */
struct ms_wavy_bar *ms_wavy_bar_new(int height_px,
				    const struct ms_palette *pal);

/*
 * ms_wavy_bar_widget - 获取波浪线性进度条对应的 GTK4 控件
 * @bar: 进度条句柄，非 NULL
 *
 * 返回值: GtkWidget 指针。
 * 线程安全: 否。
 */
GtkWidget *ms_wavy_bar_widget(struct ms_wavy_bar *bar);

/*
 * ms_wavy_bar_set_progress - 设置线性波浪进度条进度
 * @bar:      进度条句柄，可为 NULL
 * @progress: [0.0, 1.0] 确定进度；< 0.0 不确定滑动波浪态
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_wavy_bar_set_progress(struct ms_wavy_bar *bar, double progress);

/*
 * ms_wavy_bar_set_active - 启停波浪线性进度条动画
 * @bar:    进度条句柄，可为 NULL
 * @active: true 开启流动动画，false 停止
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_wavy_bar_set_active(struct ms_wavy_bar *bar, bool active);

/*
 * ms_wavy_bar_set_palette - 更新线性波浪进度条色板
 * @bar: 进度条句柄，可为 NULL
 * @pal: 新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_wavy_bar_set_palette(struct ms_wavy_bar *bar,
			     const struct ms_palette *pal);

/*
 * ms_flower_clock_new - 创建 12 瓣花瓣/扇贝模拟时钟控件
 * @size_px: 表盘逻辑宽高像素（建议 136..180）
 * @pal:     初始 Material 3 色板，非 NULL
 *
 * 返回值: 新建句柄指针，失败返回 NULL。
 * 线程安全: 否（GTK 主线程）。
 */
struct ms_flower_clock *ms_flower_clock_new(int size_px,
					    const struct ms_palette *pal);

/*
 * ms_flower_clock_widget - 获取花瓣模拟时钟对应的 GTK4 控件
 * @clk: 时钟句柄，非 NULL
 *
 * 返回值: GtkWidget 指针。
 * 线程安全: 否。
 */
GtkWidget *ms_flower_clock_widget(struct ms_flower_clock *clk);

/*
 * ms_flower_clock_set_active - 启停花瓣时钟每秒重绘定时器
 * @clk:    时钟句柄，可为 NULL
 * @active: true 立即刷新并启动跳表；false 停表确保弹窗隐藏后零唤醒
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_flower_clock_set_active(struct ms_flower_clock *clk, bool active);

/*
 * ms_flower_clock_set_palette - 更新花瓣模拟时钟的动态 Material 3 配色
 * @clk: 时钟句柄，可为 NULL
 * @pal: 新色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（GTK 主线程）。
 */
void ms_flower_clock_set_palette(struct ms_flower_clock *clk,
				 const struct ms_palette *pal);

#endif /* MATERIAL_SHELL_M3_WIDGETS_H */
