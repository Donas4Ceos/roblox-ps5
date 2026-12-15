// bionic_shim.c — Android's C library (bionic) as a game imports it, on the
// PS5's FreeBSD libc. Most names pass straight through; these differ:
// stdio's stdin/stdout/stderr (bionic's __sF), errno, pthread_once (4 bytes
// in bionic, 16 in FreeBSD), clock ids, dlopen/dlsym, and Android paths.

#include <errno.h>
#include <strings.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#ifdef DROID_PC
#include <sys/syscall.h>
#endif
#include <poll.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <locale.h>
#include <semaphore.h>
#include <arpa/inet.h>
#include <utime.h>
#include <sys/time.h>

#include "game_settings.h"
#include "rbx_cache.h"
#include "android_shim.h"
#include "arm_cpu.h"
#include "arm_modules.h"

#define DATA_DIR APP0 "/data"

// ---- stdio: bionic's __sF[3] are stdin, stdout, stderr ------------------

#define BIONIC_FILE_SIZE 152
static char bionic_sF[3][BIONIC_FILE_SIZE];
// newer bionic's stdin / stdout / stderr: variables holding &__sF[n] (older Unity uses them:
// Dead Trigger 2's libunity read a bad stdout and stopped in a constructor)
static void *bionic_std[3] = { bionic_sF[0], bionic_sF[1], bionic_sF[2] };

static int is_std(FILE *f) {
    return (char *)f >= (char *)bionic_sF && (char *)f < (char *)bionic_sF + sizeof(bionic_sF);
}

// Discard sink FILE* for Roblox's per-line flushed .log files (files/appData/logs/*.log).
// Every log line in libroblox calls fputs + fputs("\n") + fflush(fp); on PS5 each synchronous
// disk flush to /data/android-fast takes ~950-960 ms (38 s freeze on a 5v5 teleport ->
// Disconnect 279, plus ~1 s hitches during gameplay). Roblox already emits every line via
// __android_log_print -> android.log (off-thread), so the duplicate .log file is redundant.
static char bionic_sink[BIONIC_FILE_SIZE];
static int is_sink(const void *f) { return f == (const void *)bionic_sink; }
static int is_rbx_log_write(const char *disk, const char *mode) {
    if (!disk || !mode || (!strchr(mode, 'w') && !strchr(mode, 'a')) || strchr(mode, '+')) return 0;
    static int rbx = -1;
    if (rbx < 0) rbx = droid_game_in("com.roblox.") != 0;
    if (!rbx) return 0;
    const size_t l = strlen(disk);
    return l > 4 && !strcmp(disk + l - 4, ".log") && strstr(disk, "/files/appData/logs/") != NULL;
}

static int std_index(FILE *f) {
    return (int)(((char *)f - bionic_sF[0]) / BIONIC_FILE_SIZE);
}

// stdout/stderr go to android.log, a line at a time.
static char std_line[2][1024];
static size_t std_len[2];
static pthread_mutex_t std_lock = PTHREAD_MUTEX_INITIALIZER;

static void std_write(FILE *f, const char *data, size_t n) {
    int s = std_index(f) == 2 ? 1 : 0;
    pthread_mutex_lock(&std_lock);
    for (size_t i = 0; i < n; i++) {
        if (data[i] == '\n' || std_len[s] == sizeof(std_line[0]) - 1) {
            std_line[s][std_len[s]] = 0;
            droid_log("[%s] %s", s ? "stderr" : "stdout", std_line[s]);
            std_len[s] = 0;
            if (data[i] == '\n') continue;
        }
        std_line[s][std_len[s]++] = data[i];
    }
    pthread_mutex_unlock(&std_lock);
}

// ---- Read-only FILEs without a file descriptor of their own (vf) ----------------------------
// A game's process on the console gets ~275 file descriptors, whatever getrlimit says (13952):
// Genshin Impact keeps ~180 files open with fopen() (its Wwise sound banks, AssetBundles.apk, its
// metadata) and had 274 in use at its start screen; entering its world, fopen() and open() were
// refused (EMFILE), and it called fseek() on the NULL (2026-11-29). So a file opened for reading
// only, of VF_MIN_SIZE and more, is ours: a path, a position and a small buffer; its reads are
// pread() on one of VF_FDS descriptors kept for these files, the least recently used one closed
// for another file. The FILE the game gets points into our own block of them (vf_owns).
#define VF_MIN_SIZE (256u << 10)
#define VF_MAX 4096
#define VF_FDS 48
#define VF_BUF (16u << 10)
typedef struct {
    int used;
    char *path;
    int64_t size, pos;   // pos: the game's position
    int eof, err, ungot; // ungot: a character given back (ungetc), -1 none
    int fd, pinned;      // the descriptor while it has one; pinned: fileno() asked, kept to fclose
    int busy;            // a pread on its descriptor under way: not closed for another file meanwhile
    uint64_t last;       // its last use (the least recently used descriptor goes first)
    char *buf;           // VF_BUF bytes of the file from buf_at
    int64_t buf_at;
    size_t buf_len;
    pthread_mutex_t lock;
} vfile_ro;
static vfile_ro *vf_block; // VF_MAX of them, one allocation: vf_owns is a range check
static pthread_mutex_t vf_lock = PTHREAD_MUTEX_INITIALIZER; // the slots and the descriptors
static int vf_fds_open;
static uint64_t vf_clock;

static int vf_owns(const void *f) {
    return vf_block && (const char *)f >= (const char *)vf_block && (const char *)f < (const char *)(vf_block + VF_MAX);
}

// ---- El cache de ruido del juego, en memoria -----------------------------
// Roblox guarda y releé lo que descarga en cache/wob/ y cache/http-wob/: escribir, leer, borrar,
// todo el partido. En /app0/data cada operacion cuesta casi un segundo (el log: "unlink(...) took
// 951 ms", "mkdir(...) took 1918 ms") y el ArmProf de esa misma partida pone a cada RBX Worker en
// 0% de codigo ARM y 45-99% en llamadas de la consola. Ahi esta el "0 fps": el trabajo era disco.
// Esos dos directorios son cache de verdad, asi que ahora viven en el monticulo. rbx-storage se
// queda en disco: es su almacen persistente, no ruido.
#define MC_MAX 6144
#define MC_GROW (128u << 10)
typedef struct {
    int used;
    char *name; // la ruta a la que responde
    char *buf;  // sus bytes
    size_t len, cap, pos;
    int eof, err;
    int writing; // un fopen(...,"w") abierto ahora mismo
    int ungot;   // un caracter dado con ungetc, -1 ninguno
    uint64_t last; // su ultimo uso (se desocupa el menos reciente cuando todas estan llenas)
    int fd1;     // el descriptor que se dio con fileno, + 1 (0: ninguno)
    int keep;    // never pushed out: its bytes are on no disk yet (a download file, or one pending)
    int pending; // renamed to a place outside the memory: mc_writer puts it on the disk
    unsigned gen; // changes when it is renamed, opened to write or deleted (the writer's check)
} memfile;
static memfile *mc_block;
static pthread_mutex_t mc_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t mc_clock;

static int mc_owns(const void *f) {
    return mc_block && (const char *)f >= (const char *)mc_block &&
           (const char *)f < (const char *)(mc_block + MC_MAX);
}

// Pure in-memory FILE* for hot /proc reads (/proc/self/status, stat, statm, /proc/meminfo):
// zero open(), zero fdopen(), zero close(), zero PS5 libc stdio lock contention.
int droid_proc_mem_alloc(const char *path, char *inline_buf, size_t inline_cap,
                         char **out_ptr, size_t *out_len, int *out_heap); // linux_abi.c
int droid_proc_open(const char *path);                                    // linux_abi.c
#define PROCFILE_MAX 64
typedef struct {
    int used;
    char path[128];
    char buf[4096];
    char *data;
    int heap_buf;
    size_t len, pos;
    int eof, err, ungot;
    int fd1; // real fd + 1 only if fileno() is ever called
} procfile;
static procfile pf_pool[PROCFILE_MAX];
static pthread_mutex_t pf_lock = PTHREAD_MUTEX_INITIALIZER;
static int pf_owns(const void *f) {
    return (const char *)f >= (const char *)pf_pool &&
           (const char *)f < (const char *)(pf_pool + PROCFILE_MAX);
}
static FILE *pf_open(const char *path, const char *mode) {
    if (!path || !mode || mode[0] != 'r' || strchr(mode, '+')) return NULL;
    if (strncmp(path, "/proc/", 6) != 0 && strncmp(path, "/sys/", 5) != 0 &&
        strcmp(path, "/system/build.prop") != 0 && strcmp(path, "/vendor/build.prop") != 0 &&
        strcmp(path, "/system/etc/build.prop") != 0)
        return NULL;
    pthread_mutex_lock(&pf_lock);
    procfile *p = NULL;
    for (int i = 0; i < PROCFILE_MAX; i++)
        if (!pf_pool[i].used) { p = &pf_pool[i]; p->used = 1; break; }
    pthread_mutex_unlock(&pf_lock);
    if (!p) return NULL;
    size_t n = 0;
    char *ptr = p->buf;
    int is_heap = 0;
    if (!droid_proc_mem_alloc(path, p->buf, sizeof(p->buf), &ptr, &n, &is_heap)) {
        pthread_mutex_lock(&pf_lock);
        p->used = 0;
        pthread_mutex_unlock(&pf_lock);
        return NULL;
    }
    snprintf(p->path, sizeof(p->path), "%s", path);
    p->data = ptr;
    p->heap_buf = is_heap;
    p->len = n;
    p->pos = 0;
    p->eof = p->err = 0;
    p->ungot = -1;
    p->fd1 = 0;
    return (FILE *)p;
}
static int pf_getc_one(procfile *p) {
    if (p->ungot >= 0) {
        int c = p->ungot;
        p->ungot = -1;
        return c;
    }
    if (p->pos >= p->len) {
        p->eof = 1;
        return EOF;
    }
    return (unsigned char)p->data[p->pos++];
}
static size_t pf_read_bytes(procfile *p, void *dst, size_t want) {
    size_t got = 0;
    unsigned char *out = (unsigned char *)dst;
    if (want && p->ungot >= 0) {
        out[got++] = (unsigned char)p->ungot;
        p->ungot = -1;
    }
    if (got < want && p->pos < p->len) {
        size_t take = p->len - p->pos < want - got ? p->len - p->pos : want - got;
        memcpy(out + got, p->data + p->pos, take);
        p->pos += take;
        got += take;
    }
    if (got < want) p->eof = 1;
    return got;
}
static int pf_close(procfile *p) {
    if (p->fd1) {
        close(p->fd1 - 1);
        p->fd1 = 0;
    }
    if (p->heap_buf && p->data && p->data != p->buf) free(p->data);
    p->data = NULL;
    p->heap_buf = 0;
    pthread_mutex_lock(&pf_lock);
    p->used = 0;
    pthread_mutex_unlock(&pf_lock);
    return 0;
}
static memfile *mc_of(const void *f) {
    return mc_owns(f) ? &mc_block[((memfile *)f) - mc_block] : NULL;
}
// su ranura por nombre, con mc_lock tomado
static memfile *mc_slot_locked(const char *name) {
    for (int i = 0; i < MC_MAX; i++)
        if (mc_block[i].used && mc_block[i].name && !strcmp(mc_block[i].name, name)) return &mc_block[i];
    return NULL;
}
static int mc_grow(memfile *m, size_t need) {
    size_t cap = m->cap;
    if (cap >= need) return 1;
    if (!cap && m->keep) cap = 4096;
    while (cap < need) cap = cap ? cap * 2 : MC_GROW;
    char *b = realloc(m->buf, cap);
    if (!b) return 0;
    m->buf = b;
    m->cap = cap;
    return 1;
}
int shm_open(const char *path, int flags, mode_t mode);
#ifndef SHM_ANON
#define SHM_ANON ((const char *)1)
#endif
// El descriptor de un fichero del cache, cerrado (con mc_lock tomado o la ranura ya fuera de uso).
static void mc_fd_close_locked(memfile *m) {
    if (m->fd1) close(m->fd1 - 1);
    m->fd1 = 0;
}
// Un descriptor con sus bytes: Roblox lee lo que descarga por fileno() (read, mmap); sin el leia
// ceros ("Failed to resolve texture format | 00 00 ..."). Un fichero temporal en /app0/data,
// desvinculado al momento (alli cuesta ~9 ms, no el segundo de cache/wob), del FILE hasta su fclose.
static int mc_fd_make(memfile *m) {
    pthread_mutex_lock(&mc_lock);
    if (m->fd1) {
        const int fd = m->fd1 - 1;
        lseek(fd, (off_t)m->pos, SEEK_SET);
        pthread_mutex_unlock(&mc_lock);
        return fd;
    }
    static int seq;
    char tmp[128];
    snprintf(tmp, sizeof tmp, DATA_DIR "/mcfd-%d-%d", getpid(), ++seq);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    // memoria anonima, sin disco (en la partida un temporal en /app0/data costaba 300-1900 ms: la
    // consola frena las escrituras de la app); el temporal solo si no la hay
    const char *where = "memoria anonima";
    int fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (fd >= 0 && ftruncate(fd, (off_t)m->len) != 0) {
        close(fd);
        fd = -1;
    }
    if (fd >= 0) {
        size_t done = 0;
        while (m->buf && done < m->len) {
            const ssize_t w = write(fd, m->buf + done, m->len - done);
            if (w <= 0) break;
            done += (size_t)w;
        }
        if (done != m->len) {
            close(fd);
            fd = -1;
        } else {
            lseek(fd, (off_t)m->pos, SEEK_SET);
            m->fd1 = fd + 1;
        }
    }
    if (fd < 0) where = "un temporal", fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0 && !m->fd1) {
        size_t done = 0;
        while (m->buf && done < m->len) {
            const ssize_t w = write(fd, m->buf + done, m->len - done);
            if (w <= 0) break;
            done += (size_t)w;
        }
        unlink(tmp);
        if (done != m->len) {
            close(fd);
            fd = -1;
        } else {
            lseek(fd, (off_t)m->pos, SEEK_SET);
            m->fd1 = fd + 1;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    static int told;
    if (told++ < 6 || ms > 100)
        droid_log("mc: fileno(%s) -> fd %d (%zu bytes a %s, %.1f ms)", m->name, fd, m->len, where, ms);
    pthread_mutex_unlock(&mc_lock);
    return fd;
}
// ---- Roblox's download files in memory too (2026-12-10) -------------------------------------
// Each asset Roblox downloads is written to a new file - cache/http-wob/wob-N or
// cache/rbx-storage/tmp-N.tmp - then stat()ed and renamed into cache/rbx-storage/<xx>/<hash>. On
// the console each new file took ~830-956 ms to create while the game wrote (28 in one heavy game's
// load, one after the other on its IO thread): textures and meshes came in one a second. Now those
// files live here (stat and rename answered from memory: mc_stat, mc_rename), and the renamed one
// is put on the disk by a thread of ours (mc_writer) - read from memory until it is there. A file
// whose bytes are on no disk yet is never pushed out of the table; past MC_KEEP_BYTES, the disk.
#define MC_KEEP_BYTES (768ull << 20)
static int mc_scope(const char *disk) { // 1: cache/wob (as before), 2: a download file
    if (!disk) return 0;
    if (strstr(disk, "/cache/wob/")) return 1;
    static int rbx = -1;
    if (rbx < 0) rbx = droid_game_in("com.roblox.") != 0;
    if (!rbx) return 0;
    if (strstr(disk, "/cache/http-wob/")) return 2;
    // These are rewritten in place. Even a single "wb" here took 1185 ms.
    if (strstr(disk, "/cache/http/RBX") || strstr(disk, "/cache/cache/flag_cache.dat")) return 3;
    const char *b = strrchr(disk, '/');
    if (b && strstr(disk, "/cache/rbx-storage/") && !strncmp(b + 1, "tmp-", 4)) return 2;
    // its settings: GlobalBasicSettings_13.xml is written as <name>.RBX<hex>.tmp and renamed (952 ms,
    // the log), appStorage.json written in place (397-537 ms): in memory, to the disk behind the game
    const size_t l = strlen(disk);
    if (strstr(disk, "/files/appData/") && l > 4 && !strcmp(disk + l - 4, ".tmp")) return 2;
    if (l > 16 && !strcmp(disk + l - 16, "/appStorage.json") && strstr(disk, "/files/appData/")) return 3;
    // frm.cfg (787 ms), IxpSettings.json (958 ms), cache/videos/stats (487-834 ms),
    // cache/http/RBX* temp files (507 ms), and shadercachevk-<ptr>-<pid>.bin (952 ms + 76.6 s):
    // buffer in memory and flush to disk off the game's threads via mc_writer.
    if (l > 8 && !strcmp(disk + l - 8, "/frm.cfg") && strstr(disk, "/files/appData/")) return 3;
    if (l > 17 && !strcmp(disk + l - 17, "/IxpSettings.json") && strstr(disk, "/files/appData/")) return 3;
    if (l > 19 && !strcmp(disk + l - 19, "/cache/videos/stats")) return 3;
    if (b && strstr(disk, "/cache/http/") && !strncmp(b + 1, "RBX", 3)) return 2;
    if (strstr(disk, "/cache/shadercachevk-") && l > 4 && !strcmp(disk + l - 4, ".bin")) return 2;
    return 0;
}
// an entry by its path, or by its file name for the kept ones (the path may have gone through
// map_path / droid_abs / the real folder: the names are unique, hashes and counters)
static memfile *mc_find_locked(const char *path) {
    if (!mc_block || !path) return NULL;
    memfile *m = mc_slot_locked(path);
    if (m) return m;
    const char *s = strrchr(path, '/');
    if (!s) return NULL;
    for (int i = 0; i < MC_MAX; i++) {
        memfile *e = &mc_block[i];
        const char *n = e->used && e->keep && e->name ? strrchr(e->name, '/') : NULL;
        if (n && !strcmp(n, s)) return e;
    }
    return NULL;
}
static size_t mc_keep_bytes_locked(void) {
    size_t t = 0;
    for (int i = 0; mc_block && i < MC_MAX; i++)
        if (mc_block[i].used && mc_block[i].keep) t += mc_block[i].cap;
    return t;
}
static void mc_free_locked(memfile *m) {
    mc_fd_close_locked(m);
    free(m->buf);
    free(m->name);
    m->buf = NULL;
    m->name = NULL;
    m->used = m->keep = m->pending = 0;
    m->gen++;
    m->len = m->cap = m->pos = 0;
}
int droid_io_is_quiet(void); // linux_abi.c
static pthread_cond_t mc_wake = PTHREAD_COND_INITIALIZER;
static int mc_writer_on;
static volatile int mc_writer_busy;
static long mc_written;
int mc_writer_is_busy(void) { return __atomic_load_n(&mc_writer_busy, __ATOMIC_RELAXED); }
static void mkdirs_for(const char *file) { // every folder of file's path (as mkdir -p)
    char p[600];
    snprintf(p, sizeof(p), "%s", file);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        mkdir(p, 0777);
        *s = '/';
    }
}
// the pending ones onto the disk, one at a time, off the game's threads
static void *mc_writer(void *arg) {
    (void)arg;
    pthread_mutex_lock(&mc_lock);
    for (;;) {
        memfile *m = NULL;
        for (int i = 0; i < MC_MAX; i++)
            if (mc_block[i].used && mc_block[i].pending && !mc_block[i].writing && (!m || mc_block[i].last < m->last)) m = &mc_block[i];
        if (!m) {
            pthread_cond_wait(&mc_wake, &mc_lock);
            continue;
        }
        if (droid_io_is_quiet() && mc_keep_bytes_locked() < (MC_KEEP_BYTES * 3) / 4) {
            pthread_mutex_unlock(&mc_lock);
            usleep(250 * 1000);
            pthread_mutex_lock(&mc_lock);
            continue;
        }
        const unsigned gen = m->gen;
        char *name = strdup(m->name);
        size_t len = m->len;
        char *data = malloc(len ? len : 1);
        if (!name || !data) {
            free(name);
            free(data);
            pthread_mutex_unlock(&mc_lock);
            usleep(100 * 1000);
            pthread_mutex_lock(&mc_lock);
            continue;
        }
        if (len) memcpy(data, m->buf, len);
        pthread_mutex_unlock(&mc_lock);
        // Keep writes off stdio (no libc stream lock) and signal mc_writer_busy for cooperative pacing.
        __atomic_store_n(&mc_writer_busy, 1, __ATOMIC_RELAXED);
        struct timespec wt0, wt1;
        clock_gettime(CLOCK_MONOTONIC, &wt0);
        int wfd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (wfd < 0 && errno == ENOENT) {
            mkdirs_for(name);
            wfd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        }
        int ok = 0;
        if (wfd >= 0) {
            size_t off = 0;
            while (off < len) {
                ssize_t w = write(wfd, data + off, len - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) break;
                off += (size_t)w;
            }
            ok = (close(wfd) == 0) && (off == len);
        }
        clock_gettime(CLOCK_MONOTONIC, &wt1);
        const double wms = (wt1.tv_sec - wt0.tv_sec) * 1e3 + (wt1.tv_nsec - wt0.tv_nsec) / 1e6;
        __atomic_store_n(&mc_writer_busy, 0, __ATOMIC_RELAXED);
        pthread_mutex_lock(&mc_lock);
        if (m->used && m->gen == gen && m->pending) {
            if (ok) {
                rbx_cache_written(name, data, len);
                if (mc_scope(m->name) == 3) {
                    // Settings files (appStorage.json, IxpSettings.json, frm.cfg, videos/stats):
                    // keep evictable in RAM after flushing to disk so subsequent reads never stall on disk.
                    m->keep = 0;
                    m->pending = 0;
                } else {
                    mc_free_locked(m); // on the disk now: read from there
                }
                mc_written++;
            } else {
                m->pending = 0; // (the disk refused it: it stays in memory for this session)
                droid_log("mc: %s could not be written to the disk (errno %d): kept in memory", name, errno);
            }
        } else if (ok && !mc_find_locked(name)) {
            unlink(name); // deleted or renamed away meanwhile: what we wrote is stale (one still in
                          // memory under this name writes itself again: left as it is)
        }
        free(data);
        static long told;
        if (mc_written && (mc_written == 1 || mc_written % 200 == 0) && told != mc_written) {
            told = mc_written;
            int left = 0;
            for (int i = 0; i < MC_MAX; i++) left += mc_block[i].used && mc_block[i].pending;
            droid_log("mc: %ld download file(s) put on the disk off the game's threads (%d waiting)", mc_written, left);
        }
        free(name);
        if (wms >= 200.0) { // PS5 /data write throttle active: yield briefly so Roblox's own I/O isn't starved
            pthread_mutex_unlock(&mc_lock);
            usleep(200 * 1000);
            pthread_mutex_lock(&mc_lock);
        }
    }
    return NULL;
}
// the writer told there is work (started the first time); with mc_lock held
static void mc_writer_kick_locked(void) {
    if (!mc_writer_on) {
        pthread_t t;
        if (pthread_create(&t, NULL, mc_writer, NULL) == 0) {
            pthread_detach(t);
            mc_writer_on = 1;
        }
    }
    pthread_cond_signal(&mc_wake);
}
// stat() of a file in memory: 1 and its size
int mc_stat(const char *path, int64_t *size) {
    pthread_mutex_lock(&mc_lock);
    memfile *m = mc_find_locked(path);
    const int there = m && (m->keep || mc_scope(path) == 1);
    if (there && size) *size = (int64_t)m->len;
    pthread_mutex_unlock(&mc_lock);
    return there;
}
// rename() of a file in memory: 1 done here (0: not ours, the disk does it)
int mc_rename(const char *from, const char *to) {
    pthread_mutex_lock(&mc_lock);
    memfile *m = mc_find_locked(from);
    if (!m || !m->keep) { // (cache/wob's: as before - Roblox never renames those)
        pthread_mutex_unlock(&mc_lock);
        return 0;
    }
    memfile *old = mc_find_locked(to);
    if (old && old != m) mc_free_locked(old); // (rename replaces what was there)
    char *n = strdup(to);
    if (!n) {
        pthread_mutex_unlock(&mc_lock);
        return 0;
    }
    free(m->name);
    m->name = n;
    m->gen++;
    m->last = ++mc_clock;
    m->pending = mc_scope(to) == 0; // its place is on the disk: the writer takes it there
    if (m->pending) mc_writer_kick_locked();
    static int told;
    if (told++ < 4) droid_log("mc: rename %s -> %s in memory%s", from, to, m->pending ? " (to the disk behind the game)" : "");
    pthread_mutex_unlock(&mc_lock);
    return 1;
}
// a descriptor with a kept file's bytes, for open() (memory, no disk); -2: not one of ours
static int mc_snapshot_locked(const memfile *m) {
    int fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (fd >= 0 && ftruncate(fd, (off_t)m->len)) { close(fd); fd = -1; }
    size_t done = 0;
    if (fd >= 0) {
        while (m->buf && done < m->len) {
            const ssize_t w = write(fd, m->buf + done, m->len - done);
            if (w <= 0) break;
            done += (size_t)w;
        }
        if (done != m->len) {
            close(fd);
            fd = -1;
        } else {
            lseek(fd, 0, SEEK_SET);
        }
    }
    return fd;
}
int mc_read_fd(const char *path) {
    pthread_mutex_lock(&mc_lock);
    memfile *m = mc_find_locked(path);
    int fd = m && m->keep ? mc_snapshot_locked(m) : -2;
    pthread_mutex_unlock(&mc_lock);
    return fd;
}

// El cache de ruido: 1: su FILE (nuestro, en el monticulo); 0: que lo abra el disco.
static FILE *mc_open(const char *disk, const char *mode) {
    if (!mode || (mode[0] == 'r' && strchr(mode, '+'))) return NULL; // lectura y escritura: al disco
    int wr = strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL;
    if (!wr && mode[0] != 'r') return NULL;
    const int sc = mc_scope(disk);
    if (sc == 3 && mode[0] == 'a') return NULL;
    pthread_mutex_lock(&mc_lock);
    if (!mc_block) mc_block = calloc(MC_MAX, sizeof *mc_block);
    memfile *m = mc_block ? (sc == 1 ? mc_slot_locked(disk) : mc_find_locked(disk)) : NULL;
    if (m && !wr && m->pending) {
        // The writer may free and recycle the entry before this reader closes it.
        int fd = mc_snapshot_locked(m);
        pthread_mutex_unlock(&mc_lock);
        FILE *f = fd >= 0 ? fdopen(fd, "r") : NULL;
        if (!f && fd >= 0) close(fd);
        return f;
    }
    // outside the two scopes only a kept file read back (renamed, still on its way to the disk);
    // a download file read that is not here: the disk's (an older session's)
    if (sc == 0 && !(m && m->keep && !wr)) {
        pthread_mutex_unlock(&mc_lock);
        return NULL;
    }
    if (sc >= 2 && !wr && !m) {
        pthread_mutex_unlock(&mc_lock);
        return NULL;
    }
    if (sc >= 2 && wr && !m && mc_keep_bytes_locked() > MC_KEEP_BYTES) { // (memory's share used up: the disk)
        pthread_mutex_unlock(&mc_lock);
        return NULL;
    }
    if (!m && mc_block) { // libre, o la menos reciente si todas estan llenas (nunca una sin disco)
        memfile *oldest = NULL;
        for (int i = 0; i < MC_MAX; i++) {
            if (!mc_block[i].used) { oldest = &mc_block[i]; break; }
            if (mc_block[i].keep) continue;
            if (!oldest || mc_block[i].last < oldest->last) oldest = &mc_block[i];
        }
        m = oldest;
        if (m && m->used) mc_free_locked(m);
    }
    if (!m) {
        pthread_mutex_unlock(&mc_lock);
        return NULL;
    }
    if (wr && m->pending) m->pending = 0; // (written again: the memory's bytes are the good ones)
    if (wr) m->gen++;
    if (sc >= 2 && wr) m->keep = 1;
    m->used = 1;
    m->last = ++mc_clock;
    if (m->fd1 && (wr || !m->name || strcmp(m->name, disk))) mc_fd_close_locked(m); // (sus bytes cambian)
    if (!m->name) m->name = strdup(disk);
    else if (strcmp(m->name, disk)) {
        free(m->name);
        m->name = strdup(disk);
    }
    if (wr) {
        if (!mc_grow(m, m->keep ? 4096 : MC_GROW)) {
            pthread_mutex_unlock(&mc_lock);
            return NULL;
        }
        if (!strchr(mode, 'a')) m->len = 0; // (un "a" anade al final de lo que ya hubiera)
        m->writing = 1;
    }
    m->pos = wr && strchr(mode, 'a') ? m->len : 0;
    m->eof = m->err = 0;
    m->ungot = -1;
    static int told;
    if (told++ < 4) droid_log("mc: %s en memoria (%s)", disk, wr ? "escribe" : "lee");
    pthread_mutex_unlock(&mc_lock);
    return (FILE *)m;
}
// Su entrada borrada (unlink/remove de un fichero del cache: el disco nunca lo vio). Se empareja
// por el nombre del fichero, porque la ruta puede haber pasado por map_path y por droid_abs.
int mc_forget(const char *path) {
    const char *s = path ? strrchr(path, '/') : NULL;
    if (!s) return 0;
    pthread_mutex_lock(&mc_lock);
    int n = 0, mem_only = 0;
    for (int i = 0; mc_block && i < MC_MAX; i++) {
        memfile *m = &mc_block[i];
        const char *mn = m->name ? strrchr(m->name, '/') : NULL;
        if (m->used && mn && !strcmp(mn, s)) {
            if (m->keep || mc_scope(m->name) == 1) mem_only++;
            mc_free_locked(m); // (gen moves on: a write of it to the disk under way is undone)
            n++;
        }
    }
    pthread_mutex_unlock(&mc_lock);
    if (n) droid_log("mc: %s borrado de la memoria (%d entrada%s)", path, n, n == 1 ? "" : "s");
    return mem_only;
}
// its descriptor, opened again if it had given it up (the least recently used one closed first);
// with v->lock held
static int vf_fd(vfile_ro *v) {
    pthread_mutex_lock(&vf_lock);
    v->last = ++vf_clock;
    if (v->fd >= 0) {
        pthread_mutex_unlock(&vf_lock);
        return v->fd;
    }
    while (vf_fds_open >= VF_FDS) {
        vfile_ro *old = NULL;
        for (int i = 0; i < VF_MAX; i++) {
            vfile_ro *o = &vf_block[i];
            if (o->used && o != v && o->fd >= 0 && !o->pinned && !o->busy && (!old || o->last < old->last)) old = o;
        }
        if (!old) break;
        close(old->fd); // (its reads are pread: nothing of its own in the descriptor)
        old->fd = -1;
        vf_fds_open--;
    }
    v->fd = open(v->path, O_RDONLY);
    if (v->fd >= 0) vf_fds_open++;
    pthread_mutex_unlock(&vf_lock);
    return v->fd;
}
// a pread on v's descriptor, the descriptor kept open meanwhile (another file's open could
// otherwise close it and take its number: a read of the wrong file)
static ssize_t vf_pread(vfile_ro *v, void *out, size_t n, int64_t at) {
    pthread_mutex_lock(&vf_lock);
    v->busy++;
    pthread_mutex_unlock(&vf_lock);
    const int fd = vf_fd(v);
    const ssize_t r = fd >= 0 ? pread(fd, out, n, at) : -1;
    pthread_mutex_lock(&vf_lock);
    v->busy--;
    pthread_mutex_unlock(&vf_lock);
    return r;
}
// n bytes at the game's position, through the buffer (small reads) or straight in (big ones)
static size_t vf_read(vfile_ro *v, void *out, size_t n) {
    size_t done = 0;
    if (n && v->ungot >= 0) {
        ((unsigned char *)out)[done++] = (unsigned char)v->ungot;
        v->ungot = -1;
        v->pos++;
    }
    while (done < n) {
        if (v->pos >= v->size) {
            v->eof = 1;
            break;
        }
        if (v->buf_len && v->pos >= v->buf_at && v->pos < v->buf_at + (int64_t)v->buf_len) {
            size_t take = (size_t)(v->buf_at + (int64_t)v->buf_len - v->pos);
            if (take > n - done) take = n - done;
            memcpy((char *)out + done, v->buf + (v->pos - v->buf_at), take);
            done += take;
            v->pos += (int64_t)take;
            continue;
        }
        if (n - done >= VF_BUF) { // a big read: no copy through the buffer
            const ssize_t r = vf_pread(v, (char *)out + done, n - done, v->pos);
            if (r <= 0) {
                if (r < 0) v->err = 1; else v->eof = 1;
                break;
            }
            done += (size_t)r;
            v->pos += r;
            continue;
        }
        if (!v->buf && !(v->buf = malloc(VF_BUF))) {
            v->err = 1;
            break;
        }
        const ssize_t r = vf_pread(v, v->buf, VF_BUF, v->pos);
        if (r <= 0) {
            if (r < 0) v->err = 1; else v->eof = 1;
            v->buf_len = 0;
            break;
        }
        v->buf_at = v->pos;
        v->buf_len = (size_t)r;
    }
    return done;
}
// a file opened to read only, big enough: ours (NULL: not ours, the console's fopen takes it)
static FILE *vf_open(const char *real, const char *mode) {
    // (more_vf.py) off unless tools.txt VirtualFiles
    { int droid_tool(const char *); static int on = -1; if (on < 0) on = droid_tool("VirtualFiles"); if (!on) return NULL; }
    if (!mode || mode[0] != 'r' || strchr(mode, '+')) return NULL;
    struct stat st;
    if (stat(real, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)VF_MIN_SIZE) return NULL;
    pthread_mutex_lock(&vf_lock);
    if (!vf_block) {
        vf_block = calloc(VF_MAX, sizeof *vf_block);
        if (!vf_block) {
            pthread_mutex_unlock(&vf_lock);
            return NULL;
        }
        droid_log("files: big files read-only without a descriptor each (%d kept for all of them)", VF_FDS);
    }
    vfile_ro *v = NULL;
    for (int i = 0; i < VF_MAX && !v; i++)
        if (!vf_block[i].used) v = &vf_block[i];
    if (v) {
        v->used = 1;
        v->fd = -1;
    }
    pthread_mutex_unlock(&vf_lock);
    if (!v) return NULL;
    v->path = strdup(real);
    v->size = st.st_size;
    v->pos = 0;
    v->eof = v->err = v->pinned = v->busy = 0;
    v->ungot = -1;
    v->buf = NULL;
    v->buf_len = 0;
    pthread_mutex_init(&v->lock, NULL);
    if (!v->path || vf_fd(v) < 0) { // (it opens now: a missing file is refused as by fopen)
        const int e = errno;
        free(v->path);
        pthread_mutex_destroy(&v->lock);
        pthread_mutex_lock(&vf_lock);
        v->used = 0;
        pthread_mutex_unlock(&vf_lock);
        errno = e;
        return NULL;
    }
    return (FILE *)v;
}
static int vf_close(vfile_ro *v) {
    pthread_mutex_lock(&vf_lock);
    if (v->fd >= 0) {
        close(v->fd);
        vf_fds_open--;
    }
    v->fd = -1;
    pthread_mutex_unlock(&vf_lock);
    free(v->path);
    free(v->buf);
    pthread_mutex_destroy(&v->lock);
    pthread_mutex_lock(&vf_lock);
    v->used = 0;
    pthread_mutex_unlock(&vf_lock);
    return 0;
}
static int vf_seek(vfile_ro *v, int64_t off, int whence) {
    pthread_mutex_lock(&v->lock);
    const int64_t at = whence == SEEK_SET ? off : whence == SEEK_CUR ? v->pos + off : whence == SEEK_END ? v->size + off : -1;
    int r = 0;
    if (at < 0) {
        errno = EINVAL;
        r = -1;
    } else {
        v->pos = at;
        v->eof = 0;
        v->ungot = -1;
    }
    pthread_mutex_unlock(&v->lock);
    return r;
}
static int64_t vf_tell(vfile_ro *v) {
    pthread_mutex_lock(&v->lock);
    const int64_t at = v->pos;
    pthread_mutex_unlock(&v->lock);
    return at;
}

static int b_fseek(FILE *f, long off, int whence) {
    if (is_sink(f)) return 0;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        const long at = whence == SEEK_SET ? off : whence == SEEK_CUR ? (long)p->pos + off
                        : whence == SEEK_END ? (long)p->len + off : -1;
        if (at < 0) { errno = EINVAL; return -1; }
        p->pos = (size_t)at;
        p->eof = 0;
        p->ungot = -1;
        return 0;
    }
    if (mc_owns(f)) {
        memfile *m = mc_of(f);
        const long at = whence == SEEK_SET ? off : whence == SEEK_CUR ? (long)m->pos + off
                        : whence == SEEK_END ? (long)m->len + off : -1;
        if (at < 0) {
            errno = EINVAL;
            return -1;
        }
        m->pos = (size_t)at;
        m->eof = 0;
        m->ungot = -1;
        return 0;
    }
    return vf_owns(f) ? vf_seek((vfile_ro *)f, off, whence) : fseek(f, off, whence);
}
static int b_fseeko(FILE *f, off_t off, int whence) { return b_fseek(f, (long)off, whence); }
static long b_ftell(FILE *f) {
    if (is_sink(f)) return 0;
    return pf_owns(f) ? (long)((procfile *)f)->pos : mc_owns(f) ? (long)mc_of(f)->pos
           : vf_owns(f) ? (long)vf_tell((vfile_ro *)f) : ftell(f);
}
static off_t b_ftello(FILE *f) { return (off_t)b_ftell(f); }
static void b_rewind(FILE *f) {
    if (is_sink(f)) return;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        p->pos = 0;
        p->eof = p->err = 0;
        p->ungot = -1;
        return;
    }
    if (mc_owns(f)) {
        memfile *m = mc_of(f);
        m->pos = 0;
        m->err = 0;
        m->ungot = -1;
        return;
    }
    if (!vf_owns(f)) {
        rewind(f);
        return;
    }
    vfile_ro *v = (vfile_ro *)f;
    vf_seek(v, 0, SEEK_SET);
    v->err = 0;
}
static int b_feof(FILE *f) {
    if (is_sink(f)) return 1;
    if (pf_owns(f)) return ((const procfile *)f)->eof;
    if (mc_owns(f)) {
        const memfile *m = mc_of(f);
        return m->pos >= m->len;
    }
    return vf_owns(f) ? ((vfile_ro *)f)->eof : feof(f);
}
static int b_ferror(FILE *f) {
    if (is_sink(f)) return 0;
    return pf_owns(f) ? ((const procfile *)f)->err : mc_owns(f) ? mc_of(f)->err
           : vf_owns(f) ? ((vfile_ro *)f)->err : ferror(f);
}
static int b_fgetc(FILE *f) {
    if (is_sink(f)) return EOF;
    if (pf_owns(f)) return pf_getc_one((procfile *)f);
    if (mc_owns(f)) {
        memfile *m = mc_of(f);
        if (m->ungot >= 0) {
            const int c = m->ungot;
            m->ungot = -1;
            return c;
        }
        if (m->pos >= m->len || !m->buf) return EOF;
        return (unsigned char)m->buf[m->pos++];
    }
    if (!vf_owns(f)) return fgetc(f);
    vfile_ro *v = (vfile_ro *)f;
    unsigned char c;
    pthread_mutex_lock(&v->lock);
    const size_t r = vf_read(v, &c, 1);
    pthread_mutex_unlock(&v->lock);
    return r == 1 ? c : EOF;
}
static int b_ungetc(int c, FILE *f) {
    if (is_sink(f)) return EOF;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        if (c == EOF) return EOF;
        p->ungot = (unsigned char)c;
        p->eof = 0;
        return (unsigned char)c;
    }
    if (mc_owns(f)) {
        memfile *m = mc_of(f);
        if (c == EOF || m->pos <= 0) return EOF;
        m->ungot = c;
        m->pos--;
        m->eof = 0;
        return c;
    }
    if (!vf_owns(f)) return ungetc(c, f);
    vfile_ro *v = (vfile_ro *)f;
    if (c == EOF || v->pos <= 0) return EOF;
    pthread_mutex_lock(&v->lock);
    v->ungot = (unsigned char)c;
    v->pos--;
    v->eof = 0;
    pthread_mutex_unlock(&v->lock);
    return (unsigned char)c;
}
static char *b_fgets(char *s, int n, FILE *f) {
    if (is_sink(f)) return NULL;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        if (n <= 0) return NULL;
        int i = 0;
        while (i < n - 1) {
            int c = pf_getc_one(p);
            if (c == EOF) break;
            s[i++] = (char)c;
            if (c == '\n') break;
        }
        if (!i) return NULL;
        s[i] = 0;
        return s;
    }
    if (mc_owns(f)) {
        memfile *m = mc_of(f); // (pos and eof move: not const)
        if (n <= 0) return NULL;
        int i = 0;
        while (i < n - 1 && m->pos < m->len && m->buf) {
            const char c = m->buf[m->pos++];
            s[i++] = c;
            if (c == '\n') break;
        }
        if (!i) return NULL;
        s[i] = 0;
        return s;
    }
    if (!vf_owns(f)) return fgets(s, n, f);
    vfile_ro *v = (vfile_ro *)f;
    if (n <= 0) return NULL;
    int i = 0;
    pthread_mutex_lock(&v->lock);
    while (i < n - 1) {
        unsigned char c;
        if (vf_read(v, &c, 1) != 1) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    pthread_mutex_unlock(&v->lock);
    if (!i) return NULL;
    s[i] = 0;
    return s;
}

static int b_vfprintf(FILE *f, const char *fmt, va_list ap) {
    if (is_sink(f)) return vsnprintf(NULL, 0, fmt, ap);
    if (vf_owns(f)) {
        errno = EBADF;
        return -1;
    }
    if (!is_std(f)) return vfprintf(f, fmt, ap);
    char text[2048];
    int n = vsnprintf(text, sizeof(text), fmt, ap);
    std_write(f, text, n < 0 ? 0 : (size_t)n < sizeof(text) ? (size_t)n : sizeof(text) - 1);
    return n;
}

static int b_fprintf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = b_vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

static int b_fputs(const char *s, FILE *f) {
    if (is_sink(f)) return 0;
    if (vf_owns(f)) {
        errno = EBADF;
        return EOF;
    }
    if (!is_std(f)) return fputs(s, f);
    std_write(f, s, strlen(s));
    return 1;
}

static int b_fputc(int c, FILE *f) {
    if (is_sink(f)) return (unsigned char)c;
    if (mc_owns(f)) {
        memfile *m = mc_of(f);
        if (!mc_grow(m, m->pos + 1)) {
            m->err = 1;
            errno = ENOMEM;
            return EOF;
        }
        m->buf[m->pos++] = (char)c;
        if (m->pos > m->len) m->len = m->pos;
        return c;
    }
    if (vf_owns(f)) {
        errno = EBADF;
        return EOF;
    }
    if (!is_std(f)) return fputc(c, f);
    char ch = (char)c;
    std_write(f, &ch, 1);
    return c;
}

static size_t b_fwrite(const void *p, size_t size, size_t n, FILE *f) {
    if (is_sink(f)) return n;
    if (mc_owns(f)) {
        memfile *m = mc_of(f);
        const size_t bytes = size * n;
        if (!bytes) return 0;
        if (!mc_grow(m, m->pos + bytes)) {
            m->err = 1;
            errno = ENOMEM;
            return 0;
        }
        memcpy(m->buf + m->pos, p, bytes);
        m->pos += bytes;
        if (m->pos > m->len) m->len = m->pos;
        return n;
    }
    if (vf_owns(f)) {
        ((vfile_ro *)f)->err = 1;
        errno = EBADF;
        return 0;
    }
    if (!is_std(f)) return fwrite(p, size, n, f);
    std_write(f, p, size * n);
    return n;
}

static int b_fflush(FILE *f) {
    if (!f || is_std(f) || is_sink(f) || pf_owns(f) || vf_owns(f) || mc_owns(f)) return 0; // (ya esta escrito: en memoria)
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    const int r = fflush(f);
    clock_gettime(CLOCK_MONOTONIC, &b);
    const double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    static int slow_told;
    if (ms >= 100 && slow_told++ < 16)
        droid_log("files: fflush(fd %d) took %.0f ms", fileno(f), ms);
    return r;
}

// Unbuffered (or a tiny buffer): bionic's fread still reads a big request in one go,
// FreeBSD's refills one byte at a time - a system call per byte (Unity: 0.4 MB/s).
// So files always get a 64 KB buffer; only the game's own big buffers are kept.
static int b_setvbuf(FILE *f, char *buf, int mode, size_t size) {
    if (is_std(f) || is_sink(f) || pf_owns(f) || vf_owns(f) || mc_owns(f)) return 0;
    static int logged;
    if (logged++ < 8) droid_log("setvbuf(mode %d, %zu bytes%s)", mode, size, buf ? ", its buffer" : "");
    if (mode == _IONBF || size < 4096) return setvbuf(f, NULL, _IOFBF, 64 * 1024);
    return setvbuf(f, buf, mode, size);
}
static void b_setbuf(FILE *f, char *buf) {
    if (!is_std(f) && !is_sink(f) && !pf_owns(f) && !vf_owns(f) && !mc_owns(f))
        b_setvbuf(f, buf, buf ? _IOFBF : _IONBF, buf ? BUFSIZ : 0);
}
static void b_clearerr(FILE *f) {
    if (is_sink(f)) return;
    if (pf_owns(f)) ((procfile *)f)->err = ((procfile *)f)->eof = 0;
    else if (mc_owns(f)) mc_of(f)->err = mc_of(f)->eof = 0;
    else if (vf_owns(f)) ((vfile_ro *)f)->err = ((vfile_ro *)f)->eof = 0;
    else if (!is_std(f)) clearerr(f);
}

// the rest of stdio that takes a FILE: ours answered here, the console's passed on
static ssize_t b_getdelim(char **line, size_t *cap, int delim, FILE *f) {
    if (is_sink(f)) return -1;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        if (!line || !cap) { errno = EINVAL; return -1; }
        size_t n = 0;
        for (;;) {
            int c = pf_getc_one(p);
            if (c == EOF) break;
            if (n + 2 > *cap) {
                const size_t want = *cap ? *cap * 2 : 128;
                char *grown = realloc(*line, want);
                if (!grown) { errno = ENOMEM; return -1; }
                *line = grown;
                *cap = want;
            }
            (*line)[n++] = (char)c;
            if (c == (unsigned char)delim) break;
        }
        if (!n) return -1;
        (*line)[n] = 0;
        return (ssize_t)n;
    }
    if (!vf_owns(f)) return getdelim(line, cap, delim, f);
    vfile_ro *v = (vfile_ro *)f;
    if (!line || !cap) {
        errno = EINVAL;
        return -1;
    }
    size_t n = 0;
    pthread_mutex_lock(&v->lock);
    for (;;) {
        unsigned char c;
        if (vf_read(v, &c, 1) != 1) break;
        if (n + 2 > *cap) {
            const size_t want = *cap ? *cap * 2 : 128;
            char *grown = realloc(*line, want);
            if (!grown) {
                pthread_mutex_unlock(&v->lock);
                errno = ENOMEM;
                return -1;
            }
            *line = grown;
            *cap = want;
        }
        (*line)[n++] = (char)c;
        if (c == (unsigned char)delim) break;
    }
    pthread_mutex_unlock(&v->lock);
    if (!n) return -1;
    (*line)[n] = 0;
    return (ssize_t)n;
}
static ssize_t b_getline(char **line, size_t *cap, FILE *f) { return b_getdelim(line, cap, '\n', f); }
static void b_flockfile(FILE *f) {
    if (!pf_owns(f) && !mc_owns(f) && !vf_owns(f) && !is_std(f) && !is_sink(f)) flockfile(f);
}
static void b_funlockfile(FILE *f) {
    if (!pf_owns(f) && !mc_owns(f) && !vf_owns(f) && !is_std(f) && !is_sink(f)) funlockfile(f);
}
static int b_fileno(FILE *f) {
    if (is_sink(f)) return -1;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        if (!p->fd1) {
            int fd = droid_proc_open(p->path);
            if (fd >= 0) p->fd1 = fd + 1;
        }
        return p->fd1 ? p->fd1 - 1 : -1;
    }
    if (mc_owns(f)) return mc_fd_make(mc_of(f)); // (sus bytes, en un temporal: el juego lee por el)
    if (vf_owns(f)) { // a descriptor of its own from now on (the game may map or read it)
        vfile_ro *v = (vfile_ro *)f;
        pthread_mutex_lock(&v->lock);
        v->pinned = 1;
        const int fd = vf_fd(v);
        pthread_mutex_unlock(&v->lock);
        return fd;
    }
    return is_std(f) ? std_index(f) : fileno(f);
}

// The game's open FILEs, with their paths: the console's libc has a fixed number of them (fopen()
// refused with EMFILE, "Too many open files", while the open-file limit is ~14000: Genshin Impact
// entering its world, its AssetBundles.apk opened again and again, 2026-11-29). Counted for the
// speed report; by path the first times one is refused.
#define FILES_KEPT 4096
static struct { FILE *f; char path[112]; } files_kept[FILES_KEPT];
static int files_open_now, files_open_most;
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static void file_opened(FILE *f, const char *path) {
    pthread_mutex_lock(&files_lock);
    for (int i = 0; i < FILES_KEPT; i++)
        if (!files_kept[i].f) {
            files_kept[i].f = f;
            snprintf(files_kept[i].path, sizeof files_kept[i].path, "%s", path);
            break;
        }
    if (++files_open_now > files_open_most) files_open_most = files_open_now;
    pthread_mutex_unlock(&files_lock);
}
static void file_closed(FILE *f) {
    pthread_mutex_lock(&files_lock);
    for (int i = 0; i < FILES_KEPT; i++)
        if (files_kept[i].f == f) {
            files_kept[i].f = NULL;
            files_open_now--;
            break;
        }
    pthread_mutex_unlock(&files_lock);
}
// the FILEs open now and the most at once since the last time asked
int droid_files_open(int *most) {
    pthread_mutex_lock(&files_lock);
    const int n = files_open_now;
    *most = files_open_most;
    files_open_most = files_open_now;
    pthread_mutex_unlock(&files_lock);
    return n;
}
static void files_report(const char *why) {
    static int told;
    if (told++ >= 3) return;
    struct { const char *p; int n; } g[64];
    int ng = 0;
    pthread_mutex_lock(&files_lock);
    for (int i = 0; i < FILES_KEPT; i++) {
        if (!files_kept[i].f) continue;
        int k = 0;
        while (k < ng && strcmp(g[k].p, files_kept[i].path)) k++;
        if (k == ng && ng < 64) g[ng].p = files_kept[i].path, g[ng++].n = 0;
        if (k < ng) g[k].n++;
    }
    droid_log("files: %s: %d FILEs open, by path:", why, files_open_now);
    for (int r = 0; r < 12; r++) {
        int best = -1;
        for (int k = 0; k < ng; k++)
            if (g[k].n > 0 && (best < 0 || g[k].n > g[best].n)) best = k;
        if (best < 0) break;
        droid_log("files:   %4d  %s", g[best].n, g[best].p);
        g[best].n = -g[best].n;
    }
    pthread_mutex_unlock(&files_lock);
}

static int b_fclose(FILE *f) {
    if (is_std(f) || is_sink(f)) return 0;
    if (pf_owns(f)) return pf_close((procfile *)f);
    if (mc_owns(f)) { // (los bytes se quedan en la tabla: un "rb" posterior los lee)
        memfile *m = mc_of(f);
        pthread_mutex_lock(&mc_lock);
        if (m->fd1 && m->writing) { // (escrito por el descriptor: esos bytes son los buenos)
            const int fd = m->fd1 - 1;
            const off_t end = lseek(fd, 0, SEEK_END);
            if (end >= 0 && (size_t)end != m->len) {
                char *b = malloc(end ? (size_t)end : 1);
                size_t got = 0;
                if (b) {
                    lseek(fd, 0, SEEK_SET);
                    while (got < (size_t)end) {
                        const ssize_t r = read(fd, b + got, (size_t)end - got);
                        if (r <= 0) break;
                        got += (size_t)r;
                    }
                }
                if (b && got == (size_t)end && mc_grow(m, got ? got : 1)) {
                    memcpy(m->buf, b, got);
                    m->len = got;
                }
                free(b);
            }
        }
        mc_fd_close_locked(m);
        if (m->writing && m->keep && mc_scope(m->name) == 3) { // written in place (appStorage.json): to the disk behind
            m->pending = 1;
            m->gen++;
            mc_writer_kick_locked();
        }
        m->writing = 0;
        pthread_mutex_unlock(&mc_lock);
        return 0;
    }
    if (vf_owns(f)) return vf_close((vfile_ro *)f);
    file_closed(f);
    struct timespec ca, cb;
    clock_gettime(CLOCK_MONOTONIC, &ca);
    const int r = fclose(f);
    clock_gettime(CLOCK_MONOTONIC, &cb);
    const double cms = (cb.tv_sec - ca.tv_sec) * 1e3 + (cb.tv_nsec - ca.tv_nsec) / 1e6;
    if (cms >= 200.0) {
        static int slow_close;
        if (slow_close++ < 20) droid_log("files: fclose(%p) took %.0f ms (the console's)", (void *)f, cms);
    }
    return r;
}

static int b_fscanf(FILE *f, const char *fmt, ...) {
    if (is_std(f) || is_sink(f)) return EOF;
    if (pf_owns(f)) {
        procfile *p = (procfile *)f;
        if (p->pos >= p->len) { p->eof = 1; return EOF; }
        va_list ap;
        va_start(ap, fmt);
        int n = vsscanf(p->data + p->pos, fmt, ap);
        va_end(ap);
        const char *nl = strchr(p->data + p->pos, '\n');
        p->pos = nl ? (size_t)(nl - p->data) + 1 : p->len;
        if (p->pos >= p->len) p->eof = 1;
        return n;
    }
    if (mc_owns(f)) { // (sus bytes estan en el monticulo: no hay scanf que hacer)
        static int told;
        if (told++ < 3) droid_log("fscanf on %s: not read (esta en memoria)", mc_of(f)->name);
        return EOF;
    }
    if (vf_owns(f)) { // (a big read-only file: no scanf of ours)
        static int told;
        if (told++ < 3) droid_log("fscanf on %s: not read (a big read-only file)", ((vfile_ro *)f)->path);
        return EOF;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vfscanf(f, fmt, ap);
    va_end(ap);
    return n;
}

// Android storage paths land in the game's own folder.
static const char *map_path(const char *path, char *buf, size_t size) {
    static const char *prefixes[] = { "/mnt/sdcard/", "/sdcard/", "/storage/emulated/0/",
                                      "/data/data/" };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(path, prefixes[i], n) == 0) {
            snprintf(buf, size, "%s/%s", game_dir, path + n);
            // the file's folder must exist
            char dir[512];
            snprintf(dir, sizeof(dir), "%s", buf);
            for (char *p = dir + strlen(game_dir) + 1; *p; p++) {
                if (*p != '/') continue;
                *p = 0;
                mkdir(dir, 0777);
                *p = '/';
            }
            return buf;
        }
    }
    return path;
}

int droid_proc_open(const char *path);
const char *droid_real_path(const char *path, char *buf, size_t n); // linux_abi.c

const char *droid_abs(const char *path, char *buf, size_t n); // linux_abi.c: relative paths from our cwd

void *apk_load(const char *name, size_t *size); // apk.c
// fopen's time, by step, said every 256 calls (a game thread spent a fifth of its time in fopen:
// Fortnite, ~9 ms each, while open() itself took 0.02 ms, 2026-11-29)
static double fo_ms[6];
static unsigned fo_calls;
static double fo_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static FILE *b_fopen_timed(const char *path, const char *mode);
static FILE *b_fopen(const char *path, const char *mode) {
    const double t0 = fo_now();
    FILE *f = b_fopen_timed(path, mode);
    fo_ms[5] += fo_now() - t0;
    if ((__atomic_add_fetch(&fo_calls, 1, __ATOMIC_RELAXED) & 255) == 0)
        droid_log("files: 256 fopen: %.1f ms in all (path %.1f, proc %.1f, big-file check %.1f, the console's fopen %.1f, log %.1f)",
                  fo_ms[5], fo_ms[0], fo_ms[1], fo_ms[2], fo_ms[3], fo_ms[4]),
            memset(fo_ms, 0, sizeof fo_ms);
    return f;
}
static FILE *b_fopen_timed(const char *path, const char *mode) {
    double ta = fo_now(), tb;
    char ab[600];
    path = droid_abs(path, ab, sizeof(ab));
    if (mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+'))) {
        void droid_unlink_later_cancel(const char *p); // linux_abi.c: a cache entry made again
        droid_unlink_later_cancel(path);
    }
    char buf[512];
    const char *real = map_path(path, buf, sizeof(buf));
    tb = fo_now(), fo_ms[0] += tb - ta, ta = tb;
    FILE *pf = pf_open(path, mode);
    if (pf) {
        tb = fo_now(), fo_ms[1] += tb - ta;
        return pf;
    }
    int proc = droid_proc_open(path); // the PS5 has no /proc: made by us (linux_abi.c)
    tb = fo_now(), fo_ms[1] += tb - ta, ta = tb;
    if (proc != -2) {
        if (proc >= 0) {
            static int fb_told;
            if (fb_told++ < 8) droid_log("proc: fopen fallback to fdopen(%s)", path);
            FILE *stream = fdopen(proc, "r");
            if (!stream) close(proc);
            return stream;
        }
        return NULL;
    }
    char fast[512];
    void ib2_sixty(const char *path, int flags); // linux_abi.c: IB2's startup commands at 60 fps
    if (mode && mode[0] == 'r' && !strchr(mode, '+')) ib2_sixty(real, 0);
    const char *disk = droid_real_path(real, fast, sizeof(fast));
    char fastr[600];
    const char *droid_fast_read_path(const char *path, char *buf, size_t n); // linux_abi.c
    if (mode && mode[0] == 'r' && !strchr(mode, '+')) disk = droid_fast_read_path(disk, fastr, sizeof(fastr));
    tb = fo_now(), fo_ms[0] += tb - ta, ta = tb;
    if (is_rbx_log_write(disk, mode)) {
        static int told;
        if (!told++) droid_log("files: %s discarded (Roblox log already in android.log)", disk);
        return (FILE *)bionic_sink;
    }
    const int ro = mode && mode[0] == 'r' && !strchr(mode, '+');
    if (!ro) rbx_cache_forget(disk);
    FILE *f = mc_open(disk, mode); // (su cache de ruido: en memoria, sin disco)
    if (!f) f = vf_open(disk, mode);
    const int vf = mc_owns(f) || vf_owns(f);
    tb = fo_now(), fo_ms[2] += tb - ta, ta = tb;
    uint64_t ticket = 0;
    if (!f && ro) {
        int fd = rbx_cache_fd(disk, &ticket);
        if (fd >= 0 && !(f = fdopen(fd, "r"))) close(fd);
    }
    if (!f) {
        f = fopen(disk, mode);
        if (f && ticket) rbx_cache_fill(disk, fileno(f), ticket);
    }
    if (!f && errno == ENOENT && mode && strchr(mode, 'w')) {
        // A write into a folder that is not there. Roblox wrote its cache/wob/wob-N files, the
        // folder went away part-way through the session, and the NULL made it abort (signal 6).
        // Make the folder - every level of it - and try once more.
        char tmp[600];
        snprintf(tmp, sizeof(tmp), "%s", disk);
        for (char *s = strrchr(tmp, '/'); s; s = strrchr(tmp, '/')) {
            *s = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) break;
            f = fopen(disk, mode);
            break;
        }
        if (!f) { // the parent was deeper than one level
            char *s = strrchr(tmp, '/');
            if (s) {
                *s = 0;
                for (char *p = strrchr(tmp, '/'); p; p = strrchr(tmp, '/')) {
                    *p = 0;
                    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) break;
                }
                f = fopen(disk, mode);
            }
        }
    }
    if (tb = fo_now(), tb - ta >= 100) { // one slow open: which file (the 10 s sums don't say), the first 40
        static int slow_told;
        if (slow_told++ < 40) droid_log("files: fopen(%s, %s) took %.0f ms (the console's)", disk, mode ? mode : "", tb - ta);
    }
    fo_ms[3] += tb - ta, ta = tb;
    { // Unreal's command line file (UnrealGame/<project>/UECommandLine.txt, read at its start): the
      // Resolution setting as -mcsf, its window a multiple of 1280x720 (1.5: 1080p). The file, when
      // there is one, replaces the APK's command line: that one (its -project=) kept in front.
        extern int droid_quirks;
        const size_t pl = strlen(path);
        if ((droid_quirks & 4) && settings.resolution > 0 && mode && mode[0] == 'r' && pl > 18 &&
            !strcasecmp(path + pl - 18, "/UECommandLine.txt") && strstr(path, "/UnrealGame/")) {
            static const char *const mcsf[] = { "", "1.5", "2.0", "3.0" };
            const int r = settings.resolution > 3 ? 3 : settings.resolution;
            char line[2048] = "";
            if (f) { // the player's own file: its first line kept
                if (!fgets(line, sizeof(line), f)) line[0] = 0;
                fclose(f);
                f = NULL;
            } else {
                size_t n = 0;
                char *a = apk_load("assets/UECommandLine.txt", &n);
                if (a) {
                    snprintf(line, sizeof(line), "%.*s", (int)(n < sizeof(line) - 1 ? n : sizeof(line) - 1), a);
                    free(a);
                }
            }
            line[strcspn(line, "\r\n")] = 0;
            char made[512];
            game_path(made, sizeof(made), "uecommandline.txt");
            FILE *w = fopen(made, "w");
            if (w) {
                fprintf(w, "%s -mcsf=%s\n", line, mcsf[r]);
                fclose(w);
                f = fopen(made, mode);
            }
            droid_log("unreal: its command line with -mcsf=%s (the Resolution setting): %s", mcsf[r], f ? "given" : "not made");
        }
    }
    const int e = errno;
    tb = fo_now(), ta = tb;
    { // every fopen was a log line (~2300 a Roblox session): the first 64, the failures, and all in a careful run
        extern int droid_log_detail; // app_main.c
        static int fo_logged;
        if (!f || droid_log_detail || fo_logged++ < 64)
            droid_log("fopen(%s%s%s, %s) = %p", path, real != path ? " -> " : "", real != path ? real : "",
                      mode, (void *)f);
    }
    fo_ms[4] += fo_now() - ta;
    if (f && !vf) file_opened(f, path);
    if (!f && e == EMFILE) {
        void droid_fd_report(const char *why); // linux_abi.c
        files_report("fopen() refused: too many open files");
        droid_fd_report("fopen() refused: too many open files");
    }
    errno = e;
    return f;
}

// ---- errno, pthread_once, clocks -----------------------------------------

// errno numbers: the game's bionic code compares with Linux's. The PS5's libc is
// FreeBSD's (EAGAIN 35, ETIMEDOUT 60, EINPROGRESS 36...): translated when the game
// asks for errno. The host's is then cleared, so a value the game writes stays its own.
int droid_linux_errno(int e) {
#ifdef __linux__
    return e;
#else
    static const unsigned char bsd_to_linux[] = {
        [11] = 35,  [35] = 11,  [36] = 115, [37] = 114, [38] = 88,  [39] = 89,  [40] = 90,  [41] = 91,
        [42] = 92,  [43] = 93,  [44] = 94,  [45] = 95,  [46] = 96,  [47] = 97,  [48] = 98,  [49] = 99,
        [50] = 100, [51] = 101, [52] = 102, [53] = 103, [54] = 104, [55] = 105, [56] = 106, [57] = 107,
        [58] = 108, [59] = 109, [60] = 110, [61] = 111, [62] = 40,  [63] = 36,  [64] = 112, [65] = 113,
        [66] = 39,  [68] = 87,  [69] = 122, [70] = 116, [71] = 66,  [77] = 37,  [78] = 38,  [82] = 43,
        [83] = 42,  [84] = 75,  [85] = 125, [86] = 84,  [89] = 74,  [90] = 72,  [91] = 67,  [92] = 71,
    };
    if (e > 0 && e < (int)sizeof(bsd_to_linux) && bsd_to_linux[e]) return bsd_to_linux[e];
    return e;
#endif
}

#ifdef __linux__
static int *b_errno(void) { return &errno; }
#else
static __thread int guest_errno;
static int *b_errno(void) {
    if (errno) {
        guest_errno = droid_linux_errno(errno);
        errno = 0;
    }
    return &guest_errno;
}
#endif

// Condition waits tell where they wait: a signal for the thread wakes it (a spurious wake,
// allowed), so the GC's pause reaches it. A timed wait's "timed out": Linux's number.
// The signal runs here with the wait's mutex given back, as Linux runs it inside the wait: a
// thread paused holding it made another one wait for it while the GC waited for that one
// (Genshin Impact: its GC finalizer paused with the lock Noelle Main wanted). Not while the
// thread holds another lock (arm_cpu.cpp's count: this mutex is one).
int arm_locks_held(void);
static void cond_take_signals(pthread_mutex_t *m) {
    if (!arm_sig_waiting() || arm_locks_held() > 1) return;
    pthread_mutex_unlock(m);
    arm_sig_take();
    pthread_mutex_lock(m);
}
static void mutex_from_initializer(pthread_mutex_t *m);

// Condition waits of our own (Vector 2 only so far): the game's mutex is given back for the
// whole wait, the thread waits on a private one (held only for a moment), and a signal for it
// runs its handler there, without the game's mutex - as Linux runs it inside the wait. With
// the console's / PC's own wait, the GC's pause signal could not wake it while another thread
// (paused by the same GC) held the game's mutex: Vector 2's IL2CPP thread-pool workers never
// answered and the game hung at its logo. signal / broadcast count up the condition's
// generation and wake its waiters (all: a spurious wake is allowed).
#define OWN_COND_GAMES "com.nekki.vector2"
extern const char *java_package;
static int own_conds(void) {
    static int on = -1;
    if (on < 0 && java_package) on = droid_game_in(OWN_COND_GAMES);
    return on > 0;
}
#define OC_N 64
static struct { pthread_mutex_t m; pthread_cond_t cv; unsigned gen; } oc[OC_N];
static pthread_once_t oc_once = PTHREAD_ONCE_INIT;
static void oc_init(void) {
    for (int i = 0; i < OC_N; i++) {
        pthread_mutex_init(&oc[i].m, NULL);
        pthread_cond_init(&oc[i].cv, NULL);
    }
}
static unsigned oc_slot(const void *c) { return (unsigned)(((uintptr_t)c >> 3) % OC_N); }
static int oc_wait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t) {
    pthread_once(&oc_once, oc_init);
    const unsigned s = oc_slot(c);
    pthread_mutex_lock(&oc[s].m);
    const unsigned gen = oc[s].gen;
    pthread_mutex_unlock(m);
    int r = 0;
    while (oc[s].gen == gen) {
        if (arm_sig_waiting()) {
            pthread_mutex_unlock(&oc[s].m);
            arm_sig_take();
            pthread_mutex_lock(&oc[s].m);
            continue;
        }
        struct timespec now, until;
        clock_gettime(CLOCK_REALTIME, &now);
        if (t && (now.tv_sec > t->tv_sec || (now.tv_sec == t->tv_sec && now.tv_nsec >= t->tv_nsec))) {
            r = ETIMEDOUT;
            break;
        }
        until = now; // 50 ms at most: a missed wake costs that, never the whole wait
        until.tv_nsec += 50000000;
        if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
        if (t && (t->tv_sec < until.tv_sec || (t->tv_sec == until.tv_sec && t->tv_nsec < until.tv_nsec))) until = *t;
        arm_sig_wait_cond(&oc[s].cv, &oc[s].m);
        pthread_cond_timedwait(&oc[s].cv, &oc[s].m, &until);
        arm_sig_wait_cond(NULL, NULL);
    }
    pthread_mutex_unlock(&oc[s].m);
    while (pthread_mutex_trylock(m) != 0) { // the game's mutex again; a pause meanwhile still answered
        if (arm_sig_waiting()) arm_sig_take();
        else usleep(50);
    }
    return r ? droid_linux_errno(r) : 0;
}
static void oc_wake(pthread_cond_t *c) {
    pthread_once(&oc_once, oc_init);
    const unsigned s = oc_slot(c);
    pthread_mutex_lock(&oc[s].m);
    oc[s].gen++;
    pthread_cond_broadcast(&oc[s].cv);
    pthread_mutex_unlock(&oc[s].m);
}
static int b_cond_signal(pthread_cond_t *c) {
    if (own_conds()) {
        oc_wake(c);
        return 0;
    }
    return pthread_cond_signal(c);
}
static int b_cond_broadcast(pthread_cond_t *c) {
    if (own_conds()) {
        oc_wake(c);
        return 0;
    }
    return pthread_cond_broadcast(c);
}

static int b_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    mutex_from_initializer(m);
    if (own_conds()) return oc_wait(c, m, NULL);
    if (arm_sig_waiting()) { // a signal to take first: as a spurious wake
        cond_take_signals(m);
        return 0;
    }
    arm_sig_wait_cond(c, m);
    int r = pthread_cond_wait(c, m);
    if (r == EPERM) { // the mutex not held: bionic (and glibc) wait anyway and hand it back locked; the
        pthread_mutex_lock(m); // console said no at once and the thread spun (cocos2d-x's texture
        r = pthread_cond_wait(c, m); // loader: 4.5 million waits a second in Geometry Dash)
    }
    arm_sig_wait_cond(NULL, NULL);
    cond_take_signals(m);
    return r ? droid_linux_errno(r) : 0;
}
static int b_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t) {
    mutex_from_initializer(m);
    if (own_conds()) return oc_wait(c, m, t);
    if (arm_sig_waiting()) {
        cond_take_signals(m);
        return 0;
    }
    arm_sig_wait_cond(c, m);
    int r = pthread_cond_timedwait(c, m, t);
    if (r == EPERM) { // (as above)
        pthread_mutex_lock(m);
        r = pthread_cond_timedwait(c, m, t);
    }
    arm_sig_wait_cond(NULL, NULL);
    cond_take_signals(m);
    return r ? droid_linux_errno(r) : 0;
}

// Locks and semaphores: a thread blocked in one still takes its signals (Linux runs a
// handler in the middle of the wait). Without that, a thread waiting for a lock when the GC
// paused the world never answered the pause, and the game froze (Subway Surfers at 0%).
// Uncontended: one try. Contended: waits of 2 ms, the signals taken between them.
static void wait_step(struct timespec *t) {
    clock_gettime(CLOCK_REALTIME, t);
    t->tv_nsec += 2000000;
    if (t->tv_nsec >= 1000000000) {
        t->tv_sec++;
        t->tv_nsec -= 1000000000;
    }
}
// A mutex the game never initialised, only set to bionic's static initializer: its first word
// holds the type in bits 14-15 (PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP 0x4000, the error-check
// one 0x8000; 0x2000 shared). Handed on as it is, glibc read 0x4000 as "locked, owner 0" and every
// lock failed (Genshin Impact's libMiHoYoMTRSDK: its main thread retried forever at "Preparing to
// download resources"); FreeBSD (the PS5) would take it for a pointer. Made a real one first.
static pthread_mutex_t static_init_lock = PTHREAD_MUTEX_INITIALIZER;
static void mutex_from_initializer(pthread_mutex_t *m) {
    const volatile uint32_t *w = (const volatile uint32_t *)(void *)m;
    if (!(w[0] & 0xC000) || (w[0] & ~0xE000u) || w[1] || w[2] || w[3]) return; // not one: as it is
    pthread_mutex_lock(&static_init_lock);
    const uint32_t first = w[0];
    if ((first & 0xC000) && !(first & ~0xE000u) && !w[1] && !w[2] && !w[3]) { // (another thread: done)
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, (first & 0xC000) == 0x4000 ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_ERRORCHECK);
        memset((void *)m, 0, 40); // bionic's mutex is 40 bytes (arm64)
        pthread_mutex_init(m, &a);
        pthread_mutexattr_destroy(&a);
        static int told;
        if (told++ < 8)
            droid_log("bionic: a %s mutex from its static initializer (%#x) made at %p",
                      (first & 0xC000) == 0x4000 ? "recursive" : "error-check", first, (void *)m);
    }
    pthread_mutex_unlock(&static_init_lock);
}
static int b_mutex_trylock(pthread_mutex_t *m) {
    mutex_from_initializer(m);
    int r = pthread_mutex_trylock(m);
    return r ? droid_linux_errno(r) : 0;
}
static int b_mutex_unlock(pthread_mutex_t *m) {
    mutex_from_initializer(m);
    int r = pthread_mutex_unlock(m);
    return r ? droid_linux_errno(r) : 0;
}
static int b_mutex_lock(pthread_mutex_t *m) {
    mutex_from_initializer(m);
    int r = pthread_mutex_trylock(m);
    if (r != EBUSY) return r ? droid_linux_errno(r) : 0;
    for (;;) {
        if (arm_sig_waiting() && !arm_locks_held()) arm_sig_take(); // (holding another lock: not now)
        struct timespec t;
        wait_step(&t);
        r = pthread_mutex_timedlock(m, &t);
        if (r != ETIMEDOUT) return r ? droid_linux_errno(r) : 0;
    }
}
static int b_rwlock_rdlock(pthread_rwlock_t *l) {
    int r = pthread_rwlock_tryrdlock(l);
    if (r != EBUSY) return r ? droid_linux_errno(r) : 0;
    for (;;) {
        if (arm_sig_waiting() && !arm_locks_held()) arm_sig_take(); // (holding another lock: not now)
        struct timespec t;
        wait_step(&t);
        r = pthread_rwlock_timedrdlock(l, &t);
        if (r != ETIMEDOUT) return r ? droid_linux_errno(r) : 0;
    }
}
// Unreal games with .NET (Wuthering Waves' Mono): no ICU here (Android's libicuuc / libicui18n),
// so .NET runs in invariant globalization mode instead of stopping ("Process terminated.").
static char *b_getenv(const char *name) {
    if ((droid_quirks & QUIRK_UNREAL) && name && !strcmp(name, "DOTNET_SYSTEM_GLOBALIZATION_INVARIANT"))
        return (char *)"1";
    char *v = getenv(name);
    extern int droid_game_in(const char *list); // game_settings.c
    static int said;
    if (said < 120 && name && droid_game_in("com.roblox.")) { // (debugging Roblox: what its libraries ask the environment: a proxy?)
        said++;
        droid_log("env: getenv(%s) -> %s", name, v ? v : "(null)");
    }
    return v;
}

// try forms: missing before, they answered 0 without taking the lock (Wuthering Waves' game
// thread then waited forever on a write lock)
static int b_rwlock_tryrdlock(pthread_rwlock_t *l) {
    int r = pthread_rwlock_tryrdlock(l);
    return r ? droid_linux_errno(r) : 0;
}
static int b_rwlock_trywrlock(pthread_rwlock_t *l) {
    int r = pthread_rwlock_trywrlock(l);
    return r ? droid_linux_errno(r) : 0;
}
static int b_rwlock_wrlock(pthread_rwlock_t *l) {
    int r = pthread_rwlock_trywrlock(l);
    if (r != EBUSY) return r ? droid_linux_errno(r) : 0;
    for (;;) {
        if (arm_sig_waiting() && !arm_locks_held()) arm_sig_take(); // (holding another lock: not now)
        struct timespec t;
        wait_step(&t);
        r = pthread_rwlock_timedwrlock(l, &t);
        if (r != ETIMEDOUT) return r ? droid_linux_errno(r) : 0;
    }
}
// sem_wait on the host semaphore (the PC runner keeps it behind a pointer)
static int sem_wait_signals(sem_t *h) {
    if (sem_trywait(h) == 0) return 0;
    for (;;) {
        if (arm_sig_waiting() && !arm_locks_held()) arm_sig_take(); // (holding another lock: not now)
        struct timespec t;
        wait_step(&t);
        if (sem_timedwait(h, &t) == 0) return 0;
        if (errno != ETIMEDOUT && errno != EINTR) return -1;
        errno = 0;
    }
}

// sleeps that a signal cuts short, as on Linux (EINTR): the GC's pause reaches a thread
// sleeping in a spin (il2cpp's GC lock waits in nanosleep; Among Us froze, its pause
// pending on such a thread forever)
static int64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}
static int sleep_signals(int64_t ns, struct timespec *rem) {
    int64_t end = mono_ns() + ns;
    for (;;) {
        int64_t left = end - mono_ns();
        if (arm_sig_waiting()) {
            arm_sig_take();
            if (left < 0) left = 0;
            if (rem) { rem->tv_sec = (time_t)(left / 1000000000LL); rem->tv_nsec = (long)(left % 1000000000LL); }
            errno = EINTR;
            return -1;
        }
        if (left <= 0) return 0;
        if (left > 2000000) left = 2000000;
        struct timespec step = { 0, (long)left };
        nanosleep(&step, NULL);
    }
}
static int b_nanosleep(const struct timespec *req, struct timespec *rem) {
    if (!req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) { errno = EINVAL; return -1; }
    return sleep_signals((int64_t)req->tv_sec * 1000000000LL + req->tv_nsec, rem);
}
static int b_usleep(unsigned us) { return sleep_signals((int64_t)us * 1000, NULL); }
static unsigned b_sleep(unsigned sec) {
    struct timespec rem = { 0, 0 };
    return sleep_signals((int64_t)sec * 1000000000LL, &rem) ? (unsigned)rem.tv_sec + (rem.tv_nsec > 0) : 0;
}

// strcasestr: not in every libc (the console's: a call to it was a jump to 0), and games import
// it; Hydroid's own code calls it as droid_strcasestr too
char *droid_strcasestr(const char *h, const char *n) {
    size_t nl = strlen(n);
    for (; *h; h++)
        if (!strncasecmp(h, n, nl)) return (char *)h;
    return nl ? NULL : (char *)h;
}

// pipe, logged (curl's name lookups start a thread with a pipe to wake
// it: on the console a game's every lookup failed without ever reaching getaddrinfo)
// malloc_usable_size: the block's real size. Missing, it was 0 to V8 (Vector, Shadow Fight 3
// / 4): its memory zones took that for their size and wrote past their 8 KB blocks, over our
// own heap (found by HeapGuard)
size_t malloc_usable_size(void *p);
// big blocks the console's malloc refused come from direct memory (linux_abi.c droid_big_alloc)
void *droid_big_alloc(size_t size);
size_t droid_big_size(void *p);
int droid_big_free(void *p);
// guest_heap.c: the game's heap of our own on direct memory, once the console's pool runs low
int droid_heap_owns(const void *p);
void *droid_heap_malloc(size_t n, int malloc_failed);
void *droid_heap_calloc(size_t a, size_t b, int malloc_failed);
void *droid_heap_memalign(size_t align, size_t n, int malloc_failed);
void droid_heap_free(void *p);
void *droid_heap_realloc(void *p, size_t n);
size_t droid_heap_usable_size(void *p);
static size_t b_malloc_usable_size(void *p) {
    if (!p) return 0;
    if (droid_heap_owns(p)) return droid_heap_usable_size(p);
    size_t big = droid_big_size(p);
    return big ? big : malloc_usable_size(p);
}
// memmove of our own (OWN_MEMMOVE_GAMES): the console's libc memmove called abort() on one of
// Candy Crush's copies when Play or Settings' close was pressed (trace.txt's CRASH lines: SIGABRT
// inside memmove, from the game's thread); glibc on the PC copies it. A plain overlap-safe copy;
// a size past 1 GB is logged first (a bad size would show here, not as a silent abort)
#define OWN_MEMMOVE_GAMES "com.king.candycrushsaga"
_Thread_local const void *droid_memmove_last[3]; // this thread's last own memmove (the crash report shows it)
__attribute__((no_builtin)) // (the loops below must not turn back into libc's memmove)
static void *b_memmove(void *d, const void *s, size_t n) {
    static int own = -1;
    if (own < 0 && java_package) own = droid_game_in(OWN_MEMMOVE_GAMES);
    if (own <= 0) return memmove(d, s, n);
    droid_memmove_last[0] = d, droid_memmove_last[1] = s, droid_memmove_last[2] = (const void *)n;
    if (n > ((size_t)1 << 62)) { // a negative size (0xff..fc: -4): a vector erase of its end() on the
        // console only; copied, it ran over all memory. Nothing is copied; trace.txt says from where
        void arm_call_from(char *out, size_t n);            // arm_cpu.cpp
        void droid_trace_write(const char *line, int n);    // arm_cpu.cpp
        static int told;
        if (told++ < 20) {
            char at[96], l[200];
            arm_call_from(at, sizeof(at));
            int k = snprintf(l, sizeof(l), "memmove: negative size %lld, %p <- %p, from %s\n", (long long)n, d, s, at);
            droid_trace_write(l, k);
            droid_log("%.*s", k - 1, l);
        }
        return d;
    }
    if (n > (1u << 30)) {
        static int told;
        if (told++ < 8) droid_log("memmove: %zu bytes %p <- %p (a bad size?)", n, d, s);
    }
    unsigned char *dp = d;
    const unsigned char *sp = s;
    if (dp == sp || !n) return d;
    if (dp < sp || dp >= sp + n) { // forward: no overlap ahead of the source
        while (n >= 8 && (((uintptr_t)dp | (uintptr_t)sp) & 7) == 0) {
            *(uint64_t *)dp = *(const uint64_t *)sp;
            dp += 8, sp += 8, n -= 8;
        }
        while (n--) *dp++ = *sp++;
    } else { // backward
        dp += n, sp += n;
        while (n >= 8 && (((uintptr_t)dp | (uintptr_t)sp) & 7) == 0) {
            dp -= 8, sp -= 8, n -= 8;
            *(uint64_t *)dp = *(const uint64_t *)sp;
        }
        while (n--) *--dp = *--sp;
    }
    return d;
}
static void *b_malloc(size_t n) {
    void *p = droid_heap_malloc(n, 0); // (only once the console's pool is low)
    if (p) return p;
    if ((p = malloc(n))) return p;
    if ((p = droid_heap_malloc(n, 1))) return p;
    return droid_big_alloc(n);
}
static void *b_calloc(size_t a, size_t b) {
    void *p = droid_heap_calloc(a, b, 0);
    if (p) return p;
    if ((p = calloc(a, b))) return p;
    if (!b || a > (size_t)-1 / b) return NULL;
    if ((p = droid_heap_calloc(a, b, 1))) return p;
    return droid_big_alloc(a * b); // (direct memory comes cleared)
}
static void b_free(void *p) {
    if (!p) return;
    if (droid_heap_owns(p)) droid_heap_free(p);
    else if (!droid_big_free(p)) free(p);
}
// operator new / delete, as Android's own /system/lib/libstdc++.so has them (malloc and free):
// a library that lists libstdc++.so takes them from there (PUBG Mobile's libAkDelayWG: unanswered,
// its startup code's new got 0 and wrote there, 2026-11-28). A failed new ends the program, as
// the C++ library's would.
static void *b_new(size_t n) {
    void *p = b_malloc(n ? n : 1);
    if (!p) {
        droid_log("operator new: no memory for %zu bytes", n);
        abort();
    }
    return p;
}
static void *b_new_nothrow(size_t n, const void *tag) {
    (void)tag;
    return b_malloc(n ? n : 1);
}
static void b_delete(void *p) {
    if (p) b_free(p);
}
static void b_delete_sized(void *p, size_t n) {
    (void)n;
    if (p) b_free(p);
}
static void b_delete_nothrow(void *p, const void *tag) {
    (void)tag;
    if (p) b_free(p);
}
static void *b_realloc(void *p, size_t n) {
    if (!p) return b_malloc(n);
    if (droid_heap_owns(p)) { // one of ours
        void *q = droid_heap_realloc(p, n);
        if (q || !n) return q;
        const size_t had = droid_heap_usable_size(p);
        if ((q = droid_big_alloc(n))) {
            memcpy(q, p, had < n ? had : n);
            droid_heap_free(p);
        }
        return q;
    }
    size_t big = droid_big_size(p);
    if (!big) {
        void *q = realloc(p, n);
        if (q || !n) return q;
        q = droid_heap_malloc(n, 1); // the console's pool refused: to our heap
        if (!q) q = droid_big_alloc(n); // grown past what malloc gives: moved to a big block
        if (q && p) {
            memcpy(q, p, malloc_usable_size(p) < n ? malloc_usable_size(p) : n);
            free(p);
        }
        return q;
    }
    if (n <= big) return p;
    void *q = b_malloc(n);
    if (!q) q = droid_big_alloc(n);
    if (q) {
        memcpy(q, p, big);
        droid_big_free(p);
    }
    return q;
}
static int b_posix_memalign(void **out, size_t align, size_t n) {
    void *h = align <= (1u << 20) ? droid_heap_memalign(align, n, 0) : NULL;
    if (h) {
        *out = h;
        return 0;
    }
    int r = posix_memalign(out, align, n);
    if (r == 0 || align > 0x10000) return r;
    void *p = droid_big_alloc(n);
    if (!p) return r;
    *out = p;
    return 0;
}

void net_nonblock_set(int fd, int on); // net_shim.c
void netspy_closed(int fd);             // net_shim.c: NetSpy's summary of a connection
int wb_close(int fd); // write_behind.c: a big file closed by its writer, after its writes
int vfile_owns(int fd); // vfile.c: a file read out of the .ipa (the Infinity Blade ports)
int vfile_close(int fd);
ssize_t vfile_read(int fd, void *buf, size_t n);
size_t droid_lazy_step(const void *addr, size_t len); // linux_abi.c: lazy memory, before a system call fills it
int droid_ctor_stdin(int fd); // arm_modules.c
int droid_served_owns(int fd);                         // net_shim.c: a local server answered here
ssize_t droid_served_read(int fd, void *buf, size_t n);
void droid_served_close(int fd);
int ramdb_read(int fd, void *buf, size_t n, ssize_t *out); // linux_abi.c: Roblox rbx-storage.db in RAM
void ramdb_close_fd(int fd);
static ssize_t b_read(int fd, void *buf, size_t n) {
    if (droid_ctor_stdin(fd)) return 0; // (a library's start reading its orders: there are none)
    if (droid_served_owns(fd)) return droid_served_read(fd, buf, n);
    {
        int net_nb_read(int fd, void *buf, size_t n, ssize_t *out); // net_shim.c: a non-blocking socket
        ssize_t r;
        if (net_nb_read(fd, buf, n, &r)) return r;
    }
    size_t done = 0;
    for (;;) { // (one pass unless buf is lazy memory: then a megabyte a pass)
        const size_t step = droid_lazy_step((char *)buf + done, n - done);
        ssize_t r;
        if (ramdb_read(fd, (char *)buf + done, step, &r)) {
            if (r < 0) return done ? (ssize_t)done : r;
            done += (size_t)r;
            if ((size_t)r < step || done >= n) return (ssize_t)done;
            continue;
        }
        ssize_t droid_read_stdin_check(int fd, ssize_t r); // linux_abi.c: fd 0 as /dev/null
        r = vfile_owns(fd) ? vfile_read(fd, (char *)buf + done, step)
                           : droid_read_stdin_check(fd, read(fd, (char *)buf + done, step));
        if (r < 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
        if ((size_t)r < step || done >= n) return (ssize_t)done;
    }
}
static int b_close(int fd) {
    if (vfile_owns(fd)) return vfile_close(fd);
    if (droid_served_owns(fd)) droid_served_close(fd); // (its socket closed below)
    { void droid_timerfd_close(int fd); droid_timerfd_close(fd); } // timerfd: retire its thread
    ramdb_close_fd(fd);
    if (wb_close(fd)) return 0;
    netspy_closed(fd);
    return close(fd);
}
static int b_pipe(int fds[2]) {
    int r = pipe(fds);
    int e = errno;
    if (r == 0) { net_nonblock_set(fds[0], 0); net_nonblock_set(fds[1], 0); } // reused numbers
    static int shown;
    if (shown < 20) {
        shown++;
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        droid_log("sys: pipe -> %d (fds %d %d, errno %d, t=%lld ms)", r, r == 0 ? fds[0] : -1, r == 0 ? fds[1] : -1,
                  r ? e : 0, (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000);
    }
    errno = e;
    return r;
}

static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;

// bionic's pthread_once_t is an int: 0 = not run.
static int b_pthread_once(int *once, void (*fn)(void)) {
    if (__atomic_load_n(once, __ATOMIC_ACQUIRE) == 2) return 0;
    pthread_mutex_lock(&once_lock);
    if (*once == 0) {
        *once = 1;
        pthread_mutex_unlock(&once_lock);
        fn();
        __atomic_store_n(once, 2, __ATOMIC_RELEASE);
        return 0;
    }
    pthread_mutex_unlock(&once_lock);
    while (__atomic_load_n(once, __ATOMIC_ACQUIRE) != 2) sched_yield();
    return 0;
}

#ifdef __linux__
// PC test runner: glibc's sem_t is 32 bytes, bionic's 16 -> the host one lives
// on the heap, the game's 16 bytes hold a pointer to it.
static sem_t *host_sem(void *s) { return *(sem_t **)s; }
static int b_sem_init(void *s, int pshared, unsigned v) {
    sem_t *h = malloc(sizeof(sem_t));
    *(sem_t **)s = h;
    return sem_init(h, pshared, v);
}
static int b_sem_destroy(void *s) { return sem_destroy(host_sem(s)); }
static int b_sem_post(void *s) { return sem_post(host_sem(s)); }
static int b_sem_wait(void *s) { return sem_wait_signals(host_sem(s)); }
static int b_sem_trywait(void *s) { return sem_trywait(host_sem(s)); }
static int b_sem_timedwait(void *s, const struct timespec *t) { return sem_timedwait(host_sem(s), t); }
static int b_sem_getvalue(void *s, int *v) { return sem_getvalue(host_sem(s), v); }
#define SEM(name) B(#name, b_##name)
#else
static int b_sem_wait(sem_t *s) { return sem_wait_signals(s); }
#define SEM(name) P(name)
#endif

static int b_clock_gettime(int id, struct timespec *ts) {
    clockid_t real;
    switch (id) {
    case 0: real = CLOCK_REALTIME; break;
    case 2: real = CLOCK_PROCESS_CPUTIME_ID; break;
    case 3: real = CLOCK_THREAD_CPUTIME_ID; break;
    default: real = CLOCK_MONOTONIC; break; // MONOTONIC, RAW, COARSE, BOOTTIME
    }
    const int r = clock_gettime(real, ts);
    // tools.txt ClockLog: which clocks the game reads, how often, and whether the CPU-time ones
    // move (Roblox's 2nd game: a Lua script ran 26 s, past its timeout, where a phone takes ~1 s)
    static int on = -1;
    if (on < 0) { int droid_tool(const char *); on = droid_tool("ClockLog") != 0; }
    if (on) {
        static unsigned long n[18];
        static int first[18];
        const int k = id >= 0 && id < 16 ? id : id < 0 ? 16 : 17;
        __atomic_add_fetch(&n[k], 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&first[k], 1, __ATOMIC_RELAXED))
            droid_log("clock: first read of id %d -> %d, %lld.%09ld (errno %d)", id, r, (long long)ts->tv_sec, ts->tv_nsec, r ? errno : 0);
        static unsigned long calls;
        if ((__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) & 4095) == 0) {
            static long long last;
            struct timespec m, p, t;
            clock_gettime(CLOCK_MONOTONIC, &m);
            if (m.tv_sec - last >= 10) {
                last = m.tv_sec;
                const int rp = clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &p), rt = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
                droid_log("clock: 0:%lu 1:%lu 2:%lu 3:%lu 4:%lu 5:%lu 6:%lu 7:%lu neg:%lu other:%lu; process cpu %d %lld.%03ld s, thread cpu %d %lld.%03ld s, monotonic %lld s",
                          n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[16], n[17], rp, (long long)p.tv_sec, p.tv_nsec / 1000000,
                          rt, (long long)t.tv_sec, t.tv_nsec / 1000000, (long long)m.tv_sec);
            }
        }
    }
    return r;
}

// ---- dynamic linking: the game asks for libraries by name ----------------

static void *b_dlopen(const char *name, int flags) {
    (void)flags;
    droid_log("dlopen(%s)", name ? name : "(self)");
    return (void *)1;
}

static void *b_dlsym(void *handle, const char *name) {
    (void)handle;
    void *p = droid_resolve(name);
    if (!p) droid_log("dlsym(%s): not found", name);
    return p;
}

static int b_dlclose(void *handle) { (void)handle; return 0; }
static const char *b_dlerror(void) { return NULL; }

static int b_dl_iterate_phdr(int (*cb)(void *info, size_t size, void *data), void *data) {
    (void)cb; (void)data;
    return 0; // C++ exceptions across the game: not yet
}

// ---- abort and logging ---------------------------------------------------

static void b_assert2(const char *file, int line, const char *fn, const char *msg) {
    droid_log("ASSERT %s:%d %s: %s", file, line, fn, msg);
    abort();
}

static void b_set_abort_message(const char *msg) { droid_log("abort message: %s", msg); }

// Memory read that can't fault: through a pipe (a bad address: EFAULT, not a crash)
static int safe_read(uint64_t addr, void *out, size_t n) {
    static int fds[2] = { -1, -1 };
    if (fds[0] < 0 && pipe(fds) != 0) return 0;
#ifdef DROID_PC // the bare call: HeapGuard's (AddressSanitizer's) write() checks the bytes it is to probe
    if (addr < 0x10000 || syscall(SYS_write, fds[1], (const void *)(uintptr_t)addr, n) != (long)n) return 0;
#else
    if (addr < 0x10000 || write(fds[1], (const void *)(uintptr_t)addr, n) != (ssize_t)n) return 0;
#endif
    return read(fds[0], out, n) == (ssize_t)n;
}

// An IL2CPP string (UTF-16 after a 16-byte header and its length) as ASCII
static void il2cpp_string(uint64_t s, char *out, size_t n) {
    int32_t len = 0;
    out[0] = 0;
    if (!s || !safe_read(s + 0x10, &len, 4) || len <= 0) return;
    size_t k = 0;
    for (int32_t i = 0; i < len && k + 1 < n; i++) {
        uint16_t c;
        if (!safe_read(s + 0x14 + 2 * (uint64_t)i, &c, 2)) break;
        out[k++] = c >= 32 && c < 127 ? (char)c : c == 10 ? '|' : '?'; // lines: |
    }
    out[k] = 0;
}

// An IL2CPP object's class name ("" if it doesn't look like one)
static void class_name(uint64_t obj, char *name, size_t n, char *ns, size_t nn) {
    uint64_t klass, name_p, ns_p;
    name[0] = 0;
    if (ns) ns[0] = 0;
    if (!obj || (obj & 7) || !safe_read(obj, &klass, 8) || !klass || (klass & 7)) return;
    if (!safe_read(klass + 0x10, &name_p, 8) || !safe_read(klass + 0x18, &ns_p, 8)) return;
    if (!safe_read(name_p, name, n - 1)) { name[0] = 0; return; }
    name[n - 1] = 0;
    if (ns && safe_read(ns_p, ns, nn - 1)) ns[nn - 1] = 0;
    else if (ns) ns[0] = 0;
}

// Why an IL2CPP game gave up: its C# exceptions are usually still on the ARM stack.
// An object whose class is named "*Exception": its type, its text fields (message,
// parameter name...) and where it was thrown (its native trace: library+offset).
void droid_log_managed_exceptions(void) {
    uint64_t sp, top;
    if (!arm_guest_sp_range(&sp, &top)) return;
    // where to look: the registers, the stack, and inside *EventArgs objects found there
    // (UnhandledExceptionEventArgs holds the exception)
    static uint64_t cand[8192 + 31 + 64];
    int n_cand = 0;
    for (int r = 0; r <= 30; r++) cand[n_cand++] = arm_guest_reg(r);
    for (uint64_t at = sp; at + 8 <= top && at < sp + 64 * 1024; at += 8)
        if (safe_read(at, &cand[n_cand], 8)) n_cand++;
    int base_n = n_cand;
    // a C++ exception being unwound (_Unwind_Exception, 0x20 bytes): IL2CPP's object after
    // it holds the C# exception (Il2CppExceptionWrapper); NULL there is logged
    static int null_logged;
    for (int i = 0; i < 31; i++) { // registers only: the unwinder passes it there
        uint64_t cls8 = 0, ex = 1;
        char cls[9] = { 0 };
        if (!safe_read(cand[i], &cls8, 8)) continue;
        memcpy(cls, &cls8, 8); // exception_class: CLNGC++ and a NUL (clang, C++)
        if (memcmp(cls, "CLNGC++", 7) != 0) continue;
        if (safe_read(cand[i] + 0x20, &ex, 8) && n_cand < (int)(sizeof(cand) / sizeof(cand[0])) - 4) cand[n_cand++] = ex;
        if (ex == 0 && null_logged++ < 10) droid_log("abort: a C++ exception (x%d) whose C# exception is NULL", i);
    }
    for (int i = 0; i < base_n && n_cand < (int)(sizeof(cand) / sizeof(cand[0])) - 4; i++) {
        char nm[96];
        class_name(cand[i], nm, sizeof(nm), NULL, 0);
        size_t l = strnlen(nm, sizeof(nm));
        if (l < 9 || strcmp(nm + l - 9, "EventArgs") != 0) continue;
        for (uint64_t off = 0x10; off <= 0x28; off += 8)
            if (safe_read(cand[i] + off, &cand[n_cand], 8)) n_cand++;
    }
    static uint64_t seen[64]; // each one logged once
    static int n_seen;
    for (int ci = 0; ci < n_cand && n_seen < 64; ci++) {
        uint64_t obj = cand[ci];
        char name[96], ns[96];
        class_name(obj, name, sizeof(name), ns, sizeof(ns));
        size_t len = strnlen(name, sizeof(name));
        if (len < 9 || strcmp(name + len - 9, "Exception") != 0) continue;
        int dup = 0;
        for (int i = 0; i < n_seen; i++) dup |= seen[i] == obj;
        if (dup) continue;
        seen[n_seen++] = obj;
        droid_log("abort: C# %s.%s (at %p)", ns, name, (void *)(uintptr_t)obj);
        // where: the return addresses on the stack now (the throw's callers)
        char chain[1800];
        int cl = 0, shown = 0;
        for (uint64_t at2 = sp; at2 + 8 <= top && at2 < sp + 32 * 1024 && shown < 48; at2 += 8) {
            uint64_t v;
            const char *mn = NULL;
            if (!safe_read(at2, &v, 8)) continue;
            so_module *m = arm_module_at(v, &mn, NULL);
            if (!m || !mn) continue;
            const char *shortn = strncmp(mn, "lib", 3) == 0 ? mn + 3 : mn;
            cl += snprintf(chain + cl, sizeof(chain) - cl, " %.6s+%llx", shortn,
                           (unsigned long long)(v - (uint64_t)(uintptr_t)m->base));
            shown++;
            if (cl >= (int)sizeof(chain) - 40) break;
        }
        if (shown) droid_log("abort:   stack:%s", chain);
        for (uint64_t off = 0x10; off < 0xc0; off += 8) {
            uint64_t f;
            char fname[64];
            if (!safe_read(obj + off, &f, 8)) break;
            class_name(f, fname, sizeof(fname), NULL, 0);
            if (strcmp(fname, "String") == 0) {
                char t[600];
                il2cpp_string(f, t, sizeof(t));
                if (t[0]) droid_log("abort:   +%#llx \"%s\"", (unsigned long long)off, t);
            } else if (strcmp(fname, "IntPtr[]") == 0) { // native_trace_ips
                uint64_t count = 0;
                safe_read(f + 0x18, &count, 8);
                for (uint64_t i = 0; i < count && i < 16; i++) {
                    uint64_t ip;
                    const char *mn = "?";
                    if (!safe_read(f + 0x20 + 8 * i, &ip, 8)) break;
                    so_module *m = arm_module_at(ip, &mn, NULL);
                    droid_log("abort:   trace %llu: %s+%#llx", (unsigned long long)i, mn,
                              (unsigned long long)(m ? ip - (uint64_t)(uintptr_t)m->base : ip));
                }
            } else if (len && fname[0]) {
                droid_log("abort:   +%#llx %s", (unsigned long long)off, fname);
            }
        }
    }
}

static void b_abort(void) {
    // where from, and an engine's own error text (Unreal's), in the log before the end: the log is
    // written behind, and abort() took its last lines with it (Fortnite, 2026-11-29)
    extern void arm_guest_fp_chain(const char *why); // arm_cpu.cpp
    void java_engine_error_text(void);               // java_layer.c
    void droid_log_flush(void);                      // app_main.c
    droid_log("game called abort()");
    arm_guest_fp_chain("abort");
    java_engine_error_text();
    droid_log_managed_exceptions();
    droid_log_flush();
    abort();
}

static void b_stack_chk_fail(void) {
    droid_log("stack corruption detected (__stack_chk_fail)");
    abort();
}

static void b_openlog(const char *ident, int opt, int facility) { (void)ident; (void)opt; (void)facility; }
static void b_closelog(void) {}

static void b_syslog(int prio, const char *fmt, ...) {
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    droid_log("[syslog %d] %s", prio, text);
}

static int b_cxa_atexit(void (*fn)(void *), void *arg, void *dso) {
    (void)fn; (void)arg; (void)dso;
    return 0; // the game never unloads
}

static void b_cxa_finalize(void *dso) { (void)dso; }

static void b_sincosf(float x, float *s, float *c) {
    *s = sinf(x);
    *c = cosf(x);
}

// select with no descriptors (or none in its sets): a sleep for its timeout, as on Linux - the
// console's never came back from it. libcurl waits so between its requests: Fortnite's HTTP thread
// sat in select(0, ...) for good, no request ever went out, its download stood still (2026-11-29).
static int b_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv) {
    if (n <= 0 || (!r && !w && !e)) {
        static int told;
        if (told++ < 12) {
            char from[64];
            void arm_call_from(char *out, size_t n); // arm_cpu.cpp: the caller (library+offset)
            arm_call_from(from, sizeof from);
            droid_log("select: none to wait for, %s %lld.%06ld s (from %s)", tv ? "a sleep of" : "no timeout: for ever",
                      tv ? (long long)tv->tv_sec : -1LL, tv ? (long)tv->tv_usec : 0L, from);
        }
        if (!tv) { // (nothing to wait for, for ever: as asked)
            for (;;) sleep(3600);
        }
        if (tv->tv_sec > 0 || tv->tv_usec > 0) {
            // at most 50 ms a time: a loop that sleeps so between its tasks (libcurl's) looks again
            // sooner - as a timeout to it. Fortnite's HTTP thread was given ~18 days (a deadline
            // from one clock less a time from another) and never sent its download's first
            // request (2026-11-29)
            struct timespec ts = { tv->tv_sec, (long)tv->tv_usec * 1000 };
            if (ts.tv_sec > 0 || ts.tv_nsec > 50000000L) {
                ts.tv_sec = 0;
                ts.tv_nsec = 50000000L;
            }
            nanosleep(&ts, NULL);
        }
        tv->tv_sec = 0; // (Linux's select leaves the time not slept: none)
        tv->tv_usec = 0;
        return 0;
    }
    fd_set r0;
    if (r) r0 = *r;
    const long long us = tv ? (long long)tv->tv_sec * 1000000 + tv->tv_usec : -1;
    // a UDP socket's connected sockets of ours (net_shim.c) waited on too: their replies end the wait
    int shadow_of[FD_SETSIZE];
    int any_shadow = 0, n_all = n;
    if (r) {
        int net_udp_shadow_list(int fd, int *out, int max); // net_shim.c
        for (int fd = 0; fd < n && fd < FD_SETSIZE; fd++) {
            if (!FD_ISSET(fd, r)) continue;
            int list[64];
            const int k = net_udp_shadow_list(fd, list, 64);
            for (int j = 0; j < k; j++)
                if (list[j] >= 0 && list[j] < FD_SETSIZE && !FD_ISSET(list[j], r)) {
                    if (!any_shadow) {
                        for (int q = 0; q < FD_SETSIZE; q++) shadow_of[q] = -1;
                        any_shadow = 1;
                    }
                    FD_SET(list[j], r);
                    shadow_of[list[j]] = fd;
                    if (list[j] + 1 > n_all) n_all = list[j] + 1;
                }
        }
    }
    int got = select(n_all, r, w, e, tv);
    if (any_shadow && got > 0) { // (back to the game's own descriptors)
        for (int q = 0; q < n_all && q < FD_SETSIZE; q++)
            if (shadow_of[q] >= 0 && FD_ISSET(q, r)) {
                FD_CLR(q, r);
                if (!FD_ISSET(shadow_of[q], r)) FD_SET(shadow_of[q], r);
            }
        got = 0;
        for (int q = 0; q < n && q < FD_SETSIZE; q++) got += (r && FD_ISSET(q, r)) + (w && FD_ISSET(q, w)) + (e && FD_ISSET(q, e));
    } else if (any_shadow && got >= 0) {
        for (int q = 0; q < n_all && q < FD_SETSIZE; q++)
            if (shadow_of[q] >= 0) FD_CLR(q, r);
    }
    const int err = errno;
    if (got >= 0 && r) { // a socket select didn't call readable, looked at directly (MSG_PEEK): data there is
        // readable - the console's select missed UDP replies? (Fortnite's region pings, 2026-11-29)
        static int missed_told;
        for (int fd = 0; fd < n && fd < 1024; fd++) {
            if (!FD_ISSET(fd, &r0) || FD_ISSET(fd, r)) continue;
            int type = 0;
            socklen_t tl = sizeof type;
            if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0 || type != SOCK_DGRAM) continue;
            char c;
            int net_udp_shadow_ready(int fd); // net_shim.c: replies on its connected sockets of ours
            if (recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) >= 0 || net_udp_shadow_ready(fd)) {
                FD_SET(fd, r);
                got++;
                if (missed_told++ < 10) droid_log("select: fd %d had data select didn't report: readable", fd);
            }
        }
    }
    { // the first selects on sockets: what was waited for and what came (Fortnite's region pings, 2026-11-29)
        static int told;
        if (told < 40 && r) {
            told++;
            char fds[160];
            size_t k = 0;
            for (int fd = 0; fd < n && fd < 1024 && k + 12 < sizeof fds; fd++)
                if (FD_ISSET(fd, &r0)) k += (size_t)snprintf(fds + k, sizeof fds - k, " %d%s", fd, FD_ISSET(fd, r) ? "*" : "");
            fds[k] = 0;
            droid_log("select(%d, read:%s, timeout %lld us) -> %d%s", n, fds, us, got, got < 0 ? " (error)" : "");
        }
    }
    errno = err;
    return got;
}

static void b_sincos(double x, double *s, double *c) {
    *s = sin(x);
    *c = cos(x);
}

// fread, timed: a slow one (over 30 ms) is logged with its size (the first 40).
static size_t b_fread_plain(void *buf, size_t size, size_t n, FILE *f);
static size_t b_fread(void *buf, size_t size, size_t n, FILE *f) {
    if (size && n && droid_lazy_step(buf, size * n) < size * n) { // lazy memory: a megabyte a pass
        size_t done = 0;
        const size_t all = size * n;
        while (done < all) {
            const size_t step = droid_lazy_step((char *)buf + done, all - done);
            const size_t r = b_fread_plain((char *)buf + done, 1, step, f);
            done += r;
            if (r < step) break;
        }
        return done / size;
    }
    return b_fread_plain(buf, size, n, f);
}
static size_t b_fread_plain(void *buf, size_t size, size_t n, FILE *f) {
    if (is_sink(f)) return 0;
    if (pf_owns(f)) {
        if (!size || !n) return 0;
        return pf_read_bytes((procfile *)f, buf, size * n) / size;
    }
    if (mc_owns(f)) {
        if (!size || !n) return 0;
        memfile *m = mc_of(f); // (pos and eof move: not const)
        size_t want = size * n, got = 0;
        while (got + size <= want && m->buf && m->pos < m->len) {
            const size_t take = m->len - m->pos < want - got ? m->len - m->pos : want - got;
            memcpy((char *)buf + got, m->buf + m->pos, take);
            m->pos += take;
            got += take;
        }
        if (got < want) m->eof = 1;
        return got / size;
    }
    if (vf_owns(f)) {
        if (!size || !n) return 0;
        vfile_ro *v = (vfile_ro *)f;
        pthread_mutex_lock(&v->lock);
        const size_t r = vf_read(v, buf, size * n);
        pthread_mutex_unlock(&v->lock);
        return r / size;
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    size_t r = fread(buf, size, n, f);
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
    static int logged;
    if (ms > 30 && logged < 40) {
        logged++;
        droid_log("fread: %zu x %zu bytes took %.0f ms (fd %d, at %lld)", n, size, ms, fileno(f),
                  (long long)ftello(f));
    }
    return r;
}

// rand: bionic's RAND_MAX is 0x7fffffff, the console's libc's 0x7fff. GTA San Andreas scales
// rand() by 2^-31 and draws again until a point lies far enough: with the console's it never
// did (frame 1 looped forever in MobileMenu::Initialize). Our own 31-bit generator for all.
static uint64_t rand_state = 1;
static int b_rand(void) {
    uint64_t s = rand_state * 6364136223846793005ull + 1442695040888963407ull;
    rand_state = s; // (unlocked, as a phone's: a race only repeats a value)
    return (int)(s >> 33);
}
static void b_srand(unsigned seed) { rand_state = seed; }

// ---- the table -----------------------------------------------------------

#define P(name) { #name, (void *)name }
#define B(name, fn) { name, (void *)fn }
static const struct { const char *name; void *fn; } table[] = {
    // stdio
    B("__sF", bionic_sF), B("stdin", &bionic_std[0]), B("stdout", &bionic_std[1]), B("stderr", &bionic_std[2]), B("fopen", b_fopen), B("fclose", b_fclose), B("fflush", b_fflush),
    B("fprintf", b_fprintf), B("vfprintf", b_vfprintf), B("fputs", b_fputs),
    B("fputc", b_fputc), B("putc", b_fputc), B("fwrite", b_fwrite), B("fscanf", b_fscanf),
    B("fread", b_fread), B("fgets", b_fgets), B("fseek", b_fseek), B("ftell", b_ftell), B("rewind", b_rewind),
    B("feof", b_feof), B("ferror", b_ferror), B("fgetc", b_fgetc),
    B("fileno", b_fileno), B("fseeko", b_fseeko), B("ftello", b_ftello), B("getc", b_fgetc), B("ungetc", b_ungetc),
    B("getline", b_getline), B("getdelim", b_getdelim), B("flockfile", b_flockfile), B("funlockfile", b_funlockfile),
    B("getc_unlocked", b_fgetc), B("feof_unlocked", b_feof), B("ferror_unlocked", b_ferror), B("fileno_unlocked", b_fileno),
    B("clearerr_unlocked", b_clearerr),
    P(perror), P(putchar),
    P(printf), P(puts), P(sprintf), P(snprintf), P(vsnprintf), P(vsprintf), P(vasprintf),
    P(asprintf), P(sscanf), P(vsscanf), P(remove), P(rename),
    // errno, threads, time
    B("__errno", b_errno), B("pthread_once", b_pthread_once),
    B("clock_gettime", b_clock_gettime),
    P(pthread_create), P(pthread_join), P(pthread_detach), P(pthread_self), P(pthread_equal),
    P(pthread_attr_init), P(pthread_attr_destroy), P(pthread_attr_setdetachstate),
    P(pthread_attr_setstacksize), P(pthread_mutex_init), P(pthread_mutex_destroy),
    B("pthread_mutex_lock", b_mutex_lock), B("pthread_mutex_trylock", b_mutex_trylock),
    B("pthread_mutex_unlock", b_mutex_unlock),
    // mutex / cond attributes and init: linux_abi.c (bionic keeps them as a value)
    SEM(sem_init), SEM(sem_destroy), SEM(sem_post), B("sem_wait", b_sem_wait), SEM(sem_trywait),
    SEM(sem_timedwait), SEM(sem_getvalue),
    P(pthread_cond_init), P(pthread_cond_destroy), B("pthread_cond_wait", b_cond_wait),
    B("pthread_cond_timedwait", b_cond_timedwait), B("pthread_cond_signal", b_cond_signal),
    B("pthread_cond_broadcast", b_cond_broadcast),
    P(pthread_rwlock_init), P(pthread_rwlock_destroy), B("pthread_rwlock_rdlock", b_rwlock_rdlock),
    B("pthread_rwlock_wrlock", b_rwlock_wrlock), B("pthread_rwlock_tryrdlock", b_rwlock_tryrdlock),
    B("pthread_rwlock_trywrlock", b_rwlock_trywrlock), P(pthread_rwlock_unlock), P(pthread_key_create),
    P(pthread_key_delete), P(pthread_getspecific), P(pthread_setspecific),
    P(sched_yield), B("usleep", b_usleep), B("nanosleep", b_nanosleep), P(time), P(gettimeofday),
    B("sleep", b_sleep),
    // dl
    B("dlopen", b_dlopen), B("dlsym", b_dlsym), B("dlclose", b_dlclose),
    B("dlerror", b_dlerror), B("dl_iterate_phdr", b_dl_iterate_phdr),
    // abort, logging, C++ runtime
    B("__assert2", b_assert2), B("android_set_abort_message", b_set_abort_message),
    B("abort", b_abort), B("__stack_chk_fail", b_stack_chk_fail), B("openlog", b_openlog), B("closelog", b_closelog),
    B("syslog", b_syslog), B("__cxa_atexit", b_cxa_atexit), B("__cxa_finalize", b_cxa_finalize),
    // memory and strings
    B("malloc", b_malloc), B("calloc", b_calloc), B("realloc", b_realloc), B("free", b_free),
    B("_Znwm", b_new), B("_Znam", b_new), B("_ZnwmRKSt9nothrow_t", b_new_nothrow), B("_ZnamRKSt9nothrow_t", b_new_nothrow),
    B("_ZdlPv", b_delete), B("_ZdaPv", b_delete), B("_ZdlPvm", b_delete_sized), B("_ZdaPvm", b_delete_sized),
    B("_ZdlPvRKSt9nothrow_t", b_delete_nothrow), B("_ZdaPvRKSt9nothrow_t", b_delete_nothrow),
    B("posix_memalign", b_posix_memalign), B("malloc_usable_size", b_malloc_usable_size),
    P(memcpy), B("memmove", b_memmove), P(memset), P(memcmp), P(memchr), P(strlen), P(strcmp),
    P(strncmp), P(strcpy), P(strncpy), P(strcat), P(strncat), P(strchr), P(strrchr),
    P(strstr), B("strcasestr", droid_strcasestr), P(strdup), P(strtol), P(strtoul), P(strtod), P(strtof), P(atoi), P(atof),
    P(strerror), B("rand", b_rand), B("srand", b_srand), P(qsort), B("getenv", b_getenv), P(exit), P(getpid),
    // files
    P(open), B("close", b_close), B("read", b_read), P(write), P(lseek), B("pipe", b_pipe), P(stat), P(fstat), P(unlink),
    P(mkdir), P(rmdir), P(access), P(chdir), P(chmod), P(getcwd), P(readlink), P(isatty),
    P(poll), B("select", b_select), P(munmap), P(setenv),
    // time, strings, ctype, wide chars, locale data
    P(gmtime_r), P(localtime_r), P(strftime), P(strncasecmp), P(strtoll), P(strtoull),
    P(strcoll), P(strxfrm), P(strerror_r), P(localeconv), P(islower), P(isupper), P(isxdigit),
    P(tolower), P(toupper), P(iswalpha), P(iswblank), P(iswcntrl), P(iswdigit), P(iswlower),
    P(iswprint), P(iswpunct), P(iswspace), P(iswupper), P(iswxdigit), P(towlower), P(towupper),
    P(btowc), P(wctob), P(mbtowc), P(wcslen), P(wcscoll), P(wcsxfrm), P(wcstod), P(wcstof),
    P(wcstol), P(wcstoll), P(wcstoul), P(wcstoull), P(wmemchr), P(wmemcmp), P(wmemcpy),
    P(wmemmove), P(wmemset), P(swprintf),
    P(atol), P(difftime), P(div), P(dup), P(dup2), P(fchmod), P(fdopen), P(ftruncate), P(futimens),
    P(getegid), P(geteuid), P(getuid), P(gethostname), P(gmtime), P(localtime), P(mktime),
    P(isalnum), P(isalpha), P(lrand48), P(srand48), P(memrchr), P(realpath), P(strcasecmp),
    P(strcspn), P(strlcpy), P(strnlen), P(strpbrk), P(strspn), P(strtok_r), P(symlink), P(link),
    P(truncate), P(unsetenv), P(utime), P(utimes),
    P(inet_addr),
    B("setvbuf", b_setvbuf), B("setbuf", b_setbuf), B("clearerr", b_clearerr),
    // math
    P(sin), P(cos), P(tan), P(sqrt), P(pow), P(exp), P(log), P(atan2), P(floor), P(ceil),
    P(fmod), P(sinf), P(cosf), P(tanf), P(sqrtf), P(powf), P(expf), P(logf), P(atan2f),
    P(floorf), P(ceilf), P(fmodf), P(fabsf), P(acosf), P(asinf), P(atanf), P(acos), P(asin),
    P(atan), P(cosh), P(sinh), P(tanh), P(exp2), P(exp2f), P(log10), P(log2f), P(ldexp),
    P(ldexpf), P(remainder), P(cbrtf), P(hypot), P(log10f), P(log2), P(logb), P(modf), P(modff),
    P(nearbyintf), P(scalbn),
    B("sincosf", b_sincosf), B("sincos", b_sincos),
};

void *bionic_resolve(const char *name) {
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0) return table[i].fn;
    return NULL;
}
