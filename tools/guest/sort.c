// qsort and bsearch run as ARM code inside the game (arm_imports.c: sort_in_guest), so each
// comparison is an ARM call to an ARM function instead of a trip from the host into the JIT and
// back. Roblox's sorting threads spent ~60 % of their time in those trips (ArmProf, 5v5,
// 2026-12-11). Built by tools/guest/build.sh into src/guest_sort_code.h - freestanding, no
// calls but the comparison, no data, no relocations. Introsort: median-of-3 quicksort, the
// small side recursed and the big one looped, insertion sort under 12, heapsort past depth.
typedef unsigned long size_t;
typedef int (*cmp_t)(const void *, const void *);

static void swap(char *a, char *b, size_t n) {
    if (a == b) return;
    if (!(((unsigned long)a | (unsigned long)b | n) & 7)) {
        for (size_t i = 0; i < n; i += 8) {
            unsigned long t = *(unsigned long *)(a + i);
            *(unsigned long *)(a + i) = *(unsigned long *)(b + i);
            *(unsigned long *)(b + i) = t;
        }
        return;
    }
    if (!(((unsigned long)a | (unsigned long)b | n) & 3)) {
        for (size_t i = 0; i < n; i += 4) {
            unsigned t = *(unsigned *)(a + i);
            *(unsigned *)(a + i) = *(unsigned *)(b + i);
            *(unsigned *)(b + i) = t;
        }
        return;
    }
    for (size_t i = 0; i < n; i++) {
        char t = a[i];
        a[i] = b[i];
        b[i] = t;
    }
}

static void insertion(char *b, size_t n, size_t sz, cmp_t cmp) {
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(b + (j - 1) * sz, b + j * sz) > 0; j--) swap(b + (j - 1) * sz, b + j * sz, sz);
}

static void sift(char *b, size_t root, size_t n, size_t sz, cmp_t cmp) {
    for (;;) {
        size_t c = 2 * root + 1;
        if (c >= n) return;
        if (c + 1 < n && cmp(b + c * sz, b + (c + 1) * sz) < 0) c++;
        if (cmp(b + root * sz, b + c * sz) >= 0) return;
        swap(b + root * sz, b + c * sz, sz);
        root = c;
    }
}

static void heapsort_(char *b, size_t n, size_t sz, cmp_t cmp) {
    for (size_t i = n / 2; i-- > 0;) sift(b, i, n, sz, cmp);
    for (size_t e = n; e-- > 1;) {
        swap(b, b + e * sz, sz);
        sift(b, 0, e, sz, cmp);
    }
}

static void intro(char *b, size_t n, size_t sz, cmp_t cmp, int depth) {
    while (n > 12) {
        if (depth-- <= 0) {
            heapsort_(b, n, sz, cmp);
            return;
        }
        char *lo = b, *mid = b + (n / 2) * sz, *hi = b + (n - 1) * sz;
        // median of three into lo (the pivot)
        if (cmp(mid, lo) < 0) swap(mid, lo, sz);
        if (cmp(hi, mid) < 0) {
            swap(hi, mid, sz);
            if (cmp(mid, lo) < 0) swap(mid, lo, sz);
        }
        swap(lo, mid, sz); // pivot at b[0]
        // Hoare partition around b[0]
        size_t i = 0, j = n;
        for (;;) {
            do i++; while (i < n && cmp(b + i * sz, b) < 0);
            do j--; while (cmp(b + j * sz, b) > 0);
            if (i >= j) break;
            swap(b + i * sz, b + j * sz, sz);
        }
        swap(b, b + j * sz, sz); // pivot to its place j
        size_t left = j, right = n - j - 1;
        if (left < right) {
            intro(b, left, sz, cmp, depth);
            b += (j + 1) * sz;
            n = right;
        } else {
            intro(b + (j + 1) * sz, right, sz, cmp, depth);
            n = left;
        }
    }
    insertion(b, n, sz, cmp);
}

void guest_qsort(void *base, size_t n, size_t sz, cmp_t cmp) {
    if (n < 2 || !sz) return;
    int depth = 0;
    for (size_t k = n; k; k >>= 1) depth += 2;
    intro((char *)base, n, sz, cmp, depth);
}

void *guest_bsearch(const void *key, const void *base, size_t n, size_t sz, cmp_t cmp) {
    const char *b = (const char *)base;
    while (n > 0) {
        const char *m = b + (n / 2) * sz;
        int c = cmp(key, m);
        if (c == 0) return (void *)m;
        if (c > 0) {
            b = m + sz;
            n -= n / 2 + 1;
        } else {
            n /= 2;
        }
    }
    return 0;
}
