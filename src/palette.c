/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * palette.c - 壁纸动态取色与 Material 3 (Android 17 Expressive) 色板合成引擎
 *
 * 算法流水线：
 *   1. 将壁纸缩放到 64x64 像素，按 HSV 色相切分为 12 个 30° 色相桶并剔除低饱和/
 *      极暗像素，以饱和度×明度为权重提取 3 个互不邻近的种子色与整体平均亮度。
 *   2. 依据明暗模式、chroma_boost 与 surface_tint 生成完整 M3 表面与强调色，
 *      所有前景/背景对均经 WCAG 2.1 相对亮度公式校核，确保正文对比度 >= 4.5:1。
 */
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "palette.h"
#include "thumbs.h"

/* 参照 lumigtk 的壁纸采样超参数：64px 缩略图 + 12 个 30° 色相分箱 */
#define MS_HUE_BINS	12
#define MS_SAMPLE_SIZE	64
#define MS_MIN_SAT	0.25
#define MS_MIN_VAL	0.20
#define MS_WCAG_MIN	4.5

/* HSL 色彩三元组：h ∈ [0,360)，s/l ∈ [0,1]，用于色相偏移与对比度调明暗 */
struct ms_hsl {
	double	h;
	double	s;
	double	l;
};

/* 单个 30° 色相分箱的加权 RGB 累加器，用于按权重求取每桶代表主色 */
struct ms_hue_bin {
	double	r;
	double	g;
	double	b;
	double	w;
};

static double clamp01(double v)
{
	if (v < 0.0)
		return 0.0;
	if (v > 1.0)
		return 1.0;
	return v;
}

static uint8_t to_u8(double v)
{
	int iv = (int)(clamp01(v) * 255.0 + 0.5);

	return (uint8_t)iv;
}

/*
 * linear_chan - 按 IEC 61966-2-1 sRGB 传递函数将 8 位分量反伽马线性化
 *
 * 阈值 0.04045 与幂指数 2.4 为 W3C WCAG 2.1 相对亮度规范的标准常量。
 */
static double linear_chan(uint8_t c)
{
	double s = c / 255.0;

	if (s <= 0.04045)
		return s / 12.92;
	return pow((s + 0.055) / 1.055, 2.4);
}

static double relative_luma(struct ms_rgb c)
{
	return 0.2126 * linear_chan(c.r) + 0.7152 * linear_chan(c.g) +
	       0.0722 * linear_chan(c.b);
}

double ms_rgb_contrast_ratio(struct ms_rgb a, struct ms_rgb b)
{
	double la = relative_luma(a);
	double lb = relative_luma(b);
	double hi = la > lb ? la : lb;
	double lo = la < lb ? la : lb;

	return (hi + 0.05) / (lo + 0.05);
}

int ms_rgb_to_hex(struct ms_rgb c, char *buf, size_t cap)
{
	if (!buf || cap < 8)
		return -EINVAL;
	snprintf(buf, cap, "#%02x%02x%02x", c.r, c.g, c.b);
	return 0;
}

/* ---------- HSV / HSL 色彩空间转换 ---------- */

static void rgb_to_hsv(double r, double g, double b,
		       double *h, double *s, double *v)
{
	double mx = r > g ? r : g;
	double mn = r < g ? r : g;
	double d;

	mx = mx > b ? mx : b;
	mn = mn < b ? mn : b;
	d = mx - mn;
	*v = mx;
	*s = mx > 0.0 ? d / mx : 0.0;
	if (d <= 0.0) {
		*h = 0.0;
		return;
	}
	if (mx == r)
		*h = 60.0 * ((g - b) / d);
	else if (mx == g)
		*h = 60.0 * ((b - r) / d + 2.0);
	else
		*h = 60.0 * ((r - g) / d + 4.0);
	if (*h < 0.0)
		*h += 360.0;
}

static struct ms_rgb hsv_to_rgb(double h, double s, double v)
{
	double sector;
	int idx;
	double f;
	double p;
	double q;
	double t;
	double r;
	double g;
	double b;
	struct ms_rgb out;

	while (h < 0.0)
		h += 360.0;
	while (h >= 360.0)
		h -= 360.0;
	sector = h / 60.0;
	idx = (int)sector;
	f = sector - idx;
	p = v * (1.0 - s);
	q = v * (1.0 - s * f);
	t = v * (1.0 - s * (1.0 - f));

	switch (idx) {
	case 0:
		r = v;
		g = t;
		b = p;
		break;
	case 1:
		r = q;
		g = v;
		b = p;
		break;
	case 2:
		r = p;
		g = v;
		b = t;
		break;
	case 3:
		r = p;
		g = q;
		b = v;
		break;
	case 4:
		r = t;
		g = p;
		b = v;
		break;
	default:
		r = v;
		g = p;
		b = q;
		break;
	}
	out.r = to_u8(r);
	out.g = to_u8(g);
	out.b = to_u8(b);
	return out;
}

static struct ms_hsl rgb_to_hsl(struct ms_rgb c)
{
	double r = c.r / 255.0;
	double g = c.g / 255.0;
	double b = c.b / 255.0;
	double mx = r > g ? r : g;
	double mn = r < g ? r : g;
	double d;
	struct ms_hsl out;

	mx = mx > b ? mx : b;
	mn = mn < b ? mn : b;
	d = mx - mn;
	out.l = (mx + mn) * 0.5;
	if (d <= 1e-6) {
		out.h = 0.0;
		out.s = 0.0;
		return out;
	}
	out.s = out.l > 0.5 ? d / (2.0 - mx - mn) : d / (mx + mn);
	if (mx == r)
		out.h = 60.0 * ((g - b) / d + (g < b ? 6.0 : 0.0));
	else if (mx == g)
		out.h = 60.0 * ((b - r) / d + 2.0);
	else
		out.h = 60.0 * ((r - g) / d + 4.0);
	return out;
}

static double hue_channel(double p, double q, double t)
{
	if (t < 0.0)
		t += 1.0;
	if (t > 1.0)
		t -= 1.0;
	if (t < 1.0 / 6.0)
		return p + (q - p) * 6.0 * t;
	if (t < 0.5)
		return q;
	if (t < 2.0 / 3.0)
		return p + (q - p) * (2.0 / 3.0 - t) * 6.0;
	return p;
}

static struct ms_rgb hsl_to_rgb(double h, double s, double l)
{
	struct ms_rgb out;
	double q;
	double p;
	double hk;

	s = clamp01(s);
	l = clamp01(l);
	if (s <= 1e-6) {
		out.r = to_u8(l);
		out.g = out.r;
		out.b = out.r;
		return out;
	}
	while (h < 0.0)
		h += 360.0;
	while (h >= 360.0)
		h -= 360.0;
	q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
	p = 2.0 * l - q;
	hk = h / 360.0;

	out.r = to_u8(hue_channel(p, q, hk + 1.0 / 3.0));
	out.g = to_u8(hue_channel(p, q, hk));
	out.b = to_u8(hue_channel(p, q, hk - 1.0 / 3.0));
	return out;
}

/* ---------- 参照 lumigtk 的 12 分箱壁纸采样 ---------- */

static int hue_bin(double h)
{
	int bin = (int)(h / 30.0);

	if (bin < 0)
		return 0;
	return bin >= MS_HUE_BINS ? MS_HUE_BINS - 1 : bin;
}

static int bin_distance(int a, int b)
{
	int d = a > b ? a - b : b - a;

	return d > MS_HUE_BINS / 2 ? MS_HUE_BINS - d : d;
}

static bool far_enough(int bin, const int *chosen, int n)
{
	int i;

	for (i = 0; i < n; ++i) {
		if (bin_distance(bin, chosen[i]) < 2)
			return false;
	}
	return true;
}

static void sort_bins_by_weight(const struct ms_hue_bin acc[MS_HUE_BINS],
				int order[MS_HUE_BINS])
{
	int i;
	int j;

	for (i = 0; i < MS_HUE_BINS; ++i)
		order[i] = i;
	for (i = 0; i < MS_HUE_BINS; ++i) {
		for (j = i + 1; j < MS_HUE_BINS; ++j) {
			if (acc[order[j]].w > acc[order[i]].w) {
				int tmp = order[i];

				order[i] = order[j];
				order[j] = tmp;
			}
		}
	}
}

/*
 * pick_seeds - 从 12 个色相分箱选出最多 3 个主色并补齐三分色环
 *
 * 与 lumigtk/src/settings.c 的 pick_palette 一致：
 * 1) 过滤权重低于总权重 3% 的噪声分箱；
 * 2) 保证任意两主色相距 >= 2 个分箱（约 60°）；
 * 3) 不足 3 色时以 +120° 旋转色环补齐；
 * 4) 钳位饱和度 >= 0.55、明度在 [0.60, 0.95]，避免发灰或过暗。
 */
static bool pick_seeds(const struct ms_hue_bin acc[MS_HUE_BINS],
		       struct ms_rgb out[MS_SEED_COUNT])
{
	int order[MS_HUE_BINS];
	int chosen[MS_SEED_COUNT] = { 0 };
	double hue[MS_SEED_COUNT];
	double sat[MS_SEED_COUNT];
	double val[MS_SEED_COUNT];
	double total = 0.0;
	int n = 0;
	int i;

	for (i = 0; i < MS_HUE_BINS; ++i)
		total += acc[i].w;
	if (total <= 0.0)
		return false;

	sort_bins_by_weight(acc, order);

	for (i = 0; i < MS_HUE_BINS && n < MS_SEED_COUNT; ++i) {
		int b = order[i];
		double w = acc[b].w;

		if (w < total * 0.03)
			break;
		if (n > 0 && !far_enough(b, chosen, n))
			continue;
		chosen[n] = b;
		rgb_to_hsv(acc[b].r / w, acc[b].g / w, acc[b].b / w,
			   &hue[n], &sat[n], &val[n]);
		++n;
	}
	if (n == 0)
		return false;

	for (i = n; i < MS_SEED_COUNT; ++i) {
		hue[i] = hue[0] + 120.0 * i;
		if (hue[i] >= 360.0)
			hue[i] -= 360.0;
		sat[i] = sat[0];
		val[i] = val[0];
	}

	for (i = 0; i < MS_SEED_COUNT; ++i) {
		if (sat[i] < 0.55)
			sat[i] = 0.55;
		if (val[i] < 0.60)
			val[i] = 0.60;
		if (val[i] > 0.95)
			val[i] = 0.95;
		out[i] = hsv_to_rgb(hue[i], sat[i], val[i]);
	}
	return true;
}

static void accumulate_row(const guchar *row, int w, int nch,
			   struct ms_hue_bin acc[MS_HUE_BINS],
			   double *luma_sum)
{
	int x;

	for (x = 0; x < w; ++x) {
		const guchar *p = row + x * nch;
		double r = p[0] / 255.0;
		double g = p[1] / 255.0;
		double b = p[2] / 255.0;
		double h;
		double s;
		double v;
		double wgt;
		int k;

		*luma_sum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
		rgb_to_hsv(r, g, b, &h, &s, &v);
		if (s < MS_MIN_SAT || v < MS_MIN_VAL)
			continue;
		wgt = s * v;
		k = hue_bin(h);
		acc[k].r += r * wgt;
		acc[k].g += g * wgt;
		acc[k].b += b * wgt;
		acc[k].w += wgt;
	}
}

int ms_palette_sample_image(const char *path,
			    struct ms_rgb seeds_out[MS_SEED_COUNT],
			    double *luma_out)
{
	GdkPixbuf *pb;
	struct ms_hue_bin acc[MS_HUE_BINS];
	double luma_sum = 0.0;
	const guchar *px;
	int w;
	int h;
	int stride;
	int nch;
	int y;
	int ret = 0;

	if (!path || !seeds_out)
		return -EINVAL;

	pb = ms_png_load_scaled(path, MS_SAMPLE_SIZE, MS_SAMPLE_SIZE, true);
	if (!pb)
		pb = gdk_pixbuf_new_from_file_at_scale(path, MS_SAMPLE_SIZE,
						       MS_SAMPLE_SIZE,
						       TRUE, NULL);
	if (!pb)
		return -ENOENT;

	memset(acc, 0, sizeof(acc));
	w = gdk_pixbuf_get_width(pb);
	h = gdk_pixbuf_get_height(pb);
	stride = gdk_pixbuf_get_rowstride(pb);
	nch = gdk_pixbuf_get_n_channels(pb);
	px = gdk_pixbuf_get_pixels(pb);

	if (w <= 0 || h <= 0 || nch < 3) {
		ret = -ENODATA;
		/* 图像尺寸或通道数无效，释放 pixbuf 后退出 */
		goto out_unref;
	}

	for (y = 0; y < h; ++y)
		accumulate_row(px + y * stride, w, nch, acc, &luma_sum);

	if (luma_out)
		*luma_out = clamp01(luma_sum / (double)(w * h));

	if (!pick_seeds(acc, seeds_out))
		ret = -ENODATA;

out_unref:
	/* 释放解码后的缩略图 pixbuf */
	g_object_unref(pb);
	return ret;
}

/* ---------- Material 3 Expressive Tonal 色板与 WCAG 对比度守护 ---------- */

/*
 * ensure_contrast - 调整前景亮度直至满足 WCAG AA 对比度（默认 >= 4.5）
 *
 * 在保持色相的前提下迭代拉远前景与背景的明度；若仍不足则回退纯白或纯黑，
 * 保证任何极端壁纸（如亮黄/高饱和青）都不会出现文字难以辨认的问题。
 */
static struct ms_rgb ensure_contrast(struct ms_rgb bg, struct ms_rgb fg,
				     double min_ratio)
{
	const struct ms_rgb pure_white = { 255, 255, 255 };
	const struct ms_rgb pure_black = { 16, 18, 24 };
	struct ms_hsl hsl;
	bool lighten;
	int step;

	if (ms_rgb_contrast_ratio(fg, bg) >= min_ratio)
		return fg;

	hsl = rgb_to_hsl(fg);
	lighten = relative_luma(bg) < 0.32;

	for (step = 0; step < 24; ++step) {
		hsl.l += lighten ? 0.04 : -0.04;
		hsl.l = clamp01(hsl.l);
		fg = hsl_to_rgb(hsl.h, hsl.s, hsl.l);
		if (ms_rgb_contrast_ratio(fg, bg) >= min_ratio)
			return fg;
	}

	return ms_rgb_contrast_ratio(pure_white, bg) >=
	       ms_rgb_contrast_ratio(pure_black, bg) ?
	       pure_white : pure_black;
}

static double scale_sat(double base_s, double mult, double boost,
			double lo, double hi)
{
	double v = base_s * mult * boost;

	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static void fill_dark_accents(const struct ms_hsl seeds[MS_SEED_COUNT],
			      double boost, struct ms_palette *p)
{
	p->primary = hsl_to_rgb(seeds[0].h,
				scale_sat(seeds[0].s, 0.85, boost, 0.48, 0.92),
				0.78);
	p->on_primary = ensure_contrast(p->primary,
					hsl_to_rgb(seeds[0].h, 0.65, 0.16),
					MS_WCAG_MIN);
	p->primary_container = hsl_to_rgb(seeds[0].h,
					  scale_sat(seeds[0].s, 0.56, boost,
						    0.30, 0.68), 0.28);
	p->on_primary_container = ensure_contrast(
		p->primary_container,
		hsl_to_rgb(seeds[0].h, 0.72, 0.90), MS_WCAG_MIN);

	p->secondary = hsl_to_rgb(seeds[1].h,
				  scale_sat(seeds[1].s, 0.46, boost, 0.22,
					    0.58), 0.76);
	p->on_secondary = ensure_contrast(p->secondary,
					  hsl_to_rgb(seeds[1].h, 0.45, 0.17),
					  MS_WCAG_MIN);
	p->secondary_container = hsl_to_rgb(seeds[1].h,
					    scale_sat(seeds[1].s, 0.34, boost,
						      0.16, 0.45), 0.25);
	p->on_secondary_container = ensure_contrast(
		p->secondary_container,
		hsl_to_rgb(seeds[1].h, 0.55, 0.90), MS_WCAG_MIN);

	p->tertiary = hsl_to_rgb(seeds[2].h,
				 scale_sat(seeds[2].s, 0.80, boost, 0.46, 0.92),
				 0.78);
	p->on_tertiary = ensure_contrast(p->tertiary,
					 hsl_to_rgb(seeds[2].h, 0.65, 0.16),
					 MS_WCAG_MIN);
	p->tertiary_container = hsl_to_rgb(seeds[2].h,
					   scale_sat(seeds[2].s, 0.52, boost,
						     0.28, 0.64), 0.28);
	p->on_tertiary_container = ensure_contrast(
		p->tertiary_container,
		hsl_to_rgb(seeds[2].h, 0.76, 0.92), MS_WCAG_MIN);
}

/*
 * fill_dark_surfaces - 基于壁纸种子色生成同色系深色 Material 3 表面层级
 *
 * 摒弃传统死板纯黑底色，直接继承种子色色相（绿->深墨绿、蓝->深海蓝、
 * 粉->深玫瑰暗调），依据 surface_tint 调节表面饱和度，并以 WCAG 4.5:1
 * 校核全部文字前景色确保清晰可读。
 */
static void fill_dark_surfaces(struct ms_rgb seed0, double tint,
			       struct ms_palette *p)
{
	struct ms_hsl sh = rgb_to_hsl(seed0);
	double s_scale = sh.s < 0.08 ? sh.s / 0.08 : 1.0;
	double base_s = clamp01(0.18 + tint * 1.15) * s_scale;
	double hi_s = clamp01(base_s * 1.15);
	struct ms_rgb fg0;
	struct ms_rgb fg1;

	if (base_s > 0.52)
		base_s = 0.52;
	if (hi_s > 0.58)
		hi_s = 0.58;

	p->surface = hsl_to_rgb(sh.h, base_s * 0.88, 0.095);
	p->surface_container_low = hsl_to_rgb(sh.h, base_s * 0.94, 0.125);
	p->surface_container = hsl_to_rgb(sh.h, base_s, 0.160);
	p->surface_container_high = hsl_to_rgb(sh.h, hi_s, 0.205);
	p->surface_container_highest = hsl_to_rgb(sh.h, hi_s, 0.255);

	fg0 = hsl_to_rgb(sh.h, clamp01(base_s * 0.35), 0.93);
	fg1 = hsl_to_rgb(sh.h, clamp01(base_s * 0.40), 0.76);
	p->on_surface = ensure_contrast(p->surface_container, fg0,
					MS_WCAG_MIN);
	p->on_surface_variant = ensure_contrast(p->surface_container, fg1,
						MS_WCAG_MIN);
	p->outline = hsl_to_rgb(sh.h, clamp01(base_s * 0.60), 0.56);
	p->outline_variant = hsl_to_rgb(sh.h, clamp01(base_s * 0.55), 0.32);
	p->glass_highlight = hsl_to_rgb(sh.h, clamp01(base_s * 0.30), 0.96);

	p->error = (struct ms_rgb){ 255, 180, 171 };
	p->on_error = (struct ms_rgb){ 105, 0, 5 };
	p->error_container = (struct ms_rgb){ 147, 0, 10 };
	p->on_error_container = (struct ms_rgb){ 255, 218, 214 };
}

static void fill_light_accents(const struct ms_hsl seeds[MS_SEED_COUNT],
			       double boost, struct ms_palette *p)
{
	const struct ms_rgb white = { 255, 255, 255 };

	p->primary = hsl_to_rgb(seeds[0].h,
				scale_sat(seeds[0].s, 0.82, boost, 0.48, 0.90),
				0.34);
	p->on_primary = ensure_contrast(p->primary, white, MS_WCAG_MIN);
	p->primary_container = hsl_to_rgb(seeds[0].h,
					  scale_sat(seeds[0].s, 0.82, boost,
						    0.46, 0.88), 0.77);
	p->on_primary_container = ensure_contrast(
		p->primary_container,
		hsl_to_rgb(seeds[0].h, 0.78, 0.13), MS_WCAG_MIN);

	p->secondary = hsl_to_rgb(seeds[1].h,
				  scale_sat(seeds[1].s, 0.48, boost, 0.26,
					    0.58), 0.35);
	p->on_secondary = ensure_contrast(p->secondary, white, MS_WCAG_MIN);
	p->secondary_container = hsl_to_rgb(seeds[1].h,
					    scale_sat(seeds[1].s, 0.56, boost,
						      0.30, 0.66), 0.80);
	p->on_secondary_container = ensure_contrast(
		p->secondary_container,
		hsl_to_rgb(seeds[1].h, 0.62, 0.14), MS_WCAG_MIN);

	p->tertiary = hsl_to_rgb(seeds[2].h,
				 scale_sat(seeds[2].s, 0.76, boost, 0.42, 0.86),
				 0.35);
	p->on_tertiary = ensure_contrast(p->tertiary, white, MS_WCAG_MIN);
	p->tertiary_container = hsl_to_rgb(seeds[2].h,
					   scale_sat(seeds[2].s, 0.78, boost,
						     0.44, 0.88), 0.80);
	p->on_tertiary_container = ensure_contrast(
		p->tertiary_container,
		hsl_to_rgb(seeds[2].h, 0.75, 0.14), MS_WCAG_MIN);
}

/*
 * fill_light_surfaces - 基于壁纸种子色生成同色系浅色 Material 3 表面层级
 *
 * 摒弃近乎纯白的过淡底色（如 L=0.96），结合 surface_tint 动态拉低明度并提升
 * 柔和色度，使设置中心、应用启动器、日历与顶栏在浅色模式下均呈现清透分明的
 * 壁纸同色系浅调（绿->浅青绿、蓝->浅天蓝、粉->浅樱粉、暖黄->浅奶油杏），
 * 并以 WCAG 4.5:1 针对最深一级常规表面校核深色文字确保清晰易读。
 */
static void fill_light_surfaces(struct ms_rgb seed0, double tint,
				struct ms_palette *p)
{
	struct ms_hsl sh = rgb_to_hsl(seed0);
	double s_scale = sh.s < 0.08 ? sh.s / 0.08 : 1.0;
	double base_s = clamp01(0.30 + tint * 1.45) * s_scale;
	double hi_s = clamp01(base_s * 1.12);
	double l_drop = tint * 0.11;
	struct ms_rgb fg0;
	struct ms_rgb fg1;

	if (base_s > 0.78)
		base_s = 0.78;
	if (hi_s > 0.84)
		hi_s = 0.84;
	if (l_drop > 0.05)
		l_drop = 0.05;

	p->surface = hsl_to_rgb(sh.h, base_s * 0.80, 0.922 - l_drop);
	p->surface_container_low = hsl_to_rgb(sh.h, base_s * 0.88,
					      0.888 - l_drop);
	p->surface_container = hsl_to_rgb(sh.h, base_s * 0.96, 0.854 - l_drop);
	p->surface_container_high = hsl_to_rgb(sh.h, hi_s, 0.812 - l_drop);
	p->surface_container_highest = hsl_to_rgb(sh.h, hi_s, 0.768 - l_drop);

	fg0 = hsl_to_rgb(sh.h, clamp01(base_s * 0.55), 0.12);
	fg1 = hsl_to_rgb(sh.h, clamp01(base_s * 0.48), 0.25);
	p->on_surface = ensure_contrast(p->surface_container_high, fg0,
					MS_WCAG_MIN);
	p->on_surface_variant = ensure_contrast(p->surface_container_high, fg1,
						MS_WCAG_MIN);
	p->outline = hsl_to_rgb(sh.h, clamp01(base_s * 0.52), 0.40);
	p->outline_variant = hsl_to_rgb(sh.h, clamp01(base_s * 0.52), 0.65);
	p->glass_highlight = (struct ms_rgb){ 255, 255, 255 };

	p->error = (struct ms_rgb){ 186, 26, 26 };
	p->on_error = (struct ms_rgb){ 255, 255, 255 };
	p->error_container = (struct ms_rgb){ 255, 218, 214 };
	p->on_error_container = (struct ms_rgb){ 65, 0, 2 };
}

int ms_palette_generate(const struct ms_config *cfg, struct ms_palette *pal)
{
	struct ms_hsl hsl_seeds[MS_SEED_COUNT];
	int i;

	if (!cfg || !pal)
		return -EINVAL;

	memset(pal, 0, sizeof(*pal));
	pal->dark = ms_config_effective_dark(cfg);
	for (i = 0; i < MS_SEED_COUNT; ++i)
		hsl_seeds[i] = rgb_to_hsl(cfg->seeds[i]);

	if (pal->dark) {
		fill_dark_accents(hsl_seeds, cfg->chroma_boost, pal);
		fill_dark_surfaces(cfg->seeds[0], cfg->surface_tint, pal);
	} else {
		fill_light_accents(hsl_seeds, cfg->chroma_boost, pal);
		fill_light_surfaces(cfg->seeds[0], cfg->surface_tint, pal);
	}
	return 0;
}
