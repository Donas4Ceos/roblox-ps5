// arm_imports.c — what an ARM64 library gets for its imports. Functions are
// "svc #n" thunks into the same PS5 code an x86-64 game uses (arm_cpu.cpp
// moves the registers); only calls that pass a va_list, or hand back a
// function pointer, need an ARM version here.

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sched.h>
#include <unistd.h>
#include <time.h>

#include "FalsoJNI.h"
#include "droid_locale.h"
#include "java_layer.h"

#include "android_shim.h"
#include "arm_cpu.h"
#include "arm_modules.h"
void thread_place_named(pthread_t t, const char *name); // thread_place.c

void *bionic_resolve(const char *name);
void *linux_abi_resolve(const char *name);

int droid_arm_game;
int droid_game_cpus(void); // linux_abi.c: settings.txt cpus=N
int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap);

// ---- an ARM64 va_list read the way va_arg reads it --------------------------

typedef struct {
    uint64_t stack, gr_top, vr_top;
    int32_t gr_offs, vr_offs;
} arm_va;

static uint64_t arm_next_gp(arm_va *a) {
    uint64_t v;
    if (a->gr_offs < 0) {
        memcpy(&v, (const void *)(a->gr_top + a->gr_offs), 8);
        a->gr_offs += 8;
    } else {
        memcpy(&v, (const void *)a->stack, 8);
        a->stack += 8;
    }
    return v;
}

static uint64_t arm_next_fp(arm_va *a) {
    uint64_t v;
    if (a->vr_offs < 0) {
        memcpy(&v, (const void *)(a->vr_top + a->vr_offs), 8);
        a->vr_offs += 16;
    } else {
        memcpy(&v, (const void *)a->stack, 8);
        a->stack += 8;
    }
    return v;
}

static double u64_to_double(uint64_t v) {
    double d;
    memcpy(&d, &v, 8);
    return d;
}

// ---- ... rebuilt as an x86-64 va_list (layout of struct __va_list_tag) ------

#define X86_MAX_OVER 256 // (GTA San Andreas: an sscanf of 70+ fields)

typedef struct {
    uint32_t gp_offset, fp_offset;
    void *overflow_arg_area;
    void *reg_save_area;
    uint64_t save[6 + 16]; // rdi..r9, then xmm0-7 (16 bytes each)
    uint64_t over[X86_MAX_OVER];
    int ngp, nfp, nover;
} x86_va;

static void push_gp(x86_va *x, uint64_t v) {
    if (x->ngp < 6) x->save[x->ngp++] = v;
    else if (x->nover < X86_MAX_OVER) x->over[x->nover++] = v;
}

static void push_fp(x86_va *x, uint64_t v) {
    if (x->nfp < 8) {
        x->save[6 + 2 * x->nfp] = v;
        x->save[6 + 2 * x->nfp + 1] = 0;
        x->nfp++;
    } else if (x->nover < X86_MAX_OVER) {
        x->over[x->nover++] = v;
    }
}

// The format string says which class each argument is: move them across in order.
static struct __va_list_tag *convert(x86_va *x, const char *fmt, const void *arm_ap, int scan) {
    arm_va a;
    memcpy(&a, arm_ap, sizeof(a));
    memset(x, 0, sizeof(*x));
    for (const char *p = fmt; p && *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        if (scan) {
            int suppress = *p == '*';
            if (suppress) p++;
            while (*p >= '0' && *p <= '9') p++;
            while (*p && strchr("hlLjztq", *p)) p++;
            if (*p == '[') {
                p++;
                if (*p == '^') p++;
                if (*p == ']') p++;
                while (*p && *p != ']') p++;
            }
            if (!*p) break;
            if (!suppress) push_gp(x, arm_next_gp(&a)); // every scanf argument is a pointer
            continue;
        }
        while (*p && strchr("-+ #0'", *p)) p++;
        if (*p == '*') { push_gp(x, arm_next_gp(&a)); p++; }
        else while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') {
            p++;
            if (*p == '*') { push_gp(x, arm_next_gp(&a)); p++; }
            else while (*p >= '0' && *p <= '9') p++;
        }
        while (*p && strchr("hlLjztq", *p)) p++;
        if (!*p) break;
        if (strchr("fFeEgGaA", *p)) push_fp(x, arm_next_fp(&a));
        else if (strchr("diouxXcCsSpn", *p)) push_gp(x, arm_next_gp(&a));
        else break;
    }
    x->gp_offset = 0;
    x->fp_offset = 48;
    x->overflow_arg_area = x->over;
    x->reg_save_area = x->save;
    return (struct __va_list_tag *)x;
}

// ---- the va_list calls, ARM side --------------------------------------------

static int arm_vsnprintf(char *buf, size_t n, const char *fmt, const void *ap) {
    x86_va x;
    return vsnprintf(buf, n, fmt, convert(&x, fmt, ap, 0));
}

int arm_vsnprintf_entry(char *buf, size_t n, const char *fmt, const void *ap) {
    return arm_vsnprintf(buf, n, fmt, ap);
}

static int arm_vsprintf(char *buf, const char *fmt, const void *ap) {
    x86_va x;
    return vsprintf(buf, fmt, convert(&x, fmt, ap, 0));
}

static int arm_vasprintf(char **out, const char *fmt, const void *ap) {
    x86_va x;
    return vasprintf(out, fmt, convert(&x, fmt, ap, 0));
}

static int arm_vprintf(const char *fmt, const void *ap) {
    x86_va x;
    return vprintf(fmt, convert(&x, fmt, ap, 0));
}

static int arm_vfprintf(FILE *f, const char *fmt, const void *ap) {
    // bionic's vfprintf: stdout/stderr go to android.log
    static int (*real)(FILE *, const char *, va_list);
    if (!real) real = (int (*)(FILE *, const char *, va_list))bionic_resolve("vfprintf");
    x86_va x;
    return real(f, fmt, convert(&x, fmt, ap, 0));
}

// the format with C99's z / t / j length modifiers as l (the PS5's scanf has none of them)
static const char *scan_fmt_lp64(const char *fmt, char *buf, size_t room) {
    if (!fmt || !strpbrk(fmt, "ztj")) return fmt;
    size_t o = 0;
    for (const char *p = fmt; *p && o + 1 < room; p++) {
        buf[o++] = *p;
        if (*p != '%') continue;
        if (p[1] == '%') { if (o + 1 < room) buf[o++] = *++p; continue; }
        while (p[1] && o + 1 < room && (p[1] == '*' || (p[1] >= '0' && p[1] <= '9'))) buf[o++] = *++p;
        while (p[1] && o + 1 < room && strchr("hlLjztq", p[1])) {
            p++;
            buf[o++] = (*p == 'z' || *p == 't' || *p == 'j') ? 'l' : *p;
        }
    }
    buf[o] = 0;
    return buf;
}
// ---- sscanf as bionic's, not the console's (own_scanf: patch_own_scanf.py) --------------------
// own_scanf.h — sscanf for ARM code, read the way bionic's (FreeBSD's) vfscanf reads a string.
//
// The console's own scanf is a C90 one: it has no hh / ll / j / z / t length modifiers (Roblox's
// "%zu %zu %zu" over /proc/self/statm matched nothing; its rbxthumb parser "type=%[^&]&id=%lld&w=%d&h=%d"
// never got its 4 fields: every thumbnail "Error parsing batch thumbnail request, invalid format").
// Android code is written for bionic's, so the ARM side gets this one: every C99 length modifier,
// scansets, %n, '*', widths, %i's prefixes, and long double as ARM64's 128-bit IEEE quad.
//
// The destinations come one by one from next(ctx) (an ARM va_list in the engine).


enum { OSC_INT, OSC_CHAR, OSC_SHORT, OSC_LONG, OSC_LDBL };

static int osc_space(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static void osc_store_int(void *p, int len, unsigned long long v) {
    switch (len) {
    case OSC_CHAR: { uint8_t x = (uint8_t)v; memcpy(p, &x, 1); break; }
    case OSC_SHORT: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
    case OSC_INT: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; }
    default: { uint64_t x = (uint64_t)v; memcpy(p, &x, 8); break; } // (l, ll, j, z, t, q: 64-bit on ARM64)
    }
}

// a double as ARM64's long double (IEEE binary128, little-endian: the low 64 bits first)
static void osc_store_quad(void *p, double d) {
    uint64_t b, hi, lo;
    memcpy(&b, &d, 8);
    const uint64_t sign = b >> 63, exp = (b >> 52) & 0x7ff;
    uint64_t frac = b & ((1ull << 52) - 1);
    if (exp == 0 && frac == 0) {
        hi = sign << 63;
        lo = 0;
    } else if (exp == 0x7ff) {
        hi = (sign << 63) | (0x7fffull << 48) | (frac >> 4);
        lo = frac << 60;
    } else {
        uint64_t e;
        if (exp == 0) { // a subnormal double is a normal quad
            int shift = 0;
            while (!(frac & (1ull << 52))) {
                frac <<= 1;
                shift++;
            }
            frac &= (1ull << 52) - 1;
            e = (uint64_t)(1 - 1023 + 16383 - shift);
        } else {
            e = exp - 1023 + 16383;
        }
        hi = (sign << 63) | (e << 48) | (frac >> 4);
        lo = frac << 60;
    }
    memcpy(p, &lo, 8);
    memcpy((char *)p + 8, &hi, 8);
}

// FreeBSD's parse_int: the longest prefix that is an integer in this base (0: %i, by its prefix).
// Its characters go to buf; returns how many, 0 = no number here (a matching failure).
static int osc_collect_int(const char *s, int width, int *base, int pfx_ok, char *buf, int room) {
    enum { SIGNOK = 1, NDIGITS = 2, NZDIGITS = 4, PFXOK = 8, HAVESIGN = 16 };
    int flags = SIGNOK | NDIGITS | NZDIGITS | (pfx_ok ? PFXOK : 0);
    int n = 0;
    if (width <= 0 || width > room - 1) width = room - 1;
    for (; n < width && s[n]; n++) {
        const int c = (unsigned char)s[n];
        if (c == '0') {
            if (*base == 0) {
                *base = 8;
                flags |= PFXOK;
            }
            if (flags & NZDIGITS) flags &= ~(SIGNOK | NZDIGITS | NDIGITS);
            else flags &= ~(SIGNOK | PFXOK | NDIGITS);
        } else if (c >= '1' && c <= '7') {
            if (*base == 0) *base = 10;
            flags &= ~(SIGNOK | PFXOK | NDIGITS);
        } else if (c == '8' || c == '9') {
            if (*base == 0) *base = 10;
            if (*base <= 8) break;
            flags &= ~(SIGNOK | PFXOK | NDIGITS);
        } else if ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            if (*base <= 10) break;
            flags &= ~(SIGNOK | PFXOK | NDIGITS);
        } else if (c == '+' || c == '-') {
            if (!(flags & SIGNOK)) break;
            flags &= ~SIGNOK;
            flags |= HAVESIGN;
        } else if (c == 'x' || c == 'X') {
            if (!(flags & PFXOK) || n != 1 + !!(flags & HAVESIGN)) break;
            *base = 16;
            flags &= ~PFXOK;
        } else {
            break;
        }
        buf[n] = (char)c;
    }
    if (flags & NDIGITS) return 0; // (only a sign, or nothing)
    if (buf[n - 1] == 'x' || buf[n - 1] == 'X') n--; // ([sign] 0 x: the 0 is the number)
    buf[n] = 0;
    if (*base == 0) *base = 10;
    return n;
}

typedef void *(*osc_next_fn)(void *ctx);

static int own_vsscanf(const char *str, const char *fmt, osc_next_fn next, void *ctx) {
    const unsigned char *s = (const unsigned char *)str;
    const unsigned char *f = (const unsigned char *)fmt;
    int nassigned = 0, nconversions = 0;
    char buf[520];
    if (!s || !f) return -1;
    while (*f) {
        if (osc_space(*f)) { // whitespace in the format: any amount (none too) in the input
            while (osc_space(*f)) f++;
            while (osc_space(*s)) s++;
            continue;
        }
        if (*f != '%' || f[1] == '%') { // an ordinary character (or %%) must match
            const int c = *f == '%' ? (f += 2, '%') : *f++;
            if (!*s) goto input_failure;
            if (*s != c) return nassigned;
            s++;
            continue;
        }
        f++;
        int suppress = 0, width = 0, len = OSC_INT, ldbl = 0;
        if (*f == '*') {
            suppress = 1;
            f++;
        }
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        for (;;) { // length
            if (*f == 'h') {
                len = f[1] == 'h' ? (f++, OSC_CHAR) : OSC_SHORT;
                f++;
            } else if (*f == 'l') {
                len = OSC_LONG;
                if (f[1] == 'l') f++;
                f++;
            } else if (*f == 'j' || *f == 'z' || *f == 't' || *f == 'q') {
                len = OSC_LONG;
                f++;
            } else if (*f == 'L') {
                len = OSC_LONG;
                ldbl = 1;
                f++;
            } else {
                break;
            }
        }
        const int conv = *f;
        if (!conv) return nassigned;
        f++;
        if (conv == 'n') {
            nconversions++;
            if (!suppress) osc_store_int(next(ctx), len, (unsigned long long)((const char *)s - str));
            continue;
        }
        if (conv != 'c' && conv != '[') {
            while (osc_space(*s)) s++;
        }
        if (!*s) goto input_failure;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p': {
            int base = conv == 'd' || conv == 'u' ? 10 : conv == 'i' ? 0 : conv == 'o' ? 8 : 16;
            const int pfx = conv == 'x' || conv == 'X' || conv == 'p';
            const int n = osc_collect_int((const char *)s, width, &base, pfx, buf, (int)sizeof buf);
            if (!n) return nassigned;
            s += n;
            if (!suppress) {
                unsigned long long v = conv == 'd' || conv == 'i' ? (unsigned long long)strtoll(buf, NULL, base)
                                                                  : strtoull(buf, NULL, base);
                osc_store_int(next(ctx), conv == 'p' ? OSC_LONG : len, v);
                nassigned++;
            }
            nconversions++;
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            size_t room = sizeof buf - 1, avail = strlen((const char *)s);
            if (width > 0 && (size_t)width < room) room = (size_t)width;
            if (avail < room) room = avail;
            memcpy(buf, s, room);
            buf[room] = 0;
            char *end = buf;
            const double d = strtod(buf, &end);
            if (end == buf) return nassigned;
            s += end - buf;
            if (!suppress) {
                void *p = next(ctx);
                if (ldbl) osc_store_quad(p, d);
                else if (len == OSC_LONG) memcpy(p, &d, 8);
                else {
                    const float x = (float)d;
                    memcpy(p, &x, 4);
                }
                nassigned++;
            }
            nconversions++;
            break;
        }
        case 'c': {
            if (width <= 0) width = 1;
            int n = 0;
            void *p = suppress ? NULL : next(ctx);
            while (n < width && s[n]) {
                if (p) {
                    if (len == OSC_LONG) {
                        const uint32_t w = s[n];
                        memcpy((char *)p + 4 * n, &w, 4);
                    } else {
                        ((char *)p)[n] = (char)s[n];
                    }
                }
                n++;
            }
            s += n;
            if (p) nassigned++;
            nconversions++;
            break;
        }
        case 's': case '[': {
            unsigned char set[256];
            if (conv == '[') {
                int neg = 0;
                if (*f == '^') {
                    neg = 1;
                    f++;
                }
                memset(set, neg, sizeof set);
                const unsigned char *start = f;
                while (*f && (*f != ']' || f == start)) {
                    if (f[1] == '-' && f[2] && f[2] != ']' && f[2] >= *f) { // a range a-z
                        for (int c = *f; c <= f[2]; c++) set[c] = (unsigned char)!neg;
                        f += 3;
                    } else {
                        set[*f++] = (unsigned char)!neg;
                    }
                }
                if (*f == ']') f++;
            } else {
                for (int c = 0; c < 256; c++) set[c] = (unsigned char)!osc_space(c);
            }
            set[0] = 0;
            int n = 0;
            void *p = suppress ? NULL : next(ctx);
            while ((width <= 0 || n < width) && set[s[n]]) {
                if (p) {
                    if (len == OSC_LONG) {
                        const uint32_t w = s[n];
                        memcpy((char *)p + 4 * n, &w, 4);
                    } else {
                        ((char *)p)[n] = (char)s[n];
                    }
                }
                n++;
            }
            if (!n) return nassigned;
            if (p) {
                if (len == OSC_LONG) {
                    const uint32_t z = 0;
                    memcpy((char *)p + 4 * n, &z, 4);
                } else {
                    ((char *)p)[n] = 0;
                }
                nassigned++;
            }
            s += n;
            nconversions++;
            break;
        }
        default:
            return nassigned;
        }
    }
    return nassigned;
input_failure:
    return nconversions ? nassigned : -1;
}

static void *osc_arm_next(void *ctx) { return (void *)(uintptr_t)arm_next_gp((arm_va *)ctx); }
// the first formats and what they gave (not the text read: it may be the player's)
static void scan_note(const char *fmt, int r, const char *str) {
    static const char *seen[40];
    static int nseen;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    int known = 0;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == fmt) known = 1;
    if (!known && nseen < 40) seen[nseen++] = fmt;
    pthread_mutex_unlock(&m);
    if (!known && nseen <= 40) droid_log("sscanf (own): \"%.70s\" -> %d (%zu bytes in)", fmt ? fmt : "", r, str ? strlen(str) : 0);
}
static int arm_vsscanf(const char *str, const char *fmt, const void *ap) {
    (void)scan_fmt_lp64; // (the console's scanf is no longer used here)
    arm_va a;
    memcpy(&a, ap, sizeof(a));
    const int r = own_vsscanf(str, fmt, osc_arm_next, &a);
    scan_note(fmt, r, str);
    return r;
}

// sscanf(str, fmt, ...): its pointers as ARM passed them - x2-x7, then the caller's stack. The
// plain call carried 6 registers and 2 stack words over: GTA San Andreas reads surfinfo.dat lines
// of 30-odd fields, the rest were garbage and sscanf wrote to 0x1260. Read as an ARM va_list
// whose register area is x2-x7 (still the caller's in the JIT during the call)
static int arm_sscanf(const char *str, const char *fmt) {
    uint64_t sp = 0, top = 0, regs[6];
    for (int i = 0; i < 6; i++) regs[i] = arm_guest_reg(2 + i);
    // (the SP even when it is outside the stack we gave this thread - a stack of the game's own: Roblox's
    // thumbnail threads got -1 here, every thumbnail "invalid format"; the stack words are read from sp)
    (void)arm_guest_sp_range(&sp, &top);
    if (!sp) return -1;
    arm_va a = { .stack = sp, .gr_top = (uint64_t)(uintptr_t)(regs + 6), .vr_top = 0, .gr_offs = -48, .vr_offs = 0 };
    x86_va x;
    struct __va_list_tag *v = convert(&x, fmt, &a, 1);
    static int told;
    static const char *last_fmt;
    if (told < 24 && fmt != last_fmt && x.ngp + x.nover > 4) { // each new long format once
        told++;
        last_fmt = fmt;
        droid_log("sscanf: \"%.80s\" with %d pointers (x2 %#llx, stack[0] %#llx, sp %#llx)", fmt, x.ngp + x.nover,
                  (unsigned long long)regs[0], x.nover ? (unsigned long long)x.over[0] : 0ull, (unsigned long long)sp);
    }
    (void)v;
    const int r = own_vsscanf(str, fmt, osc_arm_next, &a);
    scan_note(fmt, r, str);
    return r;
}

// swprintf(buf, n, fmt, ...) with Android's 32-bit wchar_t (wide32.c, WIDE32_GAMES): the wide
// format walked here, each conversion made by the narrow snprintf (%ls / %S: a wide string, %lc /
// %C: a wide character, %s: a narrow one, as C has it), the result back as UTF-32 into buf (n
// characters with its 0; -1 when it doesn't fit, as C's). Its arguments the ARM way: x3-x7,
// v0-v7, then the caller's stack (as arm_sscanf reads them).
static int w32_put_utf8(uint32_t c, char *out) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) { out[0] = (char)(0xC0 | c >> 6); out[1] = (char)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | c >> 12); out[1] = (char)(0x80 | ((c >> 6) & 0x3F)); out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | c >> 18); out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F)); out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}
static int arm_swprintf(uint32_t *buf, size_t n, const uint32_t *fmt) {
    uint64_t sp = 0, top = 0, regs[5], vr[16];
    for (int i = 0; i < 5; i++) regs[i] = arm_guest_reg(3 + i);
    uint64_t arm_guest_vreg(int i); // arm_cpu.cpp: v0-v7's low 64 bits
    for (int i = 0; i < 8; i++) vr[2 * i] = arm_guest_vreg(i), vr[2 * i + 1] = 0;
    // (the SP even when it is outside the stack we gave this thread - a stack of the game's own: Roblox's
    // thumbnail threads got -1 here, every thumbnail "invalid format"; the stack words are read from sp)
    (void)arm_guest_sp_range(&sp, &top);
    if (!sp) return -1;
    arm_va a = { .stack = sp, .gr_top = (uint64_t)(uintptr_t)(regs + 5), .vr_top = (uint64_t)(uintptr_t)(vr + 16),
                 .gr_offs = -40, .vr_offs = -128 };
    static char out[16384];
    size_t o = 0;
    char piece[1024];
#define W_ADD(text, len)                                                                              \
    do {                                                                                              \
        size_t l_ = (len);                                                                            \
        if (o + l_ >= sizeof(out)) l_ = sizeof(out) - 1 - o;                                          \
        memcpy(out + o, (text), l_);                                                                  \
        o += l_;                                                                                      \
    } while (0)
    for (const uint32_t *p = fmt; *p; p++) {
        if (*p != '%') {
            char u[4];
            W_ADD(u, (size_t)w32_put_utf8(*p, u));
            continue;
        }
        if (p[1] == '%') { W_ADD("%", 1); p++; continue; }
        // the narrow spec: flags, width, precision (a '*' takes its number now), length, conversion
        char spec[64] = "%";
        size_t s = 1;
        int precision = -1, longmod = 0;
        p++;
        while (*p && strchr("-+ #0'", (int)*p) && s < 40) spec[s++] = (char)*p++;
        if (*p == '*') { s += (size_t)snprintf(spec + s, sizeof(spec) - s, "%d", (int)arm_next_gp(&a)); p++; }
        else while (*p >= '0' && *p <= '9' && s < 40) spec[s++] = (char)*p++;
        if (*p == '.') {
            spec[s++] = '.';
            p++;
            if (*p == '*') { precision = (int)arm_next_gp(&a); s += (size_t)snprintf(spec + s, sizeof(spec) - s, "%d", precision); p++; }
            else { precision = 0; while (*p >= '0' && *p <= '9' && s < 50) { precision = precision * 10 + (int)(*p - '0'); spec[s++] = (char)*p++; } }
        }
        size_t mod_at = s;
        while (*p && strchr("hlLjztq", (int)*p) && s < 58) {
            if (*p == 'l' || *p == 'j' || *p == 'z' || *p == 't' || *p == 'q') longmod++;
            spec[s++] = (char)*p++;
        }
        if (!*p) break;
        const char conv = (char)*p;
        int len = 0;
        if (strchr("diouxX", conv)) {
            const uint64_t v = arm_next_gp(&a);
            s = mod_at; // the length as "ll" (64 bits from the register) or none (an int)
            if (longmod) { spec[s++] = 'l'; spec[s++] = 'l'; }
            spec[s++] = conv, spec[s] = 0;
            len = longmod ? snprintf(piece, sizeof(piece), spec, (long long)v) : snprintf(piece, sizeof(piece), spec, (int)v);
        } else if (strchr("fFeEgGaA", conv)) {
            spec[mod_at] = conv, spec[mod_at + 1] = 0;
            len = snprintf(piece, sizeof(piece), spec, u64_to_double(arm_next_fp(&a)));
        } else if (conv == 'p') {
            spec[mod_at] = 'p', spec[mod_at + 1] = 0;
            len = snprintf(piece, sizeof(piece), spec, (void *)(uintptr_t)arm_next_gp(&a));
        } else if ((conv == 's' && longmod) || conv == 'S') { // a wide string: UTF-8 (precision in characters)
            const uint32_t *w = (const uint32_t *)(uintptr_t)arm_next_gp(&a);
            char text[sizeof(piece)];
            size_t t = 0;
            for (int k = 0; w && w[k] && (precision < 0 || k < precision) && t + 4 < sizeof(text); k++) t += (size_t)w32_put_utf8(w[k], text + t);
            text[t] = 0;
            char sspec[64];
            memcpy(sspec, spec, mod_at); // width and flags kept, the precision done above
            char *dot = memchr(sspec, '.', mod_at);
            size_t sl = dot ? (size_t)(dot - sspec) : mod_at;
            sspec[sl] = 's', sspec[sl + 1] = 0;
            len = snprintf(piece, sizeof(piece), sspec, text);
        } else if ((conv == 'c' && longmod) || conv == 'C') {
            len = w32_put_utf8((uint32_t)arm_next_gp(&a), piece);
        } else if (conv == 's') {
            spec[mod_at] = 's', spec[mod_at + 1] = 0;
            const char *str = (const char *)(uintptr_t)arm_next_gp(&a);
            len = snprintf(piece, sizeof(piece), spec, str ? str : "(null)");
        } else if (conv == 'c') {
            spec[mod_at] = 'c', spec[mod_at + 1] = 0;
            len = snprintf(piece, sizeof(piece), spec, (int)arm_next_gp(&a));
        } else if (conv == 'n') {
            arm_next_gp(&a); // (not written: no game asked yet)
        } else {
            break;
        }
        if (len > 0) W_ADD(piece, (size_t)len < sizeof(piece) ? (size_t)len : sizeof(piece) - 1);
    }
#undef W_ADD
    out[o] = 0;
    // back to UTF-32
    size_t k = 0;
    for (size_t i = 0; i < o;) {
        unsigned c = (unsigned char)out[i];
        uint32_t v = c;
        int l = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (l > 1) {
            v = c & (0x7F >> l);
            for (int j = 1; j < l && i + (size_t)j < o; j++) v = (v << 6) | ((unsigned char)out[i + (size_t)j] & 0x3F);
        }
        i += (size_t)l;
        if (k + 1 >= n) { if (n) buf[n - 1] = 0; return -1; } // too long: as C's swprintf
        buf[k++] = v;
    }
    if (n) buf[k] = 0;
    static int told;
    if (told++ < 10) droid_log("swprintf: %zu characters", k);
    return (int)k;
}
void *arm_swprintf_fn(void) { return (void *)arm_swprintf; }

static int arm_android_log_vprint(int prio, const char *tag, const char *fmt, const void *ap) {
    x86_va x;
    return __android_log_vprint(prio, tag, fmt, convert(&x, fmt, ap, 0));
}

// ---- calls that hand back function pointers: ARM gets thunks ----------------

static void *arm_egl_get_proc_address(const char *name) {
    void *p = droid_resolve(name);
    if (!p) { // (a game may call what it got without checking: the names it didn't get)
        static int told;
        if (told++ < 60) droid_log("eglGetProcAddress(%s): not here, NULL", name);
    }
    return p ? (void *)arm_thunk(name, p) : NULL;
}

// ---- calls that take guest function pointers: PS5 code gets trampolines -------

typedef int (*cmp_fn)(const void *, const void *);

static void arm_qsort(void *base, size_t n, size_t size, uint64_t cmp) {
    qsort(base, n, size, (cmp_fn)arm_callback(cmp));
}

static void *arm_bsearch(const void *key, const void *base, size_t n, size_t size, uint64_t cmp) {
    return bsearch(key, base, n, size, (cmp_fn)arm_callback(cmp));
}

static int arm_pthread_once(int *once, uint64_t fn) {
    static int (*real)(int *, void (*)(void));
    if (!real) real = (int (*)(int *, void (*)(void)))bionic_resolve("pthread_once");
    return real(once, (void (*)(void))arm_callback(fn));
}

// The game's thread keys: ours, 256 of them (bionic has 128), their values in each thread's
// TLS block (tpidr_el0 - 4096, read and written by the ARM code above). Destructors run when a
// game thread ends (arm_keys_thread_end, from arm_cpu.cpp). DROID_HOST_KEYS=1: the host's keys.
#define GUEST_KEYS 256
static uint64_t key_dtor[GUEST_KEYS];
static unsigned char key_used[GUEST_KEYS];
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;
static int arm_pthread_key_create(pthread_key_t *key, uint64_t dtor) {
    if (getenv("DROID_HOST_KEYS")) return pthread_key_create(key, (void (*)(void *))arm_callback(dtor));
    pthread_mutex_lock(&key_lock);
    for (int k = 0; k < GUEST_KEYS; k++) {
        if (key_used[k]) continue;
        key_used[k] = 1;
        key_dtor[k] = dtor;
        pthread_mutex_unlock(&key_lock);
        void arm_keys_clear(int key); // arm_cpu.cpp: no thread keeps a value of the key's last owner
        arm_keys_clear(k);
        *(int32_t *)key = k; // bionic's pthread_key_t: an int
        return 0;
    }
    pthread_mutex_unlock(&key_lock);
    droid_log("arm: pthread_key_create: all %d keys taken", GUEST_KEYS);
    return EAGAIN;
}
static int arm_pthread_key_delete(int key) {
    if (getenv("DROID_HOST_KEYS")) return pthread_key_delete((pthread_key_t)key);
    if (key < 0 || key >= GUEST_KEYS) return EINVAL;
    pthread_mutex_lock(&key_lock);
    key_used[key] = 0;
    key_dtor[key] = 0;
    pthread_mutex_unlock(&key_lock);
    return 0;
}
// a game thread ends: its keys' destructors, as bionic (values set to 0 first, up to 4 rounds)
void arm_keys_thread_end(uint64_t *values) {
    if (!values || getenv("DROID_HOST_KEYS")) return;
    for (int round = 0; round < 4; round++) {
        int any = 0;
        for (int k = 0; k < GUEST_KEYS; k++) {
            uint64_t v = values[k], d = key_used[k] ? key_dtor[k] : 0;
            if (!v || !d) continue;
            values[k] = 0;
            ((void (*)(void *))arm_callback(d))((void *)v);
            any = 1;
        }
        if (!any) break;
    }
}

static int arm_atexit(uint64_t fn) {
    (void)fn;
    return 0; // the game never exits normally
}

typedef int32_t (*aaudio_data_fn)(void *, void *, void *, int32_t);
void AAudioStreamBuilder_setDataCallback(void *b, aaudio_data_fn cb, void *user);

static void arm_aaudio_set_data_callback(void *b, uint64_t cb, void *user) {
    AAudioStreamBuilder_setDataCallback(b, (aaudio_data_fn)arm_callback(cb), user);
}

int linux_scandir(const char *path, void ***out, void *keep, void *order); // linux_abi.c
static int arm_scandir(const char *path, void ***out, uint64_t keep, uint64_t order) {
    return linux_scandir(path, out, arm_callback(keep), arm_callback(order));
}


// ---- Java (FalsoJNI) for ARM64: the same tables, every entry a thunk ---------------
// Call*MethodV get an ARM va_list: the method's signature (seen at GetMethodID)
// says which argument is which class, so it becomes an x86-64 one.

extern int droid_x86_game; // x86_imports.c: X86Native - the game's code is native x86-64
static struct JNINativeInterface arm_jni_iface;
static JNIEnv arm_env_obj = &arm_jni_iface;
static struct JNIInvokeInterface arm_vm_iface;
static JavaVM arm_vm_obj = &arm_vm_iface;
#define HOST ((const struct JNINativeInterface *)jni)

#define MAX_SIGS 4096
static struct { jmethodID id; const char *sig; } sigs[MAX_SIGS];
static int nsigs;
static pthread_mutex_t sig_lock = PTHREAD_MUTEX_INITIALIZER;

static void remember_sig(jmethodID id, const char *sig) {
    if (!id || !sig) return;
    pthread_mutex_lock(&sig_lock);
    int i;
    for (i = 0; i < nsigs && sigs[i].id != id; i++) {}
    if (i < nsigs) {
        if (strcmp(sigs[i].sig, sig) != 0) sigs[i].sig = strdup(sig);
    } else if (nsigs < MAX_SIGS) {
        sigs[nsigs].id = id;
        sigs[nsigs].sig = strdup(sig);
        nsigs++;
    }
    pthread_mutex_unlock(&sig_lock);
}

static const char *sig_of(jmethodID id) {
    const char *s = NULL;
    pthread_mutex_lock(&sig_lock);
    for (int i = 0; i < nsigs && !s; i++)
        if (sigs[i].id == id) s = sigs[i].sig;
    pthread_mutex_unlock(&sig_lock);
    return s;
}

static struct __va_list_tag *convert_sig(x86_va *x, jmethodID id, const void *arm_ap) {
    arm_va a;
    memcpy(&a, arm_ap, sizeof(a));
    memset(x, 0, sizeof(*x));
    const char *s = sig_of(id);
    if (!s) {
        static int warned;
        if (!warned++) droid_log("java: V call on a method with no known signature");
        for (int i = 0; i < 8; i++) push_gp(x, arm_next_gp(&a));
    } else if ((s = strchr(s, '('))) {
        for (s++; *s && *s != ')';) {
            if (*s == '[' || *s == 'L') {
                while (*s == '[') s++;
                if (*s == 'L') {
                    const char *e = strchr(s, ';');
                    s = e ? e + 1 : s + strlen(s);
                } else if (*s) {
                    s++;
                }
                push_gp(x, arm_next_gp(&a));
                continue;
            }
            if (*s == 'F' || *s == 'D') push_fp(x, arm_next_fp(&a)); // float: promoted to double
            else push_gp(x, arm_next_gp(&a));
            s++;
        }
    }
    x->gp_offset = 0;
    x->fp_offset = 48;
    x->overflow_arg_area = x->over;
    x->reg_save_area = x->save;
    return (struct __va_list_tag *)x;
}

// Our Java layer's methods (java_layer.c) first; FalsoJNI's otherwise. Every form:
// Call<T>Method(...), ...V (an ARM va_list), ...A (jvalue[]); instance, static, nonvirtual.

#define MAX_ARGS 16

static void jv_from_arm(jmethodID m, const void *arm_ap, jvalue *out) {
    char k[MAX_ARGS];
    int n = java_arg_kinds(java_sig(m), k, MAX_ARGS);
    arm_va a;
    memcpy(&a, arm_ap, sizeof(a));
    for (int i = 0; i < n; i++) {
        out[i].j = 0;
        if (k[i] == 'F') out[i].f = (float)u64_to_double(arm_next_fp(&a));
        else if (k[i] == 'D') out[i].d = u64_to_double(arm_next_fp(&a));
        else if (k[i] == 'J' || k[i] == 'L') out[i].j = (jlong)arm_next_gp(&a);
        else out[i].i = (jint)arm_next_gp(&a);
    }
}

static void jv_from_host(jmethodID m, va_list ap, jvalue *out) {
    char k[MAX_ARGS];
    int n = java_arg_kinds(java_sig(m), k, MAX_ARGS);
    for (int i = 0; i < n; i++) {
        out[i].j = 0;
        if (k[i] == 'F') out[i].f = (float)va_arg(ap, double);
        else if (k[i] == 'D') out[i].d = va_arg(ap, double);
        else if (k[i] == 'J') out[i].j = va_arg(ap, jlong);
        else if (k[i] == 'L') out[i].l = va_arg(ap, jobject);
        else out[i].i = va_arg(ap, jint);
    }
}

#define ARM_JNI_T(N, T, F)                                                                           \
    static T arm_Call##N##Method(JNIEnv *e, jobject o, jmethodID m, ...) {                         \
        (void)e;                                                                                     \
        va_list ap;                                                                                  \
        va_start(ap, m);                                                                             \
        T r;                                                                                         \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_host(m, ap, a);                                                                  \
            r = (T)java_call(m, o, a).F;                                                             \
        } else {                                                                                     \
            r = HOST->Call##N##MethodV(&jni, o, m, ap);                                              \
        }                                                                                            \
        va_end(ap);                                                                                  \
        return r;                                                                                    \
    }                                                                                                \
    static T arm_Call##N##MethodV(JNIEnv *e, jobject o, jmethodID m, const void *ap) {               \
        (void)e;                                                                                     \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_arm(m, ap, a);                                                                   \
            return (T)java_call(m, o, a).F;                                                          \
        }                                                                                            \
        x86_va x;                                                                                    \
        return HOST->Call##N##MethodV(&jni, o, m, convert_sig(&x, m, ap));                           \
    }                                                                                                \
    static T arm_Call##N##MethodA(JNIEnv *e, jobject o, jmethodID m, const jvalue *a) {              \
        (void)e;                                                                                     \
        if (java_is_ours(m)) return (T)java_call(m, o, a).F;                                         \
        return HOST->Call##N##MethodA(&jni, o, m, a);                                                \
    }                                                                                                \
    static T arm_CallStatic##N##Method(JNIEnv *e, jclass c, jmethodID m, ...) {                    \
        (void)e;                                                                                     \
        va_list ap;                                                                                  \
        va_start(ap, m);                                                                             \
        T r;                                                                                         \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_host(m, ap, a);                                                                  \
            r = (T)java_call(m, (jobject)c, a).F;                                                    \
        } else {                                                                                     \
            r = HOST->CallStatic##N##MethodV(&jni, c, m, ap);                                        \
        }                                                                                            \
        va_end(ap);                                                                                  \
        return r;                                                                                    \
    }                                                                                                \
    static T arm_CallStatic##N##MethodV(JNIEnv *e, jclass c, jmethodID m, const void *ap) {          \
        (void)e;                                                                                     \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_arm(m, ap, a);                                                                   \
            return (T)java_call(m, (jobject)c, a).F;                                                 \
        }                                                                                            \
        x86_va x;                                                                                    \
        return HOST->CallStatic##N##MethodV(&jni, c, m, convert_sig(&x, m, ap));                     \
    }                                                                                                \
    static T arm_CallStatic##N##MethodA(JNIEnv *e, jclass c, jmethodID m, const jvalue *a) {         \
        (void)e;                                                                                     \
        if (java_is_ours(m)) return (T)java_call(m, (jobject)c, a).F;                                \
        return HOST->CallStatic##N##MethodA(&jni, c, m, a);                                          \
    }                                                                                                \
    static T arm_CallNonvirtual##N##Method(JNIEnv *e, jobject o, jclass c, jmethodID m, ...) {     \
        (void)e;                                                                                     \
        va_list ap;                                                                                  \
        va_start(ap, m);                                                                             \
        T r;                                                                                         \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_host(m, ap, a);                                                                  \
            r = (T)java_call(m, o, a).F;                                                             \
        } else {                                                                                     \
            r = HOST->CallNonvirtual##N##MethodV(&jni, o, c, m, ap);                                 \
        }                                                                                            \
        va_end(ap);                                                                                  \
        return r;                                                                                    \
    }                                                                                                \
    static T arm_CallNonvirtual##N##MethodV(JNIEnv *e, jobject o, jclass c, jmethodID m,             \
                                            const void *ap) {                                        \
        (void)e;                                                                                     \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_arm(m, ap, a);                                                                   \
            return (T)java_call(m, o, a).F;                                                          \
        }                                                                                            \
        x86_va x;                                                                                    \
        return HOST->CallNonvirtual##N##MethodV(&jni, o, c, m, convert_sig(&x, m, ap));              \
    }                                                                                                \
    static T arm_CallNonvirtual##N##MethodA(JNIEnv *e, jobject o, jclass c, jmethodID m,             \
                                            const jvalue *a) {                                       \
        (void)e;                                                                                     \
        if (java_is_ours(m)) return (T)java_call(m, o, a).F;                                         \
        return HOST->CallNonvirtual##N##MethodA(&jni, o, c, m, a);                                   \
    }
ARM_JNI_T(Object, jobject, l)
ARM_JNI_T(Boolean, jboolean, z)
ARM_JNI_T(Byte, jbyte, b)
ARM_JNI_T(Char, jchar, c)
ARM_JNI_T(Short, jshort, s)
ARM_JNI_T(Int, jint, i)
ARM_JNI_T(Long, jlong, j)
ARM_JNI_T(Float, jfloat, f)
ARM_JNI_T(Double, jdouble, d)

// void: same shapes, no result
static void arm_CallVoidMethod(JNIEnv *e, jobject o, jmethodID m, ...) {
    (void)e;
    va_list ap;
    va_start(ap, m);
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        java_call(m, o, a);
    } else {
        HOST->CallVoidMethodV(&jni, o, m, ap);
    }
    va_end(ap);
}
static void arm_CallVoidMethodV(JNIEnv *e, jobject o, jmethodID m, const void *ap) {
    (void)e;
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_arm(m, ap, a);
        java_call(m, o, a);
        return;
    }
    x86_va x;
    HOST->CallVoidMethodV(&jni, o, m, convert_sig(&x, m, ap));
}
static void arm_CallVoidMethodA(JNIEnv *e, jobject o, jmethodID m, const jvalue *a) {
    (void)e;
    if (java_is_ours(m)) java_call(m, o, a);
    else HOST->CallVoidMethodA(&jni, o, m, a);
}
static void arm_CallStaticVoidMethod(JNIEnv *e, jclass c, jmethodID m, ...) {
    (void)e;
    va_list ap;
    va_start(ap, m);
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        java_call(m, (jobject)c, a);
    } else {
        HOST->CallStaticVoidMethodV(&jni, c, m, ap);
    }
    va_end(ap);
}
static void arm_CallStaticVoidMethodV(JNIEnv *e, jclass c, jmethodID m, const void *ap) {
    (void)e;
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_arm(m, ap, a);
        java_call(m, (jobject)c, a);
        return;
    }
    x86_va x;
    HOST->CallStaticVoidMethodV(&jni, c, m, convert_sig(&x, m, ap));
}
static void arm_CallStaticVoidMethodA(JNIEnv *e, jclass c, jmethodID m, const jvalue *a) {
    (void)e;
    if (java_is_ours(m)) java_call(m, (jobject)c, a);
    else HOST->CallStaticVoidMethodA(&jni, c, m, a);
}
static void arm_CallNonvirtualVoidMethod(JNIEnv *e, jobject o, jclass c, jmethodID m, ...) {
    (void)e;
    va_list ap;
    va_start(ap, m);
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        java_call(m, o, a);
    } else {
        HOST->CallNonvirtualVoidMethodV(&jni, o, c, m, ap);
    }
    va_end(ap);
}
static void arm_CallNonvirtualVoidMethodV(JNIEnv *e, jobject o, jclass c, jmethodID m, const void *ap) {
    (void)e;
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_arm(m, ap, a);
        java_call(m, o, a);
        return;
    }
    x86_va x;
    HOST->CallNonvirtualVoidMethodV(&jni, o, c, m, convert_sig(&x, m, ap));
}
static void arm_CallNonvirtualVoidMethodA(JNIEnv *e, jobject o, jclass c, jmethodID m, const jvalue *a) {
    (void)e;
    if (java_is_ours(m)) java_call(m, o, a);
    else HOST->CallNonvirtualVoidMethodA(&jni, o, c, m, a);
}

// constructors
static jobject arm_NewObject(JNIEnv *e, jclass c, jmethodID m, ...) {
    (void)e;
    va_list ap;
    va_start(ap, m);
    jobject r;
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        r = java_call(m, NULL, a).l;
    } else {
        r = HOST->NewObjectV(&jni, c, m, ap);
    }
    va_end(ap);
    return r;
}
static jobject arm_NewObjectV(JNIEnv *e, jclass c, jmethodID m, const void *ap) {
    (void)e;
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_arm(m, ap, a);
        return java_call(m, NULL, a).l;
    }
    x86_va x;
    return HOST->NewObjectV(&jni, c, m, convert_sig(&x, m, ap));
}
static jobject arm_NewObjectA(JNIEnv *e, jclass c, jmethodID m, const jvalue *a) {
    (void)e;
    if (java_is_ours(m)) return java_call(m, NULL, a).l;
    return HOST->NewObjectA(&jni, c, m, a);
}

// objects: ours know their class; nothing is freed (FalsoJNI's DeleteGlobalRef
// free()s, which breaks on objects that weren't malloc'd)
static jclass arm_GetObjectClass(JNIEnv *e, jobject o) {
    (void)e;
    return java_class_of(o);
}
static jclass arm_FindClass(JNIEnv *e, const char *name) {
    (void)e;
    jclass c = HOST->FindClass(&jni, name);
    java_note_class(c);
    return c;
}
static jboolean arm_IsInstanceOf(JNIEnv *e, jobject o, jclass c) {
    (void)e;
    return java_instance_of(o, c);
}
static void arm_DeleteRef(JNIEnv *e, jobject o) {
    (void)e; (void)o;
}

// fields: our classes' are per object (java_layer.c), the rest FalsoJNI's
// A field nobody knows: an ID anyway, as on a phone (Firebase gives up on a missing one).
// Each one its own (name, signature): an int reads 0; a String (or a CONSTANT_NAME of an
// Object type) its own name, never null (Unity's notifications plugin keys a map with its
// KEY_* constants: null was a NullReferenceException); other objects null. Writes go nowhere.
typedef struct {
    char name[64], sig[96];
    jobject text;
    int singleton; // a static field of its own class's type (X.mInstance, an X): an object of it
} stub_field;
#define MAX_STUB_FIELDS 1024
static stub_field stub_fields[MAX_STUB_FIELDS];
static int stub_field_count;
static pthread_mutex_t stub_field_lock = PTHREAD_MUTEX_INITIALIZER;

static int is_stub_field(jfieldID f) {
    return (const stub_field *)f >= stub_fields && (const stub_field *)f < stub_fields + MAX_STUB_FIELDS;
}

static jfieldID make_stub_field(const char *name, const char *sig) {
    pthread_mutex_lock(&stub_field_lock);
    stub_field *found = NULL;
    for (int i = 0; i < stub_field_count && !found; i++)
        if (!strcmp(stub_fields[i].name, name) && !strcmp(stub_fields[i].sig, sig)) found = &stub_fields[i];
    if (!found && stub_field_count < MAX_STUB_FIELDS) {
        found = &stub_fields[stub_field_count++];
        snprintf(found->name, sizeof(found->name), "%s", name);
        snprintf(found->sig, sizeof(found->sig), "%s", sig);
    }
    if (!found) found = &stub_fields[MAX_STUB_FIELDS - 1];
    pthread_mutex_unlock(&stub_field_lock);
    return (jfieldID)found;
}

jobject java_signing_info(void), java_signatures(void); // java_layer.c: the APK's certificate

static jobject stub_field_object(jfieldID f) {
    stub_field *s = (stub_field *)f;
    if (!strcmp(s->name, "signingInfo")) return java_signing_info(); // PackageInfo's
    if (!strcmp(s->name, "signatures")) return java_signatures();
    // Java's singleton (static X mInstance / sInstance / INSTANCE in class X): never null once the
    // app runs. Plants vs. Zombies FREE's network monitor read PvZActivity.mInstance, got null and
    // asked again 100 times a second, for ever ("PvZActivity.mInstance is null", 2026-11-27).
    if (s->singleton) {
        if (!s->text) {
            char cls[96];
            snprintf(cls, sizeof(cls), "%.*s", (int)strlen(s->sig) - 2, s->sig + 1); // "Lpkg/X;" -> pkg/X
            s->text = java_new_object(cls);
        }
        return s->text;
    }
    int constant = 1;
    for (const char *c = s->name; *c; c++)
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_')) constant = 0;
    if (!strcmp(s->sig, "Ljava/lang/String;") || (constant && !strcmp(s->sig, "Ljava/lang/Object;"))) {
        if (!s->text) s->text = jni->NewStringUTF(&jni, s->name);
        return s->text;
    }
    return NULL;
}
#define STUB_FIELD_FOR(name, sig) make_stub_field(name, sig)

static void note_stub_field(jclass c, const char *name, const char *sig, int is_static) {
    static int logged;
    if (logged++ < 60)
        droid_log("java: %sfield %s %s %s: unknown, a stub", is_static ? "static " : "",
                  java_is_string((jobject)c) || (uintptr_t)c < 0x10000 || (uintptr_t)c == 0x42424242 ? "?" : (const char *)c,
                  name, sig);
}

// Android's public constants, with the values the SDK documents, for fields FalsoJNI doesn't
// know: a game reads them as static fields and hands them back to Android
// (getSystemService(Context.AUDIO_SERVICE), setSystemUiVisibility(View.SYSTEM_UI_FLAG_...)).
// As unknown stubs a String answered its own name ("AUDIO_SERVICE", not "audio") and an int 0
// (Genshin Impact asked for ~30 of them, 2026-11-29). Only ones whose answer our own methods
// don't act on differently are here (getSystemService gives one object whatever the name;
// getProperty / hasSystemFeature read the text the same way). Settings.Secure.ANDROID_ID and
// Environment.MEDIA_MOUNTED are left out on purpose: our Settings.Secure.getString answers the
// device id only for "android_id", and a game compares MEDIA_MOUNTED with the storage state -
// both would change what games that work now do.
typedef struct {
    const char *cls, *name, *sig;
    const char *text; // a String's value (sig Ljava/lang/String;), else NULL
    jint value;       // an int's value (sig I)
} android_constant;
static const android_constant android_constants[] = {
    { "android/content/Context", "AUDIO_SERVICE", "Ljava/lang/String;", "audio", 0 },
    { "android/content/Context", "CONNECTIVITY_SERVICE", "Ljava/lang/String;", "connectivity", 0 },
    { "android/content/Context", "DISPLAY_SERVICE", "Ljava/lang/String;", "display", 0 },
    { "android/content/Context", "MEDIA_ROUTER_SERVICE", "Ljava/lang/String;", "media_router", 0 },
    { "android/content/Context", "MODE_PRIVATE", "I", NULL, 0 },
    { "android/media/AudioManager", "PROPERTY_OUTPUT_SAMPLE_RATE", "Ljava/lang/String;",
      "android.media.property.OUTPUT_SAMPLE_RATE", 0 },
    { "android/media/AudioManager", "PROPERTY_OUTPUT_FRAMES_PER_BUFFER", "Ljava/lang/String;",
      "android.media.property.OUTPUT_FRAMES_PER_BUFFER", 0 },
    { "android/content/pm/PackageManager", "FEATURE_AUDIO_LOW_LATENCY", "Ljava/lang/String;",
      "android.hardware.audio.low_latency", 0 },
    { "android/content/pm/PackageManager", "PERMISSION_GRANTED", "I", NULL, 0 },
    { "android/content/pm/PackageManager", "GET_META_DATA", "I", NULL, 0x80 },
    { "android/net/ConnectivityManager", "TYPE_MOBILE", "I", NULL, 0 },
    { "android/media/MediaRouter", "ROUTE_TYPE_LIVE_VIDEO", "I", NULL, 2 },
    { "android/view/WindowManager$LayoutParams", "FLAG_KEEP_SCREEN_ON", "I", NULL, 0x80 },
    { "android/view/View", "SYSTEM_UI_FLAG_HIDE_NAVIGATION", "I", NULL, 0x2 },
    { "android/view/View", "SYSTEM_UI_FLAG_FULLSCREEN", "I", NULL, 0x4 },
    { "android/view/View", "SYSTEM_UI_FLAG_LAYOUT_STABLE", "I", NULL, 0x100 },
    { "android/view/View", "SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION", "I", NULL, 0x200 },
    { "android/view/View", "SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN", "I", NULL, 0x400 },
    { "android/view/View", "SYSTEM_UI_FLAG_IMMERSIVE_STICKY", "I", NULL, 0x1000 },
};
#define N_ANDROID_CONSTANTS (sizeof(android_constants) / sizeof(android_constants[0]))
static jobject android_constant_text[N_ANDROID_CONSTANTS]; // each String made once

static int is_android_constant(jfieldID f) {
    return (const android_constant *)f >= android_constants && (const android_constant *)f < android_constants + N_ANDROID_CONSTANTS;
}
static jfieldID android_constant_field(jclass c, const char *name, const char *sig) {
    const char *cn = java_is_string((jobject)c) || (uintptr_t)c < 0x10000 || (uintptr_t)c == 0x42424242 ? NULL : (const char *)c;
    if (!cn || !name || !sig) return NULL;
    for (size_t i = 0; i < N_ANDROID_CONSTANTS; i++)
        if (!strcmp(android_constants[i].cls, cn) && !strcmp(android_constants[i].name, name) && !strcmp(android_constants[i].sig, sig))
            return (jfieldID)&android_constants[i];
    return NULL;
}
static jobject android_constant_object(jfieldID f) {
    const android_constant *k = (const android_constant *)f;
    if (!k->text) return NULL;
    jobject *t = &android_constant_text[k - android_constants];
    if (!*t) *t = HOST->NewStringUTF(&jni, k->text);
    return *t;
}

static jfieldID arm_GetFieldID(JNIEnv *e, jclass c, const char *name, const char *sig) {
    (void)e;
    jfieldID f = java_field(c, name);
    if (!f) f = HOST->GetFieldID(&jni, c, name, sig);
    if (!f) {
        note_stub_field(c, name, sig, 0);
        f = STUB_FIELD_FOR(name, sig);
    }
    return f;
}
static jfieldID arm_GetStaticFieldID(JNIEnv *e, jclass c, const char *name, const char *sig) {
    (void)e;
    jfieldID f = HOST->GetStaticFieldID(&jni, c, name, sig);
    if (!f) f = android_constant_field(c, name, sig);
    if (!f) {
        note_stub_field(c, name, sig, 1);
        f = STUB_FIELD_FOR(name, sig);
        // its type is its own class: a singleton
        const char *cn = java_is_string((jobject)c) || (uintptr_t)c < 0x10000 || (uintptr_t)c == 0x42424242 ? NULL : (const char *)c;
        const size_t cl = cn ? strlen(cn) : 0, sl = strlen(sig);
        if (cn && sig[0] == 'L' && sl == cl + 2 && !strncmp(sig + 1, cn, cl) && sig[sl - 1] == ';')
            ((stub_field *)f)->singleton = 1;
    }
    return f;
}
static jint arm_GetIntField(JNIEnv *e, jobject o, jfieldID f) {
    (void)e;
    if (is_stub_field(f)) return 0;
    return java_is_our_field(f) ? java_get_field(o, f).i : HOST->GetIntField(&jni, o, f);
}
int droid_game_in(const char *list); // game_settings.c
#define RET8_GAMES "com.nekki.vector2" // jboolean JNI answers as 0 / 1 (arm_jni_setup)
// (Halfbrick's Mortar games only, where they were made; every other game as before: FalsoJNI's)
#define FIELD_GAMES "com.halfbrick.,com.roblox."
static jboolean arm_GetBooleanField(JNIEnv *e, jobject o, jfieldID f) { // (Mortar's HttpClient.IsFinished)
    (void)e;
    if (!droid_game_in(FIELD_GAMES)) return HOST->GetBooleanField(&jni, o, f);
    if (is_stub_field(f)) return 0;
    return java_is_our_field(f) ? java_get_field(o, f).z : HOST->GetBooleanField(&jni, o, f);
}
static jlong arm_GetLongField(JNIEnv *e, jobject o, jfieldID f) { // (Mortar's HttpClient.RequestPointer)
    (void)e;
    if (!droid_game_in(FIELD_GAMES)) return HOST->GetLongField(&jni, o, f);
    if (is_stub_field(f)) return 0;
    return java_is_our_field(f) ? java_get_field(o, f).j : HOST->GetLongField(&jni, o, f);
}
// NewStringUTF(NULL): null, as Android's (Jetpack Joyride passes it one; strlen(NULL) crashed)
static jstring arm_NewStringUTF(JNIEnv *e, const char *s) {
    (void)e;
    return s ? HOST->NewStringUTF(&jni, s) : NULL;
}
static jfloat arm_GetFloatField(JNIEnv *e, jobject o, jfieldID f) { // (Roblox's PlatformParams.dpiScale)
    (void)e;
    if (!droid_game_in(FIELD_GAMES)) return HOST->GetFloatField(&jni, o, f);
    if (is_stub_field(f)) return 0;
    return java_is_our_field(f) ? java_get_field(o, f).f : HOST->GetFloatField(&jni, o, f);
}
static jobject arm_GetObjectField(JNIEnv *e, jobject o, jfieldID f) {
    (void)e;
    if (is_stub_field(f)) return stub_field_object(f); // not FalsoJNI's placeholder object (not memory)
    return java_is_our_field(f) ? java_get_field(o, f).l : HOST->GetObjectField(&jni, o, f);
}
static jobject arm_GetStaticObjectField(JNIEnv *e, jclass c, jfieldID f) {
    (void)e;
    if (is_android_constant(f)) return android_constant_object(f);
    return is_stub_field(f) ? stub_field_object(f) : HOST->GetStaticObjectField(&jni, c, f);
}
static jint arm_GetStaticIntField(JNIEnv *e, jclass c, jfieldID f) {
    (void)e;
    if (is_android_constant(f)) return ((const android_constant *)f)->value;
    return HOST->GetStaticIntField(&jni, c, f);
}
static void arm_SetIntField(JNIEnv *e, jobject o, jfieldID f, jint v) {
    (void)e;
    if (!java_is_our_field(f)) {
        HOST->SetIntField(&jni, o, f, v);
        return;
    }
    jvalue x;
    x.j = 0;
    x.i = v;
    java_set_field(o, f, x);
}
static void arm_SetObjectField(JNIEnv *e, jobject o, jfieldID f, jobject v) {
    (void)e;
    if (!java_is_our_field(f)) {
        HOST->SetObjectField(&jni, o, f, v);
        return;
    }
    jvalue x;
    x.l = v;
    java_set_field(o, f, x);
}

// Strings: FalsoJNI's, or (seen from the game) a raw C string that stood in
// for one — the text is answered instead of reading it as a JavaString.
static int raw_logged;
static void note_raw(const char *fn, jstring s) {
    if (raw_logged < 8) {
        raw_logged++;
        droid_log("java: %s on a raw C string \"%.60s\"", fn, java_text(s));
    }
}
static const char *arm_GetStringUTFChars(JNIEnv *e, jstring s, jboolean *copy) {
    (void)e;
    if (copy) *copy = JNI_FALSE;
    if (!s) return ""; // a null string: empty text, not NULL (a Java stub of ours answered null: Genshin's GME read it)
    if (java_is_string(s)) return HOST->GetStringUTFChars(&jni, s, copy);
    note_raw("GetStringUTFChars", s);
    return java_text(s);
}
static void arm_ReleaseStringUTFChars(JNIEnv *e, jstring s, const char *chars) {
    (void)e;
    if (java_is_string(s)) HOST->ReleaseStringUTFChars(&jni, s, chars);
}
static jsize arm_GetStringUTFLength(JNIEnv *e, jstring s) {
    (void)e;
    if (!s) return 0;
    return java_is_string(s) ? HOST->GetStringUTFLength(&jni, s) : (jsize)strlen(java_text(s));
}
static jsize arm_GetStringLength(JNIEnv *e, jstring s) {
    (void)e;
    if (!s) return 0;
    return java_is_string(s) ? HOST->GetStringLength(&jni, s) : (jsize)strlen(java_text(s));
}
static const jchar *arm_GetStringChars(JNIEnv *e, jstring s, jboolean *copy) {
    (void)e;
    if (copy) *copy = JNI_TRUE;
    if (!s) return NULL;
    if (java_is_string(s)) return HOST->GetStringChars(&jni, s, copy);
    note_raw("GetStringChars", s);
    const char *t = java_text(s);
    size_t n = strlen(t);
    jchar *u = malloc((n + 1) * sizeof(jchar)); // (ASCII) kept: the game may hold it
    for (size_t i = 0; i <= n; i++) u[i] = (unsigned char)t[i];
    return u;
}
static void arm_ReleaseStringChars(JNIEnv *e, jstring s, const jchar *chars) {
    (void)e;
    if (java_is_string(s)) HOST->ReleaseStringChars(&jni, s, chars);
}
static void arm_GetStringUTFRegion(JNIEnv *e, jstring s, jsize start, jsize len, char *buf) {
    (void)e;
    if (java_is_string(s)) {
        HOST->GetStringUTFRegion(&jni, s, start, len, buf);
        return;
    }
    memcpy(buf, java_text(s) + start, (size_t)len);
    buf[len] = 0;
}

// FalsoJNI finds methods by name only: an answer for a signature it never saw
// may be wrong (String.length() came back 0). Each such name is logged once.
static void note_by_name(jclass c, const char *name, const char *sig, jmethodID id, int is_static) {
    static char seen[256][96];
    static int n;
    char key[96];
    snprintf(key, sizeof(key), "%s%s", name, sig);
    for (int i = 0; i < n; i++)
        if (strcmp(seen[i], key) == 0) return;
    if (n < 256) snprintf(seen[n++], sizeof(seen[0]), "%s", key);
    const char *cls = java_is_string((jobject)c) ? "?" : ((uintptr_t)c > 0x10000 && (uintptr_t)c != 0x42424242 ? (const char *)c : "?");
    droid_log("java: %s%s.%s%s -> %s", is_static ? "static " : "", cls, name, sig,
              id ? "FalsoJNI (by name)" : "NOT FOUND");
}

static jmethodID arm_GetMethodID(JNIEnv *e, jclass c, const char *name, const char *sig) {
    (void)e;
    extern void droid_eacprobe_note(const char *kind, const char *cls, const char *name, const char *sig,
                                    int got, void *ret);
    droid_eacprobe_note("GetMethodID", (const char *)c, name, sig, 0, (void *)e);
    jmethodID ours = java_method(c, name, sig);
    if (ours) return ours;
    jmethodID iface = java_dynamic_method(c, name, sig); // callbacks / listeners / Runnable
    if (iface) return iface;
    jmethodID id = HOST->GetMethodID(&jni, c, name, sig);
    note_by_name(c, name, sig, id, 0);
    if (!id) return java_stub_method(c, name, sig); // as on a phone: it exists (does nothing here)
    remember_sig(id, sig);
    return id;
}

static jmethodID arm_GetStaticMethodID(JNIEnv *e, jclass c, const char *name, const char *sig) {
    (void)e;
    jmethodID ours = java_method(c, name, sig);
    if (ours) return ours;
    jmethodID id = HOST->GetStaticMethodID(&jni, c, name, sig);
    note_by_name(c, name, sig, id, 1);
    if (!id) return java_stub_method(c, name, sig);
    remember_sig(id, sig);
    return id;
}

// Direct ByteBuffers (FalsoJNI has none): java_layer.c's
static jobject arm_NewDirectByteBuffer(JNIEnv *e, void *address, jlong capacity) {
    (void)e;
    return java_new_direct_buffer(address, capacity);
}
static void *arm_GetDirectBufferAddress(JNIEnv *e, jobject buf) {
    (void)e;
    return java_direct_address(buf);
}
static jlong arm_GetDirectBufferCapacity(JNIEnv *e, jobject buf) {
    (void)e;
    return java_direct_capacity(buf);
}

static jobject arm_ToReflectedMethod(JNIEnv *e, jclass c, jmethodID id, jboolean is_static) {
    (void)e;
    jobject m = java_to_reflected(id);
    return m ? m : HOST->ToReflectedMethod(&jni, c, id, is_static);
}

static jmethodID arm_FromReflectedMethod(JNIEnv *e, jobject method) {
    (void)e;
    jmethodID id = java_from_reflected(method);
    return id ? id : HOST->FromReflectedMethod(&jni, method);
}

static jfieldID arm_FromReflectedField(JNIEnv *e, jobject field) {
    (void)e;
    jfieldID id = java_from_reflected_field(field);
    return id ? id : HOST->FromReflectedField(&jni, field);
}

// The same lookups for java_layer.c's ReflectionHelper (getMethodID / getFieldID)
jmethodID droid_jni_method_id(jclass c, const char *name, const char *sig, int is_static) {
    return is_static ? arm_GetStaticMethodID(NULL, c, name, sig) : arm_GetMethodID(NULL, c, name, sig);
}
jfieldID droid_jni_field_id(jclass c, const char *name, const char *sig, int is_static) {
    return is_static ? arm_GetStaticFieldID(NULL, c, name, sig) : arm_GetFieldID(NULL, c, name, sig);
}

// The game's natives are ARM code: what Java calls are trampolines.
static jint arm_RegisterNatives(JNIEnv *e, jclass c, const JNINativeMethod *m, jint n) {
    (void)e;
    JNINativeMethod *copy = malloc((size_t)(n > 0 ? n : 1) * sizeof(*copy));
    if (!copy) return JNI_ERR;
    for (jint i = 0; i < n; i++) {
        copy[i] = m[i];
        copy[i].fnPtr = m[i].fnPtr ? arm_callback((uint64_t)m[i].fnPtr) : NULL; // (an empty slot: kept empty)
    }
    return HOST->RegisterNatives(&jni, c, copy, n);
}

static jint arm_GetJavaVM(JNIEnv *e, JavaVM **vm) {
    (void)e;
    *vm = &arm_vm_obj;
    return JNI_OK;
}

// A JNIEnv is per thread (ART gives each attached thread its own object, all with the same function table).
// Roblox hooks the table through its thread's env: it copies env->functions, patches the copy and keeps the old
// pointer as the "original" to call through. One shared object for every thread made the second thread keep the
// first one's already-patched table as its original: every wrapper then called itself (stack overflow).
// The thread the host calls the game from (arm_jni_env) keeps the shared object; every other thread has its own.
static pthread_t arm_env_main;
static int arm_env_main_set;
static __thread JNIEnv arm_env_tl;
static JNIEnv *arm_env_of_this_thread(void) {
    if (!arm_env_main_set || pthread_equal(pthread_self(), arm_env_main)) return &arm_env_obj;
    if (!arm_env_tl) arm_env_tl = &arm_jni_iface;
    return &arm_env_tl;
}
static jint arm_AttachCurrentThread(JavaVM *vm, JNIEnv **env, void *args) {
    (void)vm; (void)args;
    *env = arm_env_of_this_thread();
    return JNI_OK;
}

static jint arm_GetEnv(JavaVM *vm, void **env, jint version) {
    (void)vm; (void)version;
    if (!env) return JNI_EINVAL;
    *env = arm_env_of_this_thread();
    return JNI_OK;
}

#define SET(table, field, fn) (table).field = (__typeof__((table).field))(fn)
#define SET_V(N)                                                                      \
    SET(arm_jni_iface, Call##N##Method, arm_Call##N##Method);                         \
    SET(arm_jni_iface, Call##N##MethodV, arm_Call##N##MethodV);                       \
    SET(arm_jni_iface, Call##N##MethodA, arm_Call##N##MethodA);                       \
    SET(arm_jni_iface, CallNonvirtual##N##Method, arm_CallNonvirtual##N##Method);     \
    SET(arm_jni_iface, CallNonvirtual##N##MethodV, arm_CallNonvirtual##N##MethodV);   \
    SET(arm_jni_iface, CallNonvirtual##N##MethodA, arm_CallNonvirtual##N##MethodA);   \
    SET(arm_jni_iface, CallStatic##N##Method, arm_CallStatic##N##Method);             \
    SET(arm_jni_iface, CallStatic##N##MethodV, arm_CallStatic##N##MethodV);           \
    SET(arm_jni_iface, CallStatic##N##MethodA, arm_CallStatic##N##MethodA)

// ---- X86Native: the same Java answers for native x86-64 code -------------------------------------
// FalsoJNI's own table answers an unknown field / class with its placeholders (0x42424242) and then
// reads them; the wrappers above don't (the ARM path's "[JNI error] ... Undefined fieldID" and on).
// The x86 table is the ARM one's functions without the thunks; only the ...V forms differ: their
// va_list is the host's own here, not an AArch64 one. Per thread, as the ARM env (Roblox hooks it).
static struct JNINativeInterface x86_jni_iface;
static JNIEnv x86_env_obj = &x86_jni_iface;
static struct JNIInvokeInterface x86_vm_iface;
static JavaVM x86_vm_obj = &x86_vm_iface;
#define X86_JNI_T(N, T)                                                                              \
    static T x86_Call##N##MethodV(JNIEnv *e, jobject o, jmethodID m, va_list ap) {                 \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_host(m, ap, a);                                                                  \
            return arm_Call##N##MethodA(e, o, m, a);                                                 \
        }                                                                                            \
        return HOST->Call##N##MethodV(&jni, o, m, ap);                                               \
    }                                                                                                \
    static T x86_CallStatic##N##MethodV(JNIEnv *e, jclass c, jmethodID m, va_list ap) {            \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_host(m, ap, a);                                                                  \
            return arm_CallStatic##N##MethodA(e, c, m, a);                                           \
        }                                                                                            \
        return HOST->CallStatic##N##MethodV(&jni, c, m, ap);                                         \
    }                                                                                                \
    static T x86_CallNonvirtual##N##MethodV(JNIEnv *e, jobject o, jclass c, jmethodID m, va_list ap) { \
        if (java_is_ours(m)) {                                                                       \
            jvalue a[MAX_ARGS];                                                                      \
            jv_from_host(m, ap, a);                                                                  \
            return arm_CallNonvirtual##N##MethodA(e, o, c, m, a);                                    \
        }                                                                                            \
        return HOST->CallNonvirtual##N##MethodV(&jni, o, c, m, ap);                                  \
    }
X86_JNI_T(Object, jobject)
X86_JNI_T(Boolean, jboolean)
X86_JNI_T(Byte, jbyte)
X86_JNI_T(Char, jchar)
X86_JNI_T(Short, jshort)
X86_JNI_T(Int, jint)
X86_JNI_T(Long, jlong)
X86_JNI_T(Float, jfloat)
X86_JNI_T(Double, jdouble)
static void x86_CallVoidMethodV(JNIEnv *e, jobject o, jmethodID m, va_list ap) {
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        arm_CallVoidMethodA(e, o, m, a);
        return;
    }
    HOST->CallVoidMethodV(&jni, o, m, ap);
}
static void x86_CallStaticVoidMethodV(JNIEnv *e, jclass c, jmethodID m, va_list ap) {
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        arm_CallStaticVoidMethodA(e, c, m, a);
        return;
    }
    HOST->CallStaticVoidMethodV(&jni, c, m, ap);
}
static void x86_CallNonvirtualVoidMethodV(JNIEnv *e, jobject o, jclass c, jmethodID m, va_list ap) {
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        arm_CallNonvirtualVoidMethodA(e, o, c, m, a);
        return;
    }
    HOST->CallNonvirtualVoidMethodV(&jni, o, c, m, ap);
}
static jobject x86_NewObjectV(JNIEnv *e, jclass c, jmethodID m, va_list ap) {
    if (java_is_ours(m)) {
        jvalue a[MAX_ARGS];
        jv_from_host(m, ap, a);
        return arm_NewObjectA(e, c, m, a);
    }
    return HOST->NewObjectV(&jni, c, m, ap);
}
#define SET_XV(N)                                                                       \
    SET(x86_jni_iface, Call##N##MethodV, x86_Call##N##MethodV);                         \
    SET(x86_jni_iface, CallNonvirtual##N##MethodV, x86_CallNonvirtual##N##MethodV);     \
    SET(x86_jni_iface, CallStatic##N##MethodV, x86_CallStatic##N##MethodV)
static pthread_t x86_env_main;
static int x86_env_main_set;
static __thread JNIEnv x86_env_tl;
void x86_altstack_here(void); // x86_imports.c: a 1 MB signal stack for a thread that runs the library's code
static JNIEnv *x86_env_of_this_thread(void) {
    x86_altstack_here();
    if (!x86_env_main_set || pthread_equal(pthread_self(), x86_env_main)) return &x86_env_obj;
    if (!x86_env_tl) x86_env_tl = &x86_jni_iface;
    return &x86_env_tl;
}
static jint x86_AttachCurrentThread(JavaVM *vm, JNIEnv **env, void *args) {
    (void)vm; (void)args;
    *env = x86_env_of_this_thread();
    return JNI_OK;
}
static jint x86_GetEnv(JavaVM *vm, void **env, jint version) {
    (void)vm; (void)version;
    if (!env) return JNI_EINVAL;
    *env = x86_env_of_this_thread();
    return JNI_OK;
}
static jint x86_GetJavaVM(JNIEnv *e, JavaVM **vm) {
    (void)e;
    *vm = &x86_vm_obj;
    return JNI_OK;
}

static void thunk_all(void *table, size_t size, size_t skip, const char *tag) {
    void **p = table;
    for (size_t i = skip; i < size / sizeof(void *); i++) {
        if (!p[i]) continue;
        char name[32];
        snprintf(name, sizeof(name), "%s#%zu", tag, i);
        p[i] = (void *)arm_thunk(name, p[i]);
    }
}

#include "arm_jni_art.inc"

// the table's functions (host code), before any thunk
static void arm_jni_fill(void) {
    arm_jni_iface = *HOST;
    SET_V(Object); SET_V(Boolean); SET_V(Byte); SET_V(Char); SET_V(Short); SET_V(Int);
    SET_V(Long); SET_V(Float); SET_V(Double); SET_V(Void);
    SET(arm_jni_iface, NewObject, arm_NewObject);
    SET(arm_jni_iface, NewObjectV, arm_NewObjectV);
    SET(arm_jni_iface, NewObjectA, arm_NewObjectA);
    SET(arm_jni_iface, GetObjectClass, arm_GetObjectClass);
    SET(arm_jni_iface, FindClass, arm_FindClass);
    SET(arm_jni_iface, GetStringUTFChars, arm_GetStringUTFChars);
    SET(arm_jni_iface, ReleaseStringUTFChars, arm_ReleaseStringUTFChars);
    SET(arm_jni_iface, GetStringUTFLength, arm_GetStringUTFLength);
    SET(arm_jni_iface, GetStringLength, arm_GetStringLength);
    SET(arm_jni_iface, GetStringChars, arm_GetStringChars);
    SET(arm_jni_iface, ReleaseStringChars, arm_ReleaseStringChars);
    SET(arm_jni_iface, GetStringUTFRegion, arm_GetStringUTFRegion);
    SET(arm_jni_iface, IsInstanceOf, arm_IsInstanceOf);
    SET(arm_jni_iface, DeleteGlobalRef, arm_DeleteRef);
    SET(arm_jni_iface, DeleteLocalRef, arm_DeleteRef);
    SET(arm_jni_iface, DeleteWeakGlobalRef, arm_DeleteRef);
    SET(arm_jni_iface, FromReflectedMethod, arm_FromReflectedMethod);
    SET(arm_jni_iface, FromReflectedField, arm_FromReflectedField);
    SET(arm_jni_iface, ToReflectedMethod, arm_ToReflectedMethod);
    SET(arm_jni_iface, NewDirectByteBuffer, arm_NewDirectByteBuffer);
    SET(arm_jni_iface, GetDirectBufferAddress, arm_GetDirectBufferAddress);
    SET(arm_jni_iface, GetDirectBufferCapacity, arm_GetDirectBufferCapacity);
    SET(arm_jni_iface, GetFieldID, arm_GetFieldID);
    SET(arm_jni_iface, GetStaticFieldID, arm_GetStaticFieldID);
    SET(arm_jni_iface, GetStaticObjectField, arm_GetStaticObjectField);
    SET(arm_jni_iface, GetStaticIntField, arm_GetStaticIntField);
    SET(arm_jni_iface, GetIntField, arm_GetIntField);
    SET(arm_jni_iface, NewStringUTF, arm_NewStringUTF);
    SET(arm_jni_iface, GetBooleanField, arm_GetBooleanField);
    SET(arm_jni_iface, GetLongField, arm_GetLongField);
    SET(arm_jni_iface, GetFloatField, arm_GetFloatField);
    SET(arm_jni_iface, GetObjectField, arm_GetObjectField);
    SET(arm_jni_iface, SetIntField, arm_SetIntField);
    SET(arm_jni_iface, SetObjectField, arm_SetObjectField);
    SET(arm_jni_iface, GetMethodID, arm_GetMethodID);
    SET(arm_jni_iface, GetStaticMethodID, arm_GetStaticMethodID);
    SET(arm_jni_iface, RegisterNatives, arm_RegisterNatives);
    SET(arm_jni_iface, GetJavaVM, arm_GetJavaVM);
}
// X86Native's table: the same functions, the ...V ones with a host va_list (once, whatever ran before)
static void x86_jni_setup(void) {
    static int ready;
    if (ready) return;
    ready = 1;
    const struct JNINativeInterface kept = arm_jni_iface;
    arm_jni_fill();
    x86_jni_iface = arm_jni_iface;
    arm_jni_iface = kept;
    SET_XV(Object); SET_XV(Boolean); SET_XV(Byte); SET_XV(Char); SET_XV(Short); SET_XV(Int);
    SET_XV(Long); SET_XV(Float); SET_XV(Double); SET_XV(Void);
    SET(x86_jni_iface, NewObjectV, x86_NewObjectV);
    SET(x86_jni_iface, GetJavaVM, x86_GetJavaVM);
    x86_vm_iface = *(const struct JNIInvokeInterface *)jvm;
    SET(x86_vm_iface, AttachCurrentThread, x86_AttachCurrentThread);
    SET(x86_vm_iface, AttachCurrentThreadAsDaemon, x86_AttachCurrentThread);
    SET(x86_vm_iface, GetEnv, x86_GetEnv);
    droid_log("x86: JNI env with the ARM side's checks (unknown fields / classes answered, not read)");
}
static void arm_jni_setup(void) {
    if (jni_ready) return;
    jni_ready = 1;
    arm_jni_fill();
    thunk_all(&arm_jni_iface, sizeof(arm_jni_iface), 4, "jni");
    // the jboolean answers, 0 / 1 only (x86 leaves the rest of rax as it was: on the PS5 Unity got
    // IsSameObject's garbage, "the same" every time, and Vector 2 aborted after its logo). The
    // games it's tested on first; the others as before.
    if (droid_game_in(RET8_GAMES)) {
        static const int bools[] = { 11, 24, 32, 37, 38, 39, 67, 68, 69, 96, 117, 118, 119, 146, 228 };
        for (size_t i = 0; i < sizeof(bools) / sizeof(bools[0]); i++) {
            char name[32];
            snprintf(name, sizeof(name), "jni#%d", bools[i]);
            arm_thunk_ret8(name);
        }
    }

    arm_vm_iface = *(const struct JNIInvokeInterface *)jvm;
    SET(arm_vm_iface, AttachCurrentThread, arm_AttachCurrentThread);
    SET(arm_vm_iface, AttachCurrentThreadAsDaemon, arm_AttachCurrentThread);
    SET(arm_vm_iface, GetEnv, arm_GetEnv);
    thunk_all(&arm_vm_iface, sizeof(arm_vm_iface), 3, "jvm");

    // Java calling the game (natives, JNI_OnLoad) passes our env/vm first.
    arm_swap_arg0((uint64_t)&jni, (uint64_t)&arm_env_obj);
    arm_swap_arg0((uint64_t)&jvm, (uint64_t)&arm_vm_obj);
}

void *arm_jni_env(void) {
    if (droid_x86_game) { // X86Native: the x86 table (no thunks)
        x86_jni_setup();
        x86_altstack_here();
        if (!x86_env_main_set) {
            x86_env_main = pthread_self();
            x86_env_main_set = 1;
        }
        return &x86_env_obj;
    }
    arm_jni_setup();
    if (!arm_env_main_set) {
        arm_env_main = pthread_self(); // the host's calling thread: the first to ask
        arm_env_main_set = 1;
    }
    return &arm_env_obj;
}

void *arm_java_vm(void) {
    if (droid_x86_game) {
        x86_jni_setup();
        return &x86_vm_obj;
    }
    arm_jni_setup();
    return &arm_vm_obj;
}

// ---- Linux-on-ARM64 calls: syscall numbers and aux values differ from the PS5 ----

// futex (Linux's wait/wake on an int; Unity's Baselib locks, bionic's too):
// wait sleeps only while *uaddr == val; one lock + condition per bucket of
// addresses, so a wake between the check and the sleep can't be lost.
#define FX_BUCKETS 256
static pthread_mutex_t fx_lock[FX_BUCKETS];
static pthread_cond_t fx_cond[FX_BUCKETS];
static int fx_waiters[FX_BUCKETS];
static pthread_once_t fx_once = PTHREAD_ONCE_INIT;

static void fx_init(void);
static void fx_init(void) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    for (int i = 0; i < FX_BUCKETS; i++) {
        pthread_mutex_init(&fx_lock[i], NULL);
        pthread_cond_init(&fx_cond[i], &a);
    }
}

static void ts_add(struct timespec *t, const struct timespec *d) {
    t->tv_sec += d->tv_sec;
    t->tv_nsec += d->tv_nsec;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_sec++;
        t->tv_nsec -= 1000000000L;
    }
}

static unsigned fx_bucket(const int *a) { return (unsigned)(((uintptr_t)a >> 2) % FX_BUCKETS); }

// Who waits on what (X86Native, stage 22: the render thread and the workers asleep in futex waits,
// no frame for minutes): each untimed wait's word, its value then, its thread. droid_futex_report
// lists them; one whose word has changed while it still sleeps is a wake that never came.
static unsigned long fx_wakes; // (the ARM side's wakes)
static void xfx_report(void); // (below: X86Native's futex)
// Per thread and word (X86Native): futex calls in the last report's window - waits, waits that came
// back at once (the word already other: EAGAIN), wakes - so a thread that spins on a word shows it,
// and who wakes that word.
#define FX_STAT 1024
static struct { unsigned long thread; const int *addr; unsigned waits, again, wakes; int word; } fx_stat[FX_STAT];
static pthread_mutex_t fx_stat_lock = PTHREAD_MUTEX_INITIALIZER;
static void fx_stat_note(const int *addr, int kind) { // 0 wait, 1 EAGAIN, 2 wake
    const unsigned long th = (unsigned long)(uintptr_t)pthread_self();
    unsigned h = (unsigned)((((uintptr_t)addr >> 2) ^ (th >> 6) * 2654435761u) % FX_STAT);
    pthread_mutex_lock(&fx_stat_lock);
    for (int probe = 0; probe < 16; probe++, h = (h + 1) % FX_STAT) {
        if (fx_stat[h].addr && (fx_stat[h].addr != addr || fx_stat[h].thread != th)) continue;
        fx_stat[h].addr = addr, fx_stat[h].thread = th;
        if (kind == 0) fx_stat[h].waits++;
        else if (kind == 1) fx_stat[h].again++;
        else fx_stat[h].wakes++;
        break;
    }
    pthread_mutex_unlock(&fx_stat_lock);
}
static void fx_stat_report(double window) {
    pthread_mutex_lock(&fx_stat_lock);
    for (int shown = 0; shown < 16; shown++) { // the busiest 16, then cleared
        int best = -1;
        unsigned bn = 0;
        for (int i = 0; i < FX_STAT; i++) {
            const unsigned n = fx_stat[i].waits + fx_stat[i].again + fx_stat[i].wakes;
            if (fx_stat[i].addr && n > bn) bn = n, best = i;
        }
        if (best < 0) break;
        droid_log("futex: in %.1f s thread %#lx on %p (word now %d): %u waits, %u came back at once, %u wakes", window,
                  fx_stat[best].thread, (void *)fx_stat[best].addr, __atomic_load_n(fx_stat[best].addr, __ATOMIC_SEQ_CST),
                  fx_stat[best].waits, fx_stat[best].again, fx_stat[best].wakes);
        fx_stat[best].addr = NULL; // (shown: out of the next pick)
    }
    memset(fx_stat, 0, sizeof fx_stat);
    pthread_mutex_unlock(&fx_stat_lock);
}
volatile int droid_fx_diag; // vulkan_bridge.c: on while the frames stop (X86Native)
void droid_futex_report(void) {
    {
        static double last;
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        const double now0 = t0.tv_sec + t0.tv_nsec / 1e9;
        if (last > 0) fx_stat_report(now0 - last);
        else { pthread_mutex_lock(&fx_stat_lock); memset(fx_stat, 0, sizeof fx_stat); pthread_mutex_unlock(&fx_stat_lock); }
        last = now0;
    }
    xfx_report();
}

static int fx_wake(unsigned b) {
    __atomic_fetch_add(&fx_wakes, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&fx_lock[b]);
    int w = fx_waiters[b];
    if (w) pthread_cond_broadcast(&fx_cond[b]); // waiters re-check their word
    pthread_mutex_unlock(&fx_lock[b]);
    return w;
}

// FUTEX_WAKE_OP: *uaddr2 = op(*uaddr2, oparg) atomically; wake uaddr's waiters,
// and uaddr2's too when the old *uaddr2 passes the compare (glibc condvars use it).
static long fx_wake_op(int *uaddr, int val, int val2, int *uaddr2, int val3) {
    int op = (val3 >> 28) & 7, cmp = (val3 >> 24) & 15;
    int oparg = (val3 >> 12) & 0xfff, cmparg = val3 & 0xfff;
    if (oparg & 0x800) oparg |= ~0xfff; // sign extended
    if (cmparg & 0x800) cmparg |= ~0xfff;
    if ((val3 >> 28) & 8) oparg = 1 << (oparg & 31);
    int old = __atomic_load_n(uaddr2, __ATOMIC_SEQ_CST), nv;
    do {
        switch (op) {
        case 0: nv = oparg; break;            // SET
        case 1: nv = old + oparg; break;      // ADD
        case 2: nv = old | oparg; break;      // OR
        case 3: nv = old & ~oparg; break;     // ANDN
        default: nv = old ^ oparg; break;     // XOR
        }
    } while (!__atomic_compare_exchange_n(uaddr2, &old, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    int w = fx_wake(fx_bucket(uaddr));
    int pass;
    switch (cmp) {
    case 0: pass = old == cmparg; break;
    case 1: pass = old != cmparg; break;
    case 2: pass = old < cmparg; break;
    case 3: pass = old <= cmparg; break;
    case 4: pass = old > cmparg; break;
    default: pass = old >= cmparg; break;
    }
    int w2 = pass ? fx_wake(fx_bucket(uaddr2)) : 0;
    (void)val2;
    return (w < val ? w : val) + w2;
}

#define FUTEX_SIGNAL_FIRST_GAMES "com.nekki.vector"
static void fx_kick(int b) { // a signal for a thread waiting in bucket b: wake the bucket
    pthread_mutex_lock(&fx_lock[b]);
    pthread_cond_broadcast(&fx_cond[b]);
    pthread_mutex_unlock(&fx_lock[b]);
}

static void fx_setup(void) {
    fx_init();
    arm_sig_set_futex_waker(fx_kick);
}

// ---- X86Native's futex: one queue per bucket, each waiter woken on its own --------------------------
// The ARM side's futex wakes a whole bucket at once (its waiters re-check their word): right for its
// signal emulation, but Roblox's x86 job system makes ~8000 futex calls a second in a 5v5, and every
// wake sent all of a bucket's sleepers through the scheduler. Here (no ARM signals in X86Native) a
// waiter sleeps on a condition of its own, queued under its word's bucket; a wake takes the first
// `val` waiters of that word only. Linux's semantics, bitsets aside (a wake reaches every mask: a
// spurious wake, allowed).
#define XFX_BUCKETS 1024
typedef struct xfx_node { struct xfx_node *next; const int *addr; int val, woken; unsigned long thread; double since; pthread_cond_t cv; } xfx_node;
static struct { pthread_mutex_t m; xfx_node *head; } xfx[XFX_BUCKETS];
static pthread_once_t xfx_once = PTHREAD_ONCE_INIT;
static void xfx_init(void) {
    for (int i = 0; i < XFX_BUCKETS; i++) pthread_mutex_init(&xfx[i].m, NULL);
}
static __thread xfx_node *xfx_me;
// Where this thread is in the x86 futex (a stall dump reads it, x86_imports.c): 0 out, 1 taking a
// bucket's lock, 2 asleep on its condition, 3 waking others, 4 taking the counts' lock
static __thread volatile int xfx_where;
static __thread volatile int xfx_last_cmd = -1;
int droid_xfx_state(char *o, int n) { // (from a signal handler on this thread: plain reads only)
    const xfx_node *me = xfx_me;
    return snprintf(o, (size_t)n, "futex place %d, last op %d, node %p: word %p slept on %d (now %d), woken %d",
                    xfx_where, xfx_last_cmd, (const void *)me, me ? (const void *)me->addr : NULL, me ? me->val : 0,
                    me && me->addr ? *me->addr : 0, me ? me->woken : 0);
}
static xfx_node *xfx_node_here(void) {
    if (xfx_me) return xfx_me;
    xfx_node *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&n->cv, &a);
    pthread_condattr_destroy(&a);
    return xfx_me = n; // (one per thread, for its life: a thread waits on one word at a time)
}
static unsigned xfx_bucket(const int *a) { return (unsigned)((((uintptr_t)a >> 2) * 2654435761u) >> 8) % XFX_BUCKETS; }
// the last 4096 wakes (word, waker, how many it woke, when): the report names who woke a sleeper's word
#define XFX_RING 4096
static struct { const int *addr; unsigned long thread; int woke; double at; } xfx_ring[XFX_RING];
static volatile unsigned xfx_ring_pos;
static int xfx_wake(const int *addr, int max) {
    {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        const unsigned i = __atomic_fetch_add(&xfx_ring_pos, 1, __ATOMIC_RELAXED) % XFX_RING;
        xfx_ring[i].addr = addr, xfx_ring[i].thread = (unsigned long)(uintptr_t)pthread_self();
        xfx_ring[i].at = t.tv_sec + t.tv_nsec / 1e9, xfx_ring[i].woke = -1;
    }
    if (max <= 0) return 0;
    const unsigned b = xfx_bucket(addr);
    int n = 0;
    xfx_where = 3;
    pthread_mutex_lock(&xfx[b].m);
    for (xfx_node **pp = &xfx[b].head; *pp && n < max;) {
        xfx_node *w = *pp;
        if (w->addr != addr) { pp = &w->next; continue; }
        *pp = w->next; // out of the queue, then told
        w->woken = 1;
        pthread_cond_signal(&w->cv);
        n++;
    }
    pthread_mutex_unlock(&xfx[b].m);
    xfx_where = 0;
    return n;
}
static long xfx_wait(int *uaddr, int op, int cmd, int val, const struct timespec *ts) {
    xfx_node *me = xfx_node_here();
    if (!me) { errno = ENOMEM; return -1; }
    struct timespec abs;
    if (ts) {
        clock_gettime(CLOCK_MONOTONIC, &abs);
        if (cmd == 0) {
            ts_add(&abs, ts);
        } else if (op & 256) { // an absolute CLOCK_REALTIME time: as monotonic
            struct timespec now_real, left;
            clock_gettime(CLOCK_REALTIME, &now_real);
            long long ns = (ts->tv_sec - now_real.tv_sec) * 1000000000LL + (ts->tv_nsec - now_real.tv_nsec);
            if (ns < 0) ns = 0;
            left.tv_sec = (time_t)(ns / 1000000000LL);
            left.tv_nsec = (long)(ns % 1000000000LL);
            ts_add(&abs, &left);
        } else {
            abs = *ts;
        }
    }
    const unsigned b = xfx_bucket(uaddr);
    xfx_where = 1;
    pthread_mutex_lock(&xfx[b].m);
    if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val) {
        pthread_mutex_unlock(&xfx[b].m);
        xfx_where = 0;
        errno = EAGAIN;
        return -1;
    }
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        me->since = now.tv_sec + now.tv_nsec / 1e9;
        me->thread = (unsigned long)(uintptr_t)pthread_self();
    }
    me->addr = uaddr, me->val = val, me->woken = 0, me->next = xfx[b].head, xfx[b].head = me;
    int rc = 0;
    xfx_where = 2;
    while (!me->woken && rc != ETIMEDOUT)
        rc = ts ? pthread_cond_timedwait(&me->cv, &xfx[b].m, &abs) : pthread_cond_wait(&me->cv, &xfx[b].m);
    if (!me->woken) // timed out: still queued, taken out
        for (xfx_node **pp = &xfx[b].head; *pp; pp = &(*pp)->next)
            if (*pp == me) { *pp = me->next; break; }
    const int woken = me->woken;
    pthread_mutex_unlock(&xfx[b].m);
    xfx_where = 0;
    if (!woken) { errno = ETIMEDOUT; return -1; }
    return 0;
}
static long xfx_wake_op(int *uaddr, int val, int val2, int *uaddr2, int val3) {
    int op = (val3 >> 28) & 7, cmp = (val3 >> 24) & 15;
    int oparg = (val3 >> 12) & 0xfff, cmparg = val3 & 0xfff;
    if (oparg & 0x800) oparg |= ~0xfff;
    if (cmparg & 0x800) cmparg |= ~0xfff;
    if ((val3 >> 28) & 8) oparg = 1 << (oparg & 31);
    int old = __atomic_load_n(uaddr2, __ATOMIC_SEQ_CST), nv;
    do {
        switch (op) {
        case 0: nv = oparg; break;
        case 1: nv = old + oparg; break;
        case 2: nv = old | oparg; break;
        case 3: nv = old & ~oparg; break;
        default: nv = old ^ oparg; break;
        }
    } while (!__atomic_compare_exchange_n(uaddr2, &old, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    int w = xfx_wake(uaddr, val), pass;
    switch (cmp) {
    case 0: pass = old == cmparg; break;
    case 1: pass = old != cmparg; break;
    case 2: pass = old < cmparg; break;
    case 3: pass = old <= cmparg; break;
    case 4: pass = old > cmparg; break;
    default: pass = old >= cmparg; break;
    }
    if (pass) w += xfx_wake(uaddr2, val2);
    return w;
}
// Each sleeper now (droid_futex_report, while the frames stop): one whose word is no longer what it
// slept on is a wake that never came
static void xfx_report(void) {
    pthread_once(&xfx_once, xfx_init);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const double now = t.tv_sec + t.tv_nsec / 1e9;
    int n = 0, lost = 0, long_told = 0;
    for (int b = 0; b < XFX_BUCKETS; b++) {
        pthread_mutex_lock(&xfx[b].m);
        for (xfx_node *w = xfx[b].head; w; w = w->next) {
            n++;
            const int word = __atomic_load_n(w->addr, __ATOMIC_SEQ_CST);
            extern pthread_t droid_x86_present_thread; // vulkan_bridge.c
            const int presenting = w->thread == (unsigned long)(uintptr_t)droid_x86_present_thread;
            if ((now - w->since >= 2.0 || presenting) && long_told++ < 40) { // (each sleeper of 2 s or more: its word and thread)
                droid_log("futex: thread %#lx%s asleep %.1f s on %p (word %d, slept on %d)", w->thread,
                          presenting ? " (presenting frames)" : "", now - w->since, (void *)w->addr, word, w->val);
                int told = 0; // and the last wakes of its word (or within 64 bytes), newest first
                const unsigned end = xfx_ring_pos;
                for (unsigned k = 0; k < XFX_RING && k < end && told < 4; k++) {
                    const unsigned i = (end - 1 - k) % XFX_RING;
                    const intptr_t d = (const char *)xfx_ring[i].addr - (const char *)w->addr;
                    if (!xfx_ring[i].addr || d < -64 || d > 64) continue;
                    droid_log("futex:   woken %.2f s ago on %p by thread %#lx", now - xfx_ring[i].at, (void *)xfx_ring[i].addr,
                              xfx_ring[i].thread);
                    told++;
                }
                if (!told) droid_log("futex:   no wake on that word among the last %d", XFX_RING);
            }
            if (word != w->val && lost++ < 8)
                droid_log("futex: an x86 wait on %p sleeps on: word %d, was %d - CHANGED, no wake came", (void *)w->addr, word, w->val);
        }
        pthread_mutex_unlock(&xfx[b].m);
    }
    droid_log("futex: %d x86 waits asleep now (%d lost)", n, lost);
}
static long xfx_futex(int *uaddr, int op, int val, const struct timespec *ts, int *uaddr2, int val3) {
    pthread_once(&xfx_once, xfx_init);
    const int cmd = op & 0x7f;
    xfx_last_cmd = op;
    switch (cmd) {
    case 0: case 9: return xfx_wait(uaddr, op, cmd, val, ts);             // WAIT / WAIT_BITSET
    case 1: case 10: return xfx_wake(uaddr, val);                          // WAKE / WAKE_BITSET
    case 5: return xfx_wake_op(uaddr, val, (int)(intptr_t)ts, uaddr2, val3); // WAKE_OP
    case 3: case 4: {                                                      // (CMP_)REQUEUE: all woken
        if (cmd == 4 && __atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val3) { errno = EAGAIN; return -1; }
        int w = xfx_wake(uaddr, 0x7fffffff);
        if (uaddr2) xfx_wake(uaddr2, 0x7fffffff);
        return w < val ? w : val;
    }
    }
    droid_log("x86: futex op %d not handled", cmd);
    errno = ENOSYS;
    return -1;
}

int arm_in_sig_handler(void), arm_sig_log_on(void), arm_thread_index(void); // arm_cpu.cpp
static long arm_futex_real(int *uaddr, int op, int val, const struct timespec *ts, int *uaddr2, int val3);
static long arm_futex(int *uaddr, int op, int val, const struct timespec *ts, int *uaddr2, int val3) {
    if (!arm_sig_log_on()) return arm_futex_real(uaddr, op, val, ts, uaddr2, val3);
    const int cmd = op & 0x7f, in_h = arm_in_sig_handler();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    // DROID_FUTEX_WATCH=<the low 12 bits, hex>: every call on words there (and the one after)
    static long watch = -2;
    if (watch == -2) watch = getenv("DROID_FUTEX_WATCH") ? strtol(getenv("DROID_FUTEX_WATCH"), NULL, 16) : -1;
    const int watched = watch >= 0 && (((uintptr_t)uaddr & 0xff8) == ((uintptr_t)watch & 0xff8));
    if (watched)
        droid_log("fx: thread %d op %d on %p val %d word %d%s", arm_thread_index(), cmd, (void *)uaddr, val,
                  uaddr ? *uaddr : 0, in_h ? " (in a handler)" : "");
    if (in_h) droid_log("sig: thread %d in its handler: futex op %d on %p (val %d, word %d)", arm_thread_index(), cmd,
                        (void *)uaddr, val, uaddr ? *uaddr : 0);
    long r = arm_futex_real(uaddr, op, val, ts, uaddr2, val3);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (watched) droid_log("fx: thread %d op %d on %p -> %ld after %.0f ms (word now %d)", arm_thread_index(), cmd,
                           (void *)uaddr, r, ms, uaddr ? *uaddr : 0);
    if (in_h || ms > 2000)
        droid_log("sig: thread %d futex op %d on %p -> %ld after %.0f ms%s", arm_thread_index(), cmd, (void *)uaddr, r, ms,
                  in_h ? " (in its handler)" : "");
    return r;
}
static long arm_futex_real(int *uaddr, int op, int val, const struct timespec *ts, int *uaddr2, int val3) {
    extern int droid_x86_game;
    if (droid_x86_game) { // (X86Native: its own futex, above; counted only while the frames stop)
        extern volatile int droid_fx_diag;
        if (droid_fx_diag) fx_stat_note((op & 0x7f) == 5 ? uaddr2 : uaddr, ((op & 0x7f) == 0 || (op & 0x7f) == 9) ? 0 : 2);
        const long r = xfx_futex(uaddr, op, val, ts, uaddr2, val3);
        if (droid_fx_diag && r < 0 && errno == EAGAIN) fx_stat_note(uaddr, 1);
        return r;
    }
    pthread_once(&fx_once, fx_setup);
    int cmd = op & 0x7f; // without FUTEX_PRIVATE_FLAG (128) / FUTEX_CLOCK_REALTIME (256)
    static unsigned char seen[16];
    if (cmd < 16 && !__atomic_exchange_n(&seen[cmd], 1, __ATOMIC_RELAXED))
        droid_log("arm: futex op %d first used (flags %#x)", cmd, op & ~0x7f);
    unsigned b = fx_bucket(uaddr);
    if (cmd == 5) return fx_wake_op(uaddr, val, (int)(intptr_t)ts, uaddr2, val3);
    if (cmd == 3 || cmd == 4) { // REQUEUE: wake both; waiters re-check (a spurious wake is allowed)
        int w = fx_wake(b);
        if (uaddr2) fx_wake(fx_bucket(uaddr2));
        return w < val ? w : val;
    }
    switch (cmd) {
    case 0:   // FUTEX_WAIT (relative timeout)
    case 9: { // FUTEX_WAIT_BITSET (absolute timeout)
        pthread_mutex_lock(&fx_lock[b]);
        if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val) {
            pthread_mutex_unlock(&fx_lock[b]);
            errno = EAGAIN;
            return -1;
        }
        // FUTEX_SIGNAL_FIRST_GAMES: the bucket is told before the signal check. Else a GC's pause
        // signal sent between the check and the telling found no bucket to kick, and the thread
        // slept on with it pending: the GC waited for it for ever, the game froze (Vector's
        // 113 MB story download, ~2%, 10 threads "IN syscall(0x62) SIGNAL PENDING", 2026-11-01).
        static int sig_first = -1;
        if (sig_first < 0) sig_first = droid_game_in(FUTEX_SIGNAL_FIRST_GAMES) != 0;
        if (sig_first) arm_sig_wait_futex((int)b);
        if (arm_sig_waiting()) { // a signal first (its handler runs as this call returns)
            if (sig_first) arm_sig_wait_futex(-1);
            pthread_mutex_unlock(&fx_lock[b]);
            errno = EINTR;
            return -1;
        }
        fx_waiters[b]++;
        arm_sig_wait_futex((int)b);
        int rc;
        if (!ts && sig_first) { // (FUTEX_SIGNAL_FIRST_GAMES) in 100 ms slices: a GC's pause signal
            for (;;) {          // whose kick was missed is still seen within 100 ms
                struct timespec abs, slice = { 0, 100000000 };
                clock_gettime(CLOCK_MONOTONIC, &abs);
                ts_add(&abs, &slice);
                rc = pthread_cond_timedwait(&fx_cond[b], &fx_lock[b], &abs);
                if (rc != ETIMEDOUT) break;      // woken (a spurious wake is allowed)
                if (arm_sig_waiting()) { // the signal: EINTR below
                    static int told;
                    if (told++ < 30) droid_log("sig: thread %d: a futex wait saw its pending signal after a missed kick", arm_thread_index());
                    rc = 0;
                    break;
                }
                if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val) { rc = 0; break; } // a wake we missed
            }
        } else if (!ts) {
            rc = pthread_cond_wait(&fx_cond[b], &fx_lock[b]);
        } else {
            struct timespec abs;
            clock_gettime(CLOCK_MONOTONIC, &abs);
            if (cmd == 0) {
                ts_add(&abs, ts);
            } else if (op & 256) { // an absolute CLOCK_REALTIME time: as monotonic
                struct timespec now_real, left;
                clock_gettime(CLOCK_REALTIME, &now_real);
                long long ns = (ts->tv_sec - now_real.tv_sec) * 1000000000LL + (ts->tv_nsec - now_real.tv_nsec);
                if (ns < 0) ns = 0;
                left.tv_sec = (time_t)(ns / 1000000000LL);
                left.tv_nsec = (long)(ns % 1000000000LL);
                ts_add(&abs, &left);
            } else {
                abs = *ts;
            }
            rc = pthread_cond_timedwait(&fx_cond[b], &fx_lock[b], &abs);
        }
        fx_waiters[b]--;
        arm_sig_wait_futex(-1);
        pthread_mutex_unlock(&fx_lock[b]);
        if (rc != ETIMEDOUT && arm_sig_waiting()) {
            errno = EINTR;
            return -1;
        }
        if (rc == ETIMEDOUT) {
            errno = ETIMEDOUT;
            return -1;
        }
        return 0;
    }
    case 1:    // FUTEX_WAKE
    case 10: { // FUTEX_WAKE_BITSET
        int w = fx_wake(b);
        return w < val ? w : val;
    }
    }
    droid_log("arm: futex op %d not handled", op);
    errno = ENOSYS;
    return -1;
}

// syscall(SYS_rt_sigaction / SYS_rt_sigprocmask) by number (V8 in Shadow Fight 3 / 4 and
// Vector: answered "not there", it stopped on a fatal check). The kernel's struct sigaction
// on arm64: handler, flags (8 bytes), restorer, mask - not bionic's order.
static long raw_sigaction(int sig, const unsigned char *act, unsigned char *old) {
    uint64_t handler = ~0ull, flags = 0, mask = 0, oh = 0, om = 0;
    int of = 0;
    if (act) {
        memcpy(&handler, act, 8);
        memcpy(&flags, act + 8, 8);
        memcpy(&mask, act + 24, 8);
    }
    if (arm_sig_action(sig, handler, mask, (int)flags, &oh, &om, &of) != 0) return -1;
    if (old) {
        uint64_t f64 = (uint64_t)(uint32_t)of, zero = 0;
        memcpy(old, &oh, 8);
        memcpy(old + 8, &f64, 8);
        memcpy(old + 16, &zero, 8);
        memcpy(old + 24, &om, 8);
    }
    return 0;
}

static long arm_syscall(long n, long a, long b, long c, long d, long e, long f) {
    (void)f;
    switch (n) {
    case 134: return raw_sigaction((int)a, (const unsigned char *)b, (unsigned char *)c); // rt_sigaction
    case 135: return arm_sig_mask((int)a, (const uint64_t *)b, (uint64_t *)c) == 0 ? 0 : -1; // rt_sigprocmask
    case 98: return arm_futex((int *)a, (int)b, (int)c, (const struct timespec *)d, (int *)e, (int)f); // futex
    case 122: return 0;                                // sched_setaffinity
    case 123: memset((void *)c, 0, (size_t)b); if (b) *(unsigned char *)c = (unsigned char)((1u << droid_game_cpus()) - 1); return 8; // sched_getaffinity
    case 124: return sched_yield();                    // sched_yield
    case 172: return getpid();                         // getpid
    case 178: return (long)((uintptr_t)pthread_self() & 0x7fffffff); // gettid
    case 278: arc4random_buf((void *)a, (size_t)b); return b; // getrandom
    }
    { // the rest as a raw system call is (its arm64 number to our layer's function: mprotect, read,
      // openat...): syscall(226) - mprotect - unanswered sent a Genshin Impact thread on with a bad
      // value, a read at 0x1, entering its world (2026-11-29)
        long arm_linux_syscall(long n, const uint64_t *a);
        int droid_linux_errno(int e);
        const uint64_t args[6] = { (uint64_t)a, (uint64_t)b, (uint64_t)c, (uint64_t)d, (uint64_t)e, (uint64_t)f };
        const long r = arm_linux_syscall(n, args);
        if (r != -38) { // (-ENOSYS: not one we have)
            if (r < 0 && r >= -4095) { // Linux's -errno: the console's errno, as the game reads it back
                int host = 0;
                for (int k = 1; k < 256 && !host; k++)
                    if (droid_linux_errno(k) == (int)-r) host = k;
                errno = host ? host : EINVAL;
                return -1;
            }
            return r;
        }
    }
    static unsigned char warned[512];
    if (n >= 0 && n < 512 && !warned[n]) {
        warned[n] = 1;
        droid_log("arm: syscall %ld not handled", n);
    }
    errno = ENOSYS;
    return -1;
}

// libc's syscall() by its arm64 number, for x86_imports.c (an x86-64 library's syscall(), its
// numbers turned into arm64's first)
long droid_arm64_syscall(long n, long a, long b, long c, long d, long e, long f) { return arm_syscall(n, a, b, c, d, e, f); }

// A raw Linux system call (svc #0 in the game's own code: packers and anti-cheat skip libc):
// by its arm64 number to the function our layer has for it; Linux's -errno on failure.
void *linux_abi_resolve(const char *name);
int droid_linux_errno(int e);
long arm_linux_syscall(long n, const uint64_t *a) {
    extern int droid_host_trace;
    void droid_trace_write(const char *line, int n); // arm_cpu.cpp: trace.txt, a write() a line
    if (droid_host_trace || n == 93 || n == 94 || (n >= 129 && n <= 131)) { // (exits and kills: always)
        static int lines;
        char line[200];
        const int k = snprintf(line, sizeof(line), "rawsys: [%#llx] %ld(%#llx, %#llx, %#llx, %#llx)\n",
                               (unsigned long long)(uintptr_t)pthread_self(), n, (unsigned long long)a[0],
                               (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
        if (lines++ < 200000) droid_trace_write(line, k);
    }
    { // after a silent end (app_main.c): every raw call but futex waits, up to 5000
        extern int droid_log_detail;
        static int detail_lines;
        if (droid_log_detail && n != 98 && detail_lines < 5000) {
            detail_lines++;
            droid_log("arm: raw syscall %ld (%#llx, %#llx, %#llx)", n, (unsigned long long)a[0], (unsigned long long)a[1],
                      (unsigned long long)a[2]);
        }
    }
    static const struct { int nr; const char *fn; } calls[] = {
        { 17, "getcwd" }, { 23, "dup" }, { 25, "fcntl" }, { 29, "ioctl" }, { 34, "mkdirat" },
        { 43, "statfs" }, { 44, "fstatfs" }, // FIX-304: sin el 44 el anti-trampas patea
        { 46, "ftruncate" }, { 48, "faccessat" }, { 56, "openat" }, { 57, "close" }, { 61, "getdents64" },
        { 62, "lseek" }, { 63, "read" }, { 64, "write" }, { 65, "readv" }, { 66, "writev" },
        { 67, "pread64" }, { 68, "pwrite64" }, { 78, "readlinkat" }, { 79, "fstatat" }, { 80, "fstat" },
        { 101, "nanosleep" }, { 113, "clock_gettime" }, { 160, "uname" }, { 169, "gettimeofday" },
        { 198, "socket" }, { 203, "connect" }, { 215, "munmap" }, { 216, "mremap" }, { 222, "mmap" },
        { 226, "mprotect" }, { 227, "msync" }, { 232, "mincore" }, { 233, "madvise" },
        { 283, "timerfd_create" }, { 284, "timerfd_settime" }, { 285, "timerfd_gettime" },
    };
    long r = -1;
    int handled = 0;
    switch (n) {
    case 93: case 94: { // exit / exit_group: who ended it goes to the log first (a protector's own
        // svc exit: PUBG Mobile's ACE ended the title with no word, 2026-11-29)
        extern void arm_guest_fp_chain(const char *why);
        void droid_log_flush(void);
        droid_log("arm: the game ends itself (raw syscall %ld, code %lld)", n, (long long)a[0]);
        arm_guest_fp_chain("raw exit");
        droid_log_flush();
        exit((int)a[0]); // (atexit: the run marker goes too)
    }
    case 117: return 0;                        // ptrace: "not traced"
    case 129: case 130: case 131: return 0;    // kill / tkill / tgkill: nothing to do
    case 134: return raw_sigaction((int)a[0], (const unsigned char *)a[1], (unsigned char *)a[2]) == 0 ? 0 : -22;
    case 135: return arm_sig_mask((int)a[0], (const uint64_t *)a[1], (uint64_t *)a[2]) == 0 ? 0 : -22;
    case 167:                                  // prctl: PR_SET_NAME (thread_place.c)
        if (a[0] == 15) thread_place_named(pthread_self(), (const char *)a[1]);
        return 0;
    case 172: return getpid();
    case 174: case 175: case 176: case 177: return 0; // getuid & co.: root-less 0? an app's uid
    case 178: return (long)((uintptr_t)pthread_self() & 0x7fffffff);
    case 98: case 122: case 123: case 124: case 278: // futex, affinity, yield, getrandom
        r = arm_syscall(n, (long)a[0], (long)a[1], (long)a[2], (long)a[3], (long)a[4], (long)a[5]);
        handled = 1;
        break;
    }
    if (!handled) {
        const char *name = NULL;
        for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
            if (calls[i].nr == n) name = calls[i].fn;
        typedef long (*fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        fn6 f = NULL;
        const char *opath = (const char *)(uintptr_t)a[1]; // the path openat is to open
        // AT_FDCWD, or a full path (the folder then doesn't count: Hay Day's unpacker)
        if (name && !strcmp(name, "openat") &&
            ((int)a[0] == -100 || (a[1] > 0x10000 && *(const char *)a[1] == '/'))) {
            name = "open";
            static int paths;
            if (paths++ < 16) droid_log("arm: raw openat %s", (const char *)a[1]);
            // EAC opens split_config.arm64_v8a.apk (an installed app's name); the bundle made it
            // config.arm64_v8a.apk. Redirect, else "Missing required file" -> untrusted platform.
            const char *p = (const char *)a[1];
            const char *sc = strstr(p, "/apk/split_config.");
            if (sc) {
                char rp[600];
                size_t pre = (size_t)(sc - p) + 5;
                snprintf(rp, sizeof(rp), "%.*sconfig.%s", (int)pre, p, sc + strlen("/apk/split_config."));
                static __thread char tbuf[600]; memcpy(tbuf, rp, sizeof(rp)); opath = tbuf;
                static int dbg; if (dbg++ < 4) droid_log("split_redirect: %s -> %s", p, opath);
            }
        }
        if (name) f = (fn6)linux_abi_resolve(name);
        if (!f && name) f = (fn6)droid_resolve(name);
        static unsigned char said[512];
        if (n >= 0 && n < 512 && !said[n]) {
            said[n] = 1;
            droid_log("arm: raw syscall %ld (%s)%s", n, name ? name : "?", f ? "" : ": not handled");
        }
        if (!f) return -38; // -ENOSYS
        errno = 0;
        r = name && !strcmp(name, "open") ? f((uint64_t)(uintptr_t)opath, a[2], a[3], 0, 0, 0)
                                          : f(a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    if (r == -1 && errno) return -droid_linux_errno(errno);
    return r;
}

// AT_HWCAP: HWCAP_ATOMICS (ARMv8.1 LSE: our dynarmic has them, third_party/patches/dynarmic_lse.py) -
// a game built with the NDK's outline atomics then makes each atomic one locked x86 instruction, not
// an LDXR/STXR loop (with the exact exclusive monitor: one lock for every thread - Genshin Impact's
// data load had ~80% of its ARM time there, 1 fps). tools.txt "NoLSE": none, as before.
int droid_tool(const char *name); // game_settings.c
// The rest as /proc/cpuinfo says (fp asimd aes pmull sha1 sha2 crc32; dynarmic translates them all):
// with no bits a library choosing its code by AT_HWCAP (BoringSSL's AES-GCM and SHA, zlib's CRC32)
// took its slow plain-C paths. tools.txt "NoHwcapCrypto": only ATOMICS, as before.
static unsigned long arm_getauxval(unsigned long type) {
    enum { AT_HWCAP_ = 16, HWCAP_ATOMICS_ = 1u << 8 };
    enum { HWCAP_FP_ = 1, HWCAP_ASIMD_ = 2, HWCAP_AES_ = 8, HWCAP_PMULL_ = 16, HWCAP_SHA1_ = 32, HWCAP_SHA2_ = 64,
           HWCAP_CRC32_ = 128 };
    if (type == AT_HWCAP_) {
        unsigned long v = droid_tool("NoLSE") ? 0 : HWCAP_ATOMICS_;
        if (!droid_tool("NoHwcapCrypto"))
            v |= HWCAP_FP_ | HWCAP_ASIMD_ | HWCAP_AES_ | HWCAP_PMULL_ | HWCAP_SHA1_ | HWCAP_SHA2_ | HWCAP_CRC32_;
        return v;
    }
    return 0;
}

// Android's system properties, as the device the Java side describes (android.os.Build in
// jni_impl.c: Sony "PlayStation 5", Android 11). Every one was empty before: Unity builds
// SystemInfo.deviceModel from ro.product.manufacturer and ro.product.model, so it was "" - and a
// game that hands it on had its request refused: Among Us's guest account
// (EOS_Connect_CreateDeviceId with DeviceModel "": EOS_InvalidParameters, then "TempAccountError",
// 2026-11-27). A name not here is still empty; the first ones asked are in the log.
static int arm_system_property_get(const char *name, char *value);
int droid_system_property_get(const char *name, char *value) { return arm_system_property_get(name, value); } // (x86_imports.c)
static int arm_system_property_get(const char *name, char *value) {
    static const struct { const char *name, *value; } props[] = {
        // Xiaomi 24049RN28L - a real, well-known Android phone. EAC checks the device against known
        // Android devices and "PlayStation 5" (the previous fake) was not recognized as trusted.
        { "ro.product.model", "24049RN28L" }, { "ro.product.manufacturer", "Xiaomi" },
        { "ro.product.brand", "Redmi" }, { "ro.product.device", "tides" }, { "ro.product.name", "tides_global" },
        { "ro.product.board", "tides" }, { "ro.hardware", "mt6768" }, { "ro.board.platform", "mt6768" },
        { "ro.product.system.model", "24049RN28L" }, { "ro.product.system.manufacturer", "Xiaomi" },
        { "ro.product.system.brand", "Redmi" }, { "ro.product.system.device", "tides" }, { "ro.product.system.name", "tides_global" },
        { "ro.product.vendor.model", "24049RN28L" }, { "ro.product.vendor.manufacturer", "Xiaomi" },
        { "ro.product.vendor.brand", "Redmi" }, { "ro.product.vendor.device", "tides" }, { "ro.product.vendor.name", "tides_global" },
        { "ro.build.version.sdk", "35" }, { "ro.build.version.release", "15" }, { "ro.build.version.codename", "REL" },
        { "ro.build.version.incremental", "OS2.0.203.0.VNTMIXM" }, { "ro.build.version.security_patch", "2025-11-01" },
        { "ro.build.id", "AP3A.240905.015.A2" }, { "ro.build.display.id", "AP3A.240905.015.A2" }, { "ro.build.type", "user" },
        { "ro.build.tags", "release-keys" }, { "ro.build.fingerprint", "Redmi/tides_global/tides:15/AP3A.240905.015.A2/OS2.0.203.0.VNTMIXM:user/release-keys" },
        { "ro.build.characteristics", "user" }, { "ro.build.product", "tides" },
        // ro.arch empty: a real Redmi reports nothing for it (getprop ro.arch -> ""), and libEAC
        // calls __system_property_get on it twice at startup (+0xb04c8, +0xb098c). Hydroid
        // answered "aarch64", a value no Android gives.
        { "ro.arch", "" }, { "ro.product.cpu.abi", "arm64-v8a" }, { "ro.product.cpu.abilist", "arm64-v8a" },
        { "ro.product.cpu.abilist64", "arm64-v8a" }, { "ro.product.cpu.abilist32", "" },
        // the rest of the properties EAC reads natively (all empty before: it checked them and, finding some
        // missing, flagged the machine as an untrusted platform)
        { "ro.build.date", "2025-11-01" }, { "ro.soc.model", "MT6769" }, { "ro.bootloader", "unknown" },
        // the rest libEOSSDK reads natively for the device identity (all empty before -> untrusted platform)
        { "ro.hardware.chipname", "mt6768" }, { "ro.soc.manufacturer", "Mediatek" }, { "ro.build.changelist", "0" },
        { "ro.dalvik.vm.native.bridge", "com.android.art" },
        // (ro.debuggable and ro.secure are not in a phone's property service at all: getprop on a
        // Redmi returns nothing for both, and returning 0/1 marked the machine as one that cares)
        { "ro.product.first_api_level", "35" },
        { "ro.product.locale", "en-US" }, { "persist.sys.locale", "en-US" }, { "ro.sf.lcd_density", "440" },
        { "ro.opengles.version", "196610" }, // OpenGL ES 3.2
        { "ro.kernel.version", "5.15.123-android13-8-g8ca4fd00b8e0" }, { "ro.hardware.vulkan", "mali" },
        { "ro.hardware.egl", "meow" }, { "ro.boot.verifiedbootstate", "green" },
        { "ro.boot.flash.locked", "1" }, { "ro.boot.veritymode", "enforcing" },
        { "ro.crypto.state", "encrypted" }, { "ro.build.flavor", "tides_global-user" },
        // The two a real Android has that were missing (a Redmi 24049RN28L, the phone Fortnite
        // runs on): its bootloader is unlocked-for-reporting as "unknown" and secureboot says
        // locked. Hydroid had neither, and libEAC reads ro.boot.* as a set.
        // The rest of the Redmi 24049RN28L's own partition props (getprop, 2029 entries on it):
        // an app's PackageManager reads these and a missing marketname is a phone built in a lab.
        { "ro.product.odm.model", "24049RN28L" }, { "ro.product.odm.brand", "Redmi" },
        { "ro.product.odm.device", "tides" }, { "ro.product.odm.manufacturer", "Xiaomi" },
        { "ro.product.odm.name", "tides_global" }, { "ro.product.odm.marketname", "Redmi 13" },
        { "ro.product.odm.cert", "24049RN28L" }, { "ro.product.vendor.marketname", "Redmi 13" },
        { "ro.product.system.marketname", "Redmi 13" }, { "ro.product.marketname", "Redmi 13" },
        { "ro.product.odm_dlkm.device", "moon" }, { "ro.product.odm_dlkm.model", "moon" },
        { "ro.product.odm_dlkm.brand", "Redmi" }, { "ro.product.odm_dlkm.manufacturer", "Xiaomi" },
        { "ro.boot.hardware", "mt6768" },
        { "ro.force.debuggable", "0" }, { "ro.secureboot.devicelock", "1" },
        { "ro.secureboot.lockstate", "locked" },
    };
    const char *found = NULL;
    for (size_t i = 0; name && i < sizeof(props) / sizeof(props[0]) && !found; i++)
        if (!strcmp(props[i].name, name)) found = props[i].value;
    // the language: the console's (droid_locale.c), not the table's English
    if (name && (!strcmp(name, "ro.product.locale") || !strcmp(name, "persist.sys.locale"))) found = droid_locale_tag();
    // Android's own switch for Swappy (Android's frame pacing library) on, for Unreal games: Swappy's
    // pacing on our vsync made Fortnite wait in it each frame - 4 fps; without it 25-30 fps, the game
    // thread at work instead of waiting (2026-11-29). The game swaps by itself, as with Swappy off on a
    // phone. tools.txt "NoSwappy": off for every game; "Swappy": kept on (Unreal too).
    extern int droid_quirks; // app_main.c: QUIRK_UNREAL 4
    if (!found && name && !strcmp(name, "swappy.disable") && !droid_tool("Swappy") &&
        ((droid_quirks & 4) || droid_tool("NoSwappy")))
        found = "1";
    // log every property name once (with the value returned for it): EAC reads a lot of them and I want to see all
    static const char *seen[128];
    static int nseen = 0;
    if (name) {
        int isnew = 1;
        for (int k = 0; k < nseen; k++)
            if (!strcmp(seen[k], name)) { isnew = 0; break; }
        if (isnew) {
            if (nseen < 128) seen[nseen++] = name;
            droid_log("prop: %s -> %s", name, found ? (*found ? found : "(empty)") : "(not set)");
        }
    }
    if (!value) return 0;
    snprintf(value, 92, "%s", found ? found : ""); // PROP_VALUE_MAX
    return (int)strlen(value);
}

static int arm_memfd_create(const char *name, unsigned flags) {
    (void)name; (void)flags;
    errno = ENOSYS;
    return -1;
}

#define A(name, fn) { name, (void *)fn }
static const struct { const char *name; void *fn; } arm_table[] = {
    A("vsnprintf", arm_vsnprintf), A("vsprintf", arm_vsprintf), A("vasprintf", arm_vasprintf),
    A("vprintf", arm_vprintf), A("vfprintf", arm_vfprintf), A("vsscanf", arm_vsscanf), A("sscanf", arm_sscanf),
    A("__android_log_vprint", arm_android_log_vprint),
    A("eglGetProcAddress", arm_egl_get_proc_address),
    A("pthread_create", arm_pthread_create), A("pthread_exit", arm_pthread_exit),
    A("pthread_once", arm_pthread_once), A("pthread_key_create", arm_pthread_key_create),
    A("pthread_key_delete", arm_pthread_key_delete),
    A("qsort", arm_qsort), A("bsearch", arm_bsearch), A("atexit", arm_atexit),
    A("__cxa_thread_atexit_impl", arm_atexit),
    A("AAudioStreamBuilder_setDataCallback", arm_aaudio_set_data_callback),
    A("scandir", arm_scandir), A("scandir64", arm_scandir),
    A("syscall", arm_syscall), A("getauxval", arm_getauxval),
    A("__system_property_get", arm_system_property_get), A("memfd_create", arm_memfd_create),
};

// Some names link but the console's libc doesn't really have them (the import
// comes out NULL or garbage): only executable addresses go to ARM code.
int sceKernelQueryMemoryProtection(void *addr, void **start, void **end, uint32_t *prot);

static int is_code(void *p) {
    void *start = NULL, *end = NULL;
    uint32_t prot = 0;
    return p && sceKernelQueryMemoryProtection(p, &start, &end, &prot) == 0 && (prot & 0x4);
}

// memcpy / memset up to 256 bytes as ARM code in the guest, bigger ones to the host's (its
// thunk's address in the slot after each routine). A host call costs far more than a small
// copy: Shadow Fight 2's C# AES copied 16 bytes 7.4 million times while it loaded (a
// 16-second frame). title/../scratchpad smallcopy.S, assembled with the NDK's clang:
static const uint32_t small_code[] = { // (sized by its words: a fixed [42] cut strcmp off)
    // copy: x0 dst, x1 src, x2 n
    0xf104005f, 0x540001c8, 0xaa0003e3, 0xf100405f, 0x540000a3, 0xa8c11424, 0xa8811464, 0xd1004042,
    0x17fffffb, 0xb40000a2, 0x38401424, 0x38001464, 0xd1000442, 0x17fffffc, 0xd65f03c0, 0x58000070,
    0xd61f0200, 0xd503201f, 0x00000000, 0x00000000, // copy_slot (words 18-19)
    // fill: x0 dst, w1 byte, x2 n
    0xf104005f, 0x54000208, 0xaa0003e3, 0x92401c24, 0xaa042084, 0xaa044084, 0xaa048084, 0xf100405f,
    0x54000083, 0xa8811064, 0xd1004042, 0x17fffffc, 0xb4000082, 0x38001464, 0xd1000442, 0x17fffffd,
    0xd65f03c0, 0x58000070, 0xd61f0200, 0xd503201f, 0x00000000, 0x00000000, // fill_slot (words 40-41)
    // strcmp (words 42-48), all in ARM code: a byte loop (il2cpp's class lookups by name made
    // 1.5 million host calls while Among Us started)
    0x38401402, 0x38401423, 0x7100045f, 0x7a432040, 0x54ffff80, 0x4b030040, 0xd65f03c0,
    // pthread_getspecific (words 49-56) / pthread_setspecific (57-65) / pthread_self (66-69):
    // the game's per-thread values at tpidr_el0 - 4096 (256 keys), its thread's id at
    // tpidr_el0 - 2048 (arm_cpu.cpp fills them): no host call. Unity's main thread made 19
    // million of these in a Vector run, 800 000 calls a second in its slow menus. asm/keys.S
    0xd53bd041, 0xd1400421, 0x7104001f, 0x54000062, 0xf8605820, 0xd65f03c0, 0xd2800000, 0xd65f03c0,
    0xd53bd042, 0xd1400442, 0x7104001f, 0x54000082, 0xf8205841, 0x52800000, 0xd65f03c0, 0x528002c0,
    0xd65f03c0,
    0xd53bd040, 0xd1200000, 0xf9400000, 0xd65f03c0,
    // setjmp (words 70-83) / longjmp (84-98): the ARM registers a jump keeps (x19-x30, sp, d8-d15)
    // in the game's jmp_buf, as bionic's. The host can't save ARM state from a host call: our
    // longjmp stopped the game (Candy Crush's image decoder, libpng's error path). asm/jmp.S
    0xa9005013, 0xa9015815, 0xa9026017, 0xa9036819, 0xa904701b, 0xa905781d, 0x910003e1, 0xf9003001,
    0x6d06a408, 0x6d07ac0a, 0x6d08b40c, 0x6d09bc0e, 0x52800000, 0xd65f03c0,
    0xa9405013, 0xa9415815, 0xa9426017, 0xa9436819, 0xa944701b, 0xa945781d, 0xf9403002, 0x9100005f,
    0x6d46a408, 0x6d47ac0a, 0x6d48b40c, 0x6d49bc0e, 0x7100003f, 0x1a9f1420, 0xd65f03c0,
    // memmove (words 99-128) up to 256 bytes, forward or backward as the two overlap; bigger to
    // the host's (memmove_slot: words 127-128). Sonic Dash's il2cpp made 3 million 1-byte
    // memmoves in one 300 ms hitch, each a host call. asm/memmove.S
    0xf104005f, 0x54000308, 0xaa0003e3, 0xcb010004, 0xeb02009f, 0x54000183, 0xf100405f, 0x540000a3,
    0xa8c11825, 0xa8811865, 0xd1004042, 0x17fffffb, 0xb4000182, 0x38401425, 0x38001465, 0xd1000442,
    0x17fffffc, 0x8b020021, 0x8b020063, 0xb40000a2, 0x385ffc25, 0x381ffc65, 0xd1000442, 0x17fffffc,
    0xd65f03c0, 0x58000070, 0xd61f0200, 0xd503201f, 0x00000000, 0x00000000,
};
#define ARM_MEMMOVE_GAMES "com.sega.sonicdash,com.sega.sonicboomandroid" // memmove in ARM code
// (Roblox: its setjmp at libroblox 0x20fe560 went to the host's, which saves nothing, and its
// longjmp would stop the game - with SharedJit it died there, __stack_chk_fail, 2026-12-06)
#define ARM_JMP_GAMES "com.king.candycrushsaga,com.roblox." // setjmp / longjmp in ARM code
static int is_setjmp(const char *n) { return !strcmp(n, "setjmp") || !strcmp(n, "_setjmp") || !strcmp(n, "sigsetjmp"); }
static int is_longjmp(const char *n) { return !strcmp(n, "longjmp") || !strcmp(n, "_longjmp") || !strcmp(n, "siglongjmp"); }
void *droid_jit_alloc(size_t size); // arm_cpu.cpp
static void *small_in_guest(const char *name, uint64_t thunk) {
    static uint32_t *code;
    if (!code && (code = droid_jit_alloc(sizeof(small_code)))) {
        memcpy(code, small_code, sizeof(small_code));
        droid_log("arm: memcpy / memset up to 256 bytes run as ARM code (no host call)");
    }
    if (!code) return (void *)thunk;
    if (!strcmp(name, "strcmp")) return &code[42];
    if (!strcmp(name, "pthread_getspecific")) return &code[49];
    if (!strcmp(name, "pthread_setspecific")) return &code[57];
    if (!strcmp(name, "pthread_self")) return &code[66];
    if (is_setjmp(name)) return &code[70];
    if (is_longjmp(name)) return &code[84];
    if (!strcmp(name, "memmove")) {
        memcpy(&code[127], &thunk, 8);
        return &code[99];
    }
    int copy = !strcmp(name, "memcpy");
    memcpy(&code[copy ? 18 : 40], &thunk, 8);
    return &code[copy ? 0 : 20];
}

// qsort / bsearch as ARM code (tools/guest/sort.c, built by tools/guest/build.sh): the comparison
// is the game's ARM function, and from the host's qsort each one was a trip into the JIT and back.
// Roblox's sorting threads (5 of them in a 5v5) spent ~60 % of their time in those trips, ~3
// cores (ArmProf, 2026-12-11). In ARM code the comparisons are plain calls. tools.txt "HostQsort":
// the host's again.
#include "guest_sort_code.h"
#define ARM_SORT_GAMES "com.roblox."
static void *sort_in_guest(const char *name, uint64_t thunk) {
    static uint32_t *code;
    if (!code && (code = droid_jit_alloc(sizeof(guest_sort_code)))) {
        memcpy(code, guest_sort_code, sizeof(guest_sort_code));
        droid_log("arm: qsort / bsearch run as ARM code (each comparison without a host call)");
    }
    if (!code) return (void *)thunk;
    return &code[!strcmp(name, "qsort") ? GUEST_QSORT_WORD : GUEST_BSEARCH_WORD];
}

// What one call from ARM code into ours costs (once, at the first frame): ARM code calling an
// empty host function 200 000 times, less the same loop calling an empty ARM function.
// asm/bench.S: bench(n, fn) calls fn n times; nop at word 10
static const uint32_t bench_code[] = {
    0xa9be7bfd, 0xa90153f3, 0xaa0003f3, 0xaa0103f4, 0xd63f0280, 0xf1000673, 0x54ffffc1, 0xa94153f3,
    0xa8c27bfd, 0xd65f03c0, 0xd65f03c0,
};
static uint64_t bench_nop_host(void) { return 0; }
static double bench_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}
void arm_bench_calls(void) {
    static int done;
    if (done++) return;
    uint32_t *c = droid_jit_alloc(sizeof(bench_code));
    if (!c) return;
    memcpy(c, bench_code, sizeof(bench_code));
    uint64_t thunk = arm_thunk("bench_nop", (void *)bench_nop_host);
    typedef uint64_t (*bench_fn)(uint64_t, uint64_t);
    bench_fn b = (bench_fn)arm_callback((uint64_t)c);
    const uint64_t n = 200000;
    b(1000, thunk); // translated first
    b(1000, (uint64_t)&c[10]);
    double t0 = bench_now();
    b(n, thunk);
    double t1 = bench_now();
    b(n, (uint64_t)&c[10]);
    double t2 = bench_now();
    droid_log("arm: a call from ARM code into ours costs %.0f ns (an ARM call %.1f ns)", ((t1 - t0) - (t2 - t1)) / n,
              (t2 - t1) / n);
}

// the APK scanner's question (tools/apk_scan.py, DROID_KNOWN_IMPORTS=<file>): of the names in
// the file, one a line, the ones we have - written to <file>.known. The same lookups as below.
void *vk_bridge_dlsym(const char *name); // vulkan_bridge.c: the vk* names a game asks dlsym for
int arm_imports_known(const char *in_path) {
    FILE *in = fopen(in_path, "r");
    char out_path[512];
    snprintf(out_path, sizeof(out_path), "%s.known", in_path);
    FILE *out = in ? fopen(out_path, "w") : NULL;
    if (!out) {
        if (in) fclose(in);
        return 1;
    }
    char name[256];
    int n = 0, have = 0;
    while (fgets(name, sizeof(name), in)) {
        name[strcspn(name, "\r\n")] = 0;
        if (!*name) continue;
        n++;
        void *p = arm_modules_resolve_dl(name);
        for (size_t i = 0; i < sizeof(arm_table) / sizeof(arm_table[0]) && !p; i++)
            if (strcmp(arm_table[i].name, name) == 0) p = arm_table[i].fn;
        if (!p) p = linux_abi_resolve(name);
        if (!p) p = droid_resolve(name);
        if (!p && !strncmp(name, "vk", 2)) p = vk_bridge_dlsym(name);
        if (p) {
            fprintf(out, "%s\n", name);
            have++;
        }
    }
    fclose(in);
    fclose(out);
    fprintf(stderr, "known imports: %d of %d\n", have, n);
    void java_known_dump(FILE *f); // java_layer.c: the Java methods we answer, to <file>.java
    snprintf(out_path, sizeof(out_path), "%s.java", in_path);
    if ((out = fopen(out_path, "w"))) {
        java_known_dump(out);
        fclose(out);
    }
    return 0;
}

// The wrapped functions (callbacks made callable, Linux layouts): for dlsym too, which found
// the plain ones (Genshin Impact's AAudio from dlsym: its data callback called as PS5 code)
void *arm_table_find(const char *name) {
    for (size_t i = 0; i < sizeof(arm_table) / sizeof(arm_table[0]); i++)
        if (strcmp(arm_table[i].name, name) == 0) return arm_table[i].fn;
    return NULL;
}

void *arm_import(const char *name, int is_data) {
    void *p = arm_modules_resolve_dl(name); // dlopen & co: the APK's libraries
    if (!p) { // a 32-bit wchar_t's wide functions, for WIDE32_GAMES (wide32.c; the console's are 16-bit)
        void *wide32_resolve(const char *name);
        int wide32_on(void);
        p = !strcmp(name, "swprintf") ? (wide32_on() ? (void *)arm_swprintf : NULL) : wide32_resolve(name);
    }
    for (size_t i = 0; i < sizeof(arm_table) / sizeof(arm_table[0]) && !p; i++)
        if (strcmp(arm_table[i].name, name) == 0) p = arm_table[i].fn;
    if (!p) p = linux_abi_resolve(name);
    if (!p) p = droid_resolve(name);
    // data: as the loader says, and the media key names (untyped imports: they came out as functions)
    extern int so_arm_import_missed; // soloader.c
    if (is_data || !strncmp(name, "AMEDIAFORMAT_KEY_", 17)) {
        so_arm_import_missed = p == NULL;
        return p;
    }
    if (p && !is_code(p)) {
        droid_log("import %s: %p is not code on this console", name, p);
        p = NULL;
    }
    so_arm_import_missed = p == NULL;
    if (!p) droid_log("missing import: %s (ARM stub returns 0)", name);
    uint64_t thunk = arm_thunk(name, p);
    // (strcmp too, words 42-48: Among Us then crashed at start, a bad method from Unity - not yet)
    const int host_keys = getenv("DROID_HOST_KEYS") != NULL; // the old way (host calls), to compare
    const int host_strcmp = getenv("DROID_HOST_STRCMP") != NULL;
    if (thunk && (!strcmp(name, "memcpy") || !strcmp(name, "memset") || (!strcmp(name, "strcmp") && !host_strcmp) ||
                  (!host_keys && (!strcmp(name, "pthread_getspecific") || !strcmp(name, "pthread_setspecific") ||
                                  !strcmp(name, "pthread_self"))) ||
                  ((is_setjmp(name) || is_longjmp(name)) && droid_game_in(ARM_JMP_GAMES)) ||
                  (!strcmp(name, "memmove") && droid_game_in(ARM_MEMMOVE_GAMES))))
        return small_in_guest(name, thunk);
    if (thunk && (!strcmp(name, "qsort") || !strcmp(name, "bsearch")) && droid_game_in(ARM_SORT_GAMES) && !droid_tool("HostQsort"))
        return sort_in_guest(name, thunk);
    return (void *)thunk;
}
