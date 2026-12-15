// game_settings.c — the running game's folder and settings (game_settings.h).

#include "game_settings.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <strings.h>
#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <fcntl.h>

#include "android_shim.h"

void droid_log(const char *fmt, ...);

game_settings settings = { RENDERER_AUTO, 0, 1, 1, 0, 0, 0, 0 };
#ifdef DROID_PC
#define CORES_DEFAULT 0 // the PC: 20 CPUs, Mesa's threads out of reach (42 fps placed, 48 not)
#else
#define CORES_DEFAULT 1
#endif
static const game_settings defaults = { RENDERER_AUTO, 0, 1, 1, 0, 0, 0, 0, CORES_DEFAULT, 1, 1, 0, VIEW_AUTO };
int droid_game_w = 1920, droid_game_h = 1080;
char game_dir[256] = APP0 "/data";

const char *game_path(char *out, size_t n, const char *rel) {
    snprintf(out, n, "%s/%s", game_dir, rel);
    return out;
}

// The game's keymap to read: its folder's touchmap.txt (made in the Keymap Editor), else the one
// a game app ships (/app0/touchmap.txt: the same 1920x1080 game points on every TV).
FILE *touchmap_open_read(void) {
    char path[300];
    FILE *f = fopen(game_path(path, sizeof(path), "touchmap.txt"), "r");
    if (!f) f = fopen(APP0 "/touchmap.txt", "r");
    return f;
}

// What the game itself writes (its files, cache, prefs, downloads) lives in game_data_dir: the
// title's download data (/download0/games/<game>) when it has room, else the game's folder.
// File work there costs ~0.02 ms; in /app0 or /data ~8 ms a created file, ~15 ms a folder
// moved (FsBench) - Unity's cache made Vector's menus freeze for seconds. Our own files (the
// unpacked APK, settings, tools) stay in the game's folder.
char game_data_dir[300] = APP0 "/data";
const char *data_path(char *out, size_t n, const char *rel) {
    snprintf(out, n, "%s/%s", game_data_dir, rel);
    return out;
}

static int exists(const char *rel) {
    char p[512];
    struct stat st;
    return stat(game_path(p, sizeof(p), rel), &st) == 0;
}

static void make_dirs(const char *dir) {
    char p[256];
    snprintf(p, sizeof(p), "%s", dir);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        mkdir(p, 0777);
        *s = '/';
    }
    mkdir(p, 0777);
}

static const struct { const char *key; int *value; } keys[] = {
    { "renderer", &settings.renderer },     { "refresh_hz", &settings.refresh_hz },
    { "fps_counter", &settings.fps_counter }, { "cursor", &settings.cursor },
    { "unity_fps30", &settings.unity_fps30 }, { "hide_astc", &settings.hide_astc },
    { "debug_log", &settings.debug_log }, { "offline", &settings.offline },
    { "cores", &settings.cores },
    { "bigfiles", &settings.bigfiles },
    { "writers", &settings.writers },
    { "atomics", &settings.exact_atomics },
    { "motion", &settings.motion },
    { "view", &settings.view },
    { "cpus", &settings.cpus },
    { "resolution", &settings.resolution },
    { "audio_out", &settings.audio_out },
};

void game_settings_set(const char *key, int value) {
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (!strcmp(key, keys[i].key)) *keys[i].value = value;
    char p[512], tmp[520], line[160];
    game_path(p, sizeof(p), "settings.txt");
    snprintf(tmp, sizeof(tmp), "%s.new", p);
    FILE *in = fopen(p, "r"), *out = fopen(tmp, "w");
    if (!out) {
        if (in) fclose(in);
        return;
    }
    const size_t kl = strlen(key);
    while (in && fgets(line, sizeof(line), in))
        if (!(strncmp(line, key, kl) == 0 && line[kl] == '=')) fputs(line, out);
    fprintf(out, "%s=%d\n", key, value);
    fclose(out);
    if (in) fclose(in);
    rename(tmp, p);
    droid_log("game: settings.txt %s=%d saved", key, value);
}

void game_settings_load(const char *dir) {
    snprintf(game_dir, sizeof(game_dir), "%s", dir);
    make_dirs(game_dir);
    settings = defaults; // not the last game's
    app_settings_load(); // the FPS cap & co., for every game
    // the old switch files, then settings.txt over them
    if (exists("vulkan")) settings.renderer = RENDERER_VULKAN;
    if (exists("hz120")) settings.refresh_hz = 120;
    if (exists("fps30")) settings.unity_fps30 = 1;
    if (exists("noastc")) settings.hide_astc = 1;
    if (exists("debug-log")) settings.debug_log = 1;
    char p[512];
    FILE *f = fopen(game_path(p, sizeof(p), "settings.txt"), "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            char key[64];
            int v;
            if (sscanf(line, "%63[^=]=%d", key, &v) != 2) continue;
            for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
                if (!strcmp(key, keys[i].key)) *keys[i].value = v;
        }
        fclose(f);
    }
    if (settings.refresh_hz != 60 && settings.refresh_hz != 120) settings.refresh_hz = 0; // auto
    droid_log("game: folder %s, renderer %s, screen %s, fps counter %d, cursor %d", game_dir,
              settings.renderer == RENDERER_VULKAN ? "Vulkan" : settings.renderer == RENDERER_GLES ? "GLES"
              : settings.renderer == RENDERER_ANGLE ? "ANGLE" : "auto",
              settings.refresh_hz == 120 ? "120 Hz" : settings.refresh_hz == 60 ? "60 Hz" : "auto (60 Hz)",
              settings.fps_counter, settings.cursor);
    if (settings.offline) droid_log("game: offline mode (no internet for the game)");
    if (settings.audio_out == AUDIO_OUT_PAD || settings.audio_out == AUDIO_OUT_BOTH)
        droid_log("game: audio output %s", settings.audio_out == AUDIO_OUT_PAD ? "the controller's speaker" : "the TV and the controller");
}

int game_settings_save(void) {
    char p[512];
    FILE *f = fopen(game_path(p, sizeof(p), "settings.txt"), "w");
    if (!f) return -1;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) fprintf(f, "%s=%d\n", keys[i].key, *keys[i].value);
    fclose(f);
    return 0;
}

// ---- the app's settings (all games) ----------------------------------------------------

app_settings_t app_settings = { 1, 1, 1, 0, 1, 0, 0 };
#define APP_SETTINGS APP0 "/data/app_settings.txt"

void app_settings_load(void) {
    app_settings = (app_settings_t){ 1, 1, 1, 0, 1, 0, 0 };
    FILE *f = fopen(APP_SETTINGS, "r");
    if (f) {
        char line[128];
        int v;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "fps_cap=%d", &v) == 1)
                app_settings.fps_cap = v == 30 || v == 120 ? v : v == 60 ? 1 : v != 0; // 30 / 60 (1) / 120 / off (0)
            if (sscanf(line, "vibration=%d", &v) == 1) app_settings.vibration = v != 0;
            if (sscanf(line, "ui_sounds=%d", &v) == 1) app_settings.ui_sounds = v != 0;
            if (sscanf(line, "text_large=%d", &v) == 1) app_settings.text_large = v != 0;
            if (sscanf(line, "stats=%d", &v) == 1) app_settings.stats = v < 0 ? 0 : v > 2 ? 2 : v;
            if (sscanf(line, "theme=%d", &v) == 1) app_settings.theme = v != 0;
        }
        fclose(f);
    }
    extern int droid_single_game; // app_main.c: a one-game app shows no stats overlay
    if (droid_single_game) app_settings.stats = 0;
    droid_log("app: FPS cap %d", app_fps_cap_hz());
}

int app_settings_save(void) {
    mkdir(APP0 "/data", 0777);
    FILE *f = fopen(APP_SETTINGS, "w");
    if (!f) return -1;
    fprintf(f, "fps_cap=%d\nvibration=%d\nui_sounds=%d\ntext_large=%d\nstats=%d\ntheme=%d\n", app_settings.fps_cap,
            app_settings.vibration, app_settings.ui_sounds, app_settings.text_large, app_settings.stats, app_settings.theme);
    fclose(f);
    return 0;
}

// ---- clearing a game's data ("Clear saves" / "Clear everything") ------------------------
// Like Android's "Clear storage": leftovers from older builds of ours (Shadow Fight 2's save
// hashes made with an early device id) keep a game stuck; this starts it fresh.

static long remove_tree(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    long n = 0;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[600];
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            n += remove_tree(sub);
        }
        if (d) closedir(d);
        rmdir(path);
    } else if (unlink(path) == 0) {
        n++;
    }
    return n;
}

// The game's version (its versionCode) this folder's unpacked files are of: another one now (a new
// version of the game kept in the same folder, its account with it - app_main.c single_game_pick)
// and what was unpacked from the old file goes - apk/, apk-lib/, app_assets/ (unpacked again by
// size: a file of the new version as big as the old one would have stayed). The game's own data
// (its account, its caches) is in game_data_dir and stays.
void game_version_note(long long vc) {
    if (vc <= 0) return;
    char p[400];
    long long had = 0;
    FILE *f = fopen(game_path(p, sizeof(p), "game-version.txt"), "r");
    if (f) {
        if (fscanf(f, "%lld", &had) != 1) had = 0;
        fclose(f);
    }
    if (had == vc) return;
    if (had > 0) {
        static const char *const unpacked[] = { "apk", "apk-lib", "app_assets", NULL };
        long n = 0;
        for (int i = 0; unpacked[i]; i++) n += remove_tree(game_path(p, sizeof(p), unpacked[i]));
        droid_log("game: version %lld here now (was %lld): the old version's unpacked files removed (%ld)", vc, had, n);
    }
    if ((f = fopen(game_path(p, sizeof(p), "game-version.txt"), "w"))) {
        fprintf(f, "%lld\n", vc);
        fclose(f);
    }
}

long game_clear(const char *dir, int everything) {
    // ours, always kept: the Options, the game's name/icon/engine notes
    static const char *const ours[] = { "settings.txt", "game-info.txt", "icon.rgba", "engine.txt", "tools.txt", NULL };
    // the unpacked APKs: kept unless everything goes (the next start unpacks them again)
    static const char *const unpacked[] = { "apk", "apk-lib", NULL };
    // only a game's own folder (data/games/<game>): the old single game uses data/ itself,
    // which holds every game's folder and the app's settings
    const char *root = APP0 "/data/games/";
    if (strncmp(dir, root, strlen(root)) != 0 || !dir[strlen(root)] || strstr(dir, "/..")) {
        droid_log("game: %s is not a game's own folder: not cleared", dir);
        return -1;
    }
    DIR *d = opendir(dir);
    if (!d) return -1;
    long n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *name = e->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        int keep = 0;
        for (int i = 0; ours[i] && !keep; i++) keep = !strcmp(name, ours[i]);
        for (int i = 0; unpacked[i] && !keep && !everything; i++) keep = !strcmp(name, unpacked[i]);
        if (keep) continue;
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        n += remove_tree(path);
    }
    closedir(d);
    char fast[300]; // its data in the fast folder: all of it is the game's
    fast_data_path(dir, fast, sizeof(fast));
    struct stat fst;
    if (stat(fast, &fst) == 0) {
        n += remove_tree(fast);
        mkdir(fast, 0777);
    }
    droid_log("game: %s cleared (%s): %ld file(s) removed", dir, everything ? "everything" : "saves", n);
    return n;
}

int game_delete(const char *file, const char *dir) {
    // only the app's own game files: game/<file>, or the old single game.* of APP0
    const char *lib = APP0 "/games/";
    int ok_file = (!strncmp(file, lib, strlen(lib)) && file[strlen(lib)] && !strchr(file + strlen(lib), '/')) ||
                  !strncmp(file, APP0 "/game.", strlen(APP0 "/game."));
    if (!ok_file || strstr(file, "/..")) {
        droid_log("game: %s is not a library file: not deleted", file);
        return -1;
    }
    if (remove(file) != 0) {
        droid_log("game: %s could not be deleted (errno %d)", file, errno);
        return -1;
    }
    const char *root = APP0 "/data/games/";
    if (!strncmp(dir, root, strlen(root)) && dir[strlen(root)] && !strstr(dir, "/..")) {
        long n = remove_tree(dir);
        char fast[300];
        fast_data_path(dir, fast, sizeof(fast));
        n += remove_tree(fast);
        // its Vulkan copy (app_main.c): data/vulkan-first/<folder name without .apk/.xapk/...>.apk
        char name[256], copy[400];
        snprintf(name, sizeof(name), "%s", dir + strlen(root));
        char *dot = strrchr(name, '.');
        if (dot && (!strcasecmp(dot, ".apk") || !strcasecmp(dot, ".xapk") || !strcasecmp(dot, ".apks") ||
                    !strcasecmp(dot, ".apkm")))
            *dot = 0;
        snprintf(copy, sizeof(copy), APP0 "/data/vulkan-first/%s.apk", name);
        remove(copy);
        droid_log("game: %s deleted, its folder too (%ld files)", file, n);
    } else {
        droid_log("game: %s deleted", file);
    }
    return 0;
}


// ---- the fast data folder ------------------------------------------------------------------
// (PC tests: DROID_FAST_ROOT=<a folder> stands in for it)
void big_files_setup(const char *fast, const char *game_dir);
// /download0 is where an app installed with downloadDataSize puts its fast area. Not every title
// has one - Roblox's did not - and then its cache runs on /app0/data, where the log measured an
// unlink at 1906 ms while nearly every thread sat in syscall 0x62 (futex) waiting for it. The
// first candidate that can be made and written is taken; DROID_FAST_ROOT still wins.
static const char *fast_root(void) {
    const char *r = getenv("DROID_FAST_ROOT");
    if (r && *r) return r;
    static const char *const cands[] = { "/download0", "/data/android-fast", "/user/data/android-fast",
                                         "/system_tmp/android-fast", "/app_tmp/android-fast" };
    static const char *picked;
    if (picked) return picked;
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        struct stat st;
        // mkdir when it is not there: the folder may simply not have been made yet
        if (stat(cands[i], &st) != 0 && mkdir(cands[i], 0777) != 0 && stat(cands[i], &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            picked = cands[i];
            droid_log("data: the fast area is %s", picked);
            break;
        }
    }
    if (!picked) picked = cands[0];
    return picked;
}
// our files: they stay in the game's folder (the rest moves to the data folder once)
// (with what we make again from the game's file or keep for a launch: the assets unpacked, the
// shader and translation caches, the run marker, the debug tools' captures)
static const char *const ours_kept[] = { "apk", "apk-lib", "game-version.txt", "settings.txt", "game-info.txt", "icon.rgba", "engine.txt",
                                         "tools.txt", "obb", "data-moved.txt", "xtool.txt", "xtool-names.txt",
                                         "javamap.txt", "touchmap.txt", "maps.txt", "big", "big-files.txt",
                                         "last-run.txt", "launcher.txt", "warm_blocks.txt", "client_settings.json",
                                         "app_assets", "shader_cache", "tls-capture.txt", "tls-keys.log", "game", NULL };
static int kept(const char *name) {
    for (int i = 0; ours_kept[i]; i++)
        if (!strcmp(name, ours_kept[i])) return 1;
    return !strncmp(name, "shot_", 5); // ShotBox's pictures
}

// room for games there: the title's download data is as big as param.json says (16 GB now;
// 256 MB before - an app installed with the old one). Tried once (512 MB written), a marker kept
static int fast_area_ok(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    ok = 0;
    struct stat st;
    char room[300], probe[300];
    snprintf(room, sizeof(room), "%s/android-room.txt", fast_root());
    snprintf(probe, sizeof(probe), "%s/android-probe.bin", fast_root());
    if (stat(fast_root(), &st) != 0 || !S_ISDIR(st.st_mode)) return ok;
    if (stat(room, &st) == 0) return ok = 1;
    { // room enough by the filesystem's own count: no 512 MB probe written (an app's writes are
      // slowed after ~1.3 GB; the user partition has hundreds of GB) - the probe is for /download0
        struct statvfs v;
        if (statvfs(fast_root(), &v) == 0 && (unsigned long long)v.f_bavail * v.f_frsize > (4ull << 30)) {
            int wfd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0666); // (writable at all: a byte)
            if (wfd >= 0 && write(wfd, "", 1) == 1) {
                close(wfd);
                unlink(probe);
                FILE *f = fopen(room, "w");
                if (f) {
                    fputs("room by statvfs: more than 4 GB free\n", f);
                    fclose(f);
                }
                return ok = 1;
            }
            if (wfd >= 0) close(wfd);
        }
    }
    int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        droid_log("data: %s not writable (errno %d): the games keep their data in their folders", fast_root(), errno);
        return ok;
    }
    static char chunk[1 << 20];
    int good = 1;
    for (int i = 0; i < 512 && good; i++) good = write(fd, chunk, sizeof(chunk)) == (ssize_t)sizeof(chunk);
    close(fd);
    unlink(probe);
    if (!good) {
        droid_log("data: %s has under 512 MB (the app was installed with downloadDataSize 256): the games keep "
                  "their data in their folders - reinstall the app for the fast one", fast_root());
        return ok;
    }
    FILE *f = fopen(room, "w");
    if (f) {
        fputs("512 MB written: room for the games data\n", f);
        fclose(f);
    }
    return ok = 1;
}

void fast_data_path(const char *dir, char *out, size_t n) { // a game's folder -> its fast one
    const char *slash = strrchr(dir, '/');
    snprintf(out, n, "%s/games/%s", fast_root(), slash ? slash + 1 : dir);
}

// Some of the game's own data in a folder (not counting our files): a move left undone, or the data
// an earlier install of the app moved out
static int has_game_data(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)))
        found = strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && !kept(e->d_name);
    closedir(d);
    return found;
}

// The newest change in a file or a folder (a few levels down, a few thousand entries at most):
// which of two copies of the game's data is the one it used last
static time_t newest_in(const char *path, int depth, int *budget) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    time_t t = st.st_mtime;
    if (!S_ISDIR(st.st_mode) || depth <= 0) return t;
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && *budget > 0 && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        (*budget)--;
        char sub[700];
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        const time_t s = newest_in(sub, depth - 1, budget);
        if (s > t) t = s;
    }
    if (d) closedir(d);
    return t;
}

// The app's folder as the console's /data holds it (/app0 is a mount of it: a rename from /app0 to
// /data/android-fast crosses mounts and fails; from here it is one filesystem and instant)
static const char *app_real_dir(void) {
    static char real[200];
    static int done;
    if (done++) return real[0] ? real : NULL;
    FILE *f = fopen(APP0 "/sce_sys/param.json", "r");
    if (!f) return NULL;
    char buf[4096];
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *k = strstr(buf, "\"titleId\"");
    char id[16] = "";
    if (!k || sscanf(k, "\"titleId\" : \"%15[A-Z0-9]\"", id) != 1) {
        if (k) k = strchr(k, ':');
        if (!k || sscanf(k, ": \"%15[A-Z0-9]\"", id) != 1) return NULL;
    }
    char probe[260];
    snprintf(real, sizeof(real), "/data/homebrew/%s", id);
    snprintf(probe, sizeof(probe), "%s/sce_sys/param.json", real);
    struct stat st;
    if (stat(probe, &st) != 0) real[0] = 0;
    return real[0] ? real : NULL;
}

static void *remove_trash(void *arg) { // what a move put aside, deleted behind the game (slow deletes)
    char *dir = arg;
    const long n = remove_tree(dir);
    droid_log("data: %ld old file(s) removed (%s)", n, dir);
    free(dir);
    return NULL;
}

// The game's data from its folder in the app to the data folder, by renames: instant, nothing copied,
// nothing for the game to wait for. Where both hold an entry the newer one stays (an engine before this
// one kept Roblox's files and cache in the app's folder, its settings in the data folder), the other is
// put aside and deleted behind the game. -1: nothing could move (another disk: the data stays)
static int move_data_out(const char *fast) {
    const char *real = app_real_dir();
    char from[400], trash[400];
    if (real && !strncmp(game_dir, APP0 "/", sizeof(APP0))) snprintf(from, sizeof(from), "%s%s", real, game_dir + sizeof(APP0) - 1);
    else snprintf(from, sizeof(from), "%s", game_dir);
    snprintf(trash, sizeof(trash), "%s/trash-%ld", fast_root(), (long)time(NULL));
    make_dirs(fast);
    DIR *d = opendir(game_dir);
    if (!d) return -1;
    int moved = 0, failed = 0, trashed = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || kept(e->d_name)) continue;
        char src[700], dst[700], aside[700];
        snprintf(src, sizeof(src), "%s/%s", from, e->d_name);
        snprintf(dst, sizeof(dst), "%s/%s", fast, e->d_name);
        struct stat st;
        if (stat(dst, &st) == 0) {
            int b1 = 4000, b2 = 4000;
            const time_t ts = newest_in(src, 4, &b1), td = newest_in(dst, 4, &b2);
            mkdir(trash, 0777);
            if (td > ts) { // the data folder's is the newer: the app folder's old one goes
                snprintf(aside, sizeof(aside), "%s/app-%s", trash, e->d_name);
                if (rename(src, aside) == 0) trashed++;
                else failed++;
                continue;
            }
            snprintf(aside, sizeof(aside), "%s/data-%s", trash, e->d_name);
            if (rename(dst, aside) != 0) {
                failed++;
                continue;
            }
            trashed++;
        }
        if (rename(src, dst) == 0) moved++;
        else {
            if (!moved && !trashed) { // (the first one: another disk - nothing touched, it stays)
                droid_log("data: %s can't be moved to %s (errno %d): the game's data stays in the app's folder",
                          src, dst, errno);
                closedir(d);
                rmdir(trash);
                return -1;
            }
            failed++;
        }
    }
    closedir(d);
    droid_log("data: the game's data moved out of the app's folder to %s: %d moved, %d older copies put aside, %d failed",
              fast, moved, trashed, failed);
    struct stat st;
    if (stat(trash, &st) == 0) {
        pthread_t t;
        char *dir = strdup(trash);
        if (dir && pthread_create(&t, NULL, remove_trash, dir) == 0) pthread_detach(t);
        else free(dir);
    }
    return 0;
}

// Where the game keeps its data: out of the app's folder, which a store replaces when it updates the
// app (the catalog's rule: "keep user data out of the app itself"), in the data folder
// (/data/android-fast/games/<game>) - the account, the saves, the downloads stay through an update
void game_data_prepare(void) {
    snprintf(game_data_dir, sizeof(game_data_dir), "%s", game_dir);
    if (getenv("DROID_SLOW_DATA")) return;
    char fast[300], mark[400];
    fast_data_path(game_dir, fast, sizeof(fast));
    game_path(mark, sizeof(mark), "data-moved.txt");
    struct stat st;
    const int marked = stat(mark, &st) == 0;
    if (!marked && !fast_area_ok()) return;
    const int from_before = !marked && has_game_data(fast);
    if (has_game_data(game_dir) && move_data_out(fast) != 0) return; // (it stays: this launch and the next)
    if (!marked) {
        if (from_before) droid_log("data: %s is there from an earlier install of the app: the game's data is kept", fast);
        make_dirs(fast);
        FILE *f = fopen(mark, "w");
        if (f) {
            fprintf(f, "%s\n", fast);
            fclose(f);
        }
    }
    droid_log("data: the game's own files are in %s (fast)", fast);
    snprintf(game_data_dir, sizeof(game_data_dir), "%s", fast);
    big_files_setup(fast, game_dir); // big_files.c: its big files on the disk that writes them fast
}

// ---- the debug tools' switch: tools.txt (the game's folder, then APP0/data), DROID_TOOLS ----
#define TOOL_LINES 32
static struct { char name[24]; char args[104]; } tool_lines[TOOL_LINES];
static int tool_count = -1;
static void tools_read(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof(line), f) && tool_count < TOOL_LINES) {
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char name[24] = "";
        int used = 0;
        if (sscanf(line, " %23s%n", name, &used) != 1) continue;
        char *rest = line + used;
        while (*rest == ' ' || *rest == '\t') rest++;
        rest[strcspn(rest, "\r\n")] = 0;
        snprintf(tool_lines[tool_count].name, sizeof(tool_lines[0].name), "%s", name);
        snprintf(tool_lines[tool_count].args, sizeof(tool_lines[0].args), "%s", rest);
        tool_count++;
    }
    fclose(f);
}
static void tools_load(void) {
    // once per game folder: a tool asked before the game was chosen (the menus' flip rate)
    // read none, and every tool stayed off for the game
    static char loaded_for[256];
    if (tool_count >= 0 && !strcmp(loaded_for, game_dir)) return;
    snprintf(loaded_for, sizeof(loaded_for), "%s", game_dir);
    tool_count = 0;
    char p[512];
    if (game_dir[0]) tools_read(game_path(p, sizeof(p), "tools.txt"));
    tools_read(APP0 "/data/tools.txt");
    const char *env = getenv("DROID_TOOLS");
    for (const char *e = env; e && *e && tool_count < TOOL_LINES;) {
        while (*e == ' ' || *e == ',') e++;
        size_t n = strcspn(e, " ,");
        if (!n) break;
        snprintf(tool_lines[tool_count].name, sizeof(tool_lines[0].name), "%.*s", (int)n, e);
        tool_lines[tool_count].args[0] = 0;
        tool_count++;
        e += n;
    }
    for (int i = 0; i < tool_count; i++) droid_log("tools: %s on%s%s", tool_lines[i].name,
                                                     tool_lines[i].args[0] ? ": " : "", tool_lines[i].args);
}
int droid_tool(const char *name) {
    tools_load();
    for (int i = 0; i < tool_count; i++)
        if (!strcasecmp(tool_lines[i].name, name)) return 1;
    return 0;
}
const char *droid_tool_args(const char *name) {
    tools_load();
    for (int i = 0; i < tool_count; i++)
        if (!strcasecmp(tool_lines[i].name, name)) return tool_lines[i].args;
    return "";
}

int droid_game_in(const char *list) {
    extern const char *java_package; // jni_impl.c
    if (!java_package || !list) return 0;
    for (const char *p = list; *p;) {
        size_t n = strcspn(p, ",");
        if (n && !strncmp(java_package, p, n)) return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}
