/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <errno.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "icon_watch.h"
#include "shell_ipc.h"

#define IW_WORKERS	2
#define IW_DEBOUNCE_MS	180

/* ---------- 1. 新应用高优抢占 + 常规续传双队列调度器 ---------- */

void ms_icon_sched_init(struct ms_icon_sched *s)
{
	if (!s)
		return;
	memset(s, 0, sizeof(*s));
	g_mutex_init(&s->lock);
	s->known_ids = g_hash_table_new_full(g_str_hash, g_str_equal,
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
	g_clear_pointer(&s->entries_by_id, g_hash_table_destroy);
	g_clear_pointer(&s->in_priority, g_hash_table_destroy);
	g_clear_pointer(&s->in_normal, g_hash_table_destroy);
	g_mutex_clear(&s->lock);
	memset(s, 0, sizeof(*s));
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
			sched_push_normal_locked(s, e->desktop_id);
		}
		s->initialized = true;
		s->force_round = false;
		s->round_done = 0;
		s->round_total = g_queue_get_length(s->normal_q);
		/* 首次全量建队完成，解锁返回 */
		goto out_unlock;
	}

	/* 仅在常规队列跑空时 30 秒周期才开启新一轮；绝不打断未完成队列 */
	start_new_round = refill_normal && g_queue_is_empty(s->normal_q);
	if (start_new_round) {
		s->force_round = false;
		s->round_done = 0;
		s->round_total = 0;
	}

	for (i = 0; i < list->count; ++i) {
		const struct ms_app_icon_entry *e = &list->items[i];

		sched_store_entry_locked(s, e);
		if (!g_hash_table_contains(s->known_ids, e->desktop_id)) {
			/* 菜单出现新应用：压入高优队列立即抢占常规队列 */
			g_hash_table_add(s->known_ids, g_strdup(e->desktop_id));
			sched_push_priority_locked(s, e->desktop_id);
			++new_cnt;
			++s->new_detected;
		} else if (start_new_round) {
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
	out->round_done = s->round_done;
	out->round_total = s->round_total;
	out->new_detected = s->new_detected;
	out->preempting = out->priority_pending > 0;
	g_mutex_unlock(&s->lock);
}

/* ---------- 2. 30 秒周期 + GFileMonitor 实时抢占监听引擎 ---------- */

struct ms_icon_watcher {
	gint				refcnt;
	gint				stopped;
	GMutex				state_lock;
	GCond				wake_cond;
	struct ms_icon_sched		sched;
	struct ms_config		cfg;
	struct ms_palette		pal;
	struct ms_icon_theme_info	theme;
	bool				auto_apply;
	ms_icon_watch_cb		cb;
	void				*user_data;
	GPtrArray			*monitors;
	GHashTable			*verified_sigs;
	guint				timer_id;
	guint				debounce_id;
	unsigned int			interval_sec;
	int				scan_req;
	bool				scanning;
	bool				baseline_done;
	bool				cfg_dirty;
	char				last_env_sig[256];
};

struct watch_event_msg {
	struct ms_icon_watcher		*w;
	struct ms_icon_watch_event	ev;
};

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

static bool compute_entry_sig(const struct ms_app_icon_entry *e,
			      const struct ms_config *cfg,
			      const struct ms_palette *pal,
			      char *out, size_t cap)
{
	struct stat ss;
	struct stat ds;
	uint64_t h = UINT64_C(14695981039346656037);

	if (e->icon_path[0] == '\0' || e->out_path[0] == '\0')
		return false;
	if (stat(e->icon_path, &ss) != 0 || stat(e->out_path, &ds) != 0)
		return false;
	h = fnv1a_mix(h, e->icon_path, strlen(e->icon_path));
	h = fnv1a_mix(h, &ss.st_mtim, sizeof(ss.st_mtim));
	h = fnv1a_mix(h, &ss.st_size, sizeof(ss.st_size));
	h = fnv1a_mix(h, &ds.st_mtim, sizeof(ds.st_mtim));
	h = fnv1a_mix(h, &ds.st_size, sizeof(ds.st_size));
	h = fnv1a_mix(h, &cfg->icon_out_size, sizeof(cfg->icon_out_size));
	h = fnv1a_mix(h, &cfg->icon_plate, sizeof(cfg->icon_plate));
	if (cfg->icon_plate == MS_PLATE_MATERIAL) {
		h = fnv1a_mix(h, &pal->dark, sizeof(pal->dark));
		h = fnv1a_mix(h, &pal->primary, sizeof(pal->primary));
		h = fnv1a_mix(h, &pal->primary_container,
			      sizeof(pal->primary_container));
		h = fnv1a_mix(h, &pal->surface_container_high,
			      sizeof(pal->surface_container_high));
	}
	snprintf(out, cap, "%016" PRIx64, h);
	return true;
}

static void watcher_unref(struct ms_icon_watcher *w)
{
	if (!w || !g_atomic_int_dec_and_test(&w->refcnt))
		return;
	g_clear_pointer(&w->verified_sigs, g_hash_table_destroy);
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

static void run_scan_and_enqueue(struct ms_icon_watcher *w, bool refill_normal,
				 bool force_all)
{
	struct ms_app_icon_list list;
	struct ms_icon_theme_info tinfo;
	char env_sig[256];
	int new_apps = 0;

	compute_env_sig(env_sig, sizeof(env_sig));
	/*
	 * 30 秒常规巡检快路径：若应用目录、输出目录、系统图标主题及配置均无
	 * 任何变化且双队列已空，直接跳过全盘主题树遍历与桌面文件重解析。
	 */
	if (refill_normal && !force_all && !w->cb) {
		struct ms_icon_sched_stats st;
		bool unchanged;

		g_mutex_lock(&w->state_lock);
		unchanged = w->baseline_done && !w->cfg_dirty &&
			    strcmp(w->last_env_sig, env_sig) == 0;
		g_mutex_unlock(&w->state_lock);
		if (unchanged) {
			ms_icon_sched_stats(&w->sched, &st);
			if (st.priority_pending == 0 &&
			    st.normal_pending == 0)
				return;
		}
	}

	ms_icon_list_init(&list);
	if (ms_icon_scan_apps_ex(&list, &tinfo) != 0) {
		ms_icon_list_destroy(&list);
		return;
	}
	g_mutex_lock(&w->state_lock);
	w->theme = tinfo;
	w->baseline_done = true;
	w->cfg_dirty = false;
	snprintf(w->last_env_sig, sizeof(w->last_env_sig), "%s", env_sig);
	g_mutex_unlock(&w->state_lock);

	if (force_all)
		ms_icon_sched_force_all(&w->sched, &list);
	else
		ms_icon_sched_sync(&w->sched, &list, refill_normal, &new_apps);

	ms_icon_list_destroy(&list);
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

static bool is_entry_sig_verified(struct ms_icon_watcher *w,
				  const struct ms_app_icon_entry *ent,
				  const struct ms_config *cfg,
				  const struct ms_palette *pal)
{
	char sig[32];
	const char *prev;
	bool hit = false;

	if (!compute_entry_sig(ent, cfg, pal, sig, sizeof(sig)))
		return false;
	g_mutex_lock(&w->state_lock);
	prev = g_hash_table_lookup(w->verified_sigs, ent->desktop_id);
	hit = prev != NULL && strcmp(prev, sig) == 0;
	g_mutex_unlock(&w->state_lock);
	return hit;
}

static void record_entry_sig(struct ms_icon_watcher *w,
			     const struct ms_app_icon_entry *ent,
			     const struct ms_config *cfg,
			     const struct ms_palette *pal)
{
	char sig[32];

	if (!ent->compliant || !compute_entry_sig(ent, cfg, pal,
						  sig, sizeof(sig)))
		return;
	g_mutex_lock(&w->state_lock);
	g_hash_table_replace(w->verified_sigs, g_strdup(ent->desktop_id),
			     g_strdup(sig));
	g_mutex_unlock(&w->state_lock);
}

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
		g_mutex_unlock(&w->state_lock);

		if (!force && (!do_apply || ent.applied) &&
		    is_entry_sig_verified(w, &ent, &cfg, &pal)) {
			ent.compliant = true;
			ent.generated = true;
			ent.check_state = MS_ICON_CHK_PASSED_OUT;
			post_watch_event(w, &ent, true, is_prio, 0);
			continue;
		}

		ms_icon_auto_process_entry(&ent, &cfg, &pal, force);
		if (do_apply && ent.compliant && !ent.applied &&
		    ent.check_state != MS_ICON_CHK_PASSED_SRC)
			ms_icon_apply_desktop(&ent);
		record_entry_sig(w, &ent, &cfg, &pal);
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
	w->verified_sigs = g_hash_table_new_full(g_str_hash, g_str_equal,
						 g_free, g_free);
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
		  (cfg->icon_plate == MS_PLATE_MATERIAL &&
		   (w->pal.dark != pal->dark ||
		    memcmp(&w->pal.primary, &pal->primary,
			   sizeof(pal->primary)) != 0));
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
	if (interval_changed)
		g_idle_add(on_reschedule_timer_idle, w);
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
