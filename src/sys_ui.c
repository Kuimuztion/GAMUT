/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * sys_ui.c - 设置中心「系统」全功能硬件与桌面环境控制页面
 *
 * 功能分区：
 *   - 界面语言（仅影响 Material Shell）与桌面通知停留时长。
 *   - 声音输出与麦克风选择（PipeWire 节点切换、0..150% 增益滑块与静音切换）。
 *   - 显示器分辨率/刷新率/缩放（Niri 实时探测）及亮度/对比度/护眼色温/鲜艳度。
 *   - 键鼠/触控板/聚焦跟随与 Niri 窗口圆角/间距/列宽/居中策略。
 *   - 网络/Wi-Fi/蓝牙状态与射频开关、本机系统信息摘要及安全会话控制按钮。
 * 并发策略：硬件与外部命令探测均在独立 GThread (sys_probe_worker) 异步完成，
 * 通过原子引用计数 (refcnt) 与 syncing 防重入锁保证界面切换零阻塞、零死循环。
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "shell_ipc.h"
#include "sys_ctrl.h"
#include "sys_ui.h"

#define SYS_MAX_RES	32	/* 单显示器去重分辨率下拉项上限 */
#define SYS_MAX_RATES	16	/* 单分辨率下刷新率档位下拉项上限 */

/* Material 3 分组列表圆角位置标记：决定卡片顶部/中部/底部/独立圆角样式 */
enum sys_pos {
	SYS_SINGLE	= 0,	/* 独立单行卡片（四角均为大圆角） */
	SYS_TOP		= 1,	/* 分组首行（仅上两角大圆角） */
	SYS_MID		= 2,	/* 分组中间行（四角微圆角） */
	SYS_BOT		= 3,	/* 分组末行（仅下两角大圆角） */
};

/* 去重后的分辨率下拉候选项（供显示器 -> 分辨率 -> 刷新率三级联动使用） */
struct sys_res_opt {
	int	w;		/* 水平物理像素宽度 */
	int	h;		/* 垂直物理像素高度 */
};

/*
 * struct sys_ui_state - 系统设置页运行时状态
 * @refcnt:         原子引用计数（主线程初值为 1，在途异步探测任务各 +1）
 * @destroyed:      页面销毁置 true；后台回调仅在 !destroyed 时回写控件
 * @probe_inflight: 防并发探测锁，保证同一时刻仅跑一个 sys_probe_worker
 * @syncing:        程序化回写控件期间置 true，抑制 GTK 信号触发递归写入
 * @probed:         首次进入页面标志，用于控制耗时 DDC 硬件亮度只测一次
 * @outputs/@res_opts/@rate_opts: Niri 输出口与两级联动下拉缓存
 * @audio/@sys_st:  后台线程最新采集的 PipeWire 与主机环境快照
 */
struct sys_ui_state {
	gint			refcnt;
	bool			destroyed;
	bool			probe_inflight;
	GtkWidget		*page_root;
	struct ms_config	*cfg;
	ms_sys_ui_notify_fn	notify_cb;
	void			*user_data;
	bool			syncing;
	bool			probed;

	struct ms_output_info	outputs[MS_MAX_OUTPUTS];
	size_t			out_cnt;
	struct sys_res_opt	res_opts[SYS_MAX_RES];
	size_t			res_cnt;
	int			rate_opts[SYS_MAX_RATES];
	size_t			rate_cnt;

	struct ms_audio_snapshot audio;
	struct ms_sys_status	sys_st;
	bool			sink_muted;
	bool			src_muted;

	GtkWidget		*lang_dd;
	GtkWidget		*notify_dd;

	GtkWidget		*audio_summary;
	GtkWidget		*sink_dd;
	GtkWidget		*sink_vol_sc;
	GtkWidget		*sink_vol_val;
	GtkWidget		*sink_mute_btn;
	GtkWidget		*src_dd;
	GtkWidget		*src_vol_sc;
	GtkWidget		*src_vol_val;
	GtkWidget		*src_mute_btn;

	GtkWidget		*out_summary;
	GtkWidget		*out_dd;
	GtkWidget		*res_dd;
	GtkWidget		*rate_dd;
	GtkWidget		*scale_dd;

	GtkWidget		*bright_sc;
	GtkWidget		*bright_val;
	GtkWidget		*contrast_sc;
	GtkWidget		*contrast_val;
	GtkWidget		*night_sw;
	GtkWidget		*temp_sc;
	GtkWidget		*temp_val;
	GtkWidget		*sat_sc;
	GtkWidget		*sat_val;

	GtkWidget		*delay_sc;
	GtkWidget		*delay_val;
	GtkWidget		*rate_sc;
	GtkWidget		*rate_val;
	GtkWidget		*mouse_sc;
	GtkWidget		*mouse_val;
	GtkWidget		*accel_btns[2];
	GtkWidget		*scroll_sc;
	GtkWidget		*scroll_val;
	GtkWidget		*tp_sc;
	GtkWidget		*tp_val;
	GtkWidget		*tp_nat_sw;
	GtkWidget		*ms_nat_sw;
	GtkWidget		*focus_mouse_sw;
	GtkWidget		*warp_mouse_sw;

	GtkWidget		*radius_sc;
	GtkWidget		*radius_val;
	GtkWidget		*gaps_sc;
	GtkWidget		*gaps_val;
	GtkWidget		*col_btns[4];
	GtkWidget		*center_btns[3];

	GtkWidget		*net_summary;
	GtkWidget		*wifi_sub;
	GtkWidget		*wifi_sw;
	GtkWidget		*bt_sub;
	GtkWidget		*bt_sw;
	GtkWidget		*sys_info_lbl;
};

static const double scale_presets[] = {
	1.00, 1.25, 1.50, 1.75, 2.00, 2.25, 2.50, 3.00
};
static const char *const scale_labels[] = {
	"1.00x (100%)", "1.25x (125%)", "1.50x (150%)",
	"1.75x (175%)", "2.00x (200%)", "2.25x (225%)",
	"2.50x (250%)", "3.00x (300%)", NULL
};
static const double col_presets[] = { 0.33, 0.50, 0.67, 1.00 };
static const char *const lang_labels[] = { "简体中文", "English", NULL };
static const int notify_presets[] = { 3, 5, 8, 0 };

static void set_ptr(GtkWidget *w)
{
	gtk_widget_set_cursor_from_name(w, "pointer");
}

static GtkWidget *make_micon(const char *glyph, int pt)
{
	GtkWidget *lbl = gtk_label_new(NULL);
	char *mk = g_strdup_printf(
		"<span font_family='Material Icons Round' "
		"font_size='%dpt'>%s</span>", pt, glyph);

	gtk_label_set_markup(GTK_LABEL(lbl), mk);
	g_free(mk);
	return lbl;
}

static const char *pos_css(enum sys_pos pos)
{
	if (pos == SYS_TOP)
		return "ms-tile-top";
	if (pos == SYS_MID)
		return "ms-tile-mid";
	if (pos == SYS_BOT)
		return "ms-tile-bot";
	return "ms-tile-single";
}

static GtkWidget *make_group(const char *title)
{
	GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	GtkWidget *lbl = gtk_label_new(title);

	gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
	gtk_widget_add_css_class(lbl, "ms-group-title");
	gtk_box_append(GTK_BOX(wrap), lbl);
	return wrap;
}

static GtkWidget *make_tile_sub(const char *icon, const char *title,
				const char *sub, enum sys_pos pos,
				GtkWidget *ctrl, GtkWidget **sub_out)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(icon, 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl = gtk_label_new(sub ? sub : "");

	gtk_widget_add_css_class(row, "ms-tile");
	gtk_widget_add_css_class(row, pos_css(pos));
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
	gtk_widget_set_halign(badge, GTK_ALIGN_START);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 36, 36);
	gtk_widget_set_halign(ico, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(ico, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(badge), ico);

	gtk_label_set_xalign(GTK_LABEL(tl), 0.0);
	gtk_widget_add_css_class(tl, "ms-tile-title");
	gtk_label_set_xalign(GTK_LABEL(sl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(sl), TRUE);
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_widget_set_valign(txt, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(txt), tl);
	if ((sub && sub[0] != '\0') || sub_out)
		gtk_box_append(GTK_BOX(txt), sl);
	if (sub_out)
		*sub_out = sl;

	gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), ctrl);
	return row;
}

static GtkWidget *make_tile(const char *icon, const char *title,
			    const char *sub, enum sys_pos pos, GtkWidget *ctrl)
{
	return make_tile_sub(icon, title, sub, pos, ctrl, NULL);
}

static GtkWidget *make_slider_row(GtkWidget **sc_out, GtkWidget **val_out,
				  double lo, double hi, double step,
				  GCallback cb, struct sys_ui_state *st)
{
	GtkWidget *wrap = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *sc = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
						 lo, hi, step);
	GtkWidget *val = gtk_label_new("");

	gtk_scale_set_draw_value(GTK_SCALE(sc), FALSE);
	gtk_widget_set_size_request(sc, 190, -1);
	set_ptr(sc);
	gtk_widget_add_css_class(val, "ms-value");
	gtk_label_set_xalign(GTK_LABEL(val), 0.5);
	gtk_box_append(GTK_BOX(wrap), sc);
	gtk_box_append(GTK_BOX(wrap), val);
	g_signal_connect(sc, "value-changed", cb, st);
	*sc_out = sc;
	*val_out = val;
	return wrap;
}

static void set_seg_active(GtkWidget **btns, int n, int active)
{
	int i;

	for (i = 0; i < n; ++i) {
		if (!btns[i])
			continue;
		if (i == active)
			gtk_widget_add_css_class(btns[i], "active");
		else
			gtk_widget_remove_css_class(btns[i], "active");
	}
}

static GtkWidget *make_seg(const char *const *labels, int n, GtkWidget **btns,
			   GCallback cb, struct sys_ui_state *st)
{
	GtkWidget *grp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
	int i;

	gtk_widget_add_css_class(grp, "ms-seg-group");
	for (i = 0; i < n; ++i) {
		GtkWidget *b = gtk_button_new_with_label(labels[i]);

		gtk_widget_add_css_class(b, "ms-seg-btn");
		set_ptr(b);
		g_object_set_data(G_OBJECT(b), "seg-val", GINT_TO_POINTER(i));
		g_signal_connect(b, "clicked", cb, st);
		gtk_box_append(GTK_BOX(grp), b);
		btns[i] = b;
	}
	return grp;
}

static void notify_host(struct sys_ui_state *st, const char *msg, bool niri)
{
	if (st->notify_cb)
		st->notify_cb(msg, niri, st->user_data);
}

/* ---------- 1. 显示器探测与分辨率/刷新率联动 ---------- */

static const struct ms_output_info *selected_output(struct sys_ui_state *st)
{
	guint idx;

	if (st->out_cnt == 0)
		return NULL;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->out_dd));
	if (idx >= st->out_cnt)
		idx = 0;
	return &st->outputs[idx];
}

/*
 * populate_rate_dropdown - 依据选定分辨率筛选刷新率档位并回选当前值
 *
 * 调用方须先置 st->syncing = true，避免 gtk_drop_down_set_model 触发信号。
 * Niri 以毫赫兹（mHz，如 74973）上报精确刷新率，界面统一换算为两位小数 Hz。
 */
static void populate_rate_dropdown(struct sys_ui_state *st,
				   const struct ms_output_info *out,
				   int sel_w, int sel_h)
{
	GtkStringList *model = gtk_string_list_new(NULL);
	guint sel_idx = 0;
	size_t i;

	st->rate_cnt = 0;
	for (i = 0; i < out->mode_count && st->rate_cnt < SYS_MAX_RATES; ++i) {
		const struct ms_output_mode *m = &out->modes[i];
		char buf[48];

		if (m->width != sel_w || m->height != sel_h)
			continue;
		snprintf(buf, sizeof(buf), "%.2f Hz%s",
			 (double)m->refresh_mhz / 1000.0,
			 m->preferred ? ms_tr(" (首选)", " (Preferred)") : "");
		gtk_string_list_append(model, buf);
		if (sel_w == out->current_w && sel_h == out->current_h &&
		    m->refresh_mhz == out->current_mhz)
			sel_idx = (guint)st->rate_cnt;
		st->rate_opts[st->rate_cnt++] = m->refresh_mhz;
	}
	if (st->rate_cnt == 0)
		gtk_string_list_append(model,
				       ms_tr("默认刷新率", "Default Rate"));
	gtk_drop_down_set_model(GTK_DROP_DOWN(st->rate_dd),
				G_LIST_MODEL(model));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->rate_dd), sel_idx);
	g_object_unref(model);
}

/*
 * populate_res_dropdown - 对显示器全部模式按宽高去重并联动刷新率列表
 *
 * 同一分辨率常对应多个刷新率（如 1920x1080@60 / @75 / @144），此处先去重
 * 构建分辨率下拉框，再自动选中当前活动模式并联动填充下一级刷新率下拉框。
 */
static void populate_res_dropdown(struct sys_ui_state *st,
				  const struct ms_output_info *out)
{
	GtkStringList *model = gtk_string_list_new(NULL);
	guint sel_idx = 0;
	size_t i;
	size_t j;
	char sum[256];

	st->res_cnt = 0;
	for (i = 0; i < out->mode_count && st->res_cnt < SYS_MAX_RES; ++i) {
		int w = out->modes[i].width;
		int h = out->modes[i].height;
		bool dup = false;
		char buf[32];

		for (j = 0; j < st->res_cnt; ++j) {
			if (st->res_opts[j].w == w && st->res_opts[j].h == h) {
				dup = true;
				break;
			}
		}
		if (dup)
			continue;
		snprintf(buf, sizeof(buf), "%d × %d", w, h);
		gtk_string_list_append(model, buf);
		if (w == out->current_w && h == out->current_h)
			sel_idx = (guint)st->res_cnt;
		st->res_opts[st->res_cnt].w = w;
		st->res_opts[st->res_cnt].h = h;
		++st->res_cnt;
	}

	gtk_drop_down_set_model(GTK_DROP_DOWN(st->res_dd),
				G_LIST_MODEL(model));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->res_dd), sel_idx);
	g_object_unref(model);

	if (st->res_cnt > 0)
		populate_rate_dropdown(st, out, st->res_opts[sel_idx].w,
				       st->res_opts[sel_idx].h);

	snprintf(sum, sizeof(sum),
		 MS_TR("%s (%s) · 分辨率区间 %d×%d ～ %d×%d · "
		       "刷新率 %.2f ～ %.2f Hz · 当前 %d×%d @ %.2f Hz",
		       "%s (%s) · Res %d×%d – %d×%d · "
		       "Rate %.2f – %.2f Hz · Active %d×%d @ %.2f Hz"),
		 out->name, out->model[0] ? out->model
					  : ms_tr("显示器", "Display"),
		 out->min_w, out->min_h, out->max_w, out->max_h,
		 (double)out->min_refresh_mhz / 1000.0,
		 (double)out->max_refresh_mhz / 1000.0,
		 out->current_w, out->current_h,
		 (double)out->current_mhz / 1000.0);
	gtk_label_set_text(GTK_LABEL(st->out_summary), sum);
}

static struct sys_ui_state *sys_ref(struct sys_ui_state *st)
{
	if (st)
		g_atomic_int_inc(&st->refcnt);
	return st;
}

static void sys_unref(struct sys_ui_state *st)
{
	if (st && g_atomic_int_dec_and_test(&st->refcnt))
		g_free(st);
}

static void sync_scale_dropdown_val(struct sys_ui_state *st, double scale)
{
	guint i;
	guint best = 0;
	double min_d = 9.0;

	if (!st || !st->scale_dd || !(scale > 0.0))
		return;
	for (i = 0; i < G_N_ELEMENTS(scale_presets); ++i) {
		double d = fabs(scale - scale_presets[i]);

		if (d < min_d) {
			min_d = d;
			best = i;
		}
	}
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->scale_dd), best);
}

static void apply_display_probe_ui(struct sys_ui_state *st)
{
	GtkStringList *omodel = gtk_string_list_new(NULL);
	guint sel = 0;
	size_t i;

	st->syncing = true;
	if (st->out_cnt == 0) {
		gtk_string_list_append(
			omodel, ms_tr("未处于 Niri 会话（未探测到）",
				      "Not in a Niri session"));
		gtk_drop_down_set_model(GTK_DROP_DOWN(st->out_dd),
					G_LIST_MODEL(omodel));
		gtk_label_set_text(
			GTK_LABEL(st->out_summary),
			ms_tr("请在真实 Niri 会话中探测并配置显示器模式",
			      "Probe & configure displays inside Niri"));
		g_object_unref(omodel);
		st->syncing = false;
		return;
	}

	for (i = 0; i < st->out_cnt; ++i) {
		char lbl[256];

		snprintf(lbl, sizeof(lbl), "%s · %s",
			 st->outputs[i].name,
			 st->outputs[i].model[0] ? st->outputs[i].model
						 : "Display");
		gtk_string_list_append(omodel, lbl);
		if (st->cfg->disp_output[0] &&
		    strcmp(st->cfg->disp_output, st->outputs[i].name) == 0)
			sel = (guint)i;
	}
	gtk_drop_down_set_model(GTK_DROP_DOWN(st->out_dd),
				G_LIST_MODEL(omodel));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->out_dd), sel);
	g_object_unref(omodel);

	populate_res_dropdown(st, &st->outputs[sel]);
	sync_scale_dropdown_val(st, st->outputs[sel].current_scale);
	st->syncing = false;
}

struct sys_probe_job {
	struct sys_ui_state		*st;
	struct ms_output_info		outputs[MS_MAX_OUTPUTS];
	size_t				out_cnt;
	struct ms_audio_snapshot	audio;
	struct ms_sys_status		sys_st;
	int				hw_bright;
	bool				detect_hw;
	bool				has_hw_bright;
	bool				notify_done;
};

static void update_mute_btn_visual(GtkWidget *btn, bool muted)
{
	if (!btn)
		return;
	gtk_button_set_label(GTK_BUTTON(btn),
			     muted ? ms_tr("已静音", "Muted")
				   : ms_tr("静音", "Mute"));
	if (muted)
		gtk_widget_add_css_class(btn, "active");
	else
		gtk_widget_remove_css_class(btn, "active");
}

static void update_audio_summary_lbl(struct sys_ui_state *st)
{
	char sum[384];
	const char *sname = ms_tr("未检测到输出", "No output");
	const char *mname = ms_tr("未检测到麦克风", "No microphone");
	int svol = 0;
	int mvol = 0;
	guint si;
	guint mi;

	if (!st->audio.available) {
		gtk_label_set_text(
			GTK_LABEL(st->audio_summary),
			ms_tr("未检测到 PipeWire (wpctl)，音频设备控制不可用",
			      "PipeWire (wpctl) unavailable"));
		return;
	}
	si = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->sink_dd));
	if (si < st->audio.sink_cnt) {
		sname = st->audio.sinks[si].name;
		svol = (int)(gtk_range_get_value(
			GTK_RANGE(st->sink_vol_sc)) + 0.5);
	}
	mi = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->src_dd));
	if (mi < st->audio.source_cnt) {
		mname = st->audio.sources[mi].name;
		mvol = (int)(gtk_range_get_value(
			GTK_RANGE(st->src_vol_sc)) + 0.5);
	}
	snprintf(sum, sizeof(sum),
		 MS_TR("当前输出：%s (%d%%%s) · 麦克风：%s (%d%%%s)",
		       "Output: %s (%d%%%s) · Mic: %s (%d%%%s)"),
		 sname, svol, st->sink_muted ? ms_tr(" 静音", " Muted") : "",
		 mname, mvol, st->src_muted ? ms_tr(" 静音", " Muted") : "");
	gtk_label_set_text(GTK_LABEL(st->audio_summary), sum);
}

/*
 * apply_audio_probe_ui - 将 PipeWire 探测快照安全回写至输出/麦克风控件
 *
 * 全程持 syncing = true 屏蔽 notify::selected / value-changed 信号；若系统
 * 未安装 wpctl 或无可用设备，自动置灰对应控件并展示友好占位文案。
 */
static void apply_audio_probe_ui(struct sys_ui_state *st)
{
	GtkStringList *smodel = gtk_string_list_new(NULL);
	GtkStringList *mmodel = gtk_string_list_new(NULL);
	guint s_sel = 0;
	guint m_sel = 0;
	size_t i;
	char vbuf[24];

	st->syncing = true;
	if (!st->audio.available || st->audio.sink_cnt == 0) {
		gtk_string_list_append(
			smodel, ms_tr("未检测到声音输出设备",
				      "No audio output devices"));
		gtk_widget_set_sensitive(st->sink_dd, FALSE);
		gtk_widget_set_sensitive(st->sink_vol_sc, FALSE);
		gtk_widget_set_sensitive(st->sink_mute_btn, FALSE);
	} else {
		for (i = 0; i < st->audio.sink_cnt; ++i) {
			gtk_string_list_append(smodel, st->audio.sinks[i].name);
			if (st->audio.sinks[i].is_default)
				s_sel = (guint)i;
		}
		gtk_widget_set_sensitive(st->sink_dd, TRUE);
		gtk_widget_set_sensitive(st->sink_vol_sc, TRUE);
		gtk_widget_set_sensitive(st->sink_mute_btn, TRUE);
		gtk_range_set_value(GTK_RANGE(st->sink_vol_sc),
				    st->audio.sinks[s_sel].vol_pct);
		snprintf(vbuf, sizeof(vbuf), "%d%%",
			 st->audio.sinks[s_sel].vol_pct);
		gtk_label_set_text(GTK_LABEL(st->sink_vol_val), vbuf);
		st->sink_muted = st->audio.sinks[s_sel].muted;
		update_mute_btn_visual(st->sink_mute_btn, st->sink_muted);
	}
	gtk_drop_down_set_model(GTK_DROP_DOWN(st->sink_dd),
				G_LIST_MODEL(smodel));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->sink_dd), s_sel);
	g_object_unref(smodel);

	if (!st->audio.available || st->audio.source_cnt == 0) {
		gtk_string_list_append(
			mmodel, ms_tr("未检测到麦克风输入设备",
				      "No microphone devices"));
		gtk_widget_set_sensitive(st->src_dd, FALSE);
		gtk_widget_set_sensitive(st->src_vol_sc, FALSE);
		gtk_widget_set_sensitive(st->src_mute_btn, FALSE);
	} else {
		for (i = 0; i < st->audio.source_cnt; ++i) {
			gtk_string_list_append(mmodel,
					       st->audio.sources[i].name);
			if (st->audio.sources[i].is_default)
				m_sel = (guint)i;
		}
		gtk_widget_set_sensitive(st->src_dd, TRUE);
		gtk_widget_set_sensitive(st->src_vol_sc, TRUE);
		gtk_widget_set_sensitive(st->src_mute_btn, TRUE);
		gtk_range_set_value(GTK_RANGE(st->src_vol_sc),
				    st->audio.sources[m_sel].vol_pct);
		snprintf(vbuf, sizeof(vbuf), "%d%%",
			 st->audio.sources[m_sel].vol_pct);
		gtk_label_set_text(GTK_LABEL(st->src_vol_val), vbuf);
		st->src_muted = st->audio.sources[m_sel].muted;
		update_mute_btn_visual(st->src_mute_btn, st->src_muted);
	}
	gtk_drop_down_set_model(GTK_DROP_DOWN(st->src_dd),
				G_LIST_MODEL(mmodel));
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->src_dd), m_sel);
	g_object_unref(mmodel);

	update_audio_summary_lbl(st);
	st->syncing = false;
}

/*
 * apply_status_probe_ui - 刷新网络摘要、Wi-Fi/蓝牙射频开关与本机系统信息
 *
 * 无对应硬件网卡/蓝牙适配器时禁用 GtkSwitch，避免用户误操作空射频命令。
 */
static void apply_status_probe_ui(struct sys_ui_state *st)
{
	const struct ms_sys_status *s = &st->sys_st;
	char info[512];

	st->syncing = true;
	if (s->net_summary[0] != '\0')
		gtk_label_set_text(GTK_LABEL(st->net_summary), s->net_summary);
	else
		gtk_label_set_text(GTK_LABEL(st->net_summary),
				   ms_tr("当前未检测到活跃外部网络连接",
					 "No active network connections"));

	if (s->has_wifi) {
		gtk_widget_set_sensitive(st->wifi_sw, TRUE);
		gtk_switch_set_active(GTK_SWITCH(st->wifi_sw),
				      s->wifi_enabled ? TRUE : FALSE);
		gtk_label_set_text(
			GTK_LABEL(st->wifi_sub),
			s->wifi_enabled
			? ms_tr("Wi-Fi 无线射频已开启（nmcli 实时控制）",
				"Wi-Fi radio enabled (nmcli)")
			: ms_tr("Wi-Fi 无线射频已关闭（nmcli 实时控制）",
				"Wi-Fi radio disabled (nmcli)"));
	} else {
		gtk_switch_set_active(GTK_SWITCH(st->wifi_sw), FALSE);
		gtk_widget_set_sensitive(st->wifi_sw, FALSE);
		gtk_label_set_text(GTK_LABEL(st->wifi_sub),
				   ms_tr("当前主机未检测到 Wi-Fi 无线网卡",
					 "No Wi-Fi adapter detected"));
	}

	if (s->has_bt) {
		char bsub[224];

		gtk_widget_set_sensitive(st->bt_sw, TRUE);
		gtk_switch_set_active(GTK_SWITCH(st->bt_sw),
				      s->bt_powered ? TRUE : FALSE);
		snprintf(bsub, sizeof(bsub), "%s · %s",
			 s->bt_summary[0] ? s->bt_summary
					  : ms_tr("蓝牙适配器", "BT Adapter"),
			 s->bt_powered ? ms_tr("已开启", "Powered On")
				       : ms_tr("已关闭", "Powered Off"));
		gtk_label_set_text(GTK_LABEL(st->bt_sub), bsub);
	} else {
		gtk_switch_set_active(GTK_SWITCH(st->bt_sw), FALSE);
		gtk_widget_set_sensitive(st->bt_sw, FALSE);
		gtk_label_set_text(GTK_LABEL(st->bt_sub),
				   ms_tr("当前主机未检测到蓝牙适配器",
					 "No Bluetooth adapter detected"));
	}

	snprintf(info, sizeof(info),
		 MS_TR("%s · %s · 内核 %s\n"
		       "时区 %s%s · CPU 策略 %s · 内存 %.1f / %.1f GiB",
		       "%s · %s · Kernel %s\n"
		       "TZ %s%s · CPU %s · RAM %.1f / %.1f GiB"),
		 s->hostname[0] ? s->hostname : "localhost",
		 s->os_name[0] ? s->os_name : "Linux",
		 s->kernel[0] ? s->kernel : "-",
		 s->timezone[0] ? s->timezone : "-",
		 s->ntp_synced ? " (NTP)" : "",
		 s->cpu_gov[0] ? s->cpu_gov : "-",
		 s->mem_used_gb, s->mem_total_gb);
	gtk_label_set_text(GTK_LABEL(st->sys_info_lbl), info);
	st->syncing = false;
}

static gboolean on_sys_probe_done(gpointer data)
{
	struct sys_probe_job *j = data;
	struct sys_ui_state *st = j->st;

	if (st && !st->destroyed) {
		st->probe_inflight = false;
		st->out_cnt = j->out_cnt;
		if (j->out_cnt > 0)
			memcpy(st->outputs, j->outputs,
			       j->out_cnt * sizeof(st->outputs[0]));
		st->audio = j->audio;
		st->sys_st = j->sys_st;
		apply_audio_probe_ui(st);
		apply_display_probe_ui(st);
		apply_status_probe_ui(st);
		if (j->has_hw_bright && st->cfg && st->page_root) {
			st->cfg->disp_brightness = j->hw_bright;
			ms_sys_ui_sync(st->page_root);
		}
		if (j->notify_done)
			notify_host(
				st,
				ms_tr("已重新探测音频、显示器与系统状态",
				      "Re-probed audio, display & system"),
				false);
	}
	sys_unref(st);
	g_free(j);
	return G_SOURCE_REMOVE;
}

/*
 * sys_probe_worker - 后台线程串行探测 PipeWire、Niri 输出、系统状态与亮度
 *
 * 所有外部子进程（wpctl/niri/nmcli/timedatectl/ddcutil）均在此线程执行，
 * 杜绝主线程卡顿；采集完毕后通过 g_idle_add(on_sys_probe_done) 移交 UI。
 */
static gpointer sys_probe_worker(gpointer data)
{
	struct sys_probe_job *j = data;
	int hw_b = 0;

	ms_sys_probe_audio(&j->audio);
	j->out_cnt = ms_sys_probe_outputs(j->outputs, MS_MAX_OUTPUTS);
	ms_sys_probe_status(&j->sys_st);
	if (j->detect_hw && ms_sys_detect_brightness(&hw_b) == 0 &&
	    hw_b >= 10 && hw_b <= 100) {
		j->hw_bright = hw_b;
		j->has_hw_bright = true;
	}
	g_idle_add(on_sys_probe_done, j);
	return NULL;
}

static void start_sys_probe_async(struct sys_ui_state *st, bool detect_hw,
				  bool notify_done)
{
	struct sys_probe_job *j;
	GThread *th;

	if (!st || st->destroyed || st->probe_inflight)
		return;
	st->probe_inflight = true;
	j = g_new0(struct sys_probe_job, 1);
	j->st = sys_ref(st);
	j->detect_hw = detect_hw;
	j->notify_done = notify_done;
	th = g_thread_new("ms-sys-probe", sys_probe_worker, j);
	g_thread_unref(th);
}

static void on_out_dd_changed(GObject *o, GParamSpec *ps, gpointer data)
{
	struct sys_ui_state *st = data;
	const struct ms_output_info *out;

	(void)o;
	(void)ps;
	if (st->syncing)
		return;
	out = selected_output(st);
	if (!out)
		return;
	st->syncing = true;
	populate_res_dropdown(st, out);
	sync_scale_dropdown_val(st, out->current_scale);
	st->syncing = false;
}

static void on_res_dd_changed(GObject *o, GParamSpec *ps, gpointer data)
{
	struct sys_ui_state *st = data;
	const struct ms_output_info *out;
	guint ridx;

	(void)o;
	(void)ps;
	if (st->syncing)
		return;
	out = selected_output(st);
	ridx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->res_dd));
	if (!out || ridx >= st->res_cnt)
		return;
	st->syncing = true;
	populate_rate_dropdown(st, out, st->res_opts[ridx].w,
			       st->res_opts[ridx].h);
	st->syncing = false;
}

static void on_apply_display_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;
	const struct ms_output_info *out = selected_output(st);
	guint ridx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->res_dd));
	guint fidx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->rate_dd));
	guint sidx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->scale_dd));
	char msg[512];
	char rbuf[32];

	(void)btn;
	if (!out || ridx >= st->res_cnt || fidx >= st->rate_cnt)
		return;
	snprintf(st->cfg->disp_output, sizeof(st->cfg->disp_output),
		 "%s", out->name);
	ms_ascii_fmt_double(rbuf, sizeof(rbuf), "%.3f",
			    (double)st->rate_opts[fidx] / 1000.0);
	snprintf(st->cfg->disp_mode, sizeof(st->cfg->disp_mode),
		 "%dx%d@%s", st->res_opts[ridx].w, st->res_opts[ridx].h, rbuf);
	if (sidx < G_N_ELEMENTS(scale_presets))
		st->cfg->disp_scale = scale_presets[sidx];
	snprintf(msg, sizeof(msg),
		 "已写入 Niri 显示配置：%s %s (%.2fx)",
		 st->cfg->disp_output, st->cfg->disp_mode,
		 st->cfg->disp_scale);
	notify_host(st, msg, true);
}

static void on_reprobe_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;

	(void)btn;
	start_sys_probe_async(st, false, true);
}

/* ---------- 2. 亮度、护眼色温、色彩、输入与窗口布局回调 ---------- */

static void update_value_labels(struct sys_ui_state *st)
{
	char b[32];

	snprintf(b, sizeof(b), "%d%%", st->cfg->disp_brightness);
	gtk_label_set_text(GTK_LABEL(st->bright_val), b);
	snprintf(b, sizeof(b), "%d%%", st->cfg->disp_contrast);
	gtk_label_set_text(GTK_LABEL(st->contrast_val), b);
	snprintf(b, sizeof(b), "%d K", st->cfg->night_temp);
	gtk_label_set_text(GTK_LABEL(st->temp_val), b);
	snprintf(b, sizeof(b), "%.2fx", st->cfg->disp_saturation);
	gtk_label_set_text(GTK_LABEL(st->sat_val), b);

	snprintf(b, sizeof(b), "%d ms", st->cfg->kbd_repeat_delay);
	gtk_label_set_text(GTK_LABEL(st->delay_val), b);
	snprintf(b, sizeof(b), "%d /s", st->cfg->kbd_repeat_rate);
	gtk_label_set_text(GTK_LABEL(st->rate_val), b);
	snprintf(b, sizeof(b), "%+.2f", st->cfg->mouse_accel);
	gtk_label_set_text(GTK_LABEL(st->mouse_val), b);
	snprintf(b, sizeof(b), "%.2fx", st->cfg->mouse_scroll);
	gtk_label_set_text(GTK_LABEL(st->scroll_val), b);
	snprintf(b, sizeof(b), "%+.2f", st->cfg->touchpad_accel);
	gtk_label_set_text(GTK_LABEL(st->tp_val), b);

	snprintf(b, sizeof(b), "%d px", st->cfg->win_radius);
	gtk_label_set_text(GTK_LABEL(st->radius_val), b);
	snprintf(b, sizeof(b), "%d px", st->cfg->win_gaps);
	gtk_label_set_text(GTK_LABEL(st->gaps_val), b);
}

/*
 * on_bright_changed - 屏幕亮度滑块变更：仅触发异步硬件调光，无需重载 Niri
 *
 * notify_host 末参传 false 表示仅落盘配置并展示提示，不触发 Niri KDL 重载。
 */
static void on_bright_changed(GtkRange *r, gpointer data)
{
	struct sys_ui_state *st = data;

	if (st->syncing)
		return;
	st->cfg->disp_brightness = (int)(gtk_range_get_value(r) + 0.5);
	update_value_labels(st);
	ms_sys_set_brightness_async(st->cfg->disp_brightness);
	notify_host(st, "已调节屏幕亮度", false);
}

static void on_contrast_changed(GtkRange *r, gpointer data)
{
	struct sys_ui_state *st = data;

	if (st->syncing)
		return;
	st->cfg->disp_contrast = (int)(gtk_range_get_value(r) + 0.5);
	update_value_labels(st);
	ms_sys_set_contrast_async(st->cfg->disp_contrast);
	notify_host(st, "已调节显示器硬件对比度", false);
}

static gboolean on_night_switch(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct sys_ui_state *st = data;

	(void)sw;
	if (st->syncing)
		return FALSE;
	if (state)
		st->cfg->module_flags |= MS_MOD_NIGHT_LIGHT;
	else
		st->cfg->module_flags &= ~MS_MOD_NIGHT_LIGHT;
	ms_config_save(st->cfg);
	ms_sys_ensure_gamma_daemon();
	notify_host(st, state ? "已开启全局护眼暖色温模式"
			      : "已关闭护眼模式并恢复标准色温", false);
	return FALSE;
}

/*
 * on_gamma_slider_changed - 护眼色温与色彩饱和度变更
 *
 * 立即落盘并唤醒 Wayland Gamma LUT 守护进程实现零延迟色温调节，同时通知
 * 宿主同步更新 Niri 全局毛玻璃饱和度参数。
 */
static void on_gamma_slider_changed(GtkRange *r, gpointer data)
{
	struct sys_ui_state *st = data;

	if (st->syncing)
		return;
	if (GTK_WIDGET(r) == st->temp_sc)
		st->cfg->night_temp = (int)(gtk_range_get_value(r) + 0.5);
	else
		st->cfg->disp_saturation = gtk_range_get_value(r);
	update_value_labels(st);
	ms_config_save(st->cfg);
	ms_sys_ensure_gamma_daemon();
	notify_host(st, "已实时更新护眼色温 / 画面色彩曲线并同步 Niri", true);
}

static void on_niri_slider_changed(GtkRange *r, gpointer data)
{
	struct sys_ui_state *st = data;
	GtkWidget *w = GTK_WIDGET(r);
	double v = gtk_range_get_value(r);

	if (st->syncing)
		return;
	if (w == st->delay_sc)
		st->cfg->kbd_repeat_delay = (int)(v + 0.5);
	else if (w == st->rate_sc)
		st->cfg->kbd_repeat_rate = (int)(v + 0.5);
	else if (w == st->mouse_sc)
		st->cfg->mouse_accel = v;
	else if (w == st->scroll_sc)
		st->cfg->mouse_scroll = v;
	else if (w == st->tp_sc)
		st->cfg->touchpad_accel = v;
	else if (w == st->radius_sc)
		st->cfg->win_radius = (int)(v + 0.5);
	else if (w == st->gaps_sc)
		st->cfg->win_gaps = (int)(v + 0.5);
	update_value_labels(st);
	notify_host(st, "已同步系统输入 / 窗口配置到 Niri", true);
}

static void on_accel_seg_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing)
		return;
	st->cfg->mouse_flat = (val == 1);
	set_seg_active(st->accel_btns, 2, val);
	notify_host(st, "已更新 Niri 鼠标加速曲线模式", true);
}

static gboolean on_scroll_sw(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct sys_ui_state *st = data;
	GtkWidget *w = GTK_WIDGET(sw);
	unsigned int bit;

	if (st->syncing)
		return FALSE;
	if (w == st->tp_nat_sw)
		bit = MS_MOD_NATURAL_SCROLL;
	else if (w == st->ms_nat_sw)
		bit = MS_MOD_MOUSE_NAT_SCROLL;
	else if (w == st->focus_mouse_sw)
		bit = MS_MOD_FOCUS_MOUSE;
	else
		bit = MS_MOD_WARP_MOUSE;

	if (state)
		st->cfg->module_flags |= bit;
	else
		st->cfg->module_flags &= ~bit;
	notify_host(st, ms_tr("已更新 Niri 输入交互设置并热重载",
			      "Updated Niri input behavior"), true);
	return FALSE;
}

static void on_col_seg_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing || val < 0 || val >= 4)
		return;
	st->cfg->win_col_width = col_presets[val];
	set_seg_active(st->col_btns, 4, val);
	notify_host(st, ms_tr("已更新 Niri 默认新窗口列宽占比",
			      "Updated Niri default column width"), true);
}

static void on_center_seg_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;
	int val = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "seg-val"));

	if (st->syncing || val < 0 || val >= 3)
		return;
	st->cfg->win_center_col = (enum ms_center_col)val;
	set_seg_active(st->center_btns, 3, val);
	notify_host(st, ms_tr("已更新 Niri 聚焦列自动居中策略",
			      "Updated Niri center-focused-column mode"), true);
}

/* ---------- 2.5 PipeWire 音频、无线网络与会话控制回调 ---------- */

/*
 * on_sink_dd_changed - 切换默认声音输出设备（扬声器/耳机/HDMI）
 *
 * 异步调用 wpctl set-default 后，同步将下方音量滑块与静音按钮切至该节点
 * 最近一次探测的增益与静音态（全程加 syncing 锁避免误发 wpctl set-volume）。
 */
static void on_sink_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct sys_ui_state *st = data;
	guint idx;
	const struct ms_audio_dev *dev;
	char msg[256];
	char vbuf[24];

	(void)obj;
	(void)ps;
	if (st->syncing || !st->audio.available || st->audio.sink_cnt == 0)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->sink_dd));
	if (idx >= st->audio.sink_cnt)
		return;
	dev = &st->audio.sinks[idx];
	ms_sys_set_audio_default_async(dev->id);

	st->syncing = true;
	gtk_range_set_value(GTK_RANGE(st->sink_vol_sc), dev->vol_pct);
	snprintf(vbuf, sizeof(vbuf), "%d%%", dev->vol_pct);
	gtk_label_set_text(GTK_LABEL(st->sink_vol_val), vbuf);
	st->sink_muted = dev->muted;
	update_mute_btn_visual(st->sink_mute_btn, st->sink_muted);
	update_audio_summary_lbl(st);
	st->syncing = false;

	snprintf(msg, sizeof(msg),
		 MS_TR("默认声音输出已切换为：%s",
		       "Default audio output switched to: %s"),
		 dev->name);
	notify_host(st, msg, false);
}

/*
 * on_src_dd_changed - 切换默认麦克风输入设备并同步增益滑块与静音态
 */
static void on_src_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct sys_ui_state *st = data;
	guint idx;
	const struct ms_audio_dev *dev;
	char msg[256];
	char vbuf[24];

	(void)obj;
	(void)ps;
	if (st->syncing || !st->audio.available || st->audio.source_cnt == 0)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->src_dd));
	if (idx >= st->audio.source_cnt)
		return;
	dev = &st->audio.sources[idx];
	ms_sys_set_audio_default_async(dev->id);

	st->syncing = true;
	gtk_range_set_value(GTK_RANGE(st->src_vol_sc), dev->vol_pct);
	snprintf(vbuf, sizeof(vbuf), "%d%%", dev->vol_pct);
	gtk_label_set_text(GTK_LABEL(st->src_vol_val), vbuf);
	st->src_muted = dev->muted;
	update_mute_btn_visual(st->src_mute_btn, st->src_muted);
	update_audio_summary_lbl(st);
	st->syncing = false;

	snprintf(msg, sizeof(msg),
		 MS_TR("默认麦克风输入已切换为：%s",
		       "Default microphone switched to: %s"),
		 dev->name);
	notify_host(st, msg, false);
}

/*
 * on_audio_vol_changed - 输出音量 / 麦克风增益滑块共享回调
 *
 * 通过比对控件指针区分输出与输入通道，底层走原子合并队列异步调 wpctl，
 * 快速拖动滑块时不会堆积大量子进程。
 */
static void on_audio_vol_changed(GtkRange *r, gpointer data)
{
	struct sys_ui_state *st = data;
	bool is_src = (GTK_WIDGET(r) == st->src_vol_sc);
	int pct;
	char vbuf[24];

	if (st->syncing)
		return;
	pct = (int)(gtk_range_get_value(r) + 0.5);
	snprintf(vbuf, sizeof(vbuf), "%d%%", pct);
	gtk_label_set_text(GTK_LABEL(is_src ? st->src_vol_val
					    : st->sink_vol_val), vbuf);
	ms_sys_set_audio_volume_async(is_src, pct);
	update_audio_summary_lbl(st);
}

static void on_audio_mute_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;
	bool is_src = (GTK_WIDGET(btn) == st->src_mute_btn);
	bool muted;

	if (st->syncing)
		return;
	if (is_src) {
		st->src_muted = !st->src_muted;
		muted = st->src_muted;
	} else {
		st->sink_muted = !st->sink_muted;
		muted = st->sink_muted;
	}
	update_mute_btn_visual(GTK_WIDGET(btn), muted);
	ms_sys_set_audio_mute_async(is_src, muted);
	update_audio_summary_lbl(st);
	notify_host(st, is_src
		    ? (muted ? ms_tr("已静音默认麦克风", "Microphone muted")
			     : ms_tr("已取消麦克风静音", "Microphone unmuted"))
		    : (muted ? ms_tr("已静音默认声音输出", "Audio output muted")
			     : ms_tr("已取消声音输出静音",
				     "Audio output unmuted")), false);
}

static gboolean on_wifi_switch(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct sys_ui_state *st = data;

	(void)sw;
	if (st->syncing || !st->sys_st.has_wifi)
		return FALSE;
	ms_sys_set_wifi_async(state ? true : false);
	gtk_label_set_text(
		GTK_LABEL(st->wifi_sub),
		state ? ms_tr("Wi-Fi 无线射频已开启（nmcli 控制）",
			      "Wi-Fi radio enabled (nmcli)")
		      : ms_tr("Wi-Fi 无线射频已关闭（nmcli 控制）",
			      "Wi-Fi radio disabled (nmcli)"));
	notify_host(st, state ? ms_tr("已开启 Wi-Fi 无线射频", "Wi-Fi enabled")
			      : ms_tr("已关闭 Wi-Fi 无线射频",
				      "Wi-Fi disabled"), false);
	return FALSE;
}

static gboolean on_bt_switch(GtkSwitch *sw, gboolean state, gpointer data)
{
	struct sys_ui_state *st = data;

	(void)sw;
	if (st->syncing || !st->sys_st.has_bt)
		return FALSE;
	ms_sys_set_bt_async(state ? true : false);
	notify_host(st, state ? ms_tr("已开启蓝牙控制器", "Bluetooth enabled")
			      : ms_tr("已关闭蓝牙控制器",
				      "Bluetooth disabled"), false);
	return FALSE;
}

static void on_session_act_clicked(GtkButton *btn, gpointer data)
{
	struct sys_ui_state *st = data;
	int act = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "sys-act"));

	ms_sys_session_action_async((enum ms_sys_action)act);
	if (act == MS_SYS_ACT_RELOAD_NIRI)
		notify_host(st, ms_tr("已触发 Niri 热重载配置",
				      "Triggered Niri config reload"), false);
	else if (act == MS_SYS_ACT_LOCK)
		notify_host(st, ms_tr("正在锁定当前会话...",
				      "Locking session..."), false);
	else if (act == MS_SYS_ACT_SUSPEND)
		notify_host(st, ms_tr("正在挂起休眠...",
				      "Suspending system..."), false);
}

static void on_lang_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct sys_ui_state *st = data;
	guint idx;
	enum ms_ui_lang lang;

	(void)obj;
	(void)ps;
	if (st->syncing || !st->lang_dd)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->lang_dd));
	lang = (idx == 1) ? MS_LANG_EN : MS_LANG_ZH_CN;
	if (st->cfg->ui_lang == lang)
		return;
	st->cfg->ui_lang = lang;
	notify_host(st, lang == MS_LANG_EN ?
		    "Language switched to English (Material Shell only)" :
		    "界面语言已切换为简体中文（仅对 Material Shell 生效）",
		    false);
}

static guint notify_sec_to_idx(int sec)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(notify_presets); ++i) {
		if (notify_presets[i] == sec)
			return i;
	}
	return 0U;
}

static void dismiss_mako_all(void)
{
	char *bin = g_find_program_in_path("makoctl");
	char *argv[4];

	if (!bin)
		return;
	argv[0] = bin;
	argv[1] = (char *)"dismiss";
	argv[2] = (char *)"-a";
	argv[3] = NULL;
	g_spawn_async(NULL, argv, NULL,
		      G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
		      NULL, NULL, NULL, NULL);
	g_free(bin);
}

static void on_notify_dd_changed(GObject *obj, GParamSpec *ps, gpointer data)
{
	struct sys_ui_state *st = data;
	guint idx;
	int sec;
	char msg[160];

	(void)obj;
	(void)ps;
	if (st->syncing || !st->notify_dd)
		return;
	idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(st->notify_dd));
	if (idx >= G_N_ELEMENTS(notify_presets))
		return;
	sec = notify_presets[idx];
	if (st->cfg->notify_timeout_sec == sec)
		return;
	st->cfg->notify_timeout_sec = sec;
	if (sec == 0) {
		dismiss_mako_all();
		notify_host(st, ms_tr("通知已关闭（不显示桌面与壳层弹窗通知）",
				      "Notifications disabled"), true);
		return;
	}
	snprintf(msg, sizeof(msg),
		 MS_TR("通知显示时长已设为 %d 秒并实时同步 mako",
		       "Notification duration set to %ds (synced with mako)"),
		 sec);
	notify_host(st, msg, true);
}

/* ---------- 3. 页面组装与生命周期 ---------- */

static void build_lang_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(
		ms_tr("Material Shell 界面语言", "Material Shell Language"));
	GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *note = gtk_label_new(
		ms_tr("（对系统本身的语言无效）",
		      "(Does not affect the system language)"));

	st->lang_dd = gtk_drop_down_new_from_strings(lang_labels);
	set_ptr(st->lang_dd);
	g_signal_connect(st->lang_dd, "notify::selected",
			 G_CALLBACK(on_lang_dd_changed), st);

	gtk_widget_add_css_class(note, "ms-muted");
	gtk_widget_set_valign(note, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(ctrl), note);
	gtk_box_append(GTK_BOX(ctrl), st->lang_dd);

	gtk_box_append(GTK_BOX(grp), make_tile(
		"translate",
		ms_tr("显示语言", "Display Language"),
		ms_tr("切换 Material Shell 设置中心与浮层的界面语言",
		      "Switch UI language for Material Shell & overlays"),
		SYS_SINGLE, ctrl));
	gtk_box_append(GTK_BOX(body), grp);
}

static void build_notify_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(ms_tr("通知设置", "Notifications"));
	const char *opts[5];

	opts[0] = ms_tr("3 秒（默认）", "3s (Default)");
	opts[1] = ms_tr("5 秒", "5s");
	opts[2] = ms_tr("8 秒", "8s");
	opts[3] = ms_tr("不通知", "Off");
	opts[4] = NULL;

	st->notify_dd = gtk_drop_down_new_from_strings(opts);
	set_ptr(st->notify_dd);
	g_signal_connect(st->notify_dd, "notify::selected",
			 G_CALLBACK(on_notify_dd_changed), st);

	gtk_box_append(GTK_BOX(grp), make_tile(
		"notifications",
		ms_tr("通知停留时长", "Notification Duration"),
		ms_tr("控制桌面通知 (mako)、快捷键冲突提示与截屏气泡的显示时长",
		      "Auto-dismiss time for mako, shortcut & capture toasts"),
		SYS_SINGLE, st->notify_dd));
	gtk_box_append(GTK_BOX(body), grp);
}

static void build_audio_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(
		ms_tr("声音输出与麦克风选择（PipeWire 实时控制）",
		      "Audio Output & Microphone (PipeWire)"));
	GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *ref_btn = gtk_button_new_with_label(
		ms_tr("刷新设备", "Refresh"));
	GtkWidget *sink_vol_box;
	GtkWidget *src_vol_box;

	st->audio_summary = gtk_label_new(ms_tr(
		"正在探测 PipeWire 声音与麦克风设备...",
		"Probing PipeWire audio devices..."));
	gtk_label_set_xalign(GTK_LABEL(st->audio_summary), 0.0);
	gtk_label_set_wrap(GTK_LABEL(st->audio_summary), TRUE);
	gtk_widget_set_hexpand(st->audio_summary, TRUE);
	gtk_widget_add_css_class(st->audio_summary, "ms-tile-sub");

	gtk_widget_add_css_class(ref_btn, "ms-outlined");
	set_ptr(ref_btn);
	g_signal_connect(ref_btn, "clicked",
			 G_CALLBACK(on_reprobe_clicked), st);

	gtk_widget_add_css_class(hdr, "ms-tile");
	gtk_widget_add_css_class(hdr, "ms-tile-top");
	gtk_box_append(GTK_BOX(hdr), st->audio_summary);
	gtk_box_append(GTK_BOX(hdr), ref_btn);
	gtk_box_append(GTK_BOX(grp), hdr);

	st->sink_dd = gtk_drop_down_new(NULL, NULL);
	set_ptr(st->sink_dd);
	g_signal_connect(st->sink_dd, "notify::selected",
			 G_CALLBACK(on_sink_dd_changed), st);
	gtk_box_append(GTK_BOX(grp), make_tile(
		"volume_up", ms_tr("声音输出设备（声音选择）",
				   "Audio Output Device"),
		ms_tr("选择默认扬声器、耳机或 HDMI 音频输出，立即生效",
		      "Select default speaker, headset or HDMI output"),
		SYS_MID, st->sink_dd));

	sink_vol_box = make_slider_row(&st->sink_vol_sc, &st->sink_vol_val,
				       0, 150, 1,
				       G_CALLBACK(on_audio_vol_changed), st);
	st->sink_mute_btn = gtk_button_new_with_label(ms_tr("静音", "Mute"));
	gtk_widget_add_css_class(st->sink_mute_btn, "ms-seg-btn");
	set_ptr(st->sink_mute_btn);
	g_signal_connect(st->sink_mute_btn, "clicked",
			 G_CALLBACK(on_audio_mute_clicked), st);
	gtk_box_append(GTK_BOX(sink_vol_box), st->sink_mute_btn);
	gtk_box_append(GTK_BOX(grp), make_tile(
		"tune", ms_tr("输出音量与静音", "Output Volume & Mute"),
		ms_tr("调节默认音频输出音量（最高支持 150% 增益）",
		      "Adjust default output volume (up to 150%)"),
		SYS_MID, sink_vol_box));

	st->src_dd = gtk_drop_down_new(NULL, NULL);
	set_ptr(st->src_dd);
	g_signal_connect(st->src_dd, "notify::selected",
			 G_CALLBACK(on_src_dd_changed), st);
	gtk_box_append(GTK_BOX(grp), make_tile(
		"mic", ms_tr("麦克风输入设备（麦克风选择）",
			     "Microphone Input Device"),
		ms_tr("选择默认录音与语音输入麦克风（自动过滤系统回环）",
		      "Select default microphone input (excludes monitors)"),
		SYS_MID, st->src_dd));

	src_vol_box = make_slider_row(&st->src_vol_sc, &st->src_vol_val,
				      0, 150, 1,
				      G_CALLBACK(on_audio_vol_changed), st);
	st->src_mute_btn = gtk_button_new_with_label(ms_tr("静音", "Mute"));
	gtk_widget_add_css_class(st->src_mute_btn, "ms-seg-btn");
	set_ptr(st->src_mute_btn);
	g_signal_connect(st->src_mute_btn, "clicked",
			 G_CALLBACK(on_audio_mute_clicked), st);
	gtk_box_append(GTK_BOX(src_vol_box), st->src_mute_btn);
	gtk_box_append(GTK_BOX(grp), make_tile(
		"graphic_eq", ms_tr("麦克风增益与静音",
				    "Microphone Gain & Mute"),
		ms_tr("调节默认麦克风拾音音量与一键静音开关",
		      "Adjust default microphone gain and mute state"),
		SYS_BOT, src_vol_box));
	gtk_box_append(GTK_BOX(body), grp);
}

static void build_net_bt_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(
		ms_tr("网络、蓝牙与无线开关", "Network, Bluetooth & Wireless"));
	GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *ref_btn = gtk_button_new_with_label(
		ms_tr("刷新状态", "Refresh"));

	st->net_summary = gtk_label_new(ms_tr(
		"正在探测当前网络与无线状态...",
		"Probing network and radio status..."));
	gtk_label_set_xalign(GTK_LABEL(st->net_summary), 0.0);
	gtk_label_set_wrap(GTK_LABEL(st->net_summary), TRUE);
	gtk_widget_set_hexpand(st->net_summary, TRUE);
	gtk_widget_add_css_class(st->net_summary, "ms-tile-sub");

	gtk_widget_add_css_class(ref_btn, "ms-outlined");
	set_ptr(ref_btn);
	g_signal_connect(ref_btn, "clicked",
			 G_CALLBACK(on_reprobe_clicked), st);

	gtk_widget_add_css_class(hdr, "ms-tile");
	gtk_widget_add_css_class(hdr, "ms-tile-top");
	gtk_box_append(GTK_BOX(hdr), st->net_summary);
	gtk_box_append(GTK_BOX(hdr), ref_btn);
	gtk_box_append(GTK_BOX(grp), hdr);

	st->wifi_sw = gtk_switch_new();
	set_ptr(st->wifi_sw);
	g_signal_connect(st->wifi_sw, "state-set",
			 G_CALLBACK(on_wifi_switch), st);
	gtk_box_append(GTK_BOX(grp), make_tile_sub(
		"wifi", ms_tr("Wi-Fi 无线开关", "Wi-Fi Radio"),
		ms_tr("正在检测无线网卡...", "Detecting Wi-Fi adapter..."),
		SYS_MID, st->wifi_sw, &st->wifi_sub));

	st->bt_sw = gtk_switch_new();
	set_ptr(st->bt_sw);
	g_signal_connect(st->bt_sw, "state-set",
			 G_CALLBACK(on_bt_switch), st);
	gtk_box_append(GTK_BOX(grp), make_tile_sub(
		"bluetooth", ms_tr("蓝牙开关", "Bluetooth Power"),
		ms_tr("正在检测蓝牙适配器...",
		      "Detecting Bluetooth adapter..."),
		SYS_BOT, st->bt_sw, &st->bt_sub));
	gtk_box_append(GTK_BOX(body), grp);
}

static GtkWidget *make_act_btn(const char *label, const char *cls,
			       enum ms_sys_action act,
			       struct sys_ui_state *st)
{
	GtkWidget *b = gtk_button_new_with_label(label);

	gtk_widget_add_css_class(b, cls);
	set_ptr(b);
	g_object_set_data(G_OBJECT(b), "sys-act", GINT_TO_POINTER((int)act));
	g_signal_connect(b, "clicked", G_CALLBACK(on_session_act_clicked), st);
	return b;
}

static void build_sys_info_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(
		ms_tr("系统运行环境与会话快捷控制",
		      "System Environment & Session Controls"));
	GtkWidget *info_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon("computer", 13);
	GtkWidget *acts = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

	gtk_widget_add_css_class(info_row, "ms-tile");
	gtk_widget_add_css_class(info_row, "ms-tile-top");
	gtk_widget_add_css_class(badge, "ms-icon-badge");
	gtk_widget_set_size_request(badge, 36, 36);
	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(ico, 36, 36);
	gtk_box_append(GTK_BOX(badge), ico);

	st->sys_info_lbl = gtk_label_new(ms_tr(
		"正在读取主机内核、时区与内存信息...",
		"Reading host kernel, timezone and memory info..."));
	gtk_label_set_xalign(GTK_LABEL(st->sys_info_lbl), 0.0);
	gtk_label_set_wrap(GTK_LABEL(st->sys_info_lbl), TRUE);
	gtk_widget_set_hexpand(st->sys_info_lbl, TRUE);
	gtk_widget_add_css_class(st->sys_info_lbl, "ms-tile-sub");

	gtk_box_append(GTK_BOX(info_row), badge);
	gtk_box_append(GTK_BOX(info_row), st->sys_info_lbl);
	gtk_box_append(GTK_BOX(grp), info_row);

	gtk_box_append(GTK_BOX(acts), make_act_btn(
		ms_tr("重载 Niri", "Reload Niri"), "ms-outlined",
		MS_SYS_ACT_RELOAD_NIRI, st));
	gtk_box_append(GTK_BOX(acts), make_act_btn(
		ms_tr("锁定屏幕", "Lock Screen"), "ms-tonal",
		MS_SYS_ACT_LOCK, st));
	gtk_box_append(GTK_BOX(acts), make_act_btn(
		ms_tr("挂起休眠", "Suspend"), "ms-outlined",
		MS_SYS_ACT_SUSPEND, st));
	gtk_box_append(GTK_BOX(grp), make_tile(
		"power_settings_new", ms_tr("桌面会话控制", "Session Controls"),
		ms_tr("快速热重载 Niri 配置、锁定当前会话或挂起休眠",
		      "Reload Niri config, lock session or suspend host"),
		SYS_BOT, acts));
	gtk_box_append(GTK_BOX(body), grp);
}

static void build_display_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(ms_tr(
		"显示器分辨率、刷新率与缩放（Niri 实时探测）",
		"Display Resolution, Refresh Rate & Scale (Niri)"));
	GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *re_btn = gtk_button_new_with_label(
		ms_tr("重新探测", "Re-probe"));
	GtkWidget *ap_btn = gtk_button_new_with_label(
		ms_tr("应用显示模式", "Apply Display Mode"));

	st->out_summary = gtk_label_new(ms_tr(
		"正在探测显示器硬件能力...", "Probing display hardware..."));
	gtk_label_set_xalign(GTK_LABEL(st->out_summary), 0.0);
	gtk_label_set_wrap(GTK_LABEL(st->out_summary), TRUE);
	gtk_widget_set_hexpand(st->out_summary, TRUE);
	gtk_widget_add_css_class(st->out_summary, "ms-tile-sub");

	gtk_widget_add_css_class(re_btn, "ms-outlined");
	gtk_widget_add_css_class(ap_btn, "ms-primary");
	set_ptr(re_btn);
	set_ptr(ap_btn);
	g_signal_connect(re_btn, "clicked", G_CALLBACK(on_reprobe_clicked), st);
	g_signal_connect(ap_btn, "clicked",
			 G_CALLBACK(on_apply_display_clicked), st);

	gtk_widget_add_css_class(hdr, "ms-tile");
	gtk_widget_add_css_class(hdr, "ms-tile-top");
	gtk_box_append(GTK_BOX(hdr), st->out_summary);
	gtk_box_append(GTK_BOX(hdr), re_btn);
	gtk_box_append(GTK_BOX(hdr), ap_btn);
	gtk_box_append(GTK_BOX(grp), hdr);

	st->out_dd = gtk_drop_down_new(NULL, NULL);
	st->res_dd = gtk_drop_down_new(NULL, NULL);
	st->rate_dd = gtk_drop_down_new(NULL, NULL);
	st->scale_dd = gtk_drop_down_new_from_strings(scale_labels);
	set_ptr(st->out_dd);
	set_ptr(st->res_dd);
	set_ptr(st->rate_dd);
	set_ptr(st->scale_dd);
	g_signal_connect(st->out_dd, "notify::selected",
			 G_CALLBACK(on_out_dd_changed), st);
	g_signal_connect(st->res_dd, "notify::selected",
			 G_CALLBACK(on_res_dd_changed), st);

	gtk_box_append(GTK_BOX(grp), make_tile(
		"desktop_windows", ms_tr("目标显示器", "Target Output"),
		ms_tr("自动列出 Niri 当前已连接的显示器输出口",
		      "Connected outputs reported by Niri"),
		SYS_MID, st->out_dd));
	gtk_box_append(GTK_BOX(grp), make_tile(
		"aspect_ratio", ms_tr("分辨率", "Resolution"),
		ms_tr("按当前显示器硬件支持的最小到最大分辨率列出",
		      "Supported resolutions for selected display"),
		SYS_MID, st->res_dd));
	gtk_box_append(GTK_BOX(grp), make_tile(
		"speed", ms_tr("刷新率", "Refresh Rate"),
		ms_tr("自动联动当前分辨率支持的全部刷新率档位",
		      "Available refresh rates for selected resolution"),
		SYS_MID, st->rate_dd));
	gtk_box_append(GTK_BOX(grp), make_tile(
		"zoom_in", ms_tr("界面缩放比例", "Display Scale"),
		ms_tr("写入 Niri output scale，点击上方「应用显示模式」生效",
		      "Saved to Niri output scale; click Apply above"),
		SYS_BOT, st->scale_dd));
	gtk_box_append(GTK_BOX(body), grp);
}

static void build_color_group(GtkWidget *body, struct sys_ui_state *st)
{
	GtkWidget *grp = make_group(
		ms_tr("屏幕亮度、护眼模式与色彩调节",
		      "Brightness, Night Light & Color"));

	gtk_box_append(GTK_BOX(grp), make_tile(
		"brightness_6", ms_tr("屏幕亮度", "Screen Brightness"),
		ms_tr("外接屏直调硬件 DDC/CI 背光，笔记本直调内核背光",
		      "Hardware DDC/CI or kernel backlight control"), SYS_TOP,
		make_slider_row(&st->bright_sc, &st->bright_val, 10, 100, 1,
				G_CALLBACK(on_bright_changed), st)));
	gtk_box_append(GTK_BOX(grp), make_tile(
		"tonality", ms_tr("显示器硬件对比度", "Monitor Contrast"),
		ms_tr("通过显示器 DDC/CI VCP 12 实时调节面板对比度",
		      "Live panel contrast via DDC/CI VCP 12"), SYS_MID,
		make_slider_row(&st->contrast_sc, &st->contrast_val, 0, 100, 1,
				G_CALLBACK(on_contrast_changed), st)));

	st->night_sw = gtk_switch_new();
	set_ptr(st->night_sw);
	g_signal_connect(st->night_sw, "state-set",
			 G_CALLBACK(on_night_switch), st);
	gtk_box_append(GTK_BOX(grp), make_tile(
		"bedtime", ms_tr("护眼模式（暖色温防蓝光）", "Night Light"),
		ms_tr("基于 Wayland 硬件 Gamma LUT，全屏零延迟滤除蓝光",
		      "Wayland hardware Gamma LUT blue-light filter"),
		SYS_MID, st->night_sw));

	gtk_box_append(GTK_BOX(grp), make_tile(
		"wb_sunny", ms_tr("护眼色温", "Color Temperature"),
		ms_tr("越低越偏暖黄护眼（推荐夜间 3800K ～ 4500K）",
		      "Lower values are warmer (3800K–4500K recommended)"),
		SYS_MID,
		make_slider_row(&st->temp_sc, &st->temp_val, 2700, 6500, 100,
				G_CALLBACK(on_gamma_slider_changed), st)));
	gtk_box_append(GTK_BOX(grp), make_tile(
		"palette", ms_tr("色彩鲜艳与饱和度增强", "Color Vibrance"),
		ms_tr("联动 Wayland Gamma 鲜明曲线与 Niri 全局毛玻璃饱和度",
		      "Syncs Wayland Gamma vibrance & Niri blur saturation"),
		SYS_BOT,
		make_slider_row(&st->sat_sc, &st->sat_val, 0.50, 1.80, 0.05,
				G_CALLBACK(on_gamma_slider_changed), st)));
	gtk_box_append(GTK_BOX(body), grp);
}

static void build_input_and_wm_groups(GtkWidget *body, struct sys_ui_state *st)
{
	const char *accel_lbls[2];
	const char *col_lbls[4];
	const char *center_lbls[3];
	GtkWidget *g_in = make_group(
		ms_tr("键盘、鼠标与触控板（同步写入 Niri）",
		      "Keyboard, Mouse & Touchpad (Niri Sync)"));
	GtkWidget *g_wm = make_group(
		ms_tr("Niri 窗口布局与外观", "Niri Window Layout & Corners"));

	accel_lbls[0] = ms_tr("自适应", "Adaptive");
	accel_lbls[1] = ms_tr("平坦无加速", "Flat");
	col_lbls[0] = "1/3";
	col_lbls[1] = "1/2";
	col_lbls[2] = "2/3";
	col_lbls[3] = ms_tr("整屏", "Full");
	center_lbls[0] = ms_tr("不自动", "Never");
	center_lbls[1] = ms_tr("溢出时", "Overflow");
	center_lbls[2] = ms_tr("始终", "Always");

	gtk_box_append(GTK_BOX(g_in), make_tile(
		"keyboard", ms_tr("键盘输入延迟 (repeat-delay)",
				  "Key Repeat Delay"),
		ms_tr("长按按键开始连发的等待毫秒数（默认 120 ms）",
		      "Delay in ms before key repeat begins (default 120 ms)"),
		SYS_TOP,
		make_slider_row(&st->delay_sc, &st->delay_val, 80, 800, 10,
				G_CALLBACK(on_niri_slider_changed), st)));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"speed", ms_tr("键盘重复速率 (repeat-rate)",
			       "Key Repeat Rate"),
		ms_tr("按住按键后每秒重复输入字符次数",
		      "Characters repeated per second while held"), SYS_MID,
		make_slider_row(&st->rate_sc, &st->rate_val, 10, 80, 1,
				G_CALLBACK(on_niri_slider_changed), st)));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"mouse", ms_tr("鼠标灵敏度 (accel-speed)",
			       "Mouse Sensitivity"),
		ms_tr("范围 -1.00（极慢）至 +1.00（极快），0.00 为默认",
		      "Pointer speed from -1.00 to +1.00 (0.00 default)"),
		SYS_MID,
		make_slider_row(&st->mouse_sc, &st->mouse_val, -1.00, 1.00,
				0.05, G_CALLBACK(on_niri_slider_changed), st)));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"tune", ms_tr("鼠标加速曲线", "Mouse Acceleration Profile"),
		ms_tr("游戏与精准定位推荐「平坦无加速 (flat)」",
		      "Flat profile recommended for precision & gaming"),
		SYS_MID,
		make_seg(accel_lbls, 2, st->accel_btns,
			 G_CALLBACK(on_accel_seg_clicked), st)));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"swap_vert", ms_tr("鼠标滚轮速度", "Mouse Scroll Factor"),
		ms_tr("缩放鼠标滚轮每次滚动的距离倍率",
		      "Multiplier for mouse wheel scroll distance"), SYS_MID,
		make_slider_row(&st->scroll_sc, &st->scroll_val, 0.30, 3.00,
				0.10, G_CALLBACK(on_niri_slider_changed), st)));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"touch_app", ms_tr("触控板灵敏度", "Touchpad Sensitivity"),
		ms_tr("调节触控板指针移动加速倍率",
		      "Pointer acceleration speed for touchpad"), SYS_MID,
		make_slider_row(&st->tp_sc, &st->tp_val, -1.00, 1.00, 0.05,
				G_CALLBACK(on_niri_slider_changed), st)));

	st->tp_nat_sw = gtk_switch_new();
	st->ms_nat_sw = gtk_switch_new();
	st->focus_mouse_sw = gtk_switch_new();
	st->warp_mouse_sw = gtk_switch_new();
	set_ptr(st->tp_nat_sw);
	set_ptr(st->ms_nat_sw);
	set_ptr(st->focus_mouse_sw);
	set_ptr(st->warp_mouse_sw);
	g_signal_connect(st->tp_nat_sw, "state-set",
			 G_CALLBACK(on_scroll_sw), st);
	g_signal_connect(st->ms_nat_sw, "state-set",
			 G_CALLBACK(on_scroll_sw), st);
	g_signal_connect(st->focus_mouse_sw, "state-set",
			 G_CALLBACK(on_scroll_sw), st);
	g_signal_connect(st->warp_mouse_sw, "state-set",
			 G_CALLBACK(on_scroll_sw), st);
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"touch_app", ms_tr("触控板自然滚动",
				   "Touchpad Natural Scroll"),
		ms_tr("手指上滑内容上移（类触屏直觉方向）",
		      "Content follows finger direction"), SYS_MID,
		st->tp_nat_sw));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"mouse", ms_tr("鼠标滚轮自然滚动", "Mouse Natural Scroll"),
		ms_tr("反转鼠标滚轮上下滚动方向",
		      "Invert mouse wheel scroll direction"),
		SYS_MID, st->ms_nat_sw));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"center_focus_strong", ms_tr("鼠标悬停自动聚焦窗口",
					     "Focus Follows Mouse"),
		ms_tr("指针滑入窗口即切换焦点，无需点击（不自动滚屏）",
		      "Focus window under pointer without auto-scrolling"),
		SYS_MID, st->focus_mouse_sw));
	gtk_box_append(GTK_BOX(g_in), make_tile(
		"near_me", ms_tr("切窗时指针自动跟随",
				 "Warp Mouse to Focus"),
		ms_tr("键盘切换活动窗口时自动将指针移至新聚焦窗口中心",
		      "Move pointer to newly focused window automatically"),
		SYS_BOT, st->warp_mouse_sw));
	gtk_box_append(GTK_BOX(body), g_in);

	gtk_box_append(GTK_BOX(g_wm), make_tile(
		"rounded_corner", ms_tr("全局应用窗口圆角",
					"Global Window Corner Radius"),
		ms_tr("所有 Niri 应用窗口的默认四角圆角半径（即时生效）",
		      "Default corner radius for all Niri windows"),
		SYS_TOP,
		make_slider_row(&st->radius_sc, &st->radius_val, 0, 28, 1,
				G_CALLBACK(on_niri_slider_changed), st)));
	gtk_box_append(GTK_BOX(g_wm), make_tile(
		"view_quilt", ms_tr("窗口平铺间距 (gaps)",
				    "Window Tiling Gaps"),
		ms_tr("平铺窗口之间及窗口到屏幕边缘的留白间距",
		      "Spacing between tiled windows and screen edges"),
		SYS_MID,
		make_slider_row(&st->gaps_sc, &st->gaps_val, 0, 32, 1,
				G_CALLBACK(on_niri_slider_changed), st)));
	gtk_box_append(GTK_BOX(g_wm), make_tile(
		"view_column", ms_tr("默认新窗口列宽占比",
				     "Default Column Width"),
		ms_tr("新打开应用窗口在 Niri 滚动布局中的初始宽度比例",
		      "Initial column width proportion for new windows"),
		SYS_MID,
		make_seg(col_lbls, 4, st->col_btns,
			 G_CALLBACK(on_col_seg_clicked), st)));
	gtk_box_append(GTK_BOX(g_wm), make_tile(
		"view_carousel",
		ms_tr("聚焦列自动居中策略", "Center Focused Column"),
		ms_tr("切换窗口焦点时 Niri 横向卷轴自动居中行为",
		      "Niri horizontal scroll centering on focus change"),
		SYS_BOT,
		make_seg(center_lbls, 3, st->center_btns,
			 G_CALLBACK(on_center_seg_clicked), st)));
	gtk_box_append(GTK_BOX(body), g_wm);
}

static void on_sys_page_destroy(GtkWidget *w, gpointer data)
{
	struct sys_ui_state *st = data;

	(void)w;
	if (!st)
		return;
	st->destroyed = true;
	st->page_root = NULL;
	sys_unref(st);
}

GtkWidget *ms_sys_ui_create(struct ms_config *cfg,
			    ms_sys_ui_notify_fn notify_cb,
			    void *user_data)
{
	struct sys_ui_state *st = g_new0(struct sys_ui_state, 1);
	GtkWidget *scr = gtk_scrolled_window_new();
	GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

	st->refcnt = 1;
	st->page_root = scr;
	st->cfg = cfg;
	st->notify_cb = notify_cb;
	st->user_data = user_data;

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr),
				       GTK_POLICY_NEVER,
				       GTK_POLICY_EXTERNAL);
	gtk_widget_set_vexpand(scr, TRUE);
	gtk_widget_set_margin_end(body, 6);
	gtk_widget_set_margin_bottom(body, 8);

	build_lang_group(body, st);
	build_notify_group(body, st);
	build_audio_group(body, st);
	build_display_group(body, st);
	build_color_group(body, st);
	build_input_and_wm_groups(body, st);
	build_net_bt_group(body, st);
	build_sys_info_group(body, st);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	g_object_set_data(G_OBJECT(scr), "sys-ui-state", st);
	g_signal_connect(scr, "destroy", G_CALLBACK(on_sys_page_destroy), st);
	ms_sys_ui_sync(scr);
	return scr;
}

/*
 * ms_sys_ui_sync - 将 cfg 中全部系统参数反向同步到界面控件
 *
 * 缩放比例与默认列宽采用最近邻预设匹配（fabs 最小差），兼容手工编辑配置
 * 文件产生的非精确浮点值；全程持 syncing 锁屏蔽回调回写。
 */
void ms_sys_ui_sync(GtkWidget *page)
{
	struct sys_ui_state *st;
	guint i;
	guint best_s = 0;
	int best_c = 1;
	double min_d = 9.0;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "sys-ui-state");
	if (!st || !st->cfg)
		return;

	st->syncing = true;
	if (st->lang_dd)
		gtk_drop_down_set_selected(
			GTK_DROP_DOWN(st->lang_dd),
			st->cfg->ui_lang == MS_LANG_EN ? 1U : 0U);
	if (st->notify_dd)
		gtk_drop_down_set_selected(
			GTK_DROP_DOWN(st->notify_dd),
			notify_sec_to_idx(st->cfg->notify_timeout_sec));
	gtk_range_set_value(GTK_RANGE(st->bright_sc), st->cfg->disp_brightness);
	gtk_range_set_value(GTK_RANGE(st->contrast_sc), st->cfg->disp_contrast);
	gtk_switch_set_active(
		GTK_SWITCH(st->night_sw),
		(st->cfg->module_flags & MS_MOD_NIGHT_LIGHT) != 0);
	gtk_range_set_value(GTK_RANGE(st->temp_sc), st->cfg->night_temp);
	gtk_range_set_value(GTK_RANGE(st->sat_sc), st->cfg->disp_saturation);

	gtk_range_set_value(GTK_RANGE(st->delay_sc), st->cfg->kbd_repeat_delay);
	gtk_range_set_value(GTK_RANGE(st->rate_sc), st->cfg->kbd_repeat_rate);
	gtk_range_set_value(GTK_RANGE(st->mouse_sc), st->cfg->mouse_accel);
	set_seg_active(st->accel_btns, 2, st->cfg->mouse_flat ? 1 : 0);
	gtk_range_set_value(GTK_RANGE(st->scroll_sc), st->cfg->mouse_scroll);
	gtk_range_set_value(GTK_RANGE(st->tp_sc), st->cfg->touchpad_accel);
	gtk_switch_set_active(
		GTK_SWITCH(st->tp_nat_sw),
		(st->cfg->module_flags & MS_MOD_NATURAL_SCROLL) != 0);
	gtk_switch_set_active(
		GTK_SWITCH(st->ms_nat_sw),
		(st->cfg->module_flags & MS_MOD_MOUSE_NAT_SCROLL) != 0);
	gtk_switch_set_active(
		GTK_SWITCH(st->focus_mouse_sw),
		(st->cfg->module_flags & MS_MOD_FOCUS_MOUSE) != 0);
	gtk_switch_set_active(
		GTK_SWITCH(st->warp_mouse_sw),
		(st->cfg->module_flags & MS_MOD_WARP_MOUSE) != 0);

	gtk_range_set_value(GTK_RANGE(st->radius_sc), st->cfg->win_radius);
	gtk_range_set_value(GTK_RANGE(st->gaps_sc), st->cfg->win_gaps);
	set_seg_active(st->center_btns, 3, (int)st->cfg->win_center_col);

	for (i = 0; i < G_N_ELEMENTS(scale_presets); ++i) {
		double d = fabs(st->cfg->disp_scale - scale_presets[i]);

		if (d < min_d) {
			min_d = d;
			best_s = i;
		}
	}
	gtk_drop_down_set_selected(GTK_DROP_DOWN(st->scale_dd), best_s);

	min_d = 9.0;
	for (i = 0; i < G_N_ELEMENTS(col_presets); ++i) {
		double d = fabs(st->cfg->win_col_width - col_presets[i]);

		if (d < min_d) {
			min_d = d;
			best_c = (int)i;
		}
	}
	set_seg_active(st->col_btns, 4, best_c);
	update_value_labels(st);
	st->syncing = false;
}

void ms_sys_ui_on_enter(GtkWidget *page)
{
	struct sys_ui_state *st;
	bool first;

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "sys-ui-state");
	if (!st || st->destroyed)
		return;
	first = !st->probed;
	st->probed = true;
	/* 每次切入系统页均后台轻量刷新音频/网络/系统状态，首次附带亮度探测 */
	start_sys_probe_async(st, first, false);
}
