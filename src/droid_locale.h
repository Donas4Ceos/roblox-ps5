#pragma once
#include <stddef.h>

// The device's language, as every Android answer gives it (Locale, Configuration, the system
// properties, the engines' own locale calls): the console's system language, or the one in
// /data/hydroid/language.txt ("es-419", "pt_BR", "fr": it wins). English (US) until known, and
// when the console's language has no Android name.
void droid_locale_init(void);     // once, at the start (before the game's code asks)
const char *droid_lang(void);     // "es"
const char *droid_country(void);  // "419", "ES", "" (none)
const char *droid_locale_id(void);  // "es_419" (Java's Locale.toString)
const char *droid_locale_tag(void); // "es-419" (BCP 47: toLanguageTag, persist.sys.locale)
const char *droid_roblox_locale(void); // Roblox's own locale names: "es_es", "pt_br", "en_us"

// ---- the pieces, for tests ----------------------------------------------------------------
// The console's language number (SCE_SYSTEM_SERVICE_PARAM_ID_LANG) as an Android tag; NULL unknown
const char *droid_locale_from_ps5(int code);
// A tag ("es-419", "pt_BR", "fr") into language and country: 1, or 0 not one
int droid_locale_parse(const char *tag, char *lang, size_t ln, char *country, size_t cn);
// Sets the locale from a tag (tests; droid_locale_init's work)
void droid_locale_set(const char *tag);
