#include <time.h>
#include <stdatomic.h>
// guest_heap.c — the game's heap on direct memory, once the console's small pool runs low.
// A title's malloc (the console's libc) takes its memory from the small "flexible" pool; the
// game's own malloc / new / calloc went there too. Genshin Impact, its download done, loading its
// world (shader warm-up, audio, data): the pool down to ~150 MB, threads refused ("pthread_create
// refused: 22"), its threads stuck in free(), then the end - with GBs of direct memory unused
// (2026-11-29). From the moment the pool is low, the game's new blocks come from a heap of our
// own (dlmalloc, Doug Lea's) on one contiguous range of direct memory; blocks made before stay
// the console's (free / realloc tell them apart by address). Games that never run the pool low
// never use it.

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if __has_include(<ps5platform/heap.h>)
#include <ps5platform/heap.h>
#endif

void droid_log(const char *fmt, ...);
void *droid_heap_reserve(size_t len);         // linux_abi.c: a reserved range (no memory yet)
int droid_heap_commit(void *addr, size_t len); // linux_abi.c: memory for part of it (0: done)
int sceKernelAvailableFlexibleMemorySize(size_t *size);

#define HEAP_RESERVE (40ull << 30) // address space for it (memory only as it grows)
#define HEAP_ON_BELOW (96u << 20) // the console's pool under this: new blocks from here. (256 MB: Genshin Impact
                                  // ended 16 s in, an abort in free() right after it went on - its blocks from
                                  // two heaps don't mix well yet, 2026-11-29; it starts with ~315 MB free)
#define HEAP_BIG_ASK (256u << 10)  // a block this big: the pool looked at now, not only every 64th call

static char *heap_base, *heap_top, *heap_committed;
static volatile int heap_on;
static pthread_mutex_t heap_grow_lock = PTHREAD_MUTEX_INITIALIZER;

// dlmalloc's MORECORE: the range grows contiguously; its memory committed in 2 MB pieces
static void *heap_morecore(intptr_t inc) {
    if (!heap_base) return (void *)-1;
    if (inc == 0) return heap_top;
    if (inc < 0) return (void *)-1; // (never given back: MORECORE_CANNOT_TRIM)
    pthread_mutex_lock(&heap_grow_lock);
    char *old = heap_top, *want = heap_top + inc;
    void *r = (void *)-1;
    if (want <= heap_base + HEAP_RESERVE) {
        if (want > heap_committed) {
            char *to = heap_base + (((size_t)(want - heap_base) + (32u << 20) - 1) & ~(size_t)((32u << 20) - 1)); // 32 MB steps
            if (to > heap_base + HEAP_RESERVE) to = heap_base + HEAP_RESERVE;
            if (droid_heap_commit(heap_committed, (size_t)(to - heap_committed)) == 0) heap_committed = to;
        }
        if (want <= heap_committed) {
            heap_top = want;
            r = old;
        }
    }
    pthread_mutex_unlock(&heap_grow_lock);
    if (r == (void *)-1) {
        static int told;
        if (told++ < 5) droid_log("heap: no more direct memory for the game's heap (%zu MB in it)", (size_t)(heap_top - heap_base) >> 20);
    }
    return r;
}

#define USE_DL_PREFIX 1
#define HAVE_MMAP 0
#define HAVE_MREMAP 0
#define MORECORE heap_morecore
#define MORECORE_CONTIGUOUS 1
#define MORECORE_CANNOT_TRIM 1
#define USE_LOCKS 1
#define USE_SPIN_LOCKS 0 // (a waiting thread sleeps: many game threads at once spun the cores)
#define NO_MALLINFO 1
#define NO_MALLOC_STATS 1
#define DEFAULT_GRANULARITY (2u << 20)
#define DLMALLOC_EXPORT static __attribute__((unused))
#define ABORT abort()
// a free / realloc of something not ours (or freed twice): said and left alone, not the game's end
static void heap_usage_error(const void *p) {
    static int told;
    if (told++ < 20) droid_log("heap: a block it doesn't know given back (%p): left alone", p);
}
#define USAGE_ERROR_ACTION(m, p) heap_usage_error(p)
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wnull-pointer-arithmetic"
#pragma clang diagnostic ignored "-Wexpansion-to-defined"
#endif
#include "dlmalloc/malloc.c"
#ifdef __clang__
#pragma clang diagnostic pop
#endif

// 1: the block is one of ours
int droid_heap_owns(const void *p) {
    return heap_base && (const char *)p >= heap_base && (const char *)p < heap_base + HEAP_RESERVE;
}

// on from the first time the console's pool is seen low (checked now and then, and when its
// malloc fails); never off again
static int heap_want(int malloc_failed, size_t n) {
    if (heap_on) return 1;
    { // tools.txt "GuestHeap": the game's heap of our own from its first block (a test: what the game's own
        // mallocs come to, apart from the console's heap where our code's and the GL driver's live)
        static int always = -1;
        int droid_tool(const char *name); // game_settings.c
        if (always < 0) always = droid_tool("GuestHeap") != 0;
        if (always) malloc_failed = 1;
    }
    static unsigned calls;
    if (!malloc_failed && n < HEAP_BIG_ASK && (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) & 63)) return 0;
    size_t flex = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    if (!malloc_failed && flex >= HEAP_ON_BELOW) return 0;
    pthread_mutex_lock(&heap_grow_lock);
    if (!heap_base) {
        char *b = droid_heap_reserve(HEAP_RESERVE);
        if (b) heap_base = heap_top = heap_committed = b;
    }
    pthread_mutex_unlock(&heap_grow_lock);
    if (!heap_base) {
        static int told;
        if (!told++) droid_log("heap: the console's pool is low (%zu KB) and no range for a heap of our own", flex >> 10);
        return 0;
    }
    if (!heap_on) {
        heap_on = 1;
        droid_log("heap: the console's pool is low (%zu KB free%s): the game's new blocks from direct memory now", flex >> 10,
                  malloc_failed ? ", its malloc refused" : "");
    }
    return 1;
}

// The size a block is given, as Android's malloc (jemalloc) gives it: its size classes (16-byte steps
// to 128, then four a doubling), and a page of its own from 16 KB on. A game may use the rest of a
// class without asking (Genshin Impact's blocks of 0x34 used as 0x40: dlmalloc's exact 0x38 let it
// write over the next block's header, and the next free() of that block failed). Large ones page-
// aligned, as a phone's are: a GC gives whole pages of them back (madvise) without touching others.
static size_t heap_class(size_t n) {
    if (n <= 128) return n ? (n + 15) & ~(size_t)15 : 16;
    int k = 63 - __builtin_clzll((unsigned long long)(n - 1)); // 2^k < n <= 2^(k+1)
    const size_t step = (size_t)1 << (k - 2);               // four classes a doubling
    return (n + step - 1) & ~(step - 1);
}
#define HEAP_PAGE_FROM (16u << 10)
static void *heap_alloc(size_t n) {
    const size_t c = heap_class(n);
    if (c < n) return NULL; // (overflow)
    return c >= HEAP_PAGE_FROM ? dlmemalign(4096, (c + 4095) & ~(size_t)4095) : dlmalloc(c);
}
void *droid_heap_malloc(size_t n, int malloc_failed) { return heap_want(malloc_failed, n) ? heap_alloc(n) : NULL; }
void *droid_heap_calloc(size_t a, size_t b, int malloc_failed) {
    if ((b && a > (size_t)-1 / b) || !heap_want(malloc_failed, a * b)) return NULL;
    void *p = heap_alloc(a * b);
    if (p) memset(p, 0, a * b);
    return p;
}
void *droid_heap_memalign(size_t align, size_t n, int malloc_failed) {
    if (!heap_want(malloc_failed, n)) return NULL;
    const size_t c = heap_class(n);
    return dlmemalign(c >= HEAP_PAGE_FROM && align < 4096 ? 4096 : align, c >= HEAP_PAGE_FROM ? (c + 4095) & ~(size_t)4095 : c);
}
void droid_heap_free(void *p) { dlfree(p); }
void *droid_heap_realloc(void *p, size_t n) {
    if (!n) {
        dlfree(p);
        return NULL;
    }
    const size_t have = dlmalloc_usable_size(p);
    if (have >= n && have <= n * 2 + 256) return p; // (fits: as it is)
    void *q = heap_alloc(n);
    if (!q) return NULL;
    memcpy(q, p, have < n ? have : n);
    dlfree(p);
    return q;
}
size_t droid_heap_usable_size(void *p) { return dlmalloc_usable_size(p); }
int droid_heap_is_on(void) { return heap_on; }

// a line for the speed report (every 5 s): the console's two pools and this heap
int sceKernelAvailableDirectMemorySize(int64_t start, int64_t end, size_t align, int64_t *at, size_t *size);
int64_t sceKernelGetDirectMemorySize(void);
// The memory the game uses, in KB (Android's Debug.MemoryInfo.getTotalPss: Unreal's
// "unreal.getUsedMemory"): the direct memory taken since the start (the game's, its JIT's, the GPU
// driver's) and the flexible pool's. Measured, not a fixed answer.
// ---- every direct memory allocation in the title, by who asked (linked with --wrap in
// title/build-title.sh): ours and the GL driver's, those still held said in the memory report. No
// malloc, no pthread lock here: the console's own start-up code may allocate before either works
// (a first version with them stopped the title before its first log line, 2026-11-29).
int __real_sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t align, int type, int64_t *phys);
int __real_sceKernelReleaseDirectMemory(int64_t start, size_t len);
#define DMW_SLOTS (1u << 17)
typedef struct { int64_t phys; size_t len; uintptr_t caller; } dmw_entry;
static dmw_entry dmw[DMW_SLOTS];
static volatile int dmw_spin;
static void dmw_lock(void) {
    while (__atomic_exchange_n(&dmw_spin, 1, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
}
static void dmw_unlock(void) { __atomic_store_n(&dmw_spin, 0, __ATOMIC_RELEASE); }
static size_t dmw_h(int64_t p) { return (size_t)((((uint64_t)p >> 14) * 0x9E3779B97F4A7C15ull) >> 47) & (DMW_SLOTS - 1); }
int __wrap_sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t align, int type, int64_t *phys) {
    const int rc = __real_sceKernelAllocateDirectMemory(start, end, len, align, type, phys);
    if (rc == 0 && phys) {
        const uintptr_t caller = (uintptr_t)__builtin_return_address(0);
        dmw_lock();
        size_t h = dmw_h(*phys);
        for (size_t n = 0; n < DMW_SLOTS && dmw[h].len; n++) h = (h + 1) & (DMW_SLOTS - 1);
        dmw[h].phys = *phys, dmw[h].len = len, dmw[h].caller = caller;
        dmw_unlock();
    }
    return rc;
}
int __wrap_sceKernelReleaseDirectMemory(int64_t start, size_t len) {
    const int rc = __real_sceKernelReleaseDirectMemory(start, len);
    dmw_lock();
    size_t h = dmw_h(start);
    for (size_t n = 0; n < DMW_SLOTS && (dmw[h].len || dmw[h].caller); n++, h = (h + 1) & (DMW_SLOTS - 1))
        if (dmw[h].len && dmw[h].phys == start) {
            if (len >= dmw[h].len) dmw[h].len = 0, dmw[h].caller = 1; // (1: gone; probes go on past it)
            else dmw[h].len -= len;                                   // (its start given back: the rest counted)
            break;
        }
    dmw_unlock();
    return rc;
}
static void dmw_report(void) {
    static struct { uintptr_t caller; size_t bytes, n; } top[24];
    int nt = 0;
    size_t all = 0;
    dmw_lock();
    for (size_t i = 0; i < DMW_SLOTS; i++) {
        if (!dmw[i].len) continue;
        all += dmw[i].len;
        int k = 0;
        while (k < nt && top[k].caller != dmw[i].caller) k++;
        if (k == nt) {
            if (nt == 24) continue;
            top[nt].caller = dmw[i].caller, top[nt].bytes = 0, top[nt].n = 0, nt++;
        }
        top[k].bytes += dmw[i].len, top[k].n++;
    }
    dmw_unlock();
    char line[1200];
    size_t at = (size_t)snprintf(line, sizeof line, "memory: direct allocations held %zu MB, by caller (droid_log at %p):", all >> 20,
                                 (void *)(uintptr_t)droid_log);
    for (int round = 0; round < 8 && at + 80 < sizeof line; round++) {
        int best = -1;
        for (int k = 0; k < nt; k++)
            if (top[k].n && (best < 0 || top[k].bytes > top[best].bytes)) best = k;
        if (best < 0) break;
        at += (size_t)snprintf(line + at, sizeof line - at, " %p: %zu MB in %zu;", (void *)top[best].caller, top[best].bytes >> 20,
                               top[best].n);
        top[best].n = 0;
    }
    droid_log("%s", line);
    memset(top, 0, sizeof top);
}

// The direct memory free in all: the console's call says one free piece (the largest, or the first from
// start) - a falling number was the memory in pieces as much as memory in use. Summed piece by piece.
size_t droid_direct_free_total(size_t *largest) {
    const int64_t end = sceKernelGetDirectMemorySize();
    int64_t start = 0, at = 0;
    size_t total = 0, big = 0, sz = 0;
    for (int n = 0; n < 4096 && start < end; n++) {
        sz = 0;
        if (sceKernelAvailableDirectMemorySize(start, end, 0x4000, &at, &sz) != 0 || !sz || at < start) break;
        total += sz;
        if (sz > big) big = sz;
        start = at + (int64_t)sz;
    }
    if (largest) *largest = big;
    return total;
}

// The console's memory for the game, as /proc/meminfo says it (linux_abi.c): all of it (direct + the
// flexible pool) and what is free now
// The three kernel calls below answer the same thing on every open, and Roblox opens
// /proc/self/status 904 times in 10 s (37134 ms of CPU). The totals move slowly, so they are kept
// for a second: DROID_MEM_CACHE_NS=0 turns the cache off.
void droid_mem_totals(size_t *total, size_t *avail) {
    // Counted, not timed: clock_gettime() is a syscall and this runs on every /proc read, with
    // its own counter so this file needs nothing from linux_abi.c. A launch lasts minutes, so
    // refreshing every 4096th call is a thousandth of a second at worst and costs no syscall.
    static unsigned long long when;
    static unsigned long long tick;
    static size_t c_total, c_avail;
    const unsigned long long now = __atomic_add_fetch(&tick, 1, __ATOMIC_RELAXED);
    if (when && now - when < 4096ull) {
        *total = c_total;
        *avail = c_avail;
        return;
    }
    size_t flex = 0, direct = 0;
    long at = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &at, &direct);
    *total = (size_t)sceKernelGetDirectMemorySize() + (448u << 20);
    *avail = direct + flex;
    // Pixel 5 has 8 GB of RAM: the console has more, but a phone doesn't - cap what the game is
    // told so it self-limits its caches (Fortnite reads /proc/meminfo) and the device matches the
    // model we report elsewhere. (test 2026-11-30: the game uses ~10.9 GB during load, so 8 GB capped
    // it near the limit and slowed allocations while the load was worst -> raised to 10 GB)
    if (*total > ((size_t)7682 << 20)) *total = ((size_t)7682 << 20); // the Redmi 24049RN28L MemTotal (7866312 kB)
    if (*avail > *total) *avail = *total;
    // (test) never show a near-zero free: Fortnite streams textures by MemAvailable, its tex pool
    // runs dry and it dies with "Loading is stuck, flush will never finish" (black screen, crash)
    {
        static size_t floor;
        if (!floor) floor = getenv("DROID_FLOOR_MB") ? (size_t)atoi(getenv("DROID_FLOOR_MB")) << 20 : (3072u << 20);
        if (*avail < floor) *avail = floor;
        if (*avail > *total) *avail = *total;
    }
    c_total = *total;
    c_avail = *avail;
    when = now;
}
long droid_mem_used_kb(void) {
    static size_t direct0, flex0;
    size_t flex = 0, direct = 0;
    long at = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &at, &direct);
    if (!direct0) direct0 = sceKernelGetDirectMemorySize(), flex0 = flex + (64u << 20); // (the start's, give or take)
    const size_t used = (direct0 > direct ? direct0 - direct : 0) + (flex0 > flex ? flex0 - flex : 0);
    return (long)(used >> 10);
}

// Shader compilation leaves empty segments in the SDK heap shared with the GPU.
// The native watchdog gives them back before the direct-memory pool runs dry.
void droid_trim_title_heap(void) {
#ifdef PS5_HEAP_TRIM
    const int64_t end = sceKernelGetDirectMemorySize();
    int64_t offset = 0;
    size_t before = 0;
    if (sceKernelAvailableDirectMemorySize(0, end, 0x10000, &offset, &before) != 0 ||
        before >= (2ull << 30))
        return;

    ps5_heap_trim();
    size_t after = 0;
    if (sceKernelAvailableDirectMemorySize(0, end, 0x10000, &offset, &after) == 0 &&
        after > before && after - before >= (16u << 20))
        droid_log("memory: title heap trim, direct free %zu -> %zu MB", before >> 20, after >> 20);
#endif
}

void droid_memory_report(void) {
    { // (once: the UdpEcho test, tools.txt)
        static int started;
        if (!started++) {
            void net_udp_echo_test(void); // net_shim.c
            net_udp_echo_test();
        }
    }
    { // (at most once every 4 s: Unity's host and the GL bridge both say it)
        static struct timespec last;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (last.tv_sec && now.tv_sec - last.tv_sec < 4) return;
        last = now;
    }
    void droid_udp_report(void); // net_shim.c: UDP traffic per socket
    droid_udp_report();
    { // (every 20 s: who holds the direct memory)
        static int calls;
        if (calls++ % 4 == 0) dmw_report();
    }
    { // Android's low-memory warning (onLowMemory: native_app_glue's APP_CMD_LOW_MEMORY) when the
        // console's memory is low: the game empties its caches, as on a phone. Never sent before -
        // Fortnite filled every byte, then its next mmap failed and it aborted (2026-11-29).
        size_t f = 0, d = 0;
        long at = 0;
        sceKernelAvailableFlexibleMemorySize(&f);
        sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &at, &d);
        static struct timespec last_warn;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        // fire earlier than the old 1536 MB threshold: the game used to climb to ~12.6 GB (only a
        // few MB free) before the warning hit and it OOM'd; give it headroom so it empties its
        // caches while there is still room to spare
        if (d < (4096u << 20) && (!last_warn.tv_sec || now.tv_sec - last_warn.tv_sec >= 20)) {
            last_warn = now;
            void droid_activity_low_memory(void); // native_activity.c
            droid_log("memory: low (direct %zu MB free): the game told (onLowMemory)", d >> 20);
            droid_activity_low_memory();
        }
    }
    size_t flex = 0, direct = 0;
    int64_t at = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &at, &direct);
    int droid_files_open(int *most); // bionic_shim.c
    int most = 0;
    const int files = droid_files_open(&most);
    int droid_fd_count(void), droid_fd_highest(void); // linux_abi.c
    char dm[320], glm_txt[400];
    void droid_dmap_report(char *out, size_t room); // linux_abi.c
    droid_dmap_report(dm, sizeof dm);
    void droid_gl_mem_report(char *out, size_t room); // gles_bridge.c: what the game made on the GPU
    droid_gl_mem_report(glm_txt, sizeof glm_txt);
    size_t big_piece = 0;
    const size_t free_all = droid_direct_free_total(&big_piece);
    droid_log("memory: flexible free %zu MB, direct free %zu MB (in all %zu MB, largest piece %zu MB); heap on direct memory: %s, %zu MB; %s; %s; FILEs open %d (most %d); fds open %d (highest %d)",
              flex >> 20, direct >> 20, free_all >> 20, big_piece >> 20, heap_on ? "on" : "off", heap_base ? (size_t)(heap_committed - heap_base) >> 20 : (size_t)0,
              dm, glm_txt, files, most, droid_fd_count(), droid_fd_highest());
}
