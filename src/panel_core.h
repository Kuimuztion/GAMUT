/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_PANEL_CORE_H
#define MATERIAL_SHELL_PANEL_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

#define MS_NOTIF_MAX_ITEMS	120	/* 通知历史最大保留条数 */
#define MS_CLIP_MAX_ITEMS	100	/* 剪贴板历史最大保留条数 */
#define MS_CLIP_MAX_TEXT	262144	/* 单条剪贴板文本最大字节数 */

/*
 * enum ms_panel_tab - 左上角统一快捷面板（方案 A）的三个功能标签页
 * @MS_PANEL_TAB_NOTIF:   通知中心（历史通知汇总与勿扰开关）
 * @MS_PANEL_TAB_CLIP:    剪贴板历史（文本与图片缩略图一键复制）
 * @MS_PANEL_TAB_DEVICES: 设备与存储（磁盘分区及 USB/Android 连接状态）
 */
enum ms_panel_tab {
	MS_PANEL_TAB_NOTIF	= 0,
	MS_PANEL_TAB_CLIP	= 1,
	MS_PANEL_TAB_DEVICES	= 2,
};

/* ---------- 1. 通知中心历史数据模型 ---------- */

/*
 * struct ms_notif_item - 单条桌面通知历史记录
 * @id:       单调递增的内部唯一编号（用于单条删除）
 * @ts:       收到通知时的本地 Unix 时间戳（秒）
 * @urgency:  紧急级别（0=低，1=普通，2=重要）
 * @app_name: 发送通知的应用名称
 * @summary:  通知标题摘要
 * @body:     通知正文内容
 */
struct ms_notif_item {
	uint64_t	id;
	int64_t		ts;
	int		urgency;
	char		app_name[96];
	char		summary[256];
	char		body[1024];
};

/*
 * struct ms_notif_store - 内存与磁盘持久化通知历史表（按最新优先排序）
 * @items:   动态分配的通知数组，所有权归本结构所有
 * @count:   当前条目数（0 .. MS_NOTIF_MAX_ITEMS）
 * @cap:     当前分配容量
 * @next_id: 下一条分配的单调编号
 */
struct ms_notif_store {
	struct ms_notif_item	*items;
	size_t			count;
	size_t			cap;
	uint64_t		next_id;
};

/*
 * ms_notif_store_init - 初始化空通知历史存储
 * @st: 目标存储结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是（仅操作传入对象）。
 */
void ms_notif_store_init(struct ms_notif_store *st);

/*
 * ms_notif_store_destroy - 释放通知历史存储持有的全部内存
 * @st: 目标存储结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_notif_store_destroy(struct ms_notif_store *st);

/*
 * ms_notif_store_clear - 清空全部通知历史条目
 * @st: 目标存储结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_notif_store_clear(struct ms_notif_store *st);

/*
 * ms_notif_store_push - 将一条新通知头插至历史列表顶部（自动去重与截断）
 * @st:      目标存储结构体，非 NULL
 * @app:     应用名（可为 NULL）
 * @summary: 通知标题（可为 NULL）
 * @body:    通知正文（可为 NULL）
 * @urgency: 紧急级别（0/1/2）
 * @ts:      Unix 时间戳（<= 0 时自动取当前时间）
 *
 * 若与顶部条目完全一致且时间间隔 <= 2 秒，则原地刷新时间戳不重复插入。
 *
 * 返回值: true 表示新增或更新了记录；false 表示参数空或内存不足。
 * 线程安全: 是（仅操作传入对象）。
 */
bool ms_notif_store_push(struct ms_notif_store *st, const char *app,
			 const char *summary, const char *body,
			 int urgency, int64_t ts);

/*
 * ms_notif_store_remove - 按唯一编号删除单条通知历史
 * @st: 目标存储结构体，非 NULL
 * @id: 目标通知编号
 *
 * 返回值: true 已找到并删除；false 未找到。
 * 线程安全: 是。
 */
bool ms_notif_store_remove(struct ms_notif_store *st, uint64_t id);

/*
 * ms_notif_store_parse_mako_json - 解析 makoctl history -j 输出并合入历史
 * @st:   目标存储结构体，非 NULL
 * @json: makoctl history -j 返回的 JSON 数组文本，可为 NULL
 *
 * 返回值: 成功导入的新通知条数。
 * 线程安全: 是。
 */
size_t ms_notif_store_parse_mako_json(struct ms_notif_store *st,
				      const char *json);

/*
 * ms_notif_store_load_from - 从指定 INI 文件加载通知历史
 * @path: 源文件路径，非 NULL
 * @st:   目标存储结构体（先清空），非 NULL
 *
 * 文件不存在时返回 0 并保持空表。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 读取异常。
 * 线程安全: 否（文件 I/O）。
 */
int ms_notif_store_load_from(const char *path, struct ms_notif_store *st);

/*
 * ms_notif_store_save_to - 将通知历史原子写入指定 INI 文件
 * @path: 目标文件路径，非 NULL
 * @st:   待保存存储结构体，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 写入失败。
 * 线程安全: 否（文件 I/O）。
 */
int ms_notif_store_save_to(const char *path, const struct ms_notif_store *st);

/*
 * ms_notif_store_load - 从 ~/.cache/material-shell/notif-history.ini 加载
 * @st: 目标存储结构体，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_notif_store_load(struct ms_notif_store *st);

/*
 * ms_notif_store_save - 保存至 ~/.cache/material-shell/notif-history.ini
 * @st: 待保存存储结构体，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_notif_store_save(const struct ms_notif_store *st);

/* ---------- 2. 剪贴板历史数据模型（支持文本 + 图片 PNG） ---------- */

/*
 * enum ms_clip_kind - 剪贴板条目数据类型
 * @MS_CLIP_TEXT:  UTF-8 文本或代码片段
 * @MS_CLIP_IMAGE: PNG 图片（磁盘缓存原图，界面显示缩略图）
 */
enum ms_clip_kind {
	MS_CLIP_TEXT	= 0,
	MS_CLIP_IMAGE	= 1,
};

/*
 * struct ms_clip_item - 单条剪贴板历史记录
 * @id:       单调递增唯一编号
 * @ts:       复制时间戳（秒）
 * @kind:     条目类型（文本或图片）
 * @pinned:   true 表示已置顶（排在顶部且不受自动淘汰影响）
 * @hash:     内容 64 位 FNV-1a 哈希（用于 O(N) 去重）
 * @text:     文本内容堆字符串（MS_CLIP_TEXT 时非 NULL，由 store 释放）
 * @img_path: 图片缓存 PNG 绝对路径（MS_CLIP_IMAGE 时非空）
 * @byte_len: 原始字节长度
 */
struct ms_clip_item {
	uint64_t		id;
	int64_t			ts;
	enum ms_clip_kind	kind;
	bool			pinned;
	uint64_t		hash;
	char			*text;
	char			img_path[MS_PATH_MAX];
	size_t			byte_len;
};

/*
 * struct ms_clip_store - 剪贴板历史列表（置顶优先，其余按最近复制倒序）
 * @items:   动态分配的剪贴板条目数组
 * @count:   当前条目数（0 .. MS_CLIP_MAX_ITEMS）
 * @cap:     数组容量
 * @next_id: 下一条分配的单调编号
 */
struct ms_clip_store {
	struct ms_clip_item	*items;
	size_t			count;
	size_t			cap;
	uint64_t		next_id;
};

/*
 * ms_clip_store_init - 初始化空剪贴板历史存储
 * @st: 目标存储结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_clip_store_init(struct ms_clip_store *st);

/*
 * ms_clip_store_destroy - 释放剪贴板历史内存（不删除磁盘缓存图片）
 * @st: 目标存储结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_clip_store_destroy(struct ms_clip_store *st);

/*
 * ms_clip_store_clear - 清空剪贴板历史（保留或删除置顶项并清理无主图片）
 * @st:           目标存储结构体，可为 NULL
 * @keep_pinned:  true 保留已置顶条目；false 全部清空
 *
 * 返回值: 无。
 * 线程安全: 否（可能删除缓存 PNG 文件）。
 */
void ms_clip_store_clear(struct ms_clip_store *st, bool keep_pinned);

/*
 * ms_clip_hash_bytes - 计算剪贴板任意字节块的 64 位 FNV-1a 哈希值
 * @data: 数据指针（len > 0 时非 NULL）
 * @len:  字节长度
 *
 * 返回值: 64 位哈希指纹。
 * 线程安全: 是。
 */
uint64_t ms_clip_hash_bytes(const void *data, size_t len);

/*
 * ms_clip_store_add_text - 写入一条文本剪贴记录（自动去重并置前）
 * @st:   目标存储结构体，非 NULL
 * @text: UTF-8 文本内容，非 NULL（纯空白将自动忽略）
 * @ts:   时间戳（<= 0 时自动取当前时间）
 *
 * 返回值: true 表示列表发生变化；false 表示忽略或内存不足。
 * 线程安全: 是（仅操作传入对象）。
 */
bool ms_clip_store_add_text(struct ms_clip_store *st, const char *text,
			    int64_t ts);

/*
 * ms_clip_store_add_image - 写入一条 PNG 图片剪贴记录并缓存图片文件
 * @st:      目标存储结构体，非 NULL
 * @png:     PNG 二进制内容，非 NULL
 * @len:     字节长度（> 0）
 * @img_dir: 图片缓存目录（NULL 时默认用 ~/.cache/material-shell/clipboard）
 * @ts:      时间戳（<= 0 时自动取当前时间）
 *
 * 返回值: true 表示列表发生变化；false 表示失败或参数非法。
 * 线程安全: 否（写盘缓存 PNG）。
 */
bool ms_clip_store_add_image(struct ms_clip_store *st, const void *png,
			     size_t len, const char *img_dir, int64_t ts);

/*
 * ms_clip_store_toggle_pin - 切换指定剪贴板条目的置顶状态并重排顺序
 * @st: 目标存储结构体，非 NULL
 * @id: 目标条目编号
 *
 * 返回值: true 切换成功；false 未找到条目。
 * 线程安全: 是。
 */
bool ms_clip_store_toggle_pin(struct ms_clip_store *st, uint64_t id);

/*
 * ms_clip_store_remove - 删除指定剪贴板条目（图片条目一并删除缓存 PNG）
 * @st: 目标存储结构体，非 NULL
 * @id: 目标条目编号
 *
 * 返回值: true 删除成功；false 未找到条目。
 * 线程安全: 否（可能删除缓存图片）。
 */
bool ms_clip_store_remove(struct ms_clip_store *st, uint64_t id);

/*
 * ms_clip_store_load_from - 从指定 INI 文件加载剪贴板历史
 * @path: 源文件路径，非 NULL
 * @st:   目标存储结构体（先清空），非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 读取异常。
 * 线程安全: 否。
 */
int ms_clip_store_load_from(const char *path, struct ms_clip_store *st);

/*
 * ms_clip_store_save_to - 将剪贴板历史原子写入指定 INI 文件
 * @path: 目标文件路径，非 NULL
 * @st:   待保存存储结构体，非 NULL
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-EIO 写入失败。
 * 线程安全: 否。
 */
int ms_clip_store_save_to(const char *path, const struct ms_clip_store *st);

/*
 * ms_clip_store_load - 从默认缓存目录加载剪贴板历史
 * @st: 目标存储结构体，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_clip_store_load(struct ms_clip_store *st);

/*
 * ms_clip_store_save - 保存剪贴板历史至默认缓存目录
 * @st: 待保存存储结构体，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 否。
 */
int ms_clip_store_save(const struct ms_clip_store *st);

/* ---------- 3. 设备与磁盘分区探测模型 ---------- */

/*
 * enum ms_usb_dev_kind - 外接 USB 设备分类
 * @MS_USB_PHONE:   智能手机/平板（Android / iPhone，含 MTP/PTP/ADB）
 * @MS_USB_STORAGE: U 盘 / 移动硬盘 / 读卡器
 * @MS_USB_INPUT:   键盘 / 鼠标 / 手柄等 HID 输入外设
 * @MS_USB_AUDIO:   USB 耳机 / 声卡 / 麦克风
 * @MS_USB_OTHER:   其他 USB 外设
 */
enum ms_usb_dev_kind {
	MS_USB_PHONE	= 0,
	MS_USB_STORAGE	= 1,
	MS_USB_INPUT	= 2,
	MS_USB_AUDIO	= 3,
	MS_USB_OTHER	= 4,
};

/*
 * enum ms_phone_conn_state - 设备（尤其是 Android 手机）连接状态
 * @MS_CONN_USB_ONLY:   已接入 USB，但仅充电或尚未在手机端开启文件传输
 * @MS_CONN_MTP_READY:  已连接成功（MTP/PTP 文件传输已挂载，可直接浏览）
 * @MS_CONN_ADB_READY:  已连接成功（USB 调试已授权就绪）
 * @MS_CONN_ADB_UNAUTH: 已接入 USB（ADB 调试待手机端点击确认授权）
 * @MS_CONN_ACTIVE:     常规 USB 外设已就绪连接
 */
enum ms_phone_conn_state {
	MS_CONN_USB_ONLY	= 0,
	MS_CONN_MTP_READY	= 1,
	MS_CONN_ADB_READY	= 2,
	MS_CONN_ADB_UNAUTH	= 3,
	MS_CONN_ACTIVE		= 4,
};

/*
 * struct ms_part_info - 单个磁盘分区的空间与挂载信息
 * @name:       内核设备名（如 "nvme0n1p3" / "sda1"）
 * @dev_path:   设备节点路径（如 "/dev/sda1"）
 * @disk_model: 所属物理磁盘型号（如 "KingFast"）
 * @label:      文件系统卷标
 * @mountpoint: 当前挂载路径（未挂载时为空串）
 * @fstype:     文件系统类型（如 "btrfs" / "ext4" / "vfat" / "ntfs"）
 * @tran:       所属磁盘总线类型（如 "nvme" / "sata" / "usb"）
 * @size_bytes: 分区总容量（字节）
 * @used_bytes: 已用空间（字节）
 * @avail_bytes: 剩余可用空间（字节）
 * @use_pct:    已用百分比（0..100，未知或未挂载为 -1）
 * @removable:  是否为可移动/USB 存储设备
 * @mounted:    当前是否已挂载到文件系统路径
 */
struct ms_part_info {
	char		name[64];
	char		dev_path[96];
	char		disk_model[128];
	char		label[128];
	char		mountpoint[256];
	char		fstype[32];
	char		tran[32];
	uint64_t	size_bytes;
	uint64_t	used_bytes;
	uint64_t	avail_bytes;
	int		use_pct;
	bool		removable;
	bool		mounted;
};

/*
 * struct ms_usb_dev_info - 单个已连接的 USB 外设或手机信息
 * @bus_id:     sysfs 总线编号（如 "3-2"）
 * @vid:        4 位十六进制厂商 ID（小写，如 "2717"）
 * @pid:        4 位十六进制产品 ID（小写）
 * @vendor:     厂商名称（优先读 sysfs，缺失时按内置常见手机厂商表回退）
 * @product:    设备型号/产品名（如 "Xiaomi 14" / "Pixel 9"）
 * @serial:     设备序列号（可选）
 * @mount_uri:  若已通过 GVFS MTP/PTP 挂载则为打开 URI（如 "mtp://..."）
 * @kind:       设备类型（enum ms_usb_dev_kind）
 * @conn_state: 连接就绪状态（enum ms_phone_conn_state）
 */
struct ms_usb_dev_info {
	char				bus_id[32];
	char				vid[8];
	char				pid[8];
	char				vendor[128];
	char				product[128];
	char				serial[96];
	char				mount_uri[256];
	enum ms_usb_dev_kind		kind;
	enum ms_phone_conn_state	conn_state;
};

/*
 * struct ms_dev_snapshot - 当前系统全部存储分区与外接 USB 设备快照
 * @parts:      分区数组，由本结构持有所有权
 * @part_count: 分区数量
 * @usb:        外接 USB / 手机设备数组，由本结构持有所有权
 * @usb_count:  外接设备数量
 */
struct ms_dev_snapshot {
	struct ms_part_info	*parts;
	size_t			part_count;
	struct ms_usb_dev_info	*usb;
	size_t			usb_count;
};

/*
 * ms_dev_snapshot_init - 初始化空设备与分区快照
 * @snap: 目标快照结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dev_snapshot_init(struct ms_dev_snapshot *snap);

/*
 * ms_dev_snapshot_destroy - 释放设备快照内部所有动态数组
 * @snap: 目标快照结构体，可为 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dev_snapshot_destroy(struct ms_dev_snapshot *snap);

/*
 * ms_dev_parse_lsblk_json - 解析 lsblk -J -b JSON 为分区列表
 * @json: lsblk JSON 输出文本，可为 NULL
 * @snap: 目标快照结构体，非 NULL
 *
 * 自动继承父磁盘的 model / tran / rm 属性，过滤 zram/loop 虚拟噪声。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是。
 */
int ms_dev_parse_lsblk_json(const char *json, struct ms_dev_snapshot *snap);

/*
 * ms_dev_scan_usb_sysfs - 扫描指定 USB sysfs 目录识别外接设备与手机型号
 * @sysfs_root: USB 设备目录路径（生产环境为 "/sys/bus/usb/devices"），非 NULL
 * @snap:       目标快照结构体，非 NULL
 *
 * 自动跳过根集线器与 USB Hub（class 09），按接口类与厂商 ID 识别 Android/
 * 智能手机、存储、音频与输入设备，无需任何外部命令行依赖。
 *
 * 返回值: 0 成功；-EINVAL 参数非法；-ENOMEM 内存不足。
 * 线程安全: 是（仅执行只读文件访问）。
 */
int ms_dev_scan_usb_sysfs(const char *sysfs_root, struct ms_dev_snapshot *snap);

/*
 * ms_dev_merge_gio_mounts - 合入 gio mount -li 输出以标注 MTP/PTP 连接状态
 * @text: gio mount -li 纯文本输出，可为 NULL
 * @snap: 目标快照结构体，非 NULL
 *
 * 将已挂载的 mtp:// / gphoto2:// / afc:// 手机状态升级为 MS_CONN_MTP_READY
 * 并填充 mount_uri，支持面板一键打开手机文件目录。
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dev_merge_gio_mounts(const char *text, struct ms_dev_snapshot *snap);

/*
 * ms_dev_merge_adb_devices - 合入可选 adb devices -l 输出标注调试授权状态
 * @text: adb devices -l 纯文本输出，可为 NULL
 * @snap: 目标快照结构体，非 NULL
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dev_merge_adb_devices(const char *text, struct ms_dev_snapshot *snap);

/*
 * ms_dev_snapshot_collect - 完整采集当前主机的全部分区与 USB/手机连接状态
 * @snap: 输出快照结构体（会先清空旧数据），非 NULL
 *
 * 适合在后台工作线程调用，绝不阻塞 GTK 主循环。
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是（针对独立 @snap 实例可安全在后台线程调用）。
 */
int ms_dev_snapshot_collect(struct ms_dev_snapshot *snap);

/*
 * ms_dev_format_bytes - 将字节数格式化为人类可读容量字符串（如 "476.9 GB"）
 * @bytes: 原始字节数
 * @buf:   输出缓冲区，非 NULL
 * @cap:   缓冲区容量
 *
 * 返回值: 无。
 * 线程安全: 是。
 */
void ms_dev_format_bytes(uint64_t bytes, char *buf, size_t cap);

#endif /* MATERIAL_SHELL_PANEL_CORE_H */
