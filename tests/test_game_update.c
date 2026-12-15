// Host tests for src/game_update.c: the release's JSON, update.txt, and a whole update against a
// fake HTTPS (files from a folder) - a good release goes in, a badly signed one is refused.
//   test_game_update <fixtures folder> <trusted cert sha256>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "game_file.h"
#include "game_update.h"
#include "https.h"

void droid_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
int mbedtls_hardware_poll(void *d, unsigned char *o, size_t l, size_t *ol) { (void)d; (void)o; *ol = l; return 0; }

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

// ---- a fake https_request: "https://api.github.com/repos/<repo>/releases/latest" answers
// serve/<latest file>, "https://example.test/<path>" answers serve/<path>; anything else, no network
static char serve[400], latest_file[64] = "latest.json";
static int requests;
static const char *upgrade_json; // Roblox's mobile-client-version answer (NULL: no network)
static char last_repo_url[300];
int https_request(const https_req *r, https_resp *out) {
    memset(out, 0, sizeof(*out));
    out->total = -1;
    requests++;
    char path[600];
    if (strstr(r->url, "https://clientsettings.roblox.com/v1/mobile-client-version?appVersion=AppAndroidV") == r->url) {
        if (!upgrade_json) return 0;
        out->status = 200;
        out->body = strdup(upgrade_json);
        out->len = strlen(upgrade_json);
        return 1;
    }
    if (strstr(r->url, "https://api.github.com/repos/") == r->url) snprintf(last_repo_url, sizeof last_repo_url, "%s", r->url);
    if (strstr(r->url, "https://api.github.com/repos/") == r->url) snprintf(path, sizeof path, "%s/%s", serve, latest_file);
    else if (strstr(r->url, "https://example.test/") == r->url) snprintf(path, sizeof path, "%s/%s", serve, r->url + 21);
    else return 0;
    FILE *f = fopen(path, "rb");
    if (!f) { out->status = 404; return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, r->from, SEEK_SET);
    long left = n - (long)r->from;
    char *buf = malloc((size_t)left + 1);
    left = (long)fread(buf, 1, (size_t)left, f);
    fclose(f);
    out->status = r->from ? 206 : 200;
    if (r->sink) {
        if (r->head && !r->head(r->sink_ctx, out->status, left)) { free(buf); return 1; }
        for (long at = 0; at < left; at += 4096) r->sink(r->sink_ctx, buf + at, (size_t)(left - at < 4096 ? left - at : 4096));
        free(buf);
    } else {
        buf[left] = 0;
        out->body = buf;
        out->len = (size_t)left;
    }
    return 1;
}
void https_resp_free(https_resp *out) { free(out->body); out->body = NULL; }

static int exists(const char *dir, const char *name) {
    char p[700];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return stat(p, &st) == 0;
}
static void shown(const char *t) { (void)t; }

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *dir = argv[1], *cert = argv[2];
    snprintf(serve, sizeof serve, "%s/serve", dir);
    char games[400], old[420], cfg[420];
    snprintf(games, sizeof games, "%s/games", dir);
    snprintf(old, sizeof old, "%s/old", games);
    snprintf(cfg, sizeof cfg, "%s/update.txt", dir);

    // the pieces (the x86_64 split only for X86Native)
    CHECK(!update_split_wanted("com.roblox.client-config.x86_64-24086.apk"));
    update_want_x86 = 1;
    CHECK(update_split_wanted("com.roblox.client-config.arm64_v8a-24086.apk"));
    CHECK(update_split_wanted("split_config.xxhdpi.apk"));
    CHECK(update_split_wanted("config.en.apk"));
    CHECK(!update_split_wanted("com.roblox.client-config.armeabi_v7a-24086.apk"));
    CHECK(!update_split_wanted("com.roblox.client-config.x86-24086.apk"));
    CHECK(update_split_wanted("com.roblox.client-config.x86_64-24086.apk"));
    CHECK(!update_split_wanted("config.fr.apk"));
    update_release rel;
    const char *roblox = "{\"tag_name\":\"24086\",\"name\":\"2.749.1427 (24086)\",\"assets\":["
        "{\"name\":\"com.roblox.client-24086.apk\",\"browser_download_url\":\"https://github.com/R/a/releases/download/24086/com.roblox.client-24086.apk\"},"
        "{\"name\":\"com.roblox.client-config.arm64_v8a-24086.apk\",\"browser_download_url\":\"https://github.com/R/a/releases/download/24086/com.roblox.client-config.arm64_v8a-24086.apk\"},"
        "{\"name\":\"com.roblox.client-config.armeabi_v7a-24086.apk\",\"browser_download_url\":\"https://github.com/R/a/releases/download/24086/com.roblox.client-config.armeabi_v7a-24086.apk\"},"
        "{\"name\":\"com.roblox.client-config.x86_64-24086.apk\",\"browser_download_url\":\"https://github.com/R/a/releases/download/24086/com.roblox.client-config.x86_64-24086.apk\"},"
        "{\"name\":\"manifest.json\",\"browser_download_url\":\"https://github.com/R/a/releases/download/24086/manifest.json\"}]}";
    CHECK(update_parse_release(roblox, &rel) == 0);
    CHECK(rel.version == 24086 && rel.n == 3);
    CHECK(!strcmp(rel.name[0], "com.roblox.client-24086.apk"));
    CHECK(!strcmp(rel.name[1], "com.roblox.client-config.arm64_v8a-24086.apk"));
    CHECK(!strcmp(rel.name[2], "com.roblox.client-config.x86_64-24086.apk"));
    CHECK(update_parse_release("{\"tag_name\":\"v2.1\"}", &rel) == -1);  // not a versionCode
    CHECK(update_parse_release("{\"tag_name\":\"5\",\"assets\":[]}", &rel) == -1); // no base
    unsigned char certs[4][32];
    char repo[100];
    CHECK(update_parse_config("# hi\ngithub a/b\ncert 0011223344556677889900112233445566778899001122334455667788990011\n", repo,
                              sizeof repo, certs, 4) == 1);
    CHECK(!strcmp(repo, "a/b") && certs[0][0] == 0x00 && certs[0][1] == 0x11 && certs[0][31] == 0x11);
    CHECK(update_parse_config("cert zz\n", repo, sizeof repo, certs, 4) == -1); // no source
    CHECK(update_parse_config("github ../x\n", repo, sizeof repo, certs, 4) == -1);

    // no update.txt: nothing asked, nothing fetched
    CHECK(game_update_check("com.example.game", games, cfg, shown) == 0);
    CHECK(requests == 0);

    FILE *f = fopen(cfg, "w");
    fprintf(f, "github example/releases\n");
    fclose(f);
    // no certificate trusted for this package: refused before any download
    CHECK(game_update_check("com.example.game", games, cfg, shown) == -1);
    CHECK(requests == 0);

    f = fopen(cfg, "w");
    fprintf(f, "github example/releases\ncert %s\n", cert);
    fclose(f);
    // a release whose base someone else signed: refused, the game as it was
    snprintf(latest_file, sizeof latest_file, "latest-evil.json");
    CHECK(game_update_check("com.example.game", games, cfg, shown) == -1);
    CHECK(exists(games, "com.example.game-100.apk"));
    CHECK(!exists(games, "com.example.game-200.apk"));

    // the good release: in (including x86_64 split for X86Native), the old version to old/
    snprintf(latest_file, sizeof latest_file, "latest.json");
    CHECK(game_update_check("com.example.game", games, cfg, shown) == 1);
    CHECK(exists(games, "com.example.game-200.apk"));
    CHECK(exists(games, "com.example.game-config.arm64_v8a-200.apk"));
    CHECK(exists(games, "com.example.game-config.x86_64-200.apk"));
    CHECK(!exists(games, "com.example.game-100.apk"));
    CHECK(exists(old, "com.example.game-100.apk"));
    // and the base takes its splits as before (game_file.c)
    char base[600], paths[4][256], names[4][64];
    snprintf(base, sizeof base, "%s/com.example.game-200.apk", games);
    CHECK(library_loose_splits(base, paths, names, 4) == 2);

    // the same release again: nothing to do
    CHECK(game_update_check("com.example.game", games, cfg, shown) == 0);

    // the Quick menu's switch: off (the source and the certificate kept), on again
    CHECK(update_state(cfg, repo, sizeof repo) == 1 && !strcmp(repo, "example/releases"));
    CHECK(update_set(cfg, 0, NULL) == 0);
    CHECK(update_state(cfg, repo, sizeof repo) == 0 && !strcmp(repo, "example/releases"));
    const int before = requests;
    CHECK(game_update_check("com.example.game", games, cfg, shown) == 0 && requests == before); // off: not asked
    CHECK(update_set(cfg, 1, "other/repo") == 0);
    CHECK(update_state(cfg, repo, sizeof repo) == 1 && !strcmp(repo, "other/repo"));
    {
        char text[2048] = "";
        FILE *t = fopen(cfg, "r");
        text[fread(text, 1, sizeof text - 1, t)] = 0;
        fclose(t);
        CHECK(strstr(text, cert) != NULL); // the trusted certificate still there
    }
    CHECK(update_set(cfg, 1, "not a repo") == -1);

    // no console file: the app's own (a release of the app brings its source)
    char app_cfg[420];
    snprintf(app_cfg, sizeof app_cfg, "%s/app-update.txt", dir);
    f = fopen(app_cfg, "w");
    fprintf(f, "github app/default\n");
    fclose(f);
    update_default_config = app_cfg;
    char none[420];
    snprintf(none, sizeof none, "%s/none.txt", dir);
    CHECK(update_state(none, repo, sizeof repo) == 1 && !strcmp(repo, "app/default"));
    update_default_config = "/nonexistent/update.txt";
    CHECK(update_state(none, repo, sizeof repo) == -1);

    // ---- only when the game stopped working (game_update_when_needed) ----
    char marker[420];
    snprintf(marker, sizeof marker, "%s/update-needed.txt", dir);
    unlink(marker);
    int at = requests;
    // no request: nothing asked, no network
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == 0 && requests == at);
    CHECK(!update_requested(marker));
    // seen in the log, but Roblox's server says this version is fine: no download, the request dropped
    CHECK(update_request(marker, "auto 2.748.1527\nDisconnected due to unsupported version") == 0 && update_requested(marker));
    upgrade_json = "{\"activeVersion\":\"x\",\"data\":{\"UpgradeAction\":\"None\"}}";
    at = requests;
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == 0 && requests == at + 1);
    CHECK(!update_requested(marker));
    // the server didn't answer: nothing downloaded, asked again next time
    update_request(marker, "auto 2.748.1527");
    upgrade_json = NULL;
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == -1 && update_requested(marker));
    // Required: the release is looked at (200 is already here: nothing to do) and the request dropped
    upgrade_json = "{\"data\":{\"UpgradeAction\":\"Required\"}}";
    at = requests;
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == 0 && requests == at + 2);
    CHECK(!update_requested(marker));
    // update.txt without a source: the built-in one (its certificate lines still trusted)
    f = fopen(cfg, "w");
    fprintf(f, "cert %s\n", cert);
    fclose(f);
    update_request(marker, "manual");
    at = requests;
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == 0 && requests == at + 1); // (manual: no server check)
    CHECK(strstr(last_repo_url, update_default_source) != NULL);
    CHECK(!update_requested(marker));
    // ARM64-only install at version 200 (missing config.x86_64) upgrades when update_want_x86=1
    char x86_apk[512];
    snprintf(x86_apk, sizeof x86_apk, "%s/com.example.game-config.x86_64-200.apk", games);
    CHECK(unlink(x86_apk) == 0);
    CHECK(!exists(games, "com.example.game-config.x86_64-200.apk"));
    update_request(marker, "x86native-migrate");
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == 1);
    CHECK(exists(games, "com.example.game-config.x86_64-200.apk"));
    CHECK(!update_requested(marker));
    // fresh install when games_dir does not exist yet: auto-created by game_update_from
    char fresh_games[420];
    snprintf(fresh_games, sizeof fresh_games, "%s/fresh-games", dir);
    update_request(marker, "x86native-migrate");
    CHECK(game_update_when_needed("com.example.game", fresh_games, cfg, marker, shown) == 1);
    CHECK(exists(fresh_games, "com.example.game-200.apk"));
    CHECK(exists(fresh_games, "com.example.game-config.x86_64-200.apk"));
    CHECK(!update_requested(marker));
    // update.txt says off: not even looked at, the request kept
    f = fopen(cfg, "w");
    fprintf(f, "off\n");
    fclose(f);
    update_request(marker, "manual");
    at = requests;
    CHECK(game_update_when_needed("com.example.game", games, cfg, marker, shown) == 0 && requests == at && update_requested(marker));
    unlink(marker);

    if (failures) fprintf(stderr, "%d check(s) failed\n", failures);
    else printf("test_game_update: all checks passed\n");
    return failures != 0;
}
