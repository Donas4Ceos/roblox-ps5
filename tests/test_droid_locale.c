// Host tests for src/droid_locale.c: the console's language numbers, tags, Roblox's names.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "droid_locale.h"

void droid_log(const char *fmt, ...) { (void)fmt; }

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

int main(void) {
    // the default until known: English (US), as before
    CHECK(!strcmp(droid_locale_id(), "en_US") && !strcmp(droid_locale_tag(), "en-US") && !strcmp(droid_roblox_locale(), "en_us"));
    // the console's numbers
    CHECK(!strcmp(droid_locale_from_ps5(20), "es-419")); // Spanish (Latin America)
    CHECK(!strcmp(droid_locale_from_ps5(3), "es-ES"));
    CHECK(!strcmp(droid_locale_from_ps5(17), "pt-BR"));
    CHECK(!strcmp(droid_locale_from_ps5(1), "en-US"));
    CHECK(droid_locale_from_ps5(-1) == NULL && droid_locale_from_ps5(99) == NULL);
    // tags
    char l[8], c[8];
    CHECK(droid_locale_parse("es-419", l, sizeof l, c, sizeof c) && !strcmp(l, "es") && !strcmp(c, "419"));
    CHECK(droid_locale_parse("pt_br", l, sizeof l, c, sizeof c) && !strcmp(l, "pt") && !strcmp(c, "BR"));
    CHECK(droid_locale_parse("FR", l, sizeof l, c, sizeof c) && !strcmp(l, "fr") && !c[0]);
    CHECK(droid_locale_parse("es-419\n", l, sizeof l, c, sizeof c));
    CHECK(!droid_locale_parse("", l, sizeof l, c, sizeof c));
    CHECK(!droid_locale_parse("e", l, sizeof l, c, sizeof c));
    CHECK(!droid_locale_parse("es-4x9", l, sizeof l, c, sizeof c));
    CHECK(!droid_locale_parse("spanish", l, sizeof l, c, sizeof c));
    // Spanish (Latin America): Java's names, and Roblox's one Spanish
    droid_locale_set("es-419");
    CHECK(!strcmp(droid_lang(), "es") && !strcmp(droid_country(), "419"));
    CHECK(!strcmp(droid_locale_id(), "es_419") && !strcmp(droid_locale_tag(), "es-419"));
    CHECK(!strcmp(droid_roblox_locale(), "es_es"));
    droid_locale_set("pt-BR");
    CHECK(!strcmp(droid_roblox_locale(), "pt_br"));
    droid_locale_set("pt-PT"); // Roblox has one Portuguese
    CHECK(!strcmp(droid_roblox_locale(), "pt_br"));
    droid_locale_set("fi-FI"); // a language Roblox lacks: English
    CHECK(!strcmp(droid_roblox_locale(), "en_us") && !strcmp(droid_locale_id(), "fi_FI"));
    droid_locale_set("nonsense!"); // not a tag: unchanged
    CHECK(!strcmp(droid_locale_id(), "fi_FI"));
    if (failures) fprintf(stderr, "%d check(s) failed\n", failures);
    else printf("test_droid_locale: all checks passed\n");
    return failures != 0;
}
