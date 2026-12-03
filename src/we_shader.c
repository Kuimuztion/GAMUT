/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * we_shader.c - Wallpaper Engine 着色器预处理器与 GLSL 330 Core 转译器
 *
 * 转译流水线：
 *   1. 从 VFS 递归内联 `#include`（以小写路径集合防重复包含与循环引用）。
 *   2. 扫描注释中的 `[COMBO]`、`material` 注解，自动注入组合宏与 `TEXnFORMAT`
 *      通道格式宏，并提取所有可覆盖 uniform 的默认值与材质键映射。
 *   3. 注入 GLSL 330 Core 前导（含 `mul()` 重载与安全 `ms_pow()` 防 NaN），
 *      将 `attribute`/`varying`/`gl_FragColor` 改写为现代 GLSL 330 管线语法。
 */
#include <ctype.h>
#include <errno.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shell_ipc.h"
#include "we_shader.h"

#define WE_INCLUDE_MAX_DEPTH	16

/*
 * OpenGL 3.3 Core 兼容前导：将 Wallpaper Engine 的 HLSL/GLSL 混合语法
 * 映射为标准 GLSL 330 core，使用函数重载实现 mul() 兼顾行/列向量乘法。
 */
static const char we_glsl_prelude[] =
	"#version 330 core\n"
	"#define GLSL 1\n"
	"#define HLSL 0\n"
	"#define CAST2(x) vec2(x)\n"
	"#define CAST3(x) vec3(x)\n"
	"#define CAST4(x) vec4(x)\n"
	"#define CAST3X3(x) mat3(x)\n"
	"#define float2 vec2\n"
	"#define float3 vec3\n"
	"#define float4 vec4\n"
	"#define half float\n"
	"#define half2 vec2\n"
	"#define half3 vec3\n"
	"#define half4 vec4\n"
	"#define float2x2 mat2\n"
	"#define float3x3 mat3\n"
	"#define float4x4 mat4\n"
	"#define frac fract\n"
	"#define saturate(x) clamp((x), 0.0, 1.0)\n"
	"#define atan2 atan\n"
	"#define lerp mix\n"
	"#define ddx dFdx\n"
	"#define ddy dFdy\n"
	"#define rsqrt inversesqrt\n"
	"#define texSample2D texture\n"
	"#define texSample2DLod textureLod\n"
	"#define texture2D texture\n"
	"#define texture2DLod textureLod\n"
	"#define texture2DProj textureProj\n"
	"#define textureCube texture\n"
	"vec4 mul(vec4 v, mat4 m) { return m * v; }\n"
	"vec4 mul(mat4 m, vec4 v) { return m * v; }\n"
	"vec3 mul(vec3 v, mat3 m) { return m * v; }\n"
	"vec3 mul(mat3 m, vec3 v) { return m * v; }\n"
	"vec2 mul(vec2 v, mat2 m) { return m * v; }\n"
	"vec2 mul(mat2 m, vec2 v) { return m * v; }\n"
	"vec3 mul(vec4 v, mat4x3 m) { return m * v; }\n"
	"vec3 mul(mat4x3 m, vec4 v) { return m * v; }\n"
	"vec4 mul(vec3 v, mat4x3 m) { return v * m; }\n"
	"mat4 mul(mat4 a, mat4 b) { return b * a; }\n"
	"mat3 mul(mat3 a, mat3 b) { return b * a; }\n"
	"mat2 mul(mat2 a, mat2 b) { return b * a; }\n"
	"float ms_pow(float a, float b) {\n"
	"  return pow(max(abs(a), 1e-8), b);\n"
	"}\n"
	"vec2 ms_pow(vec2 a, vec2 b) {\n"
	"  return pow(max(abs(a), vec2(1e-8)), b);\n"
	"}\n"
	"vec3 ms_pow(vec3 a, vec3 b) {\n"
	"  return pow(max(abs(a), vec3(1e-8)), b);\n"
	"}\n"
	"vec4 ms_pow(vec4 a, vec4 b) {\n"
	"  return pow(max(abs(a), vec4(1e-8)), b);\n"
	"}\n"
	"#define pow ms_pow\n";

static const char *skip_bom(const char *s)
{
	if ((uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB &&
	    (uint8_t)s[2] == 0xBF)
		return s + 3;
	return s;
}

static bool parse_include_line(const char *line, char *inc_out, size_t cap)
{
	const char *p = line;
	const char *q;
	size_t len;

	while (*p == ' ' || *p == '\t')
		++p;
	if (strncmp(p, "#include", 8) != 0)
		return false;
	p += 8;
	while (*p == ' ' || *p == '\t')
		++p;
	if (*p != '"')
		return false;
	++p;
	q = strchr(p, '"');
	if (!q || q == p)
		return false;
	len = (size_t)(q - p);
	if (len >= cap)
		return false;
	memcpy(inc_out, p, len);
	inc_out[len] = '\0';
	return true;
}

static void expand_includes_rec(const struct ms_we_vfs *vfs, const char *src,
				int depth, GHashTable *seen, GString *out);

static void inline_include_file(const struct ms_we_vfs *vfs, const char *inc,
				int depth, GHashTable *seen, GString *out)
{
	char *low = g_ascii_strdown(inc, -1);
	char rel[300];
	uint8_t *buf = NULL;

	if (g_hash_table_contains(seen, low)) {
		g_free(low);
		return;
	}
	g_hash_table_add(seen, low);
	snprintf(rel, sizeof(rel), "shaders/%s", inc);
	if (ms_we_vfs_read(vfs, rel, &buf, NULL) != 0)
		ms_we_vfs_read(vfs, inc, &buf, NULL);
	if (!buf)
		return;
	expand_includes_rec(vfs, (const char *)buf, depth + 1, seen, out);
	g_string_append_c(out, '\n');
	free(buf);
}

static void expand_includes_rec(const struct ms_we_vfs *vfs, const char *src,
				int depth, GHashTable *seen, GString *out)
{
	const char *p = skip_bom(src);

	if (depth > WE_INCLUDE_MAX_DEPTH)
		return;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t llen = nl ? (size_t)(nl - p) : strlen(p);
		char *line = g_strndup(p, llen);
		char inc[256];

		if (parse_include_line(line, inc, sizeof(inc))) {
			inline_include_file(vfs, inc, depth, seen, out);
		} else {
			const char *t = line;

			while (*t == ' ' || *t == '\t')
				++t;
			if (strncmp(t, "#version", 8) != 0) {
				g_string_append_len(out, line, (gssize)llen);
				g_string_append_c(out, '\n');
			}
		}
		g_free(line);
		if (!nl)
			break;
		p = nl + 1;
	}
}

static void set_combo_if_absent(GHashTable *combos, const char *name, int val)
{
	if (!name || name[0] == '\0')
		return;
	if (!g_hash_table_contains(combos, name))
		g_hash_table_insert(combos, g_strdup(name),
				    GINT_TO_POINTER(val));
}

static JsonObject *parse_comment_json(const char *json_start,
				      JsonParser **parser_out)
{
	JsonParser *p = json_parser_new();
	JsonNode *root;

	if (!json_parser_load_from_data(p, json_start, -1, NULL)) {
		g_object_unref(p);
		return NULL;
	}
	root = json_parser_get_root(p);
	if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
		g_object_unref(p);
		return NULL;
	}
	*parser_out = p;
	return json_node_get_object(root);
}

static void parse_default_vec(JsonNode *node, float out[4], int comps)
{
	if (!node)
		return;
	if (JSON_NODE_HOLDS_VALUE(node)) {
		GType t = json_node_get_value_type(node);

		if (t == G_TYPE_STRING) {
			const char *s = json_node_get_string(node);

			if (s)
				ms_parse_ascii_floats(s, out, 4);
		} else if (t == G_TYPE_DOUBLE || t == G_TYPE_INT64 ||
			   t == G_TYPE_BOOLEAN) {
			float v = (float)json_node_get_double(node);
			int i;

			for (i = 0; i < comps && i < 4; ++i)
				out[i] = v;
		}
	}
}

static int type_to_comps(const char *type)
{
	if (strcmp(type, "float") == 0 || strcmp(type, "int") == 0 ||
	    strcmp(type, "bool") == 0)
		return 1;
	if (strcmp(type, "vec2") == 0 || strcmp(type, "float2") == 0)
		return 2;
	if (strcmp(type, "vec3") == 0 || strcmp(type, "float3") == 0)
		return 3;
	if (strcmp(type, "vec4") == 0 || strcmp(type, "float4") == 0)
		return 4;
	return 0;
}

static const char *anno_str(JsonObject *obj, const char *key)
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

static int anno_int(JsonObject *obj, const char *key, int def)
{
	JsonNode *n;
	GType t;

	if (!obj || !json_object_has_member(obj, key))
		return def;
	n = json_object_get_member(obj, key);
	if (!n || !JSON_NODE_HOLDS_VALUE(n))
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

static void handle_sampler_anno(int slot, JsonObject *obj,
				const struct ms_we_shader_opts *opts,
				GHashTable *combos,
				struct ms_we_shader_result *res)
{
	const char *def_tex = anno_str(obj, "default");
	const char *combo = anno_str(obj, "combo");
	bool has_tex;

	if (slot < 0 || slot >= MS_WE_MAX_TEX_SLOTS)
		return;
	if (def_tex && def_tex[0] != '\0' && res->tex_defaults[slot][0] == '\0')
		snprintf(res->tex_defaults[slot],
			 sizeof(res->tex_defaults[slot]), "%s", def_tex);
	if (def_tex && strcmp(def_tex, "_rt_FullFrameBuffer") == 0)
		res->uses_fb = true;

	if (!combo || combo[0] == '\0')
		return;
	has_tex = (opts && opts->pass_tex[slot] &&
		   opts->pass_tex[slot][0] != '\0') ||
		  (res->tex_defaults[slot][0] != '\0');
	set_combo_if_absent(combos, combo, has_tex ? 1 : 0);
}

static void record_uniform_bind(const char *gl_name, int comps,
				JsonObject *obj,
				struct ms_we_shader_result *res)
{
	const char *mat_key = anno_str(obj, "material");
	struct ms_we_uniform_bind *b;
	size_t i;

	if (!mat_key || mat_key[0] == '\0')
		return;

	for (i = 0; i < res->bind_cnt; ++i) {
		if (strcmp(res->binds[i].gl_name, gl_name) == 0 &&
		    strcmp(res->binds[i].mat_key, mat_key) == 0)
			return;
	}
	if (res->bind_cnt >= MS_WE_MAX_UNIFORMS)
		return;

	b = &res->binds[res->bind_cnt++];
	memset(b, 0, sizeof(*b));
	snprintf(b->gl_name, sizeof(b->gl_name), "%s", gl_name);
	snprintf(b->mat_key, sizeof(b->mat_key), "%s", mat_key);
	b->comps = comps;
	if (json_object_has_member(obj, "default"))
		parse_default_vec(json_object_get_member(obj, "default"),
				  b->def, comps);
}

static void scan_uniform_line(const char *line,
			      const struct ms_we_shader_opts *opts,
			      GHashTable *combos,
			      struct ms_we_shader_result *res)
{
	const char *cmt = strstr(line, "//");
	const char *brace;
	char utype[32];
	char uname[64];
	JsonParser *parser = NULL;
	JsonObject *obj;

	if (!cmt)
		return;
	brace = strchr(cmt, '{');
	if (!brace)
		return;
	if (sscanf(line, " uniform %31s %63[^; \t[]", utype, uname) != 2)
		return;

	obj = parse_comment_json(brace, &parser);
	if (!obj)
		return;
	if (strcmp(utype, "sampler2D") == 0 &&
	    strncmp(uname, "g_Texture", 9) == 0) {
		int slot = atoi(uname + 9);

		handle_sampler_anno(slot, obj, opts, combos, res);
	} else {
		int comps = type_to_comps(utype);

		if (comps > 0)
			record_uniform_bind(uname, comps, obj, res);
	}
	g_object_unref(parser);
}

static void parse_combo_tag(const char *combo_tag, GHashTable *combos)
{
	const char *brace = strchr(combo_tag, '{');
	JsonParser *parser = NULL;
	JsonObject *obj;
	const char *cn;
	int dv = 0;

	if (!brace)
		return;
	obj = parse_comment_json(brace, &parser);
	if (!obj)
		return;
	cn = anno_str(obj, "combo");
	if (cn && cn[0] != '\0') {
		dv = anno_int(obj, "default", 0);
		set_combo_if_absent(combos, cn, dv);
	}
	g_object_unref(parser);
}

/*
 * scan_shader_annotations - 扫描源码注释中的 WE 专有 [COMBO] 与 uniform 注解
 *
 * Wallpaper Engine 在行尾注释内嵌入 JSON 元数据，例如：
 *   // [COMBO] {"combo":"MODE","default":1}
 *   uniform float u_Speed; // {"material":"speed","default":1.0}
 * 本函数逐行提取组合宏默认值及材质名到 GLSL uniform 的绑定映射，供运行时按
 * 通道配置注入数值与纹理槽。
 */
static void scan_shader_annotations(const char *src,
				    const struct ms_we_shader_opts *opts,
				    GHashTable *combos,
				    struct ms_we_shader_result *res)
{
	const char *p = src;

	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t llen = nl ? (size_t)(nl - p) : strlen(p);
		char *line = g_strndup(p, llen);
		const char *combo_tag = strstr(line, "[COMBO]");

		if (combo_tag)
			parse_combo_tag(combo_tag, combos);
		else if (strstr(line, "uniform ") != NULL)
			scan_uniform_line(line, opts, combos, res);
		g_free(line);
		if (!nl)
			break;
		p = nl + 1;
	}
}

static bool is_ident_ch(char c)
{
	return isalnum((unsigned char)c) || c == '_';
}

/*
 * rewrite_glsl330_body - 将旧式 attribute/varying/gl_FragColor 词法转译为
 * GLSL 330 core，跳过注释内容以避免误改说明文本。
 */
static void rewrite_glsl330_body(const char *src, bool is_frag, GString *out)
{
	const char *p = src;

	while (*p) {
		if (p[0] == '/' && p[1] == '/') {
			const char *nl = strchr(p, '\n');
			size_t n = nl ? (size_t)(nl - p + 1) : strlen(p);

			g_string_append_len(out, p, (gssize)n);
			p += n;
			continue;
		}
		if (p[0] == '/' && p[1] == '*') {
			const char *end = strstr(p + 2, "*/");
			size_t n = end ? (size_t)(end - p + 2) : strlen(p);

			g_string_append_len(out, p, (gssize)n);
			p += n;
			continue;
		}
		if (isalpha((unsigned char)*p) || *p == '_') {
			const char *s = p;
			size_t len;

			while (is_ident_ch(*p))
				++p;
			len = (size_t)(p - s);
			if (!is_frag && len == 9 &&
			    memcmp(s, "attribute", 9) == 0) {
				g_string_append(out, "in");
			} else if (len == 7 && memcmp(s, "varying", 7) == 0) {
				g_string_append(out, is_frag ? "in" : "out");
			} else if (is_frag && len == 12 &&
				   memcmp(s, "gl_FragColor", 12) == 0) {
				g_string_append(out, "ms_FragColor");
			} else {
				g_string_append_len(out, s, (gssize)len);
			}
			continue;
		}
		g_string_append_c(out, *p++);
	}
}

/*
 * emit_header_and_combos - 注入 GLSL 330 core 兼容序言、组合宏与纹理格式宏
 *
 * 除了 SHADER_VERTEX/SHADER_FRAGMENT 阶段宏与全部合并后的 combo 整数宏外，
 * 为每个纹理槽输出 TEXnFORMAT，使内置着色器能正确区分 R8/RG88 通道与 RGBA。
 */
static void emit_header_and_combos(GString *out, bool is_frag,
				   GHashTable *combos,
				   const struct ms_we_shader_opts *opts)
{
	GHashTableIter iter;
	gpointer key;
	gpointer val;
	int i;

	g_string_append(out, we_glsl_prelude);
	g_string_append(out, is_frag ? "#define SHADER_FRAGMENT 1\n" :
				       "#define SHADER_VERTEX 1\n");
	if (is_frag) {
		g_string_append(out, "out vec4 ms_FragColor;\n");
		g_string_append(out, "uniform sampler2D g_Texture0;\n");
	}

	g_hash_table_iter_init(&iter, combos);
	while (g_hash_table_iter_next(&iter, &key, &val)) {
		g_string_append_printf(out, "#define %s %d\n",
				       (const char *)key,
				       GPOINTER_TO_INT(val));
	}
	for (i = 0; i < MS_WE_MAX_TEX_SLOTS; ++i) {
		int fmt = opts ? opts->tex_fmts[i] : 0;

		g_string_append_printf(out, "#define TEX%dFORMAT %d\n", i, fmt);
	}
	g_string_append_c(out, '\n');
}

static int load_shader_stage(const struct ms_we_vfs *vfs,
			     const char *shader_name, const char *ext,
			     GString **expanded_out)
{
	char rel[320];
	uint8_t *raw = NULL;
	GHashTable *seen;
	GString *exp;

	snprintf(rel, sizeof(rel), "shaders/%s.%s", shader_name, ext);
	if (ms_we_vfs_read(vfs, rel, &raw, NULL) != 0)
		return -ENOENT;

	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	exp = g_string_new(NULL);
	expand_includes_rec(vfs, (const char *)raw, 0, seen, exp);
	g_hash_table_destroy(seen);
	free(raw);
	*expanded_out = exp;
	return 0;
}

/*
 * ms_we_shader_build - 将 WE 着色器对编译预处理为可链接的 GLSL 330 core 源码
 *
 * 三段流水线：
 *   1. 递归展开 shaders/<name>.vert/.frag 中的 #include（带去重防止循环包含）。
 *   2. 合并材质传入的 pass_combos 与源码默认注解，并检测是否采样主帧缓冲。
 *   3. 输出兼容头并做词法重写（attribute/varying/gl_FragColor），产物所有权
 *      移交调用方，需由 ms_we_shader_result_destroy() 释放。
 */
int ms_we_shader_build(const struct ms_we_vfs *vfs, const char *shader_name,
		       const struct ms_we_shader_opts *opts,
		       struct ms_we_shader_result *out)
{
	GString *v_exp = NULL;
	GString *f_exp = NULL;
	GString *v_final;
	GString *f_final;
	GHashTable *combos;
	int i;
	int ret;

	if (!vfs || !shader_name || shader_name[0] == '\0' || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	ret = load_shader_stage(vfs, shader_name, "vert", &v_exp);
	if (ret != 0)
		return ret;
	ret = load_shader_stage(vfs, shader_name, "frag", &f_exp);
	if (ret != 0) {
		g_string_free(v_exp, TRUE);
		return ret;
	}

	combos = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (opts && opts->pass_combos) {
		GHashTableIter it;
		gpointer k;
		gpointer v;

		g_hash_table_iter_init(&it, opts->pass_combos);
		while (g_hash_table_iter_next(&it, &k, &v))
			g_hash_table_insert(combos, g_strdup(k), v);
	}
	if (opts) {
		for (i = 0; i < MS_WE_MAX_TEX_SLOTS; ++i) {
			if (opts->pass_tex[i] &&
			    strcmp(opts->pass_tex[i],
				   "_rt_FullFrameBuffer") == 0)
				out->uses_fb = true;
		}
	}

	scan_shader_annotations(v_exp->str, opts, combos, out);
	scan_shader_annotations(f_exp->str, opts, combos, out);

	v_final = g_string_new(NULL);
	f_final = g_string_new(NULL);
	emit_header_and_combos(v_final, false, combos, opts);
	rewrite_glsl330_body(v_exp->str, false, v_final);
	emit_header_and_combos(f_final, true, combos, opts);
	rewrite_glsl330_body(f_exp->str, true, f_final);

	out->vert_src = g_string_free(v_final, FALSE);
	out->frag_src = g_string_free(f_final, FALSE);

	g_hash_table_destroy(combos);
	g_string_free(v_exp, TRUE);
	g_string_free(f_exp, TRUE);
	return 0;
}

void ms_we_shader_result_destroy(struct ms_we_shader_result *res)
{
	if (!res)
		return;
	g_free(res->vert_src);
	g_free(res->frag_src);
	memset(res, 0, sizeof(*res));
}
