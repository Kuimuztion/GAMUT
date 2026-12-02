/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#include <glib.h>

#include "i18n.h"

static gint g_ui_lang = MS_LANG_ZH_CN;

void ms_i18n_set_lang(enum ms_ui_lang lang)
{
	gint v = (lang == MS_LANG_EN) ? MS_LANG_EN : MS_LANG_ZH_CN;

	g_atomic_int_set(&g_ui_lang, v);
}

enum ms_ui_lang ms_i18n_get_lang(void)
{
	gint v = g_atomic_int_get(&g_ui_lang);

	return (v == MS_LANG_EN) ? MS_LANG_EN : MS_LANG_ZH_CN;
}

bool ms_i18n_is_en(void)
{
	return ms_i18n_get_lang() == MS_LANG_EN;
}

const char *ms_tr(const char *zh, const char *en)
{
	if (ms_i18n_is_en())
		return en ? en : (zh ? zh : "");
	return zh ? zh : (en ? en : "");
}
