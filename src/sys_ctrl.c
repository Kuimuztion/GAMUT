/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "wlr-gamma-control-unstable-v1-client-protocol.h"

#define GAMMA_PID_FILE	"gamma-daemon.pid"

static volatile sig_atomic_t g_gamma_stop;
static volatile sig_atomic_t g_gamma_reload;

static gint g_ddc_busy;
static gint g_bright_target = -1;
static gint g_contrast_target = -1;

/* ---------- 1. Niri 显示器硬件与支持模式 JSON 解析 ---------- */

static const char *find_matching_delim(const char *start, char open_c,
				       char close_c)
{
	int depth = 0;
	bool in_str = false;
	const char *p;

	for (p = start; *p; ++p) {
		if (*p == '\\' && in_str && p[1]) {
			++p;
			continue;
		}
		if (*p == '"') {
			in_str = !in_str;
			continue;
		}
		if (in_str)
			continue;
		if (*p == open_c)
			++depth;
		else if (*p == close_c) {
			--depth;
			if (depth == 0)
				return p;
		}
	}
	return NULL;
}

static bool json_get_str(const char *obj, const char *key,
			 char *buf, size_t cap)
{
	char pat[64];
	const char *p;
	size_t i = 0;

	buf[0] = '\0';
	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n')
		++p;
	if (*p != '"')
		return false;
	++p;
	while (*p && *p != '"' && i + 1 < cap) {
		if (*p == '\\' && p[1])
			++p;
		buf[i++] = *p++;
	}
	buf[i] = '\0';
	return true;
}

static bool json_get_int(const char *obj, const char *key, int *out)
{
	char pat[64];
	const char *p;
	char *end = NULL;
	long v;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n')
		++p;
	v = strtol(p, &end, 10);
	if (end == p)
		return false;
	*out = (int)v;
	return true;
}

static bool json_get_double(const char *obj, const char *key, double *out)
{
	char pat[64];
	const char *p;
	char *end = NULL;
	double v;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n')
		++p;
	v = g_ascii_strtod(p, &end);
	if (end == p)
		return false;
	*out = v;
	return true;
}

static bool json_get_bool(const char *obj, const char *key)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n')
		++p;
	return strncmp(p, "true", 4) == 0;
}

static int cmp_output_mode(const void *a, const void *b)
{
	const struct ms_output_mode *ma = a;
	const struct ms_output_mode *mb = b;
	long area_a = (long)ma->width * (long)ma->height;
	long area_b = (long)mb->width * (long)mb->height;

	if (area_a != area_b)
		return area_b > area_a ? 1 : -1;
	if (ma->width != mb->width)
		return mb->width - ma->width;
	return mb->refresh_mhz - ma->refresh_mhz;
}

static void add_dedup_mode(struct ms_output_info *info,
			   const struct ms_output_mode *m)
{
	size_t i;

	for (i = 0; i < info->mode_count; ++i) {
		if (info->modes[i].width == m->width &&
		    info->modes[i].height == m->height &&
		    info->modes[i].refresh_mhz == m->refresh_mhz) {
			if (m->preferred)
				info->modes[i].preferred = true;
			return;
		}
	}
	if (info->mode_count < MS_MAX_OUTPUT_MODES)
		info->modes[info->mode_count++] = *m;
}

static void compute_output_bounds(struct ms_output_info *info)
{
	size_t i;

	if (info->mode_count == 0)
		return;
	qsort(info->modes, info->mode_count, sizeof(info->modes[0]),
	      cmp_output_mode);
	info->max_w = info->modes[0].width;
	info->max_h = info->modes[0].height;
	info->min_w = info->modes[info->mode_count - 1].width;
	info->min_h = info->modes[info->mode_count - 1].height;
	info->min_refresh_mhz = info->modes[0].refresh_mhz;
	info->max_refresh_mhz = info->modes[0].refresh_mhz;
	for (i = 1; i < info->mode_count; ++i) {
		int r = info->modes[i].refresh_mhz;

		if (r < info->min_refresh_mhz)
			info->min_refresh_mhz = r;
		if (r > info->max_refresh_mhz)
			info->max_refresh_mhz = r;
	}
}

static void parse_output_modes(const char *obj, int cur_idx,
			       struct ms_output_info *info)
{
	const char *mp = strstr(obj, "\"modes\":");
	const char *arr_start;
	const char *arr_end;
	const char *p;
	int raw_idx = 0;

	if (!mp)
		return;
	arr_start = strchr(mp, '[');
	if (!arr_start)
		return;
	arr_end = find_matching_delim(arr_start, '[', ']');
	if (!arr_end)
		return;

	p = arr_start + 1;
	while (p < arr_end && (p = strchr(p, '{')) != NULL && p < arr_end) {
		const char *end = find_matching_delim(p, '{', '}');
		char *mobj;
		struct ms_output_mode m;

		if (!end || end > arr_end)
			break;
		mobj = g_strndup(p, (gsize)(end - p + 1));
		p = end + 1;
		memset(&m, 0, sizeof(m));
		if (json_get_int(mobj, "width", &m.width) &&
		    json_get_int(mobj, "height", &m.height) &&
		    json_get_int(mobj, "refresh_rate", &m.refresh_mhz) &&
		    m.width > 0 && m.height > 0 && m.refresh_mhz > 0) {
			m.preferred = json_get_bool(mobj, "is_preferred");
			if (raw_idx == cur_idx) {
				info->current_w = m.width;
				info->current_h = m.height;
				info->current_mhz = m.refresh_mhz;
			}
			add_dedup_mode(info, &m);
		}
		g_free(mobj);
		++raw_idx;
	}
	compute_output_bounds(info);
}

static void parse_single_output(const char *obj, struct ms_output_info *info)
{
	int cur_idx = -1;
	const char *lp;

	memset(info, 0, sizeof(*info));
	info->current_scale = 1.0;
	json_get_str(obj, "name", info->name, sizeof(info->name));
	json_get_str(obj, "make", info->make, sizeof(info->make));
	json_get_str(obj, "model", info->model, sizeof(info->model));
	json_get_int(obj, "current_mode", &cur_idx);
	parse_output_modes(obj, cur_idx, info);

	lp = strstr(obj, "\"logical\":");
	if (lp) {
		const char *ls = strchr(lp, '{');
		const char *le = ls ? find_matching_delim(ls, '{', '}') : NULL;

		if (ls && le) {
			char *lobj = g_strndup(ls, (gsize)(le - ls + 1));

			json_get_double(lobj, "scale", &info->current_scale);
			g_free(lobj);
		}
	}
}

size_t ms_sys_parse_outputs_json(const char *json, struct ms_output_info *out,
				 size_t max_out)
{
	const char *root_s;
	const char *root_e;
	const char *p;
	size_t cnt = 0;

	if (!json || !out || max_out == 0)
		return 0;
	root_s = strchr(json, '{');
	if (!root_s)
		return 0;
	root_e = find_matching_delim(root_s, '{', '}');
	if (!root_e)
		return 0;

	p = root_s + 1;
	while (p < root_e && cnt < max_out) {
		const char *os = strchr(p, '{');
		const char *oe;
		char *obj;

		if (!os || os >= root_e)
			break;
		oe = find_matching_delim(os, '{', '}');
		if (!oe || oe >= root_e)
			break;
		obj = g_strndup(os, (gsize)(oe - os + 1));
		parse_single_output(obj, &out[cnt]);
		g_free(obj);
		if (out[cnt].name[0] != '\0' && out[cnt].mode_count > 0)
			++cnt;
		p = oe + 1;
	}
	return cnt;
}

size_t ms_sys_probe_outputs(struct ms_output_info *out, size_t max_out)
{
	char *bin;
	char *argv[5];
	char *json = NULL;
	gint status = 0;
	size_t cnt = 0;

	if (!out || max_out == 0 || !g_getenv("NIRI_SOCKET"))
		return 0;
	bin = g_find_program_in_path("niri");
	if (!bin)
		return 0;
	argv[0] = bin;
	argv[1] = (char *)"msg";
	argv[2] = (char *)"--json";
	argv[3] = (char *)"outputs";
	argv[4] = NULL;
	if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			 NULL, NULL, &json, NULL, &status, NULL) && json)
		cnt = ms_sys_parse_outputs_json(json, out, max_out);
	g_free(json);
	g_free(bin);
	return cnt;
}

/* ---------- 2. 全局系统深浅色同步（Portal / GTK3&4 / KDE） ---------- */

static void update_gtk_ini_dark(const char *sub_dir, bool dark)
{
	char *dir = g_build_filename(g_get_user_config_dir(), sub_dir, NULL);
	char *path = g_build_filename(dir, "settings.ini", NULL);
	GKeyFile *kf = g_key_file_new();

	g_mkdir_with_parents(dir, 0755);
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	g_key_file_set_boolean(kf, "Settings",
			       "gtk-application-prefer-dark-theme", dark);
	g_key_file_save_to_file(kf, path, NULL);
	g_key_file_free(kf);
	g_free(path);
	g_free(dir);
}

static void write_gtk_colors_css(const char *sub_dir,
				 const struct ms_palette *p)
{
	char *dir = g_build_filename(g_get_user_config_dir(), sub_dir, NULL);
	char *path = g_build_filename(dir, "colors.css", NULL);
	GString *css = g_string_new(NULL);
	char bg[16];
	char card[16];
	char hdr[16];
	char fg[16];
	char muted[16];
	char pri[16];
	char on_pri[16];
	char pri_c[16];
	char on_pri_c[16];
	char bd[16];
	char err[16];

	ms_rgb_to_hex(p->surface, bg, sizeof(bg));
	ms_rgb_to_hex(p->surface_container, card, sizeof(card));
	ms_rgb_to_hex(p->surface_container_low, hdr, sizeof(hdr));
	ms_rgb_to_hex(p->on_surface, fg, sizeof(fg));
	ms_rgb_to_hex(p->on_surface_variant, muted, sizeof(muted));
	ms_rgb_to_hex(p->primary, pri, sizeof(pri));
	ms_rgb_to_hex(p->on_primary, on_pri, sizeof(on_pri));
	ms_rgb_to_hex(p->primary_container, pri_c, sizeof(pri_c));
	ms_rgb_to_hex(p->on_primary_container, on_pri_c, sizeof(on_pri_c));
	ms_rgb_to_hex(p->outline_variant, bd, sizeof(bd));
	ms_rgb_to_hex(p->error, err, sizeof(err));

	g_string_append_printf(css,
		"/* Generated by material-shell global theme sync */\n"
		"@define-color window_bg_color %s;\n"
		"@define-color window_fg_color %s;\n"
		"@define-color view_bg_color %s;\n"
		"@define-color view_fg_color %s;\n"
		"@define-color headerbar_bg_color %s;\n"
		"@define-color headerbar_fg_color %s;\n"
		"@define-color card_bg_color %s;\n"
		"@define-color card_fg_color %s;\n"
		"@define-color popover_bg_color %s;\n"
		"@define-color popover_fg_color %s;\n"
		"@define-color accent_bg_color %s;\n"
		"@define-color accent_fg_color %s;\n"
		"@define-color accent_color %s;\n"
		"@define-color borders_breeze %s;\n"
		"@define-color unfocused_borders_breeze %s;\n"
		"@define-color insensitive_borders_breeze %s;\n"
		"@define-color unfocused_insensitive_borders_breeze %s;\n"
		"@define-color content_view_bg_breeze %s;\n"
		"@define-color theme_base_color_breeze %s;\n"
		"@define-color theme_bg_color_breeze %s;\n"
		"@define-color theme_fg_color_breeze %s;\n"
		"@define-color theme_text_color_breeze %s;\n"
		"@define-color theme_unfocused_base_color_breeze %s;\n"
		"@define-color theme_unfocused_bg_color_breeze %s;\n"
		"@define-color theme_unfocused_fg_color_breeze %s;\n"
		"@define-color theme_unfocused_text_color_breeze %s;\n"
		"@define-color theme_unfocused_view_bg_color_breeze %s;\n"
		"@define-color theme_unfocused_view_text_color_breeze %s;\n"
		"@define-color theme_header_background_breeze %s;\n"
		"@define-color theme_header_background_light_breeze %s;\n"
		"@define-color theme_header_background_backdrop_breeze %s;\n"
		"@define-color theme_header_foreground_breeze %s;\n"
		"@define-color theme_header_foreground_backdrop_breeze %s;\n"
		"@define-color theme_header_foreground_insensitive_breeze %s;\n"
		"@define-color theme_header_foreground_insensitive_"
		"backdrop_breeze %s;\n"
		"@define-color theme_titlebar_background_breeze %s;\n"
		"@define-color theme_titlebar_background_light_breeze %s;\n"
		"@define-color theme_titlebar_background_backdrop_breeze %s;\n"
		"@define-color theme_titlebar_foreground_breeze %s;\n"
		"@define-color theme_titlebar_foreground_backdrop_breeze %s;\n"
		"@define-color theme_titlebar_foreground_"
		"insensitive_breeze %s;\n"
		"@define-color theme_titlebar_foreground_insensitive_"
		"backdrop_breeze %s;\n",
		bg, fg, bg, fg, hdr, fg, card, fg, card, fg,
		pri, on_pri, pri,
		bd, bd, bd, bd,
		bg, bg, bg, fg, fg, bg, bg, fg, fg, card, muted,
		hdr, bg, bg, fg, fg, muted, muted,
		hdr, bg, bg, fg, fg, muted, muted);

	g_string_append_printf(css,
		"@define-color theme_button_background_normal_breeze %s;\n"
		"@define-color theme_button_background_backdrop_breeze %s;\n"
		"@define-color theme_button_background_insensitive_breeze %s;\n"
		"@define-color theme_button_background_backdrop_"
		"insensitive_breeze %s;\n"
		"@define-color theme_button_foreground_normal_breeze %s;\n"
		"@define-color theme_button_foreground_backdrop_breeze %s;\n"
		"@define-color theme_button_foreground_insensitive_breeze %s;\n"
		"@define-color theme_button_foreground_backdrop_"
		"insensitive_breeze %s;\n"
		"@define-color theme_button_foreground_active_breeze %s;\n"
		"@define-color theme_button_foreground_active_"
		"backdrop_breeze %s;\n"
		"@define-color theme_button_foreground_active_"
		"insensitive_breeze %s;\n"
		"@define-color theme_button_foreground_active_"
		"backdrop_insensitive_breeze %s;\n"
		"@define-color theme_button_decoration_focus_breeze %s;\n"
		"@define-color theme_button_decoration_focus_"
		"backdrop_breeze %s;\n"
		"@define-color theme_button_decoration_focus_"
		"insensitive_breeze %s;\n"
		"@define-color theme_button_decoration_focus_"
		"backdrop_insensitive_breeze %s;\n"
		"@define-color theme_button_decoration_hover_breeze %s;\n"
		"@define-color theme_button_decoration_hover_"
		"backdrop_breeze %s;\n"
		"@define-color theme_button_decoration_hover_"
		"insensitive_breeze %s;\n"
		"@define-color theme_button_decoration_hover_"
		"backdrop_insensitive_breeze %s;\n"
		"@define-color theme_selected_bg_color_breeze %s;\n"
		"@define-color theme_selected_fg_color_breeze %s;\n"
		"@define-color theme_unfocused_selected_bg_color_breeze %s;\n"
		"@define-color theme_unfocused_selected_bg_color_alt_"
		"breeze %s;\n"
		"@define-color theme_unfocused_selected_fg_color_breeze %s;\n"
		"@define-color theme_hovering_selected_bg_color_breeze %s;\n"
		"@define-color theme_view_active_decoration_color_breeze %s;\n"
		"@define-color theme_view_hover_decoration_color_breeze %s;\n"
		"@define-color insensitive_bg_color_breeze %s;\n"
		"@define-color insensitive_base_color_breeze %s;\n"
		"@define-color insensitive_fg_color_breeze %s;\n"
		"@define-color insensitive_base_fg_color_breeze %s;\n"
		"@define-color insensitive_selected_bg_color_breeze %s;\n"
		"@define-color insensitive_selected_fg_color_breeze %s;\n"
		"@define-color insensitive_unfocused_bg_color_breeze %s;\n"
		"@define-color insensitive_unfocused_fg_color_breeze %s;\n"
		"@define-color insensitive_unfocused_selected_bg_color_"
		"breeze %s;\n"
		"@define-color insensitive_unfocused_selected_fg_color_"
		"breeze %s;\n"
		"@define-color link_color_breeze %s;\n"
		"@define-color link_visited_color_breeze %s;\n"
		"@define-color tooltip_background_breeze %s;\n"
		"@define-color tooltip_border_breeze %s;\n"
		"@define-color tooltip_text_breeze %s;\n"
		"@define-color error_color_breeze %s;\n"
		"@define-color error_color_backdrop_breeze %s;\n"
		"@define-color error_color_insensitive_breeze %s;\n"
		"@define-color error_color_insensitive_backdrop_breeze %s;\n"
		"@define-color success_color_breeze #27ae60;\n"
		"@define-color success_color_backdrop_breeze #27ae60;\n"
		"@define-color success_color_insensitive_breeze #235036;\n"
		"@define-color success_color_insensitive_backdrop_breeze "
		"#235036;\n"
		"@define-color warning_color_breeze #f67400;\n"
		"@define-color warning_color_backdrop_breeze #f67400;\n"
		"@define-color warning_color_insensitive_breeze #683d16;\n"
		"@define-color warning_color_insensitive_backdrop_breeze "
		"#683d16;\n",
		card, card, hdr, hdr, fg, fg, muted, muted,
		on_pri, fg, muted, muted,
		pri, pri, bd, bd, pri, pri, bd, bd,
		pri, on_pri, pri_c, pri_c, on_pri_c, pri_c, pri, pri,
		hdr, hdr, muted, muted, hdr, muted, hdr, muted, hdr, muted,
		pri, muted, card, bd, fg, err, err, muted, muted);

	g_mkdir_with_parents(dir, 0755);
	g_file_set_contents(path, css->str, -1, NULL);
	g_string_free(css, TRUE);
	g_free(path);
	g_free(dir);
}

static void spawn_detached_quiet(char **argv)
{
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
}

static void apply_portal_and_kde_scheme(bool dark)
{
	char *gs = g_find_program_in_path("gsettings");
	char *pa = g_find_program_in_path("plasma-apply-colorscheme");

	if (gs) {
		char *argv[6];

		argv[0] = gs;
		argv[1] = (char *)"set";
		argv[2] = (char *)"org.gnome.desktop.interface";
		argv[3] = (char *)"color-scheme";
		argv[4] = (char *)(dark ? "prefer-dark" : "prefer-light");
		argv[5] = NULL;
		spawn_detached_quiet(argv);
		g_free(gs);
	}
	if (pa) {
		char *tahoe = g_build_filename(
			g_get_user_data_dir(), "color-schemes",
			dark ? "MacTahoeDark.colors" : "MacTahoeLight.colors",
			NULL);
		const char *scheme = g_file_test(tahoe, G_FILE_TEST_IS_REGULAR)
				     ? (dark ? "MacTahoeDark"
					     : "MacTahoeLight")
				     : (dark ? "BreezeDark" : "BreezeLight");
		char *argv[3];

		argv[0] = pa;
		argv[1] = (char *)scheme;
		argv[2] = NULL;
		spawn_detached_quiet(argv);
		g_free(tahoe);
		g_free(pa);
	}
}

int ms_sys_apply_color_scheme(const struct ms_palette *pal, bool force_all)
{
	char *cdir;
	char *state_file;
	char *prev = NULL;
	bool changed = true;

	if (!pal)
		return -EINVAL;

	/* 始终刷新 GTK3/GTK4 Material 颜色令牌以匹配最新壁纸与明暗 */
	write_gtk_colors_css("gtk-3.0", pal);
	write_gtk_colors_css("gtk-4.0", pal);

	cdir = g_build_filename(g_get_user_cache_dir(), MS_APP_NAME, NULL);
	g_mkdir_with_parents(cdir, 0755);
	state_file = g_build_filename(cdir, "last-sys-dark", NULL);
	if (g_file_get_contents(state_file, &prev, NULL, NULL)) {
		g_strstrip(prev);
		changed = (pal->dark && strcmp(prev, "1") != 0) ||
			  (!pal->dark && strcmp(prev, "0") != 0);
		g_free(prev);
	}

	if (force_all || changed) {
		update_gtk_ini_dark("gtk-3.0", pal->dark);
		update_gtk_ini_dark("gtk-4.0", pal->dark);
		apply_portal_and_kde_scheme(pal->dark);
		g_file_set_contents(state_file, pal->dark ? "1\n" : "0\n",
				    -1, NULL);
	}

	g_free(state_file);
	g_free(cdir);
	return 0;
}

/* ---------- 3. 硬件屏幕亮度与对比度（brightnessctl / ddcutil） ---------- */

static bool has_sys_backlight(void)
{
	GDir *d = g_dir_open("/sys/class/backlight", 0, NULL);
	bool found = false;

	if (!d)
		return false;
	if (g_dir_read_name(d) != NULL)
		found = true;
	g_dir_close(d);
	return found;
}

static bool has_hw_brightness_backend(void)
{
	char *bin;

	if (has_sys_backlight()) {
		bin = g_find_program_in_path("brightnessctl");
		if (bin) {
			g_free(bin);
			return true;
		}
	}
	bin = g_find_program_in_path("ddcutil");
	if (bin) {
		g_free(bin);
		return true;
	}
	return false;
}

int ms_sys_detect_brightness(int *out_pct)
{
	char *out = NULL;
	gint status = 0;

	if (!out_pct)
		return -EINVAL;
	if (has_sys_backlight()) {
		char *bin = g_find_program_in_path("brightnessctl");
		char *argv[4];

		if (bin) {
			argv[0] = bin;
			argv[1] = (char *)"-m";
			argv[2] = (char *)"info";
			argv[3] = NULL;
			if (g_spawn_sync(NULL, argv, NULL,
					 G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
					 &out, NULL, &status, NULL) && out) {
				char *pct = strchr(out, '%');

				if (pct) {
					while (pct > out && pct[-1] != ',')
						--pct;
					*out_pct = (int)strtol(pct, NULL, 10);
					g_free(out);
					g_free(bin);
					return 0;
				}
				g_free(out);
			}
			g_free(bin);
		}
	}

	{
		char *ddc = g_find_program_in_path("ddcutil");
		char *argv[5];
		int cur = 0;
		int maxv = 0;

		if (!ddc)
			return -ENOENT;
		argv[0] = ddc;
		argv[1] = (char *)"getvcp";
		argv[2] = (char *)"10";
		argv[3] = (char *)"--brief";
		argv[4] = NULL;
		out = NULL;
		if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
				 NULL, NULL, &out, NULL, &status, NULL) &&
		    out && sscanf(out, "VCP 10 C %d %d", &cur, &maxv) == 2 &&
		    maxv > 0) {
			*out_pct = (cur * 100 + maxv / 2) / maxv;
			g_free(out);
			g_free(ddc);
			return 0;
		}
		g_free(out);
		g_free(ddc);
	}
	return -ENOENT;
}

static void apply_vcp_sync(const char *code, int val)
{
	char *ddc = g_find_program_in_path("ddcutil");
	char vbuf[16];
	char *argv[6];
	gint status = 0;

	if (!ddc)
		return;
	snprintf(vbuf, sizeof(vbuf), "%d", val);
	argv[0] = ddc;
	argv[1] = (char *)"setvcp";
	argv[2] = (char *)code;
	argv[3] = vbuf;
	argv[4] = (char *)"--noverify";
	argv[5] = NULL;
	g_spawn_sync(NULL, argv, NULL,
		     G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		     NULL, NULL, NULL, NULL, &status, NULL);
	g_free(ddc);
}

static gpointer ddc_worker_thread(gpointer data)
{
	(void)data;
	for (;;) {
		int b = g_atomic_int_exchange(&g_bright_target, -1);
		int c = g_atomic_int_exchange(&g_contrast_target, -1);

		if (b < 0 && c < 0)
			break;
		if (b >= 0) {
			if (has_sys_backlight()) {
				char *bc = g_find_program_in_path(
					"brightnessctl");

				if (bc) {
					char pbuf[16];
					char *argv[4];
					gint st = 0;

					snprintf(pbuf, sizeof(pbuf), "%d%%", b);
					argv[0] = bc;
					argv[1] = (char *)"set";
					argv[2] = pbuf;
					argv[3] = NULL;
					g_spawn_sync(
						NULL, argv, NULL,
						G_SPAWN_STDOUT_TO_DEV_NULL |
						G_SPAWN_STDERR_TO_DEV_NULL,
						NULL, NULL, NULL, NULL,
						&st, NULL);
					g_free(bc);
				}
			} else {
				apply_vcp_sync("10", b);
			}
		}
		if (c >= 0)
			apply_vcp_sync("12", c);
	}
	g_atomic_int_set(&g_ddc_busy, 0);
	/* 退出前再检一次防止竞态漏发 */
	if ((g_atomic_int_get(&g_bright_target) >= 0 ||
	     g_atomic_int_get(&g_contrast_target) >= 0) &&
	    g_atomic_int_compare_and_exchange(&g_ddc_busy, 0, 1)) {
		GThread *th = g_thread_new("ms-ddc", ddc_worker_thread, NULL);

		g_thread_unref(th);
	}
	return NULL;
}

static void kick_ddc_worker(void)
{
	if (g_atomic_int_compare_and_exchange(&g_ddc_busy, 0, 1)) {
		GThread *th = g_thread_new("ms-ddc", ddc_worker_thread, NULL);

		g_thread_unref(th);
	}
}

void ms_sys_set_brightness_async(int pct)
{
	if (pct < 10)
		pct = 10;
	if (pct > 100)
		pct = 100;
	g_atomic_int_set(&g_bright_target, pct);
	kick_ddc_worker();
	ms_sys_signal_gamma_daemon();
}

void ms_sys_set_contrast_async(int pct)
{
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	g_atomic_int_set(&g_contrast_target, pct);
	kick_ddc_worker();
}

/* ---------- 4. 原生 Wayland 护眼色温与色彩曲线 Gamma 守护 ---------- */

struct gamma_out {
	uint32_t			wl_name;
	struct wl_output		*wl_out;
	struct zwlr_gamma_control_v1	*ctrl;
	uint32_t			gamma_size;
	bool				failed;
};

struct gamma_ctx {
	struct wl_display			*dpy;
	struct wl_registry			*reg;
	struct zwlr_gamma_control_manager_v1	*mgr;
	struct gamma_out			outs[MS_MAX_OUTPUTS];
	size_t					out_cnt;
	struct ms_config			cfg;
	bool					use_sw_bright;
};

static char *gamma_pid_path(void)
{
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, NULL);
	char *path = g_build_filename(dir, GAMMA_PID_FILE, NULL);

	g_mkdir_with_parents(dir, 0755);
	g_free(dir);
	return path;
}

static pid_t read_gamma_daemon_pid(void)
{
	char *pfile = gamma_pid_path();
	char *txt = NULL;
	char cpath[64];
	char *buf = NULL;
	gsize len = 0;
	gsize pos = 0;
	long pid = 0;
	bool ok = false;

	if (g_file_get_contents(pfile, &txt, NULL, NULL)) {
		pid = strtol(txt, NULL, 10);
		g_free(txt);
	}
	g_free(pfile);
	if (pid <= 1 || kill((pid_t)pid, 0) != 0)
		return -1;
	snprintf(cpath, sizeof(cpath), "/proc/%ld/cmdline", pid);
	if (!g_file_get_contents(cpath, &buf, &len, NULL) || len == 0) {
		g_free(buf);
		return -1;
	}
	while (pos < len) {
		const char *tok = buf + pos;
		size_t slen = strnlen(tok, (size_t)(len - pos));

		if (strcmp(tok, "--gamma-daemon") == 0) {
			ok = true;
			break;
		}
		pos += slen + 1;
	}
	g_free(buf);
	return ok ? (pid_t)pid : -1;
}

bool ms_sys_signal_gamma_daemon(void)
{
	pid_t pid;

	if (ms_shell_ipc_send("gamma"))
		return true;
	pid = read_gamma_daemon_pid();
	if (pid <= 1)
		return false;
	return kill(pid, SIGUSR1) == 0;
}

void ms_sys_ensure_gamma_daemon(void)
{
	char exe[MS_PATH_MAX];
	ssize_t n;
	char *argv[3];

	if (ms_sys_signal_gamma_daemon())
		return;
	if (!g_getenv("WAYLAND_DISPLAY"))
		return;
	n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0)
		return;
	exe[n] = '\0';
	argv[0] = exe;
	argv[1] = (char *)"--gamma-daemon";
	argv[2] = NULL;
	spawn_detached_quiet(argv);
}

/* Tanner Helland 黑体辐射色温近似，将 2700K..6500K 映射为 RGB 增益 */
static void kelvin_to_rgb(int kelvin, double *r, double *g, double *b)
{
	double t = (double)kelvin / 100.0;
	double rv = 255.0;
	double gv;
	double bv;

	if (kelvin >= 6500) {
		*r = 1.0;
		*g = 1.0;
		*b = 1.0;
		return;
	}
	if (t < 10.0)
		t = 10.0;
	gv = 99.4708025861 * log(t) - 161.1195681661;
	if (t <= 19.0) {
		bv = 0.0;
	} else {
		double bt = t - 10.0;

		bv = bt > 0.0 ? 138.5177312231 * log(bt) - 305.0447927307
			      : 0.0;
	}

	*r = fmin(fmax(rv / 255.0, 0.0), 1.0);
	*g = fmin(fmax(gv / 255.0, 0.0), 1.0);
	*b = fmin(fmax(bv / 255.0, 0.0), 1.0);
}

static double apply_vibrance_curve(double x, double sat)
{
	if (fabs(sat - 1.0) < 0.005)
		return x;
	if (sat > 1.0) {
		double s = (sat - 1.0) * 0.55;
		double sc = x * x * (3.0 - 2.0 * x);

		return x + (sc - x) * s;
	}
	return 0.5 + (x - 0.5) * (0.40 + 0.60 * sat);
}

static void push_gamma_lut(struct gamma_ctx *ctx, struct gamma_out *go,
			   bool identity)
{
	uint32_t n = go->gamma_size;
	size_t bytes;
	int fd;
	uint16_t *tbl;
	double wr = 1.0;
	double wg = 1.0;
	double wb = 1.0;
	double br = 1.0;
	double sat = 1.0;
	uint32_t i;

	if (!go->ctrl || go->failed || n < 2)
		return;
	if (!identity) {
		if (ctx->cfg.module_flags & MS_MOD_NIGHT_LIGHT)
			kelvin_to_rgb(ctx->cfg.night_temp, &wr, &wg, &wb);
		sat = ctx->cfg.disp_saturation;
		if (ctx->use_sw_bright)
			br = (double)ctx->cfg.disp_brightness / 100.0;
	}

	bytes = (size_t)n * 3U * sizeof(uint16_t);
	fd = memfd_create("ms-gamma-lut", MFD_CLOEXEC);
	if (fd < 0)
		return;
	if (ftruncate(fd, (off_t)bytes) != 0) {
		close(fd);
		return;
	}
	tbl = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (tbl == MAP_FAILED) {
		close(fd);
		return;
	}

	for (i = 0; i < n; ++i) {
		double x = (double)i / (double)(n - 1);
		double y = apply_vibrance_curve(x, sat) * br;
		double cr = fmin(fmax(y * wr, 0.0), 1.0);
		double cg = fmin(fmax(y * wg, 0.0), 1.0);
		double cb = fmin(fmax(y * wb, 0.0), 1.0);

		tbl[i] = (uint16_t)(cr * 65535.0 + 0.5);
		tbl[n + i] = (uint16_t)(cg * 65535.0 + 0.5);
		tbl[2U * n + i] = (uint16_t)(cb * 65535.0 + 0.5);
	}
	munmap(tbl, bytes);
	lseek(fd, 0, SEEK_SET);
	zwlr_gamma_control_v1_set_gamma(go->ctrl, fd);
	close(fd);
}

static void on_gamma_size(void *data, struct zwlr_gamma_control_v1 *ctrl,
			  uint32_t size)
{
	struct gamma_ctx *ctx = data;
	size_t i;

	for (i = 0; i < ctx->out_cnt; ++i) {
		if (ctx->outs[i].ctrl == ctrl) {
			ctx->outs[i].gamma_size = size;
			push_gamma_lut(ctx, &ctx->outs[i], false);
			break;
		}
	}
}

static void on_gamma_failed(void *data, struct zwlr_gamma_control_v1 *ctrl)
{
	struct gamma_ctx *ctx = data;
	size_t i;

	for (i = 0; i < ctx->out_cnt; ++i) {
		if (ctx->outs[i].ctrl == ctrl) {
			ctx->outs[i].failed = true;
			break;
		}
	}
}

static const struct zwlr_gamma_control_v1_listener gamma_ctrl_listener = {
	.gamma_size = on_gamma_size,
	.failed = on_gamma_failed,
};

static void bind_gamma_for_output(struct gamma_ctx *ctx, struct gamma_out *go)
{
	if (!ctx->mgr || !go->wl_out || go->ctrl)
		return;
	go->ctrl = zwlr_gamma_control_manager_v1_get_gamma_control(
		ctx->mgr, go->wl_out);
	zwlr_gamma_control_v1_add_listener(go->ctrl, &gamma_ctrl_listener, ctx);
}

static void on_reg_global(void *data, struct wl_registry *reg, uint32_t name,
			  const char *iface, uint32_t ver)
{
	struct gamma_ctx *ctx = data;
	size_t i;

	(void)ver;
	if (strcmp(iface, zwlr_gamma_control_manager_v1_interface.name) == 0) {
		ctx->mgr = wl_registry_bind(
			reg, name, &zwlr_gamma_control_manager_v1_interface, 1);
		for (i = 0; i < ctx->out_cnt; ++i)
			bind_gamma_for_output(ctx, &ctx->outs[i]);
	} else if (strcmp(iface, wl_output_interface.name) == 0 &&
		   ctx->out_cnt < MS_MAX_OUTPUTS) {
		struct gamma_out *go = &ctx->outs[ctx->out_cnt++];

		memset(go, 0, sizeof(*go));
		go->wl_name = name;
		go->wl_out = wl_registry_bind(reg, name, &wl_output_interface,
					      1);
		bind_gamma_for_output(ctx, go);
	}
}

static void on_reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	struct gamma_ctx *ctx = data;
	size_t i;

	(void)reg;
	for (i = 0; i < ctx->out_cnt; ++i) {
		if (ctx->outs[i].wl_name != name)
			continue;
		if (ctx->outs[i].ctrl)
			zwlr_gamma_control_v1_destroy(ctx->outs[i].ctrl);
		if (ctx->outs[i].wl_out)
			wl_output_destroy(ctx->outs[i].wl_out);
		ctx->outs[i] = ctx->outs[ctx->out_cnt - 1];
		--ctx->out_cnt;
		break;
	}
}

static const struct wl_registry_listener reg_listener = {
	.global = on_reg_global,
	.global_remove = on_reg_remove,
};

static void on_gamma_sig(int sig)
{
	if (sig == SIGUSR1 || sig == SIGUSR2)
		g_gamma_reload = 1;
	else
		g_gamma_stop = 1;
}

static void install_gamma_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_gamma_sig;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR2, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
}

int ms_sys_gamma_daemon_run(void)
{
	struct gamma_ctx ctx;
	char *pfile;
	char pidbuf[32];
	struct pollfd pfd;
	size_t i;

	if (read_gamma_daemon_pid() > 1)
		return 0;

	memset(&ctx, 0, sizeof(ctx));
	ms_config_load(&ctx.cfg);
	ctx.use_sw_bright = !has_hw_brightness_backend();

	ctx.dpy = wl_display_connect(NULL);
	if (!ctx.dpy)
		return 1;

	g_gamma_stop = 0;
	g_gamma_reload = 0;
	install_gamma_signals();

	pfile = gamma_pid_path();
	snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
	g_file_set_contents(pfile, pidbuf, -1, NULL);

	ctx.reg = wl_display_get_registry(ctx.dpy);
	wl_registry_add_listener(ctx.reg, &reg_listener, &ctx);
	wl_display_roundtrip(ctx.dpy);
	wl_display_roundtrip(ctx.dpy);

	pfd.fd = wl_display_get_fd(ctx.dpy);
	pfd.events = POLLIN;
	while (!g_gamma_stop) {
		if (g_gamma_reload) {
			g_gamma_reload = 0;
			ms_config_load(&ctx.cfg);
			for (i = 0; i < ctx.out_cnt; ++i)
				push_gamma_lut(&ctx, &ctx.outs[i], false);
			wl_display_flush(ctx.dpy);
		}
		if (wl_display_prepare_read(ctx.dpy) == 0) {
			wl_display_flush(ctx.dpy);
			if (poll(&pfd, 1, 250) > 0)
				wl_display_read_events(ctx.dpy);
			else
				wl_display_cancel_read(ctx.dpy);
		}
		if (wl_display_dispatch_pending(ctx.dpy) < 0)
			break;
	}

	/* 退出前恢复标准线性 Gamma */
	for (i = 0; i < ctx.out_cnt; ++i) {
		push_gamma_lut(&ctx, &ctx.outs[i], true);
		if (ctx.outs[i].ctrl)
			zwlr_gamma_control_v1_destroy(ctx.outs[i].ctrl);
		if (ctx.outs[i].wl_out)
			wl_output_destroy(ctx.outs[i].wl_out);
	}
	wl_display_flush(ctx.dpy);
	if (ctx.mgr)
		zwlr_gamma_control_manager_v1_destroy(ctx.mgr);
	if (ctx.reg)
		wl_registry_destroy(ctx.reg);
	wl_display_disconnect(ctx.dpy);
	unlink(pfile);
	g_free(pfile);
	return 0;
}

struct ms_gamma_worker {
	GThread	*thread;
	int	wake_fds[2];
	gint	stop;
	gint	reload;
};

static void drain_wake_pipe(int fd)
{
	char buf[32];

	while (read(fd, buf, sizeof(buf)) > 0)
		;
}

static void notify_gamma_pipe(struct ms_gamma_worker *w)
{
	char b = 1;

	if (w && w->wake_fds[1] >= 0) {
		ssize_t r = write(w->wake_fds[1], &b, 1);

		(void)r;
	}
}

static gpointer gamma_worker_main(gpointer data)
{
	struct ms_gamma_worker *w = data;
	struct gamma_ctx ctx;
	struct pollfd pfds[2];
	size_t i;

	memset(&ctx, 0, sizeof(ctx));
	ms_config_load(&ctx.cfg);
	ctx.use_sw_bright = !has_hw_brightness_backend();
	ctx.dpy = wl_display_connect(NULL);
	if (!ctx.dpy)
		return NULL;

	ctx.reg = wl_display_get_registry(ctx.dpy);
	wl_registry_add_listener(ctx.reg, &reg_listener, &ctx);
	wl_display_roundtrip(ctx.dpy);
	wl_display_roundtrip(ctx.dpy);

	pfds[0].fd = wl_display_get_fd(ctx.dpy);
	pfds[0].events = POLLIN;
	pfds[1].fd = w->wake_fds[0];
	pfds[1].events = POLLIN;

	while (!g_atomic_int_get(&w->stop)) {
		if (g_atomic_int_compare_and_exchange(&w->reload, 1, 0)) {
			ms_config_load(&ctx.cfg);
			for (i = 0; i < ctx.out_cnt; ++i)
				push_gamma_lut(&ctx, &ctx.outs[i], false);
			wl_display_flush(ctx.dpy);
		}
		if (wl_display_prepare_read(ctx.dpy) == 0) {
			int pr;

			wl_display_flush(ctx.dpy);
			pr = poll(pfds, 2, -1);
			if (pr > 0 && (pfds[0].revents & POLLIN))
				wl_display_read_events(ctx.dpy);
			else
				wl_display_cancel_read(ctx.dpy);
			if (pr > 0 && (pfds[1].revents & POLLIN))
				drain_wake_pipe(w->wake_fds[0]);
		}
		if (wl_display_dispatch_pending(ctx.dpy) < 0)
			break;
	}

	/* 退出前恢复标准线性 Gamma，避免屏幕残留暖色温 */
	for (i = 0; i < ctx.out_cnt; ++i) {
		push_gamma_lut(&ctx, &ctx.outs[i], true);
		if (ctx.outs[i].ctrl)
			zwlr_gamma_control_v1_destroy(ctx.outs[i].ctrl);
		if (ctx.outs[i].wl_out)
			wl_output_destroy(ctx.outs[i].wl_out);
	}
	wl_display_flush(ctx.dpy);
	if (ctx.mgr)
		zwlr_gamma_control_manager_v1_destroy(ctx.mgr);
	if (ctx.reg)
		wl_registry_destroy(ctx.reg);
	wl_display_disconnect(ctx.dpy);
	return NULL;
}

struct ms_gamma_worker *ms_sys_gamma_worker_start(void)
{
	struct ms_gamma_worker *w;

	if (!g_getenv("WAYLAND_DISPLAY"))
		return NULL;
	w = g_new0(struct ms_gamma_worker, 1);
	w->wake_fds[0] = -1;
	w->wake_fds[1] = -1;
	if (pipe2(w->wake_fds, O_CLOEXEC | O_NONBLOCK) != 0) {
		g_free(w);
		return NULL;
	}
	w->thread = g_thread_new("ms-gamma", gamma_worker_main, w);
	return w;
}

void ms_sys_gamma_worker_reload(struct ms_gamma_worker *w)
{
	if (!w)
		return;
	g_atomic_int_set(&w->reload, 1);
	notify_gamma_pipe(w);
}

void ms_sys_gamma_worker_stop(struct ms_gamma_worker *w)
{
	if (!w)
		return;
	g_atomic_int_set(&w->stop, 1);
	notify_gamma_pipe(w);
	if (w->thread) {
		g_thread_join(w->thread);
		w->thread = NULL;
	}
	if (w->wake_fds[0] >= 0)
		close(w->wake_fds[0]);
	if (w->wake_fds[1] >= 0)
		close(w->wake_fds[1]);
	g_free(w);
}
