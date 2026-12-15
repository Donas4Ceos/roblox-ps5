// linux_abi.c â€” where Android on ARM64 (Linux numbers, bionic structs) and
// the PS5's FreeBSD libc disagree: struct stat / dirent layouts, open flags,
// sysconf ids, multibyte state size, long double (128-bit on ARM64), locale
// handles, the _chk variants, plus calls a console title can't make
// (fork, sockets for now) answered as failures.

#include <sys/uio.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>

#include "game_settings.h"
#include "rbx_cache.h"
#include "ramdb_atomic.h"
#include "unity_patch.h"
#include "arm_cpu.h"
#include "android_shim.h"

const char *droid_real_path(const char *path, char *buf, size_t n);
const char *droid_fast_read_path(const char *path, char *buf, size_t n); // (below: read-only opens by the real path)

int arm_vsnprintf_entry(char *buf, size_t n, const char *fmt, const void *ap);

// ---- struct stat (asm-generic layout, 128 bytes) -------------------------------

typedef struct {
    uint64_t st_dev, st_ino;
    uint32_t st_mode, st_nlink, st_uid, st_gid;
    uint64_t st_rdev, pad1;
    int64_t st_size;
    int32_t st_blksize, pad2;
    int64_t st_blocks;
    int64_t st_atime_s, st_atime_ns, st_mtime_s, st_mtime_ns, st_ctime_s, st_ctime_ns;
    uint32_t unused[2];
} linux_stat;
_Static_assert(sizeof(linux_stat) == 128, "arm64 struct stat is 128 bytes");

static void to_linux_stat(const struct stat *s, linux_stat *l) {
    memset(l, 0, sizeof(*l));
    l->st_dev = s->st_dev;
    l->st_ino = s->st_ino;
    l->st_mode = s->st_mode;
    l->st_nlink = (uint32_t)s->st_nlink;
    l->st_uid = s->st_uid;
    l->st_gid = s->st_gid;
    l->st_rdev = s->st_rdev;
    l->st_size = s->st_size;
    l->st_blksize = s->st_blksize;
    l->st_blocks = s->st_blocks;
    l->st_atime_s = s->st_atim.tv_sec;
    l->st_atime_ns = s->st_atim.tv_nsec;
    l->st_mtime_s = s->st_mtim.tv_sec;
    l->st_mtime_ns = s->st_mtim.tv_nsec;
    l->st_ctime_s = s->st_ctim.tv_sec;
    l->st_ctime_ns = s->st_ctim.tv_nsec;
}

const char *droid_abs(const char *path, char *buf, size_t n); // below: a relative path, from our cwd
// write_behind.c: a write-only file's writes gathered and written by our threads
void wb_open(int fd, const char *path, int flags);
long wb_write(int fd, const void *p, size_t n);
void wb_flush(int fd);
int wb_will_take(int flags); // write_behind.c: a write-only file it buffers
int wb_fd_stat(int fd, struct stat *out); // write_behind.c: fstat of a file being written, from memory
void wb_size_unknown(int fd);
void wb_size_learned(int fd, long long size);
void wb_forget(int fd);
void wb_flush_path(const char *path);
void wb_path_size(const char *path, long long *size);
int wb_path_stat(const char *path, struct stat *out);
void wb_renamed(const char *a, const char *b);
void wb_rename_begin(void), wb_rename_end(void); // a rename and a move to the fast disk: in turn
int wb_lseek(int fd, long off, int whence, long *out);
void wb_seeked(int fd, long at);
// big_files.c: a game's big files on the disk that writes them fast
const char *big_map(const char *path, char *buf, size_t n);
void big_unlinked(const char *path);
void big_rmdir(const char *path);
void big_renamed(const char *a, const char *b);

// /proc as stat / lstat / access see it (the PS5 has none): /proc, /proc/self and the files
// droid_proc_open makes. .NET looks before it opens (Shadow Fight 3's C# read of
// /proc/self/maps: "Could not find a part of the path", the game's "restart" error). 1: one of
// ours (out filled when given), 0: not /proc, -1: /proc but not there (ENOENT).
// DROID_PC_PROC=1 (PC tests): the PC's own.
int droid_proc_open(const char *path); // below
static int proc_stat(const char *path, linux_stat *out) {
    if (strncmp(path, "/proc", 5) != 0 || (path[5] && path[5] != '/') || getenv("DROID_PC_PROC")) return 0;
    int dir = !strcmp(path, "/proc") || !strcmp(path, "/proc/") || !strcmp(path, "/proc/self") ||
              !strcmp(path, "/proc/self/");
    if (!dir) {
        int fd = droid_proc_open(path);
        if (fd < 0) {
            errno = ENOENT;
            return -1;
        }
        close(fd);
    }
    if (out) {
        memset(out, 0, sizeof(*out));
        out->st_mode = dir ? 0040555 : 0100444; // as Linux: a directory, or a file of size 0
        out->st_nlink = 1;
        out->st_blksize = 4096;
    }
    return 1;
}

// a file call that took long (100 ms and more): logged with its path, the first 80, and
// counted for the 5 s report (Shadow Fight 4's unpacking on the console: stats of ~950 ms)
static double fs_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static volatile int fs_slow_n;
static volatile long long fs_slow_ms;
static void fs_slow(const char *what, const char *path, double t0) {
    double ms = fs_now() - t0;
    if (ms < 100) return;
    __atomic_add_fetch(&fs_slow_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&fs_slow_ms, (long long)ms, __ATOMIC_RELAXED);
    static int told;
    if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 80) droid_log("files: %s(%s) took %.0f ms", what, path, ms);
}
// CACHE_FS_SERIAL_GAMES: the file calls in Unity's download cache (/UnityCache/) one at a time.
// Vector's story download (113 MB, 2026-11-01): ~14 job threads renaming cache folders from
// Temp to Shared while others made, checked and removed files there; at ~13% all of them sat
// in rename / stat / unlink / mkdir / open / access for good - calls that take none of our
// locks, so the console's download-data disk itself stopped. A watchdog logs a call still
// running after 3 s (which one, on what), to tell if one call alone hangs.
#define CACHE_FS_SERIAL_GAMES "com.nekki.vector"
static pthread_mutex_t cache_fs_m = PTHREAD_MUTEX_INITIALIZER;
static volatile double cache_fs_since;
static const char *volatile cache_fs_what;
static char cache_fs_path[300];
static void *cache_fs_watch(void *arg) {
    (void)arg;
    double told_for = 0;
    for (;;) {
        struct timespec w = { 1, 0 };
        nanosleep(&w, NULL);
        const double since = cache_fs_since;
        if (since && since != told_for && fs_now() - since > 3000) {
            told_for = since;
            droid_log("files: %s(%s) still running after %.0f s (the cache's calls wait for it)",
                      cache_fs_what ? cache_fs_what : "?", cache_fs_path, (fs_now() - since) / 1000);
        }
    }
    return NULL;
}
static int cache_fs_begin(const char *what, const char *path) {
    static int on = -1;
    if (on < 0) {
        on = droid_game_in(CACHE_FS_SERIAL_GAMES) != 0;
        if (on) {
            pthread_t t;
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 256 << 10);
            pthread_create(&t, &a, cache_fs_watch, NULL);
            pthread_attr_destroy(&a);
            droid_log("files: the cache's file calls one at a time (CACHE_FS_SERIAL_GAMES)");
        }
    }
    if (!on || !path || !strstr(path, "/UnityCache/")) return 0;
    pthread_mutex_lock(&cache_fs_m);
    cache_fs_what = what;
    snprintf(cache_fs_path, sizeof(cache_fs_path), "%s", path);
    cache_fs_since = fs_now();
    return 1;
}
static void cache_fs_end(int token) {
    if (!token) return;
    cache_fs_since = 0;
    pthread_mutex_unlock(&cache_fs_m);
}
// the speed report: slow file calls since last asked
int fs_slow_report(long long *ms) {
    *ms = __atomic_exchange_n(&fs_slow_ms, 0, __ATOMIC_RELAXED);
    return __atomic_exchange_n(&fs_slow_n, 0, __ATOMIC_RELAXED);
}

// vfile.c: files read straight out of the player's .ipa (the Infinity Blade ports)
int vfile_open(const char *abs_path, int flags);
int vfile_owns(int fd);
int64_t vfile_path_size(const char *abs_path);
const char *vfile_ipa(void);
ssize_t vfile_read(int fd, void *buf, size_t n);
int64_t vfile_lseek(int fd, int64_t off, int whence);
int64_t vfile_size(int fd);
int vfile_close(int fd);
static int vfile_stat(const char *abs_path, struct stat *s) { // 1: one of them (s: the .ipa's, its size)
    const int64_t size = vfile_path_size(abs_path);
    if (size < 0 || stat(vfile_ipa(), s) != 0) return 0;
    s->st_size = (off_t)size;
    return 1;
}

// a file in bionic_shim's memory table (Roblox's download files): its stat, a plain file of its size
int mc_stat(const char *path, int64_t *size); // bionic_shim.c
static int mc_stat_linux(const char *path, struct stat *s) {
    int64_t size = 0;
    if (!mc_stat(path, &size)) return rbx_cache_stat(path, s);
    memset(s, 0, sizeof(*s));
    s->st_mode = S_IFREG | 0644;
    s->st_nlink = 1;
    s->st_size = (off_t)size;
    s->st_blksize = 4096;
    s->st_blocks = (size + 511) / 512;
    const time_t now = time(NULL);
    s->st_atime = s->st_mtime = s->st_ctime = now;
    return 1;
}

// ---- ramdb: Roblox's rbx-storage.db (-wal/-journal) held in RAM, flushed off-thread ----
// On PS5 /data, write throttling stalls each 24 B / 4 KB SQLite WAL pwrite() for ~955 ms
// (82.3 s freeze caught in trace.txt on RbxStorageCleanup / walWriteToLog). Keeping the
// SQLite DB + WAL in memory turns pwrite/pread/ftruncate into microseconds while preserving
// the real host fd/inode for fcntl locks and flushing snapshots sequentially off-thread.
int ramdb_owns(int fd);
int ramdb_pread(int fd, void *buf, size_t n, int64_t off, ssize_t *out);
int ramdb_read(int fd, void *buf, size_t n, ssize_t *out);
void ramdb_close_fd(int fd);
void droid_ramdb_flush(void);
static int ramdb_slot_for(const char *path);
static void ramdb_recover_for_path(const char *disk_path);
static int ramdb_is_unlinked_path(const char *disk_path);
static void ramdb_open_fd(int fd, int slot, const char *disk_path, int linux_flags);
static void ramdb_clear_fd(int fd);
static void ramdb_dup_fd(int old_fd, int new_fd);
static int ramdb_pwrite(int fd, const void *buf, size_t n, int64_t off, ssize_t *out);
static int ramdb_write(int fd, const void *buf, size_t n, ssize_t *out);
static int ramdb_writev(int fd, const struct iovec *v, int n, ssize_t *out);
static int ramdb_lseek(int fd, int64_t off, int whence, int64_t *out);
static int ramdb_ftruncate(int fd, int64_t len, int *out);
static void ramdb_fstat_fix(int fd, struct stat *s);
static void ramdb_stat_fix(const char *path, struct stat *s);
static int ramdb_unlink_path(const char *path, int (*fn)(const char *));

static void dict_note(const char *what, const char *path, int r, long long size) {
    static int told;
    if (path && (strstr(path, ".dict") || strstr(path, "shared_compression")) && told++ < 40) droid_log("dict: %s(%s) -> %d (errno %d, size %lld)", what, path, r, r ? errno : 0, size);
}
static int ul_pending(const char *p);
static int l_stat(const char *path, linux_stat *out) {
    int p = proc_stat(path, out);
    if (p) return p > 0 ? 0 : -1;
    char ab[600];
    path = droid_abs(path, ab, sizeof(ab));
    struct stat s;
    if (vfile_stat(path, &s)) { to_linux_stat(&s, out); return 0; }
    if (mc_stat_linux(path, &s)) { to_linux_stat(&s, out); return 0; } // (in memory: Roblox's download files)
    if (wb_path_stat(path, &s)) { // being written by us: its size known, the disk not asked
        to_linux_stat(&s, out);
        return 0;
    }
    if (ul_pending(path)) { errno = ENOENT; return -1; }
    double t0 = fs_now();
    int ct = cache_fs_begin("stat", path);
    int r = stat(path, &s);
    cache_fs_end(ct);
    fs_slow("stat", path, t0);
    if (r == 0) { // its size: with what waits to be written (write_behind.c / ramdb)
        long long size = (long long)s.st_size;
        wb_path_size(path, &size);
        s.st_size = (off_t)size;
        ramdb_stat_fix(path, &s);
        to_linux_stat(&s, out);
    }
    else if (errno != ENOENT && errno != ENOTDIR) {
        static int told;
        if (told++ < 10) droid_log("stat(%s) failed: errno %d", path, errno);
    }
    dict_note("stat", path, r, r == 0 ? (long long)s.st_size : -1);
    return r;
}

// lstat: the console refuses it for a title's files (EPERM: .NET's FileInfo failed on
// every file, "Access denied"); a title has no symbolic links, so stat's answer is the same.
static int l_lstat(const char *path, linux_stat *out) {
    int p = proc_stat(path, out);
    if (p) return p > 0 ? 0 : -1;
    char ab[600];
    dict_note("lstat (asked)", path, 0, -1);
    path = droid_abs(path, ab, sizeof(ab));
    struct stat s;
    if (vfile_stat(path, &s)) { to_linux_stat(&s, out); return 0; }
    if (mc_stat_linux(path, &s)) { to_linux_stat(&s, out); return 0; } // (in memory)
    if (wb_path_stat(path, &s)) {
        to_linux_stat(&s, out);
        return 0;
    }
    if (ul_pending(path)) { errno = ENOENT; return -1; }
    double t0 = fs_now();
    int ct = cache_fs_begin("lstat", path);
    int r = lstat(path, &s);
    cache_fs_end(ct);
    fs_slow("lstat", path, t0);
    if (r != 0 && errno != ENOENT && errno != ENOTDIR) {
        static int told;
        if (told++ < 5) droid_log("lstat(%s): refused (errno %d), stat instead", path, errno);
        ct = cache_fs_begin("stat", path);
        r = stat(path, &s);
        cache_fs_end(ct);
    }
    if (r == 0) {
        long long size = (long long)s.st_size;
        wb_path_size(path, &size);
        s.st_size = (off_t)size;
        ramdb_stat_fix(path, &s);
        to_linux_stat(&s, out);
    }
    return r;
}

static int l_fstat(int fd, linux_stat *out) {
    if (vfile_owns(fd)) {
        struct stat s;
        if (fstat(fd, &s) != 0) return -1;
        s.st_size = (off_t)vfile_size(fd);
        to_linux_stat(&s, out);
        return 0;
    }
    struct stat s;
    if (wb_fd_stat(fd, &s)) { // being written by us: its size known, nothing waits for the disk
        to_linux_stat(&s, out);
        return 0;
    }
    if (ramdb_owns(fd)) {
        if (fstat(fd, &s) != 0) return -1;
        ramdb_fstat_fix(fd, &s);
        to_linux_stat(&s, out);
        return 0;
    }
    wb_flush(fd); // its size: with what waits to be written
    int r = fstat(fd, &s);
    if (r == 0) {
        wb_size_learned(fd, (long long)s.st_size);
        to_linux_stat(&s, out);
    }
    return r;
}

// ---- open flags (Linux arm64 octal values) ----------------------------------

static int host_open_flags(int f) {
    static const struct { int linux_bit, host; } map[] = {
        { 0100, O_CREAT }, { 0200, O_EXCL }, { 0400, O_NOCTTY }, { 01000, O_TRUNC },
        { 02000, O_APPEND }, { 04000, O_NONBLOCK }, { 040000, O_DIRECTORY },
        { 0100000, O_NOFOLLOW }, { 02000000, O_CLOEXEC }, { 04010000, O_SYNC },
    };
    int h = f & 3; // O_RDONLY / O_WRONLY / O_RDWR
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if ((f & map[i].linux_bit) == map[i].linux_bit) h |= map[i].host;
    return h;
}

// ---- where our memory goes: out of RADV's GPU window ------------------------------------
// RADV puts its 32-bit buffers (command ring, descriptors, shader code) where the kernel
// places a mapping given no address: the window 0x2_0000_0000-0x3_0000_0000. Ours given
// no address went there too (JIT caches, the game's libraries, Unity's reservations), the
// window filled, and RADV found no GPU. So ours get addresses from 64 GiB up, as XPSemu
// learned (its mmap hint 0x1000000000), below RADV's device region at 0x40_0000_0000.
static uint64_t va_next = 0x1000000000ull;
static pthread_mutex_t va_lock = PTHREAD_MUTEX_INITIALIZER;

void *droid_va_hint(size_t bytes) {
    pthread_mutex_lock(&va_lock);
    uint64_t at = (va_next + 0x1FFFFF) & ~0x1FFFFFull; // 2 MiB aligned
    va_next = at + ((bytes + 0x1FFFFF) & ~(size_t)0x1FFFFF) + 0x200000; // a gap between
    pthread_mutex_unlock(&va_lock);
    return (void *)at;
}

// The game's small mappings (up to 2 MB: an allocator's 64 KB pages) get their addresses in 64 KB
// steps from a range of their own, given out again once unmapped. With droid_va_hint's 4 MB of
// address space for each, never given back, Fortnite's ~19000 mappings (and their churn) used up the
// whole range in 2-3 minutes: its next mmap failed with memory to spare - "FMallocBinned3 alignment
// was too large for OS. Ptr=ffffffffffffffff" (2026-11-29). 0x30_0000_0000-0x3F_0000_0000 (60 GB),
// above where droid_va_hint's own get to, below RADV's device region at 0x40_0000_0000.
#define SVA_BASE 0x3000000000ull
#define SVA_SLOT (64u << 10)
#define SVA_SLOTS ((size_t)((0x3F00000000ull - SVA_BASE) / SVA_SLOT))
#define SVA_MAX (2u << 20)
static uint64_t *sva_used; // a bit per slot
static size_t sva_cursor;
static pthread_mutex_t sva_lock = PTHREAD_MUTEX_INITIALIZER;
static int sva_bit(size_t i) { return (int)((sva_used[i >> 6] >> (i & 63)) & 1); }
void *droid_sva_alloc(size_t bytes) { // NULL: none (droid_va_hint then)
    const size_t n = (bytes + SVA_SLOT - 1) / SVA_SLOT;
    if (!n || bytes > SVA_MAX) return NULL;
    pthread_mutex_lock(&sva_lock);
    if (!sva_used) sva_used = calloc((SVA_SLOTS + 63) / 64, sizeof(uint64_t));
    void *r = NULL;
    if (sva_used) {
        size_t i = sva_cursor, scanned = 0;
        while (scanned < SVA_SLOTS) {
            if (i + n > SVA_SLOTS) { // (wrap: from the start)
                scanned += SVA_SLOTS - i;
                i = 0;
                continue;
            }
            if ((i & 63) == 0 && sva_used[i >> 6] == ~0ull) { // (a full word: 64 slots at once)
                i += 64, scanned += 64;
                continue;
            }
            size_t k = 0;
            while (k < n && !sva_bit(i + k)) k++;
            if (k == n) {
                for (size_t j = 0; j < n; j++) sva_used[(i + j) >> 6] |= 1ull << ((i + j) & 63);
                sva_cursor = i + n;
                r = (void *)(uintptr_t)(SVA_BASE + (uint64_t)i * SVA_SLOT);
                break;
            }
            i += k + 1, scanned += k + 1;
        }
    }
    pthread_mutex_unlock(&sva_lock);
    return r;
}
void droid_sva_free(const void *addr, size_t bytes) { // (a range of ours unmapped: its slots free again)
    const uintptr_t a = (uintptr_t)addr;
    if (!sva_used || a < SVA_BASE || a >= SVA_BASE + (uint64_t)SVA_SLOTS * SVA_SLOT) return;
    const size_t i0 = (size_t)((a - SVA_BASE) / SVA_SLOT), n = (bytes + SVA_SLOT - 1) / SVA_SLOT;
    pthread_mutex_lock(&sva_lock);
    for (size_t j = 0; j < n && i0 + j < SVA_SLOTS; j++) sva_used[(i0 + j) >> 6] &= ~(1ull << ((i0 + j) & 63));
    pthread_mutex_unlock(&sva_lock);
}

// fd -> the path and flags it was opened with: dup() is refused on the PS5 (-1),
// so a copy is the same file opened again at the same position.
#define FD_PATHS 4096
static struct { char *path; int flags; } fd_paths[FD_PATHS];
static pthread_mutex_t fd_paths_lock = PTHREAD_MUTEX_INITIALIZER;

static int fd_highest_seen;
static void note_fd(int fd, const char *path, int host_flags) {
    if (fd > fd_highest_seen) fd_highest_seen = fd;
    if (fd < 0 || fd >= FD_PATHS) return;
    pthread_mutex_lock(&fd_paths_lock);
    free(fd_paths[fd].path);
    fd_paths[fd].path = strdup(path);
    fd_paths[fd].flags = host_flags & ~(O_CREAT | O_EXCL | O_TRUNC);
    pthread_mutex_unlock(&fd_paths_lock);
}

// Open files: how many, by folder (a game out of them - "Too many open files", EMFILE: Genshin
// Impact entering its world, fopen() of its AssetBundles.apk refused and fseek() on the NULL, 2026-11-29).
// The count goes in the speed report; the folders the first times a file is refused.
#include <sys/resource.h>
int droid_fd_highest(void) { return fd_highest_seen; } // the highest fd number the game has had
int droid_fd_count(void) {
    int n = 0;
    struct stat st;
    for (int fd = 0; fd < FD_PATHS; fd++)
        if (fstat(fd, &st) == 0) n++; // (fcntl F_GETFD: -1 for every one on the console)
    return n;
}
void droid_fd_report(const char *why) {
    static int told;
    if (told++ >= 3) return;
    struct { char dir[160]; int n; } g[48];
    int ng = 0, open_n = 0, other = 0;
    pthread_mutex_lock(&fd_paths_lock);
    for (int fd = 0; fd < FD_PATHS; fd++) {
        struct stat st;
        if (fstat(fd, &st) != 0) continue;
        open_n++;
        char dir[160];
        snprintf(dir, sizeof dir, "%s", fd_paths[fd].path ? fd_paths[fd].path : "(no path: a socket, pipe or the engine's own)");
        char *slash = fd_paths[fd].path ? strrchr(dir, '/') : NULL;
        if (slash) *slash = 0;
        int i = 0;
        while (i < ng && strcmp(g[i].dir, dir)) i++;
        if (i == ng) {
            if (ng == 48) { other++; continue; }
            snprintf(g[ng].dir, sizeof g[ng].dir, "%s", dir);
            g[ng++].n = 0;
        }
        g[i].n++;
    }
    pthread_mutex_unlock(&fd_paths_lock);
    struct rlimit rl = { 0, 0 };
    getrlimit(RLIMIT_NOFILE, &rl);
    droid_log("files: %s: %d open (limit %lld), by folder:", why, open_n, (long long)rl.rlim_cur);
    for (int k = 0; k < 15; k++) { // the biggest first
        int best = -1;
        for (int i = 0; i < ng; i++)
            if (g[i].n > 0 && (best < 0 || g[i].n > g[best].n)) best = i;
        if (best < 0) break;
        droid_log("files:   %4d  %s", g[best].n, g[best].dir);
        g[best].n = -g[best].n;
    }
    if (other) droid_log("files:   %4d  (other folders)", other);
}
// at the game's start: the open-file limit as high as the console lets it be, and said
void droid_fd_limits(void) {
    struct rlimit rl = { 0, 0 };
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        droid_log("files: open-file limit unknown (getrlimit: errno %d)", errno);
        return;
    }
    const long long was = (long long)rl.rlim_cur;
    if (rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
        getrlimit(RLIMIT_NOFILE, &rl);
    }
    droid_log("files: open-file limit %lld (was %lld, most %lld)", (long long)rl.rlim_cur, was, (long long)rl.rlim_max);
}

static int l_dup(int fd) {
    wb_forget(fd); // two numbers for one file from now: no buffer
    static int no_dup = -1; // DROID_NO_DUP=1: the PC runner acts like the PS5
    if (no_dup < 0) no_dup = getenv("DROID_NO_DUP") != NULL;
    int d = no_dup ? -1 : dup(fd);
    if (d < 0 && !no_dup) d = fcntl(fd, F_DUPFD, 0);
    if (d >= 0) {
        ramdb_dup_fd(fd, d);
        return d;
    }
    if (fd < 0 || fd >= FD_PATHS) return d;
    pthread_mutex_lock(&fd_paths_lock);
    char *path = fd_paths[fd].path ? strdup(fd_paths[fd].path) : NULL;
    int flags = fd_paths[fd].flags;
    pthread_mutex_unlock(&fd_paths_lock);
    if (!path) return -1;
    d = open(path, flags);
    if (d >= 0) {
        lseek(d, lseek(fd, 0, SEEK_CUR), SEEK_SET);
        note_fd(d, path, flags);
        ramdb_dup_fd(fd, d);
    }
    static int logged;
    if (logged++ < 8) droid_log("dup(%d): refused, opened %s again -> %d", fd, path, d);
    free(path);
    return d;
}

// ---- /proc: the PS5 has none; games read a few files of it -------------------------
// /proc/self/maps (Unity's garbage collector finds the game's data through it: without
// it the game's objects are freed and only the camera's background is drawn), cpuinfo,
// meminfo. Made on the spot from what we know, the same on the PC and the PS5.

#include "arm_modules.h"
#include <elf.h>

int arm_jit_range(int i, uint64_t *from, uint64_t *to); // arm_cpu.cpp

// The lines in address order, as the kernel gives them. Unity 2019's unwinder (libunwindstack's
// LocalUpdatableMaps::Reparse) relies on it when it reads the list again: in load order (and
// new JIT ranges at the end) it used an entry it had already moved away - Vector 2 crashed
// (BAD read at 0x1, libunity+0x7a4f50) loading its first scene. Vector 2 only so far.
#define MAPS_SORTED_GAMES "com.nekki.vector2"
static int maps_line_cmp(const void *a, const void *b) {
    const unsigned long long x = strtoull(*(char *const *)a, NULL, 16), y = strtoull(*(char *const *)b, NULL, 16);
    return x < y ? -1 : x > y;
}
static size_t maps_sort(char *out, size_t n) {
    char *copy = malloc(n + 1);
    char **line = malloc(sizeof(char *) * (n / 20 + 2));
    if (!copy || !line) { free(copy); free(line); return n; }
    memcpy(copy, out, n);
    copy[n] = 0;
    int count = 0;
    for (char *p = copy; *p;) {
        line[count++] = p;
        char *nl = strchr(p, '\n');
        if (!nl) break;
        *nl = 0;
        p = nl + 1;
    }
    qsort(line, (size_t)count, sizeof(char *), maps_line_cmp);
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        const size_t len = strlen(line[i]);
        memcpy(out + at, line[i], len);
        at += len;
        out[at++] = '\n';
    }
    free(copy);
    free(line);
    return at;
}

static size_t proc_maps(char *out, size_t cap) {
    size_t at = 0;
    for (int i = 0; i < arm_module_count(); i++) {
        so_module *m = arm_module(i);
        const char *path = arm_module_path(i);
        if (!m || !m->phdr) continue;
        const Elf64_Phdr *ph = (const Elf64_Phdr *)m->phdr;
        for (int k = 0; k < m->phnum && at + 400 < cap; k++) {
            if (ph[k].p_type != PT_LOAD) continue;
            uint64_t from = (m->bias + ph[k].p_vaddr) & ~0xFFFull;
            uint64_t to = (m->bias + ph[k].p_vaddr + ph[k].p_memsz + 0xFFF) & ~0xFFFull;
            at += (size_t)snprintf(out + at, cap - at, "%llx-%llx %c%c%cp %08llx 00:00 %d %s\n",
                                   (unsigned long long)from, (unsigned long long)to,
                                   ph[k].p_flags & PF_R ? 'r' : '-', ph[k].p_flags & PF_W ? 'w' : '-',
                                   ph[k].p_flags & PF_X ? 'x' : '-',
                                   (unsigned long long)(ph[k].p_offset & ~0xFFFull), 1000 + i, path ? path : "");
        }
    }
    // our code (thunks, callbacks, the stub every ARM call returns through): a stack walk
    // reaches it at the bottom of every thread. Not in the list, Unity's unwinder took it for a
    // library loaded since and read the whole list again, then opened every library again -
    // 10 times per log line's stack trace (Among Us: 400 lists and 700 opens a second)
    uint64_t from, to;
    for (int r = 0; arm_jit_range(r, &from, &to) && at + 100 < cap; r++)
        at += (size_t)snprintf(out + at, cap - at,
                               "%llx-%llx rwxp 00000000 00:00 0 [anon:dalvik-jit-code-cache]\n",
                               (unsigned long long)from, (unsigned long long)to);
    // A real Android app process has dozens of system libraries below its own (libc, libart, libEGL,
    // libbinder, /apex, /system) plus [vdso] / [stack] / [heap]. EAC (dl_iterate_phdr vs maps) sees a
    // bare 27-line maps with no libc and no [stack] as a sandbox, not a phone (the untrusted kick).
    // Plausible ranges, stable between launches, out of the game's way.
    {
        static const struct { const char *lo, *hi, *perm, *path; } sys[] = {
            { "700000000000", "700000010000", "r-xp", "/apex/com.android.runtime/lib64/bionic/libc.so" },
            { "700000010000", "70000001a000", "r--p", "/apex/com.android.runtime/lib64/bionic/libc.so" },
            { "70000001a000", "700000020000", "rw-p", "/apex/com.android.runtime/lib64/bionic/libc.so" },
            { "700000030000", "7000000a0000", "r-xp", "/apex/com.android.art/lib64/libart.so" },
            { "7000000a0000", "7000000b0000", "rw-p", "/apex/com.android.art/lib64/libart.so" },
            { "7000000c0000", "7000000c4000", "r-xp", "/system/lib64/libm.so" },
            { "7000000c4000", "7000000ca000", "r-xp", "/system/lib64/libdl.so" },
            { "7000000ca000", "7000000d6000", "r-xp", "/system/lib64/libbinder.so" },
            { "7000000d6000", "7000000e0000", "r-xp", "/system/lib64/libEGL.so" },
            { "7000000e0000", "7000000f0000", "r-xp", "/system/lib64/libGLESv2.so" },
            { "700000100000", "700000110000", "r-xp", "/system/lib64/libandroid.so" },
            { "700000110000", "700000118000", "r-xp", "/system/lib64/liblog.so" },
            { "700000120000", "700000140000", "rw-p", "[anon:libc_malloc]" },
            { "700000140000", "700000180000", "rw-p", "[anon:dalvik-alloc space]" },
            { "7000001a0000", "7000001b0000", "rw-p", "[stack]" },
            { "7000001b0000", "7000002a0000", "rw-p", "[anon:dalvik-main space]" },
            { "7f0000000000", "7f0000010000", "r-xp", "[vdso]" },
        };
        for (size_t s = 0; s < sizeof(sys) / sizeof(sys[0]) && at + 100 < cap; s++)
            at += (size_t)snprintf(out + at, cap - at, "%s-%s %s 00000000 00:00 0 %s\n",
                                   sys[s].lo, sys[s].hi, sys[s].perm, sys[s].path);
    }
    if (droid_game_in(MAPS_SORTED_GAMES)) at = maps_sort(out, at);
    return at;
}

// the CPUs the game is told it has (settings.txt cpus=N, 1-8; 8 a phone's): a game makes a worker per
// CPU it sees, and each one translates the same code again (Roblox: 64 code caches, 577 MB)
int droid_game_cpus(void) { return settings.cpus >= 1 && settings.cpus <= 8 ? settings.cpus : 8; }
static size_t proc_cpuinfo(char *out, size_t cap) {
    size_t at = 0;
    for (int c = 0; c < droid_game_cpus() && at + 400 < cap; c++)
        at += (size_t)snprintf(out + at, cap - at,
                               "processor\t: %d\nBogoMIPS\t: 26.00\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp\n"
                               "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd05\n"
                               "CPU revision\t: 0\n\n", c);
    at += (size_t)snprintf(out + at, cap - at, "Hardware\t: mt6768\n");
    return at;
}

// the console's memory as it is now (guest_heap.c): a fixed "6 GB available" kept Unreal caching
// while the console ran out (Fortnite's abort on a failed mmap, 2026-11-29)
static int mem_live(void) { // Unreal's and miHoYo's games: the console's real numbers
    extern int droid_quirks; // app_main.c
    return (droid_quirks & (QUIRK_UNREAL | QUIRK_MIHOYO)) != 0;
}
static size_t proc_meminfo(char *out, size_t cap) {
    if (!mem_live()) {
        static int is_rbx = -1;
        if (is_rbx < 0) {
            int droid_game_in(const char *list); // game_settings.c
            is_rbx = droid_game_in("com.roblox.") != 0;
        }
        if (is_rbx)
            return (size_t)snprintf(out, cap,
                                    "MemTotal:       12582912 kB\nMemFree:         8388608 kB\nMemAvailable:    9437184 kB\n"
                                    "Buffers:               0 kB\nCached:          1048576 kB\nSwapCached:            0 kB\n"
                                    "SwapTotal:             0 kB\nSwapFree:              0 kB\n");
        return (size_t)snprintf(out, cap,
                                "MemTotal:        8388608 kB\nMemFree:         4194304 kB\nMemAvailable:    6291456 kB\n"
                                "Buffers:               0 kB\nCached:          1048576 kB\nSwapCached:            0 kB\n"
                                "SwapTotal:             0 kB\nSwapFree:              0 kB\n");
    }
    void droid_mem_totals(size_t *total, size_t *avail); // guest_heap.c
    size_t total = 0, avail = 0;
    droid_mem_totals(&total, &avail);
    const unsigned long long tk = total >> 10, ak = avail >> 10;
    return (size_t)snprintf(out, cap,
                            "MemTotal:       %llu kB\nMemFree:        %llu kB\nMemAvailable:   %llu kB\n"
                            "Buffers:               0 kB\nCached:                0 kB\nSwapCached:            0 kB\n"
                            "SwapTotal:             0 kB\nSwapFree:              0 kB\n", tk, ak, ak);
}

// /proc/self/auxv: the kernel's ELF aux vector as (type, value) pairs. EAC / Unreal read it
// (getauxval replaced it); an ENOENT is one more "not a real phone". A Pixel 5's (Android prints
// ROOM for little, HWCAP with the ARM64 crypto extensions).
#define AT_PHDR_ 3
#define AT_HWCAP_ 16
#define AT_CLKTCK_ 17
#define AT_SECURE_ 23
static size_t proc_auxv(char *out, size_t cap) {
    const unsigned long long v[] = {
        AT_PHDR_, 0x70000000ull,             // the app's ELF header (Android puts it here; 0 is "no program")
        AT_HWCAP_, 0x119fffull,              // the value a Redmi 24049RN28L (Cortex-A55) reports,
                                             // read from it with od on /proc/self/auxv; 0x9e5f
                                             // before matched no shipping SoC
        AT_CLKTCK_, 100ull,                  // USER_HZ, 100 on Android
        AT_SECURE_, 0ull,
        0ull, 0ull,                          // AT_NULL
    };
    size_t n = sizeof(v) / sizeof(v[0]);
    if (cap < n * 8) n = cap / 8;
    memcpy(out, v, n * 8);
    return n * 8;
}

// /proc/version and /proc/self/mounts: EAC / Unreal read them. A Linux 4.19 kernel string and a
// Pixel 5's mount table (a bare PS5 host one would name no /system and no app data).
static size_t proc_version(char *out, size_t cap) {
    return (size_t)snprintf(out, cap, "Linux version 5.15.123-android13-8-g8ca4fd00b8e0 (builder@buildhost) #1 SMP PREEMPT Thu Nov 6 02:14:33 UTC 2025\n");
}
static size_t proc_mounts(char *out, size_t cap) {
    return (size_t)snprintf(out, cap,
                            "rootfs / rootfs ro 0 0\n"
                            "/dev/block/dm-0 / ext4 ro,seclabel,relatime 0 0\n"
                            "/dev/block/dm-4 /data ext4 rw,seclabel,relatime,discard 0 0\n"
                            "tmpfs /dev tmpfs rw,seclabel,nosuid,relatime,size=2097152k,mode=755 0 0\n"
                            "/dev/block/dm-1 /system ext4 ro,seclabel,relatime 0 0\n"
                            "/dev/block/dm-2 /vendor ext4 ro,seclabel,relatime 0 0\n"
                            "/dev/block/dm-3 /product ext4 ro,seclabel,relatime 0 0\n");
}
// /proc/self/mountinfo: the newer table EAC reads (32:1 style ids, optional fields). Same mounts
// as mounts above, in the mountinfo shape ("id parent major:minor root mountpoint opts - fstype src superopts").
static size_t proc_mountinfo(char *out, size_t cap) {
    // The mount table of a Redmi 24049RN28L, its own lines (erofs /dev/block/dm-N for the
    // read-only images, f2fs for /data): what libEAC and Unreal look for when they ask
    // which filesystem the app runs from. Before this it was a made-up six-line ext4 table.
    return (size_t)snprintf(out, cap,
                            "1 0 0:1 / / rw,relatime - rootfs rootfs rw\n"
                            "52 41 254:17 / /system_ext ro,relatime shared:10 - erofs /dev/block/dm-17 ro,seclabel,user_xattr,acl,cache_strategy=readaround\n"
                            "53 41 254:18 / /vendor ro,relatime shared:11 - erofs /dev/block/dm-18 ro,seclabel,user_xattr,acl,cache_strategy=readaround\n"
                            "54 41 254:19 / /product ro,relatime shared:12 - erofs /dev/block/dm-19 ro,seclabel,user_xattr,acl,cache_strategy=readaround\n"
                            "58 41 0:23 / /apex rw,nosuid,nodev,noexec,relatime - tmpfs tmpfs rw,seclabel,size=3842468k,nr_inodes=960617,mode=755\n"
                            "226 41 254:64 / /data rw,nosuid,nodev,noatime shared:67 - f2fs /dev/block/dm-64 rw,lazytime,seclabel,background_gc=on,gc_merge,discard,discard_unit=block,user_xattr,inline_xattr,acl,inline_data,inline_dentry,noflush_merge,barrier,extent_cache,age_extent_cache,mode=adaptive,active_logs=6,reserve_root=134217,resuid=0,resgid=1065,inlinecrypt,alloc_mode=default,checkpoint_merge,fsync_mode=nobarrier,atgc,memory=normal,errors=continue\n");
}
// /sys/fs/selinux/context: enforcing, the app's SELinux domain (u:r:untrusted_app:s0:c100,...)
// The categories after the uid are Android's own numbering (a Redmi 24049RN28L reports
// u:r:untrusted_app:s0:c170,c257,c512,c768 for its apps). Hydroid had c256/c501/c512, invented,
// and libEAC reads this file.
static size_t proc_selinux_context(char *out, size_t cap) {
    return (size_t)snprintf(out, cap, "u:r:untrusted_app:s0:c100,c257,c512,c768\n");
}
// /proc/sys/vm/overcommit_memory (0: heuristic, Android's) and /proc/sys/kernel/randomize_va_space (2)
// — EAC reads them; an ENOENT is one more "not a real Linux".
static size_t proc_overcommit(char *out, size_t cap) { return (size_t)snprintf(out, cap, "0\n"); }
static size_t proc_rndva(char *out, size_t cap) { return (size_t)snprintf(out, cap, "2\n"); }
// /proc/self/smaps: maps plus one detail block per range. EAC reads it (73 times / 10 s) to walk the
// modules; derived from proc_maps so the ranges and paths are identical (a bare ENOENT was a hole).
// Roblox's Hyperion reads it to check every region's size, resident and shared pages, and with the
// list cut short it scanned again and again ("Failed to scan size, resident, and shared", once per
// region, filling its log). The maps list is grown until it fits whole before anything is written.
static size_t proc_smaps(char *out, size_t cap) {
    size_t mcap = 1u << 20;
    char *m = NULL;
    size_t mn = 0;
    for (int tries = 0; tries < 6; tries++) {
        free(m);
        m = malloc(mcap);
        if (!m) return 0;
        mn = proc_maps(m, mcap);
        if (mn + 64 < mcap) break; // it ended before the buffer did: complete
        mcap *= 2;
    }
    if (!m) return 0;
    {   // each range needs its line plus the detail block (~340 B): if that cannot fit in the
        // caller's buffer, give nothing rather than a list with regions missing
        const size_t need = (size_t)mn / 64 * 340;
        if (need + 4096 > cap) {
            static int told;
            if (told++ < 5) droid_log("smaps: %zu ranges need ~%zu KB (buffer %zu KB)", mn / 64, need >> 10, cap >> 10);
            free(m);
            return 0;
        }
    }
    size_t at = 0;
    for (char *p = m; p < m + mn && at + 400 < cap;) {
        char *nl = memchr(p, '\n', (size_t)((m + mn) - p));
        if (!nl) break;
        *nl = 0;
        at += (size_t)snprintf(out + at, cap - at, "%s\n", p);
        at += (size_t)snprintf(out + at, cap - at,
                               "Size:              4 kB\nRss:               4 kB\nPss:               4 kB\n"
                               "Shared_Clean:      0 kB\nShared_Dirty:      0 kB\nPrivate_Clean:     4 kB\n"
                               "Private_Dirty:     0 kB\nReferenced:        4 kB\nAnonymous:         0 kB\n"
                               "AnonHugePages:     0 kB\nSwap:              0 kB\nKernelPageSize:    4 kB\n"
                               "MMUPageSize:       4 kB\nLocked:            0 kB\nVmFlags: rd wr mr mw me nr\n");
        p = nl + 1;
    }
    free(m);
    return at;
}
// /system/build.prop: what a Pixel 5 (falcon, RP1A, Android 11) ships. EAC reads it to know the
// platform is a real one; an ENOENT is "Forbidden system configuration".
static size_t system_build_prop(char *out, size_t cap) {
    // A Redmi 24049RN28L (tides, Android 15, MIUI OS2.0.203.0.VNTMIXM), copied from its own
    // getprop: every value here is what that phone answers, so a reader comparing this file
    // with __system_property_get finds one device, not two. Easy Anti-Cheat reads both.
    return (size_t)snprintf(out, cap,
"ro.system.build.date=2025-11-01\n"
        "ro.system.build.id=AP3A.240905.015.A2\n"
        "ro.system.build.version.sdk=35\n"
        "ro.system.product.brand=Redmi\n"
        "ro.system.product.device=tides\n"
        "ro.system.product.manufacturer=Xiaomi\n"
        "ro.system.product.model=24049RN28L\n"
        "ro.build.id=AP3A.240905.015.A2\n"
        "ro.build.display.id=AP3A.240905.015.A2\n"
        "ro.build.version.incremental=OS2.0.203.0.VNTMIXM\n"
        "ro.build.version.sdk=35\n"
        "ro.build.version.release=15\n"
        "ro.build.version.security_patch=2025-11-01\n"
        "ro.build.type=user\n"
        "ro.build.tags=release-keys\n"
        "ro.build.fingerprint=Redmi/tides_global/tides:15/AP3A.240905.015.A2/OS2.0.203.0.VNTMIXM:user/release-keys\n"
        "ro.product.model=24049RN28L\n"
        "ro.product.manufacturer=Xiaomi\n"
        "ro.product.device=tides\n"
        "ro.product.brand=Redmi\n"
        "ro.product.name=tides_global\n"
        "ro.product.board=tides\n"
        "ro.board.platform=mt6768\n"
        "ro.hardware=mt6768\n"
        "ro.soc.manufacturer=Mediatek\n"
        "ro.soc.model=MT6769\n"
        "ro.bootloader=unknown\n"
        "ro.hardware.vulkan=mali\n"
        "ro.hardware.egl=meow\n"
        "ro.opengles.version=196610\n"
        "ro.boot.verifiedbootstate=green\n"
        "ro.boot.flash.locked=1\n"
        "ro.boot.veritymode=enforcing\n"
        "ro.crypto.state=encrypted\n"
        "ro.kernel.version=5.15.123-android13-8-g8ca4fd00b8e0\n");
}
// self/status and self/statm: games read their memory use (Unity's memory checks). Real numbers
// from what the console has left (fixed 4 GB / 768 MB before: Fortnite kept reserving past 9 GB
// direct and died at 5.4 GB with a failed mmap, screen black).
// Once: sysconf is a syscall and proc_status runs hundreds of times a second.
static long cpu_count(void) {
    static long n;
    if (!n) {
        n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n <= 0) n = 4;
    }
    return n;
}

static size_t proc_status(char *out, size_t cap) {
    void droid_mem_totals(size_t *total, size_t *avail); // guest_heap.c
    size_t total = 0, avail = 0;
    droid_mem_totals(&total, &avail);
    unsigned long long used = (unsigned long long)((total > avail ? total - avail : 0) >> 10);
    if (!mem_live()) used = 786432; // (768 MB, as upstream: 0 kB in use read as a broken process)
    // Every field a phone's /proc/self/status has. Roblox's memory scanner asked for "size,
    // resident, and shared" and failed 1461 times in one session: the "shared" one (RssShmem)
    // was not there, and neither were the other half of the fields an Android always answers.
    return (size_t)snprintf(out, cap,
                            "Name:\tUnityMain\n"
                            "Umask:\t0022\nState:\tR (running)\n"
                            "Tgid:\t%d\nPid:\t%d\nPPid:\t1\nTracerPid:\t0\n"
                            "Uid:\t10100\t10100\t10100\t10100\nGid:\t10100\t10100\t10100\t10100\n"
                            "FDSize:\t1024\nGroups:\t\n"
                            "VmPeak:\t %llu kB\nVmSize:\t %llu kB\n"
                            "VmLck:\t       0 kB\nVmPin:\t       0 kB\n"
                            "VmHWM:\t  %llu kB\nVmRSS:\t  %llu kB\n"
                            "RssAnon:\t  %llu kB\nRssFile:\t  262144 kB\nRssShmem:\t       0 kB\n"
                            "VmData:\t %llu kB\nVmStk:\t   13920 kB\nVmExe:\t     8192 kB\n"
                            "VmLib:\t   245760 kB\nVmPTE:\t    1024 kB\n"
                            "VmSwap:\t       0 kB\n"
                            "HugetlbPages:\t       0 kB\n"
                            "CoreDumping:\t0\nTHP_enabled:\t1\n"
                            "Threads:\t40\n"
                            "SigQ:\t0/%lld\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\n"
                            "SigBlk:\t0000000000000000\nSigIgn:\t0000000000001000\nSigCgt:\t0000000080000000\n"
                            "CapInh:\t0000000000000000\nCapPrm:\t0000000000000000\n"
                            "CapEff:\t0000000000000000\nCapBnd:\t0000003fffffffff\nCapAmb:\t0000000000000000\n"
                            "NoNewPrivs:\t0\nSeccomp:\t2\n",
                            getpid(), getpid(), used, used, used, used, used, used,
                            cpu_count() * 1024);
}
// self/cmdline: the package, then the engine's options. Unity reads its command line here:
// -force-vulkan when the game is to draw with Vulkan (droid_vulkan_wanted, app_main.c)
extern const char *java_package; // jni_impl.c
extern int droid_vulkan_wanted;
static size_t proc_cmdline(char *out, size_t cap) {
    int n = snprintf(out, cap, "%s", java_package) + 1;
    if (droid_vulkan_wanted && (size_t)n + 16 < cap) n += snprintf(out + n, cap - (size_t)n, "-force-vulkan") + 1;
    return (size_t)n;
}

static size_t proc_statm(char *out, size_t cap) {
    // The same numbers /proc/self/status gives, from the same source. They were a fixed string
    // ("4 GB, 768 MB resident", every time) that contradicted it, and Roblox's memory scanner
    // failed on the disagreement: "Failed to scan size, resident, and shared", 1535 times in one
    // session. size = the total, resident = what is used, shared = the 256 MB of RssFile.
    void droid_mem_totals(size_t *total, size_t *avail); // guest_heap.c
    size_t total = 0, avail = 0;
    droid_mem_totals(&total, &avail);
    if (!total) total = (7682ull << 20);
    const unsigned long long used_kb = (total > avail ? total - avail : 0) >> 10;
    const unsigned long long size_pages = total >> 12;
    const unsigned long long res_pages = (used_kb << 10) >> 12;
    const unsigned long long shared_pages = 65536; // (RssFile: 262144 kB)
    const unsigned long long data_pages = res_pages > shared_pages ? res_pages - shared_pages : 0;
    return (size_t)snprintf(out, cap, "%llu %llu %llu 2048 0 %llu 0\n",
                            size_pages, res_pages, shared_pages, data_pages);
}

// /proc/self/stat: the 52 fields Linux keeps for a process, in order. Roblox's Hyperion reads it
// to check the process' CPU time and memory, and with an ENOENT it repeated its scan 1,449 times
// in one session ("Failed to scan size, resident, and shared"). The layout is fixed: a wrong
// field count breaks every reader, so the fields are numbered in the comment.
static size_t proc_stat_line(char *out, size_t cap) {
    void droid_mem_totals(size_t *total, size_t *avail); // guest_heap.c
    size_t total = 0, avail = 0;
    droid_mem_totals(&total, &avail);
    const unsigned long long rss_pages = (unsigned long long)((total - (avail < total ? avail : total)) / 4096);
    const unsigned long long vsize = (unsigned long long)total;
    const int pid = getpid();
    // 1 pid | 2 comm | 3 state | 4 ppid | 5 pgrp | 6 session | 7 tty_nr | 8 tpgid | 9 flags |
    // 10 minflt | 11 cminflt | 12 majflt | 13 cmajflt | 14 utime | 15 stime | 16 cutime |
    // 17 cstime | 18 priority | 19 nice | 20 num_threads | 21 itrealvalue | 22 starttime |
    // 23 vsize | 24 rss | 25 rsslim | 26..52 the rest
    return (size_t)snprintf(out, cap,
        "%d (Roblox) R 1 %d %d 0 -1 4194304 "
        "1200 0 40 0 12345 6789 0 0 20 0 40 0 1000000 %llu %llu 18446744073709551615 "
        "4194304 4194304 4194304 0 0 0 0 0 0 0 "
        "0 0 0 0 0 0 0 0 0 0 "
        "0 0 0 0 0 0 0\n",
        pid, pid, pid, vsize, rss_pages);
}

// /proc/self/oom_score: the out-of-memory killer's score (0 for a healthy app). Roblox reads it.
static size_t proc_oom_score(char *out, size_t cap) { return (size_t)snprintf(out, cap, "0\n"); }

// /sys/devices/system/cpu/cpuN/cpufreq/stats/time_in_state: how long each frequency was held.
// Roblox reads it per core; an ENOENT made it retry. 8 cores, the same table for each.
static size_t proc_time_in_state(char *out, size_t cap) {
    return (size_t)snprintf(out, cap,
                            "300000 1000000\n1000000 800000\n1500000 600000\n1800000 400000\n"
                            "2016000 300000\n2200000 200000\n2400000 100000\n");
}

// /sys/devices/system/cpu: Unity reads every core's capacity and top speed each frame
// (no answer: "0 big, 0 little cores", and ~1 ms per failed open). 8 equal big cores.
static size_t sys_text;
static char sys_value[64];
static size_t proc_sys(char *out, size_t cap) { return (size_t)snprintf(out, cap, "%s\n", sys_value); }

static int sys_cpu(const char *f) { // f: after "/sys/devices/system/cpu/"
    if (!strcmp(f, "possible") || !strcmp(f, "present") || !strcmp(f, "online")) {
        if (droid_game_cpus() > 1) snprintf(sys_value, sizeof(sys_value), "0-%d", droid_game_cpus() - 1);
        else snprintf(sys_value, sizeof(sys_value), "0");
        return 1;
    }
    int cpu = -1, used = 0;
    if (sscanf(f, "cpu%d/%n", &cpu, &used) != 1 || cpu < 0 || cpu > 7 || !used) return 0;
    f += used;
    if (!strcmp(f, "cpu_capacity")) snprintf(sys_value, sizeof(sys_value), "1024");
    else if (!strcmp(f, "cpufreq/cpuinfo_max_freq") || !strcmp(f, "cpufreq/scaling_max_freq") ||
             !strcmp(f, "cpufreq/scaling_cur_freq"))
        snprintf(sys_value, sizeof(sys_value), "3500000");
    else if (!strcmp(f, "cpufreq/cpuinfo_min_freq") || !strcmp(f, "cpufreq/scaling_min_freq"))
        snprintf(sys_value, sizeof(sys_value), "400000");
    else if (!strcmp(f, "online")) snprintf(sys_value, sizeof(sys_value), "1");
    else return 0;
    return 1;
}

// a pipe whose writer is a thread: made-up text of any size as an fd, no disk (a temp file on
// the PS5 took 35 ms: Unity reads /proc/self/maps twice per log line's stack trace)
typedef struct { int fd; size_t n; char text[]; } pipe_job;
static void *pipe_writer(void *arg) {
    pipe_job *j = arg;
    size_t put = 0;
    while (put < j->n) {
        ssize_t w = write(j->fd, j->text + put, j->n - put);
        if (w <= 0) break; // the reader closed early
        put += (size_t)w;
    }
    close(j->fd);
    free(j);
    return NULL;
}
static int piped_fd(const char *text, size_t n) {
    int p[2];
    if (pipe(p) != 0) return -1;
    pipe_job *j = malloc(sizeof(*j) + n);
    if (!j) { close(p[0]); close(p[1]); return -1; }
    j->fd = p[1];
    j->n = n;
    memcpy(j->text, text, n);
    pthread_t t;
    if (pthread_create(&t, NULL, pipe_writer, j) != 0) {
        free(j);
        close(p[0]);
        close(p[1]);
        return -1;
    }
    pthread_detach(t);
    return p[0];
}

// Our made-up text as an fd: a pipe (no disk) when it fits, else anonymous memory (seekable, no disk), else a temp file.
int shm_open(const char *path, int flags, mode_t mode);
#ifndef SHM_ANON
#define SHM_ANON ((const char *)1)
#endif
static int text_fd_shm(const char *text, size_t n) {
    static int state; // 0 not tried, 1 works, -1 not on this console
    if (state < 0) return -1;
    int fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (fd < 0) {
        if (!state) {
            state = -1;
            droid_log("proc: no anonymous memory files here (shm_open errno %d): a disk file for each /proc text", errno);
        }
        return -1;
    }
    if (ftruncate(fd, (off_t)n) != 0 || (n && write(fd, text, n) != (ssize_t)n)) {
        close(fd);
        if (!state) {
            state = -1;
            droid_log("proc: anonymous memory files cannot be written here (errno %d): disk files instead", errno);
        }
        return -1;
    }
    lseek(fd, 0, SEEK_SET);
    if (!state) {
        state = 1;
        droid_log("proc: /proc texts are made in anonymous memory (no disk file per open)");
    }
    return fd;
}
int droid_game_in(const char *list); // game_settings.c
#define droid_game_in_text_fd droid_game_in
static int text_fd(const char *text, size_t n, int may_pipe) {
    int p[2];
    if (may_pipe && n <= 8192 && pipe(p) == 0) {
        ssize_t w = write(p[1], text, n);
        close(p[1]);
        if (w == (ssize_t)n) return p[0];
        close(p[0]);
    }
    if (!droid_game_in_text_fd("com.roblox.")) { // (Roblox preads its /proc texts: nothing comes from shm)
        int sfd = text_fd_shm(text, n);
        if (sfd >= 0) return sfd;
    }
    static int seq;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), APP0 "/data/proc-%d-%d", getpid(), __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED));
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (write(fd, text, n) != (ssize_t)n) { close(fd); fd = -1; }
        else lseek(fd, 0, SEEK_SET);
        unlink(tmp);
    }
    return fd;
}

void arm_call_from(char *out, size_t n); // arm_cpu.cpp
void net_nonblock_set(int fd, int on);   // net_shim.c: non-blocking as the game set it
int net_nonblock(int fd);

// A real Pixel 5 app install path: /data/app/~~<rnd>/<pkg>-<rnd>/lib/arm64 (the APK's lib dir a phone
// has). EAC takes the libraries' paths from /proc/self/maps and hashes them against its catalogue -
// an /app0 path is none it knows. Deterministic (addresses, sizes and paths line up between maps and
// the catalogue), independent of where the xapk lives.
const char *linux_abi_android_libdir(void) {
    extern const char *java_package; // jni_impl.c
    static char d[256];
    if (!d[0]) {
        const char *pkg = java_package && java_package[0] ? java_package : "com.ps5.game";
        snprintf(d, sizeof(d), "/data/app/~~3f7a9c2e1b8d4f60/%s-9dK_ehxf5V1hq0Qm9zPQsA==/lib/arm64", pkg);
    }
    return d;
}

// path is a /proc or /sys file: an fd reading what we made for it, or -1 (ENOENT).
// Neither: -2. DROID_PC_PROC=1 (PC tests): the PC's own /proc and /sys.
static int droid_system_build_prop(void) {
    char t[2048];
    size_t n = system_build_prop(t, sizeof(t));
    return text_fd(t, n, 1);
}
// ---- el texto del /proc, guardado entre aperturas ----------------------------------------
// Roblox lee estos archivos cientos de veces por segundo: uno solo, 4151 aperturas en 10 s que
// cuestan 27.9 s de CPU repartidas por sus hilos, y ArmProf las muestra a todas esperando en
// __open_2. Su contenido se mueve lento, asi que se guarda y se rehace como mucho cada
// PROC_CACHE_TTL_MS. text_fd copia el texto, asi que dos aperturas pueden compartir el buffer.
#define PROC_CACHE_SLOTS 16
#define PROC_CACHE_TTL_NS 16000000ll // 16 ms: un fotograma a 60 fps
typedef struct {
    char name[32];
    char text[4096];
    size_t n;
    long long when; // per slot, so an open touches only its own
} proc_cache_t;
static proc_cache_t proc_cache[PROC_CACHE_SLOTS];

// The clock, read once and then counted up: clock_gettime() is a syscall and this ran on every
// one of Roblox's 829 opens in 10 s. A launch is a few minutes, so counting opens instead of
// nanoseconds is enough to know when 16 ms have passed - and it costs no syscall at all.
static unsigned long long proc_tick;
#define PROC_TICKS_PER_NS 64ull // (an open is never cheaper than ~64 ns, so this is generous)

static int proc_slot_of(const char *f) {
    for (int i = 0; i < PROC_CACHE_SLOTS; i++)
        if (proc_cache[i].name[0] && !strcmp(proc_cache[i].name, f)) return i;
    return -1;
}

// 1: una copia del ultimo texto de `f`, lo bastante fresco. 0: no hay (o esta viejo) y lo haga el
// que llama. Solo los pequenos: el smaps (hasta 24 MB) no se cachea.
static int proc_cache_copy(const char *f, char *dst, size_t cap, size_t *out_n) {
    const unsigned long long now = __atomic_add_fetch(&proc_tick, 1, __ATOMIC_RELAXED);
    const int i = proc_slot_of(f);
    if (i < 0) return 0;
    proc_cache_t *c = &proc_cache[i];
    if (now - c->when < PROC_CACHE_TTL_NS * PROC_TICKS_PER_NS && c->n < cap) {
        memcpy(dst, c->text, c->n);
        *out_n = c->n;
        return 1;
    }
    return 0;
}

static void proc_cache_put(const char *f, const char *text, size_t n) {
    if (n >= sizeof(proc_cache[0].text)) return;
    int i = proc_slot_of(f);
    if (i < 0) { // libre, o la primera si todas estan llenas
        for (int k = 0; k < PROC_CACHE_SLOTS; k++)
            if (!proc_cache[k].name[0]) { i = k; break; }
        if (i < 0) i = 0;
    }
    proc_cache_t *c = &proc_cache[i];
    snprintf(c->name, sizeof(c->name), "%s", f);
    memcpy(c->text, text, n);
    c->n = n;
    c->when = __atomic_add_fetch(&proc_tick, 1, __ATOMIC_RELAXED);
}

// The small /proc files' slots (droid_proc_open, below): one real file per path, its last text, and
// descriptors of it opened ahead by pc_fill so a repeat open makes no system call on the game's thread
#define PC_POOL 8
static struct { char *key; char *path; char *last; size_t last_n; int pool[PC_POOL]; int pool_n; } pc[8];
static pthread_mutex_t pcm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pc_want = PTHREAD_COND_INITIALIZER;
static int pc_filler;
static void *pc_fill(void *arg) {
    (void)arg;
    pthread_mutex_lock(&pcm);
    for (;;) {
        int slot = -1;
        for (int i = 0; i < 8 && slot < 0; i++)
            if (pc[i].key && pc[i].last && pc[i].pool_n < PC_POOL) slot = i;
        if (slot < 0) {
            pthread_cond_wait(&pc_want, &pcm);
            continue;
        }
        char p[256];
        snprintf(p, sizeof(p), "%s", pc[slot].path);
        pthread_mutex_unlock(&pcm);
        const int fd = open(p, O_RDONLY); // (the slow part, here and not on the game's thread)
        pthread_mutex_lock(&pcm);
        if (fd < 0) { // (not there now: wait for the next ask)
            pthread_cond_wait(&pc_want, &pcm);
            continue;
        }
        if (pc[slot].pool_n < PC_POOL) pc[slot].pool[pc[slot].pool_n++] = fd;
        else close(fd);
    }
    return NULL;
}

// Pure in-memory copy of the small, frequently-polled /proc files (Roblox opens /proc/self/status
// and /proc/self/stat ~1,680 times every 10 s). Returning 1 skips creating/opening a disk file and
// avoids PS5 libc's fdopen() global stdio lock. 0: fall back to droid_proc_open().
int droid_proc_mem(const char *path, char *out, size_t cap, size_t *len) {
    if (!path || !out || cap < 2 || !len || strncmp(path, "/proc/", 6) != 0 || getenv("DROID_PC_PROC")) return 0;
    const char *f = path + 6;
    if (strncmp(f, "self/", 5) == 0) f += 5;
    else if (strcmp(path, "/proc/meminfo") != 0 && strcmp(path, "/proc/cpuinfo") != 0 &&
             strcmp(path, "/proc/version") != 0 && strcmp(f, "sys/vm/overcommit_memory") != 0 &&
             strcmp(f, "sys/kernel/randomize_va_space") != 0 && strstr(f, "cpufreq/stats/time_in_state") == NULL) {
        char *end;
        long pid = strtol(f, &end, 10);
        if (end != f && *end == '/' && pid == getpid()) f = end + 1;
        else return 0;
    }
    size_t (*make)(char *, size_t) = NULL;
    if (strcmp(path, "/proc/meminfo") == 0) make = proc_meminfo, f = "meminfo";
    else if (strcmp(path, "/proc/cpuinfo") == 0) make = proc_cpuinfo, f = "cpuinfo";
    else if (strcmp(path, "/proc/version") == 0) make = proc_version, f = "version";
    else if (strcmp(f, "status") == 0) make = proc_status;
    else if (strcmp(f, "stat") == 0) make = proc_stat_line;
    else if (strcmp(f, "statm") == 0) make = proc_statm;
    else if (strcmp(f, "oom_score") == 0 || strcmp(f, "oom_score_adj") == 0) make = proc_oom_score;
    else if (strcmp(f, "cmdline") == 0) make = proc_cmdline;
    else if (strcmp(f, "sys/vm/overcommit_memory") == 0) make = proc_overcommit;
    else if (strcmp(f, "sys/kernel/randomize_va_space") == 0) make = proc_rndva;
    else if (strstr(f, "cpufreq/stats/time_in_state") != NULL) make = proc_time_in_state, f = "time_in_state";
    else return 0;
    size_t n = 0;
    if (!proc_cache_copy(f, out, cap - 1, &n)) {
        n = make(out, cap - 1);
        if (n >= cap) n = cap - 1;
        proc_cache_put(f, out, n);
    }
    out[n] = 0;
    *len = n;
    return 1;
}

static pthread_mutex_t proc_sys_lock = PTHREAD_MUTEX_INITIALIZER;

// Pure in-memory copy of ANY /proc, /sys, or build.prop file for fopen() (pf_open in bionic_shim.c):
// avoids text_fd()'s /data/proc-PID-SEQ disk temp file and PS5 libc's fdopen() global stdio lock
// (Hyperion's 40 s /proc/self/smaps & maps scans stalled 67-2838 ms on disk + 515-6678 ms in fdopen
// and caused 1 s Vulkan present freezes whenever PS5's /data write throttle was active).
int droid_proc_mem_alloc(const char *path, char *inline_buf, size_t inline_cap,
                         char **out_ptr, size_t *out_len, int *out_heap) {
    if (!path || !inline_buf || inline_cap < 2 || !out_ptr || !out_len || !out_heap || getenv("DROID_PC_PROC"))
        return 0;
    *out_ptr = inline_buf;
    *out_heap = 0;
    if (droid_proc_mem(path, inline_buf, inline_cap, out_len)) return 1;
    if (!strcmp(path, "/system/build.prop") || !strcmp(path, "/vendor/build.prop") ||
        !strcmp(path, "/system/etc/build.prop")) {
        size_t n = system_build_prop(inline_buf, inline_cap - 1);
        if (n >= inline_cap) n = inline_cap - 1;
        inline_buf[n] = 0;
        *out_len = n;
        return 1;
    }
    if (strncmp(path, "/sys/", 5) == 0) {
        int ok = 0;
        size_t n = 0;
        pthread_mutex_lock(&proc_sys_lock);
        if (!strncmp(path, "/sys/devices/system/cpu/", 24) && sys_cpu(path + 24)) {
            n = proc_sys(inline_buf, inline_cap - 1);
            ok = 1;
        } else if (!strcmp(path, "/sys/fs/selinux/context")) {
            n = proc_selinux_context(inline_buf, inline_cap - 1);
            ok = 1;
        } else if (!strcmp(path, "/sys/fs/selinux/enforce")) {
            n = (size_t)snprintf(inline_buf, inline_cap - 1, "1\n");
            ok = 1;
        } else if (!strncmp(path, "/sys/class/net/", 14)) {
            const char *p = path + 14;
            const char *last_slash = strrchr(p, '/');
            if (last_slash && strcmp(last_slash + 1, "address") == 0) {
                n = (size_t)snprintf(inline_buf, inline_cap - 1, "a5:b3:d1:e0:f2:c9\n");
                ok = 1;
            }
        }
        pthread_mutex_unlock(&proc_sys_lock);
        if (!ok) return 0;
        if (n >= inline_cap) n = inline_cap - 1;
        inline_buf[n] = 0;
        *out_len = n;
        return 1;
    }
    if (strncmp(path, "/proc/", 6) != 0) return 0;
    const char *f = path + 6;
    if (strncmp(f, "self/", 5) == 0) f += 5;
    else {
        char *end;
        long pid = strtol(f, &end, 10);
        if (end != f && *end == '/' && pid == getpid()) f = end + 1;
        else return 0;
    }
    size_t (*make)(char *, size_t) = NULL;
    int is_smaps = 0;
    if (strcmp(f, "maps") == 0 || strcmp(path + 6, "self/maps") == 0) make = proc_maps;
    else if (strcmp(f, "smaps") == 0) { make = proc_smaps; is_smaps = 1; }
    else if (strcmp(f, "mounts") == 0) make = proc_mounts;
    else if (strcmp(f, "mountinfo") == 0) make = proc_mountinfo;
    else if (strcmp(f, "auxv") == 0) make = proc_auxv;
    else return 0;
    if (!is_smaps && make != proc_maps) {
        size_t n = make(inline_buf, inline_cap - 1);
        if (n >= inline_cap) n = inline_cap - 1;
        inline_buf[n] = 0;
        *out_len = n;
        return 1;
    }
    size_t cap = is_smaps ? (512u << 10) : (256u << 10);
    char *buf = malloc(cap);
    if (!buf) return 0;
    size_t n = make(buf, cap - 1);
    if (is_smaps && n == 0) { // large ARM JIT map count: retry with 24 MB buffer
        free(buf);
        cap = 24u << 20;
        buf = malloc(cap);
        if (!buf) return 0;
        n = make(buf, cap - 1);
    }
    if (n >= cap) n = cap - 1;
    buf[n] = 0;
    if (n < inline_cap) {
        memcpy(inline_buf, buf, n + 1);
        free(buf);
        *out_ptr = inline_buf;
        *out_heap = 0;
    } else {
        *out_ptr = buf;
        *out_heap = 1;
    }
    *out_len = n;
    return 1;
}

int droid_proc_open(const char *path) {
    int is_sys = strncmp(path, "/sys/", 5) == 0;
    if (strncmp(path, "/proc/", 6) != 0 && !is_sys) {
        // EAC reads these and an ENOENT on any of them is "Forbidden system configuration": a real
        // Android always has them. /system/build.prop: the Pixel 5's properties, byte for byte.
        if (!strcmp(path, "/system/build.prop") || !strcmp(path, "/vendor/build.prop") ||
            !strcmp(path, "/system/etc/build.prop"))
            return droid_system_build_prop();
        return -2;
    }
    if (getenv("DROID_PC_PROC")) return -2;
    if (is_sys) {
        pthread_mutex_t *const sys_lock_ptr = &proc_sys_lock;
        #define sys_lock (*sys_lock_ptr)
        static int sys_logged;
        pthread_mutex_lock(&sys_lock);
        int fd = -1;
        if (!strncmp(path, "/sys/devices/system/cpu/", 24) && sys_cpu(path + 24)) {
            char t[80];
            sys_text = proc_sys(t, sizeof(t));
            fd = text_fd(t, sys_text, 1);
        } else if (!strcmp(path, "/sys/fs/selinux/context")) {
            char t[80];
            sys_text = proc_selinux_context(t, sizeof(t));
            fd = text_fd(t, sys_text, 1);
        } else if (!strcmp(path, "/sys/fs/selinux/enforce")) {
            fd = text_fd("1\n", 2, 1); // enforcing, as every real Android is
        } else if (!strncmp(path, "/sys/class/net/", 14)) { // a phone's MAC address so the device id is consistent
            const char *p = path + 14;
            const char *last_slash = strrchr(p, '/');
            if (last_slash && strcmp(last_slash + 1, "address") == 0) {
                char t[80];
                snprintf(t, sizeof t, "%s\n", "a5:b3:d1:e0:f2:c9");
                sys_text = proc_sys(t, sizeof(t));
                fd = text_fd(t, sys_text, 1);
            }
        }
        pthread_mutex_unlock(&sys_lock);
        #undef sys_lock
        if (sys_logged++ < 12) droid_log("sys: %s -> %s", path, fd >= 0 ? "made" : "ENOENT");
        if (fd < 0) errno = ENOENT;
        return fd;
    }
    const char *f = path + 6;
    if (strncmp(f, "self/", 5) == 0) f += 5;
    else {
        char *end; // /proc/<our pid>/...
        long pid = strtol(f, &end, 10);
        if (end != f && *end == '/' && pid == getpid()) f = end + 1;
        else if (end != f && *end == '/') { errno = ENOENT; return -1; }
    }
    size_t (*make)(char *, size_t) = NULL;
    if (strcmp(f, "maps") == 0 || strcmp(path + 6, "self/maps") == 0) make = proc_maps;
    else if (strcmp(path, "/proc/cpuinfo") == 0) make = proc_cpuinfo;
    else if (strcmp(path, "/proc/meminfo") == 0) make = proc_meminfo;
    else if (strcmp(f, "status") == 0) make = proc_status;
    else if (strcmp(f, "statm") == 0) make = proc_statm;
    else if (strcmp(f, "cmdline") == 0) make = proc_cmdline;
    else if (strcmp(f, "auxv") == 0) make = proc_auxv;
    else if (strcmp(path, "/proc/version") == 0) make = proc_version;
    else if (strcmp(f, "mounts") == 0) make = proc_mounts;
    else if (strcmp(f, "mountinfo") == 0) make = proc_mountinfo;
    else if (strcmp(f, "sys/vm/overcommit_memory") == 0) make = proc_overcommit;
    else if (strcmp(f, "sys/kernel/randomize_va_space") == 0) make = proc_rndva;
    else if (strcmp(f, "smaps") == 0) make = proc_smaps;
    // These three were defined and never wired: Roblox opened /proc/self/stat 435 times against
    // an ENOENT and /proc/self/oom_score 356, and read the numbers as absent.
    else if (strcmp(f, "stat") == 0) make = proc_stat_line;
    else if (strcmp(f, "oom_score") == 0 || strcmp(f, "oom_score_adj") == 0) make = proc_oom_score;
    else if (strstr(f, "cpufreq/stats/time_in_state") != NULL) make = proc_time_in_state;
    // /sys/fs/selinux/context goes through droid_proc_open's is_sys branch (below)
    static int logged;
    if (!make) {
        if (logged++ < 30) droid_log("proc: %s: not made, ENOENT", path);
        errno = ENOENT;
        return -1;
    }
    // smaps needs room for every range with its detail block (Roblox: tens of thousands of
    // mappings, ~16 MB of text); the rest are a few hundred bytes and keep the small buffer.
    // A hit answers from a buffer on the stack. Before this the 256 KB was asked for before the
    // cache was looked at, so Roblox's 1146 opens of /proc/self/statm in 10 s malloc'd and freed
    // 293 MB of it between them (53126 ms of CPU, and every thread waiting in futex for it).
    size_t cap = make == proc_smaps ? (512u << 10) : (256 * 1024);
    char stackbuf[4096];
    char *text = NULL;
    int on_heap = 0; // free() below must not get the stack buffer
    size_t n = 0;
    if (make != proc_smaps && proc_cache_copy(f, stackbuf, sizeof(stackbuf), &n)) {
        text = stackbuf;
    } else {
        text = malloc(cap);
        if (!text) { errno = ENOMEM; return -1; }
        on_heap = 1;
        n = make(text, cap);
        if (make == proc_smaps && n == 0) {
            free(text);
            cap = 24u << 20;
            text = malloc(cap);
            if (!text) { errno = ENOMEM; return -1; }
            n = make(text, cap);
        }
        proc_cache_put(f, text, n);
    }
    if (!text) { errno = ENOMEM; return -1; }
    int droid_tool(const char *name); // game_settings.c
    if (make == proc_maps && (getenv("DROID_MAPS_DUMP") || droid_tool("MapsDump"))) { // PC tests / MapsDump: the maps as the game saw them
        char dp[400];
        FILE *df = fopen(game_path(dp, sizeof(dp), "maps.txt"), "w");
        if (df) { fwrite(text, 1, n, df); fclose(df); }
    }
    // a real file for the GC (it seeks / sizes it); Unity's unwinder (libunwindstack, from
    // libunity.so) only reads it through: a pipe, no disk
    char from[64];
    arm_call_from(from, sizeof(from));
    int fd = make == proc_maps && !strncmp(from, "libunity.so", 11) ? piped_fd(text, n) : -1;
    // the small ones (meminfo, status, statm, cmdline: a few hundred bytes) through a pipe: a file
    // made in /app0/data and unlinked cost ~9 ms each - Unreal reads /proc/meminfo and
    // /proc/self/status for its memory stats several times a second, Fortnite's game thread spent
    // a fifth of its time there (2026-11-29). The maps stay a real file (a GC seeks and sizes it).
    // (Roblox: its /proc/meminfo and /proc/self/statm reader sizes the file by seeking: a pipe can't, "Failed to read" -
    // every few ms, and its memory-pressure handling (mi_collect) ran each time)
    int droid_game_in(const char *list); // game_settings.c
    if (fd < 0) {
        // Lo mismo, pero sin rehacer el archivo cada vez: Roblox abre /proc/self/statm 361 veces
        // cada 10 s y cada apertura costaba 9 ms (3,4 s de CPU por cada 10 s: el hilo HTTP se
        // quedaba ahí y nunca enviaba la respuesta, y el servidor cerraba la sesión). Un solo
        // descriptor por ruta, rebobinado; su texto se rehace cada 200 ms como mucho.
        // Roblox reads these, seeks back and reads again, so a pipe is no good (its second read
        // got nothing: 1,056 "Failed to read from /proc/meminfo"). One real file per path is kept
        // and rewritten in place - seeking to 0 and truncating - so no file is created or unlinked
        // per open (691 of those in 10 s was 6.5 s of CPU).
        // The text a slot's file holds now: an open whose text is the same opens that file again,
        // with no truncate and no write (Roblox's /proc/self/stat and /status, ~150 opens every
        // 10 s at 7-10 ms each, were rewritten on the disk every time - 1-1.5 s of CPU per 10 s).
        // And the open itself off the game's thread: a slot keeps up to PC_POOL descriptors of its
        // file already open (at offset 0, each its own), made by a thread of ours; the game takes one
        // with no system call. Roblox opened /proc/self/status and /stat ~480 times a second in a
        // game, ~0.4 ms each on the console: 1.6 s of CPU every 10 s (2026-12-10). A rewrite of the
        // file (its text changed) is seen by the kept ones too - the same file. Pool empty: opened here.
        static int seq;
        const int small = make != proc_maps && n <= 8192;
        if (small) {
            pthread_mutex_lock(&pcm);
            int slot = -1;
            for (int i = 0; i < 8; i++) if (pc[i].key && !strcmp(pc[i].key, path)) { slot = i; break; }
            if (slot < 0) for (int i = 0; i < 8; i++) if (!pc[i].key) { slot = i; break; }
            if (slot >= 0) {
                if (!pc[slot].key) {
                    pc[slot].key = strdup(path);
                    pc[slot].path = malloc(256);
                    // Keep the same seekable files and independent offsets. On external
                    // installs avoid reopening /app0 hundreds of times per second.
                    const char *dir = droid_game_in("com.roblox.") && !strncmp(game_data_dir, "/data/android-fast/", 19)
                                      ? game_data_dir : APP0 "/data";
                    snprintf(pc[slot].path, 256, "%s/p%dn%d", dir, getpid(), __atomic_add_fetch(&seq, 1, 0));
                }
                if (pc[slot].last && pc[slot].last_n == n && !memcmp(pc[slot].last, text, n)) {
                    if (pc[slot].pool_n > 0) {
                        fd = pc[slot].pool[--pc[slot].pool_n]; // one made ahead: no system call
                        static int told;
                        if (!told++) droid_log("proc: %s from the descriptors opened ahead", path);
                    } else {
                        fd = open(pc[slot].path, O_RDWR); // the same text: the file as it is
                        if (fd >= 0) lseek(fd, 0, SEEK_SET);
                    }
                    if (!pc_filler) { // the thread that opens them ahead: once, at the first repeat
                        pthread_t t;
                        if (pthread_create(&t, NULL, pc_fill, NULL) == 0) {
                            pthread_detach(t);
                            pc_filler = 1;
                        }
                    }
                    pthread_cond_signal(&pc_want);
                }
                if (fd < 0) {
                    int wfd = open(pc[slot].path, O_RDWR | O_CREAT | O_TRUNC, 0600);
                    if (wfd >= 0) {
                        ssize_t w = write(wfd, text, n);
                        lseek(wfd, 0, SEEK_SET);
                        if (w == (ssize_t)n) {
                            fd = wfd;
                            char *keep = realloc(pc[slot].last, n ? n : 1);
                            if (keep) {
                                memcpy(keep, text, n);
                                pc[slot].last = keep;
                                pc[slot].last_n = n;
                            }
                        } else {
                            close(wfd);
                            pc[slot].last_n = (size_t)-1; // (what the file holds: not known)
                        }
                    }
                }
            }
            pthread_mutex_unlock(&pcm);
        }
        if (fd < 0) fd = text_fd(text, n, make != proc_maps && !(make == proc_meminfo && !strncmp(from, "libunity.so", 11)));
    }
    if (logged++ < 30) droid_log("proc: %s -> %zu bytes made, fd %d", path, n, fd);
    if (on_heap) free(text); // (a cache hit answers from the stack buffer: free()'ing it crashed)
    return fd;
}

// what a game opens, counted: the most opened paths every 10 s, with their time (a file
// opened every frame is slow on the PS5: Among Us at 7 fps, each open 35 ms)
static void open_counted(const char *path, double ms) {
    static struct { char path[96]; int n; double ms; char from[64]; } top[24];
    static int used;
    static double since;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    double now = t.tv_sec + t.tv_nsec / 1e9;
    pthread_mutex_lock(&lock);
    if (!since) since = now;
    int i = 0;
    while (i < used && strncmp(top[i].path, path, sizeof(top[0].path) - 1)) i++;
    if (i == used && used < 24) {
        snprintf(top[used].path, sizeof(top[0].path), "%s", path);
        arm_call_from(top[used].from, sizeof(top[0].from)); // who opens it (the first time in 10 s)
        used++;
    }
    if (i < used) { top[i].n++; top[i].ms += ms; }
    if (now - since >= 10) {
        for (int k = 0; k < used; k++)
            if (top[k].n >= 20) {
                // on the console (measured there): a file we make (/proc) ~35 ms, an open ~1 ms
                double ps5 = top[k].n * (!strncmp(top[k].path, "/proc/", 6) ? 35.0 : 1.0);
                droid_log("files: %s opened %d times in 10 s, %.0f ms (from %s)%s", top[k].path, top[k].n, top[k].ms,
                          top[k].from, ps5 > 1000 ? " - SLOW ON THE PS5 (about that many seconds' worth per 10 s)" : "");
            }
        memset(top, 0, sizeof(top));
        used = 0;
        since = now;
    }
    pthread_mutex_unlock(&lock);
}

// Infinity Blade II at 60 fps: the stock 1.3.5 .ipa caps its engine at 30 (MaxSmoothedFrameRate);
// the port's "60" adds no line for IB2 (only the Community Patch's Commands.txt raises it, to 62).
// The port writes its startup commands (<game>/userdata/Library/Caches/port/Commands.txt) at every
// start and the engine reads them: the Community Patch's line is added when the game opens it.
void ib2_sixty(const char *path, int flags) {
    static int on = -1;
    if (on < 0) on = droid_game_in("com.ib2port.") != 0;
    const size_t n = strlen(path), k = strlen("/Library/Caches/port/Commands.txt");
    if (!on || (flags & 3) != 0 || n < k || strcmp(path + n - k, "/Library/Caches/port/Commands.txt")) return;
    // (the buffer is on the heap: this runs in every fopen/open of every game, and Roblox's x86
    // workers run their jobs on small stacks - 64 KB here walked off them, test 19)
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char *buf = malloc(65536);
    if (!buf) { fclose(f); return; }
    const size_t got = fread(buf, 1, 65535, f);
    fclose(f);
    buf[got] = 0;
    const int has = strstr(buf, "MaxSmoothedFrameRate") != NULL;
    free(buf);
    if (has) return; // (the player's own .ipa or setting says)
    if ((f = fopen(path, "ab"))) {
        fputs("\n; Added by Hydroid: 60 fps, as the Community Patch\nSet Engine MaxSmoothedFrameRate 62\n", f);
        fclose(f);
        droid_log("ib2: 60 fps (MaxSmoothedFrameRate 62 added to the startup commands)");
    }
}

static int l_open(const char *path, int flags, int mode) {
    char ab[600];
    struct timespec t0, t1;
    dict_note("open (asked)", path, 0, flags);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    path = droid_abs(path, ab, sizeof(ab));
    if (flags & (3 | 0100 | 01000)) rbx_cache_forget(path);
    if (flags & 0100) { // O_CREAT (Linux): a cache entry made again - its queued delete off
        void droid_unlink_later_cancel(const char *p);
        droid_unlink_later_cancel(path);
    }
    { // Roblox's download files in memory (bionic_shim.c): read here; opened to write, the disk's again
        int mc_read_fd(const char *path);
        int mc_forget(const char *path);
        if ((flags & 3) == 0 && !(flags & 0100)) {
            const int mfd = mc_read_fd(path);
            if (mfd != -2) return mfd;
        } else if (mc_stat(path, NULL)) {
            mc_forget(path);
        }
    }
    // EAC reads /proc/self/maps (which shows the modules at /data/app/.../lib/arm64, as a phone's) and
    // then OPENS those paths to hash them. They are not on disk (the files live in apk-lib): without
    // this redirect every module failed to open (errno 2) and EAC could not hash the game -> "Could not
    // locate game executable entry in the catalogue" -> untrusted. Point at the real apk-lib file.
    char libalt[600];
    {
        const char *la = strstr(path, "/lib/arm64/");
        if (la) {
            const char *file = la + strlen("/lib/arm64/");
            if (!strchr(file, '/')) { // (/data/app/.../lib/arm64/<name>.so: redirect unconditionally)
                char gp[600];
                const char *game_path(char *, size_t, const char *); // game_settings.c
                game_path(gp, sizeof(gp), "apk-lib");
                snprintf(libalt, sizeof(libalt), "%s/%s", gp, file);
                static int dbg; if (dbg++ < 4) droid_log("libredir: %s -> %s", path, libalt);
                path = libalt; // (no access(): from ARM code it did not see the file; a missing one is ENOENT below)
            }
        }
    }
    // the PS5 has no /proc: the PC runner hides its own so both behave the same
    int fd = droid_proc_open(path);
    char real[512];
    // an Adreno phone has a GPU device node (a Mali one, /dev/mali0, is what EAC would not expect and
    // here there is none at all: readable empty stubs so a device-id check finds the right node)
    if (fd == -1 && (!strcmp(path, "/dev/kgsl-3d0") || !strcmp(path, "/dev/kgsl-3d0.ctx")
                     || !strcmp(path, "/dev/kgsl-2d0") || !strcmp(path, "/dev/kgsl-2d1")))
        fd = text_fd("", 0, 1); // the Adreno GPU node: present, empty
    if (fd == -1 && !strncmp(path, "/dev/", 5)) fd = -2; // (a real probe that we have no node for: the disk below)
    if (fd == -2) {
        const int v = vfile_open(path, flags);
        if (v >= 0) return v;
        if (v == -2) return -1;
    }
    if (fd == -2) {
        double t0 = fs_now();
        wb_flush_path(path); // what we still hold for this file written first (opened again)
        fs_slow("open: its pending writes", path, t0);
        ib2_sixty(path, flags);
        t0 = fs_now();
        int ct = cache_fs_begin("open", path);
        // (readable by the console's other programs too: a file the game made only its own, 0600,
        // couldn't be read from the file manager - Fortnite's Unreal log, 2026-11-28)
        int hflags = host_open_flags(flags);
        { // the first files opened to write, with their flags (what the game asks of the disk)
            static int seen;
            if ((flags & 3) && seen < 8 && strstr(path, "/data/")) seen++, droid_log("open(%s, %#o): to write", path, flags);
        }
        // O_SYNC on a file written behind (write-only): the game gets no synchronous writes from us
        // anyway, and the console then made every write wait ~1 s for the disk - Genshin Impact's
        // downloads (C#'s FileOptions.WriteThrough) went at ~1.9 MB/s, 1 s for each piece written and
        // every open / stat / rename of the folder waiting behind it (2026-11-29)
        if ((flags & 04010000) == 04010000 && wb_will_take(flags)) {
            hflags &= ~O_SYNC;
            static int told;
            if (told++ < 5) droid_log("open(%s): O_SYNC asked; written behind, so not synchronous on the console's disk", path);
        }
        const char *disk = droid_real_path(path, real, sizeof(real));
        char fastp[600];
        if ((flags & 3) == 0 && !(flags & 0100 /* O_CREAT */)) disk = droid_fast_read_path(disk, fastp, sizeof(fastp));
        ramdb_recover_for_path(disk);
        const int rdb_slot = ramdb_slot_for(disk);
        uint64_t ticket = 0;
        if (rdb_slot >= 0) {
            hflags &= ~O_TRUNC; // (truncated in RAM by ramdb_open_fd; avoids disk wait)
            fd = open(disk, hflags, mode | 0666);
        } else {
            fd = (flags & (3 | 0100 | 01000 | 0200000)) ? -1 : rbx_cache_fd(disk, &ticket);
            if (fd < 0) {
                fd = open(disk, hflags, mode | 0666); // (0666: hydroid-apps' write service, another process, writes it too)
                if (fd >= 0 && ticket) rbx_cache_fill(disk, fd, ticket);
            }
        }
        const size_t own = !strncmp(disk, "/data/homebrew/HYDROID-", 23) ? 23 : !strncmp(disk, APP0 "/data/", sizeof(APP0 "/data/") - 1) ? sizeof(APP0 "/data/") - 1 : 0;
        if (fd < 0 && errno == ENOENT && (hflags & O_CREAT) && own) {
            // a new file in a folder not there (yet): its folders made, as the game's own folder
            // tree is ours - Fortnite's download temp files, the first of each refused so ("size
            // -1", its bundle failed), 2026-11-29
            char dir[600];
            snprintf(dir, sizeof dir, "%s", disk);
            for (char *c = dir + own; (c = strchr(c, '/')); c++) {
                *c = 0;
                mkdir(dir, 0777);
                *c = '/';
            }
            fd = open(disk, hflags, mode | 0666);
            static int told;
            if (told++ < 5) droid_log("open(%s): its folder made first -> %d", path, fd);
        }
        cache_fs_end(ct);
        fs_slow("open", path, t0);
        if (fd >= 0) {
            if (rdb_slot >= 0) ramdb_open_fd(fd, rdb_slot, disk, flags);
            else { ramdb_clear_fd(fd); wb_open(fd, path, flags); }
        }
        // (a file opened to write that an older engine made 0600: readable by the file manager too)
        if (fd >= 0 && (flags & 03) && !(flags & 0100)) { // (O_CREAT: made 0644 above; one call less per new file)
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0044) != 0044) fchmod(fd, (st.st_mode & 07777) | 0644);
        }
    }
    static int failed;
    if (fd < 0 && errno == EMFILE) {
        const int e = errno;
        droid_fd_report("open() refused: too many open files");
        errno = e;
    }
    if (fd < 0 && failed++ < 40) droid_log("open(%s, %#o) failed: errno %d", path, flags, errno);
    if (fd >= 0) note_fd(fd, path, host_open_flags(flags));
    if (fd >= 0) net_nonblock_set(fd, (flags & 04000) != 0); // a reused number: a file now
    clock_gettime(CLOCK_MONOTONIC, &t1);
    open_counted(path, (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
    return fd;
}

static int l_open_2(const char *path, int flags) { return l_open(path, flags, 0); }

// ---- dirent (d_ino, d_off, d_reclen, d_type, d_name[256]) -----------------------

typedef struct {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[256];
} linux_dirent;

static _Thread_local linux_dirent dirent_out;

static linux_dirent *l_readdir(DIR *d) {
    struct dirent *e = readdir(d);
    if (!e) return NULL;
    memset(&dirent_out, 0, sizeof(dirent_out));
    dirent_out.d_ino = e->d_fileno;
    dirent_out.d_reclen = sizeof(dirent_out);
    dirent_out.d_type = e->d_type;
    strncpy(dirent_out.d_name, e->d_name, sizeof(dirent_out.d_name) - 1);
    return &dirent_out;
}

// ---- sysconf (bionic ids) ---------------------------------------------------------

// The page size a game sees: 4 KB, as most phones. DROID_PAGE_16K=1 (tests): 16 KB (Android 15
// phones). Not for Unreal: Wuthering Waves' packer runs with 4 KB, and its V8 checks that every
// mmap is page-aligned (16 KB: "Check failed: address % CommitPageSize()" on the PC's 4 KB mmaps)
static int droid_page_size(void) {
    const char *e = getenv("DROID_PAGE_16K");
    return e && *e && *e != '0' ? 16384 : 4096;
}

static long l_sysconf(int name) {
    switch (name) {
    case 0x06: return 100;                            // _SC_CLK_TCK
    case 0x27: case 0x28: return droid_page_size();   // _SC_PAGESIZE, _SC_PAGE_SIZE
    case 0x60: case 0x61: return droid_game_cpus();    // _SC_NPROCESSORS_CONF / _ONLN
    case 0x62: {
        static int is_rbx = -1;
        if (is_rbx < 0) { int droid_game_in(const char *); is_rbx = droid_game_in("com.roblox.") != 0; }
        return is_rbx ? (12582912LL * 1024) / 4096 : (7866312LL * 1024) / 4096; // _SC_PHYS_PAGES
    }
    case 0x63: {
        static int is_rbx = -1;
        if (is_rbx < 0) { int droid_game_in(const char *); is_rbx = droid_game_in("com.roblox.") != 0; }
        return is_rbx ? (9437184LL * 1024) / 4096 : (3613176LL * 1024) / 4096;  // _SC_AVPHYS_PAGES
    }
    }
    static unsigned char warned[256];
    if (name >= 0 && name < 256 && !warned[name]++) droid_log("sysconf(%#x) not known", name);
    errno = EINVAL;
    return -1;
}

// ---- multibyte state: bionic's mbstate_t is 8 bytes, FreeBSD's 128 ------------------

static size_t l_mbrlen(const char *s, size_t n, void *ps) {
    (void)ps;
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    return mbrlen(s, n, &st);
}

static size_t l_mbrtowc(wchar_t *pwc, const char *s, size_t n, void *ps) {
    (void)ps;
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    return mbrtowc(pwc, s, n, &st);
}

// The PS5 libc has no mbsnrtowcs / wcsnrtombs: built on mbrtowc / wcrtomb.
static size_t l_mbsnrtowcs(wchar_t *dst, const char **src, size_t nms, size_t len, void *ps) {
    (void)ps;
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    const char *s = *src;
    size_t count = 0;
    while (nms > 0 && (!dst || count < len)) {
        wchar_t wc;
        size_t r = mbrtowc(&wc, s, nms, &st);
        if (r == (size_t)-1) {
            if (dst) *src = s;
            return (size_t)-1;
        }
        if (r == (size_t)-2) break; // incomplete at the end of the nms bytes
        if (r == 0) {
            if (dst) {
                dst[count] = 0;
                *src = NULL;
            }
            return count;
        }
        if (dst) dst[count] = wc;
        count++;
        s += r;
        nms -= r;
    }
    if (dst) *src = s;
    return count;
}

static size_t l_mbsrtowcs(wchar_t *dst, const char **src, size_t len, void *ps) {
    (void)ps;
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    return mbsrtowcs(dst, src, len, &st);
}

static size_t l_wcrtomb(char *s, wchar_t wc, void *ps) {
    (void)ps;
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    return wcrtomb(s, wc, &st);
}

static size_t l_wcsnrtombs(char *dst, const wchar_t **src, size_t nwc, size_t len, void *ps) {
    (void)ps;
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    const wchar_t *s = *src;
    size_t count = 0;
    char buf[16];
    while (nwc > 0) {
        size_t r = wcrtomb(buf, *s, &st);
        if (r == (size_t)-1) {
            if (dst) *src = s;
            return (size_t)-1;
        }
        if (dst && count + r > len) break;
        if (dst) memcpy(dst + count, buf, r);
        if (*s == 0) {
            if (dst) *src = NULL;
            return count;
        }
        count += r;
        s++;
        nwc--;
    }
    if (dst) *src = s;
    return count;
}

static size_t l_ctype_get_mb_cur_max(void) { return 1; }

// ---- long double: IEEE binary128 in v0 on ARM64 ----------------------------------

typedef float v4f __attribute__((vector_size(16)));

static v4f quad_from_double(double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    uint64_t sign = b >> 63, exp = (b >> 52) & 0x7ff, man = b & ((1ull << 52) - 1);
    uint64_t hi, lo;
    if (exp == 0 && man == 0) {
        hi = 0;
        lo = 0;
    } else if (exp == 0x7ff) {
        hi = 0x7fffull << 48 | man >> 4;
        lo = man << 60;
    } else {
        if (exp == 0) { // subnormal: normalize
            int shift = __builtin_clzll(man) - 11;
            man = (man << shift) & ((1ull << 52) - 1);
            exp = 1 - shift;
        }
        hi = (exp - 1023 + 16383) << 48 | man >> 4;
        lo = man << 60;
    }
    hi |= sign << 63;
    v4f q;
    memcpy(&q, &lo, 8);
    memcpy((char *)&q + 8, &hi, 8);
    return q;
}

static v4f l_strtold(const char *s, char **end) { return quad_from_double(strtod(s, end)); }
static v4f l_strtold_l(const char *s, char **end, void *loc) {
    (void)loc;
    return quad_from_double(strtod(s, end));
}
static v4f l_wcstold(const wchar_t *s, wchar_t **end) { return quad_from_double(wcstod(s, end)); }

// ---- locale handles: everything is the C locale -------------------------------------

static int dummy_locale;

static void *l_newlocale(int mask, const char *name, void *base) {
    (void)mask; (void)name; (void)base;
    return &dummy_locale;
}
static void *l_uselocale(void *loc) {
    (void)loc;
    return (void *)-1L; // LC_GLOBAL_LOCALE
}
static void l_freelocale(void *loc) { (void)loc; }
static char *l_setlocale(int cat, const char *name) {
    (void)cat; (void)name;
    return "C";
}
static long long l_strtoll_l(const char *s, char **e, int base, void *loc) {
    (void)loc;
    return strtoll(s, e, base);
}
static unsigned long long l_strtoull_l(const char *s, char **e, int base, void *loc) {
    (void)loc;
    return strtoull(s, e, base);
}

// ---- _chk (fortify) ----------------------------------------------------------------

static void *l_memmove_chk(void *d, const void *s, size_t n, size_t dlen) {
    (void)dlen;
    return memmove(d, s, n);
}
// An Android app's standard input is /dev/null: a read of fd 0 ends at once (0, end of file).
// Here it may not be open at all: -1 (EBADF), and a library that reads to the end and tries again
// on an error read it for ever (Asphalt 8: libapminsightb's start, 276 000 reads of fd 0 in 30 s,
// nothing else ran, 2026-11-27). Said once, with who asked.
int droid_ctor_stdin(int fd); // arm_modules.c
ssize_t droid_read_stdin_check(int fd, ssize_t r) {
    if (fd > 2 || r >= 0 || !(errno == EBADF || errno == EIO || errno == EINVAL || errno == ENOTCONN || errno == ENXIO)) return r;
    static int told;
    if (!told++) {
        char from[64];
        arm_call_from(from, sizeof(from));
        droid_log("read of fd %d (not open: an app's standard input is /dev/null on Android): end of file (from %s)", fd, from);
    }
    return 0;
}
static ssize_t l_read_chk(int fd, void *buf, size_t n, size_t buflen) {
    (void)buflen;
    if (droid_ctor_stdin(fd)) return 0; // (a library's start reading its orders: there are none)
    int droid_served_owns(int fd);                          // net_shim.c: a local server answered here
    ssize_t droid_served_read(int fd, void *buf, size_t n);
    if (droid_served_owns(fd)) return droid_served_read(fd, buf, n);
    {
        int net_nb_read(int fd, void *buf, size_t n, ssize_t *out); // net_shim.c: a non-blocking socket
        ssize_t r;
        if (net_nb_read(fd, buf, n, &r)) return r;
    }
    { ssize_t rr; if (ramdb_read(fd, buf, n, &rr)) return rr; }
    return vfile_owns(fd) ? vfile_read(fd, buf, n) : droid_read_stdin_check(fd, read(fd, buf, n));
}

static size_t l_strlen_chk(const char *s, size_t slen) {
    (void)slen;
    return strlen(s);
}
static int l_vsnprintf_chk(char *buf, size_t maxlen, int flags, size_t slen, const char *fmt,
                           const void *ap) {
    (void)flags; (void)slen;
    return arm_vsnprintf_entry(buf, maxlen, fmt, ap);
}
static void l_fd_set_chk(int fd, fd_set *set, size_t size) {
    (void)size;
    FD_SET(fd, set);
}

// ---- setjmp/longjmp: the host's would save the wrong (x86) state ---------------------

static int l_setjmp(void *buf) {
    (void)buf;
    return 0;
}
static void l_longjmp(void *buf, int v) {
    (void)buf;
    droid_log("longjmp(%d): not supported for ARM64 code, stopping", v);
    abort();
}

// ---- signals, processes, sockets: answered as failures -----------------------------

// bionic's (arm64) struct sigaction: flags, handler, mask (64 bits), restorer. The handlers
// run on their thread when a signal is sent to it (arm_cpu.cpp): the GC pauses threads so.
static int l_sigaction(int sig, const void *act, void *old) {
    const unsigned char *a = act;
    uint64_t handler = ~0ull, mask = 0, oh = 0, om = 0;
    int flags = 0, of = 0;
    if (a) {
        memcpy(&flags, a, 4);
        memcpy(&handler, a + 8, 8);
        memcpy(&mask, a + 16, 8);
    }
    if (arm_sig_action(sig, handler, mask, flags, &oh, &om, &of) != 0) return -1;
    if (old) {
        unsigned char *o = old;
        memset(o, 0, 32);
        memcpy(o, &of, 4);
        memcpy(o + 8, &oh, 8);
        memcpy(o + 16, &om, 8);
    }
    return 0;
}
static int l_fail(void) {
    errno = ENOSYS;
    return -1;
}
// sendfile: a copy by read and write (il2cpp's File.Copy: with "not there" it tried again
// forever, 167 million times, a core busy: Among Us stuttered)
static long l_sendfile(int out, int in, int64_t *offset, size_t count) {
    wb_flush(out);
    wb_flush(in);
    wb_size_unknown(out);
    static char buf[1 << 16];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    long done = 0;
    int64_t at = offset ? *offset : 0;
    while ((size_t)done < count) {
        size_t want = count - (size_t)done < sizeof(buf) ? count - (size_t)done : sizeof(buf);
        ssize_t n = offset ? pread(in, buf, want, (off_t)at) : read(in, buf, want);
        if (n < 0) {
            if (!done) done = -1;
            break;
        }
        if (n == 0) break;
        ssize_t w = 0;
        while (w < n) {
            ssize_t k = write(out, buf + w, (size_t)(n - w));
            if (k <= 0) break;
            w += k;
        }
        done += w;
        at += w;
        if (w < n) break;
    }
    if (offset && done > 0) *offset = at;
    pthread_mutex_unlock(&lock);
    return done;
}

static void *l_null(void) {
    errno = ENOSYS;
    return NULL;
}
static int l_zero(void) { return 0; }
// thread names: the render threads found by them (thread_place.c)
void thread_place_named(pthread_t t, const char *name);
static int l_pthread_setname_np(pthread_t t, const char *name) {
    thread_place_named(t, name);
    return 0;
}
static int l_prctl(int option, unsigned long a2) {
    if (option == 15) thread_place_named(pthread_self(), (const char *)a2); // PR_SET_NAME
    return 0;
}
// The PS5 libc has no working getcwd/chdir: the app lives in /app0.
static char cwd[512] = APP0 "";
static char *l_getcwd(char *buf, size_t n) {
    if (!buf) return strdup(cwd);
    if (strlen(cwd) + 1 > n) {
        errno = ERANGE;
        return NULL;
    }
    strcpy(buf, cwd);
    return buf;
}
static int cwd_chosen; // the game chdir'd: relative paths from there

static int l_chdir(const char *path) {
    char ab[600];
    path = droid_abs(path, ab, sizeof(ab));
    if (!path || strlen(path) >= sizeof(cwd)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        droid_log("chdir(%s): no such folder", path);
        errno = ENOENT;
        return -1;
    }
    strcpy(cwd, path);
    cwd_chosen = 1;
    droid_log("chdir(%s)", cwd);
    return 0;
}

// A relative path: from the game's current folder (the host process's isn't the game's).
// Before any chdir: from the game's cache folder. Unity's GL shader cache asks for
// "UnityShaderCache/<hash>" there (the same files it also keeps at cache/UnityShaderCache);
// saved nowhere, its shaders were built again every run: stutters in every new area.
// Android's own folders, for every file call: scratch folders into the game's tmp, the
// phone's storage and app-data paths into the game's folder (before: only fopen knew the
// storage ones, and nothing knew /data/local/tmp - Shadow Fight 4, Shades and other new
// Unity games check file name case there, C# threw DirectoryNotFoundException, they quit)
static const struct { const char *android; const char *ours; } android_dirs[] = {
    { "/data/local/tmp", "tmp" }, { "/tmp", "tmp" }, { "/var/tmp", "tmp" },
    { "/storage/emulated/0", "" }, { "/sdcard", "" }, { "/mnt/sdcard", "" }, { "/data/data", "" },
};
static const char *android_dir(const char *path, char *buf, size_t n) {
    for (size_t i = 0; i < sizeof(android_dirs) / sizeof(android_dirs[0]); i++) {
        size_t l = strlen(android_dirs[i].android);
        if (strncmp(path, android_dirs[i].android, l) != 0 || (path[l] != 0 && path[l] != '/')) continue;
        char base[512];
        data_path(base, sizeof(base), android_dirs[i].ours);
        size_t bl = strlen(base);
        if (bl && base[bl - 1] == '/') base[--bl] = 0;
        mkdir(base, 0777); // there from the first call
        snprintf(buf, n, "%s%s", base, path + l);
        return buf;
    }
    return NULL;
}

// The phone's fonts: its font list and font files are Hydroid's (assets/fonts/system: Noto Sans CJK).
// Unity reads the list for the fonts it falls back on: none here, Dragon Ball Legends' Chinese and
// Korean language names were blank
static const char *system_fonts(const char *path, char *buf, size_t n) {
    if (!strcmp(path, "/system/etc/fonts.xml") || !strcmp(path, "/etc/fonts.xml") ||
        !strcmp(path, "/system/etc/system_fonts.xml") || !strcmp(path, "/etc/system_fonts.xml")) {
        snprintf(buf, n, APP0 "/assets/fonts/system/fonts.xml");
        return buf;
    }
    if (!strncmp(path, "/system/fonts", 13) && (path[13] == 0 || path[13] == '/')) {
        // the Infinity Blade ports draw the game's labels with the phone's Roboto / Droid Sans
        // (none: "no system font found; text will not be drawn"): Hydroid's sans font instead
        static int ib = -1;
        if (ib < 0) ib = droid_game_in("com.ib3port.,com.ib2port.,com.ib1port.") != 0;
        if (ib && (strstr(path, "/Roboto") || strstr(path, "/DroidSans"))) {
            snprintf(buf, n, APP0 "/assets/fonts/%s", strstr(path, "Bold") ? "Outfit-Bold.ttf" : "Outfit-Regular.ttf");
            return buf;
        }
        snprintf(buf, n, APP0 "/assets/fonts/system%s", path + 13);
        return buf;
    }
    return NULL;
}

// the path in the data folder (the game's view): what rename / unlink work on
// CACHE_SLOW_GAMES: Unity's download cache (<data>/UnityCache) kept in the game's own folder on
// the console's main storage, not the download data (/download0). Vector's story download
// (2026-11-01): a plain open(O_WRONLY|O_CREAT|O_TRUNC) of a cache __info file on /download0
// never came back, even with the cache's calls one at a time (the watchdog's line). Its
// cache lived in the game's folder before the fast disk and its downloads went on there.
#define CACHE_SLOW_GAMES "com.nekki.vector"
static const char *cache_slow_map(const char *path, char *buf, size_t n) {
    static int on = -1;
    if (on < 0) on = droid_game_in(CACHE_SLOW_GAMES) != 0;
    if (!on || !path || !game_data_dir[0] || !strcmp(game_data_dir, game_dir)) return path;
    const size_t l = strlen(game_data_dir);
    if (strncmp(path, game_data_dir, l) || strncmp(path + l, "/UnityCache", 11) ||
        (path[l + 11] && path[l + 11] != '/'))
        return path;
    char t[600];
    snprintf(t, sizeof(t), "%s%s", game_dir, path + l);
    snprintf(buf, n, "%s", t);
    static int told;
    if (!told++) droid_log("files: Unity's download cache in %s/UnityCache (CACHE_SLOW_GAMES)", game_dir);
    return buf;
}
static const char *data_abs_raw(const char *path, char *buf, size_t n);
static const char *data_abs(const char *path, char *buf, size_t n) {
    return cache_slow_map(data_abs_raw(path, buf, n), buf, n);
}
static const char *data_abs_raw(const char *path, char *buf, size_t n) {
    if (path && path[0] == '/') {
        const char *fonts = system_fonts(path, buf, n);
        if (fonts) return fonts;
        const char *mapped = android_dir(path, buf, n);
        if (mapped) return mapped;
    }
    if (!path || !*path || path[0] == '/') return path;
    char base[512];
    const char *from = cwd;
    if (!cwd_chosen) from = data_path(base, sizeof(base), "cache");
    if (path[0] == '.' && path[1] == 0) path = "";
    else if (path[0] == '.' && path[1] == '/') path += 2;
    snprintf(buf, n, "%s/%s", from, path);
    return buf;
}

// ... and where the file really is (a big one: on the fast disk, big_files.c)
const char *droid_abs(const char *path, char *buf, size_t n) {
    const char *p = data_abs(path, buf, n);
    if (!p || p[0] != '/') return p;
    char big[640];
    const char *m = big_map(p, big, sizeof(big));
    if (m == p) return p;
    snprintf(buf, n, "%s", m);
    return buf;
}

// ---- the write-behind's file calls (write_behind.c): its buffer first ---------------------
static int fd_trace(int fd) {
    static int on = -1;
    if (on < 0) on = getenv("DROID_FD_TRACE") != NULL;
    static int lines;
    return on && fd >= 60 && fd < 80 && lines++ < 400;
}
// a big write the game makes itself (a file opened to read and write, a pwrite): through the
// hydroid-apps payload, which the console doesn't slow as it slows an app's writes after a burst
// (write_behind.c). 1: written there (the fd's place moved past it when off < 0)
int wb_remote_pwrite(const char *path, long long off, const void *data, size_t len); // write_behind.c
static int big_direct(int fd, const void *p, size_t n, long long off) {
    if (n < (256u << 10) || fd < 0 || fd >= FD_PATHS) return 0;
    char path[512] = "";
    int flags = 0;
    pthread_mutex_lock(&fd_paths_lock);
    if (fd_paths[fd].path) snprintf(path, sizeof(path), "%s", fd_paths[fd].path), flags = fd_paths[fd].flags;
    pthread_mutex_unlock(&fd_paths_lock);
    if (!path[0] || (flags & O_APPEND) || !(flags & 3)) return 0;
    long long at = off;
    if (at < 0 && (at = (long long)lseek(fd, 0, SEEK_CUR)) < 0) return 0;
    if (!wb_remote_pwrite(path, at, p, n)) return 0;
    if (off < 0) lseek(fd, (off_t)(at + (long long)n), SEEK_SET);
    return 1;
}
static long l_write(int fd, const void *p, size_t n) {
    {
        int net_nb_write(int fd, const void *buf, size_t n, ssize_t *out); // net_shim.c: a non-blocking socket
        ssize_t w;
        if (net_nb_write(fd, p, n, &w)) return (long)w;
        if (ramdb_write(fd, p, n, &w)) return (long)w;
    }
    long r = wb_write(fd, p, n);
    if (r == -2) r = big_direct(fd, p, n, -1) ? (long)n : (long)write(fd, p, n);
    if (fd_trace(fd)) droid_log("fd: write(%d, %zu) = %ld byte %u errno %d", fd, n, r,
                                 n ? (unsigned)((const unsigned char *)p)[0] : 0, errno);
    return r;
}
static long l_pwrite(int fd, const void *p, size_t n, long off) {
    { ssize_t w; if (ramdb_pwrite(fd, p, n, (int64_t)off, &w)) return (long)w; }
    wb_flush(fd);
    wb_size_unknown(fd);
    if (off >= 0 && big_direct(fd, p, n, off)) return (long)n;
    return (long)pwrite(fd, p, n, off);
}
static long l_writev(int fd, const struct iovec *v, int n) {
    { ssize_t w; if (ramdb_writev(fd, v, n, &w)) return (long)w; }
    wb_flush(fd);
    wb_size_unknown(fd);
    wb_seeked(fd, -1); // (written where the system says: our idea of where it is, gone)
    return (long)writev(fd, v, n);
}
static long l_lseek(int fd, long off, int whence) {
    long at;
    int64_t rat;
    if (vfile_owns(fd)) return (long)vfile_lseek(fd, off, whence);
    if (ramdb_lseek(fd, (int64_t)off, whence, &rat)) return (long)rat;
    if (wb_lseek(fd, off, whence, &at)) return at; // where it is: no wait for the disk
    at = (long)lseek(fd, off, whence);
    if (at >= 0) wb_seeked(fd, at);
    return at;
}
static int l_fsync(int fd) {
    wb_flush(fd);
    // Roblox: fsync on the console's disk took ~950 ms each (measured in a heavy game, 2026-12-10),
    // and the renames made meanwhile waited as long - its cache and its SQLite store, rebuilt if
    // ever lost. What it wrote is in the system's hands already: a close or a kill of the app loses
    // none of it, only a power cut could. Answered at once; tools.txt "KeepFsync": as before.
    static int skip = -1;
    if (skip < 0) {
        int droid_tool(const char *name);    // game_settings.c
        int droid_game_in(const char *list); // game_settings.c
        skip = droid_game_in("com.roblox.") && !droid_tool("KeepFsync");
        if (skip) droid_log("files: fsync answered at once for this game (KeepFsync: as before)");
    }
    if (skip) return 0;
    const double t0 = fs_now();
    const int r = fsync(fd);
    char what[32];
    snprintf(what, sizeof(what), "fd %d", fd);
    fs_slow("fsync", what, t0); // (in the log when 100 ms or more: the disk's wait, measured)
    return r;
}
static int l_fdatasync(int fd) { return l_fsync(fd); }
static int l_ftruncate(int fd, long len) {
    { int r; if (ramdb_ftruncate(fd, (int64_t)len, &r)) return r; }
    wb_flush(fd);
    wb_size_unknown(fd);
    return ftruncate(fd, len);
}

// file calls with a path: relative ones from our cwd
#define ABS(p, b) char b[600]; p = droid_abs(p, b, sizeof(b))
static int l_no_links(void) { // link / symlink: not for a title's files (a missing one "succeeded")
    errno = EPERM;
    return -1;
}
static int l_mkdir(const char *p, int mode) {
    ABS(p, b1);
    double t0 = fs_now();
    int ct = cache_fs_begin("mkdir", p);
    int r = mkdir(p, (mode_t)(mode | 0755)); // (open to the file manager too, as files: l_open)
    cache_fs_end(ct);
    fs_slow("mkdir", p, t0);
    return r;
}
#define DATA_ABS(p, b) char b[600]; p = data_abs(p, b, sizeof(b))
static int l_rmdir(const char *p) {
    DATA_ABS(p, b1);
    double t0 = fs_now();
    int ct = cache_fs_begin("rmdir", p);
    int r = rmdir(p);
    cache_fs_end(ct);
    fs_slow("rmdir", p, t0);
    if (r == 0) big_rmdir(p);
    return r;
}
int mc_forget(const char *path); // bionic_shim.c: the noise cache in memory, not on the disk

// ---- Roblox's cache entries deleted off the game's threads ----------------------------------
// RbxStorageCleanup keeps the asset cache (1.1 GB, full) under its limit by deleting old entries
// while new ones come in, and on the console's disk each unlink waited ~950 ms behind the writes
// (2026-12-09: dozens in a row while a game sat on its loading screen). The entries are named by
// their content's hash (cache/rbx-storage/<2 hex>/<hash>, cache/http/<hash>): one still there a
// moment longer holds the right bytes, so the delete is queued and done by a thread of ours. A
// path made again first (open with O_CREAT, a rename onto it, fopen to write) takes its entry off
// the queue - and waits for one already under way - so nothing new is ever deleted.
// The queue grows (to UL_MAX): a cache rebuilt from an empty rbx-storage.db deletes its ~9,000+
// orphans in one go, and a full 4,096 queue sent the rest to the game's threads (~0.4 s each, the
// Home at 1 fps for half an hour, 2026-12-14).
#define UL_MAX 65536
static char **ul_q;
static int ul_n, ul_cap;
static const char *ul_busy; // the path the thread is deleting now
static pthread_mutex_t ul_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ul_cond = PTHREAD_COND_INITIALIZER, ul_done = PTHREAD_COND_INITIALIZER;
// Quiet window for background disk maintenance (mc_writer + ul_main) during Home / game transitions
// so PS5's /data write throttle does not starve Roblox's own SQLite and Home asset loading.
static volatile int64_t io_quiet_until_ms;
static int64_t io_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
void droid_io_quiet(int ms) {
    const int64_t until = io_now_ms() + ms;
    int64_t cur = __atomic_load_n(&io_quiet_until_ms, __ATOMIC_RELAXED);
    while (until > cur && !__atomic_compare_exchange_n(&io_quiet_until_ms, &cur, until, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
int droid_io_is_quiet(void) {
    return io_now_ms() < __atomic_load_n(&io_quiet_until_ms, __ATOMIC_RELAXED);
}

int mc_writer_is_busy(void); // bionic_shim.c
static int ul_started;
static long ul_count;
static void *ul_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&ul_lock);
    for (;;) {
        while (!ul_n) pthread_cond_wait(&ul_cond, &ul_lock);
        if ((droid_io_is_quiet() && ul_n < UL_MAX / 2) || mc_writer_is_busy()) {
            pthread_mutex_unlock(&ul_lock);
            usleep(200 * 1000);
            pthread_mutex_lock(&ul_lock);
            continue;
        }
        char *p = ul_q[0];
        memmove(ul_q, ul_q + 1, (size_t)(ul_n - 1) * sizeof(ul_q[0]));
        ul_n--;
        ul_busy = p;
        pthread_mutex_unlock(&ul_lock);
        const int64_t t0 = io_now_ms();
        unlink(p);
        const int64_t dt = io_now_ms() - t0;
        pthread_mutex_lock(&ul_lock);
        ul_busy = NULL;
        pthread_cond_broadcast(&ul_done);
        free(p);
        if (dt >= 200 && ul_n > 0) { // PS5 /data throttle active: yield briefly so game I/O can proceed
            pthread_mutex_unlock(&ul_lock);
            usleep(150 * 1000);
            pthread_mutex_lock(&ul_lock);
        }
    }
    return NULL;
}
static int ul_wanted(const char *p) {
    static int roblox = -1;
    if (roblox < 0) roblox = droid_game_in("com.roblox.") != 0;
    if (!roblox || !p) return 0;
    const char *s = strstr(p, "/cache/rbx-storage/");
    if (s) {
        const char *base = strrchr(p, '/');
        return base && base > s + 18 && strncmp(base + 1, "tmp-", 4) != 0; // an entry, not a file being written
    }
    return strstr(p, "/cache/http/") != NULL;
}
// 1: queued (the caller answers "deleted"); 0: do it now
static int unlink_later(const char *p) {
    if (!ul_wanted(p)) return 0;
    char bm[640];
    if (big_map(p, bm, sizeof(bm)) != p) return 0; // (a big file with a copy elsewhere: as before)
    char *copy = strdup(p);
    if (!copy) return 0;
    pthread_mutex_lock(&ul_lock);
    for (int i = 0; i < ul_n; i++)
        if (!strcmp(ul_q[i], p)) { // queued already
            pthread_mutex_unlock(&ul_lock);
            free(copy);
            return 1;
        }
    if (ul_n >= ul_cap) {
        const int cap = ul_cap ? ul_cap * 2 : 4096;
        char **q = cap <= UL_MAX ? realloc(ul_q, (size_t)cap * sizeof(*q)) : NULL;
        if (!q) {
            pthread_mutex_unlock(&ul_lock);
            free(copy);
            return 0;
        }
        ul_q = q;
        ul_cap = cap;
    }
    if (!ul_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, ul_main, NULL) != 0) {
            pthread_mutex_unlock(&ul_lock);
            free(copy);
            return 0;
        }
        pthread_detach(t);
        ul_started = 1;
    }
    ul_q[ul_n++] = copy;
    const long k = ++ul_count;
    pthread_cond_signal(&ul_cond);
    pthread_mutex_unlock(&ul_lock);
    if (k == 1 || k % 500 == 0) droid_log("files: %ld of the game's cache entries deleted off its threads (queue %d)", k, ul_n);
    return 1;
}
// 1: path is already queued for background unlink (so stat/lstat see ENOENT immediately)
static int ul_pending(const char *p) {
    if (!__atomic_load_n(&ul_started, __ATOMIC_ACQUIRE) || !p || !strstr(p, "/cache/")) return 0;
    int hit = 0;
    pthread_mutex_lock(&ul_lock);
    if (ul_busy && !strcmp(ul_busy, p)) hit = 1;
    for (int i = 0; !hit && i < ul_n; i++)
        if (!strcmp(ul_q[i], p)) hit = 1;
    pthread_mutex_unlock(&ul_lock);
    return hit;
}
// the path is being made again: no queued delete may touch it from now on
void droid_unlink_later_cancel(const char *p) {
    if (!ul_started || !p) return;
    pthread_mutex_lock(&ul_lock);
    for (int i = 0; i < ul_n;)
        if (!strcmp(ul_q[i], p)) {
            free(ul_q[i]);
            memmove(ul_q + i, ul_q + i + 1, (size_t)(ul_n - i - 1) * sizeof(ul_q[0]));
            ul_n--;
        } else {
            i++;
        }
    while (ul_busy && !strcmp(ul_busy, p)) pthread_cond_wait(&ul_done, &ul_lock);
    pthread_mutex_unlock(&ul_lock);
}

static int l_unlink(const char *p) {
    DATA_ABS(p, b1);
    rbx_cache_forget(p);
    int mc = mc_forget(b1); // (su cache de ruido: los bytes estaban en memoria, no en el disco)
    if (mc) return 0;
    if (ramdb_slot_for(p) >= 0) return ramdb_unlink_path(p, unlink);
    if (unlink_later(p)) return 0;
    double t0 = fs_now();
    int ct = cache_fs_begin("unlink", p);
    int r = unlink(p);
    cache_fs_end(ct);
    fs_slow("unlink", p, t0);
    if (r == 0) big_unlinked(p);
    return r;
}
static int l_remove(const char *p) {
    DATA_ABS(p, b1);
    rbx_cache_forget(p);
    if (mc_forget(b1)) return 0; // (su cache de ruido: en memoria)
    if (ramdb_slot_for(p) >= 0) return ramdb_unlink_path(p, remove);
    if (unlink_later(p)) return 0; // (a cache entry: deleted off the game's thread, above)
    int r = remove(p);
    if (r == 0) {
        big_unlinked(p);
        big_rmdir(p);
    }
    return r;
}

// ---- ramdb implementation ----------------------------------------------------
#define RAMDB_SLOTS 3
#define RAMDB_FDS 4096
#define RAMDB_FLUSH_INTERVAL_MS 60000

typedef struct {
    pthread_rwlock_t rw;
    char path[512];
    uint8_t *buf;
    size_t len, cap;
    unsigned gen;
    int loaded, dirty, unlinked, open_refs;
} ramdb_file;

static ramdb_file ramdb_files[RAMDB_SLOTS] = {
    { .rw = PTHREAD_RWLOCK_INITIALIZER },
    { .rw = PTHREAD_RWLOCK_INITIALIZER },
    { .rw = PTHREAD_RWLOCK_INITIALIZER },
};
static int ramdb_fd_slot[RAMDB_FDS];    // slot + 1 (0 = not owned)
static int64_t ramdb_fd_pos[RAMDB_FDS]; // per-fd sequential offset
static uint8_t ramdb_fd_app[RAMDB_FDS]; // O_APPEND flag per fd
static pthread_mutex_t ramdb_flush_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t ramdb_init_lock = PTHREAD_MUTEX_INITIALIZER;
static int ramdb_flusher_started;
static int ramdb_recovered;
static ramdb_commit_state ramdb_disk_state = { 'K', 'K', 0, 0 };

static int ramdb_ends_with(const char *s, const char *suf) {
    const size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && memcmp(s + ls - lf, suf, lf) == 0;
}
static int ramdb_slot_for(const char *path) {
    if (!path) return -1;
    static int on = -1;
    if (on < 0) {
        int droid_tool(const char *name);    // game_settings.c
        int droid_game_in(const char *list); // game_settings.c
        // Atomic 2-phase ping-pong snapshots (ramdb_atomic.c): live .db/-wal are never rewritten in place
        on = droid_game_in("com.roblox.") && !droid_tool("NoRamDb");
    }
    if (!on) return -1;
    if (ramdb_ends_with(path, "/files/appData/rbx-storage.db")) return 0;
    if (ramdb_ends_with(path, "/files/appData/rbx-storage.db-wal")) return 1;
    if (ramdb_ends_with(path, "/files/appData/rbx-storage.db-journal")) return 2;
    return -1;
}
static int ramdb_base_db_path(const char *disk_path, char *out, size_t cap) {
    if (!disk_path) return 0;
    static const char *const sufs[] = {
        "/files/appData/rbx-storage.db",
        "/files/appData/rbx-storage.db-wal",
        "/files/appData/rbx-storage.db-journal",
        "/files/appData/rbx-storage.db-shm",
    };
    const size_t base_suf_len = strlen(sufs[0]);
    for (int i = 0; i < 4; i++) {
        if (ramdb_ends_with(disk_path, sufs[i])) {
            const size_t cut = strlen(disk_path) - strlen(sufs[i]) + base_suf_len;
            if (cut >= cap) return 0;
            memcpy(out, disk_path, cut);
            out[cut] = '\0';
            return 1;
        }
    }
    return 0;
}
// Promote any committed atomic snapshot BEFORE SQLite opens rbx-storage.db (even if NoRamDb is set).
static void ramdb_recover_for_path(const char *disk_path) {
    if (__atomic_load_n(&ramdb_recovered, __ATOMIC_ACQUIRE)) return;
    char base_db[512];
    if (!ramdb_base_db_path(disk_path, base_db, sizeof(base_db))) return;
    pthread_mutex_lock(&ramdb_init_lock);
    if (!ramdb_recovered) {
        const int rc = ramdb_atomic_recover(base_db, NULL, NULL);
        if (rc > 0) droid_log("ramdb: promoted committed atomic snapshot for %s", base_db);
        else if (rc < 0) droid_log("ramdb: atomic recovery warning for %s (kept previous consistent pair)", base_db);
        __atomic_store_n(&ramdb_recovered, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&ramdb_init_lock);
}
static int ramdb_is_unlinked_path(const char *disk_path) {
    const int slot = ramdb_slot_for(disk_path);
    if (slot < 0) return 0;
    ramdb_file *f = &ramdb_files[slot];
    pthread_rwlock_rdlock(&f->rw);
    const int u = f->loaded && f->unlinked;
    pthread_rwlock_unlock(&f->rw);
    return u;
}
static int ramdb_slot_of(int fd) {
    if (fd < 0 || fd >= RAMDB_FDS) return -1;
    const int v = __atomic_load_n(&ramdb_fd_slot[fd], __ATOMIC_ACQUIRE);
    return v > 0 && v <= RAMDB_SLOTS ? v - 1 : -1;
}
int ramdb_owns(int fd) { return ramdb_slot_of(fd) >= 0; }
static void ramdb_clear_fd(int fd) {
    if (fd >= 0 && fd < RAMDB_FDS && __atomic_load_n(&ramdb_fd_slot[fd], __ATOMIC_RELAXED))
        __atomic_store_n(&ramdb_fd_slot[fd], 0, __ATOMIC_RELEASE);
}
static int ramdb_grow_locked(ramdb_file *f, size_t need) {
    if (need <= f->cap) return 1;
    size_t ncap = f->cap ? f->cap : (64u << 10);
    if (need > (16u << 20)) {
        ncap = (need + (4u << 20) - 1) & ~((size_t)(4u << 20) - 1);
    } else {
        while (ncap < need) ncap <<= 1;
    }
    uint8_t *nb = realloc(f->buf, ncap);
    if (!nb) return 0;
    f->buf = nb;
    f->cap = ncap;
    return 1;
}
static void ramdb_chunk_yield(void *ctx, size_t chunk_bytes, double chunk_ms) {
    (void)chunk_bytes;
    const int force = *(const int *)ctx;
    if (!force && chunk_ms >= 200.0) usleep(100000);
}
static void ramdb_flush_impl(int force) {
    typedef struct {
        char path[512];
        uint8_t *buf;
        size_t len;
        unsigned gen;
        int valid, unlinked;
    } ramdb_snap;
    ramdb_snap snaps[RAMDB_SLOTS];
    memset(snaps, 0, sizeof(snaps));
    char base_db[512] = "";

    pthread_mutex_lock(&ramdb_flush_lock);
    // Snapshot all dirty slots under rdlocks in fixed order 0..RAMDB_SLOTS-1 (consistent .db + -wal)
    for (int i = 0; i < RAMDB_SLOTS; i++) pthread_rwlock_rdlock(&ramdb_files[i].rw);
    int any = 0;
    for (int i = 0; i < RAMDB_SLOTS; i++) {
        ramdb_file *f = &ramdb_files[i];
        if (f->path[0] && !base_db[0]) ramdb_base_db_path(f->path, base_db, sizeof(base_db));
        if (f->loaded && f->dirty && f->path[0]) {
            if (f->unlinked) {
                snprintf(snaps[i].path, sizeof(snaps[i].path), "%s", f->path);
                snaps[i].gen = f->gen;
                snaps[i].valid = 1;
                snaps[i].unlinked = 1;
                any = 1;
            } else {
                uint8_t *cp = malloc(f->len ? f->len : 1);
                if (cp) {
                    if (f->len > 0) memcpy(cp, f->buf, f->len);
                    snprintf(snaps[i].path, sizeof(snaps[i].path), "%s", f->path);
                    snaps[i].buf = cp;
                    snaps[i].len = f->len;
                    snaps[i].gen = f->gen;
                    snaps[i].valid = 1;
                    any = 1;
                }
            }
        }
    }
    const int no_open_refs = ramdb_files[0].open_refs == 0 && ramdb_files[1].open_refs == 0;
    for (int i = RAMDB_SLOTS - 1; i >= 0; i--) pthread_rwlock_unlock(&ramdb_files[i].rw);
    if (!any || !base_db[0]) {
        for (int i = 0; i < RAMDB_SLOTS; i++) free(snaps[i].buf);
        pthread_mutex_unlock(&ramdb_flush_lock);
        return;
    }

    const double t0 = fs_now();
    int wrote_any = 0;
    const int write_db = snaps[0].valid && !snaps[0].unlinked;
    const int write_wal = snaps[1].valid;
    if (write_db || write_wal) {
        const uint8_t *wal_ptr = (write_wal && !snaps[1].unlinked) ? snaps[1].buf : NULL;
        const size_t wal_len = (write_wal && !snaps[1].unlinked) ? snaps[1].len : 0;
        if (ramdb_atomic_commit(base_db, &ramdb_disk_state,
                                write_db, snaps[0].buf, snaps[0].len,
                                write_wal, wal_ptr, wal_len,
                                ramdb_chunk_yield, &force, NULL, NULL) == 0) {
            for (int i = 0; i < 2; i++) {
                if (!snaps[i].valid) continue;
                pthread_rwlock_wrlock(&ramdb_files[i].rw);
                if (ramdb_files[i].gen == snaps[i].gen) ramdb_files[i].dirty = 0;
                pthread_rwlock_unlock(&ramdb_files[i].rw);
            }
            wrote_any = 1;
            if (force && no_open_refs) {
                if (ramdb_atomic_recover(base_db, NULL, NULL) > 0) {
                    ramdb_disk_state.db_slot = 'K';
                    ramdb_disk_state.wal_slot = 'K';
                    ramdb_disk_state.db_len = 0;
                    ramdb_disk_state.wal_len = 0;
                }
            }
        }
    }
    // Slot 2 (-journal, rollback mode if ever used): atomic tmp + rename or unlink
    if (snaps[2].valid) {
        int ok = 0;
        if (snaps[2].unlinked) {
            ok = (unlink(snaps[2].path) == 0 || errno == ENOENT);
        } else {
            char tmp[576];
            snprintf(tmp, sizeof(tmp), "%s.tmp", snaps[2].path);
            int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (wfd >= 0) {
                size_t off = 0;
                ok = 1;
                while (off < snaps[2].len) {
                    ssize_t w = pwrite(wfd, snaps[2].buf + off, snaps[2].len - off, (off_t)off);
                    if (w <= 0) { ok = 0; break; }
                    off += (size_t)w;
                }
                if (ok) (void)fsync(wfd);
                close(wfd);
                if (ok && rename(tmp, snaps[2].path) != 0) ok = 0;
                if (!ok) unlink(tmp);
            }
        }
        if (ok) {
            pthread_rwlock_wrlock(&ramdb_files[2].rw);
            if (ramdb_files[2].gen == snaps[2].gen) ramdb_files[2].dirty = 0;
            pthread_rwlock_unlock(&ramdb_files[2].rw);
            wrote_any = 1;
        }
    }
    for (int i = 0; i < RAMDB_SLOTS; i++) free(snaps[i].buf);
    const double dt = fs_now() - t0;
    if (wrote_any) {
        droid_log("ramdb: atomic flush%s (db %zu KB [%c], wal %zu KB [%c]) in %.0f ms",
                  force ? " [sync]" : "",
                  write_db ? (snaps[0].len >> 10) : 0, ramdb_disk_state.db_slot,
                  (write_wal && !snaps[1].unlinked) ? (snaps[1].len >> 10) : 0, ramdb_disk_state.wal_slot,
                  dt);
    }
    pthread_mutex_unlock(&ramdb_flush_lock);
}
void droid_ramdb_flush(void) { ramdb_flush_impl(1); }
static void *ramdb_flusher_main(void *arg) {
    (void)arg;
    int64_t last_ms = io_now_ms();
    for (;;) {
        usleep(2000000);
        const int64_t now = io_now_ms();
        if (now - last_ms < RAMDB_FLUSH_INTERVAL_MS) continue;
        if (droid_io_is_quiet() || mc_writer_is_busy()) continue;
        int dirty = 0;
        for (int i = 0; i < RAMDB_SLOTS; i++) {
            pthread_rwlock_rdlock(&ramdb_files[i].rw);
            if (ramdb_files[i].loaded && ramdb_files[i].dirty) dirty = 1;
            pthread_rwlock_unlock(&ramdb_files[i].rw);
        }
        if (!dirty) {
            last_ms = now;
            continue;
        }
        ramdb_flush_impl(0);
        last_ms = io_now_ms();
    }
    return NULL;
}
static void ramdb_ensure_flusher(void) {
    if (__atomic_load_n(&ramdb_flusher_started, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&ramdb_init_lock);
    if (!ramdb_flusher_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, ramdb_flusher_main, NULL) == 0) pthread_detach(t);
        atexit(droid_ramdb_flush);
        __atomic_store_n(&ramdb_flusher_started, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&ramdb_init_lock);
}
static void ramdb_open_fd(int fd, int slot, const char *disk_path, int linux_flags) {
    if (fd < 0 || fd >= RAMDB_FDS || slot < 0 || slot >= RAMDB_SLOTS) return;
    ramdb_file *f = &ramdb_files[slot];
    pthread_rwlock_wrlock(&f->rw);
    if (!f->loaded || f->unlinked) {
        snprintf(f->path, sizeof(f->path), "%s", disk_path);
        f->len = 0;
        f->dirty = 0;
        if (linux_flags & 01000 /* O_TRUNC */) {
            f->dirty = 1;
            f->gen++;
        } else {
            struct stat st;
            if (fstat(fd, &st) == 0 && st.st_size > 0) {
                const size_t sz = (size_t)st.st_size;
                if (ramdb_grow_locked(f, sz)) {
                    size_t done = 0;
                    while (done < sz) {
                        const ssize_t r = pread(fd, f->buf + done, sz - done, (off_t)done);
                        if (r <= 0) break;
                        done += (size_t)r;
                    }
                    f->len = done;
                }
            }
        }
        f->loaded = 1;
        f->unlinked = 0;
        droid_log("ramdb: %s in memory (%zu KB)", f->path, f->len >> 10);
    } else if (linux_flags & 01000 /* O_TRUNC */) {
        f->len = 0;
        f->dirty = 1;
        f->gen++;
    }
    const int64_t init_pos = (linux_flags & 02000 /* O_APPEND */) ? (int64_t)f->len : 0;
    f->open_refs++;
    pthread_rwlock_unlock(&f->rw);
    __atomic_store_n(&ramdb_fd_pos[fd], init_pos, __ATOMIC_RELAXED);
    ramdb_fd_app[fd] = (linux_flags & 02000) ? 1 : 0;
    __atomic_store_n(&ramdb_fd_slot[fd], slot + 1, __ATOMIC_RELEASE);
    ramdb_ensure_flusher();
}
void ramdb_close_fd(int fd) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return;
    __atomic_store_n(&ramdb_fd_slot[fd], 0, __ATOMIC_RELEASE);
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_wrlock(&f->rw);
    if (f->open_refs > 0) f->open_refs--;
    pthread_rwlock_unlock(&f->rw);
}
static void ramdb_dup_fd(int old_fd, int new_fd) {
    if (new_fd < 0 || new_fd >= RAMDB_FDS) return;
    const int s = ramdb_slot_of(old_fd);
    if (s < 0) { ramdb_clear_fd(new_fd); return; }
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_wrlock(&f->rw);
    f->open_refs++;
    pthread_rwlock_unlock(&f->rw);
    __atomic_store_n(&ramdb_fd_pos[new_fd], __atomic_load_n(&ramdb_fd_pos[old_fd], __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    ramdb_fd_app[new_fd] = ramdb_fd_app[old_fd];
    __atomic_store_n(&ramdb_fd_slot[new_fd], s + 1, __ATOMIC_RELEASE);
}
int ramdb_pread(int fd, void *buf, size_t n, int64_t off, ssize_t *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    if (off < 0) { errno = EINVAL; *out = -1; return 1; }
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_rdlock(&f->rw);
    size_t got = 0;
    if ((size_t)off < f->len && n > 0) {
        const size_t avail = f->len - (size_t)off;
        got = n < avail ? n : avail;
        memcpy(buf, f->buf + off, got);
    }
    pthread_rwlock_unlock(&f->rw);
    *out = (ssize_t)got;
    return 1;
}
int ramdb_read(int fd, void *buf, size_t n, ssize_t *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_rdlock(&f->rw);
    const int64_t off = __atomic_load_n(&ramdb_fd_pos[fd], __ATOMIC_RELAXED);
    size_t got = 0;
    if (off >= 0 && (size_t)off < f->len && n > 0) {
        const size_t avail = f->len - (size_t)off;
        got = n < avail ? n : avail;
        memcpy(buf, f->buf + off, got);
        __atomic_store_n(&ramdb_fd_pos[fd], off + (int64_t)got, __ATOMIC_RELAXED);
    }
    pthread_rwlock_unlock(&f->rw);
    *out = (ssize_t)got;
    return 1;
}
static int ramdb_pwrite(int fd, const void *buf, size_t n, int64_t off, ssize_t *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    if (off < 0) { errno = EINVAL; *out = -1; return 1; }
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_wrlock(&f->rw);
    const size_t end = (size_t)off + n;
    if (end > f->cap && !ramdb_grow_locked(f, end)) {
        pthread_rwlock_unlock(&f->rw);
        errno = ENOSPC;
        *out = -1;
        return 1;
    }
    if ((size_t)off > f->len) memset(f->buf + f->len, 0, (size_t)off - f->len);
    if (n > 0) memcpy(f->buf + off, buf, n);
    if (end > f->len) f->len = end;
    f->dirty = 1;
    f->gen++;
    pthread_rwlock_unlock(&f->rw);
    *out = (ssize_t)n;
    return 1;
}
static int ramdb_write(int fd, const void *buf, size_t n, ssize_t *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_wrlock(&f->rw);
    const int64_t off = ramdb_fd_app[fd] ? (int64_t)f->len : __atomic_load_n(&ramdb_fd_pos[fd], __ATOMIC_RELAXED);
    if (off < 0) {
        pthread_rwlock_unlock(&f->rw);
        errno = EINVAL;
        *out = -1;
        return 1;
    }
    const size_t end = (size_t)off + n;
    if (end > f->cap && !ramdb_grow_locked(f, end)) {
        pthread_rwlock_unlock(&f->rw);
        errno = ENOSPC;
        *out = -1;
        return 1;
    }
    if ((size_t)off > f->len) memset(f->buf + f->len, 0, (size_t)off - f->len);
    if (n > 0) memcpy(f->buf + off, buf, n);
    if (end > f->len) f->len = end;
    f->dirty = 1;
    f->gen++;
    __atomic_store_n(&ramdb_fd_pos[fd], off + (int64_t)n, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&f->rw);
    *out = (ssize_t)n;
    return 1;
}
static int ramdb_writev(int fd, const struct iovec *v, int n, ssize_t *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    size_t total = 0;
    for (int i = 0; i < n; i++) total += v[i].iov_len;
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_wrlock(&f->rw);
    int64_t off = ramdb_fd_app[fd] ? (int64_t)f->len : __atomic_load_n(&ramdb_fd_pos[fd], __ATOMIC_RELAXED);
    if (off < 0) {
        pthread_rwlock_unlock(&f->rw);
        errno = EINVAL;
        *out = -1;
        return 1;
    }
    const size_t end = (size_t)off + total;
    if (end > f->cap && !ramdb_grow_locked(f, end)) {
        pthread_rwlock_unlock(&f->rw);
        errno = ENOSPC;
        *out = -1;
        return 1;
    }
    if ((size_t)off > f->len) memset(f->buf + f->len, 0, (size_t)off - f->len);
    size_t at = (size_t)off;
    for (int i = 0; i < n; i++) {
        if (v[i].iov_len > 0) {
            memcpy(f->buf + at, v[i].iov_base, v[i].iov_len);
            at += v[i].iov_len;
        }
    }
    if (end > f->len) f->len = end;
    f->dirty = 1;
    f->gen++;
    __atomic_store_n(&ramdb_fd_pos[fd], (int64_t)at, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&f->rw);
    *out = (ssize_t)total;
    return 1;
}
static int ramdb_lseek(int fd, int64_t off, int whence, int64_t *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_rdlock(&f->rw);
    int64_t base;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = __atomic_load_n(&ramdb_fd_pos[fd], __ATOMIC_RELAXED);
    else if (whence == SEEK_END) base = (int64_t)f->len;
    else {
        pthread_rwlock_unlock(&f->rw);
        errno = EINVAL;
        *out = -1;
        return 1;
    }
    const int64_t pos = base + off;
    if (pos < 0) {
        pthread_rwlock_unlock(&f->rw);
        errno = EINVAL;
        *out = -1;
        return 1;
    }
    __atomic_store_n(&ramdb_fd_pos[fd], pos, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&f->rw);
    *out = pos;
    return 1;
}
static int ramdb_ftruncate(int fd, int64_t len, int *out) {
    const int s = ramdb_slot_of(fd);
    if (s < 0) return 0;
    if (len < 0) { errno = EINVAL; *out = -1; return 1; }
    ramdb_file *f = &ramdb_files[s];
    pthread_rwlock_wrlock(&f->rw);
    if ((size_t)len > f->len) {
        if ((size_t)len > f->cap && !ramdb_grow_locked(f, (size_t)len)) {
            pthread_rwlock_unlock(&f->rw);
            errno = ENOSPC;
            *out = -1;
            return 1;
        }
        memset(f->buf + f->len, 0, (size_t)len - f->len);
    }
    f->len = (size_t)len;
    f->dirty = 1;
    f->gen++;
    pthread_rwlock_unlock(&f->rw);
    *out = 0;
    return 1;
}
static void ramdb_fstat_fix(int fd, struct stat *s) {
    const int slot = ramdb_slot_of(fd);
    if (slot < 0) return;
    ramdb_file *f = &ramdb_files[slot];
    pthread_rwlock_rdlock(&f->rw);
    s->st_size = (off_t)f->len;
    s->st_blocks = (blkcnt_t)((f->len + 511) / 512);
    pthread_rwlock_unlock(&f->rw);
}
static void ramdb_stat_fix(const char *path, struct stat *s) {
    const int slot = ramdb_slot_for(path);
    if (slot < 0) return;
    ramdb_file *f = &ramdb_files[slot];
    pthread_rwlock_rdlock(&f->rw);
    if (f->loaded && !f->unlinked) {
        s->st_size = (off_t)f->len;
        s->st_blocks = (blkcnt_t)((f->len + 511) / 512);
    }
    pthread_rwlock_unlock(&f->rw);
}
static int ramdb_unlink_path(const char *path, int (*fn)(const char *)) {
    const int slot = ramdb_slot_for(path);
    pthread_mutex_lock(&ramdb_flush_lock);
    if (slot == 1) {
        ramdb_file *f = &ramdb_files[slot];
        pthread_rwlock_wrlock(&f->rw);
        snprintf(f->path, sizeof(f->path), "%s", path);
        f->loaded = 1;
        f->len = 0;
        f->dirty = 1; // committed atomically as wal_slot='X' on next flush
        f->unlinked = 1;
        f->gen++;
        pthread_rwlock_unlock(&f->rw);
        pthread_mutex_unlock(&ramdb_flush_lock);
        return 0;
    }
    if (slot >= 0) {
        ramdb_file *f = &ramdb_files[slot];
        pthread_rwlock_wrlock(&f->rw);
        f->len = 0;
        f->dirty = 0;
        f->unlinked = 1;
        f->gen++;
        pthread_rwlock_unlock(&f->rw);
    }
    const int r = fn(path);
    pthread_mutex_unlock(&ramdb_flush_lock);
    return r;
}
static int l_access(const char *p, int m) {
    dict_note("access (asked)", p, 0, m);
    int pr = proc_stat(p, NULL);
    if (pr) return pr > 0 && !(m & 2) ? 0 : (errno = pr > 0 ? EACCES : ENOENT, -1); // read-only
    ABS(p, b1);
    if (vfile_path_size(p) >= 0) return m & 2 ? (errno = EROFS, -1) : 0;
    if (mc_stat(p, NULL)) return 0; // (a download file in memory: there, readable and writable)
    if (ramdb_is_unlinked_path(p)) { errno = ENOENT; return -1; }
    int ct = cache_fs_begin("access", p);
    int r = access(p, m);
    cache_fs_end(ct);
    return r;
}
static int l_chmod(const char *p, int m) { ABS(p, b1); return chmod(p, (mode_t)m); }
static int l_truncate(const char *p, long len) { ABS(p, b1); rbx_cache_forget(p); return truncate(p, len); }
// a move the console refused: a folder made again, its files moved one by one (copied when
// even that is refused), the old one removed
static int copy_file(const char *a, const char *b) {
    int in = open(a, O_RDONLY), out = in >= 0 ? open(b, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
    char *buf = malloc(65536); // (heap: the x86 library's workers call in on small stacks)
    ssize_t r = buf ? 0 : -1;
    while (buf && out >= 0 && (r = read(in, buf, 65536)) > 0)
        if (write(out, buf, (size_t)r) != r) { r = -1; break; }
    free(buf);
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return out >= 0 && r == 0 ? 0 : -1;
}
static int move_by_hand(const char *a, const char *b) {
    struct stat st;
    if (stat(a, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) {
        if (rename(a, b) == 0) return 0;
        unlink(b);
        if (copy_file(a, b) != 0) return -1;
        unlink(a);
        return 0;
    }
    mkdir(b, 0777);
    DIR *d = opendir(a);
    if (!d) return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char from[1024], to[1024];
        snprintf(from, sizeof(from), "%s/%s", a, e->d_name);
        snprintf(to, sizeof(to), "%s/%s", b, e->d_name);
        if (move_by_hand(from, to) != 0) rc = -1;
    }
    closedir(d);
    if (rc == 0) rmdir(a);
    return rc;
}

// rename: through the title's real folder when /app0 is read through it (the same files),
// and by hand when the console refuses (Vector: Unity's downloaded bundles never moved from
// its cache's Temp into place - "Unable to move cache file" - the game stayed black)
#ifdef DROID_PC
int droid_pc_ps5_rules(void); // pc/ps5_stubs.c
#endif
static int l_rename_data(const char *a, const char *b);
static int l_rename(const char *a, const char *b) { // the big files' copies follow (big_files.c)
    DATA_ABS(a, b1);
    DATA_ABS(b, b2);
    rbx_cache_forget(a);
    rbx_cache_forget(b);
    droid_unlink_later_cancel(b); // (a cache entry made again: its queued delete off)
    { // a download file in memory: renamed there, to the disk behind the game (bionic_shim.c)
        int mc_rename(const char *from, const char *to);
        if (mc_rename(a, b)) return 0;
    }
    char ma[640], mb[640];
    double t0 = fs_now();
    wb_rename_begin();
    const char *big_a = big_map(a, ma, sizeof(ma)); // its copy on the fast disk, if a big one
    int r = l_rename_data(a, b);
    if (r == 0) {
        big_renamed(a, b);
        wb_renamed(a, b); // files being written there: by their new name (no wait)
        if (big_a != a) wb_renamed(big_a, big_map(b, mb, sizeof(mb)));
    }
    wb_rename_end();
    fs_slow("rename", a, t0);
    return r;
}
static int l_rename_data(const char *a, const char *b) {
    char ra[600], rb[600];
    const char *x = droid_real_path(a, ra, sizeof(ra)), *y = droid_real_path(b, rb, sizeof(rb));
    int e = 0;
#ifdef DROID_PC
    struct stat ds;
    int dir = stat(x, &ds) == 0 && S_ISDIR(ds.st_mode);
    if (dir && droid_pc_ps5_rules()) { // the console refuses moving a folder there (EBUSY)
        e = EBUSY;
    } else
#endif
    {
        int ct = cache_fs_begin("rename", a);
        int rr = rename(x, y);
        e = errno;
        if (rr != 0 && e == ENOENT) {
            // La carpeta de destino no existia. Roblox renombra cache/rbx-storage/tmp-N.tmp a
            // cache/rbx-storage/6b/6b0302... y la carpeta 6b/ no estaba creada: el rename salia
            // con ENOENT y el fichero se movia a mano, copiandolo (el log: "rename(...) took
            // 948 ms", "refused (errno 2): moved by hand"). Se crea la carpeta y se reintenta.
            char par[600];
            snprintf(par, sizeof(par), "%s", y);
            char *s = strrchr(par, '/');
            if (s) {
                *s = 0;
                if (mkdir(par, 0777) == 0 || errno == EEXIST) {
                    rr = rename(x, y);
                    e = errno;
                }
            }
        }
        cache_fs_end(ct);
        if (rr == 0) return 0;
    }
    if (e == ENOENT && access(x, F_OK) != 0) { errno = e; return -1; } // nothing to move
    static int told;
    if (told++ < 12) droid_log("rename(%s, %s) refused (errno %d): moved by hand", a, b, e);
    if (move_by_hand(x, y) == 0) return 0;
    errno = e;
    return -1;
}
static void *l_opendir(const char *p) {
    ABS(p, b1);
    // debug: what directories the game/EAC list (a system path is a sandbox tell if it is the PS5's)
    if (!strncmp(p, "/system", 7) || !strcmp(p, "/") || !strncmp(p, "/vendor", 7) ||
        !strncmp(p, "/data/app", 9) || !strncmp(p, "/sbin", 5) || !strncmp(p, "/data/local", 11)) {
        static int told;
        if (told++ < 20) droid_log("opendir: %s", p);
    }
    return opendir(p);
}

// scandir with the game's filter and order (ARM functions made callable: arm_imports.c). The list
// and its entries are malloc'd, the game frees them
typedef int (*scan_filter_fn)(const linux_dirent *);
typedef int (*scan_compar_fn)(const linux_dirent **, const linux_dirent **);
static scan_compar_fn scan_order;
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static int scan_qsort(const void *a, const void *b) { return scan_order(a, b); }
static int l_alphasort(const linux_dirent **a, const linux_dirent **b) { return strcoll((*a)->d_name, (*b)->d_name); }
// /sys/devices/system/cpu, listed as a phone's (the files of it we make up: sys_cpu below): cpu0
// to cpu7 and the three ranges. A voice SDK counts the cores so (Tencent GME, in Genshin Impact:
// scandir with a "cpuN" filter); with no list it took 1 core - and freed the list it never got,
// an address off its stack: a crash in free at the title screen (2026-11-27).
static int scan_sys_cpu(linux_dirent ***out, scan_filter_fn keep) {
    static const char *const files[] = { "possible", "present", "online" };
    linux_dirent **list = calloc(12, sizeof(*list));
    int n = 0;
    const int ncpu = droid_game_cpus();
    if (!list) return -1;
    for (int i = 0; i < ncpu + 3; i++) {
        linux_dirent e;
        memset(&e, 0, sizeof(e));
        e.d_ino = 1000 + (uint64_t)i;
        e.d_off = i + 1;
        e.d_reclen = sizeof(e);
        e.d_type = i < ncpu ? 4 : 8; // DT_DIR, DT_REG
        if (i < ncpu) snprintf(e.d_name, sizeof(e.d_name), "cpu%d", i);
        else snprintf(e.d_name, sizeof(e.d_name), "%s", files[i - ncpu]);
        if (keep && !keep(&e)) continue;
        if (!(list[n] = malloc(sizeof(e)))) break;
        memcpy(list[n++], &e, sizeof(e));
    }
    *out = list;
    return n;
}
int linux_scandir(const char *path, linux_dirent ***out, scan_filter_fn keep, scan_compar_fn order) {
    if (out) *out = NULL; // (a failed scan leaves no list: a caller that frees it anyway frees nothing)
    if (path && !strncmp(path, "/sys/devices/system/cpu", 23) && (!path[23] || (path[23] == '/' && !path[24]))) {
        int made = scan_sys_cpu(out, keep);
        static int told;
        if (!told++) droid_log("sys: /sys/devices/system/cpu listed (scandir): %d entr%s kept", made, made == 1 ? "y" : "ies");
        return made;
    }
    DIR *d = l_opendir(path);
    if (!d) return -1;
    linux_dirent **list = NULL, *e;
    int n = 0, cap = 0;
    while ((e = l_readdir(d))) {
        if (keep && !keep(e)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            linux_dirent **grown = realloc(list, (size_t)cap * sizeof(*list));
            if (!grown) break;
            list = grown;
        }
        if (!(list[n] = malloc(sizeof(*e)))) break;
        memcpy(list[n++], e, sizeof(*e));
    }
    closedir(d);
    if (order && n > 1) {
        pthread_mutex_lock(&scan_lock);
        scan_order = order;
        qsort(list, (size_t)n, sizeof(*list), scan_qsort);
        pthread_mutex_unlock(&scan_lock);
    }
    *out = list;
    return n;
}
static char *l_realpath(const char *p, char *out) { ABS(p, b1); return realpath(p, out); }
static ssize_t l_readlink(const char *path, char *buf, size_t n) {
    (void)path; (void)buf; (void)n;
    errno = EINVAL;
    return -1;
}
static void l_nothing(void) {}
static int l_eai_fail(void) { return 4; } // EAI_FAIL
static const char *l_gai_strerror(int e) {
    (void)e;
    return "networking not available";
}


// ==== Unity / IL2CPP needs (Linux-on-ARM64 numbers and layouts) ===========================

#include <fnmatch.h>
#include <signal.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>
#include <ctype.h>
#include <wctype.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <zlib.h>

// zlib's init calls from ARM code: a game's own zalloc / zfree in its z_stream are ARM functions,
// which our (x86) zlib would call as its own - a jump into ARM code (Wuthering Waves' Unreal:
// inflateInit2_ crashed at once). Cleared, zlib takes its own malloc / free; it writes them back
// into the stream, so inflateEnd / deflateEnd free with the same. (Only streams that crashed.)
static void z_own_alloc(z_streamp s) {
    if (s && (s->zalloc || s->zfree)) {
        static int told;
        if (told++ < 4) droid_log("zlib: a game allocator in a z_stream: ours instead");
        s->zalloc = Z_NULL;
        s->zfree = Z_NULL;
        s->opaque = Z_NULL;
    }
}
int droid_inflateInit2_(z_streamp s, int wb, const char *v, int n) { z_own_alloc(s); return inflateInit2_(s, wb, v, n); }
int droid_inflateInit_(z_streamp s, const char *v, int n) { z_own_alloc(s); return inflateInit_(s, v, n); }
int droid_deflateInit_(z_streamp s, int lvl, const char *v, int n) { z_own_alloc(s); return deflateInit_(s, lvl, v, n); }
int droid_deflateInit2_(z_streamp s, int lvl, int m, int wb, int mem, int st, const char *v, int n) {
    z_own_alloc(s);
    return deflateInit2_(s, lvl, m, wb, mem, st, v, n);
}

int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t align, int type,
                                  int64_t *phys);
int sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t phys, size_t align);
int sceKernelReleaseDirectMemory(int64_t start, size_t len);
int sceKernelMunmap(void *addr, size_t len);
int sceKernelMprotect(const void *addr, size_t len, int prot);
uint64_t arm_guest_stack(uint64_t *size);

static int host_clock(int id) {
    switch (id) {
    case 0: return CLOCK_REALTIME;
    case 2: return CLOCK_PROCESS_CPUTIME_ID;
    case 3: return CLOCK_THREAD_CPUTIME_ID;
    default: return CLOCK_MONOTONIC;
    }
}

static long l_clock(void) { return (long)((double)clock() * 1000000.0 / CLOCKS_PER_SEC); }
static int l_clock_getres(int id, struct timespec *ts) { return clock_getres(host_clock(id), ts); }
// ---- mutex / condition attributes: bionic's are a value (a long) in the game's memory,
// FreeBSD's a pointer to its own object. Kept bionic's way here; the host object is
// made in pthread_mutex_init / pthread_cond_init from that value. (Passed through,
// FreeBSD read a game's attribute as a pointer: a crash after 30 minutes of play.)
#define MA_TYPE 3u      // bionic: NORMAL 0, RECURSIVE 1, ERRORCHECK 2
#define MA_SHARED 0x10u
#define CA_SHARED 1u    // condattr: bit 0 shared, bits 1-3 the clock
static int l_mutexattr_init(long *a) { *a = 0; return 0; }
static int l_mutexattr_destroy(long *a) { *a = 0; return 0; }
static int l_mutexattr_settype(long *a, int type) {
    if (type < 0 || type > 2) return EINVAL;
    *a = (*a & ~(long)MA_TYPE) | type;
    return 0;
}
static int l_mutexattr_gettype(const long *a, int *type) { *type = (int)(*a & MA_TYPE); return 0; }
static int l_mutexattr_setpshared(long *a, int shared) { *a = shared ? (*a | MA_SHARED) : (*a & ~(long)MA_SHARED); return 0; }
static int l_mutexattr_getpshared(const long *a, int *shared) { *shared = (*a & MA_SHARED) != 0; return 0; }
static int l_mutexattr_noop(long *a, int v) { (void)a; (void)v; return 0; } // protocol, robust

static int l_mutex_init(pthread_mutex_t *m, const long *a) {
    if (!a) return pthread_mutex_init(m, NULL);
    pthread_mutexattr_t h;
    pthread_mutexattr_init(&h);
    int type = (int)(*a & MA_TYPE);
    pthread_mutexattr_settype(&h, type == 1 ? PTHREAD_MUTEX_RECURSIVE
                                  : type == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
    int r = pthread_mutex_init(m, &h);
    pthread_mutexattr_destroy(&h);
    return r;
}

static int l_condattr_init(long *a) { *a = 0; return 0; }
static int l_condattr_destroy(long *a) { *a = 0; return 0; }
static int l_condattr_setclock(long *a, int id) { *a = (*a & CA_SHARED) | ((long)(id & 7) << 1); return 0; }
static int l_condattr_getclock(const long *a, int *id) { *id = (int)((*a >> 1) & 7); return 0; }
static int l_condattr_setpshared(long *a, int shared) { *a = shared ? (*a | CA_SHARED) : (*a & ~(long)CA_SHARED); return 0; }
static int l_condattr_getpshared(const long *a, int *shared) { *shared = (int)(*a & CA_SHARED); return 0; }

static int l_cond_init(pthread_cond_t *c, const long *a) {
    if (!a) return pthread_cond_init(c, NULL);
    pthread_condattr_t h;
    pthread_condattr_init(&h);
    pthread_condattr_setclock(&h, host_clock((int)((*a >> 1) & 7)));
    int r = pthread_cond_init(c, &h);
    pthread_condattr_destroy(&h);
    return r;
}

// ---- mmap: Linux flags; anonymous / file fallbacks in a console title ------------------

#define L_MAP_FIXED 0x10
#define L_MAP_ANON 0x20

// The game's mappings on direct memory. 4096 once: Unreal Engine 5's allocator maps 64 KB pieces by
// the thousand, the table filled, and every mapping after went to the console's small flexible pool -
// Fortnite took it to 0 MB and the console itself went down (a kernel panic, 2026-11-29). Now 64K of
// them, found again by address through a hash (munmap).
#define DMAPS 262144
static struct { void *addr; size_t len; int64_t phys; } dmaps[DMAPS];
static int dmap_count;
static size_t dmap_bytes;                 // what they hold (the memory report)
static uintptr_t dmap_lo = UINTPTR_MAX, dmap_hi; // the span they lie in (a munmap elsewhere: no search)
#define DMAP_HASH (DMAPS * 2)
static int dmap_hidx[DMAP_HASH]; // 1 + an index into dmaps; 0 empty; -1 a deleted one
static int dmap_tombs;
static unsigned dmap_h(const void *a) { return (unsigned)((((uintptr_t)a >> 14) * 0x9E3779B97F4A7C15ull) >> 40) & (DMAP_HASH - 1); }
static void dmap_hash_put(int i) {
    unsigned h = dmap_h(dmaps[i].addr);
    while (dmap_hidx[h] > 0) h = (h + 1) & (DMAP_HASH - 1);
    if (dmap_hidx[h] < 0) dmap_tombs--;
    dmap_hidx[h] = i + 1;
}
static void dmap_hash_rebuild(void) {
    memset(dmap_hidx, 0, sizeof dmap_hidx);
    dmap_tombs = 0;
    for (int i = 0; i < dmap_count; i++)
        if (dmaps[i].addr) dmap_hash_put(i);
}
static unsigned dmap_hash_slot(const void *a) { // its slot, or DMAP_HASH when it isn't there
    unsigned h = dmap_h(a);
    for (int n = 0; n < DMAP_HASH && dmap_hidx[h]; n++, h = (h + 1) & (DMAP_HASH - 1))
        if (dmap_hidx[h] > 0 && dmaps[dmap_hidx[h] - 1].addr == a) return h;
    return DMAP_HASH;
}
static void dmap_add(void *m, size_t sz, int64_t phys) {
    const int i = dmap_count++; // (always the next one: the table has no holes)
    dmaps[i].addr = m;
    dmaps[i].len = sz;
    dmaps[i].phys = phys;
    dmap_hash_put(i);
    dmap_bytes += sz;
    if ((uintptr_t)m < dmap_lo) dmap_lo = (uintptr_t)m;
    if ((uintptr_t)m + sz > dmap_hi) dmap_hi = (uintptr_t)m + sz;
}
static void dmap_remove(int i) { // (its hash slot first, then the last one moved into its place)
    const unsigned h = dmap_hash_slot(dmaps[i].addr);
    if (h < DMAP_HASH) dmap_hidx[h] = -1, dmap_tombs++;
    dmap_bytes -= dmaps[i].len;
    const int last = --dmap_count;
    if (i != last) {
        const unsigned hl = dmap_hash_slot(dmaps[last].addr);
        dmaps[i] = dmaps[last];
        if (hl < DMAP_HASH) dmap_hidx[hl] = i + 1;
    }
    dmaps[last].addr = NULL, dmaps[last].len = 0, dmaps[last].phys = 0; // (nothing left of it past the end)
    if (dmap_tombs > dmap_count / 2) dmap_hash_rebuild(); // (a rebuild is O(DMAPS): with the current count)
}
// the console's flexible pool, looked at now and then (a system call): under this, every
// anonymous mapping goes to direct memory, and thread stacks too (arm_cpu.cpp) - the pool is the
// system's as much as the game's
#define FLEX_FLOOR (160u << 20)
int sceKernelAvailableFlexibleMemorySize(size_t *size);
int droid_flex_low(void) {
    static volatile int low;
    static unsigned calls;
    if ((__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) & 15) == 1) {
        size_t flex = 0;
        sceKernelAvailableFlexibleMemorySize(&flex);
        const int now = flex < FLEX_FLOOR;
        if (now != low) droid_log("memory: the flexible pool %s (%zu MB free): %s", now ? "is low" : "is fine again", flex >> 20,
                                  now ? "the game's mappings and thread stacks from direct memory" : "as before");
        low = now;
    }
    return low;
}
// what the game's mmap / munmap did with direct memory (the memory report): made, given back whole,
// given back in part (its own 64 KB steps), asked back but kept (smaller than our 64 KB pieces)
static unsigned long long dm_made, dm_made_bytes, dm_whole, dm_whole_bytes, dm_part, dm_part_bytes, dm_kept, dm_kept_bytes;
static size_t lazy_pieces_now(void), lazy_part_mb(void); // (below)
void droid_dmap_report(char *out, size_t room) {
    extern unsigned long long arm_jit_memory_mb(void); // arm_cpu.cpp: the JIT code caches' memory
    const size_t lz = lazy_pieces_now();
    const int k = snprintf(out, room, "lazy memory %zu MB (parts given back but kept so far %zu MB), JIT code %llu MB, ", lz * 2,
                           lazy_part_mb(), arm_jit_memory_mb());
    if (k < 0 || (size_t)k >= room) return;
    out += k, room -= (size_t)k;
    snprintf(out, room, "%d direct mappings (%zu MB; made %llu / %llu MB, given back whole %llu / %llu MB, in part %llu / %llu MB, "
             "kept %llu / %llu MB)", dmap_count, dmap_bytes >> 20, dm_made, dm_made_bytes >> 20, dm_whole, dm_whole_bytes >> 20,
             dm_part, dm_part_bytes >> 20, dm_kept, dm_kept_bytes >> 20);
}
static pthread_mutex_t dmap_lock = PTHREAD_MUTEX_INITIALIZER;
// Who holds dmap_lock: a fault on lazy memory (the SIGSEGV handler, droid_lazy_fault) can come
// while this thread is inside the memory code itself; it must not wait for its own lock then.
static _Thread_local int dmap_depth;
static void dmap_enter(void) {
    if (dmap_depth++ == 0) pthread_mutex_lock(&dmap_lock);
}
static void dmap_leave(void) {
    if (--dmap_depth == 0) pthread_mutex_unlock(&dmap_lock);
}
// Set while a lazy fault is being served: nothing may be logged then (droid_log takes locks the
// interrupted code may hold - a fault inside droid_log itself, reading a game's string out of
// lazy memory, waited for ever on the log's lock: Fortnite's log stopped dead, its screen black,
// 2026-11-27). The counts are said later, from ordinary code (lazy_report).
static _Thread_local int lazy_in_fault;
static volatile size_t lazy_pieces, lazy_fails;
static volatile size_t lazy_part_bytes; // MADV_DONTNEED on parts of pieces: cleared, their memory kept (the report)

// Reserve-only mappings (prot 0, the way Unity / GCs grab address space): the
// console title has little memory for plain anonymous mmap, so the range is
// reserved without memory and 2 MB pieces get direct memory when mprotect (or
// a MAP_FIXED mmap) turns them on.
int sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t align);

#define VCHUNK (2u << 20)
typedef struct {
    char *base;
    size_t len;
    uint8_t *committed; // per VCHUNK
    int64_t *phys;
    uint32_t *dropped;  // per VCHUNK: its 64 KB parts given back (MADV_DONTNEED) and kept from the game (no access)
    int lazy;           // the protection its pages get when first touched (0: only by mprotect / MAP_FIXED)
    int file_fd;        // (a file's read-only mapping, lazy) its pieces read from here at their first touch; -1: none
    int64_t file_off;
    size_t asked;       // the length the game asked (len is it rounded up to 2 MB pieces)
    uint32_t *gone;     // per VCHUNK: its 64 KB parts the game unmapped (vres_unmap_part); NULL: none yet
} vreserve;
// (256 was full after a few Roblox teleports: every reservation it unmapped in parts, or whole
// but smaller than its 2 MB piece, stayed here for ever - "no way to reserve 24 KB", then its
// allocator's memory taken as real memory and the console out of it, 2026-12-11)
#define VRES_MAX 1024
static vreserve vres[VRES_MAX];
static int vres_count;

static vreserve *vres_at(const void *addr) {
    for (int i = 0; i < vres_count; i++)
        if ((const char *)addr >= vres[i].base && (const char *)addr < vres[i].base + vres[i].len)
            return &vres[i];
    return NULL;
}

#ifndef MAP_GUARD
#define MAP_GUARD 0x2000
#endif

// Address space without memory. Tries, logging each answer (first calls):
// FreeBSD's MAP_GUARD, then sceKernelReserveVirtualRange a few ways.
static void *vres_reserve(size_t len, void *hint) {
    static int tries_logged;
    int log = tries_logged++ < 4;
    size_t sz = (len + VCHUNK - 1) & ~(size_t)(VCHUNK - 1);
    if (vres_count == VRES_MAX) {
        static int told;
        if (!told++) droid_log("reserve: the reservations' table is full (%d)", vres_count);
        return NULL;
    }
    // where the game asked, when it is free (Linux's hint: Genshin Impact's GC builds its heap
    // at 0x7000000000 and counts from there - elsewhere, its sizes came out negative)
    if (hint && !((uintptr_t)hint & (VCHUNK - 1))) {
        void *t = mmap(hint, sz, PROT_NONE, MAP_GUARD, -1, 0);
        void *got = t == hint ? hint : NULL;
        if (!got && t != MAP_FAILED) munmap(t, sz);
        if (!got) {
            void *h = hint;
            int rc = sceKernelReserveVirtualRange(&h, sz, 0, VCHUNK);
            if (rc == 0 && h == hint) got = hint;
            else if (rc == 0) sceKernelMunmap(h, sz);
        }
        static int told;
        if (told++ < 20) droid_log("reserve %zu KB at the game's %p: %s", sz >> 10, hint, got ? "there" : "taken (elsewhere)");
        if (got) {
            size_t chunks = sz / VCHUNK;
            vreserve *v = &vres[vres_count];
            v->committed = calloc(chunks, 1);
            v->phys = calloc(chunks, sizeof(int64_t));
            v->dropped = calloc(chunks, sizeof(uint32_t));
            if (!v->committed || !v->phys) return NULL;
            v->base = got;
            v->len = sz;
            v->asked = len;
            v->gone = NULL;
            v->file_fd = -1;
            v->file_off = 0;
            vres_count++;
            return got;
        }
    }
    void *a = mmap(droid_va_hint(sz + VCHUNK), sz + VCHUNK, PROT_NONE, MAP_GUARD, -1, 0);
    if (log) droid_log("reserve %zu KB: MAP_GUARD -> %p (errno %d)", sz >> 10, a, a == MAP_FAILED ? errno : 0);
    if (a != MAP_FAILED) { // align the start to a chunk
        uintptr_t u = ((uintptr_t)a + VCHUNK - 1) & ~(uintptr_t)(VCHUNK - 1);
        a = (void *)u;
    } else {
        static const struct { uintptr_t hint; size_t align; } ways[] = {
            { 1, 2u << 20 }, { 1, 0x10000 }, { 0, 0x10000 }, { 0, 0x4000 }, // 1: our hint (out of RADV's window)
        };
        a = NULL;
        for (size_t w = 0; w < sizeof(ways) / sizeof(ways[0]); w++) {
            void *h = ways[w].hint ? droid_va_hint(sz) : NULL;
            int rc = sceKernelReserveVirtualRange(&h, sz, 0, ways[w].align);
            if (log) droid_log("reserve %zu KB: sceKernelReserveVirtualRange(hint %#lx, align %#zx) = %#x -> %p",
                               sz >> 10, (unsigned long)ways[w].hint, ways[w].align, rc, h);
            if (rc == 0) {
                a = h;
                break;
            }
        }
        if (!a) return NULL;
    }
    size_t chunks = sz / VCHUNK;
    vreserve *v = &vres[vres_count];
    v->committed = calloc(chunks, 1);
    v->phys = calloc(chunks, sizeof(int64_t));
    v->dropped = calloc(chunks, sizeof(uint32_t));
    v->file_fd = -1;
    v->file_off = 0;
    if (!v->committed || !v->phys) return NULL;
    v->base = a;
    v->len = sz;
    v->asked = len;
    v->gone = NULL;
    vres_count++;
    if ((vres_count & 127) == 0) droid_log("reserve: %d reservations open", vres_count);
    return a;
}

// The direct-memory type for the game's memory: 12 unless the speed test (droid_bench)
// found a faster one. Code (exec) always 12.
static int vres_type = 12;

// Gives [addr, addr+len) memory (zeroed) with prot. 0 = ok.
// Parts of a piece given back (vres_drop) used again: access back, zeros in them (as Linux gives after
// MADV_DONTNEED). bits: the 64 KB parts of piece i
#define VPART (64u << 10)
static void vres_restore(vreserve *v, size_t i, uint32_t bits) {
    if (!v->dropped || !(bits &= v->dropped[i])) return;
    for (int b = 0; b < 32; b++)
        if (bits & (1u << b)) {
            char *at = v->base + i * VCHUNK + (size_t)b * VPART;
            sceKernelMprotect(at, VPART, (v->lazy & 4) ? 0x07 : 0x03);
            memset(at, 0, VPART);
        }
    v->dropped[i] &= ~bits;
}
static int vres_commit(vreserve *v, const void *addr, size_t len, int prot) {
    size_t from = (size_t)((const char *)addr - v->base) / VCHUNK;
    size_t to = (size_t)((const char *)addr + len - v->base + VCHUNK - 1) / VCHUNK;
    if (to > v->len / VCHUNK) to = v->len / VCHUNK;
    // read+write first, executable after (the mprotect below): the console refuses a mapping
    // made executable at once - V8 (Vector, Shadow Fight 3 / 4) stopped out of memory there
    int kprot = 0x03;
    for (size_t i = from; i < to; i++) {
        if (v->committed[i]) {
            if (v->dropped && v->dropped[i]) { // its given-back parts in this range: in use again
                const char *pb = v->base + i * VCHUNK;
                const char *a0 = (const char *)addr > pb ? (const char *)addr : pb;
                const char *a1 = (const char *)addr + len < pb + VCHUNK ? (const char *)addr + len : pb + VCHUNK;
                uint32_t bits = 0;
                for (size_t b = (size_t)(a0 - pb) / VPART; b < 32 && pb + b * VPART < a1; b++) bits |= 1u << b;
                vres_restore(v, i, bits);
            }
            continue;
        }
        int64_t phys = 0;
        void *at = v->base + i * VCHUNK;
        static int fails;
        int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), VCHUNK, VCHUNK,
                                               (prot & 4) ? 12 : vres_type, &phys);
        if (rc != 0) {
            if (lazy_in_fault) lazy_fails++;
            else if (fails++ < 4) droid_log("commit: allocate 2 MB = %#x", rc);
            return -1;
        }
        void *scratch = NULL; // (the same memory somewhere nobody looks: zeroed and filled there first)
        int pre = sceKernelMapDirectMemory(&scratch, VCHUNK, kprot, 0, phys, VCHUNK) == 0 && scratch != NULL;
        char *fill_at = pre ? (char *)scratch : NULL;
        if (pre) {
            memset(fill_at, 0, VCHUNK);
            if (v->file_fd >= 0) { // a file's read-only mapping: this piece's bytes, now (pread: fine in a fault)
                size_t got = 0;
                while (got < VCHUNK) {
                    const ssize_t r = pread(v->file_fd, fill_at + got, VCHUNK - got, v->file_off + (int64_t)(i * VCHUNK + got));
                    if (r <= 0) break;
                    got += (size_t)r;
                }
            }
            sceKernelMunmap(scratch, VCHUNK);
        }
        rc = sceKernelMapDirectMemory(&at, VCHUNK, kprot, 0x10 /* fixed */, phys, VCHUNK);
        if (rc != 0) {
            if (lazy_in_fault) lazy_fails++;
            else if (fails++ < 4) droid_log("commit: map 2 MB at %p = %#x", (void *)(v->base + i * VCHUNK), rc);
            sceKernelReleaseDirectMemory(phys, VCHUNK);
            return -1;
        }
        if (!pre) { // (no scratch mapping: as before, at its address)
            memset(at, 0, VCHUNK);
            if (v->file_fd >= 0) {
                size_t got = 0;
                while (got < VCHUNK) {
                    const ssize_t r = pread(v->file_fd, (char *)at + got, VCHUNK - got, v->file_off + (int64_t)(i * VCHUNK + got));
                    if (r <= 0) break;
                    got += (size_t)r;
                }
            }
        }
        v->committed[i] = 1;
        v->phys[i] = phys;
    }
    if (prot & 4) sceKernelMprotect(addr, len, 0x07);
    return 0;
}

// MADV_DONTNEED on lazy memory: whole 2 MB pieces give their memory back (and read as zeros when
// touched again, as on Linux); the ends are cleared by hand. 1 when addr was lazy memory.
static int vres_drop(void *addr, size_t len) {
    dmap_enter();
    vreserve *v = vres_at(addr);
    if (v && !v->lazy) { // a plain reservation: zeros in what it has, as Linux leaves it
        char *z = addr, *zend = z + len;
        if (zend > v->base + v->len) zend = v->base + v->len;
        while (z < zend) {
            const size_t zi = (size_t)(z - v->base) / VCHUNK;
            char *znext = v->base + (zi + 1) * VCHUNK;
            char *zstop = znext < zend ? znext : zend;
            if (v->committed[zi]) memset(z, 0, (size_t)(zstop - z));
            z = zstop;
        }
        dmap_leave();
        return 1;
    }
    if (!v) {
        dmap_leave();
        return 0;
    }
    char *from = addr, *end = from + len;
    if (end > v->base + v->len) end = v->base + v->len;
    size_t given = 0;
    while (from < end) {
        const size_t i = (size_t)(from - v->base) / VCHUNK;
        char *chunk = v->base + i * VCHUNK, *next = chunk + VCHUNK;
        char *stop = next < end ? next : end;
        extern int droid_quirks; // app_main.c: QUIRK_UNREAL 4
        static int parts_on = -1;
        if (parts_on < 0) parts_on = (droid_quirks & 4) && !droid_tool("NoLazyParts");
        if (v->committed[i] && parts_on && v->dropped && !(from == chunk && stop == next)) {
            // Part of a piece: its whole 64 KB parts kept from the game (no access: its next touch
            // faults and gets them back, zeroed) and counted; once all of a piece's parts are given
            // back, the piece goes back to the console. Unreal gives memory back 64 KB at a time:
            // its pieces were only cleared and kept, Fortnite's memory only grew (2026-11-29).
            char *p0 = chunk + (((size_t)(from - chunk) + VPART - 1) / VPART) * VPART;
            char *p1 = chunk + ((size_t)(stop - chunk) / VPART) * VPART;
            if (from < p0) memset(from, 0, (size_t)((p0 < stop ? p0 : stop) - from));
            if (p1 > p0) {
                for (char *q = p0; q < p1; q += VPART) v->dropped[i] |= 1u << ((size_t)(q - chunk) / VPART);
                sceKernelMprotect(p0, (size_t)(p1 - p0), 0);
                if (p1 < stop) memset(p1, 0, (size_t)(stop - p1));
            } else if (p0 < stop) {
                memset(p0, 0, (size_t)(stop - p0));
            }
            lazy_part_bytes += (size_t)(stop - from);
            if (v->dropped[i] == 0xFFFFFFFFu) { // every part given back: the piece's memory back to the console
                void *at = chunk;
                sceKernelMunmap(chunk, VCHUNK);
                sceKernelReleaseDirectMemory(v->phys[i], VCHUNK);
                v->committed[i] = 0;
                v->phys[i] = 0;
                v->dropped[i] = 0;
                sceKernelReserveVirtualRange(&at, VCHUNK, 0x10 /* fixed */, 0);
                given++;
                if (lazy_pieces) lazy_pieces--;
            }
            from = stop;
            continue;
        }
        if (v->committed[i]) {
            if (from == chunk && stop == next) { // a whole piece: its memory back to the console
                void *at = chunk;
                sceKernelMunmap(chunk, VCHUNK);
                sceKernelReleaseDirectMemory(v->phys[i], VCHUNK);
                v->committed[i] = 0;
                v->phys[i] = 0;
                if (v->dropped) v->dropped[i] = 0;
                if (sceKernelReserveVirtualRange(&at, VCHUNK, 0x10 /* fixed */, 0) != 0 || at != (void *)chunk) {
                    static int told;
                    if (!told++) droid_log("lazy memory: a piece given back could not be reserved again (%p)", (void *)chunk);
                }
                given++;
                if (lazy_pieces) lazy_pieces--;
            } else {
                memset(from, 0, (size_t)(stop - from));
                lazy_part_bytes += (size_t)(stop - from);
            }
        }
        from = stop;
    }
    dmap_leave();
    static size_t total;
    total += given;
    static int told;
    if (given && told++ < 6) droid_log("lazy memory: %zu MB given back (MADV_DONTNEED), %zu MB so far", given * (VCHUNK >> 20), total * (VCHUNK >> 20));
    return 1;
}

// Before a system call writes into the game's buffer (read, recv...): the buffer's pieces of lazy
// memory get theirs now. The kernel doesn't fault on a page with no memory, it fails the call (EFAULT).
static volatile int lazy_any;
// Never more than LAZY_STEP at once: a read is asked with the buffer's whole size ("up to 2 GB"),
// not with what the file has - giving all of that memory took 4 GB and more in a blink (Fortnite,
// black for half an hour, 2026-11-27). The callers read in steps of it (droid_lazy_step).
#define LAZY_STEP ((size_t)1 << 20)
static void lazy_report(void);
void droid_lazy_touch(const void *addr, size_t len) {
    if (!lazy_any || !len) return;
    if (len > LAZY_STEP) len = LAZY_STEP;
    dmap_enter();
    vreserve *v = vres_at(addr);
    if (v && v->lazy) (void)vres_commit(v, addr, len, v->lazy);
    dmap_leave();
}
// How much a system call may fill at addr in one go: len, or LAZY_STEP when addr is lazy memory
// (that much has memory now). The caller goes on from there while the call filled all of it.
size_t droid_lazy_step(const void *addr, size_t len) {
    if (!lazy_any || !len) return len;
    dmap_enter();
    vreserve *v = vres_at(addr);
    const int lazy = v && v->lazy;
    if (lazy) {
        if (len > LAZY_STEP) len = LAZY_STEP;
        (void)vres_commit(v, addr, len, v->lazy);
    }
    dmap_leave();
    lazy_report();
    return len;
}

// A fault at addr: inside a lazy reservation, its 2 MB piece gets memory and the access is tried
// again (1). 0: not ours (a real crash). Called from the fault handler, on the faulting thread.
int droid_lazy_fault(const void *addr) {
    static _Thread_local const void *last;
    static _Thread_local int again;
    if (!lazy_any) return 0;
    lazy_in_fault++;
    dmap_enter();
    vreserve *v = vres_at(addr);
    int ok = 0;
    if (v && v->lazy) {
        const size_t i = (size_t)((const char *)addr - v->base) / VCHUNK;
        const int was = v->committed[i];
        if (!was) {
            ok = vres_commit(v, v->base + i * VCHUNK, VCHUNK, v->lazy) == 0;
            if (ok) lazy_pieces++;
        } else if (v->dropped && (v->dropped[i] & (1u << (((size_t)((const char *)addr - v->base) % VCHUNK) / VPART)))) {
            // a part given back (vres_drop), touched again: in use again (access back, zeroed)
            vres_restore(v, i, 1u << (((size_t)((const char *)addr - v->base) % VCHUNK) / VPART));
            ok = 1;
        } else {
            // (another thread gave it memory meanwhile: try again; the same address over and
            // over is a fault of another kind)
            again = last == addr ? again + 1 : 0;
            ok = again < 4;
        }
        last = addr;
    }
    dmap_leave();
    lazy_in_fault--;
    return ok;
}

// The lazy memory in use, said from ordinary code (never from a fault): at each doubling.
void droid_lazy_report(void) { lazy_report(); }
static size_t lazy_pieces_now(void) { return lazy_pieces; } // (2 MB pieces with memory now)
static size_t lazy_part_mb(void) { return lazy_part_bytes >> 20; }
static void lazy_report(void) {
    static size_t said = 0, fails_said = 0;
    const size_t now = lazy_pieces;
    if (now && (said == 0 || now >= said * 2)) {
        said = now;
        droid_log("lazy memory: %zu MB in use", now * (VCHUNK >> 20));
    }
    if (lazy_fails != fails_said) {
        fails_said = lazy_fails;
        droid_log("lazy memory: %zu piece(s) found no memory (the console is out of it)", fails_said);
    }
}

static void vres_release(vreserve *v) {
    for (size_t i = 0; i < v->len / VCHUNK; i++) {
        if (!v->committed[i]) continue;
        sceKernelMunmap(v->base + i * VCHUNK, VCHUNK);
        sceKernelReleaseDirectMemory(v->phys[i], VCHUNK);
    }
    sceKernelMunmap(v->base, v->len);
    free(v->committed);
    free(v->phys);
    free(v->dropped);
    free(v->gone);
    *v = vres[--vres_count];
}

// munmap of part of a reservation (an allocator trimming its alignment, or freeing one segment of
// its arena): its whole 64 KB parts are marked gone; a 2 MB piece all gone gives its memory back
// (and stays reserved, nobody else's); the reservation all gone is released. Parts only partly
// unmapped are kept (never one freed that may still be in use). The parts past what the game
// asked (the rounding to 2 MB) count as gone from the start.
static void vres_unmap_part(vreserve *v, const void *addr, size_t len) {
    const size_t chunks = v->len / VCHUNK;
    if (!v->gone) {
        v->gone = calloc(chunks, sizeof(uint32_t));
        if (!v->gone) return;
        const size_t asked = (v->asked + VPART - 1) / VPART; // parts in use, from the start
        for (size_t p = asked; p < chunks * 32; p++) v->gone[p / 32] |= 1u << (p % 32);
    }
    const char *lo = (const char *)addr, *hi = lo + len;
    if (lo < v->base) lo = v->base;
    if (hi > v->base + v->len) hi = v->base + v->len;
    const size_t p0 = ((size_t)(lo - v->base) + VPART - 1) / VPART, p1 = (size_t)(hi - v->base) / VPART;
    for (size_t p = p0; p < p1; p++) v->gone[p / 32] |= 1u << (p % 32);
    int all = 1;
    for (size_t i = 0; i < chunks; i++) {
        if (v->gone[i] != 0xFFFFFFFFu) {
            all = 0;
            continue;
        }
        if (!v->committed[i]) continue;
        char *chunk = v->base + i * VCHUNK;
        void *at = chunk;
        sceKernelMunmap(chunk, VCHUNK);
        sceKernelReleaseDirectMemory(v->phys[i], VCHUNK);
        v->committed[i] = 0;
        v->phys[i] = 0;
        if (v->dropped) v->dropped[i] = 0;
        if (sceKernelReserveVirtualRange(&at, VCHUNK, 0x10 /* fixed */, 0) != 0 || at != (void *)chunk) {
            static int told;
            if (!told++) droid_log("reserve: a piece unmapped could not be reserved again (%p)", (void *)chunk);
        }
    }
    if (all) {
        static int told;
        if (told++ < 4) droid_log("reserve: %zu KB released in parts (%d reservations open)", v->len >> 10, vres_count - 1);
        vres_release(v);
    }
}

// ---- speed test (once at start): our committed memory vs malloc, file reads into each --

static double bench_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static double bench_mem(const char *what, unsigned char *p, size_t n) {
    double t0 = bench_now();
    for (int r = 0; r < 16; r++) memset(p, r, n);
    double t1 = bench_now();
    volatile uint64_t sum = 0;
    for (int r = 0; r < 16; r++)
        for (size_t i = 0; i < n; i += 8) sum += *(volatile uint64_t *)(p + i);
    double t2 = bench_now();
    double w = 16.0 * n / (t1 - t0) / 1e6, r = 16.0 * n / (t2 - t1) / 1e6;
    droid_log("bench: %s memory: write %.0f MB/s, read %.0f MB/s", what, w, r);
    return w < r ? w : r; // the slower of the two
}

static double bench_file(const char *what, const char *path, unsigned char *p, size_t n, long off) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    double t0 = bench_now();
    ssize_t got = pread(fd, p, n, off);
    double t1 = bench_now();
    unsigned char *tmp = malloc(16384);
    double t2 = bench_now();
    size_t small = 0;
    for (int i = 0; i < 64 && tmp; i++) {
        ssize_t r = pread(fd, tmp, 16384, off + (long)n + i * 16384L);
        if (r > 0) small += (size_t)r;
    }
    double t3 = bench_now();
    free(tmp);
    close(fd);
    double big = got > 0 ? got / (t1 - t0) / 1e6 : 0.0, many = small / (t3 - t2) / 1e6;
    droid_log("bench: %s via %s: %zd bytes in one read %.0f MB/s; 64 x 16 KB reads %.0f MB/s", what, path, got,
              big, many);
    return many;
}

// The title's own folder when /app0 (its mount) reads slower: "" = /app0 is fine.
static char app0_real[128];

// path under /app0 -> the same file in the real folder when that's faster.
const char *droid_real_path(const char *path, char *buf, size_t n) {
    if (!app0_real[0] || strncmp(path, APP0 "/", sizeof(APP0)) != 0) return path;
    snprintf(buf, n, "%s/%s", app0_real, path + sizeof(APP0));
    return buf;
}

// Opening a file through /app0 (the title's own mount) is slow: Fortnite's fopen took ~9 ms each,
// ~200 every 5 s on its game thread, its close ~4 ms (2026-11-29). The same folder by its real path
// (hydroid-apps made the title from /data/homebrew/HYDROID-<game file name, no extension>) is timed
// against it at the first read-only open; such opens go there when it is clearly faster. Writes stay
// on /app0 (the write service and the console's rules for an app's writes). tools.txt "SlowOpen": off.
static char fast_base[300];
static int fast_on;
static pthread_once_t fast_once = PTHREAD_ONCE_INIT;
static double fast_time_opens(const char *p) {
    const double t0 = bench_now();
    for (int i = 0; i < 16; i++) {
        const int fd = open(p, O_RDONLY);
        if (fd < 0) return -1;
        close(fd);
    }
    return (bench_now() - t0) / 16;
}
static void fast_decide(void) {
    extern char game_dir[256]; // game_settings.c: /app0/data/games/<game file>
    if (droid_tool("SlowOpen") || strncmp(game_dir, APP0 "/", sizeof(APP0)) != 0) return;
    const char *base = strrchr(game_dir, '/');
    char id[200];
    snprintf(id, sizeof(id), "%s", base ? base + 1 : "");
    char *dot = strrchr(id, '.');
    if (dot && (!strcmp(dot, ".xapk") || !strcmp(dot, ".apk") || !strcmp(dot, ".apks") || !strcmp(dot, ".ipa"))) *dot = 0;
    if (!id[0]) return;
    snprintf(fast_base, sizeof(fast_base), "/data/homebrew/HYDROID-%s", id);
    char a[600], b[600];
    snprintf(a, sizeof(a), "%s/game-info.txt", game_dir);
    snprintf(b, sizeof(b), "%s%s/game-info.txt", fast_base, game_dir + sizeof(APP0) - 1);
    struct stat sa, sb;
    if (stat(a, &sa) != 0 || stat(b, &sb) != 0 || sa.st_size != sb.st_size) {
        droid_log("files: %s not the game's folder by another way (or not reachable): opens stay on /app0", fast_base);
        return;
    }
    const double via_app0 = fast_time_opens(a), via_real = fast_time_opens(b);
    fast_on = via_real >= 0 && via_app0 > 0 && via_real * 2 < via_app0;
    droid_log("files: a read-only open takes %.2f ms through /app0, %.2f ms through %s: %s", via_app0 * 1e3, via_real * 1e3,
              fast_base, fast_on ? "read-only opens go there" : "they stay on /app0");
}
const char *droid_fast_read_path(const char *path, char *buf, size_t n) {
    if (strncmp(path, APP0 "/data/", sizeof(APP0 "/data/") - 1) != 0) return path;
    pthread_once(&fast_once, fast_decide);
    if (!fast_on) return path;
    snprintf(buf, n, "%s%s", fast_base, path + sizeof(APP0) - 1);
    return buf;
}

static vreserve *vres_at(const void *addr);
static void *vres_reserve(size_t len, void *hint);
static int vres_commit(vreserve *v, const void *addr, size_t len, int prot);

// The game's APKs read once, start to end, on a thread of their own while Unity starts:
// its many small reads later come from the system's file cache.
static void *readahead_thread(void *arg) {
    char *path = arg;
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        char *buf = malloc(1 << 20);
        long long total = 0;
        ssize_t r;
        double t0 = bench_now();
        while (buf && (r = read(fd, buf, 1 << 20)) > 0) total += r;
        droid_log("readahead: %s, %lld MB in %.1f s", path, total >> 20, bench_now() - t0);
        free(buf);
        close(fd);
    }
    free(path);
    return NULL;
}

void droid_readahead(const char *path) {
    pthread_t t;
    if (pthread_create(&t, NULL, readahead_thread, strdup(path)) == 0) pthread_detach(t);
}

// ---- FsBench (the debug tool, tools.txt "FsBench"): what file work costs in each writable
// place the console may give us - Unity's cache (create, write, open, rename, folders) cost
// ~1-11 ms an operation in /app0 (Vector's menus froze for seconds). Logged per place, ms each.
static void fs_bench_one(const char *base) {
    char dir[300], f[340], g[340];
    snprintf(dir, sizeof(dir), "%s/fsbench%d", base, (int)getpid());
    double t0 = bench_now();
    if (mkdir(dir, 0777) != 0) {
        droid_log("FsBench: %s: can't make a folder there (errno %d)", base, errno);
        return;
    }
    double t1 = bench_now();
    char data[4096];
    memset(data, 7, sizeof(data));
    for (int i = 0; i < 20; i++) { // create + write 4 KB + close
        snprintf(f, sizeof(f), "%s/f%d", dir, i);
        int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            (void)!write(fd, data, sizeof(data));
            close(fd);
        }
    }
    double t2 = bench_now();
    for (int i = 0; i < 20; i++) { // open + read + close an existing file
        snprintf(f, sizeof(f), "%s/f%d", dir, i);
        int fd = open(f, O_RDONLY);
        if (fd >= 0) {
            (void)!read(fd, data, sizeof(data));
            close(fd);
        }
    }
    double t3 = bench_now();
    for (int i = 0; i < 20; i++) { // rewrite in place (Unity's __info)
        snprintf(f, sizeof(f), "%s/f%d", dir, i);
        int fd = open(f, O_WRONLY);
        if (fd >= 0) {
            (void)!write(fd, data, 64);
            close(fd);
        }
    }
    double t4 = bench_now();
    for (int i = 0; i < 20; i++) { // rename a file
        snprintf(f, sizeof(f), "%s/f%d", dir, i);
        snprintf(g, sizeof(g), "%s/g%d", dir, i);
        rename(f, g);
    }
    double t5 = bench_now();
    int dir_ok = 0;
    for (int i = 0; i < 10; i++) { // a folder made, renamed, removed
        snprintf(f, sizeof(f), "%s/d%d", dir, i);
        snprintf(g, sizeof(g), "%s/e%d", dir, i);
        mkdir(f, 0777);
        if (rename(f, g) == 0) {
            dir_ok++;
            rmdir(g);
        } else {
            rmdir(f);
        }
    }
    double t6 = bench_now();
    for (int i = 0; i < 20; i++) { // stat
        struct stat st;
        snprintf(g, sizeof(g), "%s/g%d", dir, i);
        stat(g, &st);
    }
    double t7 = bench_now();
    for (int i = 0; i < 20; i++) {
        snprintf(g, sizeof(g), "%s/g%d", dir, i);
        unlink(g);
    }
    double t8 = bench_now();
    rmdir(dir);
    droid_log("FsBench: %s: mkdir %.2f | create+write %.2f | open+read %.2f | rewrite %.2f | rename %.2f | "
              "folder make+rename+remove %.2f (%d/10 renamed) | stat %.3f | unlink %.2f  (ms each)",
              base, (t1 - t0) * 1e3, (t2 - t1) * 1e3 / 20, (t3 - t2) * 1e3 / 20, (t4 - t3) * 1e3 / 20,
              (t5 - t4) * 1e3 / 20, (t6 - t5) * 1e3 / 10, dir_ok, (t7 - t6) * 1e3 / 20, (t8 - t7) * 1e3 / 20);
}
// big writes: up to 1.5 GB in 8 MB writes, MB/s per 256 MB (an app's writes are throttled after a
// burst, ~1.3 GB, then ~2 MB/s - Unity's extraction of a big download), 20 s at most a place
static void fs_bench_bulk(const char *base) {
    char f[300];
    snprintf(f, sizeof(f), "%s/fsbench-bulk%d.bin", base, (int)getpid());
    int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    const size_t chunk = 8u << 20;
    char *buf = malloc(chunk);
    if (!buf) {
        close(fd);
        unlink(f);
        return;
    }
    memset(buf, 0x5a, chunk);
    char line[400];
    int at = snprintf(line, sizeof(line), "FsBench: %s big writes, MB/s per 256 MB:", base);
    double start = bench_now(), step = start;
    long done = 0;
    for (int i = 0; i < 192; i++) { // 192 x 8 MB = 1.5 GB
        if (write(fd, buf, chunk) != (ssize_t)chunk) {
            at += snprintf(line + at, sizeof(line) - (size_t)at, " (write failed, errno %d)", errno);
            break;
        }
        done++;
        if (done % 32 == 0) {
            double t = bench_now();
            at += snprintf(line + at, sizeof(line) - (size_t)at, " %.0f", 256.0 / (t - step));
            step = t;
        }
        if (bench_now() - start > 20) {
            at += snprintf(line + at, sizeof(line) - (size_t)at, " (20 s: stopped at %ld MB)", done * 8);
            break;
        }
    }
    snprintf(line + at, sizeof(line) - (size_t)at, " | %ld MB in %.1f s", done * 8, bench_now() - start);
    droid_log("%s", line);
    free(buf);
    close(fd);
    unlink(f);
}

void droid_fs_bench(void) {
    fs_bench_bulk(APP0 "/data");
    fs_bench_bulk("/download0");
    fs_bench_bulk("/mnt/ext1"); // the M.2 drive (a bfs of its own: its own queue)
    static const char *const places[] = { APP0 "/data", "/data", "/user/temp", "/temp0", "/download0", "/tmp",
                                          APP0, "/system_tmp", "/user/data", "/mnt/ext1" };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) fs_bench_one(places[i]);
}

// Memory and file speed once at start, and the faster choice kept: the direct-memory
// type for the game's memory, and the title's real folder instead of /app0.
void droid_bench(const char *file) {
    const size_t n = 2u << 20;
    unsigned char *heap = malloc(n);
    if (heap) bench_mem("malloc", heap, n);
    // direct-memory types: 12 (now), then others the PS5 may give for CPU memory
    static const int types[] = { 12, 0, 10 };
    double best = 0;
    int best_type = 12;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        int64_t phys = 0;
        void *m = NULL;
        int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), n, n, types[t], &phys);
        if (rc != 0) { droid_log("bench: memory type %d: allocate %#x", types[t], rc); continue; }
        rc = sceKernelMapDirectMemory(&m, n, 0x03, 0, phys, n);
        if (rc != 0) {
            droid_log("bench: memory type %d: map %#x", types[t], rc);
            sceKernelReleaseDirectMemory(phys, n);
            continue;
        }
        char what[48];
        snprintf(what, sizeof(what), "direct type %d", types[t]);
        double v = bench_mem(what, m, n);
        if (heap && t == 0) bench_file("into type 12", file, m, n, 8L << 20);
        if (v > best * 1.5) { best = v; best_type = types[t]; }
        sceKernelMunmap(m, n);
        sceKernelReleaseDirectMemory(phys, n);
    }
    if (best_type != 12) droid_log("bench: game memory now direct type %d (faster)", best_type);
    vres_type = best_type;
    // the APK through /app0 and through the title's real folder
    if (file && heap && strncmp(file, APP0 "/", sizeof(APP0)) == 0) {
        static const char *dirs[] = { APP0 };
        double via_app0 = bench_file("file", file, heap, n, 16L << 20);
        for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
            char real[256];
            snprintf(real, sizeof(real), "%s/%s", dirs[d], file + sizeof(APP0));
            struct stat a, b;
            if (stat(real, &b) != 0 || stat(file, &a) != 0 || a.st_size != b.st_size) continue;
            double v = bench_file("file", real, heap, n, 24L << 20);
            if (v > via_app0 * 2) {
                snprintf(app0_real, sizeof(app0_real), "%s", dirs[d]);
                droid_log("bench: game files now read from %s (faster than /app0)", dirs[d]);
            }
            break;
        }
    }
    free(heap);
}

// Read-only file mappings, kept: Unity maps libil2cpp.so (80 MB) and more for every
// exception's stack trace; read each time, that was GBs. The same file part again: the
// same memory (it's never written); munmap leaves it here for the next time.
typedef struct {
    dev_t dev;
    ino_t ino;
    off_t size;
    time_t mtime;
    long off;
    size_t len;
    void *addr;
} file_map;
#define FILE_MAPS 64
static file_map file_maps[FILE_MAPS];
static int file_map_count;

static file_map *file_map_find(const struct stat *st, long off, size_t len) {
    for (int i = 0; i < file_map_count; i++) {
        file_map *f = &file_maps[i];
        if (f->dev == st->st_dev && f->ino == st->st_ino && f->size == st->st_size && f->mtime == st->st_mtime &&
            f->off == off && f->len == len)
            return f;
    }
    return NULL;
}

static int file_map_at(const void *addr) {
    for (int i = 0; i < file_map_count; i++)
        if (file_maps[i].addr == addr) return 1;
    return 0;
}

static int mm_log(void);
static void mm_say(const char *what, void *addr, size_t len, long a, long b);

// ---- the game's small mappings' direct memory, taken in 32 MB slabs ----------------------------
// Each small mapping (an allocator's 64 KB pages: Fortnite makes ~20000-35000) was a direct
// allocation of its own; with the GL driver's own 16 KB ones between them the console's direct
// memory fell to pieces, until a big piece (a render target, a 2 MB piece of lazy memory, a JIT
// cache's next MB) found no room with GBs free in all - Fortnite's end after ~5 min (2026-11-29).
// Now they take 64 KB slots of 32 MB slabs; a slab goes back to the console once empty (one kept).
// tools.txt "NoSlabs": one allocation each, as before.
#define SLAB_BYTES (32u << 20)
#define SLAB_SLOT (32u << 10) // 32 KB: a 64 KB step takes two (half wasted before: 4.4 GB of Fortnite's 66k mappings)
#define SLAB_SLOTS (SLAB_BYTES / SLAB_SLOT)
#define SLAB_MAX (1u << 20) // mappings up to 1 MB
#define SLABS 512
typedef struct { int64_t phys; uint64_t used[SLAB_SLOTS / 64]; int n_used; } slab_t;
static slab_t slabs[SLABS];
static int slab_count;
static pthread_mutex_t slab_lock = PTHREAD_MUTEX_INITIALIZER;
static int slab_bit(const slab_t *b, int i) { return (int)((b->used[i >> 6] >> (i & 63)) & 1); }
static int slab_find(slab_t *b, int n) { // the first of n free slots in a row, or -1
    if (SLAB_SLOTS - b->n_used < n) return -1;
    for (int i = 0; i + n <= (int)SLAB_SLOTS;) {
        if ((i & 63) == 0 && b->used[i >> 6] == ~0ull) {
            i += 64;
            continue;
        }
        int k = 0;
        while (k < n && !slab_bit(b, i + k)) k++;
        if (k == n) return i;
        i += k + 1;
    }
    return -1;
}
int64_t droid_slab_get(size_t sz) { // direct memory for sz (64 KB steps, up to SLAB_MAX): its phys, or -1
    const int n = (int)((sz + SLAB_SLOT - 1) / SLAB_SLOT);
    if (!n || sz > SLAB_MAX) return -1;
    static int off = -1;
    if (off < 0) off = droid_tool("NoSlabs") != 0;
    if (off) return -1;
    pthread_mutex_lock(&slab_lock);
    int64_t r = -1;
    for (int k = 0; k < slab_count && r < 0; k++) {
        const int i = slab_find(&slabs[k], n);
        if (i >= 0) {
            for (int j = 0; j < n; j++) slabs[k].used[(i + j) >> 6] |= 1ull << ((i + j) & 63);
            slabs[k].n_used += n;
            r = slabs[k].phys + (int64_t)i * SLAB_SLOT;
        }
    }
    if (r < 0 && slab_count < SLABS) {
        int64_t phys = 0;
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), SLAB_BYTES, 2u << 20, 12, &phys) == 0) {
            slab_t *b = &slabs[slab_count++];
            memset(b, 0, sizeof *b);
            b->phys = phys;
            for (int j = 0; j < n; j++) b->used[j >> 6] |= 1ull << (j & 63);
            b->n_used = n;
            r = phys;
            static int told;
            if (told++ < 3 || (slab_count & 15) == 0) droid_log("mmap: small mappings' memory: slab %d (32 MB)", slab_count);
        }
    }
    pthread_mutex_unlock(&slab_lock);
    return r;
}
int droid_slab_put(int64_t phys, size_t len) { // 1: it was a slab's (its slots free again)
    pthread_mutex_lock(&slab_lock);
    int found = 0;
    for (int k = 0; k < slab_count && !found; k++) {
        slab_t *b = &slabs[k];
        if (phys < b->phys || phys >= b->phys + (int64_t)SLAB_BYTES) continue;
        found = 1;
        const int i0 = (int)((phys - b->phys) / SLAB_SLOT), n = (int)((len + SLAB_SLOT - 1) / SLAB_SLOT);
        for (int j = 0; j < n && i0 + j < (int)SLAB_SLOTS; j++)
            if (slab_bit(b, i0 + j)) b->used[(i0 + j) >> 6] &= ~(1ull << ((i0 + j) & 63)), b->n_used--;
        if (b->n_used <= 0 && slab_count > 1) { // empty: back to the console (one slab kept for the next)
            sceKernelReleaseDirectMemory(b->phys, SLAB_BYTES);
            slabs[k] = slabs[--slab_count];
        }
    }
    pthread_mutex_unlock(&slab_lock);
    return found;
}
static void *l_mmap(void *addr, size_t len, int prot, int flags, int fd, long off) {
    if (fd >= 0 && vfile_owns(fd)) { // (a file read out of the .ipa: no mapping of it)
        droid_log("mmap of a file read from the .ipa (fd %d, %zu bytes): refused", fd, len);
        errno = ENODEV;
        return (void *)-1;
    }
    if (fd >= 0) wb_flush(fd);
    if (mm_log()) mm_say("mmap", addr, len, prot, flags);
    if ((long)len < 0) { // a size gone negative: who asks (once), and no mapping
        static int told;
        if (!told++) {
            extern void arm_guest_fp_chain(const char *why);
            droid_log("mmap: a negative size %#zx asked (at %p)", len, addr);
            arm_guest_fp_chain("negative mmap");
        }
        errno = ENOMEM;
        return MAP_FAILED;
    }
    static int logged;
    if (logged < 24) {
        logged++;
        droid_log("mmap(%p, %zu KB, prot %d, flags %#x, fd %d, off %ld)", addr, len >> 10, prot, flags, fd, off);
    }
    dmap_enter();
    vreserve *v = (flags & L_MAP_FIXED) ? vres_at(addr) : NULL;
    if (v) { // MAP_FIXED over a reservation: turn that part on
        if (v->gone) { // (parts unmapped before: in use again)
            const char *lo = addr, *hi = lo + len;
            if (hi > v->base + v->len) hi = v->base + v->len;
            for (size_t p = (size_t)(lo - v->base) / VPART; v->base + p * VPART < hi; p++) v->gone[p / 32] &= ~(1u << (p % 32));
        }
        int rc = vres_commit(v, addr, len, prot ? prot : 3);
        dmap_leave();
        return rc == 0 ? addr : MAP_FAILED;
    }
    // Readable / writable address space far larger than the console's memory, asked at once
    // (MAP_NORESERVE, or simply more than there is): Linux gives every page its memory when it is
    // first touched. Unreal Engine 5's allocator asks 48 GB so at its start - refused, Fortnite
    // stopped in its own "recursive initialization" abort before a frame (2026-11-27). Reserved
    // here, and each 2 MB piece gets memory at its first touch (droid_lazy_fault, from the fault
    // handler).
    // Only with MAP_NORESERVE (0x4000): Genshin Impact's 4 GB heap, asked plainly, is read into by
    // system calls, which fail on a page with no memory yet instead of faulting - its title screen
    // stayed black when that heap was lazy too (2026-11-27). Those get real memory at once, as before.
    // A gigabyte or more asked plainly is lazy too: Genshin Impact's 4 GB heap, taken whole at its
    // start, left the console with 12 MB when the game reached its server list - the next JIT
    // cache had no memory and the game closed (2026-11-27). (That heap was lazy once before and
    // the screen stayed black: the JIT's own fault path didn't know lazy memory yet, and a system
    // call into an untouched page failed. Both are handled now: arm_cpu.cpp's bad(), droid_lazy_touch.)
    if ((flags & L_MAP_ANON) && prot != 0 && !(flags & L_MAP_FIXED) &&
        (((flags & 0x4000) && len >= (256u << 20)) || len >= ((size_t)1 << 30))) {
        void *r = vres_reserve(len, addr);
        vreserve *made = r ? vres_at(r) : NULL;
        if (made) made->lazy = prot & 3 ? 3 : 1, lazy_any = 1;
        dmap_leave();
        static int told;
        if (told++ < 8) droid_log("mmap: %zu MB of lazy memory (flags %#x): %s", len >> 20, flags, r ? "reserved, pages get memory when touched" : "no address space for it");
        if (r) return r;
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if ((flags & L_MAP_ANON) && prot == 0 && !(flags & L_MAP_FIXED)) {
        void *r = vres_reserve(len, addr);
        dmap_leave();
        if (r) return r;
        droid_log("mmap: no way to reserve %zu KB; trying real memory", len >> 10);
        prot = 3; // falls through to the direct-memory path below
    }
    dmap_leave();
    // A file (IL2CPP's global-metadata.dat ...): read into our own memory, never a
    // host file mapping (a title's file mmap isn't to be trusted). Read-only use only.
    int file = !(flags & L_MAP_ANON) && fd >= 0 && !(flags & L_MAP_FIXED) && !getenv("DROID_HOST_MMAP");
    if (file && ramdb_owns(fd)) { errno = ENODEV; return MAP_FAILED; }
    // X86Native: a big shared, writable file mapping (Roblox's memProfStorage*.json: 1.2 GB) can only be a
    // copy in direct memory here, never written back - refused as Linux would without the memory; the game
    // logs it and goes on without (it checks MAP_FAILED). The ARM path never asked for it.
    extern int droid_x86_game;
    if (droid_x86_game && file && (prot & 2) && (flags & 1) && len >= (256u << 20)) {
        droid_log("mmap file: fd %d, %zu MB shared and writable: refused (ENOMEM)", fd, len >> 20);
        errno = ENOMEM;
        return MAP_FAILED;
    }
    struct stat fst;
    int cacheable = file && !(prot & 2) && fstat(fd, &fst) == 0;
    if (cacheable) {
        dmap_enter();
        file_map *hit = file_map_find(&fst, off, len);
        void *a = hit ? hit->addr : NULL;
        dmap_leave();
        if (a) {
            static int hits;
            if (hits++ % 100 == 0) droid_log("mmap file: %zu KB at offset %ld again: kept copy (%d times)", len >> 10, off, hits);
            return a;
        }
    }
    static int file_logged;
    if (file && file_logged++ < 40)
        droid_log("mmap file: fd %d, %zu KB at offset %ld, prot %d, flags %#x", fd, len >> 10, off, prot, flags);
    // A big file mapped to read (64 MB or more: Fortnite maps its own 420 MB libUnreal.so): reserved,
    // each 2 MB piece read from the file at its first touch (the lazy memory's way) instead of the
    // whole file read into memory at once - 420 MB of the console's memory it ran out of
    // (2026-11-29). Its own descriptor (the game may close its one). tools.txt "WholeFileMaps": as before.
    if (cacheable && len >= (64u << 20) && !(off & (VCHUNK - 1)) && !droid_tool("WholeFileMaps")) {
        const int own = l_dup(fd);
        dmap_enter();
        void *r = own >= 0 ? vres_reserve(len, NULL) : NULL;
        vreserve *made = r ? vres_at(r) : NULL;
        if (made) {
            made->lazy = (prot & 4) ? 7 : 3;
            made->file_fd = own;
            made->file_off = off;
            lazy_any = 1;
            if (file_map_count < FILE_MAPS) file_maps[file_map_count++] = (file_map){ fst.st_dev, fst.st_ino, fst.st_size, fst.st_mtime, off, len, r };
        }
        dmap_leave();
        if (made) {
            droid_log("mmap file: fd %d, %zu MB at offset %ld: read as it is touched (lazy)", fd, len >> 20, off);
            return r;
        }
        if (own >= 0) close(own);
    }
    // the game's big memory straight from direct memory: the console's own mmap takes it out
    // of the small pool malloc and thread stacks live on (Shadow Fight 3: "flexible memory free
    // 0 KB", threads refused, its downloads stuck at 0%). Small ones (and MAP_FIXED) stay there.
    dmap_enter();
    // small anonymous mappings (<64 KB: Fortnite's many) stay in the console's flexible pool as
    // before; only the big ones go to direct memory. (All-to-direct made it worse: 75k mappings,
    // 5 GB, and the direct filled sooner - reverted 2026-12-01.)
    int to_direct = (flags & L_MAP_ANON) && !(flags & L_MAP_FIXED) && (len >= (64 << 10) || droid_flex_low()) &&
                    dmap_count < DMAPS - 64;
    if ((flags & L_MAP_ANON) && !(flags & L_MAP_FIXED) && !to_direct) {
        static int told;
        if (!told++) droid_log("mmap: the direct mappings' table is full (%d): this one from the flexible pool", dmap_count);
    }
    dmap_leave();
    if (!file && !to_direct) {
        int hf = (flags & 3) | ((flags & L_MAP_FIXED) ? MAP_FIXED : 0) | ((flags & L_MAP_ANON) ? MAP_ANON : 0);
        void *p = mmap(addr, len, prot, hf, (flags & L_MAP_ANON) ? -1 : fd, off);
        if (p != MAP_FAILED || (flags & L_MAP_FIXED)) return p;
        static int told;
        if (!told++) droid_log("mmap: host mmap refused (%d), using direct memory", errno);
    }
    size_t sz = (len + 0xFFFF) & ~(size_t)0xFFFF;
    int64_t phys = 0;
    // where the game asked (a hint, as on Linux: tried, else ours), or ours: out of RADV's window
    void *sva = !(addr && !((uintptr_t)addr & 0xFFFF)) ? droid_sva_alloc(sz) : NULL; // (small ones: packed, reused)
    void *m = addr && !((uintptr_t)addr & 0xFFFF) ? addr : sva ? sva : droid_va_hint(sz);
    const int from_slab = !file && (flags & L_MAP_ANON) && (phys = droid_slab_get(sz)) >= 0;
    if (!from_slab && sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), sz, 0x10000, 12, &phys) != 0) {
        static int told;
        if (told++ < 10) droid_log("mmap: no direct memory for %zu KB: the game's mmap fails", sz >> 10);
        return MAP_FAILED;
    }
    int mrc = sceKernelMapDirectMemory(&m, sz, 0x03, 0, phys, 0x10000);
    if (mrc != 0 && m != NULL && addr) { // its address refused: ours
        m = droid_va_hint(sz);
        mrc = sceKernelMapDirectMemory(&m, sz, 0x03, 0, phys, 0x10000);
    }
    if (mrc != 0 && sva && m == sva) { // (our small range's address refused: one of droid_va_hint's)
        droid_sva_free(sva, sz);
        sva = NULL;
        m = droid_va_hint(sz);
        mrc = sceKernelMapDirectMemory(&m, sz, 0x03, 0, phys, 0x10000);
    }
    if (sva && m != sva) droid_sva_free(sva, sz); // (placed elsewhere: those slots unused)
    if (mrc != 0) {
        if (!droid_slab_put(phys, sz)) sceKernelReleaseDirectMemory(phys, sz);
        static int told;
        if (told++ < 10) droid_log("mmap: %zu KB of direct memory could not be mapped (%#x): the game's mmap fails", sz >> 10, (unsigned)mrc);
        return MAP_FAILED;
    }
    memset(m, 0, sz);
    if (!(flags & L_MAP_ANON) && fd >= 0) {
        size_t got = 0;
        while (got < len) {
            ssize_t r = pread(fd, (char *)m + got, len - got, off + (long)got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got < len) { // (an anonymous-memory file: pread reads nothing on the PS5; lseek + read does)
            const off_t was = lseek(fd, 0, SEEK_CUR);
            if (was >= 0 && lseek(fd, (off_t)(off + (long)got), SEEK_SET) >= 0) {
                while (got < len) {
                    const ssize_t r = read(fd, (char *)m + got, len - got);
                    if (r <= 0) break;
                    got += (size_t)r;
                }
                lseek(fd, was, SEEK_SET);
            }
        }
        if (file_logged <= 40) droid_log("mmap file: read %zu of %zu bytes -> %p", got, len, m);
        if (cacheable && got == len) {
            dmap_enter();
            if (file_map_count < FILE_MAPS && !file_map_find(&fst, off, len))
                file_maps[file_map_count++] = (file_map){ fst.st_dev, fst.st_ino, fst.st_size, fst.st_mtime, off, len, m };
            dmap_leave();
        }
    }
    if (prot & 4) sceKernelMprotect(m, sz, 0x07);
    dmap_enter();
    dm_made++, dm_made_bytes += sz;
    if (dmap_count < DMAPS) dmap_add(m, sz, phys);
    else {
        static int told;
        if (!told++) droid_log("mmap: the direct mappings' table is full: a mapping not kept track of (%zu KB)", sz >> 10);
    }
    dmap_leave();
    return m;
}

// Only a whole direct-memory block is given back. Allocators map extra and unmap
// the unaligned ends (start or tail of the block): that part just stays mapped.
// DROID_MM_LOG=1: every memory call of the game, with who made it (a JIT of its own: V8)
static int mm_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("DROID_MM_LOG") != NULL || droid_tool("MemTrace"); // MemTrace
    return on;
}
static void mm_say(const char *what, void *addr, size_t len, long a, long b) {
    char from[64];
    arm_call_from(from, sizeof(from));
    droid_log("mm: %s(%p, %zu KB, %#lx, %#lx) from %s", what, addr, len >> 10, a, b, from);
}

static int l_munmap(void *addr, size_t len) {
    if (mm_log()) mm_say("munmap", addr, len, 0, 0);
    dmap_enter();
    if (file_map_at(addr)) { // a kept file mapping: stays for the next mmap of it
        dmap_leave();
        return 0;
    }
    vreserve *v = vres_at(addr);
    if (v) { // the whole reservation goes; part of it stays reserved
        if ((char *)addr == v->base && (len >= v->len || len >= v->asked)) vres_release(v);
        else vres_unmap_part(v, addr, len);
        dmap_leave();
        return 0;
    }
    { // one of ours by its start (the hash), else inside one (a search, only within their span)
        const unsigned h = dmap_hash_slot(addr);
        int i = h < DMAP_HASH ? dmap_hidx[h] - 1 : -1;
        if (i < 0 && (uintptr_t)addr >= dmap_lo && (uintptr_t)addr < dmap_hi)
            for (int k = 0; k < dmap_count; k++) {
                char *b = dmaps[k].addr;
                if ((char *)addr >= b && (char *)addr < b + dmaps[k].len) { i = k; break; }
            }
        if (i >= 0) {
            char *b = dmaps[i].addr;
            const size_t blen = dmaps[i].len;
            if ((char *)addr == b && len >= blen) {
                sceKernelMunmap(b, blen);
                if (!droid_slab_put(dmaps[i].phys, blen)) sceKernelReleaseDirectMemory(dmaps[i].phys, blen);
                dmap_remove(i);
                droid_sva_free(b, blen);
                dm_whole++, dm_whole_bytes += blen;
            } else {
                // Part of one given back (an allocator trimming an over-sized mapping to its alignment:
                // Unreal's): the 64 KB steps wholly inside it go back to the console, the rest stays.
                // Kept whole before - each trim's memory never came back (Fortnite near 15 GB, 2026-11-29).
                uintptr_t from = ((uintptr_t)addr + 0xFFFF) & ~(uintptr_t)0xFFFF;
                uintptr_t to = ((uintptr_t)addr + len) & ~(uintptr_t)0xFFFF;
                if (to > (uintptr_t)b + blen) to = (uintptr_t)b + blen;
                if (from < (uintptr_t)b) from = (uintptr_t)b;
                if (to > from) {
                    const int64_t phys = dmaps[i].phys;
                    const size_t off = from - (uintptr_t)b, cut = to - from, tail = (uintptr_t)b + blen - to;
                    sceKernelMunmap((void *)from, cut);
                    if (!droid_slab_put(phys + (int64_t)off, cut)) sceKernelReleaseDirectMemory(phys + (int64_t)off, cut);
                    droid_sva_free((void *)from, cut);
                    dm_part++, dm_part_bytes += cut;
                    dmap_remove(i);
                    if (off) dmap_add(b, off, phys);
                    if (tail && dmap_count < DMAPS) dmap_add((void *)to, tail, phys + (int64_t)(off + cut));
                } else {
                    dm_kept++, dm_kept_bytes += len;
                }
            }
            dmap_leave();
            return 0;
        }
    }
    dmap_leave();
    // the PS5's pages are 16 KB, Android's 4 KB: a munmap at a 4 KB step (V8 trims its pages
    // so) would take the whole 16 KB page with what is still in use below it. Only the 16 KB
    // pages wholly inside go (the PC does the same: what shows here shows there)
    uintptr_t from = ((uintptr_t)addr + 0x3fff) & ~(uintptr_t)0x3fff;
    uintptr_t to = ((uintptr_t)addr + len) & ~(uintptr_t)0x3fff;
    if (to <= from) return 0;
    return munmap((void *)from, to - from);
}

static int l_mprotect(void *addr, size_t len, int prot) {
    if (mm_log()) mm_say("mprotect", addr, len, prot, 0);
    static int logged;
    extern int droid_log_detail; // app_main.c: after a silent end, every one (up to 3000)
    if (logged < 24 || (droid_log_detail && logged < 3000)) {
        logged++;
        droid_log("mprotect(%p, %zu KB, prot %d)", addr, len >> 10, prot);
    }
    dmap_enter();
    vreserve *v = vres_at(addr);
    if (v) { // turning part of a reservation on; turning it off keeps the memory
        int rc = prot ? vres_commit(v, addr, len, prot) : 0;
        dmap_leave();
        if (rc != 0) errno = ENOMEM;
        return rc;
    }
    dmap_leave();
#ifndef DROID_PC
    // Unreal games: the game thinks pages are 4 KB, the console's are 16 KB. Taking write (or all)
    // access away from part of a 16 KB page took it from its neighbours too (V8 made one 4 KB page
    // read-only, then wrote next to it: Wuthering Waves' crash). Only whole 16 KB pages lose it.
    if (!(prot & 2)) { // (every game since 2026-12-03: Roblox's 4 KB read+exec page next to its writable ones)
        uintptr_t s = ((uintptr_t)addr + 0x3FFF) & ~(uintptr_t)0x3FFF;
        uintptr_t e = ((uintptr_t)addr + len) & ~(uintptr_t)0x3FFF;
        if (s >= e) {
            static int told_trim;
            if (!(droid_quirks & QUIRK_UNREAL) && told_trim++ < 5)
                droid_log("mprotect(%p, %zu KB, prot %d): less than a 16 KB page: left as it is", addr, len >> 10, prot);
            return 0;
        }
        addr = (void *)s;
        len = e - s;
    }
#endif
    if (mprotect(addr, len, prot) == 0) return 0;
    return sceKernelMprotect(addr, len, prot) == 0 ? 0 : -1;
}

int sceKernelQueryMemoryProtection(void *addr, void **start, void **end, uint32_t *prot);
static int l_madvise(void *addr, size_t len, int advice) {
    if (mm_log()) mm_say("madvise", addr, len, advice, 0);
    static int told;
    if (told < 16) {
        told++;
        droid_log("madvise(%p, %zu KB, %d)", addr, len >> 10, advice);
    }
    // Linux's MADV_DONTNEED (4) on private memory: the pages read as zeros after. miHoYo's
    // Noelle GC gives pages back so and reuses them uncleared (Genshin Impact: its dictionaries
    // came out broken, "Index was outside the bounds of the array"). FreeBSD keeps the bytes.
    // (miHoYo's and Unreal games only: every other game had it as nothing, and works so)
    if (advice == 4 && len && vres_drop(addr, len)) return 0; // lazy memory: as Linux, for any game
    if (advice != 4 || !len || !(droid_quirks & (QUIRK_MIHOYO | QUIRK_UNREAL))) return 0;
    // A loaded library was a file mapping on Android: MADV_DONTNEED there re-reads the file.
    // (Wuthering Waves' packer decrypts half the code and drops the rest this way.)
    if (droid_quirks & QUIRK_UNREAL) {
        extern int arm_module_madvise(void *, size_t);
        if (arm_module_madvise(addr, len)) return 0;
    }
#ifdef DROID_PC
    return madvise(addr, len, MADV_DONTNEED);
#else
    // the writable parts cleared by hand (a reservation's untouched part is skipped)
    char *p = (char *)((uintptr_t)addr & ~(uintptr_t)0x3FFF), *end = (char *)addr + len;
    while (p < end) {
        void *s0, *e0;
        uint32_t prot;
        if (sceKernelQueryMemoryProtection(p, &s0, &e0, &prot) != 0) break;
        char *e = (char *)e0 < end ? (char *)e0 : end;
        char *from = (char *)s0 > p ? (char *)s0 : p;
        if (from < (char *)addr) from = (char *)addr;
        if ((prot & 2) && e > from) memset(from, 0, (size_t)(e - from));
        if ((char *)e0 <= p) break;
        p = (char *)e0;
    }
    return 0;
#endif
}

// Big blocks the console's malloc refuses (its pool is small): from direct memory, as a phone's
// malloc would hand them out of mmap. Genshin Impact asks 7 GB (label File) at its first
// resource check: malloc NULL -> "System out of memory", then a read at 0. Only taken when
// malloc failed, so what works stays as it is. free / realloc / malloc_usable_size know them.
#define BIG_ALLOCS 64
static struct { void *addr; size_t len; } big_allocs[BIG_ALLOCS];
static volatile int big_alloc_count;
void *droid_big_alloc(size_t size) {
    if (size < (64u << 20) || big_alloc_count >= BIG_ALLOCS) return NULL;
    void *p = l_mmap(NULL, size, 3, L_MAP_ANON | 0x02 /* MAP_PRIVATE */, -1, 0);
    if (p == MAP_FAILED) {
        char from[64];
        arm_call_from(from, sizeof(from));
        droid_log("malloc: %zu MB refused, and no direct memory for it either (from %s)", size >> 20, from);
        return NULL;
    }
    dmap_enter();
    int i = 0;
    while (i < BIG_ALLOCS && big_allocs[i].addr) i++;
    if (i < BIG_ALLOCS) {
        big_allocs[i].addr = p;
        big_allocs[i].len = size;
        big_alloc_count++;
    }
    dmap_leave();
    if (i == BIG_ALLOCS) {
        l_munmap(p, size);
        return NULL;
    }
    char from[64];
    arm_call_from(from, sizeof(from));
    droid_log("malloc: %zu MB from direct memory (the console's malloc refused) at %p, from %s", size >> 20, p, from);
    return p;
}
// its size if p is one of them, else 0; release: given back too
static size_t big_alloc_find(void *p, int release) {
    if (!big_alloc_count || !p) return 0;
    size_t len = 0;
    dmap_enter();
    for (int i = 0; i < BIG_ALLOCS; i++)
        if (big_allocs[i].addr == p) {
            len = big_allocs[i].len;
            if (release) {
                big_allocs[i].addr = NULL;
                big_alloc_count--;
            }
            break;
        }
    dmap_leave();
    if (len && release) l_munmap(p, len);
    return len;
}
size_t droid_big_size(void *p) { return big_alloc_find(p, 0); }
int droid_big_free(void *p) { return big_alloc_find(p, 1) != 0; }

// guest_heap.c's range: reserved address space, memory given to it as it grows
void *droid_heap_reserve(size_t len) { return vres_reserve(len, NULL); }
int droid_heap_commit(void *addr, size_t len) {
    dmap_enter();
    vreserve *v = vres_at(addr);
    const int rc = v ? vres_commit(v, addr, len, 3) : -1;
    dmap_leave();
    return rc;
}
void *droid_heap_memalign(size_t align, size_t n, int malloc_failed); // guest_heap.c
static void *l_memalign(size_t align, size_t size) {
    void *p = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    if ((p = droid_heap_memalign(align, size, 0))) return p; // (the game's heap of our own, once the pool is low)
    if (size >= (1ull << 30)) { // (a GB or more: who asks, to compare the PC with the console)
        char from[64];
        arm_call_from(from, sizeof(from));
        droid_log("memalign: %zu MB asked, from %s", size >> 20, from);
    }
    if (posix_memalign(&p, align, size) == 0) return p;
    return align <= 0x10000 ? droid_big_alloc(size) : NULL;
}

// ---- fcntl: open-flag numbers, lock commands -------------------------------------

static int linux_open_flags(int h) {
    static const struct { int linux_bit, host; } map[] = {
        { 0100, O_CREAT }, { 0200, O_EXCL }, { 01000, O_TRUNC }, { 02000, O_APPEND },
        { 04000, O_NONBLOCK }, { 040000, O_DIRECTORY }, { 0100000, O_NOFOLLOW },
    };
    int f = h & 3;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (h & map[i].host) f |= map[i].linux_bit;
    return f;
}

#define GETLK_FREE_GAMES "com.king.candycrushsaga" // F_GETLK answers "unlocked" (SQLite WAL)
static int l_fcntl(int fd, int cmd, long arg) {
    if (cmd == 0 || cmd == 1030) wb_forget(fd); // F_DUPFD / F_DUPFD_CLOEXEC
    switch (cmd) {
    case 0: return fcntl(fd, F_DUPFD, (int)arg);
    case 1: return fcntl(fd, F_GETFD);
    case 2: { // F_SETFD (close-on-exec: nothing is ever exec'd here). The console refuses it for
        // pipes; curl then gave up every name lookup ("Cannot resolve destination host")
        int r = fcntl(fd, F_SETFD, (int)arg);
        if (r < 0) {
            static int said;
            if (!said++) droid_log("fcntl(%d, F_SETFD, %ld) refused by the console (errno %d): taken as done", fd, arg, errno);
            r = 0;
        }
        return r;
    }
    case 3: {
        int h = fcntl(fd, F_GETFL);
        return h < 0 ? h : linux_open_flags(h) | (net_nonblock(fd) ? 04000 : 0); // as the game set it
    }
    case 4: {
        net_nonblock_set(fd, (arg & 04000) != 0);
        // only what F_SETFL changes (append, non-blocking, async, direct): Linux ignores the
        // rest, the console refuses the call (Vector's server socket: O_RDWR | O_NONBLOCK,
        // EACCES, "Access denied", its game offline after the first level)
        long changeable = arg & (02000 | 04000 | 020000 | 040000);
        int r = fcntl(fd, F_SETFL, host_open_flags((int)changeable));
        int fionbio_ok = 0;
#ifdef DROID_PC
        { // PS5 rules: the console refuses F_SETFL on a socket (EACCES)
            int ty = 0;
            socklen_t tl = sizeof(ty);
            if (droid_pc_ps5_rules() && getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &tl) == 0) {
                r = -1;
                errno = EACCES;
            }
        }
#endif
#ifndef __linux__
        // the console's sockets ignore O_NONBLOCK through fcntl: a "non-blocking" socket blocked
        // in recv while its server waited for the rest of a POST (Shadow Fight 2's put.php).
        // FIONBIO too (a plain file refuses it, no harm)
        {
            int nb = (arg & 04000) != 0;
            int io = ioctl(fd, FIONBIO, &nb);
            fionbio_ok = io == 0;
            static int said;
            if (io == 0 && said++ < 3) {
                int fl = fcntl(fd, F_GETFL);
                droid_log("fcntl(%d, F_SETFL, %#lx): non-blocking %s through FIONBIO (F_GETFL says %s)", fd, arg,
                          nb ? "on" : "off", fl >= 0 && (fl & O_NONBLOCK) ? "non-blocking" : "blocking");
            }
        }
#endif
        if (r < 0 && fionbio_ok && !(changeable & ~04000L)) r = 0; // non-blocking was all, and it's set
        if (r < 0) { // the console refuses F_SETFL (and FIONBIO) on a socket: net_shim keeps the
            // non-blocking setting itself (MSG_DONTWAIT on every call), set above - done (Vector:
            // "Access denied", its handshake failed, the game offline)
            int ty = 0;
            socklen_t tl = sizeof(ty);
            if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &tl) == 0) r = 0;
        }
        if (r < 0) {
            static int said;
            if (said++ < 4) droid_log("fcntl(%d, F_SETFL, %#lx) failed (errno %d)", fd, arg, errno);
        }
        return r;
    }
    case 5: // F_GETLK: "who holds it?" - nobody (one process): l_type F_UNLCK (2), the struct's first
        // short. Left as asked (a write lock), SQLite saw another process holding its WAL and
        // slept in its busy loop for good (Candy Crush's key-value store: a black screen).
        if (arg > 0x10000 && droid_game_in(GETLK_FREE_GAMES)) *(short *)(uintptr_t)arg = 2;
        return 0;
    case 6: case 7: return 0; // F_SETLK / F_SETLKW: pretend locked
    case 1030: return fcntl(fd, F_DUPFD_CLOEXEC, (int)arg);
    }
    errno = EINVAL;
    return -1;
}

static int l_flock(int fd, int op) {
    (void)fd; (void)op;
    return 0;
}

// ---- signals: bionic's sigset_t is 8 bytes (FreeBSD's 16) ----------------------------

static int l_sigemptyset(uint64_t *s) { *s = 0; return 0; }
static int l_sigfillset(uint64_t *s) { *s = ~0ull; return 0; }
static int l_sigaddset(uint64_t *s, int sig) {
    if (sig < 1 || sig > 64) { errno = EINVAL; return -1; }
    *s |= 1ull << (sig - 1);
    return 0;
}
static int l_sigdelset(uint64_t *s, int sig) {
    if (sig < 1 || sig > 64) { errno = EINVAL; return -1; }
    *s &= ~(1ull << (sig - 1));
    return 0;
}
static long l_signal(int sig, long handler) {
    uint64_t old = 0;
    if (arm_sig_action(sig, (uint64_t)handler, 0, 0x10000000 /* SA_RESTART */, &old, NULL, NULL) != 0) return -1;
    return (long)old;
}
static int l_sigsuspend(const uint64_t *mask) { return arm_sig_suspend(mask ? *mask : 0); }
static int l_pthread_kill(pthread_t t, int sig) { return arm_sig_kill(t, sig); }
static int l_raise(int sig) {
    int rc = arm_sig_kill(pthread_self(), sig);
    if (rc) { errno = rc; return -1; }
    return 0;
}
static int l_pthread_sigmask(int how, const uint64_t *set, uint64_t *old) {
    return arm_sig_mask(how, set, old) == 0 ? 0 : EINVAL;
}
static int l_sigprocmask(int how, const uint64_t *set, uint64_t *old) { return arm_sig_mask(how, set, old); }

// ---- thread stacks: the ARM stack, which the GC scans ------------------------------------

#define GUEST_ATTR_MAGIC 0x4152535441434b31ull // "ARSTACK1"
typedef struct { uint64_t magic, lo, size; } guest_attr;

static int l_pthread_getattr_np(pthread_t t, guest_attr *a) {
    (void)t;
    uint64_t size = 0;
    a->magic = GUEST_ATTR_MAGIC;
    a->lo = arm_guest_stack(&size);
    a->size = size;
    return 0;
}

static int l_pthread_attr_getstack(guest_attr *a, void **addr, size_t *size) {
    if (a->magic == GUEST_ATTR_MAGIC) {
        *addr = (void *)a->lo;
        *size = a->size;
        return 0;
    }
    return pthread_attr_getstack((pthread_attr_t *)a, addr, size);
}

static int l_pthread_attr_getstacksize(guest_attr *a, size_t *size) {
    if (a->magic == GUEST_ATTR_MAGIC) {
        *size = a->size;
        return 0;
    }
    return pthread_attr_getstacksize((pthread_attr_t *)a, size);
}
// a stack the game made for its new thread: its size is what's taken (ARM code runs on the guest
// stack the JIT gives every thread; unanswered, Fortnite's threads got 0 back and no size)
static int l_pthread_attr_setstack(guest_attr *a, void *addr, size_t size) {
    (void)addr;
    if (a->magic == GUEST_ATTR_MAGIC) return 0;
    return pthread_attr_setstacksize((pthread_attr_t *)a, size);
}

static int l_pthread_attr_destroy(guest_attr *a) {
    if (a->magic == GUEST_ATTR_MAGIC) {
        a->magic = 0;
        return 0;
    }
    return pthread_attr_destroy((pthread_attr_t *)a);
}

static int l_sched_getaffinity(int pid, size_t size, uint8_t *mask) {
    (void)pid;
    memset(mask, 0, size);
    if (size) mask[0] = (uint8_t)((1u << droid_game_cpus()) - 1); // (8: 0xff)
    return 0;
}

static int l_gettid(void) { return (int)((uintptr_t)pthread_self() & 0x7fffffff); }

// ---- uname: Linux's struct utsname (6 x 65 bytes) --------------------------------------

static int l_uname(char *u) {
    memset(u, 0, 6 * 65);
    // a Pixel 5 on Android 11: kernel 4.19.81-perf+ (matches ro.kernel.version and build.prop; the old
    // "5.10.0-android" was Android 12+ and contradicted the rest - an EAC tell). nodename: the phone's
    // own hostname, as Android sets it.
    strcpy(u, "Linux");
    strcpy(u + 65, "localhost");
    strcpy(u + 130, "5.15.123-android13-8-g8ca4fd00b8e0");
    strcpy(u + 195, "#1 SMP PREEMPT Thu Nov 6 02:14:33 UTC 2025");
    strcpy(u + 260, "aarch64");
    strcpy(u + 325, "localdomain");
    return 0;
}

static int l_fnmatch(const char *pat, const char *s, int flags) {
    int h = 0; // bionic: NOESCAPE 2, PATHNAME 1, PERIOD 4
    if (flags & 2) h |= FNM_NOESCAPE;
    if (flags & 1) h |= FNM_PATHNAME;
    if (flags & 4) h |= FNM_PERIOD;
    return fnmatch(pat, s, h) == 0 ? 0 : 1;
}

static char *l_basename(const char *path) {
    static __thread char buf[256];
    if (!path || !*path) return ".";
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    size_t start = n;
    while (start > 0 && path[start - 1] != '/') start--;
    size_t len = n - start < sizeof(buf) - 1 ? n - start : sizeof(buf) - 1;
    memcpy(buf, path + start, len);
    buf[len] = 0;
    return buf;
}

typedef struct { long long quot, rem; } l_lldiv_t;
static l_lldiv_t l_lldiv(long long a, long long b) {
    l_lldiv_t r = { a / b, a % b };
    return r;
}

static const char *l_inet_ntop(int af, const void *src, char *dst, socklen_t size) {
    return inet_ntop(af == 10 ? AF_INET6 : af, src, dst, size);
}

// statfs, bionic's LP64 layout: the same numbers as statvfs (libc_extra.c: 128 GB, 64 GB free).
// Unanswered (ENOSYS) Unreal took the disk as full: "Persistent storage Quotas (4709154816)
// exceed available physical storage (0)" (Fortnite, 2026-11-28)
typedef struct {
    uint64_t type, bsize, blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    uint64_t namelen, frsize, flags, spare[4];
} l_statfs_t;
// The filesystem type a phone answers for a path. /proc and /sys are not ext4, and Roblox's
// anti-tamper opens /proc/self/maps, fstats the descriptor it got, and then kicks (304):
// every answer being ext4 is what says "this is not the phone it expects".
static uint32_t statfs_type_for(const char *path) { // FIX-304: no tocar (ver FIX-304.md)
    if (!path || !path[0]) return 0xEF53;              // (ext4's: the app's own files)
    if (!strncmp(path, "/proc", 5)) return 0x9fa0u;    // PROC_SUPER_MAGIC
    if (!strncmp(path, "/sys", 4)) return 0x62656572u; // SYSFS_SUPER_MAGIC
    if (!strncmp(path, "/tmp", 4)) return 0x1021994u;  // TMPFS_MAGIC
    if (!strncmp(path, "/dev", 4)) return 0x1021994u;  // (a phone's /dev is a tmpfs)
    return 0xEF53;
}

static int l_statfs(const char *path, void *buf) {
    l_statfs_t *o = buf;
    memset(o, 0, sizeof(*o));
    o->type = statfs_type_for(path);
    o->bsize = o->frsize = 4096;
    o->blocks = (128ull << 30) / 4096;
    o->bfree = o->bavail = (64ull << 30) / 4096;
    o->files = o->ffree = 1u << 20;
    o->namelen = 255; // (NAME_MAX, as every Linux filesystem reports it)
    return 0;
}

// fd_path: the path this descriptor was opened with (note_fd records it at open). fstatfs on a
// descriptor whose path is unknown falls back to the app's own files, as before.
static const char *fd_path(int fd) {
    if (fd < 0 || fd >= FD_PATHS) return NULL;
    return fd_paths[fd].path;
}
static int l_fstatfs(int fd, void *buf) { return l_statfs(fd_path(fd), buf); }

// bionic's struct passwd (LP64): the app's own user, home = its data folder.
// Unity reads pw_dir when HOME isn't set (the PS5 has no HOME; the PC runner does).
typedef struct {
    char *pw_name, *pw_passwd;
    uint32_t pw_uid, pw_gid;
    char *pw_gecos, *pw_dir, *pw_shell;
} l_passwd;
static l_passwd app_user = {"u0_a100", "", 10100, 10100, "", game_dir, "/system/bin/sh"};

static void *l_getpwuid(unsigned uid) {
    (void)uid;
    return &app_user;
}

static int l_getpwuid_r(unsigned uid, void *pwd, char *buf, size_t n, void **result) {
    (void)uid; (void)buf; (void)n;
    memcpy(pwd, &app_user, sizeof(app_user));
    *result = pwd;
    return 0;
}

static int l_nullptr_int(void) { return 0; }

// ---- *_l: the C locale only ---------------------------------------------------------

// (f)(c): the real libc functions, not FreeBSD's inline rune-table macros
#define LOC1(name, base, T) static T name(T c, void *l) { (void)l; return (T)(base)(c); }
LOC1(l_isdigit_l, isdigit, int)
LOC1(l_islower_l, islower, int)
LOC1(l_isupper_l, isupper, int)
LOC1(l_isxdigit_l, isxdigit, int)
LOC1(l_tolower_l, tolower, int)
LOC1(l_toupper_l, toupper, int)
LOC1(l_iswalpha_l, iswalpha, wint_t)
LOC1(l_iswblank_l, iswblank, wint_t)
LOC1(l_iswcntrl_l, iswcntrl, wint_t)
LOC1(l_iswdigit_l, iswdigit, wint_t)
LOC1(l_iswlower_l, iswlower, wint_t)
LOC1(l_iswprint_l, iswprint, wint_t)
LOC1(l_iswpunct_l, iswpunct, wint_t)
LOC1(l_iswspace_l, iswspace, wint_t)
LOC1(l_iswupper_l, iswupper, wint_t)
LOC1(l_iswxdigit_l, iswxdigit, wint_t)
LOC1(l_towlower_l, towlower, wint_t)
LOC1(l_towupper_l, towupper, wint_t)
static int l_strcoll_l(const char *a, const char *b, void *l) { (void)l; return strcoll(a, b); }
static size_t l_strxfrm_l(char *d, const char *s, size_t n, void *l) { (void)l; return strxfrm(d, s, n); }
static int l_wcscoll_l(const wchar_t *a, const wchar_t *b, void *l) { (void)l; return wcscoll(a, b); }
static size_t l_wcsxfrm_l(wchar_t *d, const wchar_t *s, size_t n, void *l) { (void)l; return wcsxfrm(d, s, n); }
static size_t l_strftime_l(char *s, size_t n, const char *f, const struct tm *t, void *l) {
    (void)l;
    return strftime(s, n, f, t);
}

// ---- more _chk ----------------------------------------------------------------------

static int l_fd_isset_chk(int fd, const fd_set *set, size_t size) {
    (void)size;
    return FD_ISSET(fd, set) ? 1 : 0;
}
static char *l_strchr_chk(const char *s, int c, size_t n) { (void)n; return strchr(s, c); }
static char *l_strncat_chk(char *d, const char *s, size_t n, size_t dn) { (void)dn; return strncat(d, s, n); }
// umask: the PS5's libc has none (its address came out 0: Firebase crashed on it). Ours
// only remembers it; files get the mode they ask for.
static unsigned file_mask = 022;
static unsigned l_umask(unsigned m) {
    unsigned old = file_mask;
    file_mask = m & 0777;
    return old;
}
static unsigned l_umask_chk(unsigned m) { return l_umask(m); }

// ---- bionic's _ctype_ (BSD bits), indexed [1 + c] -------------------------------------
// _ctype_ is a pointer to the table (ctype.h: extern const char *_ctype_), not the table: given the
// table's own address, a library's (_ctype_ + 1)[c] read its bytes as the pointer
// (0x2020202020202000) - Genshin Impact's crash parsing its download list (2026-11-28)

static char bionic_ctype[1 + 256];
static const char *bionic_ctype_ptr = bionic_ctype;

static void build_ctype(void) {
    for (int c = 0; c < 256; c++) {
        char b = 0;
        if (c < 128) {
            if ((isupper)(c)) b |= 0x01;
            if ((islower)(c)) b |= 0x02;
            if ((isdigit)(c)) b |= 0x04;
            if ((isspace)(c)) b |= 0x08;
            if ((ispunct)(c)) b |= 0x10;
            if ((iscntrl)(c)) b |= 0x20;
            if ((isxdigit)(c) && !(isdigit)(c)) b |= 0x40;
            if (c == ' ') b |= (char)0x80;
        }
        bionic_ctype[1 + c] = b;
    }
}

// ---- Android sensors: sensors.c (the DualSense's motion) ------------------------------
extern const struct droid_sym { const char *name; void *fn; } droid_sensor_syms[];

void *activity_window_ptr(void);
void *mediandk_video_window(void *surface); // mediandk.c: a SurfaceTexture's Surface (video games), or NULL
static void *l_window_from_surface(void *env, void *surface) {
    (void)env;
    void *video = mediandk_video_window(surface);
    return video ? video : activity_window_ptr();
}

static int l_pagesize(void) { return droid_page_size(); }

#define L(name, fn) { name, (void *)fn }
static const struct { const char *name; void *fn; } table[] = {
    L("stat", l_stat), L("lstat", l_lstat), L("fstat", l_fstat), L("open", l_open), L("dup", l_dup),
    L("__open_2", l_open_2), L("readdir", l_readdir), L("opendir", l_opendir),
    L("closedir", closedir), L("alphasort", l_alphasort), L("alphasort64", l_alphasort), L("sysconf", l_sysconf),
    L("mbrlen", l_mbrlen), L("mbrtowc", l_mbrtowc), L("mbsnrtowcs", l_mbsnrtowcs),
    L("mbsrtowcs", l_mbsrtowcs), L("wcrtomb", l_wcrtomb), L("wcsnrtombs", l_wcsnrtombs),
    L("__ctype_get_mb_cur_max", l_ctype_get_mb_cur_max),
    L("strtold", l_strtold), L("strtold_l", l_strtold_l), L("wcstold", l_wcstold),
    L("newlocale", l_newlocale), L("uselocale", l_uselocale), L("freelocale", l_freelocale),
    L("setlocale", l_setlocale), L("strtoll_l", l_strtoll_l), L("strtoull_l", l_strtoull_l),
    L("__memmove_chk", l_memmove_chk), L("__read_chk", l_read_chk),
    L("__strlen_chk", l_strlen_chk), L("__vsnprintf_chk", l_vsnprintf_chk),
    L("__FD_SET_chk", l_fd_set_chk), L("setjmp", l_setjmp), L("longjmp", l_longjmp),
    L("sigaction", l_sigaction), L("raise", l_raise), L("kill", l_fail), L("fork", l_fail),
    L("execvp", l_fail), L("waitpid", l_fail), L("setsid", l_fail), L("popen", l_null),
    L("pclose", l_fail), L("socket", l_fail), L("accept", l_fail), L("bind", l_fail),
    L("connect", l_fail), L("listen", l_fail), L("recv", l_fail), L("recvfrom", l_fail),
    L("send", l_fail), L("sendto", l_fail), L("setsockopt", l_fail), L("getsockopt", l_fail),
    L("getsockname", l_fail), L("ioctl", l_fail), L("getaddrinfo", l_eai_fail),
    L("getnameinfo", l_eai_fail), L("freeaddrinfo", l_nothing),
    L("gai_strerror", l_gai_strerror), L("inet_pton", l_zero), L("if_nametoindex", l_zero),
    L("if_indextoname", l_null), L("pthread_setname_np", l_pthread_setname_np),
    L("isatty", l_zero), L("readlink", l_readlink), L("getcwd", l_getcwd), L("chdir", l_chdir),
    L("link", l_no_links), L("symlink", l_no_links), L("linkat", l_no_links), L("symlinkat", l_no_links),
    L("mkdir", l_mkdir), L("rmdir", l_rmdir), L("unlink", l_unlink), L("remove", l_remove), L("access", l_access),
    L("chmod", l_chmod), L("truncate", l_truncate), L("rename", l_rename), L("realpath", l_realpath),
    // Unity / IL2CPP
    L("clock", l_clock), L("clock_getres", l_clock_getres),
    L("pthread_condattr_setclock", l_condattr_setclock), L("mmap", l_mmap), L("munmap", l_munmap),
    L("pthread_mutexattr_init", l_mutexattr_init), L("pthread_mutexattr_destroy", l_mutexattr_destroy),
    L("pthread_mutexattr_settype", l_mutexattr_settype), L("pthread_mutexattr_gettype", l_mutexattr_gettype),
    L("pthread_mutexattr_setpshared", l_mutexattr_setpshared), L("pthread_mutexattr_getpshared", l_mutexattr_getpshared),
    L("pthread_mutexattr_setprotocol", l_mutexattr_noop), L("pthread_mutexattr_setrobust", l_mutexattr_noop),
    L("pthread_mutex_init", l_mutex_init), L("pthread_condattr_init", l_condattr_init),
    L("pthread_condattr_destroy", l_condattr_destroy), L("pthread_condattr_getclock", l_condattr_getclock),
    L("pthread_condattr_setpshared", l_condattr_setpshared), L("pthread_condattr_getpshared", l_condattr_getpshared),
    L("pthread_cond_init", l_cond_init),
    L("mprotect", l_mprotect), L("madvise", l_madvise), L("memalign", l_memalign),
    L("fcntl", l_fcntl), L("flock", l_flock), L("sigemptyset", l_sigemptyset),
    L("sigfillset", l_sigfillset), L("sigaddset", l_sigaddset), L("sigdelset", l_sigdelset),
    L("signal", l_signal), L("sigsuspend", l_sigsuspend), L("sigaltstack", l_zero),
    L("pthread_sigmask", l_pthread_sigmask), L("sigprocmask", l_sigprocmask), L("pthread_kill", l_pthread_kill), L("pthread_atfork", l_zero),
    L("pthread_getattr_np", l_pthread_getattr_np), L("pthread_attr_getstack", l_pthread_attr_getstack),
    L("pthread_attr_destroy", l_pthread_attr_destroy), L("pthread_attr_getstacksize", l_pthread_attr_getstacksize),
    L("pthread_attr_setstack", l_pthread_attr_setstack), L("sched_getaffinity", l_sched_getaffinity),
    L("sched_setaffinity", l_zero), L("gettid", l_gettid), L("uname", l_uname),
    L("fnmatch", l_fnmatch), L("basename", l_basename), L("lldiv", l_lldiv),
    L("inet_ntop", l_inet_ntop), L("statfs", l_statfs), L("statfs64", l_statfs), L("fstatfs", l_fstatfs), L("fstatfs64", l_fstatfs), L("getpwuid", l_getpwuid), L("getpwnam", l_getpwuid),
    L("getpwuid_r", l_getpwuid_r), L("gethostbyname", l_null), L("gethostbyaddr", l_null),
    L("getpeername", l_fail), L("recvmsg", l_fail), L("sendmsg", l_fail), L("sendfile", l_sendfile),
    L("shutdown", l_fail), L("prctl", l_prctl), L("ptrace", l_fail),
    L("getpriority", l_zero), L("setpriority", l_zero),
    L("getpagesize", l_pagesize), L("lseek64", l_lseek), L("lseek", l_lseek), L("write", l_write), L("pwrite", l_pwrite),
    L("pwrite64", l_pwrite), L("writev", l_writev), L("fsync", l_fsync), L("fdatasync", l_fdatasync),
    L("ftruncate", l_ftruncate), L("ftruncate64", l_ftruncate),
    L("isdigit_l", l_isdigit_l), L("islower_l", l_islower_l), L("isupper_l", l_isupper_l),
    L("isxdigit_l", l_isxdigit_l), L("tolower_l", l_tolower_l), L("toupper_l", l_toupper_l),
    L("iswalpha_l", l_iswalpha_l), L("iswblank_l", l_iswblank_l), L("iswcntrl_l", l_iswcntrl_l),
    L("iswdigit_l", l_iswdigit_l), L("iswlower_l", l_iswlower_l), L("iswprint_l", l_iswprint_l),
    L("iswpunct_l", l_iswpunct_l), L("iswspace_l", l_iswspace_l), L("iswupper_l", l_iswupper_l),
    L("iswxdigit_l", l_iswxdigit_l), L("towlower_l", l_towlower_l), L("towupper_l", l_towupper_l),
    L("strcoll_l", l_strcoll_l), L("strxfrm_l", l_strxfrm_l), L("wcscoll_l", l_wcscoll_l),
    L("wcsxfrm_l", l_wcsxfrm_l), L("strftime_l", l_strftime_l),
    L("__FD_ISSET_chk", l_fd_isset_chk), L("__strchr_chk", l_strchr_chk),
    L("__strncat_chk", l_strncat_chk), L("__umask_chk", l_umask_chk), L("umask", l_umask),
    L("__system_property_find", l_null), L("__system_property_read", l_nullptr_int),
    L("_ctype_", &bionic_ctype_ptr), L("inflate", unity_inflate), L("inflateEnd", inflateEnd),
    L("inflateInit2_", droid_inflateInit2_), L("inflateInit_", droid_inflateInit_), L("deflateInit_", droid_deflateInit_),
    L("deflateInit2_", droid_deflateInit2_), L("ANativeWindow_fromSurface", l_window_from_surface),
    L("compressBound", compressBound), L("compress2", compress2), L("adler32", adler32),
    L("inflateReset", inflateReset), L("inflateReset2", inflateReset2), L("deflateReset", deflateReset),
    L("get_crc_table", get_crc_table),
};

void *net_resolve(const char *name); // net_shim.c: sockets, getaddrinfo & co

void *linux_abi_resolve(const char *name) {
    void *net = net_resolve(name);
    if (net) return net;
    static int ctype_ready;
    if (!ctype_ready) {
        build_ctype();
        ctype_ready = 1;
    }
    static int checked;
    if (!checked) { // a function the console's libc lacks comes out as address 0: say so once
        checked = 1;
        for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
            if (!table[i].fn) droid_log("linux_abi: %s has no code on this system (address 0)", table[i].name);
    }
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0) return table[i].fn;
    if (!strncmp(name, "ASensor", 7))
        for (int i = 0; droid_sensor_syms[i].name; i++)
            if (!strcmp(droid_sensor_syms[i].name, name)) return droid_sensor_syms[i].fn;
    void *libc_extra_resolve(const char *name); // libc_extra.c: the calls the APK scanner found missing
    return libc_extra_resolve(name);
}
