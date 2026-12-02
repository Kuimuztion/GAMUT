/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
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
