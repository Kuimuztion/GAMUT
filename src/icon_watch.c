/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * icon_watch.c - 应用图标后台定时巡检、新应用抢占式优先处理与持久化核验缓存
 *
 * 性能与调度架构：
 *   1. 持久化核验表 (icon-verified.ini)：记录配置签名 (cfg_sig) 与目录环境签名
 *      (env_sig)；重启或常规巡检若签名未变，零像素解码直接跳过已合规应用。
 *   2. 抢占式调度队列：通过 GFileMonitor 实时监听系统/用户 applications 目录，
 *      检测到新装 .desktop 立即防抖 (180ms) 插队到高优先级队列，双工作线程秒级
 *      生成圆形图标并可选写回用户覆盖桌面项，每轮结束触发 ms_trim_heap()。
 */
#include <errno.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "icon_watch.h"
#include "shell_ipc.h"

#define IW_WORKERS		1		/* 后台低开销图标渲染线程数 */
#define IW_DEBOUNCE_MS		180		/* 目录变更防抖窗口(ms) */
#define IW_VERIFIED_FILE	"icon-verified.ini"
#define IW_VERIFIED_VER		2		/* 持久化表版本号，变更重扫 */

/* ---------- 0. 持久化图标核验状态表 (icon-verified.ini) ---------- */

static bool cfg_uses_palette(const struct ms_config *cfg)
{
	return cfg && (cfg->icon_style == MS_ICON_STYLE_MATERIAL ||
		       cfg->icon_plate == MS_PLATE_MATERIAL);
}

static uint64_t fnv1a_mix(uint64_t h, const void *data, size_t len)
{
	const unsigned char *p = data;
	size_t i;

	for (i = 0; i < len; ++i) {
		h ^= p[i];
		h *= UINT64_C(1099511628211);
	}
	return h;
}

/* 计算影响成品像素的配置指纹（单色风格或 Material 底盘时混入动态色板） */
static void compute_cfg_sig(const struct ms_config *cfg,
			    const struct ms_palette *pal,
			    char *out, size_t cap)
{
	uint64_t h = UINT64_C(14695981039346656037);
	int sz;

	if (!out || cap == 0)
		return;
	out[0] = '\0';
	if (!cfg || !pal)
		return;
	sz = cfg->icon_out_size > 0 ? cfg->icon_out_size : MS_ICON_DEFAULT_SIZE;
	h = fnv1a_mix(h, &sz, sizeof(sz));
	h = fnv1a_mix(h, &cfg->icon_style, sizeof(cfg->icon_style));
	h = fnv1a_mix(h, &cfg->icon_plate, sizeof(cfg->icon_plate));
	if (cfg_uses_palette(cfg)) {
		h = fnv1a_mix(h, &pal->dark, sizeof(pal->dark));
		h = fnv1a_mix(h, &pal->primary, sizeof(pal->primary));
		h = fnv1a_mix(h, &pal->primary_container,
			      sizeof(pal->primary_container));
		h = fnv1a_mix(h, &pal->on_primary_container,
			      sizeof(pal->on_primary_container));
		h = fnv1a_mix(h, &pal->surface_container_high,
			      sizeof(pal->surface_container_high));
	}
	snprintf(out, cap, "%d|%d|%d|%016" PRIx64,
		 sz, (int)cfg->icon_style, (int)cfg->icon_plate, h);
}

/* 计算图标皮肤名、全部应用目录与输出目录 mtime 的综合环境指纹，支持快速跳过 */
static void compute_env_sig(char *out, size_t cap)
{
	char theme[128] = "";
	char out_dir[MS_PATH_MAX] = "";
	GPtrArray *dirs = ms_icon_collect_app_dirs();
	uint64_t h = UINT64_C(14695981039346656037);
	struct stat st;
	guint i;

	ms_icon_theme_detect(theme, sizeof(theme));
	for (i = 0; i < dirs->len; ++i) {
		const char *p = g_ptr_array_index(dirs, i);

		h = fnv1a_mix(h, p, strlen(p));
		if (stat(p, &st) == 0)
			h = fnv1a_mix(h, &st.st_mtim, sizeof(st.st_mtim));
	}
	g_ptr_array_unref(dirs);
	if (ms_icon_output_dir(out_dir, sizeof(out_dir)) == 0 &&
	    stat(out_dir, &st) == 0)
		h = fnv1a_mix(h, &st.st_mtim, sizeof(st.st_mtim));
	snprintf(out, cap, "%s|%016" PRIx64, theme, h);
}

static int default_verified_path(char *buf, size_t cap)
{
	char dir[MS_PATH_MAX];
	int ret = ms_config_dir(dir, sizeof(dir));
	int n;

	if (ret != 0)
		return ret;
	n = snprintf(buf, cap, "%s/%s", dir, IW_VERIFIED_FILE);
	if (n < 0 || (size_t)n >= cap)
		return -ENAMETOOLONG;
	return 0;
}

void ms_icon_verified_init(struct ms_icon_verified_store *st)
{
	if (!st)
		return;
	memset(st, 0, sizeof(*st));
	st->recs = g_hash_table_new_full(g_str_hash, g_str_equal,
					 g_free, g_free);
}

void ms_icon_verified_destroy(struct ms_icon_verified_store *st)
{
	if (!st)
		return;
	g_clear_pointer(&st->recs, g_hash_table_destroy);
	memset(st, 0, sizeof(*st));
}

void ms_icon_verified_clear(struct ms_icon_verified_store *st)
{
	if (!st)
		return;
	if (st->recs)
		g_hash_table_remove_all(st->recs);
	st->all_verified = false;
	st->env_sig[0] = '\0';
	st->cfg_sig[0] = '\0';
}

/*
 * parse_verified_line - 解析 icon-verified.ini 单条竖线分隔核验记录
 *
 * 格式："ver|man|app|chk|shp|rmod|mod|inside_pct|corner_pct|sig"
 * 示例："1|0|1|2|1|1|1|84|62|3f9a0c12be748105"
 * 严格校验枚举范围与百分比 [0,100]，损坏条目直接忽略以触发重新核验。
 */
static bool parse_verified_line(const char *val,
				struct ms_icon_verified_rec *rec)
{
	int ver = 0;
	int man = 0;
	int app = 0;
	int chk = 0;
	int shp = 0;
	int rmod = 0;
	int mod = 0;
	int inp = 0;
	int corp = 0;
	char sig[32] = "";

	if (!val || !rec)
		return false;
	if (sscanf(val, "%d|%d|%d|%d|%d|%d|%d|%d|%d|%31s",
		   &ver, &man, &app, &chk, &shp, &rmod, &mod,
		   &inp, &corp, sig) != 10)
		return false;
	if (chk < MS_ICON_CHK_PENDING || chk > MS_ICON_CHK_FAILED ||
	    shp < MS_ICON_SHAPE_CIRCLE || shp > MS_ICON_SHAPE_BARE_LOGO ||
	    rmod < MS_ICON_MODE_CROP_CIRCLE || rmod > MS_ICON_MODE_SCALE_ONLY ||
	    mod < MS_ICON_MODE_CROP_CIRCLE || mod > MS_ICON_MODE_SCALE_ONLY)
		return false;
	if (inp < 0)
		inp = 0;
	if (inp > 100)
		inp = 100;
	if (corp < 0)
		corp = 0;
	if (corp > 100)
		corp = 100;

	memset(rec, 0, sizeof(*rec));
	rec->verified = ver != 0;
	rec->manual = man != 0;
	rec->applied = app != 0;
	rec->check_state = (enum ms_icon_check_state)chk;
	rec->shape = (enum ms_icon_shape)shp;
	rec->recommended = (enum ms_icon_mode)rmod;
	rec->mode = (enum ms_icon_mode)mod;
	rec->inside_pct = inp;
	rec->corner_pct = corp;
	snprintf(rec->sig, sizeof(rec->sig), "%s", sig);
	return true;
}

int ms_icon_verified_load_from(const char *path,
			       struct ms_icon_verified_store *st)
{
	GKeyFile *kf;
	char **keys = NULL;
	gsize len = 0;
	gsize i;
	int ver;

	if (!path || !st)
		return -EINVAL;
	if (!st->recs)
		ms_icon_verified_init(st);
	else
		ms_icon_verified_clear(st);

	if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return 0;

	kf = g_key_file_new();
	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
		g_key_file_free(kf);
		return -EIO;
	}

	ver = g_key_file_get_integer(kf, "meta", "version", NULL);
	if (ver != IW_VERIFIED_VER) {
		g_key_file_free(kf);
		return 0;
	}
	st->all_verified = g_key_file_get_boolean(kf, "meta",
						  "all_verified", NULL);
	{
		char *es = g_key_file_get_string(kf, "meta", "env_sig", NULL);
		char *cs = g_key_file_get_string(kf, "meta", "cfg_sig", NULL);

		if (es) {
			snprintf(st->env_sig, sizeof(st->env_sig), "%s", es);
			g_free(es);
		}
		if (cs) {
			snprintf(st->cfg_sig, sizeof(st->cfg_sig), "%s", cs);
			g_free(cs);
		}
	}

	keys = g_key_file_get_keys(kf, "verified", &len, NULL);
	for (i = 0; keys && i < len; ++i) {
		char *val = g_key_file_get_string(kf, "verified",
						  keys[i], NULL);
		struct ms_icon_verified_rec tmp;

		if (val && parse_verified_line(val, &tmp)) {
			struct ms_icon_verified_rec *copy =
				g_new(struct ms_icon_verified_rec, 1);

			*copy = tmp;
			g_hash_table_replace(st->recs, g_strdup(keys[i]), copy);
		}
		g_free(val);
	}
	g_strfreev(keys);
	g_key_file_free(kf);
	return 0;
}

int ms_icon_verified_save_to(const char *path,
			     const struct ms_icon_verified_store *st)
{
	GKeyFile *kf;
	GHashTableIter iter;
	gpointer k;
	gpointer v;
	char *dir;
	char *data;
	gsize len = 0;
	gboolean ok;

	if (!path || !st || !st->recs)
		return -EINVAL;

	kf = g_key_file_new();
	g_key_file_set_integer(kf, "meta", "version", IW_VERIFIED_VER);
	g_key_file_set_boolean(kf, "meta", "all_verified", st->all_verified);
	g_key_file_set_string(kf, "meta", "env_sig", st->env_sig);
	g_key_file_set_string(kf, "meta", "cfg_sig", st->cfg_sig);

	g_hash_table_iter_init(&iter, st->recs);
	while (g_hash_table_iter_next(&iter, &k, &v)) {
		const char *id = k;
		const struct ms_icon_verified_rec *r = v;
		char line[128];

		snprintf(line, sizeof(line),
			 "%d|%d|%d|%d|%d|%d|%d|%d|%d|%s",
			 r->verified ? 1 : 0, r->manual ? 1 : 0,
			 r->applied ? 1 : 0, (int)r->check_state,
			 (int)r->shape, (int)r->recommended, (int)r->mode,
			 r->inside_pct, r->corner_pct,
			 r->sig[0] != '\0' ? r->sig : "0");
		g_key_file_set_string(kf, "verified", id, line);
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

int ms_icon_verified_load(struct ms_icon_verified_store *st)
{
	char path[MS_PATH_MAX];
	int ret;

	if (!st)
		return -EINVAL;
	ret = default_verified_path(path, sizeof(path));
	if (ret != 0)
		return ret;
	return ms_icon_verified_load_from(path, st);
}

int ms_icon_verified_save(const struct ms_icon_verified_store *st)
{
	char path[MS_PATH_MAX];
	int ret;

	if (!st)
		return -EINVAL;
	ret = default_verified_path(path, sizeof(path));
	if (ret != 0)
		return ret;
	return ms_icon_verified_save_to(path, st);
}

/*
 * ms_icon_verified_compute_sig - 计算单应用源/目标文件与配置综合指纹
 *
 * 混入源图路径/mtime/size、成品图存在标记('O'/'N')/mtime/size、目标尺寸与
 * 底盘模式（仅 Material 底盘混入色板主色）。任一输入变化即失效重渲染。
 */
bool ms_icon_verified_compute_sig(const struct ms_app_icon_entry *e,
				  const struct ms_config *cfg,
				  const struct ms_palette *pal,
				  char *out, size_t cap)
{
	const char *src_p;
	struct stat ss;
	struct stat ds;
	uint64_t h = UINT64_C(14695981039346656037);
	int sz;
	unsigned char out_tag;

	if (!e || !cfg || !pal || !out || cap == 0)
		return false;
	out[0] = '\0';
	src_p = e->orig_icon_path[0] != '\0' ? e->orig_icon_path : e->icon_path;
	if (src_p[0] == '\0' || stat(src_p, &ss) != 0)
		return false;

	h = fnv1a_mix(h, src_p, strlen(src_p));
	h = fnv1a_mix(h, &ss.st_mtim, sizeof(ss.st_mtim));
	h = fnv1a_mix(h, &ss.st_size, sizeof(ss.st_size));
	if (e->out_path[0] != '\0' && stat(e->out_path, &ds) == 0) {
		out_tag = 'O';
		h = fnv1a_mix(h, &out_tag, 1);
		h = fnv1a_mix(h, &ds.st_mtim, sizeof(ds.st_mtim));
		h = fnv1a_mix(h, &ds.st_size, sizeof(ds.st_size));
	} else {
		out_tag = 'N';
		h = fnv1a_mix(h, &out_tag, 1);
	}
	sz = cfg->icon_out_size > 0 ? cfg->icon_out_size : MS_ICON_DEFAULT_SIZE;
	h = fnv1a_mix(h, &sz, sizeof(sz));
	h = fnv1a_mix(h, &cfg->icon_style, sizeof(cfg->icon_style));
	h = fnv1a_mix(h, &cfg->icon_plate, sizeof(cfg->icon_plate));
	if (cfg_uses_palette(cfg)) {
		h = fnv1a_mix(h, &pal->dark, sizeof(pal->dark));
		h = fnv1a_mix(h, &pal->primary, sizeof(pal->primary));
		h = fnv1a_mix(h, &pal->primary_container,
			      sizeof(pal->primary_container));
		h = fnv1a_mix(h, &pal->on_primary_container,
			      sizeof(pal->on_primary_container));
		h = fnv1a_mix(h, &pal->surface_container_high,
			      sizeof(pal->surface_container_high));
	}
	snprintf(out, cap, "%016" PRIx64, h);
	return true;
}

static void hydrate_entry_from_rec(struct ms_app_icon_entry *e,
				   const struct ms_icon_verified_rec *rec,
				   bool out_exists)
{
	e->analyzed = true;
	e->compliant = rec->check_state != MS_ICON_CHK_FAILED;
	e->generated = out_exists;
	e->manual = rec->manual;
	e->check_state = rec->check_state;
	e->info.shape = rec->shape;
	e->info.recommended = rec->recommended;
	e->mode = rec->mode;
	e->info.inside_ratio = (double)rec->inside_pct / 100.0;
	e->info.corner_ratio = (double)rec->corner_pct / 100.0;
}

bool ms_icon_verified_check_and_hydrate(
	const struct ms_icon_verified_store *st,
	struct ms_app_icon_entry *e,
	const struct ms_config *cfg,
	const struct ms_palette *pal,
	bool auto_apply)
{
	const struct ms_icon_verified_rec *rec;
	bool out_exists;
	char sig[32];

	if (!st || !st->recs || !e || !cfg || !pal || e->desktop_id[0] == '\0')
		return false;
	rec = g_hash_table_lookup(st->recs, e->desktop_id);
	if (!rec || !rec->verified)
		return false;

	out_exists = e->out_path[0] != '\0' &&
		     g_file_test(e->out_path, G_FILE_TEST_IS_REGULAR);
	/* 用户在设置中手动调整/还原的图标永久锁定，后台巡检绝不覆盖 */
	if (rec->manual) {
		if (rec->applied && !out_exists)
			return false;
		hydrate_entry_from_rec(e, rec, out_exists);
		return true;
	}

	if (!ms_icon_verified_compute_sig(e, cfg, pal, sig, sizeof(sig)) ||
	    strcmp(rec->sig, sig) != 0)
		return false;
	if ((rec->check_state == MS_ICON_CHK_PASSED_OUT ||
	     rec->check_state == MS_ICON_CHK_GENERATED) && !out_exists)
		return false;
	if (auto_apply && !e->applied &&
	    rec->check_state != MS_ICON_CHK_PASSED_SRC &&
	    rec->check_state != MS_ICON_CHK_FAILED)
		return false;

	hydrate_entry_from_rec(e, rec, out_exists);
	return true;
}

static int ratio_to_pct(double r)
{
	int p = (int)lround(r * 100.0);

	if (p < 0)
		return 0;
	if (p > 100)
		return 100;
	return p;
}

void ms_icon_verified_record(struct ms_icon_verified_store *st,
			     const struct ms_app_icon_entry *e,
			     const struct ms_config *cfg,
			     const struct ms_palette *pal,
			     bool manual)
{
	struct ms_icon_verified_rec *rec;
	char sig[32] = "";

	if (!st || !st->recs || !e || !cfg || !pal || e->desktop_id[0] == '\0')
		return;
	if (!ms_icon_verified_compute_sig(e, cfg, pal, sig, sizeof(sig))) {
		if (!manual)
			return;
		snprintf(sig, sizeof(sig), "manual");
	}
	rec = g_new0(struct ms_icon_verified_rec, 1);
	rec->verified = true;
	rec->manual = manual;
	rec->applied = e->applied;
	rec->check_state = e->check_state;
	rec->shape = e->info.shape;
	rec->recommended = e->info.recommended;
	rec->mode = e->mode;
	rec->inside_pct = ratio_to_pct(e->info.inside_ratio);
	rec->corner_pct = ratio_to_pct(e->info.corner_ratio);
	snprintf(rec->sig, sizeof(rec->sig), "%s", sig);
	g_hash_table_replace(st->recs, g_strdup(e->desktop_id), rec);
}

void ms_icon_verified_remove(struct ms_icon_verified_store *st,
			     const char *desktop_id)
{
	if (!st || !st->recs || !desktop_id || desktop_id[0] == '\0')
		return;
	g_hash_table_remove(st->recs, desktop_id);
	st->all_verified = false;
}

/* ---------- 1. 新应用高优抢占 + 常规续传双队列调度器 ---------- */

void ms_icon_sched_init(struct ms_icon_sched *s)
{
	if (!s)
		return;
	memset(s, 0, sizeof(*s));
	g_mutex_init(&s->lock);
	s->known_ids = g_hash_table_new_full(g_str_hash, g_str_equal,
					     g_free, NULL);
	s->verified_ids = g_hash_table_new_full(g_str_hash, g_str_equal,
						g_free, NULL);
	s->entries_by_id = g_hash_table_new_full(g_str_hash, g_str_equal,
						 g_free, g_free);
	s->in_priority = g_hash_table_new_full(g_str_hash, g_str_equal,
					       g_free, NULL);
	s->in_normal = g_hash_table_new_full(g_str_hash, g_str_equal,
					     g_free, NULL);
	s->priority_q = g_queue_new();
	s->normal_q = g_queue_new();
}

void ms_icon_sched_destroy(struct ms_icon_sched *s)
{
	if (!s)
		return;
	if (s->priority_q)
		g_queue_free_full(s->priority_q, g_free);
	if (s->normal_q)
		g_queue_free_full(s->normal_q, g_free);
	g_clear_pointer(&s->known_ids, g_hash_table_destroy);
	g_clear_pointer(&s->verified_ids, g_hash_table_destroy);
	g_clear_pointer(&s->entries_by_id, g_hash_table_destroy);
	g_clear_pointer(&s->in_priority, g_hash_table_destroy);
	g_clear_pointer(&s->in_normal, g_hash_table_destroy);
	g_mutex_clear(&s->lock);
	memset(s, 0, sizeof(*s));
}

void ms_icon_sched_set_verified(struct ms_icon_sched *s,
				const char *desktop_id, bool verified)
{
	if (!s || !desktop_id || desktop_id[0] == '\0')
		return;
	g_mutex_lock(&s->lock);
	if (verified)
		g_hash_table_add(s->verified_ids, g_strdup(desktop_id));
	else
		g_hash_table_remove(s->verified_ids, desktop_id);
	g_mutex_unlock(&s->lock);
}

void ms_icon_sched_clear_verified(struct ms_icon_sched *s)
{
	if (!s)
		return;
	g_mutex_lock(&s->lock);
	if (s->verified_ids)
		g_hash_table_remove_all(s->verified_ids);
	g_mutex_unlock(&s->lock);
}

static void sched_store_entry_locked(struct ms_icon_sched *s,
				     const struct ms_app_icon_entry *e)
{
	struct ms_app_icon_entry *copy = g_new(struct ms_app_icon_entry, 1);

	*copy = *e;
	g_hash_table_replace(s->entries_by_id, g_strdup(e->desktop_id), copy);
}

static void sched_push_normal_locked(struct ms_icon_sched *s, const char *id)
{
	if (g_hash_table_contains(s->in_normal, id) ||
	    g_hash_table_contains(s->in_priority, id))
		return;
	g_hash_table_add(s->in_normal, g_strdup(id));
	g_queue_push_tail(s->normal_q, g_strdup(id));
}

static void sched_push_priority_locked(struct ms_icon_sched *s, const char *id)
{
	if (g_hash_table_contains(s->in_priority, id))
		return;
	g_hash_table_add(s->in_priority, g_strdup(id));
	g_queue_push_tail(s->priority_q, g_strdup(id));
}

int ms_icon_sched_sync(struct ms_icon_sched *s,
		       const struct ms_app_icon_list *list,
		       bool refill_normal, int *new_cnt_out)
{
	size_t i;
	int new_cnt = 0;
	bool start_new_round;

	if (!s || !list)
		return -EINVAL;
	g_mutex_lock(&s->lock);

	if (!s->initialized) {
		for (i = 0; i < list->count; ++i) {
			const struct ms_app_icon_entry *e = &list->items[i];

			g_hash_table_add(s->known_ids, g_strdup(e->desktop_id));
			sched_store_entry_locked(s, e);
			if (!g_hash_table_contains(s->verified_ids,
						   e->desktop_id))
				sched_push_normal_locked(s, e->desktop_id);
		}
		s->initialized = true;
		s->force_round = false;
		s->round_done = 0;
		s->round_total = g_queue_get_length(s->normal_q);
		/* 首次建队完成（已锁定项跳过入队），解锁返回 */
		goto out_unlock;
	}

	/* 仅在常规队列跑空时周期巡检才补入未锁定项，绝不打断未完成队列 */
	start_new_round = refill_normal && g_queue_is_empty(s->normal_q);
	if (start_new_round) {
		s->force_round = false;
		s->round_done = 0;
		s->round_total = 0;
	}

	for (i = 0; i < list->count; ++i) {
		const struct ms_app_icon_entry *e = &list->items[i];
		bool locked = g_hash_table_contains(s->verified_ids,
						    e->desktop_id);

		sched_store_entry_locked(s, e);
		if (!g_hash_table_contains(s->known_ids, e->desktop_id)) {
			/* 菜单出现新应用：压入高优队列立即抢占常规队列 */
			g_hash_table_add(s->known_ids, g_strdup(e->desktop_id));
			if (!locked) {
				sched_push_priority_locked(s, e->desktop_id);
				++new_cnt;
				++s->new_detected;
			}
		} else if (start_new_round && !locked) {
			sched_push_normal_locked(s, e->desktop_id);
		}
	}
	if (start_new_round)
		s->round_total = g_queue_get_length(s->normal_q);

out_unlock:
	/* 释放调度器互斥锁并回传新发现应用数 */
	g_mutex_unlock(&s->lock);
	if (new_cnt_out)
		*new_cnt_out = new_cnt;
	return 0;
}

int ms_icon_sched_force_all(struct ms_icon_sched *s,
			    const struct ms_app_icon_list *list)
{
	size_t i;

	if (!s || !list)
		return -EINVAL;
	g_mutex_lock(&s->lock);

	g_queue_clear_full(s->normal_q, g_free);
	g_hash_table_remove_all(s->in_normal);
	g_hash_table_remove_all(s->verified_ids);
	s->initialized = true;
	s->force_round = true;
	s->round_done = 0;

	for (i = 0; i < list->count; ++i) {
		const struct ms_app_icon_entry *e = &list->items[i];

		if (!g_hash_table_contains(s->known_ids, e->desktop_id))
			g_hash_table_add(s->known_ids, g_strdup(e->desktop_id));
		sched_store_entry_locked(s, e);
		sched_push_normal_locked(s, e->desktop_id);
	}
	s->round_total = g_queue_get_length(s->normal_q);
	g_mutex_unlock(&s->lock);
	return 0;
}

bool ms_icon_sched_pop_next(struct ms_icon_sched *s,
			    struct ms_app_icon_entry *out,
			    bool *is_priority_out, bool *force_out)
{
	bool found = false;

	if (!s || !out)
		return false;
	g_mutex_lock(&s->lock);

	/* 始终优先排空新应用高优队列，暂停常规队列直到没有新应用 */
	while (!g_queue_is_empty(s->priority_q)) {
		char *id = g_queue_pop_head(s->priority_q);
		struct ms_app_icon_entry *e;

		g_hash_table_remove(s->in_priority, id);
		e = g_hash_table_lookup(s->entries_by_id, id);
		g_free(id);
		if (e) {
			*out = *e;
			if (is_priority_out)
				*is_priority_out = true;
			if (force_out)
				*force_out = false;
			found = true;
			/* 已命中高优抢占项，直接返回处理 */
			goto out_unlock;
		}
	}

	/* 高优队列已空，无缝续接前面尚未查验完的常规队列 */
	while (!g_queue_is_empty(s->normal_q)) {
		char *id = g_queue_pop_head(s->normal_q);
		struct ms_app_icon_entry *e;

		g_hash_table_remove(s->in_normal, id);
		e = g_hash_table_lookup(s->entries_by_id, id);
		g_free(id);
		if (e) {
			*out = *e;
			++s->round_done;
			if (is_priority_out)
				*is_priority_out = false;
			if (force_out)
				*force_out = s->force_round;
			found = true;
			/* 已取出常规续传项 */
			goto out_unlock;
		}
	}

out_unlock:
	/* 释放互斥锁并返回弹出状态 */
	g_mutex_unlock(&s->lock);
	return found;
}

void ms_icon_sched_stats(struct ms_icon_sched *s,
			 struct ms_icon_sched_stats *out)
{
	if (!s || !out)
		return;
	g_mutex_lock(&s->lock);
	out->priority_pending = g_queue_get_length(s->priority_q);
	out->normal_pending = g_queue_get_length(s->normal_q);
	out->known_total = g_hash_table_size(s->known_ids);
	out->verified_total = g_hash_table_size(s->verified_ids);
	out->round_done = s->round_done;
	out->round_total = s->round_total;
	out->new_detected = s->new_detected;
	out->preempting = out->priority_pending > 0;
	g_mutex_unlock(&s->lock);
}

/* ---------- 2. 30 秒周期 + GFileMonitor 实时抢占监听引擎 ---------- */

/*
 * struct ms_icon_watcher - 图标后台监听与双线程处理引擎核心状态
 *
 * 锁序规范（防止死锁）：
 *   若需同时访问 state_lock 与 sched.lock，严格先释 state_lock 再调用
 *   ms_icon_sched_*（sched 内部自持 sched.lock），禁止嵌套反向加锁。
 * @scan_req: 合并的扫描请求等级（0无 / 1抢占新应用 / 2常规巡检 / 3全量强扫）
 * @scanning: 单一扫描者互斥标志，确保同一时刻仅一个工作线程执行目录全扫
 */
struct ms_icon_watcher {
	gint				refcnt;
	gint				stopped;
	GMutex				state_lock;
	GCond				wake_cond;
	struct ms_icon_sched		sched;
	struct ms_icon_verified_store	vstore;
	struct ms_config		cfg;
	struct ms_palette		pal;
	struct ms_icon_theme_info	theme;
	bool				auto_apply;
	ms_icon_watch_cb		cb;
	void				*user_data;
	GPtrArray			*monitors;
	guint				timer_id;
	guint				debounce_id;
	unsigned int			interval_sec;
	int				scan_req;
	bool				scanning;
	bool				baseline_done;
	bool				ui_hydrated;
	bool				cfg_dirty;
	bool				vstore_dirty;
	char				last_env_sig[256];
};

struct watch_event_msg {
	struct ms_icon_watcher		*w;
	struct ms_icon_watch_event	ev;
};

static void watcher_unref(struct ms_icon_watcher *w)
{
	if (!w || !g_atomic_int_dec_and_test(&w->refcnt))
		return;
	ms_icon_verified_destroy(&w->vstore);
	ms_icon_sched_destroy(&w->sched);
	g_cond_clear(&w->wake_cond);
	g_mutex_clear(&w->state_lock);
	g_free(w);
}

static gboolean on_emit_event(gpointer data)
{
	struct watch_event_msg *m = data;

	if (!g_atomic_int_get(&m->w->stopped) && m->w->cb)
		m->w->cb(&m->ev, m->w->user_data);
	watcher_unref(m->w);
	g_free(m);
	return G_SOURCE_REMOVE;
}

static void post_watch_event(struct ms_icon_watcher *w,
			     const struct ms_app_icon_entry *e,
			     bool has_entry, bool is_priority, int new_apps)
{
	struct watch_event_msg *m;

	if (g_atomic_int_get(&w->stopped) || !w->cb)
		return;
	m = g_new0(struct watch_event_msg, 1);
	g_atomic_int_inc(&w->refcnt);
	m->w = w;
	if (has_entry && e)
		m->ev.entry = *e;
	m->ev.has_entry = has_entry;
	m->ev.is_priority = is_priority;
	m->ev.new_apps = new_apps;
	g_mutex_lock(&w->state_lock);
	m->ev.theme = w->theme;
	g_mutex_unlock(&w->state_lock);
	ms_icon_sched_stats(&w->sched, &m->ev.stats);
	g_idle_add(on_emit_event, m);
}

static void wake_workers(struct ms_icon_watcher *w)
{
	g_mutex_lock(&w->state_lock);
	g_cond_broadcast(&w->wake_cond);
	g_mutex_unlock(&w->state_lock);
}

/*
 * can_skip_full_scan - 快路径判定是否可跳过本次磁盘目录与桌面项全扫
 *
 * 当环境签名（皮肤名 + 应用目录/输出目录 mtime）与配置签名均未变、且上次
 * 已全部核验完成并无积压队列时直接返回 true，使 30s 定时巡检几乎零 I/O。
 */
static bool can_skip_full_scan(struct ms_icon_watcher *w, const char *env_sig,
			       const char *cfg_sig, bool refill_normal,
			       bool force_all)
{
	struct ms_icon_sched_stats st;
	bool skip = false;

	if (force_all)
		return false;
	g_mutex_lock(&w->state_lock);
	if (w->baseline_done && !w->cfg_dirty && w->vstore.all_verified &&
	    refill_normal && strcmp(w->last_env_sig, env_sig) == 0) {
		skip = true;
	} else if (!w->cb && !w->baseline_done && !w->cfg_dirty &&
		   w->vstore.all_verified &&
		   strcmp(w->vstore.env_sig, env_sig) == 0 &&
		   strcmp(w->vstore.cfg_sig, cfg_sig) == 0) {
		/* 后台常驻冷启快路径：磁盘已锁定全部完成且环境未变，免扫描 */
		w->baseline_done = true;
		snprintf(w->last_env_sig, sizeof(w->last_env_sig),
			 "%s", env_sig);
		skip = true;
	}
	g_mutex_unlock(&w->state_lock);
	if (!skip)
		return false;
	ms_icon_sched_stats(&w->sched, &st);
	return st.priority_pending == 0 && st.normal_pending == 0;
}

static void sched_reset_normal_q(struct ms_icon_sched *s)
{
	g_mutex_lock(&s->lock);
	g_queue_clear_full(s->normal_q, g_free);
	g_hash_table_remove_all(s->in_normal);
	g_mutex_unlock(&s->lock);
}

static bool persist_all_verified_if_idle(struct ms_icon_watcher *w,
					 const char *env_sig,
					 const char *cfg_sig)
{
	struct ms_icon_sched_stats st;
	bool became_idle = false;

	ms_icon_sched_stats(&w->sched, &st);
	g_mutex_lock(&w->state_lock);
	if (st.priority_pending == 0 && st.normal_pending == 0) {
		bool need_save = w->vstore_dirty || !w->vstore.all_verified ||
				 strcmp(w->vstore.env_sig, env_sig) != 0 ||
				 strcmp(w->vstore.cfg_sig, cfg_sig) != 0;

		w->vstore.all_verified = true;
		snprintf(w->vstore.env_sig, sizeof(w->vstore.env_sig),
			 "%s", env_sig);
		snprintf(w->vstore.cfg_sig, sizeof(w->vstore.cfg_sig),
			 "%s", cfg_sig);
		snprintf(w->last_env_sig, sizeof(w->last_env_sig),
			 "%s", env_sig);
		if (need_save) {
			ms_icon_verified_save(&w->vstore);
			w->vstore_dirty = false;
			became_idle = true;
		}
	} else {
		w->vstore.all_verified = false;
	}
	g_mutex_unlock(&w->state_lock);
	return became_idle;
}

static void run_scan_and_enqueue(struct ms_icon_watcher *w, bool refill_normal,
				 bool force_all)
{
	struct ms_app_icon_list list;
	struct ms_icon_theme_info tinfo;
	struct ms_config cfg;
	struct ms_palette pal;
	char env_sig[256];
	char cfg_sig[64];
	bool do_apply;
	bool was_cfg_dirty;
	bool want_hydrate_ui;
	bool *hydrated = NULL;
	int new_apps = 0;
	size_t i;

	g_mutex_lock(&w->state_lock);
	cfg = w->cfg;
	pal = w->pal;
	do_apply = w->auto_apply;
	was_cfg_dirty = w->cfg_dirty;
	want_hydrate_ui = w->cb != NULL && !w->ui_hydrated;
	g_mutex_unlock(&w->state_lock);

	compute_env_sig(env_sig, sizeof(env_sig));
	compute_cfg_sig(&cfg, &pal, cfg_sig, sizeof(cfg_sig));
	if (can_skip_full_scan(w, env_sig, cfg_sig, refill_normal, force_all))
		return;

	if (force_all) {
		g_mutex_lock(&w->state_lock);
		ms_icon_verified_clear(&w->vstore);
		ms_icon_verified_save(&w->vstore);
		w->vstore_dirty = false;
		g_mutex_unlock(&w->state_lock);
		ms_icon_sched_clear_verified(&w->sched);
	}

	ms_icon_list_init(&list);
	if (ms_icon_scan_apps_ex(&list, &tinfo) != 0) {
		ms_icon_list_destroy(&list);
		return;
	}

	if (!force_all && list.count > 0) {
		hydrated = g_new0(bool, list.count);
		for (i = 0; i < list.count; ++i) {
			struct ms_app_icon_entry *e = &list.items[i];
			bool hit;

			g_mutex_lock(&w->state_lock);
			hit = ms_icon_verified_check_and_hydrate(
				&w->vstore, e, &cfg, &pal, do_apply);
			g_mutex_unlock(&w->state_lock);
			ms_icon_sched_set_verified(&w->sched,
						   e->desktop_id, hit);
			hydrated[i] = hit;
		}
	}

	g_mutex_lock(&w->state_lock);
	w->theme = tinfo;
	w->baseline_done = true;
	w->cfg_dirty = false;
	snprintf(w->last_env_sig, sizeof(w->last_env_sig), "%s", env_sig);
	g_mutex_unlock(&w->state_lock);

	if (force_all) {
		ms_icon_sched_force_all(&w->sched, &list);
	} else {
		/* 配置/风格/配色变更时重置旧队列，全部未命中项立即重绘 */
		if (was_cfg_dirty)
			sched_reset_normal_q(&w->sched);
		ms_icon_sched_sync(&w->sched, &list,
				   refill_normal || was_cfg_dirty, &new_apps);
	}

	/* 设置页首次打开时，已锁定条目直接从磁盘状态回填，零像素解码秒开 */
	if (want_hydrate_ui && hydrated) {
		for (i = 0; i < list.count; ++i) {
			if (hydrated[i])
				post_watch_event(w, &list.items[i],
						 true, false, 0);
		}
		g_mutex_lock(&w->state_lock);
		w->ui_hydrated = true;
		g_mutex_unlock(&w->state_lock);
	}

	g_free(hydrated);
	ms_icon_list_destroy(&list);
	persist_all_verified_if_idle(w, env_sig, cfg_sig);
	ms_trim_heap();
	wake_workers(w);
	post_watch_event(w, NULL, false, new_apps > 0, new_apps);
}

static void request_scan_async(struct ms_icon_watcher *w, int level)
{
	g_mutex_lock(&w->state_lock);
	if (level > w->scan_req)
		w->scan_req = level;
	g_cond_broadcast(&w->wake_cond);
	g_mutex_unlock(&w->state_lock);
}

static int take_pending_scan(struct ms_icon_watcher *w)
{
	int req = 0;

	g_mutex_lock(&w->state_lock);
	if (!w->scanning && w->scan_req > 0) {
		req = w->scan_req;
		w->scan_req = 0;
		w->scanning = true;
	}
	g_mutex_unlock(&w->state_lock);
	return req;
}

/*
 * watcher_worker_fn - 双工作线程主循环：优先响应扫描请求与高优新应用队列
 *
 * 执行优先级：待执行目录扫描 (sreq) > 新装应用高优队列 > 常规续传队列；
 * 全部队列清空且本轮有实际像素处理时，落盘 all_verified 并调用 ms_trim_heap()
 * 归还像素解码峰值内存，随后在 wake_cond 上零功耗休眠等待唤醒。
 */
static gpointer watcher_worker_fn(gpointer data)
{
	struct ms_icon_watcher *w = data;
	bool did_work = false;

	while (!g_atomic_int_get(&w->stopped)) {
		struct ms_app_icon_entry ent;
		struct ms_config cfg;
		struct ms_palette pal;
		bool is_prio = false;
		bool force = false;
		bool do_apply;
		bool skip_hit = false;
		int sreq = take_pending_scan(w);

		if (sreq > 0) {
			run_scan_and_enqueue(w, sreq >= 2, sreq >= 3);
			g_mutex_lock(&w->state_lock);
			w->scanning = false;
			g_cond_broadcast(&w->wake_cond);
			g_mutex_unlock(&w->state_lock);
			continue;
		}
		if (!ms_icon_sched_pop_next(&w->sched, &ent,
					    &is_prio, &force)) {
			if (did_work) {
				char env_sig[256];
				char cfg_sig[64];

				g_mutex_lock(&w->state_lock);
				cfg = w->cfg;
				pal = w->pal;
				g_mutex_unlock(&w->state_lock);
				compute_env_sig(env_sig, sizeof(env_sig));
				compute_cfg_sig(&cfg, &pal,
						cfg_sig, sizeof(cfg_sig));
				if (persist_all_verified_if_idle(w, env_sig,
								 cfg_sig))
					ms_shell_ipc_send("icons");
				ms_trim_heap();
				did_work = false;
			}
			g_mutex_lock(&w->state_lock);
			if (!g_atomic_int_get(&w->stopped) &&
			    (w->scanning || w->scan_req == 0))
				g_cond_wait(&w->wake_cond, &w->state_lock);
			g_mutex_unlock(&w->state_lock);
			continue;
		}
		if (g_atomic_int_get(&w->stopped))
			break;

		g_mutex_lock(&w->state_lock);
		cfg = w->cfg;
		pal = w->pal;
		do_apply = w->auto_apply;
		if (!force) {
			skip_hit = ms_icon_verified_check_and_hydrate(
				&w->vstore, &ent, &cfg, &pal, do_apply);
		}
		g_mutex_unlock(&w->state_lock);

		if (skip_hit) {
			ms_icon_sched_set_verified(&w->sched,
						   ent.desktop_id, true);
			post_watch_event(w, &ent, true, is_prio, 0);
			continue;
		}

		ms_icon_auto_process_entry(&ent, &cfg, &pal, force);
		if (do_apply && ent.compliant && !ent.applied &&
		    ent.check_state != MS_ICON_CHK_PASSED_SRC)
			ms_icon_apply_desktop(&ent);

		g_mutex_lock(&w->state_lock);
		ms_icon_verified_record(&w->vstore, &ent, &cfg, &pal, false);
		w->vstore_dirty = true;
		g_mutex_unlock(&w->state_lock);
		ms_icon_sched_set_verified(&w->sched, ent.desktop_id, true);
		did_work = true;

		post_watch_event(w, &ent, true, is_prio, 0);
	}
	watcher_unref(w);
	return NULL;
}

static gboolean on_fs_debounce(gpointer data)
{
	struct ms_icon_watcher *w = data;

	w->debounce_id = 0;
	if (!g_atomic_int_get(&w->stopped))
		/* 仅检测新应用抢占入队，绝不重置尚未查验完的常规队列 */
		request_scan_async(w, 1);
	return G_SOURCE_REMOVE;
}

static void on_app_dir_changed(GFileMonitor *mon, GFile *file, GFile *other,
			       GFileMonitorEvent ev, gpointer data)
{
	struct ms_icon_watcher *w = data;
	char *base;

	(void)mon;
	(void)other;
	if (g_atomic_int_get(&w->stopped))
		return;
	if (ev != G_FILE_MONITOR_EVENT_CREATED &&
	    ev != G_FILE_MONITOR_EVENT_MOVED_IN &&
	    ev != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT)
		return;
	if (!file)
		return;
	base = g_file_get_basename(file);
	if (!base || !g_str_has_suffix(base, ".desktop")) {
		g_free(base);
		return;
	}
	g_free(base);
	if (w->debounce_id != 0)
		g_source_remove(w->debounce_id);
	w->debounce_id = g_timeout_add(IW_DEBOUNCE_MS, on_fs_debounce, w);
}

static gboolean on_periodic_tick(gpointer data)
{
	struct ms_icon_watcher *w = data;

	if (g_atomic_int_get(&w->stopped))
		return G_SOURCE_REMOVE;
	request_scan_async(w, 2);
	return G_SOURCE_CONTINUE;
}

static void attach_app_dir_monitors(struct ms_icon_watcher *w)
{
	GPtrArray *dirs = ms_icon_collect_app_dirs();
	guint i;

	w->monitors = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < dirs->len; ++i) {
		const char *path = g_ptr_array_index(dirs, i);
		GFile *gf = g_file_new_for_path(path);
		GFileMonitor *fm = g_file_monitor_directory(
			gf, G_FILE_MONITOR_NONE, NULL, NULL);

		g_object_unref(gf);
		if (!fm)
			continue;
		g_signal_connect(fm, "changed",
				 G_CALLBACK(on_app_dir_changed), w);
		g_ptr_array_add(w->monitors, fm);
	}
	g_ptr_array_unref(dirs);
}

struct ms_icon_watcher *ms_icon_watcher_start(const struct ms_config *cfg,
					      const struct ms_palette *pal,
					      unsigned int interval_sec,
					      bool auto_apply,
					      ms_icon_watch_cb cb,
					      void *user_data)
{
	struct ms_icon_watcher *w;
	int i;

	if (!cfg || !pal)
		return NULL;
	if (interval_sec == 0)
		interval_sec = MS_ICON_SCAN_INTERVAL;

	w = g_new0(struct ms_icon_watcher, 1);
	w->refcnt = 1;
	g_mutex_init(&w->state_lock);
	g_cond_init(&w->wake_cond);
	ms_icon_verified_init(&w->vstore);
	ms_icon_verified_load(&w->vstore);
	ms_icon_sched_init(&w->sched);
	w->cfg = *cfg;
	w->pal = *pal;
	w->auto_apply = auto_apply;
	w->cb = cb;
	w->user_data = user_data;

	ms_icon_theme_detect(w->theme.theme_name,
			     sizeof(w->theme.theme_name));
	attach_app_dir_monitors(w);
	w->interval_sec = interval_sec;
	w->scan_req = 2;
	w->timer_id = g_timeout_add_seconds(interval_sec,
					    on_periodic_tick, w);

	for (i = 0; i < IW_WORKERS; ++i) {
		GThread *th;

		g_atomic_int_inc(&w->refcnt);
		th = g_thread_new("ms-icon-watch", watcher_worker_fn, w);
		g_thread_unref(th);
	}
	return w;
}

static gboolean on_reschedule_timer_idle(gpointer data)
{
	struct ms_icon_watcher *w = data;
	unsigned int sec;

	if (!g_atomic_int_get(&w->stopped)) {
		g_mutex_lock(&w->state_lock);
		sec = w->interval_sec;
		g_mutex_unlock(&w->state_lock);
		if (sec == 0)
			sec = MS_ICON_SCAN_INTERVAL;
		if (w->timer_id != 0)
			g_source_remove(w->timer_id);
		w->timer_id = g_timeout_add_seconds(sec, on_periodic_tick, w);
	}
	watcher_unref(w);
	return G_SOURCE_REMOVE;
}

void ms_icon_watcher_update_cfg(struct ms_icon_watcher *w,
				const struct ms_config *cfg,
				const struct ms_palette *pal)
{
	bool changed;
	bool interval_changed;
	unsigned int new_sec;

	if (!w || !cfg || !pal)
		return;
	new_sec = cfg->icon_scan_interval > 0 ?
		  (unsigned int)cfg->icon_scan_interval :
		  MS_ICON_SCAN_INTERVAL;
	g_mutex_lock(&w->state_lock);
	changed = w->cfg.icon_out_size != cfg->icon_out_size ||
		  w->cfg.icon_plate != cfg->icon_plate ||
		  w->cfg.icon_style != cfg->icon_style ||
		  (cfg_uses_palette(cfg) &&
		   (w->pal.dark != pal->dark ||
		    memcmp(&w->pal.primary, &pal->primary,
			   sizeof(pal->primary)) != 0 ||
		    memcmp(&w->pal.primary_container,
			   &pal->primary_container,
			   sizeof(pal->primary_container)) != 0 ||
		    memcmp(&w->pal.on_primary_container,
			   &pal->on_primary_container,
			   sizeof(pal->on_primary_container)) != 0));
	interval_changed = w->interval_sec != new_sec;
	w->cfg = *cfg;
	w->pal = *pal;
	if (changed)
		w->cfg_dirty = true;
	if (interval_changed) {
		w->interval_sec = new_sec;
		g_atomic_int_inc(&w->refcnt);
	}
	g_mutex_unlock(&w->state_lock);
	if (changed)
		request_scan_async(w, 2);
	if (interval_changed)
		g_idle_add(on_reschedule_timer_idle, w);
}

void ms_icon_watcher_mark_manual(struct ms_icon_watcher *w,
				 const struct ms_app_icon_entry *entry,
				 const struct ms_config *cfg,
				 const struct ms_palette *pal)
{
	char env_sig[256];
	char cfg_sig[64];

	if (!entry || !cfg || !pal || entry->desktop_id[0] == '\0')
		return;
	compute_env_sig(env_sig, sizeof(env_sig));
	compute_cfg_sig(cfg, pal, cfg_sig, sizeof(cfg_sig));

	if (!w) {
		struct ms_icon_verified_store tmp;

		ms_icon_verified_init(&tmp);
		ms_icon_verified_load(&tmp);
		ms_icon_verified_record(&tmp, entry, cfg, pal, true);
		snprintf(tmp.env_sig, sizeof(tmp.env_sig), "%s", env_sig);
		snprintf(tmp.cfg_sig, sizeof(tmp.cfg_sig), "%s", cfg_sig);
		ms_icon_verified_save(&tmp);
		ms_icon_verified_destroy(&tmp);
		return;
	}

	g_mutex_lock(&w->state_lock);
	ms_icon_verified_record(&w->vstore, entry, cfg, pal, true);
	snprintf(w->vstore.env_sig, sizeof(w->vstore.env_sig), "%s", env_sig);
	snprintf(w->vstore.cfg_sig, sizeof(w->vstore.cfg_sig), "%s", cfg_sig);
	snprintf(w->last_env_sig, sizeof(w->last_env_sig), "%s", env_sig);
	ms_icon_verified_save(&w->vstore);
	w->vstore_dirty = false;
	g_mutex_unlock(&w->state_lock);
	ms_icon_sched_set_verified(&w->sched, entry->desktop_id, true);
}

void ms_icon_watcher_sync_entries(struct ms_icon_watcher *w,
				  const struct ms_app_icon_list *list,
				  const struct ms_config *cfg,
				  const struct ms_palette *pal,
				  bool force_manual)
{
	char env_sig[256];
	char cfg_sig[64];
	size_t i;

	if (!list || !cfg || !pal || list->count == 0)
		return;
	compute_env_sig(env_sig, sizeof(env_sig));
	compute_cfg_sig(cfg, pal, cfg_sig, sizeof(cfg_sig));

	if (!w) {
		struct ms_icon_verified_store tmp;

		ms_icon_verified_init(&tmp);
		ms_icon_verified_load(&tmp);
		for (i = 0; i < list->count; ++i) {
			const struct ms_app_icon_entry *e = &list->items[i];

			if (!e->analyzed)
				continue;
			ms_icon_verified_record(&tmp, e, cfg, pal,
						force_manual || e->manual);
		}
		snprintf(tmp.env_sig, sizeof(tmp.env_sig), "%s", env_sig);
		snprintf(tmp.cfg_sig, sizeof(tmp.cfg_sig), "%s", cfg_sig);
		ms_icon_verified_save(&tmp);
		ms_icon_verified_destroy(&tmp);
		return;
	}

	g_mutex_lock(&w->state_lock);
	for (i = 0; i < list->count; ++i) {
		const struct ms_app_icon_entry *e = &list->items[i];

		if (!e->analyzed)
			continue;
		ms_icon_verified_record(&w->vstore, e, cfg, pal,
					force_manual || e->manual);
	}
	snprintf(w->vstore.env_sig, sizeof(w->vstore.env_sig), "%s", env_sig);
	snprintf(w->vstore.cfg_sig, sizeof(w->vstore.cfg_sig), "%s", cfg_sig);
	snprintf(w->last_env_sig, sizeof(w->last_env_sig), "%s", env_sig);
	ms_icon_verified_save(&w->vstore);
	w->vstore_dirty = false;
	g_mutex_unlock(&w->state_lock);
	for (i = 0; i < list->count; ++i) {
		if (list->items[i].analyzed)
			ms_icon_sched_set_verified(
				&w->sched, list->items[i].desktop_id, true);
	}
}

void ms_icon_watcher_reload_verified(struct ms_icon_watcher *w)
{
	char env_sig[256];

	if (!w || g_atomic_int_get(&w->stopped))
		return;
	compute_env_sig(env_sig, sizeof(env_sig));
	g_mutex_lock(&w->state_lock);
	ms_icon_verified_load(&w->vstore);
	w->vstore_dirty = false;
	if (w->vstore.all_verified &&
	    strcmp(w->vstore.env_sig, env_sig) == 0)
		snprintf(w->last_env_sig, sizeof(w->last_env_sig),
			 "%s", env_sig);
	g_mutex_unlock(&w->state_lock);
}

void ms_icon_watcher_force_rescan(struct ms_icon_watcher *w)
{
	if (!w || g_atomic_int_get(&w->stopped))
		return;
	request_scan_async(w, 3);
}

void ms_icon_watcher_stop(struct ms_icon_watcher *w)
{
	guint i;

	if (!w)
		return;
	g_atomic_int_set(&w->stopped, 1);
	if (w->timer_id != 0) {
		g_source_remove(w->timer_id);
		w->timer_id = 0;
	}
	if (w->debounce_id != 0) {
		g_source_remove(w->debounce_id);
		w->debounce_id = 0;
	}
	if (w->monitors) {
		for (i = 0; i < w->monitors->len; ++i) {
			GFileMonitor *fm = g_ptr_array_index(w->monitors, i);

			g_file_monitor_cancel(fm);
		}
		g_clear_pointer(&w->monitors, g_ptr_array_unref);
	}
	wake_workers(w);
	watcher_unref(w);
}

/* ---------- 3. 后台常驻 30 秒 + 实时抢占守护进程 (--icon-daemon) ---------- */

static char *daemon_pid_path(void)
{
	char *dir = g_build_filename(g_get_user_cache_dir(),
				     MS_APP_NAME, NULL);
	char *path = g_build_filename(dir, "icon-daemon.pid", NULL);

	g_mkdir_with_parents(dir, 0755);
	g_free(dir);
	return path;
}

static bool daemon_already_running(const char *pfile)
{
	char *txt = NULL;
	char cmd_path[64];
	char *cmd = NULL;
	gsize len = 0;
	long pid = 0;
	bool live = false;

	if (g_file_get_contents(pfile, &txt, NULL, NULL)) {
		pid = strtol(txt, NULL, 10);
		g_free(txt);
	}
	if (pid <= 1 || kill((pid_t)pid, 0) != 0)
		return false;
	snprintf(cmd_path, sizeof(cmd_path), "/proc/%ld/cmdline", pid);
	if (g_file_get_contents(cmd_path, &cmd, &len, NULL)) {
		gsize i;

		for (i = 0; i + 1 < len; ++i) {
			if (cmd[i] == '\0')
				cmd[i] = ' ';
		}
		if (strstr(cmd, "--icon-daemon") != NULL)
			live = true;
		g_free(cmd);
	}
	return live;
}

static gboolean on_daemon_signal(gpointer data)
{
	GMainLoop *loop = data;

	g_main_loop_quit(loop);
	return G_SOURCE_CONTINUE;
}

static void on_daemon_event(const struct ms_icon_watch_event *ev,
			    void *user_data)
{
	(void)user_data;
	if (!ev->has_entry && ev->new_apps > 0) {
		printf("[icon-daemon] 检测到 %d 个新应用，立即抢占优先查验"
		       "（当前常规队列余 %zu 项暂停等待）\n",
		       ev->new_apps, ev->stats.normal_pending);
		fflush(stdout);
	} else if (ev->has_entry && ev->is_priority) {
		printf("[icon-daemon] [新应用优先] %s -> %s\n",
		       ev->entry.app_name,
		       ms_icon_check_label(ev->entry.check_state));
		fflush(stdout);
	}
}

int ms_icon_daemon_run(const struct ms_config *cfg,
		       const struct ms_palette *pal, bool auto_apply)
{
	char *pfile;
	char pidbuf[32];
	GMainLoop *loop;
	struct ms_icon_watcher *w;
	guint sig_term;
	guint sig_int;

	if (!cfg || !pal)
		return 1;
	pfile = daemon_pid_path();
	if (daemon_already_running(pfile)) {
		g_free(pfile);
		return 0;
	}
	snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
	g_file_set_contents(pfile, pidbuf, -1, NULL);

	loop = g_main_loop_new(NULL, FALSE);
	w = ms_icon_watcher_start(cfg, pal,
				  cfg->icon_scan_interval > 0 ?
				  (unsigned int)cfg->icon_scan_interval :
				  MS_ICON_SCAN_INTERVAL,
				  auto_apply, on_daemon_event, NULL);
	if (!w) {
		g_main_loop_unref(loop);
		unlink(pfile);
		g_free(pfile);
		return 1;
	}
	sig_term = g_unix_signal_add(SIGTERM, on_daemon_signal, loop);
	sig_int = g_unix_signal_add(SIGINT, on_daemon_signal, loop);

	printf("[icon-daemon] 启动成功：当前皮肤=%s，每 %u 秒巡检，"
	       "新应用即时抢占优先队列\n",
	       w->theme.theme_name, w->interval_sec);
	fflush(stdout);

	g_main_loop_run(loop);

	g_source_remove(sig_term);
	g_source_remove(sig_int);
	ms_icon_watcher_stop(w);
	g_main_loop_unref(loop);
	unlink(pfile);
	g_free(pfile);
	return 0;
}
