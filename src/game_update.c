// game_update.c — a game's newest version from a release page, checked, before it starts
// (see game_update.h)
#include "game_update.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "apk_verify.h"
#include "game_file.h"
#include "https.h"

#ifndef APP0
#define APP0 "/app0"
#endif

void droid_log(const char *fmt, ...);

// The signing certificates a package's own files carry (SHA-256 of the certificate): the
// ones trusted when update.txt names none. Roblox: its v2/v3 certificate and the rotated one of
// its v3.1 block (seen on 2.749.1427, versionCode 24086, and on 22294).
static const struct { const char *pkg, *sha256; } known_certs[] = {
    { "com.roblox.client", "44932ea35a17a267372d71b54d1a0cb3da0dca5113e94406ae2fe18090ba1477" },
    { "com.roblox.client", "2bebd189e8d3106401347056c93d045b61e20e22d0c3cbed85474aeb00a3d12a" },
};

static int hex32(const char *s, unsigned char out[32]) {
    for (int i = 0; i < 32; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1]) || sscanf(s + 2 * i, "%2x", &v) != 1)
            return 0;
        out[i] = (unsigned char)v;
    }
    return !isxdigit((unsigned char)s[64]);
}

static int ends_with(const char *s, const char *end) {
    size_t a = strlen(s), b = strlen(end);
    return a >= b && strcasecmp(s + a - b, end) == 0;
}

int update_want_x86;

int update_split_wanted(const char *name) {
    const char *c = strstr(name, "config.");
    if (!c) return 0;
    c += 7;
    char part[32];
    size_t n = strcspn(c, ".-_");
    // arm64_v8a / x86_64 (X86Native on PS5) / armeabi_v7a have an underscore in them
    if (!strncmp(c, "arm64_v8a", 9)) return 1;
    if (!strncmp(c, "x86_64", 6)) return update_want_x86; // (only for X86Native: 56 MB more)
    if (!strncmp(c, "armeabi", 7) || !strncmp(c, "x86", 3)) return 0;
    if (n == 0 || n >= sizeof(part)) return 0;
    memcpy(part, c, n);
    part[n] = 0;
    return ends_with(part, "dpi") || !strcmp(part, "en");
}

// "key": "value" after p (the next one): its value into out
static const char *json_str(const char *p, const char *key, char *out, size_t n) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *k = strstr(p, pat);
    if (!k) return NULL;
    k += strlen(pat);
    while (*k == ' ' || *k == ':' || *k == '\t' || *k == '\n' || *k == '\r') k++;
    if (*k != '"') return NULL;
    k++;
    size_t at = 0;
    while (*k && *k != '"' && at + 1 < n) out[at++] = *k++;
    out[at] = 0;
    return *k == '"' ? k + 1 : NULL;
}

int update_parse_release(const char *json, update_release *r) {
    memset(r, 0, sizeof(*r));
    char tag[64];
    if (!json || !json_str(json, "tag_name", tag, sizeof(tag))) return -1;
    char *end;
    r->version = strtoll(tag, &end, 10);
    if (r->version <= 0 || *end) return -1;
    char url[512], base_url[512] = "", base_name[128] = "";
    r->n = 1;
    for (const char *p = json; (p = json_str(p, "browser_download_url", url, sizeof(url)));) {
        const char *slash = strrchr(url, '/');
        const char *name = slash ? slash + 1 : url;
        if (strncmp(url, "https://", 8) || !ends_with(name, ".apk") || strlen(name) >= sizeof(r->name[0])) continue;
        if (strstr(name, "config.")) {
            if (!update_split_wanted(name) || r->n >= UPDATE_FILES) continue;
            snprintf(r->url[r->n], sizeof(r->url[0]), "%s", url);
            snprintf(r->name[r->n], sizeof(r->name[0]), "%s", name);
            r->n++;
        } else if (!base_url[0]) {
            snprintf(base_url, sizeof(base_url), "%s", url);
            snprintf(base_name, sizeof(base_name), "%s", name);
        }
    }
    if (!base_url[0]) return -1;
    snprintf(r->url[0], sizeof(r->url[0]), "%s", base_url);
    snprintf(r->name[0], sizeof(r->name[0]), "%s", base_name);
    return 0;
}

int update_parse_config(const char *text, char *repo, size_t repo_n, unsigned char certs[][32], int max) {
    repo[0] = 0;
    int n = 0, off = 0;
    for (const char *line = text; line && *line;) {
        const char *next = strchr(line, '\n');
        char l[256];
        size_t len = next ? (size_t)(next - line) : strlen(line);
        if (len >= sizeof(l)) len = sizeof(l) - 1;
        memcpy(l, line, len);
        l[len] = 0;
        l[strcspn(l, "\r#")] = 0;
        char word[16], value[200];
        if (sscanf(l, "%15s", word) == 1 && !strcmp(word, "off")) off = 1;
        if (sscanf(l, "%15s %199s", word, value) == 2) {
            if (!strcmp(word, "github") && strchr(value, '/') && !strchr(value, '?') && !strstr(value, ".."))
                snprintf(repo, repo_n, "%s", value);
            else if (!strcmp(word, "cert") && n < max && strlen(value) == 64 && hex32(value, certs[n]))
                n++;
        }
        line = next ? next + 1 : NULL;
    }
    return off ? -2 : repo[0] ? n : -1;
}

// ---- the download ---------------------------------------------------------------------------

typedef struct {
    FILE *f;
    long long got, total;
    int last_pct;
    const char *what;
    void (*show)(const char *);
} dl;

static int dl_head(void *ctx, int status, long long length) {
    dl *d = ctx;
    if (status == 200 && d->got > 0) { // asked for the rest, the whole file came: start over
        if (ftruncate(fileno(d->f), 0) != 0 || fseek(d->f, 0, SEEK_SET) != 0) return 0;
        d->got = 0;
    }
    if (length >= 0) d->total = d->got + length;
    return status == 200 || status == 206;
}
volatile long long update_got, update_total; // the file downloading now (the start screen's bar)
volatile int update_file_at, update_file_n;   // which of how many (1-based; 0: not downloading)
static int dl_sink(void *ctx, const void *data, size_t len) {
    dl *d = ctx;
    if (fwrite(data, 1, len, d->f) != len) return 0;
    d->got += (long long)len;
    update_got = d->got;
    update_total = d->total;
    if (d->total > 0 && d->show) {
        const int pct = (int)(d->got * 100 / d->total);
        if (pct / 5 != d->last_pct / 5) {
            char t[200];
            snprintf(t, sizeof(t), "Downloading %s: %d%%", d->what, pct);
            d->show(t);
        }
        d->last_pct = pct;
    }
    return 1;
}

// url into path (a .part beside it first: a cut download goes on from where it was)
static int download(const char *url, const char *path, const char *what, void (*show)(const char *)) {
    char part[600];
    snprintf(part, sizeof(part), "%s.part", path);
    for (int attempt = 0; attempt < 3; attempt++) {
        dl d = { fopen(part, "ab"), 0, -1, -1, what, show };
        if (!d.f) return -1;
        fseek(d.f, 0, SEEK_END);
        d.got = ftell(d.f);
        https_req r = { .method = "GET", .url = url, .headers = "User-Agent: Hydroid\r\nAccept: */*\r\n",
                        .from = d.got, .sink = dl_sink, .sink_ctx = &d, .head = dl_head };
        https_resp out;
        const int answered = https_request(&r, &out);
        const int status = out.status;
        https_resp_free(&out);
        fclose(d.f);
        if (answered && status == 416) { // the whole file was already there
            rename(part, path);
            return 0;
        }
        if (answered && (status == 200 || status == 206) && (d.total < 0 || d.got == d.total)) {
            return rename(part, path) == 0 ? 0 : -1;
        }
        droid_log("update: %s: status %d, %lld of %lld bytes (attempt %d)", what, status, d.got, d.total, attempt + 1);
        if (!answered && attempt == 0) continue;
        if (answered && status != 200 && status != 206) return -1;
    }
    return -1;
}

// the files of pkg in folder: its game files (base / bundle) and its loose splits
static int files_of(const char *folder, const char *pkg, char paths[][300], int max) {
    DIR *d = opendir(folder);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.') continue;
        if (!ends_with(e->d_name, ".apk") && !ends_with(e->d_name, ".xapk") && !ends_with(e->d_name, ".apks") &&
            !ends_with(e->d_name, ".apkm"))
            continue;
        char path[300], p[128];
        snprintf(path, sizeof(path), "%s/%s", folder, e->d_name);
        int mine;
        if (ends_with(e->d_name, ".apk")) mine = apk_split_info(path, NULL, 0, p, sizeof(p), NULL) >= 0 && !strcmp(p, pkg);
        else mine = library_package(path, p, sizeof(p)) && !strcmp(p, pkg); // a bundle: its base's
        if (mine) snprintf(paths[n++], sizeof(paths[0]), "%s", path);
    }
    closedir(d);
    return n;
}

// 1 if folder already has a loose config.x86_64 split APK for pkg
static int has_x86_split(const char *folder, const char *pkg) {
    char paths[32][300];
    const int n = files_of(folder, pkg, paths, 32);
    for (int i = 0; i < n; i++) {
        char split[64];
        if (ends_with(paths[i], ".apk") &&
            apk_split_info(paths[i], split, sizeof(split), NULL, 0, NULL) == 1 &&
            !strcmp(split, "config.x86_64"))
            return 1;
    }
    return 0;
}

// the newest version of pkg in folder (0: none)
static long long installed_version(const char *folder, const char *pkg) {
    char paths[32][300];
    const int n = files_of(folder, pkg, paths, 32);
    long long best = 0;
    for (int i = 0; i < n; i++) {
        long long vc = 0;
        char split[64];
        if (ends_with(paths[i], ".apk")) {
            if (apk_split_info(paths[i], split, sizeof(split), NULL, 0, &vc) != 0) continue; // a split: not a version
        } else {
            vc = library_version_code(paths[i]);
        }
        if (vc > best) best = vc;
    }
    return best;
}

const char *update_default_config = APP0 "/update.txt";

// update.txt's text: the console's own (it outlives the app's updates), else the app's
static int load_config(const char *config, char *text, size_t n) {
    FILE *cf = fopen(config, "r");
    if (!cf) cf = fopen(update_default_config, "r");
    if (!cf) return 0;
    const size_t tn = fread(text, 1, n - 1, cf);
    fclose(cf);
    text[tn] = 0;
    return 1;
}

int update_state(const char *config, char *repo, size_t repo_n) {
    char text[4096];
    unsigned char certs[8][32];
    repo[0] = 0;
    if (!load_config(config, text, sizeof(text))) return -1;
    const int n = update_parse_config(text, repo, repo_n, certs, 8);
    return n == -2 ? 0 : n < 0 ? -1 : 1;
}

int update_set(const char *config, int on, const char *repo) {
    char text[4096] = "", cur[200], out[4600];
    unsigned char certs[8][32];
    load_config(config, text, sizeof(text));
    for (char *o = text; (o = strstr(o, "off"));) { // (its "off" line set aside: the rest kept)
        const int line_start = o == text || o[-1] == '\n', line_end = !o[3] || o[3] == '\n' || o[3] == '\r';
        if (line_start && line_end) o[0] = '#';
        o += 3;
    }
    const int nc = update_parse_config(text, cur, sizeof(cur), certs, 8);
    if (repo && *repo) {
        char probe[300];
        unsigned char c[1][32];
        snprintf(probe, sizeof(probe), "github %s\n", repo);
        if (update_parse_config(probe, cur, sizeof(cur), c, 1) < 0) return -1; // not owner/repo
    }
    int at = snprintf(out, sizeof(out), "# Hydroid: where the game's new versions come from (see game_update.h)\n");
    if (cur[0]) at += snprintf(out + at, sizeof(out) - (size_t)at, "github %s\n", cur);
    for (int i = 0; i < (nc > 0 ? nc : 0) && at < (int)sizeof(out) - 80; i++) {
        char hex[65];
        apk_cert_hex(certs[i], hex);
        at += snprintf(out + at, sizeof(out) - (size_t)at, "cert %s\n", hex);
    }
    if (!on) snprintf(out + at, sizeof(out) - (size_t)at, "off\n");
    FILE *f = fopen(config, "w");
    if (!f) return -1;
    const int ok = fputs(out, f) >= 0;
    return fclose(f) == 0 && ok ? 0 : -1;
}

int game_update_check(const char *pkg, const char *games_dir, const char *config, void (*show)(const char *)) {
    char text[4096];
    if (!load_config(config, text, sizeof(text))) return 0; // not asked for
    return game_update_from(pkg, games_dir, text, config, show);
}

int game_update_from(const char *pkg, const char *games_dir, const char *text, const char *config, void (*show)(const char *)) {
    char repo[200];
    unsigned char trusted[8 + sizeof(known_certs) / sizeof(known_certs[0])][32];
    int nt = update_parse_config(text, repo, sizeof(repo), trusted, 8);
    if (nt == -2) {
        droid_log("update: turned off (update.txt says off)");
        return 0;
    }
    if (nt < 0) {
        droid_log("update: %s names no source (a line: github <owner>/<repo>)", config);
        return -1;
    }
    if (nt == 0)
        for (size_t i = 0; i < sizeof(known_certs) / sizeof(known_certs[0]); i++)
            if (!strcmp(known_certs[i].pkg, pkg) && hex32(known_certs[i].sha256, trusted[nt])) nt++;
    if (nt == 0) {
        droid_log("update: no certificate to trust for %s (a line: cert <sha256>): not updated", pkg);
        return -1;
    }

    // the latest release
    char url[400];
    snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases/latest", repo);
    https_req q = { .method = "GET", .url = url,
                    .headers = "User-Agent: Hydroid\r\nAccept: application/vnd.github+json\r\n" };
    https_resp a;
    if (!https_request(&q, &a) || a.status != 200 || !a.body) {
        droid_log("update: %s: no answer (status %d): the game as it is", repo, a.status);
        https_resp_free(&a);
        return -1;
    }
    update_release rel;
    const int parsed = update_parse_release(a.body, &rel);
    https_resp_free(&a);
    if (parsed != 0) {
        droid_log("update: %s's latest release has no version tag or no base APK", repo);
        return -1;
    }
    const long long have = installed_version(games_dir, pkg);
    int rel_has_x86 = 0;
    for (int i = 1; i < rel.n; i++)
        if (strstr(rel.name[i], "config.x86_64")) rel_has_x86 = 1;
    const int need_x86 = update_want_x86 && rel_has_x86 && !has_x86_split(games_dir, pkg);
    droid_log("update: %s: release %lld, here %lld (%d file(s)%s)", repo, rel.version, have, rel.n,
              need_x86 ? ", need x86_64" : "");
    if (rel.version < have || (rel.version == have && !need_x86)) return 0;

    // the files, into <games>/.update/, each checked
    char work[300], path[UPDATE_FILES][420];
    mkdir(games_dir, 0777);
    snprintf(work, sizeof(work), "%s/.update", games_dir);
    mkdir(work, 0777);
    for (int i = 0; i < rel.n; i++) {
        snprintf(path[i], sizeof(path[0]), "%s/%s", work, rel.name[i]);
        char what[200];
        snprintf(what, sizeof(what), "the new version (%d of %d)", i + 1, rel.n);
        update_file_at = i + 1;
        update_file_n = rel.n;
        update_got = 0;
        update_total = -1;
        const int dl_rc = download(rel.url[i], path[i], what, show);
        update_file_at = 0;
        if (dl_rc != 0) {
            droid_log("update: %s didn't download: the game as it is", rel.name[i]);
            return -1;
        }
        uint8_t sha[32];
        char why[160], hex[65], split[64], p[128];
        long long vc = 0;
        int ok = apk_verify(path[i], sha, why, sizeof(why)) == 0, trusted_cert = 0;
        if (ok) {
            apk_cert_hex(sha, hex);
            for (int k = 0; k < nt; k++) trusted_cert |= !memcmp(sha, trusted[k], 32);
            if (!trusted_cert) snprintf(why, sizeof(why), "signed by a certificate not trusted (%s)", hex);
        }
        const int is_split = ok ? apk_split_info(path[i], split, sizeof(split), p, sizeof(p), &vc) : -1;
        if (ok && trusted_cert && (strcmp(p, pkg) || vc != rel.version || is_split != (i > 0)))
            snprintf(why, sizeof(why), "it is %s %lld%s, not what the release says", p, vc, is_split ? " (a split)" : ""),
                trusted_cert = 0;
        if (!ok || !trusted_cert) {
            droid_log("update: %s refused: %s", rel.name[i], why);
            unlink(path[i]);
            return -1;
        }
        droid_log("update: %s: signature ok (%s)", rel.name[i], hex);
    }

    // the old version to old/ (the one there before deleted), the new one in
    char old_dir[300], olds[32][300], gone[32][300];
    snprintf(old_dir, sizeof(old_dir), "%s/old", games_dir);
    mkdir(old_dir, 0777);
    const int ng = files_of(old_dir, pkg, gone, 32);
    for (int i = 0; i < ng; i++) unlink(gone[i]);
    const int no = files_of(games_dir, pkg, olds, 32);
    for (int i = 0; i < no; i++) {
        char to[620];
        const char *b = strrchr(olds[i], '/');
        snprintf(to, sizeof(to), "%s%s", old_dir, b);
        if (rename(olds[i], to) != 0) droid_log("update: %s not moved to old/ (errno %d)", olds[i], errno);
    }
    for (int i = 0; i < rel.n; i++) {
        char to[420];
        snprintf(to, sizeof(to), "%s/%s", games_dir, rel.name[i]);
        if (rename(path[i], to) != 0) {
            droid_log("update: %s not put in (errno %d): the old version back", rel.name[i], errno);
            for (int k = 0; k < i; k++) { // (the new ones already in: out again, the old ones back)
                char in[420];
                snprintf(in, sizeof(in), "%s/%s", games_dir, rel.name[k]);
                unlink(in);
            }
            for (int k = 0; k < no; k++) {
                char from[620];
                const char *b = strrchr(olds[k], '/');
                snprintf(from, sizeof(from), "%s%s", old_dir, b);
                rename(from, olds[k]);
            }
            return -1;
        }
    }
    rmdir(work);
    droid_log("update: version %lld in (%d file(s)); %d old file(s) in old/", rel.version, rel.n, no);
    return 1;
}

// ---- only when the game stopped working ----------------------------------------------------

const char *update_default_source = "Roblox-DeployHistory-Updates/android-runner";

int update_request(const char *marker, const char *why) {
    FILE *f = fopen(marker, "w");
    if (!f) return -1;
    fputs(why && *why ? why : "manual", f);
    fputc('\n', f);
    return fclose(f) == 0 ? 0 : -1;
}
int update_requested(const char *marker) {
    struct stat st;
    return stat(marker, &st) == 0;
}

// "UpgradeAction" for this version, as Roblox's own app asks before it starts (its
// UpgradeCheckHelper): 1 Required / Recommended, 0 None, -1 not known (no answer)
static int upgrade_action(const char *version_name) {
    char url[300];
    snprintf(url, sizeof(url), "https://clientsettings.roblox.com/v1/mobile-client-version?appVersion=AppAndroidV%s", version_name);
    https_req q = { .method = "GET", .url = url, .headers = "User-Agent: Hydroid\r\nAccept: application/json\r\n" };
    https_resp a;
    memset(&a, 0, sizeof(a));
    int r = -1;
    if (https_request(&q, &a) && a.status == 200 && a.body) {
        char act[32];
        if (json_str(a.body, "UpgradeAction", act, sizeof(act))) {
            r = strcmp(act, "None") != 0;
            droid_log("update: Roblox says UpgradeAction %s for %s", act, version_name);
        }
    }
    https_resp_free(&a);
    return r;
}

int game_update_when_needed(const char *pkg, const char *games_dir, const char *config, const char *marker,
                            void (*show)(const char *)) {
    char why[600] = "";
    FILE *mf = fopen(marker, "r");
    if (!mf) return 0; // the game works: nothing asked, no network
    const size_t wn = fread(why, 1, sizeof(why) - 1, mf);
    fclose(mf);
    why[wn] = 0;
    droid_log("update: asked (%s)", why);
    // the console's update.txt: "off" turns this off too, "github <owner/repo>" another source
    char text[4096] = "", repo[200];
    unsigned char certs[8][32];
    FILE *cf = fopen(config, "r");
    if (cf) {
        const size_t tn = fread(text, 1, sizeof(text) - 1, cf);
        fclose(cf);
        text[tn] = 0;
    }
    const int nc = update_parse_config(text, repo, sizeof(repo), certs, 8);
    if (nc == -2) {
        droid_log("update: turned off (%s says off)", config);
        return 0;
    }
    if (nc < 0) { // no source of its own: the built-in one (Google Play's files, each checked by Roblox's certificate)
        const size_t tl = strlen(text);
        snprintf(text + tl, sizeof(text) - tl, "\ngithub %s\n", update_default_source);
    }
    // Seen in the game's log (android_shim.c: "auto <its version>"): Roblox's server is asked too, so a
    // line misread never brings 150 MB. Asked from the menu ("manual"): as asked.
    char ver[64];
    if (sscanf(why, "auto %63s", ver) == 1) {
        const int act = upgrade_action(ver);
        if (act == 0) {
            droid_log("update: Roblox says %s needs no update: not updated", ver);
            unlink(marker);
            return 0;
        }
        if (act < 0) {
            droid_log("update: Roblox's server didn't answer: next time");
            return -1;
        }
    }
    if (show) show("Roblox needs an update: downloading it (the game stays as it is if anything fails)");
    const int r = game_update_from(pkg, games_dir, text, config, show);
    if (r >= 0) unlink(marker); // in, or already the newest there is
    return r;
}
