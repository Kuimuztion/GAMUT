/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * config.c - Material Shell 全量用户配置默认值、范围钳位与 INI 持久化
 *
 * 不变量与兼容性：
 *   - struct ms_config 为纯值类型，无内嵌堆指针，可安全按值拷贝跨线程传递。
 *   - 加载任何外部或旧版 settings.ini 后均强制经过 ms_config_clamp()，确保
 *     下游渲染器、Niri KDL 生成器与 UI 控件绝不会读到越界数值或非法枚举。
 *   - 通过 layout.config_version 递增版本号执行向后兼容的默认功能位迁移。
 */
#include <errno.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "config.h"

/* 默认 Material 3 Expressive 种子色（Google 蓝 / 鼠尾草绿 / 暖桃杏） */
static const struct ms_rgb default_seeds[MS_SEED_COUNT] = {
	{ 118, 169, 250 },
	{ 110, 198, 166 },
	{ 255, 178, 128 },
};

static int clamp_int(int val, int lo, int hi)
{
	if (val < lo)
		return lo;
	if (val > hi)
		return hi;
	return val;
}

static double clamp_double(double val, double lo, double hi)
{
	if (val < lo)
		return lo;
	if (val > hi)
		return hi;
	return val;
}

static int copy_str(char *dst, size_t cap, const char *src)
{
	int n;

	if (!dst || cap == 0 || !src)
		return -EINVAL;
	n = snprintf(dst, cap, "%s", src);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

void ms_config_defaults(struct ms_config *cfg)
{
	if (!cfg)
		return;
	memset(cfg, 0, sizeof(*cfg));
	cfg->theme_mode = MS_THEME_DARK;
	cfg->bar_style = MS_BAR_ISLANDS;
	cfg->ws_mode = MS_WS_AUTO;
	cfg->ws_style = MS_WS_STYLE_COMPACT;
	cfg->dock_mode = MS_DOCK_ALWAYS;
	cfg->dock_pos = MS_DOCK_POS_BOTTOM;
	cfg->module_flags = MS_MOD_DEFAULT;
	copy_str(cfg->font_family, sizeof(cfg->font_family), "Roboto");
	cfg->font_size = 13;
	cfg->icon_size = 16;
	cfg->bar_height = 38;
	cfg->dock_height = 54;
	cfg->margin_top = 8;
	cfg->margin_side = 12;
	cfg->island_radius = 20;
	cfg->chip_radius = 14;
	cfg->module_gap = 8;
	cfg->chip_pad_x = 12;
	cfg->bar_alpha = 0.78;
	cfg->chip_alpha = 0.86;
	cfg->border_alpha = 0.18;
	cfg->chroma_boost = 1.00;
	cfg->surface_tint = 0.22;
	cfg->blur_noise = 0.04;
	cfg->blur_saturation = 1.45;
	memcpy(cfg->seeds, default_seeds, sizeof(default_seeds));
	cfg->wall_luma = 0.35;
	cfg->icon_out_size = 480;
	cfg->icon_plate = MS_PLATE_SMART;
	cfg->icon_style = MS_ICON_STYLE_COLOR;
	cfg->icon_scan_interval = 30;
	cfg->ui_lang = MS_LANG_ZH_CN;
	cfg->kbd_repeat_delay = 120;
	cfg->kbd_repeat_rate = 25;
	cfg->mouse_accel = 0.00;
	cfg->mouse_flat = false;
	cfg->mouse_scroll = 1.00;
	cfg->touchpad_accel = 0.00;
	cfg->disp_scale = 1.00;
	cfg->disp_brightness = 100;
	cfg->disp_contrast = 50;
	cfg->night_temp = 4200;
	cfg->disp_saturation = 1.00;
	cfg->win_radius = 16;
	cfg->win_gaps = 16;
	cfg->win_col_width = 0.50;
	cfg->win_center_col = MS_CENTER_NEVER;
	cfg->notify_timeout_sec = 3;
	cfg->wall_kind = MS_WALL_STATIC;
	cfg->wall_auto_rotate = false;
	cfg->wall_rotate_min = 10;
}

void ms_config_clamp(struct ms_config *cfg)
{
	if (!cfg)
		return;
	if (cfg->theme_mode < MS_THEME_DARK || cfg->theme_mode > MS_THEME_AUTO)
		cfg->theme_mode = MS_THEME_DARK;
	if (cfg->bar_style != MS_BAR_ISLANDS &&
	    cfg->bar_style != MS_BAR_FULLBAR)
		cfg->bar_style = MS_BAR_ISLANDS;
	if (cfg->ws_mode < MS_WS_AUTO || cfg->ws_mode > MS_WS_PREVIEW)
		cfg->ws_mode = MS_WS_AUTO;
	if (cfg->ws_style < MS_WS_STYLE_COMPACT ||
	    cfg->ws_style > MS_WS_STYLE_HIDDEN)
		cfg->ws_style = MS_WS_STYLE_COMPACT;
	if (cfg->dock_mode < MS_DOCK_ALWAYS ||
	    cfg->dock_mode > MS_DOCK_HIDDEN)
		cfg->dock_mode = MS_DOCK_ALWAYS;
	if (cfg->dock_pos < MS_DOCK_POS_BOTTOM ||
	    cfg->dock_pos > MS_DOCK_POS_RIGHT)
		cfg->dock_pos = MS_DOCK_POS_BOTTOM;
	if (cfg->font_family[0] == '\0')
		copy_str(cfg->font_family, sizeof(cfg->font_family), "Roboto");

	cfg->font_size = clamp_int(cfg->font_size, 11, 20);
	cfg->icon_size = clamp_int(cfg->icon_size, 13, 24);
	cfg->bar_height = clamp_int(cfg->bar_height, 28, 54);
	cfg->dock_height = clamp_int(cfg->dock_height, 36, 76);
	cfg->margin_top = clamp_int(cfg->margin_top, 0, 24);
	cfg->margin_side = clamp_int(cfg->margin_side, 0, 36);
	cfg->island_radius = clamp_int(cfg->island_radius, 0, 26);
	cfg->chip_radius = clamp_int(cfg->chip_radius, 4, 22);
	cfg->module_gap = clamp_int(cfg->module_gap, 2, 18);
	cfg->chip_pad_x = clamp_int(cfg->chip_pad_x, 6, 20);
	cfg->icon_out_size = clamp_int(cfg->icon_out_size, 128, 1024);
	if (cfg->icon_plate < MS_PLATE_SMART ||
	    cfg->icon_plate > MS_PLATE_DARK)
		cfg->icon_plate = MS_PLATE_SMART;
	if (cfg->icon_style != MS_ICON_STYLE_COLOR &&
	    cfg->icon_style != MS_ICON_STYLE_MATERIAL)
		cfg->icon_style = MS_ICON_STYLE_COLOR;
	if (cfg->icon_scan_interval != 15 && cfg->icon_scan_interval != 30 &&
	    cfg->icon_scan_interval != 45 && cfg->icon_scan_interval != 60)
		cfg->icon_scan_interval = 30;
	if (cfg->ui_lang != MS_LANG_ZH_CN && cfg->ui_lang != MS_LANG_EN)
		cfg->ui_lang = MS_LANG_ZH_CN;

	cfg->bar_alpha = clamp_double(cfg->bar_alpha, 0.25, 1.00);
	cfg->chip_alpha = clamp_double(cfg->chip_alpha, 0.30, 1.00);
	cfg->border_alpha = clamp_double(cfg->border_alpha, 0.00, 0.45);
	cfg->chroma_boost = clamp_double(cfg->chroma_boost, 0.60, 1.40);
	cfg->surface_tint = clamp_double(cfg->surface_tint, 0.04, 0.45);
	cfg->blur_noise = clamp_double(cfg->blur_noise, 0.00, 0.15);
	cfg->blur_saturation = clamp_double(cfg->blur_saturation, 0.80, 2.50);
	cfg->wall_luma = clamp_double(cfg->wall_luma, 0.00, 1.00);

	cfg->kbd_repeat_delay = clamp_int(cfg->kbd_repeat_delay, 80, 800);
	cfg->kbd_repeat_rate = clamp_int(cfg->kbd_repeat_rate, 10, 80);
	cfg->mouse_accel = clamp_double(cfg->mouse_accel, -1.00, 1.00);
	cfg->mouse_scroll = clamp_double(cfg->mouse_scroll, 0.30, 3.00);
	cfg->touchpad_accel = clamp_double(cfg->touchpad_accel, -1.00, 1.00);
	cfg->disp_scale = clamp_double(cfg->disp_scale, 0.50, 3.00);
	cfg->disp_brightness = clamp_int(cfg->disp_brightness, 10, 100);
	cfg->disp_contrast = clamp_int(cfg->disp_contrast, 0, 100);
	cfg->night_temp = clamp_int(cfg->night_temp, 2700, 6500);
	cfg->disp_saturation = clamp_double(cfg->disp_saturation, 0.50, 1.80);
	cfg->win_radius = clamp_int(cfg->win_radius, 0, 28);
	cfg->win_gaps = clamp_int(cfg->win_gaps, 0, 32);
	cfg->win_col_width = clamp_double(cfg->win_col_width, 0.33, 1.00);
	if (cfg->win_center_col < MS_CENTER_NEVER ||
	    cfg->win_center_col > MS_CENTER_ALWAYS)
		cfg->win_center_col = MS_CENTER_NEVER;
	if (cfg->notify_timeout_sec != 0 && cfg->notify_timeout_sec != 3 &&
	    cfg->notify_timeout_sec != 5 && cfg->notify_timeout_sec != 8)
		cfg->notify_timeout_sec = 3;
	if (cfg->wall_kind != MS_WALL_STATIC && cfg->wall_kind != MS_WALL_LIVE)
		cfg->wall_kind = MS_WALL_STATIC;
	if (cfg->wall_rotate_min != 2 && cfg->wall_rotate_min != 6 &&
	    cfg->wall_rotate_min != 10 && cfg->wall_rotate_min != 20 &&
	    cfg->wall_rotate_min != 30)
		cfg->wall_rotate_min = 10;
}

int ms_config_dir(char *buf, size_t cap)
{
	char *dir;
	int ret;

	if (!buf || cap == 0)
		return -EINVAL;
	dir = g_build_filename(g_get_user_config_dir(), MS_APP_NAME, NULL);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		ret = -EIO;
		/* 创建配置目录失败，释放路径后返回 */
		goto out_free;
	}
	ret = copy_str(buf, cap, dir);
out_free:
	/* 释放 GLib 拼接的目录字符串 */
	g_free(dir);
	return ret;
}

static void read_int_key(GKeyFile *kf, const char *grp, const char *key,
			 int *out)
{
	if (g_key_file_has_key(kf, grp, key, NULL))
		*out = g_key_file_get_integer(kf, grp, key, NULL);
}

static void read_double_key(GKeyFile *kf, const char *grp, const char *key,
			    double *out)
{
	if (g_key_file_has_key(kf, grp, key, NULL))
		*out = g_key_file_get_double(kf, grp, key, NULL);
}

/* 读取全部枚举型配置项，未知字符串统一静默回落到安全默认值 */
static void read_enums(GKeyFile *kf, struct ms_config *cfg)
{
	char *str;

	str = g_key_file_get_string(kf, "theme", "mode", NULL);
	if (str) {
		if (strcmp(str, "light") == 0)
			cfg->theme_mode = MS_THEME_LIGHT;
		else if (strcmp(str, "auto") == 0)
			cfg->theme_mode = MS_THEME_AUTO;
		else
			cfg->theme_mode = MS_THEME_DARK;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "layout", "bar_style", NULL);
	if (str) {
		if (strcmp(str, "fullbar") == 0)
			cfg->bar_style = MS_BAR_FULLBAR;
		else
			cfg->bar_style = MS_BAR_ISLANDS;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "layout", "ws_mode", NULL);
	if (str) {
		if (strcmp(str, "niri") == 0)
			cfg->ws_mode = MS_WS_NIRI;
		else if (strcmp(str, "preview") == 0)
			cfg->ws_mode = MS_WS_PREVIEW;
		else
			cfg->ws_mode = MS_WS_AUTO;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "layout", "ws_style", NULL);
	if (str) {
		if (strcmp(str, "full") == 0)
			cfg->ws_style = MS_WS_STYLE_FULL;
		else if (strcmp(str, "hidden") == 0)
			cfg->ws_style = MS_WS_STYLE_HIDDEN;
		else
			cfg->ws_style = MS_WS_STYLE_COMPACT;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "layout", "dock_mode", NULL);
	if (str) {
		if (strcmp(str, "autohide") == 0)
			cfg->dock_mode = MS_DOCK_AUTOHIDE;
		else if (strcmp(str, "hidden") == 0)
			cfg->dock_mode = MS_DOCK_HIDDEN;
		else
			cfg->dock_mode = MS_DOCK_ALWAYS;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "layout", "dock_pos", NULL);
	if (str) {
		if (strcmp(str, "left") == 0)
			cfg->dock_pos = MS_DOCK_POS_LEFT;
		else if (strcmp(str, "right") == 0)
			cfg->dock_pos = MS_DOCK_POS_RIGHT;
		else
			cfg->dock_pos = MS_DOCK_POS_BOTTOM;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "ui", "language", NULL);
	if (str) {
		if (strcmp(str, "en") == 0)
			cfg->ui_lang = MS_LANG_EN;
		else
			cfg->ui_lang = MS_LANG_ZH_CN;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "theme", "wall_kind", NULL);
	if (str) {
		if (strcmp(str, "live") == 0)
			cfg->wall_kind = MS_WALL_LIVE;
		else
			cfg->wall_kind = MS_WALL_STATIC;
		g_free(str);
	}

	str = g_key_file_get_string(kf, "icons", "style", NULL);
	if (str) {
		if (strcmp(str, "material") == 0 || strcmp(str, "1") == 0)
			cfg->icon_style = MS_ICON_STYLE_MATERIAL;
		else
			cfg->icon_style = MS_ICON_STYLE_COLOR;
		g_free(str);
	}
}

static void read_strings_and_seeds(GKeyFile *kf, struct ms_config *cfg)
{
	char *str;
	int i;

	str = g_key_file_get_string(kf, "theme", "wallpaper", NULL);
	if (str) {
		if (g_file_test(str, G_FILE_TEST_IS_REGULAR))
			copy_str(cfg->wallpaper, sizeof(cfg->wallpaper), str);
		g_free(str);
	}

	str = g_key_file_get_string(kf, "typography", "font_family", NULL);
	if (str) {
		copy_str(cfg->font_family, sizeof(cfg->font_family), str);
		g_free(str);
	}

	if (g_key_file_has_key(kf, "layout", "module_flags", NULL)) {
		int flags = g_key_file_get_integer(kf, "layout",
						   "module_flags", NULL);
		int ver = 1;

		read_int_key(kf, "layout", "config_version", &ver);
		if (flags >= 0) {
			cfg->module_flags = (unsigned int)flags;
			/* 旧版配置自动迁移新增与变更的默认开关 */
			if (ver < 2)
				cfg->module_flags |= MS_MOD_MIC |
						     MS_MOD_BOTTOM_DOCK;
			if (ver < 3)
				cfg->module_flags |= MS_MOD_NATURAL_SCROLL;
			if (ver < 4)
				cfg->module_flags &= ~MS_MOD_WINDOW;
			if (ver < 5)
				cfg->module_flags |= MS_MOD_NOTIF |
						     MS_MOD_CLIPBOARD |
						     MS_MOD_DEVICES;
			if (ver < 6)
				cfg->module_flags |= MS_MOD_BLUETOOTH |
						     MS_MOD_UPDATES;
		}
	}

	for (i = 0; i < MS_SEED_COUNT; ++i) {
		char key[16];
		unsigned int ur;
		unsigned int ug;
		unsigned int ub;

		snprintf(key, sizeof(key), "color%d", i + 1);
		str = g_key_file_get_string(kf, "palette", key, NULL);
		if (str && sscanf(str, "#%2x%2x%2x", &ur, &ug, &ub) == 3) {
			cfg->seeds[i].r = (uint8_t)ur;
			cfg->seeds[i].g = (uint8_t)ug;
			cfg->seeds[i].b = (uint8_t)ub;
		}
		g_free(str);
	}
}

static void read_wallpaper_keys(GKeyFile *kf, struct ms_config *cfg)
{
	char *s;

	if (g_key_file_has_key(kf, "wallpaper", "auto_rotate", NULL))
		cfg->wall_auto_rotate = g_key_file_get_boolean(
			kf, "wallpaper", "auto_rotate", NULL);
	read_int_key(kf, "wallpaper", "rotate_minutes", &cfg->wall_rotate_min);

	s = g_key_file_get_string(kf, "theme", "live_wallpaper", NULL);
	if (s) {
		if (g_file_test(s, G_FILE_TEST_IS_DIR))
			copy_str(cfg->live_wallpaper,
				 sizeof(cfg->live_wallpaper), s);
		g_free(s);
	}
	s = g_key_file_get_string(kf, "theme", "live_preview", NULL);
	if (s) {
		if (g_file_test(s, G_FILE_TEST_IS_REGULAR))
			copy_str(cfg->live_preview,
				 sizeof(cfg->live_preview), s);
		g_free(s);
	}
	s = g_key_file_get_string(kf, "wallpaper", "static_dir", NULL);
	if (s) {
		if (g_file_test(s, G_FILE_TEST_IS_DIR))
			copy_str(cfg->static_wall_dir,
				 sizeof(cfg->static_wall_dir), s);
		g_free(s);
	}
	s = g_key_file_get_string(kf, "wallpaper", "steam_we_dir", NULL);
	if (s) {
		copy_str(cfg->steam_we_dir, sizeof(cfg->steam_we_dir), s);
		g_free(s);
	}
	s = g_key_file_get_string(kf, "wallpaper", "steam_we_assets", NULL);
	if (s) {
		copy_str(cfg->steam_we_assets, sizeof(cfg->steam_we_assets), s);
		g_free(s);
	}
}

/*
 * ms_config_load_from - 从 INI 文件加载配置并执行全字段安全钳制
 *
 * 先填入 ms_config_defaults() 再逐段覆盖，确保旧版配置文件缺少新增键时平滑
 * 升级；文件不存在视为首次运行返回 0。读取完成后必定调用 ms_config_clamp()
 * 兜底，防止手动编辑 settings.ini 引入越界尺寸、非法枚举或 NaN 浮点值。
 */
int ms_config_load_from(const char *path, struct ms_config *cfg)
{
	GKeyFile *kf;
	GError *err = NULL;
	int ret = 0;

	if (!path || !cfg)
		return -EINVAL;
	ms_config_defaults(cfg);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return 0;

	kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, &err)) {
		g_clear_error(&err);
		ret = -EIO;
		/* INI 解析失败，释放 GKeyFile 并保留默认值 */
		goto out_free;
	}

	read_enums(kf, cfg);
	read_strings_and_seeds(kf, cfg);

	read_int_key(kf, "typography", "font_size", &cfg->font_size);
	read_int_key(kf, "typography", "icon_size", &cfg->icon_size);
	read_int_key(kf, "layout", "bar_height", &cfg->bar_height);
	read_int_key(kf, "layout", "dock_height", &cfg->dock_height);
	read_int_key(kf, "layout", "margin_top", &cfg->margin_top);
	read_int_key(kf, "layout", "margin_side", &cfg->margin_side);
	read_int_key(kf, "layout", "island_radius", &cfg->island_radius);
	read_int_key(kf, "layout", "chip_radius", &cfg->chip_radius);
	read_int_key(kf, "layout", "module_gap", &cfg->module_gap);
	read_int_key(kf, "layout", "chip_pad_x", &cfg->chip_pad_x);

	read_double_key(kf, "glass", "bar_alpha", &cfg->bar_alpha);
	read_double_key(kf, "glass", "chip_alpha", &cfg->chip_alpha);
	read_double_key(kf, "glass", "border_alpha", &cfg->border_alpha);
	read_double_key(kf, "theme", "chroma_boost", &cfg->chroma_boost);
	read_double_key(kf, "theme", "surface_tint", &cfg->surface_tint);
	read_double_key(kf, "glass", "blur_noise", &cfg->blur_noise);
	read_double_key(kf, "glass", "blur_saturation",
			&cfg->blur_saturation);
	read_double_key(kf, "palette", "wall_luma", &cfg->wall_luma);
	read_int_key(kf, "icons", "output_size", &cfg->icon_out_size);
	read_int_key(kf, "icons", "scan_interval", &cfg->icon_scan_interval);
	if (g_key_file_has_key(kf, "icons", "plate_style", NULL)) {
		int ps = g_key_file_get_integer(kf, "icons",
						"plate_style", NULL);
		cfg->icon_plate = (enum ms_plate_style)ps;
	}

	read_int_key(kf, "system", "kbd_repeat_delay", &cfg->kbd_repeat_delay);
	read_int_key(kf, "system", "kbd_repeat_rate", &cfg->kbd_repeat_rate);
	read_double_key(kf, "system", "mouse_accel", &cfg->mouse_accel);
	if (g_key_file_has_key(kf, "system", "mouse_flat", NULL))
		cfg->mouse_flat = g_key_file_get_boolean(kf, "system",
							 "mouse_flat", NULL);
	read_double_key(kf, "system", "mouse_scroll", &cfg->mouse_scroll);
	read_double_key(kf, "system", "touchpad_accel", &cfg->touchpad_accel);
	{
		char *s = g_key_file_get_string(kf, "system",
						"disp_output", NULL);

		if (s) {
			copy_str(cfg->disp_output, sizeof(cfg->disp_output), s);
			g_free(s);
		}
		s = g_key_file_get_string(kf, "system", "disp_mode", NULL);
		if (s) {
			copy_str(cfg->disp_mode, sizeof(cfg->disp_mode), s);
			g_free(s);
		}
	}
	read_double_key(kf, "system", "disp_scale", &cfg->disp_scale);
	read_int_key(kf, "system", "disp_brightness", &cfg->disp_brightness);
	read_int_key(kf, "system", "disp_contrast", &cfg->disp_contrast);
	read_int_key(kf, "system", "night_temp", &cfg->night_temp);
	read_double_key(kf, "system", "disp_saturation", &cfg->disp_saturation);
	read_int_key(kf, "system", "win_radius", &cfg->win_radius);
	read_int_key(kf, "system", "win_gaps", &cfg->win_gaps);
	read_double_key(kf, "system", "win_col_width", &cfg->win_col_width);
	if (g_key_file_has_key(kf, "system", "win_center_col", NULL)) {
		int cc = g_key_file_get_integer(kf, "system",
						"win_center_col", NULL);
		cfg->win_center_col = (enum ms_center_col)cc;
	}
	read_int_key(kf, "system", "notify_timeout", &cfg->notify_timeout_sec);
	read_wallpaper_keys(kf, cfg);

	ms_config_clamp(cfg);
out_free:
	/* 释放临时 INI 解析器句柄 */
	g_key_file_free(kf);
	return ret;
}

static const char *theme_mode_name(enum ms_theme_mode mode)
{
	switch (mode) {
	case MS_THEME_LIGHT:
		return "light";
	case MS_THEME_AUTO:
		return "auto";
	default:
		return "dark";
	}
}

static const char *ws_mode_name(enum ms_ws_mode mode)
{
	switch (mode) {
	case MS_WS_NIRI:
		return "niri";
	case MS_WS_PREVIEW:
		return "preview";
	default:
		return "auto";
	}
}

static const char *ws_style_name(enum ms_ws_style style)
{
	switch (style) {
	case MS_WS_STYLE_FULL:
		return "full";
	case MS_WS_STYLE_HIDDEN:
		return "hidden";
	default:
		return "compact";
	}
}

static const char *dock_mode_name(enum ms_dock_mode mode)
{
	switch (mode) {
	case MS_DOCK_AUTOHIDE:
		return "autohide";
	case MS_DOCK_HIDDEN:
		return "hidden";
	default:
		return "always";
	}
}

static const char *dock_pos_name(enum ms_dock_pos pos)
{
	switch (pos) {
	case MS_DOCK_POS_LEFT:
		return "left";
	case MS_DOCK_POS_RIGHT:
		return "right";
	default:
		return "bottom";
	}
}

/*
 * ms_config_save_to - 将完整内存配置序列化为分层 INI 并原子写入磁盘
 *
 * 按 theme/layout/typography/glass/icons/ui/system/wallpaper/palette 九个逻辑
 * 分组写出，自动递归创建父目录并借助 g_key_file_save_to_file 原子落盘，
 * 避免多守护进程并发读取 settings.ini 时出现半写内容。
 */
int ms_config_save_to(const char *path, const struct ms_config *cfg)
{
	GKeyFile *kf;
	char *dir;
	int i;
	int ret = 0;

	if (!path || !cfg)
		return -EINVAL;

	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	g_free(dir);

	kf = g_key_file_new();
	g_key_file_set_string(kf, "theme", "mode",
			      theme_mode_name(cfg->theme_mode));
	if (cfg->wallpaper[0] != '\0')
		g_key_file_set_string(kf, "theme", "wallpaper",
				      cfg->wallpaper);
	g_key_file_set_string(kf, "theme", "wall_kind",
			      cfg->wall_kind == MS_WALL_LIVE ?
			      "live" : "static");
	if (cfg->live_wallpaper[0] != '\0')
		g_key_file_set_string(kf, "theme", "live_wallpaper",
				      cfg->live_wallpaper);
	if (cfg->live_preview[0] != '\0')
		g_key_file_set_string(kf, "theme", "live_preview",
				      cfg->live_preview);
	g_key_file_set_double(kf, "theme", "chroma_boost", cfg->chroma_boost);
	g_key_file_set_double(kf, "theme", "surface_tint", cfg->surface_tint);

	g_key_file_set_string(kf, "layout", "bar_style",
			      cfg->bar_style == MS_BAR_FULLBAR ?
			      "fullbar" : "islands");
	g_key_file_set_integer(kf, "layout", "config_version", 6);
	g_key_file_set_string(kf, "layout", "ws_mode",
			      ws_mode_name(cfg->ws_mode));
	g_key_file_set_string(kf, "layout", "ws_style",
			      ws_style_name(cfg->ws_style));
	g_key_file_set_string(kf, "layout", "dock_mode",
			      dock_mode_name(cfg->dock_mode));
	g_key_file_set_string(kf, "layout", "dock_pos",
			      dock_pos_name(cfg->dock_pos));
	g_key_file_set_integer(kf, "layout", "module_flags",
			       (int)cfg->module_flags);
	g_key_file_set_integer(kf, "layout", "bar_height", cfg->bar_height);
	g_key_file_set_integer(kf, "layout", "dock_height", cfg->dock_height);
	g_key_file_set_integer(kf, "layout", "margin_top", cfg->margin_top);
	g_key_file_set_integer(kf, "layout", "margin_side", cfg->margin_side);
	g_key_file_set_integer(kf, "layout", "island_radius",
			       cfg->island_radius);
	g_key_file_set_integer(kf, "layout", "chip_radius", cfg->chip_radius);
	g_key_file_set_integer(kf, "layout", "module_gap", cfg->module_gap);
	g_key_file_set_integer(kf, "layout", "chip_pad_x", cfg->chip_pad_x);

	g_key_file_set_string(kf, "typography", "font_family",
			      cfg->font_family);
	g_key_file_set_integer(kf, "typography", "font_size", cfg->font_size);
	g_key_file_set_integer(kf, "typography", "icon_size", cfg->icon_size);

	g_key_file_set_double(kf, "glass", "bar_alpha", cfg->bar_alpha);
	g_key_file_set_double(kf, "glass", "chip_alpha", cfg->chip_alpha);
	g_key_file_set_double(kf, "glass", "border_alpha", cfg->border_alpha);
	g_key_file_set_double(kf, "glass", "blur_noise", cfg->blur_noise);
	g_key_file_set_double(kf, "glass", "blur_saturation",
			      cfg->blur_saturation);
	g_key_file_set_integer(kf, "icons", "output_size", cfg->icon_out_size);
	g_key_file_set_integer(kf, "icons", "scan_interval",
			       cfg->icon_scan_interval);
	g_key_file_set_integer(kf, "icons", "plate_style",
			       (int)cfg->icon_plate);
	g_key_file_set_string(kf, "icons", "style",
			      cfg->icon_style == MS_ICON_STYLE_MATERIAL ?
			      "material" : "color");
	g_key_file_set_string(kf, "ui", "language",
			      cfg->ui_lang == MS_LANG_EN ? "en" : "zh_CN");

	g_key_file_set_integer(kf, "system", "kbd_repeat_delay",
			       cfg->kbd_repeat_delay);
	g_key_file_set_integer(kf, "system", "kbd_repeat_rate",
			       cfg->kbd_repeat_rate);
	g_key_file_set_double(kf, "system", "mouse_accel", cfg->mouse_accel);
	g_key_file_set_boolean(kf, "system", "mouse_flat", cfg->mouse_flat);
	g_key_file_set_double(kf, "system", "mouse_scroll", cfg->mouse_scroll);
	g_key_file_set_double(kf, "system", "touchpad_accel",
			      cfg->touchpad_accel);
	if (cfg->disp_output[0] != '\0')
		g_key_file_set_string(kf, "system", "disp_output",
				      cfg->disp_output);
	if (cfg->disp_mode[0] != '\0')
		g_key_file_set_string(kf, "system", "disp_mode",
				      cfg->disp_mode);
	g_key_file_set_double(kf, "system", "disp_scale", cfg->disp_scale);
	g_key_file_set_integer(kf, "system", "disp_brightness",
			       cfg->disp_brightness);
	g_key_file_set_integer(kf, "system", "disp_contrast",
			       cfg->disp_contrast);
	g_key_file_set_integer(kf, "system", "night_temp", cfg->night_temp);
	g_key_file_set_double(kf, "system", "disp_saturation",
			      cfg->disp_saturation);
	g_key_file_set_integer(kf, "system", "win_radius", cfg->win_radius);
	g_key_file_set_integer(kf, "system", "win_gaps", cfg->win_gaps);
	g_key_file_set_double(kf, "system", "win_col_width",
			      cfg->win_col_width);
	g_key_file_set_integer(kf, "system", "win_center_col",
			       (int)cfg->win_center_col);
	g_key_file_set_integer(kf, "system", "notify_timeout",
			       cfg->notify_timeout_sec);

	g_key_file_set_boolean(kf, "wallpaper", "auto_rotate",
			       cfg->wall_auto_rotate);
	g_key_file_set_integer(kf, "wallpaper", "rotate_minutes",
			       cfg->wall_rotate_min);
	if (cfg->static_wall_dir[0] != '\0')
		g_key_file_set_string(kf, "wallpaper", "static_dir",
				      cfg->static_wall_dir);
	if (cfg->steam_we_dir[0] != '\0')
		g_key_file_set_string(kf, "wallpaper", "steam_we_dir",
				      cfg->steam_we_dir);
	if (cfg->steam_we_assets[0] != '\0')
		g_key_file_set_string(kf, "wallpaper", "steam_we_assets",
				      cfg->steam_we_assets);

	g_key_file_set_double(kf, "palette", "wall_luma", cfg->wall_luma);
	for (i = 0; i < MS_SEED_COUNT; ++i) {
		char key[16];
		char hex[16];

		snprintf(key, sizeof(key), "color%d", i + 1);
		snprintf(hex, sizeof(hex), "#%02x%02x%02x",
			 cfg->seeds[i].r, cfg->seeds[i].g, cfg->seeds[i].b);
		g_key_file_set_string(kf, "palette", key, hex);
	}

	if (!g_key_file_save_to_file(kf, path, NULL))
		ret = -EIO;
	g_key_file_free(kf);
	return ret;
}

int ms_config_load(struct ms_config *cfg)
{
	char dir[MS_PATH_MAX];
	char path[MS_PATH_MAX];
	int ret;

	ret = ms_config_dir(dir, sizeof(dir));
	if (ret != 0)
		return ret;
	if (snprintf(path, sizeof(path), "%s/settings.ini", dir) >=
	    (int)sizeof(path))
		return -ENAMETOOLONG;
	return ms_config_load_from(path, cfg);
}

int ms_config_save(const struct ms_config *cfg)
{
	char dir[MS_PATH_MAX];
	char path[MS_PATH_MAX];
	int ret;

	ret = ms_config_dir(dir, sizeof(dir));
	if (ret != 0)
		return ret;
	if (snprintf(path, sizeof(path), "%s/settings.ini", dir) >=
	    (int)sizeof(path))
		return -ENAMETOOLONG;
	return ms_config_save_to(path, cfg);
}

/*
 * extract_plasma_image - 从 KDE Plasma 配置单行中提取有效壁纸本地路径
 *
 * 同时兼容普通路径与 `file://` URI（处理空格/中文百分号编码），并核验文件存在。
 */
static bool extract_plasma_image(const char *line, char *buf, size_t cap)
{
	const char *val;
	char *decoded = NULL;
	char *trimmed;
	bool ok = false;

	if (!g_str_has_prefix(line, "Image="))
		return false;
	val = line + 6;
	trimmed = g_strstrip(g_strdup(val));
	if (g_str_has_prefix(trimmed, "file://"))
		decoded = g_filename_from_uri(trimmed, NULL, NULL);
	else
		decoded = g_strdup(trimmed);

	if (decoded && g_file_test(decoded, G_FILE_TEST_IS_REGULAR)) {
		if (copy_str(buf, cap, decoded) == 0)
			ok = true;
	}
	g_free(decoded);
	g_free(trimmed);
	return ok;
}

int ms_detect_plasma_wallpaper(char *buf, size_t cap)
{
	char *rc_path;
	char *content = NULL;
	char **lines = NULL;
	int i;
	int ret = -ENOENT;

	if (!buf || cap == 0)
		return -EINVAL;
	buf[0] = '\0';

	rc_path = g_build_filename(g_get_user_config_dir(),
				   "plasma-org.kde.plasma.desktop-appletsrc",
				   NULL);
	if (!g_file_get_contents(rc_path, &content, NULL, NULL)) {
		/* 未找到 Plasma 配置文件，返回 -ENOENT */
		goto out_free_path;
	}

	lines = g_strsplit(content, "\n", -1);
	for (i = 0; lines[i]; ++i) {
		if (extract_plasma_image(lines[i], buf, cap)) {
			ret = 0;
			break;
		}
	}

	g_strfreev(lines);
	g_free(content);
out_free_path:
	/* 释放 Plasma 配置文件路径字符串 */
	g_free(rc_path);
	return ret;
}

bool ms_config_effective_dark(const struct ms_config *cfg)
{
	if (!cfg)
		return true;
	if (cfg->theme_mode == MS_THEME_DARK)
		return true;
	if (cfg->theme_mode == MS_THEME_LIGHT)
		return false;
	/* 自动模式：壁纸平均相对亮度低于 0.52 时启用深色主题 */
	return cfg->wall_luma < 0.52;
}

const char *ms_config_active_preview(const struct ms_config *cfg)
{
	if (!cfg)
		return "";
	if (cfg->wall_kind == MS_WALL_LIVE && cfg->live_preview[0] != '\0')
		return cfg->live_preview;
	return cfg->wallpaper;
}

bool ms_strip_deleted_suffix(char *path)
{
	static const char suffix[] = " (deleted)";
	size_t slen = sizeof(suffix) - 1;
	size_t len;

	if (!path)
		return false;
	len = strlen(path);
	if (len <= slen || strcmp(path + len - slen, suffix) != 0)
		return false;
	/* 若磁盘上不存在带后缀的同名文件，说明是内核标记的已替换旧二进制 */
	if (access(path, F_OK) == 0)
		return false;
	path[len - slen] = '\0';
	return true;
}

void ms_self_exe_path(char *buf, size_t cap, bool avoid_test_bin)
{
	ssize_t n;

	if (!buf || cap == 0)
		return;
	n = readlink("/proc/self/exe", buf, cap - 1);
	if (n > 0 && (size_t)n < cap) {
		buf[n] = '\0';
		ms_strip_deleted_suffix(buf);
		if (!avoid_test_bin || !strstr(buf, "test_core"))
			return;
	}
	snprintf(buf, cap, "%s", MS_APP_NAME);
}
