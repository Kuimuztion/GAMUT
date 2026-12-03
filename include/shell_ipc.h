/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_IPC_H
#define MATERIAL_SHELL_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * ms_shell_sock_path - 获取统一常驻壳层守护的本地 Unix 套接字路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 优先使用 $XDG_RUNTIME_DIR/material-shell-daemon.sock，
 * 若未设置则回退至 /tmp/material-shell-daemon-<uid>.sock。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径截断。
 * 线程安全: 是。
 */
int ms_shell_sock_path(char *buf, size_t cap);

/*
 * ms_shell_pid_path - 获取统一常驻壳层守护的 PID 文件路径
 * @buf: 接收路径的缓冲区，非 NULL
 * @cap: 缓冲区字节容量
 *
 * 路径为 ~/.cache/material-shell/shell-daemon.pid，并确保父目录存在。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 创建目录失败；-ENAMETOOLONG 截断。
 * 线程安全: 否（依赖 GLib 缓存目录初始化）。
 */
int ms_shell_pid_path(char *buf, size_t cap);

/*
 * ms_shell_ipc_send_to - 向指定 Unix 套接字发送单行控制指令并等待短响应
 * @sock_path: 目标 Unix 流式套接字路径，非 NULL
 * @cmd:       指令字符串（如 "calendar"/"launcher"/"reload"/"gamma"/"ping"）
 * @resp:      可选响应接收缓冲区（可为 NULL）
 * @resp_cap:  响应缓冲区字节容量
 *
 * 内置 200ms 读写超时，防止异常僵尸套接字阻塞调用方。
 *
 * 返回值: true 指令发送且收到有效应答；false 守护未运行或通信失败。
 * 线程安全: 是。
 */
bool ms_shell_ipc_send_to(const char *sock_path, const char *cmd,
			  char *resp, size_t resp_cap);

/*
 * ms_shell_ipc_send - 向默认统一常驻壳层守护发送单行控制指令
 * @cmd: 指令字符串，非 NULL
 *
 * 返回值: true 成功送达常驻守护并获应答；false 守护未运行。
 * 线程安全: 是。
 */
bool ms_shell_ipc_send(const char *cmd);

/*
 * ms_shell_daemon_is_running - 毫秒级探测统一壳层守护是否存活
 *
 * 返回值: true 存活；false 未运行。
 * 线程安全: 是。
 */
bool ms_shell_daemon_is_running(void);

/*
 * ms_tune_allocator - 启动期调优 glibc 内存分配器以遏制多线程 Arena 膨胀
 *
 * 将并发 Arena 上限压低至 2 并把 mmap/trim 阈值锁定在 128 KiB，避免后台解码
 * 线程（壁纸资产、缩略图、GStreamer 视频帧）分裂出多个 64 MiB 匿名区滞留内存。
 *
 * 返回值: 无。
 * 线程安全: 否（须在 main() 入口创建任何线程前调用）。
 */
void ms_tune_allocator(void);

/*
 * ms_trim_heap - 通知 glibc 内存分配器将空闲堆页立即归还给操作系统
 *
 * 适用于图标扫描、缩略图批量解码或 4x SSAA 渲染结束后主动收缩常驻内存。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_trim_heap(void);

/*
 * ms_ascii_fmt_double - 免疫 LC_NUMERIC 的定点小数格式化
 * @buf: 输出缓冲区，非 NULL
 * @cap: 缓冲区容量（建议 >= 32）
 * @fmt: g_ascii_formatd 兼容格式串（如 "%.2f" / "%.3f"）
 * @val: 待格式化双精度浮点数
 *
 * 始终使用 ASCII 句点 '.' 作为小数点，避免德/法等逗号小数 locale 生成非法的
 * Waybar CSS、Niri KDL 或显示器 mode 字符串。
 *
 * 返回值: @buf 起始指针（异常时写入 "0"）。
 * 线程安全: 是。
 */
const char *ms_ascii_fmt_double(char *buf, size_t cap,
				const char *fmt, double val);

/*
 * ms_parse_ascii_floats - 免疫 LC_NUMERIC 解析空白分隔的浮点向量串
 * @s:     输入文本（如 "0.5 1.0 -0.25"），可为 NULL
 * @out:   输出浮点数组，非 NULL
 * @max_n: 最多解析元素数
 *
 * 适用于 Wallpaper Engine JSON/Shader 中的空格分隔浮点字段，避免逗号小数
 * locale 下 sscanf("%f") 截断小数位。
 *
 * 返回值: 实际成功解析的浮点数个数（0..max_n）。
 * 线程安全: 是。
 */
int ms_parse_ascii_floats(const char *s, float *out, int max_n);

/*
 * ms_fit_fbo_size - 在保持原始宽高比的前提下将 FBO 尺寸钳位至显存上限
 * @want_w:     期望渲染宽度（像素）
 * @want_h:     期望渲染高度（像素）
 * @max_dim:    长边最大像素上限（如 3840 或 1920）
 * @max_pixels: 总像素面积上限（0 表示不限面积）
 * @out_w:      输出等比缩放后的宽度（>= 16），非 NULL
 * @out_h:      输出等比缩放后的高度（>= 16），非 NULL
 *
 * 兼容 1080p/2K/4K、带鱼屏与竖屏（1080x1920 等）：未超限时原样透传；超限时
 * 同步缩放宽高，避免独立钳位破坏屏幕纵横比导致画面拉伸变形。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_fit_fbo_size(int want_w, int want_h, int max_dim,
		     int64_t max_pixels, int *out_w, int *out_h);

#endif /* MATERIAL_SHELL_IPC_H */
