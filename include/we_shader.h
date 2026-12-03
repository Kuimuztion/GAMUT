/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WE_SHADER_H
#define MATERIAL_SHELL_WE_SHADER_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>

#include "we_pkg.h"

#define MS_WE_MAX_TEX_SLOTS	8	/* 单渲染通道最大纹理采样器槽位数 */
#define MS_WE_MAX_UNIFORMS	64	/* 单着色器最大注解 uniform 绑定数 */

/*
 * struct ms_we_uniform_bind - 着色器注释中的材质参数到 GLSL uniform 映射
 * @gl_name: 着色器内的 uniform 变量名（如 "g_Speed"）
 * @mat_key: scene.json / material.json 中的键名（如 "speeduv"）
 * @def:     注解解析出的默认浮点值（最多 4 分量）
 * @comps:   分量个数（1=float/int, 2=vec2, 3=vec3, 4=vec4）
 */
struct ms_we_uniform_bind {
	char	gl_name[64];
	char	mat_key[64];
	float	def[4];
	int	comps;
};

/*
 * struct ms_we_shader_result - 预处理与转译后的 OpenGL 3.3 Core 着色器产物
 * @vert_src:     转译后的顶点着色器 GLSL 330 core 源码（g_free 释放）
 * @frag_src:     转译后的片元着色器 GLSL 330 core 源码（g_free 释放）
 * @binds:        解析出的材质参数 uniform 绑定数组
 * @bind_cnt:     有效绑定数量（<= MS_WE_MAX_UNIFORMS）
 * @tex_defaults: 各纹理槽在着色器注解中声明的默认纹理名（如 "util/noise"）
 * @uses_fb:      是否引用了 _rt_FullFrameBuffer（需要拷贝当前帧缓冲）
 *
 * 生命周期：由 ms_we_shader_build 生成，调用 ms_we_shader_result_destroy 释放。
 */
struct ms_we_shader_result {
	char				*vert_src;
	char				*frag_src;
	struct ms_we_uniform_bind	binds[MS_WE_MAX_UNIFORMS];
	size_t				bind_cnt;
	char				tex_defaults[MS_WE_MAX_TEX_SLOTS][256];
	bool				uses_fb;
};

/*
 * struct ms_we_shader_opts - 着色器构建上下文参数
 * @pass_combos: 通道组合宏哈希表（char* -> GINT_TO_POINTER，可 NULL）
 * @pass_tex:    各纹理槽由通道显式绑定的纹理路径（空或 NULL 表示未绑定）
 * @tex_fmts:    各纹理槽的 enum ms_we_tex_fmt 格式值（用于 TEXnFORMAT 宏）
 */
struct ms_we_shader_opts {
	GHashTable	*pass_combos;
	const char	*pass_tex[MS_WE_MAX_TEX_SLOTS];
	int		tex_fmts[MS_WE_MAX_TEX_SLOTS];
};

/*
 * ms_we_shader_build - 加载、展开并转译 Wallpaper Engine 着色器对为 GLSL 330
 * @vfs:         场景虚拟文件系统（含 scene.pkg 与公共 assets），非 NULL
 * @shader_name: 着色器逻辑名（如 "genericimage4" 或 "effects/foliagesway"）
 * @opts:        通道组合宏与纹理绑定信息（可为 NULL 使用全默认）
 * @out:         输出转译产物，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 找不到 .vert/.frag 文件；
 *         -ENOMEM 内存不足。
 * 线程安全: 是（仅只读访问 @vfs）。
 */
int ms_we_shader_build(const struct ms_we_vfs *vfs, const char *shader_name,
		       const struct ms_we_shader_opts *opts,
		       struct ms_we_shader_result *out);

/*
 * ms_we_shader_result_destroy - 释放转译产物的顶点与片元源码内存
 * @res: 目标产物结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_shader_result_destroy(struct ms_we_shader_result *res);

#endif /* MATERIAL_SHELL_WE_SHADER_H */
