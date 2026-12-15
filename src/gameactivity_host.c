// gameactivity_host.c — the Java side of a GameActivity game (Google's Android Game SDK), played
// by us: what the game's Activity and com.google.androidgamesdk.GameActivity do on a phone.
// GameActivity keeps its setup in the game's library: Java calls initializeNativeCode (it makes
// the activity and starts the game's own android_main thread) and then the lifecycle natives
// it registered (onStart, onResume, the surface, focus); the game draws on its thread.
// King's engine (Candy Crush Saga) first makes its own native side: PlatformProxy
// .createNativeInstance(activity), then NativeApplication.create(that, options, version, assets),
// as CandyCrushSagaActivity / EngineActivity.onCreate do before GameActivity.onCreate.
// Games in GAMEACTIVITY_GAMES only (a new engine path).
#include <math.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "FalsoJNI.h"
#include "android_shim.h"
#include "arm_cpu.h"
#include "game_settings.h"
#include "gameactivity_host.h"
#include "dpad_grid.h"
#include "keymap.h"
#include "java_layer.h"
#include "jni_impl.h"
#include "native_activity.h"
#include "rbx_webview.h"
#include "web_check.h"

#define GAMEACTIVITY_GAMES "com.king.candycrushsaga"
#define GA "Java_com_google_androidgamesdk_GameActivity_"

int sceKernelUsleep(uint32_t us);
extern char game_dir[];

static so_module *game;
static void *env;

#define RBX "Java_com_roblox_client_startup_MainGameActivity_"
#include "apk.h"
#include "https.h"
int gameactivity_detect(so_module *mod) {
    if (!so_sym(mod, GA "initializeNativeCode")) return 0;
    return droid_game_in(GAMEACTIVITY_GAMES) || so_sym(mod, RBX "nativeSetAssetPath") != NULL; // (Roblox: by its own native)
}

// Roblox: the APK's assets/ unpacked into a folder (its Activity does: uk.c, getDir("assets")), once
static char rbx_assets[400];
static void (*rbx_init_params)(void *, void *, void *); // MainGameActivity.nativeAppBridgeSetInitParams
static void *rbx_init_cls;
static volatile int rbx_engine_up;
void rbx_engine_created(void) { rbx_engine_up = 1; } // android_shim.c: Roblox's "Create a new NativeEngine" line
typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} rbx_phdr;

static const uint8_t *rbx_memmem(const uint8_t *hay, size_t hlen, const void *ndl, size_t nlen) {
    if (!hay || !ndl || !nlen || nlen > hlen) return NULL;
    const uint8_t *n = (const uint8_t *)ndl;
    const uint8_t *end = hay + hlen - nlen;
    for (const uint8_t *p = hay; p <= end; p++) {
        p = (const uint8_t *)memchr(p, n[0], (size_t)(end - p + 1));
        if (!p) return NULL;
        if (memcmp(p, n, nlen) == 0) return p;
    }
    return NULL;
}

// The Lua app turns on RunService's idle throttle (setThrottleFramerateEnabled): RenderingThrottleDelayInMS
// after the last input, Roblox draws one frame a second. No flag sets that variable (0 ms: throttled from
// the start), so the Home drew at 1 fps until the pad was touched (2026-12-14). A console on mains power
// has no battery to save: the delay at its most. Resolved dynamically in any libroblox.so x86-64 by
// finding the "RenderingThrottleDelayInMS" string in rodata and its writable FInt entry { int delay;
// const char *name; size_t len; } in PT_LOAD writable segments (no hardcoded version offsets).
static void rbx_idle_throttle_off(void) {
    static int probed;
    static volatile int *delay_ptr;
    extern int droid_x86_game;
    if (!droid_x86_game || !game || !game->phdr) return;
    if (!probed) {
        probed = 1;
        static const char tag[] = "RenderingThrottleDelayInMS";
        const size_t tag_len = sizeof(tag) - 1;
        const rbx_phdr *ph = (const rbx_phdr *)game->phdr;
        const uint8_t *str_addr = NULL;
        for (int i = 0; i < game->phnum && !str_addr; i++) {
            if (ph[i].p_type != 1 || !(ph[i].p_flags & 1)) continue; // PT_LOAD PF_X (text + rodata)
            const uint8_t *seg = (const uint8_t *)(uintptr_t)(game->bias + ph[i].p_vaddr);
            str_addr = rbx_memmem(seg, (size_t)ph[i].p_filesz, tag, sizeof(tag));
        }
        if (!str_addr) {
            droid_log("roblox: idle throttle string not found in libroblox.so");
            return;
        }
        for (int i = 0; i < game->phnum && !delay_ptr; i++) {
            if (ph[i].p_type != 1 || !(ph[i].p_flags & 2)) continue; // PT_LOAD PF_W (.data/.data.rel.ro)
            uint8_t *seg = (uint8_t *)(uintptr_t)(game->bias + ph[i].p_vaddr);
            const size_t sz = (size_t)ph[i].p_filesz;
            for (size_t off = 8; off + 16 <= sz; off += 8) {
                const uint8_t *ptr;
                memcpy(&ptr, seg + off, sizeof(ptr));
                if (ptr != str_addr) continue;
                uint64_t slen = 0;
                uint32_t lo = 0, hi = 0;
                memcpy(&slen, seg + off + 8, sizeof(slen));
                memcpy(&lo, seg + off - 8, sizeof(lo));
                memcpy(&hi, seg + off - 4, sizeof(hi));
                if (slen != tag_len || hi != 0 || lo > 60000) continue; // skip .data.rel.ro descriptor
                delay_ptr = (volatile int *)(seg + off - 8);
                break;
            }
        }
        if (!delay_ptr) {
            droid_log("roblox: idle throttle entry not found in writable segments");
            return;
        }
    }
    if (delay_ptr && *delay_ptr != 0x7fffffff) {
        const int was = *delay_ptr;
        *delay_ptr = 0x7fffffff;
        droid_log("roblox: idle throttle off (RenderingThrottleDelayInMS at +%#zx, was %d, now %d)",
                  (size_t)((const uint8_t *)delay_ptr - (const uint8_t *)game->base), was, *delay_ptr);
    }
}
// what the app gives the library as its asset path: getDir("assets")/content (uk.c: path.resolve("content").toRealPath()).
// The library takes its parent as the folder of the whole unpacked assets/ (it looks for <parent>/android)
static char rbx_content[420];
static int rbx_files, rbx_failed;
const char *gameactivity_rbx_assets(void) { return rbx_content; } // java_layer.c: PlatformParams.assetFolderPath
// ---- ETC1 KTX -> BC1 KTX (the sky) -----------------------------------------------------------------------------
static void rbx_etc1_block(const uint8_t *b, uint8_t px[16][3]) {
    static const int mod[8][4] = { { 2, 8, -2, -8 }, { 5, 17, -5, -17 }, { 9, 29, -9, -29 }, { 13, 42, -13, -42 },
                                   { 18, 60, -18, -60 }, { 24, 80, -24, -80 }, { 33, 106, -33, -106 }, { 47, 183, -47, -183 } };
    const int flip = b[3] & 1, diff = (b[3] >> 1) & 1, t1 = (b[3] >> 5) & 7, t2 = (b[3] >> 2) & 7;
    int c1[3], c2[3];
    if (diff) {
        for (int k = 0; k < 3; k++) {
            int base = b[k] >> 3, d = b[k] & 7;
            if (d > 3) d -= 8;
            int other = base + d;
            if (other < 0) other = 0;
            if (other > 31) other = 31;
            c1[k] = (base << 3) | (base >> 2);
            c2[k] = (other << 3) | (other >> 2);
        }
    } else {
        for (int k = 0; k < 3; k++) {
            c1[k] = (b[k] >> 4) * 17;
            c2[k] = (b[k] & 15) * 17;
        }
    }
    const unsigned msb = (unsigned)(b[4] << 8 | b[5]), lsb = (unsigned)(b[6] << 8 | b[7]);
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < 4; y++) {
            const int i = x * 4 + y, idx = (int)((((msb >> i) & 1) << 1) | ((lsb >> i) & 1));
            const int sub = flip ? (y >= 2) : (x >= 2);
            const int *c = sub ? c2 : c1;
            const int m = mod[sub ? t2 : t1][idx];
            for (int k = 0; k < 3; k++) {
                int v = c[k] + m;
                px[y * 4 + x][k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
        }
}
static uint16_t rbx_rgb565(const int c[3]) { return (uint16_t)(((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3)); }
static void rbx_bc1_block(const uint8_t px[16][3], uint8_t *out) {
    int mn[3] = { 255, 255, 255 }, mx[3] = { 0, 0, 0 };
    for (int p = 0; p < 16; p++)
        for (int k = 0; k < 3; k++) {
            if (px[p][k] < mn[k]) mn[k] = px[p][k];
            if (px[p][k] > mx[k]) mx[k] = px[p][k];
        }
    for (int k = 0; k < 3; k++) {
        const int in = (mx[k] - mn[k]) >> 4;
        mn[k] += in;
        mx[k] -= in;
    }
    uint16_t c0 = rbx_rgb565(mx), c1 = rbx_rgb565(mn);
    if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    if (c0 == c1) { if (c0 < 0xFFFF) c0++; else c1--; }
    int pal[4][3];
    const int e0[3] = { ((c0 >> 11) << 3) | (c0 >> 13), (((c0 >> 5) & 63) << 2) | ((c0 >> 9) & 3), ((c0 & 31) << 3) | ((c0 >> 2) & 7) };
    const int e1[3] = { ((c1 >> 11) << 3) | (c1 >> 13), (((c1 >> 5) & 63) << 2) | ((c1 >> 9) & 3), ((c1 & 31) << 3) | ((c1 >> 2) & 7) };
    for (int k = 0; k < 3; k++) {
        pal[0][k] = e0[k];
        pal[1][k] = e1[k];
        pal[2][k] = (2 * e0[k] + e1[k]) / 3;
        pal[3][k] = (e0[k] + 2 * e1[k]) / 3;
    }
    out[0] = (uint8_t)(c0 & 255), out[1] = (uint8_t)(c0 >> 8), out[2] = (uint8_t)(c1 & 255), out[3] = (uint8_t)(c1 >> 8);
    for (int y = 0; y < 4; y++) {
        uint8_t row = 0;
        for (int x = 0; x < 4; x++) {
            int best = 0, bd = 1 << 30;
            for (int q = 0; q < 4; q++) {
                int d = 0;
                for (int k = 0; k < 3; k++) d += (px[y * 4 + x][k] - pal[q][k]) * (px[y * 4 + x][k] - pal[q][k]);
                if (d < bd) bd = d, best = q;
            }
            row |= (uint8_t)(best << (2 * x));
        }
        out[4 + y] = row;
    }
}
static void rbx_ktx_etc1_to_bc1(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n > 80 && n < (64L << 20) ? malloc((size_t)n) : NULL;
    if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(d); return; }
    fclose(f);
    static const uint8_t magic[8] = { 0xAB, 'K', 'T', 'X', ' ', '1', '1', 0xBB };
    uint32_t hdr[16];
    memcpy(hdr, d + 12, sizeof(hdr[0]) * 13);
    // hdr[0] endianness, [1] glType, [2] glTypeSize, [3] glFormat, [4] glInternalFormat, [5] glBaseInternalFormat, [6] w, [7] h,
    // [8] depth, [9] array elements, [10] faces, [11] mip levels, [12] bytes of key/value data
    if (memcmp(d, magic, 8) != 0 || hdr[0] != 0x04030201u || hdr[4] != 0x8D64u || hdr[3] != 0) { free(d); return; }
    long at = 64 + (long)hdr[12];
    const uint32_t faces = hdr[10] ? hdr[10] : 1;
    uint32_t levels = hdr[11] ? hdr[11] : 1;
    long blocks_done = 0;
    for (uint32_t m = 0; m < levels; m++) {
        if (at + 4 > n) break;
        uint32_t size;
        memcpy(&size, d + at, 4);
        at += 4;
        for (uint32_t fc = 0; fc < faces; fc++) {
            if (at + (long)size > n) { levels = 0; break; }
            for (uint32_t o = 0; o + 8 <= size; o += 8) {
                uint8_t px[16][3];
                rbx_etc1_block(d + at + o, px);
                rbx_bc1_block((const uint8_t(*)[3])px, d + at + o);
                blocks_done++;
            }
            at += (long)((size + 3) & ~3u);
        }
    }
    const uint32_t bc1 = 0x83F0u;
    memcpy(d + 28, &bc1, 4); // glInternalFormat
    f = fopen(path, "wb");
    if (f) {
        fwrite(d, 1, (size_t)n, f);
        fclose(f);
        static int told;
        if (told++ < 3) droid_log("roblox: %s: ETC1 -> BC1 (%ld blocks): the console's GPU has no ETC1", strrchr(path, '/') ? strrchr(path, '/') + 1 : path, blocks_done);
    }
    free(d);
}
static void rbx_unpack_one(const char *name, void *ctx) {
    (void)ctx;
    const size_t n = strlen(name);
    if (n < 8 || name[n - 1] == '/') return; // (a folder's own entry)
    char dest[900];
    snprintf(dest, sizeof(dest), "%s/%s", rbx_assets, name + 7); // after "assets/"
    for (char *p = dest + strlen(rbx_assets) + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(dest, 0777); *p = '/'; }
    if (apk_extract_stream(name, dest) == 0) {
        rbx_files++;
        const size_t dl = strlen(dest);
        extern int droid_tool(const char *name); // game_settings.c
        if (dl > 4 && (!strcmp(dest + dl - 4, ".tex") || !strcmp(dest + dl - 4, ".ktx")) && strstr(dest, "/android/textures/") &&
            !droid_tool("NoSkyBc1"))
            rbx_ktx_etc1_to_bc1(dest);
    } else {
        rbx_failed++;
    }
}

// an exported native (Java_...), callable from here
static void *exported(const char *name) {
    void *p = so_sym(game, name);
    if (!p) droid_log("gameactivity: %s not exported", name);
    return p && game->arm64 ? arm_callback((uint64_t)p) : p;
}
// a native the library registered (RegisterNatives), by its method name
static void *registered(const char *name) {
    void *p = jni_find_native(name);
    if (!p) droid_log("gameactivity: native %s was not registered", name);
    return p;
}

// The game told it goes away, as Android does before an app ends (Close Game in the quick menu):
// focus lost, paused, stopped. Roblox writes its own caches then - its compiled Vulkan pipelines
// (shadercachevk.bin: a temp file renamed) among them - which a console title killed outright never
// did. Then 2 s for its threads to write, and the caller ends the app.
static void *ga_activity;
static int64_t ga_handle;
extern int droid_x86_game;
void droid_log_flush(void);
void droid_game_going_away(void) {
    void vulkan_pipeline_cache_flush(void) __attribute__((weak));
    if (vulkan_pipeline_cache_flush) vulkan_pipeline_cache_flush();
    if (!ga_handle || !game) return;
    typedef void (*h_fn)(void *, void *, int64_t);
    typedef void (*h_bool_fn)(void *, void *, int64_t, int32_t);
    h_bool_fn on_focus = (h_bool_fn)jni_find_native("onWindowFocusChangedNative");
    h_fn on_pause = (h_fn)jni_find_native("onPauseNative"), on_stop = (h_fn)jni_find_native("onStopNative");
    void *e = game->arm64 || droid_x86_game ? arm_jni_env() : env; // (this thread's own JNI env)
    if (on_focus) on_focus(e, ga_activity, ga_handle, 0);
    if (on_pause) on_pause(e, ga_activity, ga_handle);
    if (on_stop) on_stop(e, ga_activity, ga_handle);
    droid_log("gameactivity: the game told it goes away (focus lost%s%s): 2 s for it to save", on_pause ? ", paused" : "",
              on_stop ? ", stopped" : "");
    droid_log_flush();
    usleep(250000);
    { void droid_ramdb_flush(void); droid_ramdb_flush(); }
    droid_log_flush();
    usleep(1500000);
    { void droid_ramdb_flush(void); droid_ramdb_flush(); }
    droid_log_flush();
}

// the ARM address behind a registered native (our trampoline: mov r10, <guest>; mov r11, ...)
static uint64_t guest_of(void *tramp) {
    const uint8_t *p = tramp;
    if (p && p[0] == 0x49 && p[1] == 0xBA) {
        uint64_t g;
        memcpy(&g, p + 2, 8);
        return g;
    }
    return (uint64_t)(uintptr_t)tramp;
}

// ---- touches: the touchpad / the PC's mouse as the touchscreen (as unity_host.c) ----------------
#define SLOTS (4 + KEYMAP_FINGERS) // 0-3 the touchpad / the cursor, then the keymap's (keymap.c)
#define SCREEN_W ((float)droid_game_w) // the game's screen: 1920x1080, a phone's 1080x1920 in the phone view
#define SCREEN_H ((float)droid_game_h)
static struct { int down; float x, y; } slot[SLOTS];
static int64_t touch_down_ms;
static uint64_t touch_fn; // onTouchEventNative's ARM address
// Roblox: NativeInputInterface / NativeGLInterface natives (guest addresses; 0 until rbx_boot found them)
static uint64_t rbx_in_touch_fn, rbx_in_mmove_fn, rbx_in_mbtn_fn;
static uint64_t rbx_set_bg_fn, rbx_send_event_fn, rbx_on_focus_fn;
static int rbx_diag_post_leave_btns, rbx_diag_post_leave_touches;
static void rbx_input_diag(const char *tag);
static void *rbx_in_cls, *rbx_gl_cls;
static float rbx_mx = -1, rbx_my = -1;
static void rbx_call(uint64_t fn, const uint64_t *x, int nx, const float *f, int nf) {
    int ok = 0;
    arm_call_full(fn, x, nx, f, nf, NULL, 0, &ok);
}
static uint64_t rbx_call_ret(uint64_t fn, const uint64_t *x, int nx) {
    int ok = 0;
    return arm_call_full(fn, x, nx, NULL, 0, NULL, 0, &ok);
}
// nativePassInput(int pointerId, float x, float y, int state (0 began, 1 moved, 2 ended), int viewW, int viewH):
// uk/f.onTouch's call, with the screen's density 1 (x, y, w, h all in pixels)
static void rbx_pass_touch(int id, float x, float y, int state) {
    if (!rbx_in_touch_fn) return;
    const uint64_t xr[6] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, (uint64_t)id, (uint64_t)state,
                             (uint64_t)(int)((float)droid_game_w), (uint64_t)(int)((float)droid_game_h) };
    const float fr[2] = { x, y };
    rbx_call(rbx_in_touch_fn, xr, 6, fr, 2);
    static int told;
    if (told++ < 12) droid_log("roblox: nativePassInput(%d, %.0f, %.0f, state %d)", id, x, y, state);
    if (rbx_diag_post_leave_touches > 0) {
        rbx_diag_post_leave_touches--;
        droid_log("roblox: post-leave nativePassInput(%d, %.0f, %.0f, state %d)", id, x, y, state);
        if (state == 0) rbx_input_diag("post-leave-touch");
    }
}
// nativePassMouseMove(float x, float y, float dx, float dy): the cursor as a mouse (it keeps Roblox drawing frames)
static void rbx_mouse_move(float x, float y, float dx, float dy) {
    if (!rbx_in_mmove_fn) return;
    const uint64_t xr[2] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls };
    const float fr[4] = { x, y, dx, dy };
    rbx_call(rbx_in_mmove_fn, xr, 2, fr, 4);
    static int told;
    if (told++ < 6) droid_log("roblox: nativePassMouseMove(%.0f, %.0f, %.0f, %.0f)", x, y, dx, dy);
}
static int rbx_gp_mode; // 1: the pad is a gamepad for Roblox, 0: the cursor / touchpad as touchscreen
static void rbx_gp_tick(void);
static int64_t now_ms_i(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void touch(int s, int down, float x, float y) {
    const int was = slot[s].down;
    if (!was && !down) return;
    if (was && down && slot[s].x == x && slot[s].y == y) return;
    const int64_t t = now_ms_i();
    int others = 0;
    for (int i = 0; i < SLOTS; i++) others += i != s && slot[i].down;
    if (!was && !others) touch_down_ms = t;
    slot[s].x = x;
    slot[s].y = y;
    slot[s].down = 1; // an UP event still lists the finger
    int ids[SLOTS], index = 0, n = 0;
    float xs[SLOTS], ys[SLOTS];
    for (int i = 0; i < SLOTS; i++) {
        if (!slot[i].down) continue;
        if (i == s) index = n;
        ids[n] = i;
        xs[n] = slot[i].x;
        ys[n] = slot[i].y;
        n++;
    }
    int action;
    if (!was) action = others ? 5 | (index << 8) : 0;       // POINTER_DOWN / DOWN
    else if (!down) action = others ? 6 | (index << 8) : 1; // POINTER_UP / UP
    else action = 2;                                         // MOVE
    slot[s].down = down;
    if (!touch_fn) return;
    jobject ev = java_motion_event(action, 0x1002, 1, n, ids, xs, ys, NULL, t * 1000000, touch_down_ms * 1000000);
    // onTouchEventNative(env, this, handle, event, pointerCount, historySize, deviceId, source | action,
    // eventTime, downTime, flags, metaState, actionButton, buttonState, classification, edgeFlags | xPrecision, yPrecision)
    const uint64_t x8[8] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)ga_activity, (uint64_t)ga_handle,
                             (uint64_t)(uintptr_t)ev, (uint64_t)n, 0, 1, 0x1002 };
    const uint64_t stk[9] = { (uint64_t)action, (uint64_t)t, (uint64_t)touch_down_ms, 0, 0, 0, 0, 0, 0 };
    const float prec[2] = { 1.0f, 1.0f };
    int ok = 0;
    arm_call_full(touch_fn, x8, 8, prec, 2, stk, 9, &ok);
    rbx_pass_touch(s, x, y, !was ? 0 : (!down ? 2 : 1));
    static int told;
    if (told++ < 6) droid_log("gameactivity: touch %d at %.0f,%.0f (action %#x, %d finger(s))", s, x, y, action, n);
}
// ---- the cursor (as unity_host.c's): a stick glides it, R2 touches there (held: drags); drawn
// by gles_bridge.c from these while it's in use. The touchpad's fingers: slots 0-2, the cursor 3
// the cursor's touch: finger 0, as a phone's first finger (on slot 3 the game saw a pointer id 3
// with no 0-2: the console closed at its Play button; the PC's mouse, finger 0, played)
#define CURSOR_SLOT 0
extern float droid_cursor_x, droid_cursor_y; // unity_host.c
extern volatile int droid_cursor_shown;
static float cursor_sx, cursor_sy;
static int cursor_pressing;
static int64_t cursor_last_ms, cursor_used_ms;
// ---- the D-pad: the cursor one tile that way (a candy), gliding onto its centre; with a finger
// down (Cross held), a swipe of one tile (a swap). The tiles are found in the picture
// (dpad_grid.c); none found: a step of DPAD_STEP. Held: again every DPAD_REPEAT.
#define DPAD_STEP 80.0f
#define DPAD_GLIDE_MS 90
#define DPAD_REPEAT_MS 170
static int dpad_dir_x, dpad_dir_y;     // the direction held
static int64_t dpad_next_ms;           // its next step (held)
static int dpad_pending;               // a step waiting for the board's answer
static int64_t dpad_asked_ms;
static float glide_from_x, glide_from_y, glide_to_x, glide_to_y;
static int64_t glide_start_ms = -1;
// the board finder's answer in the game's points (it reads the TV's picture: in the phone view the
// game is smaller there, and in the middle)
static int grid_get(dpad_grid *g) {
    if (!dpad_grid_get(g)) return 0;
    if (phone_view()) {
        const float k = (float)droid_game_h / 1080; // TV pixels -> the game's
        view_from_tv(g->cx, g->cy, &g->cx, &g->cy);
        view_from_tv(g->x0, g->y0, &g->x0, &g->y0);
        view_from_tv(g->x1, g->y1, &g->x1, &g->y1);
        g->pitch_x *= k, g->pitch_y *= k;
    }
    return 1;
}
static void grid_request(float gx, float gy) { // around a point of the game's
    float tx, ty;
    view_to_tv(gx, gy, &tx, &ty);
    dpad_grid_request(tx, ty);
}
static void dpad_step(int dx, int dy) {
    dpad_grid g;
    float step_x = DPAD_STEP, step_y = DPAD_STEP, x = droid_cursor_x, y = droid_cursor_y;
    if (grid_get(&g) && g.ok) { // from the nearest tile's centre, one tile over
        step_x = g.pitch_x, step_y = g.pitch_y;
        x = g.cx + roundf((x - g.cx) / g.pitch_x) * g.pitch_x;
        y = g.cy + roundf((y - g.cy) / g.pitch_y) * g.pitch_y;
    }
    glide_from_x = droid_cursor_x, glide_from_y = droid_cursor_y;
    glide_to_x = x + dx * step_x, glide_to_y = y + dy * step_y;
    if (glide_to_x < 0) glide_to_x = 0;
    if (glide_to_y < 0) glide_to_y = 0;
    if (glide_to_x > SCREEN_W - 1) glide_to_x = SCREEN_W - 1;
    if (glide_to_y > SCREEN_H - 1) glide_to_y = SCREEN_H - 1;
    glide_start_ms = now_ms_i();
    static int told;
    if (told++ < 20) droid_log("dpad: the cursor %.0f,%.0f -> %.0f,%.0f (a step %.0f x %.0f)", glide_from_x, glide_from_y,
                               glide_to_x, glide_to_y, step_x, step_y);
}
static void dpad_press(int dx, int dy) {
    dpad_dir_x = dx, dpad_dir_y = dy;
    dpad_next_ms = now_ms_i() + 350;
    dpad_grid g;
    const int fresh = grid_get(&g) && g.ok && now_ms_i() / 1000.0 - g.at < 1.5 && droid_cursor_x > g.x0 + 60 &&
                      droid_cursor_x < g.x1 - 60 && droid_cursor_y > g.y0 + 60 && droid_cursor_y < g.y1 - 60;
    if (fresh) {
        dpad_step(dx, dy);
    } else { // the board first: at the next frame (or a plain step if none comes)
        grid_request(droid_cursor_x, droid_cursor_y);
        dpad_pending = 1;
        dpad_asked_ms = now_ms_i();
    }
    cursor_used_ms = now_ms_i();
}
static void dpad_tick(int64_t t) {
    if (dpad_pending) {
        dpad_grid g;
        if ((grid_get(&g) && g.at * 1000 >= dpad_asked_ms - 1) || t - dpad_asked_ms > 120) {
            dpad_pending = 0;
            dpad_step(dpad_dir_x, dpad_dir_y);
        }
    }
    if ((dpad_dir_x || dpad_dir_y) && !dpad_pending && t >= dpad_next_ms) { // held: again
        dpad_next_ms = t + DPAD_REPEAT_MS;
        grid_request(droid_cursor_x + dpad_dir_x * 100, droid_cursor_y + dpad_dir_y * 100);
        dpad_step(dpad_dir_x, dpad_dir_y);
    }
    if (glide_start_ms >= 0) {
        float k = (float)(t - glide_start_ms) / DPAD_GLIDE_MS;
        if (k >= 1) k = 1, glide_start_ms = -1;
        k = k * k * (3 - 2 * k);
        droid_cursor_x = glide_from_x + (glide_to_x - glide_from_x) * k;
        droid_cursor_y = glide_from_y + (glide_to_y - glide_from_y) * k;
        cursor_used_ms = t;
        if (cursor_pressing) touch(CURSOR_SLOT, 1, droid_cursor_x, droid_cursor_y); // a swipe
    }
}

static void ga_km_finger(int id, int down, float x, float y);
static void rbx_remote_tick(void); // (below: RemoteInput)
static void cursor_tick(void) {
    if (rbx_in_touch_fn) rbx_remote_tick();
    if (rbx_in_touch_fn) rbx_gp_tick();
    if (!settings.cursor || rbx_gp_mode) {
        droid_cursor_shown = 0;
        return;
    }
    const int64_t t = now_ms_i();
    double dt = cursor_last_ms ? (t - cursor_last_ms) / 1000.0 : 0;
    if (dt > 0.05) dt = 0.05;
    cursor_last_ms = t;
    double m = sqrt(cursor_sx * cursor_sx + cursor_sy * cursor_sy);
    if (m > 1) m = 1;
    if (m > 0.14) {
        const double speed = 1700.0 * pow((m - 0.14) / 0.86, 2.2) * dt; // px/s at full tilt, a curve
        droid_cursor_x += (float)(cursor_sx / m * speed);
        droid_cursor_y += (float)(cursor_sy / m * speed);
        if (droid_cursor_x < 0) droid_cursor_x = 0;
        if (droid_cursor_y < 0) droid_cursor_y = 0;
        if (droid_cursor_x > SCREEN_W - 1) droid_cursor_x = SCREEN_W - 1;
        if (droid_cursor_y > SCREEN_H - 1) droid_cursor_y = SCREEN_H - 1;
        cursor_used_ms = t;
        if (cursor_pressing) touch(CURSOR_SLOT, 1, droid_cursor_x, droid_cursor_y);
    }
    dpad_tick(t);
    keymap_tick(ga_km_finger);
    if (cursor_pressing) cursor_used_ms = t;
    if (rbx_in_mmove_fn) {
        if (cursor_pressing || rbx_mx < 0) {
            rbx_mx = droid_cursor_x, rbx_my = droid_cursor_y;
        } else if (droid_cursor_x != rbx_mx || droid_cursor_y != rbx_my) {
            rbx_mouse_move(droid_cursor_x, droid_cursor_y, droid_cursor_x - rbx_mx, droid_cursor_y - rbx_my);
            rbx_mx = droid_cursor_x, rbx_my = droid_cursor_y;
        }
    }
    droid_cursor_shown = cursor_used_ms && t - cursor_used_ms < 3000;
}
static int ga_r2, ga_click, ga_cross; // what holds the cursor's finger: R2, the touchpad's click, Cross
static void ga_cursor_hold(void) {
    const int down = ga_r2 || ga_click || ga_cross;
    if (settings.cursor && down != cursor_pressing) {
        cursor_pressing = down;
        cursor_used_ms = now_ms_i();
        touch(CURSOR_SLOT, down, droid_cursor_x, droid_cursor_y);
    }
}
static void ga_km_finger(int id, int down, float x, float y) { touch(4 + id, down, x, y); } // the keymap's

// ---- Roblox's gamepad (see patch58): the same natives the app's Java calls for a real pad
extern void droid_notice(const char *text); // app_main.c: a message on the console's screen
#define RBX_GP_DEV 5
#define RBX_GP_TYPE 2 // uk/f.x(name): "DualSense" / "PS5" -> 2
static uint64_t rbx_gp_fn[6]; // 0 connect, 1 key supported, 2 motion supported, 3 button, 4 axis, 5 disconnect
static int rbx_gp_up, rbx_gp_bad;
static unsigned char rbx_gp_down[128];
static float rbx_gp_last[8][3];
static droid_input_event rbx_last_motion; // the last stick / trigger state seen in cursor mode
static float rbx_stick_m;                 // the biggest stick tilt of it (0..1)
static int64_t rbx_stick_since;           // since when a stick is at full tilt (0: not)
static int rbx_l2_prev;
static void rbx_x86_capture_lua_dm(void);
static int rbx_l2_prev;
// ---- Roblox DualSense haptics (fork-only): HapticProtocol MessageBus + nativeUpdateMobileHapticsState
// Roblox Android routes BOTH HapticService:SetMotor(Gamepad1, Large/Small, intensity) (via
// HapticProtocol.UpdateSingletonVibration) and HapticEffect waveforms (via HapticProtocol.SetMotorState)
// through MobileHaptics (libroblox.so). Subscribing to HapticProtocol via MessageBus and calling
// nativeUpdateMobileHapticsState(true, motorsJson) makes IsVibrationSupported/IsMotorSupported return
// true and streams vibration straight to the PS5 DualSense motors. (tools.txt "NoRbxHaptics": off.)
extern void droid_pad_rumble_motors(float large, float small, int ms); // app_main.c
extern jobject java_new_object(const char *cls);                       // java_layer.c
extern jobject java_new_string(const char *s);                         // java_layer.c

#define RBX_HAPTIC_MOTORS_JSON "{\"large\":{\"x\":-1.0,\"y\":0.0,\"z\":0.0},\"small\":{\"x\":1.0,\"y\":0.0,\"z\":0.0}}"
#define RBX_HAPTIC_MAX_SAMPLES 256

typedef struct {
    float samples[RBX_HAPTIC_MAX_SAMPLES];
    int count;
    double ms_per_sample;
    int64_t start_ms;
} rbx_haptic_wave;

static uint64_t rbx_hap_sub_fn, rbx_hap_pub_fn, rbx_hap_upd_fn;
static void *rbx_hap_bus_cls, *rbx_hap_gl_cls;
static jobject rbx_hap_jproto, rbx_hap_jsup, rbx_hap_jmot, rbx_hap_jempty;
static jobject rbx_hap_jsup_resp, rbx_hap_jmot_resp;
static int rbx_hap_inited, rbx_hap_bad;
static volatile int rbx_hap_reply_support, rbx_hap_reply_motors, rbx_hap_need_push;
static pthread_mutex_t rbx_hap_lock = PTHREAD_MUTEX_INITIALIZER;
static float rbx_hap_singleton;
static rbx_haptic_wave rbx_hap_wave[2]; // 0 = large (left), 1 = small (right)
static float rbx_hap_last_l = -1.0f, rbx_hap_last_s = -1.0f;
static int64_t rbx_hap_last_push_ms;

static float rbx_hap_clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

static int rbx_hap_parse_num_after(const char *s, const char *key, float *out) {
    const char *p = strstr(s, key);
    if (!p) return 0;
    p = strchr(p + strlen(key), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    float v = strtof(p, &end);
    if (end == p) return 0;
    *out = v;
    return 1;
}

static int rbx_hap_parse_motor_obj(const char *obj, const char *limit, rbx_haptic_wave *w, int64_t now) {
    // Parse {"millisecondsPerSample": N, "intensities": [f0, f1, ...]} bounded by limit (or NUL)
    float mps = 10.0f;
    const char *p_mps = strstr(obj, "\"millisecondsPerSample\"");
    if (p_mps && (!limit || p_mps < limit)) {
        const char *c = strchr(p_mps + 23, ':');
        if (c && (!limit || c < limit)) {
            char *end = NULL;
            float v = strtof(c + 1, &end);
            if (end != c + 1 && v >= 1.0f && v <= 1000.0f) mps = v;
        }
    }
    const char *p_int = strstr(obj, "\"intensities\"");
    if (!p_int || (limit && p_int >= limit)) return 0;
    const char *p = strchr(p_int + 13, '[');
    if (!p || (limit && p >= limit)) return 0;
    p++;
    int n = 0;
    while (*p && (!limit || p < limit) && *p != ']' && n < RBX_HAPTIC_MAX_SAMPLES) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n') p++;
        if (!*p || *p == ']' || (limit && p >= limit)) break;
        char *end = NULL;
        float v = strtof(p, &end);
        if (end == p) break;
        w->samples[n++] = rbx_hap_clamp01(v);
        p = end;
    }
    w->count = n;
    w->ms_per_sample = (double)mps;
    w->start_ms = now;
    return 1;
}

static float rbx_hap_wave_eval(rbx_haptic_wave *w, int64_t now) {
    if (w->count <= 0 || w->ms_per_sample <= 0.0) return 0.0f;
    double elapsed = (double)(now - w->start_ms);
    if (elapsed < 0.0) elapsed = 0.0;
    int idx = (int)(elapsed / w->ms_per_sample);
    if (idx >= w->count) {
        w->count = 0;
        return 0.0f;
    }
    return w->samples[idx];
}

static void rbx_hap_apply_locked(int64_t now, int force) {
    float wl = rbx_hap_wave_eval(&rbx_hap_wave[0], now);
    float ws = rbx_hap_wave_eval(&rbx_hap_wave[1], now);
    float l = rbx_hap_singleton > wl ? rbx_hap_singleton : wl;
    float s = rbx_hap_singleton > ws ? rbx_hap_singleton : ws;
    int changed = force || fabsf(l - rbx_hap_last_l) > 0.004f || fabsf(s - rbx_hap_last_s) > 0.004f;
    int refresh = (l > 0.0f || s > 0.0f) && (now - rbx_hap_last_push_ms >= 5000);
    if (!changed && !refresh) return;
    rbx_hap_last_l = l;
    rbx_hap_last_s = s;
    rbx_hap_last_push_ms = now;
    droid_pad_rumble_motors(l, s, 0);
}

static void rbx_haptics_push_state(void) {
    if (!rbx_hap_upd_fn || !env || !rbx_hap_gl_cls || !rbx_hap_jmot_resp) return;
    const uint64_t xr[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_hap_gl_cls, 1,
                             (uint64_t)(uintptr_t)rbx_hap_jmot_resp };
    rbx_call(rbx_hap_upd_fn, xr, 4, NULL, 0);
}

static void rbx_haptics_init(void) {
    if (rbx_hap_inited || rbx_hap_bad || !game || !env) return;
    extern int droid_tool(const char *name);
    if (droid_tool("NoRbxHaptics")) {
        rbx_hap_bad = 1;
        return;
    }
    rbx_hap_sub_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_messagebus_MessageBus_doSubscribeProtocolMethodRequestRaw");
    rbx_hap_pub_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_messagebus_MessageBus_publishProtocolMethodResponseRaw");
    rbx_hap_upd_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_engine_jni_NativeGLInterface_nativeUpdateMobileHapticsState");
    if (!rbx_hap_sub_fn || !rbx_hap_upd_fn) {
        droid_log("roblox: DualSense haptics skipped (missing MessageBus/Haptics symbols)");
        rbx_hap_bad = 1;
        return;
    }
    rbx_hap_bus_cls = strdup("com/roblox/universalapp/messagebus/MessageBus");
    rbx_hap_gl_cls = strdup("com/roblox/engine/jni/NativeGLInterface");
    rbx_hap_jproto = java_new_string("HapticProtocol");
    rbx_hap_jsup = java_new_string("SupportsHaptics");
    rbx_hap_jmot = java_new_string("GetMotors");
    rbx_hap_jempty = java_new_string("{}");
    rbx_hap_jsup_resp = java_new_string("{\"supportsHaptics\":true}");
    rbx_hap_jmot_resp = java_new_string(RBX_HAPTIC_MOTORS_JSON);

    static const struct { const char *method; const char *cb_cls; int sticky; } subs[4] = {
        { "SupportsHaptics", "com/roblox/ps5/HapticSupportCb", 1 },
        { "GetMotors", "com/roblox/ps5/HapticMotorsCb", 1 },
        { "UpdateSingletonVibration", "com/roblox/ps5/HapticSingletonCb", 0 },
        { "SetMotorState", "com/roblox/ps5/HapticStateCb", 0 },
    };
    for (int i = 0; i < 4; i++) {
        jobject jmeth = java_new_string(subs[i].method);
        jobject cb = java_new_object(subs[i].cb_cls);
        const uint64_t xr[6] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_hap_bus_cls,
                                 (uint64_t)(uintptr_t)rbx_hap_jproto, (uint64_t)(uintptr_t)jmeth,
                                 (uint64_t)(uintptr_t)cb, (uint64_t)subs[i].sticky };
        rbx_call(rbx_hap_sub_fn, xr, 6, NULL, 0);
    }
    rbx_haptics_push_state();
    rbx_hap_inited = 1;
    droid_log("roblox: DualSense haptics ready (HapticProtocol + nativeUpdateMobileHapticsState)");
}

void rbx_haptics_on_game(void) {
    if (rbx_hap_inited) rbx_hap_need_push = 1;
}

static void rbx_haptics_stop(void) {
    pthread_mutex_lock(&rbx_hap_lock);
    rbx_hap_singleton = 0.0f;
    rbx_hap_wave[0].count = 0;
    rbx_hap_wave[1].count = 0;
    rbx_hap_apply_locked(now_ms_i(), 1);
    pthread_mutex_unlock(&rbx_hap_lock);
}

void rbx_haptic_on_message(int kind, const char *json) {
    if (!json) json = "";
    if (kind == 0) {
        rbx_hap_reply_support = 1;
        return;
    }
    if (kind == 1) {
        rbx_hap_reply_motors = 1;
        return;
    }
    const int64_t now = now_ms_i();
    if (kind == 2) { // UpdateSingletonVibration: {"intensity": 0..1}
        float v = 0.0f;
        if (!rbx_hap_parse_num_after(json, "\"intensity\"", &v)) v = 0.0f;
        v = rbx_hap_clamp01(v);
        static int told;
        if (v > 0.0f && told++ < 8) droid_log("roblox: haptic singleton intensity=%.2f (DualSense)", v);
        pthread_mutex_lock(&rbx_hap_lock);
        rbx_hap_singleton = v;
        rbx_hap_apply_locked(now, 0);
        pthread_mutex_unlock(&rbx_hap_lock);
        return;
    }
    if (kind == 3) { // SetMotorState: {"large":{...}, "small":{...}}
        const char *p_large = strstr(json, "\"large\"");
        const char *p_small = strstr(json, "\"small\"");
        int got = 0;
        pthread_mutex_lock(&rbx_hap_lock);
        if (p_large) {
            const char *lim = (p_small && p_small > p_large) ? p_small : NULL;
            got += rbx_hap_parse_motor_obj(p_large, lim, &rbx_hap_wave[0], now);
        }
        if (p_small) {
            const char *lim = (p_large && p_large > p_small) ? p_large : NULL;
            got += rbx_hap_parse_motor_obj(p_small, lim, &rbx_hap_wave[1], now);
        }
        if (!got) { // fallback if Roblox emits "defaultMotor" or another key
            rbx_haptic_wave tmp;
            memset(&tmp, 0, sizeof(tmp));
            if (rbx_hap_parse_motor_obj(json, NULL, &tmp, now)) {
                rbx_hap_wave[0] = tmp;
                rbx_hap_wave[1] = tmp;
                got = 1;
            }
        }
        if (got) {
            static int told;
            if (told++ < 8)
                droid_log("roblox: haptic waveform (large %d, small %d samples, %.1f ms/sample)",
                          rbx_hap_wave[0].count, rbx_hap_wave[1].count,
                          rbx_hap_wave[0].count ? rbx_hap_wave[0].ms_per_sample : rbx_hap_wave[1].ms_per_sample);
            rbx_hap_apply_locked(now, 0);
        }
        pthread_mutex_unlock(&rbx_hap_lock);
    }
}

static void rbx_haptics_tick(void) {
    if (!rbx_hap_inited) return;
    if (rbx_hap_reply_support && rbx_hap_pub_fn) {
        rbx_hap_reply_support = 0;
        const uint64_t xr[7] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_hap_bus_cls,
                                 (uint64_t)(uintptr_t)rbx_hap_jproto, (uint64_t)(uintptr_t)rbx_hap_jsup,
                                 (uint64_t)(uintptr_t)rbx_hap_jsup_resp, 0, (uint64_t)(uintptr_t)rbx_hap_jempty };
        rbx_call(rbx_hap_pub_fn, xr, 7, NULL, 0);
    }
    if (rbx_hap_reply_motors && rbx_hap_pub_fn) {
        rbx_hap_reply_motors = 0;
        const uint64_t xr[7] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_hap_bus_cls,
                                 (uint64_t)(uintptr_t)rbx_hap_jproto, (uint64_t)(uintptr_t)rbx_hap_jmot,
                                 (uint64_t)(uintptr_t)rbx_hap_jmot_resp, 0, (uint64_t)(uintptr_t)rbx_hap_jempty };
        rbx_call(rbx_hap_pub_fn, xr, 7, NULL, 0);
    }
    if (rbx_hap_need_push) {
        rbx_hap_need_push = 0;
        rbx_haptics_push_state();
    }
    const int64_t now = now_ms_i();
    pthread_mutex_lock(&rbx_hap_lock);
    if (rbx_hap_wave[0].count > 0 || rbx_hap_wave[1].count > 0 || rbx_hap_singleton > 0.0f ||
        rbx_hap_last_l > 0.0f || rbx_hap_last_s > 0.0f) {
        rbx_hap_apply_locked(now, 0);
    }
    pthread_mutex_unlock(&rbx_hap_lock);
}

// ---- WebViewProtocol + AccountProtocol + openNativeOverlay PS5 visible browser bridge ------------
static uint64_t rbx_wv_init_fn, rbx_wv_sig_fn, rbx_wv_mid_fn, rbx_wv_sub_raw_fn, rbx_wv_req_h_fn, rbx_wv_pub_raw_fn;
static void *rbx_wv_bus_cls, *rbx_wv_cls;
static jobject rbx_wv_jproto, rbx_wv_javail, rbx_wv_jclose_ev, rbx_wv_jclose_mid, rbx_wv_jempty;
static jobject rbx_wv_jparsed, rbx_wv_jinitialized, rbx_wv_jdisplayed, rbx_wv_jabandoned;
static int rbx_wv_inited, rbx_wv_bad;
static volatile int rbx_wv_pending_open, rbx_wv_pending_action, rbx_wv_active;
static pthread_mutex_t rbx_wv_lock = PTHREAD_MUTEX_INITIALIZER;
static rbx_wv_challenge_info rbx_wv_cur;
static int64_t rbx_wv_last_launch_ms;
static int rbx_wv_challenge_seq = 0;

static void rbx_webview_reset_ui(void) {
    droid_web_redirect_clear();
    pthread_mutex_lock(&rbx_wv_lock);
    rbx_wv_active = 0;
    rbx_wv_pending_open = 0;
    rbx_wv_challenge_seq = 0;
    pthread_mutex_unlock(&rbx_wv_lock);
}

static void *rbx_wv_browser_thread(void *arg) {
    char *url = (char *)arg;
#ifndef DROID_PC
    int sceSystemServiceLaunchWebBrowser(const char *uri, void *param);
    extern int droid_import_missing(const char *name); // app_main.c
    if (!droid_import_missing("sceSystemServiceLaunchWebBrowser")) {
        const int rc = sceSystemServiceLaunchWebBrowser(url, NULL);
        droid_log("roblox: WebView -> launched PS5 browser -> %#x", (unsigned)rc);
    } else {
        droid_log("roblox: WebView -> sceSystemServiceLaunchWebBrowser missing");
        droid_show("El navegador PS5 no esta disponible; usa el QR en tu celular.");
    }
#endif
    free(url);
    return NULL;
}

static void rbx_wv_launch_browser_url(const char *url, int force) {
    if (!rbx_wv_is_allowed_url(url)) {
        droid_log("roblox: WebView -> blocked disallowed URL (%.96s)", url ? url : "");
        return;
    }
    const int64_t now = now_ms_i();
    if (!force && rbx_wv_last_launch_ms && now - rbx_wv_last_launch_ms < 2000) return;
    rbx_wv_last_launch_ms = now;
    char *copy = strdup(url);
    if (!copy) return;
    pthread_t th;
    if (pthread_create(&th, NULL, rbx_wv_browser_thread, copy) == 0) pthread_detach(th);
    else free(copy);
}

static void rbx_webview_init(void) {
    if (rbx_wv_inited || rbx_wv_bad || !game || !env) return;
    extern int droid_tool(const char *name);
    if (droid_tool("NoRbxWebView")) {
        rbx_wv_bad = 1;
        return;
    }
    rbx_wv_init_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_protocols_webview_WebViewProtocol_initializeAndroidWebViewProtocol");
    rbx_wv_sig_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_protocols_webview_WebViewProtocol_signalJavascriptCallback");
    rbx_wv_mid_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_messagebus_MessageBus_getMessageId");
    rbx_wv_sub_raw_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_messagebus_MessageBus_doSubscribeRaw");
    rbx_wv_req_h_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_messagebus_MessageBus_setRequestHandlerRaw");
    rbx_wv_pub_raw_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_messagebus_MessageBus_publishRaw");
    if (!rbx_wv_mid_fn || !rbx_wv_sub_raw_fn || !rbx_wv_req_h_fn) {
        droid_log("roblox: WebViewProtocol skipped (missing MessageBus symbols)");
        rbx_wv_bad = 1;
        return;
    }
    rbx_wv_bus_cls = strdup("com/roblox/universalapp/messagebus/MessageBus");
    rbx_wv_cls = strdup("com/roblox/protocols/webview/WebViewProtocol");
    rbx_wv_jproto = java_new_string("WebView");
    rbx_wv_javail = java_new_string("isAvailable");
    rbx_wv_jclose_ev = java_new_string("handleWindowClose");
    rbx_wv_jempty = java_new_string("{}");

    char jbuf[512];
    rbx_wv_build_parsed_json(jbuf, sizeof(jbuf));
    rbx_wv_jparsed = java_new_string(jbuf);
    rbx_wv_build_initialized_json(jbuf, sizeof(jbuf));
    rbx_wv_jinitialized = java_new_string(jbuf);
    rbx_wv_build_displayed_json(jbuf, sizeof(jbuf));
    rbx_wv_jdisplayed = java_new_string(jbuf);
    rbx_wv_build_abandoned_json(jbuf, sizeof(jbuf));
    rbx_wv_jabandoned = java_new_string(jbuf);

    // Register synchronous RequestHandlerRaw for ("WebView", "isAvailable") matching WebViewProtocol.<init>()
    jobject avail_cb = java_new_object("com/roblox/ps5/WebViewAvailCb");
    const uint64_t xr_avail[5] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                   (uint64_t)(uintptr_t)rbx_wv_jproto, (uint64_t)(uintptr_t)rbx_wv_javail,
                                   (uint64_t)(uintptr_t)avail_cb };
    rbx_call(rbx_wv_req_h_fn, xr_avail, 5, NULL, 0);

    // Subscribe to MessageBus message IDs for openWindow, mutateWindow, closeWindow
    static const struct { const char *method; const char *cb_cls; } subs[3] = {
        { "openWindow", "com/roblox/ps5/WebViewOpenCb" },
        { "mutateWindow", "com/roblox/ps5/WebViewMutateCb" },
        { "closeWindow", "com/roblox/ps5/WebViewCloseCb" },
    };
    char mid_log[192] = "";
    size_t mid_pos = 0;
    for (int i = 0; i < 3; i++) {
        jobject jmeth = java_new_string(subs[i].method);
        const uint64_t xr_mid[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                     (uint64_t)(uintptr_t)rbx_wv_jproto, (uint64_t)(uintptr_t)jmeth };
        jobject mid = (jobject)(uintptr_t)rbx_call_ret(rbx_wv_mid_fn, xr_mid, 4);
        const char *mid_s = mid ? java_text(mid) : "";
        mid_pos += (size_t)snprintf(mid_log + mid_pos, mid_pos < sizeof(mid_log) ? sizeof(mid_log) - mid_pos : 0,
                                    "%s%s", i ? ", " : "", mid_s && mid_s[0] ? mid_s : "(null)");
        if (mid) {
            jobject cb = java_new_object(subs[i].cb_cls);
            const uint64_t xr_sub[5] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                         (uint64_t)(uintptr_t)mid, (uint64_t)(uintptr_t)cb, 0 };
            rbx_call(rbx_wv_sub_raw_fn, xr_sub, 5, NULL, 0);
        }
    }
    const uint64_t xr_cmid[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                  (uint64_t)(uintptr_t)rbx_wv_jproto, (uint64_t)(uintptr_t)rbx_wv_jclose_ev };
    rbx_wv_jclose_mid = (jobject)(uintptr_t)rbx_call_ret(rbx_wv_mid_fn, xr_cmid, 4);

    if (rbx_wv_init_fn) {
        const uint64_t xr[2] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_cls };
        rbx_call(rbx_wv_init_fn, xr, 2, NULL, 0);
    }

    // Register AccountProtocol DeviceIntegrity handlers (captures Play Integrity / DeviceIntegrity queries)
    uint64_t acc_proto_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_account_JNIAccountProtocol_getProtocolName");
    uint64_t acc_avail_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_account_JNIAccountProtocol_getDeviceIntegrityAvailableMethodName");
    uint64_t acc_tok_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_universalapp_account_JNIAccountProtocol_getGetIntegrityTokenMethodName");
    if (acc_proto_fn && acc_avail_fn && acc_tok_fn) {
        void *acc_cls = strdup("com/roblox/universalapp/account/JNIAccountProtocol");
        const uint64_t xr_get[2] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)acc_cls };
        jobject jacc_p = (jobject)(uintptr_t)rbx_call_ret(acc_proto_fn, xr_get, 2);
        jobject jacc_a = (jobject)(uintptr_t)rbx_call_ret(acc_avail_fn, xr_get, 2);
        jobject jacc_t = (jobject)(uintptr_t)rbx_call_ret(acc_tok_fn, xr_get, 2);
        if (jacc_p && jacc_a && jacc_t) {
            jobject cb_a = java_new_object("com/roblox/ps5/AccountDevIntAvailCb");
            jobject cb_t = java_new_object("com/roblox/ps5/AccountDevIntTokCb");
            const uint64_t xr_a[5] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                       (uint64_t)(uintptr_t)jacc_p, (uint64_t)(uintptr_t)jacc_a,
                                       (uint64_t)(uintptr_t)cb_a };
            rbx_call(rbx_wv_req_h_fn, xr_a, 5, NULL, 0);
            const uint64_t xr_t[5] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                       (uint64_t)(uintptr_t)jacc_p, (uint64_t)(uintptr_t)jacc_t,
                                       (uint64_t)(uintptr_t)cb_t };
            rbx_call(rbx_wv_req_h_fn, xr_t, 5, NULL, 0);
            droid_log("roblox: AccountProtocol DeviceIntegrity handlers ready (%s.%s, %s.%s)",
                      java_text(jacc_p), java_text(jacc_a), java_text(jacc_p), java_text(jacc_t));
        }
    }

    rbx_wv_inited = 1;
    droid_log("roblox: WebViewProtocol bridge ready (PS5 browser challenge bridge; subs=[%s], closeMid=%s)",
              mid_log, rbx_wv_jclose_mid ? java_text(rbx_wv_jclose_mid) : "(null)");
}

static void rbx_wv_log_summary(const char *src, const rbx_wv_challenge_info *info) {
    const char *host = strncmp(info->url, "https://", 8) == 0 ? info->url + 8 : info->url;
    const char *q = strchr(host, '?');
    int path_len = q ? (int)(q - host) : (int)strlen(host);
    if (path_len > 96) path_len = 96;
    droid_log("roblox: %s url=https://%.*s is_challenge=%d type='%s' id='%s' meta='%.256s' title='%.64s'",
              src, path_len, host, info->is_challenge,
              info->challenge_type[0] ? info->challenge_type : "(none)",
              info->challenge_id[0] ? info->challenge_id : "(none)",
              info->metadata_json, info->title);
}

void rbx_webview_on_message(int kind, const char *json) {
    if (!json) json = "";
    if (kind == 1) {
        rbx_wv_challenge_info info;
        if (!rbx_wv_parse_open_window(json, &info)) {
            droid_log("roblox: WebView openWindow without url: %.160s", json);
            return;
        }
        rbx_wv_log_summary("WebView openWindow", &info);
        if (!rbx_wv_is_allowed_url(info.url)) {
            droid_log("roblox: WebView openWindow ignored non-Roblox url");
            return;
        }
        pthread_mutex_lock(&rbx_wv_lock);
        rbx_wv_cur = info;
        rbx_wv_pending_open = 1;
        pthread_mutex_unlock(&rbx_wv_lock);
        return;
    }
    if (kind == 2) {
        droid_log("roblox: WebView mutateWindow: %.160s", json);
        return;
    }
    if (kind == 3) {
        droid_log("roblox: WebView closeWindow: %.160s", json);
        droid_web_redirect_clear();
        pthread_mutex_lock(&rbx_wv_lock);
        rbx_wv_active = 0;
        rbx_wv_pending_open = 0;
        pthread_mutex_unlock(&rbx_wv_lock);
    }
}

void rbx_webview_on_overlay(const char *arg0, const char *arg1) {
    const char *a0 = arg0 ? arg0 : "", *a1 = arg1 ? arg1 : "";
    const char *url = NULL, *title = NULL;
    if (strncmp(a1, "https://", 8) == 0 || strncmp(a1, "http://", 7) == 0) {
        url = a1; title = a0;
    } else if (strncmp(a0, "https://", 8) == 0 || strncmp(a0, "http://", 7) == 0) {
        url = a0; title = a1;
    }
    if (!url) {
        droid_log("roblox: openNativeOverlay(%.64s, %.128s)", a0, a1);
        return;
    }
    rbx_wv_challenge_info info;
    if (!rbx_wv_parse_direct_url(title, url, &info)) return;
    rbx_wv_log_summary("openNativeOverlay", &info);
    if (!rbx_wv_is_allowed_url(info.url)) {
        droid_log("roblox: openNativeOverlay ignored non-Roblox url");
        return;
    }
    pthread_mutex_lock(&rbx_wv_lock);
    rbx_wv_cur = info;
    rbx_wv_pending_open = 1;
    pthread_mutex_unlock(&rbx_wv_lock);
}

static void rbx_wv_handle_open(void) {
    rbx_wv_challenge_info info;
    int seq = 0;
    pthread_mutex_lock(&rbx_wv_lock);
    rbx_wv_pending_open = 0;
    info = rbx_wv_cur;
    rbx_wv_active = 1;
    if (info.is_challenge) rbx_wv_challenge_seq++;
    seq = rbx_wv_challenge_seq;
    pthread_mutex_unlock(&rbx_wv_lock);

    if (info.is_challenge && rbx_wv_sig_fn && rbx_wv_cls) {
        if (rbx_wv_jparsed) {
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_cls,
                                     (uint64_t)(uintptr_t)rbx_wv_jparsed };
            rbx_call(rbx_wv_sig_fn, xr, 3, NULL, 0);
        }
        if (rbx_wv_jinitialized) {
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_cls,
                                     (uint64_t)(uintptr_t)rbx_wv_jinitialized };
            rbx_call(rbx_wv_sig_fn, xr, 3, NULL, 0);
        }
        if (rbx_wv_jdisplayed) {
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_cls,
                                     (uint64_t)(uintptr_t)rbx_wv_jdisplayed };
            rbx_call(rbx_wv_sig_fn, xr, 3, NULL, 0);
        }
    }
    char short_url[128] = "";
    int has_qr = droid_web_redirect_set(info.url, short_url, sizeof(short_url));
    droid_log("roblox: WebView -> QR + redirect ready at %s (ok=%d, seq=%d)", short_url[0] ? short_url : "(none)", has_qr, seq);
    if (has_qr) {
        char msg[320];
        if (seq > 1) {
            snprintf(msg, sizeof(msg),
                     "Nuevo reto Roblox #%d (%s): recarga %s en tu celular (o escanea el QR). Al quedar en blanco pulsa TRIANGULO (CIRCULO = cancelar).",
                     seq, info.challenge_type[0] ? info.challenge_type : "web", short_url);
        } else {
            snprintf(msg, sizeof(msg),
                     "Reto Roblox (%s): escanea el QR o abre %s en tu celular. Al quedar en blanco pulsa TRIANGULO (CUADRADO = navegador PS5, CIRCULO = cancelar).",
                     info.challenge_type[0] ? info.challenge_type : "web", short_url);
        }
        droid_show(msg);
    } else {
        rbx_wv_launch_browser_url(info.url, 0);
        droid_show("Reto de Roblox abierto en el navegador PS5. Completalo ahi, vuelve al juego (boton PS) y pulsa TRIANGULO para continuar, CUADRADO para reabrir o CIRCULO para cancelar.");
    }
}

static void rbx_wv_handle_action(int action) {
    rbx_wv_challenge_info info;
    droid_web_redirect_clear();
    pthread_mutex_lock(&rbx_wv_lock);
    info = rbx_wv_cur;
    rbx_wv_active = 0;
    pthread_mutex_unlock(&rbx_wv_lock);

    if (action == 1) {
        if (rbx_wv_sig_fn && rbx_wv_cls) {
            char buf[3584];
            rbx_wv_build_completed_json(&info, buf, sizeof(buf));
            jobject jstr = java_new_string(buf);
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_cls,
                                     (uint64_t)(uintptr_t)jstr };
            rbx_call(rbx_wv_sig_fn, xr, 3, NULL, 0);
        }
        droid_log("roblox: WebView -> signaled challengeCompleted (type=%s, id=%s)",
                  info.challenge_type[0] ? info.challenge_type : "none",
                  info.challenge_id[0] ? info.challenge_id : "none");
        droid_show("Continuando con Roblox...");
    } else if (action == 2) {
        if (rbx_wv_sig_fn && rbx_wv_cls && rbx_wv_jabandoned) {
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_cls,
                                     (uint64_t)(uintptr_t)rbx_wv_jabandoned };
            rbx_call(rbx_wv_sig_fn, xr, 3, NULL, 0);
        }
        if (rbx_wv_pub_raw_fn && rbx_wv_bus_cls && rbx_wv_jclose_mid) {
            const uint64_t xr[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_wv_bus_cls,
                                     (uint64_t)(uintptr_t)rbx_wv_jclose_mid, (uint64_t)(uintptr_t)rbx_wv_jempty };
            rbx_call(rbx_wv_pub_raw_fn, xr, 4, NULL, 0);
        }
        droid_log("roblox: WebView -> user cancelled challenge (abandoned + handleWindowClose)");
        droid_show("Reto cancelado.");
    }
}

static void rbx_webview_tick(void) {
    if (!rbx_wv_inited && !rbx_wv_bad && game && env) rbx_webview_init();
    if (!rbx_wv_inited) return;
    if (rbx_wv_pending_open) rbx_wv_handle_open();
    if (rbx_wv_pending_action) {
        const int action = rbx_wv_pending_action;
        rbx_wv_pending_action = 0;
        rbx_wv_handle_action(action);
    }
}

static void rbx_gp_connect(void) {
    if (rbx_gp_up || rbx_gp_bad) return;
    static const char *names[6] = { "nativeGamepadConnectEventWithGamepadType", "nativeSetGamepadSupportedKeyWithGamepadType",
        "nativeSetGamepadSupportedMotionWithGamepadType", "nativeGamepadButtonEvent", "nativeGamepadAxisEvent", "nativeGamepadDisconnectEvent" };
    for (int i = 0; i < 6; i++) {
        char sym[160];
        snprintf(sym, sizeof(sym), "Java_com_roblox_engine_jni_NativeInputInterface_%s", names[i]);
        rbx_gp_fn[i] = (uint64_t)(uintptr_t)so_sym(game, sym);
        if (!rbx_gp_fn[i]) {
            droid_log("roblox: gamepad native %s MISSING: the pad stays a cursor", names[i]);
            rbx_gp_bad = 1;
            rbx_gp_mode = 0;
            return;
        }
    }
    static const int keys[14] = { 96, 97, 99, 100, 19, 20, 21, 22, 103, 102, 106, 107, 109, 108 }; // uk/f.F: A B X Y, D-pad, R1 L1, L3 R3, Select Start
    static const int axes[8] = { 0, 1, 11, 14, 17, 18, 15, 16 };                                      // X Y Z RZ LTRIGGER RTRIGGER HAT_X HAT_Y
    for (int i = 0; i < 14; i++) {
        const uint64_t xr[6] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV, (uint64_t)keys[i], 1, RBX_GP_TYPE };
        rbx_call(rbx_gp_fn[1], xr, 6, NULL, 0);
    }
    for (int i = 0; i < 8; i++) {
        const uint64_t xr[7] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV, (uint64_t)axes[i], (uint64_t)(uint32_t)-1, 1,
                                 RBX_GP_TYPE };
        rbx_call(rbx_gp_fn[2], xr, 7, NULL, 0);
    }
    const uint64_t xr[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV, RBX_GP_TYPE };
    rbx_call(rbx_gp_fn[0], xr, 4, NULL, 0);
    memset(rbx_gp_last, 0, sizeof(rbx_gp_last));
    rbx_gp_up = 1;
    droid_log("roblox: gamepad connected (id %d, type %d): 14 keys, 8 axes", RBX_GP_DEV, RBX_GP_TYPE);
    rbx_haptics_init();
    rbx_webview_init();
    rbx_x86_capture_lua_dm();
}
static volatile int rbx_gp_post_home_log; // log a few events after returning to Home
static void rbx_gp_button(int key, int down) {
    if (!rbx_gp_up || key < 0 || key > 127 || rbx_gp_down[key] == down) return;
    rbx_gp_down[key] = (unsigned char)down;
    const uint64_t xr[5] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV, (uint64_t)key, (uint64_t)down };
    rbx_call(rbx_gp_fn[3], xr, 5, NULL, 0);
    static int told, base_diag;
    if (!base_diag && down) { base_diag = 1; rbx_input_diag("baseline-luaapp"); }
    told++;
    const int post = rbx_gp_post_home_log > 0;
    if (post) rbx_gp_post_home_log--;
    if (told <= 24 || told % 200 == 0 || post) droid_log("roblox: gamepad button %d %s (#%d)", key, down ? "down" : "up", told);
    if (rbx_diag_post_leave_btns > 0) {
        rbx_diag_post_leave_btns--;
        droid_log("roblox: post-leave gamepad button %d %s (gp_mode=%d gp_up=%d)", key, down ? "down" : "up", rbx_gp_mode, rbx_gp_up);
        if (down) rbx_input_diag("post-leave-btn");
    }
}
static void rbx_gp_axis(int idx, int axis, float x, float y, float z) {
    float *l = rbx_gp_last[idx];
    if (l[0] == x && l[1] == y && l[2] == z) return;
    l[0] = x, l[1] = y, l[2] = z;
    const uint64_t xr[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV, (uint64_t)axis };
    const float fr[3] = { x, y, z };
    rbx_call(rbx_gp_fn[4], xr, 4, fr, 3);
    static int told;
    const int post = rbx_gp_post_home_log > 0 && (fabsf(x) > 0.3f || fabsf(y) > 0.3f || fabsf(z) > 0.3f);
    if (post) rbx_gp_post_home_log--;
    if (told++ < 12 || post) droid_log("roblox: gamepad axis %d (%.2f, %.2f, %.2f)", axis, x, y, z);
}
// uk/f$e.onGenericMotion: the left stick as axes 0 and 1 (x, -y), the right one (Z, RZ) as 11 and 14, the triggers 17 / 18, the hat 15 / 16
static void rbx_gp_motion(const droid_input_event *e) {
    const float a0 = e->axes[0], a1 = e->axes[1], a2 = e->axes[11], a3 = e->axes[14];
    const float lt = e->axes[17] > e->axes[23] ? e->axes[17] : e->axes[23];
    const float rt = e->axes[18] > e->axes[22] ? e->axes[18] : e->axes[22];
    rbx_gp_axis(0, 0, a0, -a1, 0);
    rbx_gp_axis(1, 1, a0, -a1, 0);
    rbx_gp_axis(2, 11, a2, -a3, 0);
    rbx_gp_axis(3, 14, a2, -a3, 0);
    rbx_gp_axis(4, 17, 0, 0, lt);
    rbx_gp_axis(5, 18, 0, 0, rt);
    rbx_gp_axis(6, 15, 0, 0, e->axes[15]);
    rbx_gp_axis(7, 16, 0, 0, -e->axes[16]);
}
static void rbx_gp_release_all(void) {
    if (!rbx_gp_up) return;
    for (int k = 0; k < 128; k++)
        if (rbx_gp_down[k]) rbx_gp_button(k, 0);
    droid_input_event z;
    memset(&z, 0, sizeof(z));
    rbx_gp_motion(&z);
}
static volatile int64_t rbx_gp_rejoin_at; // when a teleport / server disconnect was seen (0: none)
static int64_t rbx_gp_reconn_at;          // step 2 of resync: reconnect after async DisconnectTask finishes
static const char *rbx_gp_reconn_why;
static volatile int64_t rbx_home_return_at;
static void rbx_gp_resync(void);
static void rbx_home_rebind_tick(void);
static void rbx_gp_switch(int to_gamepad) {
    if (to_gamepad) {
        ga_click = ga_cross = ga_r2 = 0; // the cursor's finger lets go
        ga_cursor_hold();
        cursor_sx = cursor_sy = 0;
        rbx_gp_mode = 1;
        if (!rbx_gp_up && !rbx_gp_reconn_at) {
            rbx_gp_connect();
            rbx_gp_rejoin_at = 0; // just connected cleanly: don't immediately disconnect + reconnect
        }
        rbx_stick_m = 0;
        rbx_stick_since = 0;
        droid_notice("Roblox: gamepad mode. Click the touchpad for the mouse cursor.");
    } else {
        rbx_l2_prev = rbx_gp_last[4][2] > 0.5f; // (L2 held now: not a press in cursor mode)
        rbx_stick_m = 0;
        rbx_stick_since = 0;
        rbx_gp_release_all();
        rbx_haptics_stop();
        // Keep the gamepad connected in Roblox (as on Android when touching the screen): calling
        // nativeGamepadDisconnectEvent here tears down LuaApp's gamepad focus if the user leaves
        // a game from cursor mode. (tools.txt "RbxDisconnectOnCursor" restores the old disconnect.)
        extern int droid_tool(const char *name);
        if (rbx_gp_up && droid_tool("RbxDisconnectOnCursor")) {
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV };
            rbx_call(rbx_gp_fn[5], xr, 3, NULL, 0);
            rbx_gp_up = 0;
        }
        rbx_gp_mode = 0;
        cursor_used_ms = now_ms_i();
        droid_notice("Roblox: mouse cursor mode. Press any other button for the gamepad.");
    }
    droid_log("roblox: the pad is now a %s", to_gamepad ? "gamepad" : "cursor");
}
// ---- RemoteInput (the debug tool, tools.txt "RemoteInput"): Roblox's pad driven from the PC -----
// TCP port 9027, one line a command (each answered "ok"): "btn <Android keycode> <ms held>" (96 A,
// 97 B, 99 X, 100 Y, 19-22 D-pad up/down/left/right, 102 L1, 103 R1, 108 Start, 109 Select),
// "wait <ms>", "pad" (gamepad mode on). To measure inside games with nobody at the console. The
// presses queue up here and are made on the game's input thread, as a real pad's are.
#include <netinet/in.h>
#include <sys/socket.h>
#define RI_PORT 9027
#define RI_MAX 512
static struct { int key, down; float x, y; int64_t at; } ri_q[RI_MAX];
static int ri_n;
static int64_t ri_base; // when the next queued command starts
static pthread_mutex_t ri_lock = PTHREAD_MUTEX_INITIALIZER;
static void ri_push(int key, int down, int64_t at) { // (ri_lock held)
    if (ri_n < RI_MAX) ri_q[ri_n].key = key, ri_q[ri_n].down = down, ri_q[ri_n].x = ri_q[ri_n].y = 0, ri_q[ri_n].at = at, ri_n++;
}
static void ri_command(const char *line) {
    int key = 0, ms = 0;
    float hx = 0, hy = 0;
    pthread_mutex_lock(&ri_lock);
    const int64_t t = now_ms_i();
    if (ri_base < t) ri_base = t;
    // "hat <x> <y> <ms>": the D-pad as a DualSense gives it on Android (the hat axes 15 / 16, as
    // rbx_gp_motion sends them; down is y +1). Roblox's menus move on these, not on keys 19-22.
    if (sscanf(line, "hat %f %f %d", &hx, &hy, &ms) == 3 && ms > 0 && ms < 10000 && ri_n + 2 <= RI_MAX) {
        ri_push(-2, 1, ri_base);
        ri_q[ri_n - 1].x = hx, ri_q[ri_n - 1].y = hy;
        ri_push(-2, 0, ri_base + ms);
        ri_base += ms + 150;
    } else if (sscanf(line, "btn %d %d", &key, &ms) == 2 && key > 0 && key < 128 && ms > 0 && ms < 10000) {
        ri_push(key, 1, ri_base);
        ri_push(key, 0, ri_base + ms);
        ri_base += ms + 150; // (a gap between two presses, as fingers leave one)
    } else if (sscanf(line, "wait %d", &ms) == 1 && ms > 0 && ms < 600000) {
        ri_base += ms;
    } else if (!strncmp(line, "pad", 3)) {
        ri_push(-1, 1, ri_base);
    }
    pthread_mutex_unlock(&ri_lock);
}
static void *ri_server(void *arg) {
    (void)arg;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    if (s >= 0) setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(RI_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 1) != 0) {
        droid_log("RemoteInput: port %d not open", RI_PORT);
        if (s >= 0) close(s);
        return NULL;
    }
    droid_log("RemoteInput: port %d open (btn <keycode> <ms> | wait <ms> | pad)", RI_PORT);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) {
            usleep(200 * 1000);
            continue;
        }
        char buf[512], line[128];
        size_t ln = 0;
        ssize_t r;
        while ((r = recv(c, buf, sizeof(buf), 0)) > 0) {
            for (ssize_t i = 0; i < r; i++) {
                if (buf[i] == '\n' || buf[i] == '\r') {
                    if (ln) {
                        line[ln] = 0;
                        ri_command(line);
                        droid_log("RemoteInput: %s", line);
                        (void)!send(c, "ok\n", 3, 0);
                    }
                    ln = 0;
                } else if (ln < sizeof(line) - 1) {
                    line[ln++] = buf[i];
                }
            }
        }
        close(c);
    }
    return NULL;
}
static void rbx_remote_tick(void) {
    static int on = -1;
    if (on < 0) {
        extern int droid_tool(const char *name); // game_settings.c
        on = droid_tool("RemoteInput") != 0;
        if (on) {
            pthread_t t;
            if (pthread_create(&t, NULL, ri_server, NULL) == 0) pthread_detach(t);
        }
    }
    if (!on) return;
    struct { int key, down; float x, y; } due[RI_MAX];
    int n = 0;
    pthread_mutex_lock(&ri_lock);
    const int64_t t = now_ms_i();
    // (pushed in time order - ri_base only grows - so the due ones are at the front, in order:
    // a press is always made before its release)
    while (n < ri_n && ri_q[n].at <= t) {
        due[n].key = ri_q[n].key, due[n].down = ri_q[n].down, due[n].x = ri_q[n].x, due[n].y = ri_q[n].y;
        n++;
    }
    if (n) {
        memmove(ri_q, ri_q + n, (size_t)(ri_n - n) * sizeof(ri_q[0]));
        ri_n -= n;
    }
    pthread_mutex_unlock(&ri_lock);
    for (int i = 0; i < n; i++) {
        if (due[i].key == -1) {
            rbx_gp_mode = 1;
            rbx_gp_connect();
        } else if (due[i].key == -2) { // the hat: set, or back to the middle
            rbx_gp_axis(6, 15, 0, 0, due[i].down ? due[i].x : 0);
            rbx_gp_axis(7, 16, 0, 0, due[i].down ? -due[i].y : 0);
        } else {
            rbx_gp_button(due[i].key, due[i].down);
        }
    }
}

static void rbx_gp_tick(void) {
    rbx_haptics_tick();
    rbx_webview_tick();
    if (rbx_home_return_at) rbx_home_rebind_tick();
    if (rbx_gp_reconn_at) rbx_gp_resync();
    static int off = -1;
    if (off < 0) {
        extern int droid_tool(const char *name); // game_settings.c
        off = droid_tool("RbxNoStickSwitch");
    }
    if (rbx_gp_mode || off || rbx_gp_bad || rbx_stick_m < 0.95f) {
        rbx_stick_since = 0;
        return;
    }
    const int64_t t = now_ms_i();
    if (!rbx_stick_since) {
        rbx_stick_since = t;
        return;
    }
    if (t - rbx_stick_since >= 1200) {
        rbx_stick_since = 0;
        rbx_gp_switch(1);
        if (rbx_gp_mode) rbx_gp_motion(&rbx_last_motion);
    }
}
// After a teleport or a server change Roblox builds its input again, and the pad it was told about
// at the start could be gone from it (the controller "not detected" in the next server); and a
// controller that dropped and came back (app_main.c: droid_pad_epoch) is a new device to it. Either
// way the pad is announced again in two steps (disconnect, wait 150 ms for Roblox's async
// DisconnectTask on the DataModel to finish, then connect), on the first input 1.5 s after the
// event. Returning to Home (returnToLuaApp) needs it too: without it the Home ignored the pad's
// buttons and Roblox dropped to ~5 fps after 30 s (ca730e4, pid 132: 0ee8067 had suppressed it).
extern int droid_pad_epoch; // app_main.c
void rbx_gp_rejoin(void) { if (!rbx_home_return_at) rbx_gp_rejoin_at = now_ms_i(); }
// Returning from a game to Home (pid 499, 501):
// Entering a UGC game switches UserInputAndroid from the LuaApp Home DataModel to the game's
// DataModel. On returnToLuaApp, the game's DataModel is destroyed (ctrl+8 strong count -> -1),
// leaving ui4->dataModel expired so BOTH clicks and gamepad events are silently dropped.
// Resolve get_user_input(4), UserInput::setDataModel, get_in2(4), Input2::setDataModel, and the
// ui4->dataModel field offset dynamically from exported JNI symbols + .text call-site pattern
// (works across Roblox x86-64 updates with zero hardcoded version offsets).
typedef void *(*rbx_get_ui_fn)(int);
typedef void (*rbx_set_dm_fn)(void *, void *);
static struct {
    int tried, ok;
    rbx_get_ui_fn get_ui;
    rbx_set_dm_fn ui_set_dm;
    rbx_get_ui_fn get_in2;
    rbx_set_dm_fn in2_set_dm;
    uint32_t dm_off;
} rbx_ui;
static void *rbx_x86_lua_dm, *rbx_x86_lua_ctrl;

static int rbx_in_range(const uint8_t *p, const uint8_t *lo, const uint8_t *hi) { return p >= lo && p < hi; }
static const uint8_t *rbx_call_target(const uint8_t *call_e8) {
    int32_t rel = 0;
    memcpy(&rel, call_e8 + 1, sizeof(rel));
    return call_e8 + 5 + rel;
}
static int rbx_resolve_user_input(void) {
    if (rbx_ui.tried) return rbx_ui.ok;
    extern int droid_x86_game;
    if (!droid_x86_game || !game || !game->phdr) return 0;
    rbx_ui.tried = 1;

    const rbx_phdr *ph = (const rbx_phdr *)game->phdr;
    const uint8_t *tx_lo = NULL, *tx_hi = NULL;
    for (int i = 0; i < game->phnum; i++) {
        if (ph[i].p_type == 1 && (ph[i].p_flags & 1)) {
            tx_lo = (const uint8_t *)(uintptr_t)(game->bias + ph[i].p_vaddr);
            tx_hi = tx_lo + ph[i].p_filesz;
            break;
        }
    }
    if (!tx_lo || tx_hi - tx_lo < 256) return 0;

    // 1. Exported JNI entry calls `movl $4, %edi; call <get_user_input>`
    const uint8_t *gpc = (const uint8_t *)so_sym(game, "Java_com_roblox_engine_jni_NativeInputInterface_nativeGamepadConnectEventWithGamepadType");
    if (!gpc) gpc = (const uint8_t *)so_sym(game, "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMouseButton");
    if (!gpc || !rbx_in_range(gpc, tx_lo, tx_hi - 0x60)) return 0;
    static const uint8_t mov4_call[6] = { 0xbf, 0x04, 0x00, 0x00, 0x00, 0xe8 };
    const uint8_t *m0 = rbx_memmem(gpc, 0x60, mov4_call, sizeof(mov4_call));
    if (!m0) return 0;
    const uint8_t *get_ui = rbx_call_target(m0 + 5);
    if (!rbx_in_range(get_ui, tx_lo, tx_hi)) return 0;

    // 2. Scan .text for call sites: call get_ui -> mov %rax,%rdi; call fn1 -> mov $4,%edi; call fn2 -> mov %rax,%rdi; call fn3
    struct { const uint8_t *fn1, *fn2, *fn3; int votes; } cands[8];
    int nc = 0;
    static const uint8_t rdi_call[4] = { 0x48, 0x89, 0xc7, 0xe8 };
    const uint8_t *scan_end = tx_hi - 120;
    for (const uint8_t *p = tx_lo; p < scan_end; p++) {
        p = (const uint8_t *)memchr(p, 0xe8, (size_t)(scan_end - p));
        if (!p) break;
        if (rbx_call_target(p) != get_ui) continue;
        const uint8_t *m1 = rbx_memmem(p + 5, 24, rdi_call, sizeof(rdi_call));
        if (!m1) continue;
        const uint8_t *fn1 = rbx_call_target(m1 + 3);
        if (!rbx_in_range(fn1, tx_lo, tx_hi - 0x500)) continue;
        const uint8_t *m2 = rbx_memmem(m1 + 8, 12, mov4_call, sizeof(mov4_call));
        if (!m2) continue;
        const uint8_t *fn2 = rbx_call_target(m2 + 5);
        if (fn2 == get_ui || !rbx_in_range(fn2, tx_lo, tx_hi)) continue;
        const uint8_t *m3 = rbx_memmem(m2 + 10, 70, rdi_call, sizeof(rdi_call));
        if (!m3) continue;
        const uint8_t *fn3 = rbx_call_target(m3 + 3);
        if (fn3 == fn1 || !rbx_in_range(fn3, tx_lo, tx_hi)) continue;
        int found = 0;
        for (int i = 0; i < nc; i++) {
            if (cands[i].fn1 == fn1 && cands[i].fn2 == fn2 && cands[i].fn3 == fn3) { cands[i].votes++; found = 1; break; }
        }
        if (!found && nc < 8) { cands[nc].fn1 = fn1; cands[nc].fn2 = fn2; cands[nc].fn3 = fn3; cands[nc].votes = 1; nc++; }
    }
    int best = -1;
    for (int i = 0; i < nc; i++)
        if (best < 0 || cands[i].votes > cands[best].votes) best = i;
    if (best < 0) return 0;

    // 3. Extract ui4->dataModel offset from fn1: `movq (dm_off+8)(%rbx), %rdi; movups %xmm0, dm_off(%rbx)`
    const uint8_t *fn1 = cands[best].fn1;
    uint32_t dm_off = 0;
    static const uint8_t mov_rbx_rdi[3] = { 0x48, 0x8b, 0xbb };
    static const uint8_t movups_rbx[3] = { 0x0f, 0x11, 0x83 };
    for (const uint8_t *q = fn1; q < fn1 + 0x480; q++) {
        q = rbx_memmem(q, (size_t)(fn1 + 0x480 - q), mov_rbx_rdi, sizeof(mov_rbx_rdi));
        if (!q) break;
        uint32_t ctrl_off = 0;
        memcpy(&ctrl_off, q + 3, sizeof(ctrl_off));
        if (ctrl_off < 0x100 || ctrl_off >= 0x10000) continue;
        const uint8_t *q2 = rbx_memmem(q + 7, 16, movups_rbx, sizeof(movups_rbx));
        if (!q2) continue;
        uint32_t d = 0;
        memcpy(&d, q2 + 3, sizeof(d));
        if (d + 8 == ctrl_off) { dm_off = d; break; }
    }
    if (!dm_off) return 0;

    rbx_ui.get_ui = (rbx_get_ui_fn)get_ui;
    rbx_ui.ui_set_dm = (rbx_set_dm_fn)fn1;
    rbx_ui.get_in2 = (rbx_get_ui_fn)cands[best].fn2;
    rbx_ui.in2_set_dm = (rbx_set_dm_fn)cands[best].fn3;
    rbx_ui.dm_off = dm_off;
    rbx_ui.ok = 1;
    const uint8_t *base = (const uint8_t *)game->base;
    droid_log("roblox: UserInput resolved dynamically (get_ui +%#zx, ui_set_dm +%#zx, get_in2 +%#zx, in2_set_dm +%#zx, dm_off %#x, votes %d)",
              (size_t)(get_ui - base), (size_t)(fn1 - base), (size_t)(cands[best].fn2 - base),
              (size_t)(cands[best].fn3 - base), dm_off, cands[best].votes);
    return 1;
}

static void rbx_x86_capture_lua_dm(void) {
    if (rbx_x86_lua_dm || !rbx_resolve_user_input()) return;
    char *ui4 = (char *)rbx_ui.get_ui(4);
    if (!ui4) return;
    void *dm4 = *(void **)(ui4 + rbx_ui.dm_off);
    void *c4 = *(void **)(ui4 + rbx_ui.dm_off + 8);
    if (dm4 && c4 && *(int64_t *)((char *)c4 + 8) >= 0) {
        rbx_x86_lua_dm = dm4;
        rbx_x86_lua_ctrl = c4;
    }
}
void rbx_gp_home_leave(void) {
    rbx_haptics_stop();
}
void rbx_gp_home_return(void) {
    rbx_haptics_stop();
    rbx_home_return_at = now_ms_i();
    rbx_gp_rejoin_at = 0; // handled cleanly by rbx_home_rebind_tick() once old DM expires
    rbx_gp_post_home_log = 8;
}
static void rbx_home_rebind_tick(void) {
    const int64_t at = rbx_home_return_at;
    if (!at) return;
    const int64_t t = now_ms_i();
    if (t - at < 300) return; // let onLuaAppDidReturn finish switching stage
    if (!rbx_resolve_user_input() || !rbx_x86_lua_dm || !rbx_x86_lua_ctrl) { rbx_home_return_at = 0; return; }
    char *ui4 = (char *)rbx_ui.get_ui(4);
    if (!ui4) { rbx_home_return_at = 0; return; }
    void *dm4 = *(void **)(ui4 + rbx_ui.dm_off);
    void *c4 = *(void **)(ui4 + rbx_ui.dm_off + 8);
    int64_t s4 = c4 ? *(int64_t *)((char *)c4 + 8) : -1;
    // Wait until the exited game DataModel has actually expired (s4 < 0), or up to 5 s safety fallback.
    if (dm4 == rbx_x86_lua_dm && s4 >= 0) { rbx_home_return_at = 0; return; }
    if (s4 >= 0 && t - at < 5000) return;
    rbx_home_return_at = 0;
    if (*(int64_t *)((char *)rbx_x86_lua_ctrl + 8) < 0) return;
    rbx_ui.ui_set_dm(ui4, rbx_x86_lua_dm);
    void *in2 = rbx_ui.get_in2(4);
    if (in2) {
        void *sp[2] = { rbx_x86_lua_dm, rbx_x86_lua_ctrl };
        __atomic_add_fetch((int64_t *)((char *)rbx_x86_lua_ctrl + 8), 1, __ATOMIC_RELAXED);
        rbx_ui.in2_set_dm(in2, sp);
        __atomic_sub_fetch((int64_t *)((char *)rbx_x86_lua_ctrl + 8), 1, __ATOMIC_ACQ_REL);
    }
    droid_log("roblox: UserInput rebound to Home LuaApp DataModel %p (was %p, strong %lld)",
              rbx_x86_lua_dm, dm4, (long long)s4);
    // Re-announce the gamepad after the async setDataModel task runs on LuaApp
    if (!rbx_gp_bad) {
        if (rbx_gp_up) {
            rbx_gp_release_all();
            const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV };
            rbx_call(rbx_gp_fn[5], xr, 3, NULL, 0);
            rbx_gp_up = 0;
        }
        rbx_gp_reconn_at = t + 200;
        rbx_gp_reconn_why = "return to Home";
    }
}
static void rbx_gp_resync(void) {
    static int epoch_seen;
    const int64_t t = now_ms_i();
    if (rbx_gp_reconn_at) {
        if (t < rbx_gp_reconn_at) return;
        rbx_gp_reconn_at = 0;
        rbx_gp_connect();
        droid_log("roblox: gamepad announced again (%s)", rbx_gp_reconn_why ? rbx_gp_reconn_why : "resync");
        rbx_gp_reconn_why = NULL;
        return;
    }
    if (rbx_home_return_at) return; // Home return owns the resync until old DM finishes expiring
    const int64_t at = rbx_gp_rejoin_at;
    const int epoch = droid_pad_epoch;
    const int teleported = at && t - at >= 1500;
    if (!teleported && epoch == epoch_seen) return;
    epoch_seen = epoch;
    if (teleported) rbx_gp_rejoin_at = 0;
    if (rbx_gp_bad) return;
    if (rbx_gp_up) {
        rbx_gp_release_all();
        const uint64_t xr[3] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_in_cls, RBX_GP_DEV };
        rbx_call(rbx_gp_fn[5], xr, 3, NULL, 0);
        rbx_gp_up = 0;
        rbx_gp_reconn_at = t + 150;
        rbx_gp_reconn_why = teleported ? "teleport / new server" : "the controller came back";
        return;
    }
    rbx_gp_connect();
    droid_log("roblox: gamepad announced again (%s)", teleported ? "teleport / new server" : "the controller came back");
}
// in gamepad mode: 1 = the event was Roblox's gamepad's
static int rbx_gp_input(const droid_input_event *e) {
    if (e->type == DROID_EVENT_TOUCH) return 1; // the touchpad's fingers are not a touchscreen while the pad is a gamepad
    rbx_gp_resync();
    if (rbx_gp_reconn_at) return 1; // waiting 150 ms for async DisconnectTask before reconnecting
    rbx_gp_connect();
    if (!rbx_gp_mode) return 0; // (a missing native: back to the cursor)
    if (e->type == 1) {
        switch (e->keycode) {
        case 96: case 97: case 99: case 100: case 102: case 103: case 106: case 107: case 108: case 19: case 20: case 21: case 22:
            rbx_gp_button(e->keycode, e->action == 0);
            break;
        default:
            break;
        }
        return 1;
    }
    if (e->type == 2) {
        rbx_gp_motion(e);
        return 1;
    }
    return 0;
}
static void rbx_open_signin_browser(void);
static void ga_input(const droid_input_event *e) {
    if (rbx_in_touch_fn && rbx_wv_active && e->type == 1) {
        if (e->keycode == 100) { // Triangle: user completed WebView challenge -> continue
            if (e->action == 0) rbx_wv_pending_action = 1;
            return;
        }
        if (e->keycode == 99) { // Square: reopen PS5 browser on challenge URL
            if (e->action == 0) {
                char url[4096];
                pthread_mutex_lock(&rbx_wv_lock);
                snprintf(url, sizeof(url), "%s", rbx_wv_cur.url);
                pthread_mutex_unlock(&rbx_wv_lock);
                rbx_wv_launch_browser_url(url, 1);
            }
            return;
        }
        if (e->keycode == 97) { // Circle: cancel / abandon WebView challenge
            if (e->action == 0) rbx_wv_pending_action = 2;
            return;
        }
    }
    if (rbx_in_touch_fn) {
        if (rbx_gp_mode) {
            if (e->type == 1 && e->keycode == 109) { // the touchpad's click: the mouse cursor
                if (e->action == 0) rbx_gp_switch(0);
                return; // (its up too)
            }
        } else if (!rbx_gp_bad) { // cursor mode: any other button (not Cross: it clicks; not Triangle: the browser) or L2: the gamepad
            int back = 0;
            if (e->type == 1 && e->action == 0 && e->keycode != 109 && e->keycode != 96 && e->keycode != 100) back = 1;
            if (e->type == 2) {
                memcpy(&rbx_last_motion, e, sizeof(rbx_last_motion));
                const float lm = hypotf(e->axes[0], e->axes[1]), rm = hypotf(e->axes[11], e->axes[14]);
                rbx_stick_m = lm > rm ? lm : rm;
                const int l2 = e->axes[17] > 0.5f;
                if (l2 && !rbx_l2_prev) back = 1;
                rbx_l2_prev = l2;
            }
            if (back) {
                rbx_gp_switch(1);
                if (rbx_gp_mode) {
                    rbx_gp_input(e); // that press is the gamepad's
                    return;
                }
            }
        }
    }
    if (rbx_in_touch_fn && rbx_gp_mode && rbx_gp_input(e)) return;
    if (rbx_in_touch_fn && e->type == 1 && e->keycode == 100 && e->action == 0) { // Triangle: Roblox's code page in the browser
        rbx_open_signin_browser();
        return;
    }
    keymap_sync(); // (the Quick menu's editor may have changed it)
    if (e->type == 1 && keymap_key(e->keycode, e->action == 0, ga_km_finger)) return; // a mapped button: its spot
    if (e->type == 1 && e->keycode == 109) { // the touchpad's click: a tap at the cursor (two quick ones: a double tap)
        ga_click = e->action == 0;
        ga_cursor_hold();
        return;
    }
    if (e->type == 1 && e->keycode == 96 && settings.cursor) { // Cross: a tap at the cursor (held + the D-pad: a swipe)
        ga_cross = e->action == 0;
        ga_cursor_hold();
        return;
    }
    if (e->type == 1 && e->keycode >= 19 && e->keycode <= 22 && settings.cursor) { // the D-pad: one tile
        const int dx = e->keycode == 21 ? -1 : e->keycode == 22 ? 1 : 0, dy = e->keycode == 19 ? -1 : e->keycode == 20 ? 1 : 0;
        if (e->action == 0) dpad_press(dx, dy);
        else if (dx == dpad_dir_x && dy == dpad_dir_y) dpad_dir_x = dpad_dir_y = 0;
        return;
    }
    if (e->type == DROID_EVENT_TOUCH) { // the touchpad is the touchscreen
        const int n = (int)e->axes[0];
        for (int f = 0; f < SLOTS; f++) {
            if (f == CURSOR_SLOT && cursor_pressing) continue; // (the cursor holds it)
            if (f < n) touch(f, 1, e->axes[1 + f * 3] * SCREEN_W, e->axes[2 + f * 3] * SCREEN_H);
            else touch(f, 0, slot[f].x, slot[f].y);
        }
        return;
    }
    if (e->type == 2) { // the sticks (either one) glide the cursor, R2 touches at it
        float lx = e->axes[0], ly = e->axes[1], rx = e->axes[11], ry = e->axes[14];
        keymap_stick(lx, ly); // a keymap's joysticks: the left stick's, the right one's
        keymap_stick2(rx, ry);
        keymap_triggers(e->axes[17], e->axes[18], ga_km_finger); // L2 / R2 on their spots, if mapped
        // the cursor: a stick no joystick took (the left one first, unless it has one)
        const int left_used = !keymap_has_stick() && (keymap_has_stick2() || lx * lx + ly * ly >= rx * rx + ry * ry);
        if (keymap_has_stick() && keymap_has_stick2()) rx = ry = 0;
        cursor_sx = left_used ? lx : rx;
        cursor_sy = left_used ? ly : ry;
        ga_r2 = !keymap_has_key(KEY_R2) && e->axes[18] > 0.5f; // (R2 mapped: its spot, not the cursor)
        ga_cursor_hold();
    }
}

// ---- tap.txt (a test tool): "x y [ms]" lines put into the app folder over FTP are tapped one by
// one as finger 0 (1920x1080, held ms, default 120), then the file goes; looked for 4 times a second.
// A 4th number 1: every host call goes to the log from that tap's press to 2.5 s after it lets go
// (the console's silent deaths)
extern int droid_host_trace; // arm_cpu.cpp
static int tap_x[16], tap_y[16], tap_ms[16], tap_tr[16], tap_n, tap_i;
static int64_t tap_up_ms;    // when the held tap lets go (0: none down)
static int64_t tap_trace_ms; // when the trace goes off
static int tap_ready;
static void *tap_watch(void *arg) {
    (void)arg;
    for (;;) {
        struct stat st;
        if (!stat(APP0 "/tap.txt", &st)) __atomic_store_n(&tap_ready, 1, __ATOMIC_RELEASE);
        sceKernelUsleep(250000);
    }
    return NULL;
}
static void tap_tick(int look) {
    const int64_t t = now_ms_i();
    if (tap_trace_ms && t >= tap_trace_ms) {
        droid_host_trace = 0;
        tap_trace_ms = 0;
    }
    if (tap_up_ms) {
        if (t < tap_up_ms) return;
        touch(0, 0, tap_x[tap_i], tap_y[tap_i]);
        if (tap_tr[tap_i]) tap_trace_ms = t + 2500;
        droid_log("tap.txt: up at %d,%d", tap_x[tap_i], tap_y[tap_i]);
        tap_up_ms = 0;
        tap_i++;
        return;
    }
    if (tap_i < tap_n) {
        if (tap_tr[tap_i]) droid_host_trace = 1;
        touch(0, 1, tap_x[tap_i], tap_y[tap_i]);
        droid_log("tap.txt: down at %d,%d for %d ms", tap_x[tap_i], tap_y[tap_i], tap_ms[tap_i]);
        tap_up_ms = t + tap_ms[tap_i];
        return;
    }
    if (!look) return;
    FILE *f = fopen(APP0 "/tap.txt", "r");
    if (!f) return;
    char line[64];
    tap_n = tap_i = 0;
    while (tap_n < 16 && fgets(line, sizeof line, f)) {
        int x, y, ms = 120, tr = 0;
        if (sscanf(line, "%d %d %d %d", &x, &y, &ms, &tr) >= 2) {
            tap_x[tap_n] = x, tap_y[tap_n] = y, tap_ms[tap_n] = ms > 0 ? ms : 120, tap_tr[tap_n] = tr;
            tap_n++;
        }
    }
    fclose(f);
    unlink(APP0 "/tap.txt");
    droid_log("tap.txt: %d tap(s)", tap_n);
}


// Roblox: what its Java side does after the activity is up (ei/f, "ASMA": the app shell), in the order it does it:
// the client settings (the flags the app downloads: AndroidApp), nativeGameGlobalInit, the data model, then the
// Lua app that is the home screen. Without these the library only polls its looper and draws nothing.
static void *ga_surface_obj;
void *gameactivity_surface_object(void) { return ga_surface_obj; } // java_layer.c: StartAppParams.surface()
static int rbx_json_set_flag(char **json_p, const char *key, const char *val) {
    char *json = json_p ? *json_p : NULL;
    if (!json || !key || !val) return 0;
    const size_t klen = strlen(key), vlen = strlen(val);
    char pat[160];
    if (klen + 5 >= sizeof(pat)) return 0;
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const size_t plen = strlen(pat);
    char *hit = strstr(json, pat);
    if (hit) {
        char *vs = hit + plen, *ve = vs;
        while (*ve && *ve != '"') { if (*ve == '\\' && ve[1]) ve += 2; else ve++; }
        if (*ve != '"') return 0;
        const size_t old_vlen = (size_t)(ve - vs);
        const size_t cur_len = strlen(json);
        if (vlen == old_vlen) {
            memcpy(vs, val, vlen);
            return 1;
        }
        char *out = malloc(cur_len - old_vlen + vlen + 1);
        if (!out) return 0;
        const size_t head = (size_t)(vs - json);
        memcpy(out, json, head);
        memcpy(out + head, val, vlen);
        memcpy(out + head + vlen, ve, cur_len - head - old_vlen + 1);
        free(json);
        *json_p = out;
        return 1;
    }
    const char *at = strstr(json, "\"applicationSettings\":{");
    if (!at) return 0;
    at += strlen("\"applicationSettings\":{");
    const size_t head = (size_t)(at - json), cur_len = strlen(json);
    const size_t add_len = plen + vlen + 2;
    char *out = malloc(cur_len + add_len + 1);
    if (!out) return 0;
    memcpy(out, json, head);
    memcpy(out + head, pat, plen);
    memcpy(out + head + plen, val, vlen);
    out[head + plen + vlen] = '"';
    out[head + plen + vlen + 1] = ',';
    memcpy(out + head + add_len, json + head, cur_len - head + 1);
    free(json);
    *json_p = out;
    return 1;
}
static int rbx_settings_write_atomic(const char *path, const char *data, size_t len) {
    char tmp[520];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    const int ok = fwrite(data, 1, len, f) == len;
    fclose(f);
    if (ok && rename(tmp, path) == 0) return 0;
    unlink(tmp);
    return -1;
}
static char *rbx_settings_read_file(const char *path, long *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *json = n > 100 && n < (32L << 20) ? malloc((size_t)n + 1) : NULL;
    if (json && fread(json, 1, (size_t)n, f) == (size_t)n) {
        json[n] = 0;
        if (out_len) *out_len = n;
    } else {
        free(json);
        json = NULL;
    }
    fclose(f);
    return json;
}
// Refresh cached client_settings.json in the background so startup doesn't block ~0.6-1.5 s on HTTPS.
static void *rbx_settings_refresh(void *arg) {
    char *cache = arg;
    sleep(5); // let Home's own initial network burst go first
    https_req rq;
    memset(&rq, 0, sizeof(rq));
    rq.method = "GET";
    rq.url = "https://clientsettingscdn.roblox.com/v2/settings/application/AndroidApp";
    rq.headers = "Accept: application/json\r\nUser-Agent: Roblox/AndroidApp\r\n";
    https_resp rs;
    memset(&rs, 0, sizeof(rs));
    if (https_request(&rq, &rs) && rs.status == 200 && rs.body && rs.len > 100) {
        if (rbx_settings_write_atomic(cache, rs.body, rs.len) == 0)
            droid_log("roblox: client settings refreshed in background (%zu bytes)", rs.len);
    }
    https_resp_free(&rs);
    free(cache);
    return NULL;
}
static char *rbx_client_settings(void) {
    char cache[500];
    snprintf(cache, sizeof(cache), "%s/client_settings.json", game_dir);
    char *json = NULL;
    struct stat st;
    const time_t now = time(NULL);
    if (!droid_tool("RbxFreshSettings") && stat(cache, &st) == 0 && st.st_size > 100 &&
        now >= st.st_mtime && (now - st.st_mtime) < 6 * 3600) {
        long n = 0;
        json = rbx_settings_read_file(cache, &n);
        if (json) {
            const long age = (long)(now - st.st_mtime);
            droid_log("roblox: client settings from cache (%ld bytes, %ld s old)", n, age);
            if (age > 1800) {
                char *cp = strdup(cache);
                pthread_t t;
                if (cp && pthread_create(&t, NULL, rbx_settings_refresh, cp) == 0) pthread_detach(t);
                else free(cp);
            }
        }
    }
    if (!json) {
        https_req rq;
        memset(&rq, 0, sizeof(rq));
        rq.method = "GET";
        rq.url = "https://clientsettingscdn.roblox.com/v2/settings/application/AndroidApp";
        rq.headers = "Accept: application/json\r\nUser-Agent: Roblox/AndroidApp\r\n";
        https_resp rs;
        memset(&rs, 0, sizeof(rs));
        if (https_request(&rq, &rs) && rs.status == 200 && rs.body && rs.len > 100) {
            json = strdup(rs.body);
            rbx_settings_write_atomic(cache, rs.body, rs.len);
            droid_log("roblox: client settings downloaded (%zu bytes)", rs.len);
        } else {
            droid_log("roblox: client settings download failed (status %d)", rs.status);
            long n = 0;
            json = rbx_settings_read_file(cache, &n);
            if (json) droid_log("roblox: client settings from the cache (%ld bytes)", n);
        }
        https_resp_free(&rs);
    }
    // Local override file Roblox reads last (wins over cache/cache/flag_cache.dat):
    // - FFlagSlowDownRendering=False: disables 10 s 1-fps startup render throttle.
    // - FFlagEnableSeamlessForceOTAUpdate2=False: prevents launchUGCGame(stage:LuaApp) from
    //   destroying RenderView[1] on the 2nd game (76 s shadercachevk write + RenderJob stall).
    {
        char dir[500], path[560];
        snprintf(dir, sizeof(dir), "%s/files/exe", game_data_dir);
        mkdir(dir, 0777);
        snprintf(dir, sizeof(dir), "%s/files/exe/ClientSettings", game_data_dir);
        mkdir(dir, 0777);
        snprintf(path, sizeof(path), "%s/ClientAppSettings.json", dir);
        if (droid_tool("RbxSlowStartup")) unlink(path);
        else {
            char over[600];
            snprintf(over, sizeof(over), "{\"FFlagSlowDownRendering\":\"False\",\"FLogUserInputProfile\":\"0\","
                     "\"FFlagEnableSeamlessForceOTAUpdate2\":\"False\"%s%s%s}",
                     droid_tool("RbxSurfaceLog") ? ",\"FLogSurfaceController\":\"7\",\"FLogSurfaceControllerDebug\":\"7\",\"FLogNativeEngine\":\"7\"" : "",
                     droid_tool("RbxCodegenLog") || droid_tool("RbxCodegenAll") ? ",\"FLogLuauRuntimeCodegen\":\"7\"" : "",
                     droid_tool("RbxCodegenAll") ? ",\"FFlagDebugLuauCodegenAll\":\"True\",\"DFFlagDebugLuauCodegenAll\":\"True\"" : "");
            droid_log("roblox: %s written (%s)", path,
                      rbx_settings_write_atomic(path, over, strlen(over)) == 0 ? "ok" : "FAILED");
        }
    }
    if (json && !droid_tool("RbxSlowStartup")) {
        rbx_json_set_flag(&json, "FFlagSlowDownRendering", "False");
        rbx_json_set_flag(&json, "FFlagEnableSeamlessForceOTAUpdate2", "False");
        droid_log("roblox: FFlagSlowDownRendering=False, FFlagEnableSeamlessForceOTAUpdate2=False");
    }
    if (json && !droid_tool("NoRbxPerfFlags")) {
        // PS5 hardware profile: lift mobile-phone asset/mesh/texture/streaming throttles.
        static const struct { const char *k, *v; } perf_flags[] = {
            // Concurrent asset batching, HTTP connection pooling & fast workflow pickup
            { "DFIntNumConcurrentBatchWorkflowsPerAssetProviderInstance", "8" },
            { "DFIntNumConcurrentBatchRefreshWorkflowsPerAssetProviderInstance", "8" },
            { "DFIntAssetProviderWorkflowExecutorSleepMicroSeconds", "10000" },
            { "DFIntAssetProviderAssetCacheReadThreadCount", "4" },
            { "DFIntAssetProviderAssetCacheReadFiberCount", "8" },
            { "DFIntAssetProviderAssetCacheWriteThreadCount", "2" },
            { "FIntHttpCurlMaxCachedHandlesPerHost", "24" },
            { "DFIntHttpClientMaxInternalIndefiniteRequests", "16" },
            { "DFIntHttpMaxRetries", "3" },
            // Texture & icon residency, retries, and upload budget (prevents white textures & mid-game resets)
            { "DFIntRenderTextureMaxRetriesNonPreload", "3" },
            { "FIntRenderTextureProcessingBudgetMilliseconds", "64" },
            { "FIntRenderTextureOrphanBudgetMB", "128" },
            { "FStringRenderTextureBudgetByRam", "1024,32,2048,48,3072,72,4096,512,8192,1536,16384,2048" },
            // Model / mesh / terrain streaming distance & immediate LOD transition (reduces pop-in)
            { "DFIntSlimAssetFetchStreamingRadiusPercentage", "100" },
            { "DFIntSlimTransitionStreamingRadiusPercentage", "100" },
            { "DFIntFRMFinalDistanceMinStuds", "1000" },
            { "DFIntMinimumTerrainStreamingRadiusRegions", "8" },
            { "DFIntStreamingTerrainMinimumLowLodRadius", "300" },
            { "DFIntStreamingLodWorkMaxPercent", "50" },
            { "DFIntFRMConstantFrameTimeTargetMs", "16" },
            { "FIntSmoothClusterTaskQueueMaxParallelTasks", "6" },
            { "FIntOcclusionWorkerThreadCount", "4" },
            // Avoid RbxStorageCleanup hammering SQLite every 15s during gameplay
            { "DFIntRbxStoragePeriodicCleanupIntervalSec", "300" },
            { "FIntRbxStorageCleanupDelaySeconds", "300" },
        };
        int applied = 0;
        for (size_t i = 0; i < sizeof(perf_flags) / sizeof(perf_flags[0]); i++)
            applied += rbx_json_set_flag(&json, perf_flags[i].k, perf_flags[i].v);
        droid_log("roblox: applied %d PS5 performance FastFlags", applied);
    }
    // tools.txt "RbxFLog": Roblox's own log categories on (FLog levels are fast flags: put them in the settings it gets)
    if (json && droid_tool("RbxFLog")) {
        static const char add[] = "\"FLogNativeDM\":\"7\",\"FLogAppBridge\":\"7\",\"FLogGraphics\":\"7\",\"FLogVulkan\":\"7\","
                                  "\"FLogRender\":\"7\",\"FLogTaskScheduler\":\"7\",\"FLogAppShell\":\"7\",\"FLogNative\":\"7\","
                                  "\"FLogLuaApp\":\"7\",\"FLogGameActivity\":\"7\",\"FLogSurface\":\"7\",\"FLogWindow\":\"7\","
                                  "\"DFLogLargeReplicatorTrace\":\"6\",\"DFLogIntegrityCheckedProcessor\":\"6\",\"DFLogRbxStorage\":\"6\","
                                  "\"DFLogRbxmFileManager\":\"6\",\"DFLogNetworkJoin\":\"6\",\"FLogNetwork\":\"7\",\"FLogNetworkJoin\":\"7\",";
        const char *at = strstr(json, "\"applicationSettings\":{");
        if (at) {
            at += strlen("\"applicationSettings\":{");
            const size_t head = (size_t)(at - json), n = strlen(json);
            char *out = malloc(n + sizeof(add) + 1);
            memcpy(out, json, head);
            memcpy(out + head, add, sizeof(add) - 1);
            memcpy(out + head + sizeof(add) - 1, json + head, n - head + 1);
            free(json);
            json = out;
            // the flags that are in the settings already (a later duplicate wins in most parsers; replace the value in place too)
            char *h = strstr(json, "\"DFLogHttpTraceLight\":\"0\"");
            if (h) h[strlen("\"DFLogHttpTraceLight\":\"")] = '6';
            h = strstr(json, "\"DFLogHttpTrace_PlaceFilter\":\"6;1341906631\"");
            if (h) memcpy(h, "\"DFLogHttpTrace_PlaceFilter\":\"6;0000000000\"", 0); // (left as it is)
            droid_log("roblox: FLog categories forced on (RbxFLog)");
        }
    }
    return json;
}
// ---- Roblox's text boxes: the console's keyboard (ps5_keyboard.c) instead of Android's IME. The text is never logged
// (a password): only its length.
int droid_keyboard_ask(const char *title, const char *initial, int max_chars, char *out, size_t out_room);
typedef struct { int64_t handle; char initial[512]; } rbx_kb_job;
static volatile int rbx_kb_busy, rbx_kb_ready, rbx_kb_stale, rbx_kb_k;
static int64_t rbx_kb_handle;
static volatile long long rbx_kb_cur, rbx_kb_pend;
static char rbx_kb_text[512], rbx_kb_pend_init[512];
static void *rbx_kb_run(void *arg) {
    rbx_kb_job *j = arg;
    typedef void (*pass_fn)(void *, void *, int64_t, void *, int32_t, int32_t);
    typedef void (*one_fn)(void *, void *, int64_t);
    usleep(150000); // (the game has finished its show call)
    char typed[512];
    int k;
    extern int droid_tool(const char *); // game_settings.c
    if (droid_tool("RbxKbTest")) {
        snprintf(typed, sizeof(typed), "test");
        k = 1;
    } else {
        k = droid_keyboard_ask("Roblox", j->initial, 0, typed, sizeof(typed));
    }
    droid_log("keyboard: the dialog answered %d", k);
    memcpy(rbx_kb_text, typed, sizeof(rbx_kb_text));
    rbx_kb_handle = j->handle;
    rbx_kb_k = k;
    memset(typed, 0, sizeof(typed));
    memset(j, 0, sizeof(*j));
    free(j);
    __sync_synchronize();
    rbx_kb_ready = 1; // (rbx_kb_poll, on the main loop's thread, gives it to Roblox)
    return NULL;
}
void rbx_keyboard_open(long long handle, const char *initial);
// on the host's main loop thread: the answer to Roblox, as its Java keyboard does (RbxKeyboard.k + a + b)
static void rbx_kb_poll(void) {
    if (!rbx_kb_ready) return;
    rbx_kb_ready = 0;
    typedef void (*pass_fn)(void *, void *, int64_t, void *, int32_t, int32_t);
    typedef void (*one_fn)(void *, void *, int64_t);
    typedef void (*sync_fn)(void *, void *, void *, int32_t);
    void *cenv = env;
    void *cls = strdup("com/roblox/engine/jni/NativeGLInterface");
    pass_fn pass = (pass_fn)exported("Java_com_roblox_engine_jni_NativeGLInterface_nativePassText");
    one_fn ret = (one_fn)exported("Java_com_roblox_engine_jni_NativeGLInterface_nativeReturnPressedFromOnScreenKeyboard");
    one_fn rel = (one_fn)exported("Java_com_roblox_engine_jni_NativeGLInterface_nativeReleaseFocus");
    sync_fn sync = (sync_fn)exported("Java_com_roblox_engine_jni_NativeGLInterface_syncTextboxTextAndCursorPosition2");
    if (rbx_kb_stale) {
        droid_log("keyboard: the text box was gone (hideKeyboard): the answer dropped");
    } else if (rbx_kb_k == 1 && pass) {
        int chars = 0;
        for (const unsigned char *p = (const unsigned char *)rbx_kb_text; *p; p++) chars += (*p & 0xC0) != 0x80;
        void *s = jni->NewStringUTF(&jni, rbx_kb_text);
        if (sync) sync(cenv, cls, s, chars);
        pass(cenv, cls, rbx_kb_handle, s, 0, chars);   // as the user typed it
        if (ret) ret(cenv, cls, rbx_kb_handle);         // Enter (RbxKeyboard$b.onEditorAction)
        pass(cenv, cls, rbx_kb_handle, s, 1, chars);   // the final text
        droid_log("keyboard: %d character(s) given to Roblox's text box", chars);
    } else {
        if (rel) rel(cenv, cls, rbx_kb_handle);         // cancelled: the box loses its focus
        droid_log("keyboard: closed without text (%d)", rbx_kb_k);
    }
    memset(rbx_kb_text, 0, sizeof(rbx_kb_text));
    rbx_kb_busy = 0;
    if (rbx_kb_pend && !rbx_kb_stale) { // another text box asked while this one was answered: its keyboard now
        const long long h = rbx_kb_pend;
        rbx_kb_pend = 0;
        rbx_keyboard_open(h, rbx_kb_pend_init);
    }
}
void rbx_keyboard_hidden(void) { rbx_kb_stale = 1; rbx_kb_pend = 0; } // from java_layer.c: NativeGLJavaInterface.hideKeyboard
void rbx_keyboard_open(long long handle, const char *initial) { // from java_layer.c: NativeGLJavaInterface.showKeyboard
    if (__sync_lock_test_and_set(&rbx_kb_busy, 1)) { // one at a time (the engine shows it again at once)
        if (handle != rbx_kb_cur) { // another text box: after this one
            rbx_kb_pend = handle;
            snprintf(rbx_kb_pend_init, sizeof(rbx_kb_pend_init), "%s", initial ? initial : "");
        }
        return;
    }
    rbx_kb_cur = handle;
    rbx_kb_job *j = calloc(1, sizeof(*j));
    pthread_t t;
    if (!j) { rbx_kb_busy = 0; return; }
    rbx_kb_stale = 0;
    j->handle = handle;
    snprintf(j->initial, sizeof(j->initial), "%s", initial ? initial : "");
    droid_log("keyboard: Roblox shows its keyboard for a text box (%zu character(s) of text already there)", strlen(j->initial));
    if (pthread_create(&t, NULL, rbx_kb_run, j) == 0) pthread_detach(t);
    else { free(j); rbx_kb_busy = 0; }
}

// ---- sign-in without Android's WebView: the console's browser confirms Quick Sign-in's code -------------------
static void *rbx_browser_run(void *arg) {
    (void)arg;
#ifndef DROID_PC
    int sceSystemServiceLaunchWebBrowser(const char *uri, void *param);
    extern int droid_import_missing(const char *name); // app_main.c
    if (!droid_import_missing("sceSystemServiceLaunchWebBrowser")) {
        const int rc = sceSystemServiceLaunchWebBrowser("https://www.roblox.com/crossdevicelogin/ConfirmCode", NULL);
        droid_log("roblox: the console's browser opened on Roblox's code-confirmation page -> %#x", (unsigned)rc);
    } else {
        droid_log("roblox: no console browser here");
    }
#endif
    return NULL;
}
static void rbx_open_signin_browser(void) {
    static int64_t last;
    const int64_t t = now_ms_i();
    if (last && t - last < 8000) return; // (a double press)
    last = t;
    pthread_t th;
    if (pthread_create(&th, NULL, rbx_browser_run, NULL) == 0) pthread_detach(th);
}
void rbx_signin_hint(int challenge) { // from android_shim.c: Roblox's own log said which page the app is on
    static int64_t last;
    const int64_t t = now_ms_i();
    if (last && t - last < 25000) return;
    last = t;
    droid_show(challenge
                   ? "Roblox asks for a captcha that this console cannot show here. Go back, choose Quick Sign-in, then press TRIANGLE: the console's browser opens Roblox's code page (password and captcha work there); type the code the TV shows"
                   : "Roblox sign-in: choose Quick Sign-in, then press TRIANGLE to open Roblox's code page in the console's browser (log in there, captcha included) and type the code the TV shows");
}

// ---- the session (cookies) kept between launches ------------------------------------------------------------
void rbx_user_snapshot(long long *id, char *name, size_t nl, char *disp, size_t dl); // java_layer.c
void rbx_user_restore(long long id, const char *name, const char *disp);
static int64_t rbx_session_at, rbx_session_last;
static volatile int rbx_session_state; // 1: save soon, 2: forget
void rbx_session_mark(int logged_in) { rbx_session_state = logged_in ? 1 : 2; }
static void rbx_session_file(char *out, size_t n) { snprintf(out, n, "%s/rbx_session.dat", game_data_dir); }
// the jar in Netscape format (nativeGetCookiesInNetscapeFormat): per cookie its name, domain, path, secure / subdomain flags,
// expiry and the value's LENGTH to the log, never the value
static void rbx_cookie_hosts(const char *when) {
    typedef void *(*get_fn)(void *, void *, void *);
    get_fn get = (get_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeGetCookiesForDomain");
    if (!get) return;
    static const char *const hosts[] = { "users.roblox.com", "apis.roblox.com", "www.roblox.com", "roblox.com", ".roblox.com", "https://users.roblox.com/", NULL };
    for (int h = 0; hosts[h]; h++) {
        void *r = get(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, hosts[h]));
        const char *c = r ? jni->GetStringUTFChars(&jni, r, NULL) : NULL;
        char names[400] = "";
        int n = 0;
        if (c) {
            char *copy = strdup(c), *save = NULL;
            for (char *line = strtok_r(copy, ";\n\r", &save); line; line = strtok_r(NULL, ";\n\r", &save)) {
                while (*line == ' ') line++;
                char *f[8] = { 0 };
                int k = 0;
                for (char *p = line; k < 7;) { // the name is the 6th column (Netscape entries)
                    f[k++] = p;
                    char *tb = strchr(p, '\t');
                    if (!tb) break;
                    *tb = 0;
                    p = tb + 1;
                }
                const char *nm = k >= 6 ? f[5] : "(?)";
                if (strlen(names) + strlen(nm) + 2 < sizeof(names)) { strcat(names, nm); strcat(names, " "); }
                n++;
            }
            free(copy);
        }
        droid_log("roblox: cookies for %s (%s): %d, %zu characters, names: %s", hosts[h], when, n, c ? strlen(c) : (size_t)0, names);
    }
}
// the jar's lines (domain, flag, path, secure, expiry, name, value) as the Java app hands them to the engine: "name=value; name=value"
static void rbx_netscape_to_header(const char *in, char *out, size_t cap) {
    out[0] = 0;
    size_t len = 0;
    char *copy = strdup(in), *save = NULL;
    for (char *line = strtok_r(copy, ";\n\r", &save); line; line = strtok_r(NULL, ";\n\r", &save)) {
        while (*line == ' ') line++;
        char *f[8] = { 0 };
        int k = 0;
        for (char *p = line; k < 7;) {
            f[k++] = p;
            char *tb = strchr(p, '\t');
            if (!tb) break;
            *tb = 0;
            p = tb + 1;
        }
        if (k < 7 || !f[5][0]) continue;
        const int w = snprintf(out + len, cap - len, "%s%s=%s", len ? "; " : "", f[5], f[6]);
        if (w < 0 || (size_t)w >= cap - len) break;
        len += (size_t)w;
    }
    free(copy);
}
static void rbx_cookie_test(void) {
    typedef void (*set_fn)(void *, void *, void *, void *);
    set_fn set = (set_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetMultipleCookies");
    if (!set) return;
    static const char *const forms[] = { "https://www.roblox.com/", "https://www.roblox.com", "https://roblox.com/", ".roblox.com", "www.roblox.com", NULL };
    for (int f = 0; forms[f]; f++) {
        char one[64];
        snprintf(one, sizeof(one), "zdummy%d=v%d; zdummyb%d=w%d", f, f, f, f);
        set(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, forms[f]), jni->NewStringUTF(&jni, one));
        droid_log("roblox: cookie test: set with the url form %d (%s)", f, forms[f]);
    }
    rbx_cookie_hosts("test");
    typedef void *(*get_fn)(void *, void *, void *);
    get_fn get = (get_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeGetCookiesForDomain");
    void *r = get ? get(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, ".roblox.com")) : NULL;
    const char *c = r ? jni->GetStringUTFChars(&jni, r, NULL) : NULL;
    if (c) {
        static char hdr[4096];
        rbx_netscape_to_header(c, hdr, sizeof(hdr));
        int pairs = hdr[0] != 0;
        for (const char *q = hdr; *q; q++) pairs += *q == ';';
        droid_log("roblox: cookie test: the jar's %zu characters became a header line of %zu characters, %d cookies", strlen(c), strlen(hdr), pairs);
        for (char *q = hdr; *q; q++) // a renamed copy: zdummy -> ztrip
            if (!strncmp(q, "zdummy", 6)) memcpy(q, "ztrip_", 6);
        set(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, "https://www.roblox.com/"), jni->NewStringUTF(&jni, hdr));
        rbx_cookie_hosts("after the round trip");
    }
}
static void rbx_cookie_report(const char *when) {
    rbx_cookie_hosts(when);
    typedef void *(*get_fn)(void *, void *, void *);
    get_fn get = (get_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeGetCookiesInNetscapeFormat");
    if (!get) return;
    void *r = get(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, "https://www.roblox.com"));
    const char *c = r ? jni->GetStringUTFChars(&jni, r, NULL) : NULL;
    droid_log("roblox: cookie jar (%s): %zu characters", when, c ? strlen(c) : (size_t)0);
    if (!c) return;
    char *copy = strdup(c), *save = NULL;
    int n = 0;
    for (char *line = strtok_r(copy, "\n", &save); line && n < 24; line = strtok_r(NULL, "\n", &save), n++) {
        char *f[8] = { 0 };
        int k = 0;
        for (char *p = line; k < 7; k++) {
            f[k] = p;
            char *t = strchr(p, '\t');
            if (!t) break;
            *t = 0;
            p = t + 1;
        }
        if (k >= 6)
            droid_log("roblox: cookie: name %s domain %s subdomains %s path %s secure %s expires %s value %zu chars", f[5], f[0], f[1], f[2], f[3],
                      f[4], f[6] ? strlen(f[6]) : (size_t)0);
        else
            droid_log("roblox: cookie line of %zu characters in %d fields", strlen(line), k + 1);
    }
    free(copy);
}
static void rbx_session_save(void) {
    rbx_cookie_report("before the save");
    typedef void *(*get_fn)(void *, void *, void *);
    get_fn get = (get_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeGetCookiesForDomain");
    if (!get) return;
    void *cls = strdup("com/roblox/engine/jni/NativeSettingsInterface");
    static const char *const doms[] = { ".roblox.com", "roblox.com", "www.roblox.com", "https://www.roblox.com", NULL };
    static char best[12288];
    char lens[96] = "";
    best[0] = 0;
    for (int d = 0; doms[d]; d++) {
        void *r = get(env, cls, jni->NewStringUTF(&jni, doms[d]));
        const char *c = r ? jni->GetStringUTFChars(&jni, r, NULL) : NULL;
        const size_t l = c ? strlen(c) : 0;
        char t[24];
        snprintf(t, sizeof(t), " %zu", l);
        strncat(lens, t, sizeof(lens) - strlen(lens) - 1);
        if (c && l > strlen(best) && l < sizeof(best)) snprintf(best, sizeof(best), "%s", c);
    }
    long long id;
    char name[96], disp[96], path[512];
    rbx_user_snapshot(&id, name, sizeof(name), disp, sizeof(disp));
    rbx_session_file(path, sizeof(path));
    if (!best[0]) {
        droid_log("roblox: session: no cookies to keep (lengths by domain:%s)", lens);
        return;
    }
    static char header[12288];
    rbx_netscape_to_header(best, header, sizeof(header));
    snprintf(best, sizeof(best), "%s", header);
    memset(header, 0, sizeof(header));
    if (!best[0]) {
        droid_log("roblox: session: the jar has no cookie lines to keep");
        return;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        char head[400];
        int hn = snprintf(head, sizeof(head), "%lld\n%s\n%s\n", id, name, disp);
        if (write(fd, head, (size_t)hn) < 0 || write(fd, best, strlen(best)) < 0) droid_log("roblox: session: write failed");
        close(fd);
    }
    droid_log("roblox: session kept: %zu characters of cookies (lengths by domain:%s)", strlen(best), lens);
    memset(best, 0, sizeof(best));
}
static void rbx_session_restore(void) {
    char path[512];
    rbx_session_file(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;
    static char cookies[12288];
    char l1[64] = "", name[96] = "", disp[96] = "";
    if (fgets(l1, sizeof(l1), f) && fgets(name, sizeof(name), f) && fgets(disp, sizeof(disp), f) &&
        fgets(cookies, sizeof(cookies), f)) {
        name[strcspn(name, "\r\n")] = 0;
        disp[strcspn(disp, "\r\n")] = 0;
        cookies[strcspn(cookies, "\r\n")] = 0;
        typedef void (*set_fn)(void *, void *, void *, void *);
        set_fn set = (set_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetMultipleCookies");
        if (set && cookies[0]) {
            // as the Java app: bh.b1.g() = "https://" + "www.roblox.com/", the WebView's "name=value; name=value"
            set(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, "https://www.roblox.com/"),
                jni->NewStringUTF(&jni, cookies));
            rbx_user_restore(strtoll(l1, NULL, 10), name, disp);
            droid_log("roblox: session restored: %zu characters of cookies given to the engine", strlen(cookies));
            rbx_cookie_report("after the restore");
            {   // what the engine's jar holds now (its length only)
                typedef void *(*get_fn)(void *, void *, void *);
                get_fn get = (get_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeGetCookiesForDomain");
                void *r = get ? get(env, strdup("com/roblox/engine/jni/NativeSettingsInterface"), jni->NewStringUTF(&jni, ".roblox.com")) : NULL;
                const char *c = r ? jni->GetStringUTFChars(&jni, r, NULL) : NULL;
                droid_log("roblox: the engine's cookie jar holds %zu characters after the restore", c ? strlen(c) : (size_t)0);
            }
        }
    }
    memset(cookies, 0, sizeof(cookies));
    fclose(f);
}
static void rbx_session_poll(void) {
    const int64_t t = now_ms_i();
    if (rbx_session_state == 1) {
        rbx_session_state = 0;
        rbx_session_at = t + 2500; // (the login's answer has set its cookies by then)
    } else if (rbx_session_state == 2) {
        char path[512];
        rbx_session_state = 0;
        rbx_session_at = rbx_session_last = 0;
        rbx_session_file(path, sizeof(path));
        unlink(path);
        droid_log("roblox: session forgotten");
    }
    if (rbx_session_at && t >= rbx_session_at) {
        rbx_session_at = 0;
        rbx_session_last = t;
        rbx_session_save();
    } else if (rbx_session_last && t - rbx_session_last > 120000) { // (the cookies change: again every 2 minutes)
        rbx_session_last = t;
        rbx_session_save();
    }
}

// Version-guarded NativeInputInterface offsets for Roblox 2.748.1527 (libroblox.so).
static uint64_t rbx_lua_dm;
static int rbx_in_exp;
static int rbx_inp_offsets_ok(void) {
    static int ok = -1;
    if (ok < 0 && game) {
        void *sym = so_sym(game, "Java_com_roblox_engine_jni_NativeInputInterface_nativeGamepadButtonEvent");
        ok = sym && (uint64_t)(uintptr_t)sym == game->bias + 0x29c4030ull;
    }
    return ok == 1;
}
static void rbx_capture_lua_dm(void) {
    if (rbx_lua_dm || rbx_in_exp || !rbx_inp_offsets_ok()) return;
    const uintptr_t inp = (uintptr_t)(game->bias + 0x6ae2dd0ull);
    const uint64_t dm = *(const uint64_t *)(inp + 0x1360);
    if (dm && *(const uint32_t *)(dm + 0x520) == 4) {
        rbx_lua_dm = dm;
        droid_log("roblox: captured LuaApp DataModel %#llx (type=4)", (unsigned long long)rbx_lua_dm);
    }
}
static void rbx_input_diag(const char *tag) {
    if (!rbx_inp_offsets_ok()) return;
    const uintptr_t inp = (uintptr_t)(game->bias + 0x6ae2dd0ull);
    const uintptr_t inp3 = (uintptr_t)(game->bias + 0x6ae7fd0ull);
    const uint64_t dm = *(const uint64_t *)(inp + 0x1360);
    const uint64_t dm3 = *(const uint64_t *)(inp3 + 0x1360);
    const uint64_t sig_gp = *(const uint64_t *)(inp + 0x1228);
    const uint64_t gp_head = sig_gp ? *(const uint64_t *)(sig_gp + 0x8) : 0;
    const uint64_t sig_touch = *(const uint64_t *)(inp + 0x12a0);
    const uint64_t touch_head = sig_touch ? *(const uint64_t *)(sig_touch + 0x8) : 0;
    const uint64_t c1310 = *(const uint64_t *)(inp + 0x1310);
    const uint64_t c1318 = *(const uint64_t *)(inp + 0x1318);
    const uint64_t c1348 = *(const uint64_t *)(inp + 0x1348);
    const uint32_t dm_type = dm ? *(const uint32_t *)(dm + 0x520) : 0;
    droid_log("roblox: input-diag[%s] dm=%#llx(type=%u) lua=%#llx dm3=%#llx gp=%#llx(h=%#llx) touch=%#llx(h=%#llx) c=%#llx/%#llx/%#llx mode=%d up=%d",
              tag, (unsigned long long)dm, dm_type, (unsigned long long)rbx_lua_dm, (unsigned long long)dm3,
              (unsigned long long)sig_gp, (unsigned long long)gp_head,
              (unsigned long long)sig_touch, (unsigned long long)touch_head,
              (unsigned long long)c1310, (unsigned long long)c1318, (unsigned long long)c1348,
              rbx_gp_mode, rbx_gp_up);
}
static void rbx_rebind_input_to_luaapp(const char *tag) {
    if (!rbx_inp_offsets_ok() || !rbx_lua_dm) return;
    const uintptr_t inp = (uintptr_t)(game->bias + 0x6ae2dd0ull);
    const uint64_t cur_dm = *(const uint64_t *)(inp + 0x1360);
    if (cur_dm == rbx_lua_dm) return;
    if (*(const uint32_t *)(rbx_lua_dm + 0x520) != 4) {
        droid_log("roblox: skip rebind[%s]: saved LuaApp DM %#llx no longer type 4", tag, (unsigned long long)rbx_lua_dm);
        return;
    }
    const uint64_t set_dm_fn = game->bias + 0x21b82acull;
    const uint64_t xr[2] = { (uint64_t)inp, rbx_lua_dm };
    int ok = 0;
    arm_call_full(set_dm_fn, xr, 2, NULL, 0, NULL, 0, &ok);
    droid_log("roblox: setInputDataModel[%s] %#llx -> %#llx (ok=%d)", tag,
              (unsigned long long)cur_dm, (unsigned long long)rbx_lua_dm, ok);
    rbx_input_diag(tag);
}
static void rbx_send_app_input_focused(void) {
    if (!rbx_gl_cls || !rbx_send_event_fn) return;
    static void *s_app_input, *s_empty, *s_focused;
    if (!s_app_input) s_app_input = jni->NewStringUTF(&jni, "AppInput");
    if (!s_empty) s_empty = jni->NewStringUTF(&jni, "");
    if (!s_focused) s_focused = jni->NewStringUTF(&jni, "Focused");
    const uint64_t xr[5] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_gl_cls,
                             (uint64_t)(uintptr_t)s_app_input, (uint64_t)(uintptr_t)s_empty, (uint64_t)(uintptr_t)s_focused };
    rbx_call(rbx_send_event_fn, xr, 5, NULL, 0);
}

static int rbx_leave_stage; // 0: idle, 1: +350ms rebind, 2: +1800ms verify/rebind
static int64_t rbx_leave_at;
void rbx_on_game_did_leave(void) {
    __atomic_store_n(&rbx_in_exp, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&rbx_leave_at, now_ms_i(), __ATOMIC_RELAXED);
    __atomic_store_n(&rbx_leave_stage, 1, __ATOMIC_RELEASE);
    rbx_diag_post_leave_btns = 0;
    rbx_diag_post_leave_touches = 0;
    rbx_webview_reset_ui();
    droid_log("roblox: gameDidLeave -> scheduling NativeInputInterface DataModel rebind");
}
void rbx_on_experience_start(void) {
    rbx_capture_lua_dm();
    __atomic_store_n(&rbx_in_exp, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&rbx_leave_stage, 0, __ATOMIC_RELEASE);
    rbx_diag_post_leave_btns = 0;
    rbx_diag_post_leave_touches = 0;
    rbx_input_diag("on-exp-start");
}
static void rbx_leave_poll(void) {
    if (!rbx_lua_dm && !__atomic_load_n(&rbx_in_exp, __ATOMIC_ACQUIRE)) rbx_capture_lua_dm();
    const int stage = __atomic_load_n(&rbx_leave_stage, __ATOMIC_ACQUIRE);
    if (!stage) return;
    const int64_t dt = now_ms_i() - __atomic_load_n(&rbx_leave_at, __ATOMIC_RELAXED);
    if (stage == 1 && dt >= 350) {
        __atomic_store_n(&rbx_leave_stage, 2, __ATOMIC_RELEASE);
        rbx_gp_release_all();
        rbx_rebind_input_to_luaapp("post-leave-rebind");
        if (rbx_set_bg_fn && rbx_gl_cls) {
            static void *s_asma;
            if (!s_asma) s_asma = jni->NewStringUTF(&jni, "ASMA.start");
            const uint64_t xr[4] = { (uint64_t)(uintptr_t)env, (uint64_t)(uintptr_t)rbx_gl_cls, 0, (uint64_t)(uintptr_t)s_asma };
            rbx_call(rbx_set_bg_fn, xr, 4, NULL, 0);
        }
        rbx_send_app_input_focused();
        if (rbx_gp_mode) rbx_gp_connect();
    } else if (stage == 2 && dt >= 1800) {
        __atomic_store_n(&rbx_leave_stage, 0, __ATOMIC_RELEASE);
        rbx_rebind_input_to_luaapp("post-leave-verify");
        rbx_send_app_input_focused();
        rbx_input_diag("post-leave-1800ms");
    }
}

static void rbx_boot(void *env_, void *surface_, void *(*exp)(const char *)) {
    typedef int32_t (*settings_fn)(void *, void *, void *, void *, void *);
    typedef void (*v0_fn)(void *, void *);
    typedef void (*v1_fn)(void *, void *, void *);
    void *cls = strdup("com/roblox/engine/jni/NativeGLInterface");
    rbx_gl_cls = cls;
    ga_surface_obj = surface_;
    rbx_in_cls = strdup("com/roblox/engine/jni/NativeInputInterface");
    rbx_in_touch_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_engine_jni_NativeInputInterface_nativePassInput");
    rbx_in_mmove_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMouseMove");
    rbx_in_mbtn_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_engine_jni_NativeInputInterface_nativePassMouseButton");
    rbx_set_bg_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_engine_jni_NativeGLInterface_setTaskSchedulerBackgroundMode");
    rbx_send_event_fn = (uint64_t)(uintptr_t)so_sym(game, "Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2SendAppEventOnGameLoaded");
    droid_log("roblox: input natives nativePassInput %s, nativePassMouseMove %s", rbx_in_touch_fn ? "found" : "MISSING",
              rbx_in_mmove_fn ? "found" : "MISSING");
    char *json = rbx_client_settings();
    settings_fn init_settings = (settings_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeInitClientSettings");
    if (json && init_settings) {
        int32_t r = init_settings(env_, cls, jni->NewStringUTF(&jni, json), NULL, jni->NewStringUTF(&jni, "GoogleAndroidApp"));
        droid_log("roblox: nativeInitClientSettings -> %d", r);
    }
    free(json);
    {
        void *java_rbx_empty_list(void);
        v1_fn prev_exit = (v1_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeSetAppPreviousExitReasons");
        v1_fn post_settings = (v1_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativePostClientSettingsLoadedInitialization3");
        if (prev_exit) prev_exit(env_, cls, java_rbx_empty_list());
        droid_log("roblox: nativeSetAppPreviousExitReasons(empty) %s", prev_exit ? "done" : "MISSING");
        if (post_settings) post_settings(env_, cls, java_rbx_empty_list());
        droid_log("roblox: nativePostClientSettingsLoadedInitialization3(empty) %s", post_settings ? "done" : "MISSING");
    }
    v0_fn global_init = (v0_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeGameGlobalInit");
    v0_fn adapter_init = (v0_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeUpdateAdapterInit");
    v1_fn init_params = (v1_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2InitWithParams");
    v1_fn start_app = (v1_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2StartAppWithParams");
    v0_fn start_lua = (v0_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeStartLuaAppDM");
    if (global_init) global_init(env_, cls);
    droid_log("roblox: nativeGameGlobalInit done");
    if (adapter_init) adapter_init(env_, cls);
    droid_log("roblox: nativeUpdateAdapterInit done");
    if (init_params) init_params(env_, cls, strdup("com/roblox/engine/jni/autovalue/InitParams"));
    droid_log("roblox: nativeAppBridgeV2InitWithParams done");
    {   // NativeHelper.t0 / onDisplayChanged: the display's refresh rate (the engine paces its frames by it; 0 = never)
        void *fn = so_sym(game, "Java_com_roblox_engine_jni_NativeGLInterface_nativePassCurrentDisplayRefreshRate");
        if (fn) {
            uint64_t x[2] = { (uint64_t)(uintptr_t)env_, (uint64_t)(uintptr_t)cls };
            float f[1] = { 60.0f };
            int ok = 0;
            arm_call_full((uint64_t)(uintptr_t)fn, x, 2, f, 1, NULL, 0, &ok);
            droid_log("roblox: nativePassCurrentDisplayRefreshRate(60) %s", ok ? "done" : "failed");
        }
    }
    typedef void (*bg_fn)(void *, void *, int32_t, void *);
    bg_fn set_bg = (bg_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_setTaskSchedulerBackgroundMode");
    if (set_bg) set_bg(env_, cls, 0, jni->NewStringUTF(&jni, "ASMA.start")); // ei/f.z(): the engine's scheduler runs
    droid_log("roblox: task scheduler out of background mode");
    if (start_app) start_app(env_, cls, strdup("com/roblox/engine/jni/autovalue/StartAppParams"));
    droid_log("roblox: nativeAppBridgeV2StartAppWithParams done");
    if (start_lua) start_lua(env_, cls);
    droid_log("roblox: nativeAppBridgeStartLuaAppDM done");
    {   // ei/f.I: the window handle and its size (what GameActivity's surfaceChanged gives the app shell)
        typedef void (*upd_fn)(void *, void *, void *, void *);
        void *java_rbx_platform_params(void);
        upd_fn upd = (upd_fn)exp("Java_com_roblox_engine_jni_NativeGLInterface_nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams");
        if (upd) upd(env_, cls, surface_, java_rbx_platform_params());
        droid_log("roblox: nativeAppBridgeV2UpdateSurfaceAppWithPlatformParams done");
    }
}

void gameactivity_run(so_module *mod, void (*poll)(void (*)(const droid_input_event *))) {
    game = mod;
    extern int droid_x86_game; // X86Native: arm_jni_env is the x86 table with the same checks
    env = mod->arm64 || droid_x86_game ? arm_jni_env() : (void *)&jni;
    void *vm = mod->arm64 || droid_x86_game ? arm_java_vm() : (void *)&jvm;
    mkdir(APP0 "/data", 0777);
    // System.loadLibrary: JNI_OnLoad first (GameActivity and King register their natives there)
    void *onload = so_sym(mod, "JNI_OnLoad");
    if (onload) {
        typedef jint (*onload_fn)(void *, void *);
        void *fn = mod->arm64 ? arm_callback((uint64_t)onload) : onload;
        droid_log("gameactivity: JNI_OnLoad = %#x", ((onload_fn)fn)(vm, NULL));
    }
    const int roblox = so_sym(mod, RBX "nativeSetAssetPath") != NULL;
    if (roblox) {
        extern int droid_tool(const char *name); // game_settings.c
        rbx_gp_mode = !droid_tool("RbxCursorPad");
        droid_log("roblox: the pad starts as a %s (hold the touchpad click 0.6 s to switch)", rbx_gp_mode ? "gamepad" : "cursor");
    }
    void *activity = strdup(roblox ? "com/roblox/client/startup/MainGameActivity" : "com/king/candycrushsaga/CandyCrushSagaActivity");
    if (roblox) {
        // MainGameActivity before GameActivity.onCreate: the assets' folder, the flag cache switch, the
        // start parameters (InitParams: its getters are answered by the Java layer; unknown ones 0 / null)
        snprintf(rbx_assets, sizeof(rbx_assets), "%s/app_assets", game_dir);
        mkdir(rbx_assets, 0777);
        apk_each("assets/", rbx_unpack_one, NULL);
        droid_log("roblox: assets in %s (%d files, %d failed)", rbx_assets, rbx_files, rbx_failed);
        {   // Application.onCreate's native settings (bh/b1.X0 / U0 / V0 of the app's dex)
            void *scls = strdup("com/roblox/engine/jni/NativeSettingsInterface");
            typedef void (*s1_fn)(void *, void *, void *);
            typedef void (*s2_fn)(void *, void *, void *, void *);
            typedef void (*sl_fn)(void *, void *, void *, int64_t);
            typedef void (*s0_fn)(void *, void *);
            char cdir[420], fdir[420];
            // (the data folder: out of the app's folder, which an update of the app replaces)
            snprintf(cdir, sizeof(cdir), "%s/cache", game_data_dir);
            snprintf(fdir, sizeof(fdir), "%s/files", game_data_dir);
            mkdir(cdir, 0777);
            mkdir(fdir, 0777);
#define NS(name) exported("Java_com_roblox_engine_jni_NativeSettingsInterface_" name)
            s1_fn f1;
            s2_fn f2;
            sl_fn fl;
            s0_fn f0;
            if ((f1 = (s1_fn)NS("nativeSetExceptionReasonFilename"))) f1(env, scls, jni->NewStringUTF(&jni, "exception_reason.txt"));
            if ((f2 = (s2_fn)NS("nativeSetBaseUrl")))
                f2(env, scls, jni->NewStringUTF(&jni, "https://www.roblox.com"), jni->NewStringUTF(&jni, "https://api.roblox.com"));
            if ((f1 = (s1_fn)NS("nativeSetRobloxChannel"))) f1(env, scls, jni->NewStringUTF(&jni, ""));
            if ((f1 = (s1_fn)NS("nativeOverrideChannelPlatformName"))) f1(env, scls, jni->NewStringUTF(&jni, "GoogleAndroidApp"));
            if ((f1 = (s1_fn)NS("nativeSetCacheDirectory"))) f1(env, scls, jni->NewStringUTF(&jni, cdir));
            if ((f1 = (s1_fn)NS("nativeSetFilesDirectory"))) f1(env, scls, jni->NewStringUTF(&jni, fdir));
            if ((f1 = (s1_fn)NS("nativeSetExternalDirectory"))) f1(env, scls, jni->NewStringUTF(&jni, fdir));
            if ((f2 = (s2_fn)NS("nativeSetBaseDataDirectories"))) f2(env, scls, jni->NewStringUTF(&jni, fdir), jni->NewStringUTF(&jni, ""));
            if ((f0 = (s0_fn)NS("nativeInitFastLog"))) f0(env, scls);
            { // the APK's own version (a player's file may be newer than the one this was made with)
                extern const char *droid_version_name; // app_main.c: the APK's versionName
                const char *v = droid_version_name && droid_version_name[0] ? droid_version_name : "2.748.1527";
                if ((f1 = (s1_fn)NS("nativeSetRobloxVersion"))) f1(env, scls, jni->NewStringUTF(&jni, v));
            }
            if ((fl = (sl_fn)NS("nativeSetHttpClientProxy"))) fl(env, scls, jni->NewStringUTF(&jni, ""), 0); // (http.proxyHost "", port 0)
#undef NS
            rbx_session_restore();
            droid_log("roblox: NativeSettingsInterface base url, channel, version, folders set (as Application.onCreate does)");
        }
        void *cls = strdup("com/roblox/client/startup/MainGameActivity");
        typedef void (*str_fn)(void *, void *, void *);
        typedef void (*bool_fn)(void *, void *, int32_t);
        str_fn set_path = (str_fn)exported(RBX "nativeSetAssetPath");
        bool_fn flag_cache = (bool_fn)exported(RBX "nativeEnableVersionBFlagCache");
        str_fn init_params = (str_fn)exported(RBX "nativeAppBridgeSetInitParams");
        snprintf(rbx_content, sizeof(rbx_content), "%s/content", rbx_assets);
        mkdir(rbx_content, 0777);
        if (set_path) set_path(env, cls, jni->NewStringUTF(&jni, rbx_content));
        droid_log("roblox: nativeSetAssetPath done");
        if (flag_cache) flag_cache(env, cls, 0);
        droid_log("roblox: nativeEnableVersionBFlagCache(false) done");
        {   // J2: the device's parameters first (memory, screen, build), then the InitParams
            void *java_rbx_device_params(void);
            void *ncls = strdup("com/roblox/engine/jni/NativeSettingsInterface");
            str_fn set_device = (str_fn)exported("Java_com_roblox_engine_jni_NativeSettingsInterface_nativeSetDeviceInfo");
            if (set_device) set_device(env, ncls, java_rbx_device_params());
            droid_log("roblox: nativeSetDeviceInfo done");
        }
        rbx_init_params = init_params, rbx_init_cls = cls; // (sent once its NativeEngine exists: below)
    }
    void *assets = strdup("android/content/res/AssetManager");
    void *options = strdup("com/king/core/GameView$InitializationOptions"); // its fields read as 0: false, false
    void *native_app = strdup("com/king/core/gameactivity/NativeApplication");
    void *config = strdup("android/content/res/Configuration");
    void *surface = strdup("android/view/Surface");

    // CandyCrushSagaActivity.onCreate: PlatformProxy.createNativeInstance(this)
    typedef int64_t (*create_instance_fn)(void *, void *, void *);
    create_instance_fn create_instance = roblox ? NULL : (create_instance_fn)exported("Java_com_king_candycrushsaga_PlatformProxy_createNativeInstance");
    int64_t proxy = 0;
    if (create_instance) {
        proxy = create_instance(env, strdup("com/king/candycrushsaga/PlatformProxy"), activity);
        droid_log("gameactivity: PlatformProxy.createNativeInstance -> %#llx", (unsigned long long)proxy);
    }
    // EngineActivity.onCreateImpl: new NativeApplication().create(proxy, options, version, assets)
    typedef void (*app_create_fn)(void *, void *, int64_t, void *, void *, void *);
    app_create_fn app_create = roblox ? NULL : (app_create_fn)exported("Java_com_king_core_gameactivity_NativeApplication_create");
    if (app_create) {
        extern const char *droid_version_name; // app_main.c: the APK's versionName
        app_create(env, native_app, proxy, options, jni->NewStringUTF(&jni, droid_version_name ? droid_version_name : "1.0"),
                   assets);
        droid_log("gameactivity: NativeApplication.create done");
    }
    // GameActivity.onCreate: initializeNativeCode(filesDir, obbDir, externalFilesDir, assets, state, config)
    typedef int64_t (*init_fn)(void *, void *, void *, void *, void *, void *, void *, void *);
    init_fn init = (init_fn)exported(GA "initializeNativeCode");
    if (!init) return;
    char files[400];
    snprintf(files, sizeof(files), "%s/files", game_data_dir);
    mkdir(files, 0777);
    void *jfiles = jni->NewStringUTF(&jni, files), *jdir = jni->NewStringUTF(&jni, game_dir);
    extern int arm_big_stack_next; // arm_cpu.cpp: the app thread it starts draws (shader compiles)
    arm_big_stack_next = 1;
    const int64_t handle = init(env, activity, jfiles, jdir, jfiles, assets, NULL, config);
    arm_big_stack_next = 0;
    droid_log("gameactivity: initializeNativeCode -> %#llx", (unsigned long long)handle);
    if (!handle) return;
    // the lifecycle, as GameActivity's onStart / onResume / surfaceCreated / surfaceChanged /
    // onWindowFocusChanged pass it on
    typedef void (*h_fn)(void *, void *, int64_t);
    typedef void (*h_obj_fn)(void *, void *, int64_t, void *);
    typedef void (*h_changed_fn)(void *, void *, int64_t, void *, int32_t, int32_t, int32_t);
    typedef void (*h_bool_fn)(void *, void *, int64_t, int32_t);
    h_fn on_start = (h_fn)registered("onStartNative"), on_resume = (h_fn)registered("onResumeNative");
    h_obj_fn on_surface = (h_obj_fn)registered("onSurfaceCreatedNative");
    h_changed_fn on_changed = (h_changed_fn)registered("onSurfaceChangedNative");
    h_bool_fn on_focus = (h_bool_fn)registered("onWindowFocusChangedNative");
    if (on_start) on_start(env, activity, handle);
    if (on_resume) on_resume(env, activity, handle);
    droid_window *w = activity_window();
    if (on_surface) on_surface(env, activity, handle, surface);
    if (on_changed) on_changed(env, activity, handle, surface, 1, w ? w->width : 1920, w ? w->height : 1080); // RGBA_8888
    if (on_focus) on_focus(env, activity, handle, 1);
    droid_log("gameactivity: started, resumed, surface %dx%d, focus: the game's thread runs it",
              w ? w->width : 1920, w ? w->height : 1080);
    if (roblox && rbx_init_params) {
        // InitParams once android_main has made its NativeEngine (as on a phone, where onCreate sends them after
        // GameActivity's thread starts). Sent before it, they were dropped ("nativeEngine is not created!"):
        // setEngineSettings never ran, the engine stayed in state 2 and android_main slept until an event -
        // the Home at 1 fps until the pad was touched (2026-12-14).
        for (int i = 0; i < 400 && !rbx_engine_up; i++) sceKernelUsleep(5000);
        rbx_init_params(env, rbx_init_cls, strdup("com/roblox/engine/jni/autovalue/InitParams"));
        droid_log("roblox: nativeAppBridgeSetInitParams done (engine %s)", rbx_engine_up ? "made" : "not seen in 2 s");
    }
    if (roblox) rbx_boot(env, surface, exported);
    ga_activity = activity;
    ga_handle = handle;
    touch_fn = guest_of(registered("onTouchEventNative"));
    rbx_on_focus_fn = on_focus ? guest_of(on_focus) : 0;
    // Keep test-file polling off the controller thread on external storage.
    pthread_t watcher;
    int watch = roblox && !pthread_create(&watcher, NULL, tap_watch, NULL);
    if (watch) pthread_detach(watcher);
    // the touches, 120 times a second; every 20 s for the first 2 minutes: what every thread is doing
    for (int s = 1;; s++) {
        sceKernelUsleep(1000000 / 120);
        if (poll) poll(ga_input);
        cursor_tick();
        tap_tick(watch ? __atomic_exchange_n(&tap_ready, 0, __ATOMIC_ACQUIRE) : s % 30 == 0);
        if (roblox) rbx_kb_poll();
        if (roblox) rbx_session_poll();
        if (roblox) rbx_leave_poll();
        if (roblox && s > 120 * 20 && s < 120 * 30 && s % 4 == 0 && droid_tool("RbxJiggle")) { // does input make it draw?
            static int ph;
            ph ^= 1;
            rbx_mouse_move(700.0f + 3 * ph, 700.0f, ph ? 3.0f : -3.0f, 0);
        }
        if (roblox && s % 120 == 0) rbx_idle_throttle_off();
        if (roblox && s == 120 * 14 && droid_tool("RbxCookieTest")) rbx_cookie_test();
        if (roblox && droid_tool("RbxPadTest") && s >= 120 * 20 && s <= 120 * 30 + 1) {
            droid_input_event t;
            memset(&t, 0, sizeof(t));
            if (s == 120 * 20) { t.type = 1; t.keycode = 96; t.action = 0; ga_input(&t); }
            if (s == 120 * 20 + 24) { t.type = 1; t.keycode = 96; t.action = 1; ga_input(&t); }
            if (s == 120 * 22) { t.type = 2; t.axes[0] = 0.8f; t.axes[1] = -0.5f; t.axes[18] = 1.0f; ga_input(&t); }
            if (s == 120 * 24) { t.type = 2; ga_input(&t); }
            if (s == 120 * 26) { t.type = 1; t.keycode = 109; t.action = 0; ga_input(&t); }
            if (s == 120 * 26 + 12) { t.type = 1; t.keycode = 109; t.action = 1; ga_input(&t); }
            if (s == 120 * 28) { t.type = 1; t.keycode = 97; t.action = 0; ga_input(&t); }
            if (s == 120 * 28 + 12) { t.type = 1; t.keycode = 97; t.action = 1; ga_input(&t); }
        }
        if (roblox && s > 120 * 16 && s < 120 * 26 && droid_tool("RbxCursorSweep")) {
            extern float droid_cursor_x, droid_cursor_y;
            droid_cursor_x = 300.0f + (float)((s * 5) % 1200);
            droid_cursor_y = 800.0f;
            cursor_used_ms = now_ms_i();
        }
        if (roblox && droid_tool("RbxAutoTap")) { // a tap on "Sign In" (960,518) at 36 s in
            if (s == 120 * 36) touch(0, 1, 960, 518);
            if (s == 120 * 36 + 18) touch(0, 0, 960, 518);
            if (s == 120 * 44) touch(0, 1, 960, 430);
            if (s == 120 * 44 + 18) touch(0, 0, 960, 430);
            if (droid_tool("RbxAutoTapQuick")) {
                if (s == 120 * 48) touch(0, 1, 960, 648);
                if (s == 120 * 48 + 18) touch(0, 0, 960, 648);
            }
        }
        if (roblox && s == 120 * 25 && droid_tool("RbxResend")) { // 25 s in (extern int droid_tool: game_settings.c)
            if (on_changed) on_changed(env, activity, handle, surface, 1, w ? w->width : 1920, w ? w->height : 1080);
            if (on_focus) on_focus(env, activity, handle, 1);
            if (on_resume) on_resume(env, activity, handle);
            droid_log("roblox: window events sent again (RbxResend)");
        }
        extern int droid_x86_game;
        if (!droid_x86_game && s % 2400 == 0 && s <= 14400) {
            droid_log("gameactivity: %d s in: what every thread is doing:", s / 120);
            arm_threads_report();
        }
    }
}
