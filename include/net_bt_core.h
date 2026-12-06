/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_NET_BT_CORE_H
#define MATERIAL_SHELL_NET_BT_CORE_H

#include <stdbool.h>
#include <stddef.h>

#define MS_MAX_WIFI_APS		32	/* 附近 Wi-Fi 热点列表最大条目数 */
#define MS_MAX_BT_DEVS		32	/* 蓝牙设备列表最大条目数 */

/*
 * struct ms_wifi_ap - 单个附近 Wi-Fi 热点扫描快照
 * @ssid:     热点名称（UTF-8，已去重）
 * @security: 加密方式（如 "WPA2" / "WPA3" / "" 表示开放）
 * @signal:   信号强度百分比（0..100）
 * @in_use:   true 表示当前已连接该热点
 * @saved:    true 表示 NetworkManager 中已有该热点的已存配置
 */
struct ms_wifi_ap {
	char	ssid[128];
	char	security[48];
	int	signal;
	bool	in_use;
	bool	saved;
};

/*
 * struct ms_net_snapshot - 网络与 Wi-Fi 实时状态快照
 * @nm_available:  true 表示主机安装了 nmcli 且 NetworkManager 可用
 * @has_wifi:      是否检测到无线网卡
 * @wifi_enabled:  Wi-Fi 射频是否已开启
 * @active_name:   当前主活跃连接名称（Wi-Fi SSID 或有线连接名）
 * @active_type:   活跃连接类型（"wifi" / "ethernet" / ""）
 * @active_dev:    活跃网络接口名（如 "wlan0" / "enp4s0"）
 * @active_ip:     当前活跃接口的 IPv4 地址（空串表示未获取）
 * @aps:           去重排序后的附近 Wi-Fi 热点数组
 * @ap_cnt:        有效热点数量（<= MS_MAX_WIFI_APS）
 */
struct ms_net_snapshot {
	bool			nm_available;
	bool			has_wifi;
	bool			wifi_enabled;
	char			active_name[128];
	char			active_type[32];
	char			active_dev[64];
	char			active_ip[64];
	struct ms_wifi_ap	aps[MS_MAX_WIFI_APS];
	size_t			ap_cnt;
};

/*
 * struct ms_bt_dev - 单个蓝牙设备状态快照
 * @mac:       设备蓝牙 MAC 地址（如 "AA:BB:CC:DD:EE:FF"）
 * @name:      设备显示名称
 * @icon:      BlueZ 图标提示（如 "audio-headphones" / "input-mouse"）
 * @paired:    true 表示已配对
 * @connected: true 表示当前已连接
 * @battery:   电量百分比（0..100，-1 表示未知）
 */
struct ms_bt_dev {
	char	mac[32];
	char	name[128];
	char	icon[48];
	bool	paired;
	bool	connected;
	int	battery;
};

/*
 * struct ms_bt_snapshot - 蓝牙适配器与设备列表实时快照
 * @has_bt:     主机是否存在蓝牙硬件与 bluetoothctl
 * @powered:    蓝牙控制器当前是否已开启
 * @ctrl_name:  蓝牙适配器名称
 * @devs:       已配对与已发现蓝牙设备数组（已连接 > 已配对 > 新发现）
 * @dev_cnt:    有效设备数量（<= MS_MAX_BT_DEVS）
 */
struct ms_bt_snapshot {
	bool			has_bt;
	bool			powered;
	char			ctrl_name[128];
	struct ms_bt_dev	devs[MS_MAX_BT_DEVS];
	size_t			dev_cnt;
};

/*
 * ms_net_probe - 探测 NetworkManager 活跃网络、IP 与附近 Wi-Fi 热点
 * @out:    输出网络快照结构体，非 NULL
 * @rescan: true 时先请求无线网卡重新扫描热点（耗时较长，建议在后台线程调用）
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是（仅读写调用方 @out 与子进程管道）。
 */
int ms_net_probe(struct ms_net_snapshot *out, bool rescan);

/*
 * ms_net_set_wifi_enabled - 切换主机 Wi-Fi 无线射频开关
 * @enable: true 开启，false 关闭
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_net_set_wifi_enabled(bool enable);

/*
 * ms_net_connect_wifi - 连接指定 Wi-Fi 热点（支持已存配置或密码连接）
 * @ssid:     目标热点名称，非 NULL
 * @password: 可选连接密码（NULL 或空串表示直接连接已存配置或开放热点）
 * @err:      可选错误详情输出缓冲，可为 NULL
 * @err_cap:  错误缓冲字节容量
 *
 * 返回值: 0 连接成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_net_connect_wifi(const char *ssid, const char *password,
			char *err, size_t err_cap);

/*
 * ms_net_disconnect - 断开指定网络接口或连接名称
 * @dev_or_conn: 接口名或连接名，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_net_disconnect(const char *dev_or_conn);

/*
 * ms_net_forget_wifi - 删除已保存的 Wi-Fi 连接配置
 * @ssid: 热点连接名，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_net_forget_wifi(const char *ssid);

/*
 * ms_bt_probe - 探测蓝牙适配器状态与已配对/已发现设备列表
 * @out: 输出蓝牙快照结构体，非 NULL
 *
 * 先经 /sys/class/bluetooth 快速预检，无硬件时零延迟返回且不阻塞。
 *
 * 返回值: 0 成功；-EINVAL 参数非法。
 * 线程安全: 是。
 */
int ms_bt_probe(struct ms_bt_snapshot *out);

/*
 * ms_bt_set_power - 切换蓝牙控制器电源开关
 * @on: true 上电开启，false 关闭
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_bt_set_power(bool on);

/*
 * ms_bt_scan_once - 执行一次短暂的蓝牙发现扫描（建议在后台线程调用）
 * @timeout_sec: 扫描秒数（钳位在 2..12 秒）
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_bt_scan_once(int timeout_sec);

/*
 * ms_bt_connect - 配对（如需要）、信任并连接指定蓝牙设备
 * @mac:     设备 MAC 地址，非 NULL
 * @err:     可选错误输出缓冲，可为 NULL
 * @err_cap: 错误缓冲容量
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_bt_connect(const char *mac, char *err, size_t err_cap);

/*
 * ms_bt_disconnect - 断开指定蓝牙设备
 * @mac: 设备 MAC 地址，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_bt_disconnect(const char *mac);

/*
 * ms_bt_remove - 取消配对并移除指定蓝牙设备
 * @mac: 设备 MAC 地址，非 NULL
 *
 * 返回值: 0 成功；负 errno 失败。
 * 线程安全: 是。
 */
int ms_bt_remove(const char *mac);

#endif /* MATERIAL_SHELL_NET_BT_CORE_H */
