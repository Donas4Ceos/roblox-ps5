// qr.c — a QR code (byte mode, error correction M, versions 1 to 6: up to 106 bytes) for a short
// text such as a page's address, for the screen. The steps of the standard (ISO/IEC 18004) as
// Project Nayuki's QR Code generator lays them out: the bits, Reed-Solomon codewords per block,
// interleaved; the function patterns; the zigzag placement; the best of the 8 masks.

#include <stdlib.h>
#include <string.h>

#include "qr.h"

static const int ECC_PER_BLOCK[7] = { 0, 10, 16, 26, 18, 24, 16 };
static const int BLOCKS[7] = { 0, 1, 1, 1, 2, 2, 4 };
static const int TOTAL[7] = { 0, 26, 44, 70, 100, 134, 172 }; // all codewords

typedef struct {
    int size;
    uint8_t *m, func[QR_MAX_SIZE * QR_MAX_SIZE];
} grid;

static void set_func(grid *g, int x, int y, int dark) {
    g->m[y * g->size + x] = (uint8_t)(dark != 0);
    g->func[y * g->size + x] = 1;
}

static int gf_mul(int x, int y) {
    int z = 0;
    for (int i = 7; i >= 0; i--) {
        z = (z << 1) ^ ((z >> 7) * 0x11D);
        z ^= ((y >> i) & 1) * x;
    }
    return z & 0xFF;
}
static void rs_divisor(int degree, uint8_t *out) {
    memset(out, 0, (size_t)degree);
    out[degree - 1] = 1;
    int root = 1;
    for (int i = 0; i < degree; i++) {
        for (int j = 0; j < degree; j++) {
            out[j] = (uint8_t)gf_mul(out[j], root);
            if (j + 1 < degree) out[j] ^= out[j + 1];
        }
        root = gf_mul(root, 0x02);
    }
}
static void rs_remainder(const uint8_t *data, int len, const uint8_t *gen, int degree, uint8_t *out) {
    memset(out, 0, (size_t)degree);
    for (int i = 0; i < len; i++) {
        const int factor = data[i] ^ out[0];
        memmove(out, out + 1, (size_t)(degree - 1));
        out[degree - 1] = 0;
        for (int j = 0; j < degree; j++) out[j] ^= (uint8_t)gf_mul(gen[j], factor);
    }
}

static void draw_format(grid *g, int mask) {
    const int data = 0 << 3 | mask; // error correction M: 00
    int rem = data;
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    const int bits = (data << 10 | rem) ^ 0x5412;
#define B(i) ((bits >> (i)) & 1)
    for (int i = 0; i <= 5; i++) set_func(g, 8, i, B(i));
    set_func(g, 8, 7, B(6));
    set_func(g, 8, 8, B(7));
    set_func(g, 7, 8, B(8));
    for (int i = 9; i < 15; i++) set_func(g, 14 - i, 8, B(i));
    for (int i = 0; i < 8; i++) set_func(g, g->size - 1 - i, 8, B(i));
    for (int i = 8; i < 15; i++) set_func(g, 8, g->size - 15 + i, B(i));
#undef B
    set_func(g, 8, g->size - 8, 1); // the dark module
}

static int mask_bit(int mask, int x, int y) {
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}
static void apply_mask(grid *g, int mask) {
    for (int y = 0; y < g->size; y++)
        for (int x = 0; x < g->size; x++)
            if (!g->func[y * g->size + x] && mask_bit(mask, x, y)) g->m[y * g->size + x] ^= 1;
}
// the standard's penalty (its rules 1, 2 and 4; the finder-like rule left out): lower is better
static long penalty(const grid *g) {
    const int n = g->size;
    long p = 0, dark = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int a = 0; a < n; a++) {
            int run = 0, prev = -1;
            for (int b = 0; b < n; b++) {
                const int v = pass ? g->m[b * n + a] : g->m[a * n + b];
                if (v == prev) {
                    if (++run == 5) p += 3;
                    else if (run > 5) p++;
                } else prev = v, run = 1;
            }
        }
    for (int y = 0; y + 1 < n; y++)
        for (int x = 0; x + 1 < n; x++) {
            const int v = g->m[y * n + x];
            if (v == g->m[y * n + x + 1] && v == g->m[(y + 1) * n + x] && v == g->m[(y + 1) * n + x + 1]) p += 3;
        }
    for (int i = 0; i < n * n; i++) dark += g->m[i];
    const long total = (long)n * n;
    const long k = (labs(dark * 20 - total * 10) + total - 1) / total - 1;
    return p + k * 10;
}

int qr_encode(const char *text, uint8_t modules[QR_MAX_SIZE * QR_MAX_SIZE], int *size) {
    const int len = (int)strlen(text);
    int ver = 1;
    while (ver <= 6 && len > ((TOTAL[ver] - ECC_PER_BLOCK[ver] * BLOCKS[ver]) * 8 - 12) / 8) ver++;
    if (ver > 6) return 0;
    const int data_cw = TOTAL[ver] - ECC_PER_BLOCK[ver] * BLOCKS[ver], ecc = ECC_PER_BLOCK[ver], blocks = BLOCKS[ver];
    const int per_block = data_cw / blocks;

    // the bits: byte mode, the count, the bytes, a terminator, then the pad bytes
    uint8_t data[128] = { 0 };
    int bit = 0;
#define PUT(v, n)                                                                                                  \
    for (int i_ = (n)-1; i_ >= 0; i_--, bit++)                                                                     \
        if (((v) >> i_) & 1) data[bit >> 3] |= (uint8_t)(0x80 >> (bit & 7));
    PUT(4, 4);
    PUT(len, 8);
    for (int i = 0; i < len; i++) PUT((unsigned char)text[i], 8);
#undef PUT
    const int cap = data_cw * 8;
    bit += cap - bit < 4 ? cap - bit : 4;
    bit = (bit + 7) & ~7;
    for (int pad = 0xEC; bit < cap; bit += 8, pad ^= 0xEC ^ 0x11) data[bit >> 3] = (uint8_t)pad;

    // each block's error correction, then the codewords interleaved
    uint8_t gen[32], ecc_out[4][32], all[180];
    rs_divisor(ecc, gen);
    for (int b = 0; b < blocks; b++) rs_remainder(data + b * per_block, per_block, gen, ecc, ecc_out[b]);
    int k = 0;
    for (int i = 0; i < per_block; i++)
        for (int b = 0; b < blocks; b++) all[k++] = data[b * per_block + i];
    for (int i = 0; i < ecc; i++)
        for (int b = 0; b < blocks; b++) all[k++] = ecc_out[b][i];

    // the function patterns
    grid g;
    g.size = ver * 4 + 17;
    g.m = modules;
    memset(modules, 0, QR_MAX_SIZE * QR_MAX_SIZE);
    memset(g.func, 0, sizeof(g.func));
    const int n = g.size;
    for (int i = 0; i < n; i++) set_func(&g, 6, i, i % 2 == 0), set_func(&g, i, 6, i % 2 == 0);
    const int fc[3][2] = { { 3, 3 }, { n - 4, 3 }, { 3, n - 4 } };
    for (int f = 0; f < 3; f++)
        for (int dy = -4; dy <= 4; dy++)
            for (int dx = -4; dx <= 4; dx++) {
                const int x = fc[f][0] + dx, y = fc[f][1] + dy;
                const int d = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
                if (x >= 0 && x < n && y >= 0 && y < n) set_func(&g, x, y, d != 2 && d != 4);
            }
    if (ver >= 2)
        for (int dy = -2; dy <= 2; dy++)
            for (int dx = -2; dx <= 2; dx++) {
                const int d = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
                set_func(&g, n - 7 + dx, n - 7 + dy, d != 1);
            }
    draw_format(&g, 0); // (its places kept; the mask's own bits later)

    // the codewords, zigzag from the bottom right (column 6, the timing pattern, skipped)
    int i = 0;
    for (int right = n - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < n; vert++)
            for (int j = 0; j < 2; j++) {
                const int x = right - j, upward = ((right + 1) & 2) == 0;
                const int y = upward ? n - 1 - vert : vert;
                if (!g.func[y * n + x] && i < TOTAL[ver] * 8) {
                    modules[y * n + x] = (all[i >> 3] >> (7 - (i & 7))) & 1;
                    i++;
                }
            }
    }

    // the mask with the lowest penalty
    int best = 0;
    long best_p = -1;
    for (int mask = 0; mask < 8; mask++) {
        apply_mask(&g, mask);
        draw_format(&g, mask);
        const long p = penalty(&g);
        if (best_p < 0 || p < best_p) best_p = p, best = mask;
        apply_mask(&g, mask); // (undone: XOR)
    }
    apply_mask(&g, best);
    draw_format(&g, best);
    *size = n;
    return 1;
}
