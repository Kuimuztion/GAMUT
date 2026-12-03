/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 Kuimuztion */
#ifndef MATERIAL_SHELL_I18N_H
#define MATERIAL_SHELL_I18N_H

#include <stdbool.h>

#include "config.h"

/*
 * ms_i18n_set_lang - 设置 Material Shell 当前进程界面语言（不影响系统语言）
 * @lang: 目标界面语言（MS_LANG_ZH_CN 或 MS_LANG_EN）
 *
 * 返回值: 无。
 * 线程安全: 是（使用原子整型存储）。
 */
void ms_i18n_set_lang(enum ms_ui_lang lang);

/*
 * ms_i18n_get_lang - 获取 Material Shell 当前界面语言
 *
 * 返回值: 当前生效的 enum ms_ui_lang。
 * 线程安全: 是。
 */
enum ms_ui_lang ms_i18n_get_lang(void);

/*
 * ms_i18n_is_en - 判断当前界面语言是否为英文
 *
 * 返回值: true 表示英文；false 表示简体中文。
 * 线程安全: 是。
 */
bool ms_i18n_is_en(void);

/*
 * ms_tr - 按当前 Material Shell 界面语言返回简体中文或英文文案
 * @zh: 简体中文字符串，非 NULL
 * @en: 英文字符串，非 NULL
 *
 * 返回值: 对应语言的字符串指针（与入参同生命周期，无需释放）。
 * 线程安全: 是。
 */
const char *ms_tr(const char *zh, const char *en);

/* 供 printf/snprintf 格式化串使用，保留编译器 -Wformat=2 字面量类型检查 */
#define MS_TR(zh, en)	(ms_i18n_is_en() ? (en) : (zh))

#endif /* MATERIAL_SHELL_I18N_H */
