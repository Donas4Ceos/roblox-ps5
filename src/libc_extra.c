// libc_extra.c — the calls the APK scanner (tools/apk_scan.py, scan/missing.md) found games
// importing that we had no answer for: until now each was a stub returning 0, which "worked"
// for a call nobody makes and lied for one that is made (process_vm_readv "read" nothing and
// succeeded, sysinfo left its struct empty: 0 bytes of memory). Each one here answers as Linux
// does on a phone, or fails the way Linux fails (-1 and an errno) when a title can't do it
// (processes, epoll, timers). Asked by linux_abi_resolve after its own table.

#include <ctype.h>
#include <regex.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#include <zlib.h>
int droid_inflateInit_(z_streamp s, const char *v, int n); // linux_abi.c: z_streams with ARM allocators
int droid_deflateInit_(z_streamp s, int lvl, const char *v, int n);
int droid_deflateInit2_(z_streamp s, int lvl, int m, int wb, int mem, int st, const char *v, int n);

#include "game_settings.h"

void droid_log(const char *fmt, ...);
void *linux_abi_resolve(const char *name);
int arm_vsnprintf_entry(char *buf, size_t n, const char *fmt, const void *ap); // arm_imports.c
int __android_log_write(int prio, const char *tag, const char *msg);

// our own path calls (linux_abi.c: the game's paths made ours, the big files followed)
static void *ours(const char *name) {
    void *p = linux_abi_resolve(name);
    if (!p) droid_log("libc_extra: no %s to call", name);
    return p;
}

// ---- the _chk family (FORTIFY): the plain call, its size check left out --------------------
static void *x_memcpy_chk(void *d, const void *s, size_t n, size_t dn) { (void)dn; return memcpy(d, s, n); }
static void *x_memset_chk(void *d, int c, size_t n, size_t dn) { (void)dn; return memset(d, c, n); }
static char *x_strcat_chk(char *d, const char *s, size_t dn) { (void)dn; return strcat(d, s); }
static char *x_strcpy_chk(char *d, const char *s, size_t dn) { (void)dn; return strcpy(d, s); }
static char *x_strncpy_chk(char *d, const char *s, size_t n, size_t dn) { (void)dn; return strncpy(d, s, n); }
static char *x_strncpy_chk2(char *d, const char *s, size_t n, size_t dn, size_t sn) {
    (void)dn; (void)sn;
    return strncpy(d, s, n);
}
static char *x_strrchr_chk(const char *s, int c, size_t sn) { (void)sn; return strrchr(s, c); }
static void *x_memchr_chk(const void *s, int c, size_t n, size_t bn) { (void)bn; return memchr(s, c, n); }
// sprintf writes all it makes: the compiler's idea of the buffer's size (slen) is only for a check
// after the fact, never a limit. Used as one, GTA San Andreas's "~%c~" into a 3-byte array came
// out "~w", the lost '~' ran its text parser off the stack (its first mission hint, a crash)
static int x_vsprintf_chk(char *buf, int flags, size_t slen, const char *fmt, const void *ap) {
    (void)flags; (void)slen;
    int r = arm_vsnprintf_entry(buf, (size_t)-1 >> 1, fmt, ap);
    static int told; // DROID_SPRINTF_LOG=1: what the first ones made (a game's text from them)
    static int on = -1;
    if (on < 0) on = getenv("DROID_SPRINTF_LOG") != NULL;
    if (on && told < 200 && (strchr(fmt, '~') || (r > 0 && strchr(buf, '~')))) {
        told++;
        droid_log("sprintf_chk: \"%.60s\" -> \"%.120s\" (%d)", fmt, buf, r);
    }
    return r;
}
int vfile_owns(int fd); // vfile.c: a file read out of the .ipa (the Infinity Blade ports)
ssize_t vfile_pread(int fd, void *buf, size_t n, int64_t off);
int ramdb_owns(int fd); // linux_abi.c: Roblox rbx-storage.db in RAM
int ramdb_pread(int fd, void *buf, size_t n, int64_t off, ssize_t *out);
size_t droid_lazy_step(const void *addr, size_t len); // linux_abi.c
static ssize_t x_pread(int fd, void *buf, size_t n, int64_t off) {
    size_t done = 0;
    for (;;) { // (one pass unless buf is lazy memory: then a megabyte a pass)
        const size_t step = droid_lazy_step((char *)buf + done, n - done);
        ssize_t r;
        if (ramdb_pread(fd, (char *)buf + done, step, off + (int64_t)done, &r)) {
            if (r < 0) return done ? (ssize_t)done : r;
            done += (size_t)r;
            if ((size_t)r < step || done >= n) return (ssize_t)done;
            continue;
        }
        r = vfile_owns(fd) ? vfile_pread(fd, (char *)buf + done, step, off + (int64_t)done)
                           : pread(fd, (char *)buf + done, step, (off_t)(off + (int64_t)done));
        if (r <= 0 && !vfile_owns(fd)) { // (an anonymous-memory file: pread reads nothing on the PS5)
            struct stat st;
            const int e = errno;
            if (fstat(fd, &st) == 0 && st.st_size > off + (int64_t)done) {
                const off_t was = lseek(fd, 0, SEEK_CUR);
                if (was >= 0 && lseek(fd, (off_t)(off + (int64_t)done), SEEK_SET) >= 0) {
                    const ssize_t r2 = read(fd, (char *)buf + done, step);
                    lseek(fd, was, SEEK_SET);
                    if (r2 > 0) r = r2;
                }
            }
            if (r < 0) errno = e;
        }
        if (r < 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
        if ((size_t)r < step || done >= n) return (ssize_t)done;
    }
}
static ssize_t x_pread_chk(int fd, void *buf, size_t n, int64_t off, size_t bn) {
    (void)bn;
    return x_pread(fd, buf, n, off);
}
static ssize_t x_readlink_chk(const char *p, char *buf, size_t n, size_t bn) {
    (void)bn;
    ssize_t (*rl)(const char *, char *, size_t) = ours("readlink");
    return rl ? rl(p, buf, n) : (errno = EINVAL, -1);
}
static void x_fd_clr_chk(int fd, fd_set *set, size_t size) {
    (void)size;
    if (fd >= 0 && fd < FD_SETSIZE) FD_CLR(fd, set);
}

// ---- processes, signals: a title has one process --------------------------------------------
static void x_exit(int code) { // (who ended it, in the log first: it is written behind)
    extern void arm_guest_fp_chain(const char *why);
    void droid_log_flush(void);
    droid_log("libc: the game ends itself (_exit %d)", code);
    arm_guest_fp_chain("_exit");
    droid_log_flush();
    void droid_run_marker_clear(void); // app_main.c (it ended by itself)
    droid_run_marker_clear();
    _exit(code);
}
static int x_fail_nosys(void) {
    errno = ENOSYS;
    return -1;
}
// epoll / eventfd: not here either, but said once each (a game's .NET sockets wait on them: Dragon
// Ball Legends connected and never sent a byte, 2026-10-29)
#define NOSYS_TOLD(fn)                                                                    \
    static int x_##fn(void) {                                                             \
        static int told;                                                                  \
        if (!told++) droid_log("libc: " #fn " asked: not on this system (ENOSYS)");       \
        errno = ENOSYS;                                                                   \
        return -1;                                                                        \
    }
// (epoll itself: epoll_kqueue.c, on the console's kqueue)
int droid_epoll_create(int size);
int droid_epoll_create1(int flags);
int droid_epoll_ctl(int epfd, int op, int fd, const void *ev);
int droid_epoll_wait(int epfd, void *out, int max, int timeout_ms);
int droid_epoll_pwait(int epfd, void *out, int max, int timeout_ms, const void *sigmask);
// eventfd (the console has none): one descriptor to write a count to and read it back from - a
// UDP socket on 127.0.0.1 connected to itself; each write of 8 bytes is a datagram, a read takes
// one. libcurl wakes its resolver's owner through it: refused, every name lookup failed and
// Fortnite's download never began (2026-11-29); .NET's sockets wait on one too.
#include <netinet/in.h>
#include <sys/socket.h>
static int x_eventfd(unsigned initval, int flags) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &al) ||
        connect(s, (struct sockaddr *)&a, al)) {
        const int e = errno;
        close(s);
        errno = e;
        droid_log("libc: eventfd: no loopback socket (errno %d)", e);
        return -1;
    }
    if (flags & 04000) fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK); // EFD_NONBLOCK
    void net_nonblock_set(int fd, int on); // net_shim.c: as the game set it
    net_nonblock_set(s, (flags & 04000) != 0);
    if (initval) {
        uint64_t v = initval;
        (void)send(s, &v, sizeof v, 0);
    }
    static int told;
    if (told++ < 3) droid_log("libc: eventfd made on a loopback socket (fd %d)", s);
    return s;
}
static int x_eventfd_read(int fd, uint64_t *v) { return recv(fd, v, sizeof *v, 0) == (ssize_t)sizeof *v ? 0 : -1; }
static int x_eventfd_write(int fd, uint64_t v) { return send(fd, &v, sizeof v, 0) == (ssize_t)sizeof v ? 0 : -1; }

// timerfd (the console has none): RbxTransport - Roblox's UDP transport, the replication channel
// every game join has selected since 2026-12-09 (before: RakNet, and this only a dummy that fell
// back) - starts its IO event loop with one. Stubbed as ENOSYS, createAndStart failed and the
// client aborted on every join; the "Socket operation on non-socket" in the log was errno 38
// (= ENOSYS here) read back through the console's strerror, not a socket fault at all. Emulated
// as eventfd is: a loopback UDP socket carries an expiry as an 8-byte count. ONE timer thread
// serves every descriptor (the IO loop re-arms its timer on each turn: a thread per settime ran
// the console out of threads, pthread_create EAGAIN, boost::thread_resource_error, 2026-12-09).
// Linux's struct itimerspec is { it_interval, it_value }, interval FIRST (read the other way round,
// the timer fired at once and the loop spun 90 000 settime calls a second).
#define TFD_SLOTS 256
typedef struct {
    int used;
    int fd;              // the loopback socket the guest holds
    int realtime;        // the guest's clock is CLOCK_REALTIME (an absolute time is on it)
    int armed;
    int fired;           // a count was sent since the last settime (settime drops unread ones)
    int64_t deadline_ns; // the next expiry, on the host's CLOCK_MONOTONIC
    int64_t interval_ns; // the repeat period (0: one-shot)
} tfd_t;
static tfd_t g_tfd[TFD_SLOTS];
static int g_tfd_used; // slots in use (b_close asks for every descriptor: none, no lock)
static int g_tfd_thread;
static pthread_mutex_t g_tfd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_tfd_cond = PTHREAD_COND_INITIALIZER;

static int64_t tfd_clock_ns(int realtime) {
    struct timespec t;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec;
}
static int tfd_find(int fd) { // (lock held)
    for (int i = 0; i < TFD_SLOTS; i++)
        if (g_tfd[i].used && g_tfd[i].fd == fd) return i;
    return -1;
}
static int64_t tfd_ts_ns(const int64_t *ts) { return ts[0] * 1000000000ll + ts[1]; }
static void tfd_ns_ts(int64_t ns, int64_t *ts) {
    if (ns < 0) ns = 0;
    ts[0] = ns / 1000000000ll;
    ts[1] = ns % 1000000000ll;
}
static void tfd_current(const tfd_t *t, int64_t *its) { // (lock held) its: { interval, value }
    tfd_ns_ts(t->interval_ns, its);
    tfd_ns_ts(t->armed ? t->deadline_ns - tfd_clock_ns(0) : 0, its + 2);
}
static void *tfd_thread_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_tfd_lock);
    for (;;) {
        const int64_t now = tfd_clock_ns(0);
        int64_t next = -1;
        for (int i = 0; i < TFD_SLOTS; i++) {
            tfd_t *t = &g_tfd[i];
            if (!t->used || !t->armed) continue;
            if (t->deadline_ns <= now) {
                uint64_t n = 1;
                if (t->interval_ns > 0) {
                    n += (uint64_t)((now - t->deadline_ns) / t->interval_ns);
                    t->deadline_ns += (int64_t)n * t->interval_ns;
                } else {
                    t->armed = 0;
                }
                uint64_t queued;
                // one unread datagram already makes it readable: no pile of them
                if (recv(t->fd, &queued, sizeof queued, MSG_PEEK | MSG_DONTWAIT) < 0)
                    (void)send(t->fd, &n, sizeof n, MSG_DONTWAIT);
                t->fired = 1;
                if (!t->armed) continue;
            }
            if (next < 0 || t->deadline_ns < next) next = t->deadline_ns;
        }
        if (next < 0) {
            pthread_cond_wait(&g_tfd_cond, &g_tfd_lock);
            continue;
        }
        int64_t wait = next - tfd_clock_ns(0);
        if (wait <= 0) continue;
        if (wait > 100000000ll) wait = 100000000ll; // (the wait is on the realtime clock: look again at least every 100 ms)
        const int64_t until = tfd_clock_ns(1) + wait;
        struct timespec ts;
        ts.tv_sec = (time_t)(until / 1000000000ll);
        ts.tv_nsec = (long)(until % 1000000000ll);
        pthread_cond_timedwait(&g_tfd_cond, &g_tfd_lock, &ts);
    }
    return NULL;
}
int x_timerfd_create(int clockid, int flags) {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &al) ||
        connect(s, (struct sockaddr *)&a, al)) {
        const int e = errno;
        close(s);
        errno = e;
        return -1;
    }
    if (flags & 04000) fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK); // TFD_NONBLOCK
    void net_nonblock_set(int fd, int on); // net_shim.c: as the game set it
    net_nonblock_set(s, (flags & 04000) != 0);
    pthread_mutex_lock(&g_tfd_lock);
    int slot = -1;
    for (int i = 0; i < TFD_SLOTS && slot < 0; i++)
        if (!g_tfd[i].used) slot = i;
    if (slot >= 0) {
        memset(&g_tfd[slot], 0, sizeof g_tfd[slot]);
        g_tfd[slot].used = 1;
        g_tfd[slot].fd = s;
        g_tfd[slot].realtime = clockid == 0 || clockid == 8; // CLOCK_REALTIME(_ALARM); the rest: monotonic
        __atomic_add_fetch(&g_tfd_used, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_tfd_lock);
    if (slot < 0) {
        close(s);
        errno = EMFILE;
        return -1;
    }
    static int told;
    if (told++ < 6) droid_log("libc: timerfd_create -> fd %d (clock %d)", s, clockid);
    return s;
}
int x_timerfd_settime(int fd, int flags, const void *new_value, void *old_value) {
    if (!new_value) {
        errno = EFAULT;
        return -1;
    }
    const int64_t *nv = (const int64_t *)new_value; // { interval {sec, nsec}, value {sec, nsec} }
    if (nv[1] < 0 || nv[1] >= 1000000000ll || nv[3] < 0 || nv[3] >= 1000000000ll) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&g_tfd_lock);
    const int slot = tfd_find(fd);
    if (slot < 0) {
        pthread_mutex_unlock(&g_tfd_lock);
        errno = EBADF;
        return -1;
    }
    tfd_t *t = &g_tfd[slot];
    if (old_value) tfd_current(t, (int64_t *)old_value);
    if (t->fired) { // Linux: a new setting drops the expirations not read yet
        uint64_t junk;
        while (recv(t->fd, &junk, sizeof junk, MSG_DONTWAIT) > 0) {
        }
        t->fired = 0;
    }
    const int64_t value = tfd_ts_ns(nv + 2), interval = tfd_ts_ns(nv);
    t->interval_ns = interval;
    t->armed = value > 0; // it_value 0: disarmed
    if (t->armed) {
        const int64_t now = tfd_clock_ns(0);
        t->deadline_ns = flags & 1 ? now + (value - tfd_clock_ns(t->realtime)) // TFD_TIMER_ABSTIME
                                   : now + value;
        if (!g_tfd_thread) {
            pthread_t thr;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            const int r = pthread_create(&thr, &attr, tfd_thread_main, NULL);
            pthread_attr_destroy(&attr);
            if (r != 0) {
                t->armed = 0;
                pthread_mutex_unlock(&g_tfd_lock);
                droid_log("libc: timerfd: no timer thread (%d)", r);
                errno = EAGAIN;
                return -1;
            }
            g_tfd_thread = 1;
        }
        pthread_cond_signal(&g_tfd_cond);
    }
    pthread_mutex_unlock(&g_tfd_lock);
    return 0;
}
int x_timerfd_gettime(int fd, void *curr_value) {
    pthread_mutex_lock(&g_tfd_lock);
    const int slot = tfd_find(fd);
    if (slot >= 0 && curr_value) tfd_current(&g_tfd[slot], (int64_t *)curr_value);
    pthread_mutex_unlock(&g_tfd_lock);
    if (slot < 0) {
        errno = EBADF;
        return -1;
    }
    return 0;
}
void droid_timerfd_close(int fd) { // bionic_shim's b_close: the slot is free, the thread forgets it
    if (!__atomic_load_n(&g_tfd_used, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g_tfd_lock);
    const int slot = tfd_find(fd);
    if (slot >= 0) {
        memset(&g_tfd[slot], 0, sizeof g_tfd[slot]);
        g_tfd[slot].fd = -1;
        __atomic_sub_fetch(&g_tfd_used, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_tfd_lock);
}
static int x_zero(void) { return 0; }
static void *x_null(void) { return NULL; }
static int x_getppid(void) { return 1; }
static int x_getgid(void) { return 10100; } // the app's own user (linux_abi.c: getpwuid)
static int x_wait(int *st) {
    (void)st;
    errno = ECHILD;
    return -1;
}
static int x_sigrtmin(void) { return 34; }
static const char *x_strsignal(int sig) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "Signal %d", sig);
    return buf;
}
static int x_sigwait(const void *set, int *sig) {
    (void)set; (void)sig;
    return EINVAL;
}

// process_vm_readv: another process's memory - none here (it "succeeded" with 0 bytes).
// Its own memory, for the Infinity Blade ports: their freeze watchdog walks each game thread's
// frames with it (only the top two came out: "appSleep", not who waits). A bad address must not
// crash: each piece goes through a pipe first (write() says EFAULT for memory that isn't there).
struct x_iovec { void *base; size_t len; };
static long x_process_vm_readv(int pid, const struct x_iovec *local, unsigned long ln,
                               const struct x_iovec *remote, unsigned long rn, unsigned long flags) {
    (void)pid; (void)flags;
    static int on = -1, pfd[2] = { -1, -1 };
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (on < 0) on = droid_game_in("com.ib3port.,com.ib2port.,com.ib1port.") && pipe(pfd) == 0;
    if (!on || ln != 1 || !local) { errno = ENOSYS; return -1; }
    long got = 0;
    pthread_mutex_lock(&lock);
    for (unsigned long i = 0; i < rn && (size_t)got < local->len; i++) {
        size_t n = remote[i].len;
        if (n > local->len - (size_t)got) n = local->len - (size_t)got;
        if (n > 4096) n = 4096; // (a pipe holds this much)
        const ssize_t w = write(pfd[1], remote[i].base, n);
        if (w != (ssize_t)n) { // (a part written: taken out again)
            char junk[4096];
            if (w > 0) (void)!read(pfd[0], junk, (size_t)w);
            errno = EFAULT;
            break;
        }
        if (read(pfd[0], (char *)local->base + got, n) != (ssize_t)n) { errno = EFAULT; break; }
        got += (long)n;
    }
    pthread_mutex_unlock(&lock);
    return got ? got : -1;
}

// ---- memory, limits, the machine -----------------------------------------------------------
// Linux's struct sysinfo (LP64): what a phone with 12 GB says (the console's games get ~12.5)
typedef struct {
    long uptime;
    unsigned long loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    unsigned short procs, pad;
    unsigned long totalhigh, freehigh;
    unsigned int mem_unit;
} linux_sysinfo;
static int x_sysinfo(linux_sysinfo *s) {
    memset(s, 0, sizeof(*s));
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    s->uptime = t.tv_sec;
    s->totalram = 12ull << 30;
    s->freeram = 6ull << 30;
    s->bufferram = 256ull << 20;
    s->procs = 1;
    s->mem_unit = 1;
    return 0;
}
// rlimits: no limit, the main thread's stack 8 MB (RLIMIT_STACK 3), 32768 files (NOFILE 7)
typedef struct { uint64_t cur, max; } linux_rlimit;
static int x_getrlimit(int res, linux_rlimit *r) {
    r->cur = r->max = ~0ull;
    if (res == 3) r->cur = 8u << 20;
    if (res == 7) r->cur = r->max = 32768;
    return 0;
}
static int x_setrlimit(int res, const linux_rlimit *r) {
    (void)res; (void)r;
    return 0;
}
// Linux's struct rusage: two timevals and 14 longs - all 0 but the CPU time
static int x_getrusage(int who, void *ru) {
    (void)who;
    memset(ru, 0, 144);
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    int64_t *v = ru;
    v[0] = t.tv_sec;
    v[1] = t.tv_nsec / 1000;
    return 0;
}
static long x_times(int64_t *tms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (tms) memset(tms, 0, 32);
    return (long)(t.tv_sec * 100 + t.tv_nsec / 10000000); // clock ticks (100 Hz)
}
static int x_msync(void *a, size_t n, int f) {
    (void)a; (void)n; (void)f;
    return 0;
}
static void *x_mremap(void) {
    errno = ENOMEM; // never moved: callers fall back to a new map and a copy
    return MAP_FAILED;
}
static int x_cpucount(size_t size, const unsigned long *set) {
    int n = 0;
    for (size_t i = 0; i < size / sizeof(unsigned long); i++) n += __builtin_popcountl(set[i]);
    return n;
}
static uintptr_t x_stack_chk_guard = 0x2f8a9c71d3e45b06ull;

// bionic's case tables, data a library reads directly (OpenBSD's ctype.h macros): _tolower_tab_ /
// _toupper_tab_ are pointers to 1 + 256 shorts (index 0 for EOF). (_ctype_: linux_abi.c)
static short x_tolower_table[257], x_toupper_table[257];
static const short *x_tolower_ptr = x_tolower_table, *x_toupper_ptr = x_toupper_table;
__attribute__((constructor)) static void x_case_tables_init(void) {
    x_tolower_table[0] = x_toupper_table[0] = -1; // (EOF)
    for (int c = 0; c < 256; c++) {
        x_tolower_table[1 + c] = (short)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        x_toupper_table[1 + c] = (short)(c >= 'a' && c <= 'z' ? c - 32 : c);
    }
}

// ---- scheduling: one policy (SCHED_OTHER 0), priority 0 ----------------------------------------
static int x_sched_getparam(int pid, int *param) {
    (void)pid;
    *param = 0;
    return 0;
}
static int x_pthread_getschedparam(pthread_t t, int *policy, int *param) {
    (void)t;
    if (policy) *policy = 0;
    if (param) *param = 0;
    return 0;
}
static int x_pthread_setschedparam(pthread_t t, int policy, const int *param) {
    (void)t; (void)policy; (void)param;
    return 0;
}
static int x_attr_getguardsize(const void *a, size_t *size) {
    (void)a;
    *size = 4096;
    return 0;
}

// ---- pipes, events: pipe2 by pipe; epoll / eventfd / timerfd / inotify not in a title ------------
static int x_pipe2(int fds[2], int flags) {
    void *droid_resolve(const char *name); // android_shim.c: bionic's pipe (ours)
    int (*p)(int *) = (int (*)(int *))droid_resolve("pipe");
    int r = p ? p(fds) : pipe(fds);
    if (r == 0 && (flags & 04000)) { // O_NONBLOCK (Linux)
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
        fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
    }
    return r;
}

// inotify: a descriptor that never reports a change (the read end of a pipe whose write end stays
// open). Firebase Cloud Messaging's C++ SDK watches its storage file on a thread of its own and
// aborts on "file_descriptor >= 0" (Jetpack Joyride Classic); nothing changes that file here.
// (Halfbrick's games only, where it was needed; every other game: "not supported", as before)
#define INOTIFY_GAMES "com.halfbrick."
static int x_inotify_init1(int flags) {
    if (!droid_game_in(INOTIFY_GAMES)) return x_fail_nosys();
    int fds[2];
    if (x_pipe2(fds, flags & 04000) != 0) return -1; // IN_NONBLOCK = O_NONBLOCK
    return fds[0]; // fds[1] kept open: a read waits, as for a file nobody touches
}
static int x_inotify_init(void) { return x_inotify_init1(0); }
static int x_inotify_add_watch(int fd, const char *path, uint32_t mask) {
    (void)fd; (void)path; (void)mask;
    if (!droid_game_in(INOTIFY_GAMES)) return x_fail_nosys();
    static int next = 1;
    return next++;
}
static int x_inotify_rm_watch(int fd, int wd) {
    (void)fd; (void)wd;
    return droid_game_in(INOTIFY_GAMES) ? 0 : x_fail_nosys();
}

// ---- paths relative to a folder (the *at calls): AT_FDCWD (-100) or an absolute path only ------
#define AT_CWD (-100)
static int at_ok(int dirfd, const char *p) {
    if (dirfd == AT_CWD || (p && p[0] == '/')) return 1;
    errno = ENOSYS;
    return 0;
}
static int x_openat(int dirfd, const char *p, int flags, int mode) {
    if (!at_ok(dirfd, p)) return -1;
    int (*o)(const char *, int, int) = ours("open");
    return o ? o(p, flags, mode) : -1;
}
static int x_openat_2(int dirfd, const char *p, int flags) { return x_openat(dirfd, p, flags, 0); }
static int x_fstatat(int dirfd, const char *p, void *st, int flags) {
    if (!at_ok(dirfd, p)) return -1;
    int (*s)(const char *, void *) = ours(flags & 0x100 ? "lstat" : "stat"); // AT_SYMLINK_NOFOLLOW
    return s ? s(p, st) : -1;
}
static int x_unlinkat(int dirfd, const char *p, int flags) {
    if (!at_ok(dirfd, p)) return -1;
    int (*u)(const char *) = ours(flags & 0x200 ? "rmdir" : "unlink"); // AT_REMOVEDIR
    return u ? u(p) : -1;
}
static int x_mkdirat(int dirfd, const char *p, int mode) {
    if (!at_ok(dirfd, p)) return -1;
    int (*m)(const char *, int) = ours("mkdir");
    return m ? m(p, mode) : -1;
}
static int x_renameat(int da, const char *a, int db, const char *b) {
    if (!at_ok(da, a) || !at_ok(db, b)) return -1;
    int (*r)(const char *, const char *) = ours("rename");
    return r ? r(a, b) : -1;
}
static int x_faccessat(int dirfd, const char *p, int m, int flags) {
    (void)flags;
    if (!at_ok(dirfd, p)) return -1;
    int (*a)(const char *, int) = ours("access");
    return a ? a(p, m) : -1;
}
static int x_fchmodat(int dirfd, const char *p, int m, int flags) {
    (void)flags;
    if (!at_ok(dirfd, p)) return -1;
    int (*c)(const char *, int) = ours("chmod");
    return c ? c(p, m) : -1;
}
static ssize_t x_readlinkat(int dirfd, const char *p, char *buf, size_t n) {
    if (!at_ok(dirfd, p)) return -1;
    ssize_t (*rl)(const char *, char *, size_t) = ours("readlink");
    return rl ? rl(p, buf, n) : -1;
}
static int x_utimensat(void) { return 0; } // times not kept
static long x_pathconf(const char *p, int name) {
    (void)p;
    return name == 3 ? 255 : name == 4 ? 4096 : 4096; // _PC_NAME_MAX 3, _PC_PATH_MAX 4
}
// statvfs: Linux's layout (LP64): 128 GB, 64 GB free (a download checks there is room)
typedef struct {
    unsigned long bsize, frsize, blocks, bfree, bavail, files, ffree, favail, fsid, flag, namemax;
    int spare[6];
} linux_statvfs;
static int x_statvfs(const char *p, linux_statvfs *out) {
    (void)p;
    memset(out, 0, sizeof(*out));
    out->bsize = out->frsize = 4096; // (the console's own numbers are not ours to ask in a title)
    out->blocks = (128ull << 30) / 4096;
    out->bfree = out->bavail = (64ull << 30) / 4096;
    out->files = out->ffree = out->favail = 1u << 20;
    out->namemax = 255;
    return 0;
}

// ---- time ---------------------------------------------------------------------------------------
static int x_daylight;
static long x_timezone;
static const char *x_tzname[2] = { "UTC", "UTC" };
static void x_tzset(void) {}
static int x_clock_nanosleep(int clk, int flags, const struct timespec *req, struct timespec *rem) {
    if (flags & 1) { // TIMER_ABSTIME
        struct timespec now;
        clock_gettime(clk == 1 ? CLOCK_MONOTONIC : CLOCK_REALTIME, &now);
        int64_t ns = (req->tv_sec - now.tv_sec) * 1000000000ll + (req->tv_nsec - now.tv_nsec);
        if (ns <= 0) return 0;
        struct timespec d = { (time_t)(ns / 1000000000ll), (long)(ns % 1000000000ll) };
        return nanosleep(&d, NULL) == 0 ? 0 : errno;
    }
    return nanosleep(req, rem) == 0 ? 0 : errno;
}

// timegm / asctime_r: not in the console's libc
static time_t x_timegm(struct tm *t) {
    long long y = t->tm_year + 1900LL, m = t->tm_mon + 1;
    y += (m - 1) / 12; // a month out of range carries into the year
    m = (m - 1) % 12 + 1;
    if (m <= 0) { m += 12; y--; }
    const long long era_y = m <= 2 ? y - 1 : y; // days from 1970-01-01 (Howard Hinnant's days_from_civil)
    const long long era = (era_y >= 0 ? era_y : era_y - 399) / 400;
    const long long yoe = era_y - era * 400;
    const long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + t->tm_mday - 1;
    const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + doe - 719468;
    return (time_t)(days * 86400 + t->tm_hour * 3600LL + t->tm_min * 60LL + t->tm_sec);
}
static char *x_asctime_r(const struct tm *t, char *buf) {
    static const char wd[][4] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char mo[][4] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    snprintf(buf, 26, "%.3s %.3s%3d %.2d:%.2d:%.2d %d\n", wd[(unsigned)t->tm_wday % 7], mo[(unsigned)t->tm_mon % 12],
             t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, 1900 + t->tm_year);
    return buf;
}

static char *x_ctime(const time_t *t) {
    static char buf[32];
    struct tm tm;
    localtime_r(t, &tm);
    return x_asctime_r(&tm, buf);
}

// ---- GTA San Andreas (2.11): users, signals, scheduling, bitmaps ------------------------------
static int x_sigismember(const uint64_t *set, int sig) { return sig >= 1 && sig <= 64 ? (int)(*set >> (sig - 1) & 1) : 0; }
static int x_attr_getschedparam(const void *a, int *param) {
    (void)a;
    *param = 0;
    return 0;
}
static int x_attr_setschedparam(void *a, const int *param) {
    (void)a; (void)param;
    return 0;
}
static int x_res_search(void) { return -1; } // DNS through getaddrinfo only (net_shim.c)
// AndroidBitmap / ANativeWindow_lock (drawing into Java bitmaps and windows by the CPU): not yet -
// "bad parameter" (-1), which callers treat as "no bitmap", logged once
static int x_bitmap_fail(void) {
    static int told;
    if (!told++) droid_log("libc_extra: AndroidBitmap / ANativeWindow_lock asked for (not done yet)");
    return -1;
}

// ---- strings, numbers ------------------------------------------------------------------------
static long long x_atoll(const char *s) { return strtoll(s, NULL, 10); }
// small math / ctype the old NDK builds call by name (stubbed they answered 0)
static int x_abs(int v) { return v < 0 ? -v : v; }
static long x_labs(long v) { return v < 0 ? -v : v; }
static long long x_llabs(long long v) { return v < 0 ? -v : v; }
static double x_fmax(double a, double b) { return fmax(a, b); }
static double x_fmin(double a, double b) { return fmin(a, b); }
static float x_fmaxf(float a, float b) { return fmaxf(a, b); }
static float x_fminf(float a, float b) { return fminf(a, b); }
static int x_isascii(int c) { return (unsigned)c < 128; }
static int x_isgraph(int c) { return c > 32 && c < 127; }
// the C locale's character classes bionic exports as functions (unanswered they were 0 for every
// character: PUBG Mobile's libanort imports isdigit / ispunct / iscntrl, 2026-11-28)
static int x_isdigit(int c) { return c >= '0' && c <= '9'; }
static int x_iscntrl(int c) { return (c >= 0 && c < 32) || c == 127; }
static int x_ispunct(int c) {
    return c > 32 && c < 127 && !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
}
static int x_isxdigit(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int x_islower(int c) { return c >= 'a' && c <= 'z'; }
static int x_isupper(int c) { return c >= 'A' && c <= 'Z'; }
static int x_isblank(int c) { return c == ' ' || c == '\t'; }
// the clock isn't the game's to set; a read-ahead hint is only a hint
static int x_settimeofday(const void *tv, const void *tz) { (void)tv, (void)tz; return 0; }
// Android's fd sanitizer (fdsan): owner tags of file descriptors, a debugging aid; none kept
static void x_fdsan_exchange_owner_tag(int fd, uint64_t expected, uint64_t tag) { (void)fd, (void)expected, (void)tag; }
static uint64_t x_fdsan_get_owner_tag(int fd) { (void)fd; return 0; }
static int x_fdsan_set_error_level(int level) { (void)level; return 0; }
// malloc tuning: taken (1, as bionic answers for what it knows); page residency: not told (ENOSYS)
// rather than a vector left unwritten (Fortnite's Unreal asks both)
static int x_mallopt(int param, int value) { (void)param, (void)value; return 1; }
// scatter / gather reads and writes, through our own read / pread / pwrite (lazy memory, write-behind)
void *droid_resolve(const char *name); // android_shim.c: every table
static ssize_t x_readv(int fd, const struct x_iovec *v, int n) {
    ssize_t (*rd)(int, void *, size_t) = (ssize_t (*)(int, void *, size_t))droid_resolve("read");
    ssize_t total = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i].len) continue;
        const ssize_t r = rd ? rd(fd, v[i].base, v[i].len) : read(fd, v[i].base, v[i].len);
        if (r < 0) return total ? total : r;
        total += r;
        if ((size_t)r < v[i].len) break;
    }
    return total;
}
static ssize_t x_preadv(int fd, const struct x_iovec *v, int n, int64_t off) {
    ssize_t total = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i].len) continue;
        const ssize_t r = x_pread(fd, v[i].base, v[i].len, off + total);
        if (r < 0) return total ? total : r;
        total += r;
        if ((size_t)r < v[i].len) break;
    }
    return total;
}
static ssize_t x_pwritev(int fd, const struct x_iovec *v, int n, int64_t off) {
    ssize_t (*pw)(int, const void *, size_t, int64_t) = (ssize_t (*)(int, const void *, size_t, int64_t))droid_resolve("pwrite64");
    ssize_t total = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i].len) continue;
        const ssize_t r = pw ? pw(fd, v[i].base, v[i].len, off + total) : pwrite(fd, v[i].base, v[i].len, (off_t)(off + total));
        if (r < 0) return total ? total : r;
        total += r;
        if ((size_t)r < v[i].len) break;
    }
    return total;
}
static int x_getchar(void) { return EOF; } // (no standard input here)
static void *x_getservbyname(const char *name, const char *proto) { (void)name, (void)proto; return NULL; }
static ssize_t x_enosys_io(void) { errno = ENOSYS; return -1; } // splice, copy_file_range: the caller copies itself
static int x_chroot(const char *path) { (void)path; errno = EPERM; return -1; }
static int x_fdsan_close_with_tag(int fd, uint64_t tag) {
    (void)tag;
    int (*cl)(int) = (int (*)(int))droid_resolve("close");
    return cl ? cl(fd) : close(fd);
}
static int x_mincore(void *addr, size_t len, unsigned char *vec) {
    (void)addr, (void)len, (void)vec;
    errno = ENOSYS;
    return -1;
}
static int x_posix_fadvise(int fd, long off, long len, int advice) { (void)fd, (void)off, (void)len, (void)advice; return 0; }
// the resolver's last error (bionic's h_errno lives behind __get_h_errno)
static int x_h_errno_value;
static int *x_get_h_errno(void) { return &x_h_errno_value; }
static const char *x_hstrerror(int e) {
    return e == 1 ? "Unknown host" : e == 2 ? "Host name lookup failure" : e == 3 ? "Unknown server error" : e == 4 ? "No address associated with name" : "Resolver error";
}
// named pipes: the console's libc has no mkfifo; said as not there (unanswered it was "made")
static int x_mkfifo(const char *path, unsigned mode) {
    (void)path, (void)mode;
    errno = ENOSYS;
    return -1;
}
// bionic's float classifiers (old NDK builds call them by name: Geometry Dash)
// (compiler builtins: the console's libc would want __isinf / __fpclassifyd imports for the macros)
static int x_isnan(double v) { return __builtin_isnan(v); }
static int x_isnanf(float v) { return __builtin_isnan(v); }
static int x_isinf(double v) { return __builtin_isinf_sign(v); }
static int x_isinff(float v) { return __builtin_isinf_sign(v); }
static int x_isfinite(double v) { return __builtin_isfinite(v); }
static int x_isfinitef(float v) { return __builtin_isfinite(v); }
static int x_signbit(double v) { return __builtin_signbit(v) != 0; }
static int x_signbitf(float v) { return __builtin_signbitf(v) != 0; }
// bionic's FP_* bits: INFINITE 1, NAN 2, NORMAL 4, SUBNORMAL 8, ZERO 16 (not the host's numbers)
static int bionic_fp(int c) {
    return c == FP_INFINITE ? 1 : c == FP_NAN ? 2 : c == FP_NORMAL ? 4 : c == FP_SUBNORMAL ? 8 : 16;
}
static int x_fpclassify(double v) {
    return bionic_fp(__builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, v));
}
static int x_fpclassifyf(float v) {
    return bionic_fp(__builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, v));
}
static char *x_gnu_strerror_r(int e, char *buf, size_t n) {
    snprintf(buf, n, "%s", strerror(e));
    return buf;
}
static int x_android_log_buf_write(int buf, int prio, const char *tag, const char *msg) {
    (void)buf;
    return __android_log_write(prio, tag, msg);
}

// ---- the 2026-10-26 batch: 19 more games scanned (scan/missing.md), what most of them import ----
// (Unity's Alto's Odyssey / Fruit Ninja / Terraria / Crossy Road / Temple Run 2 / Cut the Rope,
// INSIDE, Candy Crush, Jetpack Joyride, Minecraft, MK X, Hearthstone, Brotato ...)
void *droid_resolve(const char *name);
static void *bionic(const char *name) { // the game's FILE / mutex calls (bionic_shim.c), or ours
    void *p = droid_resolve(name);
    return p ? p : ours(name);
}
static const char *const x_sys_signame[65] = {
    "0", "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "BUS", "FPE", "KILL", "USR1", "SEGV", "USR2", "PIPE",
    "ALRM", "TERM", "STKFLT", "CHLD", "CONT", "STOP", "TSTP", "TTIN", "TTOU", "URG", "XCPU", "XFSZ",
    "VTALRM", "PROF", "WINCH", "IO", "PWR", "SYS",
};
// command-line options: a game has none
static char *x_optarg;
static int x_optind = 1, x_opterr = 1, x_optopt;
static int x_getopt(void) { return -1; }
// an executable's start (a helper program shipped as lib*.so): never ours to run
static void x_libc_init(void) { droid_log("libc_extra: __libc_init called (a program's start, not run)"); }
// mallinfo returns its struct through x8 (arm_cpu.cpp passes it as the first argument): 10 counts
static void *x_mallinfo(size_t *out) {
    memset(out, 0, 10 * sizeof(size_t));
    out[0] = 256u << 20; // arena: what's taken from the system
    out[7] = 128u << 20; // uordblks: in use
    out[8] = 128u << 20; // fordblks: free
    return out;
}
static unsigned x_weof(void) { return 0xffffffffu; } // wide-char FILE calls: none (WEOF)
static void x_arc4random_buf(void *buf, size_t n) {
    uint8_t *b = buf;
    for (size_t i = 0; i < n; i += 4) {
        uint32_t r = arc4random();
        memcpy(b + i, &r, n - i < 4 ? n - i : 4);
    }
}
static uint32_t x_arc4random_uniform(uint32_t n) {
    if (n < 2) return 0;
    uint32_t min = -n % n, r; // no modulo bias
    do r = arc4random(); while (r < min);
    return r % n;
}
static void *x_null_enosys(void) {
    errno = ENOSYS;
    return NULL;
}
static int x_fail_notty(void) {
    errno = ENOTTY;
    return -1;
}
static int x_fail_notsup(void) {
    errno = EOPNOTSUPP;
    return -1;
}
static double x_fabs(double v) { return __builtin_fabs(v); }
static double x_log1p(double v) { return log1p(v); }
static float x_frexpf(float v, int *e) { return frexpf(v, e); }
static float x_expm1f(float v) { return expm1f(v); }
static double x_erf(double v) { return erf(v); }
static float x_erfcf(float v) { return erfcf(v); }
static float x_tgammaf(float v) { return tgammaf(v); }
static float x_nanf(const char *s) { (void)s; return __builtin_nanf(""); }
typedef struct { long quot, rem; } x_ldiv_t; // x0 / x1 (rax / rdx)
static x_ldiv_t x_ldiv(long a, long b) {
    x_ldiv_t r = { a / b, a % b };
    return r;
}
// long double: IEEE binary128 in v0 on ARM64; done in double (what a game asks of it)
typedef float x_v4f __attribute__((vector_size(16)));
static double quad_to_double(x_v4f q) {
    uint64_t lo, hi;
    memcpy(&lo, &q, 8);
    memcpy(&hi, (char *)&q + 8, 8);
    uint64_t sign = hi >> 63, exp = (hi >> 48) & 0x7fff, man = (hi & ((1ull << 48) - 1)) << 4 | lo >> 60;
    uint64_t b;
    if (exp == 0) b = 0; // zero (subnormal quads: 0 in double too)
    else if (exp == 0x7fff) b = 0x7ffull << 52 | man;
    else {
        long e = (long)exp - 16383 + 1023;
        if (e >= 0x7ff) b = 0x7ffull << 52;
        else if (e <= 0) b = 0;
        else b = (uint64_t)e << 52 | man;
    }
    b |= sign << 63;
    double d;
    memcpy(&d, &b, 8);
    return d;
}
static x_v4f double_to_quad(double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    uint64_t sign = b >> 63, exp = (b >> 52) & 0x7ff, man = b & ((1ull << 52) - 1), hi, lo;
    if (exp == 0) hi = lo = 0;
    else if (exp == 0x7ff) {
        hi = 0x7fffull << 48 | man >> 4;
        lo = man << 60;
    } else {
        hi = (exp - 1023 + 16383) << 48 | man >> 4;
        lo = man << 60;
    }
    hi |= sign << 63;
    x_v4f q;
    memcpy(&q, &lo, 8);
    memcpy((char *)&q + 8, &hi, 8);
    return q;
}
static x_v4f x_floorl(x_v4f q) { return double_to_quad(floor(quad_to_double(q))); }
// the 2026-11-27 batch (found missing in Geometry Dash Lite 2.211 and Roblox logs): long double
// is a quad on arm64, done here in double as floorl is
static x_v4f x_roundl(x_v4f q) { return double_to_quad(round(quad_to_double(q))); }
static x_v4f x_powl(x_v4f a, x_v4f b) { return double_to_quad(pow(quad_to_double(a), quad_to_double(b))); }
static x_v4f x_fmal(x_v4f a, x_v4f b, x_v4f c) {
    return double_to_quad(fma(quad_to_double(a), quad_to_double(b), quad_to_double(c)));
}
static long long x_llroundl(x_v4f q) { return llround(quad_to_double(q)); }
static x_v4f x_frexpl(x_v4f q, int *e) { return double_to_quad(frexp(quad_to_double(q), e)); }
static x_v4f x_ldexpl(x_v4f q, int e) { return double_to_quad(ldexp(quad_to_double(q), e)); }
// strptime: not in the console's libc - the fields games parse (dates in HTTP headers, saves)
static int x_num(const char **s, int lo, int hi, int width, int *out) {
    int v = 0, n = 0;
    while (n < width && **s >= '0' && **s <= '9') v = v * 10 + (*(*s)++ - '0'), n++;
    if (!n || v < lo || v > hi) return 0;
    *out = v;
    return 1;
}
static int x_name(const char **s, const char *const *names, int count, int *out) {
    for (int i = 0; i < count; i++) {
        size_t full = strlen(names[i]);
        if (!strncasecmp(*s, names[i], full)) { *s += full; *out = i; return 1; }
        if (!strncasecmp(*s, names[i], 3)) { *s += 3; *out = i; return 1; }
    }
    return 0;
}
static char *x_strptime(const char *s, const char *f, struct tm *t) {
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July",
                                          "August", "September", "October", "November", "December" };
    int v;
    for (; *f; f++) {
        if (isspace((unsigned char)*f)) {
            while (isspace((unsigned char)*s)) s++;
            continue;
        }
        if (*f != '%') {
            if (*s++ != *f) return NULL;
            continue;
        }
        f++;
        if (*f == 'E' || *f == 'O') f++;
        switch (*f) {
        case 'Y': if (!x_num(&s, 0, 9999, 4, &v)) return NULL; t->tm_year = v - 1900; break;
        case 'y': if (!x_num(&s, 0, 99, 2, &v)) return NULL; t->tm_year = v < 69 ? v + 100 : v; break;
        case 'm': if (!x_num(&s, 1, 12, 2, &v)) return NULL; t->tm_mon = v - 1; break;
        case 'd': case 'e':
            while (*s == ' ') s++;
            if (!x_num(&s, 1, 31, 2, &v)) return NULL;
            t->tm_mday = v;
            break;
        case 'H': if (!x_num(&s, 0, 23, 2, &v)) return NULL; t->tm_hour = v; break;
        case 'M': if (!x_num(&s, 0, 59, 2, &v)) return NULL; t->tm_min = v; break;
        case 'S': if (!x_num(&s, 0, 61, 2, &v)) return NULL; t->tm_sec = v; break;
        case 'j': if (!x_num(&s, 1, 366, 3, &v)) return NULL; t->tm_yday = v - 1; break;
        case 'a': case 'A': if (!x_name(&s, days, 7, &v)) return NULL; t->tm_wday = v; break;
        case 'b': case 'B': case 'h': if (!x_name(&s, months, 12, &v)) return NULL; t->tm_mon = v; break;
        case 'T': if (!(s = x_strptime(s, "%H:%M:%S", t))) return NULL; break;
        case 'D': if (!(s = x_strptime(s, "%m/%d/%y", t))) return NULL; break;
        case 'F': if (!(s = x_strptime(s, "%Y-%m-%d", t))) return NULL; break;
        case 'R': if (!(s = x_strptime(s, "%H:%M", t))) return NULL; break;
        case 'n': case 't': while (isspace((unsigned char)*s)) s++; break;
        case 'Z': while (isalpha((unsigned char)*s)) s++; break; // a zone name: skipped
        case 'z':
            if (*s == 'Z') { s++; break; }
            if (*s != '+' && *s != '-') return NULL;
            s++;
            for (int i = 0; i < 4 && *s; i++) {
                if (*s == ':') s++;
                if (*s < '0' || *s > '9') return NULL;
                s++;
            }
            break;
        case '%': if (*s++ != '%') return NULL; break;
        default: return NULL;
        }
    }
    return (char *)s;
}
static size_t x_strlcpy_chk(char *d, const char *s, size_t n, size_t dn) { (void)dn; return strlcpy(d, s, n); }
static size_t x_strlcat_chk(char *d, const char *s, size_t n, size_t dn) { (void)dn; return strlcat(d, s, n); }
static size_t x_strlcat(char *d, const char *s, size_t n) { return strlcat(d, s, n); }
static ssize_t x_write_chk(int fd, const void *b, size_t n, size_t bn) {
    (void)bn;
    ssize_t (*w)(int, const void *, size_t) = ours("write");
    return w ? w(fd, b, n) : -1;
}
// getrandom(buf, len, flags): random bytes, all of them (the Infinity Blade III port called it and
// got the stub's 0 - "no bytes"). Not for keys: a splitmix64 stream, seeded from the TSC and the clock.
static ssize_t x_getrandom(void *buf, size_t len, unsigned flags) {
    (void)flags;
    static uint64_t state;
    if (!state) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        state = __builtin_ia32_rdtsc() ^ ((uint64_t)t.tv_sec << 32) ^ (uint64_t)t.tv_nsec;
    }
    uint8_t *p = buf;
    for (size_t i = 0; i < len; i += 8) {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        memcpy(p + i, &z, len - i < 8 ? len - i : 8);
    }
    return (ssize_t)len;
}
static ssize_t x_pwrite_chk(int fd, const void *b, size_t n, int64_t off, size_t bn) {
    (void)bn;
    ssize_t (*w)(int, const void *, size_t, int64_t) = ours("pwrite");
    return w ? w(fd, b, n, off) : -1;
}
static size_t x_fread_chk(void *b, size_t bn, size_t sz, size_t n, void *f) {
    (void)bn;
    size_t (*r)(void *, size_t, size_t, void *) = bionic("fread");
    return r ? r(b, sz, n, f) : 0;
}
static size_t x_fwrite_chk(const void *b, size_t sz, size_t n, void *f, size_t bn) {
    (void)bn;
    size_t (*w)(const void *, size_t, size_t, void *) = bionic("fwrite");
    return w ? w(b, sz, n, f) : 0;
}
static char *x_fgets_chk(char *b, int n, void *f, size_t bn) {
    (void)bn;
    char *(*g)(char *, int, void *) = bionic("fgets");
    return g ? g(b, n, f) : NULL;
}
static ssize_t x_sendto_chk(int fd, const void *b, size_t n, size_t bn, int flags, const void *to, unsigned tl) {
    (void)bn;
    ssize_t (*s)(int, const void *, size_t, int, const void *, unsigned) = ours("sendto");
    return s ? s(fd, b, n, flags, to, tl) : -1;
}
static int x_fgetpos(void *f, int64_t *pos) {
    int64_t (*t)(void *) = bionic("ftello");
    if (!t) t = bionic("ftell");
    *pos = t ? t(f) : -1;
    return *pos < 0 ? -1 : 0;
}
static int x_fsetpos(void *f, const int64_t *pos) {
    int (*s)(void *, int64_t, int) = bionic("fseeko");
    if (!s) s = bionic("fseek");
    return s ? s(f, *pos, 0) : -1;
}
static int x_media_error(void) { return -10000; } // AMEDIA_ERROR_BASE
static const char *x_aaudio_state_text(int s) {
    static const char *const n[] = { "UNINITIALIZED", "UNKNOWN", "OPEN", "STARTING", "STARTED", "PAUSING", "PAUSED",
                                     "FLUSHING", "FLUSHED", "STOPPING", "STOPPED", "CLOSING", "CLOSED", "DISCONNECTED" };
    return s >= 0 && s < 14 ? n[s] : "UNKNOWN";
}
static int x_dirfd(void) {
    errno = EINVAL;
    return -1;
}
// getifaddrs: the console's own network interface and loopback, as Android's (bionic's struct
// ifaddrs, Linux sockaddrs: a 16-bit family, no sa_len). An empty list made Among Us' LAN game say
// InterfaceInitFail (2026-11-27). The address: the one the console sends from (a UDP socket
// "connected" to a public address - no packet sent - and its getsockname); the mask a /24, the
// broadcast address from it. Kept in static memory: freeifaddrs has nothing to free.
struct x_lsa { uint16_t family, port; uint32_t addr; uint8_t zero[8]; };
struct x_ifa {
    struct x_ifa *next;
    char *name;
    uint32_t flags, pad;
    struct x_lsa *addr, *netmask, *broad;
    void *data;
};
static int x_getifaddrs(void **list) {
    static struct x_ifa ifa[2];
    static struct x_lsa sa[5];
    static char lo_name[] = "lo", if_name[] = "wlan0";
    memset(ifa, 0, sizeof(ifa));
    memset(sa, 0, sizeof(sa));
    uint32_t ip = 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s >= 0) {
        struct sockaddr_in to, me;
        memset(&to, 0, sizeof(to));
#ifndef __linux__
        to.sin_len = sizeof(to);
#endif
        to.sin_family = AF_INET;
        to.sin_port = htons(53);
        to.sin_addr.s_addr = htonl(0x08080808); // 8.8.8.8: only to pick the route, nothing sent
        socklen_t ml = sizeof(me);
        if (connect(s, (struct sockaddr *)&to, sizeof(to)) == 0 && getsockname(s, (struct sockaddr *)&me, &ml) == 0)
            ip = me.sin_addr.s_addr;
        close(s);
    }
    // lo: 127.0.0.1/8
    sa[0].family = 2, sa[0].addr = htonl(0x7f000001);
    sa[1].family = 2, sa[1].addr = htonl(0xff000000);
    ifa[0].name = lo_name, ifa[0].flags = 0x1 | 0x8 | 0x40; // IFF_UP | IFF_LOOPBACK | IFF_RUNNING
    ifa[0].addr = &sa[0], ifa[0].netmask = &sa[1];
    if (ip) { // the LAN: its address, a /24 mask, its broadcast address
        const uint32_t mask = htonl(0xffffff00);
        sa[2].family = 2, sa[2].addr = ip;
        sa[3].family = 2, sa[3].addr = mask;
        sa[4].family = 2, sa[4].addr = (ip & mask) | ~mask;
        ifa[1].name = if_name;
        ifa[1].flags = 0x1 | 0x2 | 0x40 | 0x1000; // IFF_UP | IFF_BROADCAST | IFF_RUNNING | IFF_MULTICAST
        ifa[1].addr = &sa[2], ifa[1].netmask = &sa[3], ifa[1].broad = &sa[4];
        ifa[0].next = &ifa[1];
        char shown[INET_ADDRSTRLEN];
        static int told;
        if (!told++) droid_log("libc: getifaddrs: lo, wlan0 %s/24", inet_ntop(AF_INET, &ip, shown, sizeof(shown)));
    }
    *list = ifa;
    return 0;
}
static void x_nothing(void) {}
static char *x_inet_ntoa(uint32_t a) {
    static char buf[16];
    const uint8_t *b = (const uint8_t *)&a;
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}
static int x_inet_aton(const char *s, uint32_t *out) {
    unsigned v[4];
    char c;
    if (sscanf(s, "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &c) != 4) return 0;
    for (int i = 0; i < 4; i++)
        if (v[i] > 255) return 0;
    uint8_t b[4] = { (uint8_t)v[0], (uint8_t)v[1], (uint8_t)v[2], (uint8_t)v[3] };
    memcpy(out, b, 4);
    return 1;
}
static void *x_memmem(const void *h, size_t hn, const void *n, size_t nn) { // (not in the console's libc)
    if (!nn) return (void *)h;
    const uint8_t *p = h, *e = p + hn;
    for (; (size_t)(e - p) >= nn; p++) {
        p = memchr(p, *(const uint8_t *)n, (size_t)(e - p) - nn + 1);
        if (!p) return NULL;
        if (!memcmp(p, n, nn)) return (void *)p;
    }
    return NULL;
}
// regex: bionic's regex_t / regmatch_t are BSD's (Henry Spencer's), the same layout and flags
static int x_regcomp(void *re, const char *p, int f) { return regcomp(re, p, f); }
static int x_regexec(const void *re, const char *s, size_t n, void *m, int f) { return regexec(re, s, n, m, f); }
static void x_regfree(void *re) { regfree(re); }
static size_t x_wcstombs(char *d, const wchar_t *s, size_t n) { return wcstombs(d, s, n); }
static size_t x_wcsrtombs(char *d, const wchar_t **s, size_t n, mbstate_t *st) { return wcsrtombs(d, s, n, st); }
static int x_wcscmp(const wchar_t *a, const wchar_t *b) { return wcscmp(a, b); }
static wchar_t *x_wcscpy(wchar_t *d, const wchar_t *s) { return wcscpy(d, s); }
static int x_pthread_gettid_np(pthread_t t) {
    (void)t;
    int (*g)(void) = ours("gettid");
    return g ? g() : 1;
}
static int x_pthread_getname_np(pthread_t t, char *buf, size_t n) {
    (void)t;
    if (n) buf[0] = 0;
    return 0;
}
// bionic's pthread_cleanup_push / pop: { prev, routine, arg }; pop with execute runs the routine (ARM)
typedef struct { void *prev, *routine, *arg; } x_cleanup;
void *arm_callback(uint64_t guest);
static void x_cleanup_push(x_cleanup *c, void *routine, void *arg) {
    c->prev = NULL;
    c->routine = routine;
    c->arg = arg;
}
static void x_cleanup_pop(x_cleanup *c, int execute) {
    if (execute && c->routine) ((void (*)(void *))arm_callback((uint64_t)(uintptr_t)c->routine))(c->arg);
}
static char *x_asctime(const struct tm *t) {
    static char buf[32];
    return x_asctime_r(t, buf);
}
static const char *x_getprogname(void) { return "app_process64"; }
static int x_getpwnam_r(const char *name, void *pwd, char *buf, size_t n, void **res) {
    (void)name;
    int (*g)(unsigned, void *, char *, size_t, void **) = ours("getpwuid_r");
    return g ? g(10100, pwd, buf, n, res) : ENOENT;
}
// temporary files: through our open / mkdir (the game's paths are ours: linux_abi.c)
static void x_fill_x(char *t, size_t suffix) {
    size_t n = strlen(t);
    if (n < 6 + suffix) return;
    static const char abc[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (size_t i = n - 6 - suffix; i < n - suffix; i++) t[i] = abc[arc4random() % 36];
}
static int x_mkstemp(char *t) {
    int (*o)(const char *, int, int) = ours("open");
    if (!o) return -1;
    for (int tries = 0; tries < 20; tries++) {
        x_fill_x(t, 0);
        int fd = o(t, 02 | 0100 | 0200, 0600); // Linux O_RDWR | O_CREAT | O_EXCL
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}
static char *x_mkdtemp(char *t) {
    int (*m)(const char *, int) = ours("mkdir");
    x_fill_x(t, 0);
    return m && m(t, 0700) == 0 ? t : NULL;
}
static int x_pause(void) { // waits for a signal: here, for good
    for (;;) sleep(3600);
    return -1;
}
static int64_t x_strtoimax(const char *s, char **e, int b) { return strtoll(s, e, b); }
static int x_swscanf(const wchar_t *s, const wchar_t *f, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    return swscanf(s, f, a, b, c, d); // (up to 4 results: what the games scanned ask)
}
static int x_fesetround(int mode) { return mode == 0 ? 0 : -1; } // to nearest (the guest's FPCR: ARM)
// timed locks: the game's mutex / rwlock (bionic_shim.c), tried until the deadline
static int x_timed(const char *try_name, void *lock, const struct timespec *at) {
    int (*t)(void *) = bionic(try_name);
    if (!t) return ENOSYS;
    for (;;) {
        int r = t(lock);
        if (r != EBUSY) return r;
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        if (now.tv_sec > at->tv_sec || (now.tv_sec == at->tv_sec && now.tv_nsec >= at->tv_nsec)) return ETIMEDOUT;
        struct timespec d = { 0, 500000 };
        nanosleep(&d, NULL);
    }
}
static int x_mutex_timedlock(void *m, const struct timespec *at) { return x_timed("pthread_mutex_trylock", m, at); }
static int x_rw_timedrd(void *l, const struct timespec *at) { return x_timed("pthread_rwlock_tryrdlock", l, at); }
static int x_rw_timedwr(void *l, const struct timespec *at) { return x_timed("pthread_rwlock_trywrlock", l, at); }
static int x_rwlockattr_init(int64_t *a) {
    *a = 0;
    return 0;
}

// ---- the 2026-11-27 batch ----------------------------------------------------------------------
// stpcpy: the end of the copy. Answered 0 by the stub, Geometry Dash Lite 2.211 took "end - start"
// as a length (a huge one) and threw std::length_error from basic_string::append.
static char *x_stpcpy(char *d, const char *s) {
    size_t n = strlen(s);
    memcpy(d, s, n + 1);
    return d + n;
}
static char *x_stpncpy(char *d, const char *s, size_t n) {
    size_t len = strnlen(s, n);
    memcpy(d, s, len);
    memset(d + len, 0, n - len);
    return d + len;
}
// getentropy: up to 256 bytes, as Linux (Roblox, BoringSSL builds)
static int x_getentropy(void *buf, size_t len) {
    if (len > 256) {
        errno = EIO;
        return -1;
    }
    x_getrandom(buf, len, 0);
    return 0;
}
static int x_sched_getcpu(void) { return 0; }
static int x_sched_setscheduler(int pid, int policy, const void *param) {
    (void)pid; (void)policy; (void)param;
    return 0; // the console places threads itself (thread_place.c)
}
// posix_fallocate: the room made by growing the file (an error number back, not -1/errno)
static int x_posix_fallocate(int fd, off_t off, off_t len) {
    struct stat st;
    if (off < 0 || len <= 0) return EINVAL;
    if (fstat(fd, &st) != 0) return errno;
    if (st.st_size < off + len && ftruncate(fd, off + len) != 0) return errno;
    return 0;
}
static float x_coshf(float x) { return coshf(x); }
static int x_finitef(float x) { return __builtin_isfinite(x); }
static int x_ilogb(double x) { return ilogb(x); }
static float x_remquof(float x, float y, int *q) { return remquof(x, y, q); }
// bionic's assert: says where, then aborts as Android does
static void x_assert(const char *file, int line, const char *msg) {
    droid_log("libc: assertion \"%s\" failed: %s:%d", msg ? msg : "?", file ? file : "?", line);
    abort();
}
static void x_assert2(const char *file, int line, const char *fn, const char *msg) {
    droid_log("libc: assertion \"%s\" failed: %s:%d (%s)", msg ? msg : "?", file ? file : "?", line, fn ? fn : "?");
    abort();
}
// a pure virtual call is a bug in the game: say it instead of running on with 0
static void x_cxa_pure_virtual(void) {
    droid_log("libc++: pure virtual function called");
    abort();
}
// function-local statics (libc++abi's guards, when a game imports them instead of linking them in):
// the stub answered 0 ("done already"), so those statics were never made. One recursive lock, as
// libc++abi does without futexes; byte 0 of the guard says "made".
static pthread_mutex_t x_guard_lock;
static pthread_once_t x_guard_once = PTHREAD_ONCE_INIT;
static void x_guard_setup(void) { // recursive: a static's constructor may make another static
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&x_guard_lock, &a);
    pthread_mutexattr_destroy(&a);
}
static int x_cxa_guard_acquire(uint64_t *g) {
    if (__atomic_load_n((uint8_t *)g, __ATOMIC_ACQUIRE)) return 0;
    pthread_once(&x_guard_once, x_guard_setup);
    pthread_mutex_lock(&x_guard_lock);
    if (*(uint8_t *)g) {
        pthread_mutex_unlock(&x_guard_lock);
        return 0;
    }
    return 1; // made by the caller, then __cxa_guard_release (the lock held until then)
}
static void x_cxa_guard_release(uint64_t *g) {
    __atomic_store_n((uint8_t *)g, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&x_guard_lock);
}
static void x_cxa_guard_abort(uint64_t *g) {
    (void)g;
    pthread_mutex_unlock(&x_guard_lock);
}
// in6addr_any / in6addr_loopback: data, as bionic has them
static const uint8_t x_in6addr_any[16] = { 0 };
static const uint8_t x_in6addr_loopback[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
// the screen in dp: Hydroid says density 320 (native_activity.c), so half the pixels
extern int droid_game_w, droid_game_h;
static int32_t x_config_width_dp(void *c) { (void)c; return droid_game_w / 2; }
static int32_t x_config_height_dp(void *c) { (void)c; return droid_game_h / 2; }
static int32_t x_config_smallest_dp(void *c) {
    (void)c;
    return (droid_game_w < droid_game_h ? droid_game_w : droid_game_h) / 2;
}

#define X(name, fn) { name, (void *)(fn) }
static int x_api_level(void) { return 30; } // Android 11, as Build.VERSION.SDK_INT

static const struct { const char *name; void *fn; } table[] = {
    X("__memcpy_chk", x_memcpy_chk), X("__memset_chk", x_memset_chk), X("__strcat_chk", x_strcat_chk),
    X("__strcpy_chk", x_strcpy_chk), X("__strncpy_chk", x_strncpy_chk), X("__strncpy_chk2", x_strncpy_chk2),
    X("__strrchr_chk", x_strrchr_chk), X("__memchr_chk", x_memchr_chk), X("__vsprintf_chk", x_vsprintf_chk),
    X("__pread64_chk", x_pread_chk), X("__pread_chk", x_pread_chk), X("pread", x_pread), X("pread64", x_pread),
    X("__readlink_chk", x_readlink_chk), X("__FD_CLR_chk", x_fd_clr_chk),
    X("_exit", x_exit), X("execv", x_fail_nosys), X("execve", x_fail_nosys), X("execl", x_fail_nosys),
    X("execlp", x_fail_nosys), X("clone", x_fail_nosys), X("wait", x_wait), X("getppid", x_getppid),
    X("getgid", x_getgid), X("getegid", x_getgid), X("setgid", x_zero), X("setuid", x_zero), X("initgroups", x_zero),
    X("alarm", x_zero), X("__register_atfork", x_zero), X("__libc_current_sigrtmin", x_sigrtmin),
    X("strsignal", x_strsignal), X("sigwait", x_sigwait), X("process_vm_readv", x_process_vm_readv),
    X("process_vm_writev", x_process_vm_readv),
    X("sysinfo", x_sysinfo), X("getrlimit", x_getrlimit), X("setrlimit", x_setrlimit), X("getrlimit64", x_getrlimit),
    X("setrlimit64", x_setrlimit), X("getrusage", x_getrusage), X("times", x_times), X("msync", x_msync),
    X("mremap", x_mremap), X("__sched_cpucount", x_cpucount), X("__stack_chk_guard", &x_stack_chk_guard),
    X("_tolower_tab_", &x_tolower_ptr), X("_toupper_tab_", &x_toupper_ptr),
    X("sched_getparam", x_sched_getparam), X("sched_getscheduler", x_zero), X("sched_get_priority_max", x_zero),
    X("sched_get_priority_min", x_zero), X("pthread_getschedparam", x_pthread_getschedparam),
    X("pthread_setschedparam", x_pthread_setschedparam), X("pthread_attr_getguardsize", x_attr_getguardsize),
    X("pipe2", x_pipe2), X("epoll_create", droid_epoll_create), X("epoll_create1", droid_epoll_create1),
    X("epoll_ctl", droid_epoll_ctl), X("epoll_wait", droid_epoll_wait), X("epoll_pwait", droid_epoll_pwait),
    X("eventfd", x_eventfd),
    X("eventfd_read", x_eventfd_read), X("eventfd_write", x_eventfd_write), X("timerfd_create", x_timerfd_create),
    X("timerfd_settime", x_timerfd_settime), X("timerfd_gettime", x_timerfd_gettime),
    X("inotify_init1", x_inotify_init1), X("inotify_rm_watch", x_inotify_rm_watch),
    X("inotify_init", x_inotify_init), X("inotify_add_watch", x_inotify_add_watch),
    X("__cmsg_nxthdr", x_null), X("fdopendir", x_null),
    X("openat", x_openat), X("__openat_2", x_openat_2), X("fstatat", x_fstatat), X("fstatat64", x_fstatat),
    X("newfstatat", x_fstatat), X("unlinkat", x_unlinkat), X("mkdirat", x_mkdirat), X("renameat", x_renameat),
    X("faccessat", x_faccessat), X("fchmodat", x_fchmodat), X("readlinkat", x_readlinkat),
    X("utimensat", x_utimensat), X("pathconf", x_pathconf), X("statvfs", x_statvfs), X("statvfs64", x_statvfs),
    X("daylight", &x_daylight), X("timezone", &x_timezone), X("tzname", x_tzname), X("tzset", x_tzset),
    X("clock_nanosleep", x_clock_nanosleep), X("timegm", x_timegm), X("asctime_r", x_asctime_r),
    X("abs", x_abs), X("labs", x_labs), X("llabs", x_llabs), X("fmax", x_fmax), X("fmin", x_fmin),
    X("fmaxf", x_fmaxf), X("fminf", x_fminf), X("isascii", x_isascii), X("isgraph", x_isgraph),
    X("__isnan", x_isnan), X("__isnanf", x_isnanf), X("isnanf", x_isnanf), X("__isinf", x_isinf), X("__isinff", x_isinff),
    X("isinff", x_isinff), X("__isfinite", x_isfinite), X("__isfinitef", x_isfinitef), X("__signbit", x_signbit),
    X("__signbitf", x_signbitf), X("__fpclassifyd", x_fpclassify), X("__fpclassifyf", x_fpclassifyf), X("__fpclassify", x_fpclassify),
    X("atoll", x_atoll), X("__gnu_strerror_r", x_gnu_strerror_r), X("strndup", strndup), X("strtok", strtok),
    X("random", random), X("arc4random", arc4random), X("dirname", dirname),
    X("__android_log_buf_write", x_android_log_buf_write), X("ctime", x_ctime), X("rewinddir", rewinddir),
    X("sigismember", x_sigismember), X("pthread_attr_getschedparam", x_attr_getschedparam),
    X("pthread_attr_setschedparam", x_attr_setschedparam), X("res_search", x_res_search),
    X("setegid", x_zero), X("seteuid", x_zero), X("setgroups", x_zero), X("setregid", x_zero),
    X("setresgid", x_zero), X("setresuid", x_zero), X("setreuid", x_zero),
    X("AndroidBitmap_getInfo", x_bitmap_fail), X("AndroidBitmap_lockPixels", x_bitmap_fail),
    X("AndroidBitmap_unlockPixels", x_bitmap_fail), X("ANativeWindow_lock", x_bitmap_fail),
    X("ANativeWindow_unlockAndPost", x_bitmap_fail), X("frexp", frexp), X("sinhf", sinhf),
    X("isspace", isspace), X("isprint", isprint), X("iswalnum", iswalnum), X("iswctype", iswctype),
    X("isdigit", x_isdigit), X("iscntrl", x_iscntrl), X("ispunct", x_ispunct), X("isxdigit", x_isxdigit),
    X("islower", x_islower), X("isupper", x_isupper), X("isblank", x_isblank), X("isinf", x_isinf),
    X("settimeofday", x_settimeofday), X("posix_fadvise", x_posix_fadvise), X("posix_fadvise64", x_posix_fadvise),
    X("__get_h_errno", x_get_h_errno), X("hstrerror", x_hstrerror), X("mkfifo", x_mkfifo),
    X("android_fdsan_exchange_owner_tag", x_fdsan_exchange_owner_tag), X("android_fdsan_get_owner_tag", x_fdsan_get_owner_tag),
    X("mallopt", x_mallopt), X("mincore", x_mincore), X("logbf", logbf),
    X("asinhf", asinhf), X("acoshf", acoshf), X("atanhf", atanhf), X("log1pf", log1pf), X("rintf", rintf), X("rint", rint),
    X("uncompress", uncompress), X("readv", x_readv), X("preadv", x_preadv), X("preadv64", x_preadv),
    X("pwritev", x_pwritev), X("pwritev64", x_pwritev), X("getchar", x_getchar), X("getservbyname", x_getservbyname),
    X("splice", x_enosys_io), X("copy_file_range", x_enosys_io), X("lchown", x_zero), X("chroot", x_chroot),
    X("setpgid", x_zero), X("android_fdsan_close_with_tag", x_fdsan_close_with_tag),
    X("android_fdsan_set_error_level", x_fdsan_set_error_level), X("android_fdsan_get_error_level", x_fdsan_get_owner_tag),
    X("wctype", wctype), X("wcschr", wcschr),
    // libm
    X("tanhf", tanhf), X("hypotf", hypotf), X("nextafter", nextafter), X("nextafterf", nextafterf),
    X("acosh", acosh), X("asinh", asinh), X("atanh", atanh), X("cbrt", cbrt), X("erff", erff), X("expm1", expm1),
    X("ilogbf", ilogbf), X("lrintf", lrintf), X("lrint", lrint), X("lround", lround), X("lroundf", lroundf),
    X("llround", llround), X("llroundf", llroundf), X("llrint", llrint), X("nan", nan), X("remainderf", remainderf), X("round", round),
    X("scalbnf", scalbnf), X("trunc", trunc),
    // zlib (Unity's: its inflate is ours already, linux_abi.c)
    X("deflate", deflate), X("deflateEnd", deflateEnd), X("deflateInit2_", droid_deflateInit2_),
    X("deflateInit_", droid_deflateInit_), X("inflateInit_", droid_inflateInit_), X("deflateBound", deflateBound),
    X("zError", zError), X("crc32", crc32), X("zlibVersion", zlibVersion),
    X("strsep", strsep), X("android_get_device_api_level", x_api_level),
    // the 2026-10-26 batch
    X("sys_signame", x_sys_signame), X("getopt_long", x_getopt), X("getopt", x_getopt), X("optarg", &x_optarg),
    X("optind", &x_optind), X("opterr", &x_opterr), X("optopt", &x_optopt), X("__libc_init", x_libc_init),
    X("mallinfo", x_mallinfo), X("fputwc", x_weof), X("getwc", x_weof), X("ungetwc", x_weof), X("fgetwc", x_weof),
    X("mlock", x_zero), X("munlock", x_zero), X("arc4random_buf", x_arc4random_buf),
    X("arc4random_uniform", x_arc4random_uniform), X("freopen", x_null_enosys), X("freopen64", x_null_enosys),
    X("tmpfile", x_null_enosys), X("funopen", x_null_enosys), X("log1p", x_log1p), X("fabs", x_fabs),
    X("frexpf", x_frexpf), X("expm1f", x_expm1f), X("erf", x_erf), X("erfcf", x_erfcf), X("tgammaf", x_tgammaf),
    X("nanf", x_nanf), X("ldiv", x_ldiv), X("floorl", x_floorl), X("frexpl", x_frexpl), X("ldexpl", x_ldexpl),
    X("recvmmsg", x_fail_nosys), X("sendmmsg", x_fail_nosys), X("strptime", x_strptime),
    X("tcgetattr", x_fail_notty), X("tcsetattr", x_fail_notty), X("tcflush", x_fail_notty),
    X("__strlcpy_chk", x_strlcpy_chk), X("__strlcat_chk", x_strlcat_chk), X("strlcat", x_strlcat),
    X("__write_chk", x_write_chk), X("__pwrite64_chk", x_pwrite_chk), X("__pwrite_chk", x_pwrite_chk), X("getrandom", x_getrandom), X("__fread_chk", x_fread_chk),
    X("__fwrite_chk", x_fwrite_chk), X("__fgets_chk", x_fgets_chk), X("__sendto_chk", x_sendto_chk),
    X("fgetpos", x_fgetpos), X("fsetpos", x_fsetpos),
    /* (AChoreographer: native_activity.c) */
    X("AImage_getWidth", x_media_error), X("AImage_getHeight", x_media_error),
    X("AMotionEvent_getButtonState", x_zero), X("AKeyEvent_getFlags", x_zero),
    X("ANativeActivity_setWindowFormat", x_nothing), /* (ASensorManager_getInstanceForPackage: sensors.c) */
    X("AAudio_convertStreamStateToText", x_aaudio_state_text), X("AMediaDrm_createByUUID", x_null),
    X("AMediaDrm_getPropertyByteArray", x_media_error), X("AMediaDrm_release", x_nothing),
    X("dirfd", x_dirfd), X("fchown", x_zero), X("chown", x_zero), X("fallocate", x_fail_notsup),
    X("getifaddrs", x_getifaddrs), X("freeifaddrs", x_nothing), X("getgrnam", x_null), X("getgrgid", x_null),
    X("inet_ntoa", x_inet_ntoa), X("inet_aton", x_inet_aton), X("memmem", x_memmem), X("nftw", x_fail_nosys),
    X("regcomp", x_regcomp), X("regexec", x_regexec), X("regfree", x_regfree),
    X("timer_create", x_fail_nosys), X("timer_settime", x_fail_nosys), X("timer_delete", x_fail_nosys),
    X("setitimer", x_fail_nosys), X("wcstombs", x_wcstombs), X("wcsrtombs", x_wcsrtombs), X("wcscmp", x_wcscmp),
    X("wcscpy", x_wcscpy), X("swscanf", x_swscanf), X("pthread_gettid_np", x_pthread_gettid_np),
    X("pthread_getname_np", x_pthread_getname_np), X("__pthread_cleanup_push", x_cleanup_push),
    X("__pthread_cleanup_pop", x_cleanup_pop), X("__system_property_foreach", x_zero),
    X("__system_property_read_callback", x_nothing), X("asctime", x_asctime), X("getprogname", x_getprogname),
    X("getpwnam_r", x_getpwnam_r), X("mkstemp", x_mkstemp), X("mkdtemp", x_mkdtemp), X("nice", x_zero),
    X("pause", x_pause), X("vfork", x_fail_nosys), X("execvpe", x_fail_nosys), X("system", x_fail_nosys),
    X("vsyslog", x_nothing), X("strtoimax", x_strtoimax), X("fesetround", x_fesetround),
    X("getxattr", x_fail_notsup), X("setxattr", x_fail_notsup), X("listxattr", x_fail_notsup),
    X("removexattr", x_fail_notsup), X("fgetxattr", x_fail_notsup), X("fsetxattr", x_fail_notsup),
    X("flistxattr", x_fail_notsup), X("fremovexattr", x_fail_notsup),
    X("pthread_mutex_timedlock", x_mutex_timedlock), X("pthread_rwlock_timedrdlock", x_rw_timedrd),
    X("pthread_rwlock_timedwrlock", x_rw_timedwr), X("pthread_rwlockattr_init", x_rwlockattr_init),
    X("pthread_rwlockattr_setpshared", x_zero), X("pthread_rwlockattr_destroy", x_zero),
    X("isnan", x_isnan), X("putwc", x_weof), X("wcsftime", x_zero), // (Mortar: Fruit Ninja 2.x)
    // the 2026-11-27 batch
    X("stpcpy", x_stpcpy), X("stpncpy", x_stpncpy), X("getentropy", x_getentropy),
    X("sched_getcpu", x_sched_getcpu), X("sched_setscheduler", x_sched_setscheduler),
    X("posix_fallocate", x_posix_fallocate), X("posix_fallocate64", x_posix_fallocate), X("_Exit", x_exit),
    X("coshf", x_coshf), X("finitef", x_finitef), X("ilogb", x_ilogb), X("remquof", x_remquof),
    X("roundl", x_roundl), X("powl", x_powl), X("fmal", x_fmal), X("llroundl", x_llroundl),
    X("__assert", x_assert), X("__assert2", x_assert2), X("__cxa_pure_virtual", x_cxa_pure_virtual),
    X("__cxa_guard_acquire", x_cxa_guard_acquire), X("__cxa_guard_release", x_cxa_guard_release),
    X("__cxa_guard_abort", x_cxa_guard_abort),
    X("in6addr_any", x_in6addr_any), X("in6addr_loopback", x_in6addr_loopback),
    X("__google_potentially_blocking_region_begin", x_nothing),
    X("__google_potentially_blocking_region_end", x_nothing),
    X("AConfiguration_getScreenWidthDp", x_config_width_dp),
    X("AConfiguration_getScreenHeightDp", x_config_height_dp),
    X("AConfiguration_getSmallestScreenWidthDp", x_config_smallest_dp),
    // Plants vs. Zombies FREE (EA): stdio's wide calls (nothing printed). (Its gzopen & co stay
    // stubs: the console's zlib was built with Linux's lseek64 / __errno_location in its gz files.)
    X("wprintf", x_zero), X("fwide", x_zero), X("tmpnam", x_null_enosys),
};

// names that are another call of ours (the 64-bit file calls are the same on arm64)
static const char *const aliases[][2] = {
    { "fstat64", "fstat" }, { "lstat64", "lstat" }, { "stat64", "stat" }, { "sendfile64", "sendfile" },
    { "sigsetjmp", "setjmp" }, { "siglongjmp", "longjmp" }, { "fseeko64", "fseeko" }, { "ftello64", "ftello" },
    { "fopen64", "fopen" }, { "mmap64", "mmap" }, { "ftruncate64", "ftruncate" }, { "open64", "open" },
    // BoringSSL's memory hooks (weak: when found it takes every block from them; a stub answering
    // 0 left its TLS with no memory - Genshin Impact: "Failed to connect to the server", 4204)
    { "OPENSSL_memory_alloc", "malloc" }, { "OPENSSL_memory_free", "free" },
    { "OPENSSL_memory_get_size", "malloc_usable_size" },
};
static char *x_env_list[] = { "PATH=/system/bin", "ANDROID_ROOT=/system", NULL };
static char **x_environ = x_env_list;

void *libc_extra_resolve(const char *name) {
    void *droid_resolve(const char *name);
    static int off = -1; // DROID_NO_EXTRA=1: none of these (the old stubs), to compare
    if (off < 0) off = getenv("DROID_NO_EXTRA") != NULL;
    if (off) return NULL;
    const char *only = getenv("DROID_EXTRA_SKIP"); // one name (or a comma list) left out, to find which
    if (only && strstr(only, name)) return NULL;
    if (!strcmp(name, "environ")) return &x_environ;
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0) return table[i].fn;
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++)
        if (!strcmp(aliases[i][0], name)) {
            void *p = linux_abi_resolve(aliases[i][1]);
            return p ? p : droid_resolve(aliases[i][1]);
        }
    return NULL;
}
