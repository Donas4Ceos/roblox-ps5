// X86Probe (tools.txt "X86Probe [path] [run]"): the proof of concept for running a game's x86_64
// Android library natively on the console (its CPU is x86-64), no ARM translation. Loads the
// library (default /data/hydroid/x86/libroblox.so: lib/x86_64/libroblox.so out of Roblox's
// config.x86_64 split) with so_load, the same loader as the ARM ones, and reports:
// - the imports nothing here answers (each logged by so_load's missing hook, counted here),
// - the places the code calls the kernel itself (mov $n, %eax; syscall: Linux numbers, which the
//   console's kernel would take as its own),
// - with "run": its constructors (so_load runs an x86-64 library's at once) and JNI_OnLoad,
//   natively, with this app's JavaVM; then it stops (the ARM game is not started after it).
// Without "run" only the file is read (no code of the library runs) and the game goes on as ever.
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "FalsoJNI.h"
#include "apk.h"
#include "game_file.h"
#include "soloader.h"

void droid_log(const char *fmt, ...);
int droid_tool(const char *name);
const char *droid_tool_args(const char *name);
void droid_notice(const char *text); // app_main.c

static int probe_missing;
static void (*probe_prev_missing)(const char *name);
static void probe_missing_hook(const char *name) {
    probe_missing++;
    if (probe_missing <= 400) droid_log("X86Probe: missing import %s", name);
}

// mov $imm32, %eax (b8 imm32) right before syscall (0f 05): the number the code means (Linux's)
static void probe_syscalls(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return;
    }
    uint8_t *b = malloc((size_t)st.st_size);
    size_t got = 0;
    while (b && got < (size_t)st.st_size) {
        ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!b) return;
    int sites = 0, plain = 0;
    for (size_t i = 0; i + 1 < got; i++) {
        if (b[i] != 0x0f || b[i + 1] != 0x05) continue;
        plain++;
        if (i >= 5 && b[i - 5] == 0xb8) {
            uint32_t n;
            memcpy(&n, b + i - 4, 4);
            if (sites++ < 64) droid_log("X86Probe: syscall %u at file offset %#zx", n, i);
        }
    }
    droid_log("X86Probe: %d 'mov $n, %%eax; syscall' sites, %d syscall byte pairs in all (some are data)", sites, plain);
    free(b);
}

// A missing import called: its name in the log (written out at once) and in a notice, then 0 back.
// Each name gets a stub of its own: mov rdi, name; mov rax, probe_called; jmp rax.
void *droid_jit_alloc(size_t size); // arm_cpu.cpp: executable memory
static uint64_t probe_called(const char *name) {
    static int told;
    if (told++ < 200) droid_log("X86Probe: CALLED missing import %s (returns 0)", name);
    if (told == 1) {
        char msg[160];
        snprintf(msg, sizeof msg, "X86Probe: first missing import called: %s", name);
        droid_notice(msg);
    }
    return 0;
}
static void *probe_stub(const char *name) {
    static uint8_t *page;
    static size_t used;
    if (!page || used + 32 > 0x10000) {
        page = droid_jit_alloc(0x10000);
        used = 0;
        if (!page) return NULL;
    }
    char *kept = strdup(name);
    if (!kept) return NULL;
    uint8_t *p = page + used;
    used += 32;
    const uint64_t a = (uint64_t)(uintptr_t)kept, f = (uint64_t)(uintptr_t)probe_called;
    p[0] = 0x48, p[1] = 0xBF, memcpy(p + 2, &a, 8);  // mov rdi, imm64
    p[10] = 0x48, p[11] = 0xB8, memcpy(p + 12, &f, 8); // mov rax, imm64
    p[20] = 0xFF, p[21] = 0xE0;                       // jmp rax
    return p;
}

// 1: the probe ran with "run" (the caller stops); 0: the game goes on
int x86_probe(void) {
    if (!droid_tool("X86Probe")) return 0;
    char args[160] = "", path[160] = "/data/hydroid/x86/libroblox.so";
    const char *a = droid_tool_args("X86Probe");
    if (a) snprintf(args, sizeof args, "%s", a);
    int run = 0;
    for (char *t = strtok(args, " \t"); t; t = strtok(NULL, " \t")) {
        if (!strcmp(t, "run")) run = 1;
        else snprintf(path, sizeof path, "%s", t);
    }
    droid_log("X86Probe: %s (%s)", path, run ? "load and run JNI_OnLoad" : "read only");
    char needed[32][64];
    const int nn = so_needed(path, needed, 32);
    if (nn <= 0) {
        droid_log("X86Probe: %s not readable as an ELF library", path);
        return 0;
    }
    for (int i = 0; i < nn; i++) droid_log("X86Probe: needs %s", needed[i]);
    probe_syscalls(path);
    if (!run) return 0;

    droid_notice("X86Probe: loading Roblox's x86_64 library natively...");
    probe_prev_missing = so_missing_import;
    so_missing_import = probe_missing_hook;
    so_missing_stub = probe_stub;
    void x86_imports_use(int on); // x86_imports.c: the x86-64 resolver and the syscall fixup
    x86_imports_use(1);
    static so_module m;
    void x86_imports_module(so_module *m); // x86_imports.c: dlsym / dl_iterate_phdr answer with it
    x86_imports_module(&m);
    droid_log("X86Probe: so_load (its constructors run now, natively)");
    const int rc = so_load(path, &m);
    so_missing_import = probe_prev_missing;
    so_missing_stub = NULL;
    x86_imports_use(0);
    droid_log("X86Probe: so_load = %d, %d missing import(s), %s, %llu MB", rc, probe_missing, m.arm64 ? "ARM64 (wrong file)" : "x86-64",
              (unsigned long long)(m.size >> 20));
    if (rc != 0) {
        droid_notice("X86Probe: the library did not load (see android.log)");
        return 1;
    }
    typedef jint (*onload_fn)(JavaVM *, void *);
    onload_fn onload = (onload_fn)so_sym(&m, "JNI_OnLoad");
    droid_log("X86Probe: JNI_OnLoad at %p: calling it", (void *)onload);
    const jint v = onload ? onload(&jvm, NULL) : -1;
    droid_log("X86Probe: JNI_OnLoad returned %#x", v);
    char msg[160];
    snprintf(msg, sizeof msg, "X86Probe: x86_64 library loaded, JNI_OnLoad = %#x, %d missing imports. Close the app.", v, probe_missing);
    droid_notice(msg);
    return 1;
}

// X86Native: Roblox itself from the x86_64 library, run natively (the ARM one is not loaded). Its
// imports through x86_imports.c's resolver, its system calls fixed up, its constructors run; from
// here on droid_x86_game makes the ARM side's calls / callbacks / JNI env native ones. NULL: it did
// not load (the caller says so and stops). tools.txt "X86Native [path] [notrace]".
// If /data/hydroid/games/ holds a config.x86_64 split APK for com.roblox.client whose versionCode
// differs from /data/hydroid/x86/version.txt (or dest does not exist yet), extract
// lib/x86_64/libroblox.so straight out of that verified split on the console (no PC needed).
static void x86_sync_from_split(const char *games_dir, const char *pkg, const char *dest) {
    DIR *d = opendir(games_dir);
    if (!d) return;
    char best_apk[320] = "";
    long long best_vc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".apk") != 0) continue;
        char full[320], split[64], p[128];
        long long vc = 0;
        snprintf(full, sizeof(full), "%s/%s", games_dir, e->d_name);
        if (apk_split_info(full, split, sizeof(split), p, sizeof(p), &vc) == 1 &&
            !strcmp(p, pkg) && !strcmp(split, "config.x86_64") && vc > best_vc) {
            best_vc = vc;
            snprintf(best_apk, sizeof(best_apk), "%s", full);
        }
    }
    closedir(d);
    if (!best_apk[0]) return;
    const char *ver_file = "/data/hydroid/x86/version.txt";
    long long have_vc = 0;
    FILE *vf = fopen(ver_file, "r");
    if (vf) {
        if (fscanf(vf, "%lld", &have_vc) != 1) have_vc = 0;
        fclose(vf);
    }
    struct stat st;
    const int have_so = stat(dest, &st) == 0 && st.st_size > (10 << 20);
    if (have_so && have_vc == best_vc) return;
    mkdir("/data/hydroid", 0777);
    mkdir("/data/hydroid/x86", 0777);
    droid_notice("X86Native: unpacking x86_64 Roblox library...");
    droid_log("X86Native: syncing %s from %s (versionCode %lld, had %lld)", dest, best_apk, best_vc, have_vc);
    if (apk_extract_from(best_apk, "lib/x86_64/libroblox.so", dest, have_vc != best_vc) == 0) {
        FILE *wf = fopen(ver_file, "w");
        if (wf) {
            fprintf(wf, "%lld\n", best_vc);
            fclose(wf);
        }
        droid_log("X86Native: extracted lib/x86_64/libroblox.so (versionCode %lld) ok", best_vc);
    } else {
        droid_log("X86Native: failed to extract lib/x86_64/libroblox.so from %s", best_apk);
    }
}

so_module *x86_native_load(void) {
    char args[160] = "", path[160] = "/data/hydroid/x86/libroblox.so";
    int custom_path = 0;
    const char *a = droid_tool_args("X86Native");
    if (a) snprintf(args, sizeof args, "%s", a);
    extern int x86_imports_trace;
    x86_imports_trace = 0; // direct imports by default (fast); tools.txt "X86Native trace" enables trace
    for (char *t = strtok(args, " \t"); t; t = strtok(NULL, " \t")) {
        if (!strcmp(t, "notrace")) x86_imports_trace = 0;
        else if (!strcmp(t, "trace")) x86_imports_trace = 1;
        else { snprintf(path, sizeof path, "%s", t); custom_path = 1; }
    }
    if (!custom_path) x86_sync_from_split("/data/hydroid/games", "com.roblox.client", path);
    struct stat xst;
    if (stat(path, &xst) != 0 || xst.st_size < (10 << 20)) {
        droid_log("X86Native: %s not present; will fall back to ARM64", path);
        return NULL;
    }
    droid_log("X86Native: %s, imports %s", path, x86_imports_trace ? "traced (CRASH x86 lines)" : "direct");
    droid_notice("X86Native: Roblox's x86_64 library, natively...");
    extern int droid_x86_game;
    droid_x86_game = 1;
    void x86_thread_note_self(void); // x86_imports.c: a stall's dump names this thread too
    x86_thread_note_self();
    probe_prev_missing = so_missing_import;
    so_missing_import = probe_missing_hook;
    so_missing_stub = probe_stub;
    void x86_imports_use(int on);
    x86_imports_use(1);
    static so_module m;
    void x86_imports_module(so_module *m);
    x86_imports_module(&m);
    const int rc = so_load(path, &m);
    so_missing_import = probe_prev_missing;
    so_missing_stub = NULL;
    x86_imports_use(0);
    droid_log("X86Native: so_load = %d, %d missing import(s), %s, %llu MB", rc, probe_missing,
              m.arm64 ? "ARM64 (wrong file)" : "x86-64", (unsigned long long)(m.size >> 20));
    if (rc != 0 || m.arm64) {
        droid_x86_game = 0;
        return NULL;
    }
    if (droid_tool("X86Prof")) { // where the CPU goes when frames drop (x86_imports.c)
        void x86_prof_start(void);
        x86_prof_start();
    }
    return &m;
}

// 1 if a config.x86_64 split for pkg exists in games_dir, or /data/hydroid/x86/libroblox.so is ready.
int x86_has_roblox_lib(const char *games_dir, const char *pkg) {
    struct stat st;
    if (stat("/data/hydroid/x86/libroblox.so", &st) == 0 && st.st_size >= (10 << 20)) return 1;
    DIR *d = opendir(games_dir);
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(e->d_name);
        if (n < 5 || strcasecmp(e->d_name + n - 4, ".apk") != 0) continue;
        char full[320], split[64], p[128];
        snprintf(full, sizeof(full), "%s/%s", games_dir, e->d_name);
        if (apk_split_info(full, split, sizeof(split), p, sizeof(p), NULL) == 1 &&
            !strcmp(p, pkg) && !strcmp(split, "config.x86_64"))
            found = 1;
    }
    closedir(d);
    return found;
}

static int ends_ci(const char *s, const char *end) {
    size_t a = strlen(s), b = strlen(end);
    return a >= b && strcasecmp(s + a - b, end) == 0;
}

static void unlink_counted(const char *path, int *removed, unsigned long long *freed) {
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) return;
    if (unlink(path) == 0) {
        (*removed)++;
        if (st.st_size > 0) *freed += (unsigned long long)st.st_size;
    }
}

static void clear_dir_files(const char *dir, int remove_dir, int *removed, unsigned long long *freed) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[512];
        snprintf(sub, sizeof(sub), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) clear_dir_files(sub, 1, removed, freed);
        else unlink_counted(sub, removed, freed);
    }
    closedir(d);
    if (remove_dir) rmdir(dir);
}

// Run ONLY after x86_native_load() succeeded: remove legacy ARM64 artifacts left behind by
// 01.001/01.002 installs or ARM64 updates (extracted ARM64 .so libs, ARM64 dynarmic warm_blocks,
// unpacked legacy XAPK bundles, games/old/ backups, and superseded .xapk/.apks bundles).
// Never touches /data/android-fast/ (account, saves, cache, shaders), settings.txt, tools.txt,
// active_base, or the active config.x86_64 split.
void x86_cleanup_arm64(const char *games_dir, const char *pkg, const char *game_dir, const char *active_base) {
    int removed = 0;
    unsigned long long freed = 0;
    char path[512];

    // 1. Extracted ARM64 .so libraries (~118 MB) - unused by X86Native
    if (game_dir && game_dir[0]) {
        snprintf(path, sizeof(path), "%s/apk-lib", game_dir);
        clear_dir_files(path, 0, &removed, &freed);

        // 2. ARM64 dynarmic JIT warm block list (~8 MB)
        snprintf(path, sizeof(path), "%s/warm_blocks.txt", game_dir);
        unlink_counted(path, &removed, &freed);

        // 3. Unpacked inner APKs from an old .xapk/.apks bundle (only if active_base is NOT inside apk/)
        snprintf(path, sizeof(path), "%s/apk", game_dir);
        size_t plen = strlen(path);
        if (!active_base || strncmp(active_base, path, plen) != 0 || active_base[plen] != '/')
            clear_dir_files(path, 0, &removed, &freed);
    }

    // 4. Previous-version files moved to <games_dir>/old/ (now superseded by working x86_64)
    if (games_dir && games_dir[0] && pkg && pkg[0]) {
        snprintf(path, sizeof(path), "%s/old", games_dir);
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.') continue;
                if (!ends_ci(e->d_name, ".apk") && !ends_ci(e->d_name, ".xapk") &&
                    !ends_ci(e->d_name, ".apks") && !ends_ci(e->d_name, ".apkm"))
                    continue;
                char full[512], p[128];
                snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
                int mine = 0;
                if (ends_ci(e->d_name, ".apk"))
                    mine = apk_split_info(full, NULL, 0, p, sizeof(p), NULL) >= 0 && !strcmp(p, pkg);
                else
                    mine = library_package(full, p, sizeof(p)) && !strcmp(p, pkg);
                if (mine) unlink_counted(full, &removed, &freed);
            }
            closedir(d);
            rmdir(path);
        }

        // 5. Superseded ARM64 bundles (e.g. legacy roblox.xapk 142 MB) in games_dir not currently active
        d = opendir(games_dir);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.') continue;
                if (!ends_ci(e->d_name, ".xapk") && !ends_ci(e->d_name, ".apks") && !ends_ci(e->d_name, ".apkm"))
                    continue;
                char full[512], p[128];
                snprintf(full, sizeof(full), "%s/%s", games_dir, e->d_name);
                if (active_base && !strcmp(full, active_base)) continue;
                if (library_package(full, p, sizeof(p)) && !strcmp(p, pkg))
                    unlink_counted(full, &removed, &freed);
            }
            closedir(d);
        }
    }

    if (removed > 0)
        droid_log("X86Native: cleaned %d legacy ARM64 file(s) (%.1f MB freed)", removed, (double)freed / (1024.0 * 1024.0));
}
