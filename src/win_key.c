/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "win_key.h"

#define DEV_INPUT_DIR		"/dev/input"
#define RESCAN_DEBOUNCE_MS	500U
#define EV_BITS_BYTES(max_bit)	(((max_bit) / 8U) + 1U)

struct evdev_slot {
	struct ms_winkey_mon	*mon;
	char			path[64];
	int			fd;
	guint			src_id;
};

struct ms_winkey_mon {
	struct ms_winkey_fsm	fsm;
	GPtrArray		*slots;
	GFileMonitor		*dir_mon;
	guint			rescan_id;
	void			(*cb)(void *);
	void			*user_data;
	bool			stopping;
};

void ms_winkey_fsm_init(struct ms_winkey_fsm *fsm)
{
	if (!fsm)
		return;
	memset(fsm, 0, sizeof(*fsm));
}

static uint8_t meta_bit_for_code(uint16_t code)
{
	if (code == KEY_LEFTMETA)
		return 1U << 0;
	if (code == KEY_RIGHTMETA)
		return 1U << 1;
	return 0;
}

static bool is_wheel_rel_code(uint16_t code)
{
	if (code == REL_WHEEL || code == REL_HWHEEL)
		return true;
#ifdef REL_WHEEL_HI_RES
	if (code == REL_WHEEL_HI_RES)
		return true;
#endif
#ifdef REL_HWHEEL_HI_RES
	if (code == REL_HWHEEL_HI_RES)
		return true;
#endif
	return false;
}

static bool handle_meta_key(struct ms_winkey_fsm *fsm, uint8_t bit,
			    int32_t value, int64_t now_us)
{
	if (value == 1) {
		if (fsm->other_keys_down > 0 && fsm->last_other_us > 0 &&
		    now_us - fsm->last_other_us > MS_WINKEY_STALE_OTHER_US)
			fsm->other_keys_down = 0;
		if (fsm->meta_mask == 0) {
			fsm->press_us = now_us;
			fsm->dirty = fsm->other_keys_down > 0;
		}
		fsm->meta_mask |= bit;
		return false;
	}
	if (value == 2) {
		if (fsm->meta_mask != 0 && fsm->press_us > 0 &&
		    now_us - fsm->press_us > MS_WINKEY_TAP_MAX_US)
			fsm->dirty = true;
		return false;
	}
	if (value == 0) {
		bool was_down = (fsm->meta_mask & bit) != 0;
		bool fire = false;

		fsm->meta_mask &= (uint8_t)(~bit);
		if (was_down && fsm->meta_mask == 0) {
			int64_t held = now_us - fsm->press_us;
			bool cool = fsm->last_fire_us == 0 ||
				    (now_us - fsm->last_fire_us) >=
				    MS_WINKEY_DEBOUNCE_US;

			if (!fsm->dirty && fsm->press_us > 0 &&
			    held >= 0 && held <= MS_WINKEY_TAP_MAX_US &&
			    cool) {
				fire = true;
				fsm->last_fire_us = now_us;
			}
			fsm->dirty = false;
			fsm->press_us = 0;
		}
		return fire;
	}
	return false;
}

bool ms_winkey_fsm_feed(struct ms_winkey_fsm *fsm, uint16_t type,
			uint16_t code, int32_t value, int64_t now_us)
{
	uint8_t mbit;

	if (!fsm)
		return false;

	if (type == EV_KEY) {
		mbit = meta_bit_for_code(code);
		if (mbit != 0)
			return handle_meta_key(fsm, mbit, value, now_us);
		if (value == 1) {
			++fsm->other_keys_down;
			fsm->last_other_us = now_us;
			if (fsm->meta_mask != 0)
				fsm->dirty = true;
		} else if (value == 0 && fsm->other_keys_down > 0) {
			--fsm->other_keys_down;
		}
		return false;
	}

	if (type == EV_REL && value != 0 && is_wheel_rel_code(code)) {
		if (fsm->meta_mask != 0)
			fsm->dirty = true;
	}
	return false;
}

static bool test_ev_bit(const unsigned char *bits, size_t len, unsigned int bit)
{
	size_t idx = bit / 8U;

	if (!bits || idx >= len)
		return false;
	return (bits[idx] & (1U << (bit % 8U))) != 0;
}

static bool fd_is_relevant_input(int fd)
{
	unsigned char ev_bits[EV_BITS_BYTES(EV_MAX)];
	unsigned char key_bits[EV_BITS_BYTES(KEY_MAX)];
	unsigned char rel_bits[EV_BITS_BYTES(REL_MAX)];

	memset(ev_bits, 0, sizeof(ev_bits));
	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
		return false;

	if (test_ev_bit(ev_bits, sizeof(ev_bits), EV_KEY)) {
		memset(key_bits, 0, sizeof(key_bits));
		if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)),
			  key_bits) >= 0) {
			if (test_ev_bit(key_bits, sizeof(key_bits),
					KEY_LEFTMETA) ||
			    test_ev_bit(key_bits, sizeof(key_bits),
					KEY_RIGHTMETA) ||
			    test_ev_bit(key_bits, sizeof(key_bits), KEY_A) ||
			    test_ev_bit(key_bits, sizeof(key_bits), BTN_LEFT))
				return true;
		}
	}

	if (test_ev_bit(ev_bits, sizeof(ev_bits), EV_REL)) {
		memset(rel_bits, 0, sizeof(rel_bits));
		if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)),
			  rel_bits) >= 0) {
			if (test_ev_bit(rel_bits, sizeof(rel_bits),
					REL_WHEEL) ||
			    test_ev_bit(rel_bits, sizeof(rel_bits),
					REL_HWHEEL))
				return true;
		}
	}
	return false;
}

static void free_slot(gpointer data)
{
	struct evdev_slot *slot = data;

	if (!slot)
		return;
	if (slot->src_id) {
		g_source_remove(slot->src_id);
		slot->src_id = 0;
	}
	if (slot->fd >= 0) {
		close(slot->fd);
		slot->fd = -1;
	}
	g_free(slot);
}

static gboolean on_evdev_readable(gint fd, GIOCondition cond, gpointer data)
{
	struct evdev_slot *slot = data;
	struct ms_winkey_mon *mon = slot->mon;
	struct input_event evs[32];
	bool fired = false;

	if (mon->stopping)
		return G_SOURCE_REMOVE;
	if (cond & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
		slot->src_id = 0;
		g_ptr_array_remove_fast(mon->slots, slot);
		return G_SOURCE_REMOVE;
	}

	for (;;) {
		ssize_t n = read(fd, evs, sizeof(evs));
		size_t cnt;
		size_t i;
		int64_t now_us;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			slot->src_id = 0;
			g_ptr_array_remove_fast(mon->slots, slot);
			return G_SOURCE_REMOVE;
		}
		if (n == 0)
			break;
		cnt = (size_t)n / sizeof(evs[0]);
		now_us = g_get_monotonic_time();
		for (i = 0; i < cnt; ++i) {
			if (ms_winkey_fsm_feed(&mon->fsm, evs[i].type,
					       evs[i].code, evs[i].value,
					       now_us))
				fired = true;
		}
	}

	if (fired && mon->cb && !mon->stopping)
		mon->cb(mon->user_data);
	return G_SOURCE_CONTINUE;
}

static bool has_slot_path(const struct ms_winkey_mon *mon, const char *path)
{
	guint i;

	for (i = 0; i < mon->slots->len; ++i) {
		const struct evdev_slot *s = g_ptr_array_index(mon->slots, i);

		if (strcmp(s->path, path) == 0)
			return true;
	}
	return false;
}

static void scan_input_devices(struct ms_winkey_mon *mon)
{
	GDir *d;
	const char *name;

	if (!mon || mon->stopping)
		return;
	d = g_dir_open(DEV_INPUT_DIR, 0, NULL);
	if (!d)
		return;
	while ((name = g_dir_read_name(d)) != NULL) {
		char path[64];
		int fd;
		struct evdev_slot *slot;

		if (!g_str_has_prefix(name, "event"))
			continue;
		if (snprintf(path, sizeof(path), "%s/%s",
			     DEV_INPUT_DIR, name) >= (int)sizeof(path))
			continue;
		if (has_slot_path(mon, path))
			continue;
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!fd_is_relevant_input(fd)) {
			close(fd);
			continue;
		}
		slot = g_new0(struct evdev_slot, 1);
		slot->mon = mon;
		snprintf(slot->path, sizeof(slot->path), "%s", path);
		slot->fd = fd;
		slot->src_id = g_unix_fd_add(fd,
					     G_IO_IN | G_IO_ERR | G_IO_HUP,
					     on_evdev_readable, slot);
		g_ptr_array_add(mon->slots, slot);
	}
	g_dir_close(d);
}

static gboolean on_rescan_timeout(gpointer data)
{
	struct ms_winkey_mon *mon = data;

	mon->rescan_id = 0;
	scan_input_devices(mon);
	return G_SOURCE_REMOVE;
}

static void on_input_dir_changed(GFileMonitor *fmon, GFile *file, GFile *other,
				 GFileMonitorEvent ev, gpointer data)
{
	struct ms_winkey_mon *mon = data;

	(void)fmon;
	(void)file;
	(void)other;
	if (!mon || mon->stopping)
		return;
	if (ev != G_FILE_MONITOR_EVENT_CREATED &&
	    ev != G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED)
		return;
	if (mon->rescan_id)
		g_source_remove(mon->rescan_id);
	mon->rescan_id = g_timeout_add(RESCAN_DEBOUNCE_MS,
				       on_rescan_timeout, mon);
}

struct ms_winkey_mon *ms_winkey_mon_start(void (*cb)(void *), void *user_data)
{
	struct ms_winkey_mon *mon;
	GFile *dir;

	if (!cb)
		return NULL;
	mon = g_new0(struct ms_winkey_mon, 1);
	ms_winkey_fsm_init(&mon->fsm);
	mon->slots = g_ptr_array_new_with_free_func(free_slot);
	mon->cb = cb;
	mon->user_data = user_data;

	scan_input_devices(mon);

	dir = g_file_new_for_path(DEV_INPUT_DIR);
	mon->dir_mon = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE,
						NULL, NULL);
	g_object_unref(dir);
	if (mon->dir_mon) {
		g_signal_connect(mon->dir_mon, "changed",
				 G_CALLBACK(on_input_dir_changed), mon);
	}
	return mon;
}

void ms_winkey_mon_stop(struct ms_winkey_mon *mon)
{
	if (!mon)
		return;
	mon->stopping = true;
	if (mon->rescan_id) {
		g_source_remove(mon->rescan_id);
		mon->rescan_id = 0;
	}
	if (mon->dir_mon) {
		g_file_monitor_cancel(mon->dir_mon);
		g_clear_object(&mon->dir_mon);
	}
	g_clear_pointer(&mon->slots, g_ptr_array_unref);
	g_free(mon);
}
