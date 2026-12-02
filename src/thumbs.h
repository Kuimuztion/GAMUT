/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_THUMBS_H
#define MATERIAL_SHELL_THUMBS_H

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * ms_thumb_load_cached - 线程安全加载或生成磁盘缓存缩略图
 * @path:           原图绝对路径（UTF-8），非 NULL
 * @w:              目标宽度（像素，> 0）
 * @h:              目标高度（像素，> 0）
 * @preserve_alpha: true 以 PNG 保留透明通道；false 以 JPEG 高速缓存壁纸
 *
 * 按 (路径, mtime, w, h) 计算 FNV-1a 64 位哈希，优先命中
 * ~/.cache/material-shell/thumbs/ 磁盘缓存，未命中时缩放解码并原子写入。
 * 调用者负责对返回的 GdkPixbuf 执行 g_object_unref()。
 *
 * 返回值: 新建的 GdkPixbuf 指针；解码失败返回 NULL。
 * 线程安全: 是（使用进程+线程唯一临时文件原子重命名，无共享可变状态）。
 */
GdkPixbuf *ms_thumb_load_cached(const char *path, int w, int h,
				bool preserve_alpha);

/*
 * ms_thumb_cache_path - 计算给定图片与尺寸对应的缓存文件路径（供测试与诊断）
 * @path:           原图绝对路径，非 NULL
 * @w:              目标宽度
 * @h:              目标高度
 * @preserve_alpha: 是否使用 PNG 格式
 * @buf:            输出路径缓冲区，非 NULL
 * @cap:            缓冲区容量（字节）
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 截断；-EIO 创建缓存目录失败。
 * 线程安全: 是。
 */
int ms_thumb_cache_path(const char *path, int w, int h, bool preserve_alpha,
			char *buf, size_t cap);

#endif /* MATERIAL_SHELL_THUMBS_H */
