/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_PREVIEW_H
#define MATERIAL_SHELL_PREVIEW_H

#include <cairo.h>
#include <gtk/gtk.h>

#include "config.h"
#include "palette.h"

struct pv_guard;

/*
 * struct ms_preview - 应用内实时顶栏微缩预览与 Material 3 色卡面板
 *
 * 由 ms_preview_create() 分配并作为 GTK 控件树一部分随父容器释放，
 * 内部通过后台线程与磁盘缓存异步解码壁纸并预转换为 Cairo Surface，
 * 消除启动卡顿并保证拖动滑块时 60fps 零拷贝重绘。
 *
 * @root:       顶层 GTK 垂直容器控件，交由调用者挂载到窗口
 * @canvas:     GtkDrawingArea，绘制壁纸缩略背景与模拟 Android 17 顶栏
 * @swatch_box: 水平色卡条容器，展示 Primary / Secondary / Tertiary 等色值
 * @meta_label: 状态说明标签（显示明暗状态、壁纸亮度与顶栏形态）
 * @cfg:        最近一次刷新时的配置副本
 * @pal:        最近一次刷新时的色板副本
 * @thumb_surf: 已预转换的壁纸缩略图 Cairo Surface，可为 NULL
 * @logo_surf:  顶栏左上角 Google SVG 预渲染缓存 Surface，可为 NULL
 * @thumb_path: 当前缓存缩略图对应的壁纸路径，用于避免重复解码
 * @guard:      后台异步缩略图解码的生命周期守卫指针
 * @req_seq:    递增请求序号，防止旧壁纸异步回调覆盖最新壁纸
 */
struct ms_preview {
	GtkWidget		*root;
	GtkWidget		*canvas;
	GtkWidget		*swatch_box;
	GtkWidget		*meta_label;
	struct ms_config	cfg;
	struct ms_palette	pal;
	cairo_surface_t		*thumb_surf;
	cairo_surface_t		*logo_surf;
	char			thumb_path[MS_PATH_MAX];
	struct pv_guard		*guard;
	unsigned int		req_seq;
};

/*
 * ms_preview_create - 创建应用内实时预览面板
 *
 * 生命周期：返回的 struct ms_preview 与 @root 绑定，当 @root 销毁时
 * 自动释放缩略图与结构体本身；调用者无需手动 free。
 *
 * 返回值: 新建的预览面板指针；失败返回 NULL。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
struct ms_preview *ms_preview_create(void);

/*
 * ms_preview_update - 根据最新配置与色板刷新预览画布与色卡条
 * @pv:  预览面板实例，非 NULL
 * @cfg: 当前用户配置，非 NULL
 * @pal: 当前生成的 Material 3 色板，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GTK 主线程调用）。
 */
void ms_preview_update(struct ms_preview *pv, const struct ms_config *cfg,
		       const struct ms_palette *pal);

#endif /* MATERIAL_SHELL_PREVIEW_H */
