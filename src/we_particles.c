/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * we_particles.c - Wallpaper Engine 粒子物理模拟与 3D 精灵批渲染引擎
 *
 * 物理模型（对齐官方 WE 着色器与 vivid/wallpaper-scene-renderer 规范）：
 *   - 支持 boxrandom / sphererandom 发射器（含瞬发/周期/音频门控与预热模拟）。
 *   - 实现 HashNoise1D 湍流初速度、解析 3D Perlin CurlNoise 涡旋与控制点引力、
 *     阻力/重力积分、生命周期透明度/尺寸/颜色渐变与正弦振荡算子。
 *   - 渲染器支持完整 3D 欧拉切向量 (Rz*Rx*Ry)、spritetrail 速度拖尾、精灵图集帧
 *     混合 (SPRITESHEETBLEND) 与透视标志 (flags & 4)；VBO 按活跃顶点流式上传。
 */
#include <glib.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shell_ipc.h"
#include "we_particles.h"

#define WE_PART_MAX_CHILDREN	8
#define WE_PART_MAX_EMITTERS	4
#define WE_PART_MAX_INITS	16
#define WE_PART_MAX_OPS		16
#define WE_PART_PI		3.14159265358979323846f
#define WE_PART_TWO_PI		6.28318530717958647692f

/* 粒子系统全局标志位（与 Wallpaper Engine flags 定义一致） */
#define WE_PFLAG_WORLDSPACE	1U
#define WE_PFLAG_NO_FRAME_BLEND	2U
#define WE_PFLAG_PERSPECTIVE	4U

/* 控制点标志位 */
#define WE_CPFLAG_LINK_MOUSE	1U
#define WE_CPFLAG_WORLDSPACE	2U

/* 发射器定时标志位 */
#define WE_EMFLAG_ONE_PER_FRAME	2U
#define WE_EMFLAG_PERIODIC	4U

enum we_part_blend {
	WE_PBLEND_TRANSLUCENT	= 0,
	WE_PBLEND_ADDITIVE	= 1,
	WE_PBLEND_NORMAL	= 2,
};

enum we_part_rend {
	WE_PREND_SPRITE		= 0,
	WE_PREND_SPRITETRAIL	= 1,
	WE_PREND_UNSUPPORTED	= 2,
};

enum we_init_kind {
	WE_INIT_LIFETIME	= 0,
	WE_INIT_SIZE,
	WE_INIT_ALPHA,
	WE_INIT_VELOCITY,
	WE_INIT_COLOR,
	WE_INIT_ROTATION,
	WE_INIT_ANGVEL,
	WE_INIT_TURB_VEL,
	WE_INIT_POS_OFFSET,
};

enum we_op_kind {
	WE_OP_MOVEMENT		= 0,
	WE_OP_ANG_MOVEMENT,
	WE_OP_ALPHA_FADE,
	WE_OP_ALPHA_CHANGE,
	WE_OP_SIZE_CHANGE,
	WE_OP_COLOR_CHANGE,
	WE_OP_OSC_ALPHA,
	WE_OP_OSC_SIZE,
	WE_OP_OSC_POS,
	WE_OP_TURBULENCE,
	WE_OP_CP_ATTRACT,
};

struct we_part_cp {
	float		offset[3];
	uint32_t	flags;
};

struct we_part_emit_cfg {
	bool		is_sphere;
	bool		audio_gated;
	uint32_t	flags;
	int		cp_idx;
	float		rate;
	float		dist_min[3];
	float		dist_max[3];
	float		origin[3];
	float		dirs[3];
	int		sign[3];
	float		speed_min;
	float		speed_max;
	uint32_t	instantaneous;
	float		duration;
	float		delay;
	float		min_per_dur;
	float		max_per_dur;
	float		min_per_dly;
	float		max_per_dly;
	uint32_t	max_per_period;

	/* 运行时定时状态 */
	float		credit;
	float		delay_rem;
	float		dur_rem;
	float		per_timer;
	uint32_t	inst_rem;
	uint32_t	emitted_period;
	bool		dur_limited;
	bool		inactive;
};

struct we_part_init_cfg {
	enum we_init_kind	kind;
	bool			audio_gated;
	float			s_min;
	float			s_max;
	float			exponent;
	float			v_min[3];
	float			v_max[3];
	float			scale;
	float			timescale;
	float			offset;
	float			phase_min;
	float			phase_max;
	float			forward[3];
	float			right[3];
};

struct we_part_op_cfg {
	enum we_op_kind	kind;
	bool		audio_gated;
	float		drag;
	float		vec[3];
	float		t0;
	float		t1;
	float		v0;
	float		v1;
	float		vc0[3];
	float		vc1[3];
	float		freq_min;
	float		freq_max;
	float		scale_min;
	float		scale_max;
	float		phase_min;
	float		phase_max;
	float		mask[3];
	float		timescale;
	float		noise_scale;
	float		speed_min;
	float		speed_max;
	int		cp_idx;
	float		cp_scale;
	float		cp_thresh;
	float		cp_del_thresh;
	uint32_t	cp_flags;
};

/*
 * 单颗粒子运行时状态：
 *   - init_size/init_alpha/init_col 保留出生基准值，供随生命周期变化的乘算算子
 *     （alpha/size/color change 与正弦振荡）在不累积漂移的前提下重复求值。
 *   - spawn_unit 与 spawn_seq 出生时固定，供随机静态精灵帧与确定性噪声复用。
 *   - col_lo/col_hi/col_ref_hsv 记录材质覆写色相偏移，避免与算子调色冲突。
 */
struct we_particle {
	float		pos[3];
	float		vel[3];
	float		rot[3];
	float		ang_vel[3];
	float		size;
	float		init_size;
	float		age;
	float		life;
	float		alpha;
	float		init_alpha;
	float		col[3];
	float		init_col[3];
	float		spawn_unit;
	uint64_t	spawn_seq;
	bool		has_authored_col;
	float		col_lo[3];
	float		col_hi[3];
	float		col_ref_hsv[3];
	float		col_t;
	bool		alive;
};

struct ms_we_emitter {
	struct we_particle		*pool;
	size_t				max_cnt;
	uint64_t			next_seq;
	float				sim_time;
	uint32_t			flags;
	bool				random_frame;
	bool				no_frame_blend;
	bool				is_persp;
	float				seq_mult;

	enum we_part_rend		rend_kind;
	float				trail_len;
	float				trail_min;
	float				trail_max;

	struct we_part_cp		cps[MS_WE_PARTICLE_MAX_CPS];
	struct we_part_emit_cfg		emits[WE_PART_MAX_EMITTERS];
	size_t				emit_cnt;
	struct we_part_init_cfg		inits[WE_PART_MAX_INITS];
	size_t				init_cnt;
	struct we_part_op_cfg		ops[WE_PART_MAX_OPS];
	size_t				op_cnt;

	enum we_part_blend		blend;
	enum ms_we_tex_fmt		tex_fmt;
	float				overbright;
	GLuint				tex_id;
	uint32_t			tex_w;
	uint32_t			tex_h;
	uint32_t			img_w;
	uint32_t			img_h;
	struct ms_we_sprite_frame	*frames;
	uint32_t			frame_cnt;
	float				tex_ratio;
	float				total_anim_t;
	bool				gl_uploaded;
	struct ms_we_tex		pending_tex;
	bool				has_pending_tex;
	struct ms_we_particle_ov	ov;

	struct ms_we_emitter		*children[WE_PART_MAX_CHILDREN];
	size_t				child_cnt;
};

/*
 * 每个粒子顶点：
 *   pos(3) + uv01(4: 当前帧 xy 与下一帧 zw) + color(4) + blend(1) = 12 floats
 */
struct part_vert {
	float	x;
	float	y;
	float	z;
	float	u0;
	float	v0;
	float	u1;
	float	v1;
	float	r;
	float	g;
	float	b;
	float	a;
	float	blend;
};

static const char part_vert_src[] =
	"#version 330 core\n"
	"layout(location = 0) in vec3 a_pos;\n"
	"layout(location = 1) in vec4 a_uv;\n"
	"layout(location = 2) in vec4 a_col;\n"
	"layout(location = 3) in float a_blend;\n"
	"uniform mat4 u_mvp;\n"
	"out vec4 v_uv;\n"
	"out vec4 v_col;\n"
	"out float v_blend;\n"
	"void main() {\n"
	"  v_uv = a_uv;\n"
	"  v_col = a_col;\n"
	"  v_blend = a_blend;\n"
	"  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
	"}\n";

static const char part_frag_src[] =
	"#version 330 core\n"
	"in vec4 v_uv;\n"
	"in vec4 v_col;\n"
	"in float v_blend;\n"
	"out vec4 frag_color;\n"
	"uniform sampler2D u_tex;\n"
	"uniform int u_tex_fmt;\n"
	"uniform float u_overbright;\n"
	"vec4 conv_fmt(vec4 s) {\n"
	"  if (u_tex_fmt == 8) return vec4(s.rrr, s.g);\n"
	"  if (u_tex_fmt == 9) return vec4(1.0, 1.0, 1.0, s.r);\n"
	"  return s;\n"
	"}\n"
	"void main() {\n"
	"  vec4 t = conv_fmt(texture(u_tex, v_uv.xy));\n"
	"  if (v_blend > 0.001) {\n"
	"    vec4 t1 = conv_fmt(texture(u_tex, v_uv.zw));\n"
	"    t = mix(t, t1, v_blend);\n"
	"  }\n"
	"  vec4 c = t * v_col;\n"
	"  c.rgb *= u_overbright;\n"
	"  frag_color = c;\n"
	"}\n";

/* ---------- 噪声、随机与颜色空间辅助（对齐 WE / vivid） ---------- */

static const uint8_t perlin_perm[512] = {
	151, 160, 137, 91,  90,  15,  131, 13,  201, 95,  96,  53,  194, 233,
	7,   225, 140, 36,  103, 30,  69,  142, 8,   99,  37,  240, 21,  10,
	23,  190, 6,   148, 247, 120, 234, 75,  0,   26,  197, 62,  94,  252,
	219, 203, 117, 35,  11,  32,  57,  177, 33,  88,  237, 149, 56,  87,
	174, 20,  125, 136, 171, 168, 68,  175, 74,  165, 71,  134, 139, 48,
	27,  166, 77,  146, 158, 231, 83,  111, 229, 122, 60,  211, 133, 230,
	220, 105, 92,  41,  55,  46,  245, 40,  244, 102, 143, 54,  65,  25,
	63,  161, 1,   216, 80,  73,  209, 76,  132, 187, 208, 89,  18,  169,
	200, 196, 135, 130, 116, 188, 159, 86,  164, 100, 109, 198, 173, 186,
	3,   64,  52,  217, 226, 250, 124, 123, 5,   202, 38,  147, 118, 126,
	255, 82,  85,  212, 207, 206, 59,  227, 47,  16,  58,  17,  182, 189,
	28,  42,  223, 183, 170, 213, 119, 248, 152, 2,   44,  154, 163, 70,
	221, 153, 101, 155, 167, 43,  172, 9,   129, 22,  39,  253, 19,  98,
	108, 110, 79,  113, 224, 232, 178, 185, 112, 104, 218, 246, 97,  228,
	251, 34,  242, 193, 238, 210, 144, 12,  191, 179, 162, 241, 81,  51,
	145, 235, 249, 14,  239, 107, 49,  192, 214, 31,  181, 199, 106, 157,
	184, 84,  204, 176, 115, 121, 50,  45,  127, 4,   150, 254, 138, 236,
	205, 93,  222, 114, 67,  29,  24,  72,  243, 141, 128, 195, 78,  66,
	215, 61,  156, 180,
	151, 160, 137, 91,  90,  15,  131, 13,  201, 95,  96,  53,  194, 233,
	7,   225, 140, 36,  103, 30,  69,  142, 8,   99,  37,  240, 21,  10,
	23,  190, 6,   148, 247, 120, 234, 75,  0,   26,  197, 62,  94,  252,
	219, 203, 117, 35,  11,  32,  57,  177, 33,  88,  237, 149, 56,  87,
	174, 20,  125, 136, 171, 168, 68,  175, 74,  165, 71,  134, 139, 48,
	27,  166, 77,  146, 158, 231, 83,  111, 229, 122, 60,  211, 133, 230,
	220, 105, 92,  41,  55,  46,  245, 40,  244, 102, 143, 54,  65,  25,
	63,  161, 1,   216, 80,  73,  209, 76,  132, 187, 208, 89,  18,  169,
	200, 196, 135, 130, 116, 188, 159, 86,  164, 100, 109, 198, 173, 186,
	3,   64,  52,  217, 226, 250, 124, 123, 5,   202, 38,  147, 118, 126,
	255, 82,  85,  212, 207, 206, 59,  227, 47,  16,  58,  17,  182, 189,
	28,  42,  223, 183, 170, 213, 119, 248, 152, 2,   44,  154, 163, 70,
	221, 153, 101, 155, 167, 43,  172, 9,   129, 22,  39,  253, 19,  98,
	108, 110, 79,  113, 224, 232, 178, 185, 112, 104, 218, 246, 97,  228,
	251, 34,  242, 193, 238, 210, 144, 12,  191, 179, 162, 241, 81,  51,
	145, 235, 249, 14,  239, 107, 49,  192, 214, 31,  181, 199, 106, 157,
	184, 84,  204, 176, 115, 121, 50,  45,  127, 4,   150, 254, 138, 236,
	205, 93,  222, 114, 67,  29,  24,  72,  243, 141, 128, 195, 78,  66,
	215, 61,  156, 180
};

static const float perlin_grad_tab[16][3] = {
	{  1,  1,  0 }, { -1,  1,  0 }, {  1, -1,  0 }, { -1, -1,  0 },
	{  1,  0,  1 }, { -1,  0,  1 }, {  1,  0, -1 }, { -1,  0, -1 },
	{  0,  1,  1 }, {  0, -1,  1 }, {  0,  1, -1 }, {  0, -1, -1 },
	{  1,  1,  0 }, {  0, -1,  1 }, { -1,  1,  0 }, {  0, -1, -1 },
};

static float lerpf(float t, float a, float b)
{
	return a + t * (b - a);
}

static float clampf_val(float v, float lo, float hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static float rand01(void)
{
	return (float)g_random_double();
}

static float sample_ranged_rand(float lo, float hi, float exponent)
{
	float t = rand01();

	if (exponent != 1.0f && isfinite(exponent))
		t = powf(t, exponent);
	return lo + (hi - lo) * t;
}

static float rand_normal(float sigma)
{
	float u1;
	float u2;

	if (sigma <= 0.0f)
		return 0.0f;
	u1 = rand01();
	if (u1 < 1e-7f)
		u1 = 1e-7f;
	u2 = rand01();
	return sigma * sqrtf(-2.0f * logf(u1)) * cosf(WE_PART_TWO_PI * u2);
}

static float stable_seq_rand01(uint64_t seq)
{
	uint64_t v = seq + 0x9e3779b97f4a7c15ULL;

	v = (v ^ (v >> 30)) * 0xbf58476d1ce4e5b9ULL;
	v = (v ^ (v >> 27)) * 0x94d049bb133111ebULL;
	v ^= v >> 31;
	return (float)(v >> 40) * (1.0f / 16777216.0f);
}

static float hash_noise_1d(float x)
{
	int lat = (int)floorf(x);
	float t = x - (float)lat;
	float tm1 = t - 1.0f;
	uint8_t h0 = perlin_perm[(uint8_t)lat];
	uint8_t h1 = perlin_perm[(uint8_t)((uint8_t)lat + 1U)];
	float g0 = (float)(h0 & 7U) + 1.0f;
	float g1 = (float)(h1 & 7U) + 1.0f;
	float w0 = 1.0f - t * t;
	float w1 = 1.0f - tm1 * tm1;

	if (h0 & 8U)
		g0 = -g0;
	if (h1 & 8U)
		g1 = -g1;
	w0 *= w0;
	w1 *= w1;
	return (g1 * tm1 * w1 * w1 + g0 * t * w0 * w0) * 0.395f;
}

static float trilerpf(float u, float v, float w,
		      float c000, float c100, float c010, float c110,
		      float c001, float c101, float c011, float c111)
{
	float a = lerpf(v, lerpf(u, c000, c100), lerpf(u, c010, c110));
	float b = lerpf(v, lerpf(u, c001, c101), lerpf(u, c011, c111));

	return lerpf(w, a, b);
}

static void perlin_grad3(float x, float y, float z, float out[3])
{
	int xi = (int)floorf(x) & 255;
	int yi = (int)floorf(y) & 255;
	int zi = (int)floorf(z) & 255;
	float fx = x - floorf(x);
	float fy = y - floorf(y);
	float fz = z - floorf(z);
	float u = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
	float v = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
	float w = fz * fz * fz * (fz * (fz * 6.0f - 15.0f) + 10.0f);
	float du = 30.0f * fx * fx * (fx - 1.0f) * (fx - 1.0f);
	float dv = 30.0f * fy * fy * (fy - 1.0f) * (fy - 1.0f);
	float dw = 30.0f * fz * fz * (fz - 1.0f) * (fz - 1.0f);
	int ia = perlin_perm[xi] + yi;
	int ib = perlin_perm[xi + 1] + yi;
	int aa = perlin_perm[ia] + zi;
	int ab = perlin_perm[ia + 1] + zi;
	int ba = perlin_perm[ib] + zi;
	int bb = perlin_perm[ib + 1] + zi;
	const float *g000 = perlin_grad_tab[perlin_perm[aa] & 15];
	const float *g100 = perlin_grad_tab[perlin_perm[ba] & 15];
	const float *g010 = perlin_grad_tab[perlin_perm[ab] & 15];
	const float *g110 = perlin_grad_tab[perlin_perm[bb] & 15];
	const float *g001 = perlin_grad_tab[perlin_perm[aa + 1] & 15];
	const float *g101 = perlin_grad_tab[perlin_perm[ba + 1] & 15];
	const float *g011 = perlin_grad_tab[perlin_perm[ab + 1] & 15];
	const float *g111 = perlin_grad_tab[perlin_perm[bb + 1] & 15];
	float d000 = g000[0] * fx + g000[1] * fy + g000[2] * fz;
	float d100 = g100[0] * (fx - 1.0f) + g100[1] * fy + g100[2] * fz;
	float d010 = g010[0] * fx + g010[1] * (fy - 1.0f) + g010[2] * fz;
	float d110 = g110[0] * (fx - 1.0f) + g110[1] * (fy - 1.0f) +
		     g110[2] * fz;
	float d001 = g001[0] * fx + g001[1] * fy + g001[2] * (fz - 1.0f);
	float d101 = g101[0] * (fx - 1.0f) + g101[1] * fy +
		     g101[2] * (fz - 1.0f);
	float d011 = g011[0] * fx + g011[1] * (fy - 1.0f) +
		     g011[2] * (fz - 1.0f);
	float d111 = g111[0] * (fx - 1.0f) + g111[1] * (fy - 1.0f) +
		     g111[2] * (fz - 1.0f);
	float gx = trilerpf(u, v, w, g000[0], g100[0], g010[0], g110[0],
			    g001[0], g101[0], g011[0], g111[0]);
	float gy = trilerpf(u, v, w, g000[1], g100[1], g010[1], g110[1],
			    g001[1], g101[1], g011[1], g111[1]);
	float gz = trilerpf(u, v, w, g000[2], g100[2], g010[2], g110[2],
			    g001[2], g101[2], g011[2], g111[2]);
	float x00 = lerpf(u, d000, d100);
	float x10 = lerpf(u, d010, d110);
	float x01 = lerpf(u, d001, d101);
	float x11 = lerpf(u, d011, d111);
	float dndu = lerpf(w, lerpf(v, d100 - d000, d110 - d010),
			   lerpf(v, d101 - d001, d111 - d011));
	float dndv = lerpf(w, x10 - x00, x11 - x01);
	float dndw = lerpf(v, x01, x11) - lerpf(v, x00, x10);

	out[0] = gx + du * dndu;
	out[1] = gy + dv * dndv;
	out[2] = gz + dw * dndw;
}

static void curl_noise3(float px, float py, float pz, float out[3])
{
	float gx[3];
	float gy[3];
	float gz[3];

	perlin_grad3(px, py, pz, gx);
	perlin_grad3(px + 89.2f, py + 33.1f, pz + 57.3f, gy);
	perlin_grad3(px + 100.3f, py + 120.1f, pz + 142.2f, gz);
	out[0] = gz[1] - gy[2];
	out[1] = gx[2] - gz[0];
	out[2] = gy[0] - gx[1];
}

static void rgb_to_hsv(const float rgb[3], float hsv[3])
{
	float hi = rgb[0] > rgb[1] ? rgb[0] : rgb[1];
	float lo = rgb[0] < rgb[1] ? rgb[0] : rgb[1];
	float delta;

	if (rgb[2] > hi)
		hi = rgb[2];
	if (rgb[2] < lo)
		lo = rgb[2];
	delta = hi - lo;
	hsv[0] = 0.0f;
	hsv[1] = 0.0f;
	hsv[2] = hi;
	if (delta < 1e-5f || hi <= 0.0f)
		return;
	hsv[1] = delta / hi;
	if (rgb[0] >= hi)
		hsv[0] = (rgb[1] - rgb[2]) / delta;
	else if (rgb[1] >= hi)
		hsv[0] = (rgb[2] - rgb[0]) / delta + 2.0f;
	else
		hsv[0] = (rgb[0] - rgb[1]) / delta + 4.0f;
	hsv[0] /= 6.0f;
	if (hsv[0] < 0.0f)
		hsv[0] += 1.0f;
}

static void hsv_to_rgb(const float hsv[3], float rgb[3])
{
	float hs = hsv[0] * 6.0f;
	float c = hsv[2] * hsv[1];
	float x = c * (1.0f - fabsf(fmodf(hs, 2.0f) - 1.0f));
	float m = hsv[2] - c;

	if (hs < 1.0f) {
		rgb[0] = c;
		rgb[1] = x;
		rgb[2] = 0.0f;
	} else if (hs < 2.0f) {
		rgb[0] = x;
		rgb[1] = c;
		rgb[2] = 0.0f;
	} else if (hs < 3.0f) {
		rgb[0] = 0.0f;
		rgb[1] = c;
		rgb[2] = x;
	} else if (hs < 4.0f) {
		rgb[0] = 0.0f;
		rgb[1] = x;
		rgb[2] = c;
	} else if (hs < 5.0f) {
		rgb[0] = x;
		rgb[1] = 0.0f;
		rgb[2] = c;
	} else {
		rgb[0] = c;
		rgb[1] = 0.0f;
		rgb[2] = x;
	}
	rgb[0] += m;
	rgb[1] += m;
	rgb[2] += m;
}

static void shift_authored_color(const float src[3], const float dhsv[3],
				 float out[3])
{
	float hsv[3];

	rgb_to_hsv(src, hsv);
	hsv[0] += dhsv[0];
	hsv[0] -= floorf(hsv[0]);
	hsv[1] = clampf_val(hsv[1] + dhsv[1], 0.0f, 1.0f);
	hsv[2] = clampf_val(hsv[2] + dhsv[2], 0.0f, 1.0f);
	hsv_to_rgb(hsv, out);
}

static void apply_color_override(struct we_particle *p, const float ov_col[3])
{
	float ov_hsv[3];
	float dhsv[3];
	float lo[3];
	float hi[3];
	int k;

	if (!p->has_authored_col) {
		for (k = 0; k < 3; ++k) {
			p->init_col[k] = ov_col[k];
			p->col[k] = ov_col[k];
		}
		return;
	}
	rgb_to_hsv(ov_col, ov_hsv);
	for (k = 0; k < 3; ++k)
		dhsv[k] = ov_hsv[k] - p->col_ref_hsv[k];
	shift_authored_color(p->col_lo, dhsv, lo);
	shift_authored_color(p->col_hi, dhsv, hi);
	for (k = 0; k < 3; ++k) {
		p->init_col[k] = lerpf(p->col_t, lo[k], hi[k]);
		p->col[k] = p->init_col[k];
	}
}

static float fade_value_change(float life_pos, float t0, float t1,
			       float v0, float v1)
{
	if (life_pos <= t0)
		return v0;
	if (life_pos >= t1 || t1 <= t0)
		return v1;
	return v0 + ((life_pos - t0) / (t1 - t0)) * (v1 - v0);
}

/* ---------- JSON 解析辅助 ---------- */

static JsonNode *unwrap_val_node(JsonObject *obj, const char *key)
{
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, key))
		return NULL;
	n = json_object_get_member(obj, key);
	if (!n || JSON_NODE_HOLDS_NULL(n))
		return NULL;
	if (JSON_NODE_HOLDS_OBJECT(n)) {
		JsonObject *o = json_node_get_object(n);

		if (!o || !json_object_has_member(o, "value"))
			return NULL;
		n = json_object_get_member(o, "value");
	}
	if (!n || !JSON_NODE_HOLDS_VALUE(n))
		return NULL;
	return n;
}

static const char *get_str_member(JsonObject *obj, const char *key,
				  const char *def)
{
	JsonNode *n = unwrap_val_node(obj, key);
	const char *s;

	if (!n || json_node_get_value_type(n) != G_TYPE_STRING)
		return def;
	s = json_node_get_string(n);
	return s ? s : def;
}

static JsonArray *get_arr_member(JsonObject *obj, const char *key)
{
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, key))
		return NULL;
	n = json_object_get_member(obj, key);
	return (n && JSON_NODE_HOLDS_ARRAY(n)) ?
	       json_node_get_array(n) : NULL;
}

static JsonObject *get_arr_obj(JsonArray *arr, guint idx)
{
	JsonNode *n;

	if (!arr || idx >= json_array_get_length(arr))
		return NULL;
	n = json_array_get_element(arr, idx);
	return (n && JSON_NODE_HOLDS_OBJECT(n)) ?
	       json_node_get_object(n) : NULL;
}

static const char *get_arr_str(JsonArray *arr, guint idx)
{
	JsonNode *n;

	if (!arr || idx >= json_array_get_length(arr))
		return NULL;
	n = json_array_get_element(arr, idx);
	if (!n || !JSON_NODE_HOLDS_VALUE(n) ||
	    json_node_get_value_type(n) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(n);
}

static bool parse_vec3_member(JsonObject *obj, const char *key, float out[3])
{
	JsonNode *n = unwrap_val_node(obj, key);
	GType t;

	if (!n)
		return false;
	t = json_node_get_value_type(n);
	if (t == G_TYPE_STRING) {
		const char *s = json_node_get_string(n);

		if (s)
			return ms_parse_ascii_floats(s, out, 3) >= 1;
		return false;
	}
	if (t == G_TYPE_DOUBLE || t == G_TYPE_INT64) {
		float v = (float)json_node_get_double(n);

		out[0] = v;
		out[1] = v;
		out[2] = v;
		return true;
	}
	return false;
}

static void parse_ivec3_member(JsonObject *obj, const char *key, int out[3])
{
	float f[3] = { 0.0f, 0.0f, 0.0f };
	int k;

	if (!parse_vec3_member(obj, key, f))
		return;
	for (k = 0; k < 3; ++k)
		out[k] = f[k] > 0.5f ? 1 : (f[k] < -0.5f ? -1 : 0);
}

static float get_num_member(JsonObject *obj, const char *key, float def)
{
	JsonNode *n = unwrap_val_node(obj, key);
	GType t;

	if (!n)
		return def;
	t = json_node_get_value_type(n);
	if (t == G_TYPE_STRING) {
		const char *s = json_node_get_string(n);

		return s ? (float)g_ascii_strtod(s, NULL) : def;
	}
	if (t == G_TYPE_BOOLEAN)
		return json_node_get_boolean(n) ? 1.0f : 0.0f;
	if (t == G_TYPE_DOUBLE || t == G_TYPE_INT64)
		return (float)json_node_get_double(n);
	return def;
}

/* ---------- 公开默认值与 GL 管线 ---------- */

void ms_we_particle_ov_defaults(struct ms_we_particle_ov *ov)
{
	if (!ov)
		return;
	memset(ov, 0, sizeof(*ov));
	ov->count = 1.0f;
	ov->rate = 1.0f;
	ov->lifetime = 1.0f;
	ov->size = 1.0f;
	ov->speed = 1.0f;
	ov->alpha = 1.0f;
	ov->brightness = 1.0f;
	ov->color[0] = 1.0f;
	ov->color[1] = 1.0f;
	ov->color[2] = 1.0f;
}

static GLuint compile_part_shader(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	GLint ok = 0;

	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

bool ms_we_particle_gl_init(struct ms_we_particle_gl *gl)
{
	GLuint vs;
	GLuint fs;
	GLint ok = 0;

	if (!gl)
		return false;
	if (gl->ready)
		return true;

	vs = compile_part_shader(GL_VERTEX_SHADER, part_vert_src);
	fs = compile_part_shader(GL_FRAGMENT_SHADER, part_frag_src);
	if (!vs || !fs) {
		if (vs)
			glDeleteShader(vs);
		if (fs)
			glDeleteShader(fs);
		return false;
	}
	gl->prog = glCreateProgram();
	glAttachShader(gl->prog, vs);
	glAttachShader(gl->prog, fs);
	glLinkProgram(gl->prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(gl->prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		glDeleteProgram(gl->prog);
		gl->prog = 0;
		return false;
	}

	glGenVertexArrays(1, &gl->vao);
	glGenBuffers(1, &gl->vbo);
	glBindVertexArray(gl->vao);
	glBindBuffer(GL_ARRAY_BUFFER, gl->vbo);

	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
			      sizeof(struct part_vert), (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE,
			      sizeof(struct part_vert),
			      (void *)(3 * sizeof(float)));
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE,
			      sizeof(struct part_vert),
			      (void *)(7 * sizeof(float)));
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE,
			      sizeof(struct part_vert),
			      (void *)(11 * sizeof(float)));
	glBindVertexArray(0);

	gl->scratch = NULL;
	gl->scratch_cap = 0;
	gl->u_mvp = glGetUniformLocation(gl->prog, "u_mvp");
	gl->u_tex = glGetUniformLocation(gl->prog, "u_tex");
	gl->u_tex_fmt = glGetUniformLocation(gl->prog, "u_tex_fmt");
	gl->u_overbright = glGetUniformLocation(gl->prog, "u_overbright");
	gl->ready = true;
	return true;
}

void ms_we_particle_gl_destroy(struct ms_we_particle_gl *gl)
{
	if (!gl)
		return;
	free(gl->scratch);
	if (gl->vbo)
		glDeleteBuffers(1, &gl->vbo);
	if (gl->vao)
		glDeleteVertexArrays(1, &gl->vao);
	if (gl->prog)
		glDeleteProgram(gl->prog);
	memset(gl, 0, sizeof(*gl));
}

/* ---------- 粒子 JSON 块解析（对齐 WPParticleParser） ---------- */

static void parse_controlpoints(JsonObject *root, struct ms_we_emitter *em)
{
	JsonArray *arr = get_arr_member(root, "controlpoint");
	guint i;

	for (i = 0; arr && i < json_array_get_length(arr); ++i) {
		JsonObject *co = get_arr_obj(arr, i);
		int cid;

		if (!co)
			continue;
		cid = (int)get_num_member(co, "id", (float)i);
		if (cid < 0 || cid >= MS_WE_PARTICLE_MAX_CPS)
			continue;
		em->cps[cid].flags = (uint32_t)get_num_member(co, "flags",
							      0.0f);
		parse_vec3_member(co, "offset", em->cps[cid].offset);
	}
	for (i = 0; i < MS_WE_PARTICLE_MAX_CPS; ++i) {
		if (em->ov.cp_has_override[i]) {
			memcpy(em->cps[i].offset, em->ov.cp_offset[i],
			       sizeof(em->cps[i].offset));
		}
	}
}

static void parse_renderer_block(JsonObject *root, struct ms_we_emitter *em)
{
	JsonArray *arr = get_arr_member(root, "renderer");
	JsonObject *r0 = get_arr_obj(arr, 0);
	const char *name;

	em->rend_kind = WE_PREND_SPRITE;
	em->trail_len = 0.05f;
	em->trail_min = 0.0f;
	em->trail_max = 10.0f;
	if (!r0)
		return;
	name = get_str_member(r0, "name", "sprite");
	if (strcmp(name, "spritetrail") == 0) {
		em->rend_kind = WE_PREND_SPRITETRAIL;
		em->trail_len = get_num_member(r0, "length", 0.05f);
		em->trail_min = get_num_member(r0, "minlength", 0.0f);
		em->trail_max = get_num_member(r0, "maxlength", 10.0f);
	} else if (strcmp(name, "sprite") != 0) {
		/* rope / ropetrail 需几何着色器展开，跳过以免画成方块 */
		em->rend_kind = WE_PREND_UNSUPPORTED;
	}
}

static void parse_emitter_block(JsonObject *eb, struct ms_we_emitter *em)
{
	struct we_part_emit_cfg *ec;
	const char *name;

	if (!eb || em->emit_cnt >= WE_PART_MAX_EMITTERS)
		return;
	ec = &em->emits[em->emit_cnt++];
	memset(ec, 0, sizeof(*ec));

	name = get_str_member(eb, "name", "boxrandom");
	ec->is_sphere = (strcmp(name, "sphererandom") == 0);
	ec->audio_gated = (get_num_member(eb, "audioprocessingmode",
					  0.0f) > 0.5f);
	ec->flags = (uint32_t)get_num_member(eb, "flags", 0.0f);
	ec->cp_idx = (int)get_num_member(eb, "controlpoint", 0.0f);
	if (ec->cp_idx < 0 || ec->cp_idx >= MS_WE_PARTICLE_MAX_CPS)
		ec->cp_idx = 0;

	/* WE 默认值：rate=10, dirs=(1,1,0), distmax=(256,256,256) */
	ec->rate = get_num_member(eb, "rate", 10.0f) * em->ov.count;
	ec->dirs[0] = 1.0f;
	ec->dirs[1] = 1.0f;
	ec->dirs[2] = 0.0f;
	ec->dist_max[0] = 256.0f;
	ec->dist_max[1] = 256.0f;
	ec->dist_max[2] = 256.0f;
	parse_vec3_member(eb, "distancemin", ec->dist_min);
	parse_vec3_member(eb, "distancemax", ec->dist_max);
	parse_vec3_member(eb, "origin", ec->origin);
	parse_vec3_member(eb, "directions", ec->dirs);
	parse_ivec3_member(eb, "sign", ec->sign);

	ec->speed_min = get_num_member(eb, "speedmin", 0.0f);
	ec->speed_max = get_num_member(eb, "speedmax", 0.0f);
	ec->instantaneous = (uint32_t)get_num_member(eb, "instantaneous",
						     0.0f);
	ec->max_per_period = (uint32_t)get_num_member(eb, "maxtoemitperperiod",
						      0.0f);
	ec->duration = get_num_member(eb, "duration", 0.0f);
	ec->delay = get_num_member(eb, "delay", 0.0f);
	ec->min_per_dur = get_num_member(eb, "minperiodicduration", 0.0f);
	ec->max_per_dur = get_num_member(eb, "maxperiodicduration", 0.0f);
	ec->min_per_dly = get_num_member(eb, "minperiodicdelay", 0.0f);
	ec->max_per_dly = get_num_member(eb, "maxperiodicdelay", 0.0f);
	if (ec->min_per_dur > ec->max_per_dur)
		ec->min_per_dur = ec->max_per_dur;
	if (ec->min_per_dly > ec->max_per_dly)
		ec->min_per_dly = ec->max_per_dly;

	ec->delay_rem = ec->delay > 0.0f ? ec->delay : 0.0f;
	ec->dur_limited = (ec->duration > 0.0f);
	ec->dur_rem = ec->duration;
	ec->inst_rem = ec->instantaneous;
	if (ec->flags & WE_EMFLAG_PERIODIC) {
		ec->per_timer = sample_ranged_rand(ec->min_per_dur,
						   ec->max_per_dur, 1.0f);
	}
}

static void parse_init_item(JsonObject *it, struct ms_we_emitter *em)
{
	struct we_part_init_cfg *ic;
	const char *name;
	int k;

	if (!it || em->init_cnt >= WE_PART_MAX_INITS)
		return;
	name = get_str_member(it, "name", "");
	ic = &em->inits[em->init_cnt];
	memset(ic, 0, sizeof(*ic));
	ic->exponent = get_num_member(it, "exponent", 1.0f);
	ic->audio_gated = (get_num_member(it, "audioprocessingmode",
					  0.0f) > 0.5f);

	if (strcmp(name, "lifetimerandom") == 0) {
		ic->kind = WE_INIT_LIFETIME;
		ic->s_min = get_num_member(it, "min", 0.0f);
		ic->s_max = get_num_member(it, "max", 1.0f);
	} else if (strcmp(name, "sizerandom") == 0) {
		ic->kind = WE_INIT_SIZE;
		ic->s_min = get_num_member(it, "min", 5.0f);
		ic->s_max = get_num_member(it, "max", 50.0f);
	} else if (strcmp(name, "alpharandom") == 0) {
		ic->kind = WE_INIT_ALPHA;
		ic->s_min = get_num_member(it, "min", 0.05f);
		ic->s_max = get_num_member(it, "max", 1.0f);
	} else if (strcmp(name, "velocityrandom") == 0) {
		ic->kind = WE_INIT_VELOCITY;
		ic->v_min[0] = -32.0f;
		ic->v_min[1] = -32.0f;
		ic->v_max[0] = 32.0f;
		ic->v_max[1] = 32.0f;
		parse_vec3_member(it, "min", ic->v_min);
		parse_vec3_member(it, "max", ic->v_max);
	} else if (strcmp(name, "colorrandom") == 0) {
		ic->kind = WE_INIT_COLOR;
		ic->v_max[0] = 255.0f;
		ic->v_max[1] = 255.0f;
		ic->v_max[2] = 255.0f;
		parse_vec3_member(it, "min", ic->v_min);
		parse_vec3_member(it, "max", ic->v_max);
		for (k = 0; k < 3; ++k) {
			ic->v_min[k] *= (1.0f / 255.0f);
			ic->v_max[k] *= (1.0f / 255.0f);
		}
	} else if (strcmp(name, "rotationrandom") == 0) {
		ic->kind = WE_INIT_ROTATION;
		/* WE 默认 rotationrandom 为绕 Z 轴 0..2pi */
		ic->v_max[2] = WE_PART_TWO_PI;
		parse_vec3_member(it, "min", ic->v_min);
		parse_vec3_member(it, "max", ic->v_max);
	} else if (strcmp(name, "angularvelocityrandom") == 0) {
		ic->kind = WE_INIT_ANGVEL;
		ic->v_min[2] = -5.0f;
		ic->v_max[2] = 5.0f;
		parse_vec3_member(it, "min", ic->v_min);
		parse_vec3_member(it, "max", ic->v_max);
	} else if (strcmp(name, "turbulentvelocityrandom") == 0) {
		ic->kind = WE_INIT_TURB_VEL;
		ic->scale = get_num_member(it, "scale", 1.0f);
		ic->timescale = get_num_member(it, "timescale", 1.0f);
		ic->offset = get_num_member(it, "offset", 0.0f);
		ic->s_min = get_num_member(it, "speedmin", 100.0f);
		ic->s_max = get_num_member(it, "speedmax", 250.0f);
		ic->phase_min = get_num_member(it, "phasemin", 0.0f);
		ic->phase_max = get_num_member(it, "phasemax", 0.1f);
		ic->forward[1] = 1.0f;
		ic->right[2] = 1.0f;
		parse_vec3_member(it, "forward", ic->forward);
		parse_vec3_member(it, "right", ic->right);
	} else if (strcmp(name, "positionoffsetrandom") == 0) {
		ic->kind = WE_INIT_POS_OFFSET;
		ic->s_max = get_num_member(it, "distance", 0.0f);
		ic->scale = get_num_member(it, "scale", 1.0f);
	} else {
		return;
	}
	++em->init_cnt;
}

static void parse_op_item(JsonObject *op, struct ms_we_emitter *em)
{
	struct we_part_op_cfg *oc;
	const char *name;

	if (!op || em->op_cnt >= WE_PART_MAX_OPS)
		return;
	name = get_str_member(op, "name", "");
	oc = &em->ops[em->op_cnt];
	memset(oc, 0, sizeof(*oc));
	oc->audio_gated = (get_num_member(op, "audioprocessingmode",
					  0.0f) > 0.5f);

	if (strcmp(name, "movement") == 0) {
		oc->kind = WE_OP_MOVEMENT;
		oc->drag = get_num_member(op, "drag", 0.0f);
		parse_vec3_member(op, "gravity", oc->vec);
	} else if (strcmp(name, "angularmovement") == 0) {
		oc->kind = WE_OP_ANG_MOVEMENT;
		oc->drag = get_num_member(op, "drag", 0.0f);
		parse_vec3_member(op, "force", oc->vec);
	} else if (strcmp(name, "alphafade") == 0) {
		/* WE 默认 fadeintime = 0.5, fadeouttime = 0.5 */
		oc->kind = WE_OP_ALPHA_FADE;
		oc->t0 = get_num_member(op, "fadeintime", 0.5f);
		oc->t1 = get_num_member(op, "fadeouttime", 0.5f);
	} else if (strcmp(name, "alphachange") == 0) {
		oc->kind = WE_OP_ALPHA_CHANGE;
		oc->t0 = get_num_member(op, "starttime", 0.0f);
		oc->t1 = get_num_member(op, "endtime", 1.0f);
		oc->v0 = get_num_member(op, "startvalue", 1.0f);
		oc->v1 = get_num_member(op, "endvalue", 0.0f);
	} else if (strcmp(name, "sizechange") == 0) {
		oc->kind = WE_OP_SIZE_CHANGE;
		oc->t0 = get_num_member(op, "starttime", 0.0f);
		oc->t1 = get_num_member(op, "endtime", 1.0f);
		oc->v0 = get_num_member(op, "startvalue", 1.0f);
		oc->v1 = get_num_member(op, "endvalue", 0.0f);
	} else if (strcmp(name, "colorchange") == 0) {
		oc->kind = WE_OP_COLOR_CHANGE;
		oc->t0 = get_num_member(op, "starttime", 0.0f);
		oc->t1 = get_num_member(op, "endtime", 1.0f);
		parse_vec3_member(op, "startvalue", oc->vc0);
		parse_vec3_member(op, "endvalue", oc->vc1);
	} else if (strcmp(name, "oscillatealpha") == 0 ||
		   strcmp(name, "oscillatesize") == 0 ||
		   strcmp(name, "oscillateposition") == 0) {
		oc->mask[0] = 1.0f;
		oc->mask[1] = 1.0f;
		oc->mask[2] = 0.0f;
		oc->freq_min = 0.0f;
		oc->freq_max = 10.0f;
		oc->scale_min = 0.0f;
		oc->scale_max = 1.0f;
		oc->phase_min = 0.0f;
		oc->phase_max = WE_PART_TWO_PI;
		if (strcmp(name, "oscillatesize") == 0) {
			oc->kind = WE_OP_OSC_SIZE;
			oc->scale_min = 0.8f;
			oc->scale_max = 1.2f;
		} else if (strcmp(name, "oscillateposition") == 0) {
			oc->kind = WE_OP_OSC_POS;
			oc->freq_min = 1.0f;
			oc->freq_max = 5.0f;
			oc->scale_max = 10.0f;
		} else {
			oc->kind = WE_OP_OSC_ALPHA;
		}
		oc->freq_min = get_num_member(op, "frequencymin",
					      oc->freq_min);
		oc->freq_max = get_num_member(op, "frequencymax",
					      oc->freq_max);
		if (oc->freq_max == 0.0f)
			oc->freq_max = oc->freq_min;
		oc->scale_min = get_num_member(op, "scalemin", oc->scale_min);
		oc->scale_max = get_num_member(op, "scalemax", oc->scale_max);
		oc->phase_min = get_num_member(op, "phasemin", oc->phase_min);
		oc->phase_max = get_num_member(op, "phasemax", oc->phase_max);
		parse_vec3_member(op, "mask", oc->mask);
	} else if (strcmp(name, "turbulence") == 0) {
		oc->kind = WE_OP_TURBULENCE;
		oc->phase_min = get_num_member(op, "phasemin", 0.0f);
		oc->phase_max = get_num_member(op, "phasemax", 0.0f);
		oc->speed_min = get_num_member(op, "speedmin", 500.0f);
		oc->speed_max = get_num_member(op, "speedmax", 1000.0f);
		oc->timescale = get_num_member(op, "timescale", 20.0f);
		oc->noise_scale = get_num_member(op, "scale", 0.01f);
		oc->mask[0] = 1.0f;
		oc->mask[1] = 1.0f;
		oc->mask[2] = 0.0f;
		parse_vec3_member(op, "mask", oc->mask);
	} else if (strcmp(name, "controlpointattract") == 0) {
		oc->kind = WE_OP_CP_ATTRACT;
		oc->cp_idx = (int)get_num_member(op, "controlpoint", 0.0f);
		if (oc->cp_idx < 0 || oc->cp_idx >= MS_WE_PARTICLE_MAX_CPS)
			oc->cp_idx = 0;
		oc->cp_scale = get_num_member(op, "scale", 512.0f);
		oc->cp_thresh = get_num_member(op, "threshold", 512.0f);
		if (json_object_has_member(op, "threadhold"))
			oc->cp_thresh = get_num_member(op, "threadhold",
						       oc->cp_thresh);
		oc->cp_del_thresh = get_num_member(op, "deletethreshold",
						   15.0f);
		oc->cp_flags = (uint32_t)get_num_member(op, "flags", 0.0f);
		parse_vec3_member(op, "offset", oc->vec);
	} else {
		return;
	}
	++em->op_cnt;
}

static void load_particle_material(const struct ms_we_vfs *vfs,
				   const char *mat_path,
				   struct ms_we_emitter *em)
{
	uint8_t *raw = NULL;
	size_t len = 0;
	JsonParser *p = NULL;
	JsonObject *root;
	JsonArray *passes;
	JsonObject *pass;
	JsonNode *cn;
	JsonArray *texs;
	const char *bstr;
	const char *tname = NULL;
	char tex_rel[320];
	uint8_t *traw = NULL;
	size_t tlen = 0;

	if (!mat_path || ms_we_vfs_read(vfs, mat_path, &raw, &len) != 0)
		return;
	p = json_parser_new();
	if (!json_parser_load_from_data(p, (const char *)raw,
					(gssize)len, NULL))
		/* 材质 JSON 损坏，释放后返回 */
		goto out_free;
	root = json_node_get_object(json_parser_get_root(p));
	passes = get_arr_member(root, "passes");
	pass = get_arr_obj(passes, 0);
	if (!pass)
		/* 无有效 passes 节点，退出 */
		goto out_free;
	if (json_object_has_member(pass, "combos")) {
		cn = json_object_get_member(pass, "combos");
		if (cn && JSON_NODE_HOLDS_OBJECT(cn) &&
		    get_num_member(json_node_get_object(cn),
				   "REFRACT", 0.0f) > 0.5f) {
			/* 屏幕折射粒子仅含法线遮罩，跳过以避免方块 */
			em->max_cnt = 0;
			/* 放弃折射材质，释放临时解析器 */
			goto out_free;
		}
	}
	if (json_object_has_member(pass, "constantshadervalues")) {
		cn = json_object_get_member(pass, "constantshadervalues");
		if (cn && JSON_NODE_HOLDS_OBJECT(cn)) {
			float ob = get_num_member(
				json_node_get_object(cn),
				"ui_editor_properties_overbright", 1.0f);

			em->overbright = clampf_val(ob, 0.0f, 5.0f);
		}
	}
	bstr = get_str_member(pass, "blending", "translucent");
	if (strcmp(bstr, "additive") == 0)
		em->blend = WE_PBLEND_ADDITIVE;
	else if (strcmp(bstr, "normal") == 0)
		em->blend = WE_PBLEND_NORMAL;
	else
		em->blend = WE_PBLEND_TRANSLUCENT;

	texs = get_arr_member(pass, "textures");
	tname = get_arr_str(texs, 0);
	if (!tname || tname[0] == '\0')
		/* 材质未指定粒子贴图 */
		goto out_free;

	snprintf(tex_rel, sizeof(tex_rel), "materials/%s.tex", tname);
	if (ms_we_vfs_read(vfs, tex_rel, &traw, &tlen) == 0) {
		if (ms_we_tex_decode(traw, tlen, &em->pending_tex) == 0)
			em->has_pending_tex = true;
		free(traw);
	}

out_free: /* 释放临时 JSON 解析器与材质原始数据 */
	g_object_unref(p);
	free(raw);
}

/* ---------- 粒子发射、初始化与算子物理步进 ---------- */

static void apply_init_to_particle(const struct ms_we_emitter *em,
				   const struct we_part_init_cfg *ic,
				   struct we_particle *p)
{
	int k;

	switch (ic->kind) {
	case WE_INIT_LIFETIME:
		p->life = sample_ranged_rand(ic->s_min, ic->s_max,
					     ic->exponent);
		break;
	case WE_INIT_SIZE:
		p->init_size = sample_ranged_rand(ic->s_min, ic->s_max,
						  ic->exponent);
		p->size = p->init_size;
		break;
	case WE_INIT_ALPHA:
		p->init_alpha = sample_ranged_rand(ic->s_min, ic->s_max,
						   ic->exponent);
		p->alpha = p->init_alpha;
		break;
	case WE_INIT_VELOCITY:
		for (k = 0; k < 3; ++k)
			p->vel[k] += sample_ranged_rand(ic->v_min[k],
							ic->v_max[k],
							ic->exponent);
		break;
	case WE_INIT_COLOR: {
		float t = sample_ranged_rand(0.0f, 1.0f, ic->exponent);
		float mid[3];

		p->has_authored_col = true;
		p->col_t = clampf_val(t, 0.0f, 1.0f);
		for (k = 0; k < 3; ++k) {
			p->col_lo[k] = ic->v_min[k];
			p->col_hi[k] = ic->v_max[k];
			mid[k] = (ic->v_min[k] + ic->v_max[k]) * 0.5f;
			p->init_col[k] = lerpf(p->col_t, ic->v_min[k],
					       ic->v_max[k]);
			p->col[k] = p->init_col[k];
		}
		rgb_to_hsv(mid, p->col_ref_hsv);
		break;
	}
	case WE_INIT_ROTATION:
		for (k = 0; k < 3; ++k)
			p->rot[k] += sample_ranged_rand(ic->v_min[k],
							ic->v_max[k],
							ic->exponent);
		break;
	case WE_INIT_ANGVEL:
		for (k = 0; k < 3; ++k)
			p->ang_vel[k] += sample_ranged_rand(ic->v_min[k],
							    ic->v_max[k],
							    ic->exponent);
		break;
	case WE_INIT_TURB_VEL: {
		/*
		 * 对齐 vivid WPParticleParser::turbulentvelocityrandom：
		 * 1D 哈希梯度噪声驱动方向角，绕 right 轴旋转 forward 后乘速度。
		 */
		float resp = ic->audio_gated ? 0.0f : 1.0f;
		float span = (ic->phase_max - ic->phase_min) * resp;
		float parg = (rand01() * span + ic->phase_min + em->sim_time) *
			     ic->timescale;
		float noise = hash_noise_1d(parg);
		float ang = noise * WE_PART_PI * ic->scale + ic->offset;
		float ax[3] = { ic->right[0], ic->right[1], ic->right[2] };
		float alen = sqrtf(ax[0] * ax[0] + ax[1] * ax[1] +
				   ax[2] * ax[2]);
		float dir[3] = { ic->forward[0], ic->forward[1],
				 ic->forward[2] };
		float sp = sample_ranged_rand(ic->s_min, ic->s_max, 1.0f);

		if (alen > 1e-6f) {
			float ca = cosf(ang);
			float sa = sinf(ang);
			float dot;
			float cr[3];

			ax[0] /= alen;
			ax[1] /= alen;
			ax[2] /= alen;
			dot = ax[0] * dir[0] + ax[1] * dir[1] +
			      ax[2] * dir[2];
			cr[0] = ax[1] * dir[2] - ax[2] * dir[1];
			cr[1] = ax[2] * dir[0] - ax[0] * dir[2];
			cr[2] = ax[0] * dir[1] - ax[1] * dir[0];
			for (k = 0; k < 3; ++k)
				dir[k] = dir[k] * ca + cr[k] * sa +
					 ax[k] * dot * (1.0f - ca);
		}
		for (k = 0; k < 3; ++k)
			p->vel[k] += dir[k] * sp;
		break;
	}
	case WE_INIT_POS_OFFSET:
		if (ic->s_max > 0.0f) {
			float a = rand01() * WE_PART_TWO_PI;
			float d = rand01() * ic->s_max;

			p->pos[0] += cosf(a) * d;
			p->pos[1] += sinf(a) * d;
		}
		break;
	}
}

static void spawn_one_particle(struct ms_we_emitter *em,
			       const struct we_part_emit_cfg *ec)
{
	struct we_particle *p = NULL;
	size_t i;
	int k;
	float off[3];

	for (i = 0; i < em->max_cnt; ++i) {
		if (!em->pool[i].alive) {
			p = &em->pool[i];
			break;
		}
	}
	if (!p)
		return;

	memset(p, 0, sizeof(*p));
	p->alive = true;
	p->life = 1.0f;
	p->init_size = 20.0f;
	p->size = 20.0f;
	p->init_alpha = 1.0f;
	p->alpha = 1.0f;
	p->init_col[0] = 1.0f;
	p->init_col[1] = 1.0f;
	p->init_col[2] = 1.0f;
	p->col[0] = 1.0f;
	p->col[1] = 1.0f;
	p->col[2] = 1.0f;
	p->spawn_unit = rand01();
	p->spawn_seq = em->next_seq++;

	if (ec->is_sphere) {
		float r = lerpf(cbrtf(rand01()), ec->dist_min[0],
				ec->dist_max[0]);
		float gx = rand_normal(ec->dirs[0]);
		float gy = rand_normal(ec->dirs[1]);
		float gz = rand_normal(ec->dirs[2]);
		float gn = sqrtf(gx * gx + gy * gy + gz * gz);

		if (gn > 1e-6f) {
			p->pos[0] = r * gx / gn;
			p->pos[1] = r * gy / gn;
			p->pos[2] = r * gz / gn;
		}
		for (k = 0; k < 3; ++k) {
			if (ec->sign[k] != 0)
				p->pos[k] = fabsf(p->pos[k]) *
					    (float)ec->sign[k];
		}
	} else {
		for (k = 0; k < 3; ++k) {
			float s = rand01() * 2.0f - 1.0f;

			p->pos[k] = lerpf(s, ec->dist_min[k],
					  ec->dist_max[k]) * ec->dirs[k];
		}
	}

	if (ec->speed_min != 0.0f || ec->speed_max != 0.0f) {
		float pn = sqrtf(p->pos[0] * p->pos[0] +
				 p->pos[1] * p->pos[1] +
				 p->pos[2] * p->pos[2]);

		if (pn > 1e-6f) {
			float sp = sample_ranged_rand(ec->speed_min,
						      ec->speed_max, 1.0f);

			for (k = 0; k < 3; ++k)
				p->vel[k] += (p->pos[k] / pn) * sp;
		}
	}

	for (k = 0; k < 3; ++k) {
		off[k] = ec->origin[k] + em->cps[ec->cp_idx].offset[k];
		p->pos[k] += off[k];
	}

	for (i = 0; i < em->init_cnt; ++i)
		apply_init_to_particle(em, &em->inits[i], p);

	/* 应用图层级 instanceoverride（对齐 genOverrideInitOp） */
	p->life *= em->ov.lifetime;
	if (p->life < 0.05f)
		p->life = 0.05f;
	p->init_size *= em->ov.size;
	p->size = p->init_size;
	for (k = 0; k < 3; ++k)
		p->vel[k] *= em->ov.speed;
	if (em->ov.has_color)
		apply_color_override(p, em->ov.color);
	for (k = 0; k < 3; ++k) {
		p->init_col[k] *= em->ov.brightness;
		p->col[k] = p->init_col[k];
	}
}

static uint32_t resolve_emit_count(struct we_part_emit_cfg *ec, float dt)
{
	float rate;
	uint32_t inst_cnt;
	uint32_t cont_cnt = 0;

	if (ec->inactive || ec->audio_gated)
		return 0;
	if (ec->delay_rem > 0.0f) {
		ec->delay_rem -= dt;
		return 0;
	}
	if (ec->dur_limited && ec->dur_rem < 0.0f) {
		ec->inactive = true;
		return 0;
	}

	rate = ec->rate;
	if (ec->flags & WE_EMFLAG_PERIODIC) {
		if (ec->per_timer > 0.0f) {
			ec->per_timer -= dt;
			if (ec->per_timer < 0.0f)
				ec->per_timer = -sample_ranged_rand(
					ec->min_per_dly, ec->max_per_dly,
					1.0f);
		} else {
			ec->per_timer += dt;
			if (ec->per_timer < 0.0f) {
				rate = 0.0f;
			} else {
				ec->inst_rem = ec->instantaneous;
				ec->emitted_period = 0;
				ec->per_timer = sample_ranged_rand(
					ec->min_per_dur, ec->max_per_dur,
					1.0f);
			}
		}
	}

	inst_cnt = ec->inst_rem;
	ec->inst_rem = 0;
	if (rate > 0.0f && dt > 0.0f)
		ec->credit += rate * dt;

	if (ec->credit >= 1.0f) {
		float whole = floorf(ec->credit);

		cont_cnt = whole > 64.0f ? 64U : (uint32_t)whole;
		ec->credit -= whole + (float)inst_cnt;
		if (ec->flags & WE_EMFLAG_ONE_PER_FRAME && cont_cnt > 1U)
			cont_cnt = 1U;
		if ((ec->flags & WE_EMFLAG_PERIODIC) &&
		    ec->max_per_period > 0U) {
			uint32_t rem = ec->max_per_period >
				       ec->emitted_period ?
				       ec->max_per_period -
				       ec->emitted_period : 0U;

			if (cont_cnt > rem)
				cont_cnt = rem;
			ec->emitted_period += cont_cnt;
		}
	} else {
		ec->credit -= (float)inst_cnt;
	}

	if (ec->dur_limited) {
		ec->dur_rem -= dt;
		if (ec->dur_rem < 0.0f)
			ec->inactive = true;
	}
	return cont_cnt + inst_cnt;
}

static bool has_free_slot(const struct ms_we_emitter *em)
{
	size_t i;

	for (i = 0; i < em->max_cnt; ++i) {
		if (!em->pool[i].alive)
			return true;
	}
	return false;
}

static void apply_op_to_pool(struct ms_we_emitter *em,
			     const struct we_part_op_cfg *oc, float dt)
{
	size_t i;
	int k;

	if (oc->audio_gated)
		return;

	switch (oc->kind) {
	case WE_OP_MOVEMENT: {
		float dlim = oc->drag * dt;
		float dfac = 1.0f - (dlim > 0.99999988f ? 0.99999988f : dlim);
		float gx = em->ov.speed * oc->vec[0];
		float gy = em->ov.speed * oc->vec[1];
		float gz = em->ov.speed * oc->vec[2];

		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];

			if (!p->alive)
				continue;
			p->vel[0] += gx * dt;
			p->vel[1] += gy * dt;
			p->vel[2] += gz * dt;
			p->pos[0] += p->vel[0] * dt;
			p->pos[1] += p->vel[1] * dt;
			p->pos[2] += p->vel[2] * dt;
			p->vel[0] *= dfac;
			p->vel[1] *= dfac;
			p->vel[2] *= dfac;
		}
		break;
	}
	case WE_OP_ANG_MOVEMENT: {
		float dlim = oc->drag * dt;
		float dfac = 1.0f - (dlim > 0.99999988f ? 0.99999988f : dlim);

		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];

			if (!p->alive)
				continue;
			for (k = 0; k < 3; ++k) {
				p->ang_vel[k] += oc->vec[k] * dt;
				p->rot[k] += p->ang_vel[k] * dt;
				p->ang_vel[k] *= dfac;
			}
		}
		break;
	}
	case WE_OP_ALPHA_FADE:
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];
			float frac;

			if (!p->alive)
				continue;
			frac = p->age / p->life;
			if (frac <= oc->t0)
				p->alpha *= fade_value_change(
					frac, 0.0f, oc->t0, 0.0f, 1.0f);
			else if (frac > oc->t1)
				p->alpha *= 1.0f - fade_value_change(
					frac, oc->t1, 1.0f, 0.0f, 1.0f);
		}
		break;
	case WE_OP_ALPHA_CHANGE:
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];

			if (!p->alive)
				continue;
			p->alpha *= fade_value_change(p->age / p->life,
						      oc->t0, oc->t1,
						      oc->v0, oc->v1);
		}
		break;
	case WE_OP_SIZE_CHANGE:
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];

			if (!p->alive)
				continue;
			p->size *= fade_value_change(p->age / p->life,
						     oc->t0, oc->t1,
						     oc->v0, oc->v1);
		}
		break;
	case WE_OP_COLOR_CHANGE:
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];
			float frac;

			if (!p->alive)
				continue;
			frac = p->age / p->life;
			for (k = 0; k < 3; ++k)
				p->col[k] *= fade_value_change(
					frac, oc->t0, oc->t1,
					oc->vc0[k], oc->vc1[k]);
		}
		break;
	case WE_OP_OSC_ALPHA:
	case WE_OP_OSC_SIZE:
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];
			float u = p->spawn_unit;
			float freq;
			float ph;
			float s;

			if (!p->alive)
				continue;
			freq = lerpf(u, oc->freq_min, oc->freq_max);
			ph = lerpf(u, oc->phase_min, oc->phase_max);
			s = lerpf((cosf(freq * (p->age + ph)) + 1.0f) * 0.5f,
				  oc->scale_min, oc->scale_max);
			if (oc->kind == WE_OP_OSC_ALPHA)
				p->alpha *= s;
			else
				p->size *= s;
		}
		break;
	case WE_OP_OSC_POS:
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];
			float u = p->spawn_unit;
			float freq;
			float sc;
			float ph;

			if (!p->alive)
				continue;
			freq = lerpf(u, oc->freq_min, oc->freq_max) *
			       em->ov.speed;
			sc = lerpf(u, oc->scale_min, oc->scale_max);
			ph = lerpf(u, oc->phase_min, oc->phase_max);
			for (k = 0; k < 3; ++k) {
				float extra = (k == 1) ?
					      (WE_PART_TWO_PI * u) : 0.0f;
				float base = p->age + ph + extra;
				float dm = sc * (sinf(freq * base) -
						 sinf(freq * (base - dt)));

				p->pos[k] += dm * oc->mask[k];
			}
		}
		break;
	case WE_OP_TURBULENCE: {
		float tphase = oc->timescale * em->sim_time;

		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];
			float r;
			float ph;
			float sp;
			float curl[3];
			float cn;

			if (!p->alive)
				continue;
			r = stable_seq_rand01(p->spawn_seq);
			ph = lerpf(r, oc->phase_min, oc->phase_max) + tphase;
			sp = lerpf(r, oc->speed_min, oc->speed_max);
			curl_noise3((p->pos[0] + ph) * oc->noise_scale,
				    (p->pos[1] + ph) * oc->noise_scale,
				    (p->pos[2] + ph) * oc->noise_scale, curl);
			cn = sqrtf(curl[0] * curl[0] + curl[1] * curl[1] +
				   curl[2] * curl[2]);
			if (cn <= 1e-6f)
				continue;
			for (k = 0; k < 3; ++k) {
				if (oc->mask[k] == 0.0f)
					continue;
				p->vel[k] += (curl[k] * (sp / cn)) * dt;
			}
		}
		break;
	}
	case WE_OP_CP_ATTRACT: {
		const struct we_part_cp *cp = &em->cps[oc->cp_idx];
		float tgt[3];

		/* 鼠标绑定控制点在壁纸无指针时跳过，避免中心异常吸引 */
		if ((cp->flags & WE_CPFLAG_LINK_MOUSE) ||
		    oc->cp_thresh <= 0.0f)
			break;
		for (k = 0; k < 3; ++k)
			tgt[k] = cp->offset[k] + oc->vec[k];
		for (i = 0; i < em->max_cnt; ++i) {
			struct we_particle *p = &em->pool[i];
			float df[3];
			float dist;
			float acc;

			if (!p->alive)
				continue;
			for (k = 0; k < 3; ++k)
				df[k] = tgt[k] - p->pos[k];
			dist = sqrtf(df[0] * df[0] + df[1] * df[1] +
				     df[2] * df[2]);
			if ((oc->cp_flags & 1U) && oc->cp_del_thresh >= 0.0f &&
			    dist < oc->cp_del_thresh) {
				p->alive = false;
				continue;
			}
			if (dist >= oc->cp_thresh || dist <= 1e-4f)
				continue;
			acc = (1.0f - dist / oc->cp_thresh) * oc->cp_scale;
			if ((oc->cp_flags & 2U) && dt > 0.0f &&
			    dist < acc * dt)
				acc = dist / dt;
			for (k = 0; k < 3; ++k)
				p->vel[k] += (df[k] / dist) * acc * dt;
		}
		break;
	}
	}
}

static void step_emitter_raw(struct ms_we_emitter *em, float dt)
{
	size_t i;
	uint32_t j;

	if (!em || em->max_cnt == 0 || !em->pool ||
	    em->rend_kind == WE_PREND_UNSUPPORTED)
		return;
	em->sim_time += dt;

	for (i = 0; i < em->emit_cnt; ++i) {
		struct we_part_emit_cfg *ec = &em->emits[i];
		uint32_t cnt;

		/* 鼠标跟随发射器在无光标输入时跳过，避免画面中心驻留固定光球 */
		if (em->cps[ec->cp_idx].flags & WE_CPFLAG_LINK_MOUSE)
			continue;
		if (!has_free_slot(em))
			continue;
		cnt = resolve_emit_count(ec, dt);
		for (j = 0; j < cnt; ++j)
			spawn_one_particle(em, ec);
	}

	/* 每帧算子前重置受生命周期调制的属性并推进年龄 */
	for (i = 0; i < em->max_cnt; ++i) {
		struct we_particle *p = &em->pool[i];

		if (!p->alive)
			continue;
		p->age += dt;
		if (p->age >= p->life) {
			p->alive = false;
			continue;
		}
		p->alpha = p->init_alpha;
		p->size = p->init_size;
		p->col[0] = p->init_col[0];
		p->col[1] = p->init_col[1];
		p->col[2] = p->init_col[2];
	}

	for (i = 0; i < em->op_cnt; ++i)
		apply_op_to_pool(em, &em->ops[i], dt);
}

void ms_we_emitter_step_cpu(struct ms_we_emitter *em, float dt)
{
	size_t i;
	float pdt;

	if (!em)
		return;
	if (dt < 0.0f)
		dt = 0.0f;
	if (dt > 0.05f)
		dt = 0.05f;
	pdt = dt * (em->ov.rate > 0.0f ? em->ov.rate : 0.0f);
	step_emitter_raw(em, pdt);
	for (i = 0; i < em->child_cnt; ++i)
		ms_we_emitter_step_cpu(em->children[i], dt);
}

static void parse_emitter_arrays(JsonObject *root, struct ms_we_emitter *em)
{
	JsonArray *arr;
	guint i;

	parse_controlpoints(root, em);
	parse_renderer_block(root, em);

	arr = get_arr_member(root, "emitter");
	for (i = 0; arr && i < json_array_get_length(arr); ++i)
		parse_emitter_block(get_arr_obj(arr, i), em);

	arr = get_arr_member(root, "initializer");
	for (i = 0; arr && i < json_array_get_length(arr); ++i)
		parse_init_item(get_arr_obj(arr, i), em);

	arr = get_arr_member(root, "operator");
	for (i = 0; arr && i < json_array_get_length(arr); ++i)
		parse_op_item(get_arr_obj(arr, i), em);
}

static struct ms_we_emitter *create_emitter_rec(
	const struct ms_we_vfs *vfs, const char *part_path,
	const struct ms_we_particle_ov *ov, int depth)
{
	uint8_t *raw = NULL;
	size_t len = 0;
	JsonParser *parser = NULL;
	JsonObject *root;
	struct ms_we_emitter *em = NULL;
	struct ms_we_particle_ov unit_ov;
	const struct ms_we_particle_ov *use_ov = ov;
	const char *amode;
	float start_t;
	guint i;

	if (depth > 4 || !vfs || !part_path)
		return NULL;
	if (!use_ov) {
		ms_we_particle_ov_defaults(&unit_ov);
		use_ov = &unit_ov;
	}
	if (ms_we_vfs_read(vfs, part_path, &raw, &len) != 0)
		return NULL;

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, (const char *)raw,
					(gssize)len, NULL))
		/* 粒子 JSON 无法解析，清理退出 */
		goto out_free;
	root = json_node_get_object(json_parser_get_root(parser));
	if (!root)
		/* 根节点非对象，退出 */
		goto out_free;

	em = calloc(1, sizeof(*em));
	if (!em)
		/* 内存不足，退出 */
		goto out_free;
	em->ov = *use_ov;
	em->overbright = 1.0f;
	em->tex_ratio = 1.0f;
	em->blend = WE_PBLEND_TRANSLUCENT;

	{
		float mc = get_num_member(root, "maxcount", 40.0f);

		em->max_cnt = mc > 0.0f ? (size_t)(mc + 0.5f) : 0U;
		if (em->max_cnt > MS_WE_PARTICLE_MAX)
			em->max_cnt = MS_WE_PARTICLE_MAX;
	}
	em->flags = (uint32_t)get_num_member(root, "flags", 0.0f);
	em->no_frame_blend = (em->flags & WE_PFLAG_NO_FRAME_BLEND) != 0;
	em->is_persp = (em->flags & WE_PFLAG_PERSPECTIVE) != 0;
	amode = get_str_member(root, "animationmode", "sequence");
	em->random_frame = (strcmp(amode, "randomframe") == 0);
	em->seq_mult = get_num_member(root, "sequencemultiplier", 1.0f);
	if (em->seq_mult <= 0.0f)
		em->seq_mult = 1.0f;

	parse_emitter_arrays(root, em);
	{
		const char *mp = get_str_member(root, "material", NULL);

		if (mp)
			load_particle_material(vfs, mp, em);
	}
	{
		JsonArray *arr = get_arr_member(root, "children");
		struct ms_we_particle_ov child_ov = *use_ov;

		/* 子发射器保留自身 colorrandom 渐变（对齐 vivid 语义） */
		child_ov.has_color = false;
		for (i = 0; arr && i < json_array_get_length(arr) &&
		     em->child_cnt < WE_PART_MAX_CHILDREN; ++i) {
			JsonObject *co = get_arr_obj(arr, i);
			const char *cn = get_str_member(co, "name", NULL);
			const char *ct = get_str_member(co, "type", "static");
			struct ms_we_emitter *ch;

			if (!cn || strcmp(ct, "static") != 0)
				continue;
			ch = create_emitter_rec(vfs, cn, &child_ov, depth + 1);
			if (ch)
				em->children[em->child_cnt++] = ch;
		}
	}

	if (em->max_cnt > 0 && em->rend_kind != WE_PREND_UNSUPPORTED) {
		em->pool = calloc(em->max_cnt, sizeof(*em->pool));
		if (!em->pool) {
			ms_we_emitter_destroy(em);
			em = NULL;
			/* 粒子池分配失败 */
			goto out_free;
		}
		/* 预热模拟（固定步长，对齐 vivid Prewarm） */
		start_t = get_num_member(root, "starttime", 0.0f);
		if (start_t < 0.0f)
			start_t = 0.0f;
		if (start_t > 10.0f)
			start_t = 10.0f;
		{
			float step = em->max_cnt >= 500U ? 0.2f : 0.05f;
			float acc = 0.0f;

			while (acc < start_t) {
				step_emitter_raw(em, step);
				acc += step;
			}
		}
	}

out_free: /* 释放 JSON 解析器与原始字节数据 */
	g_object_unref(parser);
	free(raw);
	return em;
}

struct ms_we_emitter *ms_we_emitter_create(const struct ms_we_vfs *vfs,
					   const char *part_path,
					   const struct ms_we_particle_ov *ov)
{
	return create_emitter_rec(vfs, part_path, ov, 0);
}

void ms_we_emitter_destroy(struct ms_we_emitter *em)
{
	size_t i;

	if (!em)
		return;
	for (i = 0; i < em->child_cnt; ++i)
		ms_we_emitter_destroy(em->children[i]);
	if (em->tex_id)
		glDeleteTextures(1, &em->tex_id);
	ms_we_tex_destroy(&em->pending_tex);
	free(em->frames);
	free(em->pool);
	free(em);
}

bool ms_we_emitter_is_perspective(const struct ms_we_emitter *em)
{
	return em ? em->is_persp : false;
}

size_t ms_we_emitter_live_count(const struct ms_we_emitter *em)
{
	size_t i;
	size_t cnt = 0;

	if (!em || !em->pool)
		return 0;
	for (i = 0; i < em->max_cnt; ++i) {
		if (em->pool[i].alive)
			++cnt;
	}
	return cnt;
}

bool ms_we_emitter_sample_vel(const struct ms_we_emitter *em, float vel_out[3])
{
	size_t i;

	if (!em || !em->pool || !vel_out)
		return false;
	for (i = 0; i < em->max_cnt; ++i) {
		if (em->pool[i].alive) {
			vel_out[0] = em->pool[i].vel[0];
			vel_out[1] = em->pool[i].vel[1];
			vel_out[2] = em->pool[i].vel[2];
			return true;
		}
	}
	return false;
}

/* ---------- GPU 纹理上传、精灵帧插值与 3D 四边形生成 ---------- */

static void upload_emitter_tex_if_needed(struct ms_we_emitter *em)
{
	struct ms_we_tex *t;
	uint32_t i;

	if (em->gl_uploaded)
		return;
	em->gl_uploaded = true;
	if (!em->has_pending_tex || !em->pending_tex.data)
		return;

	t = &em->pending_tex;
	glGenTextures(1, &em->tex_id);
	glBindTexture(GL_TEXTURE_2D, em->tex_id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	switch (t->fmt) {
	case MS_WE_TEX_DXT5:
		glCompressedTexImage2D(GL_TEXTURE_2D, 0,
				       GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
				       (GLsizei)t->tex_w, (GLsizei)t->tex_h, 0,
				       (GLsizei)t->data_size, t->data);
		break;
	case MS_WE_TEX_DXT3:
		glCompressedTexImage2D(GL_TEXTURE_2D, 0,
				       GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,
				       (GLsizei)t->tex_w, (GLsizei)t->tex_h, 0,
				       (GLsizei)t->data_size, t->data);
		break;
	case MS_WE_TEX_DXT1:
		glCompressedTexImage2D(GL_TEXTURE_2D, 0,
				       GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,
				       (GLsizei)t->tex_w, (GLsizei)t->tex_h, 0,
				       (GLsizei)t->data_size, t->data);
		break;
	case MS_WE_TEX_RG8:
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, (GLsizei)t->tex_w,
			     (GLsizei)t->tex_h, 0, GL_RG, GL_UNSIGNED_BYTE,
			     t->data);
		break;
	case MS_WE_TEX_R8:
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)t->tex_w,
			     (GLsizei)t->tex_h, 0, GL_RED, GL_UNSIGNED_BYTE,
			     t->data);
		break;
	default:
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)t->tex_w,
			     (GLsizei)t->tex_h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
			     t->data);
		break;
	}

	em->tex_fmt = t->fmt;
	em->tex_w = t->tex_w;
	em->tex_h = t->tex_h;
	em->img_w = t->img_w;
	em->img_h = t->img_h;
	em->tex_ratio = (t->img_w > 0) ?
			((float)t->img_h / (float)t->img_w) : 1.0f;

	if (t->frame_cnt > 0 && t->frames) {
		float fw;
		float fh;

		em->frames = t->frames;
		em->frame_cnt = t->frame_cnt;
		t->frames = NULL;
		t->frame_cnt = 0;
		for (i = 0; i < em->frame_cnt; ++i)
			em->total_anim_t += em->frames[i].frametime > 0.0f ?
					    em->frames[i].frametime : 0.0f;
		fw = hypotf(em->frames[0].wx, em->frames[0].wy);
		fh = hypotf(em->frames[0].hx, em->frames[0].hy);
		if (fw > 1e-3f && fh > 1e-3f)
			em->tex_ratio = fh / fw;
	}
	ms_we_tex_destroy(t);
	em->has_pending_tex = false;
}

/*
 * frame_corner_uvs - 计算精灵图集第 idx 帧四个角点的归一化纹理 UV
 *
 * 支持旋转/翻转的非轴对齐帧基向量 (wx,wy)/(hx,hy)；对部分创意工坊资源（如
 * rosepetals）末帧坐标越出图集边界的历史打包缺陷，按首帧宽高网格回退计算，
 * 与 Wallpaper Engine 原生粒子着色器行为保持一致。
 */
static void frame_corner_uvs(const struct ms_we_emitter *em, uint32_t idx,
			     float uv_tl[2], float uv_tr[2],
			     float uv_bl[2], float uv_br[2])
{
	const struct ms_we_sprite_frame *fr = &em->frames[idx];
	float fx = fr->x;
	float fy = fr->y;
	float iw = 1.0f / (float)em->tex_w;
	float ih = 1.0f / (float)em->tex_h;

	/* 部分图集（如 rosepetals）末帧越界，按网格回退对齐 WE 着色器 */
	if (fx >= (float)em->tex_w - 0.5f || fy >= (float)em->tex_h - 0.5f) {
		float fw = fabsf(em->frames[0].wx);
		float fh = fabsf(em->frames[0].hy);
		uint32_t cols = fw > 1.0f ?
				(uint32_t)floorf(((float)em->tex_w + 1.0f) /
						 fw) : 1U;

		if (cols < 1U)
			cols = 1U;
		fx = (float)(idx % cols) * fw;
		fy = (float)(idx / cols) * fh;
	}
	uv_tl[0] = fx * iw;
	uv_tl[1] = fy * ih;
	uv_tr[0] = (fx + fr->wx) * iw;
	uv_tr[1] = (fy + fr->wy) * ih;
	uv_bl[0] = (fx + fr->hx) * iw;
	uv_bl[1] = (fy + fr->hy) * ih;
	uv_br[0] = (fx + fr->wx + fr->hx) * iw;
	uv_br[1] = (fy + fr->wy + fr->hy) * ih;
}

/*
 * compute_sprite_uvs - 为单颗粒子求解当前帧与下一帧 UV 及帧间混合权重
 *
 * random_frame 模式下按粒子出生随机数固定抽取一帧（花瓣、碎屑等）；序列动画
 * 模式则按 age / life * seq_mult 的小数相位平滑推进，未禁用帧混合时输出相邻
 * 两帧 UV 供片元着色器做双帧淡入淡出。
 */
static void compute_sprite_uvs(const struct ms_we_emitter *em,
			       const struct we_particle *p,
			       float a_tl[2], float a_tr[2],
			       float a_bl[2], float a_br[2],
			       float b_tl[2], float b_tr[2],
			       float b_bl[2], float b_br[2],
			       float *blend_out)
{
	*blend_out = 0.0f;
	if (em->frame_cnt > 0 && em->tex_w > 0 && em->tex_h > 0) {
		uint32_t idx0;
		uint32_t idx1;

		if (em->random_frame || em->total_anim_t <= 0.0001f) {
			/* 随机静态精灵帧（如 rosepetals、debris1） */
			idx0 = (uint32_t)(p->spawn_unit *
					  (float)em->frame_cnt);
			if (idx0 >= em->frame_cnt)
				idx0 = em->frame_cnt - 1U;
			idx1 = idx0;
		} else {
			/* 序列帧按生命周期占比推进，对齐 WE 规范 */
			float lf = (p->age / p->life) * em->seq_mult;
			float lt = lf - floorf(lf);
			float fpos;

			if (lt < 0.0f)
				lt += 1.0f;
			fpos = lt * (float)em->frame_cnt;
			idx0 = (uint32_t)floorf(fpos);
			if (idx0 >= em->frame_cnt)
				idx0 = em->frame_cnt - 1U;
			idx1 = (idx0 + 1U < em->frame_cnt) ?
			       (idx0 + 1U) : (em->frame_cnt - 1U);
			if (!em->no_frame_blend)
				*blend_out = fpos - floorf(fpos);
		}
		frame_corner_uvs(em, idx0, a_tl, a_tr, a_bl, a_br);
		frame_corner_uvs(em, idx1, b_tl, b_tr, b_bl, b_br);
		return;
	}

	{
		float u1 = em->tex_w > 0 ?
			   (float)em->img_w / (float)em->tex_w : 1.0f;
		float v1 = em->tex_h > 0 ?
			   (float)em->img_h / (float)em->tex_h : 1.0f;

		a_tl[0] = 0.0f;
		a_tl[1] = 0.0f;
		a_tr[0] = u1;
		a_tr[1] = 0.0f;
		a_bl[0] = 0.0f;
		a_bl[1] = v1;
		a_br[0] = u1;
		a_br[1] = v1;
		memcpy(b_tl, a_tl, sizeof(float) * 2U);
		memcpy(b_tr, a_tr, sizeof(float) * 2U);
		memcpy(b_bl, a_bl, sizeof(float) * 2U);
		memcpy(b_br, a_br, sizeof(float) * 2U);
	}
}

static void compute_tangents(const struct ms_we_emitter *em,
			     const struct we_particle *p,
			     float right[3], float up[3])
{
	if (em->rend_kind == WE_PREND_SPRITETRAIL) {
		/* 对齐 WE ComputeParticleTrailTangents：沿速度方向拉伸拖尾 */
		float vx = p->vel[0];
		float vy = p->vel[1];
		float vz = p->vel[2];
		float vlen = sqrtf(vx * vx + vy * vy + vz * vz);
		float tlen;
		float rn;

		if (vlen > 1e-4f) {
			vx /= vlen;
			vy /= vlen;
			vz /= vlen;
			/* cross((0,0,-1), vdir) = (vy, -vx, 0) */
			right[0] = vy;
			right[1] = -vx;
			right[2] = 0.0f;
			rn = hypotf(right[0], right[1]);
			if (rn > 1e-5f) {
				right[0] /= rn;
				right[1] /= rn;
			} else {
				right[0] = 1.0f;
				right[1] = 0.0f;
			}
			tlen = vlen * em->trail_len;
			if (tlen > em->trail_max)
				tlen = em->trail_max;
			if (tlen < em->trail_min)
				tlen = em->trail_min;
			up[0] = vx * tlen;
			up[1] = vy * tlen;
			up[2] = vz * tlen;
			return;
		}
	}

	/*
	 * 对齐 WE common_particles.h::ComputeParticleTangents：
	 * 完整 3D 欧拉旋转 Rz * Rx * Ry，使花瓣/落叶具备自然三维翻转透视感。
	 */
	{
		float cx = cosf(p->rot[0]);
		float sx = sinf(p->rot[0]);
		float cy = cosf(p->rot[1]);
		float sy = sinf(p->rot[1]);
		float cz = cosf(p->rot[2]);
		float sz = sinf(p->rot[2]);

		right[0] = cz * cy - sz * sx * sy;
		right[1] = -sz * cx;
		right[2] = cz * sy + sz * sx * cy;

		up[0] = sz * cy + cz * sx * sy;
		up[1] = cz * cx;
		up[2] = sz * sy - cz * sx * cy;
	}
}

static void append_quad_verts(struct part_vert *v,
			      const struct ms_we_emitter *em,
			      const struct we_particle *p,
			      float alpha_mult)
{
	float a_tl[2], a_tr[2], a_bl[2], a_br[2];
	float b_tl[2], b_tr[2], b_bl[2], b_br[2];
	float blend = 0.0f;
	float right[3];
	float up[3];
	/*
	 * WE 顶点契约：a_TexCoordVec4.w = size / 2，再乘 (uv - 0.5)，
	 * 故半宽严格为 size * 0.25，半高为 size * 0.25 * tex_ratio。
	 */
	float hw = p->size * 0.25f;
	float hh = hw * em->tex_ratio;
	float a = clampf_val(p->alpha * alpha_mult, 0.0f, 1.0f);
	float rx, ry, rz;
	float ux, uy, uz;
	struct part_vert bl, br, tl, tr;

	compute_sprite_uvs(em, p, a_tl, a_tr, a_bl, a_br,
			   b_tl, b_tr, b_bl, b_br, &blend);
	compute_tangents(em, p, right, up);

	rx = hw * right[0];
	ry = hw * right[1];
	rz = hw * right[2];
	ux = hh * up[0];
	uy = hh * up[1];
	uz = hh * up[2];

	bl = (struct part_vert){
		p->pos[0] - rx - ux, p->pos[1] - ry - uy, p->pos[2] - rz - uz,
		a_bl[0], a_bl[1], b_bl[0], b_bl[1],
		p->col[0], p->col[1], p->col[2], a, blend
	};
	br = (struct part_vert){
		p->pos[0] + rx - ux, p->pos[1] + ry - uy, p->pos[2] + rz - uz,
		a_br[0], a_br[1], b_br[0], b_br[1],
		p->col[0], p->col[1], p->col[2], a, blend
	};
	tl = (struct part_vert){
		p->pos[0] - rx + ux, p->pos[1] - ry + uy, p->pos[2] - rz + uz,
		a_tl[0], a_tl[1], b_tl[0], b_tl[1],
		p->col[0], p->col[1], p->col[2], a, blend
	};
	tr = (struct part_vert){
		p->pos[0] + rx + ux, p->pos[1] + ry + uy, p->pos[2] + rz + uz,
		a_tr[0], a_tr[1], b_tr[0], b_tr[1],
		p->col[0], p->col[1], p->col[2], a, blend
	};

	v[0] = bl;
	v[1] = br;
	v[2] = tr;
	v[3] = bl;
	v[4] = tr;
	v[5] = tl;
}

static bool ensure_part_scratch(struct ms_we_particle_gl *gl, size_t need_verts)
{
	size_t cap;
	void *tmp;

	if (gl->scratch_cap >= need_verts)
		return true;
	cap = need_verts < 384U ? 384U : need_verts;
	tmp = realloc(gl->scratch, cap * sizeof(struct part_vert));
	if (!tmp)
		return false;
	gl->scratch = tmp;
	gl->scratch_cap = cap;
	return true;
}

/*
 * draw_emitter_rec - 递归组装粒子公告板顶点并流式提交 OpenGL 绘制
 *
 * 性能与稳定性要点：
 *   - 透视发射器先求裁剪空间 w 分量，剔除 w <= 80 的近平面/相机背后粒子，
 *     防止单颗贴近镜头的花瓣被透视放大覆盖整屏并导致片元填充雪崩。
 *   - 共享 scratch 顶点数组按需增长，并用 glBufferData(GL_STREAM_DRAW) 按实际
 *     活跃顶点数孤立上传，避免同步等待上一帧 GPU 读取。
 */
static void draw_emitter_rec(struct ms_we_emitter *em,
			     struct ms_we_particle_gl *gl,
			     const float mvp[16], float alpha)
{
	struct part_vert *verts;
	float eff_alpha = alpha * em->ov.alpha;
	size_t vcnt = 0;
	size_t i;

	upload_emitter_tex_if_needed(em);

	if (em->tex_id != 0 && em->rend_kind != WE_PREND_UNSUPPORTED &&
	    eff_alpha > 0.002f && em->max_cnt > 0 &&
	    ensure_part_scratch(gl, em->max_cnt * 6U)) {
		verts = gl->scratch;
		for (i = 0; i < em->max_cnt; ++i) {
			const struct we_particle *p = &em->pool[i];

			if (!p->alive || p->size <= 0.5f ||
			    p->alpha * eff_alpha <= 0.002f)
				continue;
			if (em->is_persp) {
				float w = mvp[3] * p->pos[0] +
					  mvp[7] * p->pos[1] +
					  mvp[11] * p->pos[2] + mvp[15];

				/* 跳过过近或相机背后粒子，避免透视拉爆 */
				if (w <= 80.0f)
					continue;
			}
			append_quad_verts(&verts[vcnt], em, p, eff_alpha);
			vcnt += 6;
		}
	}

	if (vcnt > 0) {
		verts = gl->scratch;
		glEnable(GL_BLEND);
		if (em->blend == WE_PBLEND_ADDITIVE)
			glBlendFunc(GL_SRC_ALPHA, GL_ONE);
		else if (em->blend == WE_PBLEND_NORMAL)
			glDisable(GL_BLEND);
		else
			glBlendFuncSeparate(GL_SRC_ALPHA,
					    GL_ONE_MINUS_SRC_ALPHA,
					    GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

		glUseProgram(gl->prog);
		glUniformMatrix4fv(gl->u_mvp, 1, GL_FALSE, mvp);
		glUniform1i(gl->u_tex_fmt, (int)em->tex_fmt);
		glUniform1f(gl->u_overbright, em->overbright);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, em->tex_id);
		glUniform1i(gl->u_tex, 0);

		glBindVertexArray(gl->vao);
		glBindBuffer(GL_ARRAY_BUFFER, gl->vbo);
		/* 按实际活跃顶点数一次性孤立上传，大幅削减驱动流式缓冲带宽 */
		glBufferData(GL_ARRAY_BUFFER,
			     (GLsizeiptr)(vcnt * sizeof(*verts)),
			     verts, GL_STREAM_DRAW);
		glDrawArrays(GL_TRIANGLES, 0, (GLsizei)vcnt);
		glBindVertexArray(0);
		glUseProgram(0);
	}

	for (i = 0; i < em->child_cnt; ++i)
		draw_emitter_rec(em->children[i], gl, mvp, alpha);
}

void ms_we_emitter_step_and_draw(struct ms_we_emitter *em,
				 struct ms_we_particle_gl *gl,
				 float dt, const float mvp[16], float alpha)
{
	if (!em || !gl || !gl->ready)
		return;
	ms_we_emitter_step_cpu(em, dt);
	draw_emitter_rec(em, gl, mvp, alpha);
}
