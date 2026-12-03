/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * we_pkg.c - Wallpaper Engine scene.pkg 虚拟文件系统与 TEX 纹理二进制解码器
 *
 * 数据格式与安全边界：
 *   - PKGV 打包文件：头部记录版本号与条目索引表，使用 pread() 按需随机读取，
 *     不一次性整包映射内存；路径统一标准化并拒绝 `..` 目录穿越攻击。
 *   - TEXV/TEXB/TEXI/TEXS 容器：支持原生 GPU 压缩纹理 (DXT1/3/5)、RG8/R8 灰阶
 *     及 LZ4 压缩块与内置 PNG/JPEG 载荷解码，并解析精灵表多帧 UV 序列元数据。
 */
#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <lz4.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "we_pkg.h"

#define WE_PKG_MAX_ENTRIES	65536U
#define WE_PKG_MAX_NAME		1024U
#define WE_PKG_MAX_ENTRY_BYTES	(256U * 1024U * 1024U)
#define WE_TEX_MAX_DECOMP	(128U * 1024U * 1024U)
#define WE_TEX_MAX_FRAMES	4096U

/* 循环执行 pread() 读满指定偏移与字节数，免疫短读与 EINTR 信号中断 */
static int pread_exact(int fd, void *buf, size_t len, uint64_t off)
{
	uint8_t *p = buf;
	size_t done = 0;

	while (done < len) {
		ssize_t n = pread(fd, p + done, len - done,
				  (off_t)(off + done));

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -EIO;
		}
		if (n == 0)
			return -EBADMSG;
		done += (size_t)n;
	}
	return 0;
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float rd_f32(const uint8_t *p)
{
	uint32_t u = rd_le32(p);
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static char *norm_relpath(const char *rel)
{
	size_t len;
	size_t i;
	char *out;

	if (!rel)
		return NULL;
	while (*rel == '/' || *rel == '\\')
		++rel;
	len = strlen(rel);
	out = malloc(len + 1);
	if (!out)
		return NULL;
	for (i = 0; i < len; ++i)
		out[i] = (rel[i] == '\\') ? '/' : rel[i];
	out[len] = '\0';
	return out;
}

/* 严格拦截任何段级的 `..` 路径遍历，防止恶意工坊包越权读取宿主磁盘文件 */
static bool has_parent_traversal(const char *norm)
{
	const char *p = norm;

	while (*p) {
		if (p[0] == '.' && p[1] == '.' &&
		    (p[2] == '/' || p[2] == '\0'))
			return true;
		while (*p && *p != '/')
			++p;
		while (*p == '/')
			++p;
	}
	return false;
}

static int parse_pkg_table(struct ms_we_vfs *vfs)
{
	uint8_t hdr[8];
	char ver[64];
	uint32_t vlen;
	uint32_t cnt;
	uint64_t pos = 0;
	uint32_t i;

	if (vfs->pkg_size < 16)
		return -EIO;
	if (pread_exact(vfs->pkg_fd, hdr, 4, pos) != 0)
		return -EIO;
	vlen = rd_le32(hdr);
	pos += 4;
	if (vlen < 4 || vlen >= sizeof(ver) || pos + vlen + 4 > vfs->pkg_size)
		return -EIO;
	if (pread_exact(vfs->pkg_fd, ver, vlen, pos) != 0)
		return -EIO;
	ver[vlen] = '\0';
	if (strncmp(ver, "PKGV", 4) != 0)
		return -EIO;
	pos += vlen;

	if (pread_exact(vfs->pkg_fd, hdr, 4, pos) != 0)
		return -EIO;
	cnt = rd_le32(hdr);
	pos += 4;
	if (cnt > WE_PKG_MAX_ENTRIES)
		return -EIO;

	if (cnt == 0) {
		vfs->data_offset = pos;
		return 0;
	}
	vfs->entries = calloc(cnt, sizeof(*vfs->entries));
	if (!vfs->entries)
		return -ENOMEM;
	vfs->entry_cnt = cnt;

	for (i = 0; i < cnt; ++i) {
		uint32_t nlen;
		char raw_name[WE_PKG_MAX_NAME];
		char *norm;
		char *low;

		if (pos + 4 > vfs->pkg_size ||
		    pread_exact(vfs->pkg_fd, hdr, 4, pos) != 0)
			return -EIO;
		nlen = rd_le32(hdr);
		pos += 4;
		if (nlen == 0 || nlen >= sizeof(raw_name) ||
		    pos + nlen + 8 > vfs->pkg_size)
			return -EIO;
		if (pread_exact(vfs->pkg_fd, raw_name, nlen, pos) != 0)
			return -EIO;
		raw_name[nlen] = '\0';
		pos += nlen;
		if (pread_exact(vfs->pkg_fd, hdr, 8, pos) != 0)
			return -EIO;
		pos += 8;

		norm = norm_relpath(raw_name);
		if (!norm)
			return -ENOMEM;
		vfs->entries[i].name = norm;
		vfs->entries[i].offset = rd_le32(hdr);
		vfs->entries[i].size = rd_le32(hdr + 4);
		low = g_ascii_strdown(norm, -1);
		g_hash_table_insert(vfs->index, low,
				    GINT_TO_POINTER((int)i + 1));
	}
	vfs->data_offset = pos;
	return 0;
}

int ms_we_vfs_open(struct ms_we_vfs *vfs, const char *item_dir,
		   const char *assets_dir)
{
	char *pkg_path;
	struct stat st;
	int ret = 0;

	if (!vfs || !item_dir || item_dir[0] == '\0')
		return -EINVAL;
	memset(vfs, 0, sizeof(*vfs));
	vfs->pkg_fd = -1;
	snprintf(vfs->item_dir, sizeof(vfs->item_dir), "%s", item_dir);
	if (assets_dir && assets_dir[0] != '\0')
		snprintf(vfs->assets_dir, sizeof(vfs->assets_dir), "%s",
			 assets_dir);

	vfs->index = g_hash_table_new_full(g_str_hash, g_str_equal,
					   g_free, NULL);
	pkg_path = g_build_filename(item_dir, "scene.pkg", NULL);
	if (g_file_test(pkg_path, G_FILE_TEST_IS_REGULAR)) {
		vfs->pkg_fd = open(pkg_path, O_RDONLY | O_CLOEXEC);
		if (vfs->pkg_fd >= 0 && fstat(vfs->pkg_fd, &st) == 0) {
			vfs->pkg_size = (uint64_t)st.st_size;
			ret = parse_pkg_table(vfs);
		}
	}
	g_free(pkg_path);
	if (ret != 0)
		ms_we_vfs_close(vfs);
	return ret;
}

void ms_we_vfs_close(struct ms_we_vfs *vfs)
{
	size_t i;

	if (!vfs)
		return;
	if (vfs->pkg_fd >= 0) {
		close(vfs->pkg_fd);
		vfs->pkg_fd = -1;
	}
	if (vfs->index) {
		g_hash_table_destroy(vfs->index);
		vfs->index = NULL;
	}
	if (vfs->entries) {
		for (i = 0; i < vfs->entry_cnt; ++i)
			free(vfs->entries[i].name);
		free(vfs->entries);
		vfs->entries = NULL;
	}
	vfs->entry_cnt = 0;
}

static int read_disk_file(const char *root, const char *norm,
			  uint8_t **data_out, size_t *len_out)
{
	char *full;
	char *raw = NULL;
	gsize len = 0;
	uint8_t *buf;

	if (!root || root[0] == '\0')
		return -ENOENT;
	full = g_build_filename(root, norm, NULL);
	if (!g_file_get_contents(full, &raw, &len, NULL)) {
		g_free(full);
		return -ENOENT;
	}
	g_free(full);

	buf = malloc(len + 1);
	if (!buf) {
		g_free(raw);
		return -ENOMEM;
	}
	if (len > 0)
		memcpy(buf, raw, len);
	buf[len] = '\0';
	g_free(raw);
	*data_out = buf;
	if (len_out)
		*len_out = (size_t)len;
	return 0;
}

static int read_pkg_entry(const struct ms_we_vfs *vfs, size_t idx,
			  uint8_t **data_out, size_t *len_out)
{
	const struct ms_we_pkg_entry *e = &vfs->entries[idx];
	uint64_t end = vfs->data_offset + (uint64_t)e->offset +
		       (uint64_t)e->size;
	uint8_t *buf;
	int ret;

	if (e->size > WE_PKG_MAX_ENTRY_BYTES || end > vfs->pkg_size)
		return -EBADMSG;
	buf = malloc((size_t)e->size + 1);
	if (!buf)
		return -ENOMEM;
	ret = pread_exact(vfs->pkg_fd, buf, e->size,
			  vfs->data_offset + e->offset);
	if (ret != 0) {
		free(buf);
		return ret;
	}
	buf[e->size] = '\0';
	*data_out = buf;
	if (len_out)
		*len_out = e->size;
	return 0;
}

int ms_we_vfs_read(const struct ms_we_vfs *vfs, const char *relpath,
		   uint8_t **data_out, size_t *len_out)
{
	char *norm;
	char *low;
	gpointer val;
	int ret = -ENOENT;

	if (!vfs || !relpath || !data_out)
		return -EINVAL;
	*data_out = NULL;
	if (len_out)
		*len_out = 0;

	norm = norm_relpath(relpath);
	if (!norm)
		return -ENOMEM;
	if (norm[0] == '\0' || has_parent_traversal(norm)) {
		free(norm);
		return -EINVAL;
	}

	low = g_ascii_strdown(norm, -1);
	val = vfs->index ? g_hash_table_lookup(vfs->index, low) : NULL;
	g_free(low);

	if (val && vfs->pkg_fd >= 0) {
		size_t idx = (size_t)(GPOINTER_TO_INT(val) - 1);

		ret = read_pkg_entry(vfs, idx, data_out, len_out);
		if (ret == 0 || ret == -ENOMEM) {
			free(norm);
			return ret;
		}
	}

	ret = read_disk_file(vfs->item_dir, norm, data_out, len_out);
	if (ret != 0 && vfs->assets_dir[0] != '\0')
		ret = read_disk_file(vfs->assets_dir, norm, data_out, len_out);
	free(norm);
	return ret;
}

/* ---------- Wallpaper Engine .tex 二进制纹理与精灵帧解析 ---------- */

struct tex_cursor {
	const uint8_t	*base;
	size_t		len;
	size_t		pos;
};

static bool cur_u32(struct tex_cursor *c, uint32_t *out)
{
	if (c->pos + 4 > c->len)
		return false;
	*out = rd_le32(c->base + c->pos);
	c->pos += 4;
	return true;
}

static bool cur_f32(struct tex_cursor *c, float *out)
{
	if (c->pos + 4 > c->len)
		return false;
	*out = rd_f32(c->base + c->pos);
	c->pos += 4;
	return true;
}

static bool cur_magic(struct tex_cursor *c, char out[9])
{
	if (c->pos + 9 > c->len || c->base[c->pos + 8] != '\0')
		return false;
	memcpy(out, c->base + c->pos, 9);
	c->pos += 9;
	return true;
}

/*
 * decode_freeimage_pixbuf - 解码 TEXB v3+ 内嵌的 PNG/JPG/WebP 等压缩图像载荷
 *
 * 当 TEXB 头的 freeimage_format != -1 时，mip0 载荷并非原始 RGBA/DXT 字节，
 * 而是完整图片文件流。借 GdkPixbufLoader 统一解出并剥离行步长填充，转为紧凑
 * RGBA8 像素供 GL 上传。
 */
static int decode_freeimage_pixbuf(const uint8_t *buf, size_t len,
				   struct ms_we_tex *out)
{
	GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
	GdkPixbuf *pb = NULL;
	GdkPixbuf *rgba = NULL;
	int w;
	int h;
	int stride;
	const guchar *px;
	uint8_t *dst;
	int y;
	int ret = 0;

	if (!gdk_pixbuf_loader_write(loader, buf, len, NULL) ||
	    !gdk_pixbuf_loader_close(loader, NULL)) {
		ret = -EBADMSG;
		/* 嵌入式图片格式无法被 GdkPixbuf 解码 */
		goto out_loader;
	}
	pb = gdk_pixbuf_loader_get_pixbuf(loader);
	if (!pb) {
		ret = -EBADMSG;
		/* 解码结果为空 */
		goto out_loader;
	}
	rgba = gdk_pixbuf_add_alpha(pb, FALSE, 0, 0, 0);
	if (!rgba) {
		ret = -ENOMEM;
		/* 转换 RGBA 失败 */
		goto out_loader;
	}
	w = gdk_pixbuf_get_width(rgba);
	h = gdk_pixbuf_get_height(rgba);
	stride = gdk_pixbuf_get_rowstride(rgba);
	px = gdk_pixbuf_get_pixels(rgba);
	if (w <= 0 || h <= 0) {
		ret = -EBADMSG;
		/* 尺寸非法 */
		goto out_rgba;
	}

	dst = malloc((size_t)w * (size_t)h * 4U);
	if (!dst) {
		ret = -ENOMEM;
		/* 分配像素缓冲区失败 */
		goto out_rgba;
	}
	for (y = 0; y < h; ++y)
		memcpy(dst + (size_t)y * (size_t)w * 4U,
		       px + (size_t)y * (size_t)stride, (size_t)w * 4U);

	out->fmt = MS_WE_TEX_RGBA8;
	out->tex_w = (uint32_t)w;
	out->tex_h = (uint32_t)h;
	out->img_w = (uint32_t)w;
	out->img_h = (uint32_t)h;
	out->data = dst;
	out->data_size = (size_t)w * (size_t)h * 4U;

out_rgba: /* 释放临时 RGBA pixbuf */
	g_object_unref(rgba);
out_loader: /* 释放 GdkPixbufLoader */
	g_object_unref(loader);
	return ret;
}

/*
 * parse_tex_sprites - 解析 TEX 尾部的精灵表帧元数据段（TEXS0002 / TEXS0003）
 *
 * 版本差异：
 *   - TEXS0002：帧矩形 (x, y, wx, wy, hx, hy) 以 6 个 int32 存储，无总画布头。
 *   - TEXS0003：先带 sheet_w/sheet_h，帧矩形改用 6 个 float32 表达亚像素坐标。
 */
static int parse_tex_sprites(struct tex_cursor *c, struct ms_we_tex *out)
{
	char magic[9];
	uint32_t fcnt;
	uint32_t i;
	bool is_v3;

	if (c->pos + 13 > c->len)
		return 0;
	if (!cur_magic(c, magic))
		return 0;
	if (strcmp(magic, "TEXS0002") == 0)
		is_v3 = false;
	else if (strcmp(magic, "TEXS0003") == 0)
		is_v3 = true;
	else
		return 0;

	if (!cur_u32(c, &fcnt) || fcnt == 0 || fcnt > WE_TEX_MAX_FRAMES)
		return 0;
	if (is_v3) {
		if (!cur_u32(c, &out->sheet_w) || !cur_u32(c, &out->sheet_h))
			return 0;
	}

	out->frames = calloc(fcnt, sizeof(*out->frames));
	if (!out->frames)
		return -ENOMEM;
	for (i = 0; i < fcnt; ++i) {
		struct ms_we_sprite_frame *fr = &out->frames[i];
		uint32_t iv[6];

		if (!cur_u32(c, &fr->image_id) || !cur_f32(c, &fr->frametime))
			break;
		if (is_v3) {
			if (!cur_f32(c, &fr->x) || !cur_f32(c, &fr->y) ||
			    !cur_f32(c, &fr->wx) || !cur_f32(c, &fr->wy) ||
			    !cur_f32(c, &fr->hx) || !cur_f32(c, &fr->hy))
				break;
		} else {
			if (!cur_u32(c, &iv[0]) || !cur_u32(c, &iv[1]) ||
			    !cur_u32(c, &iv[2]) || !cur_u32(c, &iv[3]) ||
			    !cur_u32(c, &iv[4]) || !cur_u32(c, &iv[5]))
				break;
			fr->x = (float)(int32_t)iv[0];
			fr->y = (float)(int32_t)iv[1];
			fr->wx = (float)(int32_t)iv[2];
			fr->wy = (float)(int32_t)iv[3];
			fr->hx = (float)(int32_t)iv[4];
			fr->hy = (float)(int32_t)iv[5];
		}
		++out->frame_cnt;
	}
	return 0;
}

static int decode_mip0_payload(const uint8_t *payload, uint32_t byte_sz,
			       uint32_t is_lz4, uint32_t decomp_sz,
			       int32_t freeimg_fmt, struct ms_we_tex *out)
{
	uint8_t *work = NULL;
	const uint8_t *src = payload;
	size_t src_len = byte_sz;
	int ret;

	if (is_lz4 != 0) {
		int dec;

		if (decomp_sz == 0 || decomp_sz > WE_TEX_MAX_DECOMP)
			return -EBADMSG;
		work = malloc(decomp_sz);
		if (!work)
			return -ENOMEM;
		dec = LZ4_decompress_safe((const char *)payload, (char *)work,
					  (int)byte_sz, (int)decomp_sz);
		if (dec < 0) {
			free(work);
			return -EBADMSG;
		}
		src = work;
		src_len = (size_t)dec;
	}

	if (freeimg_fmt != -1) {
		ret = decode_freeimage_pixbuf(src, src_len, out);
		free(work);
		return ret;
	}

	if (work) {
		out->data = work;
		out->data_size = src_len;
		return 0;
	}
	if (src_len == 0)
		return -EBADMSG;
	out->data = malloc(src_len);
	if (!out->data)
		return -ENOMEM;
	memcpy(out->data, src, src_len);
	out->data_size = src_len;
	return 0;
}

static int parse_single_mip(struct tex_cursor *c, int texb_ver,
			    int32_t freeimg_fmt, bool keep,
			    struct ms_we_tex *out)
{
	uint32_t mw;
	uint32_t mh;
	uint32_t is_lz4 = 0;
	uint32_t decomp = 0;
	uint32_t bsz;
	int ret = 0;

	if (!cur_u32(c, &mw) || !cur_u32(c, &mh))
		return -EBADMSG;
	if (texb_ver >= 2 && (!cur_u32(c, &is_lz4) || !cur_u32(c, &decomp)))
		return -EBADMSG;
	if (!cur_u32(c, &bsz) || c->pos + bsz > c->len)
		return -EBADMSG;

	if (keep) {
		if (mw > 0 && mh > 0) {
			out->tex_w = mw;
			out->tex_h = mh;
		}
		ret = decode_mip0_payload(c->base + c->pos, bsz, is_lz4,
					  decomp, freeimg_fmt, out);
	}
	c->pos += bsz;
	return ret;
}

static int parse_tex_images(struct tex_cursor *c, int texb_ver,
			    uint32_t img_cnt, int32_t freeimg_fmt,
			    struct ms_we_tex *out)
{
	uint32_t img;

	for (img = 0; img < img_cnt; ++img) {
		uint32_t mip_cnt;
		uint32_t m;

		if (!cur_u32(c, &mip_cnt) || mip_cnt > 32)
			return -EBADMSG;
		for (m = 0; m < mip_cnt; ++m) {
			bool keep = (img == 0 && m == 0);
			int ret = parse_single_mip(c, texb_ver, freeimg_fmt,
						   keep, out);

			if (ret != 0)
				return ret;
		}
	}
	return 0;
}

/*
 * ms_we_tex_decode - 解码 Wallpaper Engine 专有二进制纹理容器（.tex）
 *
 * 二进制布局：TEXV0001(9B) -> TEXI0001(9B) + 格式/尺寸元信息 -> TEXB0001..0004
 * (9B) + 图像数量 [+ freeimage_fmt(v3+)] [+ is_mp4(v4+)] -> 多级 Mip 载荷 ->
 * 可选 TEXS 精灵帧表。为节省常驻内存，仅解码并保留 img0/mip0，跳过更低层级
 * Mip；内嵌 MP4 纹理当前显式返回 -EBADMSG 由上层走回退策略。
 */
int ms_we_tex_decode(const uint8_t *raw, size_t raw_len,
		     struct ms_we_tex *out)
{
	struct tex_cursor c;
	char m1[9];
	char m2[9];
	char m3[9];
	uint32_t fmt_u;
	uint32_t flags;
	uint32_t tw;
	uint32_t th;
	uint32_t iw;
	uint32_t ih;
	uint32_t unk;
	uint32_t img_cnt;
	uint32_t fif_u = UINT32_MAX;
	uint32_t is_mp4 = 0;
	int texb_ver;
	int ret;

	if (!raw || raw_len < 64 || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	c.base = raw;
	c.len = raw_len;
	c.pos = 0;

	if (!cur_magic(&c, m1) || strncmp(m1, "TEXV", 4) != 0)
		return -EBADMSG;
	if (!cur_magic(&c, m2) || strncmp(m2, "TEXI", 4) != 0)
		return -EBADMSG;
	if (!cur_u32(&c, &fmt_u) || !cur_u32(&c, &flags) ||
	    !cur_u32(&c, &tw) || !cur_u32(&c, &th) ||
	    !cur_u32(&c, &iw) || !cur_u32(&c, &ih) || !cur_u32(&c, &unk))
		return -EBADMSG;
	if (!cur_magic(&c, m3) || strncmp(m3, "TEXB", 4) != 0)
		return -EBADMSG;

	texb_ver = atoi(m3 + 4);
	if (texb_ver < 1 || texb_ver > 4)
		return -EBADMSG;
	if (!cur_u32(&c, &img_cnt) || img_cnt == 0 || img_cnt > 64)
		return -EBADMSG;
	if (texb_ver >= 3 && !cur_u32(&c, &fif_u))
		return -EBADMSG;
	if (texb_ver >= 4 && !cur_u32(&c, &is_mp4))
		return -EBADMSG;
	if (is_mp4 != 0)
		return -EBADMSG;

	out->fmt = (enum ms_we_tex_fmt)fmt_u;
	out->flags = flags;
	out->tex_w = tw;
	out->tex_h = th;
	out->img_w = iw > 0 ? iw : tw;
	out->img_h = ih > 0 ? ih : th;
	out->sheet_w = out->tex_w;
	out->sheet_h = out->tex_h;

	ret = parse_tex_images(&c, texb_ver, img_cnt, (int32_t)fif_u, out);
	if (ret != 0) {
		ms_we_tex_destroy(out);
		return ret;
	}
	{
		size_t need = ms_we_tex_min_bytes(out->fmt, out->tex_w,
						  out->tex_h);

		/* 校验解码载荷长度，拦截畸形 .tex 引发的 GPU 越界读取 */
		if (need == 0 || !out->data || out->data_size < need) {
			ms_we_tex_destroy(out);
			return -EBADMSG;
		}
	}
	if (flags & MS_WE_TEX_FLAG_SPRITE)
		parse_tex_sprites(&c, out);
	return 0;
}

size_t ms_we_tex_min_bytes(enum ms_we_tex_fmt fmt, uint32_t w, uint32_t h)
{
	uint64_t bw;
	uint64_t bh;
	uint64_t need;

	if (w == 0 || h == 0 || w > 16384U || h > 16384U)
		return 0;
	switch (fmt) {
	case MS_WE_TEX_DXT1:
		bw = ((uint64_t)w + 3U) / 4U;
		bh = ((uint64_t)h + 3U) / 4U;
		need = bw * bh * 8U;
		break;
	case MS_WE_TEX_DXT3:
	case MS_WE_TEX_DXT5:
		bw = ((uint64_t)w + 3U) / 4U;
		bh = ((uint64_t)h + 3U) / 4U;
		need = bw * bh * 16U;
		break;
	case MS_WE_TEX_RG8:
		need = (uint64_t)w * (uint64_t)h * 2U;
		break;
	case MS_WE_TEX_R8:
		need = (uint64_t)w * (uint64_t)h;
		break;
	default:
		need = (uint64_t)w * (uint64_t)h * 4U;
		break;
	}
	if (need == 0 || need > (uint64_t)WE_TEX_MAX_DECOMP)
		return 0;
	return (size_t)need;
}

void ms_we_tex_destroy(struct ms_we_tex *tex)
{
	if (!tex)
		return;
	free(tex->data);
	free(tex->frames);
	memset(tex, 0, sizeof(*tex));
}
