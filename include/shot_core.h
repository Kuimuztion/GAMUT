/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_SHOT_CORE_H
#define MATERIAL_SHELL_SHOT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 截屏单次捕获可枚举的最大显示输出数量 */
#define MS_SHOT_MAX_OUTPUTS	16
/* 框选区域最小有效逻辑边长（像素），用于过滤误触单击 */
#define MS_SHOT_MIN_DRAG_PX	4.0
/* 截屏文件默认保存子目录（位于用户图片目录下） */
#define MS_SHOT_SUBDIR		"Screenshots"

/*
 * struct ms_shot_image - 内存中已规范化的 ARGB32 截屏图像
 * @pixels:      像素数组（小端 0xFFRRGGBB，与 Cairo ARGB32 一致），
 *               由 ms_shot_image_free() 释放
 * @width:       图像宽度（像素，>= 0）
 * @height:      图像高度（像素，>= 0）
 * @scale:       来源输出缩放倍数（>= 1）
 * @output_name: 来源 Wayland 输出名（如 "HDMI-A-1"），可为空串
 */
struct ms_shot_image {
	uint32_t	*pixels;
	int		width;
	int		height;
	int		scale;
	char		output_name[64];
};

/*
 * struct ms_shot_shm_desc - 原始 Wayland SHM 帧缓冲描述
 * @src:      只读像素字节首地址，非 NULL
 * @format:   enum wl_shm_format 像素格式枚举值
 * @width:    帧宽度（像素，> 0）
 * @height:   帧高度（像素，> 0）
 * @stride:   每行字节跨度（须 >= width * 4）
 * @y_invert: 为 true 时按垂直镜像翻转写入目标行
 */
struct ms_shot_shm_desc {
	const uint8_t	*src;
	uint32_t	format;
	int		width;
	int		height;
	int		stride;
	bool		y_invert;
};

/*
 * struct ms_shot_rect - 图像缓冲坐标下的整数裁剪矩形
 * @x: 左上角 X 坐标（像素，0 <= x < buf_w）
 * @y: 左上角 Y 坐标（像素，0 <= y < buf_h）
 * @w: 裁剪宽度（像素，> 0 且 x + w <= buf_w）
 * @h: 裁剪高度（像素，> 0 且 y + h <= buf_h）
 */
struct ms_shot_rect {
	int	x;
	int	y;
	int	w;
	int	h;
};

/*
 * struct ms_shot_drag - 冻结遮罩画布上的逻辑拖拽参数
 * @x0:     拖拽起点逻辑 X 坐标
 * @y0:     拖拽起点逻辑 Y 坐标
 * @x1:     拖拽终点逻辑 X 坐标
 * @y1:     拖拽终点逻辑 Y 坐标
 * @area_w: 遮罩画布逻辑宽度（> 0）
 * @area_h: 遮罩画布逻辑高度（> 0）
 */
struct ms_shot_drag {
	double	x0;
	double	y0;
	double	x1;
	double	y1;
	double	area_w;
	double	area_h;
};

/*
 * ms_shot_image_free - 释放截屏图像内存并清零结构体
 * @img: 目标图像指针，允许为 NULL
 *
 * 线程安全: 调用者须保证同一 @img 独占访问。
 */
void ms_shot_image_free(struct ms_shot_image *img);

/*
 * ms_shot_convert_shm_to_argb32 - 将 Wayland SHM 帧转换为不透明 ARGB32
 * @desc: 源 SHM 帧参数，非 NULL
 * @out:  输出图像结构体，非 NULL；成功后由调用者调用 ms_shot_image_free()
 *
 * 返回值: 0 成功；-EINVAL 参数或格式不支持；-ENOMEM 内存不足。
 * 线程安全: 是（纯内存计算）。
 */
int ms_shot_convert_shm_to_argb32(const struct ms_shot_shm_desc *desc,
				  struct ms_shot_image *out);

/*
 * ms_shot_capture_output - 通过 zwlr_screencopy_manager_v1 静默捕获当前屏幕
 * @overlay_cursor: 为 true 时将鼠标指针合成进截屏帧，否则不包含指针
 * @out:            输出图像结构体，非 NULL；成功后须由调用者释放
 *
 * 说明: 该函数仅使用只读 Wayland screencopy 协议，不创建任何窗口、
 * 遮罩或输入抓取，不会触发 wl_pointer.leave 或打断悬停浮层。
 *
 * 返回值: 0 成功；负 errno 表示连接、协议或拷贝失败。
 * 线程安全: 否（内部建立独立短生命周期 Wayland 连接，建议在主线程调用）。
 */
int ms_shot_capture_output(bool overlay_cursor, struct ms_shot_image *out);

/*
 * ms_shot_calc_crop - 将画布逻辑拖拽矩形映射并钳位到缓冲像素坐标
 * @drag:  拖拽起止点与画布逻辑尺寸，非 NULL
 * @buf_w: 原始截屏缓冲宽度（像素，> 0）
 * @buf_h: 原始截屏缓冲高度（像素，> 0）
 * @out:   输出的像素裁剪矩形，非 NULL
 *
 * 返回值: true 裁剪有效；false 表示选区过小（误触单击）或参数非法。
 * 线程安全: 是。
 */
bool ms_shot_calc_crop(const struct ms_shot_drag *drag, int buf_w, int buf_h,
		       struct ms_shot_rect *out);

/*
 * ms_shot_crop_image - 从内存截屏图像裁剪出子矩形
 * @src:  源图像，非 NULL 且像素有效
 * @rect: 像素裁剪矩形，非 NULL 且完全位于 @src 范围内
 * @dst:  目标子图像，非 NULL；成功后由调用者调用 ms_shot_image_free()
 *
 * 返回值: 0 成功；-EINVAL 参数越界；-ENOMEM 内存不足。
 * 线程安全: 是。
 */
int ms_shot_crop_image(const struct ms_shot_image *src,
		       const struct ms_shot_rect *rect,
		       struct ms_shot_image *dst);

/*
 * ms_shot_make_path - 生成防覆盖的截屏 PNG 保存路径并确保目录存在
 * @dir: 目标目录；若为 NULL 则默认使用 ~/Pictures/Screenshots
 * @out: 输出路径缓冲区，非 NULL
 * @cap: 缓冲区容量（字节，须 >= 32）
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 创建目录失败；-ENOSPC 路径过长。
 * 线程安全: 否（依赖本地时间与文件系统冲突探测）。
 */
int ms_shot_make_path(const char *dir, char *out, size_t cap);

/*
 * ms_shot_save_png - 将内存 ARGB32 图像以原子方式编码保存为 PNG 文件
 * @img:  待保存图像，非 NULL
 * @path: 目标 PNG 文件路径，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 编码或写盘失败。
 * 线程安全: 是（针对不同 @path）。
 */
int ms_shot_save_png(const struct ms_shot_image *img, const char *path);

/*
 * ms_shot_copy_clipboard - 异步将 PNG 文件复制到 Wayland 剪贴板
 * @png_path: 已落盘的 PNG 文件路径，非 NULL
 *
 * 说明: 调用 wl-copy --type image/png（经 Niri ext/wlr data-control 协议），
 * 不弹出窗口、不抢占焦点或悬停状态。
 *
 * 返回值: 0 已成功拉起复制；负 errno 表示文件打开或进程启动失败。
 * 线程安全: 是。
 */
int ms_shot_copy_clipboard(const char *png_path);

#endif /* MATERIAL_SHELL_SHOT_CORE_H */
