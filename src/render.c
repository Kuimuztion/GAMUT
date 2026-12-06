/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * render.c - 桌面壳层配置文件生成器与服务生命周期调度器
 *
 * 生成物与部署目标：
 *   1. Waybar：colors.css / config.jsonc / style.css / google-logo.svg（兼容
 *      悬浮胶囊岛 Islands 与磨砂通栏 Fullbar 两种几何形态及 Niri/演示工作区）。
 *   2. Niri 26.04+：material-shell.kdl（动态聚焦环、键鼠/触控板、显示器模式、
 *      窗口圆角/间距/居中策略、毛玻璃及 wallpaper 命名空间 Overview 同步）。
 *   3. mako 通知守护配置与 Material Shell 自身图标部署，以及 Waybar / swaybg /
 *      --shell-daemon / --wallpaper-daemon 的启停与热重载协调。
 */
#include <errno.h>
#include <glib.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app_icon_svg.h"
#include "bar_live.h"
#include "keybinds.h"
#include "render.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "wall_lib.h"

/* 顶栏左上角应用菜单按钮专用彩色 Google Logo SVG */
static const char google_logo_svg[] =
	"<svg xmlns=\"http://www.w3.org/2000/svg\" xml:space=\"preserve\" "
	"viewBox=\"0 0 512 512\"><path d=\"M502.2 209.5H261.1v99.1h137.8"
	"c-6.1 31.9-24.2 58.9-51.4 77-22.8 15.4-51.9 24.7-86.3 24.7-66.6 0"
	"-123.1-44.9-143.4-105.4h-.3l.3-.2c-5.1-15.4-8.1-31.7-8.1-48.6s3"
	"-33.3 8.1-48.6C138 147 194.6 102.1 261.2 102.1c37.7 0 71.2 13 98 "
	"38.2L432.5 67C388 25.4 330.2 0 261.1 0 161 0 74.7 57.5 32.6 141.3 "
	"15.1 175.7 5.1 214.6 5.1 256s10 80.3 27.5 114.7v.2C74.7 454.5 161 "
	"512 261.1 512c69.1 0 127.1-22.8 169.4-61.9 48.4-44.7 76.3-110.3 "
	"76.3-188.3.1-18.1-1.5-35.6-4.6-52.3\" style=\"fill:#fc4c53\"/>"
	"<radialGradient id=\"google_svg__a\" cx=\"91.998\" cy=\"254.653\" "
	"r=\"224.709\" gradientTransform=\"matrix(.8032 0 0 -1.0842 -7.184 "
	"568.69)\" gradientUnits=\"userSpaceOnUse\"><stop offset=\".368\" "
	"style=\"stop-color:#ffcf09\"/><stop offset=\".718\" "
	"style=\"stop-color:#ffcf09;stop-opacity:.7\"/><stop offset=\"1\" "
	"style=\"stop-color:#ffcf09;stop-opacity:0\"/></radialGradient>"
	"<path d=\"M117.8 304.9h-.3l.3-.2c-5.1-15.4-8.1-31.7-8.1-48.6 0-17 "
	"3-33.3 8.1-48.6 12.8-38.3 40.2-70.2 75.3-88.6C169 86.9 138.3 64 "
	"104 54.2c-29.7 23.3-54.3 52.9-71.5 87C15.1 175.7 5.1 214.6 5.1 "
	"256s10 80.3 27.5 114.7v.2c28.3 56 76.5 100.3 135.3 123.4 24.6-22.5 "
	"44.7-53 58.6-88.7-50.9-12.4-92.1-51.1-108.7-100.7\" "
	"style=\"fill:url(#google_svg__a)\"/><radialGradient "
	"id=\"google_svg__b\" cx=\"188.9\" cy=\"-30.673\" r=\"276.436\" "
	"gradientTransform=\"matrix(1.317 -.1645 -.1248 -.9995 90.861 "
	"507.496)\" gradientUnits=\"userSpaceOnUse\"><stop offset=\".383\" "
	"style=\"stop-color:#34a853\"/><stop offset=\".706\" "
	"style=\"stop-color:#34a853;stop-opacity:.7\"/><stop offset=\"1\" "
	"style=\"stop-color:#34a853;stop-opacity:0\"/></radialGradient>"
	"<path d=\"M34.5 374.4C77.2 456.1 162.4 512 261.1 512c69.1 0 "
	"127.1-22.8 169.4-61.9 48.4-44.7 76.3-110.3 76.3-188.3 0-4.5-.4"
	"-8.7-.6-13.1-59-19.4-126.6-26.7-197.2-17.9-16.4 2-32.2 5.1-47.8 "
	"8.7v69.1H399c-6.1 31.9-24.2 58.9-51.4 77-22.8 15.4-51.9 24.7-86.3 "
	"24.7-66.6 0-123.1-44.9-143.4-105.4h-.3l.3-.2c-.5-1.5-.7-3.1-1.2"
	"-4.6-32.5 21.3-60.2 46.5-82.2 74.3\" "
	"style=\"fill:url(#google_svg__b)\"/><linearGradient "
	"id=\"google_svg__c\" x1=\"521.402\" x2=\"255.847\" y1=\"398.065\" "
	"y2=\"71.945\" gradientTransform=\"matrix(1 0 0 -1 0 514)\" "
	"gradientUnits=\"userSpaceOnUse\"><stop offset=\".671\" "
	"style=\"stop-color:#4285f4\"/><stop offset=\".885\" "
	"style=\"stop-color:#4285f4;stop-opacity:0\"/></linearGradient>"
	"<path d=\"M430.5 450.1c48.4-44.7 76.3-110.3 76.3-188.3 0-18.2-1.6"
	"-35.6-4.7-52.4h-241v99.1h137.8c-6.1 31.9-24.2 58.9-51.4 77-16.4 "
	"11-36.1 18.8-58.6 22.3l85.7 79.7c20.8-9.7 39.6-22.3 55.9-37.4\" "
	"style=\"fill:url(#google_svg__c)\"/></svg>\n";

/* 原子写入文本配置（先建父目录，经 GLib 临时文件 + rename 防半截文件） */
static int write_text_file(const char *path, const char *content)
{
	char *dir;
	GError *err = NULL;

	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	g_free(dir);

	if (!g_file_set_contents(path, content, -1, &err)) {
		g_clear_error(&err);
		return -EIO;
	}
	return 0;
}

static bool file_matches_text(const char *path, const char *want)
{
	char *cur = NULL;
	gsize len = 0;
	bool eq;

	if (!g_file_get_contents(path, &cur, &len, NULL))
		return false;
	eq = (len == strlen(want) && memcmp(cur, want, len) == 0);
	g_free(cur);
	return eq;
}

static int write_text_if_changed(const char *path, const char *content,
				 bool *changed)
{
	if (file_matches_text(path, content)) {
		if (changed)
			*changed = false;
		return 0;
	}
	if (write_text_file(path, content) != 0)
		return -EIO;
	if (changed)
		*changed = true;
	return 0;
}

static bool niri_kdl_dirty = true;
static bool mako_cfg_dirty = true;
static bool waybar_cfg_dirty;
static bool waybar_watch_upgrade;

static int join_path(char *buf, size_t cap, const char *a, const char *b)
{
	int n = snprintf(buf, cap, "%s/%s", a, b);

	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

int ms_render_generated_dir(char *buf, size_t cap)
{
	char cfg_dir[MS_PATH_MAX];
	int ret;

	if (!buf || cap == 0)
		return -EINVAL;
	ret = ms_config_dir(cfg_dir, sizeof(cfg_dir));
	if (ret != 0)
		return ret;
	ret = join_path(buf, cap, cfg_dir, "generated");
	if (ret != 0)
		return ret;
	if (g_mkdir_with_parents(buf, 0755) != 0)
		return -EIO;
	return 0;
}

bool ms_is_niri_session(void)
{
	const char *sock = g_getenv("NIRI_SOCKET");

	return sock != NULL && sock[0] != '\0';
}

bool ms_render_use_niri_modules(const struct ms_config *cfg)
{
	if (!cfg)
		return false;
	if (cfg->ws_mode == MS_WS_NIRI)
		return true;
	if (cfg->ws_mode == MS_WS_PREVIEW)
		return false;
	return ms_is_niri_session();
}

/* ---------- 1. 生成 Waybar colors.css ---------- */

static void emit_rgb_var(GString *out, const char *name, struct ms_rgb c)
{
	g_string_append_printf(out, "@define-color %s rgb(%u,%u,%u);\n",
			       name, c.r, c.g, c.b);
}

static void emit_rgba_var(GString *out, const char *name,
			  struct ms_rgb c, double alpha)
{
	char abuf[32];

	ms_ascii_fmt_double(abuf, sizeof(abuf), "%.3f", alpha);
	g_string_append_printf(out, "@define-color %s rgba(%u,%u,%u,%s);\n",
			       name, c.r, c.g, c.b, abuf);
}

static void build_colors_css(GString *out, const struct ms_config *cfg,
			     const struct ms_palette *p)
{
	double spec_a = p->dark ? cfg->border_alpha * 0.65 :
			cfg->border_alpha * 1.45;
	double border_a = p->dark ? cfg->border_alpha :
			  cfg->border_alpha * 0.90;
	double hover_a = cfg->chip_alpha + 0.10;
	struct ms_rgb bar_base = cfg->bar_style == MS_BAR_FULLBAR ?
				 p->surface_container_low :
				 p->surface_container;

	if (spec_a > 0.72)
		spec_a = 0.72;
	if (hover_a > 1.0)
		hover_a = 1.0;

	g_string_append(out,
		"/* Generated by material-shell (M3 + Android 17) */\n");
	emit_rgb_var(out, "ms_primary", p->primary);
	emit_rgb_var(out, "ms_on_primary", p->on_primary);
	emit_rgb_var(out, "ms_primary_container", p->primary_container);
	emit_rgb_var(out, "ms_on_primary_container", p->on_primary_container);
	emit_rgb_var(out, "ms_secondary", p->secondary);
	emit_rgb_var(out, "ms_on_secondary", p->on_secondary);
	emit_rgb_var(out, "ms_secondary_container", p->secondary_container);
	emit_rgb_var(out, "ms_on_secondary_container",
		     p->on_secondary_container);
	emit_rgb_var(out, "ms_tertiary", p->tertiary);
	emit_rgb_var(out, "ms_on_tertiary", p->on_tertiary);
	emit_rgb_var(out, "ms_tertiary_container", p->tertiary_container);
	emit_rgb_var(out, "ms_on_tertiary_container", p->on_tertiary_container);
	emit_rgb_var(out, "ms_surface", p->surface);
	emit_rgb_var(out, "ms_surface_low", p->surface_container_low);
	emit_rgb_var(out, "ms_surface_container", p->surface_container);
	emit_rgb_var(out, "ms_surface_high", p->surface_container_high);
	emit_rgb_var(out, "ms_surface_highest", p->surface_container_highest);
	emit_rgb_var(out, "ms_on_surface", p->on_surface);
	emit_rgb_var(out, "ms_on_surface_variant", p->on_surface_variant);
	emit_rgb_var(out, "ms_outline", p->outline);
	emit_rgb_var(out, "ms_outline_variant", p->outline_variant);
	emit_rgb_var(out, "ms_error", p->error);
	emit_rgb_var(out, "ms_on_error", p->on_error);
	emit_rgb_var(out, "ms_error_container", p->error_container);
	emit_rgb_var(out, "ms_on_error_container", p->on_error_container);

	emit_rgba_var(out, "ms_bar_bg", bar_base, cfg->bar_alpha);
	emit_rgba_var(out, "ms_chip_bg", p->surface_container_high,
		      cfg->chip_alpha);
	emit_rgba_var(out, "ms_chip_hover", p->surface_container_highest,
		      hover_a);
	emit_rgba_var(out, "ms_primary_chip", p->primary_container,
		      cfg->chip_alpha);
	emit_rgba_var(out, "ms_secondary_chip", p->secondary_container,
		      cfg->chip_alpha);
	emit_rgba_var(out, "ms_tertiary_chip", p->tertiary_container,
		      cfg->chip_alpha);
	emit_rgba_var(out, "ms_glass_border",
		      p->dark ? p->outline : p->outline_variant, border_a);
	emit_rgba_var(out, "ms_glass_specular", p->glass_highlight, spec_a);
	emit_rgba_var(out, "ms_tooltip_bg", p->surface_container, 0.94);
}

/* ---------- 2. 生成 Waybar style.css ---------- */

static void append_css_base(GString *out, const struct ms_config *cfg,
			    const struct ms_palette *pal)
{
	/* 色板直接内联至 style.css，配合原子 rename 实现单文件无闪热重载 */
	build_colors_css(out, cfg, pal);
	g_string_append_c(out, '\n');
	g_string_append_printf(out,
		"* {\n"
		"  font-family: \"%s\", \"Noto Sans CJK SC\", sans-serif;\n"
		"  font-size: %dpx;\n"
		"  font-weight: 500;\n"
		"  min-height: 0;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"}\n\n",
		cfg->font_family, cfg->font_size);

	g_string_append_printf(out,
		"tooltip {\n"
		"  background-color: @ms_tooltip_bg;\n"
		"  color: @ms_on_surface;\n"
		"  border: 1px solid @ms_glass_border;\n"
		"  border-radius: %dpx;\n"
		"  padding: 6px 10px;\n"
		"}\n"
		"tooltip label {\n"
		"  color: @ms_on_surface;\n"
		"}\n\n",
		cfg->chip_radius);
}

static void append_css_bar_shell(GString *out, const struct ms_config *cfg)
{
	if (cfg->bar_style == MS_BAR_ISLANDS) {
		g_string_append_printf(out,
			"window#waybar {\n"
			"  background-color: transparent;\n"
			"  color: @ms_on_surface;\n"
			"}\n\n"
			".modules-left,\n"
			".modules-center,\n"
			".modules-right {\n"
			"  background-color: @ms_bar_bg;\n"
			"  border: 1px solid @ms_glass_border;\n"
			"  box-shadow: inset 0 1px 0 @ms_glass_specular;\n"
			"  border-radius: %dpx;\n"
			"  padding: 4px 6px;\n"
			"}\n\n",
			cfg->island_radius);
		return;
	}

	g_string_append_printf(out,
		"window#waybar {\n"
		"  background-color: @ms_bar_bg;\n"
		"  color: @ms_on_surface;\n"
		"  border: 1px solid @ms_glass_border;\n"
		"  box-shadow: inset 0 1px 0 @ms_glass_specular;\n"
		"  border-radius: %dpx;\n"
		"}\n\n"
		".modules-left,\n"
		".modules-center,\n"
		".modules-right {\n"
		"  background-color: transparent;\n"
		"  padding: 4px 6px;\n"
		"}\n\n",
		cfg->island_radius);
}

static void append_css_workspaces(GString *out, const struct ms_config *cfg)
{
	int half_gap = cfg->module_gap / 2;
	const char *ws_pad = cfg->ws_style == MS_WS_STYLE_COMPACT ?
			     "2px 3px" : "2px 5px";

	if (half_gap < 2)
		half_gap = 2;

	g_string_append_printf(out,
		"#workspaces,\n"
		"#ws-full,\n"
		"#ws-preview {\n"
		"  background-color: @ms_chip_bg;\n"
		"  border-radius: %dpx;\n"
		"  padding: %s;\n"
		"  margin: 0 %dpx;\n"
		"}\n\n"
		"#workspaces button,\n"
		"#custom-ws1, #custom-ws2, #custom-ws3, #custom-ws4,\n"
		"#custom-ws5, #custom-ws6, #custom-ws7, #custom-ws8,\n"
		"#custom-ws9, #custom-ws10, #custom-ws11, #custom-ws12 {\n"
		"  background-color: @ms_outline_variant;\n"
		"  color: @ms_on_surface_variant;\n"
		"  border-radius: 999px;\n"
		"  min-width: 14px;\n"
		"  padding: 0 7px;\n"
		"  margin: 2px 3px;\n"
		"  font-weight: 700;\n"
		"  font-feature-settings: \"tnum\";\n"
		"  transition: all 180ms cubic-bezier(0.2, 0.0, 0.0, 1.0);\n"
		"}\n\n"
		"#workspaces button:hover,\n"
		"#custom-ws1:hover, #custom-ws2:hover,\n"
		"#custom-ws3:hover, #custom-ws4:hover,\n"
		"#custom-ws5:hover, #custom-ws6:hover,\n"
		"#custom-ws7:hover, #custom-ws8:hover,\n"
		"#custom-ws9:hover, #custom-ws10:hover,\n"
		"#custom-ws11:hover, #custom-ws12:hover {\n"
		"  background-color: @ms_secondary_chip;\n"
		"  color: @ms_on_secondary_container;\n"
		"}\n\n"
		"#workspaces button.active,\n"
		"#workspaces button.focused,\n"
		"#custom-ws-compact,\n"
		"#custom-ws1.active, #custom-ws2.active,\n"
		"#custom-ws3.active, #custom-ws4.active,\n"
		"#custom-ws5.active, #custom-ws6.active,\n"
		"#custom-ws7.active, #custom-ws8.active,\n"
		"#custom-ws9.active, #custom-ws10.active,\n"
		"#custom-ws11.active, #custom-ws12.active {\n"
		"  background-color: @ms_primary;\n"
		"  color: @ms_on_primary;\n"
		"  border-radius: 999px;\n"
		"  min-width: 30px;\n"
		"  padding: 0 12px;\n"
		"  font-weight: 700;\n"
		"  font-feature-settings: \"tnum\";\n"
		"}\n\n"
		"#custom-ws-compact {\n"
		"  margin: 0 %dpx;\n"
		"}\n\n"
		"#workspaces button.empty,\n"
		"#custom-ws1.empty, #custom-ws2.empty,\n"
		"#custom-ws3.empty, #custom-ws4.empty,\n"
		"#custom-ws5.empty, #custom-ws6.empty,\n"
		"#custom-ws7.empty, #custom-ws8.empty,\n"
		"#custom-ws9.empty, #custom-ws10.empty,\n"
		"#custom-ws11.empty, #custom-ws12.empty {\n"
		"  opacity: 0.72;\n"
		"}\n\n"
		"#workspaces button.urgent {\n"
		"  background-color: @ms_error;\n"
		"  color: @ms_on_error;\n"
		"}\n\n",
		cfg->chip_radius, ws_pad, half_gap, half_gap);
	if (cfg->ws_style != MS_WS_STYLE_FULL) {
		g_string_append(out,
			"#ws-full {\n"
			"  background-color: transparent;\n"
			"  padding: 0;\n"
			"  margin: 0;\n"
			"  border: none;\n"
			"}\n\n");
	}
}

static void append_css_modules(GString *out, const struct ms_config *cfg)
{
	int half_gap = cfg->module_gap / 2;
	int px = cfg->chip_pad_x;
	const char *clock_bg = cfg->bar_style == MS_BAR_ISLANDS ?
			       "transparent" : "@ms_primary_chip";
	const char *clock_fg = cfg->bar_style == MS_BAR_ISLANDS ?
			       "@ms_on_surface" : "@ms_on_primary_container";

	int g_sz = cfg->icon_size + 2;

	if (half_gap < 2)
		half_gap = 2;
	if (g_sz < 16)
		g_sz = 16;

	g_string_append_printf(out,
		"#custom-launcher {\n"
		"  background-color: @ms_chip_bg;\n"
		"  background-image: url(\"google-logo.svg\");\n"
		"  background-size: %dpx %dpx;\n"
		"  background-position: center;\n"
		"  background-repeat: no-repeat;\n"
		"  border-radius: 999px;\n"
		"  min-width: %dpx;\n"
		"  padding: 0 5px;\n"
		"  margin: 0 %dpx;\n"
		"  transition: all 180ms ease;\n"
		"}\n"
		"#custom-launcher:hover {\n"
		"  background-color: @ms_chip_hover;\n"
		"}\n\n"
		"#window,\n"
		"#custom-window,\n"
		"#custom-preview-win {\n"
		"  background-color: transparent;\n"
		"  color: @ms_on_surface;\n"
		"  padding: 0 %dpx;\n"
		"  margin: 0 %dpx;\n"
		"  font-weight: 500;\n"
		"}\n\n"
		"#clock,\n"
		"#custom-clock {\n"
		"  background-color: %s;\n"
		"  color: %s;\n"
		"  border-radius: %dpx;\n"
		"  padding: 0 %dpx;\n"
		"  margin: 0 %dpx;\n"
		"  font-weight: 700;\n"
		"  font-feature-settings: \"tnum\";\n"
		"  transition: all 180ms ease;\n"
		"}\n"
		"#clock:hover,\n"
		"#custom-clock:hover {\n"
		"  background-color: @ms_primary;\n"
		"  color: @ms_on_primary;\n"
		"}\n\n",
		g_sz, g_sz, g_sz + 12, half_gap, px, half_gap, clock_bg,
		clock_fg, cfg->chip_radius, px + 2, half_gap);

	g_string_append_printf(out,
		"#mpris,\n"
		"#custom-media {\n"
		"  background-color: @ms_tertiary_chip;\n"
		"  color: @ms_on_tertiary_container;\n"
		"  border-radius: %dpx;\n"
		"  padding: 0 %dpx;\n"
		"  margin: 0 %dpx;\n"
		"  font-weight: 600;\n"
		"  transition: all 180ms ease;\n"
		"}\n"
		"#mpris:hover,\n"
		"#custom-media:hover {\n"
		"  background-color: @ms_tertiary;\n"
		"  color: @ms_on_tertiary;\n"
		"}\n\n"
		"#metrics,\n"
		"#qs,\n"
		"#left-tools {\n"
		"  background-color: @ms_chip_bg;\n"
		"  border-radius: %dpx;\n"
		"  padding: 0 4px;\n"
		"  margin: 0 %dpx;\n"
		"}\n\n"
		"#custom-notif, #custom-clipboard, #custom-devices {\n"
		"  background-color: transparent;\n"
		"  color: @ms_on_surface;\n"
		"  border-radius: 999px;\n"
		"  min-width: 24px;\n"
		"  padding: 0 6px;\n"
		"  margin: 2px 1px;\n"
		"  transition: all 160ms ease;\n"
		"}\n"
		"#custom-notif:hover,\n"
		"#custom-clipboard:hover,\n"
		"#custom-devices:hover {\n"
		"  background-color: @ms_primary_chip;\n"
		"  color: @ms_on_primary_container;\n"
		"}\n\n"
		"#cpu, #memory, #network, #pulseaudio, #battery,\n"
		"#custom-cpu, #custom-memory, #custom-network,\n"
		"#custom-audio, #custom-mic,\n"
		"#custom-bluetooth, #custom-updates {\n"
		"  background-color: transparent;\n"
		"  color: @ms_on_surface;\n"
		"  border-radius: %dpx;\n"
		"  padding: 0 %dpx;\n"
		"  margin: 2px 1px;\n"
		"  font-feature-settings: \"tnum\";\n"
		"  transition: all 160ms ease;\n"
		"}\n"
		"#cpu:hover, #memory:hover,\n"
		"#network:hover, #pulseaudio:hover,\n"
		"#custom-cpu:hover, #custom-memory:hover,\n"
		"#custom-network:hover, #custom-audio:hover,\n"
		"#custom-mic:hover,\n"
		"#custom-bluetooth:hover, #custom-updates:hover {\n"
		"  background-color: @ms_chip_hover;\n"
		"}\n"
		"#network.disconnected,\n"
		"#custom-network.disconnected,\n"
		"#pulseaudio.muted,\n"
		"#custom-audio.muted,\n"
		"#pulseaudio.mic.source-muted,\n"
		"#custom-mic.source-muted {\n"
		"  background-color: @ms_error_container;\n"
		"  color: @ms_on_error_container;\n"
		"}\n\n"
		"#tray {\n"
		"  background-color: @ms_chip_bg;\n"
		"  border-radius: %dpx;\n"
		"  padding: 0 %dpx;\n"
		"  margin: 0 %dpx;\n"
		"}\n"
		"#tray > .passive {\n"
		"  -gtk-icon-effect: dim;\n"
		"}\n"
		"#tray > .needs-attention {\n"
		"  -gtk-icon-effect: highlight;\n"
		"  background-color: @ms_tertiary_chip;\n"
		"  border-radius: 999px;\n"
		"}\n\n"
		"#custom-material-shell {\n"
		"  background-color: @ms_primary_chip;\n"
		"  color: @ms_on_primary_container;\n"
		"  border-radius: 999px;\n"
		"  min-width: 28px;\n"
		"  padding: 0 9px;\n"
		"  margin: 0 %dpx;\n"
		"  font-weight: 600;\n"
		"  transition: all 180ms ease;\n"
		"}\n"
		"#custom-material-shell:hover {\n"
		"  background-color: @ms_primary;\n"
		"  color: @ms_on_primary;\n"
		"}\n",
		cfg->chip_radius, px, half_gap,
		cfg->chip_radius, half_gap,
		cfg->chip_radius - 2 > 4 ? cfg->chip_radius - 2 : 4,
		px - 3 > 4 ? px - 3 : 4,
		cfg->chip_radius, px - 2 > 6 ? px - 2 : 6, half_gap,
		half_gap);

	/* 当某分组内所有模块均关闭时，原地零宽隐身外层胶囊避免留空壳 */
	if (!(cfg->module_flags &
	      (MS_MOD_NOTIF | MS_MOD_CLIPBOARD | MS_MOD_DEVICES)))
		g_string_append(out,
			"#left-tools {\n"
			"  background-color: transparent;\n"
			"  padding: 0; margin: 0; border: none;\n"
			"}\n");
	if (!(cfg->module_flags & MS_MOD_METRICS))
		g_string_append(out,
			"#metrics {\n"
			"  background-color: transparent;\n"
			"  padding: 0; margin: 0; border: none;\n"
			"}\n");
	if (!(cfg->module_flags &
	      (MS_MOD_NETWORK | MS_MOD_BLUETOOTH | MS_MOD_UPDATES |
	       MS_MOD_AUDIO | MS_MOD_MIC)))
		g_string_append(out,
			"#qs {\n"
			"  background-color: transparent;\n"
			"  padding: 0; margin: 0; border: none;\n"
			"}\n");
}

static void build_style_css(GString *out, const struct ms_config *cfg,
			    const struct ms_palette *pal)
{
	append_css_base(out, cfg, pal);
	append_css_bar_shell(out, cfg);
	append_css_workspaces(out, cfg);
	append_css_modules(out, cfg);
}

/* ---------- 3. 生成 Waybar config.jsonc ---------- */

static void json_icon(GString *out, const char *glyph, int icon_px)
{
	/*
	 * 将 Material Icons Round 连字显式包裹在 Pango <span> 内，
	 * 避免与正文 ASCII 字母发生字形冲突，并微调基线对齐。
	 */
	g_string_append_printf(out,
		"<span font_family='Material Icons Round' "
		"font_size='%dpt' rise='-1200'>%s</span>",
		(icon_px * 3) / 4, glyph);
}

static void append_mod_list_item(GString *out, bool *first, const char *name)
{
	if (!*first)
		g_string_append(out, ", ");
	g_string_append_printf(out, "\"%s\"", name);
	*first = false;
}

static void append_preview_ws_defs(GString *out, const char *cache_file)
{
	int i;

	g_string_append(out,
		"  \"group/ws-preview\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [\n"
		"      \"custom/ws1\", \"custom/ws2\",\n"
		"      \"custom/ws3\", \"custom/ws4\"\n"
		"    ]\n"
		"  },\n");

	for (i = 1; i <= 4; ++i) {
		g_string_append_printf(out,
			"  \"custom/ws%d\": {\n"
			"    \"exec\": \"ws=$(cat '%s' 2>/dev/null || echo 1);"
			" if [ \\\"$ws\\\" = '%d' ]; then"
			" printf '{\\\"text\\\":\\\"%d\\\","
			"\\\"class\\\":\\\"active\\\"}';"
			" else printf '{\\\"text\\\":\\\"%d\\\","
			"\\\"class\\\":\\\"idle\\\"}'; fi\",\n"
			"    \"return-type\": \"json\",\n"
			"    \"interval\": \"once\",\n"
			"    \"signal\": 8,\n"
			"    \"on-click\": \"printf '%d' > '%s' && "
			"pkill -RTMIN+8 waybar\",\n"
			"    \"tooltip\": false\n"
			"  },\n",
			i, cache_file, i, i, i, i, cache_file);
	}
}

static void append_json_left_center(GString *out, const struct ms_config *cfg,
				    bool use_niri, const char *bin_path)
{
	GString *ico = g_string_new(NULL);
	const char *clock_fmt = (cfg->module_flags & MS_MOD_CLOCK_SECS) ?
				"{:%H:%M:%S  %m月%d日 %a}" :
				"{:%H:%M  %m月%d日 %a}";

	g_string_append_printf(out,
		"  \"custom/launcher\": {\n"
		"    \"format\": \" \",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -USR1 \\\"$p\\\" || "
		"'%s' --launcher\"\n"
		"  },\n",
		bin_path);

	{
		bool first_lt = true;

		g_string_append(out,
			"  \"group/left-tools\": {\n"
			"    \"orientation\": \"horizontal\",\n"
			"    \"modules\": [");
		if (cfg->module_flags & MS_MOD_NOTIF)
			append_mod_list_item(out, &first_lt, "custom/notif");
		if (cfg->module_flags & MS_MOD_CLIPBOARD)
			append_mod_list_item(out, &first_lt,
					     "custom/clipboard");
		if (cfg->module_flags & MS_MOD_DEVICES)
			append_mod_list_item(out, &first_lt, "custom/devices");
		g_string_append(out, "]\n  },\n");

		g_string_truncate(ico, 0);
		json_icon(ico, "notifications", cfg->icon_size - 1);
		g_string_append_printf(out,
			"  \"custom/notif\": {\n"
			"    \"format\": \"%s\",\n"
			"    \"tooltip\": false,\n"
			"    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME"
			"/.cache}/material-shell/shell-daemon.pid\\\"; "
			"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
			"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
			"2>/dev/null && kill -RTMIN+1 \\\"$p\\\" 2>/dev/null "
			"|| '%s' --notifications\"\n"
			"  },\n",
			ico->str, bin_path);

		g_string_truncate(ico, 0);
		json_icon(ico, "content_paste", cfg->icon_size - 1);
		g_string_append_printf(out,
			"  \"custom/clipboard\": {\n"
			"    \"format\": \"%s\",\n"
			"    \"tooltip\": false,\n"
			"    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME"
			"/.cache}/material-shell/shell-daemon.pid\\\"; "
			"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
			"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
			"2>/dev/null && kill -RTMIN+2 \\\"$p\\\" 2>/dev/null "
			"|| '%s' --clipboard\"\n"
			"  },\n",
			ico->str, bin_path);

		g_string_truncate(ico, 0);
		json_icon(ico, "devices", cfg->icon_size - 1);
		g_string_append_printf(out,
			"  \"custom/devices\": {\n"
			"    \"format\": \"%s\",\n"
			"    \"tooltip\": false,\n"
			"    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME"
			"/.cache}/material-shell/shell-daemon.pid\\\"; "
			"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
			"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
			"2>/dev/null && kill -RTMIN+3 \\\"$p\\\" 2>/dev/null "
			"|| '%s' --devices\"\n"
			"  },\n",
			ico->str, bin_path);
	}

	if (use_niri) {
		if (cfg->ws_style == MS_WS_STYLE_COMPACT) {
			g_string_append(out,
				"  \"niri/workspaces\": {\n"
				"    \"format\": \"{index}/{total}\",\n"
				"    \"current-only\": true,\n"
				"    \"tooltip\": false,\n"
				"    \"disable-click\": true,\n"
				"    \"on-click\": "
				"\"niri msg action toggle-overview\",\n"
				"    \"on-scroll-up\": "
				"\"niri msg action focus-workspace-up\",\n"
				"    \"on-scroll-down\": "
				"\"niri msg action focus-workspace-down\"\n"
				"  },\n");
		} else if (cfg->ws_style == MS_WS_STYLE_FULL) {
			g_string_append(out,
				"  \"niri/workspaces\": {\n"
				"    \"format\": \"{index}\",\n"
				"    \"tooltip\": false,\n"
				"    \"disable-click\": false\n"
				"  },\n");
		}
		g_string_append(out,
			"  \"niri/window\": {\n"
			"    \"format\": \"{title}\",\n"
			"    \"max-length\": 36,\n"
			"    \"tooltip\": false,\n"
			"    \"separate-outputs\": true\n"
			"  },\n");
	} else {
		char *cache_file = g_build_filename(g_get_user_cache_dir(),
						    MS_APP_NAME, "preview-ws",
						    NULL);
		char *cache_dir = g_path_get_dirname(cache_file);

		g_mkdir_with_parents(cache_dir, 0755);
		if (cfg->ws_style == MS_WS_STYLE_COMPACT) {
			g_string_append_printf(out,
				"  \"custom/ws-compact\": {\n"
				"    \"exec\": \"ws=$(cat '%s' 2>/dev/null "
				"|| echo 1); printf '{\\\"text\\\":\\\"%%s/4"
				"\\\"}' \\\"$ws\\\"\",\n"
				"    \"return-type\": \"json\",\n"
				"    \"interval\": \"once\",\n"
				"    \"signal\": 8,\n"
				"    \"on-click\": \"ws=$(cat '%s' "
				"2>/dev/null || echo 1); "
				"n=$((ws %% 4 + 1)); printf '%%d' \\\"$n\\\" "
				"> '%s' && pkill -RTMIN+8 waybar\",\n"
				"    \"tooltip\": false\n"
				"  },\n",
				cache_file, cache_file, cache_file);
		} else if (cfg->ws_style == MS_WS_STYLE_FULL) {
			append_preview_ws_defs(out, cache_file);
		}
		g_string_append(out,
			"  \"custom/preview-win\": {\n"
			"    \"format\": \"Material Shell (Plasma 预览)\",\n"
			"    \"tooltip\": false\n"
			"  },\n");
		g_free(cache_dir);
		g_free(cache_file);
	}

	g_string_truncate(ico, 0);
	json_icon(ico, "schedule", cfg->icon_size - 1);
	g_string_append_printf(out,
		"  \"clock\": {\n"
		"    \"interval\": %d,\n"
		"    \"format\": \"%s %s\",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -HUP \\\"$p\\\" || "
		"'%s' --calendar\"\n"
		"  },\n",
		(cfg->module_flags & MS_MOD_CLOCK_SECS) ? 1 : 15,
		ico->str, clock_fmt, bin_path);

	g_string_free(ico, TRUE);
}

static void append_json_right_modules(GString *out,
				      const struct ms_config *cfg,
				      const char *bin_path)
{
	GString *i_music = g_string_new(NULL);
	GString *i_cpu = g_string_new(NULL);
	GString *i_mem = g_string_new(NULL);
	GString *i_eth = g_string_new(NULL);
	GString *i_wifi = g_string_new(NULL);
	GString *i_off = g_string_new(NULL);
	GString *i_vol = g_string_new(NULL);
	GString *i_mute = g_string_new(NULL);
	GString *i_mic = g_string_new(NULL);
	GString *i_moff = g_string_new(NULL);
	GString *i_bt = g_string_new(NULL);
	GString *i_upd = g_string_new(NULL);
	GString *i_pal = g_string_new(NULL);
	bool first = true;

	json_icon(i_music, "music_note", cfg->icon_size - 1);
	json_icon(i_cpu, "memory", cfg->icon_size - 1);
	json_icon(i_mem, "speed", cfg->icon_size - 1);
	json_icon(i_eth, "settings_ethernet", cfg->icon_size - 1);
	json_icon(i_wifi, "wifi", cfg->icon_size - 1);
	json_icon(i_off, "wifi_off", cfg->icon_size - 1);
	json_icon(i_vol, "volume_up", cfg->icon_size - 1);
	json_icon(i_mute, "volume_off", cfg->icon_size - 1);
	json_icon(i_mic, "mic", cfg->icon_size - 1);
	json_icon(i_moff, "mic_off", cfg->icon_size - 1);
	json_icon(i_bt, "bluetooth", cfg->icon_size - 1);
	json_icon(i_upd, "system_update_alt", cfg->icon_size - 1);
	json_icon(i_pal, "palette", cfg->icon_size);

	g_string_append_printf(out,
		"  \"mpris\": {\n"
		"    \"format\": \"%s {title}\",\n"
		"    \"format-paused\": \"%s <i>{title}</i>\",\n"
		"    \"max-length\": 24,\n"
		"    \"tooltip\": false\n"
		"  },\n"
		"  \"group/metrics\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [\"cpu\", \"memory\"]\n"
		"  },\n"
		"  \"cpu\": {\n"
		"    \"interval\": 2,\n"
		"    \"format\": \"%s {usage}%%\",\n"
		"    \"tooltip\": false\n"
		"  },\n"
		"  \"memory\": {\n"
		"    \"interval\": 4,\n"
		"    \"format\": \"%s {percentage}%%\",\n"
		"    \"tooltip\": false\n"
		"  },\n",
		i_music->str, i_music->str, i_cpu->str, i_mem->str);

	g_string_append(out,
		"  \"group/qs\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [");
	if (cfg->module_flags & MS_MOD_NETWORK)
		append_mod_list_item(out, &first, "network");
	if (cfg->module_flags & MS_MOD_BLUETOOTH)
		append_mod_list_item(out, &first, "custom/bluetooth");
	if (cfg->module_flags & MS_MOD_AUDIO)
		append_mod_list_item(out, &first, "pulseaudio");
	if (cfg->module_flags & MS_MOD_MIC)
		append_mod_list_item(out, &first, "pulseaudio#mic");
	if (cfg->module_flags & MS_MOD_UPDATES)
		append_mod_list_item(out, &first, "custom/updates");
	g_string_append(out, "]\n  },\n");

	g_string_append_printf(out,
		"  \"network\": {\n"
		"    \"format-wifi\": \"%s {signalStrength}%%\",\n"
		"    \"format-ethernet\": \"%s 有线\",\n"
		"    \"format-disconnected\": \"%s 离线\",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"'%s' --network &\"\n"
		"  },\n"
		"  \"custom/bluetooth\": {\n"
		"    \"format\": \"%s\",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"'%s' --bluetooth &\"\n"
		"  },\n"
		"  \"custom/updates\": {\n"
		"    \"format\": \"%s\",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"'%s' --hub &\"\n"
		"  },\n"
		"  \"pulseaudio\": {\n"
		"    \"format\": \"%s {volume}%%\",\n"
		"    \"format-muted\": \"%s 静音\",\n"
		"    \"scroll-step\": 5,\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": "
		"\"wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle\",\n"
		"    \"on-click-right\": \"'%s' --audio &\"\n"
		"  },\n"
		"  \"pulseaudio#mic\": {\n"
		"    \"format\": \"{format_source}\",\n"
		"    \"format-source\": \"%s {volume}%%\",\n"
		"    \"format-source-muted\": \"%s 静音\",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": "
		"\"wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle\",\n"
		"    \"on-click-right\": \"'%s' --audio &\",\n"
		"    \"on-scroll-up\": "
		"\"wpctl set-volume @DEFAULT_AUDIO_SOURCE@ 5%%+\",\n"
		"    \"on-scroll-down\": "
		"\"wpctl set-volume @DEFAULT_AUDIO_SOURCE@ 5%%-\"\n"
		"  },\n"
		"  \"tray\": {\n"
		"    \"icon-size\": %d,\n"
		"    \"spacing\": 8,\n"
		"    \"tooltip\": false\n"
		"  },\n"
		"  \"custom/material-shell\": {\n"
		"    \"format\": \"%s\",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"'%s' &\",\n"
		"    \"on-click-right\": \"'%s' --toggle-theme --apply\"\n"
		"  }\n",
		i_wifi->str, i_eth->str, i_off->str, bin_path,
		i_bt->str, bin_path, i_upd->str, bin_path,
		i_vol->str, i_mute->str, bin_path,
		i_mic->str, i_moff->str, bin_path,
		cfg->icon_size, i_pal->str, bin_path, bin_path);

	g_string_free(i_music, TRUE);
	g_string_free(i_cpu, TRUE);
	g_string_free(i_mem, TRUE);
	g_string_free(i_eth, TRUE);
	g_string_free(i_wifi, TRUE);
	g_string_free(i_off, TRUE);
	g_string_free(i_vol, TRUE);
	g_string_free(i_mute, TRUE);
	g_string_free(i_mic, TRUE);
	g_string_free(i_moff, TRUE);
	g_string_free(i_bt, TRUE);
	g_string_free(i_upd, TRUE);
	g_string_free(i_pal, TRUE);
}

static void resolve_self_binary(char *buf, size_t cap)
{
	ms_self_exe_path(buf, cap, true);
}

/*
 * append_live_slot_mod - 生成兼容全版本 Waybar（v0.9..v0.16+）的实时信号模块
 *
 * 必须省略 "interval" 仅保留 "signal"：Waybar v0.12-v0.15 若同时见到
 * "interval": "once" 与 "signal" 会退回 continuousWorker()，命令退出一次后
 * 永久失联；省略 "interval" 后全部版本均进入 waitingWorker()，启动即读取首帧
 * 并在每次收到 SIGRTMIN+N 时重新拉取 tmpfs 槽位。
 */
static void append_live_slot_mod(GString *out, const char *mod_name,
				 const char *slot_name, int sig,
				 const char *extra_json, bool comma)
{
	g_string_append_printf(out,
		"  \"%s\": {\n"
		"    \"exec\": \"cat \\\"${XDG_RUNTIME_DIR:-"
		"${XDG_CACHE_HOME:-$HOME/.cache}}/material-shell/bar/%s\\\" "
		"2>/dev/null || true\",\n"
		"    \"return-type\": \"json\",\n"
		"    \"signal\": %d,\n"
		"    \"hide-empty-text\": true,\n"
		"    \"exec-on-event\": false,\n"
		"    \"tooltip\": false%s\n"
		"  }%s\n",
		mod_name, slot_name, sig,
		extra_json ? extra_json : "", comma ? "," : "");
}

/*
 * build_niri_live_config_jsonc - 生成 Niri 专用的常量无闪 Waybar 配置
 *
 * 除 tray 外全部功能模块均接入 bar_live tmpfs 槽位与 SIGRTMIN+10..16 实时
 * 信号，切换模块开关、工作区形态、秒数显示、图标字号或模块间距时本文件保持
 * 字节完全一致，彻底杜绝 Waybar 收到 SIGUSR2 重建窗口引发的闪烁。
 */
static void build_niri_live_config_jsonc(GString *out,
					 const struct ms_config *cfg,
					 const char *bin_path)
{
	GString *extra = g_string_new(NULL);
	int i;

	g_string_append_printf(out,
		"{\n"
		"  \"layer\": \"top\",\n"
		"  \"position\": \"top\",\n"
		"  \"reload_style_on_change\": true,\n"
		"  \"height\": %d,\n"
		"  \"margin-top\": %d,\n"
		"  \"margin-left\": %d,\n"
		"  \"margin-right\": %d,\n"
		"  \"spacing\": 0,\n"
		"  \"modules-left\": [\"custom/launcher\", "
		"\"group/left-tools\", \"custom/ws-compact\", "
		"\"group/ws-full\", \"custom/window\"],\n"
		"  \"modules-center\": [\"custom/clock\"],\n"
		"  \"modules-right\": [\"custom/media\", \"group/metrics\", "
		"\"group/qs\", %s\"custom/material-shell\"],\n",
		cfg->bar_height, cfg->margin_top,
		cfg->margin_side, cfg->margin_side,
		(cfg->module_flags & MS_MOD_TRAY) ? "\"tray\", " : "");

	g_string_append_printf(out,
		"  \"custom/launcher\": {\n"
		"    \"format\": \" \",\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -USR1 \\\"$p\\\" || "
		"'%s' --launcher\"\n"
		"  },\n"
		"  \"group/left-tools\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [\"custom/notif\", \"custom/clipboard\", "
		"\"custom/devices\"]\n"
		"  },\n",
		bin_path);

	g_string_printf(extra,
		",\n    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -RTMIN+1 \\\"$p\\\" 2>/dev/null || "
		"'%s' --notifications\"", bin_path);
	append_live_slot_mod(out, "custom/notif", "notif",
			     MS_BAR_SIG_STATIC, extra->str, true);

	g_string_printf(extra,
		",\n    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -RTMIN+2 \\\"$p\\\" 2>/dev/null || "
		"'%s' --clipboard\"", bin_path);
	append_live_slot_mod(out, "custom/clipboard", "clipboard",
			     MS_BAR_SIG_STATIC, extra->str, true);

	g_string_printf(extra,
		",\n    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -RTMIN+3 \\\"$p\\\" 2>/dev/null || "
		"'%s' --devices\"", bin_path);
	append_live_slot_mod(out, "custom/devices", "devices",
			     MS_BAR_SIG_STATIC, extra->str, true);

	append_live_slot_mod(out, "custom/ws-compact", "ws-compact",
			     MS_BAR_SIG_NIRI,
			     ",\n    \"on-click\": "
			     "\"niri msg action toggle-overview\",\n"
			     "    \"on-scroll-up\": "
			     "\"niri msg action focus-workspace-up\",\n"
			     "    \"on-scroll-down\": "
			     "\"niri msg action focus-workspace-down\"",
			     true);

	g_string_append(out,
		"  \"group/ws-full\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [\n"
		"      \"custom/ws1\", \"custom/ws2\", "
		"\"custom/ws3\", \"custom/ws4\",\n"
		"      \"custom/ws5\", \"custom/ws6\", "
		"\"custom/ws7\", \"custom/ws8\",\n"
		"      \"custom/ws9\", \"custom/ws10\", "
		"\"custom/ws11\", \"custom/ws12\"\n"
		"    ]\n"
		"  },\n");
	for (i = 1; i <= MS_BAR_MAX_WS_SLOTS; ++i) {
		char mname[24];
		char sname[16];

		snprintf(mname, sizeof(mname), "custom/ws%d", i);
		snprintf(sname, sizeof(sname), "ws-%d", i);
		g_string_printf(extra,
			",\n    \"on-click\": "
			"\"niri msg action focus-workspace %d\"", i);
		append_live_slot_mod(out, mname, sname,
				     MS_BAR_SIG_NIRI, extra->str, true);
	}

	append_live_slot_mod(out, "custom/window", "window",
			     MS_BAR_SIG_NIRI, NULL, true);

	g_string_printf(extra,
		",\n    \"on-click\": \"f=\\\"${XDG_CACHE_HOME:-$HOME/.cache}"
		"/material-shell/shell-daemon.pid\\\"; "
		"[ -r \\\"$f\\\" ] && read p < \\\"$f\\\" && "
		"grep -qa -- --shell-daemon \\\"/proc/$p/cmdline\\\" "
		"2>/dev/null && kill -HUP \\\"$p\\\" || "
		"'%s' --calendar\"", bin_path);
	append_live_slot_mod(out, "custom/clock", "clock",
			     MS_BAR_SIG_CLOCK, extra->str, true);

	append_live_slot_mod(out, "custom/media", "media",
			     MS_BAR_SIG_MEDIA,
			     ",\n    \"on-click\": \"playerctl play-pause\"",
			     true);

	g_string_append(out,
		"  \"group/metrics\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [\"custom/cpu\", \"custom/memory\"]\n"
		"  },\n");
	append_live_slot_mod(out, "custom/cpu", "cpu",
			     MS_BAR_SIG_METRICS, NULL, true);
	append_live_slot_mod(out, "custom/memory", "memory",
			     MS_BAR_SIG_METRICS, NULL, true);

	g_string_append(out,
		"  \"group/qs\": {\n"
		"    \"orientation\": \"horizontal\",\n"
		"    \"modules\": [\"custom/network\", \"custom/bluetooth\", "
		"\"custom/audio\", \"custom/mic\", \"custom/updates\"]\n"
		"  },\n");

	g_string_printf(extra,
		",\n    \"on-click\": \"'%s' --network &\"", bin_path);
	append_live_slot_mod(out, "custom/network", "network",
			     MS_BAR_SIG_NET, extra->str, true);

	g_string_printf(extra,
		",\n    \"on-click\": \"'%s' --bluetooth &\"", bin_path);
	append_live_slot_mod(out, "custom/bluetooth", "bluetooth",
			     MS_BAR_SIG_STATIC, extra->str, true);

	g_string_printf(extra,
		",\n    \"on-click\": "
		"\"wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle\",\n"
		"    \"on-click-right\": \"'%s' --audio &\",\n"
		"    \"on-scroll-up\": "
		"\"wpctl set-volume -l 1.5 @DEFAULT_AUDIO_SINK@ 5%%+\",\n"
		"    \"on-scroll-down\": "
		"\"wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%%-\"", bin_path);
	append_live_slot_mod(out, "custom/audio", "audio",
			     MS_BAR_SIG_AUDIO, extra->str, true);

	g_string_printf(extra,
		",\n    \"on-click\": "
		"\"wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle\",\n"
		"    \"on-click-right\": \"'%s' --audio &\",\n"
		"    \"on-scroll-up\": "
		"\"wpctl set-volume -l 1.5 @DEFAULT_AUDIO_SOURCE@ 5%%+\",\n"
		"    \"on-scroll-down\": "
		"\"wpctl set-volume @DEFAULT_AUDIO_SOURCE@ 5%%-\"", bin_path);
	append_live_slot_mod(out, "custom/mic", "mic",
			     MS_BAR_SIG_AUDIO, extra->str, true);

	g_string_printf(extra,
		",\n    \"on-click\": \"'%s' --hub &\"", bin_path);
	append_live_slot_mod(out, "custom/updates", "updates",
			     MS_BAR_SIG_STATIC, extra->str, true);

	g_string_append(out,
		"  \"tray\": {\n"
		"    \"icon-size\": 16,\n"
		"    \"spacing\": 8,\n"
		"    \"tooltip\": false\n"
		"  },\n");

	g_string_printf(extra,
		",\n    \"on-click\": \"'%s' &\",\n"
		"    \"on-click-right\": \"'%s' --toggle-theme --apply\"",
		bin_path, bin_path);
	append_live_slot_mod(out, "custom/material-shell",
			     "material-shell", MS_BAR_SIG_STATIC, extra->str,
			     false);
	g_string_append(out, "}\n");
	g_string_free(extra, TRUE);
}

static void build_config_jsonc(GString *out, const struct ms_config *cfg)
{
	bool use_niri = ms_render_use_niri_modules(cfg);
	bool first;
	bool has_qs;
	char bin_path[MS_PATH_MAX];

	resolve_self_binary(bin_path, sizeof(bin_path));
	if (use_niri) {
		build_niri_live_config_jsonc(out, cfg, bin_path);
		return;
	}
	has_qs = (cfg->module_flags &
		  (MS_MOD_NETWORK | MS_MOD_BLUETOOTH | MS_MOD_UPDATES |
		   MS_MOD_AUDIO | MS_MOD_MIC)) != 0;

	g_string_append_printf(out,
		"{\n"
		"  \"layer\": \"top\",\n"
		"  \"position\": \"top\",\n"
		"  \"reload_style_on_change\": true,\n"
		"  \"height\": %d,\n"
		"  \"margin-top\": %d,\n"
		"  \"margin-left\": %d,\n"
		"  \"margin-right\": %d,\n"
		"  \"spacing\": %d,\n",
		cfg->bar_height, cfg->margin_top,
		cfg->margin_side, cfg->margin_side, cfg->module_gap);

	g_string_append(out, "  \"modules-left\": [");
	first = true;
	append_mod_list_item(out, &first, "custom/launcher");
	if (cfg->module_flags &
	    (MS_MOD_NOTIF | MS_MOD_CLIPBOARD | MS_MOD_DEVICES))
		append_mod_list_item(out, &first, "group/left-tools");
	if (cfg->ws_style != MS_WS_STYLE_HIDDEN) {
		const char *ws_mod;

		if (use_niri)
			ws_mod = "niri/workspaces";
		else if (cfg->ws_style == MS_WS_STYLE_COMPACT)
			ws_mod = "custom/ws-compact";
		else
			ws_mod = "group/ws-preview";
		append_mod_list_item(out, &first, ws_mod);
	}
	if (cfg->module_flags & MS_MOD_WINDOW)
		append_mod_list_item(out, &first,
				     use_niri ? "niri/window" :
				     "custom/preview-win");
	g_string_append(out, "],\n");

	g_string_append(out, "  \"modules-center\": [\"clock\"],\n");

	g_string_append(out, "  \"modules-right\": [");
	first = true;
	if (cfg->module_flags & MS_MOD_MEDIA)
		append_mod_list_item(out, &first, "mpris");
	if (cfg->module_flags & MS_MOD_METRICS)
		append_mod_list_item(out, &first, "group/metrics");
	if (has_qs)
		append_mod_list_item(out, &first, "group/qs");
	if (cfg->module_flags & MS_MOD_TRAY)
		append_mod_list_item(out, &first, "tray");
	append_mod_list_item(out, &first, "custom/material-shell");
	g_string_append(out, "],\n");

	append_json_left_center(out, cfg, use_niri, bin_path);
	append_json_right_modules(out, cfg, bin_path);
	g_string_append(out, "}\n");
}

/* ---------- 4. 底部真实已打开应用任务栏 (dock.jsonc & dock.css) ---------- */

static void build_dock_css(GString *out, const struct ms_config *cfg)
{
	g_string_append(out, "@import url(\"colors.css\");\n\n");
	g_string_append_printf(out,
		"* {\n"
		"  font-family: \"%s\", \"Noto Sans CJK SC\", sans-serif;\n"
		"  font-size: %dpx;\n"
		"  font-weight: 600;\n"
		"  min-height: 0;\n"
		"  border: none;\n"
		"  box-shadow: none;\n"
		"}\n\n"
		"window#waybar {\n"
		"  background-color: transparent;\n"
		"  color: @ms_on_surface;\n"
		"}\n\n"
		".modules-center {\n"
		"  background-color: @ms_bar_bg;\n"
		"  border: 1px solid @ms_glass_border;\n"
		"  box-shadow: inset 0 1px 0 @ms_glass_specular;\n"
		"  border-radius: %dpx;\n"
		"  padding: 5px 12px 4px 12px;\n"
		"}\n\n"
		"#taskbar button {\n"
		"  background-color: transparent;\n"
		"  background-image: radial-gradient(circle,\n"
		"    @ms_on_surface_variant 2px, transparent 3px);\n"
		"  background-position: center bottom;\n"
		"  background-repeat: no-repeat;\n"
		"  border-radius: 16px;\n"
		"  padding: 4px 7px 10px 7px;\n"
		"  margin: 0 2px;\n"
		"  transition: all 150ms cubic-bezier(0.2, 0.0, 0.0, 1.0);\n"
		"}\n"
		"#taskbar button.active {\n"
		"  background-color: transparent;\n"
		"  background-image: radial-gradient(circle,\n"
		"    @ms_primary 3px, transparent 4px);\n"
		"  background-position: center bottom;\n"
		"  background-repeat: no-repeat;\n"
		"}\n"
		"#taskbar button:hover,\n"
		"#taskbar button.active:hover {\n"
		"  background-color: @ms_chip_hover;\n"
		"}\n"
		"#taskbar button:active,\n"
		"#taskbar button.active:active {\n"
		"  background-color: @ms_primary_chip;\n"
		"}\n"
		"#taskbar button.minimized {\n"
		"  opacity: 0.58;\n"
		"}\n"
		"tooltip {\n"
		"  background-color: @ms_tooltip_bg;\n"
		"  color: @ms_on_surface;\n"
		"  border: 1px solid @ms_glass_border;\n"
		"  border-radius: %dpx;\n"
		"  padding: 6px 10px;\n"
		"}\n",
		cfg->font_family, cfg->font_size,
		cfg->island_radius + 6, cfg->chip_radius);
}

static void build_dock_jsonc(GString *out, const struct ms_config *cfg)
{
	const char *pos_str = "bottom";
	const char *dim_key = "height";
	const char *margin_key = "margin-bottom";
	int isz = cfg->dock_height - 18;

	if (cfg->dock_pos == MS_DOCK_POS_LEFT) {
		pos_str = "left";
		dim_key = "width";
		margin_key = "margin-left";
	} else if (cfg->dock_pos == MS_DOCK_POS_RIGHT) {
		pos_str = "right";
		dim_key = "width";
		margin_key = "margin-right";
	}
	if (isz < 20)
		isz = 20;
	if (isz > 56)
		isz = 56;
	/* 始终使用真实已打开窗口 wlr/taskbar（兼容底/左/右三向停靠） */
	g_string_append_printf(out,
		"{\n"
		"  \"name\": \"waybar-dock\",\n"
		"  \"layer\": \"top\",\n"
		"  \"position\": \"%s\",\n"
		"  \"reload_style_on_change\": true,\n"
		"  \"exclusive\": true,\n"
		"  \"%s\": %d,\n"
		"  \"%s\": 6,\n"
		"  \"modules-center\": [\"wlr/taskbar\"],\n"
		"  \"wlr/taskbar\": {\n"
		"    \"format\": \"{icon}\",\n"
		"    \"icon-size\": %d,\n"
		"    \"spacing\": 4,\n"
		"    \"tooltip\": false,\n"
		"    \"on-click\": \"activate\",\n"
		"    \"on-click-right\": \"close\",\n"
		"    \"on-click-middle\": \"minimize\"\n"
		"  }\n"
		"}\n",
		pos_str, dim_key, cfg->dock_height, margin_key, isz);
}

static void build_mako_config(GString *out, const struct ms_config *cfg,
			      const struct ms_palette *p)
{
	unsigned int bg_a = (unsigned int)(cfg->bar_alpha * 255.0 + 0.5);
	unsigned int bd_a = p->dark ? 115U : 155U;
	struct ms_rgb bg = p->dark ? p->surface_container : p->surface;
	struct ms_rgb bd = p->dark ? p->outline : p->outline_variant;
	int n_ms = cfg->notify_timeout_sec > 0 ?
		   cfg->notify_timeout_sec * 1000 : 1;
	int invis = cfg->notify_timeout_sec == 0 ? 1 : 0;

	if (bg_a < 232U)
		bg_a = 232U;
	if (bg_a > 248U)
		bg_a = 248U;

	g_string_append_printf(out,
		"# Generated by material-shell (M3 + Android 17)\n"
		"font=%s 11\n"
		"sort=-time\n"
		"layer=top\n"
		"anchor=top-right\n"
		"width=360\n"
		"height=160\n"
		"margin=8\n"
		"outer-margin=8,14,0,0\n"
		"padding=14,16\n"
		"border-size=1\n"
		"border-radius=20\n"
		"icon-border-radius=12\n"
		"icons=1\n"
		"max-icon-size=44\n"
		"max-visible=4\n"
		"max-history=50\n"
		"default-timeout=%d\n"
		"ignore-timeout=1\n"
		"invisible=%d\n"
		"background-color=#%02x%02x%02x%02x\n"
		"text-color=#%02x%02x%02xff\n"
		"border-color=#%02x%02x%02x%02x\n"
		"progress-color=over #%02x%02x%02xff\n"
		"format=<b>%%s</b>\\n%%b\n\n"
		"[urgency=high]\n"
		"background-color=#%02x%02x%02xee\n"
		"text-color=#%02x%02x%02xff\n"
		"border-color=#%02x%02x%02xff\n"
		"default-timeout=%d\n"
		"ignore-timeout=1\n"
		"invisible=%d\n\n"
		"[mode=do-not-disturb]\n"
		"invisible=1\n",
		cfg->font_family, n_ms, invis,
		bg.r, bg.g, bg.b, bg_a,
		p->on_surface.r, p->on_surface.g, p->on_surface.b,
		bd.r, bd.g, bd.b, bd_a,
		p->primary.r, p->primary.g, p->primary.b,
		p->error_container.r, p->error_container.g,
		p->error_container.b,
		p->on_error_container.r, p->on_error_container.g,
		p->on_error_container.b,
		p->error.r, p->error.g, p->error.b, n_ms, invis);
}

/* ---------- 5. 生成 Niri 26.04 material-shell.kdl（纯视觉联动） ---------- */

static void build_niri_kdl(GString *out, const struct ms_config *cfg,
			   const struct ms_palette *p)
{
	char hex_pri[16];
	char hex_out[16];
	char f_ma[32];
	char f_ms[32];
	char f_ta[32];
	char f_sc[32];
	char f_cw[32];
	char f_no[32];
	char f_sa[32];
	bool blur_on = (cfg->module_flags & MS_MOD_NIRI_BLUR) != 0;
	bool tp_nat = (cfg->module_flags & MS_MOD_NATURAL_SCROLL) != 0;
	bool ms_nat = (cfg->module_flags & MS_MOD_MOUSE_NAT_SCROLL) != 0;
	bool foc_ms = (cfg->module_flags & MS_MOD_FOCUS_MOUSE) != 0;
	bool wrp_ms = (cfg->module_flags & MS_MOD_WARP_MOUSE) != 0;
	const char *center_str =
		cfg->win_center_col == MS_CENTER_ALWAYS ? "always" :
		cfg->win_center_col == MS_CENTER_OVERFLOW ? "on-overflow" :
							    "never";
	double eff_sat = cfg->blur_saturation * cfg->disp_saturation;

	if (eff_sat < 0.50)
		eff_sat = 0.50;
	if (eff_sat > 3.00)
		eff_sat = 3.00;

	ms_rgb_to_hex(p->primary, hex_pri, sizeof(hex_pri));
	ms_rgb_to_hex(p->outline_variant, hex_out, sizeof(hex_out));
	ms_ascii_fmt_double(f_ma, sizeof(f_ma), "%.2f", cfg->mouse_accel);
	ms_ascii_fmt_double(f_ms, sizeof(f_ms), "%.2f", cfg->mouse_scroll);
	ms_ascii_fmt_double(f_ta, sizeof(f_ta), "%.2f", cfg->touchpad_accel);
	ms_ascii_fmt_double(f_sc, sizeof(f_sc), "%.2f", cfg->disp_scale);
	ms_ascii_fmt_double(f_cw, sizeof(f_cw), "%.2f", cfg->win_col_width);
	ms_ascii_fmt_double(f_no, sizeof(f_no), "%.2f", cfg->blur_noise);
	ms_ascii_fmt_double(f_sa, sizeof(f_sa), "%.2f", eff_sat);

	g_string_append(out,
		"// Generated by material-shell for Niri 26.04+\n"
		"// 同步动态配色、输入设备、显示器、窗口布局与毛玻璃；"
		"快捷键维护在 config.kdl\n"
		"// Include via: include \"material-shell.kdl\"\n\n");

	g_string_append_printf(out,
		"input {\n"
		"  keyboard {\n"
		"    repeat-delay %d\n"
		"    repeat-rate %d\n"
		"    numlock\n"
		"  }\n"
		"  mouse {\n"
		"    accel-speed %s\n"
		"    accel-profile \"%s\"\n"
		"    scroll-factor %s\n"
		"%s"
		"  }\n"
		"  touchpad {\n"
		"    tap\n"
		"    accel-speed %s\n"
		"%s"
		"  }\n"
		"%s"
		"%s"
		"}\n\n",
		cfg->kbd_repeat_delay, cfg->kbd_repeat_rate,
		f_ma, cfg->mouse_flat ? "flat" : "adaptive",
		f_ms, ms_nat ? "    natural-scroll\n" : "",
		f_ta, tp_nat ? "    natural-scroll\n" : "",
		wrp_ms ? "  warp-mouse-to-focus\n" : "",
		foc_ms ? "  focus-follows-mouse max-scroll-amount=\"0%\"\n"
		       : "");

	if (cfg->disp_output[0] != '\0') {
		g_string_append_printf(out, "output \"%s\" {\n",
				       cfg->disp_output);
		if (cfg->disp_mode[0] != '\0')
			g_string_append_printf(out, "  mode \"%s\"\n",
					       cfg->disp_mode);
		g_string_append_printf(out, "  scale %s\n}\n\n", f_sc);
	}

	g_string_append_printf(out,
		"layout {\n"
		"  gaps %d\n"
		"  center-focused-column \"%s\"\n"
		"  default-column-width { proportion %s; }\n"
		"  focus-ring {\n"
		"    width 2\n"
		"    active-color \"%s\"\n"
		"    inactive-color \"%s\"\n"
		"  }\n"
		"}\n\n"
		"window-rule {\n"
		"  geometry-corner-radius %d\n"
		"  clip-to-geometry true\n"
		"  draw-border-with-background false\n"
		"}\n\n"
		"window-rule {\n"
		"  match app-id=\"^kitty$\"\n"
		"  geometry-corner-radius 18\n"
		"  clip-to-geometry true\n"
		"  draw-border-with-background false\n"
		"  background-effect {\n"
		"    blur false\n"
		"    xray false\n"
		"  }\n"
		"}\n\n",
		cfg->win_gaps, center_str, f_cw,
		hex_pri, hex_out, cfg->win_radius);

	if (cfg->bar_style == MS_BAR_FULLBAR) {
		g_string_append_printf(out,
			"layer-rule {\n"
			"  match namespace=\"^waybar$\"\n"
			"  geometry-corner-radius %d\n"
			"  background-effect {\n"
			"    blur %s\n"
			"    xray false\n"
			"    noise %s\n"
			"    saturation %s\n"
			"  }\n"
			"  popups {\n"
			"    geometry-corner-radius %d\n"
			"    background-effect {\n"
			"      blur %s\n"
			"      xray false\n"
			"    }\n"
			"  }\n"
			"}\n",
			cfg->island_radius, blur_on ? "true" : "false",
			f_no, f_sa,
			cfg->chip_radius, blur_on ? "true" : "false");
	} else {
		g_string_append_printf(out,
			"layer-rule {\n"
			"  match namespace=\"^waybar$\"\n"
			"  popups {\n"
			"    geometry-corner-radius %d\n"
			"    background-effect {\n"
			"      blur %s\n"
			"      xray false\n"
			"      noise %s\n"
			"      saturation %s\n"
			"    }\n"
			"  }\n"
			"}\n",
			cfg->chip_radius, blur_on ? "true" : "false",
			f_no, f_sa);
	}
	g_string_append_printf(out,
		"\nlayer-rule {\n"
		"  match namespace=\"^material-shell-"
		"(calendar|launcher|dock|panel)$\"\n"
		"  geometry-corner-radius 28\n"
		"  background-effect {\n"
		"    blur %s\n"
		"    xray false\n"
		"    noise %s\n"
		"    saturation %s\n"
		"  }\n"
		"  shadow {\n"
		"    on\n"
		"  }\n"
		"}\n"
		"\nlayer-rule {\n"
		"  match namespace=\"^(wallpaper|material-shell-wallpaper)$\"\n"
		"  place-within-backdrop true\n"
		"}\n",
		blur_on ? "true" : "false",
		f_no, f_sa);
}

static int render_all_to_ex(const char *base_dir, const struct ms_config *cfg,
			    const struct ms_palette *pal,
			    bool track_live_waybar)
{
	char path[MS_PATH_MAX];
	GString *buf;
	bool changed = false;
	int ret;

	if (!base_dir || !cfg || !pal)
		return -EINVAL;

	ms_bar_live_sync_static(cfg, false);
	buf = g_string_new(NULL);

	build_colors_css(buf, cfg, pal);
	ret = join_path(path, sizeof(path), base_dir, "waybar/colors.css");
	if (ret != 0)
		/* 路径拼接溢出，清理缓冲区后退出 */
		goto out_free;
	ret = write_text_if_changed(path, buf->str, NULL);
	if (ret != 0)
		/* 写入 colors.css 失败，退出 */
		goto out_free;

	/* style.css 内联完整色板，经原子 rename 单次无闪通知 Waybar */
	g_string_truncate(buf, 0);
	build_style_css(buf, cfg, pal);
	ret = join_path(path, sizeof(path), base_dir, "waybar/style.css");
	if (ret != 0)
		/* 路径拼接溢出，退出 */
		goto out_free;
	ret = write_text_if_changed(path, buf->str, NULL);
	if (ret != 0)
		/* 写入 style.css 失败，退出 */
		goto out_free;

	g_string_truncate(buf, 0);
	build_config_jsonc(buf, cfg);
	ret = join_path(path, sizeof(path), base_dir, "waybar/config.jsonc");
	if (ret != 0)
		/* 路径拼接溢出，退出 */
		goto out_free;
	if (track_live_waybar) {
		char *old_cfg = NULL;

		if (g_file_get_contents(path, &old_cfg, NULL, NULL)) {
			if (!strstr(old_cfg, "reload_style_on_change") ||
			    (ms_render_use_niri_modules(cfg) &&
			     (!strstr(old_cfg, "\"custom/clock\"") ||
			      !strstr(old_cfg, "\"custom/ws12\"") ||
			      strstr(old_cfg, "\"interval\": \"once\""))))
				waybar_watch_upgrade = true;
			g_free(old_cfg);
		}
	}
	ret = write_text_if_changed(path, buf->str, &changed);
	if (ret != 0)
		/* 写入 config.jsonc 失败，退出 */
		goto out_free;
	if (track_live_waybar && changed)
		waybar_cfg_dirty = true;

	ret = join_path(path, sizeof(path), base_dir, "waybar/google-logo.svg");
	if (ret != 0)
		/* 路径拼接溢出，退出 */
		goto out_free;
	ret = write_text_if_changed(path, google_logo_svg, NULL);
	if (ret != 0)
		/* 写入 google-logo.svg 失败，退出 */
		goto out_free;

	/* Waybar Dock 回退配置（按 MS_MOD_BOTTOM_DOCK 决定生成或移除） */
	ret = join_path(path, sizeof(path), base_dir, "waybar/dock.jsonc");
	if (ret != 0)
		/* 路径拼接溢出，退出 */
		goto out_free;
	if (cfg->module_flags & MS_MOD_BOTTOM_DOCK) {
		g_string_truncate(buf, 0);
		build_dock_jsonc(buf, cfg);
		ret = write_text_if_changed(path, buf->str, NULL);
		if (ret != 0)
			/* 写入 dock.jsonc 失败，退出 */
			goto out_free;
		g_string_truncate(buf, 0);
		build_dock_css(buf, cfg);
		ret = join_path(path, sizeof(path), base_dir,
				"waybar/dock.css");
		if (ret != 0)
			/* 路径拼接溢出，退出 */
			goto out_free;
		ret = write_text_if_changed(path, buf->str, NULL);
		if (ret != 0)
			/* 写入 dock.css 失败，退出 */
			goto out_free;
	} else {
		unlink(path);
	}

	g_string_truncate(buf, 0);
	build_niri_kdl(buf, cfg, pal);
	ret = join_path(path, sizeof(path), base_dir,
			"niri/material-shell.kdl");
	if (ret != 0)
		/* 路径拼接溢出，退出 */
		goto out_free;
	ret = write_text_if_changed(path, buf->str, &changed);
	if (ret != 0)
		/* 写入 material-shell.kdl 失败，退出 */
		goto out_free;
	if (changed)
		niri_kdl_dirty = true;

	g_string_truncate(buf, 0);
	build_mako_config(buf, cfg, pal);
	ret = join_path(path, sizeof(path), base_dir, "mako/config");
	if (ret != 0)
		/* 路径拼接溢出，退出 */
		goto out_free;
	ret = write_text_if_changed(path, buf->str, &changed);
	if (ret == 0 && changed)
		mako_cfg_dirty = true;

out_free:
	/* 释放用于拼装配置文本的 GString 缓冲区 */
	g_string_free(buf, TRUE);
	return ret;
}

int ms_render_all_to(const char *base_dir, const struct ms_config *cfg,
		     const struct ms_palette *pal)
{
	return render_all_to_ex(base_dir, cfg, pal, !ms_is_niri_session());
}

int ms_render_apply(const struct ms_config *cfg, const struct ms_palette *pal)
{
	char gen_dir[MS_PATH_MAX];
	int ret;

	ret = ms_render_generated_dir(gen_dir, sizeof(gen_dir));
	if (ret != 0)
		return ret;
	return ms_render_all_to(gen_dir, cfg, pal);
}

const char *ms_render_app_icon_svg(void)
{
	return (const char *)ms_app_icon_svg_bytes;
}

int ms_render_ensure_self_icon(void)
{
	const char *data_dir = g_get_user_data_dir();
	const char *svg = ms_render_app_icon_svg();
	char svg_path[MS_PATH_MAX];
	char desk_path[MS_PATH_MAX];
	char cache_png[MS_PATH_MAX];
	char bin_path[MS_PATH_MAX];
	bool svg_changed = false;
	bool sys_desk;
	int ret;

	ret = join_path(svg_path, sizeof(svg_path), data_dir,
			"icons/hicolor/scalable/apps/" MS_APP_ID ".svg");
	if (ret != 0)
		return ret;
	if (!file_matches_text(svg_path, svg)) {
		ret = write_text_file(svg_path, svg);
		if (ret != 0)
			return ret;
		svg_changed = true;
	}

	if (svg_changed &&
	    join_path(cache_png, sizeof(cache_png), data_dir,
		      "icons/" MS_APP_NAME "/" MS_APP_ID ".png") == 0)
		unlink(cache_png);

	ret = join_path(desk_path, sizeof(desk_path), data_dir,
			"applications/" MS_APP_ID ".desktop");
	if (ret != 0)
		return ret;
	sys_desk = g_file_test("/usr/share/applications/" MS_APP_ID ".desktop",
			       G_FILE_TEST_IS_REGULAR) ||
		   g_file_test("/usr/local/share/applications/"
			       MS_APP_ID ".desktop", G_FILE_TEST_IS_REGULAR);
	if (g_file_test(desk_path, G_FILE_TEST_IS_REGULAR) || sys_desk)
		return 0;

	resolve_self_binary(bin_path, sizeof(bin_path));
	{
		GString *d = g_string_new(NULL);

		g_string_append_printf(d,
			"[Desktop Entry]\n"
			"Name=Material Shell\n"
			"GenericName=Waybar & Niri Material 3 Settings\n"
			"Comment=Configure Android 17 / Material 3 "
			"Waybar & Niri theme\n"
			"Exec=%s\n"
			"Icon=%s\n"
			"Terminal=false\n"
			"Type=Application\n"
			"Categories=Settings;DesktopSettings;GTK;\n"
			"Keywords=waybar;niri;material;android;theme;\n"
			"StartupNotify=true\n"
			"StartupWMClass=%s\n",
			bin_path, MS_APP_ID, MS_APP_ID);
		ret = write_text_file(desk_path, d->str);
		g_string_free(d, TRUE);
	}
	return ret;
}

static bool find_bundled_asset(const char *rel, char *out, size_t cap)
{
	char exe[MS_PATH_MAX];
	char *exe_dir;
	char *cand[5];
	int n = 0;
	int i;
	bool found = false;

	if (!rel || !out || cap == 0)
		return false;
	out[0] = '\0';
	resolve_self_binary(exe, sizeof(exe));
	exe_dir = g_path_get_dirname(exe);
	if (exe_dir && exe_dir[0] == '/') {
		cand[n++] = g_build_filename(exe_dir, "..", "share",
					     "gamut", rel, NULL);
		cand[n++] = g_build_filename(exe_dir, "data", rel, NULL);
		cand[n++] = g_build_filename(exe_dir, "..", "data",
					     rel, NULL);
	}
	cand[n++] = g_build_filename("/usr/local/share/gamut", rel, NULL);
	cand[n++] = g_build_filename("/usr/share/gamut", rel, NULL);

	for (i = 0; i < n; ++i) {
		if (!found && g_file_test(cand[i], G_FILE_TEST_IS_REGULAR)) {
			if (snprintf(out, cap, "%s", cand[i]) < (int)cap)
				found = true;
		}
		g_free(cand[i]);
	}
	g_free(exe_dir);
	return found;
}

static int copy_file_if_missing(const char *src, const char *dst)
{
	char tmp[MS_PATH_MAX];
	char *dir;
	FILE *in = NULL;
	FILE *out = NULL;
	unsigned char *buf = NULL;
	size_t n;
	int ret = 0;

	if (!src || !dst)
		return -EINVAL;
	if (g_file_test(dst, G_FILE_TEST_IS_REGULAR))
		return 0;
	if (!g_file_test(src, G_FILE_TEST_IS_REGULAR))
		return -ENOENT;
	dir = g_path_get_dirname(dst);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	g_free(dir);
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", dst) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;

	buf = g_malloc(32768);
	in = fopen(src, "rb");
	if (!in) {
		ret = -errno;
		/* 打开内置资源源文件失败，释放缓冲退出 */
		goto out_clean;
	}
	out = fopen(tmp, "wb");
	if (!out) {
		ret = -errno;
		/* 创建目标临时文件失败，关闭输入流退出 */
		goto out_clean;
	}
	while ((n = fread(buf, 1, 32768, in)) > 0) {
		if (fwrite(buf, 1, n, out) != n) {
			ret = -EIO;
			/* 写入临时文件不完整，清理残留后退出 */
			goto out_clean;
		}
	}
	if (ferror(in)) {
		ret = -EIO;
		/* 读取源文件过程发生 I/O 错误，清理退出 */
		goto out_clean;
	}
	if (fclose(out) != 0) {
		out = NULL;
		ret = -EIO;
		/* 刷盘关闭目标临时文件失败，删除半成品退出 */
		goto out_clean;
	}
	out = NULL;
	if (rename(tmp, dst) != 0)
		ret = -errno;

out_clean:
	if (in)
		fclose(in);
	if (out)
		fclose(out);
	if (ret != 0)
		unlink(tmp);
	g_free(buf);
	return ret;
}

int ms_render_ensure_default_wallpaper(char *out, size_t cap)
{
	const char *home = g_get_home_dir();
	char src[MS_PATH_MAX];
	char dst[MS_PATH_MAX];
	int ret;

	if (!home || home[0] == '\0')
		return -ENOENT;
	ret = join_path(dst, sizeof(dst), home,
			"Pictures/Wallpapers/default.png");
	if (ret != 0)
		return ret;
	if (!g_file_test(dst, G_FILE_TEST_IS_REGULAR)) {
		if (!find_bundled_asset("wallpapers/default.png",
					src, sizeof(src)))
			return -ENOENT;
		ret = copy_file_if_missing(src, dst);
		if (ret != 0)
			return ret;
	}
	if (out && cap > 0) {
		if (snprintf(out, cap, "%s", dst) >= (int)cap)
			return -ENAMETOOLONG;
	}
	return 0;
}

static void ensure_default_kitty_config(const char *xdg_cfg)
{
	static const char *const files[2] = {
		"kitty/kitty.conf",
		"kitty/theme.conf",
	};
	char src[MS_PATH_MAX];
	char dst[MS_PATH_MAX];
	size_t i;

	for (i = 0; i < G_N_ELEMENTS(files); ++i) {
		if (!find_bundled_asset(files[i], src, sizeof(src)))
			continue;
		if (join_path(dst, sizeof(dst), xdg_cfg, files[i]) == 0)
			copy_file_if_missing(src, dst);
	}
}

/*
 * ms_render_deploy_user - 将最新配置部署到 ~/.config/{waybar,niri,mako,kitty}
 *
 * 写入 ~/.config/waybar 时始终强制启用原生 Niri 工作区模块；若用户尚未建立
 * ~/.config/niri/config.kdl，则自动生成完整开箱模板并写入默认快捷键表，
 * 已存在时绝不覆写用户主配置，仅靠末尾 include "material-shell.kdl" 生效。
 */
int ms_render_deploy_user(const struct ms_config *cfg,
			  const struct ms_palette *pal)
{
	const char *xdg_cfg = g_get_user_config_dir();
	char niri_cfg[MS_PATH_MAX];
	struct ms_config niri_copy;
	GString *starter;
	int ret;

	if (!cfg || !pal)
		return -EINVAL;

	ms_render_ensure_self_icon();
	ensure_default_kitty_config(xdg_cfg);
	ms_render_ensure_default_wallpaper(NULL, 0);

	/* 部署到 ~/.config/waybar 始终面向真实 Niri，强制启用无闪实时模块 */
	niri_copy = *cfg;
	niri_copy.ws_mode = MS_WS_NIRI;

	ret = render_all_to_ex(xdg_cfg, &niri_copy, pal, true);
	if (ret != 0)
		return ret;
	/* 同步系统全局浅色/深色（GNOME Portal / GTK3&4 / KDE） */
	ms_sys_apply_color_scheme(pal, false);

	ret = join_path(niri_cfg, sizeof(niri_cfg), xdg_cfg, "niri/config.kdl");
	if (ret != 0)
		return ret;
	if (g_file_test(niri_cfg, G_FILE_TEST_IS_REGULAR))
		return 0;

	/* 若用户尚无 ~/.config/niri/config.kdl，生成完整开箱配置与默认快捷键 */
	starter = g_string_new(NULL);
	g_string_append(starter,
		"// Niri 26.04+ config generated by material-shell\n"
		"// 动态配色与系统设置由 material-shell.kdl 实时覆盖，"
		"快捷键在下方 binds\n\n"
		"input {\n"
		"    keyboard {\n"
		"        xkb { }\n"
		"        repeat-delay 120\n"
		"        numlock\n"
		"    }\n"
		"    touchpad {\n"
		"        tap\n"
		"        natural-scroll\n"
		"    }\n"
		"}\n\n"
		"layout {\n"
		"    gaps 16\n"
		"    center-focused-column \"never\"\n"
		"    background-color \"transparent\"\n"
		"    default-column-width { proportion 0.5; }\n"
		"    border { off; }\n"
		"}\n\n"
		"workspace \"1\"\n"
		"workspace \"2\"\n"
		"workspace \"3\"\n\n"
		"spawn-at-startup \"waybar\"\n");
	{
		char bin_path[MS_PATH_MAX];

		resolve_self_binary(bin_path, sizeof(bin_path));
		if (cfg->wallpaper[0] != '\0')
			g_string_append_printf(starter,
				"spawn-at-startup \"swaybg\" \"-m\" \"fill\" "
				"\"-i\" \"%s\"\n",
				cfg->wallpaper);
		g_string_append_printf(starter,
			"spawn-at-startup \"%s\" \"--shell-daemon\"\n",
			bin_path);
	}
	g_string_append(starter,
		"\nprefer-no-csd\n\n"
		"hotkey-overlay {\n"
		"    skip-at-startup\n"
		"    hide-not-bound\n"
		"}\n\n"
		"screenshot-path "
		"\"~/Pictures/Screenshots/shot-%Y%m%d-%H%M%S.png\"\n\n"
		"window-rule {\n"
		"    geometry-corner-radius 16\n"
		"    clip-to-geometry true\n"
		"    draw-border-with-background false\n"
		"}\n\n"
		"include \"material-shell.kdl\"\n");

	ret = write_text_file(niri_cfg, starter->str);
	g_string_free(starter, TRUE);
	if (ret == 0) {
		struct ms_keybind_list kbs;

		ms_keybind_list_init(&kbs);
		if (ms_keybinds_load_defaults(&kbs) == 0)
			ms_keybinds_save_kdl(niri_cfg, &kbs, false);
		ms_keybind_list_destroy(&kbs);
	}
	return ret;
}

/* ---------- 5. 托管预览 Waybar 进程控制 ---------- */

static int named_pidfile(const char *fname, char *buf, size_t cap)
{
	char *dir = g_build_filename(g_get_user_cache_dir(), MS_APP_NAME, NULL);
	int ret;

	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	ret = join_path(buf, cap, dir, fname);
	g_free(dir);
	return ret;
}

static bool pid_is_waybar(pid_t pid)
{
	char proc_path[64];
	char *comm = NULL;
	char *stat_txt = NULL;
	bool ok = false;

	if (pid <= 1)
		return false;
	/* 非阻塞回收可能已退出的直接子进程，防止僵尸态误判 */
	waitpid(pid, NULL, WNOHANG);
	if (kill(pid, 0) != 0)
		return false;
	snprintf(proc_path, sizeof(proc_path), "/proc/%d/comm", (int)pid);
	if (!g_file_get_contents(proc_path, &comm, NULL, NULL))
		return false;
	g_strstrip(comm);
	if (strcmp(comm, "waybar") == 0 ||
	    strcmp(comm, "gamut") == 0 ||
	    strcmp(comm, MS_APP_NAME) == 0) {
		snprintf(proc_path, sizeof(proc_path),
			 "/proc/%d/stat", (int)pid);
		if (g_file_get_contents(proc_path, &stat_txt, NULL, NULL)) {
			char *rp = strrchr(stat_txt, ')');

			if (rp && rp[1] == ' ' && rp[2] != 'Z')
				ok = true;
			g_free(stat_txt);
		}
	}
	g_free(comm);
	return ok;
}

static pid_t read_named_pid(const char *fname)
{
	char path[MS_PATH_MAX];
	char *content = NULL;
	long val;

	if (named_pidfile(fname, path, sizeof(path)) != 0)
		return -1;
	if (!g_file_get_contents(path, &content, NULL, NULL))
		return -1;
	val = strtol(content, NULL, 10);
	g_free(content);
	if (val <= 1 || !pid_is_waybar((pid_t)val))
		return -1;
	return (pid_t)val;
}

static void stop_named_bar(const char *fname)
{
	char path[MS_PATH_MAX];
	pid_t pid = read_named_pid(fname);
	int i;

	if (pid > 1) {
		kill(pid, SIGTERM);
		for (i = 0; i < 20; ++i) {
			if (!pid_is_waybar(pid))
				break;
			g_usleep(25000);
		}
	}
	if (named_pidfile(fname, path, sizeof(path)) == 0)
		unlink(path);
}

static void detach_child_session(gpointer user_data)
{
	(void)user_data;
	(void)setsid();
}

static int spawn_waybar_pair(const char *waybar_bin, const char *cfg_path,
			     const char *css_path, const char *pid_name)
{
	char pid_path[MS_PATH_MAX];
	char pid_buf[32];
	char *argv[6];
	GPid child = 0;
	GError *err = NULL;

	argv[0] = (char *)waybar_bin;
	argv[1] = (char *)"-c";
	argv[2] = (char *)cfg_path;
	argv[3] = (char *)"-s";
	argv[4] = (char *)css_path;
	argv[5] = NULL;

	if (!g_spawn_async(NULL, argv, NULL,
			   G_SPAWN_STDOUT_TO_DEV_NULL |
			   G_SPAWN_STDERR_TO_DEV_NULL,
			   detach_child_session, NULL, &child, &err)) {
		g_clear_error(&err);
		return -EIO;
	}
	if (child > 1 &&
	    named_pidfile(pid_name, pid_path, sizeof(pid_path)) == 0) {
		snprintf(pid_buf, sizeof(pid_buf), "%d\n", (int)child);
		write_text_file(pid_path, pid_buf);
	}
	return 0;
}

static bool is_numeric_name(const char *s)
{
	if (!s || s[0] == '\0')
		return false;
	for (; *s; ++s) {
		if (*s < '0' || *s > '9')
			return false;
	}
	return true;
}

static bool pid_owned_by_me(pid_t pid)
{
	char proc_path[64];
	struct stat st;

	snprintf(proc_path, sizeof(proc_path), "/proc/%d", (int)pid);
	if (stat(proc_path, &st) != 0)
		return false;
	return st.st_uid == getuid();
}

static bool proc_env_has_pair(pid_t pid, const char *pair)
{
	char proc_path[64];
	char *buf = NULL;
	gsize len = 0;
	gsize pos = 0;
	bool found = false;

	snprintf(proc_path, sizeof(proc_path), "/proc/%d/environ", (int)pid);
	if (!g_file_get_contents(proc_path, &buf, &len, NULL))
		return false;
	while (pos < len) {
		const char *entry = buf + pos;
		size_t slen = strnlen(entry, (size_t)(len - pos));

		if (strcmp(entry, pair) == 0) {
			found = true;
			break;
		}
		pos += slen + 1;
	}
	g_free(buf);
	return found;
}

static bool proc_cmdline_has_substr(pid_t pid, const char *needle)
{
	char proc_path[64];
	char *buf = NULL;
	gsize len = 0;
	gsize pos = 0;
	bool found = false;

	snprintf(proc_path, sizeof(proc_path), "/proc/%d/cmdline", (int)pid);
	if (!g_file_get_contents(proc_path, &buf, &len, NULL))
		return false;
	while (pos < len) {
		const char *arg = buf + pos;
		size_t slen = strnlen(arg, (size_t)(len - pos));

		if (strstr(arg, needle) != NULL) {
			found = true;
			break;
		}
		pos += slen + 1;
	}
	g_free(buf);
	return found;
}

static bool proc_is_shell_overlay(pid_t pid)
{
	char proc_path[64];
	char *buf = NULL;
	gsize len = 0;
	gsize pos = 0;
	bool is_ms = false;
	bool is_ov = false;

	snprintf(proc_path, sizeof(proc_path), "/proc/%d/cmdline", (int)pid);
	if (!g_file_get_contents(proc_path, &buf, &len, NULL) || len == 0) {
		g_free(buf);
		return false;
	}
	while (pos < len) {
		const char *arg = buf + pos;
		size_t slen = strnlen(arg, (size_t)(len - pos));

		if (pos == 0) {
			const char *base = strrchr(arg, '/');

			base = base ? base + 1 : arg;
			is_ms = strcmp(base, "gamut") == 0 ||
				strcmp(base, MS_APP_NAME) == 0;
			if (!is_ms)
				break;
		} else if (strcmp(arg, "--dock") == 0 ||
			   strcmp(arg, "--launcher") == 0 ||
			   strcmp(arg, "--launcher-daemon") == 0 ||
			   strcmp(arg, "--calendar") == 0 ||
			   strcmp(arg, "--shell-daemon") == 0) {
			is_ov = true;
			break;
		}
		pos += slen + 1;
	}
	g_free(buf);
	return is_ms && is_ov;
}

static bool pid_is_live_comm(pid_t pid, const char *expected)
{
	char proc_path[64];
	char *comm = NULL;
	char *stat_txt = NULL;
	bool ok = false;

	if (pid <= 1)
		return false;
	if (kill(pid, 0) != 0)
		return false;
	snprintf(proc_path, sizeof(proc_path), "/proc/%d/comm", (int)pid);
	if (!g_file_get_contents(proc_path, &comm, NULL, NULL))
		return false;
	g_strstrip(comm);
	if (strcmp(comm, expected) == 0) {
		snprintf(proc_path, sizeof(proc_path),
			 "/proc/%d/stat", (int)pid);
		if (g_file_get_contents(proc_path, &stat_txt, NULL, NULL)) {
			char *rp = strrchr(stat_txt, ')');

			if (rp && rp[1] == ' ' && rp[2] != 'Z')
				ok = true;
			g_free(stat_txt);
		}
	}
	g_free(comm);
	return ok;
}

/* 查找当前 Niri 会话内由 Niri 直接拉起的原生顶部 Waybar 进程 */
static pid_t find_session_waybar_pid(void)
{
	const char *sock = g_getenv("NIRI_SOCKET");
	char *pair;
	GDir *d;
	const char *name;
	pid_t found = -1;

	if (!sock || sock[0] == '\0')
		return -1;
	d = g_dir_open("/proc", 0, NULL);
	if (!d)
		return -1;
	pair = g_strdup_printf("NIRI_SOCKET=%s", sock);
	while ((name = g_dir_read_name(d)) != NULL) {
		pid_t pid;

		if (!is_numeric_name(name))
			continue;
		pid = (pid_t)strtol(name, NULL, 10);
		if (pid <= 1 || !pid_owned_by_me(pid))
			continue;
		if (!pid_is_live_comm(pid, "waybar"))
			continue;
		if (!proc_env_has_pair(pid, pair))
			continue;
		if (proc_cmdline_has_substr(pid, "dock.jsonc"))
			continue;
		found = pid;
		break;
	}
	g_free(pair);
	g_dir_close(d);
	return found;
}

static bool has_session_dock_running(void)
{
	const char *sock = g_getenv("NIRI_SOCKET");
	char *pair = NULL;
	GDir *d;
	const char *name;
	bool found = false;

	if (ms_shell_daemon_is_running())
		return true;
	d = g_dir_open("/proc", 0, NULL);
	if (!d)
		return false;
	if (sock && sock[0] != '\0')
		pair = g_strdup_printf("NIRI_SOCKET=%s", sock);
	while ((name = g_dir_read_name(d)) != NULL) {
		pid_t pid;

		if (!is_numeric_name(name))
			continue;
		pid = (pid_t)strtol(name, NULL, 10);
		if (pid <= 1 || !pid_owned_by_me(pid))
			continue;
		if (!proc_cmdline_has_substr(pid, "--dock") &&
		    !proc_cmdline_has_substr(pid, "--shell-daemon"))
			continue;
		if (!proc_is_shell_overlay(pid))
			continue;
		if (pair && !proc_env_has_pair(pid, pair))
			continue;
		found = true;
		break;
	}
	g_free(pair);
	g_dir_close(d);
	return found;
}

/* 向所有运行中的任务栏、启动器与日历浮层发 SIGUSR2 同步主题 */
static void signal_shell_overlays_usr2(void)
{
	bool ipc_ok = ms_shell_ipc_send("reload");
	GDir *d = g_dir_open("/proc", 0, NULL);
	const char *name;
	pid_t self = getpid();

	if (!d)
		return;
	while ((name = g_dir_read_name(d)) != NULL) {
		pid_t pid;

		if (!is_numeric_name(name))
			continue;
		pid = (pid_t)strtol(name, NULL, 10);
		if (pid <= 1 || pid == self || !pid_owned_by_me(pid))
			continue;
		if (ipc_ok && proc_cmdline_has_substr(pid, "--shell-daemon"))
			continue;
		if (proc_is_shell_overlay(pid))
			kill(pid, SIGUSR2);
	}
	g_dir_close(d);
}

static void reload_mako_config(void)
{
	char *bin = g_find_program_in_path("makoctl");
	char *argv[3];

	if (!bin)
		return;
	argv[0] = bin;
	argv[1] = (char *)"reload";
	argv[2] = NULL;
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
	g_free(bin);
}

static void reload_niri_config(void)
{
	char *bin;
	char *argv[5];

	if (!ms_is_niri_session())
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

static void spawn_dock_proc(bool record_pid)
{
	char bin_path[MS_PATH_MAX];
	char pid_path[MS_PATH_MAX];
	char pid_buf[32];
	char *dargv[3];
	GPid dpid = 0;

	resolve_self_binary(bin_path, sizeof(bin_path));
	dargv[0] = bin_path;
	/* Niri 原生会话下直接托管完整壳层守护（含 bar_live 与 Dock） */
	dargv[1] = (char *)(record_pid ? "--dock" : "--shell-daemon");
	dargv[2] = NULL;
	if (!g_spawn_async(NULL, dargv, NULL,
			   G_SPAWN_STDOUT_TO_DEV_NULL |
			   G_SPAWN_STDERR_TO_DEV_NULL,
			   detach_child_session, NULL, &dpid, NULL))
		return;
	if (record_pid && dpid > 1 &&
	    named_pidfile("dock.pid", pid_path, sizeof(pid_path)) == 0) {
		snprintf(pid_buf, sizeof(pid_buf), "%d\n", (int)dpid);
		write_text_file(pid_path, pid_buf);
	}
}

static bool spawn_via_niri(const char *cmd)
{
	char *niri_bin;
	char *argv[7];
	int status = 0;
	bool ok = false;

	if (!ms_is_niri_session() || !cmd || cmd[0] == '\0')
		return false;
	niri_bin = g_find_program_in_path("niri");
	if (!niri_bin)
		return false;
	argv[0] = niri_bin;
	argv[1] = (char *)"msg";
	argv[2] = (char *)"action";
	argv[3] = (char *)"spawn";
	argv[4] = (char *)"--";
	argv[5] = (char *)cmd;
	argv[6] = NULL;
	if (g_spawn_sync(NULL, argv, NULL,
			 G_SPAWN_STDOUT_TO_DEV_NULL |
			 G_SPAWN_STDERR_TO_DEV_NULL,
			 NULL, NULL, NULL, NULL, &status, NULL) &&
	    status == 0)
		ok = true;
	g_free(niri_bin);
	return ok;
}

static int restart_niri_waybar(pid_t old_pid)
{
	char *waybar_bin = g_find_program_in_path("waybar");
	char *argv[2];
	int i;

	if (!waybar_bin)
		return -ENOENT;
	if (old_pid > 1) {
		kill(old_pid, SIGTERM);
		for (i = 0; i < 20; ++i) {
			if (!pid_is_live_comm(old_pid, "waybar"))
				break;
			g_usleep(25000);
		}
	}
	/* 优先经 Niri 托管拉起 Waybar，避免终端/脚本退出时 SIGHUP 误杀顶栏 */
	if (!spawn_via_niri(waybar_bin)) {
		argv[0] = waybar_bin;
		argv[1] = NULL;
		if (!g_spawn_async(NULL, argv, NULL,
				   G_SPAWN_STDOUT_TO_DEV_NULL |
				   G_SPAWN_STDERR_TO_DEV_NULL,
				   detach_child_session, NULL, NULL, NULL)) {
			g_free(waybar_bin);
			return -EIO;
		}
	}
	g_free(waybar_bin);
	/* 等待新 Waybar 完成实时信号处理器注册后再补发全量槽位信号 */
	for (i = 0; i < 30; ++i) {
		g_usleep(50000);
		if (ms_bar_live_waybar_ready())
			break;
	}
	ms_bar_live_resync_signals();
	return 0;
}

bool ms_bar_is_running(void)
{
	return read_named_pid("waybar.pid") > 1 ||
	       find_session_waybar_pid() > 1;
}

int ms_bar_stop(void)
{
	stop_named_bar("waybar.pid");
	stop_named_bar("dock.pid");
	return 0;
}

int ms_bar_launch(void)
{
	char gen_dir[MS_PATH_MAX];
	char cfg_path[MS_PATH_MAX];
	char css_path[MS_PATH_MAX];
	char dock_cfg[MS_PATH_MAX];
	char *waybar_bin;
	int ret;

	/* Niri 会话下直接重启原生顶栏并确保任务栏存活，避免双顶栏重叠 */
	if (ms_is_niri_session() && read_named_pid("waybar.pid") <= 1) {
		pid_t niri_wb = find_session_waybar_pid();

		ret = restart_niri_waybar(niri_wb);
		if (ret == 0 &&
		    ms_render_generated_dir(gen_dir, sizeof(gen_dir)) == 0 &&
		    join_path(dock_cfg, sizeof(dock_cfg), gen_dir,
			      "waybar/dock.jsonc") == 0 &&
		    g_file_test(dock_cfg, G_FILE_TEST_IS_REGULAR) &&
		    !has_session_dock_running())
			spawn_dock_proc(false);
		reload_niri_config();
		reload_mako_config();
		signal_shell_overlays_usr2();
		return ret;
	}

	waybar_bin = g_find_program_in_path("waybar");
	if (!waybar_bin)
		return -ENOENT;

	ms_bar_stop();

	ret = ms_render_generated_dir(gen_dir, sizeof(gen_dir));
	if (ret != 0)
		/* 无法获取生成目录，释放程序路径 */
		goto out_free_bin;
	ret = join_path(cfg_path, sizeof(cfg_path), gen_dir,
			"waybar/config.jsonc");
	if (ret != 0)
		/* 配置路径溢出，退出 */
		goto out_free_bin;
	ret = join_path(css_path, sizeof(css_path), gen_dir,
			"waybar/style.css");
	if (ret != 0)
		/* 样式路径溢出，退出 */
		goto out_free_bin;
	if (!g_file_test(cfg_path, G_FILE_TEST_IS_REGULAR)) {
		ret = -ENOENT;
		/* 尚未生成 Waybar 配置文件 */
		goto out_free_bin;
	}

	ret = spawn_waybar_pair(waybar_bin, cfg_path, css_path, "waybar.pid");
	if (ret != 0)
		/* 启动顶部 Waybar 失败 */
		goto out_free_bin;

	if (join_path(dock_cfg, sizeof(dock_cfg), gen_dir,
		      "waybar/dock.jsonc") == 0 &&
	    g_file_test(dock_cfg, G_FILE_TEST_IS_REGULAR))
		spawn_dock_proc(true);

out_free_bin:
	/* 释放查找到的 waybar 可执行文件路径 */
	g_free(waybar_bin);
	return ret;
}

/*
 * ms_bar_reload - 统一触发壳层浮层、Gamma、Niri、Mako 与 Waybar 无闪热重载
 *
 * 仅配色/CSS/形态变更（need_restart=false）时绝不向 Waybar 发送 SIGUSR2，
 * 由 config.jsonc 的 reload_style_on_change=true 监听原地 CSS 写入实现
 * 零闪烁原地重绘；仅在模块增删/高度/边距等结构变动时才以 SIGUSR2 快速
 * 重载 config.jsonc，避免 SIGTERM 冷重启导致的顶栏短暂消失。
 */
int ms_bar_reload(bool need_restart)
{
	pid_t top_pid = read_named_pid("waybar.pid");
	pid_t dock_pid = read_named_pid("dock.pid");
	bool upgrade_watch = waybar_watch_upgrade;
	bool cfg_dirty = waybar_cfg_dirty;

	waybar_watch_upgrade = false;
	waybar_cfg_dirty = false;

	/* 通知常驻守护（含 bar_live、Dock、浮层、Gamma）与静态芯片 */
	signal_shell_overlays_usr2();
	ms_sys_signal_gamma_daemon();
	ms_bar_live_signal_waybar(MS_BAR_SIG_STATIC);

	if (top_pid > 1) {
		if (upgrade_watch)
			return ms_bar_launch();
		if (need_restart && cfg_dirty) {
			if (kill(top_pid, SIGUSR2) != 0)
				return ms_bar_launch();
			return 0;
		}
		if (dock_pid > 1)
			kill(dock_pid, SIGUSR2);
		return 0;
	}

	if (ms_is_niri_session()) {
		pid_t niri_wb = find_session_waybar_pid();

		if (niri_kdl_dirty) {
			reload_niri_config();
			niri_kdl_dirty = false;
		}
		if (mako_cfg_dirty) {
			reload_mako_config();
			mako_cfg_dirty = false;
		}
		if (niri_wb <= 1)
			return 0;
		if (upgrade_watch)
			return restart_niri_waybar(niri_wb);
		if (need_restart && cfg_dirty && kill(niri_wb, SIGUSR2) != 0)
			return restart_niri_waybar(niri_wb);
	}
	return 0;
}

/* ---------- 6. 直接更换桌面壁纸（Plasma / Niri swaybg） ---------- */

static int cache_file_path(const char *name, char *buf, size_t cap)
{
	char *dir = g_build_filename(g_get_user_cache_dir(), MS_APP_NAME, NULL);
	int ret;

	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	ret = join_path(buf, cap, dir, name);
	g_free(dir);
	return ret;
}

static void stop_managed_swaybg(void)
{
	char pfile[MS_PATH_MAX];
	char proc_path[64];
	char *txt = NULL;
	char *comm = NULL;
	long val;

	if (cache_file_path("swaybg.pid", pfile, sizeof(pfile)) != 0)
		return;
	if (!g_file_get_contents(pfile, &txt, NULL, NULL))
		return;
	val = strtol(txt, NULL, 10);
	g_free(txt);
	if (val > 1) {
		snprintf(proc_path, sizeof(proc_path),
			 "/proc/%ld/comm", val);
		if (g_file_get_contents(proc_path, &comm, NULL, NULL)) {
			g_strstrip(comm);
			if (strcmp(comm, "swaybg") == 0)
				kill((pid_t)val, SIGTERM);
			g_free(comm);
		}
	}
	unlink(pfile);
}

static void stop_active_wall_fade(void)
{
	char pfile[MS_PATH_MAX];
	char *txt = NULL;
	long val;

	if (cache_file_path("wall-fade.pid", pfile, sizeof(pfile)) != 0)
		return;
	if (!g_file_get_contents(pfile, &txt, NULL, NULL))
		return;
	val = strtol(txt, NULL, 10);
	g_free(txt);
	if (val > 1 && pid_is_live_comm((pid_t)val, "gamut"))
		kill((pid_t)val, SIGTERM);
	unlink(pfile);
}

static bool probe_running_swaybg_path(char *buf, size_t cap)
{
	char pfile[MS_PATH_MAX];
	char cpath[64];
	char *txt = NULL;
	char *cmd = NULL;
	gsize len = 0;
	gsize pos = 0;
	long pid;
	bool next_i = false;
	bool found = false;

	if (cache_file_path("swaybg.pid", pfile, sizeof(pfile)) != 0 ||
	    !g_file_get_contents(pfile, &txt, NULL, NULL))
		return false;
	pid = strtol(txt, NULL, 10);
	g_free(txt);
	if (pid <= 1)
		return false;
	snprintf(cpath, sizeof(cpath), "/proc/%ld/cmdline", pid);
	if (!g_file_get_contents(cpath, &cmd, &len, NULL) || len == 0) {
		g_free(cmd);
		return false;
	}
	while (pos < len) {
		const char *tok = cmd + pos;
		size_t slen = strnlen(tok, (size_t)(len - pos));

		if (next_i && g_file_test(tok, G_FILE_TEST_IS_REGULAR)) {
			snprintf(buf, cap, "%s", tok);
			found = true;
			break;
		}
		next_i = strcmp(tok, "-i") == 0;
		pos += slen + 1;
	}
	g_free(cmd);
	return found;
}

static bool read_last_wallpaper_path(char *buf, size_t cap)
{
	char lfile[MS_PATH_MAX];
	char *txt = NULL;

	if (!buf || cap == 0)
		return false;
	buf[0] = '\0';
	if (cache_file_path("last-wallpaper.txt", lfile, sizeof(lfile)) == 0 &&
	    g_file_get_contents(lfile, &txt, NULL, NULL)) {
		g_strstrip(txt);
		if (txt[0] != '\0' &&
		    g_file_test(txt, G_FILE_TEST_IS_REGULAR)) {
			snprintf(buf, cap, "%s", txt);
			g_free(txt);
			return true;
		}
		g_free(txt);
	}
	return probe_running_swaybg_path(buf, cap);
}

static void (*g_wall_trans_hook)(const char *path, void *ud);
static void *g_wall_trans_ud;

void ms_wallpaper_set_transition_hook(void (*fn)(const char *path, void *ud),
				      void *ud)
{
	g_wall_trans_hook = fn;
	g_wall_trans_ud = ud;
}

static void save_last_wallpaper_path(const char *path)
{
	char lfile[MS_PATH_MAX];

	if (!path || path[0] == '\0')
		return;
	if (cache_file_path("last-wallpaper.txt", lfile, sizeof(lfile)) == 0)
		write_text_file(lfile, path);
}

int ms_wallpaper_apply_swaybg_now(const char *path)
{
	char *bin;
	char pfile[MS_PATH_MAX];
	char pid_buf[32];
	char *argv[6];
	GPid child = 0;
	GError *err = NULL;

	if (!path || path[0] == '\0')
		return -EINVAL;
	bin = g_find_program_in_path("swaybg");
	if (!bin)
		return -ENOENT;
	ms_wall_daemon_stop();
	stop_managed_swaybg();
	ms_wall_stop_session_swaybg();
	argv[0] = bin;
	argv[1] = (char *)"-m";
	argv[2] = (char *)"fill";
	argv[3] = (char *)"-i";
	argv[4] = (char *)path;
	argv[5] = NULL;

	if (!g_spawn_async(NULL, argv, NULL,
			   G_SPAWN_STDOUT_TO_DEV_NULL |
			   G_SPAWN_STDERR_TO_DEV_NULL,
			   detach_child_session, NULL, &child, &err)) {
		g_clear_error(&err);
		g_free(bin);
		return -EIO;
	}
	if (child > 1 &&
	    cache_file_path("swaybg.pid", pfile, sizeof(pfile)) == 0) {
		snprintf(pid_buf, sizeof(pid_buf), "%d\n", (int)child);
		write_text_file(pfile, pid_buf);
	}
	save_last_wallpaper_path(path);
	g_free(bin);
	return 0;
}

static int apply_wall_swaybg(const char *path)
{
	char prev[MS_PATH_MAX] = "";
	char ipc_cmd[MS_PATH_MAX + 16];
	char bin_path[MS_PATH_MAX];
	char *swaybg_bin = g_find_program_in_path("swaybg");
	char *argv[5];
	const char *wdisp = g_getenv("WAYLAND_DISPLAY");
	GError *err = NULL;

	if (!swaybg_bin)
		return -ENOENT;
	g_free(swaybg_bin);

	/* 存在不同的上一张壁纸时优先走常驻守护零延迟圆形扩张过渡 */
	if (wdisp && wdisp[0] != '\0' &&
	    read_last_wallpaper_path(prev, sizeof(prev)) &&
	    strcmp(prev, path) != 0) {
		stop_active_wall_fade();
		save_last_wallpaper_path(path);
		if (g_wall_trans_hook) {
			g_wall_trans_hook(path, g_wall_trans_ud);
			return 0;
		}
		if (snprintf(ipc_cmd, sizeof(ipc_cmd), "wallfade:%s", path) <
		    (int)sizeof(ipc_cmd) &&
		    ms_shell_ipc_send(ipc_cmd))
			return 0;
		resolve_self_binary(bin_path, sizeof(bin_path));
		argv[0] = bin_path;
		argv[1] = (char *)"--wall-fade";
		argv[2] = prev;
		argv[3] = (char *)path;
		argv[4] = NULL;
		if (g_spawn_async(NULL, argv, NULL,
				  G_SPAWN_STDOUT_TO_DEV_NULL |
				  G_SPAWN_STDERR_TO_DEV_NULL,
				  NULL, NULL, NULL, &err))
			return 0;
		g_clear_error(&err);
	}
	return ms_wallpaper_apply_swaybg_now(path);
}

static int apply_wall_plasma(const char *path)
{
	char *bin = g_find_program_in_path("plasma-apply-wallpaperimage");
	char *argv[3];
	GError *err = NULL;

	if (!bin)
		return -ENOENT;
	ms_wall_daemon_stop();
	argv[0] = bin;
	argv[1] = (char *)path;
	argv[2] = NULL;
	if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_DEFAULT,
			   NULL, NULL, NULL, &err)) {
		g_clear_error(&err);
		g_free(bin);
		return -EIO;
	}
	g_free(bin);
	return 0;
}

int ms_wallpaper_apply_desktop(const char *path)
{
	const char *niri_sock;

	if (!path || path[0] == '\0')
		return -EINVAL;
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return -ENOENT;
	niri_sock = g_getenv("NIRI_SOCKET");
	if (niri_sock && niri_sock[0] != '\0')
		return apply_wall_swaybg(path);
	return apply_wall_plasma(path);
}
