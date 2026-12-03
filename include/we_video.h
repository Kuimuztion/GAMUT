/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WE_VIDEO_H
#define MATERIAL_SHELL_WE_VIDEO_H

#include <epoxy/gl.h>
#include <stdbool.h>
#include <stdint.h>

/* 不透明的视频解码器句柄（内置 GStreamer playbin3 + appsink，零外部工具） */
struct ms_we_video;

/*
 * struct ms_we_video_gl - 单 OpenGL 上下文（单显示器）视频渲染资源
 * @prog:       编译好的全屏 YUV(I420)/RGBA 着色器程序
 * @vao:        空顶点数组对象（gl_VertexID 全屏三角形/四边形）
 * @tex_y:      Y 亮度平面（I420）或完整 RGBA 纹理句柄
 * @tex_u:      U 色度平面纹理句柄（仅 I420 使用）
 * @tex_v:      V 色度平面纹理句柄（仅 I420 使用）
 * @pbo:        双缓冲异步像素解包缓冲区（消除 4K 纹理上传主线程停顿）
 * @pbo_cap:    每个 PBO 当前已分配字节数
 * @pbo_idx:    当前轮换使用的 PBO 下标（0/1）
 * @tex_w:      当前已分配的纹理宽度（像素）
 * @tex_h:      当前已分配的纹理高度（像素）
 * @tex_fmt:    当前纹理像素格式（0=RGBA, 1=I420, 2=NV12）
 * @u_scale:    cover 裁剪 UV 缩放 uniform 位置
 * @u_offset:   cover 裁剪 UV 偏移 uniform 位置
 * @u_fmt:      像素格式分支 uniform 位置（0=RGBA, 1=I420, 2=NV12）
 * @u_tex_y:    Y/RGBA 采样器 uniform 位置
 * @u_tex_u:    U（I420）或交织 UV（NV12）采样器 uniform 位置
 * @u_tex_v:    V 采样器 uniform 位置（仅 I420 使用）
 * @last_seq:   本上下文最近一次已上传的视频帧序号
 * @ready:      GL 资源是否已成功初始化
 *
 * 生命周期：在对应 GtkGLArea realize/render 时初始化，unrealize 时调用
 * ms_we_video_gl_destroy 清理，杜绝跨 GL 上下文共享 VAO。
 */
struct ms_we_video_gl {
	GLuint		prog;
	GLuint		vao;
	GLuint		tex_y;
	GLuint		tex_u;
	GLuint		tex_v;
	GLuint		pbo[2];
	size_t		pbo_cap;
	int		pbo_idx;
	int		tex_w;
	int		tex_h;
	int		tex_fmt;
	GLint		u_scale;
	GLint		u_offset;
	GLint		u_fmt;
	GLint		u_tex_y;
	GLint		u_tex_u;
	GLint		u_tex_v;
	uint64_t	last_seq;
	bool		ready;
};

/*
 * ms_we_video_create - 启动内置无声循环视频解码管线（零外部播放器）
 * @video_path: 视频文件绝对路径（MP4 / WebM / MKV 等），非 NULL
 *
 * 仅开启视频解码（禁用音频与字幕流），通过 appsink 零转换接收 I420 平面
 * （或回退 RGBA）并利用 GStreamer segment seek 实现无缝循环。
 *
 * 返回值: 新建的解码器句柄；文件无效或管线初始化失败返回 NULL。
 * 线程安全: 否（须在 GLib 主线程创建与销毁）。
 */
struct ms_we_video *ms_we_video_create(const char *video_path);

/*
 * ms_we_video_destroy - 停止解码管线并释放帧缓冲与互斥锁
 * @v: 解码器句柄，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须在 GLib 主线程调用）。
 */
void ms_we_video_destroy(struct ms_we_video *v);

/*
 * ms_we_video_has_new_frame - 查询自上次查询以来是否解码出新视频帧
 * @v:        解码器句柄，可为 NULL
 * @last_seq: 调用方维护的已渲染帧序号（仅读不改，上传时由 render 更新）
 *
 * 返回值: true 表示有更新帧待渲染；false 表示无新帧。
 * 线程安全: 是。
 */
bool ms_we_video_has_new_frame(struct ms_we_video *v, uint64_t last_seq);

/*
 * ms_we_video_gl_destroy - 释放单个 OpenGL 上下文中的视频纹理与着色器
 * @gl: 目标 GL 状态结构体，可为 NULL（须在对应 GL 上下文当前化后调用）
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_video_gl_destroy(struct ms_we_video_gl *gl);

/*
 * ms_we_video_render - 在当前 OpenGL 帧缓冲中以 cover 等比铺满渲染当前帧
 * @v:      解码器句柄，非 NULL
 * @gl:     当前显示器的独立 GL 状态结构体，非 NULL
 * @view_w: 视口宽度（像素）
 * @view_h: 视口高度（像素）
 *
 * 返回值: 无。
 * 线程安全: 否（须在持有对应 GL 上下文的渲染回调中调用）。
 */
void ms_we_video_render(struct ms_we_video *v, struct ms_we_video_gl *gl,
			int view_w, int view_h);

#endif /* MATERIAL_SHELL_WE_VIDEO_H */
