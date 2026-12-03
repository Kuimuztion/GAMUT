/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * panel_core.c - 左上角快捷面板纯数据后端（通知历史 / 剪贴板历史 / 磁盘与 USB）
 *
 * 数据与持久化模型（零 GTK 依赖，支持独立单元测试）：
 *   1. 通知历史：解析 `makoctl history` 与 D-Bus 拦截事件，置顶合并去重，上限
 *      MS_NOTIF_MAX_ITEMS (120) 条并持久化到 notif-history.ini。
 *   2. 剪贴板历史：以 64 位 FNV-1a 哈希去重，支持置顶、文本 (<=256 KiB)
 *      与独立 PNG 图片落盘，淘汰旧条目时同步清理孤儿图片文件。
 *   3. 设备快照：解析 lsblk/findmnt JSON 构建物理盘、分区、挂载与 USB 树。
 */
#include <ctype.h>
#include <errno.h>
#include <glib.h>
#include <inttypes.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "panel_core.h"

#define NOTIF_HIST_FILE		"notif-history.ini"
#define CLIP_DIR_NAME		"clipboard"
#define CLIP_HIST_FILE		"history.ini"

/* ---------- 0. 通用轻量 JSON 与哈希辅助 ---------- */

/*
 * ms_clip_hash_bytes - 64 位 FNV-1a 内容指纹（用于剪贴板去重与图片命名）
 *
 * 常量 14695981039346656037 与 1099511628211 为标准 64 位 FNV-1a 参数。
 */
uint64_t ms_clip_hash_bytes(const void *data, size_t len)
{
	const unsigned char *p = data;
	uint64_t h = UINT64_C(14695981039346656037);
	size_t i;

	if (!p && len > 0)
		return h;
	for (i = 0; i < len; ++i) {
		h ^= p[i];
		h *= UINT64_C(1099511628211);
	}
	return h;
}

static const char *skip_ws(const char *p)
{
	while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		++p;
	return p;
}

static const char *find_matching_delim(const char *start, char open_c,
				       char close_c)
{
	const char *p = start;
	int depth = 0;
	bool in_str = false;

	if (!p || *p != open_c)
		return NULL;
	for (; *p; ++p) {
		if (in_str) {
			if (*p == '\\' && p[1] != '\0')
				++p;
			else if (*p == '"')
				in_str = false;
			continue;
		}
		if (*p == '"') {
			in_str = true;
		} else if (*p == open_c) {
			++depth;
		} else if (*p == close_c) {
			--depth;
			if (depth == 0)
				return p;
		}
	}
	return NULL;
}

/*
 * find_json_obj_val - 在 JSON 对象顶层 (depth==1) 查找指定键对应的值起点
 *
 * 严格跟踪嵌套深度与字符串转义，避免误命中子对象内同名键或字符串内的冒号文本。
 */
static const char *find_json_obj_val(const char *obj, const char *end,
				     const char *key)
{
	size_t klen = strlen(key);
	const char *p = obj;
	int depth = 0;

	if (!obj || !end || *obj != '{')
		return NULL;
	while (p <= end) {
		if (*p == '{' || *p == '[') {
			++depth;
			++p;
			continue;
		}
		if (*p == '}' || *p == ']') {
			--depth;
			++p;
			continue;
		}
		if (*p != '"') {
			++p;
			continue;
		}
		if (depth == 1) {
			const char *ks = p + 1;
			const char *ke = ks;

			while (ke <= end && *ke != '"') {
				if (*ke == '\\' && ke < end)
					++ke;
				++ke;
			}
			if (ke > end)
				return NULL;
			p = (ke < end) ? skip_ws(ke + 1) : end + 1;
			if (p <= end && *p == ':') {
				if ((size_t)(ke - ks) == klen &&
				    memcmp(ks, key, klen) == 0)
					return skip_ws(p + 1);
				++p;
			}
			continue;
		}
		++p;
		while (p <= end && *p != '"') {
			if (*p == '\\' && p < end)
				++p;
			++p;
		}
		if (p <= end)
			++p;
	}
	return NULL;
}

static bool parse_json_str(const char *val, const char *end,
			   char *buf, size_t cap)
{
	size_t i = 0;
	const char *p = val;

	if (!buf || cap == 0)
		return false;
	buf[0] = '\0';
	if (!p || p > end || *p != '"')
		return false;
	++p;
	while (p <= end && *p != '"' && i + 1 < cap) {
		if (*p == '\\' && p < end) {
			++p;
			if (*p == 'n') {
				buf[i++] = '\n';
				++p;
				continue;
			}
			if (*p == 'r' || *p == 't') {
				buf[i++] = ' ';
				++p;
				continue;
			}
		}
		buf[i++] = *p++;
	}
	buf[i] = '\0';
	return true;
}

static bool parse_json_u64(const char *val, const char *end, uint64_t *out)
{
	const char *p = val;
	char *eptr = NULL;
	unsigned long long v;

	if (!p || p > end || !out)
		return false;
	if (*p == '"')
		++p;
	if (p > end || !isdigit((unsigned char)*p))
		return false;
	v = strtoull(p, &eptr, 10);
	if (eptr == p)
		return false;
	*out = (uint64_t)v;
	return true;
}

static bool parse_json_bool(const char *val, const char *end)
{
	if (!val || val > end)
		return false;
	if ((size_t)(end - val + 1) >= 4 && strncmp(val, "true", 4) == 0)
		return true;
	return *val == '1';
}

static char *cache_file_path(const char *sub1, const char *sub2)
{
	char *base = g_build_filename(g_get_user_cache_dir(),
				      MS_APP_NAME, NULL);
	char *res;

	if (sub2)
		res = g_build_filename(base, sub1, sub2, NULL);
	else
		res = g_build_filename(base, sub1, NULL);
	g_free(base);
	return res;
}

/* ---------- 1. 通知中心历史存储 ---------- */

void ms_notif_store_init(struct ms_notif_store *st)
{
	if (!st)
		return;
	memset(st, 0, sizeof(*st));
	st->next_id = 1;
}

void ms_notif_store_destroy(struct ms_notif_store *st)
{
	if (!st)
		return;
	free(st->items);
	memset(st, 0, sizeof(*st));
}

void ms_notif_store_clear(struct ms_notif_store *st)
{
	if (!st)
		return;
	st->count = 0;
}

static bool notif_ensure_cap(struct ms_notif_store *st, size_t need)
{
	size_t ncap;
	struct ms_notif_item *nb;

	if (need <= st->cap)
		return true;
	ncap = st->cap == 0 ? 32 : st->cap * 2;
	if (ncap < need)
		ncap = need;
	if (ncap > MS_NOTIF_MAX_ITEMS)
		ncap = MS_NOTIF_MAX_ITEMS;
	nb = realloc(st->items, ncap * sizeof(*nb));
	if (!nb)
		return false;
	st->items = nb;
	st->cap = ncap;
	return true;
}

bool ms_notif_store_push(struct ms_notif_store *st, const char *app,
			 const char *summary, const char *body,
			 int urgency, int64_t ts)
{
	const char *a = app ? app : "";
	const char *eff_app;
	const char *s = summary ? summary : "";
	const char *b = body ? body : "";
	struct ms_notif_item it;

	if (!st)
		return false;
	if (a[0] == '\0' && s[0] == '\0' && b[0] == '\0')
		return false;
	eff_app = a[0] != '\0' ? a : "系统通知";
	if (ts <= 0)
		ts = (int64_t)time(NULL);
	if (urgency < 0)
		urgency = 0;
	if (urgency > 2)
		urgency = 2;

	/* 2 秒内完全一致的重复通知直接刷新时间戳，避免连续抖动刷屏 */
	if (st->count > 0) {
		struct ms_notif_item *top = &st->items[0];
		int64_t dt = ts - top->ts;

		if (dt < 0)
			dt = -dt;
		if (dt <= 2 && strcmp(top->app_name, eff_app) == 0 &&
		    strcmp(top->summary, s) == 0 &&
		    strcmp(top->body, b) == 0) {
			top->ts = ts;
			return true;
		}
	}

	memset(&it, 0, sizeof(it));
	it.id = st->next_id++;
	it.ts = ts;
	it.urgency = urgency;
	snprintf(it.app_name, sizeof(it.app_name), "%s", eff_app);
	snprintf(it.summary, sizeof(it.summary), "%s", s);
	snprintf(it.body, sizeof(it.body), "%s", b);

	if (st->count < MS_NOTIF_MAX_ITEMS) {
		if (!notif_ensure_cap(st, st->count + 1))
			return false;
		if (st->count > 0)
			memmove(&st->items[1], &st->items[0],
				st->count * sizeof(*st->items));
		st->items[0] = it;
		++st->count;
	} else {
		memmove(&st->items[1], &st->items[0],
			(MS_NOTIF_MAX_ITEMS - 1) * sizeof(*st->items));
		st->items[0] = it;
	}
	return true;
}

bool ms_notif_store_remove(struct ms_notif_store *st, uint64_t id)
{
	size_t i;

	if (!st || id == 0)
		return false;
	for (i = 0; i < st->count; ++i) {
		if (st->items[i].id != id)
			continue;
		if (i + 1 < st->count) {
			memmove(&st->items[i], &st->items[i + 1],
				(st->count - i - 1) * sizeof(*st->items));
		}
		--st->count;
		return true;
	}
	return false;
}

static bool notif_store_has_content(const struct ms_notif_store *st,
				    const char *app, const char *summary,
				    const char *body)
{
	size_t i;

	for (i = 0; i < st->count; ++i) {
		if (strcmp(st->items[i].app_name, app) == 0 &&
		    strcmp(st->items[i].summary, summary) == 0 &&
		    strcmp(st->items[i].body, body) == 0)
			return true;
	}
	return false;
}

/* 兼容 mako 1.10+ 扁平字符串与旧版 {"data": "..."} 包装字段 */
static const char *mako_json_field_str(JsonObject *obj, const char *k1,
				       const char *k2)
{
	JsonNode *n = NULL;

	if (!obj)
		return NULL;
	if (k1 && json_object_has_member(obj, k1))
		n = json_object_get_member(obj, k1);
	else if (k2 && json_object_has_member(obj, k2))
		n = json_object_get_member(obj, k2);
	if (!n || JSON_NODE_HOLDS_NULL(n))
		return NULL;
	if (JSON_NODE_HOLDS_VALUE(n) &&
	    json_node_get_value_type(n) == G_TYPE_STRING)
		return json_node_get_string(n);
	if (JSON_NODE_HOLDS_OBJECT(n)) {
		JsonObject *sub = json_node_get_object(n);

		if (sub && json_object_has_member(sub, "data")) {
			JsonNode *dn = json_object_get_member(sub, "data");

			if (dn && JSON_NODE_HOLDS_VALUE(dn) &&
			    json_node_get_value_type(dn) == G_TYPE_STRING)
				return json_node_get_string(dn);
		}
	}
	return NULL;
}

static int mako_json_field_urgency(JsonObject *obj)
{
	const char *s;
	JsonNode *n;

	if (!obj || !json_object_has_member(obj, "urgency"))
		return 1;
	n = json_object_get_member(obj, "urgency");
	if (n && JSON_NODE_HOLDS_OBJECT(n)) {
		JsonObject *sub = json_node_get_object(n);

		if (sub && json_object_has_member(sub, "data"))
			n = json_object_get_member(sub, "data");
	}
	if (!n || !JSON_NODE_HOLDS_VALUE(n))
		return 1;
	if (json_node_get_value_type(n) == G_TYPE_INT64) {
		gint64 v = json_node_get_int(n);

		return v <= 0 ? 0 : (v >= 2 ? 2 : 1);
	}
	if (json_node_get_value_type(n) != G_TYPE_STRING)
		return 1;
	s = json_node_get_string(n);
	if (!s)
		return 1;
	if (strcmp(s, "low") == 0)
		return 0;
	if (strcmp(s, "critical") == 0 || strcmp(s, "high") == 0)
		return 2;
	return 1;
}

size_t ms_notif_store_parse_mako_json(struct ms_notif_store *st,
				      const char *json)
{
	JsonParser *parser;
	JsonNode *root;
	JsonArray *arr = NULL;
	struct ms_notif_item *tmp = NULL;
	size_t tmp_cnt = 0;
	size_t added = 0;
	size_t k;
	guint i;
	guint len;
	int64_t now = (int64_t)time(NULL);

	if (!st || !json || json[0] == '\0')
		return 0;
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, NULL)) {
		g_object_unref(parser);
		return 0;
	}
	root = json_parser_get_root(parser);
	if (root && JSON_NODE_HOLDS_ARRAY(root)) {
		arr = json_node_get_array(root);
	} else if (root && JSON_NODE_HOLDS_OBJECT(root)) {
		/* 兼容旧版 makoctl JSON: {"data": [[{...}, ...]]} */
		JsonObject *ro = json_node_get_object(root);

		if (ro && json_object_has_member(ro, "data")) {
			JsonNode *dn = json_object_get_member(ro, "data");

			if (dn && JSON_NODE_HOLDS_ARRAY(dn)) {
				JsonArray *outer = json_node_get_array(dn);

				if (outer &&
				    json_array_get_length(outer) > 0) {
					JsonNode *f = json_array_get_element(
						outer, 0);

					if (f && JSON_NODE_HOLDS_ARRAY(f))
						arr = json_node_get_array(f);
					else
						arr = outer;
				}
			}
		}
	}
	if (!arr) {
		g_object_unref(parser);
		return 0;
	}

	len = json_array_get_length(arr);
	for (i = 0; i < len && tmp_cnt < MS_NOTIF_MAX_ITEMS; ++i) {
		JsonNode *el = json_array_get_element(arr, i);
		JsonObject *obj;
		const char *app;
		const char *sum;
		const char *body;
		struct ms_notif_item it;
		struct ms_notif_item *nb;

		if (!el || !JSON_NODE_HOLDS_OBJECT(el))
			continue;
		obj = json_node_get_object(el);
		app = mako_json_field_str(obj, "app_name", "app-name");
		sum = mako_json_field_str(obj, "summary", NULL);
		body = mako_json_field_str(obj, "body", NULL);
		memset(&it, 0, sizeof(it));
		if (app)
			snprintf(it.app_name, sizeof(it.app_name), "%s", app);
		if (sum)
			snprintf(it.summary, sizeof(it.summary), "%s", sum);
		if (body)
			snprintf(it.body, sizeof(it.body), "%s", body);
		it.urgency = mako_json_field_urgency(obj);

		if (it.app_name[0] == '\0' && it.summary[0] == '\0' &&
		    it.body[0] == '\0')
			continue;
		nb = realloc(tmp, (tmp_cnt + 1) * sizeof(*nb));
		if (!nb)
			break;
		tmp = nb;
		tmp[tmp_cnt++] = it;
	}
	g_object_unref(parser);

	/* makoctl 按最新在前输出，故逆序头插保持顶部最新 */
	for (k = tmp_cnt; k > 0; --k) {
		const struct ms_notif_item *it = &tmp[k - 1];
		const char *app = it->app_name[0] != '\0' ?
				  it->app_name : "系统通知";

		if (notif_store_has_content(st, app, it->summary, it->body))
			continue;
		if (ms_notif_store_push(st, app, it->summary, it->body,
					it->urgency, now - (int64_t)(k - 1)))
			++added;
	}
	free(tmp);
	return added;
}

int ms_notif_store_load_from(const char *path, struct ms_notif_store *st)
{
	GKeyFile *kf;
	int count;
	int i;

	if (!path || !st)
		return -EINVAL;
	ms_notif_store_clear(st);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return 0;

	kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
		g_key_file_free(kf);
		return -EIO;
	}
	count = g_key_file_get_integer(kf, "meta", "count", NULL);
	if (count > MS_NOTIF_MAX_ITEMS)
		count = MS_NOTIF_MAX_ITEMS;

	for (i = count - 1; i >= 0; --i) {
		char grp[32];
		char *app;
		char *sum;
		char *body;
		int urg;
		int64_t ts;

		snprintf(grp, sizeof(grp), "n%d", i);
		if (!g_key_file_has_group(kf, grp))
			continue;
		app = g_key_file_get_string(kf, grp, "app", NULL);
		sum = g_key_file_get_string(kf, grp, "summary", NULL);
		body = g_key_file_get_string(kf, grp, "body", NULL);
		urg = g_key_file_get_integer(kf, grp, "urgency", NULL);
		ts = (int64_t)g_key_file_get_int64(kf, grp, "ts", NULL);
		ms_notif_store_push(st, app, sum, body, urg, ts);
		g_free(app);
		g_free(sum);
		g_free(body);
	}
	g_key_file_free(kf);
	return 0;
}

int ms_notif_store_save_to(const char *path, const struct ms_notif_store *st)
{
	GKeyFile *kf;
	char *dir;
	char *data;
	gsize len = 0;
	size_t i;
	gboolean ok;

	if (!path || !st)
		return -EINVAL;
	kf = g_key_file_new();
	g_key_file_set_integer(kf, "meta", "count", (int)st->count);
	for (i = 0; i < st->count; ++i) {
		char grp[32];
		const struct ms_notif_item *it = &st->items[i];

		snprintf(grp, sizeof(grp), "n%zu", i);
		g_key_file_set_string(kf, grp, "app", it->app_name);
		g_key_file_set_string(kf, grp, "summary", it->summary);
		g_key_file_set_string(kf, grp, "body", it->body);
		g_key_file_set_integer(kf, grp, "urgency", it->urgency);
		g_key_file_set_int64(kf, grp, "ts", (gint64)it->ts);
	}

	dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0755);
	g_free(dir);

	data = g_key_file_to_data(kf, &len, NULL);
	g_key_file_free(kf);
	if (!data)
		return -ENOMEM;
	ok = g_file_set_contents(path, data, (gssize)len, NULL);
	g_free(data);
	return ok ? 0 : -EIO;
}

int ms_notif_store_load(struct ms_notif_store *st)
{
	char *path = cache_file_path(NOTIF_HIST_FILE, NULL);
	int ret = ms_notif_store_load_from(path, st);

	g_free(path);
	return ret;
}

int ms_notif_store_save(const struct ms_notif_store *st)
{
	char *path = cache_file_path(NOTIF_HIST_FILE, NULL);
	int ret = ms_notif_store_save_to(path, st);

	g_free(path);
	return ret;
}

/* ---------- 2. 剪贴板历史存储（文本 + 图片 PNG） ---------- */

static void clip_item_free_fields(struct ms_clip_item *it, bool unlink_img)
{
	if (!it)
		return;
	free(it->text);
	it->text = NULL;
	if (unlink_img && it->kind == MS_CLIP_IMAGE && it->img_path[0] != '\0')
		unlink(it->img_path);
	it->img_path[0] = '\0';
}

void ms_clip_store_init(struct ms_clip_store *st)
{
	if (!st)
		return;
	memset(st, 0, sizeof(*st));
	st->next_id = 1;
}

void ms_clip_store_destroy(struct ms_clip_store *st)
{
	size_t i;

	if (!st)
		return;
	for (i = 0; i < st->count; ++i)
		clip_item_free_fields(&st->items[i], false);
	free(st->items);
	memset(st, 0, sizeof(*st));
}

void ms_clip_store_clear(struct ms_clip_store *st, bool keep_pinned)
{
	size_t i;
	size_t out = 0;

	if (!st)
		return;
	for (i = 0; i < st->count; ++i) {
		if (keep_pinned && st->items[i].pinned) {
			if (out != i)
				st->items[out] = st->items[i];
			++out;
		} else {
			clip_item_free_fields(&st->items[i], true);
		}
	}
	st->count = out;
}

/*
 * clip_insert_pos - 返回剪贴板数组分区插入下标
 *
 * 数组分区不变量：全部置顶项（pinned==true）连续排列在前段 [0..P-1]，
 * 非置顶项排列在后段 [P..count-1]，各段内部均按最新在前顺序排列。
 */
static size_t clip_insert_pos(const struct ms_clip_store *st, bool pinned)
{
	size_t i;

	if (pinned)
		return 0;
	for (i = 0; i < st->count; ++i) {
		if (!st->items[i].pinned)
			return i;
	}
	return st->count;
}

/*
 * clip_evict_overflow - 超出容量上限时优先淘汰尾部最旧的非置顶项
 *
 * 仅当所有条目均为置顶项时才退而淘汰队尾；被淘汰图片项同步 unlink 磁盘 PNG。
 */
static void clip_evict_overflow(struct ms_clip_store *st)
{
	while (st->count > MS_CLIP_MAX_ITEMS) {
		size_t victim = st->count - 1;
		size_t i;

		for (i = st->count; i > 0; --i) {
			if (!st->items[i - 1].pinned) {
				victim = i - 1;
				break;
			}
		}
		clip_item_free_fields(&st->items[victim], true);
		if (victim + 1 < st->count) {
			memmove(&st->items[victim], &st->items[victim + 1],
				(st->count - victim - 1) * sizeof(*st->items));
		}
		--st->count;
	}
}

static bool clip_ensure_cap(struct ms_clip_store *st, size_t need)
{
	size_t ncap;
	struct ms_clip_item *nb;

	if (need <= st->cap)
		return true;
	ncap = st->cap == 0 ? 32 : st->cap * 2;
	if (ncap < need)
		ncap = need;
	nb = realloc(st->items, ncap * sizeof(*nb));
	if (!nb)
		return false;
	st->items = nb;
	st->cap = ncap;
	return true;
}

static bool clip_move_existing_up(struct ms_clip_store *st,
				  enum ms_clip_kind kind,
				  uint64_t hash, int64_t ts)
{
	size_t i;

	for (i = 0; i < st->count; ++i) {
		struct ms_clip_item saved;
		size_t dst;

		if (st->items[i].kind != kind || st->items[i].hash != hash)
			continue;
		saved = st->items[i];
		saved.ts = ts;
		dst = clip_insert_pos(st, saved.pinned);
		if (i > dst) {
			memmove(&st->items[dst + 1], &st->items[dst],
				(i - dst) * sizeof(*st->items));
			st->items[dst] = saved;
		} else {
			st->items[i] = saved;
		}
		return true;
	}
	return false;
}

static bool is_blank_utf8(const char *s)
{
	while (s && *s) {
		if (!isspace((unsigned char)*s))
			return false;
		++s;
	}
	return true;
}

bool ms_clip_store_add_text(struct ms_clip_store *st, const char *text,
			    int64_t ts)
{
	size_t len;
	uint64_t hash;
	struct ms_clip_item it;
	size_t pos;

	if (!st || !text || is_blank_utf8(text))
		return false;
	if (ts <= 0)
		ts = (int64_t)time(NULL);
	len = strlen(text);
	if (len > MS_CLIP_MAX_TEXT)
		len = MS_CLIP_MAX_TEXT;
	hash = ms_clip_hash_bytes(text, len);

	if (clip_move_existing_up(st, MS_CLIP_TEXT, hash, ts))
		return true;

	if (!clip_ensure_cap(st, st->count + 1))
		return false;
	memset(&it, 0, sizeof(it));
	it.id = st->next_id++;
	it.ts = ts;
	it.kind = MS_CLIP_TEXT;
	it.hash = hash;
	it.byte_len = len;
	it.text = malloc(len + 1);
	if (!it.text)
		return false;
	memcpy(it.text, text, len);
	it.text[len] = '\0';

	pos = clip_insert_pos(st, false);
	if (pos < st->count) {
		memmove(&st->items[pos + 1], &st->items[pos],
			(st->count - pos) * sizeof(*st->items));
	}
	st->items[pos] = it;
	++st->count;
	clip_evict_overflow(st);
	return true;
}

bool ms_clip_store_add_image(struct ms_clip_store *st, const void *png,
			     size_t len, const char *img_dir, int64_t ts)
{
	uint64_t hash;
	char *own_dir = NULL;
	const char *dir;
	char fname[64];
	char *full;
	struct ms_clip_item it;
	size_t pos;

	if (!st || !png || len == 0)
		return false;
	if (ts <= 0)
		ts = (int64_t)time(NULL);
	hash = ms_clip_hash_bytes(png, len);

	if (clip_move_existing_up(st, MS_CLIP_IMAGE, hash, ts))
		return true;

	if (img_dir && img_dir[0] != '\0') {
		dir = img_dir;
	} else {
		own_dir = cache_file_path(CLIP_DIR_NAME, NULL);
		dir = own_dir;
	}
	g_mkdir_with_parents(dir, 0755);
	snprintf(fname, sizeof(fname), "img-%016" PRIx64 ".png", hash);
	full = g_build_filename(dir, fname, NULL);
	g_free(own_dir);

	if (!g_file_set_contents(full, png, (gssize)len, NULL)) {
		g_free(full);
		return false;
	}

	if (!clip_ensure_cap(st, st->count + 1)) {
		unlink(full);
		g_free(full);
		return false;
	}
	memset(&it, 0, sizeof(it));
	it.id = st->next_id++;
	it.ts = ts;
	it.kind = MS_CLIP_IMAGE;
	it.hash = hash;
	it.byte_len = len;
	snprintf(it.img_path, sizeof(it.img_path), "%s", full);
	g_free(full);

	pos = clip_insert_pos(st, false);
	if (pos < st->count) {
		memmove(&st->items[pos + 1], &st->items[pos],
			(st->count - pos) * sizeof(*st->items));
	}
	st->items[pos] = it;
	++st->count;
	clip_evict_overflow(st);
	return true;
}

bool ms_clip_store_toggle_pin(struct ms_clip_store *st, uint64_t id)
{
	size_t i;
	struct ms_clip_item saved;
	size_t dst;

	if (!st || id == 0)
		return false;
	for (i = 0; i < st->count; ++i) {
		if (st->items[i].id != id)
			continue;
		saved = st->items[i];
		saved.pinned = !saved.pinned;
		if (i + 1 < st->count) {
			memmove(&st->items[i], &st->items[i + 1],
				(st->count - i - 1) * sizeof(*st->items));
		}
		--st->count;
		dst = clip_insert_pos(st, saved.pinned);
		if (dst < st->count) {
			memmove(&st->items[dst + 1], &st->items[dst],
				(st->count - dst) * sizeof(*st->items));
		}
		st->items[dst] = saved;
		++st->count;
		return true;
	}
	return false;
}

bool ms_clip_store_remove(struct ms_clip_store *st, uint64_t id)
{
	size_t i;

	if (!st || id == 0)
		return false;
	for (i = 0; i < st->count; ++i) {
		if (st->items[i].id != id)
			continue;
		clip_item_free_fields(&st->items[i], true);
		if (i + 1 < st->count) {
			memmove(&st->items[i], &st->items[i + 1],
				(st->count - i - 1) * sizeof(*st->items));
		}
		--st->count;
		return true;
	}
	return false;
}

int ms_clip_store_load_from(const char *path, struct ms_clip_store *st)
{
	GKeyFile *kf;
	int count;
	int i;

	if (!path || !st)
		return -EINVAL;
	ms_clip_store_destroy(st);
	ms_clip_store_init(st);
	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return 0;

	kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
		g_key_file_free(kf);
		return -EIO;
	}
	count = g_key_file_get_integer(kf, "meta", "count", NULL);
	if (count > MS_CLIP_MAX_ITEMS)
		count = MS_CLIP_MAX_ITEMS;

	for (i = 0; i < count; ++i) {
		char grp[32];
		int kind;
		struct ms_clip_item it;

		snprintf(grp, sizeof(grp), "c%d", i);
		if (!g_key_file_has_group(kf, grp))
			continue;
		memset(&it, 0, sizeof(it));
		kind = g_key_file_get_integer(kf, grp, "kind", NULL);
		it.kind = kind == MS_CLIP_IMAGE ? MS_CLIP_IMAGE : MS_CLIP_TEXT;
		it.pinned = g_key_file_get_boolean(kf, grp, "pinned", NULL);
		it.ts = (int64_t)g_key_file_get_int64(kf, grp, "ts", NULL);
		it.byte_len = (size_t)g_key_file_get_uint64(kf, grp,
							    "len", NULL);
		{
			char *hs = g_key_file_get_string(kf, grp, "hash", NULL);

			if (hs) {
				it.hash = strtoull(hs, NULL, 16);
				g_free(hs);
			}
		}
		if (it.kind == MS_CLIP_TEXT) {
			char *b64 = g_key_file_get_string(kf, grp,
							  "b64", NULL);
			gsize dlen = 0;
			guchar *raw;

			if (!b64)
				continue;
			raw = g_base64_decode(b64, &dlen);
			g_free(b64);
			if (!raw || dlen == 0) {
				g_free(raw);
				continue;
			}
			it.text = malloc(dlen + 1);
			if (!it.text) {
				g_free(raw);
				continue;
			}
			memcpy(it.text, raw, dlen);
			it.text[dlen] = '\0';
			g_free(raw);
			it.byte_len = dlen;
			if (it.hash == 0)
				it.hash = ms_clip_hash_bytes(it.text, dlen);
		} else {
			char *img = g_key_file_get_string(kf, grp,
							  "img", NULL);

			if (!img || !g_file_test(img, G_FILE_TEST_IS_REGULAR)) {
				g_free(img);
				continue;
			}
			snprintf(it.img_path, sizeof(it.img_path), "%s", img);
			g_free(img);
		}
		if (!clip_ensure_cap(st, st->count + 1)) {
			clip_item_free_fields(&it, false);
			break;
		}
		it.id = st->next_id++;
		st->items[st->count++] = it;
	}
	g_key_file_free(kf);
	return 0;
}

/*
 * ms_clip_store_save_to - 原子持久化剪贴板历史索引到 history.ini
 *
 * 文本内容经 Base64 编码落盘：避免多行文本、首尾空格或特殊控制字符被 GKeyFile
 * 截断或转义失真；图片条目仅记录缓存路径，实际 PNG 已按内容哈希独立落盘。
 */
int ms_clip_store_save_to(const char *path, const struct ms_clip_store *st)
{
	GKeyFile *kf;
	char *dir;
	char *data;
	gsize len = 0;
	size_t i;
	gboolean ok;

	if (!path || !st)
		return -EINVAL;
	kf = g_key_file_new();
	g_key_file_set_integer(kf, "meta", "count", (int)st->count);
	for (i = 0; i < st->count; ++i) {
		char grp[32];
		char hbuf[32];
		const struct ms_clip_item *it = &st->items[i];

		snprintf(grp, sizeof(grp), "c%zu", i);
		snprintf(hbuf, sizeof(hbuf), "%016" PRIx64, it->hash);
		g_key_file_set_integer(kf, grp, "kind", (int)it->kind);
		g_key_file_set_boolean(kf, grp, "pinned", it->pinned);
		g_key_file_set_int64(kf, grp, "ts", (gint64)it->ts);
		g_key_file_set_uint64(kf, grp, "len", (guint64)it->byte_len);
		g_key_file_set_string(kf, grp, "hash", hbuf);
		if (it->kind == MS_CLIP_TEXT && it->text) {
			char *b64 = g_base64_encode(
				(const guchar *)it->text, it->byte_len);

			g_key_file_set_string(kf, grp, "b64", b64);
			g_free(b64);
		} else if (it->kind == MS_CLIP_IMAGE) {
			g_key_file_set_string(kf, grp, "img", it->img_path);
		}
	}

	dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0755);
	g_free(dir);

	data = g_key_file_to_data(kf, &len, NULL);
	g_key_file_free(kf);
	if (!data)
		return -ENOMEM;
	ok = g_file_set_contents(path, data, (gssize)len, NULL);
	g_free(data);
	return ok ? 0 : -EIO;
}

int ms_clip_store_load(struct ms_clip_store *st)
{
	char *path = cache_file_path(CLIP_DIR_NAME, CLIP_HIST_FILE);
	int ret = ms_clip_store_load_from(path, st);

	g_free(path);
	return ret;
}

int ms_clip_store_save(const struct ms_clip_store *st)
{
	char *path = cache_file_path(CLIP_DIR_NAME, CLIP_HIST_FILE);
	int ret = ms_clip_store_save_to(path, st);

	g_free(path);
	return ret;
}

/* ---------- 3. 设备与磁盘分区探测模型 ---------- */

void ms_dev_snapshot_init(struct ms_dev_snapshot *snap)
{
	if (!snap)
		return;
	memset(snap, 0, sizeof(*snap));
}

void ms_dev_snapshot_destroy(struct ms_dev_snapshot *snap)
{
	if (!snap)
		return;
	free(snap->parts);
	free(snap->usb);
	memset(snap, 0, sizeof(*snap));
}

static int push_part(struct ms_dev_snapshot *snap, const struct ms_part_info *p)
{
	struct ms_part_info *nb;

	nb = realloc(snap->parts, (snap->part_count + 1) * sizeof(*nb));
	if (!nb)
		return -ENOMEM;
	snap->parts = nb;
	snap->parts[snap->part_count++] = *p;
	return 0;
}

static int push_usb(struct ms_dev_snapshot *snap,
		    const struct ms_usb_dev_info *u)
{
	struct ms_usb_dev_info *nb;

	nb = realloc(snap->usb, (snap->usb_count + 1) * sizeof(*nb));
	if (!nb)
		return -ENOMEM;
	snap->usb = nb;
	snap->usb[snap->usb_count++] = *u;
	return 0;
}

/*
 * parse_lsblk_array - 递归解析 lsblk -J 块设备树并扁平化为分区列表
 *
 * 子分区向上继承父磁盘的型号（model）、总线类型（tran）与可移动标记（rm，
 * USB 总线亦视为可移动）；过滤 loop/zram/rom/swap，且有子分区时隐藏父 disk 壳。
 */
static int parse_lsblk_array(const char *arr, const char *arr_end,
			     const char *parent_model, const char *parent_tran,
			     bool parent_rm, struct ms_dev_snapshot *snap)
{
	const char *p = arr + 1;

	while (p < arr_end) {
		const char *obj = strchr(p, '{');
		const char *end;
		const char *v;
		const char *ch_arr;
		char name[64] = "";
		char type[32] = "";
		char model[128] = "";
		char tran[32] = "";
		char pct_s[16] = "";
		struct ms_part_info pi;
		bool rm;
		bool has_children = false;

		if (!obj || obj >= arr_end)
			break;
		end = find_matching_delim(obj, '{', '}');
		if (!end || end > arr_end)
			break;
		p = end + 1;

		memset(&pi, 0, sizeof(pi));
		pi.use_pct = -1;
		v = find_json_obj_val(obj, end, "name");
		if (v)
			parse_json_str(v, end, name, sizeof(name));
		v = find_json_obj_val(obj, end, "type");
		if (v)
			parse_json_str(v, end, type, sizeof(type));
		if (name[0] == '\0' || g_str_has_prefix(name, "loop") ||
		    g_str_has_prefix(name, "zram") ||
		    strcmp(type, "rom") == 0)
			continue;

		v = find_json_obj_val(obj, end, "model");
		if (v && parse_json_str(v, end, model, sizeof(model)))
			g_strstrip(model);
		if (model[0] == '\0' && parent_model)
			snprintf(model, sizeof(model), "%s", parent_model);

		v = find_json_obj_val(obj, end, "tran");
		if (v)
			parse_json_str(v, end, tran, sizeof(tran));
		if (tran[0] == '\0' && parent_tran)
			snprintf(tran, sizeof(tran), "%s", parent_tran);

		v = find_json_obj_val(obj, end, "rm");
		rm = parent_rm || parse_json_bool(v, end) ||
		     strcmp(tran, "usb") == 0;

		ch_arr = find_json_obj_val(obj, end, "children");
		if (ch_arr && *ch_arr == '[') {
			const char *chend = find_matching_delim(ch_arr,
								'[', ']');

			if (chend && chend <= end) {
				int rc;

				has_children = strchr(ch_arr, '{') != NULL &&
					       strchr(ch_arr, '{') < chend;
				rc = parse_lsblk_array(ch_arr, chend, model,
						       tran, rm, snap);
				if (rc < 0)
					return rc;
			}
		}

		/* 若是包含子分区的整块磁盘，只展示其真实分区而不重复展示壳层 */
		if (strcmp(type, "disk") == 0 && has_children)
			continue;

		snprintf(pi.name, sizeof(pi.name), "%s", name);
		snprintf(pi.dev_path, sizeof(pi.dev_path), "/dev/%s", name);
		snprintf(pi.disk_model, sizeof(pi.disk_model), "%s", model);
		snprintf(pi.tran, sizeof(pi.tran), "%s", tran);
		pi.removable = rm;

		v = find_json_obj_val(obj, end, "label");
		if (v)
			parse_json_str(v, end, pi.label, sizeof(pi.label));
		v = find_json_obj_val(obj, end, "mountpoint");
		if (v)
			parse_json_str(v, end, pi.mountpoint,
				       sizeof(pi.mountpoint));
		v = find_json_obj_val(obj, end, "fstype");
		if (v)
			parse_json_str(v, end, pi.fstype, sizeof(pi.fstype));
		v = find_json_obj_val(obj, end, "size");
		parse_json_u64(v, end, &pi.size_bytes);
		v = find_json_obj_val(obj, end, "fsused");
		parse_json_u64(v, end, &pi.used_bytes);
		v = find_json_obj_val(obj, end, "fsavail");
		parse_json_u64(v, end, &pi.avail_bytes);
		v = find_json_obj_val(obj, end, "fsuse%");
		if (v && parse_json_str(v, end, pct_s, sizeof(pct_s)) &&
		    isdigit((unsigned char)pct_s[0]))
			pi.use_pct = (int)strtol(pct_s, NULL, 10);
		else if (pi.size_bytes > 0 && pi.used_bytes > 0)
			pi.use_pct = (int)((pi.used_bytes * 100ULL) /
					   pi.size_bytes);

		pi.mounted = pi.mountpoint[0] == '/';
		if (strcmp(pi.fstype, "swap") == 0 ||
		    strcmp(pi.mountpoint, "[SWAP]") == 0)
			continue;

		if (push_part(snap, &pi) < 0)
			return -ENOMEM;
	}
	return 0;
}

int ms_dev_parse_lsblk_json(const char *json, struct ms_dev_snapshot *snap)
{
	const char *p;
	const char *end;
	const char *arr;
	const char *arr_end;

	if (!snap)
		return -EINVAL;
	if (!json || json[0] == '\0')
		return 0;
	p = skip_ws(json);
	if (*p != '{')
		return 0;
	end = find_matching_delim(p, '{', '}');
	if (!end)
		return 0;
	arr = find_json_obj_val(p, end, "blockdevices");
	if (!arr || *arr != '[')
		return 0;
	arr_end = find_matching_delim(arr, '[', ']');
	if (!arr_end)
		return 0;
	return parse_lsblk_array(arr, arr_end, NULL, NULL, false, snap);
}

static bool read_sysfs_str(const char *dir, const char *file,
			   char *buf, size_t cap)
{
	char *path;
	char *txt = NULL;
	bool ok = false;

	if (!buf || cap == 0)
		return false;
	buf[0] = '\0';
	path = g_build_filename(dir, file, NULL);
	if (g_file_get_contents(path, &txt, NULL, NULL) && txt) {
		g_strstrip(txt);
		snprintf(buf, cap, "%s", txt);
		ok = buf[0] != '\0';
		g_free(txt);
	}
	g_free(path);
	return ok;
}

struct vid_brand {
	const char	*vid;
	const char	*name;
	bool		is_phone_oem;
};

static const struct vid_brand known_usb_vendors[] = {
	{ "18d1", "Google", true },
	{ "2717", "Xiaomi", true },
	{ "04e8", "Samsung", true },
	{ "12d1", "Huawei", true },
	{ "35b6", "Honor", true },
	{ "2a70", "OnePlus", true },
	{ "22d9", "OPPO", true },
	{ "2d95", "vivo", true },
	{ "22b8", "Motorola", true },
	{ "2b0e", "Nothing", true },
	{ "2a45", "Meizu", true },
	{ "05ac", "Apple", true },
	{ "054c", "Sony", true },
	{ "19d2", "ZTE", true },
	{ "0bb4", "HTC", true },
	{ "1004", "LG", true },
	{ "0fce", "Sony Mobile", true },
	{ "046d", "Logitech", false },
	{ "1532", "Razer", false },
	{ "0951", "Kingston", false },
	{ "0781", "SanDisk", false },
	{ "1058", "Western Digital", false },
	{ "0bc2", "Seagate", false },
	{ NULL, NULL, false },
};

static const struct vid_brand *lookup_usb_vendor(const char *vid)
{
	int i;

	for (i = 0; known_usb_vendors[i].vid; ++i) {
		if (g_ascii_strcasecmp(vid, known_usb_vendors[i].vid) == 0)
			return &known_usb_vendors[i];
	}
	return NULL;
}

static bool str_contains_ci(const char *hay, const char *needle)
{
	char *lh;
	char *ln;
	bool hit;

	if (!hay || !needle || hay[0] == '\0' || needle[0] == '\0')
		return false;
	lh = g_ascii_strdown(hay, -1);
	ln = g_ascii_strdown(needle, -1);
	hit = strstr(lh, ln) != NULL;
	g_free(lh);
	g_free(ln);
	return hit;
}

struct usb_if_caps {
	bool	has_mtp;
	bool	has_adb;
	bool	has_android;
	bool	has_storage;
	bool	has_audio;
	bool	has_hid;
};

/*
 * inspect_usb_interfaces - 扫描单 USB 设备下各接口目录判断协议能力
 *
 * Linux sysfs 中接口子目录命名形如 "<bus_id>:1.0"，关键 USB-IF 类码：
 *   06 = Still Image (MTP/PTP), ff/42/01 = Android ADB,
 *   08 = Mass Storage, 01 = Audio, 03 = HID 输入外设。
 */
static void inspect_usb_interfaces(const char *dev_dir, const char *bus_id,
				   struct usb_if_caps *caps)
{
	GDir *d = g_dir_open(dev_dir, 0, NULL);
	const char *name;
	size_t blen = strlen(bus_id);

	if (!d || !caps)
		return;
	while ((name = g_dir_read_name(d)) != NULL) {
		char *sub;
		char icls[16];
		char isub[16];
		char ipro[16];
		char iname[128];

		if (strncmp(name, bus_id, blen) != 0 || name[blen] != ':')
			continue;
		sub = g_build_filename(dev_dir, name, NULL);
		read_sysfs_str(sub, "bInterfaceClass", icls, sizeof(icls));
		read_sysfs_str(sub, "bInterfaceSubClass", isub, sizeof(isub));
		read_sysfs_str(sub, "bInterfaceProtocol", ipro, sizeof(ipro));
		read_sysfs_str(sub, "interface", iname, sizeof(iname));
		g_free(sub);

		if (strcmp(icls, "06") == 0 ||
		    str_contains_ci(iname, "mtp") ||
		    str_contains_ci(iname, "ptp"))
			caps->has_mtp = true;
		else if ((strcmp(icls, "ff") == 0 && strcmp(isub, "42") == 0 &&
			  strcmp(ipro, "01") == 0) ||
			 str_contains_ci(iname, "adb"))
			caps->has_adb = true;
		else if (str_contains_ci(iname, "android"))
			caps->has_android = true;
		else if (strcmp(icls, "08") == 0)
			caps->has_storage = true;
		else if (strcmp(icls, "01") == 0)
			caps->has_audio = true;
		else if (strcmp(icls, "03") == 0)
			caps->has_hid = true;
	}
	g_dir_close(d);
}

static int cmp_usb_devs(const void *a, const void *b)
{
	const struct ms_usb_dev_info *ua = a;
	const struct ms_usb_dev_info *ub = b;

	if (ua->kind != ub->kind)
		return ua->kind < ub->kind ? -1 : 1;
	return g_ascii_strcasecmp(ua->product, ub->product);
}

int ms_dev_scan_usb_sysfs(const char *sysfs_root, struct ms_dev_snapshot *snap)
{
	GDir *d;
	const char *name;

	if (!sysfs_root || !snap)
		return -EINVAL;
	d = g_dir_open(sysfs_root, 0, NULL);
	if (!d)
		return 0;

	while ((name = g_dir_read_name(d)) != NULL) {
		char *full;
		char cls[16];
		struct ms_usb_dev_info u;
		const struct vid_brand *vb;
		struct usb_if_caps caps;

		memset(&caps, 0, sizeof(caps));
		if (strchr(name, ':') != NULL || g_str_has_prefix(name, "usb"))
			continue;
		full = g_build_filename(sysfs_root, name, NULL);
		memset(&u, 0, sizeof(u));
		if (!read_sysfs_str(full, "idVendor", u.vid, sizeof(u.vid)) ||
		    !read_sysfs_str(full, "idProduct", u.pid, sizeof(u.pid))) {
			g_free(full);
			continue;
		}
		read_sysfs_str(full, "bDeviceClass", cls, sizeof(cls));
		/* 跳过 USB 集线器 (Hub) */
		if (strcmp(cls, "09") == 0) {
			g_free(full);
			continue;
		}

		snprintf(u.bus_id, sizeof(u.bus_id), "%s", name);
		read_sysfs_str(full, "manufacturer", u.vendor,
			       sizeof(u.vendor));
		read_sysfs_str(full, "product", u.product, sizeof(u.product));
		read_sysfs_str(full, "serial", u.serial, sizeof(u.serial));
		inspect_usb_interfaces(full, name, &caps);
		g_free(full);

		vb = lookup_usb_vendor(u.vid);
		if (u.vendor[0] == '\0' && vb)
			snprintf(u.vendor, sizeof(u.vendor), "%s", vb->name);
		if (u.product[0] == '\0')
			snprintf(u.product, sizeof(u.product),
				 "USB %s:%s", u.vid, u.pid);

		if (caps.has_mtp || caps.has_adb || caps.has_android ||
		    (vb && vb->is_phone_oem && !caps.has_hid) ||
		    str_contains_ci(u.product, "android") ||
		    str_contains_ci(u.product, "pixel") ||
		    str_contains_ci(u.product, "iphone") ||
		    str_contains_ci(u.product, "phone")) {
			u.kind = MS_USB_PHONE;
			/* 直接依据内核 USB 接口判定文件传输与调试状态 */
			if (caps.has_mtp)
				u.conn_state = MS_CONN_MTP_READY;
			else if (caps.has_adb)
				u.conn_state = MS_CONN_ADB_READY;
			else
				u.conn_state = MS_CONN_USB_ONLY;
		} else if (caps.has_storage) {
			u.kind = MS_USB_STORAGE;
			u.conn_state = MS_CONN_ACTIVE;
		} else if (caps.has_audio) {
			u.kind = MS_USB_AUDIO;
			u.conn_state = MS_CONN_ACTIVE;
		} else if (caps.has_hid) {
			u.kind = MS_USB_INPUT;
			u.conn_state = MS_CONN_ACTIVE;
		} else {
			u.kind = MS_USB_OTHER;
			u.conn_state = MS_CONN_ACTIVE;
		}

		if (push_usb(snap, &u) < 0) {
			g_dir_close(d);
			return -ENOMEM;
		}
	}
	g_dir_close(d);

	if (snap->usb_count > 1)
		qsort(snap->usb, snap->usb_count, sizeof(*snap->usb),
		      cmp_usb_devs);
	return 0;
}

static bool match_usb_mount(struct ms_dev_snapshot *snap,
			    const char *mname, const char *uri)
{
	size_t i;
	size_t phone_cnt = 0;
	ssize_t lone_phone = -1;

	for (i = 0; i < snap->usb_count; ++i) {
		struct ms_usb_dev_info *u = &snap->usb[i];

		if (u->kind == MS_USB_PHONE) {
			++phone_cnt;
			lone_phone = (ssize_t)i;
		}
		if ((u->serial[0] != '\0' && str_contains_ci(uri, u->serial)) ||
		    (u->product[0] != '\0' &&
		     (str_contains_ci(mname, u->product) ||
		      str_contains_ci(uri, u->product)))) {
			u->kind = MS_USB_PHONE;
			u->conn_state = MS_CONN_MTP_READY;
			snprintf(u->mount_uri, sizeof(u->mount_uri), "%s", uri);
			return true;
		}
	}
	if (phone_cnt == 1 && lone_phone >= 0) {
		struct ms_usb_dev_info *u = &snap->usb[lone_phone];

		u->conn_state = MS_CONN_MTP_READY;
		snprintf(u->mount_uri, sizeof(u->mount_uri), "%s", uri);
		return true;
	}
	return false;
}

void ms_dev_merge_gio_mounts(const char *text, struct ms_dev_snapshot *snap)
{
	char **lines;
	char cur_name[128] = "";
	int i;

	if (!text || !snap)
		return;
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines && lines[i]; ++i) {
		char *s = g_strstrip(lines[i]);
		const char *colon;
		const char *loc;

		if (g_str_has_prefix(s, "Mount(")) {
			colon = strstr(s, "):");
			cur_name[0] = '\0';
			if (colon) {
				const char *nm = skip_ws(colon + 2);

				snprintf(cur_name, sizeof(cur_name), "%s", nm);
			}
			continue;
		}
		loc = strstr(s, "default_location=");
		if (!loc || cur_name[0] == '\0')
			continue;
		loc += 17;
		if (!g_str_has_prefix(loc, "mtp://") &&
		    !g_str_has_prefix(loc, "gphoto2://") &&
		    !g_str_has_prefix(loc, "afc://"))
			continue;

		if (!match_usb_mount(snap, cur_name, loc)) {
			struct ms_usb_dev_info u;

			memset(&u, 0, sizeof(u));
			snprintf(u.product, sizeof(u.product), "%s", cur_name);
			snprintf(u.mount_uri, sizeof(u.mount_uri), "%s", loc);
			u.kind = MS_USB_PHONE;
			u.conn_state = MS_CONN_MTP_READY;
			push_usb(snap, &u);
		}
		cur_name[0] = '\0';
	}
	g_strfreev(lines);
	if (snap->usb_count > 1)
		qsort(snap->usb, snap->usb_count, sizeof(*snap->usb),
		      cmp_usb_devs);
}

static void extract_adb_kv(const char *line, const char *key,
			   char *buf, size_t cap)
{
	char pat[32];
	const char *p;
	size_t i = 0;

	buf[0] = '\0';
	snprintf(pat, sizeof(pat), "%s:", key);
	p = strstr(line, pat);
	if (!p)
		return;
	p += strlen(pat);
	while (*p && !isspace((unsigned char)*p) && i + 1 < cap) {
		buf[i++] = (*p == '_') ? ' ' : *p;
		++p;
	}
	buf[i] = '\0';
}

void ms_dev_merge_adb_devices(const char *text, struct ms_dev_snapshot *snap)
{
	char **lines;
	int i;

	if (!text || !snap)
		return;
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines && lines[i]; ++i) {
		char *s = g_strstrip(lines[i]);
		char serial[96] = "";
		char state[32] = "";
		char model[128] = "";
		size_t k;
		bool matched = false;
		enum ms_phone_conn_state st;

		if (s[0] == '\0' || g_str_has_prefix(s, "List of devices"))
			continue;
		if (sscanf(s, "%95s %31s", serial, state) != 2)
			continue;
		if (strcmp(state, "device") == 0)
			st = MS_CONN_ADB_READY;
		else if (strcmp(state, "unauthorized") == 0)
			st = MS_CONN_ADB_UNAUTH;
		else
			continue;

		extract_adb_kv(s, "model", model, sizeof(model));
		for (k = 0; k < snap->usb_count; ++k) {
			struct ms_usb_dev_info *u = &snap->usb[k];

			if (u->serial[0] == '\0' ||
			    strcmp(u->serial, serial) != 0)
				continue;
			u->kind = MS_USB_PHONE;
			if (model[0] != '\0')
				snprintf(u->product, sizeof(u->product),
					 "%s", model);
			/* 若已有 MTP 挂载则保留文件传输就绪态 */
			if (u->conn_state != MS_CONN_MTP_READY)
				u->conn_state = st;
			matched = true;
			break;
		}
		if (!matched) {
			struct ms_usb_dev_info u;

			memset(&u, 0, sizeof(u));
			snprintf(u.serial, sizeof(u.serial), "%s", serial);
			snprintf(u.vendor, sizeof(u.vendor), "Android");
			snprintf(u.product, sizeof(u.product), "%s",
				 model[0] != '\0' ? model : serial);
			u.kind = MS_USB_PHONE;
			u.conn_state = st;
			push_usb(snap, &u);
		}
	}
	g_strfreev(lines);
	if (snap->usb_count > 1)
		qsort(snap->usb, snap->usb_count, sizeof(*snap->usb),
		      cmp_usb_devs);
}

static char *run_probe_cmd(char **argv)
{
	char *out = NULL;
	gint status = 0;

	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL,
			  NULL, NULL, &out, NULL, &status, NULL)) {
		g_free(out);
		return NULL;
	}
	return out;
}

/*
 * ms_dev_snapshot_collect - 串联四路探测源汇总完整块设备与外设快照
 *
 * 采集顺序与融合策略：
 *   1. lsblk -J 获取全部物理磁盘分区与容量占用；
 *   2. /sys/bus/usb/devices 零子进程识别已接入 USB 手机与外设；
 *   3. gio mount -li 关联 GVFS MTP/gphoto2/AFC 挂载 URI；
 *   4. adb devices -l 补全 Android 真实型号与 USB 调试授权状态；
 *   5. 未装 gvfs-mtp 时为存在 KDE Dolphin 的环境兜底补齐 mtp:/ 入口。
 */
int ms_dev_snapshot_collect(struct ms_dev_snapshot *snap)
{
	char *bin;
	char *out;

	if (!snap)
		return -EINVAL;
	ms_dev_snapshot_destroy(snap);
	ms_dev_snapshot_init(snap);

	bin = g_find_program_in_path("lsblk");
	if (bin) {
		char *argv[] = {
			bin, (char *)"-J", (char *)"-b", (char *)"-o",
			(char *)"NAME,LABEL,MOUNTPOINT,SIZE,FSUSED,"
				"FSAVAIL,FSUSE%,FSTYPE,RM,TRAN,MODEL,TYPE",
			NULL
		};

		out = run_probe_cmd(argv);
		if (out) {
			ms_dev_parse_lsblk_json(out, snap);
			g_free(out);
		}
		g_free(bin);
	}

	ms_dev_scan_usb_sysfs("/sys/bus/usb/devices", snap);

	bin = g_find_program_in_path("gio");
	if (bin) {
		char *argv[] = { bin, (char *)"mount", (char *)"-li", NULL };

		out = run_probe_cmd(argv);
		if (out) {
			ms_dev_merge_gio_mounts(out, snap);
			g_free(out);
		}
		g_free(bin);
	}

	bin = g_find_program_in_path("adb");
	if (bin) {
		char *argv[] = { bin, (char *)"devices", (char *)"-l", NULL };

		out = run_probe_cmd(argv);
		if (out) {
			ms_dev_merge_adb_devices(out, snap);
			g_free(out);
		}
		g_free(bin);
	}

	/* 若未装 gvfs-mtp 但存在 KDE Dolphin，为 MTP 手机补全 mtp:/ 入口 */
	bin = g_find_program_in_path("dolphin");
	if (bin) {
		size_t i;

		for (i = 0; i < snap->usb_count; ++i) {
			struct ms_usb_dev_info *u = &snap->usb[i];

			if (u->kind == MS_USB_PHONE &&
			    u->conn_state == MS_CONN_MTP_READY &&
			    u->mount_uri[0] == '\0')
				snprintf(u->mount_uri, sizeof(u->mount_uri),
					 "mtp:/");
		}
		g_free(bin);
	}
	return 0;
}

void ms_dev_format_bytes(uint64_t bytes, char *buf, size_t cap)
{
	static const char *const units[] = { "B", "KB", "MB", "GB", "TB" };
	double val = (double)bytes;
	int u = 0;

	if (!buf || cap == 0)
		return;
	while (val >= 1024.0 && u < 4) {
		val /= 1024.0;
		++u;
	}
	if (u == 0)
		snprintf(buf, cap, "%" PRIu64 " B", bytes);
	else
		snprintf(buf, cap, "%.1f %s", val, units[u]);
}
