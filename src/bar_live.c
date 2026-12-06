/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * bar_live.c - 托管于壳层守护内的 Waybar 无闪实时数据源引擎
 *
 * 设计目标：彻底消除切换顶栏模块开关、工作区形态、时钟秒数与图标字号时的
 * SIGUSR2 窗口重建闪烁。全量动态/静态模块均写入 tmpfs 内存槽位并仅向 Waybar
 * 发送 SIGRTMIN+10..16 实时信号原地显隐或更新文本，零额外常驻守护进程、
 * 零磁盘磨损、空闲接近 0% CPU。
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <json-glib/json-glib.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "bar_live.h"

#define BL_NIRI_BUF_LIMIT	(4 * 1024 * 1024)
#define BL_NIRI_RECONN_MS	1000U
#define BL_MAX_WS		32

struct bl_ws_item {
	int	id;
	int	idx;
	char	output[64];
	bool	focused;
	bool	active;
	bool	occupied;
};

struct ms_bar_live {
	struct ms_config	cfg;
	char			dir[MS_PATH_MAX];
	GHashTable		*slot_cache;
	GCancellable		*cancel;
	bool			stopped;

	/* 定时器源 */
	guint			clock_id;
	guint			metrics_id;
	guint			net_id;
	guint			audio_deb_id;
	guint			audio_fallback_id;
	guint			boot_resync_id;

	/* CPU 采样基线 */
	uint64_t		cpu_prev_total;
	uint64_t		cpu_prev_idle;
	bool			cpu_has_prev;

	/* Niri 事件流状态（工作区 + 当前焦点窗口标题） */
	int			niri_fd;
	guint			niri_src;
	guint			niri_reconn_id;
	GString			*niri_buf;
	struct bl_ws_item	ws[BL_MAX_WS];
	size_t			ws_cnt;
	GHashTable		*win_titles;
	uint64_t		focused_win_id;

	/* 异步音频状态与事件监听 */
	GSubprocess		*pactl_proc;
	GDataInputStream	*pactl_in;
	bool			audio_inflight;
	bool			audio_requeue;
	int			sink_vol;
	bool			sink_muted;
	bool			sink_valid;
	int			src_vol;
	bool			src_muted;
	bool			src_valid;

	/* 异步 MPRIS 媒体监听 */
	GSubprocess		*media_proc;
	GDataInputStream	*media_in;
	char			media_status[32];
	char			media_title[256];
};

/* ---------- 1. 路径、JSON/Pango 转义与实时信号投递 ---------- */

int ms_bar_live_dir(char *buf, size_t cap)
{
	const char *base;
	char *dir;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	base = g_get_user_runtime_dir();
	if (!base || base[0] == '\0')
		base = g_get_user_cache_dir();
	dir = g_build_filename(base, MS_APP_NAME, "bar", NULL);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	n = snprintf(buf, cap, "%s", dir);
	g_free(dir);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

static void append_json_escaped(GString *out, const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	if (!p)
		return;
	for (; *p; ++p) {
		switch (*p) {
		case '"':
			g_string_append(out, "\\\"");
			break;
		case '\\':
			g_string_append(out, "\\\\");
			break;
		case '\n':
			g_string_append(out, "\\n");
			break;
		case '\r':
			g_string_append(out, "\\r");
			break;
		case '\t':
			g_string_append(out, "\\t");
			break;
		default:
			if (*p < 0x20U)
				g_string_append_printf(out, "\\u%04x", *p);
			else
				g_string_append_c(out, (char)*p);
			break;
		}
	}
}

void ms_bar_live_format_json(GString *out, const char *text, const char *cls)
{
	if (!out)
		return;
	g_string_truncate(out, 0);
	if (!text || text[0] == '\0')
		return;
	g_string_append(out, "{\"text\":\"");
	append_json_escaped(out, text);
	g_string_append_c(out, '"');
	if (cls && cls[0] != '\0') {
		g_string_append(out, ",\"class\":\"");
		append_json_escaped(out, cls);
		g_string_append_c(out, '"');
	}
	g_string_append(out, "}\n");
}

void ms_bar_live_truncate_markup(const char *src, size_t max_cols,
				 GString *out)
{
	char *valid;
	char *cut = NULL;
	char *esc;
	const char *p;
	const char *use;
	size_t cols = 0;

	if (!out)
		return;
	g_string_truncate(out, 0);
	if (!src || src[0] == '\0')
		return;
	valid = g_utf8_make_valid(src, -1);
	g_strstrip(valid);
	if (valid[0] == '\0') {
		g_free(valid);
		return;
	}
	use = valid;
	if (max_cols > 0) {
		for (p = valid; *p != '\0'; p = g_utf8_next_char(p)) {
			gunichar ch = g_utf8_get_char(p);
			size_t w = g_unichar_iswide_cjk(ch) ? 2U : 1U;

			if (cols + w > max_cols) {
				cut = g_strdup_printf("%.*s…",
						      (int)(p - valid), valid);
				use = cut;
				break;
			}
			cols += w;
		}
	}
	esc = g_markup_escape_text(use, -1);
	g_string_append(out, esc);
	g_free(esc);
	g_free(cut);
	g_free(valid);
}

static void fmt_micon(GString *out, const char *glyph, int icon_px)
{
	int pt = (icon_px * 3) / 4;

	if (pt < 8)
		pt = 8;
	g_string_append_printf(out,
		"<span font_family='Material Icons Round' "
		"font_size='%dpt' rise='-1200'>%s</span>",
		pt, glyph);
}

static bool write_slot_file(const char *dir, GHashTable *cache,
			    const char *name, const char *content)
{
	char path[MS_PATH_MAX];
	const char *prev;
	int n;

	if (!dir || !name || !content)
		return false;
	if (cache) {
		prev = g_hash_table_lookup(cache, name);
		if (prev && strcmp(prev, content) == 0)
			return false;
	}
	n = snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (n < 0 || (size_t)n >= sizeof(path))
		return false;
	if (!g_file_set_contents(path, content, -1, NULL))
		return false;
	if (cache)
		g_hash_table_replace(cache, g_strdup(name), g_strdup(content));
	return true;
}

/*
 * pid_waybar_handles_sig - 校验进程为当前用户的 waybar 且已注册实时信号处理
 *
 * Linux 下 SIGRTMIN+N 默认动作是直接终止进程；若在 Waybar 冷启动尚未完成
 * sigaction 注册前即发送信号会误杀顶栏。通过 /proc/<pid>/status 中的
 * SigCgt/SigBlk 位掩码确认目标信号已被捕获或阻塞后再投递，彻底杜绝竞态误杀。
 */
static bool pid_waybar_handles_sig(pid_t pid, uid_t uid, int sig)
{
	char p_path[64];
	char line[128];
	struct stat st;
	FILE *fp;
	bool is_wb = false;
	uint64_t mask = 0;

	if (pid <= 1 || sig < 1 || sig > 64)
		return false;
	snprintf(p_path, sizeof(p_path), "/proc/%d", (int)pid);
	if (stat(p_path, &st) != 0 || st.st_uid != uid)
		return false;
	snprintf(p_path, sizeof(p_path), "/proc/%d/status", (int)pid);
	fp = fopen(p_path, "r");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, "Name:", 5) == 0) {
			char *v = line + 5;

			while (*v == ' ' || *v == '\t')
				++v;
			if (strncmp(v, "waybar", 6) == 0 &&
			    (v[6] == '\n' || v[6] == '\0'))
				is_wb = true;
			else
				break;
		} else if (strncmp(line, "SigBlk:", 7) == 0 ||
			   strncmp(line, "SigCgt:", 7) == 0) {
			mask |= strtoull(line + 7, NULL, 16);
		}
	}
	fclose(fp);
	return is_wb && ((mask >> (unsigned)(sig - 1)) & 1ULL) != 0ULL;
}

static bool scan_waybar_signal(int sig_offset, bool do_kill)
{
	int sig = SIGRTMIN + sig_offset;
	uid_t uid = getuid();
	DIR *d;
	struct dirent *de;
	bool found = false;

	if (sig_offset < 1 || sig > SIGRTMAX)
		return false;
	d = opendir("/proc");
	if (!d)
		return false;
	while ((de = readdir(d)) != NULL) {
		char *end = NULL;
		long val;

		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		val = strtol(de->d_name, &end, 10);
		if (!end || *end != '\0' || val <= 1)
			continue;
		if (pid_waybar_handles_sig((pid_t)val, uid, sig)) {
			found = true;
			if (do_kill)
				kill((pid_t)val, sig);
			else
				break;
		}
	}
	closedir(d);
	return found;
}

void ms_bar_live_signal_waybar(int sig_offset)
{
	scan_waybar_signal(sig_offset, true);
}

bool ms_bar_live_waybar_ready(void)
{
	return scan_waybar_signal(MS_BAR_SIG_STATIC, false);
}

void ms_bar_live_resync_signals(void)
{
	static const int sigs[] = {
		MS_BAR_SIG_STATIC,
		MS_BAR_SIG_CLOCK,
		MS_BAR_SIG_METRICS,
		MS_BAR_SIG_NIRI,
		MS_BAR_SIG_AUDIO,
		MS_BAR_SIG_NET,
		MS_BAR_SIG_MEDIA,
	};
	size_t i;

	for (i = 0; i < G_N_ELEMENTS(sigs); ++i)
		ms_bar_live_signal_waybar(sigs[i]);
}

/* ---------- 2. 静态功能按钮槽位同步 ---------- */

static bool sync_one_icon_slot(const char *dir, GHashTable *cache,
			       const char *slot, const char *glyph,
			       int icon_px, bool enabled)
{
	GString *ico = g_string_new(NULL);
	GString *js = g_string_new(NULL);
	bool chg;

	if (enabled) {
		fmt_micon(ico, glyph, icon_px);
		ms_bar_live_format_json(js, ico->str, NULL);
	}
	chg = write_slot_file(dir, cache, slot, js->str);
	g_string_free(js, TRUE);
	g_string_free(ico, TRUE);
	return chg;
}

static bool sync_static_internal(const char *dir, GHashTable *cache,
				 const struct ms_config *cfg)
{
	unsigned int f = cfg->module_flags;
	int sz = cfg->icon_size - 1;
	bool chg = false;

	chg |= sync_one_icon_slot(dir, cache, "notif", "notifications",
				  sz, (f & MS_MOD_NOTIF) != 0);
	chg |= sync_one_icon_slot(dir, cache, "clipboard", "content_paste",
				  sz, (f & MS_MOD_CLIPBOARD) != 0);
	chg |= sync_one_icon_slot(dir, cache, "devices", "devices",
				  sz, (f & MS_MOD_DEVICES) != 0);
	chg |= sync_one_icon_slot(dir, cache, "bluetooth", "bluetooth",
				  sz, (f & MS_MOD_BLUETOOTH) != 0);
	chg |= sync_one_icon_slot(dir, cache, "updates", "system_update_alt",
				  sz, (f & MS_MOD_UPDATES) != 0);
	chg |= sync_one_icon_slot(dir, cache, "material-shell", "palette",
				  cfg->icon_size, true);
	return chg;
}

static void write_clock_slot_to(const char *dir, GHashTable *cache,
				const struct ms_config *cfg, bool *changed)
{
	static const char *const wdays[7] = {
		"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
	};
	struct timespec ts;
	struct tm lt;
	GString *txt = g_string_new(NULL);
	GString *js = g_string_new(NULL);
	bool secs = (cfg->module_flags & MS_MOD_CLOCK_SECS) != 0;
	const char *wd;
	bool chg;

	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &lt);
	wd = (lt.tm_wday >= 0 && lt.tm_wday < 7) ? wdays[lt.tm_wday] : "Sun";
	fmt_micon(txt, "schedule", cfg->icon_size - 1);
	if (secs) {
		g_string_append_printf(txt, " %02d:%02d:%02d  %02d月%02d日 %s",
				       lt.tm_hour, lt.tm_min, lt.tm_sec,
				       lt.tm_mon + 1, lt.tm_mday, wd);
	} else {
		g_string_append_printf(txt, " %02d:%02d  %02d月%02d日 %s",
				       lt.tm_hour, lt.tm_min,
				       lt.tm_mon + 1, lt.tm_mday, wd);
	}
	ms_bar_live_format_json(js, txt->str, NULL);
	chg = write_slot_file(dir, cache, "clock", js->str);
	if (changed)
		*changed = chg;
	g_string_free(js, TRUE);
	g_string_free(txt, TRUE);
}

int ms_bar_live_sync_static(const struct ms_config *cfg, bool notify)
{
	char dir[MS_PATH_MAX];
	char clk_p[MS_PATH_MAX];
	int ret;

	if (!cfg)
		return -EINVAL;
	ret = ms_bar_live_dir(dir, sizeof(dir));
	if (ret != 0)
		return ret;
	sync_static_internal(dir, NULL, cfg);
	if (snprintf(clk_p, sizeof(clk_p), "%s/clock", dir) <
	    (int)sizeof(clk_p) &&
	    !g_file_test(clk_p, G_FILE_TEST_IS_REGULAR))
		write_clock_slot_to(dir, NULL, cfg, NULL);
	if (notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_STATIC);
	return 0;
}

/* ---------- 3. 中央时钟槽位 ---------- */

static void schedule_next_clock(struct ms_bar_live *bl);

static void update_clock_slot(struct ms_bar_live *bl, bool notify)
{
	bool chg = false;

	write_clock_slot_to(bl->dir, bl->slot_cache, &bl->cfg, &chg);
	if (chg && notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_CLOCK);
}

static gboolean on_clock_tick(gpointer data)
{
	struct ms_bar_live *bl = data;

	bl->clock_id = 0;
	if (bl->stopped)
		return G_SOURCE_REMOVE;
	update_clock_slot(bl, true);
	schedule_next_clock(bl);
	return G_SOURCE_REMOVE;
}

static void schedule_next_clock(struct ms_bar_live *bl)
{
	struct timespec ts;
	struct tm lt;
	guint delay_ms;

	if (bl->clock_id) {
		g_source_remove(bl->clock_id);
		bl->clock_id = 0;
	}
	if (bl->stopped)
		return;
	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &lt);
	if (bl->cfg.module_flags & MS_MOD_CLOCK_SECS) {
		long rem_ms = 1005L - (ts.tv_nsec / 1000000L);

		delay_ms = rem_ms > 50L ? (guint)rem_ms : 1000U;
	} else {
		long rem_s = 60L - lt.tm_sec;

		delay_ms = (guint)(rem_s > 0 ? rem_s * 1000L + 50L : 60000L);
	}
	bl->clock_id = g_timeout_add(delay_ms, on_clock_tick, bl);
}

/* ---------- 4. CPU / 内存监控槽位（纯 /proc 零子进程） ---------- */

static int sample_cpu_pct(struct ms_bar_live *bl)
{
	FILE *fp = fopen("/proc/stat", "r");
	unsigned long long u = 0, n = 0, s = 0, id = 0;
	unsigned long long io = 0, irq = 0, sirq = 0, st = 0;
	uint64_t tot;
	uint64_t idle;
	int pct = 0;

	if (!fp)
		return 0;
	if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
		   &u, &n, &s, &id, &io, &irq, &sirq, &st) >= 4) {
		tot = (uint64_t)(u + n + s + id + io + irq + sirq + st);
		idle = (uint64_t)(id + io);
		if (bl->cpu_has_prev && tot > bl->cpu_prev_total) {
			uint64_t dt = tot - bl->cpu_prev_total;
			uint64_t di = idle >= bl->cpu_prev_idle ?
				      idle - bl->cpu_prev_idle : 0;

			pct = (int)(((dt - (di < dt ? di : dt)) * 100ULL +
				     dt / 2ULL) / dt);
		}
		bl->cpu_prev_total = tot;
		bl->cpu_prev_idle = idle;
		bl->cpu_has_prev = true;
	}
	fclose(fp);
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	return pct;
}

static int sample_mem_pct(void)
{
	FILE *fp = fopen("/proc/meminfo", "r");
	char line[128];
	unsigned long long total = 0;
	unsigned long long avail = 0;
	unsigned long long mfree = 0;
	unsigned long long bufs = 0;
	unsigned long long cached = 0;
	int pct = 0;

	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "MemTotal: %llu", &total) == 1)
			continue;
		if (sscanf(line, "MemAvailable: %llu", &avail) == 1)
			continue;
		if (sscanf(line, "MemFree: %llu", &mfree) == 1)
			continue;
		if (sscanf(line, "Buffers: %llu", &bufs) == 1)
			continue;
		sscanf(line, "Cached: %llu", &cached);
	}
	fclose(fp);
	if (avail == 0 && total > 0)
		avail = mfree + bufs + cached;
	if (total > 0 && avail <= total)
		pct = (int)(((total - avail) * 100ULL + total / 2ULL) / total);
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	return pct;
}

static void update_metrics_slots(struct ms_bar_live *bl, bool notify)
{
	GString *txt = g_string_new(NULL);
	GString *js = g_string_new(NULL);
	bool chg = false;

	if (bl->cfg.module_flags & MS_MOD_METRICS) {
		int cp = sample_cpu_pct(bl);
		int mp = sample_mem_pct();

		fmt_micon(txt, "memory", bl->cfg.icon_size - 1);
		g_string_append_printf(txt, " %d%%", cp);
		ms_bar_live_format_json(js, txt->str, NULL);
		chg |= write_slot_file(bl->dir, bl->slot_cache, "cpu",
				       js->str);

		g_string_truncate(txt, 0);
		fmt_micon(txt, "speed", bl->cfg.icon_size - 1);
		g_string_append_printf(txt, " %d%%", mp);
		ms_bar_live_format_json(js, txt->str, NULL);
		chg |= write_slot_file(bl->dir, bl->slot_cache, "memory",
				       js->str);
	} else {
		chg |= write_slot_file(bl->dir, bl->slot_cache, "cpu", "");
		chg |= write_slot_file(bl->dir, bl->slot_cache, "memory", "");
	}
	if (chg && notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_METRICS);
	g_string_free(js, TRUE);
	g_string_free(txt, TRUE);
}

static gboolean on_metrics_tick(gpointer data)
{
	struct ms_bar_live *bl = data;

	if (bl->stopped || !(bl->cfg.module_flags & MS_MOD_METRICS)) {
		bl->metrics_id = 0;
		return G_SOURCE_REMOVE;
	}
	update_metrics_slots(bl, true);
	return G_SOURCE_CONTINUE;
}

static void sync_metrics_timer(struct ms_bar_live *bl)
{
	bool want = !bl->stopped && (bl->cfg.module_flags & MS_MOD_METRICS);

	if (want && bl->metrics_id == 0)
		bl->metrics_id = g_timeout_add_seconds(2, on_metrics_tick, bl);
	else if (!want && bl->metrics_id != 0) {
		g_source_remove(bl->metrics_id);
		bl->metrics_id = 0;
	}
}

/* ---------- 5. 网络状态槽位（纯 sysfs + /proc/net/wireless） ---------- */

static bool is_virtual_iface(const char *name)
{
	static const char *const skip[] = {
		"lo", "vmnet", "virbr", "docker", "veth", "br-",
		"tun", "tap", "wg", "singbox", "tailscale", "zt", NULL
	};
	int i;

	for (i = 0; skip[i]; ++i) {
		if (g_str_has_prefix(name, skip[i]))
			return true;
	}
	return false;
}

static int read_wifi_signal_pct(const char *iface)
{
	FILE *fp = fopen("/proc/net/wireless", "r");
	char line[256];
	int pct = 80;

	if (!fp)
		return pct;
	while (fgets(line, sizeof(line), fp)) {
		char *colon = strchr(line, ':');
		char *p;
		unsigned int st_val = 0;
		double qual = 0.0;

		if (!colon)
			continue;
		*colon = '\0';
		p = g_strstrip(line);
		if (strcmp(p, iface) != 0)
			continue;
		if (sscanf(colon + 1, " %u %lf", &st_val, &qual) == 2) {
			int q = (int)(qual * 100.0 / 70.0 + 0.5);

			if (q < 0)
				q = 0;
			if (q > 100)
				q = 100;
			pct = q;
		}
		break;
	}
	fclose(fp);
	return pct;
}

static void update_network_slot(struct ms_bar_live *bl, bool notify)
{
	GString *txt = g_string_new(NULL);
	GString *js = g_string_new(NULL);
	bool chg;

	if (!(bl->cfg.module_flags & MS_MOD_NETWORK)) {
		chg = write_slot_file(bl->dir, bl->slot_cache, "network", "");
		if (chg && notify)
			ms_bar_live_signal_waybar(MS_BAR_SIG_NET);
		g_string_free(js, TRUE);
		g_string_free(txt, TRUE);
		return;
	}

	{
		DIR *d = opendir("/sys/class/net");
		struct dirent *de;
		char wifi_if[256] = { 0 };
		bool eth_up = false;

		if (d) {
			while ((de = readdir(d)) != NULL) {
				char p[512];
				char *state = NULL;
				char *tp = NULL;
				bool is_eth = false;

				if (de->d_name[0] == '.' ||
				    is_virtual_iface(de->d_name))
					continue;
				snprintf(p, sizeof(p),
					 "/sys/class/net/%s/operstate",
					 de->d_name);
				if (!g_file_get_contents(p, &state, NULL, NULL))
					continue;
				g_strstrip(state);
				if (strcmp(state, "up") != 0) {
					g_free(state);
					continue;
				}
				g_free(state);
				snprintf(p, sizeof(p), "/sys/class/net/%s/type",
					 de->d_name);
				if (g_file_get_contents(p, &tp, NULL, NULL)) {
					is_eth = atoi(tp) == 1;
					g_free(tp);
				}
				if (!is_eth)
					continue;
				snprintf(p, sizeof(p),
					 "/sys/class/net/%s/wireless",
					 de->d_name);
				if (g_file_test(p, G_FILE_TEST_IS_DIR)) {
					snprintf(wifi_if, sizeof(wifi_if),
						 "%s", de->d_name);
				} else {
					eth_up = true;
				}
			}
			closedir(d);
		}
		if (eth_up) {
			fmt_micon(txt, "settings_ethernet",
				  bl->cfg.icon_size - 1);
			g_string_append(txt, " 有线");
			ms_bar_live_format_json(js, txt->str, NULL);
		} else if (wifi_if[0] != '\0') {
			int pct = read_wifi_signal_pct(wifi_if);

			fmt_micon(txt, "wifi", bl->cfg.icon_size - 1);
			g_string_append_printf(txt, " %d%%", pct);
			ms_bar_live_format_json(js, txt->str, NULL);
		} else {
			fmt_micon(txt, "wifi_off", bl->cfg.icon_size - 1);
			g_string_append(txt, " 离线");
			ms_bar_live_format_json(js, txt->str, "disconnected");
		}
	}

	chg = write_slot_file(bl->dir, bl->slot_cache, "network", js->str);
	if (chg && notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_NET);
	g_string_free(js, TRUE);
	g_string_free(txt, TRUE);
}

static gboolean on_net_tick(gpointer data)
{
	struct ms_bar_live *bl = data;

	if (bl->stopped || !(bl->cfg.module_flags & MS_MOD_NETWORK)) {
		bl->net_id = 0;
		return G_SOURCE_REMOVE;
	}
	update_network_slot(bl, true);
	return G_SOURCE_CONTINUE;
}

static void sync_net_timer(struct ms_bar_live *bl)
{
	bool want = !bl->stopped && (bl->cfg.module_flags & MS_MOD_NETWORK);

	if (want && bl->net_id == 0)
		bl->net_id = g_timeout_add_seconds(3, on_net_tick, bl);
	else if (!want && bl->net_id != 0) {
		g_source_remove(bl->net_id);
		bl->net_id = 0;
	}
}

/* ---------- 6. Niri 事件流：工作区（收缩/完整/隐藏）与窗题 ---------- */

static int cmp_ws_idx(const void *a, const void *b)
{
	const struct bl_ws_item *wa = a;
	const struct bl_ws_item *wb = b;

	return (wa->idx > wb->idx) - (wa->idx < wb->idx);
}

static void render_niri_slots(struct ms_bar_live *bl, bool notify)
{
	struct bl_ws_item out_ws[BL_MAX_WS];
	size_t out_cnt = 0;
	const char *foc_out = NULL;
	int cur_idx = 1;
	size_t i;
	bool chg = false;
	GString *txt = g_string_new(NULL);
	GString *js = g_string_new(NULL);

	for (i = 0; i < bl->ws_cnt; ++i) {
		if (bl->ws[i].focused) {
			foc_out = bl->ws[i].output;
			cur_idx = bl->ws[i].idx;
			break;
		}
	}
	if (!foc_out && bl->ws_cnt > 0)
		foc_out = bl->ws[0].output;
	for (i = 0; i < bl->ws_cnt && out_cnt < BL_MAX_WS; ++i) {
		if (!foc_out || strcmp(bl->ws[i].output, foc_out) == 0)
			out_ws[out_cnt++] = bl->ws[i];
	}
	if (out_cnt > 1)
		qsort(out_ws, out_cnt, sizeof(out_ws[0]), cmp_ws_idx);

	if (bl->cfg.ws_style == MS_WS_STYLE_COMPACT) {
		int tot = out_cnt > 0 ? (int)out_cnt : 1;

		g_string_printf(txt, "%d/%d", cur_idx > 0 ? cur_idx : 1, tot);
		ms_bar_live_format_json(js, txt->str, NULL);
		chg |= write_slot_file(bl->dir, bl->slot_cache, "ws-compact",
				       js->str);
		for (i = 0; i < MS_BAR_MAX_WS_SLOTS; ++i) {
			char nm[16];

			snprintf(nm, sizeof(nm), "ws-%zu", i + 1);
			chg |= write_slot_file(bl->dir, bl->slot_cache, nm, "");
		}
	} else if (bl->cfg.ws_style == MS_WS_STYLE_FULL) {
		chg |= write_slot_file(bl->dir, bl->slot_cache, "ws-compact",
				       "");
		for (i = 0; i < MS_BAR_MAX_WS_SLOTS; ++i) {
			char nm[16];

			snprintf(nm, sizeof(nm), "ws-%zu", i + 1);
			if (i < out_cnt) {
				const char *cls = out_ws[i].focused ? "active" :
						  out_ws[i].occupied ? "idle" :
								       "empty";

				g_string_printf(txt, "%d", out_ws[i].idx);
				ms_bar_live_format_json(js, txt->str, cls);
				chg |= write_slot_file(bl->dir, bl->slot_cache,
						       nm, js->str);
			} else {
				chg |= write_slot_file(bl->dir, bl->slot_cache,
						       nm, "");
			}
		}
	} else {
		chg |= write_slot_file(bl->dir, bl->slot_cache, "ws-compact",
				       "");
		for (i = 0; i < MS_BAR_MAX_WS_SLOTS; ++i) {
			char nm[16];

			snprintf(nm, sizeof(nm), "ws-%zu", i + 1);
			chg |= write_slot_file(bl->dir, bl->slot_cache, nm, "");
		}
	}

	if ((bl->cfg.module_flags & MS_MOD_WINDOW) &&
	    bl->focused_win_id != 0 && bl->win_titles) {
		const char *title = g_hash_table_lookup(
			bl->win_titles,
			GUINT_TO_POINTER((guint)bl->focused_win_id));

		if (title && title[0] != '\0') {
			ms_bar_live_truncate_markup(title, 26, txt);
			ms_bar_live_format_json(js, txt->str, NULL);
			chg |= write_slot_file(bl->dir, bl->slot_cache,
					       "window", js->str);
		} else {
			chg |= write_slot_file(bl->dir, bl->slot_cache,
					       "window", "");
		}
	} else {
		chg |= write_slot_file(bl->dir, bl->slot_cache, "window", "");
	}

	if (chg && notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_NIRI);
	g_string_free(js, TRUE);
	g_string_free(txt, TRUE);
}

static void handle_niri_workspaces_changed(struct ms_bar_live *bl,
					   JsonObject *ev)
{
	JsonArray *arr;
	guint i;
	guint len;

	if (!json_object_has_member(ev, "workspaces"))
		return;
	arr = json_object_get_array_member(ev, "workspaces");
	if (!arr)
		return;
	bl->ws_cnt = 0;
	len = json_array_get_length(arr);
	for (i = 0; i < len && bl->ws_cnt < BL_MAX_WS; ++i) {
		JsonObject *o = json_array_get_object_element(arr, i);
		struct bl_ws_item *it;
		const char *out;

		if (!o)
			continue;
		it = &bl->ws[bl->ws_cnt++];
		memset(it, 0, sizeof(*it));
		it->id = (int)json_object_get_int_member_with_default(o, "id",
								      0);
		it->idx = (int)json_object_get_int_member_with_default(o, "idx",
								       1);
		out = json_object_get_string_member_with_default(o, "output",
								 "");
		snprintf(it->output, sizeof(it->output), "%s", out ? out : "");
		it->focused = json_object_get_boolean_member_with_default(
			o, "is_focused", FALSE);
		it->active = json_object_get_boolean_member_with_default(
			o, "is_active", FALSE);
		it->occupied = json_object_has_member(o, "active_window_id") &&
			       !json_object_get_null_member(o,
							    "active_window_id");
	}
}

static void handle_niri_ws_activated(struct ms_bar_live *bl, JsonObject *ev)
{
	int id = (int)json_object_get_int_member_with_default(ev, "id", 0);
	bool foc = json_object_get_boolean_member_with_default(ev, "focused",
							       FALSE);
	const char *out = NULL;
	size_t i;

	for (i = 0; i < bl->ws_cnt; ++i) {
		if (bl->ws[i].id == id) {
			out = bl->ws[i].output;
			break;
		}
	}
	for (i = 0; i < bl->ws_cnt; ++i) {
		if (foc)
			bl->ws[i].focused = (bl->ws[i].id == id);
		if (out && strcmp(bl->ws[i].output, out) == 0)
			bl->ws[i].active = (bl->ws[i].id == id);
	}
}

static void store_niri_win_obj(struct ms_bar_live *bl, JsonObject *w)
{
	uint64_t id;
	const char *title;
	bool foc;

	if (!w || !bl->win_titles)
		return;
	id = (uint64_t)json_object_get_int_member_with_default(w, "id", 0);
	if (id == 0)
		return;
	title = json_object_get_string_member_with_default(w, "title", "");
	if (!title || title[0] == '\0')
		title = json_object_get_string_member_with_default(w, "app_id",
								   "");
	g_hash_table_replace(bl->win_titles, GUINT_TO_POINTER((guint)id),
			     g_strdup(title ? title : ""));
	foc = json_object_get_boolean_member_with_default(w, "is_focused",
							  FALSE);
	if (foc)
		bl->focused_win_id = id;
}

static bool process_niri_event_line(struct ms_bar_live *bl, const char *line)
{
	JsonParser *p = json_parser_new();
	JsonNode *root;
	JsonObject *obj;
	bool dirty = false;

	if (!json_parser_load_from_data(p, line, -1, NULL)) {
		g_object_unref(p);
		return false;
	}
	root = json_parser_get_root(p);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
		g_object_unref(p);
		return false;
	}
	obj = json_node_get_object(root);

	if (json_object_has_member(obj, "WorkspacesChanged")) {
		handle_niri_workspaces_changed(
			bl, json_object_get_object_member(obj,
							  "WorkspacesChanged"));
		dirty = true;
	} else if (json_object_has_member(obj, "WorkspaceActivated")) {
		handle_niri_ws_activated(
			bl,
			json_object_get_object_member(obj,
						      "WorkspaceActivated"));
		dirty = true;
	} else if (json_object_has_member(obj,
					  "WorkspaceActiveWindowChanged")) {
		JsonObject *ev = json_object_get_object_member(
			obj, "WorkspaceActiveWindowChanged");
		int wid = (int)json_object_get_int_member_with_default(
			ev, "workspace_id", 0);
		bool occ = json_object_has_member(ev, "active_window_id") &&
			   !json_object_get_null_member(ev, "active_window_id");
		size_t i;

		for (i = 0; i < bl->ws_cnt; ++i) {
			if (bl->ws[i].id == wid) {
				bl->ws[i].occupied = occ;
				dirty = true;
				break;
			}
		}
	} else if (json_object_has_member(obj, "WindowsChanged")) {
		JsonObject *ev = json_object_get_object_member(
			obj, "WindowsChanged");
		JsonArray *arr = json_object_has_member(ev, "windows") ?
				 json_object_get_array_member(ev, "windows") :
				 NULL;
		guint i;

		if (bl->win_titles)
			g_hash_table_remove_all(bl->win_titles);
		bl->focused_win_id = 0;
		if (arr) {
			guint len = json_array_get_length(arr);

			for (i = 0; i < len; ++i)
				store_niri_win_obj(
					bl,
					json_array_get_object_element(arr, i));
		}
		dirty = true;
	} else if (json_object_has_member(obj, "WindowOpenedOrChanged")) {
		JsonObject *ev = json_object_get_object_member(
			obj, "WindowOpenedOrChanged");

		if (ev && json_object_has_member(ev, "window")) {
			store_niri_win_obj(
				bl, json_object_get_object_member(ev,
								  "window"));
			dirty = true;
		}
	} else if (json_object_has_member(obj, "WindowClosed")) {
		JsonObject *ev = json_object_get_object_member(
			obj, "WindowClosed");
		uint64_t id = (uint64_t)json_object_get_int_member_with_default(
			ev, "id", 0);

		if (id != 0 && bl->win_titles) {
			g_hash_table_remove(bl->win_titles,
					    GUINT_TO_POINTER((guint)id));
			if (bl->focused_win_id == id)
				bl->focused_win_id = 0;
			dirty = true;
		}
	} else if (json_object_has_member(obj, "WindowFocusChanged")) {
		JsonObject *ev = json_object_get_object_member(
			obj, "WindowFocusChanged");

		if (ev && json_object_has_member(ev, "id") &&
		    !json_object_get_null_member(ev, "id"))
			bl->focused_win_id = (uint64_t)
				json_object_get_int_member(ev, "id");
		else
			bl->focused_win_id = 0;
		dirty = true;
	}

	g_object_unref(p);
	return dirty;
}

static void close_niri_stream(struct ms_bar_live *bl)
{
	if (bl->niri_src) {
		g_source_remove(bl->niri_src);
		bl->niri_src = 0;
	}
	if (bl->niri_fd >= 0) {
		close(bl->niri_fd);
		bl->niri_fd = -1;
	}
	if (bl->niri_buf)
		g_string_truncate(bl->niri_buf, 0);
}

static bool start_niri_stream(struct ms_bar_live *bl);

static gboolean on_niri_reconn(gpointer data)
{
	struct ms_bar_live *bl = data;

	bl->niri_reconn_id = 0;
	if (!bl->stopped && !start_niri_stream(bl))
		bl->niri_reconn_id = g_timeout_add(BL_NIRI_RECONN_MS,
						   on_niri_reconn, bl);
	return G_SOURCE_REMOVE;
}

static gboolean on_niri_fd_io(gint fd, GIOCondition cond, gpointer data)
{
	struct ms_bar_live *bl = data;
	char buf[8192];
	bool any_dirty = false;
	bool closed = false;

	if (bl->stopped)
		return G_SOURCE_REMOVE;
	if (cond & (G_IO_ERR | G_IO_HUP | G_IO_NVAL))
		closed = true;
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));

		if (n > 0) {
			g_string_append_len(bl->niri_buf, buf, (gssize)n);
			if (bl->niri_buf->len > BL_NIRI_BUF_LIMIT) {
				closed = true;
				break;
			}
		} else if (n == 0) {
			closed = true;
			break;
		} else {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				closed = true;
			break;
		}
	}

	for (;;) {
		char *nl = memchr(bl->niri_buf->str, '\n', bl->niri_buf->len);
		size_t llen;
		char *line;

		if (!nl)
			break;
		llen = (size_t)(nl - bl->niri_buf->str);
		line = g_strndup(bl->niri_buf->str, llen);
		g_string_erase(bl->niri_buf, 0, (gssize)(llen + 1));
		if (llen > 0 && process_niri_event_line(bl, line))
			any_dirty = true;
		g_free(line);
	}
	if (any_dirty)
		render_niri_slots(bl, true);
	if (closed) {
		close_niri_stream(bl);
		if (!bl->stopped && !bl->niri_reconn_id)
			bl->niri_reconn_id = g_timeout_add(BL_NIRI_RECONN_MS,
							   on_niri_reconn, bl);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static bool start_niri_stream(struct ms_bar_live *bl)
{
	const char *sock = g_getenv("NIRI_SOCKET");
	struct sockaddr_un sa;
	const char req[] = "\"EventStream\"\n";
	size_t off = 0;
	int fd;
	int fl;

	if (!sock || sock[0] == '\0' || strlen(sock) >= sizeof(sa.sun_path))
		return false;
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return false;
	}
	while (off < sizeof(req) - 1) {
		ssize_t n = write(fd, req + off, sizeof(req) - 1 - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return false;
		}
		off += (size_t)n;
	}
	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	bl->niri_fd = fd;
	bl->niri_src = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR,
				     on_niri_fd_io, bl);
	return true;
}

/* ---------- 7. PipeWire 音量与麦克风（pactl subscribe 事件驱动） ---------- */

static void render_audio_slots(struct ms_bar_live *bl, bool notify)
{
	GString *txt = g_string_new(NULL);
	GString *js = g_string_new(NULL);
	bool chg = false;

	if ((bl->cfg.module_flags & MS_MOD_AUDIO) && bl->sink_valid) {
		if (bl->sink_muted) {
			fmt_micon(txt, "volume_off", bl->cfg.icon_size - 1);
			g_string_append(txt, " 静音");
			ms_bar_live_format_json(js, txt->str, "muted");
		} else {
			fmt_micon(txt, "volume_up", bl->cfg.icon_size - 1);
			g_string_append_printf(txt, " %d%%", bl->sink_vol);
			ms_bar_live_format_json(js, txt->str, NULL);
		}
		chg |= write_slot_file(bl->dir, bl->slot_cache, "audio",
				       js->str);
	} else {
		chg |= write_slot_file(bl->dir, bl->slot_cache, "audio", "");
	}

	g_string_truncate(txt, 0);
	if ((bl->cfg.module_flags & MS_MOD_MIC) && bl->src_valid) {
		if (bl->src_muted) {
			fmt_micon(txt, "mic_off", bl->cfg.icon_size - 1);
			g_string_append(txt, " 静音");
			ms_bar_live_format_json(js, txt->str, "source-muted");
		} else {
			fmt_micon(txt, "mic", bl->cfg.icon_size - 1);
			g_string_append_printf(txt, " %d%%", bl->src_vol);
			ms_bar_live_format_json(js, txt->str, NULL);
		}
		chg |= write_slot_file(bl->dir, bl->slot_cache, "mic", js->str);
	} else {
		chg |= write_slot_file(bl->dir, bl->slot_cache, "mic", "");
	}

	if (chg && notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_AUDIO);
	g_string_free(js, TRUE);
	g_string_free(txt, TRUE);
}

static bool parse_wpctl_vol_line(const char *line, int *pct_out,
				 bool *muted_out)
{
	const char *p;
	char *end = NULL;
	double v;

	if (!line)
		return false;
	p = strstr(line, "Volume:");
	if (!p)
		return false;
	p += 7;
	v = g_ascii_strtod(p, &end);
	if (end == p)
		return false;
	*pct_out = (int)(v * 100.0 + 0.5);
	if (*pct_out < 0)
		*pct_out = 0;
	*muted_out = strstr(line, "[MUTED]") != NULL;
	return true;
}

static void poll_audio_async(struct ms_bar_live *bl);

static void on_wpctl_done(GObject *src, GAsyncResult *res, gpointer data)
{
	struct ms_bar_live *bl = data;
	char *out = NULL;

	if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res,
						  &out, NULL, NULL) ||
	    bl->stopped) {
		g_free(out);
		if (!bl->stopped)
			bl->audio_inflight = false;
		return;
	}
	bl->audio_inflight = false;
	if (out) {
		char **lines = g_strsplit(out, "\n", -1);
		int i;
		int slot = 0;

		for (i = 0; lines && lines[i]; ++i) {
			if (strcmp(lines[i], "---") == 0) {
				slot = 1;
				continue;
			}
			if (slot == 0 &&
			    parse_wpctl_vol_line(lines[i], &bl->sink_vol,
						 &bl->sink_muted))
				bl->sink_valid = true;
			else if (slot == 1 &&
				 parse_wpctl_vol_line(lines[i], &bl->src_vol,
						      &bl->src_muted))
				bl->src_valid = true;
		}
		g_strfreev(lines);
		g_free(out);
		render_audio_slots(bl, true);
	}
	if (bl->audio_requeue) {
		bl->audio_requeue = false;
		poll_audio_async(bl);
	}
}

static void poll_audio_async(struct ms_bar_live *bl)
{
	const char *argv[] = {
		"/bin/sh", "-c",
		"wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null; "
		"echo ---; "
		"wpctl get-volume @DEFAULT_AUDIO_SOURCE@ 2>/dev/null",
		NULL
	};
	GSubprocess *proc;

	if (bl->stopped)
		return;
	if (bl->audio_inflight) {
		bl->audio_requeue = true;
		return;
	}
	proc = g_subprocess_newv(argv,
				 G_SUBPROCESS_FLAGS_STDOUT_PIPE |
				 G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
	if (!proc)
		return;
	bl->audio_inflight = true;
	g_subprocess_communicate_utf8_async(proc, NULL, bl->cancel,
					    on_wpctl_done, bl);
	g_object_unref(proc);
}

static gboolean on_audio_deb(gpointer data)
{
	struct ms_bar_live *bl = data;

	bl->audio_deb_id = 0;
	if (!bl->stopped)
		poll_audio_async(bl);
	return G_SOURCE_REMOVE;
}

static void on_pactl_line(GObject *src, GAsyncResult *res, gpointer data)
{
	struct ms_bar_live *bl = data;
	GDataInputStream *in = G_DATA_INPUT_STREAM(src);
	char *line;

	line = g_data_input_stream_read_line_finish_utf8(in, res, NULL, NULL);
	if (!line || bl->stopped) {
		g_free(line);
		return;
	}
	if ((strstr(line, "sink") || strstr(line, "source") ||
	     strstr(line, "server")) && bl->audio_deb_id == 0)
		bl->audio_deb_id = g_timeout_add(40, on_audio_deb, bl);
	g_free(line);
	g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, bl->cancel,
					    on_pactl_line, bl);
}

static gboolean on_audio_fallback_tick(gpointer data)
{
	struct ms_bar_live *bl = data;

	if (bl->stopped) {
		bl->audio_fallback_id = 0;
		return G_SOURCE_REMOVE;
	}
	if (bl->cfg.module_flags & (MS_MOD_AUDIO | MS_MOD_MIC))
		poll_audio_async(bl);
	return G_SOURCE_CONTINUE;
}

static void start_audio_watch(struct ms_bar_live *bl)
{
	char *bin = g_find_program_in_path("pactl");
	const char *argv[3];

	poll_audio_async(bl);
	if (!bin) {
		bl->audio_fallback_id = g_timeout_add_seconds(
			2, on_audio_fallback_tick, bl);
		return;
	}
	argv[0] = bin;
	argv[1] = "subscribe";
	argv[2] = NULL;
	bl->pactl_proc = g_subprocess_newv(argv,
					   G_SUBPROCESS_FLAGS_STDOUT_PIPE |
					   G_SUBPROCESS_FLAGS_STDERR_SILENCE,
					   NULL);
	g_free(bin);
	if (!bl->pactl_proc) {
		bl->audio_fallback_id = g_timeout_add_seconds(
			2, on_audio_fallback_tick, bl);
		return;
	}
	bl->pactl_in = g_data_input_stream_new(
		g_subprocess_get_stdout_pipe(bl->pactl_proc));
	g_data_input_stream_read_line_async(bl->pactl_in, G_PRIORITY_DEFAULT,
					    bl->cancel, on_pactl_line, bl);
}

/* ---------- 8. MPRIS 媒体播放槽位（playerctl --follow 事件驱动） ---------- */

static void render_media_slot(struct ms_bar_live *bl, bool notify)
{
	GString *txt = g_string_new(NULL);
	GString *esc = g_string_new(NULL);
	GString *js = g_string_new(NULL);
	bool chg;

	if ((bl->cfg.module_flags & MS_MOD_MEDIA) &&
	    bl->media_title[0] != '\0' &&
	    (strcmp(bl->media_status, "Playing") == 0 ||
	     strcmp(bl->media_status, "Paused") == 0)) {
		bool paused = strcmp(bl->media_status, "Paused") == 0;

		ms_bar_live_truncate_markup(bl->media_title, 22, esc);
		fmt_micon(txt, "music_note", bl->cfg.icon_size - 1);
		if (paused)
			g_string_append_printf(txt, " <i>%s</i>", esc->str);
		else
			g_string_append_printf(txt, " %s", esc->str);
		ms_bar_live_format_json(js, txt->str,
					paused ? "paused" : "playing");
	}
	chg = write_slot_file(bl->dir, bl->slot_cache, "media", js->str);
	if (chg && notify)
		ms_bar_live_signal_waybar(MS_BAR_SIG_MEDIA);
	g_string_free(js, TRUE);
	g_string_free(esc, TRUE);
	g_string_free(txt, TRUE);
}

static void on_media_line(GObject *src, GAsyncResult *res, gpointer data)
{
	struct ms_bar_live *bl = data;
	GDataInputStream *in = G_DATA_INPUT_STREAM(src);
	char *line;

	line = g_data_input_stream_read_line_finish_utf8(in, res, NULL, NULL);
	if (!line || bl->stopped) {
		g_free(line);
		return;
	}
	{
		char *tab = strchr(line, '\t');

		if (tab) {
			*tab = '\0';
			snprintf(bl->media_status, sizeof(bl->media_status),
				 "%s", line);
			snprintf(bl->media_title, sizeof(bl->media_title),
				 "%s", tab + 1);
			g_strstrip(bl->media_title);
		} else {
			bl->media_status[0] = '\0';
			bl->media_title[0] = '\0';
		}
		render_media_slot(bl, true);
	}
	g_free(line);
	g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, bl->cancel,
					    on_media_line, bl);
}

static void start_media_watch(struct ms_bar_live *bl)
{
	char *bin = g_find_program_in_path("playerctl");
	const char *argv[6];

	write_slot_file(bl->dir, bl->slot_cache, "media", "");
	if (!bin)
		return;
	argv[0] = bin;
	argv[1] = "--follow";
	argv[2] = "metadata";
	argv[3] = "--format";
	argv[4] = "{{status}}\t{{title}}";
	argv[5] = NULL;
	bl->media_proc = g_subprocess_newv(argv,
					   G_SUBPROCESS_FLAGS_STDOUT_PIPE |
					   G_SUBPROCESS_FLAGS_STDERR_SILENCE,
					   NULL);
	g_free(bin);
	if (!bl->media_proc)
		return;
	bl->media_in = g_data_input_stream_new(
		g_subprocess_get_stdout_pipe(bl->media_proc));
	g_data_input_stream_read_line_async(bl->media_in, G_PRIORITY_DEFAULT,
					    bl->cancel, on_media_line, bl);
}

static gboolean on_boot_resync_cb(gpointer data)
{
	struct ms_bar_live *bl = data;

	bl->boot_resync_id = 0;
	if (!bl->stopped)
		ms_bar_live_resync_signals();
	return G_SOURCE_REMOVE;
}

/* ---------- 9. 公共生命周期管理 ---------- */

struct ms_bar_live *ms_bar_live_start(const struct ms_config *cfg)
{
	struct ms_bar_live *bl;

	if (!cfg)
		return NULL;
	bl = g_new0(struct ms_bar_live, 1);
	bl->cfg = *cfg;
	bl->niri_fd = -1;
	if (ms_bar_live_dir(bl->dir, sizeof(bl->dir)) != 0) {
		g_free(bl);
		return NULL;
	}
	bl->slot_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
					       g_free, g_free);
	bl->win_titles = g_hash_table_new_full(g_direct_hash, g_direct_equal,
					       NULL, g_free);
	bl->cancel = g_cancellable_new();
	bl->niri_buf = g_string_sized_new(4096);

	/* 同步初始化全量槽位，确保 Waybar 启动或热切后立即可读 */
	sync_static_internal(bl->dir, bl->slot_cache, &bl->cfg);
	ms_bar_live_signal_waybar(MS_BAR_SIG_STATIC);

	update_clock_slot(bl, true);
	schedule_next_clock(bl);

	update_metrics_slots(bl, true);
	sync_metrics_timer(bl);

	update_network_slot(bl, true);
	sync_net_timer(bl);

	render_niri_slots(bl, true);
	if (!start_niri_stream(bl) && g_getenv("NIRI_SOCKET"))
		bl->niri_reconn_id = g_timeout_add(BL_NIRI_RECONN_MS,
						   on_niri_reconn, bl);

	start_audio_watch(bl);
	start_media_watch(bl);
	/* 延迟 750ms 复播一次全量信号，消除与 Waybar 并行冷启动的时序竞态 */
	bl->boot_resync_id = g_timeout_add(750, on_boot_resync_cb, bl);
	return bl;
}

void ms_bar_live_reload(struct ms_bar_live *bl, const struct ms_config *cfg)
{
	if (!bl || !cfg || bl->stopped)
		return;
	bl->cfg = *cfg;

	if (sync_static_internal(bl->dir, bl->slot_cache, &bl->cfg))
		ms_bar_live_signal_waybar(MS_BAR_SIG_STATIC);

	update_clock_slot(bl, true);
	schedule_next_clock(bl);

	update_metrics_slots(bl, true);
	sync_metrics_timer(bl);

	update_network_slot(bl, true);
	sync_net_timer(bl);

	render_niri_slots(bl, true);
	render_audio_slots(bl, true);
	if ((bl->cfg.module_flags & (MS_MOD_AUDIO | MS_MOD_MIC)) &&
	    (!bl->sink_valid || !bl->src_valid))
		poll_audio_async(bl);
	render_media_slot(bl, true);
}

void ms_bar_live_stop(struct ms_bar_live *bl)
{
	if (!bl)
		return;
	bl->stopped = true;
	if (bl->cancel)
		g_cancellable_cancel(bl->cancel);
	if (bl->clock_id) {
		g_source_remove(bl->clock_id);
		bl->clock_id = 0;
	}
	if (bl->metrics_id) {
		g_source_remove(bl->metrics_id);
		bl->metrics_id = 0;
	}
	if (bl->net_id) {
		g_source_remove(bl->net_id);
		bl->net_id = 0;
	}
	if (bl->audio_deb_id) {
		g_source_remove(bl->audio_deb_id);
		bl->audio_deb_id = 0;
	}
	if (bl->audio_fallback_id) {
		g_source_remove(bl->audio_fallback_id);
		bl->audio_fallback_id = 0;
	}
	if (bl->boot_resync_id) {
		g_source_remove(bl->boot_resync_id);
		bl->boot_resync_id = 0;
	}
	if (bl->niri_reconn_id) {
		g_source_remove(bl->niri_reconn_id);
		bl->niri_reconn_id = 0;
	}
	close_niri_stream(bl);
	if (bl->pactl_proc) {
		g_subprocess_force_exit(bl->pactl_proc);
		g_clear_object(&bl->pactl_proc);
	}
	g_clear_object(&bl->pactl_in);
	if (bl->media_proc) {
		g_subprocess_force_exit(bl->media_proc);
		g_clear_object(&bl->media_proc);
	}
	g_clear_object(&bl->media_in);
	g_clear_object(&bl->cancel);
	if (bl->niri_buf) {
		g_string_free(bl->niri_buf, TRUE);
		bl->niri_buf = NULL;
	}
	g_clear_pointer(&bl->win_titles, g_hash_table_destroy);
	g_clear_pointer(&bl->slot_cache, g_hash_table_destroy);
	g_free(bl);
}
