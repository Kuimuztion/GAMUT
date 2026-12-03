/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * default_apps.c - XDG 默认应用探测、mimeapps.list 持久化与 Portal 门户同步
 *
 * 关键机制：
 *   - 覆盖 7 大桌面类别（浏览器/文本编辑器/图像/视频/音频/文档/文件管理器），
 *     通过 GIO 与 ~/.config/mimeapps.list 同步全部关联 MIME 类型。
 *   - 支持用户通过「其他」选取任意可执行文件或外部 .desktop：自动在用户目录生成
 *     合规的 `material-shell-custom-*` 桌面项并安全转义空格与中文路径。
 *   - 切换文件管理器时自动同步 ~/.config/xdg-desktop-portal/niri-portals.conf，
 *     保证全系统文件选择框（GTK/KDE）与用户偏好一致。
 */
#include <ctype.h>
#include <errno.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <glib.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "default_apps.h"

#define MS_CUSTOM_PREFIX	"material-shell-custom-"

/* 各分类用于探测默认应用与候选列表的核心 MIME 列表 */
static const char *const browser_probes[] = {
	"x-scheme-handler/http", "x-scheme-handler/https", "text/html", NULL
};
static const char *const browser_mimes[] = {
	"x-scheme-handler/http", "x-scheme-handler/https",
	"text/html", "application/xhtml+xml",
	"x-scheme-handler/about", "x-scheme-handler/unknown", NULL
};

static const char *const editor_probes[] = {
	"text/plain", "text/markdown", "text/x-csrc", NULL
};
static const char *const editor_mimes[] = {
	"text/plain", "text/markdown", "text/x-log", "text/x-readme",
	"text/x-csrc", "text/x-chdr", "text/x-c++src", "text/x-python",
	"text/x-python3", "application/x-shellscript", "application/json",
	"application/xml", "text/x-ini", "text/x-makefile", "text/csv", NULL
};

static const char *const image_probes[] = {
	"image/png", "image/jpeg", "image/webp", "image/gif",
	"image/bmp", "image/svg+xml", NULL
};
static const char *const image_mimes[] = {
	"image/png", "image/jpeg", "image/webp", "image/gif", "image/bmp",
	"image/tiff", "image/avif", "image/heif", "image/x-icon",
	"image/svg+xml", NULL
};

static const char *const video_probes[] = {
	"video/mp4", "video/x-matroska", "video/webm",
	"video/x-msvideo", "video/quicktime", NULL
};
static const char *const video_mimes[] = {
	"video/mp4", "video/x-matroska", "video/webm", "video/x-msvideo",
	"video/quicktime", "video/mpeg", "video/ogg", "video/x-flv",
	"video/x-ms-wmv", "video/mp2t", "video/3gpp", NULL
};

static const char *const audio_probes[] = {
	"audio/mpeg", "audio/flac", "audio/ogg",
	"audio/x-wav", "audio/mp4", "audio/aac", NULL
};
static const char *const audio_mimes[] = {
	"audio/mpeg", "audio/flac", "audio/ogg", "audio/x-wav", "audio/mp4",
	"audio/aac", "audio/x-m4a", "audio/opus", "audio/x-vorbis+ogg",
	"audio/x-opus+ogg", "audio/webm", "audio/x-ms-wma", "audio/x-ape", NULL
};

static const char *const doc_probes[] = {
	"application/pdf",
	"application/msword",
	"application/vnd.openxmlformats-officedocument"
	".wordprocessingml.document",
	"application/vnd.oasis.opendocument.text",
	"application/rtf",
	"application/epub+zip",
	"application/postscript",
	"image/vnd.djvu",
	NULL
};
static const char *const doc_mimes[] = {
	"application/pdf",
	"application/msword",
	"application/vnd.openxmlformats-officedocument"
	".wordprocessingml.document",
	"application/vnd.oasis.opendocument.text",
	"application/rtf",
	"text/rtf",
	"application/epub+zip",
	"application/postscript",
	"image/vnd.djvu",
	"image/vnd.djvu+multipage",
	"application/oxps",
	"application/vnd.ms-xpsdocument",
	"application/vnd.ms-word.document.macroEnabled.12",
	"application/vnd.wordperfect",
	"application/x-mobipocket-ebook",
	NULL
};

static const char *const fm_probes[] = { "inode/directory", NULL };
static const char *const fm_mimes[] = { "inode/directory", NULL };

/* 单个分类的元数据、默认项探测 MIME 集与切换时全量写入的 MIME 集 */
struct cat_spec {
	struct ms_defapp_meta	meta;
	const char *const	*probes;
	const char *const	*apply_mimes;
};

static const struct cat_spec cat_specs[MS_DEFAPP_COUNT] = {
	[MS_DEFAPP_BROWSER] = {
		.meta = {
			.cat = MS_DEFAPP_BROWSER,
			.key = "browser",
			.title = "默认浏览器",
			.subtitle = "打开 HTTP/HTTPS 网页与链接",
			.micon = "language",
			.fallback_icon = "web-browser",
		},
		.probes = browser_probes,
		.apply_mimes = browser_mimes,
	},
	[MS_DEFAPP_EDITOR] = {
		.meta = {
			.cat = MS_DEFAPP_EDITOR,
			.key = "editor",
			.title = "默认文本编辑器",
			.subtitle = "编辑纯文本、Markdown、脚本与配置文件",
			.micon = "edit",
			.fallback_icon = "accessories-text-editor",
		},
		.probes = editor_probes,
		.apply_mimes = editor_mimes,
	},
	[MS_DEFAPP_IMAGE] = {
		.meta = {
			.cat = MS_DEFAPP_IMAGE,
			.key = "image",
			.title = "默认图像查看器",
			.subtitle = "浏览 PNG、JPG、WebP、GIF、SVG 等图片",
			.micon = "image",
			.fallback_icon = "image-x-generic",
		},
		.probes = image_probes,
		.apply_mimes = image_mimes,
	},
	[MS_DEFAPP_VIDEO] = {
		.meta = {
			.cat = MS_DEFAPP_VIDEO,
			.key = "video",
			.title = "默认视频查看器",
			.subtitle = "播放 MP4、MKV、WebM、AVI 等视频文件",
			.micon = "movie",
			.fallback_icon = "video-x-generic",
		},
		.probes = video_probes,
		.apply_mimes = video_mimes,
	},
	[MS_DEFAPP_AUDIO] = {
		.meta = {
			.cat = MS_DEFAPP_AUDIO,
			.key = "audio",
			.title = "默认音频查看器",
			.subtitle = "播放 MP3、FLAC、OGG、WAV 等音频文件",
			.micon = "music_note",
			.fallback_icon = "audio-x-generic",
		},
		.probes = audio_probes,
		.apply_mimes = audio_mimes,
	},
	[MS_DEFAPP_DOCUMENT] = {
		.meta = {
			.cat = MS_DEFAPP_DOCUMENT,
			.key = "document",
			.title = "默认文档查看器",
			.subtitle = "打开 PDF、Word (.doc/.docx)、"
				    "ODT、EPUB 等文档",
			.micon = "description",
			.fallback_icon = "x-office-document",
		},
		.probes = doc_probes,
		.apply_mimes = doc_mimes,
	},
	[MS_DEFAPP_FILE_MANAGER] = {
		.meta = {
			.cat = MS_DEFAPP_FILE_MANAGER,
			.key = "file-manager",
			.title = "默认文件管理器",
			.subtitle = "浏览本地目录并响应系统文件打开请求",
			.micon = "folder",
			.fallback_icon = "system-file-manager",
		},
		.probes = fm_probes,
		.apply_mimes = fm_mimes,
	},
};

const struct ms_defapp_meta *ms_defapp_meta_get(enum ms_defapp_cat cat)
{
	if (cat < 0 || cat >= MS_DEFAPP_COUNT)
		return NULL;
	return &cat_specs[cat].meta;
}

void ms_defapp_list_init(struct ms_defapp_list *list)
{
	if (!list)
		return;
	memset(list, 0, sizeof(*list));
	list->active_idx = -1;
}

void ms_defapp_list_destroy(struct ms_defapp_list *list)
{
	if (!list)
		return;
	g_free(list->items);
	memset(list, 0, sizeof(*list));
	list->active_idx = -1;
}

static bool cat_valid(enum ms_defapp_cat cat)
{
	return cat >= 0 && cat < MS_DEFAPP_COUNT;
}

static bool has_desktop_cat(GDesktopAppInfo *dinfo, const char *token)
{
	const char *cats;
	size_t tlen;
	const char *p;

	if (!dinfo || !token)
		return false;
	cats = g_desktop_app_info_get_categories(dinfo);
	if (!cats || cats[0] == '\0')
		return false;
	tlen = strlen(token);
	p = cats;
	while (*p) {
		const char *sep = strchr(p, ';');
		size_t len = sep ? (size_t)(sep - p) : strlen(p);

		if (len == tlen && strncmp(p, token, len) == 0)
			return true;
		if (!sep)
			break;
		p = sep + 1;
	}
	return false;
}

static bool app_declares_mime(GAppInfo *info, const char *mime)
{
	const char *const *sup;
	int i;

	if (!info || !mime)
		return false;
	sup = g_app_info_get_supported_types(info);
	if (!sup)
		return false;
	for (i = 0; sup[i]; ++i) {
		if (strcmp(sup[i], mime) == 0)
			return true;
	}
	return false;
}

static bool app_declares_any(GAppInfo *info, const char *const *mimes)
{
	int i;

	for (i = 0; mimes && mimes[i]; ++i) {
		if (app_declares_mime(info, mimes[i]))
			return true;
	}
	return false;
}

static bool is_custom_for_cat(GDesktopAppInfo *dinfo, enum ms_defapp_cat cat)
{
	char *cval;
	bool ok = false;

	if (!dinfo || !g_desktop_app_info_get_boolean(dinfo,
						      "X-MaterialShell-Custom"))
		return false;
	cval = g_desktop_app_info_get_string(dinfo, "X-MaterialShell-Category");
	if (cval && strcmp(cval, cat_specs[cat].meta.key) == 0)
		ok = true;
	g_free(cval);
	return ok;
}

/*
 * matches_category - 按 XDG Categories 与 MimeType 精准归类候选应用
 *
 * 排除常见误匹配：例如浏览器往往也声明支持 text/plain 或 image/png，文本编辑
 * 器/IDE 常声明支持 inode/directory（用于“在编辑器中打开文件夹”），此处显式
 * 过滤交叉类别，避免下拉列表混入不相关程序。
 */
static bool matches_category(GAppInfo *info, enum ms_defapp_cat cat)
{
	GDesktopAppInfo *dinfo;

	if (!G_IS_DESKTOP_APP_INFO(info))
		return false;
	dinfo = G_DESKTOP_APP_INFO(info);
	if (is_custom_for_cat(dinfo, cat))
		return true;

	switch (cat) {
	case MS_DEFAPP_BROWSER:
		return has_desktop_cat(dinfo, "WebBrowser") ||
		       (app_declares_mime(info, "x-scheme-handler/http") &&
			app_declares_mime(info, "x-scheme-handler/https") &&
			app_declares_mime(info, "text/html"));
	case MS_DEFAPP_EDITOR:
		if (has_desktop_cat(dinfo, "WebBrowser") ||
		    has_desktop_cat(dinfo, "Viewer") ||
		    has_desktop_cat(dinfo, "WordProcessor"))
			return false;
		return has_desktop_cat(dinfo, "TextEditor") ||
		       app_declares_any(info, editor_probes);
	case MS_DEFAPP_IMAGE:
		if (has_desktop_cat(dinfo, "WebBrowser"))
			return false;
		return app_declares_any(info, image_probes);
	case MS_DEFAPP_VIDEO:
		if (app_declares_any(info, video_probes))
			return true;
		return has_desktop_cat(dinfo, "Video") &&
		       has_desktop_cat(dinfo, "Player") &&
		       !has_desktop_cat(dinfo, "Recorder");
	case MS_DEFAPP_AUDIO:
		if (app_declares_any(info, audio_probes))
			return true;
		return has_desktop_cat(dinfo, "Audio") &&
		       has_desktop_cat(dinfo, "Player") &&
		       !has_desktop_cat(dinfo, "Mixer") &&
		       !has_desktop_cat(dinfo, "Recorder");
	case MS_DEFAPP_DOCUMENT:
		if (has_desktop_cat(dinfo, "FileManager") ||
		    has_desktop_cat(dinfo, "Archiving") ||
		    has_desktop_cat(dinfo, "Compression") ||
		    has_desktop_cat(dinfo, "Game"))
			return false;
		return app_declares_any(info, doc_probes);
	case MS_DEFAPP_FILE_MANAGER:
		if (has_desktop_cat(dinfo, "FileManager"))
			return true;
		if (!app_declares_mime(info, "inode/directory"))
			return false;
		return !has_desktop_cat(dinfo, "TextEditor") &&
		       !has_desktop_cat(dinfo, "Viewer") &&
		       !has_desktop_cat(dinfo, "Graphics") &&
		       !has_desktop_cat(dinfo, "AudioVideo") &&
		       !has_desktop_cat(dinfo, "Development") &&
		       !has_desktop_cat(dinfo, "IDE") &&
		       !has_desktop_cat(dinfo, "TerminalEmulator") &&
		       !has_desktop_cat(dinfo, "Utility");
	default:
		return false;
	}
}

static char *make_collapse_key(GAppInfo *info)
{
	const char *exe = g_app_info_get_executable(info);
	const char *name = g_app_info_get_name(info);

	if (!exe || !name)
		return NULL;
	return g_strdup_printf("%s\x1f%s", exe, name);
}

static int list_find_id(const struct ms_defapp_list *list, const char *id)
{
	size_t i;

	if (!id)
		return -1;
	for (i = 0; i < list->count; ++i) {
		if (strcmp(list->items[i].desktop_id, id) == 0)
			return (int)i;
	}
	return -1;
}

static void list_append_app(struct ms_defapp_list *list, GAppInfo *info)
{
	const char *id = g_app_info_get_id(info);
	const char *name = g_app_info_get_name(info);
	const char *exe = g_app_info_get_executable(info);
	GIcon *icon;
	struct ms_defapp_entry *e;

	if (!id || id[0] == '\0' || list_find_id(list, id) >= 0)
		return;
	if (list->count >= list->cap) {
		size_t ncap = list->cap ? list->cap * 2 : 16;

		list->items = g_renew(struct ms_defapp_entry,
				      list->items, ncap);
		list->cap = ncap;
	}
	e = &list->items[list->count++];
	memset(e, 0, sizeof(*e));
	snprintf(e->desktop_id, sizeof(e->desktop_id), "%s", id);
	snprintf(e->name, sizeof(e->name), "%s",
		 (name && name[0] != '\0') ? name : id);
	if (exe)
		snprintf(e->exec_path, sizeof(e->exec_path), "%s", exe);
	icon = g_app_info_get_icon(info);
	if (icon) {
		char *istr = g_icon_to_string(icon);

		if (istr) {
			snprintf(e->icon_str, sizeof(e->icon_str), "%s", istr);
			g_free(istr);
		}
	}
	if (G_IS_DESKTOP_APP_INFO(info)) {
		e->is_custom = g_desktop_app_info_get_boolean(
			G_DESKTOP_APP_INFO(info), "X-MaterialShell-Custom");
	}
}

static int cmp_entry_name(const void *a, const void *b)
{
	const struct ms_defapp_entry *ea = a;
	const struct ms_defapp_entry *eb = b;
	int r = g_ascii_strcasecmp(ea->name, eb->name);

	if (r != 0)
		return r;
	return strcmp(ea->desktop_id, eb->desktop_id);
}

static GAppInfo *resolve_visible_alias(GAppInfo *app, GHashTable *vis_map)
{
	char *key;
	GAppInfo *vis;

	if (!app || !vis_map)
		return NULL;
	key = make_collapse_key(app);
	if (!key)
		return NULL;
	vis = g_hash_table_lookup(vis_map, key);
	g_free(key);
	return vis;
}

static GDesktopAppInfo *load_desktop_by_id(const char *desktop_id)
{
	GDesktopAppInfo *dinfo;
	char *user_path;

	if (!desktop_id || desktop_id[0] == '\0')
		return NULL;
	dinfo = g_desktop_app_info_new(desktop_id);
	if (dinfo)
		return dinfo;
	/*
	 * 刚写入 ~/.local/share/applications 的 .desktop 可能尚未触发 GLib
	 * GFileMonitor 目录缓存失效，直接按用户目录路径加载以杜绝竞态。
	 */
	user_path = g_build_filename(g_get_user_data_dir(), "applications",
				     desktop_id, NULL);
	if (g_file_test(user_path, G_FILE_TEST_IS_REGULAR))
		dinfo = g_desktop_app_info_new_from_filename(user_path);
	g_free(user_path);
	return dinfo;
}

static GKeyFile *open_mimeapps_keyfile(void)
{
	char *path = g_build_filename(g_get_user_config_dir(),
				      "mimeapps.list", NULL);
	GKeyFile *kf = g_key_file_new();

	if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
		g_key_file_free(kf);
		kf = NULL;
	}
	g_free(path);
	return kf;
}

static GAppInfo *query_mimeapps_default_kf(GKeyFile *kf, const char *mime)
{
	char *val;
	GDesktopAppInfo *dinfo = NULL;

	if (!kf || !mime)
		return NULL;
	val = g_key_file_get_string(kf, "Default Applications", mime, NULL);
	if (val) {
		char *semi = strchr(val, ';');

		if (semi)
			*semi = '\0';
		g_strstrip(val);
		if (val[0] != '\0')
			dinfo = load_desktop_by_id(val);
		g_free(val);
	}
	return dinfo ? G_APP_INFO(dinfo) : NULL;
}

static GAppInfo *query_current_default_kf(GKeyFile *kf, enum ms_defapp_cat cat)
{
	const char *const *probes = cat_specs[cat].probes;
	int i;

	for (i = 0; probes && probes[i]; ++i) {
		GAppInfo *def = query_mimeapps_default_kf(kf, probes[i]);

		if (def)
			return def;
		def = g_app_info_get_default_for_type(probes[i], FALSE);
		if (def)
			return def;
	}
	return NULL;
}

static GAppInfo *query_current_default(enum ms_defapp_cat cat)
{
	GKeyFile *kf = open_mimeapps_keyfile();
	GAppInfo *def = query_current_default_kf(kf, cat);

	if (kf)
		g_key_file_free(kf);
	return def;
}

static void scan_user_custom_apps_all(struct ms_defapp_list *lists,
				      enum ms_defapp_cat only_cat,
				      bool all_cats)
{
	char *dir = g_build_filename(g_get_user_data_dir(), "applications",
				     NULL);
	GDir *d = g_dir_open(dir, 0, NULL);
	const char *name;

	if (!d) {
		g_free(dir);
		return;
	}
	while ((name = g_dir_read_name(d)) != NULL) {
		char *full;
		GDesktopAppInfo *di;
		int c;

		if (!g_str_has_prefix(name, MS_CUSTOM_PREFIX) ||
		    !g_str_has_suffix(name, ".desktop"))
			continue;
		full = g_build_filename(dir, name, NULL);
		di = g_desktop_app_info_new_from_filename(full);
		g_free(full);
		if (!di)
			continue;
		if (all_cats) {
			for (c = 0; c < MS_DEFAPP_COUNT; ++c) {
				enum ms_defapp_cat cat = (enum ms_defapp_cat)c;

				if (is_custom_for_cat(di, cat))
					list_append_app(&lists[c],
							G_APP_INFO(di));
			}
		} else if (is_custom_for_cat(di, only_cat)) {
			list_append_app(lists, G_APP_INFO(di));
		}
		g_object_unref(di);
	}
	g_dir_close(d);
	g_free(dir);
}

/*
 * build_visible_alias_map - 建立 "可执行路径\x1f应用名" -> 可见桌面项映射
 *
 * 部分应用同时安装主入口与 NoDisplay=true 的 URL/MIME 处理辅助 .desktop；
 * 折叠到同名同可执行文件的可见项，可防止下拉框出现重复条目或丢失主图标。
 */
static GHashTable *build_visible_alias_map(GList *all)
{
	GHashTable *vis_map = g_hash_table_new_full(g_str_hash, g_str_equal,
						    g_free, NULL);
	GList *l;

	for (l = all; l; l = l->next) {
		GAppInfo *a = l->data;
		char *key;

		if (!g_app_info_should_show(a))
			continue;
		key = make_collapse_key(a);
		if (!key)
			continue;
		if (!g_hash_table_contains(vis_map, key))
			g_hash_table_insert(vis_map, key, a);
		else
			g_free(key);
	}
	return vis_map;
}

static void finalize_cat_list(enum ms_defapp_cat cat,
			      struct ms_defapp_list *list,
			      GHashTable *vis_map, GKeyFile *mime_kf)
{
	GAppInfo *def_app = query_current_default_kf(mime_kf, cat);
	char active_id[MS_ICON_ID_MAX];

	active_id[0] = '\0';
	if (def_app) {
		GAppInfo *target = def_app;

		if (!g_app_info_should_show(def_app)) {
			GAppInfo *vis = resolve_visible_alias(def_app, vis_map);

			if (vis)
				target = vis;
		}
		list_append_app(list, target);
		if (g_app_info_get_id(target)) {
			snprintf(active_id, sizeof(active_id), "%s",
				 g_app_info_get_id(target));
		}
		g_object_unref(def_app);
	}
	if (list->count > 1)
		qsort(list->items, list->count, sizeof(list->items[0]),
		      cmp_entry_name);
	if (active_id[0] != '\0')
		list->active_idx = list_find_id(list, active_id);
}

static void collect_app_into_cat(GAppInfo *a, enum ms_defapp_cat cat,
				 GHashTable *vis_map,
				 struct ms_defapp_list *list)
{
	GAppInfo *target = a;

	if (!matches_category(a, cat))
		return;
	if (!g_app_info_should_show(a) &&
	    !(G_IS_DESKTOP_APP_INFO(a) &&
	      is_custom_for_cat(G_DESKTOP_APP_INFO(a), cat))) {
		target = resolve_visible_alias(a, vis_map);
		if (!target)
			return;
	}
	list_append_app(list, target);
}

int ms_defapp_scan(enum ms_defapp_cat cat, struct ms_defapp_list *list)
{
	GList *all;
	GList *l;
	GHashTable *vis_map;
	GKeyFile *mime_kf;

	if (!cat_valid(cat) || !list)
		return -EINVAL;
	ms_defapp_list_destroy(list);
	ms_defapp_list_init(list);

	all = g_app_info_get_all();
	vis_map = build_visible_alias_map(all);
	mime_kf = open_mimeapps_keyfile();
	for (l = all; l; l = l->next)
		collect_app_into_cat(l->data, cat, vis_map, list);
	scan_user_custom_apps_all(list, cat, false);
	finalize_cat_list(cat, list, vis_map, mime_kf);

	if (mime_kf)
		g_key_file_free(mime_kf);
	g_hash_table_unref(vis_map);
	g_list_free_full(all, g_object_unref);
	return 0;
}

int ms_defapp_scan_all(struct ms_defapp_list lists[MS_DEFAPP_COUNT])
{
	GList *all;
	GList *l;
	GHashTable *vis_map;
	GKeyFile *mime_kf;
	int c;

	if (!lists)
		return -EINVAL;
	for (c = 0; c < MS_DEFAPP_COUNT; ++c) {
		ms_defapp_list_destroy(&lists[c]);
		ms_defapp_list_init(&lists[c]);
	}

	all = g_app_info_get_all();
	vis_map = build_visible_alias_map(all);
	mime_kf = open_mimeapps_keyfile();
	for (l = all; l; l = l->next) {
		for (c = 0; c < MS_DEFAPP_COUNT; ++c)
			collect_app_into_cat(l->data, (enum ms_defapp_cat)c,
					     vis_map, &lists[c]);
	}
	scan_user_custom_apps_all(lists, MS_DEFAPP_BROWSER, true);
	for (c = 0; c < MS_DEFAPP_COUNT; ++c)
		finalize_cat_list((enum ms_defapp_cat)c, &lists[c],
				  vis_map, mime_kf);

	if (mime_kf)
		g_key_file_free(mime_kf);
	g_hash_table_unref(vis_map);
	g_list_free_full(all, g_object_unref);
	return 0;
}

static bool str_contains_ci(const char *hay, const char *needle)
{
	char *lh;
	char *ln;
	bool found;

	if (!hay || !needle)
		return false;
	lh = g_ascii_strdown(hay, -1);
	ln = g_ascii_strdown(needle, -1);
	found = strstr(lh, ln) != NULL;
	g_free(lh);
	g_free(ln);
	return found;
}

/*
 * sync_fm_dbus_service - 同步用户级 org.freedesktop.FileManager1 D-Bus 激活项
 *
 * 浏览器点击“在文件夹中显示”时常调用 FileManager1 接口而非直接 xdg-open；
 * 切换 Dolphin/Nautilus 时写入用户级 .service 覆盖，切其他管理器则移除。
 */
static void sync_fm_dbus_service(const char *desktop_id, const char *exe)
{
	char *dir = g_build_filename(g_get_user_data_dir(),
				     "dbus-1", "services", NULL);
	char *path = g_build_filename(dir,
				      "org.freedesktop.FileManager1.service",
				      NULL);
	const char *content = NULL;

	if (str_contains_ci(desktop_id, "dolphin") ||
	    str_contains_ci(exe, "dolphin")) {
		content = "[D-BUS Service]\n"
			  "Name=org.freedesktop.FileManager1\n"
			  "Exec=/usr/bin/dolphin --daemon\n"
			  "SystemdService=plasma-dolphin.service\n";
	} else if (str_contains_ci(desktop_id, "nautilus") ||
		   str_contains_ci(exe, "nautilus")) {
		content = "[D-BUS Service]\n"
			  "Name=org.freedesktop.FileManager1\n"
			  "Exec=/usr/bin/nautilus --gapplication-service\n";
	}

	if (content) {
		if (g_mkdir_with_parents(dir, 0755) == 0)
			g_file_set_contents(path, content, -1, NULL);
	} else if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
		/* 切到其他文件管理器时移除旧覆盖，避免劫持 FileManager1 */
		unlink(path);
	}
	g_free(path);
	g_free(dir);
}

static void sync_fm_portal_conf(bool is_kde)
{
	char *path = g_build_filename(g_get_user_config_dir(),
				      "xdg-desktop-portal",
				      "niri-portals.conf", NULL);
	char *raw = NULL;
	char **lines;
	GString *out;
	const char *fc_key = "org.freedesktop.impl.portal.FileChooser=";
	const char *fc_line = is_kde ?
		"org.freedesktop.impl.portal.FileChooser=kde;gtk;" :
		"org.freedesktop.impl.portal.FileChooser=gtk;kde;";
	bool replaced = false;
	int i;

	if (!g_file_get_contents(path, &raw, NULL, NULL)) {
		g_free(path);
		return;
	}
	lines = g_strsplit(raw, "\n", -1);
	out = g_string_new(NULL);
	for (i = 0; lines[i]; ++i) {
		if (lines[i][0] == '\0' && !lines[i + 1])
			break;
		if (g_str_has_prefix(lines[i], fc_key)) {
			g_string_append(out, fc_line);
			g_string_append_c(out, '\n');
			replaced = true;
		} else {
			g_string_append(out, lines[i]);
			g_string_append_c(out, '\n');
		}
	}
	if (!replaced) {
		g_string_append(out, fc_line);
		g_string_append_c(out, '\n');
	}
	g_file_set_contents(path, out->str, (gssize)out->len, NULL);
	g_string_free(out, TRUE);
	g_strfreev(lines);
	g_free(raw);
	g_free(path);
}

static int apply_app_info(enum ms_defapp_cat cat, GAppInfo *info)
{
	const char *const *mimes = cat_specs[cat].apply_mimes;
	const char *id = g_app_info_get_id(info);
	const char *exe = g_app_info_get_executable(info);
	int i;

	for (i = 0; mimes && mimes[i]; ++i) {
		GError *err = NULL;

		if (!g_app_info_set_as_default_for_type(info, mimes[i], &err)) {
			g_clear_error(&err);
			if (i == 0)
				return -EIO;
		}
	}

	if (cat == MS_DEFAPP_FILE_MANAGER) {
		bool is_kde = str_contains_ci(id, "dolphin") ||
			      str_contains_ci(exe, "dolphin");

		sync_fm_dbus_service(id, exe);
		sync_fm_portal_conf(is_kde);
	}
	return 0;
}

int ms_defapp_set(enum ms_defapp_cat cat, const char *desktop_id)
{
	GDesktopAppInfo *dinfo;
	int ret;

	if (!cat_valid(cat) || !desktop_id || desktop_id[0] == '\0')
		return -EINVAL;
	dinfo = load_desktop_by_id(desktop_id);
	if (!dinfo)
		return -ENOENT;
	ret = apply_app_info(cat, G_APP_INFO(dinfo));
	g_object_unref(dinfo);
	return ret;
}

static bool has_desktop_suffix(const char *path)
{
	char *low = g_ascii_strdown(path, -1);
	bool ok = g_str_has_suffix(low, ".desktop");

	g_free(low);
	return ok;
}

static void sanitize_slug(const char *src, char *dst, size_t cap)
{
	size_t w = 0;
	const char *p;

	for (p = src; p && *p && w + 1 < cap; ++p) {
		unsigned char c = (unsigned char)*p;

		if (isalnum(c))
			dst[w++] = (char)tolower(c);
		else if ((c == '-' || c == '_' || c == '.') &&
			 w > 0 && dst[w - 1] != '-')
			dst[w++] = '-';
	}
	while (w > 0 && dst[w - 1] == '-')
		--w;
	if (w == 0 && cap > 4) {
		snprintf(dst, cap, "app");
		return;
	}
	dst[w] = '\0';
}

static void derive_display_name(const char *path, char *buf, size_t cap)
{
	char *base = g_path_get_basename(path);
	static const char *const exts[] = {
		".AppImage", ".appimage", ".sh", ".bin", ".run", NULL
	};
	int i;

	for (i = 0; exts[i]; ++i) {
		if (g_str_has_suffix(base, exts[i])) {
			size_t nlen = strlen(base) - strlen(exts[i]);

			if (nlen > 0)
				base[nlen] = '\0';
			break;
		}
	}
	snprintf(buf, cap, "%s", base);
	g_free(base);
}

/*
 * escape_desktop_exec_path - 按 freedesktop Desktop Entry 规范转义可执行路径
 *
 * 双引号包裹并转义 `\` `"` `` ` `` `$`，同时将 `%` 翻倍为 `%%` 防止被解析成
 * 字段码，末尾追加 ` %U` 以兼容包含空格或中文字符的自定义程序/AppImage 路径。
 */
static char *escape_desktop_exec_path(const char *path)
{
	GString *s = g_string_new("\"");
	const char *p;

	for (p = path; *p; ++p) {
		if (*p == '\\' || *p == '"' || *p == '`' || *p == '$') {
			g_string_append_c(s, '\\');
			g_string_append_c(s, *p);
		} else if (*p == '%') {
			g_string_append(s, "%%");
		} else {
			g_string_append_c(s, *p);
		}
	}
	g_string_append(s, "\" %U");
	return g_string_free(s, FALSE);
}

static bool is_plain_launcher_for_real(GAppInfo *info, const char *target_real)
{
	const char *cmd = g_app_info_get_commandline(info);
	int argc = 0;
	char **argv = NULL;
	char *prog = NULL;
	char resolved[PATH_MAX];
	bool match = false;
	int i;

	if (!cmd || !g_shell_parse_argv(cmd, &argc, &argv, NULL) || argc < 1)
		return false;
	for (i = 1; i < argc; ++i) {
		if (argv[i][0] != '%')
			/* 含额外固定参数或子命令，不盲目复用已有 .desktop */
			goto out_free;
	}
	prog = g_path_is_absolute(argv[0]) ?
	       g_strdup(argv[0]) : g_find_program_in_path(argv[0]);
	if (prog && realpath(prog, resolved) &&
	    strcmp(resolved, target_real) == 0)
		match = true;
out_free:
	/* 释放命令行分词与程序路径 */
	g_free(prog);
	g_strfreev(argv);
	return match;
}

static char *find_existing_desktop_for_bin(const char *file_path)
{
	char target_real[PATH_MAX];
	GList *all;
	GList *l;
	char *found = NULL;

	if (!realpath(file_path, target_real))
		return NULL;
	all = g_app_info_get_all();
	for (l = all; l; l = l->next) {
		GAppInfo *a = l->data;

		if (!g_app_info_should_show(a) || !g_app_info_get_id(a))
			continue;
		if (is_plain_launcher_for_real(a, target_real)) {
			found = g_strdup(g_app_info_get_id(a));
			break;
		}
	}
	g_list_free_full(all, g_object_unref);
	return found;
}

static int install_desktop_file(enum ms_defapp_cat cat, const char *src_path,
				char *id_out, size_t id_cap)
{
	GDesktopAppInfo *src_info;
	GDesktopAppInfo *existing;
	char *base;
	char src_real[PATH_MAX];
	char ex_real[PATH_MAX];
	char *apps_dir = NULL;
	char *dst_path = NULL;
	char *raw = NULL;
	gsize len = 0;
	int ret = 0;

	src_info = g_desktop_app_info_new_from_filename(src_path);
	if (!src_info)
		return -EINVAL;
	g_object_unref(src_info);

	base = g_path_get_basename(src_path);
	existing = g_desktop_app_info_new(base);
	if (existing) {
		const char *ex_file = g_desktop_app_info_get_filename(existing);

		if (ex_file && realpath(src_path, src_real) &&
		    realpath(ex_file, ex_real) &&
		    strcmp(src_real, ex_real) == 0) {
			snprintf(id_out, id_cap, "%s", base);
			g_object_unref(existing);
			g_free(base);
			return 0;
		}
		g_object_unref(existing);
		snprintf(id_out, id_cap, MS_CUSTOM_PREFIX "%s-%s",
			 cat_specs[cat].meta.key, base);
	} else {
		snprintf(id_out, id_cap, "%s", base);
	}
	g_free(base);

	apps_dir = g_build_filename(g_get_user_data_dir(), "applications",
				    NULL);
	if (g_mkdir_with_parents(apps_dir, 0755) != 0) {
		ret = -EIO;
		/* 创建用户应用目录失败 */
		goto out_free;
	}
	if (!g_file_get_contents(src_path, &raw, &len, NULL)) {
		ret = -EIO;
		/* 读取源 .desktop 失败 */
		goto out_free;
	}
	dst_path = g_build_filename(apps_dir, id_out, NULL);
	if (!g_file_set_contents(dst_path, raw, (gssize)len, NULL))
		ret = -EIO;
out_free:
	/* 清理导入 .desktop 的临时路径与文本缓冲 */
	g_free(raw);
	g_free(dst_path);
	g_free(apps_dir);
	return ret;
}

static int create_custom_desktop(enum ms_defapp_cat cat, const char *file_path,
				 char *id_out, size_t id_cap)
{
	char disp[MS_ICON_NAME_MAX];
	char slug[64];
	char *apps_dir;
	char *dst_path;
	char *exec_val;
	GString *buf;
	const char *const *mimes = cat_specs[cat].apply_mimes;
	int i;
	int ret = 0;

	derive_display_name(file_path, disp, sizeof(disp));
	sanitize_slug(disp, slug, sizeof(slug));
	snprintf(id_out, id_cap, MS_CUSTOM_PREFIX "%s-%s-%08x.desktop",
		 cat_specs[cat].meta.key, slug, g_str_hash(file_path));

	apps_dir = g_build_filename(g_get_user_data_dir(), "applications",
				    NULL);
	if (g_mkdir_with_parents(apps_dir, 0755) != 0) {
		g_free(apps_dir);
		return -EIO;
	}
	dst_path = g_build_filename(apps_dir, id_out, NULL);
	exec_val = escape_desktop_exec_path(file_path);

	buf = g_string_new("[Desktop Entry]\n"
			   "Version=1.0\n"
			   "Type=Application\n");
	g_string_append_printf(buf, "Name=%s\n", disp);
	g_string_append_printf(buf, "Exec=%s\n", exec_val);
	g_string_append_printf(buf, "Icon=%s\n",
			       cat_specs[cat].meta.fallback_icon);
	g_string_append(buf, "MimeType=");
	for (i = 0; mimes && mimes[i]; ++i)
		g_string_append_printf(buf, "%s;", mimes[i]);
	g_string_append(buf, "\nNoDisplay=true\n"
			     "X-MaterialShell-Custom=true\n");
	g_string_append_printf(buf, "X-MaterialShell-Category=%s\n",
			       cat_specs[cat].meta.key);

	if (!g_file_set_contents(dst_path, buf->str, (gssize)buf->len, NULL))
		ret = -EIO;

	g_string_free(buf, TRUE);
	g_free(exec_val);
	g_free(dst_path);
	g_free(apps_dir);
	return ret;
}

/*
 * ms_defapp_set_from_file - 将用户手选的可执行文件或 .desktop 绑定为默认应用
 *
 * 三路分派：
 *   1. 若选中 .desktop：校验有效后复用已有同源项或复制导入到用户 applications；
 *   2. 若选中普通可执行文件且已存在纯启动它的 .desktop：优先复用原桌面项；
 *   3. 否则生成带 NoDisplay=true 与 X-MaterialShell-Custom 标记的专用桌面项。
 */
int ms_defapp_set_from_file(enum ms_defapp_cat cat, const char *file_path,
			    char *out_id, size_t out_cap)
{
	char desk_id[MS_ICON_ID_MAX];
	int ret;

	if (!cat_valid(cat) || !file_path || file_path[0] == '\0')
		return -EINVAL;
	if (!g_file_test(file_path, G_FILE_TEST_IS_REGULAR))
		return -ENOENT;

	if (has_desktop_suffix(file_path)) {
		ret = install_desktop_file(cat, file_path,
					   desk_id, sizeof(desk_id));
	} else if (access(file_path, X_OK) != 0) {
		return -EACCES;
	} else {
		char *existing = find_existing_desktop_for_bin(file_path);

		if (existing) {
			snprintf(desk_id, sizeof(desk_id), "%s", existing);
			g_free(existing);
			ret = 0;
		} else {
			ret = create_custom_desktop(cat, file_path,
						    desk_id, sizeof(desk_id));
		}
	}
	if (ret != 0)
		return ret;

	ret = ms_defapp_set(cat, desk_id);
	if (ret == 0 && out_id && out_cap > 0)
		snprintf(out_id, out_cap, "%s", desk_id);
	return ret;
}

bool ms_defapp_fm_is_kde(void)
{
	GAppInfo *fm = query_current_default(MS_DEFAPP_FILE_MANAGER);
	bool is_kde = false;

	if (!fm)
		return false;
	is_kde = str_contains_ci(g_app_info_get_id(fm), "dolphin") ||
		 str_contains_ci(g_app_info_get_executable(fm), "dolphin") ||
		 str_contains_ci(g_app_info_get_id(fm), "org.kde.");
	g_object_unref(fm);
	return is_kde;
}

int ms_defapp_fm_name(char *buf, size_t cap)
{
	GAppInfo *fm;
	const char *name;

	if (!buf || cap == 0)
		return -EINVAL;
	fm = query_current_default(MS_DEFAPP_FILE_MANAGER);
	if (!fm)
		return -ENOENT;
	name = g_app_info_get_name(fm);
	snprintf(buf, cap, "%s",
		 (name && name[0] != '\0') ? name : "文件管理器");
	g_object_unref(fm);
	return 0;
}
