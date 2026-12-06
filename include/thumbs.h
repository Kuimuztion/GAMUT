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

/*
 * ms_png_probe_size - 仅读 24 字节 PNG IHDR 头快速探测宽高（零解码开销）
 * @path:  PNG 文件路径，非 NULL
 * @w_out: 可选输出宽度（像素），可为 NULL
 * @h_out: 可选输出高度（像素），可为 NULL
 *
 * 直接校验 PNG 魔数并读取 IHDR 块，绕过外置沙盒图像解码器，耗时微秒级。
 *
 * 返回值: true 为合法 PNG 且宽高有效；false 非 PNG 或读取失败。
 * 线程安全: 是。
 */
bool ms_png_probe_size(const char *path, int *w_out, int *h_out);

/*
 * ms_png_load_pixbuf - 纯 C libpng 直解 PNG 为 8-bit RGBA GdkPixbuf
 * @path: PNG 文件绝对路径，非 NULL
 *
 * 自动展开调色板、灰度、低位深、16-bit 与 tRNS 透明块，绕过 Glycin 外部
 * 沙盒进程与 memfd 开销，显著降低内存与延迟。调用者负责 g_object_unref()。
 *
 * 返回值: 新建 RGBA GdkPixbuf；非 PNG 或解码失败返回 NULL。
 * 线程安全: 是。
 */
GdkPixbuf *ms_png_load_pixbuf(const char *path);

/*
 * ms_png_load_scaled - 纯 C libpng 解码并缩放 PNG 至目标尺寸
 * @path:            PNG 文件绝对路径，非 NULL
 * @w:               目标最大宽度（> 0）
 * @h:               目标最大高度（> 0）
 * @preserve_aspect: true 等比缩放适配框内；false 精确拉伸至 w x h
 *
 * 返回值: 新建 RGBA GdkPixbuf；非 PNG 或解码失败返回 NULL。
 * 线程安全: 是。
 */
GdkPixbuf *ms_png_load_scaled(const char *path, int w, int h,
			      bool preserve_aspect);

/*
 * ms_png_save_pixbuf - 纯 C libpng 写出 8-bit PNG（可选写入 comment 文本块）
 * @pb:      待保存的 RGB 或 RGBA GdkPixbuf，非 NULL
 * @path:    目标 PNG 文件路径，非 NULL
 * @comment: 可选 tEXt::comment 文本指纹内容，可为 NULL 或空串
 *
 * 返回值: true 写入成功；false 写入失败。
 * 线程安全: 是。
 */
bool ms_png_save_pixbuf(const GdkPixbuf *pb, const char *path,
			const char *comment);

#endif /* MATERIAL_SHELL_THUMBS_H */
