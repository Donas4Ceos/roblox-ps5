// src/x86_imports.c on the host (x86-64): its setjmp / longjmp, the system-call fixup (a "mov $186,
// %eax; syscall" in code made here, called after the fixup) and the struct stat conversion.
#include <pthread.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "soloader.h"
void *(*so_import_resolver)(const char *name);
void (*so_x86_fixup)(uint8_t *, uint64_t, const void *, int, uint8_t *, size_t);
void droid_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}
void *droid_resolve(const char *name) { (void)name; return NULL; }
static int fake_wmemchr;
void *wide32_resolve(const char *name) { return !strcmp(name, "wmemchr") ? (void *)&fake_wmemchr : NULL; }
void droid_log_flush(void) {}
int droid_linux_errno(int e) { return e == 35 ? 11 : e; }
long arm_linux_syscall(long n, const uint64_t *a) { return n == 63 ? 2000 + (long)a[0] : -(long)n; }
void *so_sym(so_module *m, const char *name) { (void)m, (void)name; return NULL; }
static long add3(long a, long b, long c) { return a + b * 10 + c * 100; }
static int sum_va(int n, ...) {
    va_list ap;
    va_start(ap, n);
    int t = 0;
    for (int i = 0; i < n; i++) t += va_arg(ap, int);
    va_end(ap);
    return t;
}
void *linux_abi_resolve(const char *name) {
    if (!strcmp(name, "add3")) return (void *)add3;
    if (!strcmp(name, "sum_va")) return (void *)sum_va;
    return NULL;
}
void *droid_jit_alloc(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
int so_import_is_data;
int droid_system_property_get(const char *n, char *v) { (void)n; v[0] = 0; return 0; }
long droid_arm64_syscall(long n, long a, long b, long c, long d, long e, long f) { (void)a, (void)b, (void)c, (void)d, (void)e, (void)f; return 1000 + n; }
int droid_epoll_ctl(int epfd, int op, int fd, const void *ev) { (void)epfd, (void)op, (void)fd, (void)ev; return 0; }
int droid_epoll_wait(int epfd, void *out, int max, int timeout_ms) { (void)epfd, (void)out, (void)max, (void)timeout_ms; return 0; }
pthread_t droid_x86_present_thread;
int droid_xfx_state(char *o, int n) { return snprintf(o, (size_t)n, "-"); }
void *vk_bridge_dlsym(const char *name) { return !strcmp(name, "vkGetInstanceProcAddr") ? (void *)0x1234 : NULL; }
#include "../src/x86_imports.c"

// GameActivity's onTouchEventNative shape: 8 integers, 2 floats among them, 9 more on the stack
static uint64_t touch_seen[17];
static float touch_prec[2];
static uint64_t touch17(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                        uint64_t a7, uint64_t s0, uint64_t s1, uint64_t s2, uint64_t s3, uint64_t s4, uint64_t s5,
                        uint64_t s6, uint64_t s7, float px, float py, uint64_t s8) {
    const uint64_t v[17] = { a0, a1, a2, a3, a4, a5, a6, a7, s0, s1, s2, s3, s4, s5, s6, s7, s8 };
    memcpy(touch_seen, v, sizeof v);
    touch_prec[0] = px, touch_prec[1] = py;
    return 0xC0FFEE;
}
static int vfmt(char *b, size_t n, const char *f, ...) {
    int (*v)(char *, size_t, int, size_t, const char *, va_list) =
        (int (*)(char *, size_t, int, size_t, const char *, va_list))x86_import("__vsnprintf_chk");
    va_list ap;
    va_start(ap, f);
    const int r = v ? v(b, n, 0, n, f, ap) : -1;
    va_end(ap);
    return r;
}
static int key_a, dtor_runs;
static void key_dtor(void *v) { if (v == (void *)0x5a) dtor_runs++; }
static void *key_thread(void *arg) {
    (void)arg;
    if (x_pthread_getspecific(key_a) != NULL) return (void *)1; // a new thread starts with none
    x_pthread_setspecific(key_a, (void *)0x5a);
    return x_pthread_getspecific(key_a) == (void *)0x5a ? NULL : (void *)2;
}
static int stall_lines;
static void stall_line(const char *l, int n) { (void)n; if (strstr(l, "STALL x86 thread") && strstr(l, " rip ")) stall_lines++; }
static volatile int sleeper_go = 1;
static void *sleeper(void *a) { (void)a; while (sleeper_go) usleep(1000); return NULL; }
static int report_frames, report_mine;
static void report_line(const char *l, int n) {
    (void)n;
    if (strstr(l, "CRASH x86 frame")) report_frames++;
    if (strstr(l, "CRASH x86 mine")) report_mine++;
}
static uint64_t hz_seen;
static void rate(void *e, void *c, float hz) { (void)e, (void)c; hz_seen = (uint64_t)hz; }

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static void *jb[16];
static int depth(int n) {
    if (n == 0) x86_longjmp(jb, 7);
    return depth(n - 1) + 1;
}
// (out of main: its frame is the setjmp test's, ASan's fake stack and a longjmp don't mix with a big one)
__attribute__((noinline)) static void later_checks(void) {
    {   // the crash report: this thread's own calls, the rbp chain followed to its end
        static uint64_t fake[2048];
        fake[0] = (uint64_t)(uintptr_t)&fake[4], fake[1] = 0x1111;
        fake[4] = 0, fake[5] = 0x2222;
        report_frames = report_mine = 0;
        x86_crash_report(0x10, fake, (uint64_t)(uintptr_t)fake, report_line);
        CHECK(report_frames == 2 && report_mine == 2, "crash report: 2 frames, this thread's 2 imports");
    }
    {   // our own thread keys: per thread, destructors at the end of a thread made through x_pthread_create
        CHECK(x_pthread_key_create(&key_a, key_dtor) == 0, "pthread_key_create");
        x_pthread_setspecific(key_a, (void *)0x77);
        pthread_t th;
        void *ret = (void *)9;
        CHECK(x_pthread_create(&th, NULL, key_thread, NULL) == 0 && pthread_join(th, &ret) == 0 && ret == NULL,
              "a key's value is per thread");
        CHECK(dtor_runs == 1, "the key's destructor ran when the thread ended");
        CHECK(x_pthread_getspecific(key_a) == (void *)0x77, "this thread's value kept");
        CHECK(x_pthread_key_delete(key_a) == 0, "pthread_key_delete");
    }
    {   // a stall's dump: each thread made through x_pthread_create says where it is
        pthread_t th;
        CHECK(x_pthread_create(&th, NULL, sleeper, NULL) == 0, "a sleeper thread");
        usleep(20000);
        x86_dump_threads(th, stall_line);
        sleeper_go = 0;
        pthread_join(th, NULL);
        CHECK(stall_lines >= 1, "STALL: the sleeping thread's rip written");
    }
    {   // a syscall instruction made a trap: x86-64's number to arm64's, served, rip past it
        uint8_t *code = droid_jit_alloc(0x1000);
        static const uint8_t f[] = { 0x31, 0xC0,             // xor eax, eax (read)
                                     0xBF, 7, 0, 0, 0,       // mov edi, 7
                                     0x0F, 0x05,             // syscall
                                     0xC3 };
        memcpy(code, f, sizeof f);
        CHECK(x86_trap_syscall(code + 7) == 1 && code[8] == 0x0B, "syscall -> ud2");
        CHECK(((long (*)(void))(void *)code)() == 2007, "the trap served read (63 on arm64) with its argument");
        static const uint8_t g2[] = { 0xB8, 0xE7, 0x03, 0, 0, 0x0F, 0x05, 0xC3 }; // mov eax, 999; syscall; ret
        memcpy(code + 64, g2, sizeof g2);
        x86_trap_syscall(code + 64 + 5);
        CHECK(((long (*)(void))(void *)(code + 64))() == -38, "an unknown number: -ENOSYS");
    }
    {   // %fs:0 reads (mov / cmp / xor) as calls to stubs giving pthread_self(), registers and flags kept
        uint8_t *code = droid_jit_alloc(0x10000);
        static const uint8_t f_mov[] = { 0x41, 0x57,                                // push %r15 (callee-saved)
                                         0x64, 0x4C, 0x8B, 0x3C, 0x25, 0, 0, 0, 0,  // mov %fs:0, %r15
                                         0x4C, 0x89, 0xF8, 0x41, 0x5F, 0xC3 };      // mov %r15, %rax; pop %r15; ret
        static const uint8_t f_cmp[] = { 0x48, 0x89, 0xF8,                          // mov %rdi, %rax
                                         0x64, 0x48, 0x3B, 0x04, 0x25, 0, 0, 0, 0,  // cmp %fs:0, %rax
                                         0x0F, 0x94, 0xC0, 0x48, 0x0F, 0xB6, 0xC0, 0xC3 }; // sete al; movzx; ret
        static const uint8_t f_xor[] = { 0x48, 0x89, 0xF8,                          // mov %rdi, %rax
                                         0x64, 0x48, 0x33, 0x04, 0x25, 0, 0, 0, 0,  // xor %fs:0, %rax
                                         0xC3 };
        memcpy(code, f_mov, sizeof f_mov), memcpy(code + 64, f_cmp, sizeof f_cmp), memcpy(code + 128, f_xor, sizeof f_xor);
        size_t used = 0;
        const int n = fs0_fix(code, 192, code + 0x1000, 0x1000, &used);
        CHECK(n == 3 && code[2] == 0xE8, "%fs:0 reads found and patched");
        const uint64_t me = (uint64_t)(uintptr_t)pthread_self();
        uint64_t (*g_mov)(void) = (uint64_t (*)(void))(void *)code;
        uint64_t (*g_cmp)(uint64_t) = (uint64_t (*)(uint64_t))(void *)(code + 64);
        uint64_t (*g_xor)(uint64_t) = (uint64_t (*)(uint64_t))(void *)(code + 128);
        CHECK(g_mov() == me, "mov %fs:0 gives pthread_self()");
        CHECK(g_cmp(me) == 1 && g_cmp(me + 8) == 0, "cmp %fs:0 sets the flags");
        CHECK(g_xor(me ^ 0x55) == 0x55, "xor %fs:0");
    }
}
int main(void) {
    volatile int pass = 0;
    const int r = x86_setjmp(jb);
    if (r == 0) {
        pass++;
        depth(5);
    }
    CHECK(r == 7 && pass == 1, "setjmp / longjmp come back with the value, once");

    // a "library": code with two raw system calls, then the slack after it
    const size_t len = 4096;
    uint8_t *m = mmap(NULL, 2 * len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(m != MAP_FAILED, "mmap");
    static const uint8_t tid[] = { 0x55, 0x48, 0x89, 0xE5, 0xb8, 0xba, 0, 0, 0, 0x0f, 0x05, 0x5d, 0xc3 }; // push rbp..mov eax,186; syscall; pop rbp; ret
    static const uint8_t pid[] = { 0x55, 0x48, 0x89, 0xE5, 0xb8, 0x27, 0, 0, 0, 0x0f, 0x05, 0x5d, 0xc3 };
    memcpy(m, tid, sizeof tid);
    memcpy(m + 64, pid, sizeof pid);
    struct { uint32_t type, flags; uint64_t off, vaddr, paddr, filesz, memsz, align; } ph = { 1, 5, 0, 0, 0, 128, 128, 4096 };
    x86_fixup(m, 0, &ph, 1, m + len, len);
    CHECK(m[4] == 0xE8, "the syscall became a call");
    long (*f_tid)(void) = (long (*)(void))m, (*f_pid)(void) = (long (*)(void))(m + 64);
    CHECK(f_tid() == (long)((uintptr_t)pthread_self() & 0x7fffffff), "gettid through the stub");
    CHECK(f_pid() == (long)getpid(), "getpid through the stub");

    // struct stat: arm64's into x86-64's
    uint8_t a[128] = { 0 }, x[144];
    const uint64_t dev = 11, ino = 22, size = 12345, rdev = 7;
    const uint32_t mode = 0100644, nlink = 3, uid = 1000, gid = 1001;
    const int32_t blksize = 4096;
    memcpy(a, &dev, 8), memcpy(a + 8, &ino, 8), memcpy(a + 16, &mode, 4), memcpy(a + 20, &nlink, 4);
    memcpy(a + 24, &uid, 4), memcpy(a + 28, &gid, 4), memcpy(a + 32, &rdev, 8), memcpy(a + 48, &size, 8);
    memcpy(a + 56, &blksize, 4);
    a[88] = 0x55; // mtime's first byte
    stat_to_x86(a, x);
    uint64_t xn, xs, xb, xr;
    uint32_t xm;
    memcpy(&xn, x + 16, 8), memcpy(&xm, x + 24, 4), memcpy(&xs, x + 48, 8), memcpy(&xb, x + 56, 8), memcpy(&xr, x + 40, 8);
    CHECK(xn == 3 && xm == 0100644 && xs == 12345 && xb == 4096 && xr == 7 && x[88] == 0x55, "struct stat fields in x86-64's places");
    CHECK(x_syscall(186, 0, 0, 0, 0, 0, 0) == 1000 + 178, "syscall(186) is arm64's 178");

    // imports through the tracing stub: arguments (and a vararg call's %al) kept, the call noted
    long (*f_add)(long, long, long) = (long (*)(long, long, long))x86_import_traced("add3");
    int (*f_sum)(int, ...) = (int (*)(int, ...))x86_import_traced("sum_va");
    CHECK(f_add != (void *)add3 && f_add(1, 2, 3) == 321, "a traced import keeps its arguments");
    CHECK(f_sum(3, 4, 5, 6) == 15, "a traced vararg import works");
    CHECK(ring_pos == 2 && !strcmp(traced_name[(uint32_t)ring[0]], "add3") && !strcmp(traced_name[(uint32_t)ring[1]], "sum_va"), "the ring notes the calls");
    CHECK((uint32_t)(ring[0] >> 32) == this_thread_tag() && this_thread_tag() != 0, "each entry names its thread");
    later_checks();
    so_import_is_data = 1;
    CHECK(x86_import_traced("add3") == (void *)add3, "data imports are not wrapped");
    so_import_is_data = 0;
    // every import of Roblox's that takes a va_list or "...": x86_table's own (the other tables' read an
    // AArch64 va_list, or are this test's stubs) - stage 6 crashed in linux_abi.c's __vsnprintf_chk
    {
        static const char *const va_names[] = { "vsnprintf", "vsprintf", "vasprintf", "vsscanf", "sscanf", "snprintf",
                                                "sprintf", "__vsnprintf_chk", "__vsprintf_chk", "__snprintf_chk",
                                                "__sprintf_chk", "printf", "vprintf" };
        for (size_t i = 0; i < sizeof va_names / sizeof va_names[0]; i++) {
            int in = 0;
            for (size_t j = 0; j < sizeof x86_table / sizeof x86_table[0]; j++) in |= !strcmp(x86_table[j].name, va_names[i]);
            char what[80];
            snprintf(what, sizeof what, "%s comes from x86_table (a native va_list)", va_names[i]);
            CHECK(in, what);
        }
        char out[64];
        int (*schk)(char *, size_t, int, size_t, const char *, ...) =
            (int (*)(char *, size_t, int, size_t, const char *, ...))x86_import("__snprintf_chk");
        CHECK(schk && schk(out, sizeof out, 0, sizeof out, "%d-%s-%.1f", 42, "rbx", 2.5) == 10 && !strcmp(out, "42-rbx-2.5"),
              "__snprintf_chk formats with a native va_list");
        CHECK(vfmt(out, sizeof out, "%s:%ld:%.2f", "a", 7L, 0.25) == 8 && !strcmp(out, "a:7:0.25"),
              "__vsnprintf_chk formats with a native va_list");
    }
    // the wide-character functions: the 32-bit ones (wide32.c) before the console's 16-bit ones
    CHECK(x86_import("wmemchr") == (void *)&fake_wmemchr, "wmemchr comes from wide32 (32-bit wchar_t)");
    // X86Native: arm_call_full's arguments, natively
    {
        const uint64_t x8[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, stk[9] = { 9, 10, 11, 12, 13, 14, 15, 16, 17 };
        const float prec[2] = { 1.5f, 2.5f };
        const uint64_t r2 = x86_native_call((uint64_t)(uintptr_t)touch17, x8, 8, prec, 2, stk, 9);
        int good = r2 == 0xC0FFEE && touch_prec[0] == 1.5f && touch_prec[1] == 2.5f;
        for (int i = 0; i < 17; i++) good &= touch_seen[i] == (uint64_t)i + 1;
        CHECK(good, "x86_native_call: 8 integers, 2 floats and 9 on the stack in their places");
        const uint64_t x2[2] = { 0, 0 };
        const float hz[1] = { 60.0f };
        x86_native_call((uint64_t)(uintptr_t)rate, x2, 2, hz, 1, NULL, 0);
        CHECK(hz_seen == 60, "x86_native_call: a float argument in xmm0");
    }
    droid_x86_game = 1;
    CHECK(x_dlsym(NULL, "vkGetInstanceProcAddr") == (void *)0x1234, "X86Native: vk* through the Vulkan bridge");
    CHECK(x_dlsym(NULL, "add3") == (void *)add3, "X86Native: other names as before");
    droid_x86_game = 0;
    // FreeBSD/PS5 threads inherit parent's sigaltstack: verify a second thread gets its own private stack
    {
        static char shared_alt[X86_ALT];
        stack_t ss = { .ss_sp = shared_alt, .ss_size = sizeof(shared_alt), .ss_flags = 0 };
        stack_t old_ss = { 0 };
        CHECK(sigaltstack(&ss, &old_ss) == 0, "install main altstack");
        x86_alt = NULL;
        x86_alt_main_claimed = 0;
        x86_altstack_here();
        CHECK(x86_alt == (void *)1, "first thread claims pre-installed main altstack");
        // Simulate a second thread that inherited the exact same shared_alt
        x86_alt = NULL;
        x86_altstack_here();
        stack_t cur2 = { 0 };
        CHECK(sigaltstack(NULL, &cur2) == 0 && cur2.ss_sp != shared_alt && x86_alt != NULL && x86_alt != (void *)1,
              "second thread gets its own private sigaltstack instead of sharing parent's");
        x86_altstack_drop();
        sigaltstack(&old_ss, NULL);
    }
    if (fails) return 1;
    printf("test_x86_imports: all checks passed\n");
    return 0;
}
