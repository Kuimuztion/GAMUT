/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "i18n.h"
#include "sys_ctrl.h"
#include "sys_ui.h"

#define SYS_MAX_RES	32
#define SYS_MAX_RATES	16

enum sys_pos {
	SYS_SINGLE	= 0,
	SYS_TOP		= 1,
	SYS_MID		= 2,
	SYS_BOT		= 3,
};

struct sys_res_opt {
	int	w;
	int	h;
};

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

	GtkWidget		*lang_dd;
	GtkWidget		*notify_dd;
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

	GtkWidget		*radius_sc;
	GtkWidget		*radius_val;
	GtkWidget		*gaps_sc;
	GtkWidget		*gaps_val;
	GtkWidget		*col_btns[4];
};

static const double scale_presets[] = { 1.00, 1.25, 1.50, 1.75, 2.00 };
static const char *const scale_labels[] = {
	"1.00x (100%)", "1.25x (125%)", "1.50x (150%)",
	"1.75x (175%)", "2.00x (200%)", NULL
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

static GtkWidget *make_tile(const char *icon, const char *title,
			    const char *sub, enum sys_pos pos, GtkWidget *ctrl)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *ico = make_micon(icon, 13);
	GtkWidget *txt = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *tl = gtk_label_new(title);
	GtkWidget *sl = gtk_label_new(sub);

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
	gtk_widget_add_css_class(sl, "ms-tile-sub");
	gtk_widget_set_hexpand(txt, TRUE);
	gtk_widget_set_valign(txt, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(txt), tl);
	if (sub && sub[0] != '\0')
		gtk_box_append(GTK_BOX(txt), sl);

	gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), badge);
	gtk_box_append(GTK_BOX(row), txt);
	gtk_box_append(GTK_BOX(row), ctrl);
	return row;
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
	st->syncing = false;
}

struct sys_probe_job {
	struct sys_ui_state	*st;
	struct ms_output_info	outputs[MS_MAX_OUTPUTS];
	size_t			out_cnt;
	int			hw_bright;
	bool			detect_hw;
	bool			has_hw_bright;
	bool			notify_done;
};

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
		apply_display_probe_ui(st);
		if (j->has_hw_bright && st->cfg && st->page_root) {
			st->cfg->disp_brightness = j->hw_bright;
			ms_sys_ui_sync(st->page_root);
		}
		if (j->notify_done)
			notify_host(st,
				    "已重新探测 Niri 显示器分辨率与刷新率列表",
				    false);
	}
	sys_unref(st);
	g_free(j);
	return G_SOURCE_REMOVE;
}

static gpointer sys_probe_worker(gpointer data)
{
	struct sys_probe_job *j = data;
	int hw_b = 0;

	j->out_cnt = ms_sys_probe_outputs(j->outputs, MS_MAX_OUTPUTS);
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

	(void)btn;
	if (!out || ridx >= st->res_cnt || fidx >= st->rate_cnt)
		return;
	snprintf(st->cfg->disp_output, sizeof(st->cfg->disp_output),
		 "%s", out->name);
	snprintf(st->cfg->disp_mode, sizeof(st->cfg->disp_mode),
		 "%dx%d@%.3f", st->res_opts[ridx].w, st->res_opts[ridx].h,
		 (double)st->rate_opts[fidx] / 1000.0);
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
	unsigned int bit = (GTK_WIDGET(sw) == st->tp_nat_sw)
			   ? MS_MOD_NATURAL_SCROLL : MS_MOD_MOUSE_NAT_SCROLL;

	if (st->syncing)
		return FALSE;
	if (state)
		st->cfg->module_flags |= bit;
	else
		st->cfg->module_flags &= ~bit;
	notify_host(st, "已更新 Niri 滚动方向并热重载", true);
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
	notify_host(st, "已更新 Niri 默认新窗口列宽占比", true);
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
	set_ptr(st->tp_nat_sw);
	set_ptr(st->ms_nat_sw);
	g_signal_connect(st->tp_nat_sw, "state-set",
			 G_CALLBACK(on_scroll_sw), st);
	g_signal_connect(st->ms_nat_sw, "state-set",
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
		SYS_BOT, st->ms_nat_sw));
	gtk_box_append(GTK_BOX(body), g_in);

	gtk_box_append(GTK_BOX(g_wm), make_tile(
		"rounded_corner", ms_tr("全局应用窗口圆角",
					"Global Window Corner Radius"),
		ms_tr("所有 Niri 窗口默认四角圆角半径（Kitty 独立保持 18px）",
		      "Corner radius for Niri windows (Kitty keeps 18px)"),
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
		SYS_BOT,
		make_seg(col_lbls, 4, st->col_btns,
			 G_CALLBACK(on_col_seg_clicked), st)));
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
	build_display_group(body, st);
	build_color_group(body, st);
	build_input_and_wm_groups(body, st);

	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), body);
	g_object_set_data(G_OBJECT(scr), "sys-ui-state", st);
	g_signal_connect(scr, "destroy", G_CALLBACK(on_sys_page_destroy), st);
	ms_sys_ui_sync(scr);
	return scr;
}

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

	gtk_range_set_value(GTK_RANGE(st->radius_sc), st->cfg->win_radius);
	gtk_range_set_value(GTK_RANGE(st->gaps_sc), st->cfg->win_gaps);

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

	if (!page)
		return;
	st = g_object_get_data(G_OBJECT(page), "sys-ui-state");
	if (!st || st->destroyed)
		return;
	if (!st->probed) {
		st->probed = true;
		start_sys_probe_async(st, true, false);
	}
}
