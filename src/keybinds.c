/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * keybinds.c - Niri config.kdl 快捷键双向解析、规范化去重与安全写回引擎
 *
 * 核心职责：
 *   1. 将各种修饰键排列顺序（如 "shift+super+f"）统一规范化为 Niri 标准键串
 *      （"Mod+Shift+F"），支撑无视顺序与大小写的冲突检测。
 *   2. 精准定位并仅替换 ~/.config/niri/config.kdl 中的 `binds { ... }` 区块，
 *      完整保留用户自行维护的环境变量、窗口规则与其他 KDL 配置。
 *   3. 维护默认 Niri + Material Shell 快捷键表（自动解析当前二进制路径）。
 */
#include <ctype.h>
#include <errno.h>
#include <gio/gdesktopappinfo.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "keybinds.h"

/* 内置预设快捷键描述项（props 如 "repeat=false" 或 "cooldown-ms=120"） */
struct default_kb_spec {
	const char	*combo;
	const char	*title;
	const char	*props;
	const char	*action;
};

static const struct default_kb_spec base_defaults[] = {
	{ "Mod+Return", "Open Kitty Terminal", "", "spawn \"kitty\";" },
	{ "Mod+E", "Open Nautilus Files", "", "spawn \"nautilus\";" },
	{ "Mod+Shift+E", "Open Dolphin Files", "", "spawn \"dolphin\";" },
	{ "Mod+B", "Open Google Chrome", "",
	  "spawn \"google-chrome-stable\";" },
	{ "Mod+Q", "Close Focused Window", "repeat=false", "close-window;" },
	{ "Mod+Left", "Focus Column Left", "", "focus-column-left;" },
	{ "Mod+Right", "Focus Column Right", "", "focus-column-right;" },
	{ "Mod+WheelScrollUp", "Focus Column Left (Wheel)",
	  "cooldown-ms=120", "focus-column-left;" },
	{ "Mod+WheelScrollDown", "Focus Column Right (Wheel)",
	  "cooldown-ms=120", "focus-column-right;" },
	{ "Mod+F", "Toggle Maximize Column", "", "maximize-column;" },
	{ "Mod+Shift+F", "Toggle Fullscreen", "", "fullscreen-window;" },
	{ "Mod+O", "Toggle Overview", "repeat=false", "toggle-overview;" },
	{ "Mod+Shift+Up", "Previous Workspace", "", "focus-workspace-up;" },
	{ "Mod+Shift+Down", "Next Workspace", "", "focus-workspace-down;" },
	{ "Mod+Shift+WheelScrollUp", "Previous Workspace (Wheel)",
	  "cooldown-ms=150", "focus-workspace-up;" },
	{ "Mod+Shift+WheelScrollDown", "Next Workspace (Wheel)",
	  "cooldown-ms=150", "focus-workspace-down;" },
	{ "Mod+Shift+Slash", "Show Hotkey Guide", "",
	  "show-hotkey-overlay;" },
};

static const char *const niri_action_prefixes[] = {
	"close-window", "focus-", "move-", "consume-", "expel-",
	"maximize-", "fullscreen-", "toggle-", "switch-", "set-",
	"reset-", "center-", "show-hotkey-overlay", "screenshot",
	"power-off-monitors", "quit", "suspend", "do-screen-transition",
	"expand-column-to-available-width", "swap-window-", NULL
};

static void resolve_self_bin(char *buf, size_t cap)
{
	ms_self_exe_path(buf, cap, true);
}

void ms_keybind_list_init(struct ms_keybind_list *list)
{
	if (!list)
		return;
	memset(list, 0, sizeof(*list));
}

void ms_keybind_list_destroy(struct ms_keybind_list *list)
{
	if (!list)
		return;
	free(list->items);
	memset(list, 0, sizeof(*list));
}

int ms_keybind_list_push(struct ms_keybind_list *list,
			 const struct ms_keybind *item)
{
	struct ms_keybind *nb;
	size_t ncap;

	if (!list || !item)
		return -EINVAL;
	if (list->count >= list->cap) {
		ncap = list->cap ? list->cap * 2 : 24;
		nb = realloc(list->items, ncap * sizeof(*nb));
		if (!nb)
			return -ENOMEM;
		list->items = nb;
		list->cap = ncap;
	}
	list->items[list->count++] = *item;
	return 0;
}

int ms_keybind_list_remove(struct ms_keybind_list *list, size_t idx)
{
	if (!list || idx >= list->count)
		return -EINVAL;
	if (idx + 1 < list->count) {
		memmove(&list->items[idx], &list->items[idx + 1],
			(list->count - idx - 1) * sizeof(*list->items));
	}
	--list->count;
	return 0;
}

/* 将单个按键名标准化为 Niri/XKB 规范大小写（单字母大写、功能键 F1..F12） */
static void canonical_key_name(const char *tok, char *out, size_t cap)
{
	static const char *const known[] = {
		"Return", "Escape", "Space", "Tab", "BackSpace", "Delete",
		"Insert", "Home", "End", "Page_Up", "Page_Down", "Print",
		"Left", "Right", "Up", "Down", "Slash", "Backslash",
		"Minus", "Equal", "Comma", "Period", "Semicolon",
		"BracketLeft", "BracketRight", "Grave",
		"WheelScrollUp", "WheelScrollDown",
		"WheelScrollLeft", "WheelScrollRight", NULL
	};
	int i;

	if (strlen(tok) == 1 && isalpha((unsigned char)tok[0])) {
		snprintf(out, cap, "%c",
			 (char)toupper((unsigned char)tok[0]));
		return;
	}
	for (i = 0; known[i]; ++i) {
		if (g_ascii_strcasecmp(tok, known[i]) == 0) {
			snprintf(out, cap, "%s", known[i]);
			return;
		}
	}
	if ((tok[0] == 'f' || tok[0] == 'F') &&
	    isdigit((unsigned char)tok[1])) {
		snprintf(out, cap, "F%s", tok + 1);
		return;
	}
	snprintf(out, cap, "%s", tok);
}

/*
 * ms_keybind_normalize_combo - 将任意大小写与顺序的组合键归一为 Niri 标准串
 *
 * 固定修饰前缀顺序：Mod+ -> Ctrl+ -> Alt+ -> Shift+ -> 规范主键名；
 * Super/Meta/Logo 均归一为 Mod，Control 归一为 Ctrl。
 * 示例："shift+super+f" -> "Mod+Shift+F"。
 */
int ms_keybind_normalize_combo(const char *raw, char *out, size_t cap)
{
	char **parts;
	bool has_mod = false;
	bool has_ctrl = false;
	bool has_alt = false;
	bool has_shift = false;
	char key[64] = "";
	GString *res;
	int i;
	int ret = 0;

	if (!raw || !out || cap == 0)
		return -EINVAL;
	out[0] = '\0';
	parts = g_strsplit(raw, "+", -1);
	for (i = 0; parts && parts[i]; ++i) {
		char *t = g_strstrip(parts[i]);

		if (t[0] == '\0')
			continue;
		if (g_ascii_strcasecmp(t, "Mod") == 0 ||
		    g_ascii_strcasecmp(t, "Super") == 0 ||
		    g_ascii_strcasecmp(t, "Meta") == 0 ||
		    g_ascii_strcasecmp(t, "Logo") == 0)
			has_mod = true;
		else if (g_ascii_strcasecmp(t, "Ctrl") == 0 ||
			 g_ascii_strcasecmp(t, "Control") == 0)
			has_ctrl = true;
		else if (g_ascii_strcasecmp(t, "Alt") == 0)
			has_alt = true;
		else if (g_ascii_strcasecmp(t, "Shift") == 0)
			has_shift = true;
		else
			canonical_key_name(t, key, sizeof(key));
	}
	g_strfreev(parts);

	if (key[0] == '\0')
		return -EINVAL;

	res = g_string_new(NULL);
	if (has_mod)
		g_string_append(res, "Mod+");
	if (has_ctrl)
		g_string_append(res, "Ctrl+");
	if (has_alt)
		g_string_append(res, "Alt+");
	if (has_shift)
		g_string_append(res, "Shift+");
	g_string_append(res, key);

	if (res->len >= cap)
		ret = -ENAMETOOLONG;
	else
		memcpy(out, res->str, res->len + 1);
	g_string_free(res, TRUE);
	return ret;
}

ssize_t ms_keybinds_find_conflict(const struct ms_keybind_list *list,
				  const char *combo, ssize_t ignore_idx)
{
	char want[MS_KB_COMBO_MAX];
	char cur[MS_KB_COMBO_MAX];
	size_t i;

	if (!list || !combo)
		return -1;
	if (ms_keybind_normalize_combo(combo, want, sizeof(want)) != 0)
		return -1;

	for (i = 0; i < list->count; ++i) {
		if (ignore_idx >= 0 && (size_t)ignore_idx == i)
			continue;
		if (ms_keybind_normalize_combo(list->items[i].combo,
					       cur, sizeof(cur)) != 0)
			continue;
		if (g_ascii_strcasecmp(want, cur) == 0)
			return (ssize_t)i;
	}
	return -1;
}

static void append_kdl_quoted(GString *out, const char *s)
{
	const char *p;

	g_string_append_c(out, '"');
	for (p = s; p && *p; ++p) {
		if (*p == '\\' || *p == '"')
			g_string_append_c(out, '\\');
		else if (*p == '\n') {
			g_string_append(out, "\\n");
			continue;
		}
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
}

/* 从引号位置开始解析一个 KDL 字符串，返回结束引号后的位置 */
static const char *parse_kdl_quoted(const char *p, GString *out)
{
	if (!p || *p != '"')
		return NULL;
	++p;
	while (*p && *p != '"') {
		if (*p == '\\' && p[1] != '\0') {
			++p;
			if (*p == 'n')
				g_string_append_c(out, '\n');
			else if (*p == 't')
				g_string_append_c(out, '\t');
			else
				g_string_append_c(out, *p);
			++p;
			continue;
		}
		g_string_append_c(out, *p++);
	}
	if (*p != '"')
		return NULL;
	return p + 1;
}

static void derive_target_from_action(struct ms_keybind *kb)
{
	const char *p = kb->action;
	GString *t = g_string_new(NULL);

	while (*p && isspace((unsigned char)*p))
		++p;
	if (g_str_has_prefix(p, "spawn-sh") &&
	    isspace((unsigned char)p[8])) {
		kb->kind = MS_KB_SPAWN_SH;
		p += 8;
		while (*p && isspace((unsigned char)*p))
			++p;
		if (*p == '"')
			parse_kdl_quoted(p, t);
		snprintf(kb->target, sizeof(kb->target), "%s", t->str);
		g_string_free(t, TRUE);
		return;
	}
	if (g_str_has_prefix(p, "spawn") &&
	    isspace((unsigned char)p[5])) {
		bool first = true;

		kb->kind = MS_KB_SPAWN;
		p += 5;
		while (*p) {
			GString *arg;
			const char *next;

			while (*p && isspace((unsigned char)*p))
				++p;
			if (*p != '"')
				break;
			arg = g_string_new(NULL);
			next = parse_kdl_quoted(p, arg);
			if (!next) {
				g_string_free(arg, TRUE);
				break;
			}
			p = next;
			if (!first)
				g_string_append_c(t, ' ');
			if (strchr(arg->str, ' ') != NULL)
				append_kdl_quoted(t, arg->str);
			else
				g_string_append(t, arg->str);
			first = false;
			g_string_free(arg, TRUE);
		}
		snprintf(kb->target, sizeof(kb->target), "%s", t->str);
		g_string_free(t, TRUE);
		return;
	}

	kb->kind = MS_KB_ACTION;
	g_string_append(t, p);
	g_strstrip(t->str);
	while (t->len > 0 && t->str[t->len - 1] == ';')
		g_string_truncate(t, t->len - 1);
	g_strstrip(t->str);
	snprintf(kb->target, sizeof(kb->target), "%s", t->str);
	g_string_free(t, TRUE);
}

static bool looks_like_niri_action(const char *s)
{
	int i;

	if (!s || strchr(s, '/') != NULL)
		return false;
	for (i = 0; niri_action_prefixes[i]; ++i) {
		if (g_str_has_prefix(s, niri_action_prefixes[i]))
			return true;
	}
	return false;
}

static bool has_shell_meta(const char *s)
{
	return strpbrk(s, "|&;$><`\n") != NULL;
}

static bool resolve_desktop_exec(const char *path, char *out, size_t cap)
{
	GDesktopAppInfo *di;
	const char *cmd;
	GString *clean;
	const char *p;

	if (!g_str_has_suffix(path, ".desktop") ||
	    !g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return false;
	di = g_desktop_app_info_new_from_filename(path);
	if (!di)
		return false;
	cmd = g_app_info_get_commandline(G_APP_INFO(di));
	if (!cmd || cmd[0] == '\0') {
		g_object_unref(di);
		return false;
	}
	clean = g_string_new(NULL);
	for (p = cmd; *p; ++p) {
		if (*p == '%' && p[1] != '\0') {
			++p;
			continue;
		}
		g_string_append_c(clean, *p);
	}
	g_strstrip(clean->str);
	snprintf(out, cap, "%s", clean->str);
	g_string_free(clean, TRUE);
	g_object_unref(di);
	return out[0] != '\0';
}

/*
 * ms_keybind_set_target - 将用户输入的目标串智能转译为合规 Niri KDL 动作语句
 *
 * 四级自动识别：
 *   1. 若传入 .desktop 文件：自动展开其 Exec 字段并剥离 %u/%f 等占位码；
 *   2. 命中 Niri 内建动作前缀（focus-/toggle-/close-window 等）：直接输出动作；
 *   3. 含管道/重定向/分号等 Shell 元字符：生成 `spawn-sh "..."`；
 *   4. 普通命令或含空格路径：拆分 argv 并逐项转义生成 `spawn "a" "b";`。
 */
int ms_keybind_set_target(struct ms_keybind *kb, const char *target)
{
	char resolved[MS_PATH_MAX];
	const char *use;
	char *trimmed;
	GString *act;
	int ret = 0;

	if (!kb || !target)
		return -EINVAL;
	trimmed = g_strstrip(g_strdup(target));
	if (trimmed[0] == '\0') {
		g_free(trimmed);
		return -EINVAL;
	}

	if (resolve_desktop_exec(trimmed, resolved, sizeof(resolved)))
		use = resolved;
	else
		use = trimmed;

	act = g_string_new(NULL);
	if (looks_like_niri_action(use)) {
		kb->kind = MS_KB_ACTION;
		g_string_append_printf(act, "%s;", use);
	} else if (has_shell_meta(use)) {
		kb->kind = MS_KB_SPAWN_SH;
		g_string_append(act, "spawn-sh ");
		append_kdl_quoted(act, use);
		g_string_append_c(act, ';');
	} else {
		int argc = 0;
		char **argv = NULL;
		int i;

		kb->kind = MS_KB_SPAWN;
		g_string_append(act, "spawn");
		if (g_file_test(use, G_FILE_TEST_IS_REGULAR) &&
		    strchr(use, ' ') != NULL) {
			g_string_append_c(act, ' ');
			append_kdl_quoted(act, use);
		} else if (g_shell_parse_argv(use, &argc, &argv, NULL) &&
			   argc > 0) {
			for (i = 0; i < argc; ++i) {
				g_string_append_c(act, ' ');
				append_kdl_quoted(act, argv[i]);
			}
			g_strfreev(argv);
		} else {
			g_string_append_c(act, ' ');
			append_kdl_quoted(act, use);
		}
		g_string_append_c(act, ';');
	}

	if (act->len >= sizeof(kb->action) ||
	    strlen(use) >= sizeof(kb->target)) {
		ret = -ENAMETOOLONG;
	} else {
		snprintf(kb->action, sizeof(kb->action), "%s", act->str);
		snprintf(kb->target, sizeof(kb->target), "%s", use);
	}
	g_string_free(act, TRUE);
	g_free(trimmed);
	return ret;
}

static int push_default_spec(struct ms_keybind_list *list, const char *combo,
			     const char *title, const char *props,
			     const char *action)
{
	struct ms_keybind kb;

	memset(&kb, 0, sizeof(kb));
	snprintf(kb.combo, sizeof(kb.combo), "%s", combo);
	snprintf(kb.title, sizeof(kb.title), "%s", title ? title : "");
	snprintf(kb.props, sizeof(kb.props), "%s", props ? props : "");
	snprintf(kb.action, sizeof(kb.action), "%s", action);
	kb.is_default = true;
	derive_target_from_action(&kb);
	return ms_keybind_list_push(list, &kb);
}

int ms_keybinds_load_defaults(struct ms_keybind_list *list)
{
	char bin[MS_PATH_MAX];
	GString *lch_act;
	GString *s_scr;
	GString *s_reg;
	size_t i;
	int ret = 0;

	if (!list)
		return -EINVAL;
	list->count = 0;
	resolve_self_bin(bin, sizeof(bin));

	for (i = 0; i < 4; ++i) {
		ret = push_default_spec(list, base_defaults[i].combo,
					base_defaults[i].title,
					base_defaults[i].props,
					base_defaults[i].action);
		if (ret != 0)
			return ret;
	}

	lch_act = g_string_new("spawn-sh ");
	{
		char *cmd = g_strdup_printf(
			"f=\"${XDG_CACHE_HOME:-$HOME/.cache}/"
			"material-shell/shell-daemon.pid\"; "
			"[ -r \"$f\" ] && read p < \"$f\" && "
			"grep -qa -- --shell-daemon \"/proc/$p/cmdline\" "
			"2>/dev/null && kill -USR1 \"$p\" || "
			"exec %s --launcher", bin);

		append_kdl_quoted(lch_act, cmd);
		g_string_append_c(lch_act, ';');
		g_free(cmd);
	}
	ret = push_default_spec(list, "Mod+X", "Toggle App Launcher",
				"", lch_act->str);
	g_string_free(lch_act, TRUE);
	if (ret != 0)
		return ret;

	for (i = 4; i < G_N_ELEMENTS(base_defaults); ++i) {
		ret = push_default_spec(list, base_defaults[i].combo,
					base_defaults[i].title,
					base_defaults[i].props,
					base_defaults[i].action);
		if (ret != 0)
			return ret;
	}

	s_scr = g_string_new("spawn ");
	append_kdl_quoted(s_scr, bin);
	g_string_append(s_scr, " \"--screenshot-screen\";");
	ret = push_default_spec(list, "Print", "Fullscreen Screenshot",
				"repeat=false", s_scr->str);
	g_string_free(s_scr, TRUE);
	if (ret != 0)
		return ret;

	s_reg = g_string_new("spawn ");
	append_kdl_quoted(s_reg, bin);
	g_string_append(s_reg, " \"--screenshot-region\";");
	ret = push_default_spec(list, "Mod+Print", "Region Screenshot",
				"repeat=false", s_reg->str);
	g_string_free(s_reg, TRUE);
	if (ret != 0)
		return ret;

	{
		GString *s_hub = g_string_new("spawn ");

		append_kdl_quoted(s_hub, bin);
		g_string_append(s_hub, " \"--hub\";");
		ret = push_default_spec(list, "Mod+H",
					"Open Software & Control Hub",
					"repeat=false", s_hub->str);
		g_string_free(s_hub, TRUE);
	}
	return ret;
}

int ms_keybinds_niri_config_path(char *buf, size_t cap)
{
	char *p;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	p = g_build_filename(g_get_user_config_dir(), "niri",
			     "config.kdl", NULL);
	n = snprintf(buf, cap, "%s", p);
	g_free(p);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

/* 跳过 KDL 双引号字符串并返回结束引号后的位置 */
static const char *skip_kdl_str(const char *p, const char *end)
{
	if (p >= end || *p != '"')
		return p;
	++p;
	while (p < end && *p != '"') {
		if (*p == '\\' && p + 1 < end)
			p += 2;
		else
			++p;
	}
	return (p < end && *p == '"') ? p + 1 : p;
}

/* 跳过 // 行注释并返回换行符位置 */
static const char *skip_line_comment(const char *p, const char *end)
{
	while (p < end && *p != '\n')
		++p;
	return p;
}

/* 跳过空白与 // 行注释 */
static const char *skip_ws_comments(const char *p, const char *end)
{
	while (p < end) {
		if (isspace((unsigned char)*p))
			++p;
		else if (p + 1 < end && p[0] == '/' && p[1] == '/')
			p = skip_line_comment(p, end);
		else
			break;
	}
	return p;
}

/* 从左花括号 '{' 之后扫描直到配对的 '}'，返回 '}' 之后的位置 */
static const char *scan_matching_brace(const char *p, const char *end)
{
	int bd = 1;

	while (p < end && bd > 0) {
		if (p + 1 < end && p[0] == '/' && p[1] == '/') {
			p = skip_line_comment(p, end);
			continue;
		}
		if (*p == '"') {
			p = skip_kdl_str(p, end);
			continue;
		}
		if (*p == '{')
			++bd;
		else if (*p == '}')
			--bd;
		++p;
	}
	return bd == 0 ? p : NULL;
}

/* 定位顶层 binds { ... } 在文本中的起止偏移 */
static bool find_binds_block(const char *txt, size_t *blk_start,
			     size_t *body_start, size_t *blk_end)
{
	const char *p = txt;
	const char *end = txt + strlen(txt);
	int depth = 0;

	while (p < end) {
		if (p + 1 < end && p[0] == '/' && p[1] == '/') {
			p = skip_line_comment(p, end);
			continue;
		}
		if (*p == '"') {
			p = skip_kdl_str(p, end);
			continue;
		}
		if (depth == 0 && g_str_has_prefix(p, "binds") &&
		    (p == txt || isspace((unsigned char)p[-1])) &&
		    (isspace((unsigned char)p[5]) || p[5] == '{')) {
			const char *q = skip_ws_comments(p + 5, end);
			const char *r;

			if (q >= end || *q != '{')
				return false;
			r = scan_matching_brace(q + 1, end);
			if (!r)
				return false;
			*blk_start = (size_t)(p - txt);
			*body_start = (size_t)((q + 1) - txt);
			*blk_end = (size_t)(r - txt);
			return true;
		}
		if (*p == '{')
			++depth;
		else if (*p == '}' && depth > 0)
			--depth;
		++p;
	}
	return false;
}

static bool parse_bind_header(const char *hdr, struct ms_keybind *kb)
{
	const char *p = hdr;
	const char *end = hdr + strlen(hdr);
	const char *tok_s;
	GString *props = g_string_new(NULL);
	char raw_combo[MS_KB_COMBO_MAX];

	while (p < end && isspace((unsigned char)*p))
		++p;
	if (p >= end) {
		g_string_free(props, TRUE);
		return false;
	}
	tok_s = p;
	while (p < end && !isspace((unsigned char)*p))
		++p;
	snprintf(raw_combo, sizeof(raw_combo), "%.*s",
		 (int)(p - tok_s), tok_s);
	if (ms_keybind_normalize_combo(raw_combo, kb->combo,
				       sizeof(kb->combo)) != 0)
		snprintf(kb->combo, sizeof(kb->combo), "%s", raw_combo);

	while (p < end) {
		while (p < end && isspace((unsigned char)*p))
			++p;
		if (p >= end)
			break;
		if (g_str_has_prefix(p, "hotkey-overlay-title=")) {
			GString *t = g_string_new(NULL);
			const char *next;

			p += 21;
			next = (*p == '"') ? parse_kdl_quoted(p, t) : NULL;
			if (next)
				p = next;
			snprintf(kb->title, sizeof(kb->title), "%s", t->str);
			g_string_free(t, TRUE);
			continue;
		}
		tok_s = p;
		while (p < end && !isspace((unsigned char)*p))
			p = (*p == '"') ? skip_kdl_str(p, end) : p + 1;
		if (props->len > 0)
			g_string_append_c(props, ' ');
		g_string_append_len(props, tok_s, (gssize)(p - tok_s));
	}
	snprintf(kb->props, sizeof(kb->props), "%s", props->str);
	g_string_free(props, TRUE);
	return kb->combo[0] != '\0';
}

static bool is_known_default_title(const char *title, const char *action)
{
	size_t i;

	if (title && title[0] != '\0') {
		if (strcmp(title, "Toggle App Launcher") == 0 ||
		    strcmp(title, "Fullscreen Screenshot") == 0 ||
		    strcmp(title, "Region Screenshot") == 0 ||
		    strcmp(title, "Open Software & Control Hub") == 0)
			return true;
		for (i = 0; i < G_N_ELEMENTS(base_defaults); ++i) {
			if (strcmp(title, base_defaults[i].title) == 0)
				return true;
		}
	}
	if (action) {
		for (i = 0; i < G_N_ELEMENTS(base_defaults); ++i) {
			if (strcmp(action, base_defaults[i].action) == 0)
				return true;
		}
	}
	return false;
}

static const char *find_line_open_brace(const char *p, const char *end)
{
	while (p < end && *p != '\n') {
		if (*p == '"') {
			p = skip_kdl_str(p, end);
			continue;
		}
		if (*p == '{')
			return p;
		++p;
	}
	return NULL;
}

static void parse_binds_body(const char *body, size_t len,
			     struct ms_keybind_list *list)
{
	const char *p = body;
	const char *end = body + len;

	while (p < end) {
		const char *hdr_s;
		const char *brace;
		const char *after_close;
		struct ms_keybind kb;
		char *hdr;

		p = skip_ws_comments(p, end);
		if (p >= end)
			break;
		hdr_s = p;
		brace = find_line_open_brace(p, end);
		if (!brace) {
			p = skip_line_comment(p, end);
			if (p < end)
				++p;
			continue;
		}
		after_close = scan_matching_brace(brace + 1, end);
		if (!after_close)
			break;
		p = after_close;

		memset(&kb, 0, sizeof(kb));
		hdr = g_strndup(hdr_s, (gsize)(brace - hdr_s));
		if (parse_bind_header(hdr, &kb)) {
			size_t alen = (size_t)((after_close - 1) - (brace + 1));
			char *act = g_strndup(brace + 1, alen);

			g_strstrip(act);
			snprintf(kb.action, sizeof(kb.action), "%s", act);
			g_free(act);
			derive_target_from_action(&kb);
			kb.is_default = is_known_default_title(kb.title,
							       kb.action);
			ms_keybind_list_push(list, &kb);
		}
		g_free(hdr);
	}
}

int ms_keybinds_load_kdl(const char *kdl_path, struct ms_keybind_list *list)
{
	char *txt = NULL;
	size_t blk_s = 0;
	size_t body_s = 0;
	size_t blk_e = 0;

	if (!kdl_path || !list)
		return -EINVAL;
	list->count = 0;
	if (!g_file_test(kdl_path, G_FILE_TEST_IS_REGULAR))
		return ms_keybinds_load_defaults(list);
	if (!g_file_get_contents(kdl_path, &txt, NULL, NULL))
		return -EIO;

	if (!find_binds_block(txt, &blk_s, &body_s, &blk_e)) {
		g_free(txt);
		return ms_keybinds_load_defaults(list);
	}
	if (blk_e > body_s + 1)
		parse_binds_body(txt + body_s, blk_e - body_s - 1, list);
	g_free(txt);
	return 0;
}

static void serialize_binds_kdl(GString *out,
				const struct ms_keybind_list *list)
{
	size_t i;

	g_string_append(out, "binds {\n");
	for (i = 0; i < list->count; ++i) {
		const struct ms_keybind *kb = &list->items[i];

		if (kb->combo[0] == '\0' || kb->action[0] == '\0')
			continue;
		g_string_append_printf(out, "    %s", kb->combo);
		if (kb->props[0] != '\0')
			g_string_append_printf(out, " %s", kb->props);
		if (kb->title[0] != '\0') {
			g_string_append(out, " hotkey-overlay-title=");
			append_kdl_quoted(out, kb->title);
		}
		g_string_append_printf(out, " { %s }\n", kb->action);
	}
	g_string_append(out, "}");
}

static bool run_niri_validate(const char *kdl_path)
{
	char *bin = g_find_program_in_path("niri");
	char *argv[5];
	gint status = 0;
	gboolean ok;

	if (!bin)
		return true;
	argv[0] = bin;
	argv[1] = (char *)"validate";
	argv[2] = (char *)"-c";
	argv[3] = (char *)kdl_path;
	argv[4] = NULL;
	ok = g_spawn_sync(NULL, argv, NULL,
			  G_SPAWN_STDOUT_TO_DEV_NULL |
			  G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, NULL, NULL, &status, NULL);
	g_free(bin);
	return ok && g_spawn_check_wait_status(status, NULL);
}

/*
 * ms_keybinds_save_kdl - 仅替换 config.kdl 中的 binds 块并经校验后原子落盘
 *
 * 事务保护流程：拼接保留外部所有 KDL 内容的新全文 -> 同目录 g_mkstemp 写入
 * 临时文件 -> 若 validate_niri=true 先调用 `niri validate -c <tmp>` 验证语法
 * -> 全部通过才执行 POSIX rename() 原子覆盖，确保任何失败绝不损坏用户配置。
 */
int ms_keybinds_save_kdl(const char *kdl_path,
			 const struct ms_keybind_list *list,
			 bool validate_niri)
{
	char *orig = NULL;
	char *dir;
	char *tmp;
	GString *out;
	size_t blk_s = 0;
	size_t body_s = 0;
	size_t blk_e = 0;
	int ret = 0;

	if (!kdl_path || !list)
		return -EINVAL;
	dir = g_path_get_dirname(kdl_path);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}

	out = g_string_new(NULL);
	if (g_file_test(kdl_path, G_FILE_TEST_IS_REGULAR) &&
	    g_file_get_contents(kdl_path, &orig, NULL, NULL)) {
		if (find_binds_block(orig, &blk_s, &body_s, &blk_e)) {
			g_string_append_len(out, orig, (gssize)blk_s);
			serialize_binds_kdl(out, list);
			g_string_append(out, orig + blk_e);
		} else {
			g_string_append(out, orig);
			if (out->len > 0 && out->str[out->len - 1] != '\n')
				g_string_append_c(out, '\n');
			g_string_append_c(out, '\n');
			serialize_binds_kdl(out, list);
			g_string_append_c(out, '\n');
		}
		g_free(orig);
	} else {
		serialize_binds_kdl(out, list);
		g_string_append_c(out, '\n');
	}

	tmp = g_strdup_printf("%s/.config.kdl.XXXXXX", dir);
	{
		int fd = g_mkstemp(tmp);

		if (fd < 0) {
			ret = -EIO;
			/* 独占临时文件创建失败，释放资源返回 */
			goto out_cleanup;
		}
		close(fd);
		chmod(tmp, 0644);
	}
	if (!g_file_set_contents(tmp, out->str, (gssize)out->len, NULL)) {
		unlink(tmp);
		ret = -EIO;
		/* 临时文件写入失败，清理并释放资源返回 */
		goto out_cleanup;
	}
	if (validate_niri && !run_niri_validate(tmp)) {
		unlink(tmp);
		ret = -EINVAL;
		/* Niri 语法校验未通过，拒绝覆盖原配置 */
		goto out_cleanup;
	}
	if (rename(tmp, kdl_path) != 0) {
		unlink(tmp);
		ret = -EIO;
	}

out_cleanup:
	/* 清理临时路径与缓冲 */
	g_free(tmp);
	g_string_free(out, TRUE);
	g_free(dir);
	return ret;
}

void ms_keybinds_reload_niri(void)
{
	const char *sock = g_getenv("NIRI_SOCKET");
	char *bin;
	char *argv[5];

	if (!sock || sock[0] == '\0')
		return;
	bin = g_find_program_in_path("niri");
	if (!bin)
		return;
	argv[0] = bin;
	argv[1] = (char *)"msg";
	argv[2] = (char *)"action";
	argv[3] = (char *)"load-config-file";
	argv[4] = NULL;
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
	g_free(bin);
}
