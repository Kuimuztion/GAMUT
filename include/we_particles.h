/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WE_PARTICLES_H
#define MATERIAL_SHELL_WE_PARTICLES_H

#include <epoxy/gl.h>
#include <json-glib/json-glib.h>
#include <stdbool.h>
#include <stddef.h>

#include "we_pkg.h"

#define MS_WE_PARTICLE_MAX	1024	/* 单发射器最大并发粒子数上限 */
#define MS_WE_PARTICLE_MAX_CPS	8	/* 控制点槽位上限（与 WE 规范一致） */

/*
 * struct ms_we_particle_ov - scene.json 中粒子对象的 instanceoverride 覆盖参数
 * @count:           发射速率倍率（默认 1.0）
 * @rate:            模拟时间步进倍率（默认 1.0）
 * @lifetime:        存活时间倍率（默认 1.0）
 * @size:            粒子尺寸倍率（默认 1.0）
 * @speed:           初速度与重力/振荡倍率（默认 1.0）
 * @alpha:           渲染不透明度倍率（默认 1.0）
 * @brightness:      亮度倍率（默认 1.0）
 * @color:           颜色覆盖值（归一化 RGB，仅在 has_color 为 true 时生效）
 * @has_color:       是否显式配置了 color / colorn 覆盖
 * @cp_has_override: 对应控制点槽位是否被图层级覆盖
 * @cp_offset:       图层级控制点偏移覆盖
 */
struct ms_we_particle_ov {
	float	count;
	float	rate;
	float	lifetime;
	float	size;
	float	speed;
	float	alpha;
	float	brightness;
	float	color[3];
	bool	has_color;
	bool	cp_has_override[MS_WE_PARTICLE_MAX_CPS];
	float	cp_offset[MS_WE_PARTICLE_MAX_CPS][3];
};

/*
 * struct ms_we_particle_gl - 粒子系统渲染器共享 OpenGL 管线句柄
 * @prog:         粒子精灵批渲染着色器程序
 * @vao:          顶点数组对象
 * @vbo:          动态粒子四边形顶点缓冲区
 * @scratch:      按需扩容的堆顶点批处理暂存区，避免静态 295 KiB 预占
 * @scratch_cap:  当前暂存区可容纳的顶点数上限（6 顶点/粒子）
 * @u_mvp:        MVP 矩阵 uniform 位置
 * @u_tex:        粒子纹理采样器 uniform 位置
 * @u_tex_fmt:    粒子纹理格式枚举（用于 RG8/R8 通道重排）
 * @u_overbright: 材质过曝倍率 uniform 位置
 * @ready:        是否已完成 GL 初始化
 */
struct ms_we_particle_gl {
	GLuint	prog;
	GLuint	vao;
	GLuint	vbo;
	void	*scratch;
	size_t	scratch_cap;
	GLint	u_mvp;
	GLint	u_tex;
	GLint	u_tex_fmt;
	GLint	u_overbright;
	bool	ready;
};

/* 不透明的粒子发射器实例句柄（含可选静态子发射器链） */
struct ms_we_emitter;

/*
 * ms_we_particle_ov_defaults - 初始化粒子实例覆盖参数为默认单位倍率
 * @ov: 目标覆盖参数结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_we_particle_ov_defaults(struct ms_we_particle_ov *ov);

/*
 * ms_we_particle_gl_init - 初始化粒子批渲染 OpenGL 3.3 Core 着色器与 VBO
 * @gl: 目标 GL 句柄结构体，非 NULL
 *
 * 返回值: true 初始化成功；false 编译失败。
 * 线程安全: 否（须持有当前 GL 上下文）。
 */
bool ms_we_particle_gl_init(struct ms_we_particle_gl *gl);

/*
 * ms_we_particle_gl_destroy - 销毁粒子批渲染 GL 资源
 * @gl: 目标 GL 句柄结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_particle_gl_destroy(struct ms_we_particle_gl *gl);

/*
 * ms_we_emitter_create - 从 VFS 纯 CPU 加载粒子配置 JSON 并创建发射器
 * @vfs:       场景虚拟文件系统，非 NULL
 * @part_path: 粒子定义相对路径（如 "particles/presets/leaves1.json"），非 NULL
 * @ov:        实例覆盖倍率参数（可为 NULL 使用默认值）
 *
 * 返回值: 新建的发射器句柄；加载失败返回 NULL。
 * 线程安全: 是（仅执行 CPU 解析与预热，GL 纹理延迟到首次渲染上传）。
 */
struct ms_we_emitter *ms_we_emitter_create(const struct ms_we_vfs *vfs,
					   const char *part_path,
					   const struct ms_we_particle_ov *ov);

/*
 * ms_we_emitter_destroy - 递归销毁发射器、子发射器及关联 GPU 纹理
 * @em: 发射器句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（若曾上传 GPU 纹理，须在有效 GL 上下文中释放）。
 */
void ms_we_emitter_destroy(struct ms_we_emitter *em);

/*
 * ms_we_emitter_is_perspective - 查询发射器是否启用了 3D 透视相机标志
 * @em: 发射器句柄，可为 NULL
 *
 * 返回值: true 表示粒子定义了 flags bit 2（perspective），应使用透视投影；
 *         false 表示使用场景正交投影。
 * 线程安全: 是。
 */
bool ms_we_emitter_is_perspective(const struct ms_we_emitter *em);

/*
 * ms_we_emitter_step_cpu - 纯 CPU 步进粒子物理状态（不调用 GL）
 * @em: 发射器句柄，非 NULL
 * @dt: 本帧时间增量（秒，内部钳位至 [0, 0.05]）
 *
 * 返回值: 无。
 * 线程安全: 否（操作单个发射器实例状态）。
 */
void ms_we_emitter_step_cpu(struct ms_we_emitter *em, float dt);

/*
 * ms_we_emitter_step_and_draw - 推进粒子物理模拟并绘制精灵批次
 * @em:    发射器句柄，非 NULL
 * @gl:    已初始化的粒子批渲染 GL 管线，非 NULL
 * @dt:    本帧时间增量（秒，内部钳位至 <= 0.05s）
 * @mvp:   由场景正交或透视投影与对象世界矩阵合成的 4x4 列主序矩阵
 * @alpha: 宿主对象的额外不透明度倍率
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_emitter_step_and_draw(struct ms_we_emitter *em,
				 struct ms_we_particle_gl *gl,
				 float dt, const float mvp[16], float alpha);

/*
 * ms_we_emitter_live_count - 查询当前存活粒子数（供测试与诊断使用）
 * @em: 发射器句柄，可为 NULL
 *
 * 返回值: 当前存活粒子个数（不含子发射器）。
 * 线程安全: 是。
 */
size_t ms_we_emitter_live_count(const struct ms_we_emitter *em);

/*
 * ms_we_emitter_sample_vel - 采样首个存活粒子的速度向量（供单元测试校验）
 * @em:      发射器句柄，可为 NULL
 * @vel_out: 输出 3 分量速度数组，非 NULL
 *
 * 返回值: true 找到存活粒子并写入速度；false 无存活粒子。
 * 线程安全: 是。
 */
bool ms_we_emitter_sample_vel(const struct ms_we_emitter *em, float vel_out[3]);

#endif /* MATERIAL_SHELL_WE_PARTICLES_H */
