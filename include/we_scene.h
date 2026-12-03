/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WE_SCENE_H
#define MATERIAL_SHELL_WE_SCENE_H

#include <stdbool.h>

/* 不透明的场景 CPU 预加载包（纯 CPU 解码，可安全在后台线程构建） */
struct ms_we_scene_prep;

/* 不透明的 Wallpaper Engine 场景 OpenGL 渲染器句柄（单 GL 上下文独占） */
struct ms_we_scene;

/*
 * ms_we_scene_prep_create - 在纯 CPU 上下文预解析并解码整套场景资产
 * @item_dir:     动态壁纸项目目录绝对路径，非 NULL
 * @assets_dir:   Wallpaper Engine 公共 assets 目录（可为 NULL 或空串）
 * @preview_path: 可选静态封面路径（场景无有效图层时回退展示，杜绝黑屏）
 *
 * 在后台线程完成 PKGV 读取、scene.json 解析、TEX 解压解码、MDLV0023 Puppet
 * 网格/骨骼/动画解析、GLSL 330 着色器展开转译与粒子预热，不触碰 OpenGL，
 * 从而彻底消除切壁纸时主渲染线程卡顿。
 *
 * 返回值: 预加载包句柄；失败返回 NULL。
 * 线程安全: 是（可安全在 GThread 中执行）。
 */
struct ms_we_scene_prep *ms_we_scene_prep_create(const char *item_dir,
						 const char *assets_dir,
						 const char *preview_path);

/*
 * ms_we_scene_prep_destroy - 销毁尚未移交给场景渲染器的 CPU 预加载包
 * @prep: 预加载包句柄，可为 NULL
 *
 * 线程安全: 是（纯 CPU 释放）。
 */
void ms_we_scene_prep_destroy(struct ms_we_scene_prep *prep);

/*
 * ms_we_scene_create_from_prep - 将后台预加载包上传至 OpenGL 创建场景
 * @prep: 由 ms_we_scene_prep_create 构建的预加载包（无论成败均由本函数释放）
 *
 * 返回值: 新建的场景渲染器句柄；失败返回 NULL。
 * 线程安全: 否（须在目标 OpenGL 上下文当前化后调用）。
 */
struct ms_we_scene *ms_we_scene_create_from_prep(
	struct ms_we_scene_prep *prep);

/*
 * ms_we_scene_create - 同步加载 scene.pkg/scene.json 并初始化 OpenGL 3.3 场景
 * @item_dir:     动态壁纸项目目录绝对路径，非 NULL
 * @assets_dir:   Wallpaper Engine 公共 assets 目录（可为 NULL 或空串）
 * @preview_path: 可选静态封面路径（场景无有效图层时回退展示）
 *
 * 等价于顺序执行 ms_we_scene_prep_create 与 ms_we_scene_create_from_prep。
 *
 * 返回值: 新建的场景渲染器句柄；失败返回 NULL。
 * 线程安全: 否（须在目标 OpenGL 上下文当前化后调用）。
 */
struct ms_we_scene *ms_we_scene_create(const char *item_dir,
				       const char *assets_dir,
				       const char *preview_path);

/*
 * ms_we_scene_render - 推进场景动画并将当前帧渲染到绑定的 OpenGL 帧缓冲
 * @sc:     场景渲染器句柄，非 NULL
 * @dt:     距离上一帧的时间增量（秒）
 * @view_w: 目标视口宽度（像素）
 * @view_h: 目标视口高度（像素）
 *
 * 内部自动保存并恢复调用方的 GL_FRAMEBUFFER_BINDING（兼容 GtkGLArea），
 * 并按显示器宽高比执行 cover 等比裁切铺满。
 *
 * 返回值: 无。
 * 线程安全: 否（须在对应 GL 上下文当前化后调用）。
 */
void ms_we_scene_render(struct ms_we_scene *sc, float dt,
			int view_w, int view_h);

/*
 * ms_we_scene_is_static - 判断当前场景是否仅为静态回退封面（无动态动画）
 * @sc: 场景渲染器句柄，可为 NULL
 *
 * 当场景仅回退显示静态预览图时返回 true，守护进程可免于 60 FPS 空转重绘。
 *
 * 返回值: true 静态回退画面；false 动态场景。
 * 线程安全: 是（只读）。
 */
bool ms_we_scene_is_static(const struct ms_we_scene *sc);

/*
 * ms_we_scene_destroy - 释放场景的全部 OpenGL 资源、Puppet、粒子与缓存
 * @sc: 场景渲染器句柄，可为 NULL（须在对应 GL 上下文有效时调用）
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_scene_destroy(struct ms_we_scene *sc);

#endif /* MATERIAL_SHELL_WE_SCENE_H */
