/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
/*
 * i18n.c - Material Shell 进程内双语界面切换状态管理
 *
 * 设计意图：仅控制 Material Shell 自身窗口与浮层的显示语言，不篡改系统
 * LANG/LC_* 环境变量，避免影响子进程或桌面全局本地化设置。
 * 并发模型：语言枚举通过 GLib 原子整数读写，保证后台探测线程与 GTK 主线程
 * 在任意时刻调用 ms_tr() 均无数据竞争。
 */
#include <glib.h>

#include "i18n.h"

/* 当前生效的界面语言（原子整数，取值限定为 MS_LANG_ZH_CN / MS_LANG_EN） */
static gint g_ui_lang = MS_LANG_ZH_CN;

void ms_i18n_set_lang(enum ms_ui_lang lang)
{
	/* 非法枚举值统一回落到默认简体中文，维持全局状态不变量 */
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
	/* 任一语种传入 NULL 时优雅退回另一语种或空串，防 GTK 解引用崩溃 */
	if (ms_i18n_is_en())
		return en ? en : (zh ? zh : "");
	return zh ? zh : (en ? en : "");
}
