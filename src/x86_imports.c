// x86_imports.c: what an x86-64 Android library (Roblox's lib/x86_64/libroblox.so, run natively:
// the console's CPU is x86-64) imports from Android's libc and NDK - X86Probe's resolver.
//
// The ARM libraries get theirs from arm_imports.c, whose functions take ARM things (guest code
// addresses for callbacks, ARM va_lists). An x86-64 library calls us natively: its callbacks are
// our own kind of function pointers, its va_lists are the host's. So here:
//   1. the few calls whose Android x86-64 layout differs from arm64's (what linux_abi.c serves):
//      struct stat, struct epoll_event (packed on x86-64), syscall() numbers; callbacks taken
//      natively (pthread_create, qsort, atexit...); setjmp / longjmp as bionic's x86-64 jmp_buf;
//      signal handlers (not delivered: the ARM side's machinery is for ARM code) answered "done";
//   2. android_shim.c's tables (droid_resolve: bionic's FILE / mutex layouts, EGL, GLES, audio...);
//   3. linux_abi.c's (paths, mmap, sockets, the rest of libc), minus those in 1.
// And the library's own system calls (mov $n, %eax; syscall: gettid and getpid in Roblox) are
// turned into calls here at load time (x86_fixup), before its constructors run.
#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>
#include <signal.h>
#include <ucontext.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "soloader.h"

void droid_log(const char *fmt, ...);
void *droid_resolve(const char *name);     // android_shim.c
void *linux_abi_resolve(const char *name); // linux_abi.c
long droid_arm64_syscall(long n, long a, long b, long c, long d, long e, long f); // arm_imports.c
int droid_linux_errno(int e);                                                  // bionic_shim.c: the console's errno as Linux's

// ---- struct stat: linux_abi.c's answer (arm64's layout) into x86-64's -------------------------
// arm64 (generic): dev 0, ino 8, mode u32 16, nlink u32 20, uid 24, gid 28, rdev 32, size 48,
// blksize i32 56, blocks 64, atime 72/80, mtime 88/96, ctime 104/112 (128 bytes)
// x86-64: dev 0, ino 8, nlink u64 16, mode u32 24, uid 28, gid 32, rdev 40, size 48, blksize i64 56,
// blocks 64, times 72-119 as arm64's (144 bytes)
static void stat_to_x86(const uint8_t *a, uint8_t *x) {
    uint32_t mode, nlink, uid, gid;
    int32_t blksize;
    memcpy(&mode, a + 16, 4), memcpy(&nlink, a + 20, 4), memcpy(&uid, a + 24, 4), memcpy(&gid, a + 28, 4);
    memcpy(&blksize, a + 56, 4);
    memset(x, 0, 144);
    memcpy(x, a, 16); // dev, ino
    const uint64_t nl = nlink, bs = (uint64_t)(int64_t)blksize;
    memcpy(x + 16, &nl, 8);
    memcpy(x + 24, &mode, 4), memcpy(x + 28, &uid, 4), memcpy(x + 32, &gid, 4);
    memcpy(x + 40, a + 32, 8); // rdev
    memcpy(x + 48, a + 48, 8); // size
    memcpy(x + 56, &bs, 8);
    memcpy(x + 64, a + 64, 56); // blocks, the three times
}
typedef int (*stat_fn)(const char *, void *);
typedef int (*fstat_fn)(int, void *);
typedef int (*fstatat_fn)(int, const char *, void *, int);
static int x_stat_by(const char *which, const char *path, void *out) {
    stat_fn f = (stat_fn)linux_abi_resolve(which);
    uint8_t a[160];
    if (!f) {
        errno = ENOSYS;
        return -1;
    }
    const int r = f(path, a);
    if (r == 0) stat_to_x86(a, out);
    return r;
}
static int x_stat(const char *path, void *out) { return x_stat_by("stat", path, out); }
static int x_lstat(const char *path, void *out) { return x_stat_by("lstat", path, out); }
static int x_fstat(int fd, void *out) {
    fstat_fn f = (fstat_fn)linux_abi_resolve("fstat");
    uint8_t a[160];
    if (!f) {
        errno = ENOSYS;
        return -1;
    }
    const int r = f(fd, a);
    if (r == 0) stat_to_x86(a, out);
    return r;
}
static int x_fstatat(int dirfd, const char *path, void *out, int flags) {
    fstatat_fn f = (fstatat_fn)linux_abi_resolve("fstatat");
    uint8_t a[160];
    if (!f) {
        errno = ENOSYS;
        return -1;
    }
    const int r = f(dirfd, path, a, flags);
    if (r == 0) stat_to_x86(a, out);
    return r;
}

// ---- epoll: x86-64's struct epoll_event is packed (12 bytes), arm64's 16 ----------------------
typedef struct {
    uint32_t events;
    uint32_t pad;
    uint64_t data;
} a_epoll_event;
int droid_epoll_ctl(int epfd, int op, int fd, const void *ev);
int droid_epoll_wait(int epfd, void *out, int max, int timeout_ms);
static int x_epoll_ctl(int epfd, int op, int fd, const uint8_t *ev) {
    a_epoll_event a = { 0, 0, 0 };
    if (ev) memcpy(&a.events, ev, 4), memcpy(&a.data, ev + 4, 8);
    return droid_epoll_ctl(epfd, op, fd, ev ? &a : NULL);
}
static int x_epoll_wait(int epfd, uint8_t *out, int max, int timeout_ms) {
    if (max <= 0 || !out) {
        errno = EINVAL;
        return -1;
    }
    a_epoll_event a[64];
    const int n = droid_epoll_wait(epfd, a, max < 64 ? max : 64, timeout_ms);
    for (int i = 0; i < n; i++) memcpy(out + 12 * i, &a[i].events, 4), memcpy(out + 12 * i + 4, &a[i].data, 8);
    return n;
}
static int x_epoll_pwait(int epfd, uint8_t *out, int max, int timeout_ms, const void *sigmask) {
    (void)sigmask;
    return x_epoll_wait(epfd, out, max, timeout_ms);
}

// ---- syscall(): x86-64's numbers to arm64's (arm_imports.c answers by those) -----------------
static const struct { short x86, arm; } sys_map[] = {
    { 0, 63 },    { 1, 64 },    { 3, 57 },    { 8, 62 },    { 9, 222 },   { 10, 226 },  { 11, 215 },  { 16, 29 },
    { 17, 67 },   { 18, 68 },   { 19, 65 },   { 20, 66 },   { 24, 124 },  { 25, 216 },  { 26, 227 },  { 28, 233 },
    { 35, 101 },  { 39, 172 },  { 63, 160 },  { 72, 25 },   { 77, 46 },   { 79, 17 },   { 96, 169 },  { 102, 174 },
    { 104, 176 }, { 107, 175 }, { 108, 177 }, { 110, 173 }, { 157, 167 }, { 186, 178 }, { 200, 130 }, { 202, 98 },
    { 203, 122 }, { 204, 123 }, { 217, 61 },  { 228, 113 }, { 229, 114 }, { 230, 115 }, { 234, 131 }, { 257, 56 },
    { 262, 79 },  { 267, 78 },  { 283, 85 },  { 286, 86 },  { 287, 87 },  { 309, 168 }, { 318, 278 }, { 324, 283 }, { 60, 93 }, { 231, 94 }, { 62, 129 },
    { 137, 43 },  { 138, 44 }, // statfs / fstatfs (struct statfs: the same layout on x86-64 and arm64)
};
static long x_syscall(long n, long a, long b, long c, long d, long e, long f) {
    if (n == 13 || n == 14) return 0; // rt_sigaction / rt_sigprocmask: see x_sigaction
    for (size_t i = 0; i < sizeof sys_map / sizeof sys_map[0]; i++)
        if (sys_map[i].x86 == n) return droid_arm64_syscall(sys_map[i].arm, a, b, c, d, e, f);
    static unsigned char said[512];
    if (n >= 0 && n < 512 && !said[n]++) droid_log("x86: syscall(%ld) not mapped (ENOSYS)", n);
    errno = ENOSYS;
    return -1;
}
// the library's own "syscall" instructions (x86_fixup): gettid, getpid
static long x_raw_gettid(void) { return (long)((uintptr_t)pthread_self() & 0x7fffffff); }
static long x_raw_getpid(void) { return (long)getpid(); }

// ---- callbacks taken natively -------------------------------------------------------------------
static int x_sigaction(int sig, const void *act, void *old) {
    static int told;
    if (told++ < 20) droid_log("x86: sigaction(%d): not delivered to x86-64 code yet (answered done)", sig);
    if (old) memset(old, 0, 32);
    (void)act;
    return 0;
}
static void *x_signal(int sig, void *handler) {
    (void)sig, (void)handler;
    return NULL; // SIG_DFL
}
static so_module *x86_mod; // the x86-64 library being loaded / run (X86Probe)

// ---- the library's other system calls: each "syscall" a trap, served here -------------------------
// Besides the gettid / getpid above, libroblox x86_64 has raw syscall instructions of its own:
// futex (wait / wake), and an obfuscated check whose numbers are computed (openat, read, close...).
// Left unpatched, they go straight to the PS5 FreeBSD kernel where Linux's numbers are different
// calls (202 futex = __sysctl, 0 read = indirect syscall -> read(1) = exit(1), causing a silent
// exit ~60 s in). Find them dynamically across Roblox builds: each of these sites sets Linux
// x86-64 syscall args 4, 5, 6 (r10, r8, r9) with three 3-byte instructions (xor r8d/r9d/r10d or
// mov r64, r8/r9/r10 in any order) immediately before `syscall` (0f 05). Replacing 0f 05 with
// ud2 (0f 0b) traps into SIGILL, which serves rax/rdi..r9 via arm_linux_syscall and resumes at rip+2.
static int x86_is_sysarg_setup(const uint8_t *ins) {
    // 45 31 c0/c9/d2: xor r8d/r9d/r10d, r8d/r9d/r10d
    if (ins[0] == 0x45 && ins[1] == 0x31) {
        if (ins[2] == 0xc0) return 1; // r8
        if (ins[2] == 0xc9) return 2; // r9
        if (ins[2] == 0xd2) return 4; // r10
    }
    // (49|4d) 89 (c0..ff): mov r64, r8/r9/r10 (low 3 bits of modrm select dst: 0=r8, 1=r9, 2=r10)
    if ((ins[0] == 0x49 || ins[0] == 0x4d) && ins[1] == 0x89 && (ins[2] & 0xc0) == 0xc0) {
        const uint8_t dst = ins[2] & 0x07;
        if (dst == 0) return 1; // r8
        if (dst == 1) return 2; // r9
        if (dst == 2) return 4; // r10
    }
    return 0;
}
#define X86_TRAPS 64
static uint64_t x86_traps[X86_TRAPS];
static int x86_trap_n;
static struct sigaction x86_ill_prev;
long arm_linux_syscall(long n, const uint64_t *a); // arm_imports.c: a raw call by arm64's number, -errno
static long x86_raw_syscall(long n, const uint64_t *a) {
    if (n == 13 || n == 14) return 0; // rt_sigaction / rt_sigprocmask: as x_sigaction
    for (size_t i = 0; i < sizeof sys_map / sizeof sys_map[0]; i++)
        if (sys_map[i].x86 == n) return arm_linux_syscall(sys_map[i].arm, a);
    return -38; // ENOSYS
}
static void x86_ill_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
#ifdef __linux__ // (RAX 13, RDI 8, RSI 9, RDX 12, R10 2, R8 0, R9 1, RIP 16)
    greg_t *g = uc->uc_mcontext.gregs;
    uint64_t rip = (uint64_t)g[16];
#else
    uint64_t rip = (uint64_t)uc->uc_mcontext.mc_rip;
#endif
    int mine = 0;
    for (int i = 0; i < x86_trap_n && !mine; i++) mine = x86_traps[i] == rip;
    if (!mine) { // someone else's: the handler before ours (the crash report)
        if (x86_ill_prev.sa_flags & SA_SIGINFO) {
            if (x86_ill_prev.sa_sigaction) x86_ill_prev.sa_sigaction(sig, si, ctx);
        } else if (x86_ill_prev.sa_handler != SIG_DFL && x86_ill_prev.sa_handler != SIG_IGN) {
            x86_ill_prev.sa_handler(sig);
        } else {
            signal(SIGILL, SIG_DFL);
        }
        return;
    }
#ifdef __linux__
    const long n = (long)g[13];
    const uint64_t a[6] = { (uint64_t)g[8], (uint64_t)g[9], (uint64_t)g[12], (uint64_t)g[2], (uint64_t)g[0], (uint64_t)g[1] };
#else
    const long n = (long)uc->uc_mcontext.mc_rax;
    const uint64_t a[6] = { (uint64_t)uc->uc_mcontext.mc_rdi, (uint64_t)uc->uc_mcontext.mc_rsi, (uint64_t)uc->uc_mcontext.mc_rdx,
                            (uint64_t)uc->uc_mcontext.mc_r10, (uint64_t)uc->uc_mcontext.mc_r8, (uint64_t)uc->uc_mcontext.mc_r9 };
#endif
    const long r = x86_raw_syscall(n, a);
    static int told;
    if (told < 64 && n != 202) { // (futex: many)
        told++;
        droid_log("x86: raw syscall %ld at libroblox+%#llx (%#llx, %#llx, %#llx) -> %ld", n,
                  (unsigned long long)(rip - (x86_mod ? x86_mod->bias : 0)), (unsigned long long)a[0],
                  (unsigned long long)a[1], (unsigned long long)a[2], r);
    }
#ifdef __linux__
    g[13] = (greg_t)r;
    g[16] = (greg_t)(rip + 2);
#else
    uc->uc_mcontext.mc_rax = r;
    uc->uc_mcontext.mc_rip = rip + 2;
#endif
}
// one "syscall" at p as a trap of ours (its bytes checked); 1 done
static int x86_trap_syscall(uint8_t *p) {
    if (p[0] != 0x0f || p[1] != 0x05 || x86_trap_n >= X86_TRAPS) return 0;
    if (!x86_trap_n) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = x86_ill_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGILL, &sa, &x86_ill_prev);
    }
    x86_traps[x86_trap_n++] = (uint64_t)(uintptr_t)p;
    p[1] = 0x0b; // ud2
    return 1;
}

static uint64_t x_caller_off(void *ret) {
    const uint64_t r = (uint64_t)(uintptr_t)ret;
    return x86_mod && x86_mod->base ? r - x86_mod->bias : r;
}
// Thread keys: our own, as the ARM side's (arm_imports.c GUEST_KEYS). The console's own
// pthread_setspecific read 0x70 in every thread the library made (stage 6's fourth run: all 8 RBX
// Workers, at their first setspecific); its values live in Hydroid's TLS here, destructors run when
// the thread's start function returns or it calls pthread_exit.
#define X86_KEYS 256
static void (*xk_dtor[X86_KEYS])(void *);
static unsigned char xk_used[X86_KEYS];
static pthread_mutex_t xk_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread void *xk_val[X86_KEYS];
static int x_pthread_key_create(int *k, void (*dtor)(void *)) {
    pthread_mutex_lock(&xk_lock);
    for (int i = 0; i < X86_KEYS; i++)
        if (!xk_used[i]) {
            xk_used[i] = 1;
            xk_dtor[i] = dtor;
            pthread_mutex_unlock(&xk_lock);
            *k = i;
            return 0;
        }
    pthread_mutex_unlock(&xk_lock);
    droid_log("x86: pthread_key_create: all %d keys in use", X86_KEYS);
    return 11; // EAGAIN (Linux)
}
static int x_pthread_key_delete(int k) {
    if (k < 0 || k >= X86_KEYS) return 22; // EINVAL
    pthread_mutex_lock(&xk_lock);
    xk_used[k] = 0;
    xk_dtor[k] = NULL;
    pthread_mutex_unlock(&xk_lock);
    return 0;
}
static void *x_pthread_getspecific(int k) { return k >= 0 && k < X86_KEYS ? xk_val[k] : NULL; }
static int x_pthread_setspecific(int k, const void *v) {
    if (k < 0 || k >= X86_KEYS) return 22;
    xk_val[k] = (void *)v;
    return 0;
}
static void xk_thread_end(void) { // POSIX: values set again by a destructor get up to 4 rounds
    for (int round = 0; round < 4; round++) {
        int any = 0;
        for (int i = 0; i < X86_KEYS; i++) {
            void *v = xk_val[i];
            void (*d)(void *) = xk_dtor[i];
            if (!v || !d || !xk_used[i]) continue;
            xk_val[i] = NULL;
            d(v);
            any = 1;
        }
        if (!any) break;
    }
}
typedef struct { void *(*start)(void *); void *arg; } x_thread_start;
static uint32_t this_thread_tag(void);
static void x86_thread_note(void);
// A private signal stack for EVERY thread that runs the library's code (those made here, and the
// host's own that call into it: JNI, the looper, GameActivity). The handler serves lazy memory's
// first touch (SIGSEGV) and raw syscall traps (SIGILL, including futex waits where 30+ threads
// sleep concurrently inside x86_ill_handler).
// CRITICAL on FreeBSD/PS5: pthread_create() inherits the parent's sigaltstack (crash_setup's
// single global static alt[1 MB]). Checking !(cur.ss_flags & SS_DISABLE) fooled every worker
// thread into sharing that ONE stack simultaneously, corrupting sleeping sigframes/ucontext_t
// (causing random SIGBUS in mi_free or silent death in sigreturn). Only the single first thread
// may claim an existing pre-installed stack; every other thread MUST get its own private mapping.
#define X86_ALT (256u << 10)
static __thread void *x86_alt;
static int x86_alt_main_claimed;
void x86_altstack_here(void) {
    if (x86_alt) return;
    stack_t cur;
    if (sigaltstack(NULL, &cur) == 0 && !(cur.ss_flags & SS_DISABLE) && cur.ss_size >= X86_ALT &&
        !__atomic_exchange_n(&x86_alt_main_claimed, 1, __ATOMIC_ACQ_REL)) {
        x86_alt = (void *)1; // (the single main thread's: crash_setup)
        return;
    }
    void *m = mmap(NULL, X86_ALT, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) {
        static int fail_told;
        if (fail_told++ < 8) droid_log("x86: private signal stack mmap(%u KB) failed", X86_ALT >> 10);
        return;
    }
    stack_t ss = { .ss_sp = m, .ss_size = X86_ALT, .ss_flags = 0 };
    if (sigaltstack(&ss, NULL) != 0) {
        munmap(m, X86_ALT);
        return;
    }
    x86_alt = m;
}
static void x86_altstack_drop(void) {
    if (!x86_alt || x86_alt == (void *)1) return;
    stack_t off = { .ss_sp = NULL, .ss_size = 0, .ss_flags = SS_DISABLE };
    sigaltstack(&off, NULL);
    munmap(x86_alt, X86_ALT);
    x86_alt = NULL;
}
static void x86_thread_forget(void); // (below: an ended thread out of the dump / X86Prof list)
static void *x_thread_entry(void *p) {
    x_thread_start s = *(x_thread_start *)p;
    free(p);
    x86_altstack_here();
    x86_thread_note();
    static int told;
    if (told++ < 16) {
        uint64_t fs0 = 0;
#if defined(__x86_64__)
        __asm__ volatile("mov %%fs:0, %0" : "=r"(fs0));
#endif
        droid_log("x86: thread in: pthread %p, fs:0 %#llx, its keys at %p", (void *)pthread_self(),
                  (unsigned long long)fs0, (void *)xk_val);
    }
    void *r = s.start(s.arg);
    x86_thread_forget();
    xk_thread_end();
    x86_altstack_drop();
    return r;
}
static so_module *x86_mod; // the x86-64 library being loaded / run (X86Probe)
static int x_pthread_create(pthread_t *t, const void *attr, void *(*start)(void *), void *arg) {
    // (linux_abi.c's pthread_attr_* keep the host's attribute at the start of the game's own)
    x_thread_start *s = malloc(sizeof *s);
    if (!s) return 11;
    s->start = start, s->arg = arg;
    // A host attribute of our own, as arm_pthread_create's: the game's (bionic's object, its own
    // stack set through linux_abi) only says detached or not and its stack size. Stage 6's fifth run,
    // threads made straight with the game's attribute: 5 of them crashed at once in the allocator
    // with garbage pointers and the ring read every one of them as thread 0 (fs:0 empty).
    pthread_attr_t a;
    pthread_attr_init(&a);
    int detach = PTHREAD_CREATE_JOINABLE;
    size_t want = 0;
    if (attr) {
        pthread_attr_getdetachstate((const pthread_attr_t *)attr, &detach);
        pthread_attr_getstacksize((const pthread_attr_t *)attr, &want);
    }
    pthread_attr_setdetachstate(&a, detach);
    // 2 MB at least (the asked size if more). 8 MB each ran out around the 65th thread (stage 22: the
    // console's EAGAIN, 35, read by the library as Linux's 35, EDEADLK - boost::thread_resource_error
    // "Resource deadlock avoided" and the end); refused, once more at 1 MB / the asked size.
    size_t stack = want > (2u << 20) ? (want + 0xFFFF) & ~(size_t)0xFFFF : 2u << 20;
    pthread_attr_setstacksize(&a, stack);
    int r = pthread_create(t, &a, x_thread_entry, s);
    if (r) {
        const size_t again = want > (1u << 20) ? (want + 0xFFFF) & ~(size_t)0xFFFF : 1u << 20;
        if (again < stack) {
            stack = again;
            pthread_attr_setstacksize(&a, stack);
            r = pthread_create(t, &a, x_thread_entry, s);
        }
    }
    pthread_attr_destroy(&a);
    if (r) free(s);
    static int told, made;
    if (!r) made++;
    if (told++ < 64 || r)
        droid_log("x86: thread %d: start libroblox+%#llx, arg %p, %s, stack %zu KB (asked %zu KB) -> %d (%d made)", told,
                  (unsigned long long)((uint64_t)(uintptr_t)start - (x86_mod ? x86_mod->bias : 0)), arg,
                  detach == PTHREAD_CREATE_DETACHED ? "detached" : "joinable", stack >> 10, want >> 10, r, made);
    return r ? droid_linux_errno(r) : 0; // (Linux's number: the console's 35 is EAGAIN, Linux's EDEADLK)
}
// the thread calls the console answers with its own error numbers: Linux's back
static int x_pthread_join(pthread_t t, void **ret) { const int r = pthread_join(t, ret); return r ? droid_linux_errno(r) : 0; }
static int x_pthread_detach(pthread_t t) { const int r = pthread_detach(t); return r ? droid_linux_errno(r) : 0; }
static void x_pthread_exit(void *v) {
    x86_thread_forget();
    xk_thread_end();
    pthread_exit(v);
}
// The process's end and signals, natively and named in the log: linux_abi's raise / pthread_kill are
// the ARM side's signal emulation (arm_sig_kill), and Roblox's own handlers here are x86 ones that
// sigaction only noted (x_sigaction). Stages 12-14 ended with no CRASH and no last word: whatever ends
// the game now says so first, with its caller (libroblox+offset), the log written out.
void droid_log_flush(void); // app_main.c
static uint64_t x_caller_off(void *ret);
#define X_CALLER() ((unsigned long long)x_caller_off(__builtin_return_address(0)))
static void x_abort(void) {
    droid_log("x86: abort() from libroblox+%#llx", X_CALLER());
    droid_log_flush();
    abort();
}
static void x_exit_named(int code) {
    droid_log("x86: exit(%d) from libroblox+%#llx", code, X_CALLER());
    droid_log_flush();
    exit(code);
}
static void x_exit_now(int code) {
    droid_log("x86: _exit(%d) from libroblox+%#llx", code, X_CALLER());
    droid_log_flush();
    _exit(code);
}
static int x_raise(int sig) {
    droid_log("x86: raise(%d) from libroblox+%#llx%s", sig, X_CALLER(), sig == 6 || sig == 9 ? ": the game ends itself" : " (not delivered)");
    if (sig == 6 || sig == 9) {
        droid_log_flush();
        abort();
    }
    return 0;
}
static int x_pthread_kill(pthread_t t, int sig) {
    (void)t;
    static int told;
    if (sig && told++ < 20) droid_log("x86: pthread_kill(sig %d) from libroblox+%#llx: not delivered", sig, X_CALLER());
    return 0;
}
static int x_kill(int pid, int sig) {
    droid_log("x86: kill(%d, %d) from libroblox+%#llx", pid, sig, X_CALLER());
    if (pid == getpid() || pid == 0) return x_raise(sig);
    errno = ESRCH;
    return -1;
}
static pthread_t x_pthread_self(void) { return pthread_self(); }
static void x_qsort(void *b, size_t n, size_t s, int (*c)(const void *, const void *)) { qsort(b, n, s, c); }
static void *x_bsearch(const void *k, const void *b, size_t n, size_t s, int (*c)(const void *, const void *)) {
    return bsearch(k, b, n, s, c);
}
static int x_atexit(void (*f)(void)) { return atexit(f); }
static int x_vsnprintf(char *b, size_t n, const char *f, va_list ap) { return vsnprintf(b, n, f, ap); }
static int x_vsprintf(char *b, const char *f, va_list ap) { return vsprintf(b, f, ap); }
static int x_vasprintf(char **b, const char *f, va_list ap) { return vasprintf(b, f, ap); }
static int x_vsscanf(const char *s, const char *f, va_list ap) { return vsscanf(s, f, ap); }
// the fortified ones (bionic's __vsnprintf_chk / __vsprintf_chk): linux_abi.c's and libc_extra.c's read
// an AArch64 va_list - Roblox's first one crashed stage 6 (eboot+0x2b96a, right after NativeSettingsInterface)
static int x_vsnprintf_chk(char *b, size_t n, int flag, size_t slen, const char *f, va_list ap) {
    (void)flag, (void)slen;
    return vsnprintf(b, n, f, ap);
}
static int x_vsprintf_chk(char *b, int flag, size_t slen, const char *f, va_list ap) {
    (void)flag;
    return vsnprintf(b, slen ? slen : (size_t)-1 >> 1, f, ap);
}
static int x_snprintf_chk(char *b, size_t n, int flag, size_t slen, const char *f, ...) {
    (void)flag, (void)slen;
    va_list ap;
    va_start(ap, f);
    const int r = vsnprintf(b, n, f, ap);
    va_end(ap);
    return r;
}
static int x_sprintf_chk(char *b, int flag, size_t slen, const char *f, ...) {
    (void)flag;
    va_list ap;
    va_start(ap, f);
    const int r = vsnprintf(b, slen ? slen : (size_t)-1 >> 1, f, ap);
    va_end(ap);
    return r;
}
// printf / vprintf: into the log (the console has no stdout to read)
static int x_vprintf(const char *f, va_list ap) {
    char t[1024];
    const int r = vsnprintf(t, sizeof t, f, ap);
    droid_log("[x86 printf] %s", t);
    return r;
}
static int x_printf(const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = x_vprintf(f, ap);
    va_end(ap);
    return r;
}
static int x_sscanf(const char *s, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = vsscanf(s, f, ap);
    va_end(ap);
    return r;
}
static int x_snprintf(char *b, size_t n, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = vsnprintf(b, n, f, ap);
    va_end(ap);
    return r;
}
static int x_sprintf(char *b, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    const int r = vsprintf(b, f, ap);
    va_end(ap);
    return r;
}

// ---- setjmp / longjmp: bionic x86-64's jmp_buf (11 longs + mask: room for the 8 kept here) ------
// rbx, rbp, r12-r15, rsp (after the return), the return address. sigsetjmp's mask is not kept.
int x86_setjmp(void *env);
void x86_longjmp(void *env, int v);
__asm__(".text\n"
        ".globl x86_setjmp\n"
        "x86_setjmp:\n"
        "  movq %rbx, 0(%rdi)\n"
        "  movq %rbp, 8(%rdi)\n"
        "  movq %r12, 16(%rdi)\n"
        "  movq %r13, 24(%rdi)\n"
        "  movq %r14, 32(%rdi)\n"
        "  movq %r15, 40(%rdi)\n"
        "  leaq 8(%rsp), %rdx\n"
        "  movq %rdx, 48(%rdi)\n"
        "  movq (%rsp), %rdx\n"
        "  movq %rdx, 56(%rdi)\n"
        "  xorl %eax, %eax\n"
        "  ret\n"
        ".globl x86_longjmp\n"
        "x86_longjmp:\n"
        "  movl %esi, %eax\n"
        "  testl %eax, %eax\n"
        "  jnz 1f\n"
        "  incl %eax\n"
        "1:\n"
        "  movq 0(%rdi), %rbx\n"
        "  movq 8(%rdi), %rbp\n"
        "  movq 16(%rdi), %r12\n"
        "  movq 24(%rdi), %r13\n"
        "  movq 32(%rdi), %r14\n"
        "  movq 40(%rdi), %r15\n"
        "  movq 48(%rdi), %rsp\n"
        "  jmpq *56(%rdi)\n");

// getauxval: no auxiliary vector here; what libraries ask of it (the page size, no ARM-only
// hardware bits, AT_RANDOM's 16 bytes). Without it Roblox read /proc/self/auxv (an ARM one).
static unsigned long x_getauxval(unsigned long type) {
    static uint8_t rnd[16];
    static int rnd_set;
    switch (type) {
    case 6: return 4096;  // AT_PAGESZ
    case 17: return 100;  // AT_CLKTCK
    case 25:              // AT_RANDOM
        if (!rnd_set) arc4random_buf(rnd, sizeof rnd), rnd_set = 1;
        return (unsigned long)(uintptr_t)rnd;
    case 16: case 26: return 0; // AT_HWCAP / AT_HWCAP2: (ARM bits) none
    }
    errno = ENOENT;
    return 0;
}
int droid_system_property_get(const char *name, char *value); // arm_imports.c: the phone's properties
static int x_system_property_get(const char *name, char *value) { return droid_system_property_get(name, value); }
// __cxa_thread_atexit_impl (C++ thread_local destructors): kept per thread, run when it ends
typedef struct x_tdtor { void (*fn)(void *); void *obj; struct x_tdtor *next; } x_tdtor;
static pthread_key_t tdtor_key;
static pthread_once_t tdtor_once = PTHREAD_ONCE_INIT;
static void tdtor_run(void *head) {
    for (x_tdtor *d = head, *n; d; d = n) {
        n = d->next;
        d->fn(d->obj);
        free(d);
    }
}
static void tdtor_init(void) { pthread_key_create(&tdtor_key, tdtor_run); }
static int x_cxa_thread_atexit_impl(void (*fn)(void *), void *obj, void *dso) {
    (void)dso;
    pthread_once(&tdtor_once, tdtor_init);
    x_tdtor *d = malloc(sizeof *d);
    if (!d) return -1;
    d->fn = fn, d->obj = obj, d->next = pthread_getspecific(tdtor_key);
    pthread_setspecific(tdtor_key, d);
    return 0;
}
// dladdr: the x86-64 library is not in the ARM modules' list - nothing found (0), as for an address
// outside every library
static int x_dladdr(const void *addr, void *info) {
    (void)addr;
    if (info) memset(info, 0, 32);
    return 0;
}

// dlopen / dlsym: answered by this resolver (bionic_shim's dlsym gives droid_resolve's alone: Roblox
// asked dlsym(getauxval) and called what came back), then the library's own exports
// X86Native: the game itself is the x86-64 library (no ARM code at all). arm_cpu.cpp's calls and
// callbacks, arm_jni_env and the Vulkan bridge's thunks then give / call native code directly.
int droid_x86_game;
// a call as arm_call_full's, natively (System V): x[0..5] in rdi..r9, x[6..] and then stk[] on the
// stack, f[0..7] in xmm0..7 - the arguments' order is the same as AArch64's, only the register split differs
typedef uint64_t (*x86_call16)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, float, float, float, float,
                               float, float, float, float, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t);
uint64_t x86_native_call(uint64_t fn, const uint64_t *x, int nx, const float *f, int nf, const uint64_t *stk, int nstk) {
    uint64_t r[6] = { 0 }, s[18] = { 0 };
    float v[8] = { 0 };
    int ns = 0;
    for (int i = 0; i < nx && i < 6; i++) r[i] = x[i];
    for (int i = 6; i < nx && ns < 18; i++) s[ns++] = x[i];
    for (int i = 0; i < nstk && ns < 18; i++) s[ns++] = stk[i];
    for (int i = 0; i < nf && i < 8; i++) v[i] = f[i];
    if (!fn) return 0;
    x86_altstack_here(); // (a host thread calling into the library)
    return ((x86_call16)(uintptr_t)fn)(r[0], r[1], r[2], r[3], r[4], r[5], v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
                                       s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12],
                                       s[13], s[14], s[15], s[16], s[17]);
}
void x86_imports_module(so_module *m) { x86_mod = m; }
void *x86_import(const char *name);
static void *x_dlopen(const char *name, int flags) {
    (void)flags;
    static int told;
    if (told++ < 20) droid_log("x86: dlopen(%s)", name ? name : "(self)");
    return (void *)1;
}
void *vk_bridge_dlsym(const char *name); // vulkan_bridge.c: native (x86) mode while droid_x86_game is set
static void *x_dlsym(void *handle, const char *name) {
    (void)handle;
    void *p = NULL;
    // libvulkan.so's commands (Roblox dlopens it, then dlsym vkGetInstanceProcAddr): the bridge's, as the
    // ARM side's a_dlsym gives them - the console's driver behind our own fixes (surface, swapchain, pacing)
    if (droid_x86_game && !strncmp(name, "vk", 2)) p = vk_bridge_dlsym(name);
    if (!p) p = x86_import(name);
    if (!p && x86_mod && x86_mod->base) p = so_sym(x86_mod, name);
    static int told;
    if (!p && told++ < 40) droid_log("x86: dlsym(%s): not found", name);
    return p;
}
// dl_iterate_phdr: the x86-64 library itself (the C++ unwinder finds its .eh_frame_hdr so: an
// exception thrown with nothing reported has nowhere to go and the program ends)
typedef struct {
    uint64_t addr;
    const char *name;
    const void *phdr;
    uint16_t phnum;
    unsigned long long adds, subs;
    size_t tls_modid;
    void *tls_data;
} x_phdr_info;
static int x_dl_iterate_phdr(int (*cb)(x_phdr_info *, size_t, void *), void *data) {
    if (!x86_mod || !x86_mod->phdr) return 0;
    x_phdr_info i = { x86_mod->bias, "libroblox.so", x86_mod->phdr, (uint16_t)x86_mod->phnum, 1, 0, 0, NULL };
    return cb(&i, sizeof i, data);
}

// bionic's pthread_cleanup_push / pop ({ prev, routine, arg }): the routine is ours to call natively
typedef struct { void *prev; void (*routine)(void *); void *arg; } x_cleanup;
static void x_cleanup_push(x_cleanup *c, void (*routine)(void *), void *arg) { c->prev = NULL, c->routine = routine, c->arg = arg; }
static void x_cleanup_pop(x_cleanup *c, int execute) {
    if (execute && c->routine) c->routine(c->arg);
}

#define X(n, f) { n, (void *)(f) }
static const struct { const char *name; void *fn; } x86_table[] = {
    X("stat", x_stat), X("stat64", x_stat), X("lstat", x_lstat), X("lstat64", x_lstat),
    X("fstat", x_fstat), X("fstat64", x_fstat), X("fstatat", x_fstatat), X("fstatat64", x_fstatat),
    X("newfstatat", x_fstatat),
    X("epoll_ctl", x_epoll_ctl), X("epoll_wait", x_epoll_wait), X("epoll_pwait", x_epoll_pwait),
    X("syscall", x_syscall),
    X("sigaction", x_sigaction), X("signal", x_signal), X("bsd_signal", x_signal),
    X("pthread_create", x_pthread_create), X("pthread_join", x_pthread_join), X("pthread_detach", x_pthread_detach), X("pthread_exit", x_pthread_exit),
    X("pthread_key_create", x_pthread_key_create), X("pthread_key_delete", x_pthread_key_delete),
    X("pthread_getspecific", x_pthread_getspecific), X("pthread_setspecific", x_pthread_setspecific),
    X("pthread_self", x_pthread_self), X("abort", x_abort), X("exit", x_exit_named), X("_exit", x_exit_now),
    X("_Exit", x_exit_now), X("raise", x_raise), X("pthread_kill", x_pthread_kill), X("kill", x_kill),
    X("qsort", x_qsort), X("bsearch", x_bsearch), X("atexit", x_atexit),
    X("vsnprintf", x_vsnprintf), X("vsprintf", x_vsprintf), X("vasprintf", x_vasprintf), X("vsscanf", x_vsscanf),
    X("sscanf", x_sscanf), X("snprintf", x_snprintf), X("sprintf", x_sprintf),
    X("__vsnprintf_chk", x_vsnprintf_chk), X("__vsprintf_chk", x_vsprintf_chk), X("__snprintf_chk", x_snprintf_chk),
    X("__sprintf_chk", x_sprintf_chk), X("printf", x_printf), X("vprintf", x_vprintf),
    X("setjmp", x86_setjmp), X("_setjmp", x86_setjmp), X("sigsetjmp", x86_setjmp),
    X("longjmp", x86_longjmp), X("_longjmp", x86_longjmp), X("siglongjmp", x86_longjmp),
    X("getauxval", x_getauxval), X("__system_property_get", x_system_property_get),
    X("__cxa_thread_atexit_impl", x_cxa_thread_atexit_impl), X("dladdr", x_dladdr),
    X("dlopen", x_dlopen), X("dlsym", x_dlsym), X("dl_iterate_phdr", x_dl_iterate_phdr),
    X("__pthread_cleanup_push", x_cleanup_push), X("__pthread_cleanup_pop", x_cleanup_pop),
};

void *x86_import(const char *name) {
    for (size_t i = 0; i < sizeof x86_table / sizeof x86_table[0]; i++)
        if (!strcmp(x86_table[i].name, name)) return x86_table[i].fn;
    // linux_abi.c first, android_shim.c's after - the ARM side's order. The other way round, the
    // pthread_mutex_* came from bionic_shim (the host's, its attribute a pointer) and the
    // pthread_mutexattr_* from linux_abi (bionic's, an int): pthread_mutex_init read the type 1
    // as an address (stage 4's trace, 2026-12-11)
    // the wide-character functions with a 32-bit wchar_t (wide32.c), as the ARM side: the console's
    // are 16-bit, and libc++'s wmemchr then found a character half way into another (stage 20: the
    // abort in a std::wstring right after FMOD's audio output opened)
    void *wide32_resolve(const char *name);
    void *p = wide32_resolve(name);
    if (!p) p = linux_abi_resolve(name);
    if (!p) p = droid_resolve(name);
    return p;
}

// ---- the library's own system calls -------------------------------------------------------------
// "mov $n, %eax; syscall" (b8 n 00 00 00 0f 05, 7 bytes) becomes "call stub; xchg %ax, %ax"; the stub
// (in the slack after the library) keeps what a system call keeps (all but rax, rcx, r11), lines the
// stack up, calls ours. Only where the function makes calls of its own (no red zone in use): Roblox's
// are in functions that call __errno right after.
static int fix_put(uint8_t *slack, size_t len, size_t *used, uint64_t fn) {
    static const uint8_t head[] = {
        0x57, 0x56, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, // push rdi, rsi, rdx, r8, r9, r10
        0x55, 0x48, 0x89, 0xE5,                               // push rbp; mov rbp, rsp
        0x48, 0x83, 0xE4, 0xF0,                               // and rsp, -16
        0x48, 0xB8,                                           // mov rax, imm64
    };
    static const uint8_t tail[] = {
        0xFF, 0xD0,                                           // call rax
        0x48, 0x89, 0xEC, 0x5D,                               // mov rsp, rbp; pop rbp
        0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x5E, 0x5F, // pop r10, r9, r8, rdx, rsi, rdi
        0xC3,                                                 // ret
    };
    const size_t need = sizeof head + 8 + sizeof tail;
    if (*used + need > len) return -1;
    const int at = (int)*used;
    memcpy(slack + *used, head, sizeof head);
    memcpy(slack + *used + sizeof head, &fn, 8);
    memcpy(slack + *used + sizeof head + 8, tail, sizeof tail);
    *used += (need + 15) & ~(size_t)15;
    return at;
}
// ---- the library's thread id: %fs:0 -------------------------------------------------------------
// Bionic's x86-64 TLS keeps a pointer to itself at %fs:0; Roblox's allocator (mimalloc) reads it as
// the thread's id (7 places: mov / cmp / xor with %fs:0x0). On the console %fs:0 reads 0 in every
// thread (stage 6's sixth run logged it): every thread was the same "thread" to the allocator, which
// then shared one heap between all of them - garbage pointers in several threads at once. Each such
// instruction (9 bytes: 64, REX, 8b/33/3b, modrm with [disp32], 25, 00 00 00 00) becomes a call
// to a stub of its own: all registers and the flags kept, pthread_self() as the value, then the
// instruction's own operation on it (its register, its flags) from the stack.
static int fs0_put(uint8_t *slack, size_t len, size_t *used, uint8_t rex, uint8_t op, uint8_t modrm) {
    static const uint8_t head[] = {
        0x48, 0x83, 0xEC, 0x08,                                     // sub rsp, 8 (the value's slot)
        0x9C,                                                       // pushfq
        0x50, 0x51, 0x52, 0x56, 0x57, 0x41, 0x50, 0x41, 0x51,       // push rax, rcx, rdx, rsi, rdi, r8, r9
        0x41, 0x52, 0x41, 0x53,                                     // push r10, r11
        0x49, 0x89, 0xE3,                                           // mov r11, rsp
        0x48, 0x83, 0xE4, 0xF0,                                     // and rsp, -16
        0x41, 0x53, 0x41, 0x53,                                     // push r11 (twice: aligned)
        0x48, 0xB8,                                                 // mov rax, imm64
    };
    static const uint8_t mid[] = {
        0xFF, 0xD0,                                                 // call rax
        0x41, 0x5B, 0x41, 0x5B,                                     // pop r11 (twice)
        0x4C, 0x89, 0xDC,                                           // mov rsp, r11
        0x48, 0x89, 0x44, 0x24, 0x50,                               // mov [rsp + 80], rax
        0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58,             // pop r11, r10, r9, r8
        0x5F, 0x5E, 0x5A, 0x59, 0x58,                               // pop rdi, rsi, rdx, rcx, rax
        0x9D,                                                       // popfq
    };
    static const uint8_t tail[] = {
        0x48, 0x8D, 0x64, 0x24, 0x08,                               // lea rsp, [rsp + 8] (flags kept)
        0xC3,                                                       // ret
    };
    const size_t need = sizeof head + 8 + sizeof mid + 4 + sizeof tail;
    if (*used + need > len) return -1;
    const int at = (int)*used;
    uint8_t *p = slack + *used;
    const uint64_t fn = (uint64_t)(uintptr_t)pthread_self;
    memcpy(p, head, sizeof head), p += sizeof head;
    memcpy(p, &fn, 8), p += 8;
    memcpy(p, mid, sizeof mid), p += sizeof mid;
    *p++ = rex & ~0x03, *p++ = op, *p++ = (uint8_t)((modrm & 0x38) | 0x04), *p++ = 0x24; // op reg, [rsp]
    memcpy(p, tail, sizeof tail);
    *used += (need + 15) & ~(size_t)15;
    return at;
}
// the reads of %fs:0 in [c, c + n): each one a call to its stub; how many
static int fs0_fix(uint8_t *c, size_t n, uint8_t *slack, size_t len, size_t *used) {
    int fixed = 0;
    for (size_t k = 0; k + 9 <= n; k++) {
        if (c[k] != 0x64 || (c[k + 1] & 0xF8) != 0x48) continue;
        const uint8_t op = c[k + 2], modrm = c[k + 3];
        if (op != 0x8B && op != 0x33 && op != 0x3B) continue;
        if ((modrm & 0xC7) != 0x04 || c[k + 4] != 0x25 || c[k + 5] || c[k + 6] || c[k + 7] || c[k + 8]) continue;
        const int stub = fs0_put(slack, len, used, c[k + 1], op, modrm);
        if (stub < 0) break;
        const int64_t rel = (int64_t)((slack + stub) - (c + k + 5));
        if (rel != (int32_t)rel) continue;
        const int32_t r32 = (int32_t)rel;
        c[k] = 0xE8;
        memcpy(c + k + 1, &r32, 4);
        c[k + 5] = 0x0F, c[k + 6] = 0x1F, c[k + 7] = 0x40, c[k + 8] = 0x00; // nopl 0(%rax)
        fixed++;
        k += 8;
    }
    return fixed;
}
static void x86_fixup(uint8_t *base, uint64_t lo, const void *phdrs, int phnum, uint8_t *slack, size_t slack_len) {
    const struct { uint32_t type, flags; uint64_t off, vaddr, paddr, filesz, memsz, align; } *ph = phdrs;
    size_t used = 0;
    const int s_tid = fix_put(slack, slack_len, &used, (uint64_t)(uintptr_t)x_raw_gettid);
    const int s_pid = fix_put(slack, slack_len, &used, (uint64_t)(uintptr_t)x_raw_getpid);
    int fixed = 0, left = 0;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].type != 1 || !(ph[i].flags & 1)) continue; // PT_LOAD, executable
        uint8_t *c = base + (ph[i].vaddr - lo);
        for (uint64_t k = 0; k + 7 <= ph[i].filesz; k++) {
            if (c[k] != 0xb8 || c[k + 5] != 0x0f || c[k + 6] != 0x05 || c[k + 3] || c[k + 4]) continue;
            const unsigned nr = c[k + 1] | (unsigned)c[k + 2] << 8;
            const int stub = nr == 186 ? s_tid : nr == 39 ? s_pid : -1;
            if (stub < 0) {
                if (left++ < 16) droid_log("x86: its own syscall %u at %#llx left as it is", nr, (unsigned long long)(ph[i].vaddr + k));
                continue;
            }
            const int64_t rel = (int64_t)((slack + stub) - (c + k + 5));
            if (rel != (int32_t)rel) continue;
            const int32_t r32 = (int32_t)rel;
            c[k] = 0xE8;
            memcpy(c + k + 1, &r32, 4);
            c[k + 5] = 0x66, c[k + 6] = 0x90;
            fixed++;
            k += 6;
        }
    }
    droid_log("x86: %d of its own system calls (gettid / getpid) turned into calls, %d others left", fixed, left);
    int fs0 = 0;
    for (int i = 0; i < phnum; i++)
        if (ph[i].type == 1 && (ph[i].flags & 1))
            fs0 += fs0_fix(base + (ph[i].vaddr - lo), ph[i].filesz, slack, slack_len, &used);
    droid_log("x86: %d reads of %%fs:0 (bionic's thread pointer, the allocator's thread id) turned into calls", fs0);
    int traps = 0;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].type != 1 || !(ph[i].flags & 1)) continue; // PT_LOAD, executable
        uint8_t *c = base + (ph[i].vaddr - lo);
        for (uint64_t k = 9; k + 2 <= ph[i].filesz; k++) {
            if (c[k] != 0x0f || c[k + 1] != 0x05) continue;
            const int mask = x86_is_sysarg_setup(c + k - 9) |
                             x86_is_sysarg_setup(c + k - 6) |
                             x86_is_sysarg_setup(c + k - 3);
            if (mask == 7) { // all three of r8, r9, r10 set immediately before syscall
                traps += x86_trap_syscall(c + k);
                k += 1;
            }
        }
    }
    droid_log("x86: %d of its other syscall instructions made traps served here (scanned dynamically)", traps);
}

// ---- crash diagnosis: every function import through a stub that notes it in a ring -------------
// stub: mov r11, &pos; mov r10d, 1; lock xadd [r11], r10d; and r10d, 255; push rax;
//       mov rax, fs:[0]; shl rax, 32; or rax, idx; mov r11, ring; mov [r11 + r10*8], rax; pop rax;
//       mov r11, target; jmp r11   (r10 / r11: free at a call; rax - a vararg call's %al - kept)
// Each entry: the thread (its TCB address, low 32 bits) and the import, so a crash shows the
// faulting thread's own last calls (stage 6's third run: 8 threads, one shared ring said nothing).
#define X86_RING 256
#define X86_TRACED 2048
static volatile uint32_t ring_pos;
static volatile uint64_t ring[X86_RING];
static const char *traced_name[X86_TRACED];
static uint64_t traced_fn[X86_TRACED];
static int traced_n;
void *droid_jit_alloc(size_t size); // arm_cpu.cpp
static void *trace_stub(const char *name, void *target) {
    static uint8_t *page;
    static size_t used;
    if (traced_n >= X86_TRACED) return target;
    if (!page || used + 96 > 0x10000) {
        page = droid_jit_alloc(0x10000);
        used = 0;
        if (!page) return target;
    }
    const uint32_t idx = (uint32_t)traced_n;
    traced_name[idx] = name;
    traced_fn[idx] = (uint64_t)(uintptr_t)target;
    traced_n++;
    uint8_t *p = page + used, *q = p;
    used += 96;
    const uint64_t pos = (uint64_t)(uintptr_t)&ring_pos, rg = (uint64_t)(uintptr_t)ring, t = (uint64_t)(uintptr_t)target;
    const uint32_t mask = X86_RING - 1;
    *q++ = 0x49, *q++ = 0xBB, memcpy(q, &pos, 8), q += 8;                 // mov r11, &ring_pos
    *q++ = 0x41, *q++ = 0xBA, *q++ = 1, *q++ = 0, *q++ = 0, *q++ = 0;     // mov r10d, 1
    *q++ = 0xF0, *q++ = 0x45, *q++ = 0x0F, *q++ = 0xC1, *q++ = 0x13;      // lock xadd [r11], r10d
    *q++ = 0x41, *q++ = 0x81, *q++ = 0xE2, memcpy(q, &mask, 4), q += 4;   // and r10d, 255
    *q++ = 0x50;                                                          // push rax
    *q++ = 0x64, *q++ = 0x48, *q++ = 0x8B, *q++ = 0x04, *q++ = 0x25;      // mov rax, fs:[0]
    *q++ = 0, *q++ = 0, *q++ = 0, *q++ = 0;
    *q++ = 0x48, *q++ = 0xC1, *q++ = 0xE0, *q++ = 0x20;                   // shl rax, 32
    *q++ = 0x48, *q++ = 0x0D, memcpy(q, &idx, 4), q += 4;                 // or rax, idx
    *q++ = 0x49, *q++ = 0xBB, memcpy(q, &rg, 8), q += 8;                  // mov r11, ring
    *q++ = 0x4B, *q++ = 0x89, *q++ = 0x04, *q++ = 0xD3;                   // mov [r11 + r10*8], rax
    *q++ = 0x58;                                                          // pop rax
    *q++ = 0x49, *q++ = 0xBB, memcpy(q, &t, 8), q += 8;                   // mov r11, target
    *q++ = 0x41, *q++ = 0xFF, *q++ = 0xE3;                                // jmp r11
    return p;
}
static uint32_t this_thread_tag(void) {
    uint64_t fs0 = 0;
#if defined(__x86_64__)
    __asm__ volatile("mov %%fs:0, %0" : "=r"(fs0));
#endif
    return (uint32_t)fs0;
}
static void *x86_import_traced(const char *name) {
    void *p = x86_import(name);
    if (!p || so_import_is_data) return p;
    const char *kept = strdup(name);
    return kept ? trace_stub(kept, p) : p;
}
// From the crash handler (app_main.c), with a bare writer: the faulting thread's own last imports
// (oldest first), the last ones of any thread, the import the faulting address is nearest above, the
// frame chain (rbp) and the x86-64 library's return addresses on the stack (library+offset)
static void x86_name_addr(char *o, size_t n, uint64_t a) {
    extern int main(void);
    if (x86_mod && x86_mod->base && a >= (uint64_t)(uintptr_t)x86_mod->base &&
        a < (uint64_t)(uintptr_t)x86_mod->base + x86_mod->size)
        snprintf(o, n, "libroblox+%#llx", (unsigned long long)(a - x86_mod->bias));
    else if (a >= 0x800000000ull && a < 0x800100000ull)
        snprintf(o, n, "libkernel?+%#llx", (unsigned long long)(a - 0x800000000ull));
    else
        snprintf(o, n, "%#llx (eboot%+lld)", (unsigned long long)a, (long long)(a - (uint64_t)(uintptr_t)&main));
}
void x86_crash_report(uint64_t rip, const uint64_t *sp, uint64_t rbp, void (*out)(const char *line, int n)) {
    if (!traced_n && (!x86_mod || !x86_mod->base)) return;
    char l[220], w[80];
    int k;
    if (traced_n) {
        const uint32_t end = ring_pos, me = this_thread_tag();
        k = snprintf(l, sizeof l, "CRASH x86 thread %#x: its last imports (oldest first)\n", me);
        out(l, k);
        for (uint32_t i = end > X86_RING ? end - X86_RING : 0; i < end; i++) {
            const uint64_t e = ring[i % X86_RING];
            if ((uint32_t)(e >> 32) != me) continue;
            const uint32_t idx = (uint32_t)e;
            k = snprintf(l, sizeof l, "CRASH x86 mine %u: %s\n", i, idx < (uint32_t)traced_n ? traced_name[idx] : "?");
            out(l, k);
        }
        for (uint32_t i = end > 24 ? end - 24 : 0; i < end; i++) {
            const uint64_t e = ring[i % X86_RING];
            const uint32_t idx = (uint32_t)e;
            k = snprintf(l, sizeof l, "CRASH x86 import call %u (thread %#x): %s\n", i, (uint32_t)(e >> 32),
                         idx < (uint32_t)traced_n ? traced_name[idx] : "?");
            out(l, k);
        }
    }
    int best = -1;
    for (int i = 0; i < traced_n; i++)
        if (traced_fn[i] <= rip && (best < 0 || traced_fn[i] > traced_fn[best])) best = i;
    x86_name_addr(w, sizeof w, rip);
    k = best >= 0 ? snprintf(l, sizeof l, "CRASH x86 rip %s, nearest import below %s+%#llx\n", w, traced_name[best],
                             (unsigned long long)(rip - traced_fn[best]))
                  : snprintf(l, sizeof l, "CRASH x86 rip %s\n", w);
    out(l, k);
    // the frame chain: [rbp] = the caller's rbp, [rbp + 8] = the return address (Roblox keeps frame
    // pointers); only while rbp climbs within 8 MB above the stack pointer
    const uint64_t lo_sp = (uint64_t)(uintptr_t)sp;
    for (int i = 0; i < 40 && rbp >= lo_sp && rbp < lo_sp + (8u << 20) && !(rbp & 7); i++) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)rbp;
        x86_name_addr(w, sizeof w, f[1]);
        k = snprintf(l, sizeof l, "CRASH x86 frame %d: %s\n", i, w);
        out(l, k);
        if (f[0] <= rbp) break;
        rbp = f[0];
    }
    if (x86_mod && x86_mod->base) {
        const uint64_t lo = (uint64_t)(uintptr_t)x86_mod->base, hi = lo + x86_mod->size;
        for (int i = 0, shown = 0; i < 1024 && shown < 24; i++)
            if (sp[i] >= lo && sp[i] < hi) {
                k = snprintf(l, sizeof l, "CRASH x86 sp[%d] libroblox+%#llx\n", i, (unsigned long long)(sp[i] - x86_mod->bias));
                out(l, k);
                shown++;
            }
    }
}


// ---- a stall: where every x86 thread is ----------------------------------------------------------
// The frames stopped after the first one (stage 16: the GPU answered, the game waits on something).
// x86_dump_threads sends each of the library's threads SIGXCPU in turn; the handler writes the
// thread's rip and frame chain (rbp, library+offset) to trace.txt with bare writes, as the crash
// report does. Threads: those x_pthread_create made, and the one that loaded the library.
#define X86_THREADS 256
static pthread_t x86_threads[X86_THREADS];
static volatile int x86_thread_n;
// An ended thread's slot is emptied (0): its pthread_t can come back as one of OUR threads (stage 29:
// X86Prof's SIGPROF reached a connect thread of net_shim's, EINTR, "ConnectFailed" on screen); a slot
// emptied is used again before the list grows.
static pthread_mutex_t x86_threads_lock = PTHREAD_MUTEX_INITIALIZER;
static void x86_thread_note(void) {
    pthread_mutex_lock(&x86_threads_lock);
    int i = 0;
    const int n = x86_thread_n < X86_THREADS ? x86_thread_n : X86_THREADS;
    while (i < n && x86_threads[i]) i++;
    if (i < X86_THREADS) {
        x86_threads[i] = pthread_self();
        if (i == x86_thread_n) __atomic_store_n(&x86_thread_n, i + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&x86_threads_lock);
}
static void x86_thread_forget(void) {
    pthread_mutex_lock(&x86_threads_lock);
    const int n = x86_thread_n < X86_THREADS ? x86_thread_n : X86_THREADS;
    for (int i = 0; i < n; i++)
        if (x86_threads[i] && pthread_equal(x86_threads[i], pthread_self())) x86_threads[i] = 0;
    pthread_mutex_unlock(&x86_threads_lock);
}
static void (*x86_dump_out)(const char *line, int n);
static volatile int x86_dump_done;
static void x86_frames_out(uint64_t rip, uint64_t rsp, uint64_t rbp, const char *tag) {
    char l[200], w[80];
    x86_name_addr(w, sizeof w, rip);
    int k = snprintf(l, sizeof l, "%s rip %s\n", tag, w);
    x86_dump_out(l, k);
    for (int i = 0; i < 24 && rbp >= rsp && rbp < rsp + (8u << 20) && !(rbp & 7); i++) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)rbp;
        x86_name_addr(w, sizeof w, f[1]);
        k = snprintf(l, sizeof l, "%s frame %d: %s\n", tag, i, w);
        x86_dump_out(l, k);
        if (f[0] <= rbp || f[0] - rbp > (256u << 10)) break; // (past the stack's top: stage 17's dump faulted there)
        rbp = f[0];
    }
}
int droid_xfx_state(char *o, int n); // arm_imports.c: this thread's place in the x86 futex
static void x86_dump_handler(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = ctx;
#ifdef __linux__ // (REG_RIP 16, REG_RSP 15, REG_RBP 10)
    const uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[16], rsp = (uint64_t)uc->uc_mcontext.gregs[15],
                   rbp = (uint64_t)uc->uc_mcontext.gregs[10];
#else
    const uint64_t rip = (uint64_t)uc->uc_mcontext.mc_rip, rsp = (uint64_t)uc->uc_mcontext.mc_rsp,
                   rbp = (uint64_t)uc->uc_mcontext.mc_rbp;
#endif
    char tag[48];
    snprintf(tag, sizeof tag, "STALL x86 thread %#llx", (unsigned long long)(uintptr_t)pthread_self());
    if (x86_dump_out) {
        x86_frames_out(rip, rsp, rbp, tag);
        char l[240], st[200];
        droid_xfx_state(st, sizeof st);
        const int k = snprintf(l, sizeof l, "%s %s\n", tag, st);
        x86_dump_out(l, k);
    }
    __atomic_store_n(&x86_dump_done, 1, __ATOMIC_RELEASE);
}
void x86_thread_note_self(void) { x86_altstack_here(); x86_thread_note(); } // (x86_probe.c: the thread that loads it)
void x86_dump_threads(pthread_t mark, void (*out)(const char *line, int n)) {
    x86_dump_out = out;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = x86_dump_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGXCPU, &sa, NULL);
    char l[120];
    const int n = x86_thread_n < X86_THREADS ? x86_thread_n : X86_THREADS;
    int k = snprintf(l, sizeof l, "STALL x86: %d thread(s); the one presenting frames is %#llx\n", n,
                     (unsigned long long)(uintptr_t)mark);
    out(l, k);
    for (int i = 0; i < n; i++) {
        if (!x86_threads[i] || pthread_equal(x86_threads[i], pthread_self())) continue;
        __atomic_store_n(&x86_dump_done, 0, __ATOMIC_RELEASE);
        if (pthread_kill(x86_threads[i], SIGXCPU) != 0) continue; // (ended)
        for (int t = 0; t < 100 && !__atomic_load_n(&x86_dump_done, __ATOMIC_ACQUIRE); t++) usleep(1000);
    }
}

// ---- X86Prof: where the CPU goes when frames drop ------------------------------------------------
// tools.txt "X86Prof" (with X86Native): a thread of ours sends the library's threads SIGPROF in turn,
// one every 250 us. The handler notes where the thread is - its own rip (library+offset, eboot or
// libkernel) and the first library address up its frame chain (who called into our code) - unless it
// sits in libkernel (asleep in a wait: no CPU). Each 5 s window (vulkan_bridge.c's frame histogram)
// x86_prof_window says the 20 busiest places when the frames dropped, and starts again.
#define XP_SLOTS 2048
static struct { uint64_t self, caller, thread; unsigned n; } xp[XP_SLOTS]; // (self 1: asleep in libkernel)
static volatile unsigned xp_total, xp_asleep;
static int xp_on;
static inline int xp_in_lib(uint64_t a) {
    return x86_mod && x86_mod->base && a >= (uint64_t)(uintptr_t)x86_mod->base &&
           a < (uint64_t)(uintptr_t)x86_mod->base + x86_mod->size;
}
static void xp_handler(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = ctx;
#ifdef __linux__
    const uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[16], rsp = (uint64_t)uc->uc_mcontext.gregs[15];
    uint64_t rbp = (uint64_t)uc->uc_mcontext.gregs[10];
#else
    const uint64_t rip = (uint64_t)uc->uc_mcontext.mc_rip, rsp = (uint64_t)uc->uc_mcontext.mc_rsp;
    uint64_t rbp = (uint64_t)uc->uc_mcontext.mc_rbp;
#endif
    __atomic_fetch_add(&xp_total, 1, __ATOMIC_RELAXED);
    // asleep (in libkernel): counted by its thread and the library code that waits, so a drop shows
    // what the presenting thread waits on (and the busy ones what they run)
    const int asleep = rip >= 0x800000000ull && rip < 0x800100000ull;
    if (asleep) __atomic_fetch_add(&xp_asleep, 1, __ATOMIC_RELAXED);
    uint64_t caller = xp_in_lib(rip) ? rip : 0;
    for (int i = 0; i < 16 && !caller && rbp >= rsp && rbp < rsp + (1u << 20) && !(rbp & 7); i++) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)rbp;
        if (xp_in_lib(f[1])) caller = f[1];
        if (f[0] <= rbp) break;
        rbp = f[0];
    }
    const uint64_t self = asleep ? 1 : rip, th = asleep ? (uint64_t)(uintptr_t)pthread_self() : 0;
    unsigned h = (unsigned)(((self >> 4) ^ (caller >> 3) * 2654435761u ^ (th >> 6)) % XP_SLOTS);
    for (int probe = 0; probe < 8; probe++, h = (h + 1) % XP_SLOTS) {
        if (xp[h].n && (xp[h].self != self || xp[h].caller != caller || xp[h].thread != th)) continue;
        xp[h].self = self, xp[h].caller = caller, xp[h].thread = th; // (one sampled thread at a time)
        xp[h].n++;
        return;
    }
}
static void *xp_thread(void *arg) {
    (void)arg;
    for (unsigned i = 0;; i++) {
        usleep(250);
        const int n = x86_thread_n < X86_THREADS ? x86_thread_n : X86_THREADS;
        if (!n) continue;
        pthread_mutex_lock(&x86_threads_lock); // (not ended meanwhile: its slot read and signalled together)
        const pthread_t t = x86_threads[i % (unsigned)n];
        if (t) pthread_kill(t, SIGPROF);
        pthread_mutex_unlock(&x86_threads_lock);
    }
    return NULL;
}
void x86_prof_start(void) {
    if (xp_on++) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = xp_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
    pthread_t t;
    if (pthread_create(&t, NULL, xp_thread, NULL) == 0) pthread_detach(t);
    droid_log("x86: X86Prof on: one thread sampled every 250 us, the busiest places when frames drop");
}
void x86_prof_window(int frames) {
    if (!xp_on) return;
    if (frames < 250) {
        const unsigned total = xp_total, asleep = xp_asleep;
        droid_log("x86 prof: %d frames in 5 s; %u samples, %u asleep in libkernel; the busiest:", frames, total, asleep);
        extern pthread_t droid_x86_present_thread; // vulkan_bridge.c
        for (int shown = 0; shown < 12; shown++) { // the presenting thread's waits: where it sleeps
            int best = -1;
            for (int i = 0; i < XP_SLOTS; i++)
                if (xp[i].n && xp[i].self == 1 && xp[i].thread == (uint64_t)(uintptr_t)droid_x86_present_thread &&
                    (best < 0 || xp[i].n > xp[best].n)) best = i;
            if (best < 0) break;
            char b[80];
            x86_name_addr(b, sizeof b, xp[best].caller);
            droid_log("x86 prof: %5u  the presenting thread asleep, waiting from %s", xp[best].n, xp[best].caller ? b : "?");
            xp[best].n = 0;
        }
        for (int shown = 0; shown < 20; shown++) {
            int best = -1;
            for (int i = 0; i < XP_SLOTS; i++)
                if (xp[i].n && xp[i].self != 1 && (best < 0 || xp[i].n > xp[best].n)) best = i;
            if (best < 0) break;
            char a[80], b[80];
            x86_name_addr(a, sizeof a, xp[best].self);
            if (xp[best].caller && xp[best].caller != xp[best].self) x86_name_addr(b, sizeof b, xp[best].caller);
            else b[0] = 0;
            droid_log("x86 prof: %5u  %s%s%s", xp[best].n, a, b[0] ? "  from " : "", b);
            xp[best].n = 0;
        }
    }
    memset(xp, 0, sizeof xp);
    xp_total = xp_asleep = 0;
}

// X86Probe's loading: this resolver and the fixup in, then the loader's own back. With
// x86_imports_trace 0 (X86Native "notrace") the imports are the functions themselves (no ring: its
// shared counter is one more locked write per call, on every thread)
int x86_imports_trace = 1;
void x86_imports_use(int on) {
    static void *(*was)(const char *);
    if (on) {
        was = so_import_resolver;
        so_import_resolver = x86_imports_trace ? x86_import_traced : x86_import;
        so_x86_fixup = x86_fixup;
    } else {
        so_import_resolver = was;
        so_x86_fixup = NULL;
    }
}
