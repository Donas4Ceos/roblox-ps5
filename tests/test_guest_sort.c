// tools/guest/sort.c (the qsort / bsearch the game runs as ARM code), built for the host and
// checked against libc's qsort: many sizes, element widths, duplicates, sorted and reversed input.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../tools/guest/sort.c" // (its size_t: the same unsigned long as here)

static size_t W; // the element width the comparison looks at (its first 4 bytes: a key)
static long ncmp;
static int cmp_key(const void *a, const void *b) {
    ncmp++;
    int32_t x, y;
    memcpy(&x, a, 4);
    memcpy(&y, b, 4);
    return x < y ? -1 : x > y;
}
static int fails;
static void check(int cond, const char *what, size_t n, size_t w, int kind) {
    if (!cond && fails++ < 10) printf("FAIL: %s (n %zu, width %zu, kind %d)\n", what, n, w, kind);
}
int main(void) {
    static const size_t widths[] = { 4, 8, 12, 16, 24, 5 };
    srand(7);
    for (size_t wi = 0; wi < sizeof widths / sizeof widths[0]; wi++) {
        W = widths[wi];
        for (size_t n = 0; n <= 3000; n = n < 40 ? n + 1 : n * 3 / 2) {
            for (int kind = 0; kind < 5; kind++) {
                unsigned char *a = malloc(n * W + 1), *b = malloc(n * W + 1);
                for (size_t i = 0; i < n; i++) {
                    int32_t k = kind == 0 ? rand() : kind == 1 ? rand() % 4 : kind == 2 ? (int32_t)i : kind == 3 ? (int32_t)(n - i) : 5;
                    memcpy(a + i * W, &k, 4);
                    for (size_t j = 4; j < W; j++) a[i * W + j] = (unsigned char)rand();
                }
                memcpy(b, a, n * W);
                qsort(b, n, W, cmp_key);
                ncmp = 0;
                guest_qsort(a, n, W, cmp_key);
                int ok = 1;
                for (size_t i = 0; i < n && ok; i++) ok = memcmp(a + i * W, b + i * W, 4) == 0;
                check(ok, "sorted keys differ from libc's", n, W, kind);
                // the same elements (a permutation): sum of all bytes kept
                unsigned long sa = 0, sb = 0;
                for (size_t i = 0; i < n * W; i++) sa += a[i], sb += b[i];
                check(sa == sb, "bytes lost or duplicated", n, W, kind);
                check(n < 64 || ncmp < (long)(n * 64), "too many comparisons", n, W, kind);
                for (size_t i = 0; i < n; i += 1 + n / 17) { // bsearch finds every key, and not a missing one
                    void *f = guest_bsearch(a + i * W, a, n, W, cmp_key);
                    check(f && memcmp(f, a + i * W, 4) == 0, "bsearch missed a key", n, W, kind);
                }
                int32_t missing = -1;
                check(guest_bsearch(&missing, a, n, W, cmp_key) == NULL, "bsearch found a missing key", n, W, kind);
                free(a);
                free(b);
            }
        }
    }
    if (fails) return 1;
    printf("test_guest_sort: all checks passed\n");
    return 0;
}
