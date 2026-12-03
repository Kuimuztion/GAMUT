/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * we_puppet.c - Wallpaper Engine MDLV0023 骨骼蒙皮网格解析与模板裁剪渲染器
 *
 * 二进制解析范围：
 *   - MDLV 蒙皮顶点/三角形索引与子网格分组（识别眼珠等被遮罩裁剪的子层）。
 *   - MDLS 骨骼层级绑定姿态矩阵与逆绑定矩阵、MDAT 子对象骨骼挂点矩阵。
 *   - MDLA 关键帧动画（支持单帧/镜像乒乓循环插值与每秒速率缩放）。
 * 渲染特性：GPU 4 骨骼线性混合蒙皮 (LBS)，对带遮罩的眼部图层自动启用
 * GL_STENCIL_TEST 先写裁剪模板再绘制虹膜/瞳孔，还原精细眨眼与视线动画。
 */
#include <glib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "we_puppet.h"

#define WE_MDL_VFLAGS_SKINNED	0x0180000fU
#define WE_MDL_VERT_STRIDE	80U

/* 上传至 GPU 的紧凑蒙皮顶点：pos(3) + uv(2) + bidx(4) + bwt(4) = 52B */
struct puppet_gpu_vert {
	float	pos[3];
	float	uv[2];
	float	bidx[4];
	float	bwt[4];
};

/* 单个渲染子网格切片：clipped=true 表示绘制前需受模板缓冲裁剪（如眼球） */
struct puppet_submesh {
	uint32_t	bone_id;
	uint32_t	idx_off;
	uint32_t	idx_cnt;
	bool		clipped;
};

/* 单根骨骼的绑定态与逐帧运行时蒙皮矩阵（skin = pose_world * inv_bind） */
struct puppet_bone {
	int32_t	parent;
	float	bind_local[16];
	float	bind_world[16];
	float	inv_bind[16];
	float	pose_world[16];
	float	skin[16];
};

/* MDAT 挂点定义：允许其他场景对象（发饰/粒子）锚定在指定骨骼坐标系上运动 */
struct puppet_attach {
	uint16_t	bone_idx;
	char		name[64];
	float		local[16];
};

struct puppet_anim_frame {
	float	pos[3];
	float	rot[3];
	float	scale[3];
};

struct puppet_anim {
	int32_t				id;
	float				fps;
	uint32_t			nframes;
	uint32_t			nbones;
	bool				mirror;
	bool				single;
	/* 按 [bone * stride + frame] 扁平存储 */
	uint32_t			stride;
	struct puppet_anim_frame	*frames;
};

struct ms_we_puppet {
	struct puppet_gpu_vert	*verts;
	uint32_t		nverts;
	uint16_t		*indices;
	uint32_t		nindices;

	struct puppet_submesh	subs[MS_WE_PUPPET_MAX_SUBS];
	uint32_t		nsub;
	uint32_t		min_clipped;
	bool			has_clipping;
	struct ms_we_tex	clip_tex_cpu;
	bool			has_clip_cpu;
	GLuint			clip_tex_gl;

	struct puppet_bone	bones[MS_WE_PUPPET_MAX_BONES];
	uint32_t		nbones;
	struct puppet_attach	atts[MS_WE_PUPPET_MAX_ATTS];
	uint32_t		natts;

	struct puppet_anim	*anims;
	uint32_t		nanims;

	GLuint			vao;
	GLuint			vbo;
	GLuint			ebo;
	bool			gl_ready;
};

static const char puppet_vert_src[] =
	"#version 330 core\n"
	"layout(location = 0) in vec3 a_pos;\n"
	"layout(location = 1) in vec2 a_uv;\n"
	"layout(location = 2) in vec4 a_bidx;\n"
	"layout(location = 3) in vec4 a_bwt;\n"
	"uniform mat4 u_mvp;\n"
	"uniform mat4 u_bones[64];\n"
	"out vec2 v_uv;\n"
	"void main() {\n"
	"  int i0 = clamp(int(a_bidx.x + 0.5), 0, 63);\n"
	"  int i1 = clamp(int(a_bidx.y + 0.5), 0, 63);\n"
	"  int i2 = clamp(int(a_bidx.z + 0.5), 0, 63);\n"
	"  int i3 = clamp(int(a_bidx.w + 0.5), 0, 63);\n"
	"  float wsum = a_bwt.x + a_bwt.y + a_bwt.z + a_bwt.w;\n"
	"  vec4 p = vec4(a_pos, 1.0);\n"
	"  vec4 sp;\n"
	"  if (wsum > 0.0001) {\n"
	"    sp = (u_bones[i0] * p) * a_bwt.x +\n"
	"         (u_bones[i1] * p) * a_bwt.y +\n"
	"         (u_bones[i2] * p) * a_bwt.z +\n"
	"         (u_bones[i3] * p) * a_bwt.w;\n"
	"  } else {\n"
	"    sp = p;\n"
	"  }\n"
	"  v_uv = a_uv;\n"
	"  gl_Position = u_mvp * vec4(sp.xyz, 1.0);\n"
	"}\n";

static const char puppet_frag_src[] =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 frag_color;\n"
	"uniform sampler2D u_tex;\n"
	"uniform sampler2D u_mask;\n"
	"uniform vec4 u_color;\n"
	"uniform int u_tex_fmt;\n"
	"uniform int u_mask_pass;\n"
	"void main() {\n"
	"  if (u_mask_pass != 0) {\n"
	"    float m = texture(u_mask, v_uv).r;\n"
	"    if (m < 0.25)\n"
	"      discard;\n"
	"    frag_color = vec4(1.0);\n"
	"    return;\n"
	"  }\n"
	"  vec4 t = texture(u_tex, v_uv);\n"
	"  if (u_tex_fmt == 8)\n"
	"    t = vec4(t.rrr, t.g);\n"
	"  else if (u_tex_fmt == 9)\n"
	"    t = vec4(1.0, 1.0, 1.0, t.r);\n"
	"  frag_color = t * u_color;\n"
	"}\n";

/* ---------- 4x4 列主序矩阵与字节读取工具 ---------- */

static void pmat_ident(float m[16])
{
	memset(m, 0, sizeof(float) * 16);
	m[0] = 1.0f;
	m[5] = 1.0f;
	m[10] = 1.0f;
	m[15] = 1.0f;
}

static void pmat_mul(float out[16], const float a[16], const float b[16])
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

/* 通用 4x4 仿射矩阵求逆（适配平移、旋转、非均匀缩放骨骼） */
static void pmat_inv_affine(float out[16], const float m[16])
{
	float a00 = m[0], a01 = m[4], a02 = m[8];
	float a10 = m[1], a11 = m[5], a12 = m[9];
	float a20 = m[2], a21 = m[6], a22 = m[10];
	float c00 = a11 * a22 - a12 * a21;
	float c01 = -(a10 * a22 - a12 * a20);
	float c02 = a10 * a21 - a11 * a20;
	float det = a00 * c00 + a01 * c01 + a02 * c02;
	float invd;
	float tx = m[12];
	float ty = m[13];
	float tz = m[14];

	if (fabsf(det) < 1e-8f) {
		pmat_ident(out);
		return;
	}
	invd = 1.0f / det;
	pmat_ident(out);
	out[0] = c00 * invd;
	out[1] = c01 * invd;
	out[2] = c02 * invd;
	out[4] = -(a01 * a22 - a02 * a21) * invd;
	out[5] = (a00 * a22 - a02 * a20) * invd;
	out[6] = -(a00 * a21 - a01 * a20) * invd;
	out[8] = (a01 * a12 - a02 * a11) * invd;
	out[9] = -(a00 * a12 - a02 * a10) * invd;
	out[10] = (a00 * a11 - a01 * a10) * invd;
	out[12] = -(out[0] * tx + out[4] * ty + out[8] * tz);
	out[13] = -(out[1] * tx + out[5] * ty + out[9] * tz);
	out[14] = -(out[2] * tx + out[6] * ty + out[10] * tz);
}

static void pmat_trs(float out[16], const float p[3], const float r[3],
		     const float s[3])
{
	float cx = cosf(r[0]), sx = sinf(r[0]);
	float cy = cosf(r[1]), sy = sinf(r[1]);
	float cz = cosf(r[2]), sz = sinf(r[2]);
	float r00 = cz * cy;
	float r01 = cz * sy * sx - sz * cx;
	float r02 = cz * sy * cx + sz * sx;
	float r10 = sz * cy;
	float r11 = sz * sy * sx + cz * cx;
	float r12 = sz * sy * cx - cz * sx;
	float r20 = -sy;
	float r21 = cy * sx;
	float r22 = cy * cx;

	pmat_ident(out);
	out[0] = r00 * s[0];
	out[1] = r10 * s[0];
	out[2] = r20 * s[0];
	out[4] = r01 * s[1];
	out[5] = r11 * s[1];
	out[6] = r21 * s[1];
	out[8] = r02 * s[2];
	out[9] = r12 * s[2];
	out[10] = r22 * s[2];
	out[12] = p[0];
	out[13] = p[1];
	out[14] = p[2];
}

static uint16_t rd_u16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static uint32_t rd_u32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static int32_t rd_i32(const uint8_t *p)
{
	int32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static float rd_f32(const uint8_t *p)
{
	float v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static bool skip_cstr(const uint8_t *buf, size_t len, size_t *off,
		      char *dst, size_t cap)
{
	size_t s = *off;
	size_t e = s;

	while (e < len && buf[e] != 0)
		++e;
	if (e >= len)
		return false;
	if (dst && cap > 0) {
		size_t n = e - s;

		if (n >= cap)
			n = cap - 1;
		memcpy(dst, buf + s, n);
		dst[n] = '\0';
	}
	*off = e + 1;
	return true;
}

static ssize_t find_tag(const uint8_t *buf, size_t len, size_t from,
			const char tag[4])
{
	size_t i;

	if (len < 9 || from + 9 > len)
		return -1;
	for (i = from; i + 9 <= len; ++i) {
		if (memcmp(buf + i, tag, 4) == 0 && buf[i + 8] == 0)
			return (ssize_t)i;
	}
	return -1;
}

/* ---------- MDLV0023 分区解析（网格/子网遮罩/骨骼/挂点/动画） ---------- */

static bool parse_mesh_and_masks(const struct ms_we_vfs *vfs,
				 const uint8_t *raw, size_t len,
				 struct ms_we_puppet *p, size_t *after_mesh)
{
	size_t off = 9 + 12;
	uint32_t vflags;
	uint32_t vbytes;
	uint32_t ibytes;
	uint32_t i;
	uint8_t has_alt;
	uint8_t has_sub;
	char clip_rel[300] = "";

	if (off >= len || !skip_cstr(raw, len, &off, NULL, 0))
		return false;
	/* 跳过 7 个保留 uint32 字段，读取顶点标志与顶点字节数 */
	if (off + 36 > len)
		return false;
	vflags = rd_u32(raw + off + 28);
	vbytes = rd_u32(raw + off + 32);
	off += 36;
	if (vflags != WE_MDL_VFLAGS_SKINNED ||
	    vbytes == 0 || (vbytes % WE_MDL_VERT_STRIDE) != 0 ||
	    off + vbytes + 4 > len)
		return false;

	p->nverts = vbytes / WE_MDL_VERT_STRIDE;
	p->verts = calloc(p->nverts, sizeof(*p->verts));
	if (!p->verts)
		return false;
	for (i = 0; i < p->nverts; ++i) {
		const uint8_t *vs = raw + off + (size_t)i * WE_MDL_VERT_STRIDE;
		struct puppet_gpu_vert *vd = &p->verts[i];

		vd->pos[0] = rd_f32(vs + 0);
		vd->pos[1] = rd_f32(vs + 4);
		vd->pos[2] = rd_f32(vs + 8);
		vd->bidx[0] = (float)rd_u32(vs + 40);
		vd->bidx[1] = (float)rd_u32(vs + 44);
		vd->bidx[2] = (float)rd_u32(vs + 48);
		vd->bidx[3] = (float)rd_u32(vs + 52);
		vd->bwt[0] = rd_f32(vs + 56);
		vd->bwt[1] = rd_f32(vs + 60);
		vd->bwt[2] = rd_f32(vs + 64);
		vd->bwt[3] = rd_f32(vs + 68);
		vd->uv[0] = rd_f32(vs + 72);
		vd->uv[1] = rd_f32(vs + 76);
	}
	off += vbytes;

	ibytes = rd_u32(raw + off);
	off += 4;
	if (ibytes == 0 || (ibytes % 2) != 0 || off + ibytes > len)
		return false;
	p->nindices = ibytes / 2U;
	p->indices = malloc(ibytes);
	if (!p->indices)
		return false;
	memcpy(p->indices, raw + off, ibytes);
	/* 校验三角形索引不越界，防止损坏 .mdl 引发 GPU 顶点缓冲越界读 */
	for (i = 0; i < p->nindices; ++i) {
		if (p->indices[i] >= p->nverts)
			return false;
	}
	off += ibytes;

	/* 跳过可选的原始未组装顶点位置表（alt_pos） */
	if (off < len) {
		has_alt = raw[off++];
		if (has_alt && off + 8 <= len) {
			uint32_t abytes = rd_u32(raw + off + 4);

			off += 8;
			if (off + abytes <= len)
				off += abytes;
		}
	}

	/* 解析子网格渲染范围（控制眼球/眼白/睫毛/眉毛的绘制次序） */
	if (off + 5 <= len) {
		has_sub = raw[off++];
		if (has_sub) {
			uint32_t sbytes = rd_u32(raw + off);
			uint32_t nsub = sbytes / 16U;

			off += 4;
			if (off + sbytes <= len) {
				for (i = 0; i < nsub &&
				     i < MS_WE_PUPPET_MAX_SUBS; ++i) {
					const uint8_t *sb = raw + off +
							    (size_t)i * 16U;

					p->subs[i].bone_id = rd_u32(sb + 0);
					p->subs[i].idx_off = rd_u32(sb + 8);
					p->subs[i].idx_cnt = rd_u32(sb + 12);
				}
				p->nsub = nsub < MS_WE_PUPPET_MAX_SUBS ?
					  nsub : MS_WE_PUPPET_MAX_SUBS;
				off += sbytes;
			}
		}
	}

	/* 解析裁剪遮罩表（如眼珠受限于眼白形状，眨眼时自动隐匿） */
	p->min_clipped = p->nsub;
	if (off + 4 <= len) {
		uint32_t nmasks = rd_u32(raw + off);

		off += 4;
		for (i = 0; i < nmasks && i < MS_WE_PUPPET_MAX_MASKS; ++i) {
			char mpath[256];
			uint32_t tgt;

			if (off + 8 > len)
				break;
			off += 8;
			if (!skip_cstr(raw, len, &off, mpath, sizeof(mpath)))
				break;
			if (off + 24 > len)
				break;
			tgt = rd_u32(raw + off + 8);
			off += 24;
			if (tgt < p->nsub) {
				p->subs[tgt].clipped = true;
				if (tgt < p->min_clipped)
					p->min_clipped = tgt;
				p->has_clipping = true;
			}
			if (clip_rel[0] == '\0' && mpath[0] != '\0')
				snprintf(clip_rel, sizeof(clip_rel),
					 "materials/%s.tex", mpath);
		}
	}

	if (p->has_clipping && clip_rel[0] != '\0') {
		uint8_t *mraw = NULL;
		size_t mlen = 0;

		if (ms_we_vfs_read(vfs, clip_rel, &mraw, &mlen) == 0) {
			if (ms_we_tex_decode(mraw, mlen,
					     &p->clip_tex_cpu) == 0)
				p->has_clip_cpu = true;
			free(mraw);
		}
	}
	*after_mesh = off;
	return true;
}

static void parse_skeleton(const uint8_t *raw, size_t len, size_t from,
			   struct ms_we_puppet *p, size_t *end_out)
{
	ssize_t pos = find_tag(raw, len, from, "MDLS");
	size_t off;
	uint32_t end_off;
	uint32_t nbones;
	uint32_t i;

	if (pos < 0 || (size_t)pos + 17 > len)
		return;
	off = (size_t)pos + 9;
	end_off = rd_u32(raw + off);
	nbones = rd_u32(raw + off + 4);
	off += 8;

	for (i = 0; i < nbones; ++i) {
		int32_t par;
		uint32_t msz;

		if (!skip_cstr(raw, len, &off, NULL, 0) || off + 12 > len)
			break;
		par = rd_i32(raw + off + 4);
		msz = rd_u32(raw + off + 8);
		off += 12;
		if (off + msz > len)
			break;
		if (i < MS_WE_PUPPET_MAX_BONES) {
			struct puppet_bone *b = &p->bones[i];

			b->parent = par;
			if (msz >= 64)
				memcpy(b->bind_local, raw + off, 64);
			else
				pmat_ident(b->bind_local);
			if (par >= 0 && (uint32_t)par < i)
				pmat_mul(b->bind_world,
					 p->bones[par].bind_world,
					 b->bind_local);
			else
				memcpy(b->bind_world, b->bind_local, 64);
			pmat_inv_affine(b->inv_bind, b->bind_world);
			memcpy(b->pose_world, b->bind_world, 64);
			pmat_ident(b->skin);
			p->nbones = i + 1;
		}
		off += msz;
		if (!skip_cstr(raw, len, &off, NULL, 0))
			break;
	}
	if (end_off > (size_t)pos && end_off <= len)
		*end_out = end_off;
	else
		*end_out = off;
}

static void parse_attachments(const uint8_t *raw, size_t len, size_t from,
			      struct ms_we_puppet *p, size_t *end_out)
{
	ssize_t pos = find_tag(raw, len, from, "MDAT");
	size_t off;
	uint32_t end_off;
	uint16_t natt;
	uint16_t i;

	if (pos < 0 || (size_t)pos + 15 > len)
		return;
	off = (size_t)pos + 9;
	end_off = rd_u32(raw + off);
	natt = rd_u16(raw + off + 4);
	off += 6;

	for (i = 0; i < natt && p->natts < MS_WE_PUPPET_MAX_ATTS; ++i) {
		struct puppet_attach *a = &p->atts[p->natts];

		if (off + 2 > len)
			break;
		a->bone_idx = rd_u16(raw + off);
		off += 2;
		if (!skip_cstr(raw, len, &off, a->name, sizeof(a->name)))
			break;
		if (off + 64 > len)
			break;
		memcpy(a->local, raw + off, 64);
		off += 64;
		++p->natts;
	}
	if (end_off > (size_t)pos && end_off <= len)
		*end_out = end_off;
}

static void parse_animations(const uint8_t *raw, size_t len, size_t from,
			     struct ms_we_puppet *p)
{
	ssize_t pos = find_tag(raw, len, from, "MDLA");
	size_t off;
	uint32_t nanim;
	uint32_t ai;

	if (pos < 0 || (size_t)pos + 17 > len)
		return;
	off = (size_t)pos + 9;
	off += 4; /* 跳过 end_off */
	nanim = rd_u32(raw + off);
	off += 4;
	if (nanim == 0 || nanim > 32)
		return;

	p->anims = calloc(nanim, sizeof(*p->anims));
	if (!p->anims)
		return;

	for (ai = 0; ai < nanim; ++ai) {
		struct puppet_anim *an = &p->anims[p->nanims];
		char mode[32];
		uint32_t bi;
		uint32_t stride;

		if (off + 8 > len)
			break;
		an->id = rd_i32(raw + off);
		off += 8;
		if (!skip_cstr(raw, len, &off, NULL, 0) ||
		    !skip_cstr(raw, len, &off, mode, sizeof(mode)) ||
		    off + 16 > len)
			break;
		an->fps = rd_f32(raw + off);
		an->nframes = rd_u32(raw + off + 4);
		an->nbones = rd_u32(raw + off + 12);
		off += 16;
		an->mirror = (strcmp(mode, "mirror") == 0);
		an->single = (strcmp(mode, "single") == 0);
		if (an->nbones == 0 || an->nbones > MS_WE_PUPPET_MAX_BONES ||
		    an->nframes == 0 || an->nframes > 36000)
			break;

		stride = an->nframes + 1;
		an->stride = stride;
		an->frames = calloc((size_t)an->nbones * stride,
				    sizeof(*an->frames));
		if (!an->frames)
			break;

		for (bi = 0; bi < an->nbones; ++bi) {
			uint32_t bbytes;
			uint32_t nf;
			uint32_t f;

			if (off + 8 > len)
				break;
			bbytes = rd_u32(raw + off + 4);
			off += 8;
			if (off + bbytes > len) {
				off = len;
				break;
			}
			nf = bbytes / 36U;
			if (nf > stride)
				nf = stride;
			for (f = 0; f < nf; ++f) {
				const uint8_t *fp = raw + off + (size_t)f * 36U;
				struct puppet_anim_frame *dst =
					&an->frames[(size_t)bi * stride + f];

				dst->pos[0] = rd_f32(fp + 0);
				dst->pos[1] = rd_f32(fp + 4);
				dst->pos[2] = rd_f32(fp + 8);
				dst->rot[0] = rd_f32(fp + 12);
				dst->rot[1] = rd_f32(fp + 16);
				dst->rot[2] = rd_f32(fp + 20);
				dst->scale[0] = rd_f32(fp + 24);
				dst->scale[1] = rd_f32(fp + 28);
				dst->scale[2] = rd_f32(fp + 32);
			}
			for (f = nf; f < stride && nf > 0; ++f)
				an->frames[(size_t)bi * stride + f] =
					an->frames[(size_t)bi * stride +
						   nf - 1];
			off += bbytes;
		}
		++p->nanims;
	}
}

/* ---------- 公共 API：解析、上传、动画求值与模板绘制 ---------- */

static GLuint compile_stage(GLenum type, const char *src)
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

bool ms_we_puppet_gl_init(struct ms_we_puppet_gl *gl)
{
	GLuint vs;
	GLuint fs;
	GLint ok = 0;

	if (!gl)
		return false;
	if (gl->ready)
		return true;
	vs = compile_stage(GL_VERTEX_SHADER, puppet_vert_src);
	fs = compile_stage(GL_FRAGMENT_SHADER, puppet_frag_src);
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

	gl->u_mvp = glGetUniformLocation(gl->prog, "u_mvp");
	gl->u_bones = glGetUniformLocation(gl->prog, "u_bones");
	gl->u_color = glGetUniformLocation(gl->prog, "u_color");
	gl->u_tex = glGetUniformLocation(gl->prog, "u_tex");
	gl->u_tex_fmt = glGetUniformLocation(gl->prog, "u_tex_fmt");
	gl->u_mask = glGetUniformLocation(gl->prog, "u_mask");
	gl->u_mask_pass = glGetUniformLocation(gl->prog, "u_mask_pass");
	gl->ready = true;
	return true;
}

void ms_we_puppet_gl_destroy(struct ms_we_puppet_gl *gl)
{
	if (!gl)
		return;
	if (gl->prog)
		glDeleteProgram(gl->prog);
	memset(gl, 0, sizeof(*gl));
}

/*
 * ms_we_puppet_parse - 在后台线程安全地解析二进制 MDLV 骨骼网格资产
 *
 * 二进制流顺序布局（按 4 字节魔数段依次推进游标 pos）：
 *   1. MDLV / MDLS：子网格顶点（位置、UV、4 骨骼索引与权重）、索引与裁剪遮罩。
 *   2. MDLS 骨骼表：层级父下标与绑定逆矩阵 inv_bind。
 *   3. MDLA 挂点表：子图层跟随骨骼运动时的局部矩阵。
 *   4. MDLA 动画表：各关键帧 TRS 采样轨道与 single/mirror/loop 播放模式。
 * 解析阶段不触碰任何 GL 状态，便于主线程零卡顿接管。
 */
struct ms_we_puppet *ms_we_puppet_parse(const struct ms_we_vfs *vfs,
					const char *mdl_path)
{
	uint8_t *raw = NULL;
	size_t len = 0;
	struct ms_we_puppet *p;
	size_t pos = 0;

	if (!vfs || !mdl_path || mdl_path[0] == '\0')
		return NULL;
	if (ms_we_vfs_read(vfs, mdl_path, &raw, &len) != 0)
		return NULL;
	if (len < 64 || memcmp(raw, "MDLV", 4) != 0) {
		free(raw);
		return NULL;
	}

	p = calloc(1, sizeof(*p));
	if (!p) {
		free(raw);
		return NULL;
	}
	if (!parse_mesh_and_masks(vfs, raw, len, p, &pos)) {
		free(raw);
		ms_we_puppet_destroy(p);
		return NULL;
	}
	parse_skeleton(raw, len, pos, p, &pos);
	parse_attachments(raw, len, pos, p, &pos);
	parse_animations(raw, len, pos, p);
	free(raw);
	return p;
}

/*
 * ms_we_puppet_upload_gl - 将解析好的网格与遮罩上传到当前 OpenGL 上下文
 *
 * 顶点布局（交错 13 float）：attrib 0=pos(3), 1=uv(2), 2=bone_idx(4),
 * 3=bone_wt(4)。上传至静态 VBO/EBO 与单通道 R8 遮罩纹理后立即释放 CPU 副本，
 * 幂等保护保证重复调用直接返回 true。
 */
bool ms_we_puppet_upload_gl(struct ms_we_puppet *p)
{
	if (!p)
		return false;
	if (p->gl_ready)
		return true;
	if (!p->verts || !p->indices || p->nverts == 0 || p->nindices == 0)
		return false;

	glGenVertexArrays(1, &p->vao);
	glGenBuffers(1, &p->vbo);
	glGenBuffers(1, &p->ebo);
	glBindVertexArray(p->vao);

	glBindBuffer(GL_ARRAY_BUFFER, p->vbo);
	glBufferData(GL_ARRAY_BUFFER,
		     (GLsizeiptr)((size_t)p->nverts * sizeof(*p->verts)),
		     p->verts, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, p->ebo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER,
		     (GLsizeiptr)((size_t)p->nindices * sizeof(*p->indices)),
		     p->indices, GL_STATIC_DRAW);

	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
			      sizeof(*p->verts), (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE,
			      sizeof(*p->verts),
			      (void *)(3 * sizeof(float)));
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE,
			      sizeof(*p->verts),
			      (void *)(5 * sizeof(float)));
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE,
			      sizeof(*p->verts),
			      (void *)(9 * sizeof(float)));
	glBindVertexArray(0);

	/* 网格已驻留显存，立即释放 CPU 副本节省内存 */
	free(p->verts);
	p->verts = NULL;
	free(p->indices);
	p->indices = NULL;

	if (p->has_clip_cpu && p->clip_tex_cpu.data) {
		GLint ifmt = GL_R8;
		GLenum pfmt = GL_RED;

		if (p->clip_tex_cpu.fmt == MS_WE_TEX_RG8) {
			ifmt = GL_RG8;
			pfmt = GL_RG;
		} else if (p->clip_tex_cpu.fmt == MS_WE_TEX_RGBA8) {
			ifmt = GL_RGBA8;
			pfmt = GL_RGBA;
		}
		if (p->clip_tex_cpu.fmt == MS_WE_TEX_R8 ||
		    p->clip_tex_cpu.fmt == MS_WE_TEX_RG8 ||
		    p->clip_tex_cpu.fmt == MS_WE_TEX_RGBA8) {
			glGenTextures(1, &p->clip_tex_gl);
			glBindTexture(GL_TEXTURE_2D, p->clip_tex_gl);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
					GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
					GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
					GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
					GL_CLAMP_TO_EDGE);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			glTexImage2D(GL_TEXTURE_2D, 0, ifmt,
				     (GLsizei)p->clip_tex_cpu.tex_w,
				     (GLsizei)p->clip_tex_cpu.tex_h, 0,
				     pfmt, GL_UNSIGNED_BYTE,
				     p->clip_tex_cpu.data);
		}
		ms_we_tex_destroy(&p->clip_tex_cpu);
		p->has_clip_cpu = false;
	}
	p->gl_ready = true;
	return true;
}

static const struct puppet_anim *find_anim(const struct ms_we_puppet *p,
					   int anim_id)
{
	uint32_t i;

	if (p->nanims == 0)
		return NULL;
	if (anim_id >= 0) {
		for (i = 0; i < p->nanims; ++i) {
			if (p->anims[i].id == anim_id)
				return &p->anims[i];
		}
	}
	return &p->anims[0];
}

/*
 * ms_we_puppet_eval - 按当前场景时间线性插值关键帧并计算蒙皮矩阵
 *
 * 支持三种 WE 动画循环语义：single（末帧定格）、mirror（三角波往返）与默认
 * loop（取模循环）。要求骨骼数组按拓扑父先于子排列（bn->parent < b），单次
 * 前向遍历即可求得 pose_world，并输出蒙皮矩阵 skin = pose_world * inv_bind。
 */
void ms_we_puppet_eval(struct ms_we_puppet *p, float time_sec,
		       int anim_id, float rate, bool play_anim)
{
	const struct puppet_anim *an = NULL;
	float fpos = 0.0f;
	uint32_t f0 = 0;
	uint32_t f1 = 0;
	float frac = 0.0f;
	uint32_t b;

	if (!p || p->nbones == 0)
		return;
	if (play_anim)
		an = find_anim(p, anim_id);
	if (an && an->fps > 0.0f && an->nframes > 0) {
		float r = rate > 0.0f ? rate : 1.0f;
		float len_f = (float)an->nframes;

		fpos = time_sec * an->fps * r;
		if (an->single) {
			if (fpos > len_f)
				fpos = len_f;
		} else if (an->mirror) {
			float period = len_f * 2.0f;

			fpos = fmodf(fpos, period);
			if (fpos < 0.0f)
				fpos += period;
			if (fpos > len_f)
				fpos = period - fpos;
		} else {
			fpos = fmodf(fpos, len_f);
			if (fpos < 0.0f)
				fpos += len_f;
		}
		f0 = (uint32_t)fpos;
		if (f0 >= an->nframes)
			f0 = an->nframes;
		f1 = f0 + 1 <= an->nframes ? f0 + 1 : f0;
		frac = fpos - (float)f0;
	}

	for (b = 0; b < p->nbones; ++b) {
		struct puppet_bone *bn = &p->bones[b];
		float local[16];

		if (an && b < an->nbones) {
			const struct puppet_anim_frame *a0 =
				&an->frames[(size_t)b * an->stride + f0];
			const struct puppet_anim_frame *a1 =
				&an->frames[(size_t)b * an->stride + f1];
			float pos[3];
			float rot[3];
			float sc[3];
			int k;

			for (k = 0; k < 3; ++k) {
				pos[k] = a0->pos[k] +
					 (a1->pos[k] - a0->pos[k]) * frac;
				rot[k] = a0->rot[k] +
					 (a1->rot[k] - a0->rot[k]) * frac;
				sc[k] = a0->scale[k] +
					(a1->scale[k] - a0->scale[k]) * frac;
			}
			pmat_trs(local, pos, rot, sc);
		} else {
			memcpy(local, bn->bind_local, 64);
		}

		if (bn->parent >= 0 && (uint32_t)bn->parent < b)
			pmat_mul(bn->pose_world,
				 p->bones[bn->parent].pose_world, local);
		else
			memcpy(bn->pose_world, local, 64);
		pmat_mul(bn->skin, bn->pose_world, bn->inv_bind);
	}
}

bool ms_we_puppet_attachment_mat(const struct ms_we_puppet *p,
				 const char *name, float out_mat[16])
{
	uint32_t i;

	if (!p || !name || !out_mat)
		return false;
	for (i = 0; i < p->natts; ++i) {
		if (strcmp(p->atts[i].name, name) == 0) {
			uint16_t bi = p->atts[i].bone_idx;

			if (bi < p->nbones)
				pmat_mul(out_mat, p->bones[bi].pose_world,
					 p->atts[i].local);
			else
				memcpy(out_mat, p->atts[i].local, 64);
			return true;
		}
	}
	return false;
}

/*
 * ms_we_puppet_draw - 渲染蒙皮角色网格，并按需执行模板缓冲眼部/遮罩裁剪
 *
 * 当模型含裁剪子网格（如眼珠受眼眶遮罩约束）时，对位于 min_clipped 之前的基础
 * 子网格执行双通道绘制：先输出颜色，再关闭写色将遮罩白区写入 stencil=1；
 * 随后绘制 clipped 子网格时开启 GL_EQUAL 模板测试，保证眼珠不会溢出眼眶外。
 */
void ms_we_puppet_draw(struct ms_we_puppet *p,
		       const struct ms_we_puppet_gl *gl,
		       const float mvp[16], GLuint tex_id,
		       int tex_fmt, const float color[4])
{
	float mats[MS_WE_PUPPET_MAX_BONES * 16];
	uint32_t nb;
	uint32_t i;

	if (!p || !gl || !gl->ready || !tex_id)
		return;
	if (!ms_we_puppet_upload_gl(p))
		return;

	nb = p->nbones > 0 ? p->nbones : 1;
	if (p->nbones == 0) {
		pmat_ident(mats);
	} else {
		for (i = 0; i < nb; ++i)
			memcpy(&mats[i * 16], p->bones[i].skin, 64);
	}

	glUseProgram(gl->prog);
	glUniformMatrix4fv(gl->u_mvp, 1, GL_FALSE, mvp);
	glUniformMatrix4fv(gl->u_bones, (GLsizei)nb, GL_FALSE, mats);
	glUniform4fv(gl->u_color, 1, color);
	glUniform1i(gl->u_tex_fmt, tex_fmt);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex_id);
	glUniform1i(gl->u_tex, 0);
	if (p->clip_tex_gl) {
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, p->clip_tex_gl);
		glUniform1i(gl->u_mask, 1);
	}

	glBindVertexArray(p->vao);
	if (!p->has_clipping || !p->clip_tex_gl || p->nsub == 0) {
		glUniform1i(gl->u_mask_pass, 0);
		glDrawElements(GL_TRIANGLES, (GLsizei)p->nindices,
			       GL_UNSIGNED_SHORT, (void *)0);
	} else {
		glClearStencil(0);
		glClear(GL_STENCIL_BUFFER_BIT);
		for (i = 0; i < p->nsub; ++i) {
			const struct puppet_submesh *s = &p->subs[i];
			const void *ofs = (const void *)(uintptr_t)
					  (s->idx_off * sizeof(uint16_t));

			if (s->idx_cnt == 0 || s->idx_off > p->nindices ||
			    s->idx_cnt > p->nindices - s->idx_off)
				continue;
			if (s->clipped) {
				glEnable(GL_STENCIL_TEST);
				glStencilFunc(GL_EQUAL, 1, 0xFF);
				glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
				glUniform1i(gl->u_mask_pass, 0);
				glDrawElements(GL_TRIANGLES,
					       (GLsizei)s->idx_cnt,
					       GL_UNSIGNED_SHORT, ofs);
			} else if (i < p->min_clipped) {
				glDisable(GL_STENCIL_TEST);
				glUniform1i(gl->u_mask_pass, 0);
				glDrawElements(GL_TRIANGLES,
					       (GLsizei)s->idx_cnt,
					       GL_UNSIGNED_SHORT, ofs);
				/* 同步把裁剪遮罩白区写入模板供后续眼珠裁剪 */
				glColorMask(GL_FALSE, GL_FALSE,
					    GL_FALSE, GL_FALSE);
				glEnable(GL_STENCIL_TEST);
				glStencilFunc(GL_ALWAYS, 1, 0xFF);
				glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
				glUniform1i(gl->u_mask_pass, 1);
				glDrawElements(GL_TRIANGLES,
					       (GLsizei)s->idx_cnt,
					       GL_UNSIGNED_SHORT, ofs);
				glColorMask(GL_TRUE, GL_TRUE,
					    GL_TRUE, GL_TRUE);
			} else {
				glDisable(GL_STENCIL_TEST);
				glUniform1i(gl->u_mask_pass, 0);
				glDrawElements(GL_TRIANGLES,
					       (GLsizei)s->idx_cnt,
					       GL_UNSIGNED_SHORT, ofs);
			}
		}
		glDisable(GL_STENCIL_TEST);
	}
	glBindVertexArray(0);
	glUseProgram(0);
}

void ms_we_puppet_destroy(struct ms_we_puppet *p)
{
	uint32_t i;

	if (!p)
		return;
	if (p->clip_tex_gl)
		glDeleteTextures(1, &p->clip_tex_gl);
	if (p->ebo)
		glDeleteBuffers(1, &p->ebo);
	if (p->vbo)
		glDeleteBuffers(1, &p->vbo);
	if (p->vao)
		glDeleteVertexArrays(1, &p->vao);
	ms_we_tex_destroy(&p->clip_tex_cpu);
	free(p->verts);
	free(p->indices);
	if (p->anims) {
		for (i = 0; i < p->nanims; ++i)
			free(p->anims[i].frames);
		free(p->anims);
	}
	free(p);
}
