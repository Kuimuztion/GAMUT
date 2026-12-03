/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WE_PUPPET_H
#define MATERIAL_SHELL_WE_PUPPET_H

#include <epoxy/gl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "we_pkg.h"

#define MS_WE_PUPPET_MAX_BONES	64
#define MS_WE_PUPPET_MAX_SUBS	64
#define MS_WE_PUPPET_MAX_MASKS	16
#define MS_WE_PUPPET_MAX_ATTS	16

/*
 * struct ms_we_puppet_gl - 场景内共享的 Puppet 骨骼蒙皮着色器状态
 * @prog:        骨骼蒙皮 OpenGL 3.3 Core 着色器程序
 * @u_mvp:       投影×模型视图矩阵 uniform 位置
 * @u_bones:     骨骼蒙皮矩阵数组 uniform 位置（至多 64 块）
 * @u_color:     图层颜色与透明度乘子 uniform 位置
 * @u_tex:       基础贴图采样器 uniform 位置
 * @u_tex_fmt:   基础贴图格式枚举（用于 RG8/R8 通道重排）
 * @u_mask:      裁剪遮罩贴图采样器 uniform 位置
 * @u_mask_pass: 1=仅根据裁剪遮罩写入模板缓冲，0=正常着色输出
 * @ready:       GL 管线是否已完成初始化
 */
struct ms_we_puppet_gl {
	GLuint	prog;
	GLint	u_mvp;
	GLint	u_bones;
	GLint	u_color;
	GLint	u_tex;
	GLint	u_tex_fmt;
	GLint	u_mask;
	GLint	u_mask_pass;
	bool	ready;
};

struct ms_we_puppet;

/*
 * ms_we_puppet_gl_init - 在当前 OpenGL 3.3 Core 上下文中初始化蒙皮管线
 * @gl: 目标管线结构体，非 NULL
 *
 * 返回值: true 成功，false 着色器编译或链接失败。
 * 线程安全: 仅限持 GL 上下文的渲染线程调用。
 */
bool ms_we_puppet_gl_init(struct ms_we_puppet_gl *gl);

/*
 * ms_we_puppet_gl_destroy - 销毁共享 Puppet 骨骼蒙皮管线资源
 * @gl: 目标管线结构体，可为 NULL
 *
 * 线程安全: 仅限持 GL 上下文的渲染线程调用。
 */
void ms_we_puppet_gl_destroy(struct ms_we_puppet_gl *gl);

/*
 * ms_we_puppet_parse - 从 VFS 解析 MDLV0023 Puppet 网格、骨骼、挂点与动画
 * @vfs:       场景虚拟文件系统，非 NULL
 * @mdl_path:  .mdl 相对路径（如 "models/12眼睛_puppet.mdl"），非 NULL
 *
 * 本函数仅执行纯 CPU 解析，不触碰任何 OpenGL 调用，可安全运行于后台线程。
 *
 * 返回值: 解析成功的 Puppet 句柄，失败返回 NULL。
 * 线程安全: 是（前提是 @vfs 只读并发安全）。
 */
struct ms_we_puppet *ms_we_puppet_parse(const struct ms_we_vfs *vfs,
					const char *mdl_path);

/*
 * ms_we_puppet_upload_gl - 将已解析的网格与裁剪遮罩上传至 OpenGL
 * @p: Puppet 句柄，非 NULL
 *
 * 应在首次绘制前由持 GL 上下文的线程调用一次；重复调用幂等。
 *
 * 返回值: true 可正常绘制，false 上传失败。
 * 线程安全: 仅限持 GL 上下文的渲染线程调用。
 */
bool ms_we_puppet_upload_gl(struct ms_we_puppet *p);

/*
 * ms_we_puppet_eval - 按指定时间求值骨骼动画并更新蒙皮与挂点矩阵
 * @p:         Puppet 句柄，非 NULL
 * @time_sec:  场景累计播放时间（秒）
 * @anim_id:   目标 MDLA 动画 ID；< 0 时自动选用首条动画
 * @rate:      播放速率倍率（<= 0 时按 1.0 处理）
 * @play_anim: true 执行关键帧骨骼动画，false 保持静态绑定姿势
 *
 * 线程安全: 单对象应由渲染线程顺序调用。
 */
void ms_we_puppet_eval(struct ms_we_puppet *p, float time_sec,
		       int anim_id, float rate, bool play_anim);

/*
 * ms_we_puppet_attachment_mat - 查询指定名称骨骼挂点当前帧的局部变换矩阵
 * @p:       Puppet 句柄，非 NULL
 * @name:    scene.json 中子对象的 attachment 名称，非 NULL
 * @out_mat: 输出 4x4 列主序局部矩阵，非 NULL
 *
 * 返回值: true 找到对应挂点并写入 @out_mat，false 未找到。
 * 线程安全: 仅限在 ms_we_puppet_eval 之后的渲染线程调用。
 */
bool ms_we_puppet_attachment_mat(const struct ms_we_puppet *p,
				 const char *name, float out_mat[16]);

/*
 * ms_we_puppet_draw - 使用 GPU 骨骼蒙皮与模板裁剪绘制 Puppet 图层
 * @p:        Puppet 句柄，非 NULL
 * @gl:       共享骨骼蒙皮 GL 管线，非 NULL
 * @mvp:      4x4 列主序投影×世界矩阵（不含 size 缩放）
 * @tex_id:   基础贴图 GL 纹理 ID
 * @tex_fmt:  基础贴图格式（enum ms_we_tex_fmt）
 * @color:    RGBA 乘子 [4]
 *
 * 线程安全: 仅限持 GL 上下文的渲染线程调用。
 */
void ms_we_puppet_draw(struct ms_we_puppet *p,
		       const struct ms_we_puppet_gl *gl,
		       const float mvp[16], GLuint tex_id,
		       int tex_fmt, const float color[4]);

/*
 * ms_we_puppet_destroy - 释放 Puppet 全部 CPU 与 OpenGL 资源
 * @p: Puppet 句柄，可为 NULL
 *
 * 线程安全: 若已调用 ms_we_puppet_upload_gl，需在持 GL 上下文线程释放。
 */
void ms_we_puppet_destroy(struct ms_we_puppet *p);

#endif /* MATERIAL_SHELL_WE_PUPPET_H */
