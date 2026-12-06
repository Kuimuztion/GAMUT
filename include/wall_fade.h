/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * wall_fade.h - Wayland 静态壁纸右上角圆形扩张过渡渲染器
 *
 * 透明 LAYER_BOTTOM 幕布仅解码目标新壁纸，从右上角极小一点平滑向外扩张为
 * 圆形覆盖全屏（实时透出底层 swaybg 旧壁纸），完全覆盖后静默切换 swaybg
 * 并即刻销毁幕布归还内存，零闪黑、零停顿感、常驻额外内存 0 MiB。
 */
#ifndef MATERIAL_SHELL_WALL_FADE_H
#define MATERIAL_SHELL_WALL_FADE_H

#include <gtk/gtk.h>

/**
 * ms_wall_fade_daemon_start - 在常驻 shell-daemon 内零延迟启动圆形扩张切壁纸
 * @app:      已连接的常驻 GtkApplication 实例
 * @new_path: 目标新壁纸绝对路径（后台线程单图解码，不阻塞主循环）
 */
void ms_wall_fade_daemon_start(GtkApplication *app, const char *new_path);

/**
 * ms_wall_fade_daemon_cancel - 立即中止并回收常驻守护中正在播放的壁纸过渡
 */
void ms_wall_fade_daemon_cancel(void);

/**
 * ms_wall_fade_run - 独立进程回退入口（无 shell-daemon 时兼容 --wall-fade）
 * @old_path: 旧壁纸路径（可为空，底层 swaybg 自动承接旧画面）
 * @new_path: 目标新壁纸路径
 *
 * Return: 正常完成返回 0，参数无效或无法加载新图时直接切 swaybg 并返回 1。
 */
int ms_wall_fade_run(const char *old_path, const char *new_path);

#endif /* MATERIAL_SHELL_WALL_FADE_H */
