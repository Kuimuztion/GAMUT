/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * we_scene.c - Wallpaper Engine Scene 场景图解析与 OpenGL 3.3 多通道合成引擎
 *
 * 两阶段无卡顿管线：
 *   - 阶段 1 (ms_we_scene_prep_create，后台线程安全)：打开 scene.pkg VFS，解析
 *     project.json/scene.json、解码 TEX 纹理、转译着色器、解析 Puppet 与粒子，
 *     并在结束时立即关闭 VFS 与释放 user_bools。
 *   - 阶段 2 (ms_we_scene_create_from_prep，主线程 GL 上下文)：上传 GPU 纹理、
 *     链接着色器、按需初始化骨骼/粒子管线，并立即释放 CPU 暂存缓冲与 trim 堆。
 * 内存优化：对象/通道/uniform 全量动态按需分配，父子层级预解析为 O(1) 下标，
 * 特效乒乓 FBO 按尺寸池化复用，无 Puppet 时跳过模板 RBO 节省显存。
 */
#include <epoxy/gl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "shell_ipc.h"
#include "we_particles.h"
#include "we_pkg.h"
#include "we_puppet.h"
#include "we_scene.h"
#include "we_shader.h"

/*
 * 场景与离屏缓冲上限（按长边与总面积等比缩放，兼容 1080p/2K/4K/带鱼屏/竖屏）：
 *   - WE_SCENE_MAX_FBO_DIM/PIXELS: 主合成 FBO 长边上限 3840、面积上限 4K。
 *   - WE_SCENE_MAX_PP_DIM/PIXELS:  特效链乒乓 FBO 上限，避免多层模糊撑爆显存。
 *   - WE_SCENE_PARENT_MAX:         父子层级递归深度上限，打断异常循环引用。
 */
#define WE_SCENE_MAX_OBJS	256
#define WE_SCENE_MAX_PASSES	16
#define WE_SCENE_MAX_FBO_DIM	3840
#define WE_SCENE_MAX_FBO_PIXELS	(3840LL * 2160LL)
#define WE_SCENE_MAX_PP_DIM	1920
#define WE_SCENE_MAX_PP_PIXELS	(1920LL * 1080LL)
#define WE_SCENE_MAX_PP_POOL	32
#define WE_SCENE_PARENT_MAX	16

enum we_blend_mode {
	WE_BLEND_NORMAL		= 0,
	WE_BLEND_TRANSLUCENT	= 1,
	WE_BLEND_ADDITIVE	= 2,
	WE_BLEND_SCREEN		= 3,
	WE_BLEND_MULTIPLY	= 4,
};

struct we_gl_tex {
	GLuint				id;
	struct ms_we_tex		cpu_tex;
	bool				has_cpu;
	uint32_t			tex_w;
	uint32_t			tex_h;
	uint32_t			img_w;
	uint32_t			img_h;
	enum ms_we_tex_fmt		fmt;
	struct ms_we_sprite_frame	*frames;
	uint32_t			frame_cnt;
	float				total_anim_t;
};

struct we_uniform_val {
	char	gl_name[64];
	GLint	loc;
	float	val[4];
	int	comps;
};

struct we_effect_pass {
	char			*vert_src;
	char			*frag_src;
	GLuint			prog;
	struct we_gl_tex	*texs[MS_WE_MAX_TEX_SLOTS];
	bool			tex_is_fb[MS_WE_MAX_TEX_SLOTS];
	struct we_uniform_val	*uvals;
	size_t			uval_cnt;
	enum we_blend_mode	blend;
	bool			uses_fb;
	GLint			loc_mvp;
	GLint			loc_time;
	GLint			loc_daytime;
	GLint			loc_screen;
	GLint			loc_pointer;
	GLint			loc_bright;
	GLint			loc_ualpha;
	GLint			loc_color4;
	GLint			loc_tex[MS_WE_MAX_TEX_SLOTS];
	GLint			loc_tres[MS_WE_MAX_TEX_SLOTS];
	GLint			loc_audio_l;
	GLint			loc_audio_r;
};

struct we_scene_obj {
	int			id;
	int			parent_id;
	int			parent_idx;
	char			attachment[64];
	bool			visible;
	bool			is_image;
	bool			is_particle;
	float			origin[3];
	float			scale[3];
	float			angles[3];
	float			size[2];
	float			align_x;
	float			align_y;
	float			color[3];
	float			alpha;
	enum we_blend_mode	blend;
	struct we_gl_tex	*base_tex;
	struct ms_we_puppet	*puppet;
	int			anim_id;
	float			anim_rate;
	bool			has_anim;
	struct we_effect_pass	*passes;
	size_t			pass_cnt;
	size_t			pass_cap;
	struct ms_we_emitter	*emitter;
};

struct we_pp_slot {
	int	w;
	int	h;
	GLuint	fbo[2];
	GLuint	tex[2];
};

/*
 * struct ms_we_scene - 单个动态壁纸场景的运行时资产与渲染状态
 *
 * 对象数组、特效通道数组与材质 uniform 数组均按实际数量动态分配，将单场景
 * 结构占用从旧版静态 23.8 MiB 压缩至不足 100 KiB，彻底消除切壁纸内存尖峰。
 */
struct ms_we_scene {
	struct ms_we_vfs	vfs;
	bool			vfs_open;
	GHashTable		*user_bools;
	GHashTable		*tex_cache;
	struct we_scene_obj	*objs;
	size_t			obj_cnt;
	size_t			obj_cap;
	bool			has_puppets;
	bool			has_particles;
	float			ortho_w;
	float			ortho_h;
	float			persp_fov;
	float			nearz;
	float			farz;
	float			clear_col[3];
	float			time;
	float			daytime;
	float			daytime_acc;
	struct we_gl_tex	*fallback_tex;
	struct ms_we_particle_gl part_gl;
	struct ms_we_puppet_gl	puppet_gl;

	GLuint			quad_prog;
	GLuint			quad_vao;
	GLuint			quad_vbo;
	GLint			q_loc_mvp;
	GLint			q_loc_uvrect;
	GLint			q_loc_color;
	GLint			q_loc_tex;
	GLint			q_loc_tex_fmt;

	GLuint			main_fbo;
	GLuint			main_tex;
	GLuint			main_ds_rbo;
	int			main_w;
	int			main_h;

	struct we_pp_slot	pp_pool[WE_SCENE_MAX_PP_POOL];
	size_t			pp_cnt;
};

struct ms_we_scene_prep {
	struct ms_we_scene	*sc;
};

/* 基础贴图与帧缓冲合成着色器（属性 0=a_Position, 1=a_TexCoord） */
static const char base_quad_vert[] =
	"#version 330 core\n"
	"layout(location = 0) in vec3 a_Position;\n"
	"layout(location = 1) in vec2 a_TexCoord;\n"
	"uniform mat4 u_mvp;\n"
	"uniform vec4 u_uvrect;\n"
	"out vec2 v_uv;\n"
	"void main() {\n"
	"  v_uv = u_uvrect.xy + a_TexCoord * u_uvrect.zw;\n"
	"  gl_Position = u_mvp * vec4(a_Position, 1.0);\n"
	"}\n";

static const char base_quad_frag[] =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 frag_color;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec4 u_color;\n"
	"uniform int u_tex_fmt;\n"
	"void main() {\n"
	"  vec4 t = texture(u_tex, v_uv);\n"
	"  if (u_tex_fmt == 8)\n"
	"    t = vec4(t.rrr, t.g);\n"
	"  else if (u_tex_fmt == 9)\n"
	"    t = vec4(1.0, 1.0, 1.0, t.r);\n"
	"  frag_color = t * u_color;\n"
	"}\n";

/* 单位四边形顶点：a_Position(3) + a_TexCoord(2)，v=0 对应顶边 y=+0.5 */
static const float unit_quad_verts[20] = {
	-0.5f, -0.5f, 0.0f, 0.0f, 1.0f,
	 0.5f, -0.5f, 0.0f, 1.0f, 1.0f,
	-0.5f,  0.5f, 0.0f, 0.0f, 0.0f,
	 0.5f,  0.5f, 0.0f, 1.0f, 0.0f,
};

/* ---------- 4x4 列主序矩阵运算 ---------- */

static void mat4_identity(float m[16])
{
	memset(m, 0, sizeof(float) * 16);
	m[0] = 1.0f;
	m[5] = 1.0f;
	m[10] = 1.0f;
	m[15] = 1.0f;
}

static void mat4_mul(float out[16], const float a[16], const float b[16])
{
	float r[16];
	int c;
	int row;

	for (c = 0; c < 4; ++c) {
		for (row = 0; row < 4; ++row) {
			r[c * 4 + row] =
				a[0 * 4 + row] * b[c * 4 + 0] +
				a[1 * 4 + row] * b[c * 4 + 1] +
				a[2 * 4 + row] * b[c * 4 + 2] +
				a[3 * 4 + row] * b[c * 4 + 3];
		}
	}
	memcpy(out, r, sizeof(r));
}

static void mat4_ortho(float m[16], float l, float r, float b, float t)
{
	mat4_identity(m);
	m[0] = 2.0f / (r - l);
	m[5] = 2.0f / (t - b);
	m[10] = -0.0001f;
	m[12] = -(r + l) / (r - l);
	m[13] = -(t + b) / (t - b);
}

static void mat4_trs(float m[16], const float t[3], const float ang[3],
		     const float s[3])
{
	float cx = cosf(ang[0]);
	float sx = sinf(ang[0]);
	float cy = cosf(ang[1]);
	float sy = sinf(ang[1]);
	float cz = cosf(ang[2]);
	float sz = sinf(ang[2]);
	float tr[16];
	float rot[16];
	float sc[16];

	mat4_identity(tr);
	tr[12] = t[0];
	tr[13] = t[1];
	tr[14] = t[2];

	/* 3D 欧拉旋转 Rz * Ry * Rx（兼容 2D Z 轴旋转及三维倾角） */
	mat4_identity(rot);
	rot[0] = cz * cy;
	rot[1] = sz * cy;
	rot[2] = -sy;
	rot[4] = cz * sy * sx - sz * cx;
	rot[5] = sz * sy * sx + cz * cx;
	rot[6] = cy * sx;
	rot[8] = cz * sy * cx + sz * sx;
	rot[9] = sz * sy * cx - cz * sx;
	rot[10] = cy * cx;

	mat4_identity(sc);
	sc[0] = s[0];
	sc[5] = s[1];
	sc[10] = s[2];

	mat4_mul(m, tr, rot);
	mat4_mul(m, m, sc);
}

/* ---------- GL 着色器、纹理上传与尺寸池化 FBO ---------- */

static GLuint compile_gl_stage(GLenum type, const char *src)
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

static GLuint link_we_program(const char *vsrc, const char *fsrc)
{
	GLuint vs = compile_gl_stage(GL_VERTEX_SHADER, vsrc);
	GLuint fs = compile_gl_stage(GL_FRAGMENT_SHADER, fsrc);
	GLuint prog;
	GLint ok = 0;

	if (!vs || !fs) {
		if (vs)
			glDeleteShader(vs);
		if (fs)
			glDeleteShader(fs);
		return 0;
	}
	prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "a_Position");
	glBindAttribLocation(prog, 1, "a_TexCoord");
	glBindAttribLocation(prog, 1, "a_TexCoordVec4");
	glBindAttribLocation(prog, 2, "a_Color");
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		glDeleteProgram(prog);
		return 0;
	}
	return prog;
}

static void free_gl_tex(gpointer data)
{
	struct we_gl_tex *t = data;

	if (!t)
		return;
	if (t->id)
		glDeleteTextures(1, &t->id);
	ms_we_tex_destroy(&t->cpu_tex);
	free(t->frames);
	free(t);
}

static void upload_tex_entry_gl(struct we_gl_tex *gt)
{
	struct ms_we_tex *src;
	GLint filt;
	GLint wrap;

	if (!gt || gt->id != 0 || !gt->has_cpu || !gt->cpu_tex.data)
		return;
	src = &gt->cpu_tex;
	filt = (src->flags & MS_WE_TEX_FLAG_NEAREST) ? GL_NEAREST : GL_LINEAR;
	wrap = (src->flags & MS_WE_TEX_FLAG_CLAMP) ?
	       GL_CLAMP_TO_EDGE : GL_REPEAT;

	glGenTextures(1, &gt->id);
	glBindTexture(GL_TEXTURE_2D, gt->id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	switch (src->fmt) {
	case MS_WE_TEX_DXT5:
		glCompressedTexImage2D(GL_TEXTURE_2D, 0,
				       GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,
				       (GLsizei)src->tex_w,
				       (GLsizei)src->tex_h, 0,
				       (GLsizei)src->data_size, src->data);
		break;
	case MS_WE_TEX_DXT3:
		glCompressedTexImage2D(GL_TEXTURE_2D, 0,
				       GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,
				       (GLsizei)src->tex_w,
				       (GLsizei)src->tex_h, 0,
				       (GLsizei)src->data_size, src->data);
		break;
	case MS_WE_TEX_DXT1:
		glCompressedTexImage2D(GL_TEXTURE_2D, 0,
				       GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,
				       (GLsizei)src->tex_w,
				       (GLsizei)src->tex_h, 0,
				       (GLsizei)src->data_size, src->data);
		break;
	case MS_WE_TEX_RG8:
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, (GLsizei)src->tex_w,
			     (GLsizei)src->tex_h, 0, GL_RG, GL_UNSIGNED_BYTE,
			     src->data);
		break;
	case MS_WE_TEX_R8:
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)src->tex_w,
			     (GLsizei)src->tex_h, 0, GL_RED, GL_UNSIGNED_BYTE,
			     src->data);
		break;
	default:
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)src->tex_w,
			     (GLsizei)src->tex_h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
			     src->data);
		break;
	}

	ms_we_tex_destroy(&gt->cpu_tex);
	gt->has_cpu = false;
}

static struct we_gl_tex *wrap_cpu_tex(struct ms_we_tex *src)
{
	struct we_gl_tex *gt;
	uint32_t i;

	if (!src->data || src->tex_w == 0 || src->tex_h == 0)
		return NULL;
	gt = calloc(1, sizeof(*gt));
	if (!gt)
		return NULL;

	gt->cpu_tex = *src;
	memset(src, 0, sizeof(*src));
	gt->has_cpu = true;
	gt->tex_w = gt->cpu_tex.tex_w;
	gt->tex_h = gt->cpu_tex.tex_h;
	gt->img_w = gt->cpu_tex.img_w;
	gt->img_h = gt->cpu_tex.img_h;
	gt->fmt = gt->cpu_tex.fmt;
	if (gt->cpu_tex.frame_cnt > 0 && gt->cpu_tex.frames) {
		gt->frames = gt->cpu_tex.frames;
		gt->frame_cnt = gt->cpu_tex.frame_cnt;
		gt->cpu_tex.frames = NULL;
		gt->cpu_tex.frame_cnt = 0;
		for (i = 0; i < gt->frame_cnt; ++i)
			gt->total_anim_t += gt->frames[i].frametime > 0.0f ?
					    gt->frames[i].frametime : 0.0f;
	}
	return gt;
}

static struct we_gl_tex *get_cached_tex_cpu(struct ms_we_scene *sc,
					    const char *tex_name)
{
	char rel[320];
	char *key;
	struct we_gl_tex *gt;
	uint8_t *raw = NULL;
	size_t len = 0;
	struct ms_we_tex decoded;

	if (!tex_name || tex_name[0] == '\0' || tex_name[0] == '_')
		return NULL;
	key = g_ascii_strdown(tex_name, -1);
	gt = g_hash_table_lookup(sc->tex_cache, key);
	if (gt) {
		g_free(key);
		return gt;
	}

	snprintf(rel, sizeof(rel), "materials/%s.tex", tex_name);
	if (ms_we_vfs_read(&sc->vfs, rel, &raw, &len) != 0) {
		snprintf(rel, sizeof(rel), "%s.tex", tex_name);
		if (ms_we_vfs_read(&sc->vfs, rel, &raw, &len) != 0) {
			g_free(key);
			return NULL;
		}
	}
	if (ms_we_tex_decode(raw, len, &decoded) == 0) {
		gt = wrap_cpu_tex(&decoded);
		ms_we_tex_destroy(&decoded);
		if (gt)
			g_hash_table_insert(sc->tex_cache, key, gt);
		else
			g_free(key);
	} else {
		g_free(key);
	}
	free(raw);
	return gt;
}

static struct we_gl_tex *load_preview_fallback_cpu(const char *path)
{
	GdkPixbuf *pb;
	GdkPixbuf *rgba;
	int w;
	int h;
	int stride;
	const guchar *px;
	uint8_t *buf;
	struct ms_we_tex tmp;
	struct we_gl_tex *gt;
	int y;

	if (!path || !g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return NULL;
	pb = gdk_pixbuf_new_from_file(path, NULL);
	if (!pb)
		return NULL;
	rgba = gdk_pixbuf_add_alpha(pb, FALSE, 0, 0, 0);
	g_object_unref(pb);
	if (!rgba)
		return NULL;
	w = gdk_pixbuf_get_width(rgba);
	h = gdk_pixbuf_get_height(rgba);
	if (w <= 0 || h <= 0) {
		g_object_unref(rgba);
		return NULL;
	}
	stride = gdk_pixbuf_get_rowstride(rgba);
	px = gdk_pixbuf_get_pixels(rgba);
	buf = malloc((size_t)w * (size_t)h * 4U);
	if (!buf) {
		g_object_unref(rgba);
		return NULL;
	}
	for (y = 0; y < h; ++y)
		memcpy(buf + (size_t)y * (size_t)w * 4U,
		       px + (size_t)y * (size_t)stride, (size_t)w * 4U);
	g_object_unref(rgba);

	memset(&tmp, 0, sizeof(tmp));
	tmp.fmt = MS_WE_TEX_RGBA8;
	tmp.flags = MS_WE_TEX_FLAG_CLAMP;
	tmp.tex_w = (uint32_t)w;
	tmp.tex_h = (uint32_t)h;
	tmp.img_w = (uint32_t)w;
	tmp.img_h = (uint32_t)h;
	tmp.data = buf;
	tmp.data_size = (size_t)w * (size_t)h * 4U;
	gt = wrap_cpu_tex(&tmp);
	ms_we_tex_destroy(&tmp);
	return gt;
}

static bool alloc_fbo_tex(GLuint *fbo, GLuint *tex, int w, int h)
{
	if (*tex)
		glDeleteTextures(1, tex);
	if (*fbo)
		glDeleteFramebuffers(1, fbo);
	glGenFramebuffers(1, fbo);
	glGenTextures(1, tex);
	glBindTexture(GL_TEXTURE_2D, *tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
		     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, *tex, 0);
	return glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
	       GL_FRAMEBUFFER_COMPLETE;
}

static bool ensure_main_fbo(struct ms_we_scene *sc, int want_w, int want_h)
{
	ms_fit_fbo_size(want_w, want_h, WE_SCENE_MAX_FBO_DIM,
			WE_SCENE_MAX_FBO_PIXELS, &want_w, &want_h);
	if (sc->main_fbo && sc->main_w == want_w && sc->main_h == want_h)
		return true;

	if (!alloc_fbo_tex(&sc->main_fbo, &sc->main_tex, want_w, want_h))
		return false;
	if (sc->main_ds_rbo) {
		glDeleteRenderbuffers(1, &sc->main_ds_rbo);
		sc->main_ds_rbo = 0;
	}
	/* 仅在含 Puppet 时附加模板缓冲供眼珠裁剪，否则省 8 MiB 显存 */
	if (sc->has_puppets) {
		glGenRenderbuffers(1, &sc->main_ds_rbo);
		glBindRenderbuffer(GL_RENDERBUFFER, sc->main_ds_rbo);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8,
				      want_w, want_h);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER,
					  GL_DEPTH_STENCIL_ATTACHMENT,
					  GL_RENDERBUFFER, sc->main_ds_rbo);
	}
	sc->main_w = want_w;
	sc->main_h = want_h;
	return glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
	       GL_FRAMEBUFFER_COMPLETE;
}

static struct we_pp_slot *acquire_pp_slot(struct ms_we_scene *sc,
					  int want_w, int want_h)
{
	size_t i;
	struct we_pp_slot *sl;

	ms_fit_fbo_size(want_w, want_h, WE_SCENE_MAX_PP_DIM,
			WE_SCENE_MAX_PP_PIXELS, &want_w, &want_h);

	/* 按尺寸复用已建 FBO 对，首帧后零显存重分配、零管线停顿 */
	for (i = 0; i < sc->pp_cnt; ++i) {
		if (sc->pp_pool[i].w == want_w && sc->pp_pool[i].h == want_h)
			return &sc->pp_pool[i];
	}
	if (sc->pp_cnt < WE_SCENE_MAX_PP_POOL) {
		sl = &sc->pp_pool[sc->pp_cnt];
		memset(sl, 0, sizeof(*sl));
		if (!alloc_fbo_tex(&sl->fbo[0], &sl->tex[0], want_w, want_h) ||
		    !alloc_fbo_tex(&sl->fbo[1], &sl->tex[1], want_w, want_h))
			return NULL;
		sl->w = want_w;
		sl->h = want_h;
		++sc->pp_cnt;
		return sl;
	}
	sl = &sc->pp_pool[WE_SCENE_MAX_PP_POOL - 1];
	if (!alloc_fbo_tex(&sl->fbo[0], &sl->tex[0], want_w, want_h) ||
	    !alloc_fbo_tex(&sl->fbo[1], &sl->tex[1], want_w, want_h))
		return NULL;
	sl->w = want_w;
	sl->h = want_h;
	return sl;
}

/* ---------- 安全 JSON 读取与场景图构建（纯 CPU） ---------- */

static JsonObject *parse_vfs_json(const struct ms_we_vfs *vfs,
				  const char *rel, JsonParser **out_parser)
{
	uint8_t *raw = NULL;
	size_t len = 0;
	const char *ptr;
	JsonParser *p;
	JsonNode *root;

	if (ms_we_vfs_read(vfs, rel, &raw, &len) != 0)
		return NULL;
	ptr = (const char *)raw;
	if (len >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
		ptr += 3;
		len -= 3;
	}
	p = json_parser_new();
	if (!json_parser_load_from_data(p, ptr, (gssize)len, NULL)) {
		g_object_unref(p);
		free(raw);
		return NULL;
	}
	free(raw);
	root = json_parser_get_root(p);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
		g_object_unref(p);
		return NULL;
	}
	*out_parser = p;
	return json_node_get_object(root);
}

static enum we_blend_mode parse_blend_str(const char *s)
{
	if (!s)
		return WE_BLEND_TRANSLUCENT;
	if (strcmp(s, "normal") == 0)
		return WE_BLEND_NORMAL;
	if (strcmp(s, "additive") == 0)
		return WE_BLEND_ADDITIVE;
	if (strcmp(s, "screen") == 0)
		return WE_BLEND_SCREEN;
	if (strcmp(s, "multiply") == 0)
		return WE_BLEND_MULTIPLY;
	return WE_BLEND_TRANSLUCENT;
}

static void apply_blend_mode(enum we_blend_mode bm)
{
	switch (bm) {
	case WE_BLEND_NORMAL:
		glDisable(GL_BLEND);
		break;
	case WE_BLEND_ADDITIVE:
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE);
		break;
	case WE_BLEND_SCREEN:
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_COLOR);
		break;
	case WE_BLEND_MULTIPLY:
		glEnable(GL_BLEND);
		glBlendFunc(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA);
		break;
	default:
		glEnable(GL_BLEND);
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
				    GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		break;
	}
}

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

static JsonObject *safe_get_obj(JsonObject *obj, const char *key)
{
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, key))
		return NULL;
	n = json_object_get_member(obj, key);
	return (n && JSON_NODE_HOLDS_OBJECT(n)) ?
	       json_node_get_object(n) : NULL;
}

static JsonArray *safe_get_arr(JsonObject *obj, const char *key)
{
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, key))
		return NULL;
	n = json_object_get_member(obj, key);
	return (n && JSON_NODE_HOLDS_ARRAY(n)) ?
	       json_node_get_array(n) : NULL;
}

static JsonObject *safe_arr_obj(JsonArray *arr, guint idx)
{
	JsonNode *n;

	if (!arr || idx >= json_array_get_length(arr))
		return NULL;
	n = json_array_get_element(arr, idx);
	return (n && JSON_NODE_HOLDS_OBJECT(n)) ?
	       json_node_get_object(n) : NULL;
}

static const char *safe_arr_str(JsonArray *arr, guint idx)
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

static const char *safe_get_str(JsonObject *obj, const char *key,
				const char *def)
{
	JsonNode *n = unwrap_val_node(obj, key);
	const char *s;

	if (!n || json_node_get_value_type(n) != G_TYPE_STRING)
		return def;
	s = json_node_get_string(n);
	return s ? s : def;
}

static float safe_get_float(JsonObject *obj, const char *key, float def)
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

static int safe_get_int(JsonObject *obj, const char *key, int def)
{
	JsonNode *n = unwrap_val_node(obj, key);
	GType t;

	if (!n)
		return def;
	t = json_node_get_value_type(n);
	if (t == G_TYPE_INT64)
		return (int)json_node_get_int(n);
	if (t == G_TYPE_DOUBLE)
		return (int)json_node_get_double(n);
	if (t == G_TYPE_BOOLEAN)
		return json_node_get_boolean(n) ? 1 : 0;
	if (t == G_TYPE_STRING) {
		const char *s = json_node_get_string(n);

		return s ? (int)g_ascii_strtoll(s, NULL, 10) : def;
	}
	return def;
}

static bool safe_get_bool(JsonObject *obj, const char *key, bool def)
{
	JsonNode *n = unwrap_val_node(obj, key);
	GType t;

	if (!n)
		return def;
	t = json_node_get_value_type(n);
	if (t == G_TYPE_BOOLEAN)
		return json_node_get_boolean(n);
	if (t == G_TYPE_INT64)
		return json_node_get_int(n) != 0;
	if (t == G_TYPE_DOUBLE)
		return json_node_get_double(n) != 0.0;
	return def;
}

static void parse_vec_str(JsonObject *obj, const char *key,
			  float *out, int cnt)
{
	const char *s = safe_get_str(obj, key, NULL);

	if (!s || cnt <= 0)
		return;
	ms_parse_ascii_floats(s, out, cnt);
}

static void parse_alignment(JsonObject *obj, float *ax, float *ay)
{
	const char *al = safe_get_str(obj, "alignment", NULL);

	*ax = 0.0f;
	*ay = 0.0f;
	if (!al)
		return;
	if (strstr(al, "left"))
		*ax = 0.5f;
	else if (strstr(al, "right"))
		*ax = -0.5f;
	if (strstr(al, "top"))
		*ay = -0.5f;
	else if (strstr(al, "bottom"))
		*ay = 0.5f;
}

static bool eval_visible(const struct ms_we_scene *sc, JsonObject *obj)
{
	JsonNode *n;
	JsonObject *vo;
	JsonNode *un;
	const char *ukey = NULL;

	if (!obj || !json_object_has_member(obj, "visible"))
		return true;
	n = json_object_get_member(obj, "visible");
	if (!n || JSON_NODE_HOLDS_NULL(n))
		return true;
	if (JSON_NODE_HOLDS_VALUE(n))
		return safe_get_bool(obj, "visible", true);
	if (!JSON_NODE_HOLDS_OBJECT(n))
		return true;
	vo = json_node_get_object(n);
	if (json_object_has_member(vo, "user")) {
		un = json_object_get_member(vo, "user");
		if (un && JSON_NODE_HOLDS_VALUE(un) &&
		    json_node_get_value_type(un) == G_TYPE_STRING)
			ukey = json_node_get_string(un);
	}
	if (ukey && g_hash_table_contains(sc->user_bools, ukey))
		return GPOINTER_TO_INT(g_hash_table_lookup(
			sc->user_bools, ukey)) != 0;
	return safe_get_bool(vo, "value", true);
}

static void load_project_user_bools(struct ms_we_scene *sc)
{
	JsonParser *p = NULL;
	JsonObject *root;
	JsonObject *gen;
	JsonObject *props;
	GList *keys;
	GList *it;

	root = parse_vfs_json(&sc->vfs, "project.json", &p);
	if (!root)
		return;
	gen = safe_get_obj(root, "general");
	props = safe_get_obj(gen, "properties");
	if (!props)
		/* 无属性表，释放解析器后返回 */
		goto out_unref;

	keys = json_object_get_members(props);
	for (it = keys; it; it = it->next) {
		const char *k = it->data;
		JsonObject *po = safe_get_obj(props, k);

		if (po && json_object_has_member(po, "value")) {
			JsonNode *vn = json_object_get_member(po, "value");

			if (vn && JSON_NODE_HOLDS_VALUE(vn) &&
			    json_node_get_value_type(vn) == G_TYPE_BOOLEAN) {
				g_hash_table_insert(
					sc->user_bools, g_strdup(k),
					GINT_TO_POINTER(
						json_node_get_boolean(vn)));
			}
		}
	}
	g_list_free(keys);

out_unref: /* 释放 project.json 解析器 */
	g_object_unref(p);
}

static void merge_combos_json(GHashTable *dst, JsonObject *src_obj)
{
	JsonObject *co = safe_get_obj(src_obj, "combos");
	GList *keys;
	GList *it;

	if (!co)
		return;
	keys = json_object_get_members(co);
	for (it = keys; it; it = it->next) {
		const char *k = it->data;
		int v = safe_get_int(co, k, 0);

		g_hash_table_insert(dst, g_strdup(k), GINT_TO_POINTER(v));
	}
	g_list_free(keys);
}

static void read_json_vec(JsonNode *n, float out[4], int comps)
{
	GType t;

	if (!n || JSON_NODE_HOLDS_NULL(n))
		return;
	if (JSON_NODE_HOLDS_OBJECT(n)) {
		JsonObject *o = json_node_get_object(n);

		if (o && json_object_has_member(o, "value"))
			n = json_object_get_member(o, "value");
	}
	if (!n || !JSON_NODE_HOLDS_VALUE(n))
		return;
	t = json_node_get_value_type(n);
	if (t == G_TYPE_STRING) {
		const char *s = json_node_get_string(n);

		if (s)
			ms_parse_ascii_floats(s, out, 4);
	} else if (t == G_TYPE_DOUBLE || t == G_TYPE_INT64 ||
		   t == G_TYPE_BOOLEAN) {
		float v = (t == G_TYPE_BOOLEAN) ?
			  (json_node_get_boolean(n) ? 1.0f : 0.0f) :
			  (float)json_node_get_double(n);
		int i;

		for (i = 0; i < comps && i < 4; ++i)
			out[i] = v;
	}
}

static void record_pass_uniforms_cpu(struct we_effect_pass *ep,
				     const struct ms_we_shader_result *sr,
				     JsonObject *mat_pass, JsonObject *ov_pass)
{
	JsonObject *mat_cv = safe_get_obj(mat_pass, "constantshadervalues");
	JsonObject *ov_cv = safe_get_obj(ov_pass, "constantshadervalues");
	size_t cap;
	size_t i;

	if (sr->bind_cnt == 0)
		return;
	cap = sr->bind_cnt > MS_WE_MAX_UNIFORMS ?
	      MS_WE_MAX_UNIFORMS : sr->bind_cnt;
	ep->uvals = calloc(cap, sizeof(*ep->uvals));
	if (!ep->uvals)
		return;

	for (i = 0; i < sr->bind_cnt && ep->uval_cnt < cap; ++i) {
		const struct ms_we_uniform_bind *b = &sr->binds[i];
		struct we_uniform_val *uv = NULL;
		size_t j;

		for (j = 0; j < ep->uval_cnt; ++j) {
			if (strcmp(ep->uvals[j].gl_name, b->gl_name) == 0) {
				uv = &ep->uvals[j];
				break;
			}
		}
		if (!uv) {
			uv = &ep->uvals[ep->uval_cnt++];
			memset(uv, 0, sizeof(*uv));
			snprintf(uv->gl_name, sizeof(uv->gl_name),
				 "%s", b->gl_name);
			uv->loc = -1;
			uv->comps = b->comps;
			memcpy(uv->val, b->def, sizeof(uv->val));
		}
		if (mat_cv && json_object_has_member(mat_cv, b->mat_key))
			read_json_vec(json_object_get_member(
				mat_cv, b->mat_key), uv->val, b->comps);
		if (ov_cv && json_object_has_member(ov_cv, b->mat_key))
			read_json_vec(json_object_get_member(
				ov_cv, b->mat_key), uv->val, b->comps);
	}
}

static void cache_pass_std_locs(struct we_effect_pass *ep)
{
	int i;
	size_t u;

	ep->loc_mvp = glGetUniformLocation(ep->prog,
					   "g_ModelViewProjectionMatrix");
	ep->loc_time = glGetUniformLocation(ep->prog, "g_Time");
	ep->loc_daytime = glGetUniformLocation(ep->prog, "g_Daytime");
	ep->loc_screen = glGetUniformLocation(ep->prog, "g_Screen");
	ep->loc_pointer = glGetUniformLocation(ep->prog, "g_PointerPosition");
	ep->loc_bright = glGetUniformLocation(ep->prog, "g_Brightness");
	ep->loc_ualpha = glGetUniformLocation(ep->prog, "g_UserAlpha");
	ep->loc_color4 = glGetUniformLocation(ep->prog, "g_Color4");
	ep->loc_audio_l = glGetUniformLocation(ep->prog,
					       "g_AudioSpectrum16Left");
	ep->loc_audio_r = glGetUniformLocation(ep->prog,
					       "g_AudioSpectrum16Right");
	for (i = 0; i < MS_WE_MAX_TEX_SLOTS; ++i) {
		char n1[32];
		char n2[32];

		snprintf(n1, sizeof(n1), "g_Texture%d", i);
		snprintf(n2, sizeof(n2), "g_Texture%dResolution", i);
		ep->loc_tex[i] = glGetUniformLocation(ep->prog, n1);
		ep->loc_tres[i] = glGetUniformLocation(ep->prog, n2);
	}
	for (u = 0; u < ep->uval_cnt; ++u)
		ep->uvals[u].loc = glGetUniformLocation(
			ep->prog, ep->uvals[u].gl_name);
}

static void collect_pass_textures(JsonObject *pass_obj,
				  const char *out_tex[MS_WE_MAX_TEX_SLOTS])
{
	JsonArray *arr = safe_get_arr(pass_obj, "textures");
	guint i;

	for (i = 0; arr && i < json_array_get_length(arr) &&
	     i < MS_WE_MAX_TEX_SLOTS; ++i) {
		const char *s = safe_arr_str(arr, i);

		if (s && s[0] != '\0')
			out_tex[i] = s;
	}
}

static bool prep_effect_pass_cpu(struct ms_we_scene *sc, JsonObject *mat_pass,
				 JsonObject *ov_pass,
				 struct we_effect_pass *ep)
{
	struct ms_we_shader_opts opts;
	struct ms_we_shader_result sr;
	const char *shader_name = safe_get_str(mat_pass, "shader", NULL);
	GHashTable *combos;
	int i;

	if (!shader_name || shader_name[0] == '\0')
		return false;

	memset(&opts, 0, sizeof(opts));
	combos = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	merge_combos_json(combos, mat_pass);
	merge_combos_json(combos, ov_pass);
	opts.pass_combos = combos;

	collect_pass_textures(mat_pass, opts.pass_tex);
	collect_pass_textures(ov_pass, opts.pass_tex);
	for (i = 1; i < MS_WE_MAX_TEX_SLOTS; ++i) {
		if (opts.pass_tex[i] && opts.pass_tex[i][0] != '_') {
			struct we_gl_tex *t = get_cached_tex_cpu(
				sc, opts.pass_tex[i]);

			if (t) {
				ep->texs[i] = t;
				opts.tex_fmts[i] = (int)t->fmt;
			}
		} else if (opts.pass_tex[i] &&
			   strcmp(opts.pass_tex[i],
				  "_rt_FullFrameBuffer") == 0) {
			ep->tex_is_fb[i] = true;
		}
	}

	if (ms_we_shader_build(&sc->vfs, shader_name, &opts, &sr) != 0) {
		g_hash_table_destroy(combos);
		return false;
	}
	g_hash_table_destroy(combos);

	ep->vert_src = sr.vert_src;
	ep->frag_src = sr.frag_src;
	sr.vert_src = NULL;
	sr.frag_src = NULL;
	ep->blend = parse_blend_str(safe_get_str(mat_pass, "blending",
						 "normal"));
	ep->uses_fb = sr.uses_fb;
	for (i = 1; i < MS_WE_MAX_TEX_SLOTS; ++i) {
		if (!ep->texs[i] && !ep->tex_is_fb[i] &&
		    sr.tex_defaults[i][0] != '\0') {
			if (strcmp(sr.tex_defaults[i],
				   "_rt_FullFrameBuffer") == 0)
				ep->tex_is_fb[i] = true;
			else
				ep->texs[i] = get_cached_tex_cpu(
					sc, sr.tex_defaults[i]);
		}
	}
	record_pass_uniforms_cpu(ep, &sr, mat_pass, ov_pass);
	ms_we_shader_result_destroy(&sr);
	return true;
}

static struct we_effect_pass *alloc_obj_pass_slot(struct we_scene_obj *dst)
{
	size_t ncap;
	struct we_effect_pass *tmp;

	if (dst->pass_cnt >= WE_SCENE_MAX_PASSES)
		return NULL;
	if (dst->pass_cnt >= dst->pass_cap) {
		ncap = dst->pass_cap ? dst->pass_cap * 2U : 2U;
		if (ncap > WE_SCENE_MAX_PASSES)
			ncap = WE_SCENE_MAX_PASSES;
		tmp = realloc(dst->passes, ncap * sizeof(*dst->passes));
		if (!tmp)
			return NULL;
		dst->passes = tmp;
		dst->pass_cap = ncap;
	}
	return &dst->passes[dst->pass_cnt];
}

static void load_effect_passes_cpu(struct ms_we_scene *sc,
				   JsonArray *def_passes, JsonArray *ov_passes,
				   struct we_scene_obj *dst)
{
	guint p;

	for (p = 0; def_passes && p < json_array_get_length(def_passes) &&
	     dst->pass_cnt < WE_SCENE_MAX_PASSES; ++p) {
		JsonObject *dp = safe_arr_obj(def_passes, p);
		const char *mpath = safe_get_str(dp, "material", NULL);
		JsonParser *mp = NULL;
		JsonObject *mat;
		JsonArray *mpasses;
		JsonObject *mp0;
		JsonObject *ovp;
		struct we_effect_pass *slot;

		if (!mpath)
			continue;
		mat = parse_vfs_json(&sc->vfs, mpath, &mp);
		mpasses = safe_get_arr(mat, "passes");
		mp0 = safe_arr_obj(mpasses, 0);
		if (!mp0) {
			if (mp)
				g_object_unref(mp);
			continue;
		}
		ovp = safe_arr_obj(ov_passes, p);
		slot = alloc_obj_pass_slot(dst);
		if (!slot) {
			g_object_unref(mp);
			break;
		}
		memset(slot, 0, sizeof(*slot));
		if (prep_effect_pass_cpu(sc, mp0, ovp, slot)) {
			++dst->pass_cnt;
		} else {
			free(slot->uvals);
			slot->uvals = NULL;
		}
		g_object_unref(mp);
	}
}

static void load_object_effects_cpu(struct ms_we_scene *sc, JsonObject *sobj,
				    struct we_scene_obj *dst)
{
	JsonArray *ef_arr = safe_get_arr(sobj, "effects");
	guint e;

	for (e = 0; ef_arr && e < json_array_get_length(ef_arr); ++e) {
		JsonObject *ef = safe_arr_obj(ef_arr, e);
		const char *efile;
		JsonParser *ep_p = NULL;
		JsonObject *ef_def;
		JsonArray *def_passes;
		JsonArray *ov_passes;

		if (!ef || !eval_visible(sc, ef))
			continue;
		efile = safe_get_str(ef, "file", NULL);
		if (!efile)
			continue;
		ef_def = parse_vfs_json(&sc->vfs, efile, &ep_p);
		def_passes = safe_get_arr(ef_def, "passes");
		if (!def_passes) {
			if (ep_p)
				g_object_unref(ep_p);
			continue;
		}
		ov_passes = safe_get_arr(ef, "passes");
		load_effect_passes_cpu(sc, def_passes, ov_passes, dst);
		g_object_unref(ep_p);
	}
}

static void parse_anim_layers(JsonObject *sobj, struct we_scene_obj *dst)
{
	JsonArray *al = safe_get_arr(sobj, "animationlayers");
	guint i;

	dst->anim_id = -1;
	dst->anim_rate = 1.0f;
	dst->has_anim = false;
	for (i = 0; al && i < json_array_get_length(al); ++i) {
		JsonObject *a0 = safe_arr_obj(al, i);

		if (!a0 || !safe_get_bool(a0, "visible", true))
			continue;
		dst->anim_id = safe_get_int(a0, "animation", -1);
		dst->anim_rate = safe_get_float(a0, "rate", 1.0f);
		dst->has_anim = true;
		break;
	}
}

static void load_image_object_cpu(struct ms_we_scene *sc, JsonObject *sobj,
				  struct we_scene_obj *dst)
{
	const char *mpath = safe_get_str(sobj, "image", NULL);
	JsonParser *mp = NULL;
	JsonParser *matp = NULL;
	JsonObject *model;
	JsonObject *mat;
	JsonArray *passes;
	JsonObject *p0;
	const char *mat_path;
	const char *puppet_path;

	if (!mpath || strstr(mpath, "composelayer") != NULL ||
	    strstr(mpath, "projectlayer") != NULL)
		return;
	model = parse_vfs_json(&sc->vfs, mpath, &mp);
	mat_path = safe_get_str(model, "material", NULL);
	puppet_path = safe_get_str(model, "puppet", NULL);
	if (!mat_path) {
		if (mp)
			g_object_unref(mp);
		return;
	}
	mat = parse_vfs_json(&sc->vfs, mat_path, &matp);
	passes = safe_get_arr(mat, "passes");
	p0 = safe_arr_obj(passes, 0);
	if (p0) {
		JsonArray *texs = safe_get_arr(p0, "textures");
		const char *tn = safe_arr_str(texs, 0);

		dst->blend = parse_blend_str(safe_get_str(p0, "blending",
							  "translucent"));
		if (tn)
			dst->base_tex = get_cached_tex_cpu(sc, tn);
	}
	/* 映射对象级 colorBlendMode（Lighten=6 / Screen=7 / Add=9,31） */
	{
		int cbm = safe_get_int(sobj, "colorBlendMode", 0);

		if (cbm == 6 || cbm == 8 || cbm == 9 || cbm == 31)
			dst->blend = WE_BLEND_ADDITIVE;
		else if (cbm == 7)
			dst->blend = WE_BLEND_SCREEN;
		else if (cbm == 2)
			dst->blend = WE_BLEND_MULTIPLY;
	}
	if (puppet_path && puppet_path[0] != '\0')
		dst->puppet = ms_we_puppet_parse(&sc->vfs, puppet_path);
	if (matp)
		g_object_unref(matp);
	g_object_unref(mp);

	if (!dst->base_tex)
		return;
	if (dst->size[0] <= 0.0f)
		dst->size[0] = (float)dst->base_tex->img_w;
	if (dst->size[1] <= 0.0f)
		dst->size[1] = (float)dst->base_tex->img_h;
	parse_anim_layers(sobj, dst);
	dst->is_image = true;
	load_object_effects_cpu(sc, sobj, dst);
}

static void parse_particle_ov(JsonObject *sobj, struct ms_we_particle_ov *ov)
{
	JsonObject *io = safe_get_obj(sobj, "instanceoverride");
	int idx;

	ms_we_particle_ov_defaults(ov);
	if (!io)
		return;
	ov->count = safe_get_float(io, "count", ov->count);
	ov->rate = safe_get_float(io, "rate", ov->rate);
	ov->lifetime = safe_get_float(io, "lifetime", ov->lifetime);
	ov->size = safe_get_float(io, "size", ov->size);
	ov->speed = safe_get_float(io, "speed", ov->speed);
	ov->alpha = safe_get_float(io, "alpha", ov->alpha);
	ov->brightness = safe_get_float(io, "brightness", ov->brightness);
	if (json_object_has_member(io, "color") &&
	    !JSON_NODE_HOLDS_NULL(json_object_get_member(io, "color"))) {
		parse_vec_str(io, "color", ov->color, 3);
		ov->color[0] *= (1.0f / 255.0f);
		ov->color[1] *= (1.0f / 255.0f);
		ov->color[2] *= (1.0f / 255.0f);
		ov->has_color = true;
	} else if (json_object_has_member(io, "colorn") &&
		   !JSON_NODE_HOLDS_NULL(
			   json_object_get_member(io, "colorn"))) {
		parse_vec_str(io, "colorn", ov->color, 3);
		ov->has_color = true;
	}
	for (idx = 0; idx < MS_WE_PARTICLE_MAX_CPS; ++idx) {
		char key[24];

		snprintf(key, sizeof(key), "controlpoint%d", idx);
		if (json_object_has_member(io, key) &&
		    !JSON_NODE_HOLDS_NULL(json_object_get_member(io, key))) {
			parse_vec_str(io, key, ov->cp_offset[idx], 3);
			ov->cp_has_override[idx] = true;
		}
	}
}

static struct we_scene_obj *alloc_scene_obj_slot(struct ms_we_scene *sc,
						 size_t hint_total)
{
	size_t ncap;
	struct we_scene_obj *tmp;

	if (sc->obj_cnt >= WE_SCENE_MAX_OBJS)
		return NULL;
	if (sc->obj_cnt >= sc->obj_cap) {
		ncap = sc->obj_cap ? sc->obj_cap * 2U :
		       (hint_total > 0 ? hint_total : 8U);
		if (ncap > WE_SCENE_MAX_OBJS)
			ncap = WE_SCENE_MAX_OBJS;
		tmp = realloc(sc->objs, ncap * sizeof(*sc->objs));
		if (!tmp)
			return NULL;
		sc->objs = tmp;
		sc->obj_cap = ncap;
	}
	return &sc->objs[sc->obj_cnt];
}

static void resolve_parent_indices(struct ms_we_scene *sc)
{
	size_t i;
	size_t j;

	for (i = 0; i < sc->obj_cnt; ++i) {
		sc->objs[i].parent_idx = -1;
		if (sc->objs[i].parent_id < 0)
			continue;
		for (j = 0; j < sc->obj_cnt; ++j) {
			if (sc->objs[j].id == sc->objs[i].parent_id) {
				sc->objs[i].parent_idx = (int)j;
				break;
			}
		}
	}
}

static void load_scene_objects_cpu(struct ms_we_scene *sc)
{
	JsonParser *p = NULL;
	JsonObject *root;
	JsonObject *gen;
	JsonObject *op;
	JsonArray *objs;
	guint arr_len;
	guint i;

	root = parse_vfs_json(&sc->vfs, "scene.json", &p);
	if (!root)
		return;
	gen = safe_get_obj(root, "general");
	parse_vec_str(gen, "clearcolor", sc->clear_col, 3);
	sc->persp_fov = safe_get_float(gen, "perspectiveoverridefov",
				       sc->persp_fov);
	sc->nearz = safe_get_float(gen, "nearz", sc->nearz);
	sc->farz = safe_get_float(gen, "farz", sc->farz);
	if (sc->nearz <= 0.0001f)
		sc->nearz = 0.01f;
	if (sc->farz <= sc->nearz + 1.0f)
		sc->farz = 10000.0f;
	op = safe_get_obj(gen, "orthogonalprojection");
	if (op) {
		sc->ortho_w = safe_get_float(op, "width", sc->ortho_w);
		sc->ortho_h = safe_get_float(op, "height", sc->ortho_h);
	}
	/* 拦截畸形或零尺寸正交画布，杜绝投影矩阵除零与 NaN */
	if (!(sc->ortho_w >= 16.0f && sc->ortho_w <= 16384.0f))
		sc->ortho_w = 1920.0f;
	if (!(sc->ortho_h >= 16.0f && sc->ortho_h <= 16384.0f))
		sc->ortho_h = 1080.0f;

	objs = safe_get_arr(root, "objects");
	if (!objs)
		/* 场景不含对象数组 */
		goto out_unref;
	arr_len = json_array_get_length(objs);
	for (i = 0; i < arr_len && sc->obj_cnt < WE_SCENE_MAX_OBJS; ++i) {
		JsonObject *so = safe_arr_obj(objs, i);
		struct we_scene_obj *dst;
		const char *att;

		if (!so)
			continue;
		dst = alloc_scene_obj_slot(sc, arr_len);
		if (!dst)
			break;
		memset(dst, 0, sizeof(*dst));
		dst->id = safe_get_int(so, "id", -1);
		dst->parent_id = safe_get_int(so, "parent", -1);
		dst->parent_idx = -1;
		att = safe_get_str(so, "attachment", NULL);
		if (att)
			snprintf(dst->attachment, sizeof(dst->attachment),
				 "%s", att);
		dst->visible = eval_visible(sc, so);
		dst->scale[0] = 1.0f;
		dst->scale[1] = 1.0f;
		dst->scale[2] = 1.0f;
		dst->color[0] = 1.0f;
		dst->color[1] = 1.0f;
		dst->color[2] = 1.0f;
		dst->alpha = safe_get_float(so, "alpha", 1.0f);
		parse_vec_str(so, "origin", dst->origin, 3);
		parse_vec_str(so, "scale", dst->scale, 3);
		parse_vec_str(so, "angles", dst->angles, 3);
		parse_vec_str(so, "size", dst->size, 2);
		parse_vec_str(so, "color", dst->color, 3);
		parse_alignment(so, &dst->align_x, &dst->align_y);

		if (safe_get_str(so, "image", NULL)) {
			load_image_object_cpu(sc, so, dst);
		} else if (safe_get_str(so, "particle", NULL)) {
			const char *pp = safe_get_str(so, "particle", NULL);
			struct ms_we_particle_ov ov;

			parse_particle_ov(so, &ov);
			dst->emitter = ms_we_emitter_create(&sc->vfs, pp, &ov);
			dst->is_particle = (dst->emitter != NULL);
		}
		if (dst->puppet)
			sc->has_puppets = true;
		if (dst->emitter)
			sc->has_particles = true;
		++sc->obj_cnt;
	}
	resolve_parent_indices(sc);

out_unref: /* 释放 scene.json 解析器 */
	g_object_unref(p);
}

/* -------- 两阶段场景构造（后台 CPU 预加载 + 主线程快速 GL 上传） -------- */

static float current_daytime_frac(void)
{
	time_t now = time(NULL);
	struct tm tm_buf;

	if (!localtime_r(&now, &tm_buf))
		return 0.5f;
	return (float)(tm_buf.tm_hour * 3600 + tm_buf.tm_min * 60 +
		       tm_buf.tm_sec) / 86400.0f;
}

struct ms_we_scene_prep *ms_we_scene_prep_create(const char *item_dir,
						 const char *assets_dir,
						 const char *preview_path)
{
	struct ms_we_scene_prep *prep;
	struct ms_we_scene *sc;
	size_t i;
	bool has_drawable = false;

	if (!item_dir || item_dir[0] == '\0')
		return NULL;
	sc = calloc(1, sizeof(*sc));
	if (!sc)
		return NULL;
	sc->ortho_w = 1920.0f;
	sc->ortho_h = 1080.0f;
	sc->persp_fov = 95.0f;
	sc->nearz = 0.01f;
	sc->farz = 10000.0f;
	sc->daytime = current_daytime_frac();
	sc->user_bools = g_hash_table_new_full(g_str_hash, g_str_equal,
					       g_free, NULL);
	sc->tex_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
					      g_free, free_gl_tex);

	if (ms_we_vfs_open(&sc->vfs, item_dir, assets_dir) == 0) {
		sc->vfs_open = true;
		load_project_user_bools(sc);
		load_scene_objects_cpu(sc);
		ms_we_vfs_close(&sc->vfs);
		sc->vfs_open = false;
	}
	/* user_bools 仅用于解析期可见性求值，加载完毕立即释放 */
	if (sc->user_bools) {
		g_hash_table_destroy(sc->user_bools);
		sc->user_bools = NULL;
	}
	for (i = 0; i < sc->obj_cnt; ++i) {
		if (sc->objs[i].visible &&
		    (sc->objs[i].is_image || sc->objs[i].is_particle)) {
			has_drawable = true;
			break;
		}
	}
	if (!has_drawable && preview_path)
		sc->fallback_tex = load_preview_fallback_cpu(preview_path);

	prep = calloc(1, sizeof(*prep));
	if (!prep) {
		ms_we_scene_destroy(sc);
		return NULL;
	}
	prep->sc = sc;
	return prep;
}

void ms_we_scene_prep_destroy(struct ms_we_scene_prep *prep)
{
	if (!prep)
		return;
	ms_we_scene_destroy(prep->sc);
	free(prep);
}

static bool init_quad_pipeline(struct ms_we_scene *sc)
{
	sc->quad_prog = link_we_program(base_quad_vert, base_quad_frag);
	if (!sc->quad_prog)
		return false;
	glGenVertexArrays(1, &sc->quad_vao);
	glGenBuffers(1, &sc->quad_vbo);
	glBindVertexArray(sc->quad_vao);
	glBindBuffer(GL_ARRAY_BUFFER, sc->quad_vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(unit_quad_verts),
		     unit_quad_verts, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
			      5 * sizeof(float), (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE,
			      5 * sizeof(float), (void *)(3 * sizeof(float)));
	glBindVertexArray(0);

	sc->q_loc_mvp = glGetUniformLocation(sc->quad_prog, "u_mvp");
	sc->q_loc_uvrect = glGetUniformLocation(sc->quad_prog, "u_uvrect");
	sc->q_loc_color = glGetUniformLocation(sc->quad_prog, "u_color");
	sc->q_loc_tex = glGetUniformLocation(sc->quad_prog, "u_tex");
	sc->q_loc_tex_fmt = glGetUniformLocation(sc->quad_prog, "u_tex_fmt");
	return true;
}

/*
 * upload_scene_gl_assets - 将后台准备好的 CPU 资产一次性上传至当前 GL 上下文
 *
 * 关键不变量：
 *   1. 每个纹理和 Puppet 网格上传后立即释放 CPU 像素/顶点缓冲，避免双份常驻。
 *   2. 特效 pass 无论着色器链接成功与否均释放 vert_src/frag_src；链接失败的
 *      pass 会释放 uvals 并原地紧缩 passes 数组，确保渲染循环不再遇到无效程序。
 */
static void upload_scene_gl_assets(struct ms_we_scene *sc)
{
	GHashTableIter it;
	gpointer k;
	gpointer v;
	size_t i;
	size_t p;

	g_hash_table_iter_init(&it, sc->tex_cache);
	while (g_hash_table_iter_next(&it, &k, &v))
		upload_tex_entry_gl(v);
	if (sc->fallback_tex)
		upload_tex_entry_gl(sc->fallback_tex);

	for (i = 0; i < sc->obj_cnt; ++i) {
		struct we_scene_obj *obj = &sc->objs[i];
		size_t out_p = 0;

		if (obj->puppet)
			ms_we_puppet_upload_gl(obj->puppet);
		for (p = 0; p < obj->pass_cnt; ++p) {
			struct we_effect_pass *ep = &obj->passes[p];

			if (ep->vert_src && ep->frag_src)
				ep->prog = link_we_program(ep->vert_src,
							   ep->frag_src);
			g_free(ep->vert_src);
			g_free(ep->frag_src);
			ep->vert_src = NULL;
			ep->frag_src = NULL;
			if (!ep->prog) {
				free(ep->uvals);
				ep->uvals = NULL;
				ep->uval_cnt = 0;
				continue;
			}
			cache_pass_std_locs(ep);
			if (out_p != p)
				obj->passes[out_p] = *ep;
			++out_p;
		}
		obj->pass_cnt = out_p;
	}
}

struct ms_we_scene *ms_we_scene_create_from_prep(struct ms_we_scene_prep *prep)
{
	struct ms_we_scene *sc;

	if (!prep || !prep->sc) {
		free(prep);
		return NULL;
	}
	sc = prep->sc;
	prep->sc = NULL;
	free(prep);

	if (!init_quad_pipeline(sc)) {
		ms_we_scene_destroy(sc);
		return NULL;
	}
	/* 按需初始化粒子与骨骼管线，无对应图层时不编译多余着色器与 VBO */
	if (sc->has_particles)
		ms_we_particle_gl_init(&sc->part_gl);
	if (sc->has_puppets)
		ms_we_puppet_gl_init(&sc->puppet_gl);
	upload_scene_gl_assets(sc);
	/* 全部 CPU 纹理与着色器源码已上传释放，立即收缩常驻堆内存 */
	ms_trim_heap();
	return sc;
}

struct ms_we_scene *ms_we_scene_create(const char *item_dir,
				       const char *assets_dir,
				       const char *preview_path)
{
	struct ms_we_scene_prep *prep;

	prep = ms_we_scene_prep_create(item_dir, assets_dir, preview_path);
	if (!prep)
		return NULL;
	return ms_we_scene_create_from_prep(prep);
}

/* -------- 场景帧渲染（Puppet 骨骼 + 挂点层级 + 池化特效 + 粒子） -------- */

/*
 * compute_world_matrix - 递归求值对象世界矩阵（含父节点与 Puppet 骨骼挂点）
 *
 * 矩阵乘序：world = parent_world * [attachment_bone_mat] * local_trs。
 * 任一祖先节点不可见或递归深度超过 WE_SCENE_PARENT_MAX（防循环父指针）时返回
 * false，调用方跳过该对象绘制。parent_idx 已在加载期预解析为 O(1) 数组下标。
 */
static bool compute_world_matrix(const struct ms_we_scene *sc,
				 const struct we_scene_obj *obj,
				 float out[16], int depth)
{
	float local[16];
	const struct we_scene_obj *par;
	float pmat[16];
	float att_m[16];

	if (!obj || !obj->visible || depth > WE_SCENE_PARENT_MAX)
		return false;
	mat4_trs(local, obj->origin, obj->angles, obj->scale);
	if (obj->parent_idx < 0 || (size_t)obj->parent_idx >= sc->obj_cnt) {
		memcpy(out, local, sizeof(local));
		return true;
	}
	par = &sc->objs[obj->parent_idx];
	if (!compute_world_matrix(sc, par, pmat, depth + 1))
		return false;
	if (obj->attachment[0] != '\0' && par->puppet &&
	    ms_we_puppet_attachment_mat(par->puppet, obj->attachment, att_m))
		mat4_mul(pmat, pmat, att_m);
	mat4_mul(out, pmat, local);
	return true;
}

static void draw_quad_tex(const struct ms_we_scene *sc, const float mvp[16],
			  GLuint tex_id, const float uvrect[4],
			  const float color[4], int tex_fmt)
{
	glUseProgram(sc->quad_prog);
	glUniformMatrix4fv(sc->q_loc_mvp, 1, GL_FALSE, mvp);
	glUniform4fv(sc->q_loc_uvrect, 1, uvrect);
	glUniform4fv(sc->q_loc_color, 1, color);
	glUniform1i(sc->q_loc_tex_fmt, tex_fmt);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex_id);
	glUniform1i(sc->q_loc_tex, 0);

	glBindVertexArray(sc->quad_vao);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBindVertexArray(0);
	glUseProgram(0);
}

static void compute_tex_uvrect(const struct we_gl_tex *t, float time_sec,
			       float uvrect[4])
{
	if (t->frame_cnt > 0 && t->tex_w > 0 && t->tex_h > 0) {
		uint32_t idx = 0;
		const struct ms_we_sprite_frame *fr;

		if (t->total_anim_t > 0.001f) {
			float tm = fmodf(time_sec, t->total_anim_t);
			float acc = 0.0f;

			for (idx = 0; idx + 1 < t->frame_cnt; ++idx) {
				acc += t->frames[idx].frametime > 0.0f ?
				       t->frames[idx].frametime : 0.05f;
				if (tm < acc)
					break;
			}
		}
		fr = &t->frames[idx];
		uvrect[0] = fr->x / (float)t->tex_w;
		uvrect[1] = fr->y / (float)t->tex_h;
		uvrect[2] = fr->wx / (float)t->tex_w;
		uvrect[3] = fr->hy / (float)t->tex_h;
		return;
	}
	uvrect[0] = 0.0f;
	uvrect[1] = 0.0f;
	uvrect[2] = t->tex_w > 0 ? (float)t->img_w / (float)t->tex_w : 1.0f;
	uvrect[3] = t->tex_h > 0 ? (float)t->img_h / (float)t->tex_h : 1.0f;
}

/*
 * bind_effect_pass_textures - 绑定特效通道的全部纹理槽位与分辨率四元组
 *
 * 槽位约定（对齐 WE 着色器）：
 *   - 槽 0 固定绑定上一轮乒乓 FBO 输出纹理（当前图层内容）。
 *   - 槽 1..N 若声明为 "_rt_FullFrameBuffer"，绑定场景主 FBO 实时背景纹理，
 *     供折射、水面反射等后处理着色器采样；否则绑定通道自带噪点/遮罩纹理。
 *   - g_TextureResolutionN 传入 (tex_w, tex_h, img_w, img_h)，用于非 2 的幂补边
 *     纹理的 UV 换算。
 */
static void bind_effect_pass_textures(const struct ms_we_scene *sc,
				      const struct we_effect_pass *ep,
				      GLuint src_tex, int pw, int ph)
{
	int slot;

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, src_tex);
	if (ep->loc_tex[0] >= 0)
		glUniform1i(ep->loc_tex[0], 0);
	if (ep->loc_tres[0] >= 0)
		glUniform4f(ep->loc_tres[0], (float)pw, (float)ph,
			    (float)pw, (float)ph);

	for (slot = 1; slot < MS_WE_MAX_TEX_SLOTS; ++slot) {
		GLuint tid = 0;
		float tw = 1.0f;
		float th = 1.0f;
		float iw = 1.0f;
		float ih = 1.0f;

		if (ep->tex_is_fb[slot]) {
			tid = sc->main_tex;
			tw = (float)sc->main_w;
			th = (float)sc->main_h;
			iw = tw;
			ih = th;
		} else if (ep->texs[slot] && ep->texs[slot]->id) {
			tid = ep->texs[slot]->id;
			tw = (float)ep->texs[slot]->tex_w;
			th = (float)ep->texs[slot]->tex_h;
			iw = (float)ep->texs[slot]->img_w;
			ih = (float)ep->texs[slot]->img_h;
		}
		if (!tid)
			continue;
		glActiveTexture(GL_TEXTURE0 + (GLenum)slot);
		glBindTexture(GL_TEXTURE_2D, tid);
		if (ep->loc_tex[slot] >= 0)
			glUniform1i(ep->loc_tex[slot], slot);
		if (ep->loc_tres[slot] >= 0)
			glUniform4f(ep->loc_tres[slot], tw, th, iw, ih);
	}
}

static void run_one_effect_pass(const struct ms_we_scene *sc,
				const struct we_pp_slot *sl,
				const struct we_effect_pass *ep,
				const float pass_mvp[16], int src_idx)
{
	static const float zeros[16] = { 0 };
	int dst = 1 - src_idx;
	size_t u;

	glBindFramebuffer(GL_FRAMEBUFFER, sl->fbo[dst]);
	glViewport(0, 0, sl->w, sl->h);
	glDisable(GL_BLEND);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	glUseProgram(ep->prog);
	if (ep->loc_mvp >= 0)
		glUniformMatrix4fv(ep->loc_mvp, 1, GL_FALSE, pass_mvp);
	if (ep->loc_time >= 0)
		glUniform1f(ep->loc_time, sc->time);
	if (ep->loc_daytime >= 0)
		glUniform1f(ep->loc_daytime, sc->daytime);
	if (ep->loc_screen >= 0)
		glUniform3f(ep->loc_screen, (float)sc->main_w,
			    (float)sc->main_h,
			    (float)sc->main_w / (float)sc->main_h);
	if (ep->loc_pointer >= 0)
		glUniform2f(ep->loc_pointer, 0.5f, 0.5f);
	if (ep->loc_bright >= 0)
		glUniform1f(ep->loc_bright, 1.0f);
	if (ep->loc_ualpha >= 0)
		glUniform1f(ep->loc_ualpha, 1.0f);
	if (ep->loc_color4 >= 0)
		glUniform4f(ep->loc_color4, 1.0f, 1.0f, 1.0f, 1.0f);
	if (ep->loc_audio_l >= 0)
		glUniform1fv(ep->loc_audio_l, 16, zeros);
	if (ep->loc_audio_r >= 0)
		glUniform1fv(ep->loc_audio_r, 16, zeros);

	bind_effect_pass_textures(sc, ep, sl->tex[src_idx], sl->w, sl->h);
	for (u = 0; u < ep->uval_cnt; ++u) {
		const struct we_uniform_val *uv = &ep->uvals[u];

		if (uv->loc < 0)
			continue;
		if (uv->comps == 1)
			glUniform1f(uv->loc, uv->val[0]);
		else if (uv->comps == 2)
			glUniform2fv(uv->loc, 1, uv->val);
		else if (uv->comps == 3)
			glUniform3fv(uv->loc, 1, uv->val);
		else if (uv->comps == 4)
			glUniform4fv(uv->loc, 1, uv->val);
	}

	glBindVertexArray(sc->quad_vao);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBindVertexArray(0);
	glUseProgram(0);
}

/*
 * run_effect_chain - 在尺寸池化乒乓 FBO 上按序执行多通道特效着色器
 *
 * 按显示视口相对场景正交画布的比例自动缩放中间 FBO 尺寸，在保证屏幕清晰度
 * 的前提下大幅降低 4K 场景片元填充开销，且池化复用彻底杜绝逐帧重分配卡顿。
 */
static GLuint run_effect_chain(struct ms_we_scene *sc,
			       const struct we_scene_obj *obj)
{
	float sx = sc->ortho_w > 0.0f ?
		   (float)sc->main_w / sc->ortho_w : 1.0f;
	float sy = sc->ortho_h > 0.0f ?
		   (float)sc->main_h / sc->ortho_h : 1.0f;
	float sc_f = sx > sy ? sx : sy;
	int pw;
	int ph;
	struct we_pp_slot *sl;
	float pass_mvp[16];
	float uvrect[4];
	float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	int src = 0;
	size_t p;

	if (sc_f > 1.0f)
		sc_f = 1.0f;
	pw = (int)((float)obj->base_tex->img_w * sc_f + 0.5f);
	ph = (int)((float)obj->base_tex->img_h * sc_f + 0.5f);
	sl = acquire_pp_slot(sc, pw, ph);
	if (!sl)
		return obj->base_tex->id;

	mat4_identity(pass_mvp);
	pass_mvp[0] = 2.0f;
	pass_mvp[5] = -2.0f;

	glBindFramebuffer(GL_FRAMEBUFFER, sl->fbo[0]);
	glViewport(0, 0, sl->w, sl->h);
	glDisable(GL_BLEND);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	compute_tex_uvrect(obj->base_tex, sc->time, uvrect);
	draw_quad_tex(sc, pass_mvp, obj->base_tex->id, uvrect, white,
		      (int)obj->base_tex->fmt);

	for (p = 0; p < obj->pass_cnt; ++p) {
		run_one_effect_pass(sc, sl, &obj->passes[p], pass_mvp, src);
		src = 1 - src;
	}
	return sl->tex[src];
}

static void render_fallback_cover(const struct ms_we_scene *sc,
				  int view_w, int view_h)
{
	float mvp[16];
	float uvrect[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
	float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	float ta = (float)sc->fallback_tex->img_w /
		   (float)sc->fallback_tex->img_h;
	float va = (float)view_w / (float)view_h;

	if (ta > va) {
		uvrect[2] = va / ta;
		uvrect[0] = (1.0f - uvrect[2]) * 0.5f;
	} else {
		uvrect[3] = ta / va;
		uvrect[1] = (1.0f - uvrect[3]) * 0.5f;
	}
	mat4_identity(mvp);
	mvp[0] = 2.0f;
	mvp[5] = 2.0f;
	glDisable(GL_BLEND);
	draw_quad_tex(sc, mvp, sc->fallback_tex->id, uvrect, white,
		      MS_WE_TEX_RGBA8);
}

static void compute_scene_proj(const struct ms_we_scene *sc,
			       int view_w, int view_h, float proj[16])
{
	float sa = sc->ortho_w / sc->ortho_h;
	float va = (float)view_w / (float)view_h;
	float l = 0.0f;
	float r = sc->ortho_w;
	float b = 0.0f;
	float t = sc->ortho_h;

	if (sa > va) {
		float vis_w = sc->ortho_h * va;

		l = (sc->ortho_w - vis_w) * 0.5f;
		r = l + vis_w;
	} else {
		float vis_h = sc->ortho_w / va;

		b = (sc->ortho_h - vis_h) * 0.5f;
		t = b + vis_h;
	}
	mat4_ortho(proj, l, r, b, t);
}

/*
 * compute_scene_persp_vp - 构建 3D 透视粒子专用 View-Projection 矩阵
 *
 * 相机位于正交画布中心前方 z = +1000 处并沿 -Z 观察画布（与 vivid 对齐）。
 * 当场景未显式指定 persp_fov 时，根据 cover 裁切后的可见高度 framed_h 反推
 * fov = 2 * atan(framed_h / 2000)，保证 z = 0 平面上的透视粒子与 2D 图层严格
 * 一比一重合。
 */
static void compute_scene_persp_vp(const struct ms_we_scene *sc,
				   int view_w, int view_h, float vp[16])
{
	float aspect = (float)view_w / (float)view_h;
	float sa = sc->ortho_w / sc->ortho_h;
	float framed_h = (aspect > sa) ? (sc->ortho_w / aspect) : sc->ortho_h;
	float fov_deg = sc->persp_fov;
	float fov_rad;
	float f;
	float n = sc->nearz;
	float far_p = sc->farz;
	float pmat[16];
	float vmat[16];

	if (fov_deg <= 0.001f || fov_deg >= 179.0f)
		fov_deg = atanf(framed_h / 2000.0f) * 2.0f * 57.2957795f;
	fov_rad = fov_deg * 0.0174532925f;
	f = 1.0f / tanf(fov_rad * 0.5f);

	memset(pmat, 0, sizeof(pmat));
	pmat[0] = f / aspect;
	pmat[5] = f;
	pmat[10] = -(far_p + n) / (far_p - n);
	pmat[11] = -1.0f;
	pmat[14] = -(2.0f * far_p * n) / (far_p - n);

	/* 透视粒子相机位于画布中心前方 z=+1000，朝向 -Z（对齐 vivid） */
	mat4_identity(vmat);
	vmat[12] = -sc->ortho_w * 0.5f;
	vmat[13] = -sc->ortho_h * 0.5f;
	vmat[14] = -1000.0f;
	mat4_mul(vp, pmat, vmat);
}

static void render_scene_object(struct ms_we_scene *sc,
				struct we_scene_obj *obj,
				const float proj[16],
				const float persp_vp[16], float dt)
{
	float world[16];
	float mvp[16];

	if (!compute_world_matrix(sc, obj, world, 0))
		return;
	if (obj->is_image && obj->base_tex && obj->base_tex->id) {
		float uvrect[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
		float col[4] = { obj->color[0], obj->color[1],
				 obj->color[2], obj->alpha };
		GLuint tid = obj->base_tex->id;
		int tfmt = (int)obj->base_tex->fmt;

		if (obj->pass_cnt > 0) {
			tid = run_effect_chain(sc, obj);
			tfmt = MS_WE_TEX_RGBA8;
			glBindFramebuffer(GL_FRAMEBUFFER, sc->main_fbo);
			glViewport(0, 0, sc->main_w, sc->main_h);
		} else {
			compute_tex_uvrect(obj->base_tex, sc->time, uvrect);
		}
		apply_blend_mode(obj->blend);
		if (obj->puppet) {
			mat4_mul(mvp, proj, world);
			ms_we_puppet_draw(obj->puppet, &sc->puppet_gl, mvp,
					  tid, tfmt, col);
		} else {
			float sz_m[16];
			float q_world[16];

			mat4_identity(sz_m);
			sz_m[0] = obj->size[0];
			sz_m[5] = obj->size[1];
			sz_m[12] = obj->align_x * obj->size[0];
			sz_m[13] = obj->align_y * obj->size[1];
			mat4_mul(q_world, world, sz_m);
			mat4_mul(mvp, proj, q_world);
			draw_quad_tex(sc, mvp, tid, uvrect, col, tfmt);
		}
	} else if (obj->is_particle && obj->emitter) {
		const float *vp = ms_we_emitter_is_perspective(obj->emitter) ?
				  persp_vp : proj;

		mat4_mul(mvp, vp, world);
		ms_we_emitter_step_and_draw(obj->emitter, &sc->part_gl,
					    dt, mvp, obj->alpha);
	}
}

/*
 * ms_we_scene_render - 执行单帧 Wallpaper Engine 场景合成并输出至目标 FBO
 *
 * 渲染管线步骤：
 *   1. 将帧间隔 dt 钳制在 [0, 0.05] 秒，避免切屏/休眠唤醒后粒子与特效单步爆冲。
 *   2. 若处于静态预览图回退模式，直接铺满封面纹理并返回。
 *   3. 仅在 has_puppets 为真时求值骨骼，保证挂点子对象读到本帧最新姿态。
 *   4. 所有图层按景深顺序合成到离屏 main_fbo（供 _rt_FullFrameBuffer 采样及
 *      模板裁剪），最终垂直翻转 V 坐标 blit 回 GtkGLArea 帧缓冲。
 */
void ms_we_scene_render(struct ms_we_scene *sc, float dt,
			int view_w, int view_h)
{
	GLint target_fbo = 0;
	float proj[16];
	float persp_vp[16];
	float blit_mvp[16];
	float uvrect[4] = { 0.0f, 1.0f, 1.0f, -1.0f };
	float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	size_t i;

	if (!sc || view_w <= 0 || view_h <= 0)
		return;
	if (dt < 0.0f)
		dt = 0.0f;
	if (dt > 0.05f)
		dt = 0.05f;
	sc->time += dt;
	sc->daytime_acc += dt;
	if (sc->daytime_acc >= 1.0f) {
		sc->daytime = current_daytime_frac();
		sc->daytime_acc = 0.0f;
	}

	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &target_fbo);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);

	if (sc->fallback_tex && sc->fallback_tex->id) {
		glViewport(0, 0, view_w, view_h);
		render_fallback_cover(sc, view_w, view_h);
		return;
	}
	if (!ensure_main_fbo(sc, view_w, view_h)) {
		glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)target_fbo);
		return;
	}

	/* 仅在存在 Puppet 时求值骨骼，确保子对象挂点矩阵为最新帧状态 */
	if (sc->has_puppets) {
		for (i = 0; i < sc->obj_cnt; ++i) {
			struct we_scene_obj *obj = &sc->objs[i];

			if (obj->puppet)
				ms_we_puppet_eval(obj->puppet, sc->time,
						  obj->anim_id, obj->anim_rate,
						  obj->has_anim);
		}
	}

	compute_scene_proj(sc, view_w, view_h, proj);
	if (sc->has_particles)
		compute_scene_persp_vp(sc, view_w, view_h, persp_vp);
	else
		mat4_identity(persp_vp);
	glBindFramebuffer(GL_FRAMEBUFFER, sc->main_fbo);
	glViewport(0, 0, sc->main_w, sc->main_h);
	glClearColor(sc->clear_col[0], sc->clear_col[1], sc->clear_col[2],
		     1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	for (i = 0; i < sc->obj_cnt; ++i)
		render_scene_object(sc, &sc->objs[i], proj, persp_vp, dt);

	/* 将主 FBO 呈现回 GtkGLArea 帧缓冲（v=1 为顶边，需垂直翻转） */
	mat4_identity(blit_mvp);
	blit_mvp[0] = 2.0f;
	blit_mvp[5] = 2.0f;
	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)target_fbo);
	glViewport(0, 0, view_w, view_h);
	glDisable(GL_BLEND);
	draw_quad_tex(sc, blit_mvp, sc->main_tex, uvrect, white,
		      MS_WE_TEX_RGBA8);
}

bool ms_we_scene_is_static(const struct ms_we_scene *sc)
{
	return sc && sc->fallback_tex != NULL;
}

void ms_we_scene_destroy(struct ms_we_scene *sc)
{
	size_t i;
	size_t p;

	if (!sc)
		return;
	for (i = 0; i < sc->obj_cnt; ++i) {
		for (p = 0; p < sc->objs[i].pass_cnt; ++p) {
			g_free(sc->objs[i].passes[p].vert_src);
			g_free(sc->objs[i].passes[p].frag_src);
			free(sc->objs[i].passes[p].uvals);
			if (sc->objs[i].passes[p].prog)
				glDeleteProgram(sc->objs[i].passes[p].prog);
		}
		free(sc->objs[i].passes);
		ms_we_puppet_destroy(sc->objs[i].puppet);
		ms_we_emitter_destroy(sc->objs[i].emitter);
	}
	free(sc->objs);
	ms_we_puppet_gl_destroy(&sc->puppet_gl);
	ms_we_particle_gl_destroy(&sc->part_gl);
	free_gl_tex(sc->fallback_tex);
	if (sc->tex_cache)
		g_hash_table_destroy(sc->tex_cache);
	if (sc->user_bools)
		g_hash_table_destroy(sc->user_bools);
	if (sc->quad_vbo)
		glDeleteBuffers(1, &sc->quad_vbo);
	if (sc->quad_vao)
		glDeleteVertexArrays(1, &sc->quad_vao);
	if (sc->quad_prog)
		glDeleteProgram(sc->quad_prog);
	if (sc->main_ds_rbo)
		glDeleteRenderbuffers(1, &sc->main_ds_rbo);
	if (sc->main_tex)
		glDeleteTextures(1, &sc->main_tex);
	if (sc->main_fbo)
		glDeleteFramebuffers(1, &sc->main_fbo);
	for (i = 0; i < sc->pp_cnt; ++i) {
		if (sc->pp_pool[i].tex[0])
			glDeleteTextures(1, &sc->pp_pool[i].tex[0]);
		if (sc->pp_pool[i].tex[1])
			glDeleteTextures(1, &sc->pp_pool[i].tex[1]);
		if (sc->pp_pool[i].fbo[0])
			glDeleteFramebuffers(1, &sc->pp_pool[i].fbo[0]);
		if (sc->pp_pool[i].fbo[1])
			glDeleteFramebuffers(1, &sc->pp_pool[i].fbo[1]);
	}
	if (sc->vfs_open)
		ms_we_vfs_close(&sc->vfs);
	free(sc);
	ms_trim_heap();
}
