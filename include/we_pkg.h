/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_WE_PKG_H
#define MATERIAL_SHELL_WE_PKG_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

/* Wallpaper Engine .tex 纹理格式枚举（与 common_fragment.h 对齐） */
enum ms_we_tex_fmt {
	MS_WE_TEX_RGBA8	= 0,	/* 原始 32 位 RGBA8888 或解码后 RGBA */
	MS_WE_TEX_DXT5	= 4,	/* S3TC DXT5 / BC3 压缩纹理 */
	MS_WE_TEX_DXT3	= 6,	/* S3TC DXT3 / BC2 压缩纹理 */
	MS_WE_TEX_DXT1	= 7,	/* S3TC DXT1 / BC1 压缩纹理 */
	MS_WE_TEX_RG8	= 8,	/* 双通道 RG88 纹理 */
	MS_WE_TEX_R8	= 9,	/* 单通道 R8 遮罩纹理 */
};

/* Wallpaper Engine .tex 标志位掩码 */
#define MS_WE_TEX_FLAG_NEAREST	(1U << 0)	/* 禁用线性过滤（邻近采样） */
#define MS_WE_TEX_FLAG_CLAMP	(1U << 1)	/* UV 边缘钳位（否则平铺） */
#define MS_WE_TEX_FLAG_SPRITE	(1U << 2)	/* 包含 TEXS 精灵帧动画表 */

/*
 * struct ms_we_pkg_entry - PKGV 归档内单个文件索引项
 * @name:   归档内归一化相对路径（堆分配，归 pkg 释放）
 * @offset: 相对数据区起始位置的字节偏移
 * @size:   文件载荷字节数
 */
struct ms_we_pkg_entry {
	char		*name;
	uint32_t	offset;
	uint32_t	size;
};

/*
 * struct ms_we_vfs - Wallpaper Engine 场景虚拟文件系统
 * @pkg_fd:      已打开的 scene.pkg 文件描述符（无归档时为 -1）
 * @pkg_size:    scene.pkg 总字节长度
 * @data_offset: PKGV 文件数据区起始偏移
 * @entries:     归档条目数组，可为 NULL
 * @entry_cnt:   归档条目总数
 * @index:       归一化小写路径 -> 条目索引（GINT_TO_POINTER）哈希表
 * @item_dir:    壁纸项目目录（用于读取未打包文件）
 * @assets_dir:  Wallpaper Engine 公共 assets 目录（用于读取内置着色器/纹理）
 *
 * 查找优先级：scene.pkg > item_dir > assets_dir。
 * 生命周期：成对使用 ms_we_vfs_open / ms_we_vfs_close。
 */
struct ms_we_vfs {
	int			pkg_fd;
	uint64_t		pkg_size;
	uint64_t		data_offset;
	struct ms_we_pkg_entry	*entries;
	size_t			entry_cnt;
	GHashTable		*index;
	char			item_dir[MS_PATH_MAX];
	char			assets_dir[MS_PATH_MAX];
};

/*
 * struct ms_we_sprite_frame - TEXS 精灵表单个动画帧参数
 * @image_id:  所属图像索引
 * @frametime: 当前帧持续时长（秒）
 * @x:         帧左上角像素 X 坐标
 * @y:         帧左上角像素 Y 坐标
 * @wx:        帧宽度向量 X（支持旋转精灵）
 * @wy:        帧宽度向量 Y
 * @hx:        帧高度向量 X
 * @hy:        帧高度向量 Y
 */
struct ms_we_sprite_frame {
	uint32_t	image_id;
	float		frametime;
	float		x;
	float		y;
	float		wx;
	float		wy;
	float		hx;
	float		hy;
};

/*
 * struct ms_we_tex - 解码后的 Wallpaper Engine 纹理对象（可直接上传 OpenGL）
 * @fmt:         像素或 S3TC 压缩格式（enum ms_we_tex_fmt）
 * @flags:       MS_WE_TEX_FLAG_* 位掩码
 * @tex_w:       纹理实际存储宽度（像素，压缩格式通常 4 字节对齐）
 * @tex_h:       纹理实际存储高度（像素）
 * @img_w:       有效画面宽度（像素，用于计算 UV 有效比例）
 * @img_h:       有效画面高度（像素）
 * @data:        解码/解压后的 mip0 像素或压缩块数据（malloc 分配）
 * @data_size:   @data 字节长度
 * @frames:      可选精灵动画帧表（malloc 分配，无精灵帧时为 NULL）
 * @frame_cnt:   精灵帧数量
 * @sheet_w:     精灵图集标称宽度（TEXS0003 提供，否则取 tex_w）
 * @sheet_h:     精灵图集标称高度（TEXS0003 提供，否则取 tex_h）
 *
 * 生命周期：由 ms_we_tex_decode 填充，调用 ms_we_tex_destroy 释放。
 */
struct ms_we_tex {
	enum ms_we_tex_fmt		fmt;
	uint32_t			flags;
	uint32_t			tex_w;
	uint32_t			tex_h;
	uint32_t			img_w;
	uint32_t			img_h;
	uint8_t				*data;
	size_t				data_size;
	struct ms_we_sprite_frame	*frames;
	uint32_t			frame_cnt;
	uint32_t			sheet_w;
	uint32_t			sheet_h;
};

/*
 * ms_we_vfs_open - 打开场景虚拟文件系统并索引可选的 scene.pkg
 * @vfs:        待初始化的 VFS 结构体，非 NULL
 * @item_dir:   动态壁纸项目目录路径，非 NULL
 * @assets_dir: 可选 Wallpaper Engine 公共 assets 目录路径（可为 NULL 或空串）
 *
 * 返回值: 0 成功（即使不含 scene.pkg 也可通过目录回退访问）；-EINVAL 参数非法；
 *         -EIO scene.pkg 头部损坏；-ENOMEM 内存不足。
 * 线程安全: 否（初始化阶段调用）。
 */
int ms_we_vfs_open(struct ms_we_vfs *vfs, const char *item_dir,
		   const char *assets_dir);

/*
 * ms_we_vfs_close - 关闭 VFS 并释放索引表与文件描述符
 * @vfs: 目标 VFS 结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_vfs_close(struct ms_we_vfs *vfs);

/*
 * ms_we_vfs_read - 从 VFS 读取指定相对路径的完整字节内容
 * @vfs:      已打开的 VFS，非 NULL
 * @relpath:  资源相对路径（如 "scene.json" / "shaders/common.h"），非 NULL
 * @data_out: 输出堆分配缓冲区（末尾额外附带 '\0' 方便文本解析），调用方 free()
 * @len_out:  可选输出有效字节长度（不含额外 '\0'），可为 NULL
 *
 * 拒绝包含 ".." 目录穿越段的路径。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOENT 未找到；-EIO 读错；-ENOMEM 无内存。
 * 线程安全: 是（基于 pread 与只读哈希表）。
 */
int ms_we_vfs_read(const struct ms_we_vfs *vfs, const char *relpath,
		   uint8_t **data_out, size_t *len_out);

/*
 * ms_we_tex_decode - 解析 Wallpaper Engine .tex 二进制缓冲区并解压 mip0
 * @raw:     .tex 原始字节数据，非 NULL
 * @raw_len: @raw 字节长度
 * @out:     输出解码后的纹理结构，非 NULL
 *
 * 支持 TEXV0005 / TEXI0001 / TEXB0001..0004、LZ4 压缩、RGBA8/RG8/R8/DXT1/3/5、
 * 内嵌 FreeImage PNG/JPEG/WebP/GIF（通过 GdkPixbufLoader 解码）以及
 * TEXS0002 / TEXS0003 精灵动画帧表。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EBADMSG 损坏或不支持；-ENOMEM 内存不足。
 * 线程安全: 是。
 */
int ms_we_tex_decode(const uint8_t *raw, size_t raw_len,
		     struct ms_we_tex *out);

/*
 * ms_we_tex_min_bytes - 计算指定格式与像素尺寸上传 GPU 所需的最小合法字节数
 * @fmt: 纹理像素或 S3TC 压缩格式
 * @w:   纹理存储宽度（像素）
 * @h:   纹理存储高度（像素）
 *
 * 用于拦截畸形/截断的 .tex 载荷，防止 glTexImage2D / glCompressedTexImage2D
 * 越界读取堆内存触发段错误。
 *
 * 返回值: 最小合法字节数；尺寸为 0 或乘法溢出时返回 0。
 * 线程安全: 是。
 */
size_t ms_we_tex_min_bytes(enum ms_we_tex_fmt fmt, uint32_t w, uint32_t h);

/*
 * ms_we_tex_destroy - 释放 ms_we_tex 内部像素与精灵帧缓冲区
 * @tex: 目标纹理结构，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否。
 */
void ms_we_tex_destroy(struct ms_we_tex *tex);

#endif /* MATERIAL_SHELL_WE_PKG_H */
