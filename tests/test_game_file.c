// Host tests for src/game_file.c: split APKs put in loose beside their base.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "game_file.h"

void droid_log(const char *fmt, ...) { // (android_shim.c's, on the console)
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const char *d = argv[1];
    char base[256], arm64[256], path[256], split[64], pkg[128];
    long long vc;
    snprintf(base, sizeof base, "%s/com.example.game-24086.apk", d);
    snprintf(arm64, sizeof arm64, "%s/com.example.game-config.arm64_v8a-24086.apk", d);

    // the base: a whole APK
    CHECK(apk_split_info(base, split, sizeof split, pkg, sizeof pkg, &vc) == 0);
    CHECK(!strcmp(pkg, "com.example.game"));
    CHECK(vc == 24086);
    CHECK(split[0] == 0);
    // its arm64 piece: a split
    CHECK(apk_split_info(arm64, split, sizeof split, pkg, sizeof pkg, &vc) == 1);
    CHECK(!strcmp(split, "config.arm64_v8a"));
    CHECK(!strcmp(pkg, "com.example.game"));
    // not an APK
    snprintf(path, sizeof path, "%s/missing.apk", d);
    CHECK(apk_split_info(path, NULL, 0, NULL, 0, NULL) == -1);

    // the pieces beside the base: same package and version only (not 22294, not com.other.app)
    char paths[8][256], names[8][64];
    int n = library_loose_splits(base, paths, names, 8);
    CHECK(n == 2);
    int got_arm64 = 0, got_v7a = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(names[i], "config.arm64_v8a") && !strcmp(paths[i], arm64)) got_arm64 = 1;
        if (!strcmp(names[i], "config.armeabi_v7a")) got_v7a = 1;
        CHECK(!strstr(paths[i], "22294") && !strstr(paths[i], "com.other"));
    }
    CHECK(got_arm64 && got_v7a);
    CHECK(library_loose_splits(base, paths, names, 1) == 1); // max respected

    // the folder's games: the base only; the loose pieces are not games, old/ is not looked in
    static lib_game games[LIB_MAX];
    n = library_scan_in(d, games, LIB_MAX);
    CHECK(n == 1);
    if (n >= 1) CHECK(!strcmp(games[0].id, "com.example.game") && !strcmp(games[0].path, base));
    library_free(games, n);

    if (failures) fprintf(stderr, "%d check(s) failed\n", failures);
    else printf("test_game_file: all checks passed\n");
    return failures != 0;
}
