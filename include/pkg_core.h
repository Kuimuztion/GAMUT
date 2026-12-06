/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_PKG_CORE_H
#define MATERIAL_SHELL_PKG_CORE_H

#include <stdbool.h>
#include <stddef.h>

/*
 * enum ms_pkg_backend - 自动探测到的主机系统包管理器后端
 * @MS_PKG_NONE:   未检测到已知包管理器
 * @MS_PKG_DNF5:   Fedora / RHEL 新一代 DNF5
 * @MS_PKG_DNF:    Fedora / RHEL 传统 DNF
 * @MS_PKG_PACMAN: Arch / Manjaro / CachyOS Pacman
 * @MS_PKG_APT:    Debian / Ubuntu / Mint APT
 * @MS_PKG_ZYPPER: openSUSE Zypper
 * @MS_PKG_EMERGE: Gentoo Portage (emerge)
 * @MS_PKG_APK:    Alpine Linux APK
 * @MS_PKG_XBPS:   Void Linux XBPS
 */
enum ms_pkg_backend {
	MS_PKG_NONE	= 0,
	MS_PKG_DNF5	= 1,
	MS_PKG_DNF	= 2,
	MS_PKG_PACMAN	= 3,
	MS_PKG_APT	= 4,
	MS_PKG_ZYPPER	= 5,
	MS_PKG_EMERGE	= 6,
	MS_PKG_APK	= 7,
	MS_PKG_XBPS	= 8,
};

/*
 * enum ms_pkg_action - 需要系统提权执行的包管理事务类型
 * @MS_PKG_ACT_UPGRADE_ALL: 更新全部可用系统软件包
 * @MS_PKG_ACT_INSTALL:     安装指定名称的软件包
 * @MS_PKG_ACT_REMOVE:      卸载指定名称的软件包
 */
enum ms_pkg_action {
	MS_PKG_ACT_UPGRADE_ALL	= 0,
	MS_PKG_ACT_INSTALL	= 1,
	MS_PKG_ACT_REMOVE	= 2,
};

/*
 * struct ms_pkg_item - 单条软件包展示元数据
 * @name:      软件包名（不含架构后缀，供安装/卸载传参）
 * @version:   版本号或变更版本（如 "1.2.3-1"）
 * @summary:   简短描述或仓库来源
 * @installed: true 表示本机已安装该软件包
 */
struct ms_pkg_item {
	char	name[128];
	char	version[96];
	char	summary[224];
	bool	installed;
};

/*
 * struct ms_pkg_list - 软件包查询结果动态数组
 * @items: 动态分配的数组指针，可为 NULL（count == 0）
 * @count: 当前有效条目数；不变量: count <= cap
 * @cap:   当前已分配容量
 */
struct ms_pkg_list {
	struct ms_pkg_item	*items;
	size_t			count;
	size_t			cap;
};

/*
 * ms_pkg_progress_fn - 包管理事务实时进度与日志回调（在工作线程调用）
 * @progress: [0.0, 1.0] 确定进度，或 < 0.0 表示不确定波浪态
 * @line:     单行实时日志文本（UTF-8），非 NULL
 * @user_data: 调用方上下文指针
 */
typedef void (*ms_pkg_progress_fn)(double progress, const char *line,
				   void *user_data);

/*
 * ms_pkg_detect_backend - 自动检测当前 Linux 发行版的原生包管理器
 *
 * 按 dnf5 -> dnf -> pacman -> apt-get -> zypper -> emerge -> apk -> xbps
 * 顺序探测 PATH 中的可执行程序，绝不硬编码特定发行版。
 *
 * 返回值: 检测到的 enum ms_pkg_backend（未知时返回 MS_PKG_NONE）。
 * 线程安全: 是。
 */
enum ms_pkg_backend ms_pkg_detect_backend(void);

/*
 * ms_pkg_backend_name - 获取包管理器后端的人类可读名称（如 "DNF5" / "APT"）
 * @b: 包管理器枚举值
 *
 * 返回值: 只读静态字符串，永不为 NULL。
 * 线程安全: 是。
 */
const char *ms_pkg_backend_name(enum ms_pkg_backend b);

/*
 * ms_pkg_list_init - 初始化空软件包列表
 * @list: 目标列表，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_pkg_list_init(struct ms_pkg_list *list);

/*
 * ms_pkg_list_destroy - 释放软件包列表占用的全部内存
 * @list: 目标列表，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 否（须由拥有者调用）。
 */
void ms_pkg_list_destroy(struct ms_pkg_list *list);

/*
 * ms_pkg_check_updates - 查询当前系统可更新的软件包列表（无需提权）
 * @b:   目标包管理器后端
 * @out: 输出软件包列表（函数内自动清空既有内容），非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_pkg_check_updates(enum ms_pkg_backend b, struct ms_pkg_list *out);

/*
 * ms_pkg_search - 在系统软件仓库中按关键字搜索软件包（无需提权）
 * @b:     目标包管理器后端
 * @query: 搜索关键词，非 NULL 且非空
 * @out:   输出软件包列表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_pkg_search(enum ms_pkg_backend b, const char *query,
		  struct ms_pkg_list *out);

/*
 * ms_pkg_parse_search_output - 解析包管理器搜索命令的标准输出文本
 * @b:   目标包管理器后端
 * @txt: 命令标准输出字符串，非 NULL
 * @out: 输出软件包列表，非 NULL
 *
 * 兼容 DNF5 制表符分隔、DNF4 " : "、APT/APK " - " 及 Pacman 双行格式，并自动
 * 跳过仓库加载与 OpenPGP 提示噪声及重复架构条目。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_pkg_parse_search_output(enum ms_pkg_backend b, const char *txt,
				struct ms_pkg_list *out);

/*
 * ms_pkg_mark_installed - 批量检测列表中各软件包是否已安装于本机
 * @b:    目标包管理器后端
 * @list: 待标注 installed 字段的软件包列表，非 NULL
 *
 * 按发行版原生查询工具（rpm -q / pacman -Qq / dpkg-query 等）批量探测，
 * 避免逐包 fork 导致搜索延迟。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_pkg_mark_installed(enum ms_pkg_backend b, struct ms_pkg_list *list);

/*
 * ms_pkg_strip_ansi - 清除终端输出中的 ANSI CSI 与 OSC 控制序列
 * @src: 原始终端字符串，非 NULL
 * @dst: 清洗后输出缓冲区，非 NULL
 * @cap: 输出缓冲区容量（字节）
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_pkg_strip_ansi(const char *src, char *dst, size_t cap);

/*
 * ms_pkg_list_installed - 列出主机已安装的软件包列表（无需提权）
 * @b:   目标包管理器后端
 * @out: 输出软件包列表，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_pkg_list_installed(enum ms_pkg_backend b, struct ms_pkg_list *out);

/*
 * ms_pkg_parse_progress_line - 从包管理器输出行中提取 0.0..1.0 进度百分比
 * @line: 单行标准输出文本，非 NULL
 *
 * 识别常见格式如 "[ 3/10]"、"(2/8)"、"65%" 等。
 *
 * 返回值: [0.0, 1.0] 成功解析；< 0.0 表示该行不含进度信息。
 * 线程安全: 是。
 */
double ms_pkg_parse_progress_line(const char *line);

/*
 * ms_pkg_has_nopasswd_sudo - 检测当前用户是否已配置对应包管理器的免密 sudo
 * @b: 目标包管理器后端
 *
 * 通过只读 `sudo -n -l` 探测，绝不触发交互密码提示或阻塞；若用户已执行
 * scripts/setup-pkg-sudo.sh，将返回 true。
 *
 * 返回值: true 可免密执行；false 需回退 pkexec 图形密码框。
 * 线程安全: 是。
 */
bool ms_pkg_has_nopasswd_sudo(enum ms_pkg_backend b);

/*
 * ms_pkg_run_action - 执行系统软件包更新/安装/卸载事务
 * @b:         目标包管理器后端
 * @act:       事务类型（更新全部 / 安装 / 卸载）
 * @pkg_name:  安装或卸载时的软件包名（UPGRADE_ALL 时可为 NULL）
 * @cb:        可选实时进度与日志回调，可为 NULL
 * @user_data: 回调用户指针
 *
 * 若已配置对应包管理器的免密 sudo（scripts/setup-pkg-sudo.sh）则优先通过
 * `sudo -n` 免密执行，否则自动回退系统 `pkexec` 图形认证框。全部参数经字符
 * 白名单校验后以 argv 数组直传，绝不经由 shell 拼接。
 *
 * 返回值: 0 事务成功完成；负 errno 失败或用户取消授权。
 * 线程安全: 是（建议在后台工作线程调用）。
 */
int ms_pkg_run_action(enum ms_pkg_backend b, enum ms_pkg_action act,
		      const char *pkg_name, ms_pkg_progress_fn cb,
		      void *user_data);

#endif /* MATERIAL_SHELL_PKG_CORE_H */
