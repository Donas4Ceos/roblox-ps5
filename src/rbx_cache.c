// Clean, disposable read copies. Never evict dirty downloads from bionic_shim.
// Each open gets a private seekable descriptor, including simultaneous readers.
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rbx_cache.h"

#ifndef RBX_TEST
int shm_open(const char *, int, mode_t);
#define ANON_FD() shm_open((const char *)1, O_RDWR, 0600)
#endif
int64_t sceKernelGetDirectMemorySize(void);
int sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t *, size_t *);
void droid_log(const char *, ...);
int droid_tool(const char *);
void droid_trim_title_heap(void);

#define MB ((size_t)1 << 20)
#define SLOTS 16384
#define MAX_COPY (12 * MB)
typedef struct {
    char *key;
    unsigned char *data;
    size_t len;
    uint64_t age;
    struct stat st;
} entry;
static entry cache[SLOTS];
static uint64_t hashes[SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t age, generation = 1;
static size_t resident, limit;
static unsigned hits, misses, evicted;
static int enabled;

static int wanted(const char *p) {
    if (!__atomic_load_n(&enabled, __ATOMIC_RELAXED) || !p) return 0;
    const char *s = strstr(p, "/rbx-storage/");
    if (s) s += sizeof("/rbx-storage/") - 1;
    else if ((s = strstr(p, "/rbx-storage-sc/"))) s += sizeof("/rbx-storage-sc/") - 1;
    else return strstr(p, "/app_assets/android/") != NULL;
    // Only content-addressed objects. Exclude temporary files and mutable indexes.
    const char *hex = "0123456789abcdefABCDEF";
    return strspn(s, hex) == 2 && s[2] == '/' && strspn(s+3, hex) == 32 && !s[35];
}
static uint64_t path_hash(const char *s) {
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) h = (h ^ *p) * 1099511628211ull;
    return h ? h : 1;
}
static void drop(entry *e) {
    const int idx = (int)(e - cache);
    resident -= e->len;
    free(e->key);
    free(e->data);
    e->key = NULL;
    hashes[idx] = 0;
    e->data = NULL;
    e->len = 0;
    evicted++;
}
static entry *lookup(const char *path) {
    const uint64_t h = path_hash(path);
    for (int i = 0; i < SLOTS; i++)
        if (hashes[i] == h && cache[i].key && !strcmp(cache[i].key, path)) return &cache[i];
    return NULL;
}
static entry *oldest(void) {
    entry *e = NULL;
    for (int i = 0; i < SLOTS; i++)
        if (cache[i].key && (!e || cache[i].age < e->age)) e = cache + i;
    return e;
}
static void trim(size_t budget) {
    while (resident > budget) drop(oldest());
}
void rbx_cache_forget(const char *path) {
    if (!wanted(path)) return;
    pthread_mutex_lock(&lock);
    generation++;
    entry *e = lookup(path);
    if (e) drop(e);
    pthread_mutex_unlock(&lock);
}
int rbx_cache_stat(const char *path, struct stat *st) {
    if (!wanted(path)) return 0;
    pthread_mutex_lock(&lock);
    entry *e = lookup(path);
    int found = e && e->st.st_mode;
    if (found) *st = e->st;
    pthread_mutex_unlock(&lock);
    return found;
}
static int snapshot(const void *data, size_t n) {
    int fd = ANON_FD();
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)n)) { close(fd); return -1; }
    const unsigned char *p = (const unsigned char *)data;
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, p + done, n - done);
        if (w <= 0) { close(fd); return -1; }
        done += (size_t)w;
    }
    if (lseek(fd, 0, SEEK_SET) != 0) { close(fd); return -1; }
    return fd;
}
int rbx_cache_fd(const char *path, uint64_t *ticket) {
    *ticket = 0;
    if (!wanted(path)) return -1;
    pthread_mutex_lock(&lock);
    entry *e = lookup(path);
    if (!e) {
        if (limit) *ticket = generation;
        misses++;
        pthread_mutex_unlock(&lock);
        return -1;
    }
    e->age = ++age;
    size_t len = e->len;
    void *copy = malloc(len);
    if (copy) memcpy(copy, e->data, len);
    if (copy) hits++;
    pthread_mutex_unlock(&lock);
    if (!copy) return -1;
    int fd = snapshot(copy, len);
    free(copy);
    return fd;
}
static void insert(const char *path, void *data, size_t len, uint64_t ticket, const struct stat *st) {
    char *key = strdup(path);
    pthread_mutex_lock(&lock);
    if (key && limit >= len && ticket == generation && !lookup(path)) {
        trim(limit - len);
        entry *e = NULL;
        for (int i = 0; i < SLOTS; i++) if (!cache[i].key) { e = cache+i; break; }
        if (!e) { e = oldest(); drop(e); }
        const int idx = (int)(e - cache);
        *e = (entry){ .key = key, .data = data, .len = len, .age = ++age };
        hashes[idx] = path_hash(key);
        if (st) e->st = *st;
        resident += len;
        key = data = NULL;
    }
    pthread_mutex_unlock(&lock);
    free(key);
    free(data);
}
void rbx_cache_fill(const char *path, int fd, uint64_t ticket) {
    struct stat st;
    if (!ticket || fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || st.st_size > (off_t)MAX_COPY) return;
    size_t n = (size_t)st.st_size;
    void *data = malloc(n);
    if (!data || pread(fd, data, n, 0) != (ssize_t)n) { free(data); return; }
    insert(path, data, n, ticket, &st);
}
void rbx_cache_written(const char *path, const void *data, size_t n) {
    if (!n || n > MAX_COPY || !wanted(path)) return;
    pthread_mutex_lock(&lock);
    uint64_t ticket = limit ? generation : 0;
    pthread_mutex_unlock(&lock);
    if (!ticket) return;
    void *copy = malloc(n);
    if (!copy) return;
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_mode = S_IFREG | 0644;
    st.st_nlink = 1;
    st.st_size = (off_t)n;
    st.st_blksize = 4096;
    st.st_blocks = (blkcnt_t)((n + 511) / 512);
    insert(path, memcpy(copy, data, n), n, ticket, &st);
}
void rbx_cache_tick(void) {
    if (!__atomic_load_n(&enabled, __ATOMIC_RELAXED)) return;
    size_t available = 0;
    int64_t offset = 0;
    if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 65536, &offset, &available)) return;
    size_t budget = available >= 4096*MB ? 1024*MB : available >= 3072*MB ? 384*MB : 0;
    static unsigned ticks;
    pthread_mutex_lock(&lock);
    int report = limit != budget || ++ticks % 6 == 0;
    limit = budget;
    trim(limit);
    size_t used = resident;
    unsigned h = hits, m = misses, ev = evicted;
    pthread_mutex_unlock(&lock);
    if (!budget) droid_trim_title_heap();
    if (report) droid_log("rbx-cache: %zu/%zu MiB, direct free %zu MiB, hits %u misses %u evictions %u",
                          used/MB, budget/MB, available/MB, h, m, ev);
}
void rbx_cache_start(void) {
    if (droid_tool("NoRbxCache")) return;
    // Check pread too. Some system versions only support sequential reads on shm.
    int fd = snapshot("rbx", 3);
    char b[3];
    int ok = fd >= 0 && pread(fd, b, 3, 0) == 3 && !memcmp(b, "rbx", 3) &&
             read(fd, b, 3) == 3 && !memcmp(b, "rbx", 3);
    if (fd >= 0) close(fd);
    if (!ok) { droid_log("rbx-cache: anonymous file test failed, using disk"); return; }
    __atomic_store_n(&enabled, 1, __ATOMIC_RELAXED);
    rbx_cache_tick();
}
