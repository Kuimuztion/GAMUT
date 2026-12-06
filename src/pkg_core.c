/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * pkg_core.c - 跨发行版自适应软件包管理核心引擎
 *
 * 自动检测主机原生包管理器（dnf5 / dnf / pacman / apt / zypper / emerge /
 * apk / xbps），提供统一的检查更新、仓库搜索、已安装包列表与基于 pkexec 的
 * 流式进度安装/更新/卸载能力。
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <poll.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "pkg_core.h"

#define PKG_MAX_ITEMS	8192

static void copy_str(char *dst, size_t cap, const char *src)
{
	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	snprintf(dst, cap, "%s", src);
}

static bool has_prog(const char *name)
{
	char *p = g_find_program_in_path(name);

	if (!p)
		return false;
	g_free(p);
	return true;
}

enum ms_pkg_backend ms_pkg_detect_backend(void)
{
	if (has_prog("dnf5"))
		return MS_PKG_DNF5;
	if (has_prog("dnf"))
		return MS_PKG_DNF;
	if (has_prog("pacman"))
		return MS_PKG_PACMAN;
	if (has_prog("apt-get"))
		return MS_PKG_APT;
	if (has_prog("zypper"))
		return MS_PKG_ZYPPER;
	if (has_prog("emerge"))
		return MS_PKG_EMERGE;
	if (has_prog("apk"))
		return MS_PKG_APK;
	if (has_prog("xbps-install"))
		return MS_PKG_XBPS;
	return MS_PKG_NONE;
}

const char *ms_pkg_backend_name(enum ms_pkg_backend b)
{
	switch (b) {
	case MS_PKG_DNF5:
		return "DNF5";
	case MS_PKG_DNF:
		return "DNF";
	case MS_PKG_PACMAN:
		return "Pacman";
	case MS_PKG_APT:
		return "APT";
	case MS_PKG_ZYPPER:
		return "Zypper";
	case MS_PKG_EMERGE:
		return "Portage (emerge)";
	case MS_PKG_APK:
		return "APK";
	case MS_PKG_XBPS:
		return "XBPS";
	default:
		return "Unknown";
	}
}

void ms_pkg_list_init(struct ms_pkg_list *list)
{
	if (!list)
		return;
	memset(list, 0, sizeof(*list));
}

void ms_pkg_list_destroy(struct ms_pkg_list *list)
{
	if (!list)
		return;
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static bool pkg_list_contains(const struct ms_pkg_list *list, const char *name)
{
	size_t i;

	for (i = 0; i < list->count; ++i) {
		if (strcmp(list->items[i].name, name) == 0)
			return true;
	}
	return false;
}

static int pkg_list_push(struct ms_pkg_list *list, const char *name,
			 const char *ver, const char *sum)
{
	struct ms_pkg_item *it;

	if (!name || name[0] == '\0' || list->count >= PKG_MAX_ITEMS)
		return 0;
	if (list->count >= list->cap) {
		size_t ncap = list->cap ? list->cap * 2 : 32;
		struct ms_pkg_item *tmp = reallocarray(list->items, ncap,
						       sizeof(*tmp));

		if (!tmp)
			return -ENOMEM;
		list->items = tmp;
		list->cap = ncap;
	}
	it = &list->items[list->count++];
	memset(it, 0, sizeof(*it));
	copy_str(it->name, sizeof(it->name), name);
	copy_str(it->version, sizeof(it->version), ver ? ver : "");
	copy_str(it->summary, sizeof(it->summary), sum ? sum : "");
	return 0;
}

/* 剥离 dnf 输出中的架构后缀（如 "vim-enhanced.x86_64" -> "vim-enhanced"） */
static void strip_rpm_arch(char *name)
{
	static const char *const arches[] = {
		".x86_64", ".noarch", ".aarch64", ".i686", ".ppc64le", ".s390x"
	};
	size_t i;
	size_t len = strlen(name);

	for (i = 0; i < G_N_ELEMENTS(arches); ++i) {
		size_t alen = strlen(arches[i]);

		if (len > alen && strcmp(name + len - alen, arches[i]) == 0) {
			name[len - alen] = '\0';
			return;
		}
	}
}

static bool valid_pkg_token(const char *s)
{
	const char *p;

	if (!s || s[0] == '\0' || s[0] == '-')
		return false;
	for (p = s; *p; ++p) {
		unsigned char c = (unsigned char)*p;

		if (isalnum(c) || c == '-' || c == '_' || c == '.' ||
		    c == '+' || c == '/' || c == ':' || c == '@')
			continue;
		return false;
	}
	return true;
}

static bool spawn_capture(char *const *argv, char **out_txt, int *exit_code)
{
	gint status = 0;
	gboolean ok = g_spawn_sync(
		NULL, (char **)argv, NULL,
		G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL |
		G_SPAWN_STDIN_FROM_DEV_NULL,
		NULL, NULL, out_txt, NULL, &status, NULL);

	if (exit_code) {
		if (ok && WIFEXITED(status))
			*exit_code = WEXITSTATUS(status);
		else
			*exit_code = -1;
	}
	return ok != FALSE;
}

static bool is_dnf_noise_line(const char *l)
{
	return l[0] == '\0' || l[0] == '=' ||
	       g_str_has_prefix(l, "Matched") ||
	       g_str_has_prefix(l, "Last ") ||
	       g_str_has_prefix(l, "Updating ") ||
	       g_str_has_prefix(l, "Repositories ") ||
	       g_str_has_prefix(l, "Importing ") ||
	       g_str_has_prefix(l, "UserID") ||
	       g_str_has_prefix(l, "Fingerprint") ||
	       g_str_has_prefix(l, "From") ||
	       g_str_has_prefix(l, "Is this ok") ||
	       g_str_has_prefix(l, "No matches") ||
	       g_str_has_prefix(l, "Obsoleting ");
}

/* ---------- 1. 检查系统更新 ---------- */

static void parse_dnf_updates(const char *txt, struct ms_pkg_list *out)
{
	char **lines = g_strsplit(txt, "\n", -1);
	int i;

	for (i = 0; lines && lines[i]; ++i) {
		char *l = g_strstrip(lines[i]);
		char pkg[128];
		char ver[96];
		char repo[96];

		if (is_dnf_noise_line(l))
			continue;
		if (sscanf(l, "%127s %95s %95s", pkg, ver, repo) == 3 &&
		    valid_pkg_token(pkg) &&
		    (strchr(ver, '.') != NULL || strchr(ver, '-') != NULL)) {
			strip_rpm_arch(pkg);
			if (!pkg_list_contains(out, pkg))
				pkg_list_push(out, pkg, ver, repo);
		}
	}
	g_strfreev(lines);
}

static void parse_generic_updates(const char *txt, struct ms_pkg_list *out)
{
	char **lines = g_strsplit(txt, "\n", -1);
	int i;

	for (i = 0; lines && lines[i]; ++i) {
		char *l = g_strstrip(lines[i]);
		char pkg[128];
		char ver[96];

		if (l[0] == '\0' || g_str_has_prefix(l, "Listing"))
			continue;
		if (sscanf(l, "%127s %95s", pkg, ver) >= 1) {
			char *sl = strchr(pkg, '/');

			if (sl)
				*sl = '\0';
			if (valid_pkg_token(pkg))
				pkg_list_push(out, pkg, ver, "");
		}
	}
	g_strfreev(lines);
}

int ms_pkg_check_updates(enum ms_pkg_backend b, struct ms_pkg_list *out)
{
	char *txt = NULL;

	if (!out)
		return -EINVAL;
	ms_pkg_list_destroy(out);
	if (b == MS_PKG_NONE)
		return -ENOENT;

	if (b == MS_PKG_DNF5) {
		char *argv[] = {
			"dnf5", "--color=never", "--assumeno",
			"check-upgrade", "-q", NULL
		};

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_dnf_updates(txt, out);
	} else if (b == MS_PKG_DNF) {
		char *argv[] = {
			"dnf", "--assumeno", "check-upgrade", "-q", NULL
		};

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_dnf_updates(txt, out);
	} else if (b == MS_PKG_PACMAN) {
		char *argv[] = {
			has_prog("checkupdates") ? "checkupdates" : "pacman",
			has_prog("checkupdates") ? NULL : "-Qu", NULL
		};

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_APT) {
		char *argv[] = { "apt", "list", "--upgradable", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_ZYPPER) {
		char *argv[] = { "zypper", "-q", "lu", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_EMERGE) {
		char *argv[] = { "emerge", "-puDN", "@world", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_APK) {
		char *argv[] = { "apk", "version", "-l", "<", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_XBPS) {
		char *argv[] = { "xbps-install", "-nuM", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	}
	g_free(txt);
	return 0;
}

/* ---------- 2. 仓库搜索 ---------- */

static void parse_search_lines(const char *txt, struct ms_pkg_list *out)
{
	char **lines = g_strsplit(txt, "\n", -1);
	int i;

	for (i = 0; lines && lines[i]; ++i) {
		char *l = g_strstrip(lines[i]);
		char *sep;
		char *sum;
		char pkg[128];

		if (is_dnf_noise_line(l))
			continue;
		/* DNF5 用制表符分隔；DNF4 用 " : "；APT/APK 用 " - " */
		sep = strchr(l, '\t');
		if (sep) {
			sum = sep + 1;
		} else if ((sep = strstr(l, " : ")) != NULL) {
			sum = sep + 3;
		} else if ((sep = strstr(l, " - ")) != NULL) {
			sum = sep + 3;
		} else {
			continue;
		}
		*sep = '\0';
		copy_str(pkg, sizeof(pkg), g_strstrip(l));
		strip_rpm_arch(pkg);
		if (valid_pkg_token(pkg) && !pkg_list_contains(out, pkg))
			pkg_list_push(out, pkg, "", g_strstrip(sum));
	}
	g_strfreev(lines);
}

static void parse_pacman_search(const char *txt, struct ms_pkg_list *out)
{
	char **lines = g_strsplit(txt, "\n", -1);
	int i;

	for (i = 0; lines && lines[i]; ++i) {
		char *l = lines[i];
		char repo_pkg[128];
		char ver[96];
		char *sl;
		const char *desc = "";

		if (l[0] == '\0' || isspace((unsigned char)l[0]))
			continue;
		if (sscanf(l, "%127s %95s", repo_pkg, ver) != 2)
			continue;
		sl = strchr(repo_pkg, '/');
		if (!sl)
			continue;
		if (lines[i + 1] && isspace((unsigned char)lines[i + 1][0])) {
			desc = g_strstrip(lines[i + 1]);
			++i;
		}
		if (valid_pkg_token(sl + 1) && !pkg_list_contains(out, sl + 1))
			pkg_list_push(out, sl + 1, ver, desc);
	}
	g_strfreev(lines);
}

void ms_pkg_parse_search_output(enum ms_pkg_backend b, const char *txt,
				struct ms_pkg_list *out)
{
	if (!txt || !out)
		return;
	if (b == MS_PKG_PACMAN)
		parse_pacman_search(txt, out);
	else if (b == MS_PKG_ZYPPER || b == MS_PKG_EMERGE ||
		 b == MS_PKG_XBPS)
		parse_generic_updates(txt, out);
	else
		parse_search_lines(txt, out);
}

int ms_pkg_search(enum ms_pkg_backend b, const char *query,
		  struct ms_pkg_list *out)
{
	char *txt = NULL;
	int code = -1;

	if (!out || !query || query[0] == '\0')
		return -EINVAL;
	ms_pkg_list_destroy(out);
	if (b == MS_PKG_NONE)
		return -ENOENT;

	if (b == MS_PKG_DNF5) {
		/* 优先走 -C 本地缓存秒搜并避开 GPG 交互提示；无缓存再回退 */
		char *argv_c[] = {
			"dnf5", "--color=never", "-C", "search", "-q",
			(char *)query, NULL
		};
		char *argv_fb[] = {
			"dnf5", "--color=never", "--assumeno", "search", "-q",
			(char *)query, NULL
		};

		if (!spawn_capture(argv_c, &txt, &code) || code != 0) {
			g_free(txt);
			txt = NULL;
			spawn_capture(argv_fb, &txt, NULL);
		}
	} else if (b == MS_PKG_DNF) {
		char *argv_c[] = {
			"dnf", "-C", "search", "-q", (char *)query, NULL
		};
		char *argv_fb[] = {
			"dnf", "--assumeno", "search", "-q", (char *)query,
			NULL
		};

		if (!spawn_capture(argv_c, &txt, &code) || code != 0) {
			g_free(txt);
			txt = NULL;
			spawn_capture(argv_fb, &txt, NULL);
		}
	} else if (b == MS_PKG_PACMAN) {
		char *argv[] = { "pacman", "-Ss", (char *)query, NULL };

		spawn_capture(argv, &txt, NULL);
	} else if (b == MS_PKG_APT) {
		char *argv[] = { "apt-cache", "search", (char *)query, NULL };

		spawn_capture(argv, &txt, NULL);
	} else if (b == MS_PKG_ZYPPER) {
		char *argv[] = { "zypper", "-q", "se", (char *)query, NULL };

		spawn_capture(argv, &txt, NULL);
	} else if (b == MS_PKG_EMERGE) {
		char *argv[] = { "emerge", "--search", (char *)query, NULL };

		spawn_capture(argv, &txt, NULL);
	} else if (b == MS_PKG_APK) {
		char *argv[] = { "apk", "search", "-v", (char *)query, NULL };

		spawn_capture(argv, &txt, NULL);
	} else if (b == MS_PKG_XBPS) {
		char *argv[] = { "xbps-query", "-Rs", (char *)query, NULL };

		spawn_capture(argv, &txt, NULL);
	}
	if (txt)
		ms_pkg_parse_search_output(b, txt, out);
	g_free(txt);
	ms_pkg_mark_installed(b, out);
	return 0;
}

/* ---------- 2.5 批量检测搜索结果已安装状态 ---------- */

static void mark_names_from_lines(struct ms_pkg_list *list, const char *txt,
				  bool require_dpkg_ok)
{
	GHashTable *set = g_hash_table_new_full(g_str_hash, g_str_equal,
						g_free, NULL);
	char **lines = g_strsplit(txt, "\n", -1);
	size_t i;
	int k;

	for (k = 0; lines && lines[k]; ++k) {
		char *l = g_strstrip(lines[k]);

		if (l[0] == '\0')
			continue;
		if (require_dpkg_ok) {
			char *tab = strchr(l, '\t');

			if (!tab || !strstr(tab + 1, "install ok installed"))
				continue;
			*tab = '\0';
			g_strstrip(l);
		} else if (strchr(l, ' ') != NULL) {
			/* rpm -q 对未安装包会输出 "package xxx is not..." */
			continue;
		}
		if (valid_pkg_token(l))
			g_hash_table_add(set, g_strdup(l));
	}
	for (i = 0; i < list->count; ++i) {
		const char *nm = list->items[i].name;

		list->items[i].installed =
			g_hash_table_contains(set, nm) != FALSE;
	}
	g_strfreev(lines);
	g_hash_table_destroy(set);
}

void ms_pkg_mark_installed(enum ms_pkg_backend b, struct ms_pkg_list *list)
{
	size_t lim;
	size_t i;
	char **argv;
	char *txt = NULL;
	size_t base = 0;

	if (!list || list->count == 0 || b == MS_PKG_NONE)
		return;
	lim = list->count > 160 ? 160 : list->count;
	argv = g_new0(char *, lim + 6);

	if (b == MS_PKG_DNF5 || b == MS_PKG_DNF || b == MS_PKG_ZYPPER) {
		argv[base++] = (char *)"rpm";
		argv[base++] = (char *)"-q";
		argv[base++] = (char *)"--qf";
		argv[base++] = (char *)"%{NAME}\n";
	} else if (b == MS_PKG_PACMAN) {
		argv[base++] = (char *)"pacman";
		argv[base++] = (char *)"-Qq";
	} else if (b == MS_PKG_APT) {
		argv[base++] = (char *)"dpkg-query";
		argv[base++] = (char *)"-W";
		argv[base++] = (char *)"-f=${Package}\t${Status}\n";
	} else {
		g_free(argv);
		return;
	}
	for (i = 0; i < lim; ++i)
		argv[base + i] = list->items[i].name;
	argv[base + lim] = NULL;

	if (spawn_capture(argv, &txt, NULL) && txt)
		mark_names_from_lines(list, txt, b == MS_PKG_APT);
	g_free(txt);
	g_free(argv);
}

/* ---------- 3. 已安装软件包列表 ---------- */

static int cmp_pkg_name(const void *a, const void *b)
{
	const struct ms_pkg_item *pa = a;
	const struct ms_pkg_item *pb = b;

	return g_ascii_strcasecmp(pa->name, pb->name);
}

static void parse_tab_installed(const char *txt, struct ms_pkg_list *out)
{
	char **lines = g_strsplit(txt, "\n", -1);
	int i;

	for (i = 0; lines && lines[i]; ++i) {
		char **cols = g_strsplit(lines[i], "\t", 3);

		if (cols && cols[0] && valid_pkg_token(cols[0])) {
			pkg_list_push(out, cols[0],
				      cols[1] ? cols[1] : "",
				      (cols[1] && cols[2]) ? cols[2] : "");
		}
		g_strfreev(cols);
	}
	g_strfreev(lines);
	if (out->count > 1)
		qsort(out->items, out->count, sizeof(*out->items),
		      cmp_pkg_name);
}

int ms_pkg_list_installed(enum ms_pkg_backend b, struct ms_pkg_list *out)
{
	char *txt = NULL;

	if (!out)
		return -EINVAL;
	ms_pkg_list_destroy(out);
	if (b == MS_PKG_NONE)
		return -ENOENT;

	if (b == MS_PKG_DNF5 || b == MS_PKG_DNF || b == MS_PKG_ZYPPER) {
		char *argv[] = {
			"rpm", "-qa", "--qf",
			"%{NAME}\t%{VERSION}-%{RELEASE}\t%{SUMMARY}\n", NULL
		};

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_tab_installed(txt, out);
	} else if (b == MS_PKG_APT) {
		char *argv[] = {
			"dpkg-query", "-W",
			"-f=${Package}\t${Version}\t${binary:Summary}\n",
			NULL
		};

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_tab_installed(txt, out);
	} else if (b == MS_PKG_PACMAN) {
		char *argv[] = { "pacman", "-Qe", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_EMERGE) {
		char *argv[] = { "qlist", "-I", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_APK) {
		char *argv[] = { "apk", "info", "-v", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	} else if (b == MS_PKG_XBPS) {
		char *argv[] = { "xbps-query", "-m", NULL };

		if (spawn_capture(argv, &txt, NULL) && txt)
			parse_generic_updates(txt, out);
	}
	g_free(txt);
	return 0;
}

/* ---------- 4. 实时进度解析与 PTY/提权事务执行 ---------- */

void ms_pkg_strip_ansi(const char *src, char *dst, size_t cap)
{
	size_t n = 0;
	const unsigned char *p = (const unsigned char *)src;

	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	while (*p && n + 1 < cap) {
		if (*p == 0x1b) {
			++p;
			if (*p == '[') {
				++p;
				while (*p && (*p < 0x40 || *p > 0x7e))
					++p;
				if (*p)
					++p;
			} else if (*p == ']') {
				++p;
				while (*p) {
					if (*p == 0x07) {
						++p;
						break;
					}
					if (*p == 0x1b && p[1] == '\\') {
						p += 2;
						break;
					}
					++p;
				}
			} else if (*p) {
				++p;
			}
			continue;
		}
		if (*p < 0x20 && *p != '\t') {
			++p;
			continue;
		}
		dst[n++] = (char)*p++;
	}
	dst[n] = '\0';
}

double ms_pkg_parse_progress_line(const char *line)
{
	char clean[512];
	const char *p;
	int cur = 0;
	int tot = 0;
	bool has_frac = false;
	int pct = -1;

	if (!line)
		return -1.0;
	ms_pkg_strip_ansi(line, clean, sizeof(clean));

	/* 匹配 "[ 3/10]" 或 "(3/10)" 步进分母 */
	for (p = clean; *p; ++p) {
		if ((*p == '[' || *p == '(') &&
		    sscanf(p + 1, " %d / %d", &cur, &tot) == 2 &&
		    tot > 0 && cur >= 0 && cur <= tot) {
			has_frac = true;
			break;
		}
	}
	/* 匹配 "65%" 百分比（自动跳过 "???%"） */
	for (p = clean; *p; ++p) {
		if (*p == '%' && p > clean && isdigit((unsigned char)p[-1])) {
			const char *s = p - 1;
			int v;

			while (s > clean && isdigit((unsigned char)s[-1]))
				--s;
			v = atoi(s);
			if (v >= 0 && v <= 100)
				pct = v;
		}
	}
	if (has_frac && pct >= 0 && cur >= 1)
		return ((double)(cur - 1) + (double)pct / 100.0) / (double)tot;
	if (has_frac)
		return (double)cur / (double)tot;
	if (pct >= 0)
		return (double)pct / 100.0;
	return -1.0;
}

static const char *backend_action_bin(enum ms_pkg_backend b,
				      enum ms_pkg_action act)
{
	switch (b) {
	case MS_PKG_DNF5:
		return "dnf5";
	case MS_PKG_DNF:
		return "dnf";
	case MS_PKG_PACMAN:
		return "pacman";
	case MS_PKG_APT:
		return "apt-get";
	case MS_PKG_ZYPPER:
		return "zypper";
	case MS_PKG_EMERGE:
		return "emerge";
	case MS_PKG_APK:
		return "apk";
	case MS_PKG_XBPS:
		return act == MS_PKG_ACT_REMOVE ? "xbps-remove" :
		       "xbps-install";
	default:
		return NULL;
	}
}

bool ms_pkg_has_nopasswd_sudo(enum ms_pkg_backend b)
{
	const char *bin_name = backend_action_bin(b, MS_PKG_ACT_UPGRADE_ALL);
	char *prog;
	char *real_p;
	char *out = NULL;
	char *argv[5];
	gint status = 0;
	bool ok;

	if (!bin_name || !has_prog("sudo"))
		return false;
	prog = g_find_program_in_path(bin_name);
	if (!prog)
		return false;
	real_p = realpath(prog, NULL);
	argv[0] = (char *)"sudo";
	argv[1] = (char *)"-n";
	argv[2] = (char *)"-l";
	argv[3] = real_p ? real_p : prog;
	argv[4] = NULL;
	ok = g_spawn_sync(NULL, argv, NULL,
			  G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, &out, NULL, &status, NULL) &&
	     g_spawn_check_wait_status(status, NULL);
	g_free(out);
	free(real_p);
	g_free(prog);
	return ok;
}

static int build_priv_argv(enum ms_pkg_backend b, enum ms_pkg_action act,
			   const char *pkg, bool use_sudo_n, char *argv[12],
			   char **owned_bin)
{
	const char *bin_name = backend_action_bin(b, act);
	char *prog;
	char *real_p;
	int n = 0;

	if (!bin_name)
		return -ENOENT;
	prog = g_find_program_in_path(bin_name);
	if (!prog)
		return -ENOENT;
	real_p = realpath(prog, NULL);
	*owned_bin = real_p ? g_strdup(real_p) : g_strdup(prog);
	free(real_p);
	g_free(prog);

	if (use_sudo_n) {
		argv[n++] = (char *)"sudo";
		argv[n++] = (char *)"-n";
	} else {
		argv[n++] = (char *)"pkexec";
	}
	argv[n++] = *owned_bin;

	if (b == MS_PKG_DNF5 || b == MS_PKG_DNF) {
		if (b == MS_PKG_DNF5)
			argv[n++] = (char *)"--color=never";
		if (act == MS_PKG_ACT_UPGRADE_ALL) {
			argv[n++] = (char *)"upgrade";
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)"install";
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"remove";
			argv[n++] = (char *)pkg;
		}
		argv[n++] = (char *)"-y";
	} else if (b == MS_PKG_PACMAN) {
		if (act == MS_PKG_ACT_UPGRADE_ALL) {
			argv[n++] = (char *)"-Syu";
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)"-S";
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"-Rns";
			argv[n++] = (char *)pkg;
		}
		argv[n++] = (char *)"--noconfirm";
	} else if (b == MS_PKG_APT) {
		if (act == MS_PKG_ACT_UPGRADE_ALL) {
			argv[n++] = (char *)"upgrade";
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)"install";
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"remove";
			argv[n++] = (char *)pkg;
		}
		argv[n++] = (char *)"-y";
	} else if (b == MS_PKG_ZYPPER) {
		argv[n++] = (char *)"-n";
		if (act == MS_PKG_ACT_UPGRADE_ALL) {
			argv[n++] = (char *)"up";
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)"in";
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"rm";
			argv[n++] = (char *)pkg;
		}
	} else if (b == MS_PKG_EMERGE) {
		if (act == MS_PKG_ACT_UPGRADE_ALL) {
			argv[n++] = (char *)"-uDN";
			argv[n++] = (char *)"@world";
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"--unmerge";
			argv[n++] = (char *)pkg;
		}
	} else if (b == MS_PKG_APK) {
		if (act == MS_PKG_ACT_UPGRADE_ALL) {
			argv[n++] = (char *)"upgrade";
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)"add";
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"del";
			argv[n++] = (char *)pkg;
		}
	} else if (b == MS_PKG_XBPS) {
		if (act == MS_PKG_ACT_REMOVE) {
			argv[n++] = (char *)"-Ry";
			argv[n++] = (char *)pkg;
		} else if (act == MS_PKG_ACT_INSTALL) {
			argv[n++] = (char *)"-Sy";
			argv[n++] = (char *)pkg;
		} else {
			argv[n++] = (char *)"-Suy";
		}
	} else {
		g_free(*owned_bin);
		*owned_bin = NULL;
		return -ENOENT;
	}
	argv[n] = NULL;
	return 0;
}

/*
 * map_dnf_phase_progress - 将 DNF 多阶段局部百分比映射为平滑单调全局进度
 *
 * 避免仓库刷新达 100% 时进度条提前满格又归零：
 *   阶段 0（仓库同步）-> 0.04..0.15
 *   阶段 1（下载软件包）-> 0.15..0.60
 *   阶段 2（安装/升级/卸载事务）-> 0.60..0.99
 */
static double map_dnf_phase_progress(const char *clean, double raw, int *phase)
{
	if (strstr(clean, "Updating and loading repositories") != NULL) {
		*phase = 0;
		return 0.05;
	}
	if (strstr(clean, "Downloading Packages") != NULL ||
	    strstr(clean, "Downloading packages") != NULL) {
		*phase = 1;
		return 0.15;
	}
	if (strstr(clean, "Running transaction") != NULL ||
	    strstr(clean, "Installing ") != NULL ||
	    strstr(clean, "Upgrading ") != NULL ||
	    strstr(clean, "Removing ") != NULL ||
	    strstr(clean, "Erasing ") != NULL) {
		*phase = 2;
	}
	if (strstr(clean, "Complete!") != NULL)
		return 1.0;
	if (raw < 0.0)
		return -1.0;
	if (*phase == 0)
		return 0.05 + raw * 0.10;
	if (*phase == 1)
		return 0.15 + raw * 0.45;
	return 0.60 + raw * 0.39;
}

static void emit_action_line(enum ms_pkg_backend b, const char *raw_line,
			     int *phase, double *best_prog,
			     ms_pkg_progress_fn cb, void *user_data)
{
	char clean[512];
	double p;

	ms_pkg_strip_ansi(raw_line, clean, sizeof(clean));
	g_strstrip(clean);
	if (clean[0] == '\0' || g_str_has_prefix(clean, ">>> Status code:"))
		return;
	p = ms_pkg_parse_progress_line(clean);
	if (b == MS_PKG_DNF5 || b == MS_PKG_DNF)
		p = map_dnf_phase_progress(clean, p, phase);
	if (p >= 0.0) {
		if (p < *best_prog)
			p = *best_prog;
		else
			*best_prog = p;
	}
	if (cb)
		cb(p, clean, user_data);
}

static bool open_action_stream(int *rd_fd, int *wr_fd)
{
	struct winsize ws;
	int pfd[2];

	memset(&ws, 0, sizeof(ws));
	ws.ws_row = 24;
	ws.ws_col = 100;
	/* 优先分配伪终端使 dnf5/pacman/apt 即时输出真实百分比与行缓冲进度 */
	if (openpty(rd_fd, wr_fd, NULL, NULL, &ws) == 0) {
		struct termios tio;

		if (tcgetattr(*wr_fd, &tio) == 0) {
			tio.c_lflag &= ~(tcflag_t)ECHO;
			tcsetattr(*wr_fd, TCSANOW, &tio);
		}
		fcntl(*rd_fd, F_SETFD, FD_CLOEXEC);
		return true;
	}
	if (pipe(pfd) == 0) {
		fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
		*rd_fd = pfd[0];
		*wr_fd = pfd[1];
		return true;
	}
	return false;
}

static void drain_action_fd(int rd_fd, enum ms_pkg_backend b,
			    ms_pkg_progress_fn cb, void *user_data)
{
	char rbuf[1024];
	char line[512];
	size_t llen = 0;
	int phase = 0;
	double best_prog = 0.0;

	for (;;) {
		ssize_t n = read(rd_fd, rbuf, sizeof(rbuf));
		ssize_t i;

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		for (i = 0; i < n; ++i) {
			char c = rbuf[i];

			if (c == '\r' || c == '\n') {
				if (llen > 0) {
					line[llen] = '\0';
					emit_action_line(b, line, &phase,
							 &best_prog, cb,
							 user_data);
					llen = 0;
				}
			} else if (llen + 1 < sizeof(line)) {
				line[llen++] = c;
			}
		}
	}
	if (llen > 0) {
		line[llen] = '\0';
		emit_action_line(b, line, &phase, &best_prog, cb, user_data);
	}
}

int ms_pkg_run_action(enum ms_pkg_backend b, enum ms_pkg_action act,
		      const char *pkg_name, ms_pkg_progress_fn cb,
		      void *user_data)
{
	char *argv[12];
	char *owned_bin = NULL;
	bool use_sudo;
	GPid pid = 0;
	int rd_fd = -1;
	int wr_fd = -1;
	int null_fd = -1;
	int wstat = 0;
	gboolean ok;

	if (act != MS_PKG_ACT_UPGRADE_ALL && !valid_pkg_token(pkg_name))
		return -EINVAL;
	use_sudo = ms_pkg_has_nopasswd_sudo(b);
	if (!use_sudo && !has_prog("pkexec"))
		return -ENOENT;
	if (build_priv_argv(b, act, pkg_name, use_sudo, argv, &owned_bin) != 0)
		return -ENOENT;
	if (!open_action_stream(&rd_fd, &wr_fd)) {
		g_free(owned_bin);
		return -EIO;
	}
	null_fd = open("/dev/null", O_RDONLY);
	/* stdout 与 stderr 合并至同一 PTY/管道，杜绝关闭 err_fd 引发 SIGPIPE */
	ok = g_spawn_async_with_fds(NULL, argv, NULL,
				    G_SPAWN_SEARCH_PATH |
				    G_SPAWN_DO_NOT_REAP_CHILD,
				    NULL, NULL, &pid,
				    null_fd, wr_fd, wr_fd, NULL);
	g_free(owned_bin);
	if (null_fd >= 0)
		close(null_fd);
	close(wr_fd);
	if (!ok) {
		close(rd_fd);
		return -EIO;
	}

	drain_action_fd(rd_fd, b, cb, user_data);
	close(rd_fd);

	while (waitpid(pid, &wstat, 0) < 0 && errno == EINTR)
		;
	g_spawn_close_pid(pid);
	if (WIFEXITED(wstat) && WEXITSTATUS(wstat) == 0) {
		if (cb)
			cb(1.0, "Complete!", user_data);
		return 0;
	}
	return -EIO;
}
