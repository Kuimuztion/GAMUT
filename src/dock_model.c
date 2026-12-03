/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * dock_model.c - 底部任务栏窗口聚合、自定义拖拽排序与 Niri 事件流增量模型
 *
 * 设计分离：本模块为纯数据与算法层（零 GTK 依赖），便于单元测试全覆盖验证：
 *   1. 将多窗口按小写 app_id 聚合成单一应用分组（无 app_id 回退 win:<id>），
 *      组内按窗口 ID 升序排列保持视觉次序稳定。
 *   2. 维护用户拖拽排序的持久化顺序表 (~/.config/material-shell/dock-order.txt)
 *      及带 4px 迟滞死区的拖拽目标槽位计算，杜绝边界来回抖动。
 *   3. 直接解析 Niri JSON IPC 增量事件（WindowsChanged / FocusChanged 等）
 *      原地更新窗口切片，免去每次焦点切换全量重启子进程。
 */
#include <ctype.h>
#include <errno.h>
#include <glib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "dock_model.h"

#define DOCK_ORDER_FILE		"dock-order.txt"
#define DOCK_DRAG_HYST_PX	4.0

static bool is_ascii_space(unsigned char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * ms_dock_group_key - 计算窗口的规范分组键
 *
 * 同一应用多实例共享小写 app_id；若特殊/XWayland 窗口 app_id 为空，则回退
 * "win:<id>" 各自成组，避免无关匿名窗口被误合为一组。
 */
void ms_dock_group_key(const struct ms_dock_win *w, char *out, size_t cap)
{
	const char *s;
	const char *end;
	size_t n = 0;

	if (!out || cap == 0)
		return;
	out[0] = '\0';
	if (!w)
		return;

	s = w->app_id;
	while (*s && is_ascii_space((unsigned char)*s))
		++s;
	end = s + strlen(s);
	while (end > s && is_ascii_space((unsigned char)end[-1]))
		--end;

	if (end == s) {
		snprintf(out, cap, "win:%s", w->id);
		return;
	}
	while (s < end && n + 1 < cap) {
		out[n++] = (char)tolower((unsigned char)*s);
		++s;
	}
	out[n] = '\0';
}

void ms_dock_group_list_init(struct ms_dock_group_list *list)
{
	if (!list)
		return;
	list->items = NULL;
	list->count = 0;
}

void ms_dock_group_list_destroy(struct ms_dock_group_list *list)
{
	size_t i;

	if (!list)
		return;
	for (i = 0; i < list->count; ++i)
		free(list->items[i].wins);
	free(list->items);
	list->items = NULL;
	list->count = 0;
}

static int cmp_dock_win_id(const void *pa, const void *pb)
{
	const struct ms_dock_win *a = pa;
	const struct ms_dock_win *b = pb;
	char *ea = NULL;
	char *eb = NULL;
	long long na = strtoll(a->id, &ea, 10);
	long long nb = strtoll(b->id, &eb, 10);

	/* 数字 ID（如 Niri 递增窗口 ID）按数值升序，保持会话顺序稳定 */
	if (a->id[0] != '\0' && ea && *ea == '\0' &&
	    b->id[0] != '\0' && eb && *eb == '\0') {
		if (na < nb)
			return -1;
		if (na > nb)
			return 1;
		return 0;
	}
	return strcmp(a->id, b->id);
}

static struct ms_dock_group *find_or_add_group(struct ms_dock_group_list *out,
					       const char *key)
{
	size_t i;
	struct ms_dock_group *ni;
	struct ms_dock_group *g;

	for (i = 0; i < out->count; ++i) {
		if (strcmp(out->items[i].key, key) == 0)
			return &out->items[i];
	}
	ni = realloc(out->items, (out->count + 1) * sizeof(*ni));
	if (!ni)
		return NULL;
	out->items = ni;
	g = &out->items[out->count];
	memset(g, 0, sizeof(*g));
	snprintf(g->key, sizeof(g->key), "%s", key);
	g->focused_idx = -1;
	++out->count;
	return g;
}

static int append_group_win(struct ms_dock_group *g,
			    const struct ms_dock_win *w)
{
	struct ms_dock_win *nw;

	nw = realloc(g->wins, (g->count + 1) * sizeof(*nw));
	if (!nw)
		return -ENOMEM;
	g->wins = nw;
	g->wins[g->count] = *w;
	++g->count;
	if (g->app_id[0] == '\0' && w->app_id[0] != '\0')
		snprintf(g->app_id, sizeof(g->app_id), "%s", w->app_id);
	return 0;
}

static void finalize_group(struct ms_dock_group *g)
{
	size_t i;

	if (g->count > 1)
		qsort(g->wins, g->count, sizeof(*g->wins), cmp_dock_win_id);

	g->focused = false;
	g->focused_idx = -1;
	for (i = 0; i < g->count; ++i) {
		if (g->wins[i].focused) {
			g->focused = true;
			g->focused_idx = (int)i;
			break;
		}
	}
	if (g->count == 0)
		return;
	i = g->focused ? (size_t)g->focused_idx : 0;
	snprintf(g->title, sizeof(g->title), "%s",
		 g->wins[i].title[0] != '\0' ? g->wins[i].title : g->app_id);
}

struct group_sort_slot {
	struct ms_dock_group	grp;
	int			rank;
	size_t			seq;
};

static int cmp_group_slot(const void *pa, const void *pb)
{
	const struct group_sort_slot *a = pa;
	const struct group_sort_slot *b = pb;

	if (a->rank != b->rank)
		return a->rank < b->rank ? -1 : 1;
	if (a->seq < b->seq)
		return -1;
	if (a->seq > b->seq)
		return 1;
	return 0;
}

static int sort_groups_by_order(struct ms_dock_group_list *out,
				const struct ms_dock_order *order)
{
	struct group_sort_slot *slots;
	size_t i;

	if (!order || out->count <= 1)
		return 0;
	slots = calloc(out->count, sizeof(*slots));
	if (!slots)
		return -ENOMEM;

	for (i = 0; i < out->count; ++i) {
		int idx = ms_dock_order_index(order, out->items[i].key);

		slots[i].grp = out->items[i];
		slots[i].rank = idx >= 0 ? idx : (int)order->count + 1;
		slots[i].seq = i;
	}
	qsort(slots, out->count, sizeof(*slots), cmp_group_slot);
	for (i = 0; i < out->count; ++i)
		out->items[i] = slots[i].grp;
	free(slots);
	return 0;
}

/*
 * ms_dock_build_groups - 将平铺窗口列表按归一化应用键聚合并套用持久化顺序
 *
 * 同应用多窗口会收敛为单个 Dock 图标分组（组内窗口按 ID 稳定排序），并依据
 * order 表排布槽位；任意内存分配失败均通过 err_cleanup 全量回滚，保证输出
 * 列表处于干净空态。
 */
int ms_dock_build_groups(const struct ms_dock_win *wins, size_t n_wins,
			 const struct ms_dock_order *order,
			 struct ms_dock_group_list *out)
{
	size_t i;
	int rc;

	if (!out || (n_wins > 0 && !wins))
		return -EINVAL;
	ms_dock_group_list_destroy(out);
	if (n_wins == 0)
		return 0;

	for (i = 0; i < n_wins; ++i) {
		char key[MS_DOCK_KEY_MAX];
		struct ms_dock_group *g;

		ms_dock_group_key(&wins[i], key, sizeof(key));
		g = find_or_add_group(out, key);
		if (!g) {
			rc = -ENOMEM;
			/* 分配失败，回收已构建分组 */
			goto err_cleanup;
		}
		rc = append_group_win(g, &wins[i]);
		if (rc < 0)
			/* 窗口数组扩容失败，统一清理 */
			goto err_cleanup;
	}
	for (i = 0; i < out->count; ++i)
		finalize_group(&out->items[i]);

	rc = sort_groups_by_order(out, order);
	if (rc < 0)
		/* 排序临时缓冲分配失败，清理已建分组 */
		goto err_cleanup;
	return 0;

err_cleanup: /* 异常路径：释放已分配分组数据并复位输出列表 */
	ms_dock_group_list_destroy(out);
	return rc;
}

bool ms_dock_group_show_badge(const struct ms_dock_group *grp)
{
	return grp != NULL && grp->count >= 2;
}

static const char *find_id_in_group(const struct ms_dock_group *grp,
				    const char *id)
{
	size_t i;

	if (!grp || !id || id[0] == '\0')
		return NULL;
	for (i = 0; i < grp->count; ++i) {
		if (strcmp(grp->wins[i].id, id) == 0)
			return grp->wins[i].id;
	}
	return NULL;
}

const char *ms_dock_group_pick_focus_id(const struct ms_dock_group *grp,
					const char *last_id)
{
	const char *hit;

	if (!grp || grp->count == 0)
		return NULL;
	if (grp->count == 1)
		return grp->wins[0].id;
	if (grp->focused && grp->focused_idx >= 0) {
		size_t next = ((size_t)grp->focused_idx + 1) % grp->count;

		return grp->wins[next].id;
	}
	hit = find_id_in_group(grp, last_id);
	return hit ? hit : grp->wins[0].id;
}

const char *ms_dock_group_pick_close_id(const struct ms_dock_group *grp,
					const char *last_id)
{
	const char *hit;

	if (!grp || grp->count == 0)
		return NULL;
	if (grp->focused && grp->focused_idx >= 0)
		return grp->wins[grp->focused_idx].id;
	hit = find_id_in_group(grp, last_id);
	return hit ? hit : grp->wins[0].id;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t len)
{
	const uint8_t *p = data;
	size_t i;

	for (i = 0; i < len; ++i) {
		h ^= p[i];
		h *= UINT64_C(1099511628211);
	}
	return h;
}

/*
 * ms_dock_groups_visual_sig - 计算分组视觉指纹（FNV-1a 64 位哈希）
 *
 * 仅编码影响 UI 渲染的字段（分组键顺序、窗口计数、焦点态），供 Dock 轮询与
 * 事件流快速短路：指纹未变时直接跳过 GTK 控件树重建，降低 CPU 唤醒与闪烁。
 */
uint64_t ms_dock_groups_visual_sig(const struct ms_dock_group_list *groups)
{
	uint64_t h = UINT64_C(14695981039346656037);
	size_t i;

	if (!groups)
		return h;
	for (i = 0; i < groups->count; ++i) {
		const struct ms_dock_group *g = &groups->items[i];
		uint8_t sep = 0x1F;
		uint8_t foc = g->focused ? 0xA5 : 0x5A;
		uint64_t cnt = (uint64_t)g->count;

		h = fnv1a_bytes(h, g->key, strlen(g->key));
		h = fnv1a_bytes(h, &sep, 1);
		h = fnv1a_bytes(h, &cnt, sizeof(cnt));
		h = fnv1a_bytes(h, &foc, 1);
	}
	return h;
}

void ms_dock_order_init(struct ms_dock_order *ord)
{
	if (!ord)
		return;
	ord->keys = NULL;
	ord->count = 0;
	ord->cap = 0;
}

void ms_dock_order_destroy(struct ms_dock_order *ord)
{
	size_t i;

	if (!ord)
		return;
	for (i = 0; i < ord->count; ++i)
		free(ord->keys[i]);
	free(ord->keys);
	ord->keys = NULL;
	ord->count = 0;
	ord->cap = 0;
}

int ms_dock_order_index(const struct ms_dock_order *ord, const char *key)
{
	size_t i;

	if (!ord || !key || key[0] == '\0')
		return -1;
	for (i = 0; i < ord->count; ++i) {
		if (strcmp(ord->keys[i], key) == 0)
			return (int)i;
	}
	return -1;
}

static int order_append_unique(struct ms_dock_order *ord, const char *key)
{
	char **nk;
	size_t ncap;
	char *dup;

	if (!ord || !key || key[0] == '\0')
		return -EINVAL;
	if (ms_dock_order_index(ord, key) >= 0)
		return 0;
	if (ord->count >= MS_DOCK_ORDER_MAX)
		return 0;
	if (ord->count >= ord->cap) {
		ncap = ord->cap == 0 ? 16 : ord->cap * 2;
		if (ncap > MS_DOCK_ORDER_MAX)
			ncap = MS_DOCK_ORDER_MAX;
		nk = realloc(ord->keys, ncap * sizeof(*nk));
		if (!nk)
			return -ENOMEM;
		ord->keys = nk;
		ord->cap = ncap;
	}
	dup = strdup(key);
	if (!dup)
		return -ENOMEM;
	ord->keys[ord->count++] = dup;
	return 0;
}

int ms_dock_order_sync(struct ms_dock_order *ord,
		       const struct ms_dock_group_list *groups)
{
	size_t i;
	int rc;

	if (!ord || !groups)
		return -EINVAL;
	for (i = 0; i < groups->count; ++i) {
		rc = order_append_unique(ord, groups->items[i].key);
		if (rc < 0)
			return rc;
	}
	return 0;
}

bool ms_dock_order_move(struct ms_dock_order *ord, const char *src_key,
			const char *dst_key)
{
	int sidx;
	int didx;
	char *saved;

	if (!ord || !src_key || !dst_key)
		return false;
	sidx = ms_dock_order_index(ord, src_key);
	didx = ms_dock_order_index(ord, dst_key);
	if (sidx < 0 || didx < 0 || sidx == didx)
		return false;

	saved = ord->keys[sidx];
	if (sidx < didx) {
		memmove(&ord->keys[sidx], &ord->keys[sidx + 1],
			(size_t)(didx - sidx) * sizeof(*ord->keys));
	} else {
		memmove(&ord->keys[didx + 1], &ord->keys[didx],
			(size_t)(sidx - didx) * sizeof(*ord->keys));
	}
	ord->keys[didx] = saved;
	return true;
}

static bool key_in_array(const char *const *keys, size_t count, const char *k)
{
	size_t i;

	for (i = 0; i < count; ++i) {
		if (keys[i] && strcmp(keys[i], k) == 0)
			return true;
	}
	return false;
}

bool ms_dock_order_apply_visible(struct ms_dock_order *ord,
				 const char *const *keys, size_t count)
{
	size_t *slots = NULL;
	char **dups = NULL;
	size_t n_slots = 0;
	size_t i;
	bool changed = false;

	if (!ord || !keys || count == 0)
		return false;
	for (i = 0; i < count; ++i) {
		if (!keys[i] || keys[i][0] == '\0')
			return false;
		if (order_append_unique(ord, keys[i]) < 0)
			return false;
	}

	slots = calloc(count, sizeof(*slots));
	dups = calloc(count, sizeof(*dups));
	if (!slots || !dups)
		/* 临时索引缓冲分配失败，保持原顺序不变 */
		goto out_free;

	for (i = 0; i < ord->count && n_slots < count; ++i) {
		if (key_in_array(keys, count, ord->keys[i]))
			slots[n_slots++] = i;
	}
	if (n_slots != count)
		/* 传入可见键含重复或超限项，拒绝半更新 */
		goto out_free;

	for (i = 0; i < count; ++i) {
		if (strcmp(ord->keys[slots[i]], keys[i]) != 0)
			changed = true;
		dups[i] = strdup(keys[i]);
		if (!dups[i])
			/* 复制失败，回滚不修改原表 */
			goto out_free;
	}
	if (!changed)
		/* 顺序未变，跳过写入 */
		goto out_free;

	for (i = 0; i < count; ++i) {
		free(ord->keys[slots[i]]);
		ord->keys[slots[i]] = dups[i];
		dups[i] = NULL;
	}

out_free: /* 统一清理临时数组与未转移的拷贝 */
	if (dups) {
		for (i = 0; i < count; ++i)
			free(dups[i]);
	}
	free(dups);
	free(slots);
	return changed;
}

int ms_dock_order_load_from(const char *path, struct ms_dock_order *ord)
{
	char *txt = NULL;
	char **lines;
	size_t i;
	int rc = 0;

	if (!path || !ord)
		return -EINVAL;
	ms_dock_order_destroy(ord);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return 0;
	if (!g_file_get_contents(path, &txt, NULL, NULL))
		return -EIO;

	lines = g_strsplit(txt, "\n", -1);
	g_free(txt);
	for (i = 0; lines && lines[i]; ++i) {
		g_strstrip(lines[i]);
		if (lines[i][0] == '\0')
			continue;
		rc = order_append_unique(ord, lines[i]);
		if (rc < 0)
			break;
	}
	g_strfreev(lines);
	return rc;
}

int ms_dock_order_save_to(const char *path, const struct ms_dock_order *ord)
{
	GString *buf;
	size_t i;
	gboolean ok;

	if (!path || !ord)
		return -EINVAL;
	buf = g_string_new(NULL);
	for (i = 0; i < ord->count; ++i) {
		g_string_append(buf, ord->keys[i]);
		g_string_append_c(buf, '\n');
	}
	ok = g_file_set_contents(path, buf->str, (gssize)buf->len, NULL);
	g_string_free(buf, TRUE);
	return ok ? 0 : -EIO;
}

static int default_order_path(char *buf, size_t cap)
{
	char dir[MS_PATH_MAX];
	int rc;
	int n;

	rc = ms_config_dir(dir, sizeof(dir));
	if (rc < 0)
		return rc;
	n = snprintf(buf, cap, "%s/%s", dir, DOCK_ORDER_FILE);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

int ms_dock_order_load(struct ms_dock_order *ord)
{
	char path[MS_PATH_MAX];
	int rc;

	if (!ord)
		return -EINVAL;
	rc = default_order_path(path, sizeof(path));
	if (rc < 0)
		return rc;
	return ms_dock_order_load_from(path, ord);
}

int ms_dock_order_save(const struct ms_dock_order *ord)
{
	char path[MS_PATH_MAX];
	int rc;

	if (!ord)
		return -EINVAL;
	rc = default_order_path(path, sizeof(path));
	if (rc < 0)
		return rc;
	return ms_dock_order_save_to(path, ord);
}

/*
 * ms_dock_calc_drag_slot - 带迟滞阈值的拖拽目标槽位判定
 *
 * 当图标拖至两槽中点附近时，仅在新槽距离比当前槽近出超过 DOCK_DRAG_HYST_PX
 * 才触发换位，防止指针在边界微抖导致相邻图标来回跳动。
 */
int ms_dock_calc_drag_slot(const double *mids, size_t count,
			   int cur_slot, double cur_x)
{
	size_t i;
	int best = 0;
	double best_dist;
	double cur_dist;

	if (!mids || count <= 1)
		return 0;
	if (cur_slot < 0)
		cur_slot = 0;
	if ((size_t)cur_slot >= count)
		cur_slot = (int)(count - 1);

	best_dist = fabs(cur_x - mids[0]);
	for (i = 1; i < count; ++i) {
		double d = fabs(cur_x - mids[i]);

		if (d < best_dist) {
			best_dist = d;
			best = (int)i;
		}
	}
	if (best == cur_slot)
		return cur_slot;
	cur_dist = fabs(cur_x - mids[cur_slot]);
	if (best_dist + DOCK_DRAG_HYST_PX < cur_dist)
		return best;
	return cur_slot;
}

double ms_dock_clamp_drag_x(double raw_x, double min_x, double max_x)
{
	if (min_x > max_x)
		return min_x;
	if (raw_x < min_x)
		return min_x;
	if (raw_x > max_x)
		return max_x;
	return raw_x;
}

/*
 * ms_dock_anim_step - 帧率无关的指数阻尼插值步进
 *
 * 采用精确闭式解 next = target + (cur - target) * exp(-rate * dt)，并在距目标
 * 不足 snap_eps 时直接吸附，确保不同刷新率（60/120/240Hz）手感一致且能及时
 * 停帧进入空闲省电状态。
 */
double ms_dock_anim_step(double cur, double target, double dt_sec,
			 double rate, double snap_eps)
{
	double next;

	if (dt_sec <= 0.0 || rate <= 0.0)
		return cur;
	if (dt_sec > 0.05)
		dt_sec = 0.05;
	next = target + (cur - target) * exp(-rate * dt_sec);
	if (fabs(next - target) <= snap_eps)
		return target;
	return next;
}

bool ms_dock_should_skip_window(const char *app_id, const char *title)
{
	const char *aid = app_id ? app_id : "";
	const char *ttl = title ? title : "";

	if (aid[0] == '\0' && ttl[0] == '\0')
		return true;
	if (g_ascii_strcasecmp(aid, "plasmashell") == 0 ||
	    g_ascii_strcasecmp(aid, "xwaylandvideobridge") == 0 ||
	    g_ascii_strcasecmp(aid, "fcitx") == 0 ||
	    g_ascii_strcasecmp(aid, "fcitx5") == 0 ||
	    g_ascii_strcasecmp(aid, "ibus-ui-gtk3") == 0 ||
	    g_ascii_strcasecmp(aid, "krunner") == 0 ||
	    g_ascii_strcasecmp(aid, "ksplashqml") == 0 ||
	    g_ascii_strcasecmp(aid, "waybar") == 0 ||
	    g_ascii_strcasecmp(aid, MS_APP_ID ".dock") == 0 ||
	    strstr(aid, "material-shell.dock") != NULL ||
	    strcmp(ttl, "Material Shell 任务栏") == 0)
		return true;
	return false;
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
			p = skip_ws(ke + 1);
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

static bool parse_json_str_val(const char *val, const char *end,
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
			if (*p == 'n' || *p == 'r' || *p == 't') {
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

static bool parse_niri_win_obj(const char *obj, const char *end,
			       struct ms_dock_win *w)
{
	const char *v;
	char *num_end = NULL;
	long long idv;

	memset(w, 0, sizeof(*w));
	v = find_json_obj_val(obj, end, "id");
	if (!v || v > end)
		return false;
	idv = strtoll(v, &num_end, 10);
	if (num_end == v)
		return false;
	snprintf(w->id, sizeof(w->id), "%lld", idv);

	v = find_json_obj_val(obj, end, "app_id");
	if (v)
		parse_json_str_val(v, end, w->app_id, sizeof(w->app_id));
	v = find_json_obj_val(obj, end, "title");
	if (v)
		parse_json_str_val(v, end, w->title, sizeof(w->title));
	v = find_json_obj_val(obj, end, "is_focused");
	if (v && (size_t)(end - v + 1) >= 4)
		w->focused = strncmp(v, "true", 4) == 0;
	return true;
}

static const char *locate_niri_windows_array(const char *json)
{
	const char *p = skip_ws(json);
	const char *end;
	const char *v;

	if (!p || *p == '\0')
		return NULL;
	if (*p == '[')
		return p;
	if (*p != '{')
		return NULL;
	end = find_matching_delim(p, '{', '}');
	if (!end)
		return NULL;

	v = find_json_obj_val(p, end, "WindowsChanged");
	if (!v)
		v = find_json_obj_val(p, end, "Ok");
	if (v && *v == '{') {
		const char *vend = find_matching_delim(v, '{', '}');
		const char *arr;

		if (!vend)
			return NULL;
		arr = find_json_obj_val(v, vend, "windows");
		if (!arr)
			arr = find_json_obj_val(v, vend, "Windows");
		if (arr && *arr == '[')
			return arr;
	}
	return NULL;
}

int ms_dock_niri_parse_windows(const char *json, struct ms_dock_win **wins_out,
			       size_t *count_out)
{
	const char *arr;
	const char *arr_end;
	const char *p;
	struct ms_dock_win *res = NULL;
	size_t cnt = 0;
	size_t cap = 0;

	if (!wins_out || !count_out)
		return -EINVAL;
	*wins_out = NULL;
	*count_out = 0;
	if (!json)
		return 0;

	arr = locate_niri_windows_array(json);
	if (!arr)
		return 0;
	arr_end = find_matching_delim(arr, '[', ']');
	if (!arr_end)
		return 0;

	p = arr + 1;
	while (p < arr_end) {
		const char *obj = strchr(p, '{');
		const char *end;
		struct ms_dock_win w;

		if (!obj || obj >= arr_end)
			break;
		end = find_matching_delim(obj, '{', '}');
		if (!end || end > arr_end)
			break;
		p = end + 1;

		if (!parse_niri_win_obj(obj, end, &w))
			continue;
		if (ms_dock_should_skip_window(w.app_id, w.title))
			continue;
		if (w.title[0] == '\0')
			snprintf(w.title, sizeof(w.title), "%s", w.app_id);
		if (cnt >= cap) {
			size_t ncap = cap == 0 ? 16 : cap * 2;
			struct ms_dock_win *nb;

			nb = realloc(res, ncap * sizeof(*nb));
			if (!nb) {
				free(res);
				return -ENOMEM;
			}
			res = nb;
			cap = ncap;
		}
		res[cnt++] = w;
	}
	*wins_out = res;
	*count_out = cnt;
	return 0;
}

static bool remove_win_by_id(struct ms_dock_win **wins, size_t *count,
			     const char *id)
{
	size_t i;

	for (i = 0; i < *count; ++i) {
		if (strcmp((*wins)[i].id, id) != 0)
			continue;
		if (i + 1 < *count) {
			memmove(&(*wins)[i], &(*wins)[i + 1],
				(*count - i - 1) * sizeof(**wins));
		}
		--(*count);
		return true;
	}
	return false;
}

static bool apply_win_opened_or_changed(const char *obj, const char *end,
					struct ms_dock_win **wins,
					size_t *count)
{
	const char *wobj = find_json_obj_val(obj, end, "window");
	const char *wend;
	struct ms_dock_win w;
	size_t i;

	if (!wobj || *wobj != '{')
		return false;
	wend = find_matching_delim(wobj, '{', '}');
	if (!wend || wend > end)
		return false;
	if (!parse_niri_win_obj(wobj, wend, &w))
		return false;
	if (ms_dock_should_skip_window(w.app_id, w.title))
		return remove_win_by_id(wins, count, w.id);
	if (w.title[0] == '\0')
		snprintf(w.title, sizeof(w.title), "%s", w.app_id);

	if (w.focused) {
		for (i = 0; i < *count; ++i)
			(*wins)[i].focused = false;
	}
	for (i = 0; i < *count; ++i) {
		if (strcmp((*wins)[i].id, w.id) == 0) {
			(*wins)[i] = w;
			return true;
		}
	}
	{
		struct ms_dock_win *nb;

		nb = realloc(*wins, (*count + 1) * sizeof(*nb));
		if (!nb)
			return false;
		*wins = nb;
		(*wins)[(*count)++] = w;
	}
	return true;
}

static bool apply_win_closed(const char *obj, const char *end,
			     struct ms_dock_win **wins, size_t *count)
{
	const char *v = find_json_obj_val(obj, end, "id");
	char *num_end = NULL;
	long long idv;
	char id_s[MS_DOCK_ID_MAX];

	if (!v || v > end)
		return false;
	idv = strtoll(v, &num_end, 10);
	if (num_end == v)
		return false;
	snprintf(id_s, sizeof(id_s), "%lld", idv);
	return remove_win_by_id(wins, count, id_s);
}

static bool apply_win_focus_changed(const char *obj, const char *end,
				    struct ms_dock_win *wins, size_t count)
{
	const char *v = find_json_obj_val(obj, end, "id");
	char id_s[MS_DOCK_ID_MAX] = "";
	bool has_id = false;
	bool changed = false;
	size_t i;

	if (!v || v > end)
		return false;
	if (strncmp(v, "null", 4) != 0) {
		char *num_end = NULL;
		long long idv = strtoll(v, &num_end, 10);

		if (num_end == v)
			return false;
		snprintf(id_s, sizeof(id_s), "%lld", idv);
		has_id = true;
	}
	for (i = 0; i < count; ++i) {
		bool want = has_id && strcmp(wins[i].id, id_s) == 0;

		if (wins[i].focused != want) {
			wins[i].focused = want;
			changed = true;
		}
	}
	return changed;
}

/*
 * ms_dock_niri_apply_event - 将单行 Niri EventStream JSON 增量合入窗口快照
 *
 * 支持四种增量事件：WindowsChanged（全量替换）、WindowOpenedOrChanged（按 ID
 * 新增/更新并在新窗获焦时清除旧焦点）、WindowClosed（按 ID 移除）、
 * WindowFocusChanged（支持 null 表示清空焦点）。返回 true 表示状态实际变化。
 */
bool ms_dock_niri_apply_event(const char *line, struct ms_dock_win **wins,
			      size_t *count)
{
	const char *p = skip_ws(line);
	const char *end;
	const char *v;

	if (!p || !wins || !count || *p != '{')
		return false;
	end = find_matching_delim(p, '{', '}');
	if (!end)
		return false;

	if (find_json_obj_val(p, end, "WindowsChanged") != NULL) {
		struct ms_dock_win *fresh = NULL;
		size_t n = 0;

		if (ms_dock_niri_parse_windows(p, &fresh, &n) != 0)
			return false;
		free(*wins);
		*wins = fresh;
		*count = n;
		return true;
	}
	v = find_json_obj_val(p, end, "WindowOpenedOrChanged");
	if (v && *v == '{') {
		const char *vend = find_matching_delim(v, '{', '}');

		return vend ? apply_win_opened_or_changed(v, vend, wins,
							  count) : false;
	}
	v = find_json_obj_val(p, end, "WindowClosed");
	if (v && *v == '{') {
		const char *vend = find_matching_delim(v, '{', '}');

		return vend ? apply_win_closed(v, vend, wins, count) : false;
	}
	v = find_json_obj_val(p, end, "WindowFocusChanged");
	if (v && *v == '{') {
		const char *vend = find_matching_delim(v, '{', '}');

		return vend ? apply_win_focus_changed(v, vend, *wins,
						      *count) : false;
	}
	return false;
}
