/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * main.c - Material Shell 统一可执行文件入口与 CLI/守护/GUI 路由分发器
 *
 * 执行分层与启动优化：
 *   1. 首行即调用 ms_tune_allocator() 限制 glibc 多线程 Arena 膨胀。
 *   2. 快捷键高频触发的浮层切换（--launcher/--calendar/--notifications 等）
 *      在加载 GTK 与配置文件前先走 Unix 套接字快速路径，实现 <5ms 瞬时响应。
 *   3. 除动态壁纸守护需要 GPU OpenGL 渲染器外，其余常驻/设置界面默认指定轻量化
 *      Cairo GSK 后端，避免纯 UI 进程白白占用数十 MiB GPU 驱动上下文。
 */
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "calendar.h"
#include "config.h"
#include "dock.h"
#include "hub_ui.h"
#include "i18n.h"
#include "icon_watch.h"
#include "icons.h"
#include "launcher.h"
#include "niri_ws.h"
#include "palette.h"
#include "quick_panel.h"
#include "render.h"
#include "right_panel.h"
#include "screenshot.h"
#include "shell_daemon.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "wall_daemon.h"
#include "wall_fade.h"
#include "wall_lib.h"

/* 命令行开关解析快照：cli_only=true 表示执行完动作后退出而不打开设置窗口 */
struct cli_opts {
	bool		cli_only;
	bool		show_help;
	bool		sync_plasma;
	bool		toggle_theme;
	bool		do_apply;
	bool		do_launch;
	bool		do_stop;
	bool		do_deploy;
	bool		do_desktop_wall;
	bool		do_calendar;
	bool		do_notif;
	bool		do_clip;
	bool		do_devices;
	bool		do_network;
	bool		do_bluetooth;
	bool		do_audio;
	bool		do_hub;
	const char	*hub_tab;
	bool		do_launcher;
	bool		do_launcher_daemon;
	bool		do_dock;
	bool		do_dock_toggle;
	bool		do_shell_daemon;
	bool		do_auto_icons;
	bool		do_apply_icons;
	bool		do_restore_icons;
	bool		do_icon_daemon;
	bool		do_niri_ws;
	bool		do_gamma_daemon;
	bool		do_wallpaper_daemon;
	bool		do_rotate_wall;
	bool		do_shot_screen;
	bool		do_shot_region;
	bool		shot_cursor;
	bool		shot_no_copy;
	bool		shot_no_toast;
	bool		print_palette;
	bool		layout_changed;
	const char	*wallpaper;
	const char	*live_wallpaper;
	const char	*mode;
	const char	*style;
	const char	*icon_style;
	const char	*page;
	const char	*icon_src;
	const char	*icon_dst;
	const char	*fade_old;
	const char	*fade_new;
};

static void print_usage(void)
{
	printf("用法: material-shell [选项]\n\n"
	       "无动作选项直接运行将打开 Material Shell GTK4 设置中心。\n\n"
	       "选项:\n"
	       "  -h, --help                显示本帮助信息\n"
	       "  --page <页名>             直接打开指定页 (icons/layout等)\n"
	       "  --launcher                切换弹出 Material 3 应用启动器\n"
	       "  --launcher-daemon         常驻预热应用启动器（毫秒级弹出）\n"
	       "  --dock                    启动桌面底部真实运行窗口任务栏\n"
	       "  --dock-toggle             切换呼出/收回底部任务栏\n"
	       "  --shell-daemon            单进程常驻壳层 (Dock/日历/启动器)\n"
	       "  --calendar                切换弹出大号 Material 3 日历\n"
	       "  --notifications           切换弹出左上角通知中心面板\n"
	       "  --clipboard               切换弹出左上角剪贴板历史面板\n"
	       "  --devices                 切换弹出左上角设备与分区面板\n"
	       "  --network                 切换弹出右上角网络管理浮层\n"
	       "  --bluetooth               切换弹出右上角蓝牙管理浮层\n"
	       "  --audio                   切换弹出右上角音频控制浮层\n"
	       "  --hub [页名]              打开软件与系统控制中心 (Win+H)\n"
	       "  --wallpaper <路径>        从壁纸采样 Material 3 配色\n"
	       "  --live-wallpaper <目录>   切换 Wallpaper Engine 动态壁纸\n"
	       "  --wallpaper-daemon        运行自研 Wayland 动态壁纸渲染守护\n"
	       "  --rotate-wallpaper        立即按当前模式随机轮换一张壁纸\n"
	       "  --apply-wallpaper         同步将当前壁纸设为桌面壁纸\n"
	       "  --sync-plasma             同步当前 Plasma 壁纸并配色\n"
	       "  --mode <dark|light|auto>  设置深色 / 浅色 / 自动明暗\n"
	       "  --toggle-theme            在深色与浅色模式间切换\n"
	       "  --style <islands|fullbar> 切换胶囊岛 / 磨砂通栏形态\n"
	       "  --icon-style <color|material>\n"
	       "                            设置原色圆形或 Material 单色圆标\n"
	       "  --process-icon <源文件>   按三分支规则智能圆形化图标\n"
	       "  --out <目标PNG>           指定 --process-icon 输出路径\n"
	       "  --auto-icons              动态皮肤扫描并全量圆形化核验\n"
	       "  --apply-icons             生成合规圆形图标并应用到菜单\n"
	       "  --restore-icons           还原全部已覆写的菜单图标备份\n"
	       "  --icon-daemon             常驻 30 秒巡检 + 新应用抢占守护\n"
	       "  --niri-ws-daemon          Niri 工作区自动紧缩守护进程\n"
	       "  --gamma-daemon            Wayland 护眼色温与色彩 Gamma 守护\n"
	       "  --screenshot-screen       静默全屏截屏（不打断悬停浮层）\n"
	       "  --screenshot-region       冻结框选截屏（松开左键自动保存）\n"
	       "  --with-cursor             截屏时包含鼠标指针\n"
	       "  --no-copy                 截屏后不写入剪贴板\n"
	       "  --no-toast                截屏后不显示提示气泡\n"
	       "  --apply                   保存、生成并热重载顶栏与任务栏\n"
	       "  --launch-bar              生成配置并启动顶栏与底部任务栏\n"
	       "  --stop-bar                停止托管的顶栏与底部任务栏\n"
	       "  --deploy                  部署至 ~/.config/waybar & niri\n"
	       "  --print-palette           打印当前 Material 3 色板\n");
}

static int parse_args(int argc, char **argv, struct cli_opts *o)
{
	int i;

	memset(o, 0, sizeof(*o));
	for (i = 1; i < argc; ++i) {
		const char *a = argv[i];

		if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			o->show_help = true;
			o->cli_only = true;
		} else if (strcmp(a, "--page") == 0 && i + 1 < argc) {
			o->page = argv[++i];
		} else if (strcmp(a, "--launcher") == 0) {
			o->do_launcher = true;
			o->cli_only = true;
		} else if (strcmp(a, "--launcher-daemon") == 0) {
			o->do_launcher_daemon = true;
			o->cli_only = true;
		} else if (strcmp(a, "--dock") == 0) {
			o->do_dock = true;
			o->cli_only = true;
		} else if (strcmp(a, "--dock-toggle") == 0) {
			o->do_dock_toggle = true;
			o->cli_only = true;
		} else if (strcmp(a, "--shell-daemon") == 0) {
			o->do_shell_daemon = true;
			o->cli_only = true;
		} else if (strcmp(a, "--calendar") == 0) {
			o->do_calendar = true;
			o->cli_only = true;
		} else if (strcmp(a, "--notifications") == 0) {
			o->do_notif = true;
			o->cli_only = true;
		} else if (strcmp(a, "--clipboard") == 0) {
			o->do_clip = true;
			o->cli_only = true;
		} else if (strcmp(a, "--devices") == 0) {
			o->do_devices = true;
			o->cli_only = true;
		} else if (strcmp(a, "--network") == 0) {
			o->do_network = true;
			o->cli_only = true;
		} else if (strcmp(a, "--bluetooth") == 0) {
			o->do_bluetooth = true;
			o->cli_only = true;
		} else if (strcmp(a, "--audio") == 0) {
			o->do_audio = true;
			o->cli_only = true;
		} else if (strcmp(a, "--hub") == 0) {
			o->do_hub = true;
			o->cli_only = true;
			if (i + 1 < argc && argv[i + 1][0] != '-')
				o->hub_tab = argv[++i];
		} else if (strcmp(a, "--auto-icons") == 0) {
			o->do_auto_icons = true;
			o->cli_only = true;
		} else if (strcmp(a, "--apply-icons") == 0) {
			o->do_auto_icons = true;
			o->do_apply_icons = true;
			o->cli_only = true;
		} else if (strcmp(a, "--restore-icons") == 0) {
			o->do_restore_icons = true;
			o->cli_only = true;
		} else if (strcmp(a, "--icon-daemon") == 0) {
			o->do_icon_daemon = true;
			o->cli_only = true;
		} else if (strcmp(a, "--niri-ws-daemon") == 0) {
			o->do_niri_ws = true;
			o->cli_only = true;
		} else if (strcmp(a, "--gamma-daemon") == 0) {
			o->do_gamma_daemon = true;
			o->cli_only = true;
		} else if (strcmp(a, "--wallpaper-daemon") == 0) {
			o->do_wallpaper_daemon = true;
			o->cli_only = true;
		} else if (strcmp(a, "--rotate-wallpaper") == 0) {
			o->do_rotate_wall = true;
			o->cli_only = true;
		} else if (strcmp(a, "--live-wallpaper") == 0 &&
			   i + 1 < argc) {
			o->live_wallpaper = argv[++i];
		} else if (strcmp(a, "--screenshot-screen") == 0) {
			o->do_shot_screen = true;
			o->cli_only = true;
		} else if (strcmp(a, "--screenshot-region") == 0) {
			o->do_shot_region = true;
			o->cli_only = true;
		} else if (strcmp(a, "--with-cursor") == 0) {
			o->shot_cursor = true;
		} else if (strcmp(a, "--no-copy") == 0) {
			o->shot_no_copy = true;
		} else if (strcmp(a, "--no-toast") == 0) {
			o->shot_no_toast = true;
		} else if (strcmp(a, "--wallpaper") == 0 && i + 1 < argc) {
			o->wallpaper = argv[++i];
		} else if (strcmp(a, "--apply-wallpaper") == 0) {
			o->do_desktop_wall = true;
			o->cli_only = true;
		} else if (strcmp(a, "--sync-plasma") == 0) {
			o->sync_plasma = true;
		} else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
			o->mode = argv[++i];
		} else if (strcmp(a, "--toggle-theme") == 0) {
			o->toggle_theme = true;
		} else if (strcmp(a, "--style") == 0 && i + 1 < argc) {
			o->style = argv[++i];
			o->layout_changed = true;
		} else if (strcmp(a, "--icon-style") == 0 && i + 1 < argc) {
			o->icon_style = argv[++i];
		} else if (strcmp(a, "--process-icon") == 0 && i + 1 < argc) {
			o->icon_src = argv[++i];
			o->cli_only = true;
		} else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
			o->icon_dst = argv[++i];
		} else if (strcmp(a, "--wall-fade") == 0 && i + 2 < argc) {
			o->fade_old = argv[++i];
			o->fade_new = argv[++i];
			o->cli_only = true;
		} else if (strcmp(a, "--apply") == 0) {
			o->do_apply = true;
			o->cli_only = true;
		} else if (strcmp(a, "--launch-bar") == 0) {
			o->do_launch = true;
			o->cli_only = true;
		} else if (strcmp(a, "--stop-bar") == 0) {
			o->do_stop = true;
			o->cli_only = true;
		} else if (strcmp(a, "--deploy") == 0) {
			o->do_deploy = true;
			o->cli_only = true;
		} else if (strcmp(a, "--print-palette") == 0) {
			o->print_palette = true;
			o->cli_only = true;
		} else {
			fprintf(stderr, "material-shell: 未知参数 '%s'\n", a);
			return 2;
		}
	}
	return 0;
}

static void print_palette_summary(const struct ms_config *cfg,
				  const struct ms_palette *p)
{
	char h1[16];
	char h2[16];
	char h3[16];
	char hs[16];

	ms_rgb_to_hex(p->primary, h1, sizeof(h1));
	ms_rgb_to_hex(p->secondary_container, h2, sizeof(h2));
	ms_rgb_to_hex(p->tertiary, h3, sizeof(h3));
	ms_rgb_to_hex(p->surface_container, hs, sizeof(hs));

	printf("mode=%s style=%s font=%s wall_luma=%.3f\n",
	       p->dark ? "dark" : "light",
	       cfg->bar_style == MS_BAR_FULLBAR ? "fullbar" : "islands",
	       cfg->font_family, cfg->wall_luma);
	printf("primary=%s secondary_container=%s tertiary=%s surface=%s\n",
	       h1, h2, h3, hs);
}

static int run_process_icon(const struct cli_opts *o,
			    const struct ms_config *cfg,
			    const struct ms_palette *pal)
{
	struct ms_icon_analysis info;
	struct ms_rgb plate;
	struct ms_rgb ink = { 0, 0, 0 };
	char default_out[MS_PATH_MAX];
	char hex[16];
	char ink_hex[16];
	const char *dst = o->icon_dst;
	int ret;

	ret = ms_icon_analyze(o->icon_src, &info);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 分析图标失败 (%d)\n", ret);
		return 1;
	}
	if (!dst) {
		char out_dir[MS_PATH_MAX];
		char *joined;

		if (ms_icon_output_dir(out_dir, sizeof(out_dir)) != 0)
			return 1;
		joined = g_build_filename(out_dir, "output_circle.png", NULL);
		snprintf(default_out, sizeof(default_out), "%s", joined);
		g_free(joined);
		dst = default_out;
	}

	if (cfg->icon_style == MS_ICON_STYLE_MATERIAL) {
		ms_icon_pick_monochrome_colors(pal, &plate, &ink);
		ret = ms_icon_process_styled(o->icon_src, dst, info.recommended,
					     MS_ICON_STYLE_MATERIAL,
					     plate, ink, cfg->icon_out_size);
		if (ret != 0) {
			fprintf(stderr, "material-shell: 转换图标失败 (%d)\n",
				ret);
			return 1;
		}
		ms_rgb_to_hex(plate, hex, sizeof(hex));
		ms_rgb_to_hex(ink, ink_hex, sizeof(ink_hex));
		printf("style=material shape=%s plate=%s ink=%s size=%dx%d "
		       "out=%s\n",
		       ms_icon_shape_label(info.shape), hex, ink_hex,
		       cfg->icon_out_size, cfg->icon_out_size, dst);
		return 0;
	}

	plate = ms_icon_pick_plate(&info, info.recommended, cfg, pal);
	ms_rgb_to_hex(plate, hex, sizeof(hex));
	ret = ms_icon_process(o->icon_src, dst, info.recommended, plate,
			      cfg->icon_out_size);
	if (ret != 0) {
		fprintf(stderr, "material-shell: 转换图标失败 (%d)\n", ret);
		return 1;
	}
	printf("style=color shape=%s mode=%s plate=%s size=%dx%d out=%s\n",
	       ms_icon_shape_label(info.shape),
	       ms_icon_mode_label(info.recommended),
	       hex, cfg->icon_out_size, cfg->icon_out_size, dst);
	return 0;
}

/*
 * apply_cli_mutations - 将命令行临时参数叠加到已加载配置并执行范围钳位
 *
 * 注意：仅在内存态修改 @cfg；是否落盘由 --apply / --launch / --deploy 决定。
 */
static int apply_cli_mutations(const struct cli_opts *o, struct ms_config *cfg)
{
	char detected[MS_PATH_MAX];
	const char *wp = o->wallpaper;

	if (o->sync_plasma ||
	    (!wp && cfg->wallpaper[0] == '\0' && !o->do_stop)) {
		if (ms_detect_plasma_wallpaper(detected, sizeof(detected)) == 0)
			wp = detected;
	}
	if (!wp && o->do_deploy &&
	    (cfg->wall_kind != MS_WALL_LIVE ||
	     cfg->live_wallpaper[0] == '\0') &&
	    (cfg->wallpaper[0] == '\0' ||
	     !g_file_test(cfg->wallpaper, G_FILE_TEST_IS_REGULAR))) {
		if (ms_render_ensure_default_wallpaper(
			    detected, sizeof(detected)) == 0)
			wp = detected;
	}

	if (wp) {
		struct ms_rgb seeds[MS_SEED_COUNT];
		double luma = cfg->wall_luma;

		if (ms_palette_sample_image(wp, seeds, &luma) != 0) {
			fprintf(stderr, "material-shell: 壁纸读取失败: %s\n",
				wp);
			return 1;
		}
		cfg->wall_kind = MS_WALL_STATIC;
		snprintf(cfg->wallpaper, sizeof(cfg->wallpaper), "%s", wp);
		memcpy(cfg->seeds, seeds, sizeof(seeds));
		cfg->wall_luma = luma;
	}

	if (o->live_wallpaper) {
		struct ms_live_wall_item item;
		struct ms_rgb seeds[MS_SEED_COUNT];
		double luma = cfg->wall_luma;

		if (ms_wall_load_live_item(o->live_wallpaper, &item) != 0) {
			fprintf(stderr, "material-shell: 动态壁纸无效: %s\n",
				o->live_wallpaper);
			return 1;
		}
		cfg->wall_kind = MS_WALL_LIVE;
		snprintf(cfg->live_wallpaper, sizeof(cfg->live_wallpaper),
			 "%s", item.dir);
		snprintf(cfg->live_preview, sizeof(cfg->live_preview),
			 "%s", item.preview);
		if (ms_wall_sample_live_palette(&item, seeds, &luma) == 0) {
			memcpy(cfg->seeds, seeds, sizeof(seeds));
			cfg->wall_luma = luma;
		}
	}

	if (o->mode) {
		if (strcmp(o->mode, "light") == 0)
			cfg->theme_mode = MS_THEME_LIGHT;
		else if (strcmp(o->mode, "auto") == 0)
			cfg->theme_mode = MS_THEME_AUTO;
		else if (strcmp(o->mode, "dark") == 0)
			cfg->theme_mode = MS_THEME_DARK;
		else {
			fprintf(stderr, "material-shell: 无效模式 '%s'\n",
				o->mode);
			return 2;
		}
	}

	if (o->toggle_theme) {
		cfg->theme_mode = ms_config_effective_dark(cfg) ?
				  MS_THEME_LIGHT : MS_THEME_DARK;
	}

	if (o->style) {
		if (strcmp(o->style, "fullbar") == 0)
			cfg->bar_style = MS_BAR_FULLBAR;
		else if (strcmp(o->style, "islands") == 0)
			cfg->bar_style = MS_BAR_ISLANDS;
		else {
			fprintf(stderr, "material-shell: 无效顶栏形态 '%s'\n",
				o->style);
			return 2;
		}
	}

	if (o->icon_style) {
		if (strcmp(o->icon_style, "material") == 0)
			cfg->icon_style = MS_ICON_STYLE_MATERIAL;
		else if (strcmp(o->icon_style, "color") == 0)
			cfg->icon_style = MS_ICON_STYLE_COLOR;
		else {
			fprintf(stderr, "material-shell: 无效图标风格 '%s'\n",
				o->icon_style);
			return 2;
		}
	}

	ms_config_clamp(cfg);
	return 0;
}

struct cli_icon_ctx {
	struct ms_app_icon_list	*list;
	const struct ms_config	*cfg;
	const struct ms_palette	*pal;
	gint			next_idx;
	gint			ok_cnt;
};

static gpointer cli_icon_worker(gpointer data)
{
	struct cli_icon_ctx *ctx = data;

	for (;;) {
		size_t idx = (size_t)g_atomic_int_add(&ctx->next_idx, 1);

		if (idx >= ctx->list->count)
			break;
		if (ms_icon_auto_process_entry(&ctx->list->items[idx],
					       ctx->cfg, ctx->pal, false) == 0)
			g_atomic_int_inc(&ctx->ok_cnt);
	}
	return NULL;
}

static int run_auto_icons(bool apply_desktop, const struct ms_config *cfg,
			  const struct ms_palette *pal)
{
	struct ms_app_icon_list list;
	struct ms_icon_theme_info tinfo;
	struct cli_icon_ctx ctx;
	GThread *ths[4];
	int n_workers = 4;
	int applied = 0;
	int passed = 0;
	int generated = 0;
	size_t k;
	int i;

	ms_icon_list_init(&list);
	if (ms_icon_scan_apps_ex(&list, &tinfo) != 0) {
		fprintf(stderr, "material-shell: 扫描系统应用失败\n");
		return 1;
	}
	memset(&ctx, 0, sizeof(ctx));
	ctx.list = &list;
	ctx.cfg = cfg;
	ctx.pal = pal;
	if ((int)list.count < n_workers)
		n_workers = (int)list.count;
	for (i = 0; i < n_workers; ++i)
		ths[i] = g_thread_new("ms-cli-icon", cli_icon_worker, &ctx);
	for (i = 0; i < n_workers; ++i)
		g_thread_join(ths[i]);

	for (k = 0; k < list.count; ++k) {
		if (list.items[k].check_state == MS_ICON_CHK_PASSED_SRC ||
		    list.items[k].check_state == MS_ICON_CHK_PASSED_OUT)
			++passed;
		else if (list.items[k].check_state == MS_ICON_CHK_GENERATED)
			++generated;
	}
	if (apply_desktop)
		ms_icon_batch_apply_all(&list, &applied);
	printf("theme=%s dirs=%d indexed=%d scanned=%zu passed=%d "
	       "generated=%d applied=%d size=%dx%d\n",
	       tinfo.theme_name, tinfo.theme_dir_count, tinfo.indexed_icons,
	       list.count, passed, generated, applied,
	       cfg->icon_out_size, cfg->icon_out_size);
	ms_icon_list_destroy(&list);
	return 0;
}

static int run_restore_icons(void)
{
	struct ms_app_icon_list list;
	int restored = 0;

	ms_icon_list_init(&list);
	if (ms_icon_scan_apps(&list) != 0) {
		fprintf(stderr, "material-shell: 扫描系统应用失败\n");
		return 1;
	}
	ms_icon_batch_restore_all(&list, &restored);
	printf("restored=%d\n", restored);
	ms_icon_list_destroy(&list);
	return 0;
}

/*
 * run_cli_actions - 分发单二进制多模式守护进程与非交互式 CLI 命令
 *
 * 守护类入口（shell/launcher/dock/wallpaper/icon/niri-ws/gamma）各自接管事件
 * 循环直至收到退出信号；配置变更类入口按「保存 INI -> 渲染模板 -> 部署用户
 * 目录 -> 更新壁纸 -> 重载或拉起顶栏」顺序串行执行，避免竞态读写旧配置。
 */
static int run_cli_actions(const struct cli_opts *o,
			   const struct ms_config *cfg,
			   const struct ms_palette *pal)
{
	int ret;

	if (o->do_launcher)
		return ms_launcher_toggle(cfg, pal);
	if (o->do_launcher_daemon)
		return ms_launcher_daemon_run(cfg, pal);
	if (o->do_dock)
		return ms_dock_run(cfg, pal);
	if (o->do_shell_daemon)
		return ms_shell_daemon_run(cfg, pal, o->do_apply_icons);
	if (o->do_calendar)
		return ms_calendar_toggle(cfg, pal);
	if (o->do_notif)
		return ms_panel_toggle(cfg, pal, MS_PANEL_TAB_NOTIF);
	if (o->do_clip)
		return ms_panel_toggle(cfg, pal, MS_PANEL_TAB_CLIP);
	if (o->do_devices)
		return ms_panel_toggle(cfg, pal, MS_PANEL_TAB_DEVICES);
	if (o->do_network)
		return ms_rpanel_run(cfg, pal, MS_RPANEL_NET);
	if (o->do_bluetooth)
		return ms_rpanel_run(cfg, pal, MS_RPANEL_BT);
	if (o->do_audio)
		return ms_rpanel_run(cfg, pal, MS_RPANEL_AUDIO);
	if (o->do_hub)
		return ms_hub_run(cfg, pal, o->hub_tab);
	if (o->do_icon_daemon)
		return ms_icon_daemon_run(cfg, pal, o->do_apply_icons);
	if (o->do_niri_ws)
		return ms_niri_ws_daemon_run();
	if (o->do_gamma_daemon)
		return ms_sys_gamma_daemon_run();
	if (o->do_wallpaper_daemon)
		return ms_wall_daemon_run(cfg);
	if (o->do_rotate_wall) {
		struct ms_config tmp = *cfg;
		struct ms_palette npal = *pal;

		return ms_wall_rotate_once(&tmp, &npal, true) == 0 ? 0 : 1;
	}
	if (o->do_restore_icons)
		return run_restore_icons();
	if (o->do_auto_icons)
		return run_auto_icons(o->do_apply_icons, cfg, pal);
	if (o->icon_src)
		return run_process_icon(o, cfg, pal);
	if (o->do_stop)
		return ms_bar_stop() == 0 ? 0 : 1;

	if (o->do_apply || o->do_launch || o->do_deploy) {
		ms_config_save(cfg);
		ret = ms_render_apply(cfg, pal);
		if (ret != 0) {
			fprintf(stderr, "material-shell: 生成配置失败 (%d)\n",
				ret);
			return 1;
		}
	}

	if (o->do_deploy || ((o->do_apply || o->do_launch) &&
			     ms_is_niri_session())) {
		ret = ms_render_deploy_user(cfg, pal);
		if (ret != 0) {
			fprintf(stderr, "material-shell: 部署配置失败 (%d)\n",
				ret);
			return 1;
		}
	}

	if (o->do_desktop_wall) {
		if (cfg->wall_kind == MS_WALL_LIVE &&
		    cfg->live_wallpaper[0] != '\0') {
			ret = ms_wall_daemon_apply_live(cfg);
		} else if (cfg->wallpaper[0] != '\0') {
			ret = ms_wallpaper_apply_desktop(cfg->wallpaper);
		} else {
			ret = 0;
		}
		if (ret != 0)
			fprintf(stderr, "material-shell: 设置桌面壁纸失败"
				" (%d)\n", ret);
	}

	if (o->do_launch) {
		ret = ms_bar_launch();
		if (ret != 0) {
			fprintf(stderr, "material-shell: 启动顶栏失败 (%d)\n",
				ret);
			return 1;
		}
	} else if (o->do_apply || o->do_deploy) {
		ms_bar_reload(o->layout_changed);
	}

	if (o->print_palette)
		print_palette_summary(cfg, pal);
	return 0;
}

/*
 * main - Material Shell 统一进程入口与极速 IPC 热切换短路通道
 *
 * 启动顺序关键约束：
 *   1. 首行调用 ms_tune_allocator() 收紧 glibc arena 与 mmap 阈值，必须在任意
 *      线程或 GLib/GTK 分配发生前生效。
 *   2. 面板/启动器/日历/Dock 的切换命令先尝试经 Unix Socket 唤醒常驻守护，
 *      命中即在未初始化 GTK 前毫秒级退出。
 *   3. 仅动态壁纸守护强制 GSK_RENDERER=gl，其余常驻/设置界面采用轻量 cairo
 *      后端节省显存与 RSS。
 *   4. 截屏入口早于配置加载与 GTK 启动执行，避免窗口焦点切换破坏待截画面。
 */
int main(int argc, char **argv)
{
	struct cli_opts opts;
	struct ms_config cfg;
	struct ms_palette pal;
	char *gui_argv[2];
	int ret;

	ms_tune_allocator();
	ret = parse_args(argc, argv, &opts);
	if (ret != 0)
		return ret;
	if (opts.show_help) {
		print_usage();
		return 0;
	}
	if (opts.do_launcher && ms_launcher_try_toggle_daemon())
		return 0;
	if (opts.do_calendar && ms_calendar_try_toggle_daemon())
		return 0;
	if (opts.do_notif && ms_panel_try_toggle_daemon(MS_PANEL_TAB_NOTIF))
		return 0;
	if (opts.do_clip && ms_panel_try_toggle_daemon(MS_PANEL_TAB_CLIP))
		return 0;
	if (opts.do_devices && ms_panel_try_toggle_daemon(MS_PANEL_TAB_DEVICES))
		return 0;
	if (opts.do_network && ms_shell_ipc_send("rpanel:net"))
		return 0;
	if (opts.do_bluetooth && ms_shell_ipc_send("rpanel:bt"))
		return 0;
	if (opts.do_audio && ms_shell_ipc_send("rpanel:audio"))
		return 0;
	if (opts.do_dock_toggle)
		return ms_dock_try_toggle_daemon() ? 0 : 1;

	/*
	 * 动态壁纸守护进程强制使用 GPU GL 渲染器以支持零拷贝 GtkGLArea；
	 * 其余常规窗口默认选用轻量化 Cairo GSK 渲染器以压缩常驻内存。
	 */
	if (opts.do_wallpaper_daemon)
		g_setenv("GSK_RENDERER", "gl", TRUE);
	else
		g_setenv("GSK_RENDERER", "cairo", FALSE);

	if (opts.fade_old && opts.fade_new)
		return ms_wall_fade_run(opts.fade_old, opts.fade_new);

	if (opts.do_shot_screen || opts.do_shot_region) {
		struct ms_screenshot_opts sopts;

		memset(&sopts, 0, sizeof(sopts));
		sopts.out_path = opts.icon_dst;
		sopts.overlay_cursor = opts.shot_cursor;
		sopts.no_copy = opts.shot_no_copy;
		sopts.no_toast = opts.shot_no_toast;
		return opts.do_shot_region ?
		       ms_screenshot_run_region(&sopts) :
		       ms_screenshot_run_screen(&sopts);
	}

	ms_config_load(&cfg);
	ms_i18n_set_lang(cfg.ui_lang);
	ret = apply_cli_mutations(&opts, &cfg);
	if (ret != 0)
		return ret;

	ms_palette_generate(&cfg, &pal);
	if (opts.cli_only)
		return run_cli_actions(&opts, &cfg, &pal);

	gui_argv[0] = argv[0];
	gui_argv[1] = NULL;
	return ms_app_run(1, gui_argv, &cfg, opts.page);
}
