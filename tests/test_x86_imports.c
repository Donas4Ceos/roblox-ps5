// src/x86_imports.c on the host (x86-64): its setjmp / longjmp, the system-call fixup (a "mov $186,
// %eax; syscall" in code made here, called after the fixup) and the struct stat conversion.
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
void *so_sym(so_module *m, const char *name) { (void)m, (void)name; return NULL; }
void *linux_abi_resolve(const char *name) { (void)name; return NULL; }
int droid_system_property_get(const char *n, char *v) { (void)n; v[0] = 0; return 0; }
long droid_arm64_syscall(long n, long a, long b, long c, long d, long e, long f) { (void)a, (void)b, (void)c, (void)d, (void)e, (void)f; return 1000 + n; }
int droid_epoll_ctl(int epfd, int op, int fd, const void *ev) { (void)epfd, (void)op, (void)fd, (void)ev; return 0; }
int droid_epoll_wait(int epfd, void *out, int max, int timeout_ms) { (void)epfd, (void)out, (void)max, (void)timeout_ms; return 0; }
#include "../src/x86_imports.c"

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static void *jb[16];
static int depth(int n) {
    if (n == 0) x86_longjmp(jb, 7);
    return depth(n - 1) + 1;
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
    if (fails) return 1;
    printf("test_x86_imports: all checks passed\n");
    return 0;
}
