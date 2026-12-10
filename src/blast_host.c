// blast_host.c — the Java side of an EA "Blast" Android game, played by us: what
// com.ea.blast.MainActivity / MainView / AndroidRenderer / MotionEventAndroid do on a phone, and
// the game activity's own onCreate (Plants vs. Zombies FREE: PvZActivity).
//
// From the game's Java (PvZ 3.19.0, decompiled 2026-11-27):
//   static: System.loadLibrary("c++_shared"), ("Nimble"), ("pvz")   (Nimble's JNI_OnLoad:
//           arm_modules.c, EARLY_ONLOAD_GAMES; the game's own: here)
//   MainActivity.onCreate: EAThread.Init(), EAIO.StartupNativeImpl(assets, dataDir, filesDir,
//           externalStorage, cacheDir), StorageDirectory.StartupNativeImpl(), NativeOnCreate(),
//           then MainView (GLSurfaceView, GLES 2, depth 24)
//   PvZActivity.onCreate (after super): rwfilesystem.StartupNativeImpl(assets, dataDir, filesDir,
//           externalStorage), onPVZCreate(activity), obbFilePath("main.0.<package>.obb"),
//           nativeOnGetVersionName / UserId / Country / Currency
//   onResume: NativeOnResume(hasFocus); AndroidRenderer: NativeOnSurfaceCreated(),
//           NativeOnSurfaceChanged(w, h), NativeOnDrawFrame() each frame
//   touches: TouchSurfaceAndroid.NativeOnPointerEvent(action, device, pointerId, x, y), the ids
//           asked of the game (NativeGetIdRawPointerDown ..., ModuleCatalog's device ids)
// The game-activity natives are looked up by suffix (Java_<its package>_<Activity>_onPVZCreate):
// another Blast game has another class name.

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "FalsoJNI.h"
#include "android_shim.h"
#include "arm_cpu.h"
#include "arm_modules.h"
#include "blast_host.h"
#include "game_settings.h"
#include "java_layer.h"
#include "keymap.h"
#include "native_activity.h"

#define BLAST "Java_com_ea_blast_"
#define SCREEN_W 1920.0f
#define SCREEN_H 1080.0f

typedef void *(*egl_get_display_fn)(void *);
typedef unsigned (*egl_initialize_fn)(void *, int *, int *);
typedef unsigned (*egl_choose_config_fn)(void *, const int *, void **, int, int *);
typedef void *(*egl_create_surface_fn)(void *, void *, void *, const int *);
typedef void *(*egl_create_context_fn)(void *, void *, void *, const int *);
typedef unsigned (*egl_make_current_fn)(void *, void *, void *, void *);
typedef unsigned (*egl_swap_fn)(void *, void *);

typedef void (*v_fn)(void *, void *);
typedef void (*v_i_fn)(void *, void *, int32_t);
typedef void (*v_z_fn)(void *, void *, uint8_t);
typedef void (*v_ii_fn)(void *, void *, int32_t, int32_t);
typedef void (*v_o_fn)(void *, void *, void *);
typedef int32_t (*i_fn)(void *, void *);
typedef void (*eaio_fn)(void *, void *, void *, void *, void *, void *, void *);
typedef void (*rwfs_fn)(void *, void *, void *, void *, void *, void *);
typedef void (*pointer_fn)(void *, void *, int32_t, int32_t, int32_t, float, float);

static struct {
    v_fn ea_thread_init, storage_startup, on_create, surface_created, draw_frame;
    eaio_fn eaio_startup;
    rwfs_fn rwfs_startup;
    v_ii_fn surface_changed;
    v_z_fn on_resume, focus_changed;
    v_fn on_back;
    v_o_fn game_create, obb_path, version_name, user_id, country, currency;
    pointer_fn pointer;
    int id_down, id_move, id_up, touch_screen;
} bl;

static void *env, *activity, *renderer_obj, *touch_class;
static so_module *game;
static blast_poll_fn poll_input;

int blast_detect(so_module *mod) { return so_sym(mod, BLAST "AndroidRenderer_NativeOnDrawFrame") != NULL; }

static void *native(const char *full) {
    void *p = so_sym(game, full);
    if (!p) droid_log("blast: %s not found", full);
    return p ? arm_callback((uint64_t)(uintptr_t)p) : NULL;
}

// the game activity's own natives: Java_<package, JNI-mangled>_<Activity>_<name>. The activity's
// class isn't known here: the names EA's Blast games use are tried in turn.
extern const char *java_package; // jni_impl.c
static void *game_native(const char *name) {
    static const char *const activities[] = { "PvZActivity", "GameActivity", "MainActivity", "BlastActivity" };
    char pkg[160] = "", full[320];
    size_t o = 0;
    for (const char *p = java_package ? java_package : ""; *p && o + 3 < sizeof(pkg); p++) {
        if (*p == '.') pkg[o++] = '_';
        else if (*p == '_') pkg[o++] = '_', pkg[o++] = '1'; // JNI: '_' is "_1"
        else pkg[o++] = *p;
    }
    pkg[o] = 0;
    for (size_t i = 0; i < sizeof(activities) / sizeof(activities[0]); i++) {
        snprintf(full, sizeof(full), "Java_%s_%s_%s", pkg, activities[i], name);
        void *p = so_sym(game, full);
        if (p) {
            droid_log("blast: %s", full);
            return arm_callback((uint64_t)(uintptr_t)p);
        }
    }
    droid_log("blast: the game activity's %s not found (package %s)", name, pkg);
    return NULL;
}

static int ask_int(const char *full, int fallback) {
    i_fn f = (i_fn)native(full);
    return f ? f(env, touch_class) : fallback;
}

// ---- touches: the touchpad (2 fingers), the cursor's tap (Cross) ---------------------------
static struct { int down; float x, y; } finger[3 + KEYMAP_FINGERS];

static void finger_set(int id, int down, float x, float y) {
    if (!bl.pointer) return;
    if (down && !finger[id].down) bl.pointer(env, touch_class, bl.id_down, bl.touch_screen, id, x, y);
    else if (down && (x != finger[id].x || y != finger[id].y)) bl.pointer(env, touch_class, bl.id_move, bl.touch_screen, id, x, y);
    else if (!down && finger[id].down) bl.pointer(env, touch_class, bl.id_up, bl.touch_screen, id, x, y);
    finger[id].down = down;
    finger[id].x = x;
    finger[id].y = y;
}

extern float droid_cursor_x, droid_cursor_y; // unity_host.c
extern volatile int droid_cursor_shown;
static float stick_x, stick_y;
static void bl_km_finger(int id, int down, float x, float y) { finger_set(3 + id, down, x, y); }

static void cursor_tick(double dt) {
    keymap_tick(bl_km_finger);
    float m = sqrtf(stick_x * stick_x + stick_y * stick_y);
    if (m < 0.15f) return;
    if (m > 1) m = 1;
    float speed = 1400.0f * powf((m - 0.15f) / 0.85f, 1.6f) * (float)dt;
    droid_cursor_x += stick_x / m * speed;
    droid_cursor_y += stick_y / m * speed;
    if (droid_cursor_x < 0) droid_cursor_x = 0;
    if (droid_cursor_y < 0) droid_cursor_y = 0;
    if (droid_cursor_x > SCREEN_W - 1) droid_cursor_x = SCREEN_W - 1;
    if (droid_cursor_y > SCREEN_H - 1) droid_cursor_y = SCREEN_H - 1;
    droid_cursor_shown = 1;
    if (finger[2].down) finger_set(2, 1, droid_cursor_x, droid_cursor_y); // a drag (a plant to its square)
}

static void blast_input(const droid_input_event *e) {
    keymap_sync();
    if (e->type == 1 && keymap_key(e->keycode, e->action == 0, bl_km_finger)) return;
    if (e->type == DROID_EVENT_TOUCH) { // the touchpad is the touchscreen
        int n = (int)e->axes[0];
        for (int f = 0; f < 2; f++) {
            int down = f < n;
            finger_set(f, down, down ? e->axes[1 + f * 3] * SCREEN_W : finger[f].x,
                       down ? e->axes[2 + f * 3] * SCREEN_H : finger[f].y);
        }
        return;
    }
    if (e->type == 1) {
        int down = e->action == 0;
        switch (e->keycode) {
        case 96: case 109: { // Cross, the touchpad's click: a tap (or a held drag) at the cursor
            static int held[2];
            held[e->keycode == 109] = down;
            droid_cursor_shown = 1;
            finger_set(2, held[0] || held[1], droid_cursor_x, droid_cursor_y);
            break;
        }
        case 97: case 108: // Circle, Options: Back (the game's pause menu)
            if (down && bl.on_back) bl.on_back(env, activity);
            break;
        }
        return;
    }
    keymap_stick(e->axes[0], e->axes[1]);
    keymap_stick2(e->axes[11], e->axes[14]);
    keymap_triggers(e->axes[17], e->axes[18], bl_km_finger);
    const int use_right = keymap_has_stick() && !keymap_has_stick2(), none = keymap_has_stick() && keymap_has_stick2();
    stick_x = none ? 0 : use_right ? e->axes[11] : e->axes[0];
    stick_y = none ? 0 : use_right ? e->axes[14] : e->axes[1];
}

// ---- the render thread (MainView's GLSurfaceView) ----------------------------------------
static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

void thread_place_role(int role, const char *why);
void arm_want_big_stack(void);

static void *render_thread(void *arg) {
    (void)arg;
    arm_want_big_stack();
    thread_place_role(0, "Blast");
    const double start = now_ms();
    egl_get_display_fn get_display = (egl_get_display_fn)droid_resolve("eglGetDisplay");
    egl_initialize_fn initialize = (egl_initialize_fn)droid_resolve("eglInitialize");
    egl_choose_config_fn choose = (egl_choose_config_fn)droid_resolve("eglChooseConfig");
    egl_create_surface_fn create_surface = (egl_create_surface_fn)droid_resolve("eglCreateWindowSurface");
    egl_create_context_fn create_context = (egl_create_context_fn)droid_resolve("eglCreateContext");
    egl_make_current_fn make_current = (egl_make_current_fn)droid_resolve("eglMakeCurrent");
    egl_swap_fn swap = (egl_swap_fn)droid_resolve("eglSwapBuffers");
    void *dpy = get_display(NULL);
    int major = 0, minor = 0;
    initialize(dpy, &major, &minor);
    // MainView: init(false, 24, 0, 2) - RGB565 asked, depth 24, no stencil, GLES 2 (8888 is fine)
    const int attribs[] = { 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3025, 24, 0x3026, 8, 0x3040, 0x4, 0x3038 };
    void *config = NULL;
    int n = 0;
    choose(dpy, attribs, &config, 1, &n);
    void *surface = create_surface(dpy, config, activity_window(), NULL);
    const int ctx_attribs[] = { 0x3098, 2, 0x3038 };
    void *ctx = create_context(dpy, config, NULL, ctx_attribs);
    unsigned cur = make_current(dpy, surface, surface, ctx);
    unsigned (*swap_interval)(void *, int) = (unsigned (*)(void *, int))droid_resolve("eglSwapInterval");
    if (swap_interval) swap_interval(dpy, 1);
    droid_log("blast: EGL surface %p context %p current %u", surface, ctx, cur);

    if (bl.on_resume) bl.on_resume(env, activity, 1);
    if (bl.focus_changed) bl.focus_changed(env, activity, 1);
    droid_log("blast: NativeOnSurfaceCreated");
    if (bl.surface_created) bl.surface_created(env, renderer_obj);
    droid_log("blast: NativeOnSurfaceChanged 1920x1080");
    if (bl.surface_changed) bl.surface_changed(env, renderer_obj, 1920, 1080);
    droid_log("blast: running (%.1f s after start)", (now_ms() - start) / 1000);

    double last = now_ms(), window = last, draw_total = 0;
    int frames = 0;
    for (uint64_t frame = 0;; frame++) {
        const double t0 = now_ms();
        poll_input(blast_input);
        cursor_tick((t0 - last) / 1000.0);
        last = t0;
        bl.draw_frame(env, renderer_obj);
        const double t1 = now_ms();
        swap(dpy, surface);
        draw_total += t1 - t0;
        frames++;
        if (frame == 0) droid_log("blast: first frame %.1f s after start", (t1 - start) / 1000);
        // what every thread of the game is doing, twice early on: a game that draws frames but
        // waits on something (a loader, a Java answer) says where, without a debug tool file
        static int reported;
        if ((reported == 0 && t1 - start > 20000) || (reported == 1 && t1 - start > 45000)) {
            reported++;
            droid_log("blast: %.0f s in: what every thread is doing", (t1 - start) / 1000);
            arm_threads_report();
        }
        if (t1 - window >= 5000) {
            droid_log("blast: %.1f fps, frame %.1f ms average", frames * 1000.0 / (t1 - window), draw_total / frames);
            arm_profile_dump(t1 - window, 10);
            window = t1;
            frames = 0;
            draw_total = 0;
        }
    }
    return NULL;
}

static void *str(const char *s) { return jni->NewStringUTF(&jni, s); }

void blast_run(so_module *mod, const char *apk_path, blast_poll_fn poll) {
    (void)apk_path;
    game = mod;
    poll_input = poll;
    bl.draw_frame = (v_fn)native(BLAST "AndroidRenderer_NativeOnDrawFrame");
    bl.surface_created = (v_fn)native(BLAST "AndroidRenderer_NativeOnSurfaceCreated");
    bl.surface_changed = (v_ii_fn)native(BLAST "AndroidRenderer_NativeOnSurfaceChanged");
    bl.on_create = (v_fn)native(BLAST "MainActivity_NativeOnCreate");
    bl.on_resume = (v_z_fn)native(BLAST "MainActivity_NativeOnResume");
    bl.focus_changed = (v_z_fn)native(BLAST "MainActivity_NativeOnWindowFocusChanged");
    bl.on_back = (v_fn)native(BLAST "MainActivity_NativeOnBackPressed");
    bl.pointer = (pointer_fn)native(BLAST "TouchSurfaceAndroid_NativeOnPointerEvent");
    bl.ea_thread_init = (v_fn)native("Java_com_ea_EAThread_EAThread_Init");
    bl.eaio_startup = (eaio_fn)native("Java_com_ea_EAIO_EAIO_StartupNativeImpl");
    bl.storage_startup = (v_fn)native("Java_com_ea_EAMIO_StorageDirectory_StartupNativeImpl");
    bl.rwfs_startup = (rwfs_fn)so_sym(mod, "Java_com_ea_rwfilesystem_rwfilesystem_StartupNativeImpl");
    if (bl.rwfs_startup) bl.rwfs_startup = (rwfs_fn)arm_callback((uint64_t)(uintptr_t)bl.rwfs_startup);
    bl.game_create = (v_o_fn)game_native("onPVZCreate");
    bl.obb_path = (v_o_fn)game_native("obbFilePath");
    bl.version_name = (v_o_fn)game_native("nativeOnGetVersionName");
    bl.user_id = (v_o_fn)game_native("nativeOnGetUserId");
    bl.country = (v_o_fn)game_native("nativeOnGetCountry");
    bl.currency = (v_o_fn)game_native("nativeOnGetCurrency");
    if (!bl.draw_frame || !bl.on_create) return;

    env = arm_jni_env();
    activity = strdup("com/ea/blast/MainActivity");
    renderer_obj = strdup("com/ea/blast/AndroidRenderer");
    touch_class = strdup("com/ea/blast/TouchSurfaceAndroid");
    void *assets = strdup("android/content/res/AssetManager");

    // System.loadLibrary("pvz"): the game's JNI_OnLoad (Nimble's ran as it loaded)
    if (so_sym(mod, "JNI_OnLoad")) java_jni_onload(mod);

    // the touch ids the Java side asks once (TouchSurfaceAndroid / ModuleCatalog statics)
    bl.id_down = ask_int(BLAST "TouchSurfaceAndroid_NativeGetIdRawPointerDown", 1);
    bl.id_move = ask_int(BLAST "TouchSurfaceAndroid_NativeGetIdRawPointerMove", 2);
    bl.id_up = ask_int(BLAST "TouchSurfaceAndroid_NativeGetIdRawPointerUp", 3);
    bl.touch_screen = ask_int(BLAST "ModuleCatalog_NativeGetModuleTypeIdTouchScreen", 0);
    droid_log("blast: pointer ids down %d move %d up %d, touch screen device %d", bl.id_down, bl.id_move, bl.id_up,
              bl.touch_screen);

    // the app's folders, as the Activity gives them (getFilesDir, getCacheDir, external storage)
    char files[300], cache[300], external[300];
    data_path(files, sizeof(files), "files");
    data_path(cache, sizeof(cache), "cache");
    data_path(external, sizeof(external), "external");
    mkdir(files, 0777);
    mkdir(cache, 0777);
    mkdir(external, 0777);

    droid_log("blast: EAThread.Init");
    if (bl.ea_thread_init) bl.ea_thread_init(env, strdup("com/ea/EAThread/EAThread"));
    droid_log("blast: EAIO.Startup (files %s)", files);
    if (bl.eaio_startup) bl.eaio_startup(env, strdup("com/ea/EAIO/EAIO"), assets, str("/data"), str(files), str(external), str(cache));
    droid_log("blast: StorageDirectory.Startup");
    if (bl.storage_startup) bl.storage_startup(env, strdup("com/ea/EAMIO/StorageDirectory"));
    droid_log("blast: NativeOnCreate");
    bl.on_create(env, activity);

    // the game activity's onCreate, after super.onCreate
    if (bl.rwfs_startup) {
        droid_log("blast: rwfilesystem.Startup");
        bl.rwfs_startup(env, strdup("com/ea/rwfilesystem/rwfilesystem"), assets, str("/data"), str(files), str(external));
    }
    if (bl.game_create) {
        droid_log("blast: the game's onCreate native");
        bl.game_create(env, activity, activity);
    }
    char obb[200];
    snprintf(obb, sizeof(obb), "main.0.%s.obb", java_package ? java_package : "game");
    if (bl.obb_path) bl.obb_path(env, activity, str(obb));
    // PvZActivity.onCreate: ConnectionStatusMonitorAndroid.Startup(this), ConnectionStatusAndroid.Startup(this).
    // Their natives give EA's network code its JavaVM (EA::Jni::Context::SetJavaVM); without them its
    // thread asked JNI through an empty context and called FindClass on a NULL env (2026-11-27).
    // EAMAudioCoreWrapper.NativeStartup sets the sound's context the same way.
    static const char *const startups[][2] = {
        { "Java_com_ea_NetworkUtil_ConnectionStatusMonitorAndroid_StartupNativeImpl", "com/ea/NetworkUtil/ConnectionStatusMonitorAndroid" },
        { "Java_com_ea_NetworkUtil_ConnectionStatusAndroid_StartupNativeImpl", "com/ea/NetworkUtil/ConnectionStatusAndroid" },
        { "Java_com_ea_EAMAudio_EAMAudioCoreWrapper_NativeStartup", "com/ea/EAMAudio/EAMAudioCoreWrapper" },
    };
    for (size_t i = 0; i < sizeof(startups) / sizeof(startups[0]); i++) {
        void *p = so_sym(mod, startups[i][0]);
        if (!p) continue;
        droid_log("blast: %s", startups[i][0] + 5);
        ((v_fn)arm_callback((uint64_t)(uintptr_t)p))(env, strdup(startups[i][1]));
    }
    extern const char *droid_version_name; // app_main.c: the APK's versionName
    if (bl.version_name) bl.version_name(env, activity, str(droid_version_name ? droid_version_name : "1.0"));
    if (bl.user_id) bl.user_id(env, activity, str("0123456789abcdef"));
    if (bl.country) bl.country(env, activity, str("US"));
    if (bl.currency) bl.currency(env, activity, str("USD"));
    droid_log("blast: onCreate done, starting the GL thread");

    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 16 << 20); // Mesa compiles shaders on it
    pthread_t t;
    pthread_create(&t, &a, render_thread, NULL);
    pthread_join(t, NULL);
}
