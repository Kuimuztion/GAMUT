/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * wall_lib.c - 静态/动态壁纸库扫描、Steam WE 路径自动发现与定时随机轮换
 *
 * 核心职责：
 *   1. 递归扫描 ~/Pictures/Wallpapers 全部子目录（以 dev:ino 防符号链接成环）。
 *   2. 快速探测 Steam 431960 创意工坊与 Wallpaper Engine 内置 assets，首次
 *      发现后缓存写入 settings.ini，后续仅凭目录 FNV-1a 签名增量感知新增壁纸。
 *   3. 统一封装动态壁纸守护 (--wallpaper-daemon) IPC 启停及定时随机轮换逻辑，
 *      静态取色仅在切换壁纸瞬间基于静态封面执行一次，绝不逐帧抖动 M3 主题色。
 */
#include <errno.h>
#include <glib.h>
#include <json-glib/json-glib.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "palette.h"
#include "render.h"
#include "shell_ipc.h"
#include "wall_lib.h"

#define WALL_MAX_DEPTH		16		/* 静态壁纸目录最大递归深度 */
#define WALL_SOCK_NAME		"material-shell-wallpaper.sock"
#define WALL_PID_NAME		"wallpaper-daemon.pid"

static int copy_buf(char *dst, size_t cap, const char *src)
{
	int n;

	if (!dst || cap == 0 || !src)
		return -EINVAL;
	n = snprintf(dst, cap, "%s", src);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t len)
{
	const uint8_t *p = data;
	size_t i;

	for (i = 0; i < len; ++i) {
		h ^= p[i];
		h *= UINT64_C(1099511628211);
	}
	return h;
}

int ms_wall_static_root(char *buf, size_t cap)
{
	char *dir;
	int ret;

	if (!buf || cap == 0)
		return -EINVAL;
	dir = g_build_filename(g_get_home_dir(), "Pictures",
			       "Wallpapers", NULL);
	ret = copy_buf(buf, cap, dir);
	g_free(dir);
	return ret;
}

void ms_static_wall_list_init(struct ms_static_wall_list *list)
{
	if (!list)
		return;
	memset(list, 0, sizeof(*list));
}

void ms_static_wall_list_destroy(struct ms_static_wall_list *list)
{
	size_t i;

	if (!list)
		return;
	for (i = 0; i < list->count; ++i)
		g_free(list->paths[i]);
	free(list->paths);
	memset(list, 0, sizeof(*list));
}

static int static_list_push(struct ms_static_wall_list *list, char *owned_path)
{
	if (list->count >= list->cap) {
		size_t ncap = list->cap ? list->cap * 2 : 32;
		char **tmp = reallocarray(list->paths, ncap, sizeof(*tmp));

		if (!tmp)
			return -ENOMEM;
		list->paths = tmp;
		list->cap = ncap;
	}
	list->paths[list->count++] = owned_path;
	return 0;
}

static bool is_supported_image(const char *name)
{
	static const char *const exts[] = {
		".jpg", ".jpeg", ".png", ".webp", ".bmp", ".avif", ".jxl"
	};
	char *low = g_ascii_strdown(name, -1);
	size_t i;
	bool ok = false;

	for (i = 0; i < G_N_ELEMENTS(exts); ++i) {
		if (g_str_has_suffix(low, exts[i])) {
			ok = true;
			break;
		}
	}
	g_free(low);
	return ok;
}

/* 以 (st_dev, st_ino) 记录已访问目录，彻底免疫符号链接循环引发的无限递归 */
static bool mark_dir_visited(GHashTable *visited, const char *dir)
{
	struct stat st;
	char key[64];

	if (stat(dir, &st) != 0)
		return false;
	snprintf(key, sizeof(key), "%lu:%lu",
		 (unsigned long)st.st_dev, (unsigned long)st.st_ino);
	if (g_hash_table_contains(visited, key))
		return false;
	g_hash_table_add(visited, g_strdup(key));
	return true;
}

static int scan_static_rec(const char *dir, int depth, GHashTable *visited,
			   struct ms_static_wall_list *out)
{
	GDir *d;
	const char *name;
	int ret = 0;

	if (depth > WALL_MAX_DEPTH || !mark_dir_visited(visited, dir))
		return 0;
	d = g_dir_open(dir, 0, NULL);
	if (!d)
		return 0;
	while ((name = g_dir_read_name(d)) != NULL) {
		char *full;

		if (name[0] == '.')
			continue;
		full = g_build_filename(dir, name, NULL);
		if (g_file_test(full, G_FILE_TEST_IS_DIR)) {
			ret = scan_static_rec(full, depth + 1, visited, out);
			g_free(full);
		} else if (g_file_test(full, G_FILE_TEST_IS_REGULAR) &&
			   is_supported_image(name)) {
			ret = static_list_push(out, full);
			if (ret != 0)
				g_free(full);
		} else {
			g_free(full);
		}
		if (ret != 0)
			break;
	}
	g_dir_close(d);
	return ret;
}

static int cmp_path_ptr(const void *a, const void *b)
{
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;

	return g_ascii_strcasecmp(sa, sb);
}

int ms_wall_scan_static_dir(const char *root_dir,
			    struct ms_static_wall_list *out)
{
	GHashTable *visited;
	int ret;

	if (!root_dir || !out)
		return -EINVAL;
	ms_static_wall_list_destroy(out);
	if (!g_file_test(root_dir, G_FILE_TEST_IS_DIR))
		return 0;

	visited = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	ret = scan_static_rec(root_dir, 0, visited, out);
	g_hash_table_destroy(visited);
	if (ret != 0) {
		ms_static_wall_list_destroy(out);
		return ret;
	}
	if (out->count > 1)
		qsort(out->paths, out->count, sizeof(*out->paths),
		      cmp_path_ptr);
	return 0;
}

int ms_wall_scan_static(struct ms_static_wall_list *out)
{
	char root[MS_PATH_MAX];
	int ret;

	ret = ms_wall_static_root(root, sizeof(root));
	if (ret != 0)
		return ret;
	return ms_wall_scan_static_dir(root, out);
}

int ms_wall_static_dir_for_cfg(const struct ms_config *cfg,
			       char *buf, size_t cap)
{
	if (!buf || cap == 0)
		return -EINVAL;
	if (cfg && cfg->static_wall_dir[0] != '\0' &&
	    g_file_test(cfg->static_wall_dir, G_FILE_TEST_IS_DIR))
		return copy_buf(buf, cap, cfg->static_wall_dir);
	return ms_wall_static_root(buf, cap);
}

int ms_wall_scan_static_cfg(const struct ms_config *cfg,
			    struct ms_static_wall_list *out)
{
	char root[MS_PATH_MAX];
	int ret;

	ret = ms_wall_static_dir_for_cfg(cfg, root, sizeof(root));
	if (ret != 0)
		return ret;
	return ms_wall_scan_static_dir(root, out);
}

/* ---------- Steam VDF 解析与 Wallpaper Engine 快速自动检测 ---------- */

void ms_live_wall_list_init(struct ms_live_wall_list *list)
{
	if (!list)
		return;
	memset(list, 0, sizeof(*list));
}

void ms_live_wall_list_destroy(struct ms_live_wall_list *list)
{
	if (!list)
		return;
	free(list->items);
	memset(list, 0, sizeof(*list));
}

static int live_list_push(struct ms_live_wall_list *list,
			  const struct ms_live_wall_item *item)
{
	if (list->count >= list->cap) {
		size_t ncap = list->cap ? list->cap * 2 : 16;
		struct ms_live_wall_item *tmp;

		tmp = reallocarray(list->items, ncap, sizeof(*tmp));
		if (!tmp)
			return -ENOMEM;
		list->items = tmp;
		list->cap = ncap;
	}
	list->items[list->count++] = *item;
	return 0;
}

static const char *read_vdf_quoted(const char *p, char *out, size_t cap)
{
	size_t len = 0;

	while (*p && *p != '"')
		++p;
	if (*p != '"')
		return NULL;
	++p;
	while (*p && *p != '"') {
		char ch = *p++;

		if (ch == '\\' && *p)
			ch = *p++;
		if (len + 1 < cap)
			out[len++] = ch;
	}
	out[len] = '\0';
	return *p == '"' ? p + 1 : NULL;
}

static void add_unique_path(GPtrArray *arr, const char *path)
{
	char resolved[PATH_MAX];
	const char *cand = path;
	guint i;

	if (!path || path[0] == '\0')
		return;
	if (realpath(path, resolved))
		cand = resolved;
	for (i = 0; i < arr->len; ++i) {
		if (strcmp(g_ptr_array_index(arr, i), cand) == 0)
			return;
	}
	g_ptr_array_add(arr, g_strdup(cand));
}

static bool is_digits_only(const char *s)
{
	if (!s || s[0] == '\0')
		return false;
	for (; *s; ++s) {
		if (*s < '0' || *s > '9')
			return false;
	}
	return true;
}

/*
 * ms_wall_parse_steam_vdf - 解析 Steam libraryfolders.vdf 提取全部分库根目录
 *
 * 同时兼容新版 VDF 的 "path" "/mnt/games" 与旧版数字键 "1" "/mnt/games"，
 * 并经 realpath 去重以防符号链接指向同一 Steam 库时重复扫描。
 */
int ms_wall_parse_steam_vdf(const char *vdf_path, GPtrArray *lib_paths)
{
	char *txt = NULL;
	char **lines;
	int i;

	if (!vdf_path || !lib_paths)
		return -EINVAL;
	if (!g_file_get_contents(vdf_path, &txt, NULL, NULL))
		return -ENOENT;

	lines = g_strsplit(txt, "\n", -1);
	for (i = 0; lines[i]; ++i) {
		char key[64];
		char val[MS_PATH_MAX];
		const char *p = lines[i];

		p = read_vdf_quoted(p, key, sizeof(key));
		if (!p)
			continue;
		p = read_vdf_quoted(p, val, sizeof(val));
		if (!p)
			continue;
		if (g_ascii_strcasecmp(key, "path") == 0 ||
		    (is_digits_only(key) && val[0] == '/'))
			add_unique_path(lib_paths, val);
	}
	g_strfreev(lines);
	g_free(txt);
	return 0;
}

static void collect_steam_roots(GPtrArray *roots)
{
	const char *env_steam = g_getenv("STEAM_DIR");
	const char *home = g_get_home_dir();
	const char *xdg_data = g_get_user_data_dir();
	char *p;

	if (env_steam && env_steam[0] != '\0')
		add_unique_path(roots, env_steam);

	p = g_build_filename(xdg_data, "Steam", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, ".local", "share", "Steam", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, ".steam", "steam", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, ".steam", "debian-installation", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, ".steam", "root", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, ".var", "app", "com.valvesoftware.Steam",
			     ".local", "share", "Steam", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, ".var", "app", "com.valvesoftware.Steam",
			     ".steam", "steam", NULL);
	add_unique_path(roots, p);
	g_free(p);

	p = g_build_filename(home, "snap", "steam", "common",
			     ".local", "share", "Steam", NULL);
	add_unique_path(roots, p);
	g_free(p);
}

static void probe_steam_library(const char *lib_root, char *workshop_buf,
				size_t workshop_cap, char *assets_buf,
				size_t assets_cap)
{
	char *ws;
	char *as;

	if (workshop_buf[0] == '\0') {
		ws = g_build_filename(lib_root, "steamapps", "workshop",
				      "content", MS_WE_APP_ID, NULL);
		if (g_file_test(ws, G_FILE_TEST_IS_DIR))
			copy_buf(workshop_buf, workshop_cap, ws);
		g_free(ws);
	}
	if (assets_buf && assets_cap > 0 && assets_buf[0] == '\0') {
		as = g_build_filename(lib_root, "steamapps", "common",
				      "wallpaper_engine", "assets", NULL);
		if (g_file_test(as, G_FILE_TEST_IS_DIR))
			copy_buf(assets_buf, assets_cap, as);
		g_free(as);
	}
}

/*
 * ms_wall_detect_steam_we - 跨原生/Flatpak/Snap 多路径自动发现 WE 创意工坊
 *
 * 不硬编码任何用户路径：组合 $STEAM_DIR、XDG_DATA_HOME、~/.steam 及 Flatpak/
 * Snap 常见根目录，解析其 libraryfolders.vdf 并定位 431960 与 assets 目录。
 */
int ms_wall_detect_steam_we(char *workshop_buf, size_t workshop_cap,
			    char *assets_buf, size_t assets_cap)
{
	GPtrArray *roots;
	GPtrArray *libs;
	guint i;

	if (!workshop_buf || workshop_cap == 0)
		return -EINVAL;
	workshop_buf[0] = '\0';
	if (assets_buf && assets_cap > 0)
		assets_buf[0] = '\0';

	roots = g_ptr_array_new_with_free_func(g_free);
	libs = g_ptr_array_new_with_free_func(g_free);
	collect_steam_roots(roots);

	for (i = 0; i < roots->len; ++i) {
		const char *r = g_ptr_array_index(roots, i);
		char *vdf1;
		char *vdf2;

		if (!g_file_test(r, G_FILE_TEST_IS_DIR))
			continue;
		add_unique_path(libs, r);
		vdf1 = g_build_filename(r, "steamapps",
					"libraryfolders.vdf", NULL);
		vdf2 = g_build_filename(r, "config",
					"libraryfolders.vdf", NULL);
		ms_wall_parse_steam_vdf(vdf1, libs);
		ms_wall_parse_steam_vdf(vdf2, libs);
		g_free(vdf1);
		g_free(vdf2);
	}

	for (i = 0; i < libs->len; ++i) {
		probe_steam_library(g_ptr_array_index(libs, i),
				    workshop_buf, workshop_cap,
				    assets_buf, assets_cap);
		if (workshop_buf[0] != '\0' &&
		    (!assets_buf || assets_buf[0] != '\0'))
			break;
	}

	g_ptr_array_unref(libs);
	g_ptr_array_unref(roots);
	return workshop_buf[0] != '\0' ? 0 : -ENOENT;
}

static void derive_assets_from_workshop(const char *ws_dir, char *assets_buf,
					size_t assets_cap)
{
	char *d1;
	char *d2;
	char *steamapps;
	char *cand;

	if (!ws_dir || !assets_buf || assets_cap == 0)
		return;
	d1 = g_path_get_dirname(ws_dir);
	d2 = g_path_get_dirname(d1);
	steamapps = g_path_get_dirname(d2);
	cand = g_build_filename(steamapps, "common", "wallpaper_engine",
				"assets", NULL);
	if (g_file_test(cand, G_FILE_TEST_IS_DIR))
		copy_buf(assets_buf, assets_cap, cand);
	g_free(cand);
	g_free(steamapps);
	g_free(d2);
	g_free(d1);
}

int ms_wall_ensure_steam_we(struct ms_config *cfg, bool *detected_now)
{
	int ret;

	if (detected_now)
		*detected_now = false;
	if (!cfg)
		return -EINVAL;

	/* 首次检测并缓存后不再重复探测 Steam 路径，仅核验目录是否仍存在 */
	if (cfg->steam_we_dir[0] != '\0' &&
	    g_file_test(cfg->steam_we_dir, G_FILE_TEST_IS_DIR)) {
		if (cfg->steam_we_assets[0] == '\0' ||
		    !g_file_test(cfg->steam_we_assets, G_FILE_TEST_IS_DIR)) {
			size_t acap = sizeof(cfg->steam_we_assets);

			derive_assets_from_workshop(cfg->steam_we_dir,
						    cfg->steam_we_assets,
						    acap);
		}
		return 0;
	}

	ret = ms_wall_detect_steam_we(cfg->steam_we_dir,
				      sizeof(cfg->steam_we_dir),
				      cfg->steam_we_assets,
				      sizeof(cfg->steam_we_assets));
	if (ret == 0 && detected_now)
		*detected_now = true;
	return ret;
}

/* ---------- Wallpaper Engine project.json 解析与单次静态配色 ---------- */

static enum ms_live_wall_type parse_we_type(const char *s)
{
	if (!s)
		return MS_LIVE_UNKNOWN;
	if (g_ascii_strcasecmp(s, "video") == 0)
		return MS_LIVE_VIDEO;
	if (g_ascii_strcasecmp(s, "scene") == 0)
		return MS_LIVE_SCENE;
	if (g_ascii_strcasecmp(s, "web") == 0)
		return MS_LIVE_WEB;
	return MS_LIVE_UNKNOWN;
}

static JsonObject *json_obj_member(JsonObject *obj, const char *key)
{
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, key))
		return NULL;
	n = json_object_get_member(obj, key);
	return (n && JSON_NODE_HOLDS_OBJECT(n)) ?
	       json_node_get_object(n) : NULL;
}

static const char *json_str_member(JsonObject *obj, const char *key)
{
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, key))
		return NULL;
	n = json_object_get_member(obj, key);
	if (!n || !JSON_NODE_HOLDS_VALUE(n) ||
	    json_node_get_value_type(n) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(n);
}

static void parse_scheme_color(JsonObject *root, struct ms_live_wall_item *out)
{
	JsonObject *gen = json_obj_member(root, "general");
	JsonObject *props = json_obj_member(gen, "properties");
	JsonObject *sc = json_obj_member(props, "schemecolor");
	const char *val = json_str_member(sc, "value");
	float rgb[3] = { 0.0f, 0.0f, 0.0f };
	double r;
	double g;
	double b;

	if (!val || ms_parse_ascii_floats(val, rgb, 3) != 3)
		return;
	r = rgb[0];
	g = rgb[1];
	b = rgb[2];

	r = r < 0.0 ? 0.0 : (r > 1.0 ? 1.0 : r);
	g = g < 0.0 ? 0.0 : (g > 1.0 ? 1.0 : g);
	b = b < 0.0 ? 0.0 : (b > 1.0 ? 1.0 : b);
	out->scheme_color.r = (uint8_t)(r * 255.0 + 0.5);
	out->scheme_color.g = (uint8_t)(g * 255.0 + 0.5);
	out->scheme_color.b = (uint8_t)(b * 255.0 + 0.5);
	out->has_scheme_color = true;
}

static void resolve_preview_file(const char *item_dir, const char *rel,
				 char *buf, size_t cap)
{
	static const char *const fallbacks[] = {
		"preview.jpg", "preview.png", "preview.gif",
		"preview.jpeg", "preview.webp"
	};
	size_t i;

	if (rel && rel[0] != '\0') {
		char *p = g_build_filename(item_dir, rel, NULL);

		if (g_file_test(p, G_FILE_TEST_IS_REGULAR)) {
			copy_buf(buf, cap, p);
			g_free(p);
			return;
		}
		g_free(p);
	}
	for (i = 0; i < G_N_ELEMENTS(fallbacks); ++i) {
		char *p = g_build_filename(item_dir, fallbacks[i], NULL);

		if (g_file_test(p, G_FILE_TEST_IS_REGULAR)) {
			copy_buf(buf, cap, p);
			g_free(p);
			return;
		}
		g_free(p);
	}
}

static int resolve_media_file(const char *item_dir, const char *file_rel,
			      struct ms_live_wall_item *out)
{
	char *pkg;
	char *main_f = NULL;

	if (out->type == MS_LIVE_SCENE) {
		pkg = g_build_filename(item_dir, "scene.pkg", NULL);
		if (g_file_test(pkg, G_FILE_TEST_IS_REGULAR)) {
			copy_buf(out->media, sizeof(out->media), pkg);
			g_free(pkg);
			return 0;
		}
		g_free(pkg);
	}
	if (file_rel && file_rel[0] != '\0') {
		main_f = g_build_filename(item_dir, file_rel, NULL);
		if (g_file_test(main_f, G_FILE_TEST_IS_REGULAR)) {
			copy_buf(out->media, sizeof(out->media), main_f);
			g_free(main_f);
			return 0;
		}
		g_free(main_f);
	}
	return out->preview[0] != '\0' ? 0 : -ENOENT;
}

int ms_wall_load_live_item(const char *item_dir,
			   struct ms_live_wall_item *out)
{
	char *pj_path;
	char *raw = NULL;
	gsize raw_len = 0;
	const char *json_ptr;
	JsonParser *parser = NULL;
	JsonNode *root_node;
	JsonObject *obj;
	char *base = NULL;
	const char *title = NULL;
	const char *type_str = NULL;
	const char *file_str = NULL;
	const char *prev_str = NULL;
	int ret = 0;

	if (!item_dir || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	pj_path = g_build_filename(item_dir, "project.json", NULL);
	if (!g_file_get_contents(pj_path, &raw, &raw_len, NULL)) {
		ret = -ENOENT;
		/* 缺少 project.json，释放路径后退出 */
		goto out_path;
	}

	json_ptr = raw;
	/* 跳过 Windows Wallpaper Engine 常见的 UTF-8 BOM 头 */
	if (raw_len >= 3 && (uint8_t)raw[0] == 0xEF &&
	    (uint8_t)raw[1] == 0xBB && (uint8_t)raw[2] == 0xBF) {
		json_ptr += 3;
		raw_len -= 3;
	}

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json_ptr,
					(gssize)raw_len, NULL)) {
		ret = -EIO;
		/* JSON 格式错误，释放解析器后退出 */
		goto out_free;
	}
	root_node = json_parser_get_root(parser);
	if (!root_node || !JSON_NODE_HOLDS_OBJECT(root_node)) {
		ret = -EIO;
		/* 根节点非对象，释放解析器后退出 */
		goto out_free;
	}
	obj = json_node_get_object(root_node);

	base = g_path_get_basename(item_dir);
	copy_buf(out->id, sizeof(out->id), base);
	copy_buf(out->dir, sizeof(out->dir), item_dir);

	title = json_str_member(obj, "title");
	copy_buf(out->title, sizeof(out->title),
		 (title && title[0] != '\0') ? title : base);

	type_str = json_str_member(obj, "type");
	out->type = parse_we_type(type_str);

	file_str = json_str_member(obj, "file");
	prev_str = json_str_member(obj, "preview");

	parse_scheme_color(obj, out);
	resolve_preview_file(item_dir, prev_str, out->preview,
			     sizeof(out->preview));
	ret = resolve_media_file(item_dir, file_str, out);

out_free: /* 释放 JSON 解析器与原始文本缓冲区 */
	g_free(base);
	if (parser)
		g_object_unref(parser);
	g_free(raw);
out_path: /* 释放 project.json 路径字符串 */
	g_free(pj_path);
	return ret;
}

static int cmp_live_item(const void *a, const void *b)
{
	const struct ms_live_wall_item *ia = a;
	const struct ms_live_wall_item *ib = b;
	int c = g_ascii_strcasecmp(ia->title, ib->title);

	if (c != 0)
		return c;
	return strcmp(ia->id, ib->id);
}

int ms_wall_scan_live_dir(const char *workshop_dir,
			  struct ms_live_wall_list *out)
{
	GDir *d;
	const char *name;
	uint64_t sig = UINT64_C(14695981039346656037);
	size_t i;
	int ret = 0;

	if (!workshop_dir || !out)
		return -EINVAL;
	ms_live_wall_list_destroy(out);
	if (!g_file_test(workshop_dir, G_FILE_TEST_IS_DIR))
		return -ENOENT;

	d = g_dir_open(workshop_dir, 0, NULL);
	if (!d)
		return -ENOENT;
	while ((name = g_dir_read_name(d)) != NULL) {
		struct ms_live_wall_item item;
		char *sub;

		if (name[0] == '.')
			continue;
		sub = g_build_filename(workshop_dir, name, NULL);
		if (!g_file_test(sub, G_FILE_TEST_IS_DIR)) {
			g_free(sub);
			continue;
		}
		if (ms_wall_load_live_item(sub, &item) == 0 &&
		    (item.type == MS_LIVE_VIDEO ||
		     item.type == MS_LIVE_SCENE ||
		     item.type == MS_LIVE_WEB)) {
			ret = live_list_push(out, &item);
		}
		g_free(sub);
		if (ret != 0)
			break;
	}
	g_dir_close(d);
	if (ret != 0) {
		ms_live_wall_list_destroy(out);
		return ret;
	}

	if (out->count > 1)
		qsort(out->items, out->count, sizeof(*out->items),
		      cmp_live_item);

	/* 基于排序后的条目 ID 与目录 mtime 生成目录指纹，快速检测新增壁纸 */
	for (i = 0; i < out->count; ++i) {
		struct stat st;
		int64_t mt = 0;

		if (stat(out->items[i].dir, &st) == 0)
			mt = (int64_t)st.st_mtime;
		sig = fnv1a_update(sig, out->items[i].id,
				   strlen(out->items[i].id));
		sig = fnv1a_update(sig, &mt, sizeof(mt));
	}
	out->dir_sig = sig;
	return 0;
}

static struct ms_rgb rotate_rgb_hue(struct ms_rgb c, double deg)
{
	double r = c.r / 255.0;
	double g = c.g / 255.0;
	double b = c.b / 255.0;
	double rad = deg * (3.14159265358979323846 / 180.0);
	double cs = cos(rad);
	double sn = sin(rad);
	double sq3 = 0.5773502691896257;
	double m0 = cs + (1.0 - cs) / 3.0;
	double m1 = (1.0 - cs) / 3.0 - sq3 * sn;
	double m2 = (1.0 - cs) / 3.0 + sq3 * sn;
	double nr = r * m0 + g * m1 + b * m2;
	double ng = r * m2 + g * m0 + b * m1;
	double nb = r * m1 + g * m2 + b * m0;
	struct ms_rgb out;

	nr = nr < 0.0 ? 0.0 : (nr > 1.0 ? 1.0 : nr);
	ng = ng < 0.0 ? 0.0 : (ng > 1.0 ? 1.0 : ng);
	nb = nb < 0.0 ? 0.0 : (nb > 1.0 ? 1.0 : nb);
	out.r = (uint8_t)(nr * 255.0 + 0.5);
	out.g = (uint8_t)(ng * 255.0 + 0.5);
	out.b = (uint8_t)(nb * 255.0 + 0.5);
	return out;
}

/*
 * ms_wall_sample_live_palette - 为动态壁纸提取一次性的静态 Material 3 种子色
 *
 * 优先对静态封面图（preview.jpg/png/gif）执行量化采色；若无预览图则回退到
 * project.json 中的 schemecolor，并通过 120°/240° 色相旋转合成三元组种子。
 */
int ms_wall_sample_live_palette(const struct ms_live_wall_item *item,
				struct ms_rgb seeds_out[MS_SEED_COUNT],
				double *luma_out)
{
	double luma = 0.35;

	if (!item || !seeds_out)
		return -EINVAL;
	if (item->preview[0] != '\0' &&
	    ms_palette_sample_image(item->preview, seeds_out, &luma) == 0) {
		if (luma_out)
			*luma_out = luma;
		return 0;
	}
	if (item->has_scheme_color) {
		seeds_out[0] = item->scheme_color;
		seeds_out[1] = rotate_rgb_hue(item->scheme_color, 120.0);
		seeds_out[2] = rotate_rgb_hue(item->scheme_color, 240.0);
		if (luma_out) {
			*luma_out = (0.2126 * item->scheme_color.r +
				     0.7152 * item->scheme_color.g +
				     0.0722 * item->scheme_color.b) / 255.0;
		}
		return 0;
	}
	return -ENODATA;
}

/*
 * ms_wall_pick_random_idx - 从 [0, count) 均匀随机抽取不等于 cur_idx 的索引
 *
 * count > 1 且 cur_idx 合法时，在 [0, count - 1) 均匀抽样，r >= cur_idx
 * 时加 1 跳过当前壁纸，O(1) 保证绝不连抽同一张且无需拒绝采样循环。
 */
ssize_t ms_wall_pick_random_idx(size_t count, ssize_t cur_idx)
{
	guint r;

	if (count == 0)
		return -1;
	if (count == 1)
		return 0;
	if (cur_idx >= 0 && (size_t)cur_idx < count) {
		r = g_random_int_range(0, (gint)(count - 1));
		return (ssize_t)r >= cur_idx ? (ssize_t)r + 1 : (ssize_t)r;
	}
	return (ssize_t)g_random_int_range(0, (gint)count);
}

int ms_wall_rotate_minutes_valid(int mins)
{
	if (mins == 2 || mins == 6 || mins == 10 || mins == 20 || mins == 30)
		return mins;
	return 10;
}

void ms_wall_display_path(const char *path, char *buf, size_t cap)
{
	const char *home = g_get_home_dir();
	size_t hlen;

	if (!buf || cap == 0)
		return;
	if (!path || path[0] == '\0') {
		buf[0] = '\0';
		return;
	}
	hlen = home ? strlen(home) : 0;
	if (hlen > 1 && strncmp(path, home, hlen) == 0 &&
	    (path[hlen] == '/' || path[hlen] == '\0')) {
		snprintf(buf, cap, "~%s", path + hlen);
		return;
	}
	snprintf(buf, cap, "%s", path);
}

/* ---------- 自研动态壁纸守护进程控制与随机轮换逻辑 ---------- */

int ms_wall_daemon_sock_path(char *buf, size_t cap)
{
	const char *rt;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	rt = g_getenv("XDG_RUNTIME_DIR");
	if (rt && rt[0] != '\0')
		n = snprintf(buf, cap, "%s/%s", rt, WALL_SOCK_NAME);
	else
		n = snprintf(buf, cap, "/tmp/material-shell-wallpaper-%u.sock",
			     (unsigned int)getuid());
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

int ms_wall_daemon_pid_path(char *buf, size_t cap)
{
	char *dir;
	int n;

	if (!buf || cap == 0)
		return -EINVAL;
	dir = g_build_filename(g_get_user_cache_dir(), MS_APP_NAME, NULL);
	if (g_mkdir_with_parents(dir, 0755) != 0) {
		g_free(dir);
		return -EIO;
	}
	n = snprintf(buf, cap, "%s/%s", dir, WALL_PID_NAME);
	g_free(dir);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

bool ms_wall_daemon_is_running(void)
{
	char sock[MS_PATH_MAX];
	char resp[32] = "";

	if (ms_wall_daemon_sock_path(sock, sizeof(sock)) != 0)
		return false;
	return ms_shell_ipc_send_to(sock, "ping", resp, sizeof(resp)) &&
	       strcmp(resp, "ok") == 0;
}

static bool pid_matches_comm_and_uid(pid_t pid, const char *want_comm)
{
	char pbuf[64];
	struct stat st;
	char *comm = NULL;
	bool ok = false;

	if (pid <= 1)
		return false;
	snprintf(pbuf, sizeof(pbuf), "/proc/%d", (int)pid);
	if (stat(pbuf, &st) != 0 || st.st_uid != getuid())
		return false;
	snprintf(pbuf, sizeof(pbuf), "/proc/%d/comm", (int)pid);
	if (!g_file_get_contents(pbuf, &comm, NULL, NULL))
		return false;
	g_strstrip(comm);
	ok = strcmp(comm, want_comm) == 0;
	g_free(comm);
	return ok;
}

static bool proc_has_env_pair(pid_t pid, const char *pair)
{
	char pbuf[64];
	char *buf = NULL;
	gsize len = 0;
	gsize pos = 0;
	bool found = false;

	snprintf(pbuf, sizeof(pbuf), "/proc/%d/environ", (int)pid);
	if (!g_file_get_contents(pbuf, &buf, &len, NULL))
		return false;
	while (pos < len) {
		const char *ent = buf + pos;
		size_t slen = strnlen(ent, (size_t)(len - pos));

		if (strcmp(ent, pair) == 0) {
			found = true;
			break;
		}
		pos += slen + 1;
	}
	g_free(buf);
	return found;
}

void ms_wall_stop_session_swaybg(void)
{
	const char *niri_sock = g_getenv("NIRI_SOCKET");
	const char *wl_disp = g_getenv("WAYLAND_DISPLAY");
	char *pair = NULL;
	GDir *d;
	const char *name;

	if (niri_sock && niri_sock[0] != '\0')
		pair = g_strdup_printf("NIRI_SOCKET=%s", niri_sock);
	else if (wl_disp && wl_disp[0] != '\0')
		pair = g_strdup_printf("WAYLAND_DISPLAY=%s", wl_disp);
	if (!pair)
		return;

	d = g_dir_open("/proc", 0, NULL);
	if (d) {
		while ((name = g_dir_read_name(d)) != NULL) {
			pid_t pid;

			if (!is_digits_only(name))
				continue;
			pid = (pid_t)strtol(name, NULL, 10);
			if (pid_matches_comm_and_uid(pid, "swaybg") &&
			    proc_has_env_pair(pid, pair))
				kill(pid, SIGTERM);
		}
		g_dir_close(d);
	}
	g_free(pair);
}

int ms_wall_daemon_stop(void)
{
	char sock[MS_PATH_MAX];
	char pfile[MS_PATH_MAX];
	char *txt = NULL;
	int i;

	if (ms_wall_daemon_sock_path(sock, sizeof(sock)) == 0 &&
	    ms_shell_ipc_send_to(sock, "quit", NULL, 0)) {
		for (i = 0; i < 20; ++i) {
			if (!ms_wall_daemon_is_running())
				return 0;
			g_usleep(25000);
		}
	}
	if (ms_wall_daemon_pid_path(pfile, sizeof(pfile)) == 0 &&
	    g_file_get_contents(pfile, &txt, NULL, NULL)) {
		pid_t pid = (pid_t)strtol(txt, NULL, 10);

		g_free(txt);
		if (pid_matches_comm_and_uid(pid, "gamut") ||
		    pid_matches_comm_and_uid(pid, MS_APP_NAME)) {
			kill(pid, SIGTERM);
			for (i = 0; i < 20; ++i) {
				if (kill(pid, 0) != 0)
					break;
				g_usleep(25000);
			}
		}
		unlink(pfile);
	}
	if (ms_wall_daemon_sock_path(sock, sizeof(sock)) == 0)
		unlink(sock);
	return 0;
}

/*
 * ms_wall_daemon_apply_live - 通知或拉起自研动态壁纸守护 (--wallpaper-daemon)
 *
 * 优先走 UNIX 套接字 IPC "reload" 热切壁纸（毫秒响应且不重启 GL 上下文）；
 * 冷启动前先终止当前会话遗留 swaybg 并强制 GSK_RENDERER=gl 保障 EGL 渲染。
 */
int ms_wall_daemon_apply_live(const struct ms_config *cfg)
{
	char sock[MS_PATH_MAX];
	char bin_path[MS_PATH_MAX];
	char *argv[3];
	char **envp;
	GError *err = NULL;
	gboolean ok;

	if (!cfg || cfg->live_wallpaper[0] == '\0')
		return -EINVAL;
	if (!g_file_test(cfg->live_wallpaper, G_FILE_TEST_IS_DIR))
		return -ENOENT;

	/* 若自研壁纸守护已在运行则直接热切，跳过 /proc 扫描消除切换卡顿 */
	if (ms_wall_daemon_sock_path(sock, sizeof(sock)) == 0 &&
	    ms_shell_ipc_send_to(sock, "reload", NULL, 0))
		return 0;

	ms_wall_stop_session_swaybg();

	ms_self_exe_path(bin_path, sizeof(bin_path), true);
	argv[0] = bin_path;
	argv[1] = (char *)"--wallpaper-daemon";
	argv[2] = NULL;

	envp = g_get_environ();
	envp = g_environ_setenv(envp, "GSK_RENDERER", "gl", TRUE);
	ok = g_spawn_async(NULL, argv, envp,
			   G_SPAWN_STDOUT_TO_DEV_NULL |
			   G_SPAWN_STDERR_TO_DEV_NULL,
			   NULL, NULL, NULL, &err);
	g_strfreev(envp);
	if (!ok) {
		g_clear_error(&err);
		return -EIO;
	}
	return 0;
}

static int rotate_live_once(struct ms_config *cfg, struct ms_palette *pal,
			    bool apply_desktop)
{
	struct ms_live_wall_list list;
	struct ms_rgb seeds[MS_SEED_COUNT];
	double luma = cfg->wall_luma;
	ssize_t cur = -1;
	ssize_t pick;
	size_t i;

	ms_live_wall_list_init(&list);
	if (ms_wall_ensure_steam_we(cfg, NULL) != 0 ||
	    ms_wall_scan_live_dir(cfg->steam_we_dir, &list) != 0 ||
	    list.count == 0) {
		ms_live_wall_list_destroy(&list);
		return -ENOENT;
	}
	for (i = 0; i < list.count; ++i) {
		if (strcmp(list.items[i].dir, cfg->live_wallpaper) == 0) {
			cur = (ssize_t)i;
			break;
		}
	}
	pick = ms_wall_pick_random_idx(list.count, cur);
	if (pick < 0) {
		ms_live_wall_list_destroy(&list);
		return -ENOENT;
	}

	cfg->wall_kind = MS_WALL_LIVE;
	copy_buf(cfg->live_wallpaper, sizeof(cfg->live_wallpaper),
		 list.items[pick].dir);
	copy_buf(cfg->live_preview, sizeof(cfg->live_preview),
		 list.items[pick].preview);
	/* 动态壁纸仅在切换瞬间执行一次静态封面取色，绝不随帧动态变色 */
	if (ms_wall_sample_live_palette(&list.items[pick], seeds, &luma) == 0) {
		memcpy(cfg->seeds, seeds, sizeof(seeds));
		cfg->wall_luma = luma;
	}
	ms_live_wall_list_destroy(&list);

	ms_config_clamp(cfg);
	ms_palette_generate(cfg, pal);
	if (apply_desktop) {
		ms_config_save(cfg);
		ms_render_apply(cfg, pal);
		if (ms_is_niri_session())
			ms_render_deploy_user(cfg, pal);
		if (cfg->module_flags & MS_MOD_APPLY_WALL)
			ms_wall_daemon_apply_live(cfg);
		ms_bar_reload(false);
	}
	return 0;
}

static int rotate_static_once(struct ms_config *cfg, struct ms_palette *pal,
			      bool apply_desktop)
{
	struct ms_static_wall_list list;
	struct ms_rgb seeds[MS_SEED_COUNT];
	double luma = cfg->wall_luma;
	ssize_t cur = -1;
	ssize_t pick;
	size_t i;

	ms_static_wall_list_init(&list);
	if (ms_wall_scan_static_cfg(cfg, &list) != 0 || list.count == 0) {
		ms_static_wall_list_destroy(&list);
		return -ENOENT;
	}
	for (i = 0; i < list.count; ++i) {
		if (strcmp(list.paths[i], cfg->wallpaper) == 0) {
			cur = (ssize_t)i;
			break;
		}
	}
	pick = ms_wall_pick_random_idx(list.count, cur);
	if (pick < 0) {
		ms_static_wall_list_destroy(&list);
		return -ENOENT;
	}

	cfg->wall_kind = MS_WALL_STATIC;
	copy_buf(cfg->wallpaper, sizeof(cfg->wallpaper), list.paths[pick]);
	if (ms_palette_sample_image(cfg->wallpaper, seeds, &luma) == 0) {
		memcpy(cfg->seeds, seeds, sizeof(seeds));
		cfg->wall_luma = luma;
	}
	ms_static_wall_list_destroy(&list);

	ms_config_clamp(cfg);
	ms_palette_generate(cfg, pal);
	if (apply_desktop) {
		ms_config_save(cfg);
		ms_render_apply(cfg, pal);
		if (ms_is_niri_session())
			ms_render_deploy_user(cfg, pal);
		if (cfg->module_flags & MS_MOD_APPLY_WALL)
			ms_wallpaper_apply_desktop(cfg->wallpaper);
		ms_bar_reload(false);
	}
	return 0;
}

int ms_wall_rotate_once(struct ms_config *cfg, struct ms_palette *pal,
			bool apply_desktop)
{
	int ret;

	if (!cfg || !pal)
		return -EINVAL;
	if (cfg->wall_kind == MS_WALL_LIVE) {
		ret = rotate_live_once(cfg, pal, apply_desktop);
		if (ret == 0)
			return 0;
		return rotate_static_once(cfg, pal, apply_desktop);
	}
	ret = rotate_static_once(cfg, pal, apply_desktop);
	if (ret == 0)
		return 0;
	return rotate_live_once(cfg, pal, apply_desktop);
}
