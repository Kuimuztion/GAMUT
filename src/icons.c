/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * icons.c - 桌面应用图标形态智能诊断与 4x SSAA 圆形化合成引擎
 *
 * 核心三分支算法：
 *   1. 形态诊断 (ms_icon_analyze)：归一化至 128x128，沿 72 条径向射线 (每 5°)
 *      探测轮廓圆度与四角覆盖率，自动判别“已是圆形 / 方形可直切圆 / 方形需提取
 *      Logo / 裸 Logo 无底盘”四类形态并给出推荐处理模式。
 *   2. 图形合成 (ms_icon_process)：纯 C 像素级实现 4x SSAA 正圆蒙版、方形
 *      外板洪泛分割 Logo 提取、镂空填充及智能黑白/Material 底盘合成，成品内嵌
 *      PNG 文本指纹 (ms3) 支撑二次核验秒跳。
 *   3. 桌面应用全量索引：动态解析当前图标主题继承链与全部 .desktop，支持用户级
 *      覆盖应用与无损还原。
 */
#include <cairo.h>
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "icons.h"
#include "thumbs.h"

#define AN_SIZE		128	/* 形态分析统一归一化正方形分辨率 */
#define AN_PIXELS	(AN_SIZE * AN_SIZE)
#define AN_RAYS		72	/* 径向轮廓采样角度数（每 5° 一条射线） */
#define EDGE_COLOR_DIST	44.0	/* 方形外板洪泛分割 RGB 容差 */
#define MS_STAMP_VER	"ms4"	/* 成品 PNG 内嵌指纹协议版本 */
#define MAT_N		256	/* Material 单色提取工作画布边长 */

void ms_icon_list_init(struct ms_app_icon_list *list)
{
	if (!list)
		return;
	memset(list, 0, sizeof(*list));
}

void ms_icon_list_destroy(struct ms_app_icon_list *list)
{
	if (!list)
		return;
	free(list->items);
	memset(list, 0, sizeof(*list));
}

const char *ms_icon_shape_label(enum ms_icon_shape shape)
{
	switch (shape) {
	case MS_ICON_SHAPE_CIRCLE:
		return "已是圆形";
	case MS_ICON_SHAPE_SQUARE_FIT:
		return "方形（可直切圆）";
	case MS_ICON_SHAPE_SQUARE_CLIP:
		return "方形（需提取 Logo）";
	default:
		return "仅 Logo（无底盘）";
	}
}

const char *ms_icon_mode_label(enum ms_icon_mode mode)
{
	switch (mode) {
	case MS_ICON_MODE_CROP_CIRCLE:
		return "直接裁剪为正圆";
	case MS_ICON_MODE_PLATE_LOGO:
		return "圆形底盘 + 居中 Logo";
	case MS_ICON_MODE_EXTRACT_PLATE:
		return "提取高清 Logo + 圆盘";
	case MS_ICON_MODE_FILL_HOLLOW:
		return "填充镂空后切圆";
	default:
		return "仅放大/调整大小";
	}
}

const char *ms_icon_check_label(enum ms_icon_check_state state)
{
	switch (state) {
	case MS_ICON_CHK_PASSED_SRC:
		return "原图合规放行 (圆形+480)";
	case MS_ICON_CHK_PASSED_OUT:
		return "成品合规放行 (圆形+480)";
	case MS_ICON_CHK_GENERATED:
		return "已转换并终检放行";
	case MS_ICON_CHK_FAILED:
		return "查验失败已跳过";
	default:
		return "待查验";
	}
}

const char *ms_icon_style_label(enum ms_icon_style style)
{
	return style == MS_ICON_STYLE_MATERIAL ?
	       "Material 主题单色" : "原色圆形";
}

/* ---------- 1. 图标像素解码与紧凑边界归一化 ---------- */

/* 兼容 ImageMagick 7 (magick) 与 Debian/Ubuntu ImageMagick 6 (convert) */
static char *find_magick_bin(void)
{
	char *bin = g_find_program_in_path("magick");

	if (!bin)
		bin = g_find_program_in_path("convert");
	return bin;
}

static GdkPixbuf *load_rgba_pixbuf_sized(const char *path, int max_dim)
{
	GdkPixbuf *pb;
	GdkPixbuf *rgba;

	/* 优先纯 C libpng 直解 PNG（零沙盒进程/零 memfd），其余回退 Pixbuf */
	pb = ms_png_load_scaled(path, max_dim, max_dim, true);
	if (!pb)
		pb = gdk_pixbuf_new_from_file_at_scale(path, max_dim, max_dim,
						       TRUE, NULL);
	if (!pb) {
		char tmpl[] = "/tmp/ms-svg-XXXXXX.png";
		int fd = g_mkstemp(tmpl);
		char *magick = find_magick_bin();
		char *argv[11];
		gint status = 0;

		if (fd < 0 || !magick) {
			if (fd >= 0) {
				close(fd);
				unlink(tmpl);
			}
			g_free(magick);
			return NULL;
		}
		close(fd);
		argv[0] = magick;
		argv[1] = (char *)"-limit";
		argv[2] = (char *)"thread";
		argv[3] = (char *)"1";
		argv[4] = (char *)"-density";
		argv[5] = (char *)"256";
		argv[6] = (char *)"-background";
		argv[7] = (char *)"none";
		argv[8] = (char *)path;
		argv[9] = tmpl;
		argv[10] = NULL;
		g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			     NULL, NULL, NULL, NULL, &status, NULL);
		g_free(magick);
		pb = gdk_pixbuf_new_from_file_at_scale(tmpl, max_dim, max_dim,
						       TRUE, NULL);
		unlink(tmpl);
	}
	if (!pb)
		return NULL;
	if (gdk_pixbuf_get_has_alpha(pb))
		return pb;
	rgba = gdk_pixbuf_add_alpha(pb, FALSE, 0, 0, 0);
	g_object_unref(pb);
	return rgba;
}

static GdkPixbuf *load_rgba_pixbuf(const char *path)
{
	return load_rgba_pixbuf_sized(path, 256);
}

static bool find_opaque_bbox_thr(const GdkPixbuf *pb, uint8_t alpha_thr,
				 int *bx0, int *by0, int *bx1, int *by1)
{
	int w = gdk_pixbuf_get_width(pb);
	int h = gdk_pixbuf_get_height(pb);
	int st = gdk_pixbuf_get_rowstride(pb);
	const guchar *px = gdk_pixbuf_get_pixels(pb);
	int x;
	int y;

	*bx0 = w;
	*by0 = h;
	*bx1 = -1;
	*by1 = -1;
	for (y = 0; y < h; ++y) {
		const guchar *row = px + y * st;

		for (x = 0; x < w; ++x) {
			if (row[x * 4 + 3] <= alpha_thr)
				continue;
			if (x < *bx0)
				*bx0 = x;
			if (y < *by0)
				*by0 = y;
			if (x > *bx1)
				*bx1 = x;
			if (y > *by1)
				*by1 = y;
		}
	}
	return *bx1 >= *bx0 && *by1 >= *by0;
}

static bool find_opaque_bbox(const GdkPixbuf *pb, int *x0, int *y0,
			     int *x1, int *y1)
{
	return find_opaque_bbox_thr(pb, 16, x0, y0, x1, y1);
}

struct norm_box {
	double	aspect;
	int	ox;
	int	oy;
	int	dw;
	int	dh;
};

struct disk_metrics {
	double	r_ratio;
	double	disk_ratio;
	double	rim_ratio;
	double	max_r;
	double	max_axis;
	double	center_off;
	int	lobes;
};

/* 将紧凑边界裁剪并居中映射到 AN_SIZE x AN_SIZE 正方形画布 */
static GdkPixbuf *normalize_to_square(GdkPixbuf *pb, struct norm_box *nb)
{
	int x0;
	int y0;
	int x1;
	int y1;
	int bw;
	int bh;
	int side;
	int dw;
	int dh;
	GdkPixbuf *sub;
	GdkPixbuf *scaled;
	GdkPixbuf *sq;

	if (!find_opaque_bbox(pb, &x0, &y0, &x1, &y1))
		return NULL;
	bw = x1 - x0 + 1;
	bh = y1 - y0 + 1;
	side = bw > bh ? bw : bh;

	sub = gdk_pixbuf_new_subpixbuf(pb, x0, y0, bw, bh);
	dw = (int)lround((double)bw * AN_SIZE / (double)side);
	dh = (int)lround((double)bh * AN_SIZE / (double)side);
	if (dw < 1)
		dw = 1;
	if (dh < 1)
		dh = 1;
	scaled = gdk_pixbuf_scale_simple(sub, dw, dh, GDK_INTERP_BILINEAR);
	g_object_unref(sub);

	sq = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, AN_SIZE, AN_SIZE);
	gdk_pixbuf_fill(sq, 0x00000000);
	nb->aspect = (double)(bw < bh ? bw : bh) / (double)side;
	nb->ox = (AN_SIZE - dw) / 2;
	nb->oy = (AN_SIZE - dh) / 2;
	nb->dw = dw;
	nb->dh = dh;
	gdk_pixbuf_copy_area(scaled, 0, 0, dw, dh, sq, nb->ox, nb->oy);
	g_object_unref(scaled);
	return sq;
}

/* ---------- 2. 几何统计、最大内切圆分析与边缘主色探测 ---------- */

static double rgb_dist(const guchar *p, struct ms_rgb c)
{
	double dr = (double)p[0] - (double)c.r;
	double dg = (double)p[1] - (double)c.g;
	double db = (double)p[2] - (double)c.b;

	return sqrt(dr * dr + dg * dg + db * db);
}

static void measure_geometry(const GdkPixbuf *sq, struct ms_icon_analysis *out)
{
	int st = gdk_pixbuf_get_rowstride(sq);
	const guchar *px = gdk_pixbuf_get_pixels(sq);
	double half = (AN_SIZE - 1) * 0.5;
	int in_tot = 0;
	int in_op = 0;
	int ring_tot = 0;
	int ring_op = 0;
	int cor_tot = 0;
	int cor_op = 0;
	int op_cnt = 0;
	int pale_cnt = 0;
	double luma_sum = 0.0;
	double sat_sum = 0.0;
	int x;
	int y;

	for (y = 0; y < AN_SIZE; ++y) {
		const guchar *row = px + y * st;

		for (x = 0; x < AN_SIZE; ++x) {
			const guchar *p = row + x * 4;
			double dx = (x - half) / half;
			double dy = (y - half) / half;
			double r = sqrt(dx * dx + dy * dy);
			uint8_t a = p[3];

			if (a > 120) {
				double lm = (0.2126 * p[0] + 0.7152 * p[1] +
					     0.0722 * p[2]) / 255.0;
				uint8_t mx = p[0] > p[1] ? p[0] : p[1];
				uint8_t mn = p[0] < p[1] ? p[0] : p[1];
				double sat;

				if (p[2] > mx)
					mx = p[2];
				if (p[2] < mn)
					mn = p[2];
				sat = mx > 0 ? (double)(mx - mn) / mx : 0.0;
				luma_sum += lm;
				sat_sum += sat;
				if (lm > 0.80 && sat < 0.22)
					++pale_cnt;
				++op_cnt;
			}
			if (r <= 0.92) {
				++in_tot;
				if (a > 180)
					++in_op;
			}
			if (r >= 0.84 && r <= 0.96) {
				++ring_tot;
				if (a > 180)
					++ring_op;
			}
			if (r >= 1.03) {
				++cor_tot;
				if (a > 120)
					++cor_op;
			}
		}
	}

	out->inside_ratio = in_tot ? (double)in_op / in_tot : 0.0;
	out->ring_ratio = ring_tot ? (double)ring_op / ring_tot : 0.0;
	out->corner_ratio = cor_tot ? (double)cor_op / cor_tot : 0.0;
	out->logo_luma = op_cnt ? luma_sum / op_cnt : 0.5;
	out->logo_sat = op_cnt ? sat_sum / op_cnt : 0.0;
	out->logo_pale_ratio = op_cnt ? (double)pale_cnt / op_cnt : 0.0;
}

static void build_col_dist(const uint8_t *mask, int *col_d)
{
	int x;
	int y;

	for (x = 0; x < AN_SIZE; ++x) {
		int d = 0;

		for (y = 0; y < AN_SIZE; ++y) {
			d = mask[y * AN_SIZE + x] ? d + 1 : 0;
			col_d[y * AN_SIZE + x] = d;
		}
		d = 0;
		for (y = AN_SIZE - 1; y >= 0; --y) {
			int idx = y * AN_SIZE + x;

			d = mask[idx] ? d + 1 : 0;
			if (d < col_d[idx])
				col_d[idx] = d;
		}
	}
}

static int min_row_dist2(const int *row, int x, int ub)
{
	int mr2 = ub * ub;
	int dx;

	for (dx = 1; dx < ub && dx * dx < mr2; ++dx) {
		if (x - dx >= 0) {
			int v = dx * dx + row[x - dx] * row[x - dx];

			if (v < mr2)
				mr2 = v;
		}
		if (x + dx < AN_SIZE) {
			int v = dx * dx + row[x + dx] * row[x + dx];

			if (v < mr2)
				mr2 = v;
		}
	}
	return mr2;
}

/* 通过精确欧氏距离变换求解图标最大内切圆圆心与半径 */
static void find_max_inscribed_circle(const uint8_t *mask, int *cx_out,
				      int *cy_out, double *r_out)
{
	int col_d[AN_PIXELS];
	int best_r2 = 0;
	int cx = AN_SIZE / 2;
	int cy = AN_SIZE / 2;
	int y;
	int x;

	build_col_dist(mask, col_d);
	for (y = 0; y < AN_SIZE; ++y) {
		const int *row = col_d + y * AN_SIZE;

		for (x = 0; x < AN_SIZE; ++x) {
			int ub = row[x];
			int mr2;

			if (ub == 0)
				continue;
			if (x + 1 < ub)
				ub = x + 1;
			if (AN_SIZE - x < ub)
				ub = AN_SIZE - x;
			if (ub * ub <= best_r2)
				continue;
			mr2 = min_row_dist2(row, x, ub);
			if (mr2 > best_r2) {
				best_r2 = mr2;
				cx = x;
				cy = y;
			}
		}
	}
	*cx_out = cx;
	*cy_out = cy;
	*r_out = sqrt((double)best_r2);
}

static void trace_radial_profile(const uint8_t *mask, int cx, int cy,
				 double rad, struct disk_metrics *m)
{
	bool flags[AN_RAYS];
	int on_rim = 0;
	int k;

	m->max_r = 1.0;
	for (k = 0; k < AN_RAYS; ++k) {
		double ang = (double)k * (2.0 * G_PI / (double)AN_RAYS);
		double ca = cos(ang);
		double sa = sin(ang);
		double rmax = 0.0;
		double t;
		double ratio;

		for (t = rad * 0.8; t <= (double)AN_SIZE; t += 1.0) {
			int xx = (int)lround((double)cx + ca * t);
			int yy = (int)lround((double)cy + sa * t);

			if (xx < 0 || xx >= AN_SIZE ||
			    yy < 0 || yy >= AN_SIZE)
				break;
			if (mask[yy * AN_SIZE + xx])
				rmax = t;
		}
		ratio = rad > 0.0 ? rmax / rad : 0.0;
		if (ratio > m->max_r)
			m->max_r = ratio;
		if (ratio >= 0.92 && ratio <= 1.08)
			++on_rim;
		flags[k] = ratio > 1.08;
	}
	m->rim_ratio = (double)on_rim / (double)AN_RAYS;
	m->lobes = 0;
	for (k = 0; k < AN_RAYS; ++k) {
		if (flags[k] && !flags[(k + AN_RAYS - 1) % AN_RAYS])
			++m->lobes;
	}
}

static void measure_disk_profile(const GdkPixbuf *sq,
				 const struct norm_box *nb,
				 struct disk_metrics *m)
{
	uint8_t mask[AN_PIXELS];
	int st = gdk_pixbuf_get_rowstride(sq);
	const guchar *px = gdk_pixbuf_get_pixels(sq);
	double half = (AN_SIZE - 1) * 0.5;
	int op_cnt = 0;
	int cx = AN_SIZE / 2;
	int cy = AN_SIZE / 2;
	double rad = 0.0;
	double ox_off;
	double oy_off;
	double ex[4];
	int x;
	int y;
	int i;

	memset(m, 0, sizeof(*m));
	for (y = 0; y < AN_SIZE; ++y) {
		const guchar *row = px + y * st;

		for (x = 0; x < AN_SIZE; ++x) {
			uint8_t on = row[x * 4 + 3] > 128 ? 1 : 0;

			mask[y * AN_SIZE + x] = on;
			op_cnt += on;
		}
	}
	if (op_cnt == 0)
		return;

	find_max_inscribed_circle(mask, &cx, &cy, &rad);
	if (rad <= 1.0)
		return;

	m->r_ratio = (2.0 * rad) / (double)AN_SIZE;
	m->disk_ratio = (G_PI * rad * rad) / (double)op_cnt;
	if (m->disk_ratio > 1.0)
		m->disk_ratio = 1.0;

	ox_off = fabs((double)cx - half) / half;
	oy_off = fabs((double)cy - half) / half;
	m->center_off = ox_off > oy_off ? ox_off : oy_off;

	ex[0] = (double)(cx - nb->ox) / rad;
	ex[1] = (double)(nb->ox + nb->dw - 1 - cx) / rad;
	ex[2] = (double)(cy - nb->oy) / rad;
	ex[3] = (double)(nb->oy + nb->dh - 1 - cy) / rad;
	m->max_axis = ex[0];
	for (i = 1; i < 4; ++i) {
		if (ex[i] > m->max_axis)
			m->max_axis = ex[i];
	}
	trace_radial_profile(mask, cx, cy, rad, m);
}

/*
 * is_circle_geometry - 判定是否为标准圆形或带极小凸起/单角徽章的圆形
 *
 * 1) 最大内切圆须占主体（直径 >= 84%、面积 >= 88%、圆周贴合 >= 78%），
 *    从而排除方形/圆角方形与散落 Logo；
 * 2) 凸起约束分两类放行：
 *    - 极小凸起（kitty、KRDC/Krfb、标准圆）：max_r<=1.24 且 max_axis<=1.17；
 *    - 单角徽章（Tela-circle 键盘等）：lobes==1、max_axis<=1.14 且偏移<=7.5%。
 *    Waydroid 双天线长突出（lobes=2, max_r=1.38）会被判为需包圆。
 */
static bool is_circle_geometry(const struct disk_metrics *m)
{
	bool small_ears;
	bool single_badge;

	if (m->r_ratio < 0.84 || m->disk_ratio < 0.88 || m->rim_ratio < 0.78)
		return false;
	small_ears = m->max_r <= 1.24 && m->max_axis <= 1.17;
	single_badge = m->lobes == 1 && m->max_axis <= 1.14 &&
		       m->center_off <= 0.075;
	return small_ears || single_badge;
}

/* 参照 maff：沿四边向内扫描首个不透明像素并聚类提取外缘底板色 */
static void detect_edge_color(const GdkPixbuf *sq, struct ms_icon_analysis *out)
{
	int st = gdk_pixbuf_get_rowstride(sq);
	const guchar *px = gdk_pixbuf_get_pixels(sq);
	struct ms_rgb samples[256];
	int cnt = 0;
	int i;
	int j;
	int best_cnt = 0;
	int best_idx = 0;
	int rsum = 0;
	int gsum = 0;
	int bsum = 0;
	int match = 0;

	for (i = 2; i < AN_SIZE - 2 && cnt + 4 <= 256; i += 4) {
		int k;

		for (k = 0; k < AN_SIZE / 3; ++k) {
			const guchar *p = px + k * st + i * 4;

			if (p[3] > 180) {
				samples[cnt++] = (struct ms_rgb){
					p[0], p[1], p[2]
				};
				break;
			}
		}
		for (k = AN_SIZE - 1; k > 2 * AN_SIZE / 3; --k) {
			const guchar *p = px + k * st + i * 4;

			if (p[3] > 180) {
				samples[cnt++] = (struct ms_rgb){
					p[0], p[1], p[2]
				};
				break;
			}
		}
		for (k = 0; k < AN_SIZE / 3; ++k) {
			const guchar *p = px + i * st + k * 4;

			if (p[3] > 180) {
				samples[cnt++] = (struct ms_rgb){
					p[0], p[1], p[2]
				};
				break;
			}
		}
		for (k = AN_SIZE - 1; k > 2 * AN_SIZE / 3; --k) {
			const guchar *p = px + i * st + k * 4;

			if (p[3] > 180) {
				samples[cnt++] = (struct ms_rgb){
					p[0], p[1], p[2]
				};
				break;
			}
		}
	}

	if (cnt == 0) {
		out->edge_color = (struct ms_rgb){ 255, 255, 255 };
		out->edge_uniformity = 0.0;
		return;
	}

	for (i = 0; i < cnt; ++i) {
		int c = 0;

		for (j = 0; j < cnt; ++j) {
			guchar tmp[3] = {
				samples[j].r, samples[j].g, samples[j].b
			};

			if (rgb_dist(tmp, samples[i]) <= 24.0)
				++c;
		}
		if (c > best_cnt) {
			best_cnt = c;
			best_idx = i;
		}
	}

	for (i = 0; i < cnt; ++i) {
		guchar tmp[3] = { samples[i].r, samples[i].g, samples[i].b };

		if (rgb_dist(tmp, samples[best_idx]) <= 36.0) {
			rsum += samples[i].r;
			gsum += samples[i].g;
			bsum += samples[i].b;
			++match;
		}
	}

	out->edge_color.r = (uint8_t)(rsum / match);
	out->edge_color.g = (uint8_t)(gsum / match);
	out->edge_color.b = (uint8_t)(bsum / match);
	out->edge_uniformity = (double)match / (double)cnt;
}

static int cmp_double(const void *a, const void *b)
{
	double da = *(const double *)a;
	double db = *(const double *)b;

	if (da < db)
		return -1;
	return da > db ? 1 : 0;
}

/*
 * measure_square_logo_radius - 从四边洪泛剥离方形底板，测量内部 Logo 半径
 *
 * 思路：所有与外缘主色距离 <= EDGE_COLOR_DIST 或透明的边缘连通像素归为底板，
 * 剩余不透明像素即为内部 Logo；取 99% 分位归一化半径（避免单个噪点干扰）。
 */
static double measure_square_logo_radius(const GdkPixbuf *sq,
					 struct ms_rgb edge_col)
{
	static const int dx[4] = { 1, -1, 0, 0 };
	static const int dy[4] = { 0, 0, 1, -1 };
	uint8_t *bg = calloc(AN_PIXELS, 1);
	int *q = malloc(sizeof(*q) * AN_PIXELS);
	double *radii = malloc(sizeof(*radii) * AN_PIXELS);
	int st = gdk_pixbuf_get_rowstride(sq);
	const guchar *px = gdk_pixbuf_get_pixels(sq);
	int head = 0;
	int tail = 0;
	int rcnt = 0;
	int x;
	int y;
	double half = (AN_SIZE - 1) * 0.5;
	double res = 0.0;

	if (!bg || !q || !radii)
		/* 临时缓冲分配失败，统一释放退出 */
		goto out_free;

	for (y = 0; y < AN_SIZE; ++y) {
		for (x = 0; x < AN_SIZE; ++x) {
			const guchar *p;
			int idx;

			if (x != 0 && x != AN_SIZE - 1 &&
			    y != 0 && y != AN_SIZE - 1)
				continue;
			p = px + y * st + x * 4;
			idx = y * AN_SIZE + x;
			if (p[3] <= 120 ||
			    rgb_dist(p, edge_col) <= EDGE_COLOR_DIST) {
				bg[idx] = 1;
				q[tail++] = idx;
			}
		}
	}

	while (head < tail) {
		int cur = q[head++];
		int cx = cur % AN_SIZE;
		int cy = cur / AN_SIZE;
		int d;

		for (d = 0; d < 4; ++d) {
			int nx = cx + dx[d];
			int ny = cy + dy[d];
			int ni;
			const guchar *p;

			if (nx < 0 || nx >= AN_SIZE ||
			    ny < 0 || ny >= AN_SIZE)
				continue;
			ni = ny * AN_SIZE + nx;
			if (bg[ni])
				continue;
			p = px + ny * st + nx * 4;
			if (p[3] <= 120 ||
			    rgb_dist(p, edge_col) <= EDGE_COLOR_DIST) {
				bg[ni] = 1;
				q[tail++] = ni;
			}
		}
	}

	for (y = 0; y < AN_SIZE; ++y) {
		const guchar *row = px + y * st;

		for (x = 0; x < AN_SIZE; ++x) {
			const guchar *p = row + x * 4;
			double rx;
			double ry;

			if (bg[y * AN_SIZE + x] || p[3] <= 120)
				continue;
			rx = (x - half) / half;
			ry = (y - half) / half;
			radii[rcnt++] = sqrt(rx * rx + ry * ry);
		}
	}

	if (rcnt > 0) {
		int p99 = (int)((double)(rcnt - 1) * 0.99);

		qsort(radii, (size_t)rcnt, sizeof(double), cmp_double);
		res = radii[p99];
	}

out_free:
	/* 释放 BFS 队列与半径统计数组 */
	free(radii);
	free(q);
	free(bg);
	return res;
}

/*
 * ms_icon_analyze - 分析任意源图标几何轮廓并推荐无损圆形化策略
 *
 * 决策漏斗（均基于 128x128 归一化不透明外接框）：
 *   1. 最大内切圆符合圆盘判据 -> SHAPE_CIRCLE（仅缩放，不二次裁切）。
 *   2. 方形实心底板（内圆/环带覆盖率高且四角不透明）-> 洪泛测内部 Logo 半径：
 *      底色均匀且 Logo 越出安全圆（> 0.80）时推荐 EXTRACT_PLATE 剥离重建；
 *      否则推荐 CROP_CIRCLE 直接圆形裁切。
 *   3. 其余异形/透明裸标 -> SHAPE_BARE_LOGO，套用圆形底盘居中承载。
 */
int ms_icon_analyze(const char *path, struct ms_icon_analysis *out)
{
	GdkPixbuf *pb;
	GdkPixbuf *sq;
	struct norm_box nb;
	struct disk_metrics dm;

	if (!path || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	pb = load_rgba_pixbuf(path);
	if (!pb)
		return -ENOENT;
	sq = normalize_to_square(pb, &nb);
	g_object_unref(pb);
	if (!sq)
		return -EIO;

	measure_geometry(sq, out);
	measure_disk_profile(sq, &nb, &dm);
	detect_edge_color(sq, out);
	out->disk_ratio = dm.disk_ratio;
	out->rim_ratio = dm.rim_ratio;

	if (is_circle_geometry(&dm)) {
		out->shape = MS_ICON_SHAPE_CIRCLE;
		out->recommended = MS_ICON_MODE_SCALE_ONLY;
	} else if (out->inside_ratio >= 0.88 && out->ring_ratio >= 0.86 &&
		   out->corner_ratio > 0.08) {
		out->logo_max_radius =
			measure_square_logo_radius(sq, out->edge_color);
		if (out->edge_uniformity >= 0.52 &&
		    out->logo_max_radius > 0.80) {
			out->shape = MS_ICON_SHAPE_SQUARE_CLIP;
			out->recommended = MS_ICON_MODE_EXTRACT_PLATE;
		} else {
			out->shape = MS_ICON_SHAPE_SQUARE_FIT;
			out->recommended = MS_ICON_MODE_CROP_CIRCLE;
		}
	} else {
		out->shape = MS_ICON_SHAPE_BARE_LOGO;
		out->recommended = MS_ICON_MODE_PLATE_LOGO;
	}

	g_object_unref(sq);
	return 0;
}

struct ms_rgb ms_icon_pick_plate(const struct ms_icon_analysis *info,
				 enum ms_icon_mode mode,
				 const struct ms_config *cfg,
				 const struct ms_palette *pal)
{
	const struct ms_rgb pure_white = { 255, 255, 255 };
	const struct ms_rgb mat_dark = { 40, 42, 54 };
	bool pale_white_logo;

	if (!info || !cfg || !pal)
		return pure_white;
	/* 仅纯白/极浅低饱和单色标才需深色底盘；鲜艳彩标（如 Waydroid）用纯白 */
	pale_white_logo = info->logo_pale_ratio >= 0.55 ||
			  (info->logo_luma >= 0.86 && info->logo_sat <= 0.25);

	switch (cfg->icon_plate) {
	case MS_PLATE_WHITE:
		return pure_white;
	case MS_PLATE_DARK:
		return mat_dark;
	case MS_PLATE_MATERIAL:
		if (pale_white_logo)
			return pal->dark ? pal->surface_container_high :
					   pal->primary;
		return pal->dark ? pal->primary : pal->primary_container;
	default:
		if (mode == MS_ICON_MODE_EXTRACT_PLATE &&
		    info->edge_uniformity >= 0.52)
			return info->edge_color;
		return pale_white_logo ? mat_dark : pure_white;
	}
}

void ms_icon_pick_monochrome_colors(const struct ms_palette *pal,
				    struct ms_rgb *plate_out,
				    struct ms_rgb *ink_out)
{
	struct ms_rgb plate = { 210, 232, 224 };
	struct ms_rgb ink = { 18, 56, 46 };

	if (pal) {
		plate = pal->primary_container;
		if (pal->dark) {
			/* 深色模式：深容器圆盘 + 柔和明亮的壁纸主色前景 */
			unsigned int pr = pal->primary.r;
			unsigned int pg = pal->primary.g;
			unsigned int pb = pal->primary.b;
			unsigned int or_ = pal->on_primary_container.r;
			unsigned int og = pal->on_primary_container.g;
			unsigned int ob = pal->on_primary_container.b;

			ink.r = (uint8_t)((pr * 55U + or_ * 45U + 50U) / 100U);
			ink.g = (uint8_t)((pg * 55U + og * 45U + 50U) / 100U);
			ink.b = (uint8_t)((pb * 55U + ob * 45U + 50U) / 100U);
		} else {
			/* 浅色模式：明快浅容器圆盘 + 深色高对比前景 */
			ink = pal->on_primary_container;
		}
	}
	if (plate_out)
		*plate_out = plate;
	if (ink_out)
		*ink_out = ink;
}

/* ---------- 3. 整合 maff 4x SSAA 渲染引擎（默认 480x480） ---------- */

static int run_magick(char **argv)
{
	GError *err = NULL;
	gint status = 0;

	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, NULL, NULL, &status, &err)) {
		g_clear_error(&err);
		return -EIO;
	}
	if (!g_spawn_check_wait_status(status, &err)) {
		g_clear_error(&err);
		return -EIO;
	}
	return 0;
}

static bool is_svg_path(const char *path)
{
	char *low = g_ascii_strdown(path, -1);
	bool ok = g_str_has_suffix(low, ".svg");

	g_free(low);
	return ok;
}

static int extract_hd_logo(const char *magick, const char *src,
			   struct ms_rgb edge_col, const char *out_tmp)
{
	char hex[16];
	GPtrArray *a = g_ptr_array_new();
	int ret;

	ms_rgb_to_hex(edge_col, hex, sizeof(hex));
	g_ptr_array_add(a, (gpointer)magick);
	g_ptr_array_add(a, (gpointer)"-limit");
	g_ptr_array_add(a, (gpointer)"thread");
	g_ptr_array_add(a, (gpointer)"2");
	if (is_svg_path(src)) {
		g_ptr_array_add(a, (gpointer)"-density");
		g_ptr_array_add(a, (gpointer)"768");
	}
	g_ptr_array_add(a, (gpointer)"-background");
	g_ptr_array_add(a, (gpointer)"none");
	g_ptr_array_add(a, (gpointer)src);
	g_ptr_array_add(a, (gpointer)"-trim");
	g_ptr_array_add(a, (gpointer)"+repage");
	g_ptr_array_add(a, (gpointer)"-bordercolor");
	g_ptr_array_add(a, (gpointer)hex);
	g_ptr_array_add(a, (gpointer)"-border");
	g_ptr_array_add(a, (gpointer)"2");
	g_ptr_array_add(a, (gpointer)"-alpha");
	g_ptr_array_add(a, (gpointer)"set");
	g_ptr_array_add(a, (gpointer)"-fuzz");
	g_ptr_array_add(a, (gpointer)"14%");
	g_ptr_array_add(a, (gpointer)"-fill");
	g_ptr_array_add(a, (gpointer)"none");
	g_ptr_array_add(a, (gpointer)"-draw");
	g_ptr_array_add(a, (gpointer)"color 0,0 floodfill");
	g_ptr_array_add(a, (gpointer)"-trim");
	g_ptr_array_add(a, (gpointer)"+repage");
	g_ptr_array_add(a, (gpointer)out_tmp);
	g_ptr_array_add(a, NULL);

	ret = run_magick((char **)a->pdata);
	g_ptr_array_free(a, TRUE);
	return ret;
}

static void add_ssaa_src(GPtrArray *a, const char *src, const char *resize,
			 bool add_border)
{
	g_ptr_array_add(a, (gpointer)"(");
	if (is_svg_path(src)) {
		g_ptr_array_add(a, (gpointer)"-density");
		g_ptr_array_add(a, (gpointer)"768");
	}
	g_ptr_array_add(a, (gpointer)"-background");
	g_ptr_array_add(a, (gpointer)"none");
	g_ptr_array_add(a, (gpointer)src);
	g_ptr_array_add(a, (gpointer)"-trim");
	g_ptr_array_add(a, (gpointer)"+repage");
	if (add_border) {
		g_ptr_array_add(a, (gpointer)"-bordercolor");
		g_ptr_array_add(a, (gpointer)"none");
		g_ptr_array_add(a, (gpointer)"-border");
		g_ptr_array_add(a, (gpointer)"4");
	}
	g_ptr_array_add(a, (gpointer)"-virtual-pixel");
	g_ptr_array_add(a, (gpointer)"transparent");
	g_ptr_array_add(a, (gpointer)"-filter");
	g_ptr_array_add(a, (gpointer)"Mitchell");
	g_ptr_array_add(a, (gpointer)"-resize");
	g_ptr_array_add(a, (gpointer)resize);
	g_ptr_array_add(a, (gpointer)")");
}

static uint64_t fnv1a_str(const char *s)
{
	uint64_t h = UINT64_C(14695981039346656037);

	while (*s) {
		h ^= (uint8_t)(*s++);
		h *= UINT64_C(1099511628211);
	}
	return h;
}

/*
 * compute_icon_stamp - 计算源图标指纹与完整渲染指纹，写入 PNG tEXt 防串图
 *
 * src_tag  格式: "ms4:<src_hash>:"   仅绑定源路径、mtime/size 与目标尺寸；
 * full_tag 格式: "ms4:<src_hash>:<full_hash>" 额外绑定风格、模式与双色。
 */
static bool compute_icon_stamp(const char *src_path, enum ms_icon_mode mode,
			       enum ms_icon_style style,
			       struct ms_rgb plate, struct ms_rgb ink,
			       int target_size,
			       char *src_tag, size_t src_cap,
			       char *full_tag, size_t full_cap)
{
	struct stat st;
	char *real;
	const char *canon;
	char buf[MS_PATH_MAX + 128];
	uint64_t h_src;
	uint64_t h_full;
	bool use_plate;

	if (!src_path || stat(src_path, &st) != 0)
		return false;
	if (target_size <= 0)
		target_size = MS_ICON_DEFAULT_SIZE;
	real = realpath(src_path, NULL);
	canon = real ? real : src_path;

	snprintf(buf, sizeof(buf), "%s|%s|%" PRId64 ".%09ld|%" PRId64 "|%d",
		 MS_STAMP_VER, canon, (int64_t)st.st_mtime,
		 (long)st.st_mtim.tv_nsec, (int64_t)st.st_size, target_size);
	h_src = fnv1a_str(buf);
	free(real);

	if (src_tag && src_cap > 0)
		snprintf(src_tag, src_cap, "%s:%016" PRIx64 ":",
			 MS_STAMP_VER, h_src);

	if (full_tag && full_cap > 0) {
		if (style == MS_ICON_STYLE_MATERIAL) {
			snprintf(buf, sizeof(buf),
				 "%016" PRIx64 "|%d|0|%u,%u,%u|%u,%u,%u",
				 h_src, (int)style,
				 plate.r, plate.g, plate.b,
				 ink.r, ink.g, ink.b);
		} else {
			use_plate = mode != MS_ICON_MODE_SCALE_ONLY &&
				    mode != MS_ICON_MODE_CROP_CIRCLE;
			snprintf(buf, sizeof(buf),
				 "%016" PRIx64 "|%d|%d|%u,%u,%u",
				 h_src, (int)style, (int)mode,
				 use_plate ? plate.r : 0U,
				 use_plate ? plate.g : 0U,
				 use_plate ? plate.b : 0U);
		}
		h_full = fnv1a_str(buf);
		snprintf(full_tag, full_cap, "%s:%016" PRIx64 ":%016" PRIx64,
			 MS_STAMP_VER, h_src, h_full);
	}
	return true;
}

static uint32_t read_be32(const unsigned char b[4])
{
	return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
	       ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static bool parse_text_stamp(const char *data, uint32_t len,
			     char *buf, size_t cap)
{
	size_t klen;
	size_t pfx = strlen(MS_STAMP_VER) + 1;

	if (g_ascii_strcasecmp(data, "comment") != 0)
		return false;
	klen = strlen(data) + 1;
	if (klen >= len || strncmp(data + klen, MS_STAMP_VER ":", pfx) != 0)
		return false;
	snprintf(buf, cap, "%s", data + klen);
	return true;
}

/* 零像素解码快速读取 PNG 内嵌的 comment tEXt 指纹块 */
static bool read_png_ms_stamp(const char *path, char *buf, size_t cap)
{
	static const unsigned char sig[8] = {
		0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a
	};
	unsigned char hdr[8];
	FILE *fp;
	bool found = false;

	if (!path || !buf || cap == 0)
		return false;
	buf[0] = '\0';
	fp = fopen(path, "rb");
	if (!fp)
		return false;
	if (fread(hdr, 1, 8, fp) != 8 || memcmp(hdr, sig, 8) != 0)
		/* 非法 PNG 文件头，关闭后返回 */
		goto out_close;

	while (fread(hdr, 1, 8, fp) == 8) {
		uint32_t len = read_be32(hdr);
		char type[5];

		memcpy(type, hdr + 4, 4);
		type[4] = '\0';
		if (strcmp(type, "IEND") == 0)
			break;
		if (strcmp(type, "tEXt") == 0 && len > 8 && len < 256) {
			char data[256];

			if (fread(data, 1, len, fp) != len)
				break;
			data[len] = '\0';
			if (parse_text_stamp(data, len, buf, cap)) {
				found = true;
				break;
			}
			if (fseek(fp, 4, SEEK_CUR) != 0)
				break;
		} else if (fseek(fp, (long)len + 4, SEEK_CUR) != 0) {
			break;
		}
	}

out_close:
	/* 关闭 PNG 文件句柄 */
	fclose(fp);
	return found;
}

/*
 * icon_process_stamped - 以 4x SSAA 超采样渲染圆图标并原子落盘写入指纹
 *
 * 先在 target_size * 4 画布上按 444.84/480 直径比绘制矢量圆或遮罩，再以
 * Mitchell 滤波器降采样至目标尺寸，消除普通 1x 裁切的边缘锯齿。产物先写
 * 进程+线程专属临时文件并嵌入 PNG tEXt 指纹，成功后用 g_rename() 原子替换。
 */
static int icon_process_stamped(const char *src_path, const char *dst_path,
				enum ms_icon_mode mode, struct ms_rgb plate_rgb,
				int target_size, const char *stamp)
{
	char *magick;
	char *dir;
	char tmp_logo[64] = "";
	const char *effective_src = src_path;
	int ss;
	double center;
	double radius;
	double top;
	int crop_sz;
	int logo_sz;
	int scale_sz;
	char s_canvas[32];
	char s_circle[96];
	char s_resize[32];
	char s_target[32];
	char s_plate[16];
	char tmp_out[MS_PATH_MAX + 48];
	GPtrArray *a = NULL;
	int ret = 0;

	if (!src_path || !dst_path)
		return -EINVAL;
	if (!g_file_test(src_path, G_FILE_TEST_IS_REGULAR))
		return -ENOENT;
	magick = find_magick_bin();
	if (!magick)
		return -ENOENT;

	if (target_size <= 0)
		target_size = MS_ICON_DEFAULT_SIZE;
	dir = g_path_get_dirname(dst_path);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		ret = -EIO;
		/* 创建输出目录失败，释放 magick 路径 */
		goto out_free_magick;
	}
	g_free(dir);

	if (mode == MS_ICON_MODE_EXTRACT_PLATE) {
		int fd;

		snprintf(tmp_logo, sizeof(tmp_logo),
			 "/tmp/ms-logo-XXXXXX.png");
		fd = g_mkstemp(tmp_logo);
		if (fd < 0) {
			ret = -EIO;
			/* 创建临时 Logo 文件失败 */
			goto out_free_magick;
		}
		close(fd);
		ret = extract_hd_logo(magick, src_path, plate_rgb, tmp_logo);
		if (ret == 0)
			effective_src = tmp_logo;
		mode = MS_ICON_MODE_PLATE_LOGO;
	}

	/* 严格对齐 maff 4x SSAA 浮点圆心与 444.84/480 直径比例 */
	ss = target_size * 4;
	center = (ss - 1) * 0.5;
	radius = ss * (444.84 / 480.0) * 0.5;
	top = center - radius;
	crop_sz = (int)lround(radius * 2.0 * 1.16);
	logo_sz = (int)lround(ss * (160.0 / 256.0));
	scale_sz = (int)lround(radius * 2.0);

	snprintf(s_canvas, sizeof(s_canvas), "%dx%d", ss, ss);
	snprintf(s_circle, sizeof(s_circle),
		 "circle %.2f,%.2f %.2f,%.2f", center, center, center, top);
	snprintf(s_target, sizeof(s_target), "%dx%d",
		 target_size, target_size);
	ms_rgb_to_hex(plate_rgb, s_plate, sizeof(s_plate));

	a = g_ptr_array_new();
	g_ptr_array_add(a, magick);
	g_ptr_array_add(a, (gpointer)"-limit");
	g_ptr_array_add(a, (gpointer)"thread");
	g_ptr_array_add(a, (gpointer)"2");
	g_ptr_array_add(a, (gpointer)"-size");
	g_ptr_array_add(a, s_canvas);
	g_ptr_array_add(a, (gpointer)"xc:none");

	if (mode == MS_ICON_MODE_SCALE_ONLY) {
		snprintf(s_resize, sizeof(s_resize), "%dx%d",
			 scale_sz, scale_sz);
		add_ssaa_src(a, effective_src, s_resize, false);
		g_ptr_array_add(a, (gpointer)"-gravity");
		g_ptr_array_add(a, (gpointer)"center");
		g_ptr_array_add(a, (gpointer)"-compose");
		g_ptr_array_add(a, (gpointer)"over");
		g_ptr_array_add(a, (gpointer)"-composite");
	} else if (mode == MS_ICON_MODE_CROP_CIRCLE) {
		snprintf(s_resize, sizeof(s_resize), "%dx%d^",
			 crop_sz, crop_sz);
		g_ptr_array_add(a, (gpointer)"-fill");
		g_ptr_array_add(a, (gpointer)"white");
		g_ptr_array_add(a, (gpointer)"-draw");
		g_ptr_array_add(a, s_circle);
		add_ssaa_src(a, effective_src, s_resize, false);
		g_ptr_array_add(a, (gpointer)"-gravity");
		g_ptr_array_add(a, (gpointer)"center");
		g_ptr_array_add(a, (gpointer)"-compose");
		g_ptr_array_add(a, (gpointer)"SrcIn");
		g_ptr_array_add(a, (gpointer)"-composite");
	} else {
		/* 模式 2（绘制圆形底盘 + 居中 Logo）及模式 3 回退 */
		snprintf(s_resize, sizeof(s_resize), "%dx%d",
			 logo_sz, logo_sz);
		g_ptr_array_add(a, (gpointer)"-fill");
		g_ptr_array_add(a, s_plate);
		g_ptr_array_add(a, (gpointer)"-draw");
		g_ptr_array_add(a, s_circle);
		add_ssaa_src(a, effective_src, s_resize, true);
		g_ptr_array_add(a, (gpointer)"-gravity");
		g_ptr_array_add(a, (gpointer)"center");
		g_ptr_array_add(a, (gpointer)"-compose");
		g_ptr_array_add(a, (gpointer)"over");
		g_ptr_array_add(a, (gpointer)"-composite");
	}

	snprintf(tmp_out, sizeof(tmp_out), "%s.%d.%p.tmp.png",
		 dst_path, (int)getpid(), (void *)g_thread_self());
	g_ptr_array_add(a, (gpointer)"-filter");
	g_ptr_array_add(a, (gpointer)"Mitchell");
	g_ptr_array_add(a, (gpointer)"-resize");
	g_ptr_array_add(a, s_target);
	g_ptr_array_add(a, (gpointer)"-depth");
	g_ptr_array_add(a, (gpointer)"8");
	if (stamp && stamp[0] != '\0') {
		g_ptr_array_add(a, (gpointer)"-set");
		g_ptr_array_add(a, (gpointer)"comment");
		g_ptr_array_add(a, (gpointer)stamp);
	}
	g_ptr_array_add(a, (gpointer)tmp_out);
	g_ptr_array_add(a, NULL);

	ret = run_magick((char **)a->pdata);
	g_ptr_array_free(a, TRUE);

	if (ret == 0) {
		if (g_rename(tmp_out, dst_path) != 0) {
			unlink(tmp_out);
			ret = -EIO;
		}
	} else {
		unlink(tmp_out);
	}

	if (tmp_logo[0] != '\0')
		unlink(tmp_logo);
out_free_magick:
	/* 释放 magick 可执行文件路径 */
	g_free(magick);
	return ret;
}

/* ---------- 3b. 纯 C Material You 动态取色单色圆形图标引擎 ---------- */

struct mono_ring_info {
	double	ring_ratio;
	double	rim_unif;
	double	bg_r;
	double	bg_g;
	double	bg_b;
	double	gx_r;
	double	gx_g;
	double	gx_b;
	double	gy_r;
	double	gy_g;
	double	gy_b;
	bool	use_grad;
};

static double clamp01_d(double v)
{
	if (v < 0.0)
		return 0.0;
	return v > 1.0 ? 1.0 : v;
}

static double smoothstep_d(double e0, double e1, double x)
{
	double t = clamp01_d((x - e0) / (e1 - e0));

	return t * t * (3.0 - 2.0 * t);
}

static double redmean_dist(double r1, double g1, double b1,
			   double r2, double g2, double b2)
{
	double rmean = 0.5 * (r1 + r2);
	double dr = r1 - r2;
	double dg = g1 - g2;
	double db = b1 - b2;

	return sqrt((2.0 + rmean / 256.0) * dr * dr + 4.0 * dg * dg +
		    (2.0 + (255.0 - rmean) / 256.0) * db * db);
}

/* 可分离二值腐蚀：要求邻域 [-rad, rad] 内全部像素大于 thr 才置 1.0 */
static void erode_mask_sq(const float *src, float *tmp, float *dst,
			  int n, float thr, int rad)
{
	int x;
	int y;
	int k;

	for (y = 0; y < n; ++y) {
		const float *srow = src + y * n;
		float *trow = tmp + y * n;

		for (x = 0; x < n; ++x) {
			float ok = 1.0f;

			for (k = -rad; k <= rad; ++k) {
				int xx = x + k;

				if (xx < 0 || xx >= n || srow[xx] <= thr) {
					ok = 0.0f;
					break;
				}
			}
			trow[x] = ok;
		}
	}
	for (y = 0; y < n; ++y) {
		float *drow = dst + y * n;

		for (x = 0; x < n; ++x) {
			float ok = 1.0f;

			for (k = -rad; k <= rad; ++k) {
				int yy = y + k;

				if (yy < 0 || yy >= n ||
				    tmp[yy * n + x] < 0.5f) {
					ok = 0.0f;
					break;
				}
			}
			drow[x] = ok;
		}
	}
}

/* 可分离最大值膨胀：用于在单色前景内部刻出清晰边界缝隙 */
static void dilate_max_sq(const float *src, float *tmp, float *dst,
			  int n, int rad)
{
	int x;
	int y;
	int k;

	for (y = 0; y < n; ++y) {
		const float *srow = src + y * n;
		float *trow = tmp + y * n;

		for (x = 0; x < n; ++x) {
			float mx = 0.0f;
			int lo = x - rad < 0 ? 0 : x - rad;
			int hi = x + rad >= n ? n - 1 : x + rad;

			for (k = lo; k <= hi; ++k) {
				if (srow[k] > mx)
					mx = srow[k];
			}
			trow[x] = mx;
		}
	}
	for (y = 0; y < n; ++y) {
		float *drow = dst + y * n;
		int lo = y - rad < 0 ? 0 : y - rad;
		int hi = y + rad >= n ? n - 1 : y + rad;

		for (x = 0; x < n; ++x) {
			float mx = 0.0f;

			for (k = lo; k <= hi; ++k) {
				float v = tmp[k * n + x];

				if (v > mx)
					mx = v;
			}
			drow[x] = mx;
		}
	}
}

/* 三通道 RGB Sobel 梯度幅值，检测不同色块之间的锐利内部边界 */
static void compute_color_sobel(const guchar *px, int stride, int n,
				float *out)
{
	int x;
	int y;
	int c;

	memset(out, 0, (size_t)n * (size_t)n * sizeof(*out));
	for (y = 1; y < n - 1; ++y) {
		const guchar *r0 = px + (y - 1) * stride;
		const guchar *r1 = px + y * stride;
		const guchar *r2 = px + (y + 1) * stride;
		float *orow = out + y * n;

		for (x = 1; x < n - 1; ++x) {
			double acc = 0.0;
			int xm = (x - 1) * 4;
			int xc = x * 4;
			int xp = (x + 1) * 4;

			for (c = 0; c < 3; ++c) {
				double gx = -(double)r0[xm + c] +
					    (double)r0[xp + c] -
					    2.0 * (double)r1[xm + c] +
					    2.0 * (double)r1[xp + c] -
					    (double)r2[xm + c] +
					    (double)r2[xp + c];
				double gy = -(double)r0[xm + c] -
					    2.0 * (double)r0[xc + c] -
					    (double)r0[xp + c] +
					    (double)r2[xm + c] +
					    2.0 * (double)r2[xc + c] +
					    (double)r2[xp + c];

				acc += gx * gx + gy * gy;
			}
			orow[x] = (float)(sqrt(acc) * 0.25);
		}
	}
}

/* 紧凑裁剪原图不透明包围盒并等比居中到 MAT_N x MAT_N 画布 */
static GdkPixbuf *normalize_mono_canvas(GdkPixbuf *pb)
{
	int bx0;
	int by0;
	int bx1;
	int by1;
	int bw;
	int bh;
	int side;
	int dw;
	int dh;
	GdkPixbuf *sub;
	GdkPixbuf *scaled;
	GdkPixbuf *sq;

	if (!find_opaque_bbox_thr(pb, 32, &bx0, &by0, &bx1, &by1) &&
	    !find_opaque_bbox_thr(pb, 8, &bx0, &by0, &bx1, &by1))
		return NULL;
	bw = bx1 - bx0 + 1;
	bh = by1 - by0 + 1;
	side = bw > bh ? bw : bh;

	sub = gdk_pixbuf_new_subpixbuf(pb, bx0, by0, bw, bh);
	dw = (int)lround((double)bw * MAT_N / (double)side);
	dh = (int)lround((double)bh * MAT_N / (double)side);
	if (dw < 1)
		dw = 1;
	if (dh < 1)
		dh = 1;
	scaled = gdk_pixbuf_scale_simple(sub, dw, dh, GDK_INTERP_BILINEAR);
	g_object_unref(sub);
	if (!scaled)
		return NULL;

	sq = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, MAT_N, MAT_N);
	if (!sq) {
		g_object_unref(scaled);
		return NULL;
	}
	gdk_pixbuf_fill(sq, 0x00000000);
	gdk_pixbuf_copy_area(scaled, 0, 0, dw, dh, sq,
			     (MAT_N - dw) / 2, (MAT_N - dh) / 2);
	g_object_unref(scaled);
	return sq;
}

/* 统计外环带 (r in [0.84, 0.95]) 的不透明占比、主底色与线性渐变底盘拟合 */
static void analyze_outer_ring(const guchar *px, int stride,
			       struct mono_ring_info *ri)
{
	uint32_t *hist;
	double half = (MAT_N - 1) * 0.5;
	int ring_tot = 0;
	int ring_op = 0;
	int best_bin = 0;
	uint32_t best_cnt = 0;
	double sr = 0.0;
	double sg = 0.0;
	double sb = 0.0;
	double all_r = 0.0;
	double all_g = 0.0;
	double all_b = 0.0;
	double sxx = 0.0;
	double syy = 0.0;
	double sx_r = 0.0;
	double sx_g = 0.0;
	double sx_b = 0.0;
	double sy_r = 0.0;
	double sy_g = 0.0;
	double sy_b = 0.0;
	int bg_cnt = 0;
	int match_cnt = 0;
	int grad_cnt = 0;
	int x;
	int y;
	int i;

	memset(ri, 0, sizeof(*ri));
	ri->bg_r = 255.0;
	ri->bg_g = 255.0;
	ri->bg_b = 255.0;
	hist = g_new0(uint32_t, 4096);

	for (y = 0; y < MAT_N; ++y) {
		const guchar *row = px + y * stride;

		for (x = 0; x < MAT_N; ++x) {
			double dx = (x - half) / half;
			double dy = (y - half) / half;
			double r = sqrt(dx * dx + dy * dy);
			const guchar *p = row + x * 4;

			if (r < 0.84 || r > 0.95)
				continue;
			++ring_tot;
			if (p[3] <= 178)
				continue;
			++ring_op;
			all_r += p[0];
			all_g += p[1];
			all_b += p[2];
			sxx += dx * dx;
			syy += dy * dy;
			sx_r += p[0] * dx;
			sx_g += p[1] * dx;
			sx_b += p[2] * dx;
			sy_r += p[0] * dy;
			sy_g += p[1] * dy;
			sy_b += p[2] * dy;
			{
				int bi = ((int)(p[0] >> 4) << 8) |
					 ((int)(p[1] >> 4) << 4) |
					 (int)(p[2] >> 4);

				hist[bi]++;
			}
		}
	}

	ri->ring_ratio = ring_tot > 0 ?
			 (double)ring_op / (double)ring_tot : 0.0;
	for (i = 0; i < 4096; ++i) {
		if (hist[i] > best_cnt) {
			best_cnt = hist[i];
			best_bin = i;
		}
	}
	g_free(hist);
	if (ring_op == 0 || best_cnt == 0)
		return;

	for (y = 0; y < MAT_N; ++y) {
		const guchar *row = px + y * stride;

		for (x = 0; x < MAT_N; ++x) {
			double dx = (x - half) / half;
			double dy = (y - half) / half;
			double r = sqrt(dx * dx + dy * dy);
			const guchar *p = row + x * 4;
			int bi;

			if (r < 0.84 || r > 0.95 || p[3] <= 178)
				continue;
			bi = ((int)(p[0] >> 4) << 8) |
			     ((int)(p[1] >> 4) << 4) |
			     (int)(p[2] >> 4);
			if (bi == best_bin) {
				sr += p[0];
				sg += p[1];
				sb += p[2];
				++bg_cnt;
			}
		}
	}
	if (bg_cnt > 0) {
		ri->bg_r = sr / bg_cnt;
		ri->bg_g = sg / bg_cnt;
		ri->bg_b = sb / bg_cnt;
	}

	/* 拟合平滑渐变圆盘平面 (如 Telegram 蓝渐变底盘) 并与纯色模式择优 */
	{
		double mr = all_r / ring_op;
		double mg = all_g / ring_op;
		double mb = all_b / ring_op;
		double gxr = sxx > 1e-6 ? sx_r / sxx : 0.0;
		double gxg = sxx > 1e-6 ? sx_g / sxx : 0.0;
		double gxb = sxx > 1e-6 ? sx_b / sxx : 0.0;
		double gyr = syy > 1e-6 ? sy_r / syy : 0.0;
		double gyg = syy > 1e-6 ? sy_g / syy : 0.0;
		double gyb = syy > 1e-6 ? sy_b / syy : 0.0;
		double const_u;
		double grad_u;

		for (y = 0; y < MAT_N; ++y) {
			const guchar *row = px + y * stride;

			for (x = 0; x < MAT_N; ++x) {
				double dx = (x - half) / half;
				double dy = (y - half) / half;
				double r = sqrt(dx * dx + dy * dy);
				const guchar *p = row + x * 4;
				double pr;
				double pg;
				double pb_;

				if (r < 0.84 || r > 0.95 || p[3] <= 178)
					continue;
				if (redmean_dist(p[0], p[1], p[2],
						 ri->bg_r, ri->bg_g,
						 ri->bg_b) <= 36.0)
					++match_cnt;
				pr = mr + gxr * dx + gyr * dy;
				pg = mg + gxg * dx + gyg * dy;
				pb_ = mb + gxb * dx + gyb * dy;
				if (redmean_dist(p[0], p[1], p[2],
						 pr, pg, pb_) <= 28.0)
					++grad_cnt;
			}
		}
		const_u = (double)match_cnt / (double)ring_op;
		grad_u = (double)grad_cnt / (double)ring_op;
		if (grad_u >= 0.82 && grad_u > const_u + 0.04) {
			ri->use_grad = true;
			ri->bg_r = mr;
			ri->bg_g = mg;
			ri->bg_b = mb;
			ri->gx_r = gxr;
			ri->gx_g = gxg;
			ri->gx_b = gxb;
			ri->gy_r = gyr;
			ri->gy_g = gyg;
			ri->gy_b = gyb;
			ri->rim_unif = grad_u;
		} else {
			ri->rim_unif = const_u;
		}
	}
}

static void pixel_luma_sat(const guchar *p, double *luma_out, double *sat_out)
{
	uint8_t mx = p[0] > p[1] ? p[0] : p[1];
	uint8_t mn = p[0] < p[1] ? p[0] : p[1];

	if (p[2] > mx)
		mx = p[2];
	if (p[2] < mn)
		mn = p[2];
	*luma_out = (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 255.0;
	*sat_out = mx > 0 ? (double)(mx - mn) / (double)mx : 0.0;
}

/*
 * extract_mono_mask - 三分支像素级前景提取（裸标 / 单色底盘 / 全幅多色徽章）
 *
 * 自动判别并剥离各类真实应用图标底盘（纯白、黑底 X、藏青 Steam、粉底 B站、
 * 渐变/暖色盘 Firefox 及 Chrome 多色全幅徽章），同时在色块交界处用腐蚀后
 * Sobel 刻出细腻缝隙，返回推荐前景占圆盘直径比 (glyph_frac)。
 */
static double extract_mono_mask(const GdkPixbuf *sq, float *fg)
{
	int stride = gdk_pixbuf_get_rowstride(sq);
	const guchar *px = gdk_pixbuf_get_pixels(sq);
	struct mono_ring_info ri;
	float *sobel = g_new(float, MAT_N * MAT_N);
	float *eroded = g_new(float, MAT_N * MAT_N);
	float *seam = g_new(float, MAT_N * MAT_N);
	float *tmp = g_new(float, MAT_N * MAT_N);
	double half = (MAT_N - 1) * 0.5;
	double glyph_frac = 0.62;
	int x;
	int y;
	int i;

	analyze_outer_ring(px, stride, &ri);
	compute_color_sobel(px, stride, MAT_N, sobel);

	if (ri.ring_ratio < 0.72) {
		/* 分支 A：裸透明图形 Logo（如矢量徽标与无底盘图标） */
		int lhist[256];
		int op_cnt = 0;
		int wh_cnt = 0;
		int acc = 0;
		double med_luma = 0.5;
		double wh_frac;

		memset(lhist, 0, sizeof(lhist));
		for (y = 0; y < MAT_N; ++y) {
			const guchar *row = px + y * stride;

			for (x = 0; x < MAT_N; ++x) {
				const guchar *p = row + x * 4;

				fg[y * MAT_N + x] = (float)p[3] / 255.0f;
				if (p[3] > 128) {
					double lm;
					double sat;
					int bin;

					pixel_luma_sat(p, &lm, &sat);
					bin = (int)(lm * 255.0 + 0.5);
					if (bin > 255)
						bin = 255;
					lhist[bin]++;
					++op_cnt;
					if (lm > 0.88 && sat < 0.18)
						++wh_cnt;
				}
			}
		}
		for (i = 0; i < 256 && op_cnt > 0; ++i) {
			acc += lhist[i];
			if (acc * 2 >= op_cnt) {
				med_luma = (double)i / 255.0;
				break;
			}
		}
		wh_frac = op_cnt > 0 ? (double)wh_cnt / (double)op_cnt : 0.0;
		if (med_luma < 0.72 && wh_frac > 0.03 && wh_frac < 0.50) {
			for (y = 0; y < MAT_N; ++y) {
				const guchar *row = px + y * stride;

				for (x = 0; x < MAT_N; ++x) {
					double lm;
					double sat;
					double wm;

					pixel_luma_sat(row + x * 4, &lm, &sat);
					wm = smoothstep_d(0.80, 0.92, lm) *
					     (1.0 - smoothstep_d(0.14, 0.28,
								 sat));
					fg[y * MAT_N + x] *= (float)(1.0 - wm);
				}
			}
		}
		erode_mask_sq(fg, tmp, eroded, MAT_N, 0.78f, 3);
		for (i = 0; i < MAT_N * MAT_N; ++i)
			seam[i] = (float)(smoothstep_d(38.0, 72.0, sobel[i]) *
					  eroded[i]);
		dilate_max_sq(seam, tmp, eroded, MAT_N, 1);
		for (i = 0; i < MAT_N * MAT_N; ++i)
			fg[i] *= (1.0f - eroded[i] * 0.92f);
		glyph_frac = 0.60;
	} else if (ri.rim_unif >= 0.55) {
		/* 分支 B：纯色或平滑渐变底盘图标（白/黑/藏青/粉/蓝渐变盘） */
		double sum_fg = 0.0;

		for (y = 0; y < MAT_N; ++y) {
			const guchar *row = px + y * stride;

			for (x = 0; x < MAT_N; ++x) {
				const guchar *p = row + x * 4;
				double dx = (x - half) / half;
				double dy = (y - half) / half;
				double r = sqrt(dx * dx + dy * dy);
				double br = ri.use_grad ?
					    ri.bg_r + ri.gx_r * dx +
					    ri.gy_r * dy : ri.bg_r;
				double bg = ri.use_grad ?
					    ri.bg_g + ri.gx_g * dx +
					    ri.gy_g * dy : ri.bg_g;
				double bb = ri.use_grad ?
					    ri.bg_b + ri.gx_b * dx +
					    ri.gy_b * dy : ri.bg_b;
				double d = redmean_dist(p[0], p[1], p[2],
							br, bg, bb);
				double clip = 1.0 - smoothstep_d(0.96, 1.00, r);
				double v = smoothstep_d(22.0, 56.0, d) *
					   ((double)p[3] / 255.0) * clip;

				fg[y * MAT_N + x] = (float)v;
				sum_fg += v;
			}
		}
		if (sum_fg < 24.0) {
			for (y = 0; y < MAT_N; ++y) {
				const guchar *row = px + y * stride;

				for (x = 0; x < MAT_N; ++x) {
					const guchar *p = row + x * 4;
					double dx = (x - half) / half;
					double dy = (y - half) / half;
					double r = sqrt(dx * dx + dy * dy);
					double br = ri.use_grad ?
						    ri.bg_r + ri.gx_r * dx +
						    ri.gy_r * dy : ri.bg_r;
					double bg = ri.use_grad ?
						    ri.bg_g + ri.gx_g * dx +
						    ri.gy_g * dy : ri.bg_g;
					double bb = ri.use_grad ?
						    ri.bg_b + ri.gx_b * dx +
						    ri.gy_b * dy : ri.bg_b;
					double d = redmean_dist(p[0], p[1],
								p[2], br,
								bg, bb);
					double clip = 1.0 - smoothstep_d(
						0.96, 1.00, r);

					fg[y * MAT_N + x] = (float)(
						smoothstep_d(8.0, 26.0, d) *
						((double)p[3] / 255.0) * clip);
				}
			}
		}
		erode_mask_sq(fg, tmp, eroded, MAT_N, 0.78f, 3);
		for (i = 0; i < MAT_N * MAT_N; ++i)
			seam[i] = (float)(smoothstep_d(36.0, 68.0, sobel[i]) *
					  eroded[i]);
		dilate_max_sq(seam, tmp, eroded, MAT_N, 1);
		for (i = 0; i < MAT_N * MAT_N; ++i)
			fg[i] *= (1.0f - eroded[i] * 0.90f);
		glyph_frac = 0.62;
	} else {
		/* 分支 C：满幅多色徽章图标（如 Chrome / Edge 色块圆环） */
		for (y = 0; y < MAT_N; ++y) {
			const guchar *row = px + y * stride;

			for (x = 0; x < MAT_N; ++x) {
				const guchar *p = row + x * 4;
				double dx = (x - half) / half;
				double dy = (y - half) / half;
				double r = sqrt(dx * dx + dy * dy);
				double lm;
				double sat;
				double wm;
				double clip = 1.0 - smoothstep_d(0.96, 1.00, r);

				pixel_luma_sat(p, &lm, &sat);
				wm = smoothstep_d(0.84, 0.95, lm) *
				     (1.0 - smoothstep_d(0.12, 0.26, sat));
				fg[y * MAT_N + x] = (float)(
					((double)p[3] / 255.0) *
					(1.0 - wm) * clip);
			}
		}
		erode_mask_sq(fg, tmp, eroded, MAT_N, 0.80f, 2);
		for (i = 0; i < MAT_N * MAT_N; ++i)
			seam[i] = (float)(smoothstep_d(32.0, 62.0, sobel[i]) *
					  eroded[i]);
		dilate_max_sq(seam, tmp, eroded, MAT_N, 2);
		for (i = 0; i < MAT_N * MAT_N; ++i)
			fg[i] *= (1.0f - eroded[i] * 0.95f);
		glyph_frac = 0.60;
	}

	g_free(tmp);
	g_free(seam);
	g_free(eroded);
	g_free(sobel);
	return glyph_frac;
}

/* 将预乘 Cairo ARGB32 画布精准反预乘转换为标准非预乘 RGBA GdkPixbuf */
static GdkPixbuf *cairo_surface_to_rgba_pixbuf(cairo_surface_t *surf)
{
	int w = cairo_image_surface_get_width(surf);
	int h = cairo_image_surface_get_height(surf);
	int s_stride = cairo_image_surface_get_stride(surf);
	const unsigned char *src;
	GdkPixbuf *pb;
	int d_stride;
	guchar *dst;
	int x;
	int y;

	cairo_surface_flush(surf);
	src = cairo_image_surface_get_data(surf);
	pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, w, h);
	if (!pb)
		return NULL;
	d_stride = gdk_pixbuf_get_rowstride(pb);
	dst = gdk_pixbuf_get_pixels(pb);

	for (y = 0; y < h; ++y) {
		const uint32_t *srow = (const uint32_t *)(const void *)
				       (src + y * s_stride);
		guchar *drow = dst + y * d_stride;

		for (x = 0; x < w; ++x) {
			uint32_t px = srow[x];
			uint32_t a = px >> 24;
			uint32_t r = (px >> 16) & 0xFFU;
			uint32_t g = (px >> 8) & 0xFFU;
			uint32_t b = px & 0xFFU;

			if (a == 0) {
				drow[x * 4 + 0] = 0;
				drow[x * 4 + 1] = 0;
				drow[x * 4 + 2] = 0;
				drow[x * 4 + 3] = 0;
			} else if (a == 255) {
				drow[x * 4 + 0] = (guchar)r;
				drow[x * 4 + 1] = (guchar)g;
				drow[x * 4 + 2] = (guchar)b;
				drow[x * 4 + 3] = 255;
			} else {
				uint32_t ur = (r * 255U + a / 2U) / a;
				uint32_t ug = (g * 255U + a / 2U) / a;
				uint32_t ub = (b * 255U + a / 2U) / a;

				drow[x * 4 + 0] = (guchar)(ur > 255U ?
							   255U : ur);
				drow[x * 4 + 1] = (guchar)(ug > 255U ?
							   255U : ug);
				drow[x * 4 + 2] = (guchar)(ub > 255U ?
							   255U : ub);
				drow[x * 4 + 3] = (guchar)a;
			}
		}
	}
	return pb;
}

/* 构建紧裁缩放后的 Cairo A8 前景单色蒙版（GDK_INTERP_HYPER 抗锯齿） */
static cairo_surface_t *build_glyph_a8_mask(const float *fg, int target_glyph)
{
	int gx0 = MAT_N;
	int gy0 = MAT_N;
	int gx1 = -1;
	int gy1 = -1;
	int gw;
	int gh;
	int side;
	int dw;
	int dh;
	GdkPixbuf *crop;
	GdkPixbuf *scaled;
	cairo_surface_t *mask;
	guchar *cpx;
	const guchar *spx;
	unsigned char *mdata;
	int cst;
	int sst;
	int mst;
	int x;
	int y;

	for (y = 0; y < MAT_N; ++y) {
		for (x = 0; x < MAT_N; ++x) {
			if (fg[y * MAT_N + x] <= 0.15f)
				continue;
			if (x < gx0)
				gx0 = x;
			if (y < gy0)
				gy0 = y;
			if (x > gx1)
				gx1 = x;
			if (y > gy1)
				gy1 = y;
		}
	}
	if (gx1 < gx0 || gy1 < gy0)
		return NULL;
	gx0 = gx0 > 2 ? gx0 - 2 : 0;
	gy0 = gy0 > 2 ? gy0 - 2 : 0;
	gx1 = gx1 + 2 < MAT_N ? gx1 + 2 : MAT_N - 1;
	gy1 = gy1 + 2 < MAT_N ? gy1 + 2 : MAT_N - 1;
	gw = gx1 - gx0 + 1;
	gh = gy1 - gy0 + 1;

	crop = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, gw, gh);
	if (!crop)
		return NULL;
	cst = gdk_pixbuf_get_rowstride(crop);
	cpx = gdk_pixbuf_get_pixels(crop);
	for (y = 0; y < gh; ++y) {
		guchar *drow = cpx + y * cst;
		const float *frow = fg + (gy0 + y) * MAT_N + gx0;

		for (x = 0; x < gw; ++x) {
			int a = (int)lround(clamp01_d(frow[x]) * 255.0);

			drow[x * 4 + 0] = 255;
			drow[x * 4 + 1] = 255;
			drow[x * 4 + 2] = 255;
			drow[x * 4 + 3] = (guchar)a;
		}
	}

	side = gw > gh ? gw : gh;
	dw = (int)lround((double)gw * target_glyph / (double)side);
	dh = (int)lround((double)gh * target_glyph / (double)side);
	if (dw < 1)
		dw = 1;
	if (dh < 1)
		dh = 1;
	scaled = gdk_pixbuf_scale_simple(crop, dw, dh, GDK_INTERP_HYPER);
	g_object_unref(crop);
	if (!scaled)
		return NULL;

	mask = cairo_image_surface_create(CAIRO_FORMAT_A8, dw, dh);
	if (cairo_surface_status(mask) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(mask);
		g_object_unref(scaled);
		return NULL;
	}
	sst = gdk_pixbuf_get_rowstride(scaled);
	spx = gdk_pixbuf_get_pixels(scaled);
	mst = cairo_image_surface_get_stride(mask);
	mdata = cairo_image_surface_get_data(mask);
	for (y = 0; y < dh; ++y) {
		const guchar *srow = spx + y * sst;
		unsigned char *mrow = mdata + y * mst;

		for (x = 0; x < dw; ++x)
			mrow[x] = srow[x * 4 + 3];
	}
	cairo_surface_mark_dirty(mask);
	g_object_unref(scaled);
	return mask;
}

/*
 * render_material_monochrome_circle - 纯 C 渲染 Material 主题单色圆形 PNG
 *
 * 与 4x SSAA 彩色圆标严格对齐 444.84/480 直径比，以 Cairo 抗锯齿绘制圆形容器
 * 底盘并居中叠印单色前景，写入 PNG tEXt::comment 指纹后原子 g_rename 落盘。
 */
static int render_material_monochrome_circle(const char *src_path,
					     const char *dst_path,
					     struct ms_rgb plate_rgb,
					     struct ms_rgb ink_rgb,
					     int target_size,
					     const char *stamp)
{
	char *dir;
	char tmp_out[MS_PATH_MAX + 48];
	GdkPixbuf *raw = NULL;
	GdkPixbuf *sq = NULL;
	GdkPixbuf *out_pb = NULL;
	float *fg = NULL;
	cairo_surface_t *mask = NULL;
	cairo_surface_t *surf = NULL;
	cairo_t *cr = NULL;
	double glyph_frac;
	double cx;
	double cy;
	double rad;
	int target_glyph;
	gboolean saved;
	int ret = 0;

	if (!src_path || !dst_path)
		return -EINVAL;
	if (!g_file_test(src_path, G_FILE_TEST_IS_REGULAR))
		return -ENOENT;
	if (target_size <= 0)
		target_size = MS_ICON_DEFAULT_SIZE;

	dir = g_path_get_dirname(dst_path);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	g_free(dir);

	raw = load_rgba_pixbuf_sized(src_path, 384);
	if (!raw)
		return -ENOENT;
	sq = normalize_mono_canvas(raw);
	g_object_unref(raw);
	if (!sq)
		return -EIO;

	fg = g_new0(float, MAT_N * MAT_N);
	glyph_frac = extract_mono_mask(sq, fg);
	g_object_unref(sq);

	cx = target_size * 0.5;
	cy = target_size * 0.5;
	rad = target_size * (444.84 / 480.0) * 0.5;
	target_glyph = (int)lround(rad * 2.0 * glyph_frac);
	if (target_glyph < 8)
		target_glyph = 8;
	mask = build_glyph_a8_mask(fg, target_glyph);
	g_free(fg);

	surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
					  target_size, target_size);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		ret = -ENOMEM;
		/* 创建 Cairo 画布失败，清理蒙版与画布 */
		goto out_cleanup;
	}
	cr = cairo_create(surf);
	cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	/* 绘制与原色圆标严丝合缝的 444.84/480 圆形 Material 容器底盘 */
	cairo_set_source_rgb(cr, plate_rgb.r / 255.0,
			     plate_rgb.g / 255.0, plate_rgb.b / 255.0);
	cairo_arc(cr, cx, cy, rad, 0.0, 2.0 * G_PI);
	cairo_fill(cr);

	if (mask) {
		int mw = cairo_image_surface_get_width(mask);
		int mh = cairo_image_surface_get_height(mask);
		double ox = (target_size - mw) * 0.5;
		double oy = (target_size - mh) * 0.5;

		cairo_save(cr);
		cairo_arc(cr, cx, cy, rad, 0.0, 2.0 * G_PI);
		cairo_clip(cr);
		cairo_set_source_rgb(cr, ink_rgb.r / 255.0,
				     ink_rgb.g / 255.0, ink_rgb.b / 255.0);
		cairo_mask_surface(cr, mask, ox, oy);
		cairo_restore(cr);
	}

	out_pb = cairo_surface_to_rgba_pixbuf(surf);
	if (!out_pb) {
		ret = -ENOMEM;
		/* 像素反预乘拷贝失败 */
		goto out_cleanup;
	}

	snprintf(tmp_out, sizeof(tmp_out), "%s.%d.%p.tmp.png",
		 dst_path, (int)getpid(), (void *)g_thread_self());
	saved = ms_png_save_pixbuf(out_pb, tmp_out, stamp);
	if (!saved || g_rename(tmp_out, dst_path) != 0) {
		unlink(tmp_out);
		ret = -EIO;
	}

out_cleanup:
	/* 按逆序释放 GdkPixbuf、Cairo 上下文及图像画布 */
	if (out_pb)
		g_object_unref(out_pb);
	if (cr)
		cairo_destroy(cr);
	if (surf)
		cairo_surface_destroy(surf);
	if (mask)
		cairo_surface_destroy(mask);
	return ret;
}

int ms_icon_process_styled(const char *src_path, const char *dst_path,
			   enum ms_icon_mode mode, enum ms_icon_style style,
			   struct ms_rgb plate_rgb, struct ms_rgb ink_rgb,
			   int target_size)
{
	char full_tag[96] = "";

	compute_icon_stamp(src_path, mode, style, plate_rgb, ink_rgb,
			   target_size, NULL, 0, full_tag, sizeof(full_tag));
	if (style == MS_ICON_STYLE_MATERIAL)
		return render_material_monochrome_circle(
			src_path, dst_path, plate_rgb, ink_rgb,
			target_size, full_tag);
	return icon_process_stamped(src_path, dst_path, mode, plate_rgb,
				    target_size, full_tag);
}

int ms_icon_process(const char *src_path, const char *dst_path,
		    enum ms_icon_mode mode, struct ms_rgb plate_rgb,
		    int target_size)
{
	struct ms_rgb zero = { 0, 0, 0 };

	return ms_icon_process_styled(src_path, dst_path, mode,
				      MS_ICON_STYLE_COLOR, plate_rgb, zero,
				      target_size);
}

/* ---------- 4. 动态图标皮肤查询、XDG 目录索引与防死循环核验 ---------- */

struct icon_cand {
	char	*path;
	int	score;
};

struct theme_index {
	GHashTable	*by_name;
	GHashTable	*visited_dirs;
	int		dir_count;
};

static void icon_cand_free(gpointer p)
{
	struct icon_cand *c = p;

	if (!c)
		return;
	g_free(c->path);
	g_free(c);
}

static bool read_ini_theme(const char *path, const char *grp,
			   const char *key, char *buf, size_t cap)
{
	GKeyFile *kf;
	char *val;
	bool ok = false;

	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return false;
	kf = g_key_file_new();
	if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
		val = g_key_file_get_string(kf, grp, key, NULL);
		if (val) {
			g_strstrip(val);
			if (val[0] != '\0') {
				snprintf(buf, cap, "%s", val);
				ok = true;
			}
			g_free(val);
		}
	}
	g_key_file_free(kf);
	return ok;
}

static bool read_gsettings_theme(char *buf, size_t cap)
{
	char *prog = g_find_program_in_path("gsettings");
	char *argv[5];
	char *out = NULL;
	gint status = 0;
	bool ok = false;

	if (!prog)
		return false;
	argv[0] = prog;
	argv[1] = (char *)"get";
	argv[2] = (char *)"org.gnome.desktop.interface";
	argv[3] = (char *)"icon-theme";
	argv[4] = NULL;
	if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			 NULL, NULL, &out, NULL, &status, NULL) && out) {
		char *s = g_strstrip(out);
		size_t len = strlen(s);

		if (len >= 2 && s[0] == '\'' && s[len - 1] == '\'') {
			s[len - 1] = '\0';
			++s;
		}
		if (s[0] != '\0') {
			snprintf(buf, cap, "%s", s);
			ok = true;
		}
	}
	g_free(out);
	g_free(prog);
	return ok;
}

int ms_icon_theme_detect(char *buf, size_t cap)
{
	const char *cfg_dir;
	const char *desk;
	char *p;
	bool found = false;

	if (!buf || cap == 0)
		return -EINVAL;
	buf[0] = '\0';
	cfg_dir = g_get_user_config_dir();
	desk = g_getenv("XDG_CURRENT_DESKTOP");

	if (desk && (strstr(desk, "KDE") || strstr(desk, "Plasma"))) {
		p = g_build_filename(cfg_dir, "kdeglobals", NULL);
		found = read_ini_theme(p, "Icons", "Theme", buf, cap);
		g_free(p);
	}
	if (!found) {
		p = g_build_filename(cfg_dir, "gtk-4.0", "settings.ini", NULL);
		found = read_ini_theme(p, "Settings", "gtk-icon-theme-name",
				       buf, cap);
		g_free(p);
	}
	if (!found) {
		p = g_build_filename(cfg_dir, "gtk-3.0", "settings.ini", NULL);
		found = read_ini_theme(p, "Settings", "gtk-icon-theme-name",
				       buf, cap);
		g_free(p);
	}
	if (!found) {
		p = g_build_filename(cfg_dir, "kdeglobals", NULL);
		found = read_ini_theme(p, "Icons", "Theme", buf, cap);
		g_free(p);
	}
	if (!found) {
		p = g_build_filename(cfg_dir, "qt6ct", "qt6ct.conf", NULL);
		found = read_ini_theme(p, "Appearance", "icon_theme",
				       buf, cap);
		g_free(p);
	}
	if (!found) {
		p = g_build_filename(cfg_dir, "qt5ct", "qt5ct.conf", NULL);
		found = read_ini_theme(p, "Appearance", "icon_theme",
				       buf, cap);
		g_free(p);
	}
	if (!found)
		found = read_gsettings_theme(buf, cap);
	if (!found || buf[0] == '\0') {
		if (snprintf(buf, cap, "hicolor") >= (int)cap)
			return -ENAMETOOLONG;
	}
	return 0;
}

static void add_unique_dir(GPtrArray *arr, GHashTable *seen, const char *dir)
{
	char *real;

	if (!dir || !g_file_test(dir, G_FILE_TEST_IS_DIR))
		return;
	real = realpath(dir, NULL);
	if (!real)
		return;
	if (g_hash_table_contains(seen, real)) {
		free(real);
		return;
	}
	g_hash_table_add(seen, g_strdup(real));
	g_ptr_array_add(arr, g_strdup(real));
	free(real);
}

GPtrArray *ms_icon_collect_app_dirs(void)
{
	GPtrArray *arr = g_ptr_array_new_with_free_func(g_free);
	GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal,
						 g_free, NULL);
	const char *const *sys = g_get_system_data_dirs();
	char *user_apps;
	int i;

	user_apps = g_build_filename(g_get_user_data_dir(),
				     "applications", NULL);
	add_unique_dir(arr, seen, user_apps);
	g_free(user_apps);

	for (i = 0; sys && sys[i]; ++i) {
		char *d = g_build_filename(sys[i], "applications", NULL);

		add_unique_dir(arr, seen, d);
		g_free(d);
	}
	g_hash_table_destroy(seen);
	return arr;
}

static GPtrArray *collect_xdg_subdirs(const char *sub, bool include_dot_icons)
{
	GPtrArray *arr = g_ptr_array_new_with_free_func(g_free);
	GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal,
						 g_free, NULL);
	const char *const *sys = g_get_system_data_dirs();
	char *p;
	int i;

	if (include_dot_icons) {
		p = g_build_filename(g_get_home_dir(), ".icons", NULL);
		add_unique_dir(arr, seen, p);
		g_free(p);
	}
	p = g_build_filename(g_get_user_data_dir(), sub, NULL);
	add_unique_dir(arr, seen, p);
	g_free(p);

	for (i = 0; sys && sys[i]; ++i) {
		p = g_build_filename(sys[i], sub, NULL);
		add_unique_dir(arr, seen, p);
		g_free(p);
	}
	g_hash_table_destroy(seen);
	return arr;
}

static int parse_dir_size_hint(const char *rel)
{
	const char *p = rel;
	int best = 0;

	if (strstr(rel, "scalable"))
		return 512;
	while (*p) {
		if (*p >= '0' && *p <= '9') {
			int v = (int)strtol(p, (char **)&p, 10);

			if (v >= 8 && v <= 1024 && v > best)
				best = v;
		} else {
			++p;
		}
	}
	return best > 0 ? best : 64;
}

static int icon_ext_score(const char *name, size_t *stem_len)
{
	const char *dot = strrchr(name, '.');

	if (!dot || dot == name)
		return 0;
	*stem_len = (size_t)(dot - name);
	if (g_ascii_strcasecmp(dot, ".svg") == 0)
		return 500;
	if (g_ascii_strcasecmp(dot, ".png") == 0)
		return 400;
	if (g_ascii_strcasecmp(dot, ".webp") == 0)
		return 300;
	if (g_ascii_strcasecmp(dot, ".xpm") == 0)
		return 100;
	return 0;
}

static void index_single_icon_dir(struct theme_index *idx, const char *dir,
				  const char *rel, int theme_rank)
{
	char *real;
	GDir *d;
	const char *name;
	int sz;
	int base_score;
	bool sym_dir;

	real = realpath(dir, NULL);
	if (!real)
		return;
	if (g_hash_table_contains(idx->visited_dirs, real)) {
		free(real);
		return;
	}
	g_hash_table_add(idx->visited_dirs, g_strdup(real));
	++idx->dir_count;

	d = g_dir_open(real, 0, NULL);
	if (!d) {
		free(real);
		return;
	}

	sz = parse_dir_size_hint(rel);
	sym_dir = strstr(rel, "symbolic") != NULL;
	base_score = (32 - (theme_rank < 32 ? theme_rank : 32)) * 20000;
	if (strstr(rel, "apps") || strstr(rel, "applications"))
		base_score += 15000;
	base_score += sz * 10;
	if (sz < 32)
		base_score -= 120000;
	if (sym_dir)
		base_score -= 500000;

	while ((name = g_dir_read_name(d))) {
		size_t slen = 0;
		int escore;
		int score;
		char *stem;
		char *full;
		struct icon_cand *cur;

		if (name[0] == '.')
			continue;
		escore = icon_ext_score(name, &slen);
		if (escore == 0)
			continue;
		full = g_build_filename(real, name, NULL);
		if (!g_file_test(full, G_FILE_TEST_IS_REGULAR)) {
			g_free(full);
			continue;
		}
		stem = g_strndup(name, slen);
		score = base_score + escore;
		if (g_str_has_suffix(stem, "-symbolic"))
			score -= 500000;

		cur = g_hash_table_lookup(idx->by_name, stem);
		if (!cur || score > cur->score) {
			struct icon_cand *nc = g_new0(struct icon_cand, 1);

			nc->path = full;
			nc->score = score;
			g_hash_table_replace(idx->by_name, stem, nc);
		} else {
			g_free(stem);
			g_free(full);
		}
	}
	g_dir_close(d);
	free(real);
}

static void walk_theme_subdirs(struct theme_index *idx, const char *root,
			       const char *rel, int theme_rank, int depth)
{
	GDir *d;
	const char *name;
	char *cur_dir = rel[0] != '\0' ?
			g_build_filename(root, rel, NULL) : g_strdup(root);

	index_single_icon_dir(idx, cur_dir, rel, theme_rank);
	if (depth >= 3) {
		g_free(cur_dir);
		return;
	}
	d = g_dir_open(cur_dir, 0, NULL);
	if (!d) {
		g_free(cur_dir);
		return;
	}
	while ((name = g_dir_read_name(d))) {
		char *sub_full;
		char *sub_rel;

		if (name[0] == '.' || strchr(name, '@'))
			continue;
		sub_full = g_build_filename(cur_dir, name, NULL);
		if (g_file_test(sub_full, G_FILE_TEST_IS_DIR)) {
			sub_rel = rel[0] != '\0' ?
				  g_strdup_printf("%s/%s", rel, name) :
				  g_strdup(name);
			walk_theme_subdirs(idx, root, sub_rel,
					   theme_rank, depth + 1);
			g_free(sub_rel);
		}
		g_free(sub_full);
	}
	g_dir_close(d);
	g_free(cur_dir);
}

static void enqueue_theme_if_new(GPtrArray *chain, GHashTable *seen,
				 const char *name)
{
	char *trim;

	if (!name || name[0] == '\0')
		return;
	trim = g_strstrip(g_strdup(name));
	if (trim[0] == '\0' || g_hash_table_contains(seen, trim)) {
		g_free(trim);
		return;
	}
	g_hash_table_add(seen, g_strdup(trim));
	g_ptr_array_add(chain, trim);
}

static void parse_theme_inherits(const char *theme_dir, GPtrArray *chain,
				 GHashTable *seen)
{
	char *ini = g_build_filename(theme_dir, "index.theme", NULL);
	GKeyFile *kf;
	char **inh;
	gsize len = 0;
	gsize i;

	if (!g_file_test(ini, G_FILE_TEST_IS_REGULAR)) {
		g_free(ini);
		return;
	}
	kf = g_key_file_new();
	if (g_key_file_load_from_file(kf, ini, G_KEY_FILE_NONE, NULL)) {
		inh = g_key_file_get_string_list(kf, "Icon Theme",
						 "Inherits", &len, NULL);
		for (i = 0; inh && i < len; ++i)
			enqueue_theme_if_new(chain, seen, inh[i]);
		g_strfreev(inh);
	}
	g_key_file_free(kf);
	g_free(ini);
}

static void index_theme_from_ini(struct theme_index *idx,
				 const char *theme_dir, int rank)
{
	char *ini = g_build_filename(theme_dir, "index.theme", NULL);
	GKeyFile *kf;
	char **dirs;
	gsize len = 0;
	gsize i;

	if (!g_file_test(ini, G_FILE_TEST_IS_REGULAR)) {
		g_free(ini);
		return;
	}
	kf = g_key_file_new();
	if (g_key_file_load_from_file(kf, ini, G_KEY_FILE_NONE, NULL)) {
		dirs = g_key_file_get_string_list(kf, "Icon Theme",
						  "Directories", &len, NULL);
		for (i = 0; dirs && i < len; ++i) {
			char *sub;

			if (dirs[i][0] == '\0' || strchr(dirs[i], '@'))
				continue;
			sub = g_build_filename(theme_dir, dirs[i], NULL);
			if (g_file_test(sub, G_FILE_TEST_IS_DIR))
				index_single_icon_dir(idx, sub, dirs[i], rank);
			g_free(sub);
		}
		g_strfreev(dirs);
	}
	g_key_file_free(kf);
	g_free(ini);
}

static void build_active_theme_index(struct theme_index *idx,
				     struct ms_icon_theme_info *tinfo)
{
	char active[MS_ICON_THEME_MAX];
	GPtrArray *icon_roots;
	GPtrArray *pix_dirs;
	GPtrArray *chain;
	GHashTable *seen;
	guint ti;
	guint ri;

	idx->by_name = g_hash_table_new_full(g_str_hash, g_str_equal,
					     g_free, icon_cand_free);
	idx->visited_dirs = g_hash_table_new_full(g_str_hash, g_str_equal,
						  g_free, NULL);
	idx->dir_count = 0;

	ms_icon_theme_detect(active, sizeof(active));
	icon_roots = collect_xdg_subdirs("icons", true);
	pix_dirs = collect_xdg_subdirs("pixmaps", false);
	chain = g_ptr_array_new_with_free_func(g_free);
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	enqueue_theme_if_new(chain, seen, active);
	for (ti = 0; ti < chain->len; ++ti) {
		const char *tname = g_ptr_array_index(chain, ti);

		for (ri = 0; ri < icon_roots->len; ++ri) {
			const char *root = g_ptr_array_index(icon_roots, ri);
			char *tdir = g_build_filename(root, tname, NULL);

			if (g_file_test(tdir, G_FILE_TEST_IS_DIR))
				parse_theme_inherits(tdir, chain, seen);
			g_free(tdir);
		}
	}
	enqueue_theme_if_new(chain, seen, "hicolor");

	for (ti = 0; ti < chain->len; ++ti) {
		const char *tname = g_ptr_array_index(chain, ti);

		for (ri = 0; ri < icon_roots->len; ++ri) {
			const char *root = g_ptr_array_index(icon_roots, ri);
			char *tdir = g_build_filename(root, tname, NULL);

			if (g_file_test(tdir, G_FILE_TEST_IS_DIR)) {
				index_theme_from_ini(idx, tdir, (int)ti);
				walk_theme_subdirs(idx, tdir, "", (int)ti, 0);
			}
			g_free(tdir);
		}
	}

	for (ri = 0; ri < pix_dirs->len; ++ri) {
		const char *pdir = g_ptr_array_index(pix_dirs, ri);

		index_single_icon_dir(idx, pdir, "pixmaps", 20);
	}

	if (tinfo) {
		snprintf(tinfo->theme_name, sizeof(tinfo->theme_name),
			 "%s", active);
		tinfo->theme_dir_count = idx->dir_count;
		tinfo->indexed_icons = (int)g_hash_table_size(idx->by_name);
	}

	g_hash_table_destroy(seen);
	g_ptr_array_unref(chain);
	g_ptr_array_unref(pix_dirs);
	g_ptr_array_unref(icon_roots);
}

static void destroy_theme_index(struct theme_index *idx)
{
	g_clear_pointer(&idx->by_name, g_hash_table_destroy);
	g_clear_pointer(&idx->visited_dirs, g_hash_table_destroy);
}

static bool resolve_icon_via_index(const struct theme_index *idx,
				   const char *raw, char *out, size_t cap)
{
	const struct icon_cand *c;
	size_t slen = 0;

	if (!raw || raw[0] == '\0')
		return false;
	/* 若 .desktop Icon= 为绝对路径，直接核验该绝对路径文件 */
	if (raw[0] == '/') {
		if (!g_file_test(raw, G_FILE_TEST_IS_REGULAR))
			return false;
		snprintf(out, cap, "%s", raw);
		return true;
	}

	c = g_hash_table_lookup(idx->by_name, raw);
	if (!c && icon_ext_score(raw, &slen) > 0) {
		char *stem = g_strndup(raw, slen);

		c = g_hash_table_lookup(idx->by_name, stem);
		g_free(stem);
	}
	if (!c || !c->path)
		return false;
	snprintf(out, cap, "%s", c->path);
	return true;
}

int ms_icon_output_dir(char *buf, size_t cap)
{
	char *dir;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	dir = g_build_filename(g_get_user_data_dir(), "icons",
			       MS_APP_NAME, NULL);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	n = snprintf(buf, cap, "%s", dir);
	g_free(dir);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

static bool list_has_id(const struct ms_app_icon_list *list, const char *id)
{
	size_t i;

	for (i = 0; i < list->count; ++i) {
		if (strcmp(list->items[i].desktop_id, id) == 0)
			return true;
	}
	return false;
}

static int list_push(struct ms_app_icon_list *list,
		     const struct ms_app_icon_entry *item)
{
	if (list->count >= list->cap) {
		size_t ncap = list->cap ? list->cap * 2 : 32;
		struct ms_app_icon_entry *nb;

		nb = realloc(list->items, ncap * sizeof(*nb));
		if (!nb)
			return -ENOMEM;
		list->items = nb;
		list->cap = ncap;
	}
	list->items[list->count++] = *item;
	return 0;
}

static void scan_desktop_dir(const char *dir, const char *out_dir,
			     const struct theme_index *idx, GKeyFile *backups,
			     struct ms_app_icon_list *list)
{
	GDir *d = g_dir_open(dir, 0, NULL);
	const char *name;

	if (!d)
		return;
	while ((name = g_dir_read_name(d))) {
		char *full;
		GKeyFile *kf;
		char *type;
		char *app_name;
		char *icon_raw;
		struct ms_app_icon_entry e;
		char stem[MS_ICON_ID_MAX];
		char *dot;

		if (!g_str_has_suffix(name, ".desktop"))
			continue;
		if (list_has_id(list, name))
			continue;
		full = g_build_filename(dir, name, NULL);
		kf = g_key_file_new();
		if (!g_key_file_load_from_file(kf, full, G_KEY_FILE_NONE,
					       NULL)) {
			g_key_file_free(kf);
			g_free(full);
			continue;
		}
		type = g_key_file_get_string(kf, "Desktop Entry", "Type", NULL);
		if (!type || strcmp(type, "Application") != 0 ||
		    g_key_file_get_boolean(kf, "Desktop Entry",
					   "NoDisplay", NULL) ||
		    g_key_file_get_boolean(kf, "Desktop Entry",
					   "Hidden", NULL)) {
			g_free(type);
			g_key_file_free(kf);
			g_free(full);
			continue;
		}
		g_free(type);

		app_name = g_key_file_get_locale_string(kf, "Desktop Entry",
							"Name", NULL, NULL);
		icon_raw = g_key_file_get_string(kf, "Desktop Entry",
						 "Icon", NULL);
		memset(&e, 0, sizeof(e));
		snprintf(e.desktop_id, sizeof(e.desktop_id), "%s", name);
		snprintf(e.app_name, sizeof(e.app_name), "%s",
			 app_name ? app_name : name);
		snprintf(e.desktop_path, sizeof(e.desktop_path), "%s", full);
		if (icon_raw)
			snprintf(e.icon_raw, sizeof(e.icon_raw), "%s",
				 icon_raw);

		/* 按 .desktop 实际指向解析（绝对路径直查，名称查当前皮肤） */
		if (resolve_icon_via_index(idx, icon_raw, e.icon_path,
					   sizeof(e.icon_path))) {
			snprintf(e.orig_icon_path, sizeof(e.orig_icon_path),
				 "%s", e.icon_path);
			if (backups &&
			    g_key_file_has_key(backups, "orig", name, NULL)) {
				char *orig = g_key_file_get_string(
					backups, "orig", name, NULL);

				if (orig && orig[0] != '\0')
					resolve_icon_via_index(
						idx, orig, e.orig_icon_path,
						sizeof(e.orig_icon_path));
				g_free(orig);
				e.applied = true;
			}
			snprintf(stem, sizeof(stem), "%s", name);
			dot = strrchr(stem, '.');
			if (dot)
				*dot = '\0';
			{
				int pn = snprintf(e.out_path,
						  sizeof(e.out_path),
						  "%s/%s.png", out_dir, stem);

				if (pn > 0 && (size_t)pn < sizeof(e.out_path)) {
					e.generated = g_file_test(
						e.out_path,
						G_FILE_TEST_IS_REGULAR);
					list_push(list, &e);
				}
			}
		}
		g_free(app_name);
		g_free(icon_raw);
		g_key_file_free(kf);
		g_free(full);
	}
	g_dir_close(d);
}

static int cmp_entries(const void *a, const void *b)
{
	const struct ms_app_icon_entry *ea = a;
	const struct ms_app_icon_entry *eb = b;

	return g_ascii_strcasecmp(ea->app_name, eb->app_name);
}

static int backups_path(char *buf, size_t cap)
{
	char cfg_dir[MS_PATH_MAX];
	int ret = ms_config_dir(cfg_dir, sizeof(cfg_dir));

	if (ret != 0)
		return ret;
	if (snprintf(buf, cap, "%s/icon-backups.ini", cfg_dir) >= (int)cap)
		return -ENAMETOOLONG;
	return 0;
}

int ms_icon_scan_apps_ex(struct ms_app_icon_list *list,
			 struct ms_icon_theme_info *theme_out)
{
	char out_dir[MS_PATH_MAX];
	char bpath[MS_PATH_MAX];
	struct theme_index idx;
	GPtrArray *app_dirs;
	GKeyFile *backups;
	guint i;
	int ret;

	if (!list)
		return -EINVAL;
	ms_icon_list_destroy(list);
	ret = ms_icon_output_dir(out_dir, sizeof(out_dir));
	if (ret != 0)
		return ret;

	memset(&idx, 0, sizeof(idx));
	if (theme_out)
		memset(theme_out, 0, sizeof(*theme_out));
	build_active_theme_index(&idx, theme_out);
	app_dirs = ms_icon_collect_app_dirs();
	if (theme_out)
		theme_out->app_dir_count = (int)app_dirs->len;

	backups = g_key_file_new();
	if (backups_path(bpath, sizeof(bpath)) == 0)
		g_key_file_load_from_file(backups, bpath,
					  G_KEY_FILE_NONE, NULL);

	for (i = 0; i < app_dirs->len; ++i) {
		const char *adir = g_ptr_array_index(app_dirs, i);

		scan_desktop_dir(adir, out_dir, &idx, backups, list);
	}

	g_key_file_free(backups);
	g_ptr_array_unref(app_dirs);
	destroy_theme_index(&idx);

	if (list->count > 1)
		qsort(list->items, list->count, sizeof(*list->items),
		      cmp_entries);
	return 0;
}

int ms_icon_scan_apps(struct ms_app_icon_list *list)
{
	return ms_icon_scan_apps_ex(list, NULL);
}

/*
 * ms_icon_apply_desktop - 在用户目录覆写 .desktop 的 Icon 键并备份原始值
 *
 * 严格遵循 XDG 优先级：只写 ~/.local/share/applications/<id>，绝不触碰
 * /usr/share/applications；首次覆写前在 backups.ini 记录原始 Icon 键，
 * 以便 ms_icon_restore_desktop() 无损还原。
 */
int ms_icon_apply_desktop(struct ms_app_icon_entry *entry)
{
	char bpath[MS_PATH_MAX];
	char *dst_dir;
	char *dst_desktop;
	GKeyFile *kf;
	GKeyFile *bk;
	int ret = 0;

	if (!entry)
		return -EINVAL;
	if (!g_file_test(entry->out_path, G_FILE_TEST_IS_REGULAR))
		return -ENOENT;
	if (backups_path(bpath, sizeof(bpath)) != 0)
		return -EIO;

	kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, entry->desktop_path,
				       G_KEY_FILE_KEEP_COMMENTS |
				       G_KEY_FILE_KEEP_TRANSLATIONS, NULL)) {
		g_key_file_free(kf);
		return -EIO;
	}

	bk = g_key_file_new();
	g_key_file_load_from_file(bk, bpath, G_KEY_FILE_NONE, NULL);
	if (!g_key_file_has_key(bk, "orig", entry->desktop_id, NULL)) {
		g_key_file_set_string(bk, "orig", entry->desktop_id,
				      entry->icon_raw);
		g_key_file_save_to_file(bk, bpath, NULL);
	}
	g_key_file_free(bk);

	g_key_file_set_string(kf, "Desktop Entry", "Icon", entry->out_path);
	dst_dir = g_build_filename(g_get_user_data_dir(),
				   "applications", NULL);
	g_mkdir_with_parents(dst_dir, 0755);
	dst_desktop = g_build_filename(dst_dir, entry->desktop_id, NULL);
	if (!g_key_file_save_to_file(kf, dst_desktop, NULL))
		ret = -EIO;
	else
		entry->applied = true;

	g_free(dst_desktop);
	g_free(dst_dir);
	g_key_file_free(kf);
	return ret;
}

int ms_icon_restore_desktop(struct ms_app_icon_entry *entry)
{
	char bpath[MS_PATH_MAX];
	char *dst_desktop;
	GKeyFile *bk;
	GKeyFile *kf;
	char *orig;
	int ret = 0;

	if (!entry)
		return -EINVAL;
	if (backups_path(bpath, sizeof(bpath)) != 0)
		return -EIO;

	bk = g_key_file_new();
	if (!g_key_file_load_from_file(bk, bpath, G_KEY_FILE_NONE, NULL)) {
		g_key_file_free(bk);
		return -ENOENT;
	}
	orig = g_key_file_get_string(bk, "orig", entry->desktop_id, NULL);
	if (!orig) {
		g_key_file_free(bk);
		return -ENOENT;
	}

	dst_desktop = g_build_filename(g_get_user_data_dir(), "applications",
				       entry->desktop_id, NULL);
	kf = g_key_file_new();
	if (g_key_file_load_from_file(kf, dst_desktop,
				      G_KEY_FILE_KEEP_COMMENTS |
				      G_KEY_FILE_KEEP_TRANSLATIONS, NULL)) {
		g_key_file_set_string(kf, "Desktop Entry", "Icon", orig);
		if (!g_key_file_save_to_file(kf, dst_desktop, NULL))
			ret = -EIO;
	}
	g_key_file_free(kf);
	g_free(dst_desktop);

	if (ret == 0) {
		g_key_file_remove_key(bk, "orig", entry->desktop_id, NULL);
		g_key_file_save_to_file(bk, bpath, NULL);
		entry->applied = false;
	}
	g_free(orig);
	g_key_file_free(bk);
	return ret;
}

bool ms_icon_verify_compliant(const char *path, int target_size,
			      struct ms_icon_analysis *info_out)
{
	struct ms_icon_analysis tmp;
	int w = 0;
	int h = 0;

	if (!path || path[0] == '\0' || is_svg_path(path))
		return false;
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return false;
	if (target_size <= 0)
		target_size = MS_ICON_DEFAULT_SIZE;
	if (!ms_png_probe_size(path, &w, &h) &&
	    !gdk_pixbuf_get_file_info(path, &w, &h))
		return false;
	if (w != target_size || h != target_size)
		return false;
	if (ms_icon_analyze(path, &tmp) != 0)
		return false;
	if (tmp.shape != MS_ICON_SHAPE_CIRCLE)
		return false;
	if (info_out)
		*info_out = tmp;
	return true;
}

bool ms_icon_is_cached(const struct ms_app_icon_entry *entry, int target_size)
{
	char want_src[64];
	char got_stamp[128];
	struct ms_rgb zero = { 0, 0, 0 };

	if (!entry || entry->out_path[0] == '\0' || entry->icon_path[0] == '\0')
		return false;
	if (target_size <= 0)
		target_size = MS_ICON_DEFAULT_SIZE;
	if (!compute_icon_stamp(entry->icon_path, MS_ICON_MODE_SCALE_ONLY,
				MS_ICON_STYLE_COLOR, zero, zero, target_size,
				want_src, sizeof(want_src), NULL, 0))
		return false;
	if (!read_png_ms_stamp(entry->out_path, got_stamp, sizeof(got_stamp)))
		return false;
	if (strncmp(got_stamp, want_src, strlen(want_src)) != 0)
		return false;
	return ms_icon_verify_compliant(entry->out_path, target_size, NULL);
}

static void mirror_compliant_file(const char *src, const char *dst)
{
	struct stat ss;
	struct stat ds;
	char stamp[128];
	char *data = NULL;
	gsize len = 0;

	if (strcmp(src, dst) == 0)
		return;
	/* 若目标图带我方单色/重绘指纹，切回原色模式时强制还原原图 */
	if (stat(src, &ss) == 0 && stat(dst, &ds) == 0 &&
	    ss.st_size == ds.st_size && ss.st_mtime <= ds.st_mtime &&
	    !read_png_ms_stamp(dst, stamp, sizeof(stamp)))
		return;
	if (g_file_get_contents(src, &data, &len, NULL)) {
		g_file_set_contents(dst, data, (gssize)len, NULL);
		g_free(data);
	}
}

/*
 * ms_icon_auto_process_entry - 按三段合规流水线自动跳过、复用或重绘单应用图标
 *
 * 避免后台守护重复空转与死循环的关键设计：
 *   - 始终优先从原始未改写图标 (orig_icon_path) 采样，确保切换壁纸配色或在
 *     「原色圆形 <-> Material 单色」间切换时绝不会对已单色化成品二次劣化；
 *   - 原色圆形模式下源图标已是标准圆+目标尺寸时直接镜像放行；
 *   - 输出 PNG 的 tEXt 强指纹（路径+mtime+尺寸+风格+底盘/前景色）匹配即复用；
 *   - 原色模式初次转换未通过终检时自动降级 PLATE_LOGO 重绘并保留原指纹。
 */
int ms_icon_auto_process_entry(struct ms_app_icon_entry *entry,
			       const struct ms_config *cfg,
			       const struct ms_palette *pal,
			       bool force)
{
	struct ms_rgb plate;
	struct ms_rgb ink = { 0, 0, 0 };
	char want_full[96] = "";
	char got_stamp[128] = "";
	const char *src;
	bool is_self_out;
	bool is_mono;
	int sz;
	int ret;

	if (!entry || !cfg || !pal)
		return -EINVAL;
	sz = cfg->icon_out_size > 0 ? cfg->icon_out_size : MS_ICON_DEFAULT_SIZE;
	is_self_out = strcmp(entry->icon_path, entry->out_path) == 0;
	is_mono = cfg->icon_style == MS_ICON_STYLE_MATERIAL;
	src = ((is_self_out || force) && entry->orig_icon_path[0] != '\0' &&
	       g_file_test(entry->orig_icon_path, G_FILE_TEST_IS_REGULAR)) ?
	      entry->orig_icon_path : entry->icon_path;

	/* 规则 1：仅原色模式，源图标已是「圆形底盘+目标尺寸」直接放行 */
	if (!force && !is_mono &&
	    ms_icon_verify_compliant(src, sz, &entry->info)) {
		entry->mode = MS_ICON_MODE_SCALE_ONLY;
		entry->analyzed = true;
		entry->compliant = true;
		entry->generated = true;
		entry->check_state = MS_ICON_CHK_PASSED_SRC;
		mirror_compliant_file(src, entry->out_path);
		return 0;
	}

	/* 先分析原始源图标并计算含风格、模式与目标配色的强校验指纹 */
	ret = ms_icon_analyze(src, &entry->info);
	if (ret != 0) {
		entry->check_state = MS_ICON_CHK_FAILED;
		return ret;
	}
	entry->mode = entry->info.recommended;
	entry->analyzed = true;
	if (is_mono)
		ms_icon_pick_monochrome_colors(pal, &plate, &ink);
	else
		plate = ms_icon_pick_plate(&entry->info, entry->mode, cfg, pal);
	compute_icon_stamp(src, entry->mode, cfg->icon_style, plate, ink, sz,
			   NULL, 0, want_full, sizeof(want_full));

	/* 规则 2：成品必须与当前源/风格/配色指纹精确一致且通过圆形终检才放行 */
	if (!force && want_full[0] != '\0' &&
	    read_png_ms_stamp(entry->out_path, got_stamp, sizeof(got_stamp)) &&
	    strcmp(got_stamp, want_full) == 0 &&
	    ms_icon_verify_compliant(entry->out_path, sz, NULL)) {
		entry->compliant = true;
		entry->generated = true;
		entry->check_state = MS_ICON_CHK_PASSED_OUT;
		return 0;
	}

	/* 规则 3：按选定风格（原色 4x SSAA 或 Material 单色）渲染落盘 */
	if (is_mono) {
		ret = render_material_monochrome_circle(
			src, entry->out_path, plate, ink, sz, want_full);
	} else {
		ret = icon_process_stamped(src, entry->out_path, entry->mode,
					   plate, sz, want_full);
	}
	if (ret != 0) {
		entry->check_state = MS_ICON_CHK_FAILED;
		return ret;
	}

	/* 原色模式防死循环回退：非标准圆盘时降级圆盘+Logo 重绘并保留原指纹 */
	if (!is_mono && !ms_icon_verify_compliant(entry->out_path, sz, NULL) &&
	    entry->mode != MS_ICON_MODE_PLATE_LOGO) {
		entry->mode = MS_ICON_MODE_PLATE_LOGO;
		plate = ms_icon_pick_plate(&entry->info, entry->mode, cfg, pal);
		ret = icon_process_stamped(src, entry->out_path, entry->mode,
					   plate, sz, want_full);
	}

	if (ret == 0 && ms_icon_verify_compliant(entry->out_path, sz, NULL)) {
		entry->compliant = true;
		entry->generated = true;
		entry->check_state = MS_ICON_CHK_GENERATED;
		return 0;
	}
	entry->check_state = MS_ICON_CHK_FAILED;
	return ret != 0 ? ret : -EIO;
}

int ms_icon_batch_apply_all(struct ms_app_icon_list *list, int *applied_out)
{
	size_t i;
	int cnt = 0;

	if (!list)
		return -EINVAL;
	for (i = 0; i < list->count; ++i) {
		struct ms_app_icon_entry *e = &list->items[i];

		if (!e->generated || e->applied)
			continue;
		if (ms_icon_apply_desktop(e) == 0)
			++cnt;
	}
	if (applied_out)
		*applied_out = cnt;
	return 0;
}

int ms_icon_batch_restore_all(struct ms_app_icon_list *list, int *restored_out)
{
	size_t i;
	int cnt = 0;

	if (!list)
		return -EINVAL;
	for (i = 0; i < list->count; ++i) {
		struct ms_app_icon_entry *e = &list->items[i];

		if (!e->applied)
			continue;
		if (ms_icon_restore_desktop(e) == 0)
			++cnt;
	}
	if (restored_out)
		*restored_out = cnt;
	return 0;
}
