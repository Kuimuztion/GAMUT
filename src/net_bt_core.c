/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * net_bt_core.c - NetworkManager (nmcli) 与 BlueZ (bluetoothctl) 控制后端
 *
 * 设计要点：
 *   - 全程通过 g_spawn_sync 传递显式 argv 数组执行，绝不经由 shell 拼接
 *     SSID、密码或 MAC 地址，杜绝命令注入风险。
 *   - 蓝牙探测前先检查 /sys/class/bluetooth 存在性，无适配器时零延迟返回。
 *   - 所有导出接口均无全局可变状态，可在后台工作线程安全并发调用。
 */
#include <errno.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net_bt_core.h"

static void copy_str(char *dst, size_t cap, const char *src)
{
	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	g_strlcpy(dst, src, cap);
}

static bool run_cmd_capture(char *const *argv, char **stdout_out,
			    char **stderr_out)
{
	gint status = 0;
	gboolean ok;

	ok = g_spawn_sync(NULL, (char **)argv, NULL,
			  G_SPAWN_SEARCH_PATH, NULL, NULL,
			  stdout_out, stderr_out, &status, NULL);
	if (!ok)
		return false;
	return g_spawn_check_wait_status(status, NULL);
}

/* ---------- NetworkManager (nmcli) 后端 ---------- */

/* 解析 nmcli -t 转义冒号（\: -> :）并切分出至多 max_f 个字段 */
static size_t split_nm_terse(const char *line, char fields[][128],
			     size_t max_f)
{
	size_t f = 0;
	size_t pos = 0;
	const char *p = line;

	if (max_f == 0)
		return 0;
	fields[0][0] = '\0';
	while (*p && f < max_f) {
		if (*p == '\\' && p[1] == ':') {
			if (pos + 1 < 128)
				fields[f][pos++] = ':';
			p += 2;
			continue;
		}
		if (*p == ':') {
			fields[f][pos] = '\0';
			++f;
			pos = 0;
			if (f < max_f)
				fields[f][0] = '\0';
			++p;
			continue;
		}
		if (pos + 1 < 128)
			fields[f][pos++] = *p;
		++p;
	}
	if (f < max_f) {
		fields[f][pos] = '\0';
		++f;
	}
	return f;
}

static void probe_active_net(struct ms_net_snapshot *out)
{
	char *argv_act[] = {
		"nmcli", "-t", "-f", "NAME,TYPE,DEVICE",
		"connection", "show", "--active", NULL
	};
	char *txt = NULL;
	char **lines;
	int i;

	if (!run_cmd_capture(argv_act, &txt, NULL) || !txt) {
		g_free(txt);
		return;
	}
	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines && lines[i]; ++i) {
		char f[3][128];

		if (lines[i][0] == '\0')
			continue;
		if (split_nm_terse(lines[i], f, 3) < 3)
			continue;
		if (strcmp(f[1], "loopback") == 0 ||
		    strcmp(f[1], "bridge") == 0)
			continue;
		copy_str(out->active_name, sizeof(out->active_name), f[0]);
		copy_str(out->active_type, sizeof(out->active_type), f[1]);
		copy_str(out->active_dev, sizeof(out->active_dev), f[2]);
		break;
	}
	g_strfreev(lines);
	g_free(txt);

	if (out->active_dev[0] != '\0') {
		char *argv_ip[] = {
			"nmcli", "-t", "-g", "IP4.ADDRESS",
			"device", "show", out->active_dev, NULL
		};

		if (run_cmd_capture(argv_ip, &txt, NULL) && txt) {
			char *nl = strchr(txt, '\n');

			if (nl)
				*nl = '\0';
			g_strstrip(txt);
			copy_str(out->active_ip, sizeof(out->active_ip), txt);
		}
		g_free(txt);
	}
}

static GHashTable *collect_saved_wifi(void)
{
	GHashTable *set = g_hash_table_new_full(g_str_hash, g_str_equal,
						g_free, NULL);
	char *argv[] = {
		"nmcli", "-t", "-f", "NAME,TYPE", "connection", "show", NULL
	};
	char *txt = NULL;
	char **lines;
	int i;

	if (!run_cmd_capture(argv, &txt, NULL) || !txt) {
		g_free(txt);
		return set;
	}
	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines && lines[i]; ++i) {
		char f[2][128];

		if (split_nm_terse(lines[i], f, 2) < 2)
			continue;
		if (strcmp(f[1], "802-11-wireless") == 0 && f[0][0] != '\0')
			g_hash_table_add(set, g_strdup(f[0]));
	}
	g_strfreev(lines);
	g_free(txt);
	return set;
}

static int cmp_wifi_ap(const void *a, const void *b)
{
	const struct ms_wifi_ap *pa = a;
	const struct ms_wifi_ap *pb = b;

	if (pa->in_use != pb->in_use)
		return pa->in_use ? -1 : 1;
	if (pa->saved != pb->saved)
		return pa->saved ? -1 : 1;
	return pb->signal - pa->signal;
}

static void probe_wifi_aps(struct ms_net_snapshot *out, bool rescan)
{
	char *argv_list[] = {
		"nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY",
		"device", "wifi", "list",
		"--rescan", rescan ? "yes" : "no", NULL
	};
	char *txt = NULL;
	char **lines;
	GHashTable *saved;
	int i;

	if (!run_cmd_capture(argv_list, &txt, NULL) || !txt) {
		g_free(txt);
		return;
	}
	saved = collect_saved_wifi();
	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines && lines[i]; ++i) {
		char f[4][128];
		bool in_use;
		int sig;
		size_t j;
		bool dup = false;

		if (lines[i][0] == '\0')
			continue;
		if (split_nm_terse(lines[i], f, 4) < 3)
			continue;
		if (f[1][0] == '\0')
			continue;
		in_use = (strcmp(f[0], "*") == 0);
		sig = atoi(f[2]);
		if (sig < 0)
			sig = 0;
		if (sig > 100)
			sig = 100;

		for (j = 0; j < out->ap_cnt; ++j) {
			if (strcmp(out->aps[j].ssid, f[1]) == 0) {
				if (in_use)
					out->aps[j].in_use = true;
				if (sig > out->aps[j].signal)
					out->aps[j].signal = sig;
				dup = true;
				break;
			}
		}
		if (dup || out->ap_cnt >= MS_MAX_WIFI_APS)
			continue;

		{
			struct ms_wifi_ap *ap = &out->aps[out->ap_cnt++];

			memset(ap, 0, sizeof(*ap));
			copy_str(ap->ssid, sizeof(ap->ssid), f[1]);
			copy_str(ap->security, sizeof(ap->security), f[3]);
			ap->signal = sig;
			ap->in_use = in_use;
			ap->saved = g_hash_table_contains(saved, f[1]);
		}
	}
	if (out->ap_cnt > 1)
		qsort(out->aps, out->ap_cnt, sizeof(*out->aps), cmp_wifi_ap);
	g_strfreev(lines);
	g_hash_table_destroy(saved);
	g_free(txt);
}

int ms_net_probe(struct ms_net_snapshot *out, bool rescan)
{
	char *nm_bin;
	char *txt = NULL;
	char *argv_radio[] = { "nmcli", "radio", "wifi", NULL };
	char *argv_dev[] = {
		"nmcli", "-t", "-f", "TYPE", "device", "status", NULL
	};

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	nm_bin = g_find_program_in_path("nmcli");
	if (!nm_bin)
		return 0;
	g_free(nm_bin);
	out->nm_available = true;

	if (run_cmd_capture(argv_dev, &txt, NULL) && txt) {
		if (strstr(txt, "wifi") != NULL)
			out->has_wifi = true;
	}
	g_free(txt);
	txt = NULL;

	if (run_cmd_capture(argv_radio, &txt, NULL) && txt) {
		g_strstrip(txt);
		out->wifi_enabled = (g_ascii_strcasecmp(txt, "enabled") == 0);
	}
	g_free(txt);

	probe_active_net(out);
	if (out->has_wifi && out->wifi_enabled)
		probe_wifi_aps(out, rescan);
	return 0;
}

int ms_net_set_wifi_enabled(bool enable)
{
	char *argv[] = {
		"nmcli", "radio", "wifi", enable ? "on" : "off", NULL
	};

	return run_cmd_capture(argv, NULL, NULL) ? 0 : -EIO;
}

int ms_net_connect_wifi(const char *ssid, const char *password,
			char *err, size_t err_cap)
{
	char *out = NULL;
	char *err_txt = NULL;
	bool ok;

	if (!ssid || ssid[0] == '\0')
		return -EINVAL;
	if (password && password[0] != '\0') {
		char *argv[] = {
			"nmcli", "device", "wifi", "connect",
			(char *)ssid, "password", (char *)password, NULL
		};

		ok = run_cmd_capture(argv, &out, &err_txt);
	} else {
		char *argv_up[] = {
			"nmcli", "connection", "up", "id", (char *)ssid, NULL
		};
		char *argv_conn[] = {
			"nmcli", "device", "wifi", "connect",
			(char *)ssid, NULL
		};

		ok = run_cmd_capture(argv_up, &out, &err_txt);
		if (!ok) {
			g_free(out);
			g_free(err_txt);
			out = NULL;
			err_txt = NULL;
			ok = run_cmd_capture(argv_conn, &out, &err_txt);
		}
	}
	if (!ok && err && err_cap > 0) {
		const char *msg = (err_txt && err_txt[0] != '\0') ?
				  err_txt : out;

		copy_str(err, err_cap, msg ? msg : "Connection failed");
		g_strstrip(err);
	}
	g_free(out);
	g_free(err_txt);
	return ok ? 0 : -EIO;
}

int ms_net_disconnect(const char *dev_or_conn)
{
	char *argv_dev[] = {
		"nmcli", "device", "disconnect", (char *)dev_or_conn, NULL
	};
	char *argv_con[] = {
		"nmcli", "connection", "down", "id", (char *)dev_or_conn, NULL
	};

	if (!dev_or_conn || dev_or_conn[0] == '\0')
		return -EINVAL;
	if (run_cmd_capture(argv_con, NULL, NULL))
		return 0;
	return run_cmd_capture(argv_dev, NULL, NULL) ? 0 : -EIO;
}

int ms_net_forget_wifi(const char *ssid)
{
	char *argv[] = {
		"nmcli", "connection", "delete", "id", (char *)ssid, NULL
	};

	if (!ssid || ssid[0] == '\0')
		return -EINVAL;
	return run_cmd_capture(argv, NULL, NULL) ? 0 : -EIO;
}

/* ---------- BlueZ (bluetoothctl) 后端 ---------- */

static bool sysfs_has_bt_adapter(void)
{
	GDir *d = g_dir_open("/sys/class/bluetooth", 0, NULL);
	const char *name;
	bool found = false;

	if (!d)
		return false;
	while ((name = g_dir_read_name(d)) != NULL) {
		if (g_str_has_prefix(name, "hci")) {
			found = true;
			break;
		}
	}
	g_dir_close(d);
	return found;
}

static void parse_bt_dev_info(const char *mac, struct ms_bt_dev *dev)
{
	char *argv[] = { "bluetoothctl", "info", (char *)mac, NULL };
	char *txt = NULL;
	char **lines;
	int i;

	dev->battery = -1;
	if (!run_cmd_capture(argv, &txt, NULL) || !txt) {
		g_free(txt);
		return;
	}
	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines && lines[i]; ++i) {
		char *l = g_strstrip(lines[i]);

		if (g_str_has_prefix(l, "Paired: yes"))
			dev->paired = true;
		else if (g_str_has_prefix(l, "Connected: yes"))
			dev->connected = true;
		else if (g_str_has_prefix(l, "Icon:"))
			copy_str(dev->icon, sizeof(dev->icon),
				 g_strstrip(l + 5));
		else if (g_str_has_prefix(l, "Battery Percentage:")) {
			const char *lp = strchr(l, '(');

			if (lp)
				dev->battery = atoi(lp + 1);
		}
	}
	g_strfreev(lines);
	g_free(txt);
}

static int cmp_bt_dev(const void *a, const void *b)
{
	const struct ms_bt_dev *da = a;
	const struct ms_bt_dev *db = b;

	if (da->connected != db->connected)
		return da->connected ? -1 : 1;
	if (da->paired != db->paired)
		return da->paired ? -1 : 1;
	return g_ascii_strcasecmp(da->name, db->name);
}

int ms_bt_probe(struct ms_bt_snapshot *out)
{
	char *bt_bin;
	char *txt = NULL;
	char *argv_show[] = { "bluetoothctl", "show", NULL };
	char *argv_devs[] = { "bluetoothctl", "devices", NULL };
	char **lines;
	int i;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (!sysfs_has_bt_adapter())
		return 0;
	bt_bin = g_find_program_in_path("bluetoothctl");
	if (!bt_bin)
		return 0;
	g_free(bt_bin);
	out->has_bt = true;

	if (run_cmd_capture(argv_show, &txt, NULL) && txt) {
		lines = g_strsplit(txt, "\n", -1);
		for (i = 0; lines && lines[i]; ++i) {
			char *l = g_strstrip(lines[i]);

			if (g_str_has_prefix(l, "Powered: yes"))
				out->powered = true;
			else if (g_str_has_prefix(l, "Alias:"))
				copy_str(out->ctrl_name, sizeof(out->ctrl_name),
					 g_strstrip(l + 6));
		}
		g_strfreev(lines);
	}
	g_free(txt);
	txt = NULL;
	if (!out->powered)
		return 0;

	if (!run_cmd_capture(argv_devs, &txt, NULL) || !txt) {
		g_free(txt);
		return 0;
	}
	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines && lines[i] && out->dev_cnt < MS_MAX_BT_DEVS; ++i) {
		char *l = g_strstrip(lines[i]);
		char *sp;
		struct ms_bt_dev *dev;

		if (!g_str_has_prefix(l, "Device "))
			continue;
		l += 7;
		sp = strchr(l, ' ');
		if (!sp)
			continue;
		*sp = '\0';
		dev = &out->devs[out->dev_cnt++];
		memset(dev, 0, sizeof(*dev));
		copy_str(dev->mac, sizeof(dev->mac), l);
		copy_str(dev->name, sizeof(dev->name), g_strstrip(sp + 1));
		parse_bt_dev_info(dev->mac, dev);
	}
	if (out->dev_cnt > 1)
		qsort(out->devs, out->dev_cnt, sizeof(*out->devs), cmp_bt_dev);
	g_strfreev(lines);
	g_free(txt);
	return 0;
}

int ms_bt_set_power(bool on)
{
	char *argv[] = { "bluetoothctl", "power", on ? "on" : "off", NULL };

	return run_cmd_capture(argv, NULL, NULL) ? 0 : -EIO;
}

int ms_bt_scan_once(int timeout_sec)
{
	char tbuf[16];
	char *argv[] = {
		"bluetoothctl", "--timeout", tbuf, "scan", "on", NULL
	};

	if (timeout_sec < 2)
		timeout_sec = 2;
	if (timeout_sec > 12)
		timeout_sec = 12;
	snprintf(tbuf, sizeof(tbuf), "%d", timeout_sec);
	run_cmd_capture(argv, NULL, NULL);
	return 0;
}

int ms_bt_connect(const char *mac, char *err, size_t err_cap)
{
	char *argv_trust[] = { "bluetoothctl", "trust", (char *)mac, NULL };
	char *argv_pair[] = { "bluetoothctl", "pair", (char *)mac, NULL };
	char *argv_conn[] = { "bluetoothctl", "connect", (char *)mac, NULL };
	struct ms_bt_dev info;
	char *out = NULL;
	char *err_txt = NULL;
	bool ok;

	if (!mac || mac[0] == '\0')
		return -EINVAL;
	memset(&info, 0, sizeof(info));
	parse_bt_dev_info(mac, &info);
	run_cmd_capture(argv_trust, NULL, NULL);
	if (!info.paired)
		run_cmd_capture(argv_pair, NULL, NULL);
	ok = run_cmd_capture(argv_conn, &out, &err_txt);
	if (!ok && err && err_cap > 0) {
		const char *msg = (err_txt && err_txt[0] != '\0') ?
				  err_txt : out;

		copy_str(err, err_cap, msg ? msg : "Bluetooth connect failed");
		g_strstrip(err);
	}
	g_free(out);
	g_free(err_txt);
	return ok ? 0 : -EIO;
}

int ms_bt_disconnect(const char *mac)
{
	char *argv[] = { "bluetoothctl", "disconnect", (char *)mac, NULL };

	if (!mac || mac[0] == '\0')
		return -EINVAL;
	return run_cmd_capture(argv, NULL, NULL) ? 0 : -EIO;
}

int ms_bt_remove(const char *mac)
{
	char *argv[] = { "bluetoothctl", "remove", (char *)mac, NULL };

	if (!mac || mac[0] == '\0')
		return -EINVAL;
	return run_cmd_capture(argv, NULL, NULL) ? 0 : -EIO;
}
