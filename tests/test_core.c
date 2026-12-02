/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <assert.h>
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>

#include "../src/config.h"
#include "../src/default_apps.h"
#include "../src/dock_model.h"
#include "../src/i18n.h"
#include "../src/icon_watch.h"
#include "../src/icons.h"
#include "../src/keybinds.h"
#include "../src/niri_ws.h"
#include "../src/palette.h"
#include "../src/panel_core.h"
#include "../src/render.h"
#include "../src/shell_ipc.h"
#include "../src/shot_core.h"
#include "../src/sys_ctrl.h"
#include "../src/thumbs.h"
#include "../src/win_key.h"

/* 生成测试用确定性 PNG（含双主色渐变与高对比点缀，无随机源） */
static int make_test_png(const char *path, uint8_t r1, uint8_t g1, uint8_t b1,
			 uint8_t r2, uint8_t g2, uint8_t b2)
{
	GdkPixbuf *pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 32, 32);
	guchar *px = gdk_pixbuf_get_pixels(pb);
	int stride = gdk_pixbuf_get_rowstride(pb);
	int x;
	int y;
	gboolean ok;

	for (y = 0; y < 32; ++y) {
		for (x = 0; x < 32; ++x) {
			guchar *p = px + y * stride + x * 3;

			if (y < 20) {
				p[0] = r1;
				p[1] = g1;
				p[2] = b1;
			} else {
				p[0] = r2;
				p[1] = g2;
				p[2] = b2;
			}
		}
	}
	ok = gdk_pixbuf_save(pb, path, "png", NULL, NULL);
	g_object_unref(pb);
	return ok ? 0 : -EIO;
}

static void assert_palette_wcag(const struct ms_palette *p)
{
	assert(ms_rgb_contrast_ratio(p->primary, p->on_primary) >= 4.5);
	assert(ms_rgb_contrast_ratio(p->primary_container,
				     p->on_primary_container) >= 4.5);
	assert(ms_rgb_contrast_ratio(p->secondary_container,
				     p->on_secondary_container) >= 4.5);
	assert(ms_rgb_contrast_ratio(p->tertiary_container,
				     p->on_tertiary_container) >= 4.5);
	assert(ms_rgb_contrast_ratio(p->surface_container,
				     p->on_surface) >= 4.5);
	assert(ms_rgb_contrast_ratio(p->surface_container,
				     p->on_surface_variant) >= 4.5);
}

static void test_config_roundtrip_and_bounds(const char *tmp_dir)
{
	struct ms_config a;
	struct ms_config b;
	char *ini_path = g_build_filename(tmp_dir, "中文 目录",
					  "settings.ini", NULL);

	ms_config_defaults(&a);
	assert(strcmp(a.font_family, "Roboto") == 0);
	assert(a.icon_out_size == 480);
	assert(a.dock_height == 54);
	assert(a.kbd_repeat_delay == 120);
	/* 顶栏左上角聚焦窗口标题默认关闭 */
	assert((a.module_flags & MS_MOD_WINDOW) == 0);
	a.theme_mode = MS_THEME_LIGHT;
	a.bar_style = MS_BAR_FULLBAR;
	a.font_size = 99;
	a.dock_height = 999;
	a.kbd_repeat_delay = 10;
	a.mouse_accel = 5.0;
	a.bar_alpha = 0.05;
	snprintf(a.font_family, sizeof(a.font_family), "Roboto");
	snprintf(a.disp_output, sizeof(a.disp_output), "HDMI-A-1");
	snprintf(a.disp_mode, sizeof(a.disp_mode), "1920x1080@75.000");

	ms_config_clamp(&a);
	assert(a.font_size == 20);
	assert(a.dock_height == 76);
	assert(a.kbd_repeat_delay == 80);
	assert(a.mouse_accel >= 0.99 && a.mouse_accel <= 1.01);
	assert(a.bar_alpha >= 0.25 && a.bar_alpha <= 0.251);

	assert(ms_config_save_to(ini_path, &a) == 0);
	assert(ms_config_load_from(ini_path, &b) == 0);
	assert(b.theme_mode == MS_THEME_LIGHT);
	assert(b.bar_style == MS_BAR_FULLBAR);
	assert(b.font_size == 20);
	assert(b.dock_height == 76);
	assert(b.kbd_repeat_delay == 80);
	assert(strcmp(b.disp_output, "HDMI-A-1") == 0);
	assert(strcmp(b.disp_mode, "1920x1080@75.000") == 0);
	assert(strcmp(b.font_family, "Roboto") == 0);

	/* 缺失文件应安全回退默认配置 */
	assert(ms_config_load_from("/tmp/nonexistent-ms-99999.ini", &b) == 0);
	assert(b.theme_mode == MS_THEME_DARK);
	assert(b.bar_style == MS_BAR_ISLANDS);

	/* v3 旧配置迁移：自动清除顶栏聚焦窗口标题开关 */
	{
		char *v3_path = g_build_filename(tmp_dir, "v3.ini", NULL);
		const char *v3_txt = "[layout]\nconfig_version=3\n"
				     "module_flags=6135\n";

		assert(g_file_set_contents(v3_path, v3_txt, -1, NULL));
		assert(ms_config_load_from(v3_path, &b) == 0);
		assert((b.module_flags & MS_MOD_WINDOW) == 0);
		g_free(v3_path);
	}

	g_free(ini_path);
}

static void test_palette_sampling_and_wcag(const char *tmp_dir)
{
	char *img_cjk = g_build_filename(tmp_dir, "测试 壁纸.png", NULL);
	char *img_gray = g_build_filename(tmp_dir, "gray.png", NULL);
	struct ms_config cfg;
	struct ms_palette pal;
	struct ms_rgb seeds[MS_SEED_COUNT];
	double luma = 0.0;

	/* 深海蓝 + 暖橙桃色双主色图像 */
	assert(make_test_png(img_cjk, 52, 108, 198, 255, 168, 112) == 0);
	assert(ms_palette_sample_image(img_cjk, seeds, &luma) == 0);
	assert(luma > 0.2 && luma < 0.8);
	/* 主色应偏蓝（B 通道大于 R 通道） */
	assert(seeds[0].b > seeds[0].r);

	/* 纯灰图无有效彩色像素应返回 -ENODATA */
	assert(make_test_png(img_gray, 128, 128, 128, 80, 80, 80) == 0);
	assert(ms_palette_sample_image(img_gray, seeds, &luma) == -ENODATA);

	/* 无效路径返回 -ENOENT */
	assert(ms_palette_sample_image("/no/such/wallpaper.png",
				       seeds, NULL) == -ENOENT);

	/* 极端高亮纯黄种子在 Dark 与 Light 下均必须满足 WCAG >= 4.5 */
	ms_config_defaults(&cfg);
	cfg.seeds[0] = (struct ms_rgb){ 255, 245, 40 };
	cfg.seeds[1] = (struct ms_rgb){ 40, 255, 240 };
	cfg.seeds[2] = (struct ms_rgb){ 255, 120, 220 };

	cfg.theme_mode = MS_THEME_DARK;
	assert(ms_palette_generate(&cfg, &pal) == 0);
	assert(pal.dark);
	assert_palette_wcag(&pal);

	cfg.theme_mode = MS_THEME_LIGHT;
	assert(ms_palette_generate(&cfg, &pal) == 0);
	assert(!pal.dark);
	assert_palette_wcag(&pal);

	/* Auto 模式：暗图选深色，亮图选浅色 */
	cfg.theme_mode = MS_THEME_AUTO;
	cfg.wall_luma = 0.25;
	assert(ms_config_effective_dark(&cfg));
	cfg.wall_luma = 0.78;
	assert(!ms_config_effective_dark(&cfg));

	g_free(img_cjk);
	g_free(img_gray);
}

static void test_render_outputs(const char *tmp_dir)
{
	struct ms_config cfg;
	struct ms_palette pal;
	char *out_dir = g_build_filename(tmp_dir, "out", NULL);
	char *p_colors = g_build_filename(out_dir, "waybar/colors.css", NULL);
	char *p_style = g_build_filename(out_dir, "waybar/style.css", NULL);
	char *p_json = g_build_filename(out_dir, "waybar/config.jsonc", NULL);
	char *p_gsvg = g_build_filename(out_dir, "waybar/google-logo.svg",
					NULL);
	char *p_dock = g_build_filename(out_dir, "waybar/dock.jsonc", NULL);
	char *p_dcss = g_build_filename(out_dir, "waybar/dock.css", NULL);
	char *p_kdl = g_build_filename(out_dir, "niri/material-shell.kdl",
				       NULL);
	char *p_mako = g_build_filename(out_dir, "mako/config", NULL);
	char *txt = NULL;

	/* 1. 分离式胶囊岛 + Dark + 麦克风 + 底部任务栏 */
	ms_config_defaults(&cfg);
	cfg.bar_style = MS_BAR_ISLANDS;
	cfg.theme_mode = MS_THEME_DARK;
	cfg.ws_mode = MS_WS_PREVIEW;
	ms_palette_generate(&cfg, &pal);
	assert(ms_render_all_to(out_dir, &cfg, &pal) == 0);

	assert(g_file_get_contents(p_colors, &txt, NULL, NULL));
	assert(strstr(txt, "@define-color ms_primary ") != NULL);
	g_clear_pointer(&txt, g_free);

	assert(g_file_get_contents(p_style, &txt, NULL, NULL));
	assert(strstr(txt, "background-color: transparent;") != NULL);
	assert(strstr(txt, ".modules-center") != NULL);
	assert(strstr(txt, "google-logo.svg") != NULL);
	assert(strstr(txt, "#pulseaudio.mic.source-muted") != NULL);
	g_clear_pointer(&txt, g_free);

	assert(g_file_get_contents(p_gsvg, &txt, NULL, NULL));
	assert(strstr(txt, "google_svg__a") != NULL);
	g_clear_pointer(&txt, g_free);

	assert(g_file_get_contents(p_json, &txt, NULL, NULL));
	assert(strstr(txt, "\"custom/ws-compact\"") != NULL);
	assert(strstr(txt, "\"custom/material-shell\"") != NULL);
	assert(strstr(txt, "--launcher") != NULL);
	assert(strstr(txt, "\"pulseaudio#mic\"") != NULL);
	assert(strstr(txt, "{:%H:%M") != NULL);
	assert(strstr(txt, "\"tooltip\": false") != NULL);
	assert(strstr(txt, "tooltip-format") == NULL);
	assert(strstr(txt, "--calendar") != NULL);
	assert(strstr(txt, ">memory</span> {usage}%") != NULL);
	assert(strstr(txt, ">speed</span> {percentage}%") != NULL);
	g_clear_pointer(&txt, g_free);

	assert(g_file_get_contents(p_dock, &txt, NULL, NULL));
	assert(strstr(txt, "\"position\": \"bottom\"") != NULL);
	g_clear_pointer(&txt, g_free);
	assert(g_file_test(p_dcss, G_FILE_TEST_IS_REGULAR));

	/* 2. 整条磨砂通栏 + Light + Niri 原生 + 底部 wlr/taskbar + 系统配置 */
	cfg.bar_style = MS_BAR_FULLBAR;
	cfg.theme_mode = MS_THEME_LIGHT;
	cfg.ws_mode = MS_WS_NIRI;
	cfg.dock_height = 64;
	cfg.kbd_repeat_delay = 140;
	cfg.mouse_accel = 0.25;
	snprintf(cfg.disp_output, sizeof(cfg.disp_output), "HDMI-A-1");
	snprintf(cfg.disp_mode, sizeof(cfg.disp_mode), "1920x1080@75.000");
	ms_palette_generate(&cfg, &pal);
	assert(ms_render_all_to(out_dir, &cfg, &pal) == 0);

	assert(g_file_get_contents(p_style, &txt, NULL, NULL));
	assert(strstr(txt, "background-color: @ms_bar_bg;") != NULL);
	g_clear_pointer(&txt, g_free);

	assert(g_file_get_contents(p_json, &txt, NULL, NULL));
	assert(strstr(txt, "\"niri/workspaces\"") != NULL);
	/* 默认含启动器右侧工具胶囊，且不把聚焦窗口标题放入 modules-left */
	assert(strstr(txt, "\"modules-left\": [\"custom/launcher\", "
			   "\"group/left-tools\", \"niri/workspaces\"]") !=
	       NULL);
	assert(strstr(txt, "\"custom/notif\"") != NULL);
	assert(strstr(txt, "\"custom/clipboard\"") != NULL);
	assert(strstr(txt, "\"custom/devices\"") != NULL);
	g_clear_pointer(&txt, g_free);

	assert(g_file_get_contents(p_dock, &txt, NULL, NULL));
	assert(strstr(txt, "\"wlr/taskbar\"") != NULL);
	assert(strstr(txt, "\"format\": \"{icon}\"") != NULL);
	assert(strstr(txt, "\"on-click\": \"activate\"") != NULL);
	assert(strstr(txt, "\"on-click-right\": \"close\"") != NULL);
	assert(strstr(txt, "custom/dock-1") == NULL);
	g_clear_pointer(&txt, g_free);

	/* material-shell.kdl 仅同步视觉主题，绝不把快捷键硬编码进源码 */
	assert(g_file_get_contents(p_kdl, &txt, NULL, NULL));
	assert(strstr(txt, "background-effect") != NULL);
	assert(strstr(txt, "blur true") != NULL);
	assert(strstr(txt, "binds {") == NULL);
	assert(strstr(txt, "material-shell-(calendar|launcher|dock|panel)") !=
	       NULL);
	assert(strstr(txt, "place-within-backdrop true") != NULL);
	assert(strstr(txt, "draw-border-with-background false") != NULL);
	assert(strstr(txt, "repeat-delay 140") != NULL);
	assert(strstr(txt, "output \"HDMI-A-1\"") != NULL);
	assert(strstr(txt, "mode \"1920x1080@75.000\"") != NULL);
	g_clear_pointer(&txt, g_free);

	/* mako 通知配置：圆角、历史留存、勿扰模式与 Material 3 动态配色 */
	assert(g_file_get_contents(p_mako, &txt, NULL, NULL));
	assert(strstr(txt, "default-timeout=3000") != NULL);
	assert(strstr(txt, "max-history=50") != NULL);
	assert(strstr(txt, "[mode=do-not-disturb]") != NULL);
	assert(strstr(txt, "ignore-timeout=1") != NULL);
	assert(strstr(txt, "border-radius=20") != NULL);
	assert(strstr(txt, "[urgency=high]") != NULL);
	g_clear_pointer(&txt, g_free);

	/* 3. 关闭底部任务栏开关应移除 dock.jsonc */
	cfg.module_flags &= ~MS_MOD_BOTTOM_DOCK;
	assert(ms_render_all_to(out_dir, &cfg, &pal) == 0);
	assert(!g_file_test(p_dock, G_FILE_TEST_EXISTS));

	/* 4. Niri 会话环境变量探测 */
	{
		const char *orig = g_getenv("NIRI_SOCKET");
		char *saved = orig ? g_strdup(orig) : NULL;

		g_unsetenv("NIRI_SOCKET");
		assert(!ms_is_niri_session());
		g_setenv("NIRI_SOCKET", "/tmp/niri-test.sock", TRUE);
		assert(ms_is_niri_session());
		if (saved) {
			g_setenv("NIRI_SOCKET", saved, TRUE);
			g_free(saved);
		} else {
			g_unsetenv("NIRI_SOCKET");
		}
	}

	g_free(out_dir);
	g_free(p_colors);
	g_free(p_style);
	g_free(p_json);
	g_free(p_gsvg);
	g_free(p_dock);
	g_free(p_dcss);
	g_free(p_kdl);
	g_free(p_mako);
}

static void make_icon_case_png(const char *path, int kind)
{
	GdkPixbuf *pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, 96, 96);
	guchar *px = gdk_pixbuf_get_pixels(pb);
	int st = gdk_pixbuf_get_rowstride(pb);
	int x;
	int y;

	gdk_pixbuf_fill(pb, 0x00000000);
	for (y = 0; y < 96; ++y) {
		for (x = 0; x < 96; ++x) {
			guchar *p = px + y * st + x * 4;
			double dx = (x - 47.5) / 47.5;
			double dy = (y - 47.5) / 47.5;
			double r = dx * dx + dy * dy;

			if (kind == 0) {
				/* 标准正圆 */
				if (r <= 0.92 * 0.92) {
					p[0] = 66;
					p[1] = 133;
					p[2] = 244;
					p[3] = 255;
				}
			} else if (kind == 1) {
				/* 方形 + 居中安全小 Logo */
				p[0] = 30;
				p[1] = 100;
				p[2] = 220;
				p[3] = 255;
				if (r <= 0.45 * 0.45) {
					p[0] = 255;
					p[1] = 255;
					p[2] = 255;
				}
			} else if (kind == 2) {
				/* 方形 + 贴近四角的超大 Logo（切圆会裁切） */
				p[0] = 30;
				p[1] = 100;
				p[2] = 220;
				p[3] = 255;
				if (x >= 8 && x <= 87 && y >= 8 && y <= 87 &&
				    (x < 20 || x > 75 || y < 20 || y > 75)) {
					p[0] = 255;
					p[1] = 230;
					p[2] = 60;
				}
			} else if (kind == 4) {
				/* 圆形主体 + 两侧微凸小耳（类 kitty/KRDC） */
				double cdx = (x - 47.5) / 40.0;
				double cdy = (y - 47.5) / 40.0;

				if (cdx * cdx + cdy * cdy <= 1.0 ||
				    (y >= 40 && y <= 55 &&
				     (x <= 12 || x >= 83) &&
				     x >= 3 && x <= 92)) {
					p[0] = 52;
					p[1] = 60;
					p[2] = 74;
					p[3] = 255;
				}
			} else if (kind == 5) {
				/* 圆形主体 + 双长触角高亮彩标（类 Waydroid） */
				double cdx = (x - 47.5) / 36.0;
				double cdy = (y - 58.0) / 36.0;
				bool in_disk = cdx * cdx + cdy * cdy <= 1.0;
				bool ant1 = y >= 4 && y <= 36 &&
					    abs((x - 24) * 2 - (y - 4)) <= 4;
				bool ant2 = y >= 4 && y <= 36 &&
					    abs((71 - x) * 2 - (y - 4)) <= 4;

				if (in_disk || ant1 || ant2) {
					if (y < 58) {
						p[0] = 61;
						p[1] = 219;
						p[2] = 133;
					} else {
						p[0] = 255;
						p[1] = 168;
						p[2] = 0;
					}
					p[3] = 255;
				}
			} else if (kind == 6) {
				/* 纯白低饱和单色 Logo（须配深色底盘） */
				if (abs(x - y) < 8 && x > 10 && x < 86) {
					p[0] = 252;
					p[1] = 252;
					p[2] = 252;
					p[3] = 255;
				}
			} else {
				/* 纯独立斜杠 Logo（无底盘） */
				if (abs(x - y) < 8 && x > 10 && x < 86) {
					p[0] = 10;
					p[1] = 10;
					p[2] = 10;
					p[3] = 255;
				}
			}
		}
	}
	assert(gdk_pixbuf_save(pb, path, "png", NULL, NULL));
	g_object_unref(pb);
}

static void test_icon_engine(const char *tmp_dir)
{
	char *p_circ = g_build_filename(tmp_dir, "ic_circ.png", NULL);
	char *p_fit = g_build_filename(tmp_dir, "ic_fit.png", NULL);
	char *p_clip = g_build_filename(tmp_dir, "ic_clip.png", NULL);
	char *p_bare = g_build_filename(tmp_dir, "ic_bare.png", NULL);
	char *p_ears = g_build_filename(tmp_dir, "ic_ears.png", NULL);
	char *p_ant = g_build_filename(tmp_dir, "ic_ant.png", NULL);
	char *p_wlogo = g_build_filename(tmp_dir, "ic_wlogo.png", NULL);
	char *p_out = g_build_filename(tmp_dir, "ic_out_480.png", NULL);
	struct ms_icon_analysis info;
	struct ms_rgb white = { 255, 255, 255 };
	GdkPixbuf *out_pb;

	make_icon_case_png(p_circ, 0);
	make_icon_case_png(p_fit, 1);
	make_icon_case_png(p_clip, 2);
	make_icon_case_png(p_bare, 3);
	make_icon_case_png(p_ears, 4);
	make_icon_case_png(p_ant, 5);
	make_icon_case_png(p_wlogo, 6);

	assert(ms_icon_analyze(p_circ, &info) == 0);
	assert(info.shape == MS_ICON_SHAPE_CIRCLE);
	assert(info.recommended == MS_ICON_MODE_SCALE_ONLY);

	/* 圆形带微小侧凸（类 kitty / KRDC）：仅放大调整，不包圆 */
	assert(ms_icon_analyze(p_ears, &info) == 0);
	assert(info.shape == MS_ICON_SHAPE_CIRCLE);
	assert(info.recommended == MS_ICON_MODE_SCALE_ONLY);

	/* 明显双长触角突出（类 Waydroid）：判为包圆且彩标用纯白底盘 */
	assert(ms_icon_analyze(p_ant, &info) == 0);
	assert(info.shape == MS_ICON_SHAPE_BARE_LOGO);
	assert(info.recommended == MS_ICON_MODE_PLATE_LOGO);
	{
		struct ms_config cfg_p;
		struct ms_palette pal_p;
		struct ms_rgb pl;

		ms_config_defaults(&cfg_p);
		ms_palette_generate(&cfg_p, &pal_p);
		pl = ms_icon_pick_plate(&info, MS_ICON_MODE_PLATE_LOGO,
					&cfg_p, &pal_p);
		assert(pl.r == 255 && pl.g == 255 && pl.b == 255);

		/* 纯白低饱和单色标仍需深色底盘防白底消失 */
		assert(ms_icon_analyze(p_wlogo, &info) == 0);
		pl = ms_icon_pick_plate(&info, MS_ICON_MODE_PLATE_LOGO,
					&cfg_p, &pal_p);
		assert(pl.r < 80 && pl.g < 80 && pl.b < 80);
	}

	assert(ms_icon_analyze(p_fit, &info) == 0);
	assert(info.shape == MS_ICON_SHAPE_SQUARE_FIT);
	assert(info.recommended == MS_ICON_MODE_CROP_CIRCLE);

	assert(ms_icon_analyze(p_clip, &info) == 0);
	assert(info.shape == MS_ICON_SHAPE_SQUARE_CLIP);
	assert(info.recommended == MS_ICON_MODE_EXTRACT_PLATE);

	assert(ms_icon_analyze(p_bare, &info) == 0);
	assert(info.shape == MS_ICON_SHAPE_BARE_LOGO);
	assert(info.recommended == MS_ICON_MODE_PLATE_LOGO);

	/* 验证默认 480x480 输出、4x SSAA 渲染与源指纹缓存防串图 */
	{
		struct ms_config cfg;
		struct ms_palette pal;
		struct ms_app_icon_entry ent;

		ms_config_defaults(&cfg);
		ms_palette_generate(&cfg, &pal);
		memset(&ent, 0, sizeof(ent));
		snprintf(ent.icon_path, sizeof(ent.icon_path), "%s", p_bare);
		snprintf(ent.out_path, sizeof(ent.out_path), "%s", p_out);
		assert(!ms_icon_is_cached(&ent, 480));
		assert(ms_icon_auto_process_entry(&ent, &cfg, &pal,
						  false) == 0);
		assert(ent.analyzed && ent.generated && ent.compliant);
		assert(ent.check_state == MS_ICON_CHK_GENERATED);
		assert(ms_icon_verify_compliant(p_out, 480, NULL));
		assert(!ms_icon_verify_compliant(p_circ, 480, NULL));
		assert(!ms_icon_verify_compliant(p_bare, 480, NULL));
		assert(ms_icon_is_cached(&ent, 480));
		assert(!ms_icon_is_cached(&ent, 256));

		/* 二次查验应直接合规放行（防死循环） */
		assert(ms_icon_auto_process_entry(&ent, &cfg, &pal,
						  false) == 0);
		assert(ent.check_state == MS_ICON_CHK_PASSED_OUT);

		/* 更换源图标后绝不可复用旧成品（彻底防串图） */
		snprintf(ent.icon_path, sizeof(ent.icon_path), "%s", p_circ);
		assert(!ms_icon_is_cached(&ent, 480));
		assert(ms_icon_auto_process_entry(&ent, &cfg, &pal,
						  false) == 0);
		assert(ent.check_state == MS_ICON_CHK_GENERATED);
		assert(ms_icon_is_cached(&ent, 480));

		/* 若 .desktop 本身已指向 480x480 圆形图，应立即源图合规放行 */
		snprintf(ent.icon_path, sizeof(ent.icon_path), "%s", p_out);
		assert(ms_icon_auto_process_entry(&ent, &cfg, &pal,
						  false) == 0);
		assert(ent.check_state == MS_ICON_CHK_PASSED_SRC);
		assert(ent.compliant);

		out_pb = gdk_pixbuf_new_from_file(p_out, NULL);
		assert(out_pb != NULL);
		assert(gdk_pixbuf_get_width(out_pb) == 480);
		assert(gdk_pixbuf_get_height(out_pb) == 480);
		g_object_unref(out_pb);
	}
	(void)white;

	g_free(p_circ);
	g_free(p_fit);
	g_free(p_clip);
	g_free(p_bare);
	g_free(p_ears);
	g_free(p_ant);
	g_free(p_wlogo);
	g_free(p_out);
}

static void add_dummy_app(struct ms_app_icon_list *l, const char *id)
{
	struct ms_app_icon_entry *nb;

	nb = realloc(l->items, (l->count + 1) * sizeof(*nb));
	assert(nb != NULL);
	l->items = nb;
	l->cap = l->count + 1;
	memset(&l->items[l->count], 0, sizeof(*nb));
	snprintf(l->items[l->count].desktop_id,
		 sizeof(l->items[l->count].desktop_id), "%s", id);
	snprintf(l->items[l->count].app_name,
		 sizeof(l->items[l->count].app_name), "%s", id);
	++l->count;
}

static void test_theme_detect_and_preemptive_sched(void)
{
	char theme[MS_ICON_THEME_MAX];
	GPtrArray *app_dirs;
	struct ms_icon_sched sched;
	struct ms_icon_sched_stats st;
	struct ms_app_icon_list l1;
	struct ms_app_icon_list l2;
	struct ms_app_icon_entry got;
	bool is_prio = false;
	bool force = false;
	int new_cnt = 0;

	/* 动态皮肤与 XDG 菜单目录探测（无硬编码） */
	assert(ms_icon_theme_detect(theme, sizeof(theme)) == 0);
	assert(theme[0] != '\0');
	app_dirs = ms_icon_collect_app_dirs();
	assert(app_dirs != NULL && app_dirs->len >= 1);
	g_ptr_array_unref(app_dirs);

	/* 抢占式双队列：中途新应用必须暂停常规队列并优先查验，随后无缝续传 */
	ms_icon_sched_init(&sched);
	ms_icon_list_init(&l1);
	ms_icon_list_init(&l2);
	add_dummy_app(&l1, "a.desktop");
	add_dummy_app(&l1, "b.desktop");
	add_dummy_app(&l1, "c.desktop");
	assert(ms_icon_sched_sync(&sched, &l1, true, &new_cnt) == 0);
	assert(new_cnt == 0);

	/* 先处理常规队列第一项 a.desktop，余 b/c 未完成 */
	assert(ms_icon_sched_pop_next(&sched, &got, &is_prio, &force));
	assert(!is_prio && strcmp(got.desktop_id, "a.desktop") == 0);

	/* 中途菜单新出现 new1.desktop 与 new2.desktop */
	add_dummy_app(&l2, "a.desktop");
	add_dummy_app(&l2, "b.desktop");
	add_dummy_app(&l2, "c.desktop");
	add_dummy_app(&l2, "new1.desktop");
	add_dummy_app(&l2, "new2.desktop");
	assert(ms_icon_sched_sync(&sched, &l2, false, &new_cnt) == 0);
	assert(new_cnt == 2);
	ms_icon_sched_stats(&sched, &st);
	assert(st.preempting);
	assert(st.priority_pending == 2);
	assert(st.normal_pending == 2);

	/* 必须立即抢占先弹出 new1 -> new2 */
	assert(ms_icon_sched_pop_next(&sched, &got, &is_prio, &force));
	assert(is_prio && strcmp(got.desktop_id, "new1.desktop") == 0);
	assert(ms_icon_sched_pop_next(&sched, &got, &is_prio, &force));
	assert(is_prio && strcmp(got.desktop_id, "new2.desktop") == 0);

	/* 新应用全部查完后，无缝续接前面暂停的 b.desktop -> c.desktop */
	assert(ms_icon_sched_pop_next(&sched, &got, &is_prio, &force));
	assert(!is_prio && strcmp(got.desktop_id, "b.desktop") == 0);
	assert(ms_icon_sched_pop_next(&sched, &got, &is_prio, &force));
	assert(!is_prio && strcmp(got.desktop_id, "c.desktop") == 0);
	assert(!ms_icon_sched_pop_next(&sched, &got, &is_prio, &force));

	/* 30 秒周期再次巡检：常规队列为空时开启新一轮 5 个应用巡检 */
	assert(ms_icon_sched_sync(&sched, &l2, true, &new_cnt) == 0);
	assert(new_cnt == 0);
	ms_icon_sched_stats(&sched, &st);
	assert(!st.preempting && st.normal_pending == 5);

	ms_icon_list_destroy(&l1);
	ms_icon_list_destroy(&l2);
	ms_icon_sched_destroy(&sched);
}

static void test_thumbs_cache(const char *tmp_dir)
{
	char *p_rgba = g_build_filename(tmp_dir, "rgba_wall.png", NULL);
	char c_jpg[MS_PATH_MAX];
	char c_png[MS_PATH_MAX];
	GdkPixbuf *pb1;
	GdkPixbuf *pb2;

	make_icon_case_png(p_rgba, 1);
	assert(ms_thumb_cache_path(p_rgba, 152, 86, false,
				   c_jpg, sizeof(c_jpg)) == 0);
	assert(ms_thumb_cache_path(p_rgba, 48, 48, true,
				   c_png, sizeof(c_png)) == 0);

	/* RGBA 源图走 JPEG 缓存应自动合成 RGB 且精确输出 152x86 */
	pb1 = ms_thumb_load_cached(p_rgba, 152, 86, false);
	assert(pb1 != NULL);
	assert(gdk_pixbuf_get_width(pb1) == 152);
	assert(gdk_pixbuf_get_height(pb1) == 86);
	assert(g_file_test(c_jpg, G_FILE_TEST_IS_REGULAR));
	g_object_unref(pb1);

	/* 二次读取应直接命中磁盘缓存 */
	pb2 = ms_thumb_load_cached(p_rgba, 152, 86, false);
	assert(pb2 != NULL);
	assert(gdk_pixbuf_get_width(pb2) == 152);
	g_object_unref(pb2);

	/* PNG 透明缩略图缓存 */
	pb1 = ms_thumb_load_cached(p_rgba, 48, 48, true);
	assert(pb1 != NULL);
	assert(gdk_pixbuf_get_has_alpha(pb1));
	assert(g_file_test(c_png, G_FILE_TEST_IS_REGULAR));
	g_object_unref(pb1);

	/* 清理测试写入用户缓存目录的临时缩略图 */
	g_remove(c_jpg);
	g_remove(c_png);
	g_free(p_rgba);
}

static void rm_tree(const char *path)
{
	GDir *d = g_dir_open(path, 0, NULL);
	const char *name;

	if (!d) {
		g_remove(path);
		return;
	}
	while ((name = g_dir_read_name(d))) {
		char *child = g_build_filename(path, name, NULL);

		if (g_file_test(child, G_FILE_TEST_IS_DIR))
			rm_tree(child);
		else
			g_remove(child);
		g_free(child);
	}
	g_dir_close(d);
	g_rmdir(path);
}

static void test_niri_recursive_workspaces(void)
{
	bool occ[MS_NIRI_WS_MAX];
	struct ms_niri_ws_item items[16];
	struct ms_niri_ws_plan plan;
	size_t n;
	const char *j_boot =
		"[{\"id\":1,\"idx\":1,\"name\":\"1\",\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":true},"
		"{\"id\":2,\"idx\":2,\"name\":\"2\",\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false},"
		"{\"id\":3,\"idx\":3,\"name\":\"3\",\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false},"
		"{\"id\":4,\"idx\":4,\"name\":null,\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false}]";
	const char *j_extra_tail =
		"[{\"id\":1,\"idx\":1,\"name\":\"1\",\"output\":\"eDP-1\","
		"\"active_window_id\":10,\"is_focused\":false},"
		"{\"id\":7,\"idx\":7,\"name\":\"7\",\"output\":\"eDP-1\","
		"\"active_window_id\":20,\"is_focused\":true},"
		"{\"id\":8,\"idx\":8,\"name\":\"8\",\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false},"
		"{\"id\":9,\"idx\":9,\"name\":null,\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false}]";
	const char *j_gap_4_5 =
		"[{\"id\":1,\"idx\":1,\"name\":\"1\",\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false},"
		"{\"id\":2,\"idx\":2,\"name\":\"2\",\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":false},"
		"{\"id\":3,\"idx\":3,\"name\":\"3\",\"output\":\"eDP-1\","
		"\"active_window_id\":11,\"is_focused\":false},"
		"{\"id\":4,\"idx\":4,\"name\":null,\"output\":\"eDP-1\","
		"\"active_window_id\":null,\"is_focused\":true},"
		"{\"id\":5,\"idx\":5,\"name\":null,\"output\":\"eDP-1\","
		"\"active_window_id\":15,\"is_focused\":false}]";

	memset(occ, 0, sizeof(occ));
	assert(ms_niri_ws_target_count(occ, 4) == 4);
	occ[1] = true;
	occ[2] = true;
	occ[3] = true;
	/* 1..3 有窗 -> 仅保留尾部空会话 4 */
	assert(ms_niri_ws_target_count(occ, 4) == 4);
	/* 4 有窗 -> 增至 5；7 有窗 -> 仅显示 8（不出现 9/10） */
	occ[4] = true;
	assert(ms_niri_ws_target_count(occ, 5) == 5);
	occ[7] = true;
	assert(ms_niri_ws_target_count(occ, 10) == 8);

	/* 初始状态 1..4 稳定不动 */
	n = ms_niri_ws_parse_json(j_boot, items, 16);
	assert(n == 4);
	assert(ms_niri_ws_plan_reconcile(items, n, &plan) == 0);
	assert(plan.target_count == 4 && plan.name_idx == 0 &&
	       plan.unname_idx == 0 && plan.compact_from_id == 0);

	/* 7 有窗且 8 残留命名导致多出 9 -> 优先取消 8 的命名消除 9/10 */
	n = ms_niri_ws_parse_json(j_extra_tail, items, 16);
	assert(n == 4);
	assert(ms_niri_ws_plan_reconcile(items, n, &plan) == 0);
	assert(plan.target_count == 8 && plan.unname_idx == 8 &&
	       strcmp(plan.unname_ref, "8") == 0);

	/* 3 有窗、4 空着、5 有窗 -> 自动规划把 5 的窗口挪到 4 */
	n = ms_niri_ws_parse_json(j_gap_4_5, items, 16);
	assert(n == 5);
	assert(ms_niri_ws_plan_reconcile(items, n, &plan) == 0);
	assert(plan.unname_idx == 0 && plan.name_idx == 0);
	assert(plan.compact_from_id == 5 && plan.compact_from_idx == 5 &&
	       plan.compact_to_idx == 4);
}

static void test_sys_output_json_probe(void)
{
	const char *j =
		"{\"HDMI-A-1\":{\"name\":\"HDMI-A-1\",\"make\":\"HAN\","
		"\"model\":\"Q240Z-75HZ\",\"modes\":["
		"{\"width\":1920,\"height\":1080,\"refresh_rate\":60000,"
		"\"is_preferred\":true},"
		"{\"width\":1920,\"height\":1080,\"refresh_rate\":75000,"
		"\"is_preferred\":false},"
		"{\"width\":1920,\"height\":1080,\"refresh_rate\":60000,"
		"\"is_preferred\":false},"
		"{\"width\":640,\"height\":480,\"refresh_rate\":50000,"
		"\"is_preferred\":false}],"
		"\"current_mode\":1,\"logical\":{\"scale\":1.25}}}";
	struct ms_output_info outs[4];
	size_t n = ms_sys_parse_outputs_json(j, outs, 4);

	assert(n == 1);
	assert(strcmp(outs[0].name, "HDMI-A-1") == 0);
	assert(outs[0].mode_count == 3);
	assert(outs[0].max_w == 1920 && outs[0].max_h == 1080);
	assert(outs[0].min_w == 640 && outs[0].min_h == 480);
	assert(outs[0].max_refresh_mhz == 75000);
	assert(outs[0].min_refresh_mhz == 50000);
	assert(outs[0].current_w == 1920 && outs[0].current_mhz == 75000);
	assert(outs[0].current_scale > 1.24 && outs[0].current_scale < 1.26);
}

static void run_isolated_defapp_child(const char *tmp_dir)
{
	char *cfg_dir = g_build_filename(tmp_dir, "xdg-cfg", NULL);
	char *data_dir = g_build_filename(tmp_dir, "xdg-data", NULL);
	char *portal_dir = g_build_filename(cfg_dir, "xdg-desktop-portal",
					    NULL);
	char *portal_cfg = g_build_filename(portal_dir, "niri-portals.conf",
					    NULL);
	char *script = g_build_filename(tmp_dir, "我的 文档查看器.sh", NULL);
	char *fm_desk = g_build_filename(tmp_dir, "my-nautilus.desktop", NULL);
	char *mimeapps = g_build_filename(cfg_dir, "mimeapps.list", NULL);
	char out_id[MS_ICON_ID_MAX];
	char expect_pdf[256];
	char expect_doc[256];
	struct ms_defapp_list list;
	char *txt = NULL;
	int i;

	assert(g_mkdir_with_parents(portal_dir, 0755) == 0);
	assert(g_mkdir_with_parents(data_dir, 0755) == 0);
	assert(setenv("XDG_CONFIG_HOME", cfg_dir, 1) == 0);
	assert(setenv("XDG_DATA_HOME", data_dir, 1) == 0);
	/* 确保 GLib 严格使用隔离临时目录，绝不触碰真实用户配置 */
	assert(strcmp(g_get_user_config_dir(), cfg_dir) == 0);
	assert(strcmp(g_get_user_data_dir(), data_dir) == 0);

	assert(ms_defapp_meta_get(MS_DEFAPP_COUNT) == NULL);
	for (i = 0; i < MS_DEFAPP_COUNT; ++i)
		assert(ms_defapp_meta_get((enum ms_defapp_cat)i) != NULL);

	assert(g_file_set_contents(portal_cfg,
		"[preferred]\ndefault=gnome;gtk;\n"
		"org.freedesktop.impl.portal.FileChooser=kde;gtk;\n",
		-1, NULL));
	assert(g_file_set_contents(script, "#!/bin/sh\nexit 0\n", -1, NULL));
	assert(g_chmod(script, 0755) == 0);

	/* 1. 通过「其他」绑定含中文与空格的自定义脚本为文档查看器 */
	assert(ms_defapp_set_from_file(MS_DEFAPP_DOCUMENT, script,
				       out_id, sizeof(out_id)) == 0);
	assert(g_str_has_prefix(out_id, "material-shell-custom-document-"));

	snprintf(expect_pdf, sizeof(expect_pdf),
		 "application/pdf=%s", out_id);
	snprintf(expect_doc, sizeof(expect_doc),
		 "application/vnd.openxmlformats-officedocument"
		 ".wordprocessingml.document=%s", out_id);
	assert(g_file_get_contents(mimeapps, &txt, NULL, NULL));
	assert(strstr(txt, expect_pdf) != NULL);
	assert(strstr(txt, expect_doc) != NULL);
	g_clear_pointer(&txt, g_free);

	ms_defapp_list_init(&list);
	assert(ms_defapp_scan(MS_DEFAPP_DOCUMENT, &list) == 0);
	assert(list.active_idx >= 0 && (size_t)list.active_idx < list.count);
	assert(strcmp(list.items[list.active_idx].desktop_id, out_id) == 0);
	assert(list.items[list.active_idx].is_custom);
	ms_defapp_list_destroy(&list);

	/* 批量一次扫描 7 类默认应用应与单类扫描一致 */
	{
		struct ms_defapp_list all[MS_DEFAPP_COUNT];
		int c;

		for (c = 0; c < MS_DEFAPP_COUNT; ++c)
			ms_defapp_list_init(&all[c]);
		assert(ms_defapp_scan_all(all) == 0);
		assert(all[MS_DEFAPP_DOCUMENT].active_idx >= 0);
		assert(strcmp(all[MS_DEFAPP_DOCUMENT].items[
				      all[MS_DEFAPP_DOCUMENT].active_idx]
				      .desktop_id, out_id) == 0);
		for (c = 0; c < MS_DEFAPP_COUNT; ++c)
			ms_defapp_list_destroy(&all[c]);
	}

	/* 2. 通过「其他」导入外部 .desktop 设为默认文件管理器并同步门户 */
	assert(g_file_set_contents(fm_desk,
		"[Desktop Entry]\nType=Application\nName=Test Nautilus\n"
		"Exec=nautilus %U\nMimeType=inode/directory;\n"
		"Categories=Utility;FileManager;\n", -1, NULL));
	assert(ms_defapp_set_from_file(MS_DEFAPP_FILE_MANAGER, fm_desk,
				       out_id, sizeof(out_id)) == 0);
	assert(!ms_defapp_fm_is_kde());
	assert(g_file_get_contents(portal_cfg, &txt, NULL, NULL));
	assert(strstr(txt, "FileChooser=gtk;kde;") != NULL);
	g_clear_pointer(&txt, g_free);

	g_free(cfg_dir);
	g_free(data_dir);
	g_free(portal_dir);
	g_free(portal_cfg);
	g_free(script);
	g_free(fm_desk);
	g_free(mimeapps);
}

static void test_default_apps_isolated(const char *tmp_dir)
{
	pid_t pid = fork();
	int st = 0;

	assert(pid >= 0);
	if (pid == 0) {
		run_isolated_defapp_child(tmp_dir);
		_exit(0);
	}
	assert(waitpid(pid, &st, 0) == pid);
	assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void test_shot_core(const char *tmp_dir)
{
	/* 2x2 ABGR8888 合成缓冲 + Y_INVERT 转换、裁剪、PNG 落盘与冲突后缀 */
	uint32_t raw[4] = {
		0x00332211u, /* 底行左: R=0x11 G=0x22 B=0x33 */
		0x00665544u, /* 底行右: R=0x44 G=0x55 B=0x66 */
		0x00998877u, /* 顶行左: R=0x77 G=0x88 B=0x99 */
		0x00CCBBAAu, /* 顶行右: R=0xAA G=0xBB B=0xCC */
	};
	struct ms_shot_shm_desc desc;
	struct ms_shot_image img;
	struct ms_shot_image sub;
	struct ms_shot_drag drag;
	struct ms_shot_rect rc;
	char p1[MS_PATH_MAX];
	char p2[MS_PATH_MAX];
	char *shot_dir;
	GdkPixbuf *pb;

	memset(&desc, 0, sizeof(desc));
	desc.src = (const uint8_t *)raw;
	desc.format = WL_SHM_FORMAT_XBGR8888;
	desc.width = 2;
	desc.height = 2;
	desc.stride = 8;
	desc.y_invert = true;
	assert(ms_shot_convert_shm_to_argb32(&desc, &img) == 0);
	assert(img.width == 2 && img.height == 2);
	/* 翻转后第 0 行应为原第 1 行，且通道转为 0xFFRRGGBB */
	assert(img.pixels[0] == 0xFF778899u);
	assert(img.pixels[1] == 0xFFAABBCCu);
	assert(img.pixels[2] == 0xFF112233u);
	assert(img.pixels[3] == 0xFF445566u);

	/* 逻辑拖拽映射：误触单击 (<4px) 应拒绝，反向拖拽与 2x 缩放应精准映射 */
	memset(&drag, 0, sizeof(drag));
	drag.area_w = 100.0;
	drag.area_h = 50.0;
	drag.x0 = 10.0;
	drag.y0 = 10.0;
	drag.x1 = 12.0;
	drag.y1 = 12.0;
	assert(!ms_shot_calc_crop(&drag, 200, 100, &rc));

	drag.x0 = 60.0;
	drag.y0 = 40.0;
	drag.x1 = 10.0;
	drag.y1 = 10.0;
	assert(ms_shot_calc_crop(&drag, 200, 100, &rc));
	assert(rc.x == 20 && rc.y == 20 && rc.w == 100 && rc.h == 60);

	/* 图像裁剪 + 越界拒绝 */
	rc.x = 1;
	rc.y = 0;
	rc.w = 1;
	rc.h = 2;
	assert(ms_shot_crop_image(&img, &rc, &sub) == 0);
	assert(sub.width == 1 && sub.height == 2);
	assert(sub.pixels[0] == 0xFFAABBCCu);
	assert(sub.pixels[1] == 0xFF445566u);

	rc.x = 2;
	assert(ms_shot_crop_image(&img, &rc, &sub) == -EINVAL);

	/* 路径生成防重名 + PNG 落盘回读验证 */
	shot_dir = g_build_filename(tmp_dir, "shots", NULL);
	assert(ms_shot_make_path(shot_dir, p1, sizeof(p1)) == 0);
	assert(ms_shot_save_png(&sub, p1) == 0);
	pb = gdk_pixbuf_new_from_file(p1, NULL);
	assert(pb != NULL);
	assert(gdk_pixbuf_get_width(pb) == 1);
	assert(gdk_pixbuf_get_height(pb) == 2);
	g_object_unref(pb);

	assert(ms_shot_make_path(shot_dir, p2, sizeof(p2)) == 0);
	assert(strcmp(p1, p2) != 0);

	g_free(shot_dir);
	ms_shot_image_free(&sub);
	ms_shot_image_free(&img);
}

static void make_dock_win(struct ms_dock_win *w, const char *id,
			  const char *app_id, const char *title, bool focused)
{
	memset(w, 0, sizeof(*w));
	snprintf(w->id, sizeof(w->id), "%s", id);
	snprintf(w->app_id, sizeof(w->app_id), "%s", app_id);
	snprintf(w->title, sizeof(w->title), "%s", title);
	w->focused = focused;
}

static void test_dock_grouping_and_focus(void)
{
	struct ms_dock_win wins[8];
	struct ms_dock_group_list gl;
	uint64_t sig1;
	uint64_t sig2;

	make_dock_win(&wins[0], "36", "QQ", "QQ", false);
	make_dock_win(&wins[1], "44", "kitty", "kitty - htop", false);
	make_dock_win(&wins[2], "99", "v2rayN", "v2rayN", false);
	make_dock_win(&wins[3], "4", "Kitty", "kitty - main", false);
	make_dock_win(&wins[4], "28", "kitty", "kitty - dev", true);
	make_dock_win(&wins[5], "121", "Chatgpt", "ChatGPT", false);
	make_dock_win(&wins[6], "901", "", "Unnamed A", false);
	make_dock_win(&wins[7], "902", "", "Unnamed B", false);

	ms_dock_group_list_init(&gl);
	assert(ms_dock_build_groups(wins, 8, NULL, &gl) == 0);
	/* 3 个 kitty 合并为 1 组，其余独立，共 6 组 */
	assert(gl.count == 6);
	assert(strcmp(gl.items[0].key, "qq") == 0 && gl.items[0].count == 1);
	assert(!ms_dock_group_show_badge(&gl.items[0]));

	assert(strcmp(gl.items[1].key, "kitty") == 0);
	assert(gl.items[1].count == 3);
	assert(ms_dock_group_show_badge(&gl.items[1]));
	assert(gl.items[1].focused && gl.items[1].focused_idx == 1);
	/* 组内按数字窗口 ID 稳定升序：4 -> 28 -> 44 */
	assert(strcmp(gl.items[1].wins[0].id, "4") == 0);
	assert(strcmp(gl.items[1].wins[1].id, "28") == 0);
	assert(strcmp(gl.items[1].wins[2].id, "44") == 0);

	/* 聚焦 28 时左键循环到 44，右键关闭目标为当前聚焦窗口 28 */
	assert(strcmp(ms_dock_group_pick_focus_id(&gl.items[1], "4"),
		      "44") == 0);
	assert(strcmp(ms_dock_group_pick_close_id(&gl.items[1], "4"),
		      "28") == 0);

	/* 未聚焦组优先恢复上次活跃会话，无记录回退首窗口 */
	gl.items[1].focused = false;
	gl.items[1].focused_idx = -1;
	assert(strcmp(ms_dock_group_pick_focus_id(&gl.items[1], "44"),
		      "44") == 0);
	assert(strcmp(ms_dock_group_pick_focus_id(&gl.items[1], NULL),
		      "4") == 0);
	assert(strcmp(ms_dock_group_pick_close_id(&gl.items[1], "44"),
		      "44") == 0);

	/* 空 app_id 窗口不得错误合并 */
	assert(strcmp(gl.items[4].key, "win:901") == 0);
	assert(strcmp(gl.items[5].key, "win:902") == 0);

	/* 仅标题变化不影响任务栏视觉签名；聚焦或数量变化须改变签名 */
	sig1 = ms_dock_groups_visual_sig(&gl);
	snprintf(wins[4].title, sizeof(wins[4].title), "kitty - vim");
	assert(ms_dock_build_groups(wins, 8, NULL, &gl) == 0);
	/* gl 在上面修改过 focused=false，重算基线签名再测纯标题变更 */
	sig1 = ms_dock_groups_visual_sig(&gl);
	snprintf(wins[4].title, sizeof(wins[4].title), "kitty - build");
	assert(ms_dock_build_groups(wins, 8, NULL, &gl) == 0);
	sig2 = ms_dock_groups_visual_sig(&gl);
	assert(sig1 == sig2);

	wins[4].focused = false;
	assert(ms_dock_build_groups(wins, 8, NULL, &gl) == 0);
	assert(ms_dock_groups_visual_sig(&gl) != sig1);

	ms_dock_group_list_destroy(&gl);
}

static void test_dock_order_and_drag(const char *tmp_dir)
{
	struct ms_dock_win wins[4];
	struct ms_dock_group_list gl;
	struct ms_dock_order ord;
	struct ms_dock_order loaded;
	const char *vis_reordered[] = { "v2rayn", "qq", "kitty" };
	double mids[4] = { 25.0, 79.0, 133.0, 187.0 };
	char *ord_path = g_build_filename(tmp_dir, "dock-order.txt", NULL);
	char *missing = g_build_filename(tmp_dir, "missing-order.txt", NULL);

	make_dock_win(&wins[0], "1", "QQ", "QQ", false);
	make_dock_win(&wins[1], "2", "kitty", "k1", false);
	make_dock_win(&wins[2], "3", "v2rayN", "v2", false);
	make_dock_win(&wins[3], "4", "kitty", "k2", false);

	ms_dock_group_list_init(&gl);
	ms_dock_order_init(&ord);
	ms_dock_order_init(&loaded);

	assert(ms_dock_order_load_from(missing, &loaded) == 0);
	assert(loaded.count == 0);

	/* 预置含已关闭应用 "closed_app" 的排序，重排可见项不得破坏其槽位 */
	assert(g_file_set_contents(ord_path,
				   "qq\nclosed_app\nkitty\nv2rayn\n",
				   -1, NULL));
	assert(ms_dock_order_load_from(ord_path, &ord) == 0);
	assert(ord.count == 4);
	assert(ms_dock_order_apply_visible(&ord, vis_reordered, 3));
	assert(strcmp(ord.keys[0], "v2rayn") == 0);
	assert(strcmp(ord.keys[1], "closed_app") == 0);
	assert(strcmp(ord.keys[2], "qq") == 0);
	assert(strcmp(ord.keys[3], "kitty") == 0);

	/* 单步 move 与持久化回读 */
	assert(ms_dock_order_move(&ord, "kitty", "v2rayn"));
	assert(strcmp(ord.keys[0], "kitty") == 0);
	assert(!ms_dock_order_move(&ord, "kitty", "kitty"));
	assert(ms_dock_order_save_to(ord_path, &ord) == 0);
	assert(ms_dock_order_load_from(ord_path, &loaded) == 0);
	assert(loaded.count == 4);
	assert(strcmp(loaded.keys[0], "kitty") == 0);
	assert(strcmp(loaded.keys[1], "v2rayn") == 0);

	/* 按自定义排序构建分组后应严格遵循持久化顺序 */
	assert(ms_dock_build_groups(wins, 4, &loaded, &gl) == 0);
	assert(gl.count == 3);
	assert(strcmp(gl.items[0].key, "kitty") == 0 && gl.items[0].count == 2);
	assert(strcmp(gl.items[1].key, "v2rayn") == 0);
	assert(strcmp(gl.items[2].key, "qq") == 0);

	/* 拖拽槽位滞后阈值：边界 52px 处 ±2px 内防抖，越过死区即平稳换位 */
	assert(ms_dock_calc_drag_slot(mids, 4, 0, 53.0) == 0);
	assert(ms_dock_calc_drag_slot(mids, 4, 0, 55.0) == 1);
	assert(ms_dock_calc_drag_slot(mids, 4, 1, 54.0) == 1);
	assert(ms_dock_calc_drag_slot(mids, 4, 1, 49.0) == 0);
	assert(ms_dock_calc_drag_slot(mids, 4, 0, -20.0) == 0);
	assert(ms_dock_calc_drag_slot(mids, 4, 0, 500.0) == 3);

	/* 边缘钳位：绝不允许图标越出任务栏左右边缘线 */
	assert(ms_dock_clamp_drag_x(-120.0, 0.0, 320.0) == 0.0);
	assert(ms_dock_clamp_drag_x(160.5, 0.0, 320.0) == 160.5);
	assert(ms_dock_clamp_drag_x(999.0, 0.0, 320.0) == 320.0);
	assert(ms_dock_clamp_drag_x(50.0, 10.0, 5.0) == 10.0);

	/* 帧率无关指数缓动：单调收敛且在吸附阈值内精确归零 */
	{
		double v = 56.0;
		int step;

		assert(ms_dock_anim_step(v, 0.0, 0.0, 18.0, 0.25) == 56.0);
		v = ms_dock_anim_step(v, 0.0, 1.0 / 75.0, 18.0, 0.25);
		assert(v > 0.0 && v < 56.0);
		for (step = 0; step < 60; ++step)
			v = ms_dock_anim_step(v, 0.0, 1.0 / 75.0, 18.0, 0.25);
		assert(v == 0.0);
	}

	ms_dock_group_list_destroy(&gl);
	ms_dock_order_destroy(&ord);
	ms_dock_order_destroy(&loaded);
	g_free(ord_path);
	g_free(missing);
}

struct test_ipc_srv {
	int	listen_fd;
	char	got[64];
};

static gpointer test_ipc_server_fn(gpointer data)
{
	struct test_ipc_srv *s = data;
	int cfd = accept(s->listen_fd, NULL, NULL);
	ssize_t n;

	if (cfd < 0)
		return NULL;
	n = read(cfd, s->got, sizeof(s->got) - 1);
	if (n > 0) {
		s->got[n] = '\0';
		if (write(cfd, "ok\n", 3) < 0)
			s->got[0] = '\0';
	}
	close(cfd);
	return NULL;
}

static void test_shell_ipc_roundtrip(const char *tmp_dir)
{
	char path_buf[MS_PATH_MAX];
	char resp[32];
	char *sock_path = g_build_filename(tmp_dir, "test-shell.sock", NULL);
	char *missing = g_build_filename(tmp_dir, "no-such.sock", NULL);
	struct sockaddr_un addr;
	struct test_ipc_srv srv;
	GThread *th;

	assert(ms_shell_sock_path(NULL, 0) == -EINVAL);
	assert(ms_shell_sock_path(path_buf, sizeof(path_buf)) == 0);
	assert(strstr(path_buf, "material-shell-daemon") != NULL);
	assert(ms_shell_pid_path(path_buf, sizeof(path_buf)) == 0);
	assert(strstr(path_buf, "shell-daemon.pid") != NULL);

	assert(!ms_shell_ipc_send_to(missing, "ping", resp, sizeof(resp)));
	assert(!ms_shell_ipc_send_to(sock_path, "", resp, sizeof(resp)));

	memset(&srv, 0, sizeof(srv));
	srv.listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	assert(srv.listen_fd >= 0);
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	assert(bind(srv.listen_fd, (struct sockaddr *)&addr,
		    sizeof(addr)) == 0);
	assert(listen(srv.listen_fd, 4) == 0);

	th = g_thread_new("test-ipc", test_ipc_server_fn, &srv);
	assert(ms_shell_ipc_send_to(sock_path, "calendar",
				    resp, sizeof(resp)));
	g_thread_join(th);
	close(srv.listen_fd);
	unlink(sock_path);

	assert(strcmp(srv.got, "calendar\n") == 0);
	assert(strcmp(resp, "ok") == 0);
	ms_trim_heap();

	g_free(sock_path);
	g_free(missing);
}

static void test_i18n_and_config_ext(const char *tmp_dir)
{
	struct ms_config cfg;
	struct ms_config loaded;
	struct ms_palette pal;
	char *ini = g_build_filename(tmp_dir, "ext-settings.ini", NULL);
	char *mako_dir = g_build_filename(tmp_dir, "mako-out", NULL);
	char *mako_cfg = g_build_filename(mako_dir, "mako", "config", NULL);
	char *mako_txt = NULL;

	ms_config_defaults(&cfg);
	assert(cfg.icon_scan_interval == 30);
	assert(cfg.ui_lang == MS_LANG_ZH_CN);
	assert(cfg.notify_timeout_sec == 3);

	/* 非 15/30/45/60 间隔回正为 30 秒，非 0/3/5/8 通知时长回正为 3 秒 */
	cfg.icon_scan_interval = 22;
	cfg.notify_timeout_sec = 7;
	ms_config_clamp(&cfg);
	assert(cfg.icon_scan_interval == 30);
	assert(cfg.notify_timeout_sec == 3);

	cfg.icon_scan_interval = 45;
	cfg.ui_lang = MS_LANG_EN;
	cfg.notify_timeout_sec = 8;
	assert(ms_config_save_to(ini, &cfg) == 0);
	assert(ms_config_load_from(ini, &loaded) == 0);
	assert(loaded.icon_scan_interval == 45);
	assert(loaded.ui_lang == MS_LANG_EN);
	assert(loaded.notify_timeout_sec == 8);

	/* 通知设置生成 mako 配置（8 秒 与 不通知） */
	ms_palette_generate(&loaded, &pal);
	assert(ms_render_all_to(mako_dir, &loaded, &pal) == 0);
	assert(g_file_get_contents(mako_cfg, &mako_txt, NULL, NULL));
	assert(strstr(mako_txt, "default-timeout=8000") != NULL);
	assert(strstr(mako_txt, "invisible=0") != NULL);
	g_clear_pointer(&mako_txt, g_free);

	loaded.notify_timeout_sec = 0;
	assert(ms_render_all_to(mako_dir, &loaded, &pal) == 0);
	assert(g_file_get_contents(mako_cfg, &mako_txt, NULL, NULL));
	assert(strstr(mako_txt, "invisible=1") != NULL);
	g_clear_pointer(&mako_txt, g_free);

	/* 双语切换验证 */
	ms_i18n_set_lang(MS_LANG_ZH_CN);
	assert(!ms_i18n_is_en());
	assert(strcmp(ms_tr("简体中文", "English"), "简体中文") == 0);
	ms_i18n_set_lang(MS_LANG_EN);
	assert(ms_i18n_is_en());
	assert(strcmp(ms_tr("简体中文", "English"), "English") == 0);
	ms_i18n_set_lang(MS_LANG_ZH_CN);

	g_free(mako_cfg);
	g_free(mako_dir);
	g_free(ini);
}

static void test_keybinds_engine(const char *tmp_dir)
{
	struct ms_keybind_list list;
	struct ms_keybind_list reloaded;
	struct ms_keybind kb;
	char norm[MS_KB_COMBO_MAX];
	char *kdl = g_build_filename(tmp_dir, "test-config.kdl", NULL);
	char *txt = NULL;
	static const char sample_kdl[] =
		"// Header comment\n"
		"prefer-no-csd\n"
		"binds {\n"
		"    Mod+Return hotkey-overlay-title=\"Open Kitty\" "
		"{ spawn \"kitty\"; }\n"
		"    Mod+Q repeat=false hotkey-overlay-title=\"Close\" "
		"{ close-window; }\n"
		"}\n"
		"// Footer marker stays intact\n";

	/* 1. 组合键规范化（含纯修饰键组合 Mod+Shift_L）与非法输入拦截 */
	assert(ms_keybind_normalize_combo("super+shift+e",
					  norm, sizeof(norm)) == 0);
	assert(strcmp(norm, "Mod+Shift+E") == 0);
	assert(ms_keybind_normalize_combo("Alt+Control+return",
					  norm, sizeof(norm)) == 0);
	assert(strcmp(norm, "Ctrl+Alt+Return") == 0);
	assert(ms_keybind_normalize_combo("Super+Shift_L",
					  norm, sizeof(norm)) == 0);
	assert(strcmp(norm, "Mod+Shift_L") == 0);
	assert(ms_keybind_normalize_combo("Super_L",
					  norm, sizeof(norm)) == 0);
	assert(strcmp(norm, "Super_L") == 0);
	assert(ms_keybind_normalize_combo("Mod+", norm, sizeof(norm)) ==
	       -EINVAL);

	/* 2. 默认预装快捷键完整性 */
	ms_keybind_list_init(&list);
	ms_keybind_list_init(&reloaded);
	assert(ms_keybinds_load_defaults(&list) == 0);
	assert(list.count >= 18);
	assert(ms_keybinds_find_conflict(&list, "super+return", -1) >= 0);
	assert(ms_keybinds_find_conflict(&list, "Mod+Return", 0) == -1);
	assert(ms_keybinds_find_conflict(&list, "Ctrl+Alt+F9", -1) == -1);

	/* 3. 目标命令转 KDL 动作（普通命令 / 管道 / 原生动作） */
	memset(&kb, 0, sizeof(kb));
	assert(ms_keybind_set_target(&kb, "/usr/bin/alacritty --hold") == 0);
	assert(kb.kind == MS_KB_SPAWN);
	assert(strcmp(kb.action, "spawn \"/usr/bin/alacritty\" \"--hold\";") ==
	       0);
	assert(ms_keybind_set_target(&kb, "echo hi | wl-copy") == 0);
	assert(kb.kind == MS_KB_SPAWN_SH);
	assert(ms_keybind_set_target(&kb, "close-window") == 0);
	assert(kb.kind == MS_KB_ACTION);
	assert(strcmp(kb.action, "close-window;") == 0);

	/* 4. KDL 解析、增删改写回且保留 binds 之外原文 */
	assert(g_file_set_contents(kdl, sample_kdl, -1, NULL));
	assert(ms_keybinds_load_kdl(kdl, &list) == 0);
	assert(list.count == 2);
	assert(strcmp(list.items[0].combo, "Mod+Return") == 0);
	assert(strcmp(list.items[0].target, "kitty") == 0);
	assert(strcmp(list.items[1].props, "repeat=false") == 0);

	memset(&kb, 0, sizeof(kb));
	snprintf(kb.combo, sizeof(kb.combo), "Ctrl+Alt+T");
	snprintf(kb.title, sizeof(kb.title), "Custom Script");
	assert(ms_keybind_set_target(&kb, "/tmp/my app.sh") == 0);
	assert(ms_keybind_list_push(&list, &kb) == 0);
	assert(ms_keybind_list_remove(&list, 1) == 0);
	assert(ms_keybinds_save_kdl(kdl, &list, false) == 0);

	assert(g_file_get_contents(kdl, &txt, NULL, NULL));
	assert(strstr(txt, "// Header comment") != NULL);
	assert(strstr(txt, "prefer-no-csd") != NULL);
	assert(strstr(txt, "// Footer marker stays intact") != NULL);
	assert(strstr(txt, "Ctrl+Alt+T") != NULL);
	assert(strstr(txt, "Mod+Q") == NULL);
	g_free(txt);

	assert(ms_keybinds_load_kdl(kdl, &reloaded) == 0);
	assert(reloaded.count == 2);
	assert(strcmp(reloaded.items[1].combo, "Ctrl+Alt+T") == 0);

	ms_keybind_list_destroy(&list);
	ms_keybind_list_destroy(&reloaded);
	g_free(kdl);
}

static void test_workspace_display_styles(const char *tmp_dir)
{
	struct ms_config cfg;
	struct ms_config loaded;
	struct ms_palette pal;
	char *ini = g_build_filename(tmp_dir, "ws-style.ini", NULL);
	char *out_dir = g_build_filename(tmp_dir, "ws-style-out", NULL);
	char *jpath = g_build_filename(out_dir, "waybar",
				       "config.jsonc", NULL);
	char *txt = NULL;

	/* 1. 默认收缩胶囊 + Niri current-only 输出校验 */
	ms_config_defaults(&cfg);
	assert(cfg.ws_style == MS_WS_STYLE_COMPACT);
	cfg.ws_mode = MS_WS_NIRI;
	ms_palette_generate(&cfg, &pal);
	assert(ms_render_all_to(out_dir, &cfg, &pal) == 0);
	assert(g_file_get_contents(jpath, &txt, NULL, NULL));
	assert(strstr(txt, "\"niri/workspaces\"") != NULL);
	assert(strstr(txt, "\"current-only\": true") != NULL);
	assert(strstr(txt, "\"format\": \"{index}/{total}\"") != NULL);
	g_free(txt);
	txt = NULL;

	/* 2. 完整列表模式持久化与输出校验（含 Preview 完整工作区组） */
	cfg.ws_style = MS_WS_STYLE_FULL;
	assert(ms_config_save_to(ini, &cfg) == 0);
	assert(ms_config_load_from(ini, &loaded) == 0);
	assert(loaded.ws_style == MS_WS_STYLE_FULL);
	assert(ms_render_all_to(out_dir, &loaded, &pal) == 0);
	assert(g_file_get_contents(jpath, &txt, NULL, NULL));
	assert(strstr(txt, "\"niri/workspaces\"") != NULL);
	assert(strstr(txt, "\"current-only\": true") == NULL);
	g_free(txt);
	txt = NULL;

	loaded.ws_mode = MS_WS_PREVIEW;
	assert(ms_render_all_to(out_dir, &loaded, &pal) == 0);
	assert(g_file_get_contents(jpath, &txt, NULL, NULL));
	assert(strstr(txt, "\"group/ws-preview\"") != NULL);
	g_free(txt);
	txt = NULL;
	loaded.ws_mode = MS_WS_NIRI;

	/* 3. 不显示模式持久化与彻底隐藏校验 */
	cfg.ws_style = MS_WS_STYLE_HIDDEN;
	assert(ms_config_save_to(ini, &cfg) == 0);
	assert(ms_config_load_from(ini, &loaded) == 0);
	assert(loaded.ws_style == MS_WS_STYLE_HIDDEN);
	assert(ms_render_all_to(out_dir, &loaded, &pal) == 0);
	assert(g_file_get_contents(jpath, &txt, NULL, NULL));
	assert(strstr(txt, "\"niri/workspaces\"") == NULL);
	assert(strstr(txt, "\"custom/ws-compact\"") == NULL);
	assert(strstr(txt, "\"group/ws-preview\"") == NULL);
	g_free(txt);

	/* 4. 越界值钳位回安全默认 */
	cfg.ws_style = (enum ms_ws_style)99;
	ms_config_clamp(&cfg);
	assert(cfg.ws_style == MS_WS_STYLE_COMPACT);

	g_free(jpath);
	g_free(out_dir);
	g_free(ini);
}

static void test_niri_dock_event_stream(void)
{
	struct ms_dock_win *wins = NULL;
	size_t n = 0;
	const char *reply =
		"{\"Ok\":{\"Windows\":["
		"{\"id\":10,\"title\":\"\\\"is_focused\\\":true {docs}\","
		"\"app_id\":\"kitty\",\"is_focused\":false,"
		"\"layout\":{\"tile_size\":[800,600]}},"
		"{\"id\":11,\"title\":\"Waybar\",\"app_id\":\"waybar\","
		"\"is_focused\":false},"
		"{\"id\":12,\"title\":\"\",\"app_id\":\"firefox\","
		"\"is_focused\":true}"
		"]}}";
	const char *ev_init =
		"{\"WindowsChanged\":{\"windows\":["
		"{\"id\":100,\"title\":\"~\",\"app_id\":\"kitty\","
		"\"is_focused\":true,\"layout\":{\"pos\":[1,1]}}"
		"]}}";
	const char *ev_open_notitle =
		"{\"WindowOpenedOrChanged\":{\"window\":{"
		"\"id\":101,\"title\":\"\",\"app_id\":\"code\","
		"\"is_focused\":true}}}";
	const char *ev_open_empty =
		"{\"WindowOpenedOrChanged\":{\"window\":{"
		"\"id\":102,\"title\":\"\",\"app_id\":null,"
		"\"is_focused\":false}}}";
	const char *ev_rename =
		"{\"WindowOpenedOrChanged\":{\"window\":{"
		"\"id\":101,\"title\":\"main.c - VS Code\","
		"\"app_id\":\"code\",\"is_focused\":true}}}";
	const char *ev_focus =
		"{\"WindowFocusChanged\":{\"id\":100}}";
	const char *ev_unfocus =
		"{\"WindowFocusChanged\":{\"id\":null}}";
	const char *ev_close =
		"{\"WindowClosed\":{\"id\":100}}";
	const char *ev_other =
		"{\"WorkspacesChanged\":{\"workspaces\":[{\"id\":1}]}}";

	/* 1. 直接 Socket {"Ok":{"Windows":[...]}} 包装解析与嵌套容错 */
	assert(ms_dock_niri_parse_windows(reply, &wins, &n) == 0);
	assert(n == 2);
	assert(strcmp(wins[0].id, "10") == 0);
	assert(!wins[0].focused);
	/* 新开窗口只要 app_id 非空即便标题暂空也立即放行，标题回退 app_id */
	assert(strcmp(wins[1].id, "12") == 0);
	assert(strcmp(wins[1].title, "firefox") == 0);
	assert(wins[1].focused);
	free(wins);
	wins = NULL;
	n = 0;

	/* 2. EventStream 增量事件：初始化/秒开/空壳/改名/聚焦/关闭 */
	assert(!ms_dock_niri_apply_event("{\"Ok\":\"Handled\"}", &wins, &n));
	assert(!ms_dock_niri_apply_event(ev_other, &wins, &n));
	assert(ms_dock_niri_apply_event(ev_init, &wins, &n));
	assert(n == 1 && strcmp(wins[0].id, "100") == 0 && wins[0].focused);

	assert(ms_dock_niri_apply_event(ev_open_notitle, &wins, &n));
	assert(n == 2 && strcmp(wins[1].id, "101") == 0);
	assert(strcmp(wins[1].title, "code") == 0);
	assert(!wins[0].focused && wins[1].focused);

	assert(!ms_dock_niri_apply_event(ev_open_empty, &wins, &n));
	assert(n == 2);

	assert(ms_dock_niri_apply_event(ev_rename, &wins, &n));
	assert(n == 2 && strcmp(wins[1].title, "main.c - VS Code") == 0);

	assert(ms_dock_niri_apply_event(ev_focus, &wins, &n));
	assert(wins[0].focused && !wins[1].focused);
	assert(!ms_dock_niri_apply_event(ev_focus, &wins, &n));

	assert(ms_dock_niri_apply_event(ev_unfocus, &wins, &n));
	assert(!wins[0].focused && !wins[1].focused);

	assert(ms_dock_niri_apply_event(ev_close, &wins, &n));
	assert(n == 1 && strcmp(wins[0].id, "101") == 0);
	free(wins);
}

static void test_icon_verified_persistent_skip(const char *tmp_dir)
{
	char *ini = g_build_filename(tmp_dir, "icon-verified.ini", NULL);
	char *src1 = g_build_filename(tmp_dir, "v_src1.png", NULL);
	char *out1 = g_build_filename(tmp_dir, "v_out1.png", NULL);
	char *src2 = g_build_filename(tmp_dir, "v_src2.png", NULL);
	struct ms_config cfg;
	struct ms_palette pal;
	struct ms_icon_verified_store st;
	struct ms_icon_verified_store st2;
	struct ms_app_icon_entry e1;
	struct ms_app_icon_entry e2;
	struct ms_app_icon_entry probe;
	struct ms_icon_sched sched;
	struct ms_icon_sched_stats ss;
	struct ms_app_icon_list l1;
	struct ms_app_icon_list l2;
	int new_cnt = 0;

	make_icon_case_png(src1, 1);
	make_icon_case_png(out1, 0);
	make_icon_case_png(src2, 0);

	ms_config_defaults(&cfg);
	ms_palette_generate(&cfg, &pal);

	memset(&e1, 0, sizeof(e1));
	snprintf(e1.desktop_id, sizeof(e1.desktop_id), "app1.desktop");
	snprintf(e1.icon_path, sizeof(e1.icon_path), "%s", src1);
	snprintf(e1.orig_icon_path, sizeof(e1.orig_icon_path), "%s", src1);
	snprintf(e1.out_path, sizeof(e1.out_path), "%s", out1);
	e1.info.shape = MS_ICON_SHAPE_SQUARE_FIT;
	e1.info.recommended = MS_ICON_MODE_CROP_CIRCLE;
	e1.info.inside_ratio = 0.96;
	e1.info.corner_ratio = 0.88;
	e1.mode = MS_ICON_MODE_CROP_CIRCLE;
	e1.check_state = MS_ICON_CHK_GENERATED;
	e1.analyzed = true;
	e1.compliant = true;
	e1.generated = true;

	/* e2 为源图直通（无成品文件）也必须支持持久核验跳过 */
	memset(&e2, 0, sizeof(e2));
	snprintf(e2.desktop_id, sizeof(e2.desktop_id), "app2.desktop");
	snprintf(e2.icon_path, sizeof(e2.icon_path), "%s", src2);
	snprintf(e2.orig_icon_path, sizeof(e2.orig_icon_path), "%s", src2);
	e2.info.shape = MS_ICON_SHAPE_CIRCLE;
	e2.info.recommended = MS_ICON_MODE_SCALE_ONLY;
	e2.mode = MS_ICON_MODE_SCALE_ONLY;
	e2.check_state = MS_ICON_CHK_PASSED_SRC;
	e2.analyzed = true;
	e2.compliant = true;

	ms_icon_verified_init(&st);
	ms_icon_verified_record(&st, &e1, &cfg, &pal, false);
	ms_icon_verified_record(&st, &e2, &cfg, &pal, false);
	st.all_verified = true;
	snprintf(st.env_sig, sizeof(st.env_sig), "test-theme|abc");
	snprintf(st.cfg_sig, sizeof(st.cfg_sig), "480|0|123");
	assert(ms_icon_verified_save_to(ini, &st) == 0);
	ms_icon_verified_destroy(&st);

	/* 1. 跨实例重启加载应完整恢复全局锁与单应用元数据 */
	ms_icon_verified_init(&st2);
	assert(ms_icon_verified_load_from(ini, &st2) == 0);
	assert(st2.all_verified);
	assert(strcmp(st2.env_sig, "test-theme|abc") == 0);

	memset(&probe, 0, sizeof(probe));
	snprintf(probe.desktop_id, sizeof(probe.desktop_id), "app1.desktop");
	/* 应用 .desktop 后 icon_path 变为 out_path，但 orig_icon_path 仍稳 */
	snprintf(probe.icon_path, sizeof(probe.icon_path), "%s", out1);
	snprintf(probe.orig_icon_path, sizeof(probe.orig_icon_path),
		 "%s", src1);
	snprintf(probe.out_path, sizeof(probe.out_path), "%s", out1);
	probe.applied = true;
	assert(ms_icon_verified_check_and_hydrate(&st2, &probe,
						  &cfg, &pal, true));
	assert(probe.analyzed && probe.compliant && !probe.manual);
	assert(probe.info.shape == MS_ICON_SHAPE_SQUARE_FIT);
	assert(probe.mode == MS_ICON_MODE_CROP_CIRCLE);

	/* 源图直通（无成品 PNG）同样命中跳过 */
	memset(&probe, 0, sizeof(probe));
	snprintf(probe.desktop_id, sizeof(probe.desktop_id), "app2.desktop");
	snprintf(probe.icon_path, sizeof(probe.icon_path), "%s", src2);
	snprintf(probe.orig_icon_path, sizeof(probe.orig_icon_path),
		 "%s", src2);
	assert(ms_icon_verified_check_and_hydrate(&st2, &probe,
						  &cfg, &pal, true));
	assert(probe.check_state == MS_ICON_CHK_PASSED_SRC);

	/* 2. 修改全局输出尺寸应使自动项失效，但手动锁定项保持受保护 */
	e1.mode = MS_ICON_MODE_PLATE_LOGO;
	e1.applied = true;
	ms_icon_verified_record(&st2, &e1, &cfg, &pal, true);
	cfg.icon_out_size = 256;

	memset(&probe, 0, sizeof(probe));
	snprintf(probe.desktop_id, sizeof(probe.desktop_id), "app2.desktop");
	snprintf(probe.icon_path, sizeof(probe.icon_path), "%s", src2);
	snprintf(probe.orig_icon_path, sizeof(probe.orig_icon_path),
		 "%s", src2);
	assert(!ms_icon_verified_check_and_hydrate(&st2, &probe,
						   &cfg, &pal, false));

	memset(&probe, 0, sizeof(probe));
	snprintf(probe.desktop_id, sizeof(probe.desktop_id), "app1.desktop");
	snprintf(probe.icon_path, sizeof(probe.icon_path), "%s", out1);
	snprintf(probe.orig_icon_path, sizeof(probe.orig_icon_path),
		 "%s", src1);
	snprintf(probe.out_path, sizeof(probe.out_path), "%s", out1);
	probe.applied = true;
	assert(ms_icon_verified_check_and_hydrate(&st2, &probe,
						  &cfg, &pal, true));
	assert(probe.manual && probe.mode == MS_ICON_MODE_PLATE_LOGO);

	/* 3. 调度器跳过已锁定项不做无意义循环，但新应用仍立即抢占 */
	ms_icon_sched_init(&sched);
	ms_icon_list_init(&l1);
	ms_icon_list_init(&l2);
	add_dummy_app(&l1, "app1.desktop");
	add_dummy_app(&l1, "app2.desktop");
	ms_icon_sched_set_verified(&sched, "app1.desktop", true);
	ms_icon_sched_set_verified(&sched, "app2.desktop", true);
	assert(ms_icon_sched_sync(&sched, &l1, true, &new_cnt) == 0);
	ms_icon_sched_stats(&sched, &ss);
	assert(ss.normal_pending == 0 && ss.verified_total == 2);

	/* 周期巡检同样 0 入队 */
	assert(ms_icon_sched_sync(&sched, &l1, true, &new_cnt) == 0);
	ms_icon_sched_stats(&sched, &ss);
	assert(ss.normal_pending == 0);

	/* 新安装 app3.desktop 立即进入高优队列并被优先弹出 */
	add_dummy_app(&l2, "app1.desktop");
	add_dummy_app(&l2, "app2.desktop");
	add_dummy_app(&l2, "app3.desktop");
	assert(ms_icon_sched_sync(&sched, &l2, true, &new_cnt) == 0);
	assert(new_cnt == 1);
	ms_icon_sched_stats(&sched, &ss);
	assert(ss.priority_pending == 1 && ss.normal_pending == 0);
	{
		bool prio = false;

		assert(ms_icon_sched_pop_next(&sched, &probe, &prio, NULL));
		assert(prio && strcmp(probe.desktop_id, "app3.desktop") == 0);
	}

	/* 强制全量重生成会清空锁定并全部入队 */
	assert(ms_icon_sched_force_all(&sched, &l2) == 0);
	ms_icon_sched_stats(&sched, &ss);
	assert(ss.verified_total == 0 && ss.normal_pending == 3);

	ms_icon_list_destroy(&l1);
	ms_icon_list_destroy(&l2);
	ms_icon_sched_destroy(&sched);
	ms_icon_verified_destroy(&st2);
	g_free(src2);
	g_free(out1);
	g_free(src1);
	g_free(ini);
}

static void write_sysfs_mock(const char *dir, const char *name,
			     const char *val)
{
	char *p = g_build_filename(dir, name, NULL);

	assert(g_mkdir_with_parents(dir, 0755) == 0);
	assert(g_file_set_contents(p, val, -1, NULL));
	g_free(p);
}

static void test_panel_core_notif_clip_devices(const char *tmp_dir)
{
	struct ms_notif_store ns;
	struct ms_notif_store ns2;
	struct ms_clip_store cs;
	struct ms_clip_store cs2;
	struct ms_dev_snapshot dev;
	char *npath = g_build_filename(tmp_dir, "notif.ini", NULL);
	char *cpath = g_build_filename(tmp_dir, "clip.ini", NULL);
	char *cdir = g_build_filename(tmp_dir, "clip_imgs", NULL);
	char *sysfs = g_build_filename(tmp_dir, "mock_usb", NULL);
	char *hub_d = g_build_filename(sysfs, "1-1", NULL);
	char *ph_d = g_build_filename(sysfs, "3-2", NULL);
	char *ph_if = g_build_filename(ph_d, "3-2:1.0", NULL);
	char *ms_d = g_build_filename(sysfs, "3-7", NULL);
	char *ms_if = g_build_filename(ms_d, "3-7:1.0", NULL);
	char *v4_ini = g_build_filename(tmp_dir, "v4.ini", NULL);
	char fbuf[32];
	const char *mako_j =
		"[{\"id\":2,\"app_name\":\"QQ\",\"summary\":\"Friend\","
		"\"body\":\"Hello World\",\"urgency\":\"normal\"},"
		"{\"id\":1,\"app_name\":\"System\",\"summary\":\"Alert\","
		"\"body\":\"Disk 90%\",\"urgency\":\"critical\"}]";
	const char *lsblk_j =
		"{\"blockdevices\":["
		"{\"name\":\"sda\",\"size\":500000000000,\"rm\":false,"
		"\"tran\":\"sata\",\"model\":\"KingFast\",\"type\":\"disk\","
		"\"children\":["
		"{\"name\":\"sda1\",\"label\":\"Data\",\"mountpoint\":"
		"\"/Server\",\"size\":500000000000,\"fsused\":200000000000,"
		"\"fsavail\":300000000000,\"fsuse%\":\"40%\",\"fstype\":"
		"\"btrfs\",\"rm\":false,\"type\":\"part\"}"
		"]},"
		"{\"name\":\"zram0\",\"mountpoint\":\"[SWAP]\","
		"\"fstype\":\"swap\",\"type\":\"disk\"},"
		"{\"name\":\"sdb\",\"size\":32000000000,\"rm\":true,"
		"\"tran\":\"usb\",\"model\":\"SanDisk\",\"type\":\"disk\","
		"\"children\":["
		"{\"name\":\"sdb1\",\"label\":\"USBKEY\",\"mountpoint\":null,"
		"\"size\":32000000000,\"fstype\":\"exfat\",\"rm\":true,"
		"\"type\":\"part\"}]}]}";
	const char *gio_txt =
		"Mount(0): Xiaomi 14\n"
		"  Type: GProxyMount\n"
		"  default_location=mtp://Xiaomi_Xiaomi_14_SN9988/\n";
	const char *adb_txt =
		"List of devices attached\n"
		"PIX9SERIAL   unauthorized usb:3-5 model:Pixel_9\n";
	const unsigned char fake_png[] = {
		0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3, 4
	};

	/* 1. 通知中心：导入 makoctl JSON、去重、删除与磁盘持久化 */
	ms_notif_store_init(&ns);
	assert(ms_notif_store_parse_mako_json(&ns, mako_j) == 2);
	assert(ns.count == 2);
	assert(strcmp(ns.items[0].app_name, "QQ") == 0);
	assert(strcmp(ns.items[0].body, "Hello World") == 0);
	assert(ns.items[1].urgency == 2);
	assert(ms_notif_store_push(&ns, "QQ", "Friend", "Hello World",
				   1, ns.items[0].ts + 1));
	assert(ns.count == 2);
	assert(ms_notif_store_save_to(npath, &ns) == 0);
	ms_notif_store_init(&ns2);
	assert(ms_notif_store_load_from(npath, &ns2) == 0);
	assert(ns2.count == 2 && strcmp(ns2.items[0].body, "Hello World") == 0);
	assert(ms_notif_store_remove(&ns2, ns2.items[0].id));
	assert(ns2.count == 1);
	ms_notif_store_destroy(&ns);
	ms_notif_store_destroy(&ns2);

	/* 2. 剪贴板：文本去重、PNG 图片缓存、置顶与持久化 */
	ms_clip_store_init(&cs);
	assert(!ms_clip_store_add_text(&cs, "   \n\t ", 100));
	assert(ms_clip_store_add_text(&cs, "hello\nmaterial-shell", 101));
	assert(ms_clip_store_add_image(&cs, fake_png, sizeof(fake_png),
				       cdir, 102));
	assert(cs.count == 2 && cs.items[0].kind == MS_CLIP_IMAGE);
	/* 重复复制旧文本应置顶且不产生重复条目 */
	assert(ms_clip_store_add_text(&cs, "hello\nmaterial-shell", 103));
	assert(cs.count == 2 && cs.items[0].kind == MS_CLIP_TEXT);
	assert(ms_clip_store_toggle_pin(&cs, cs.items[0].id));
	assert(cs.items[0].pinned);
	assert(ms_clip_store_save_to(cpath, &cs) == 0);
	ms_clip_store_init(&cs2);
	assert(ms_clip_store_load_from(cpath, &cs2) == 0);
	assert(cs2.count == 2 && cs2.items[0].pinned);
	assert(strcmp(cs2.items[0].text, "hello\nmaterial-shell") == 0);
	assert(cs2.items[1].kind == MS_CLIP_IMAGE);
	ms_clip_store_clear(&cs2, true);
	assert(cs2.count == 1 && cs2.items[0].pinned);
	ms_clip_store_destroy(&cs);
	ms_clip_store_destroy(&cs2);

	/* 3. 设备与分区：lsblk 分区 + sysfs Android 型号 + MTP/ADB 联动 */
	ms_dev_snapshot_init(&dev);
	assert(ms_dev_parse_lsblk_json(lsblk_j, &dev) == 0);
	assert(dev.part_count == 2);
	assert(strcmp(dev.parts[0].disk_model, "KingFast") == 0);
	assert(dev.parts[0].mounted && dev.parts[0].use_pct == 40);
	assert(dev.parts[1].removable && !dev.parts[1].mounted);

	write_sysfs_mock(hub_d, "idVendor", "8087\n");
	write_sysfs_mock(hub_d, "idProduct", "8008\n");
	write_sysfs_mock(hub_d, "bDeviceClass", "09\n");

	write_sysfs_mock(ph_d, "idVendor", "2717\n");
	write_sysfs_mock(ph_d, "idProduct", "ff48\n");
	write_sysfs_mock(ph_d, "bDeviceClass", "00\n");
	write_sysfs_mock(ph_d, "product", "Xiaomi 14\n");
	write_sysfs_mock(ph_d, "serial", "SN9988\n");
	write_sysfs_mock(ph_if, "bInterfaceClass", "06\n");
	write_sysfs_mock(ph_if, "interface", "MTP\n");

	write_sysfs_mock(ms_d, "idVendor", "4e53\n");
	write_sysfs_mock(ms_d, "idProduct", "5406\n");
	write_sysfs_mock(ms_d, "bDeviceClass", "00\n");
	write_sysfs_mock(ms_d, "product", "USB Mouse\n");
	write_sysfs_mock(ms_if, "bInterfaceClass", "03\n");

	assert(ms_dev_scan_usb_sysfs(sysfs, &dev) == 0);
	assert(dev.usb_count == 2);
	assert(dev.usb[0].kind == MS_USB_PHONE);
	assert(strcmp(dev.usb[0].vendor, "Xiaomi") == 0);
	assert(strcmp(dev.usb[0].product, "Xiaomi 14") == 0);
	/* 内核已暴露 class=06 MTP 接口，即使无 gvfs-mtp 也应识别为文件传输 */
	assert(dev.usb[0].conn_state == MS_CONN_MTP_READY);
	assert(dev.usb[1].kind == MS_USB_INPUT);

	/* 仅充电模式手机（无 MTP/ADB 接口）应识别为 MS_CONN_USB_ONLY */
	{
		char *ch_d = g_build_filename(sysfs, "1-4", NULL);
		struct ms_dev_snapshot dev2;

		write_sysfs_mock(ch_d, "idVendor", "22d9\n");
		write_sysfs_mock(ch_d, "idProduct", "2760\n");
		write_sysfs_mock(ch_d, "bDeviceClass", "00\n");
		write_sysfs_mock(ch_d, "product", "RMX2205\n");
		ms_dev_snapshot_init(&dev2);
		assert(ms_dev_scan_usb_sysfs(sysfs, &dev2) == 0);
		assert(dev2.usb_count == 3);
		assert(strcmp(dev2.usb[0].product, "RMX2205") == 0);
		assert(dev2.usb[0].conn_state == MS_CONN_USB_ONLY);
		ms_dev_snapshot_destroy(&dev2);
		rm_tree(ch_d);
		g_free(ch_d);
	}

	ms_dev_merge_gio_mounts(gio_txt, &dev);
	assert(dev.usb[0].conn_state == MS_CONN_MTP_READY);
	assert(strstr(dev.usb[0].mount_uri, "mtp://") != NULL);

	ms_dev_merge_adb_devices(adb_txt, &dev);
	assert(dev.usb_count == 3);
	assert(dev.usb[0].kind == MS_USB_PHONE &&
	       dev.usb[1].kind == MS_USB_PHONE);
	assert(dev.usb[0].conn_state == MS_CONN_ADB_UNAUTH ||
	       dev.usb[1].conn_state == MS_CONN_ADB_UNAUTH);

	ms_dev_format_bytes(512ULL * 1024ULL * 1024ULL * 1024ULL,
			    fbuf, sizeof(fbuf));
	assert(strcmp(fbuf, "512.0 GB") == 0);
	ms_dev_snapshot_destroy(&dev);

	/* 4. v4 -> v5 配置迁移：自动开启左上角通知/剪贴板/设备按钮 */
	{
		struct ms_config c;

		assert(g_file_set_contents(
			v4_ini,
			"[layout]\nconfig_version=4\nmodule_flags=6134\n",
			-1, NULL));
		assert(ms_config_load_from(v4_ini, &c) == 0);
		assert((c.module_flags & MS_MOD_NOTIF) != 0);
		assert((c.module_flags & MS_MOD_CLIPBOARD) != 0);
		assert((c.module_flags & MS_MOD_DEVICES) != 0);
	}

	g_free(v4_ini);
	g_free(ms_if);
	g_free(ms_d);
	g_free(ph_if);
	g_free(ph_d);
	g_free(hub_d);
	g_free(sysfs);
	g_free(cdir);
	g_free(cpath);
	g_free(npath);
}

static void test_dock_mode_and_winkey_fsm(const char *tmp_dir)
{
	struct ms_config a;
	struct ms_config b;
	struct ms_winkey_fsm fsm;
	char *ini = g_build_filename(tmp_dir, "dock_mode.ini", NULL);
	int64_t t = 1000000;

	/* 1. dock_mode 默认值、钳位与 INI 往返 */
	ms_config_defaults(&a);
	assert(a.dock_mode == MS_DOCK_ALWAYS);
	a.dock_mode = (enum ms_dock_mode)99;
	ms_config_clamp(&a);
	assert(a.dock_mode == MS_DOCK_ALWAYS);

	a.dock_mode = MS_DOCK_AUTOHIDE;
	assert(ms_config_save_to(ini, &a) == 0);
	assert(ms_config_load_from(ini, &b) == 0);
	assert(b.dock_mode == MS_DOCK_AUTOHIDE);

	a.dock_mode = MS_DOCK_HIDDEN;
	a.module_flags &= ~MS_MOD_BOTTOM_DOCK;
	assert(ms_config_save_to(ini, &a) == 0);
	assert(ms_config_load_from(ini, &b) == 0);
	assert(b.dock_mode == MS_DOCK_HIDDEN);
	assert((b.module_flags & MS_MOD_BOTTOM_DOCK) == 0);

	/* 2. 单按 Win 键状态机：轻按触发、防抖、组合键/滚轮/长按不误触 */
	ms_winkey_fsm_init(&fsm);
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t));
	assert(ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 90000));

	/* 50ms 内双设备重复上报须被防抖屏蔽 */
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t + 110000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 140000));

	/* 超过防抖窗口后右 Win 单按触发 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_RIGHTMETA, 1, t));
	assert(ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_RIGHTMETA, 0, t + 80000));

	/* Mod+X 组合键不触发 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_X, 1, t + 20000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_X, 0, t + 60000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 90000));

	/* Mod+鼠标滚轮不触发 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t));
	assert(!ms_winkey_fsm_feed(&fsm, EV_REL, REL_WHEEL, 1, t + 40000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 90000));

	/* Mod+鼠标左键拖拽不触发 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, BTN_LEFT, 1, t + 30000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, BTN_LEFT, 0, t + 60000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 90000));

	/* Ctrl+Win 组合不触发 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTCTRL, 1, t));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t + 20000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 60000));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTCTRL, 0, t + 80000));

	/* 长按超过 450ms 不触发 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t));
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 600000));

	/* 模拟设备热插拔导致非 Win 键计数残留，超时后自动复位 */
	t += 500000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_A, 1, t));
	t += MS_WINKEY_STALE_OTHER_US + 100000;
	assert(!ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 1, t));
	assert(ms_winkey_fsm_feed(&fsm, EV_KEY, KEY_LEFTMETA, 0, t + 70000));

	g_free(ini);
}

static void test_self_exe_deleted_strip(const char *tmp_dir)
{
	char buf[MS_PATH_MAX];
	char *real_del = g_build_filename(tmp_dir, "real (deleted)", NULL);

	/* 1. 内核为已替换二进制附加的 " (deleted)" 应被干净剥离 */
	snprintf(buf, sizeof(buf), "%s/material-shell (deleted)", tmp_dir);
	assert(ms_strip_deleted_suffix(buf));
	assert(g_str_has_suffix(buf, "/material-shell"));

	/* 2. 正常路径与仅后缀字符串不应被误改 */
	snprintf(buf, sizeof(buf), "%s/material-shell", tmp_dir);
	assert(!ms_strip_deleted_suffix(buf));
	snprintf(buf, sizeof(buf), " (deleted)");
	assert(!ms_strip_deleted_suffix(buf));

	/* 3. 磁盘上真实存在的同名文件不得被剥离 */
	assert(g_file_set_contents(real_del, "x", 1, NULL));
	snprintf(buf, sizeof(buf), "%s", real_del);
	assert(!ms_strip_deleted_suffix(buf));
	assert(strcmp(buf, real_del) == 0);

	/* 4. 单元测试进程启用 avoid_test_bin 时回退为 MS_APP_NAME */
	ms_self_exe_path(buf, sizeof(buf), true);
	assert(strcmp(buf, MS_APP_NAME) == 0);

	ms_self_exe_path(buf, sizeof(buf), false);
	assert(buf[0] != '\0');
	assert(!g_str_has_suffix(buf, " (deleted)"));

	g_free(real_del);
}

int main(void)
{
	char tmpl[] = "/tmp/material-shell-test-XXXXXX";
	char *tmp_dir = g_mkdtemp(tmpl);

	assert(tmp_dir != NULL);
	/* 须在主进程首次缓存 XDG 目录前 fork 子进程隔离测试默认应用写入 */
	test_default_apps_isolated(tmp_dir);
	test_config_roundtrip_and_bounds(tmp_dir);
	test_palette_sampling_and_wcag(tmp_dir);
	test_render_outputs(tmp_dir);
	test_icon_engine(tmp_dir);
	test_theme_detect_and_preemptive_sched();
	test_thumbs_cache(tmp_dir);
	test_niri_recursive_workspaces();
	test_sys_output_json_probe();
	test_shot_core(tmp_dir);
	test_dock_grouping_and_focus();
	test_dock_order_and_drag(tmp_dir);
	test_shell_ipc_roundtrip(tmp_dir);
	test_i18n_and_config_ext(tmp_dir);
	test_keybinds_engine(tmp_dir);
	test_workspace_display_styles(tmp_dir);
	test_niri_dock_event_stream();
	test_icon_verified_persistent_skip(tmp_dir);
	test_panel_core_notif_clip_devices(tmp_dir);
	test_dock_mode_and_winkey_fsm(tmp_dir);
	test_self_exe_deleted_strip(tmp_dir);
	rm_tree(tmp_dir);
	printf("ALL material-shell core tests PASSED!\n");
	return 0;
}
