/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Process-local localization for user-facing notification text.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum max_notify_language {
  MAX_NOTIFY_LANG_ZH_HANS = 0,
  MAX_NOTIFY_LANG_EN = 1,
  MAX_NOTIFY_LANG_AR = 2,
  MAX_NOTIFY_LANG_ZH_HANT = 3,
  MAX_NOTIFY_LANG_JA = 4,
  MAX_NOTIFY_LANG_FR = 5,
  MAX_NOTIFY_LANG_DE = 6,
  MAX_NOTIFY_LANG_KO = 7,
  MAX_NOTIFY_LANG_ES = 8,
  MAX_NOTIFY_LANG_PT_BR = 9,
  MAX_NOTIFY_LANG_IT = 10,
  MAX_NOTIFY_LANG_RU = 11,
  MAX_NOTIFY_LANG_PL = 12,
  MAX_NOTIFY_LANG_TH = 13,
  MAX_NOTIFY_LANG_NL = 14,
  MAX_NOTIFY_LANG_FI = 15,
  MAX_NOTIFY_LANG_SV = 16,
  MAX_NOTIFY_LANG_DA = 17,
  MAX_NOTIFY_LANG_NO = 18,
  MAX_NOTIFY_LANG_TR = 19,
  MAX_NOTIFY_LANG_CS = 20,
  MAX_NOTIFY_LANG_HU = 21,
  MAX_NOTIFY_LANG_EL = 22,
  MAX_NOTIFY_LANG_RO = 23,
  MAX_NOTIFY_LANG_VI = 24,
  MAX_NOTIFY_LANG_ID = 25,
  MAX_NOTIFY_LANG_UK = 26,
  MAX_NOTIFY_LANG_PT_PT = 27,
} max_notify_language_t;

/** Select the resolved language used by plain and rich notifications. */
void max_notify_set_language(max_notify_language_t language);

/** Return the currently selected notification language. */
max_notify_language_t max_notify_get_language(void);

/**
 * Resolve the shared toolbox language setting.
 * ui_language: 0=system, 1=zh-Hans, 2=en, 3=ar, 4=zh-Hant, 5=ja, 6=fr,
 * 7=de, 8=ko, 9=es, 10=pt-BR, 11=it, 12=ru, 13=pl, 14=th, 15=nl, 16=fi,
 * 17=sv, 18=da, 19=no, 20=tr, 21=cs, 22=hu, 23=el, 24=ro, 25=vi, 26=id,
 * 27=uk, 28=pt-PT.
 * system_language is the value returned for SCE_SYSTEM_SERVICE_PARAM_ID_LANG
 * (0=Japanese, 2/22=French, 3/20=Spanish, 4=German, 5=Italian, 6=Dutch,
 * 7=pt-PT, 8=Russian, 9=Korean, 10=zh-Hant, 11=zh-Hans, 12=Finnish,
 * 13=Swedish, 14=Danish, 15=Norwegian, 16=Polish, 17=pt-BR, 19=Turkish,
 * 21=Arabic, 23=Czech, 24=Hungarian, 25=Greek, 26=Romanian, 27=Thai,
 * 28=Vietnamese, 29=Indonesian, 30=Ukrainian; anything else follows English).
 */
max_notify_language_t max_notify_resolve_language(int ui_language,
                                                       int system_language);

/** Select a language from the shared setting and PS5 system language. */
void max_notify_apply_ui_language(int ui_language, int system_language);

/** Translate a stable notification key; unknown keys are returned unchanged. */
const char *max_notify_tr(const char *key);

#ifdef __cplusplus
}
#endif
