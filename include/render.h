/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_RENDER_H
#define MATERIAL_SHELL_RENDER_H

#include <stdbool.h>
#include <stddef.h>

#include "config.h"
#include "palette.h"

/*
 * ms_render_generated_dir - 获取并创建 ~/.config/material-shell/generated 路径
 * @buf: 接收目录路径的缓冲区，非 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENAMETOOLONG 路径截断；-EIO 创建失败。
 * 线程安全: 否。
 */
int ms_render_generated_dir(char *buf, size_t cap);

/*
 * ms_render_all_to - 在指定根目录生成全套 Waybar 与 Niri 配置文件
 * @base_dir: 输出根目录（自动创建 waybar/ 与 niri/ 子目录），非 NULL
 * @cfg:      当前用户配置，非 NULL
 * @pal:      已生成的 Material 3 色板，非 NULL
 *
 * 生成文件：
 *   <base_dir>/waybar/colors.css
 *   <base_dir>/waybar/style.css
 *   <base_dir>/waybar/config.jsonc
 *   <base_dir>/niri/material-shell.kdl
 *   <base_dir>/mako/config
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 写盘失败；-ENAMETOOLONG 路径超长。
 * 线程安全: 否（文件 I/O）。
 */
int ms_render_all_to(const char *base_dir, const struct ms_config *cfg,
		     const struct ms_palette *pal);

/*
 * ms_render_apply - 生成默认配置并刷新 ~/.config/material-shell/generated
 * @cfg: 当前用户配置，非 NULL
 * @pal: 已生成的 Material 3 色板，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_render_apply(const struct ms_config *cfg, const struct ms_palette *pal);

/*
 * ms_render_deploy_user - 将当前主题部署到 ~/.config/waybar 与 ~/.config/niri
 * @cfg: 当前用户配置，非 NULL
 * @pal: 已生成的 Material 3 色板，非 NULL
 *
 * 仅在用户显式点击部署或传入 --deploy 时调用：
 * 写入 ~/.config/waybar/{colors.css,style.css,config.jsonc} 与
 * ~/.config/niri/material-shell.kdl；若 ~/.config/niri/config.kdl 尚不存在，
 * 才生成最小默认配置并 include material-shell.kdl，绝不覆盖已有 niri 配置。
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_render_deploy_user(const struct ms_config *cfg,
			  const struct ms_palette *pal);

/*
 * ms_render_app_icon_svg - 获取内嵌的 Material Shell 应用矢量图标 SVG 文本
 *
 * 返回值: 静态只读的 NUL 结尾 UTF-8 SVG 字符串，调用方无需释放。
 * 线程安全: 是。
 */
const char *ms_render_app_icon_svg(void);

/*
 * ms_render_ensure_default_wallpaper - 确保用户壁纸目录存在内置默认静态壁纸
 * @out: 接收已落盘默认壁纸路径的缓冲区，可为 NULL
 * @cap: 缓冲区容量（字节）
 *
 * 若 ~/Pictures/Wallpapers/default.png 尚不存在，自动从安装目录或源码目录的
 * share/gamut/wallpapers/default.png 复制一份。
 *
 * 返回值: 0 成功并保证文件存在；负 errno 失败或未找到随包默认壁纸。
 * 线程安全: 否。
 */
int ms_render_ensure_default_wallpaper(char *out, size_t cap);

/*
 * ms_render_ensure_self_icon - 幂等同步应用 SVG 图标与 .desktop 到用户目录
 *
 * 将内嵌 Material 3 齿轮 SVG 写入
 * $XDG_DATA_HOME/icons/hicolor/scalable/apps/<MS_APP_ID>.svg；若系统与用户
 * 目录均未安装 <MS_APP_ID>.desktop，则自动写入用户目录并指向当前可执行文件，
 * 使未执行 make install 时任务栏 (Dock)、应用启动器与 GTK4 窗口均正常显图。
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_render_ensure_self_icon(void);

/*
 * ms_is_niri_session - 检测当前进程是否运行在真实或嵌套 Niri 会话中
 *
 * 返回值: true 环境变量 NIRI_SOCKET 非空；false 非 Niri 会话。
 * 线程安全: 是。
 */
bool ms_is_niri_session(void);

/*
 * ms_bar_is_running - 检查托管预览 Waybar 或当前 Niri 原生顶栏是否存活
 *
 * 返回值: true 顶栏进程仍在运行；false 未运行或已退出。
 * 线程安全: 否。
 */
bool ms_bar_is_running(void);

/*
 * ms_bar_launch - 启动（或重启）独立配置下的预览 Waybar 进程
 *
 * 使用 ~/.config/material-shell/generated/waybar/{config.jsonc,style.css}
 * 启动 Waybar，并将 PID 记录在 ~/.cache/material-shell/waybar.pid。
 *
 * 返回值: 0 成功；-ENOENT 未安装 waybar 或配置缺失；-EIO 启动失败。
 * 线程安全: 否。
 */
int ms_bar_launch(void);

/*
 * ms_bar_stop - 优雅停止由 material-shell 托管的预览 Waybar 进程
 *
 * 仅向 ~/.cache/material-shell/waybar.pid 记录的进程发送 SIGTERM，
 * 不会影响用户手动运行的其他 Waybar 实例。
 *
 * 返回值: 0 成功（含未运行状态）；负 errno 失败。
 * 线程安全: 否。
 */
int ms_bar_stop(void);

/*
 * ms_bar_reload - 根据变更类型热重载或重启顶栏、任务栏及浮层主题
 * @need_restart: true 表示 config.jsonc 布局变更需重启；false 仅发 SIGUSR2
 *
 * 同步向运行中的 --dock / --launcher / --calendar 发送 SIGUSR2；
 * 在 Niri 会话中自动热重载原生 Waybar 与 Niri 视觉配置。
 *
 * 返回值: 0 成功（未运行时视为无操作）；负 errno 失败。
 * 线程安全: 否。
 */
int ms_bar_reload(bool need_restart);

/*
 * ms_render_use_niri_modules - 判断当前配置与会话是否输出原生 niri 模块
 * @cfg: 当前用户配置，非 NULL
 *
 * 返回值: true 用 niri/workspaces 与 niri/window；false 用 Plasma 预览。
 * 线程安全: 是。
 */
bool ms_render_use_niri_modules(const struct ms_config *cfg);

/*
 * ms_wallpaper_set_transition_hook - 注册守护进程内直调壁纸圆形过渡钩子
 * @fn: 过渡启动回调（传入目标壁纸路径），传入 NULL 表示注销
 * @ud: 透传给 @fn 的用户上下文
 *
 * 避免 shell-daemon 自身轮换壁纸时向自身 Unix 套接字发起阻塞自连。
 * 线程安全: 否（仅主线程初始化/销毁阶段调用）。
 */
void ms_wallpaper_set_transition_hook(void (*fn)(const char *path, void *ud),
				      void *ud);

/*
 * ms_wallpaper_apply_swaybg_now - 立即切换底层 swaybg 静态壁纸（无过渡幕布）
 * @path: 壁纸常规文件绝对路径（UTF-8），非 NULL
 *
 * 供冷启动及 --wall-fade 幕布背后静默替换底层壁纸调用。
 *
 * 返回值: 0 成功；-EINVAL/-ENOENT/-EIO 失败。
 * 线程安全: 否。
 */
int ms_wallpaper_apply_swaybg_now(const char *path);

/*
 * ms_wallpaper_apply_desktop - 直接将指定图片设为当前桌面会话壁纸
 * @path: 壁纸常规文件绝对路径（UTF-8），非 NULL
 *
 * 会话适配策略：
 *   - Niri 会话（存在 NIRI_SOCKET）：若存在上一张不同静态壁纸，自动拉起
 *     零常驻内存的 --wall-fade 交叉淡入淡出过渡，并在幕布后静默替换 swaybg；
 *   - KDE Plasma 会话：调用 plasma-apply-wallpaperimage @path。
 *
 * 返回值: 0 已下发更换指令；-EINVAL 参数非法；-ENOENT 文件或工具缺失；
 *         -EIO 子进程启动失败。
 * 线程安全: 否。
 */
int ms_wallpaper_apply_desktop(const char *path);

#endif /* MATERIAL_SHELL_RENDER_H */
