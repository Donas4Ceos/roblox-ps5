// droid_locale.c — the device's language (droid_locale.h)
#include "droid_locale.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

void droid_log(const char *fmt, ...);

static char lang[8] = "en", country[8] = "US", id[20] = "en_US", tag[20] = "en-US", rbx[20] = "en_us";

const char *droid_lang(void) { return lang; }
const char *droid_country(void) { return country; }
const char *droid_locale_id(void) { return id; }
const char *droid_locale_tag(void) { return tag; }
const char *droid_roblox_locale(void) { return rbx; }

// The PS4 / PS5 system language numbers (SCE_SYSTEM_SERVICE_PARAM_ID_LANG)
const char *droid_locale_from_ps5(int code) {
    static const char *const tags[] = {
        "ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR", "zh-TW",
        "zh-CN", "fi-FI", "sv-SE", "da-DK", "nb-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR", "es-419", "ar-AE",
        "fr-CA", "cs-CZ", "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID", "uk-UA",
    };
    return code >= 0 && code < (int)(sizeof(tags) / sizeof(tags[0])) ? tags[code] : NULL;
}

int droid_locale_parse(const char *t, char *l, size_t ln, char *c, size_t cn) {
    if (!t || ln < 4 || cn < 4) return 0;
    size_t n = 0;
    while (isalpha((unsigned char)t[n]) && n < 3) n++;
    if (n < 2 || n > 3 || (t[n] && t[n] != '-' && t[n] != '_' && !isspace((unsigned char)t[n]))) return 0;
    for (size_t i = 0; i < n; i++) l[i] = (char)tolower((unsigned char)t[i]);
    l[n] = 0;
    c[0] = 0;
    if (t[n] == '-' || t[n] == '_') {
        const char *r = t + n + 1;
        size_t k = 0;
        while (isalnum((unsigned char)r[k]) && k < 3) k++;
        const int region = (k == 2 && isalpha((unsigned char)r[0]) && isalpha((unsigned char)r[1])) ||
                           (k == 3 && isdigit((unsigned char)r[0]) && isdigit((unsigned char)r[1]) && isdigit((unsigned char)r[2]));
        if (!region || isalnum((unsigned char)r[k])) return 0;
        for (size_t i = 0; i < k; i++) c[i] = (char)toupper((unsigned char)r[i]);
        c[k] = 0;
    }
    return 1;
}

// Roblox's locale names (its languages: lower case, language_country; one Spanish, es_es; one
// Portuguese, pt_br; a language it lacks: English)
static void roblox_name(void) {
    static const char *const known[] = { "en_us", "es_es", "fr_fr", "de_de", "pt_br", "it_it", "ja_jp", "ko_kr",
                                         "zh_cn", "zh_tw", "ru_ru", "tr_tr", "th_th", "id_id", "vi_vn", "pl_pl",
                                         "ar_001" };
    char want[20];
    snprintf(want, sizeof(want), "%s_%s", lang, country);
    for (char *p = want; *p; p++) *p = (char)tolower((unsigned char)*p);
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (!strcmp(known[i], want)) {
            snprintf(rbx, sizeof(rbx), "%s", known[i]);
            return;
        }
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) // the language alone (es_419 -> es_es)
        if (!strncmp(known[i], lang, strlen(lang)) && known[i][strlen(lang)] == '_') {
            snprintf(rbx, sizeof(rbx), "%s", known[i]);
            return;
        }
    snprintf(rbx, sizeof(rbx), "en_us");
}

void droid_locale_set(const char *t) {
    char l[8], c[8];
    if (!droid_locale_parse(t, l, sizeof(l), c, sizeof(c))) return;
    snprintf(lang, sizeof(lang), "%s", l);
    snprintf(country, sizeof(country), "%s", c);
    snprintf(id, sizeof(id), "%s%s%s", l, c[0] ? "_" : "", c);
    snprintf(tag, sizeof(tag), "%s%s%s", l, c[0] ? "-" : "", c);
    roblox_name();
}

#ifndef DROID_PC
int sceSystemServiceParamGetInt(int param_id, int *value);
int droid_import_missing(const char *name); // app_main.c
#endif

void droid_locale_init(void) {
    char line[64] = "";
    const char *from = "the default";
    FILE *f = fopen("/data/hydroid/language.txt", "r");
    if (f) {
        if (fgets(line, sizeof(line), f)) line[strcspn(line, "\r\n")] = 0;
        fclose(f);
    }
    char l[8], c[8];
    if (line[0] && droid_locale_parse(line, l, sizeof(l), c, sizeof(c))) {
        droid_locale_set(line);
        from = "/data/hydroid/language.txt";
    } else {
#ifndef DROID_PC
        int code = -1;
        if (!droid_import_missing("sceSystemServiceParamGetInt") && sceSystemServiceParamGetInt(1, &code) == 0) {
            const char *t = droid_locale_from_ps5(code);
            if (t) droid_locale_set(t), from = "the console's language";
            droid_log("locale: the console's language is %d (%s)", code, t ? t : "no Android name: English");
        }
#endif
    }
    droid_log("locale: %s (%s), Roblox %s - from %s", tag, id, rbx, from);
}
