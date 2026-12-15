// java_layer.c â€” Java objects and methods for the game, above FalsoJNI.
// FalsoJNI answers methods by name only and has no objects; engines like
// Unity need real ones: StringBuilder, Class.forName, InputStream over the
// APK, IsInstanceOf. Methods here are found by class + name + signature;
// everything else still goes to FalsoJNI (jni_impl.c's tables).
//
// An object of ours is a jobj (magic first). FalsoJNI's objects are C strings
// (a jclass is its name, strdup'd), which our code tells apart by the magic.

#include "imangi_xls.h"
#include "droid_locale.h"
#include "firebase_rc.h"
#include "java_layer.h"
#include "video_tex.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include "FalsoJNI.h"
#include "game_settings.h"
#include "android_shim.h"
#include "web_check.h"
#include "arm_cpu.h"
#include "arm_modules.h"
#include "soloader.h"

#define JOBJ_MAGIC 0x4a4f424au // "JOBJ"

typedef struct {
    uint32_t magic;
    const char *cls;
    char *buf; // StringBuilder text
    size_t len, cap;
    void *asset; // InputStream: an AAsset
    int64_t mark;
    jobject ref;     // a second object (Handler's callback, Message's target Handler)
    jvalue field[24]; // per-object fields (Message: what, arg1, arg2, obj;
                      //  Roblox's DeviceParams has 21 and DeviceStaticParams 8)
} jobj;

typedef jvalue (*jfn)(jobject self, const jvalue *a);
typedef struct {
    const char *cls, *name, *sig;
    jfn fn;
} jmeth;

// FalsoJNI's placeholder handles (not memory)
static int placeholder(const void *p) {
    uintptr_t u = (uintptr_t)p;
    return u < 0x10000 || u == 0x42424242 || u == 0x69696969 || u >= 0x0000800000000000ull;
}

static jobj *as_obj(jobject o) {
    jobj *j = (jobj *)o;
    return !placeholder(j) && j->magic == JOBJ_MAGIC ? j : NULL;
}

// Every class handle we gave out (FindClass, GetObjectClass): a class's own
// class is java/lang/Class.
#define CLASS_SET 8192
static const void *class_set[CLASS_SET];
static pthread_mutex_t class_lock = PTHREAD_MUTEX_INITIALIZER;

static int class_slot(const void *p) { return (int)(((uintptr_t)p >> 4) * 2654435761u % CLASS_SET); }

void java_note_class(jclass c) {
    if (placeholder(c)) return;
    pthread_mutex_lock(&class_lock);
    for (int i = class_slot(c), n = 0; n < CLASS_SET; i = (i + 1) % CLASS_SET, n++) {
        if (class_set[i] == c) break;
        if (!class_set[i]) {
            class_set[i] = c;
            break;
        }
    }
    pthread_mutex_unlock(&class_lock);
}

static int is_class(const void *c) {
    if (placeholder(c)) return 0;
    int found = 0;
    pthread_mutex_lock(&class_lock);
    for (int i = class_slot(c), n = 0; n < CLASS_SET && class_set[i]; i = (i + 1) % CLASS_SET, n++)
        if (class_set[i] == c) {
            found = 1;
            break;
        }
    pthread_mutex_unlock(&class_lock);
    return found;
}

static jclass find_class(const char *name) {
    jclass c = jni->FindClass(&jni, name);
    java_note_class(c);
    return c;
}

static jobj *new_obj(const char *cls) {
    jobj *j = calloc(1, sizeof(*j));
    j->magic = JOBJ_MAGIC;
    j->cls = cls;
    return j;
}

// An object of a class by name, for other files (arm_imports.c: a singleton's static field)
jobject java_new_object(const char *cls) { return (jobject)new_obj(strdup(cls)); }

static jvalue L(jobject o) { jvalue v; v.l = o; return v; }
static jvalue I(jint i) { jvalue v; v.j = 0; v.i = i; return v; }
static jvalue J(jlong x) { jvalue v; v.j = x; return v; }
static jvalue Z(jboolean b) { jvalue v; v.j = 0; v.z = b; return v; }
static jvalue V(void) { jvalue v; v.j = 0; return v; }

static jobject jstr(const char *s) { return jni->NewStringUTF(&jni, s); }

// FalsoJNI's java.lang.String is a JavaString { utf16, utf8 } of two arrays
// carrying JDA_MAGIC. A raw C string (8 bytes of text) is never a canonical
// user pointer, so the two can't be confused.
#define JDA_MAGIC 0xB00B1E5u
typedef struct {
    uint32_t magic;
    void *array;
    jsize len;
    int type;
} jda_t;
typedef struct {
    jda_t *utf16, *utf8;
} jstring_t;

static int user_ptr(const void *p) {
    uintptr_t u = (uintptr_t)p;
    return u >= 0x10000 && u < 0x0000800000000000ull && u != 0x42424242 && u != 0x69696969;
}

int java_is_string(jobject o) {
    if (!user_ptr(o)) return 0;
    const jstring_t *s = (const jstring_t *)o;
    return user_ptr(s->utf8) && user_ptr(s->utf16) && s->utf8->magic == JDA_MAGIC;
}

// The text of a String, or of a raw C string standing in for one.
const char *java_text(jobject o) {
    if (java_is_string(o)) return (const char *)((const jstring_t *)o)->utf8->array;
    return user_ptr(o) ? (const char *)o : "";
}

static const char *cstr(jobject s) { return java_text(s); }
jobject java_new_string(const char *s) { return jstr(s ? s : ""); }

// ---- java.lang.Class / ClassLoader ---------------------------------------------------

static jvalue class_for_name(jobject self, const jvalue *a) {
    (void)self;
    char name[256];
    snprintf(name, sizeof(name), "%s", cstr(a[0].l));
    for (char *p = name; *p; p++)
        if (*p == '.') *p = '/';
    return L(find_class(name));
}
// loadClass on a class loader object of FalsoJNI's (its class: java/lang/Object): a class, as
// ClassLoader's. The stub's empty object was then used as a class (King's helpers looked up on
// "JBOJ", our object's magic: Candy Crush crashed in GetMethodID on the console). King only.
static jvalue object_load_class(jobject self, const jvalue *a) { return class_for_name(self, a); }

static jvalue class_get_name(jobject self, const jvalue *a) {
    (void)a;
    char name[256];
    snprintf(name, sizeof(name), "%s", !placeholder(self) ? (const char *)self : "java/lang/Object");
    for (char *p = name; *p; p++)
        if (*p == '/') *p = '.';
    return L(jstr(name));
}

// Class.getSuperclass: the parents of Android's own classes as far as they're known here,
// java.lang.Object above every other class, null above Object. With no such method a class walk
// never ended: PUBG Mobile looked it up 214 000 times in a minute (2026-11-28)
static jvalue class_get_superclass(jobject self, const jvalue *a) {
    (void)a;
    const char *name = !placeholder(self) ? (const char *)self : "java/lang/Object";
    static const char *const parents[][2] = {
        { "android/app/NativeActivity", "android/app/Activity" },
        { "android/app/Activity", "android/view/ContextThemeWrapper" },
        { "android/view/ContextThemeWrapper", "android/content/ContextWrapper" },
        { "android/app/Application", "android/content/ContextWrapper" },
        { "android/app/Service", "android/content/ContextWrapper" },
        { "android/content/ContextWrapper", "android/content/Context" },
        { "com/unity3d/player/UnityPlayerActivity", "android/app/Activity" },
        { "com/epicgames/ue4/GameActivity", "android/app/NativeActivity" },
        { "com/epicgames/unreal/GameActivity", "android/app/NativeActivity" },
        { "com/ano/gshell/AnoApplication", "android/app/Application" },
    };
    if (!strcmp(name, "java/lang/Object")) return L(NULL);
    for (size_t i = 0; i < sizeof(parents) / sizeof(parents[0]); i++)
        if (!strcmp(name, parents[i][0])) return L(find_class(parents[i][1]));
    return L(find_class("java/lang/Object"));
}

// ---- java.lang.StringBuilder ---------------------------------------------------------

static void sb_add(jobj *s, const char *t, size_t n) {
    if (s->len + n + 1 > s->cap) {
        s->cap = (s->len + n + 1) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    memcpy(s->buf + s->len, t, n);
    s->len += n;
    s->buf[s->len] = 0;
}

static jvalue sb_new(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobj *s = new_obj("java/lang/StringBuilder");
    sb_add(s, "", 0);
    return L(s);
}
static jvalue sb_new_str(jobject self, const jvalue *a) {
    jvalue v = sb_new(self, a);
    sb_add(as_obj(v.l), cstr(a[0].l), strlen(cstr(a[0].l)));
    return v;
}
static jvalue sb_new_cap(jobject self, const jvalue *a) { (void)a; return sb_new(self, NULL); }

static jvalue sb_append_str(jobject self, const jvalue *a) {
    jobj *s = as_obj(self);
    if (s) {
        jobj *other = as_obj(a[0].l); // a StringBuilder appended (CharSequence)
        const char *t = other ? (other->buf ? other->buf : "") : a[0].l ? java_text(a[0].l) : "null";
        sb_add(s, t, strlen(t));
    }
    return L(self);
}
static jvalue sb_append_int(jobject self, const jvalue *a) {
    char t[32];
    snprintf(t, sizeof(t), "%d", a[0].i);
    if (as_obj(self)) sb_add(as_obj(self), t, strlen(t));
    return L(self);
}
static jvalue sb_append_long(jobject self, const jvalue *a) {
    char t[32];
    snprintf(t, sizeof(t), "%lld", (long long)a[0].j);
    if (as_obj(self)) sb_add(as_obj(self), t, strlen(t));
    return L(self);
}
static jvalue sb_append_char(jobject self, const jvalue *a) {
    char t[4] = { (char)a[0].c, 0 };
    if (as_obj(self)) sb_add(as_obj(self), t, 1);
    return L(self);
}
static jvalue sb_append_bool(jobject self, const jvalue *a) {
    const char *t = a[0].z ? "true" : "false";
    if (as_obj(self)) sb_add(as_obj(self), t, strlen(t));
    return L(self);
}
static jvalue sb_append_float(jobject self, const jvalue *a) {
    char t[48];
    snprintf(t, sizeof(t), "%g", (double)a[0].f);
    if (as_obj(self)) sb_add(as_obj(self), t, strlen(t));
    return L(self);
}
static jvalue sb_append_double(jobject self, const jvalue *a) {
    char t[48];
    snprintf(t, sizeof(t), "%g", a[0].d);
    if (as_obj(self)) sb_add(as_obj(self), t, strlen(t));
    return L(self);
}
static jvalue sb_length(jobject self, const jvalue *a) {
    (void)a;
    return I(as_obj(self) ? (jint)as_obj(self)->len : 0);
}

// Object.toString(): a StringBuilder's text, a String itself, else the class name.
static jvalue obj_to_string(jobject self, const jvalue *a) {
    (void)a;
    if (java_is_string(self)) return L(self);
    jobj *s = as_obj(self);
    if (s) return L(jstr(s->buf && strcmp(s->cls, "java/lang/reflect/Proxy") != 0 ? s->buf : s->cls));
    return L(jstr(!placeholder(self) ? (const char *)self : "null"));
}

// ---- AssetManager.open -> InputStream over the APK's assets/ -------------------------

typedef void *(*asset_open_fn)(void *, const char *, int);
typedef int (*asset_read_fn)(void *, void *, size_t);
typedef long (*asset_len_fn)(void *);
typedef int64_t (*asset_seek_fn)(void *, int64_t, int);
typedef void (*asset_close_fn)(void *);

static void *asset_fn(const char *name) { return droid_resolve(name); }

void apk_each(const char *prefix, void (*fn)(const char *name, void *ctx), void *ctx); // apk.c

// AssetManager.list(dir): the names right under assets/<dir>, in the APK and its splits
// (Genshin Impact checks a file is there this way: none, and its resource index "wasn't there")
typedef struct {
    size_t skip;
    char *names[4096];
    int n;
} am_list_ctx;
static void am_list_visit(const char *name, void *ctx) {
    am_list_ctx *c = ctx;
    const char *rest = name + c->skip;
    size_t len = strcspn(rest, "/");
    if (!len || c->n >= (int)(sizeof(c->names) / sizeof(c->names[0]))) return;
    for (int i = 0; i < c->n; i++) // (a folder: once)
        if (strlen(c->names[i]) == len && !strncmp(c->names[i], rest, len)) return;
    c->names[c->n++] = strndup(rest, len);
}
static void unity_send_message(const char *object, const char *method, const char *text);

// text as a JSON string's inside (quotes, backslashes, control characters escaped)
static void json_escape(const char *in, char *out, size_t n) {
    size_t k = 0;
    for (; *in && k + 7 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[k++] = '\\'; out[k++] = (char)c; }
        else if (c < 0x20) k += (size_t)snprintf(out + k, n - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
}

// An answer to an invoke the game waits on (a callback index >= 0), as ComboForUnity sends it:
// MiHoYoSDK.OnGetInvokeResponse {"index": i, "data": "<the SDK's result JSON>"}
static void combo_answer(int index, const char *result) {
    static char esc[16384], msg[16800];
    json_escape(result, esc, sizeof(esc));
    snprintf(msg, sizeof(msg), "{\"index\":%d,\"data\":\"%s\"}", index, esc);
    if (strstr(result, "token")) // (a sign-in's answer: its tokens never reach the log)
        droid_log("combo: answer %d -> MiHoYoSDK.OnGetInvokeResponse (%u bytes, %.12s...)", index, (unsigned)strlen(result), result);
    else droid_log("combo: answer %d -> MiHoYoSDK.OnGetInvokeResponse %.300s", index, result);
    unity_send_message("MiHoYoSDK", "OnGetInvokeResponse", msg);
}

// The account: the SDK's login window is Java views, none here - a HoYoverse sign-in of ours
// (hoyo_login.c: the console's keyboard, then HoYoverse's own sign-in requests), on a thread of
// its own (the keyboard waits for the user), its answer to the game when done
// One sign-in at a time: a game asks again while one is on (Genshin Impact's title screen, tapped
// while its puzzle waited: a second sign-in began, its new puzzle made the first one's stale,
// 2026-11-28); a call then gets the running one's answer.
int hoyo_login(char *out, size_t room);
static pthread_mutex_t login_lock = PTHREAD_MUTEX_INITIALIZER;
static int login_waiting[8], login_waits, login_busy;
static void *combo_login_thread(void *arg) {
    (void)arg;
    static char result[2048];
    hoyo_login(result, sizeof(result));
    int idx[8], n;
    pthread_mutex_lock(&login_lock);
    n = login_waits;
    memcpy(idx, login_waiting, sizeof(int) * (size_t)n);
    login_waits = login_busy = 0;
    pthread_mutex_unlock(&login_lock);
    for (int i = 0; i < n; i++) combo_answer(idx[i], result);
    return NULL;
}
static void combo_login(int index) {
    pthread_mutex_lock(&login_lock);
    if (login_waits < 8) login_waiting[login_waits++] = index;
    const int busy = login_busy;
    login_busy = 1;
    pthread_mutex_unlock(&login_lock);
    if (busy) {
        droid_log("combo: login_login again (callback %d) while a sign-in is on: it gets that one's answer", index);
        return;
    }
    droid_log("combo: login_login: HoYoverse sign-in (the console's keyboard)");
    pthread_t t;
    if (pthread_create(&t, NULL, combo_login_thread, NULL) == 0) {
        pthread_detach(t);
        return;
    }
    pthread_mutex_lock(&login_lock);
    login_waits = login_busy = 0;
    pthread_mutex_unlock(&login_lock);
    combo_answer(index, "{\"ret\":-103,\"msg\":\"no sign-in thread\"}");
}

// miHoYo's DeviceInfo.Device storage sizes (bytes): the game's data folder's disk. Unanswered
// they were 0 and Genshin Impact's resource download thought the disk full. As statvfs
// (libc_extra.c) when the disk can't be asked: 128 GB, 64 GB free
#include <sys/statvfs.h>
static jlong storage_bytes(int free_only) {
    struct statvfs s;
    if (statvfs(game_data_dir[0] ? game_data_dir : game_dir, &s) == 0 && s.f_blocks)
        return (jlong)(free_only ? s.f_bavail : s.f_blocks) * (jlong)s.f_frsize;
    return free_only ? (64LL << 30) : (128LL << 30);
}
static jvalue device_storage_total(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jlong n = storage_bytes(0);
    droid_log("java: DeviceInfo storage total = %lld MB", (long long)(n >> 20));
    return J(n);
}
static jvalue device_storage_free(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jlong n = storage_bytes(1);
    droid_log("java: DeviceInfo storage free = %lld MB", (long long)(n >> 20));
    return J(n);
}

// NVIDIA's NvUtil (Rockstar's ports still use it): its app-local values, which the game's
// GameActivityBase.onCreate sets - STORAGE_ROOT (getExternalFilesDir) and STORAGE_ROOT_BASE (the
// part before /Android). Android's own paths: the file calls map them into the game's folder.
// Unanswered, GTA San Andreas built every path on "" and read "/gta_sa.set"
#define NV_VALUES 16
static char nv_key[NV_VALUES][64], nv_value[NV_VALUES][300];
static int nv_count;
static int nv_find(const char *key) {
    if (!nv_count) { // the two onCreate sets
        extern const char *java_package; // jni_impl.c
        snprintf(nv_key[0], sizeof(nv_key[0]), "STORAGE_ROOT");
        snprintf(nv_value[0], sizeof(nv_value[0]), "/storage/emulated/0/Android/data/%s/files", java_package);
        snprintf(nv_key[1], sizeof(nv_key[1]), "STORAGE_ROOT_BASE");
        snprintf(nv_value[1], sizeof(nv_value[1]), "/storage/emulated/0");
        nv_count = 2;
        // getExternalFilesDir makes its folder: the game writes there at once, unchecked (GTA San
        // Andreas: fopen(".../files/CINFO.BIN", "wb") NULL, then fwrite on it - a crash at 0x8)
        const char *droid_abs(const char *path, char *buf, size_t n); // linux_abi.c
        char real[512];
        const char *r = droid_abs(nv_value[0], real, sizeof(real));
        char made[512];
        snprintf(made, sizeof(made), "%s", r ? r : nv_value[0]);
        for (char *p = made + 1; *p; p++)
            if (*p == '/') {
                *p = 0;
                mkdir(made, 0777);
                *p = '/';
            }
        mkdir(made, 0777);
        droid_log("java: STORAGE_ROOT %s (made: %s)", nv_value[0], made);
    }
    for (int i = 0; key && i < nv_count; i++)
        if (!strcmp(nv_key[i], key)) return i;
    return -1;
}
static jvalue nv_instance(jobject self, const jvalue *a) { (void)self; (void)a; return L(new_obj("com/nvidia/devtech/NvUtil")); }
// Rovio's permissions helper (Angry Birds 2): its C# throws "Failed to get androidPermissionsPlugin
// from UnityPlayer" on null, and the game never finishes its start ("Oops! Something went wrong!")
static jvalue rovio_permissions(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(new_obj("com/rovio/androidpermissionsplugin/AndroidPermissions"));
}
static jvalue nv_has(jobject self, const jvalue *a) { (void)self; return Z(nv_find(cstr(a[0].l)) >= 0); }
static jvalue nv_get(jobject self, const jvalue *a) {
    (void)self;
    const char *key = cstr(a[0].l);
    int i = nv_find(key);
    droid_log("java: NvUtil.getAppLocalValue(%s) = %s", key ? key : "(null)", i >= 0 ? nv_value[i] : "(none)");
    return L(i >= 0 ? jstr(nv_value[i]) : NULL);
}
static jvalue nv_set(jobject self, const jvalue *a) {
    (void)self;
    const char *key = cstr(a[0].l), *value = cstr(a[1].l);
    if (!key) return V();
    int i = nv_find(key);
    if (i < 0 && nv_count < NV_VALUES) snprintf(nv_key[i = nv_count++], sizeof(nv_key[0]), "%s", key);
    if (i >= 0) snprintf(nv_value[i], sizeof(nv_value[0]), "%s", value ? value : "");
    return V();
}

// Rockstar's GamePlatformServices (GTA San Andreas 2.11's oswrapper): the requests the engine
// waits on, completed on its game thread (gtasa_host.c), offline
#include "gtasa_host.h"
static jvalue rs_initial(jobject self, const jvalue *a) { (void)self; (void)a; gtasa_post(GTASA_INITIAL, 0); return V(); }
static jvalue rs_gate(jobject self, const jvalue *a) { (void)self; gtasa_post(GTASA_GATE, a[0].i); return V(); }
static jvalue rs_sign_in(jobject self, const jvalue *a) { (void)self; (void)a; gtasa_post(GTASA_SIGN_IN, 0); return V(); }
static jvalue rs_sign_out(jobject self, const jvalue *a) { (void)self; (void)a; gtasa_post(GTASA_SIGN_OUT, 0); return V(); }
static jvalue rs_cloud_disabled(jobject self, const jvalue *a) { (void)self; (void)a; gtasa_post(GTASA_CLOUD_DISABLED, 0); return V(); }
static jvalue rs_deletion(jobject self, const jvalue *a) { (void)self; (void)a; gtasa_post(GTASA_DELETION, 0); return V(); }
static jvalue rs_playlist(jobject self, const jvalue *a) { (void)self; (void)a; gtasa_post(GTASA_PLAYLIST, 0); return V(); }
static jvalue rs_http(jobject self, const jvalue *a) { // offline: every request fails
    (void)self;
    droid_log("gtasa: HTTP request %d (%s): offline, failed", a[0].i, cstr(a[1].l) ? cstr(a[1].l) : "?");
    gtasa_post(GTASA_HTTP, a[0].i);
    return V();
}

// what an invoke with a callback gets: login_init and login_login their own, every other the
// SDK's own default (its test mode answers so: ret 0, msg "")
static void combo_reply(const char *what, int index) {
    if (!what) return;
    if (!strcmp(what, "login_init")) {
        // the SDK's start (ComboForUnity sends it to OnInitResponse, ret 0 = ready). Without it
        // the game waited in its login scene
        const char *ok = "{\"ret\":0,\"msg\":\"\",\"data\":\"\"}";
        droid_log("combo: login_init -> MiHoYoSDK.OnInitResponse %s", ok);
        unity_send_message("MiHoYoSDK", "OnInitResponse", ok);
        return;
    }
    if (index < 0) return;
    if (!strcmp(what, "login_login")) combo_login(index);
    else combo_answer(index, "{\"ret\":0,\"msg\":\"\"}");
}

// miHoYo's Combo SDK (Genshin Impact: its login, init): what the game asks, word for word
static jvalue combo_invoke(jobject self, const jvalue *a) {
    (void)self;
    const char *what = cstr(a[0].l), *json = cstr(a[1].l);
    droid_log("combo: invoke(%s, %.600s, %d)", what ? what : "(null)", json ? json : "(null)", a[2].i);
    combo_reply(what, a[2].i);
    return L(NULL);
}
// Tencent GME (Genshin Impact's voice chat): its log folder (it reads the answer as text)
static jvalue gme_default_dir(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char dir[400];
    game_path(dir, sizeof(dir), "files/gme");
    mkdir(dir, 0777);
    return L(jstr(dir));
}
// invoke with an object (SDKInit's, login's): what it is, word for word (a String, or its class)
static jvalue combo_invoke_obj(jobject self, const jvalue *a) {
    (void)self;
    const char *what = cstr(a[0].l), *s = cstr(a[1].l);
    droid_log("combo: invoke-object(%s, %s%.600s, callback %d)", what ? what : "(null)",
              s ? "" : "(not a string) ", s ? s : "", a[2].i);
    combo_reply(what, a[2].i);
    return L(NULL);
}
// the Combo SDK's answers the game reads at once (its device and SDK facts): asked word for word
static jvalue combo_invoke_return(jobject self, const jvalue *a) {
    (void)self;
    const char *what = cstr(a[0].l), *arg = cstr(a[1].l);
    // the store channel (the dispatch query's channel_id / sub_channel_id): miHoYo's own global
    // build is 1 / 0. Without them the game never sent its region list request (error 4204)
    static const char *const answers[][2] = {
        { "info_get_channel_id", "1" },
        { "info_get_sub_channel_id", "0" },
    };
    for (size_t i = 0; what && i < sizeof(answers) / sizeof(answers[0]); i++)
        if (!strcmp(what, answers[i][0])) {
            droid_log("combo: invokeReturn(%s) = %s", what, answers[i][1]);
            return L(jstr(answers[i][1]));
        }
    // the device id: the one the sign-in's answer carries (SDKInfo.deviceId() for both). Empty, Genshin
    // Impact read it right after its sign-in and went no further: no region query, no door (2026-11-28)
    if (what && !strcmp(what, "info_get_device_id")) {
        const char *hoyo_device_id(void); // hoyo_login.c
        const char *id = hoyo_device_id();
        droid_log("combo: invokeReturn(%s) = (this console's device id, %u chars)", what, (unsigned)strlen(id));
        return L(jstr(id));
    }
    // the login screen's name: the account's, masked (hoyo_login.c), once known
    if (what && !strcmp(what, "login_get_asterisk_name")) {
        const char *hoyo_asterisk_name(void);
        const char *name = hoyo_asterisk_name();
        if (name) {
            droid_log("combo: invokeReturn(%s) = (the account's masked name)", what);
            return L(jstr(name));
        }
    }
    static const char *const from_account[][2] = {
        { "login_get_asterisk_name", "Traveler" },
    };
    for (size_t i = 0; what && i < sizeof(from_account) / sizeof(from_account[0]); i++)
        if (!strcmp(what, from_account[i][0])) {
            droid_log("combo: invokeReturn(%s) = %s", what, from_account[i][1]);
            return L(jstr(from_account[i][1]));
        }
    droid_log("combo: invokeReturn(%s, %.300s): not known, null", what ? what : "(null)", arg ? arg : "(not a string)");
    return L(NULL);
}
static jvalue combo_set_version(jobject self, const jvalue *a) {
    (void)self;
    droid_log("combo: setUnityVersion(%s)", cstr(a[0].l) ? cstr(a[0].l) : "(null)");
    return L(NULL);
}

static jvalue am_list(jobject self, const jvalue *a) {
    (void)self;
    const char *dir = cstr(a[0].l);
    char prefix[600];
    snprintf(prefix, sizeof(prefix), "assets/%s%s", dir ? dir : "", dir && *dir && dir[strlen(dir) - 1] != '/' ? "/" : "");
    am_list_ctx *c = calloc(1, sizeof(*c));
    if (!c) return L(NULL);
    c->skip = strlen(prefix);
    apk_each(prefix, am_list_visit, c);
    jobjectArray arr = jni->NewObjectArray(&jni, c->n, NULL, NULL);
    for (int i = 0; i < c->n; i++) {
        jni->SetObjectArrayElement(&jni, arr, i, jstr(c->names[i]));
        free(c->names[i]);
    }
    static int told;
    if (told++ < 20) droid_log("java: AssetManager.list(%s): %d", dir ? dir : "", c->n);
    free(c);
    return L(arr);
}
// java.lang.reflect.Array (Unity's reflection reads Java arrays with it)
static jvalue array_get_length(jobject self, const jvalue *a) {
    (void)self;
    jvalue v;
    v.j = 0;
    v.i = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0;
    return v;
}
static jvalue array_get(jobject self, const jvalue *a) {
    (void)self;
    return L(a[0].l ? jni->GetObjectArrayElement(&jni, (jobjectArray)a[0].l, a[1].i) : NULL);
}
// Array.newInstance(class, n) / Array.set(array, i, value): how Unity's C# hands Java a String[]
// (Dragon Ball Legends' permission list): an array of objects, its elements set
static jvalue array_new(jobject self, const jvalue *a) {
    (void)self;
    return L(jni->NewObjectArray(&jni, a[1].i > 0 ? a[1].i : 0, NULL, NULL));
}
static jvalue array_set(jobject self, const jvalue *a) {
    (void)self;
    if (a[0].l) jni->SetObjectArrayElement(&jni, (jobjectArray)a[0].l, a[1].i, a[2].l);
    return V();
}

static jvalue am_open(jobject self, const jvalue *a) {
    (void)self;
    const char *path = cstr(a[0].l);
    void *asset = ((asset_open_fn)asset_fn("AAssetManager_open"))(NULL, path, 2);
    droid_log("java: AssetManager.open(%s) -> %s", path, asset ? "found" : "not in the APK");
    if (!asset) return L(NULL); // (a real one throws FileNotFoundException)
    jobj *in = new_obj("android/content/res/AssetManager$AssetInputStream");
    in->asset = asset;
    return L(in);
}

static jvalue in_read_arr(jobject self, const jvalue *a, jint off, jint len) {
    jobj *in = as_obj(self);
    if (!in || !in->asset || !a[0].l) return I(-1);
    if (len <= 0) return I(0);
    char *tmp = malloc((size_t)len);
    int n = ((asset_read_fn)asset_fn("AAsset_read"))(in->asset, tmp, (size_t)len);
    if (n > 0) jni->SetByteArrayRegion(&jni, (jbyteArray)a[0].l, off, n, (const jbyte *)tmp);
    free(tmp);
    return I(n > 0 ? n : -1);
}
static jvalue in_read_all(jobject self, const jvalue *a) {
    jint len = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0;
    return in_read_arr(self, a, 0, len);
}
static jvalue in_read_part(jobject self, const jvalue *a) { return in_read_arr(self, a, a[1].i, a[2].i); }
static jvalue in_read_byte(jobject self, const jvalue *a) {
    (void)a;
    jobj *in = as_obj(self);
    unsigned char c;
    if (!in || !in->asset) return I(-1);
    return I(((asset_read_fn)asset_fn("AAsset_read"))(in->asset, &c, 1) == 1 ? c : -1);
}
static jvalue in_available(jobject self, const jvalue *a) {
    (void)a;
    jobj *in = as_obj(self);
    if (!in || !in->asset) return I(0);
    long left = ((asset_len_fn)asset_fn("AAsset_getRemainingLength"))(in->asset);
    return I(left > 0x7fffffff ? 0x7fffffff : (jint)left);
}
static jvalue in_skip(jobject self, const jvalue *a) {
    jobj *in = as_obj(self);
    if (!in || !in->asset) return J(0);
    long left = ((asset_len_fn)asset_fn("AAsset_getRemainingLength"))(in->asset);
    jlong n = a[0].j < left ? a[0].j : left;
    ((asset_seek_fn)asset_fn("AAsset_seek64"))(in->asset, n, 1 /* SEEK_CUR */);
    return J(n);
}
static jvalue in_mark(jobject self, const jvalue *a) {
    (void)a;
    jobj *in = as_obj(self);
    if (in && in->asset) in->mark = ((asset_seek_fn)asset_fn("AAsset_seek64"))(in->asset, 0, 1);
    return V();
}
static jvalue in_reset(jobject self, const jvalue *a) {
    (void)a;
    jobj *in = as_obj(self);
    if (in && in->asset) ((asset_seek_fn)asset_fn("AAsset_seek64"))(in->asset, in->mark, 0);
    return V();
}
static jvalue in_close(jobject self, const jvalue *a) {
    (void)a;
    jobj *in = as_obj(self);
    if (in && in->asset) {
        ((asset_close_fn)asset_fn("AAsset_close"))(in->asset);
        in->asset = NULL;
    }
    return V();
}
static jvalue yes(jobject self, const jvalue *a) { (void)self; (void)a; return Z(JNI_TRUE); }

// ---- java.util.Scanner (Unity reads boot.config: new Scanner(in, "UTF-8").useDelimiter("\\z").next())

static jvalue sc_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *sc = new_obj("java/util/Scanner");
    sc->asset = a[0].l; // the InputStream (one of ours)
    return L(sc);
}

// The rest of the stream as one string (delimiter "\z" = end of input: all of it).
static jvalue sc_next(jobject self, const jvalue *a) {
    (void)a;
    jobj *sc = as_obj(self);
    jobj *in = sc ? as_obj((jobject)sc->asset) : NULL;
    if (!in || !in->asset) return L(NULL); // (NoSuchElementException)
    size_t cap = 4096, len = 0;
    char *text = malloc(cap);
    for (;;) {
        if (len + 4096 + 1 > cap) text = realloc(text, cap *= 2);
        int n = ((asset_read_fn)asset_fn("AAsset_read"))(in->asset, text + len, 4096);
        if (n <= 0) break;
        len += (size_t)n;
    }
    text[len] = 0;
    sc->len = len; // remembered: hasNext() is false afterwards
    sc->mark = 1;
    jobject s = jstr(text);
    free(text);
    return L(s);
}

static jvalue sc_has_next(jobject self, const jvalue *a) {
    (void)a;
    jobj *sc = as_obj(self);
    jobj *in = sc ? as_obj((jobject)sc->asset) : NULL;
    if (!in || !in->asset || sc->mark) return Z(JNI_FALSE);
    long left = ((asset_len_fn)asset_fn("AAsset_getRemainingLength"))(in->asset);
    return Z(left > 0 ? JNI_TRUE : JNI_FALSE);
}

static jvalue sc_self(jobject self, const jvalue *a) { (void)a; return L(self); }
static jvalue sc_close(jobject self, const jvalue *a) {
    jobj *sc = as_obj(self);
    if (sc) in_close((jobject)sc->asset, a);
    return V();
}

// ---- java.lang.String (Unity sizes buffers with String.length()) -------------------------

#include <ctype.h>

static const char *self_text(jobject self) { return java_text(self); }

static jvalue s_length(jobject self, const jvalue *a) { (void)a; return I((jint)strlen(self_text(self))); }
static jvalue s_is_empty(jobject self, const jvalue *a) { (void)a; return Z(self_text(self)[0] == 0); }
static jvalue s_equals(jobject self, const jvalue *a) {
    return Z(a[0].l && strcmp(self_text(self), java_text(a[0].l)) == 0);
}
static jvalue s_equals_ic(jobject self, const jvalue *a) {
    return Z(a[0].l && strcasecmp(self_text(self), java_text(a[0].l)) == 0);
}
static jvalue s_hash(jobject self, const jvalue *a) {
    (void)a;
    jint h = 0;
    for (const unsigned char *t = (const unsigned char *)self_text(self); *t; t++) h = 31 * h + *t;
    return I(h);
}
static jvalue s_char_at(jobject self, const jvalue *a) {
    const char *t = self_text(self);
    jvalue v;
    v.j = 0;
    v.c = (a[0].i >= 0 && (size_t)a[0].i < strlen(t)) ? (jchar)(unsigned char)t[a[0].i] : 0;
    return v;
}
static jvalue s_get_bytes(jobject self, const jvalue *a) {
    (void)a;
    const char *t = self_text(self);
    jsize n = (jsize)strlen(t);
    jbyteArray arr = jni->NewByteArray(&jni, n);
    if (n) jni->SetByteArrayRegion(&jni, arr, 0, n, (const jbyte *)t);
    return L(arr);
}
static jobject sub(const char *t, size_t from, size_t to) {
    size_t n = strlen(t);
    if (from > n) from = n;
    if (to > n) to = n;
    if (to < from) to = from;
    char *c = strndup(t + from, to - from);
    jobject r = jstr(c);
    free(c);
    return r;
}
static jvalue s_substring1(jobject self, const jvalue *a) {
    return L(sub(self_text(self), (size_t)(a[0].i < 0 ? 0 : a[0].i), (size_t)-1));
}
static jvalue s_substring2(jobject self, const jvalue *a) {
    return L(sub(self_text(self), (size_t)(a[0].i < 0 ? 0 : a[0].i), (size_t)(a[1].i < 0 ? 0 : a[1].i)));
}
static jvalue s_index_of_str(jobject self, const jvalue *a) {
    const char *t = self_text(self), *f = strstr(t, java_text(a[0].l));
    return I(f ? (jint)(f - t) : -1);
}
static jvalue s_index_of_char(jobject self, const jvalue *a) {
    const char *t = self_text(self), *f = strchr(t, a[0].i);
    return I(f ? (jint)(f - t) : -1);
}
static jvalue s_last_index_of_char(jobject self, const jvalue *a) {
    const char *t = self_text(self), *f = strrchr(t, a[0].i);
    return I(f ? (jint)(f - t) : -1);
}
static jvalue s_starts_with(jobject self, const jvalue *a) {
    const char *p = java_text(a[0].l);
    return Z(strncmp(self_text(self), p, strlen(p)) == 0);
}
static jvalue s_ends_with(jobject self, const jvalue *a) {
    const char *t = self_text(self), *p = java_text(a[0].l);
    size_t n = strlen(t), m = strlen(p);
    return Z(m <= n && strcmp(t + n - m, p) == 0);
}
static jvalue s_contains(jobject self, const jvalue *a) { return Z(strstr(self_text(self), java_text(a[0].l)) != NULL); }
static jvalue s_case(jobject self, int upper) {
    char *c = strdup(self_text(self));
    for (char *p = c; *p; p++) *p = (char)(upper ? toupper((unsigned char)*p) : tolower((unsigned char)*p));
    jobject r = jstr(c);
    free(c);
    return L(r);
}
static jvalue s_lower(jobject self, const jvalue *a) { (void)a; return s_case(self, 0); }
static jvalue s_upper(jobject self, const jvalue *a) { (void)a; return s_case(self, 1); }
static jvalue s_trim(jobject self, const jvalue *a) {
    (void)a;
    const char *t = self_text(self);
    size_t from = 0, to = strlen(t);
    while (from < to && (unsigned char)t[from] <= ' ') from++;
    while (to > from && (unsigned char)t[to - 1] <= ' ') to--;
    return L(sub(t, from, to));
}
static jvalue s_concat(jobject self, const jvalue *a) {
    const char *x = self_text(self), *y = java_text(a[0].l);
    char *c = malloc(strlen(x) + strlen(y) + 1);
    strcpy(c, x);
    strcat(c, y);
    jobject r = jstr(c);
    free(c);
    return L(r);
}
static jvalue s_replace(jobject self, const jvalue *a) {
    const char *t = self_text(self), *from = java_text(a[0].l), *to = java_text(a[1].l);
    size_t fl = strlen(from), tl = strlen(to);
    if (!fl) return L(self);
    size_t cap = strlen(t) * (tl > fl ? tl / fl + 2 : 1) + 1, n = 0;
    char *out = malloc(cap);
    for (const char *p = t; *p;) {
        if (strncmp(p, from, fl) == 0) {
            if (n + tl + 1 > cap) out = realloc(out, cap = (n + tl + 1) * 2);
            memcpy(out + n, to, tl);
            n += tl;
            p += fl;
        } else {
            if (n + 2 > cap) out = realloc(out, cap *= 2);
            out[n++] = *p++;
        }
    }
    out[n] = 0;
    jobject r = jstr(out);
    free(out);
    return L(r);
}
static jvalue s_value_of_int(jobject self, const jvalue *a) {
    (void)self;
    char t[24];
    snprintf(t, sizeof(t), "%d", a[0].i);
    return L(jstr(t));
}

// ---- platform answers Unity asks for at startup ---------------------------------------

extern const char *java_lib_dir; // jni_impl.c: where the APK's libraries are copied

// ClassLoader.findLibrary("il2cpp"): the path Unity then dlopen()s
static jvalue cl_find_library(jobject self, const jvalue *a) {
    (void)self;
    char path[512];
    snprintf(path, sizeof(path), "%s/lib%s.so", java_lib_dir, java_text(a[0].l));
    droid_log("java: findLibrary(%s) -> %s", java_text(a[0].l), path);
    return L(jstr(path));
}

static jvalue get_class(jobject self, const jvalue *a) { (void)a; return L(java_class_of(self)); }
static jvalue storage_mounted(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("mounted")); }
static jvalue answer_false(jobject self, const jvalue *a) { (void)self; (void)a; return Z(JNI_FALSE); }
static jvalue answer_void(jobject self, const jvalue *a) { (void)self; (void)a; return V(); }
static jvalue answer_zero_int(jobject self, const jvalue *a) { (void)self; (void)a; return I(0); } // PERMISSION_GRANTED / MODE_ALLOWED
static jvalue proc_uid(jobject self, const jvalue *a) { (void)self; (void)a; return I(10100); }       // the app's own uid
// Activity.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_*): the game's wish, logged and
// kept in <game>/orientation.txt ("portrait" / "landscape") for the phone view's Auto
static jvalue act_set_orientation(jobject self, const jvalue *a) {
    (void)self;
    const int o = a[0].i;
    const int portrait = o == 1 || o == 7 || o == 9 || o == 12;
    const int landscape = o == 0 || o == 6 || o == 8 || o == 11;
    droid_log("java: the game asks for orientation %d (%s)", o, portrait ? "portrait" : landscape ? "landscape" : "any");
    if (portrait || landscape) {
        char p[700];
        FILE *f = fopen(game_path(p, sizeof(p), "orientation.txt"), "w");
        if (f) { fputs(portrait ? "portrait\n" : "landscape\n", f); fclose(f); }
    }
    return V();
}
static jvalue answer_true(jobject self, const jvalue *a) { (void)self; (void)a; return Z(JNI_TRUE); }
static jvalue answer_null(jobject self, const jvalue *a) { (void)self; (void)a; return L(NULL); }
// AudioManager.getProperty: a phone's output rate and buffer size (our OpenSL mixer's: 48 kHz,
// 256 frames). CRI's sound engine (Dragon Ball Legends) sizes its buffers from them: unanswered,
// it sent empty ones and never played a sound. Its keys are stub constants: they read as their names
// Integer.parseInt: CRI's sound engine reads the two above as text and turns them into numbers
static jvalue integer_parse(jobject self, const jvalue *a) {
    (void)self;
    const char *t = java_text(a[0].l);
    return I(t ? (jint)strtol(t, NULL, 10) : 0);
}
static jvalue audio_property(jobject self, const jvalue *a) {
    (void)self;
    const char *key = java_text(a[0].l);
    const char *v = !key ? NULL : strstr(key, "FRAMES_PER_BUFFER") ? "256" : strstr(key, "SAMPLE_RATE") ? "48000" : NULL;
    droid_log("java: AudioManager.getProperty(%s) -> %s", key ? key : "?", v ? v : "null");
    return L(v ? jstr(v) : NULL);
}
static jvalue answer_zero(jobject self, const jvalue *a) { (void)self; (void)a; return I(0); }
static jvalue answer_zero_long(jobject self, const jvalue *a) { (void)self; (void)a; return J(0); }
static jvalue answer_self(jobject self, const jvalue *a) { (void)a; return L(self); }
static jvalue answer_empty_string(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("")); }

// miHoYo's device monitor (com/miHoYo/DeviceInfo/Device, in the games' own dex; the same library
// in each of their games): on a phone ActivityManager.MemoryInfo's totalMem / availMem and
// Debug.getPss, in bytes. As unknown stubs all three answered 0 (Genshin Impact polls them every
// few seconds, 2026-11-29). The console's memory as /proc/meminfo gives it (guest_heap.c).
void droid_mem_totals(size_t *total, size_t *avail); // guest_heap.c
long droid_mem_used_kb(void);
static jvalue mhy_memory_total(jobject self, const jvalue *a) {
    (void)self; (void)a;
    size_t total = 0, avail = 0;
    droid_mem_totals(&total, &avail);
    return J((jlong)total);
}
static jvalue mhy_memory_available(jobject self, const jvalue *a) {
    (void)self; (void)a;
    size_t total = 0, avail = 0;
    droid_mem_totals(&total, &avail);
    return J((jlong)avail);
}
static jvalue mhy_memory_app(jobject self, const jvalue *a) {
    (void)self; (void)a;
    const long kb = droid_mem_used_kb();
    return J(kb > 0 ? (jlong)kb * 1024 : 0);
}

// android.view.Display: the PS5's 1920x1080 at 60 Hz
static jvalue display_get(jobject self, const jvalue *a) { (void)self; (void)a; return L(new_obj("android/view/Display")); }
static jvalue display_width(jobject self, const jvalue *a) { (void)self; (void)a; return I(droid_game_w); }
static jvalue display_height(jobject self, const jvalue *a) { (void)self; (void)a; return I(droid_game_h); }
static jvalue display_refresh(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jvalue v;
    v.j = 0;
    v.f = 60.0f;
    return v;
}
// ---- EA's Blast (com.ea.blast: Plants vs. Zombies FREE): what its Java delegates answer -------
// (blast_host.c plays the Activity; these are the calls the engine makes back into its Java)
static jvalue blast_main_instance(jobject s, const jvalue *a) { (void)s; (void)a; return L(new_obj("com/ea/blast/MainActivity")); }
static jvalue blast_dpi(jobject s, const jvalue *a) {
    (void)s; (void)a;
    jvalue v;
    v.j = 0;
    v.f = 420.0f; // DisplayMetrics' xdpi / ydpi, as Hydroid says (jni_impl.c)
    return v;
}
static jvalue blast_one(jobject s, const jvalue *a) { (void)s; (void)a; return I(1); }
static jvalue blast_mounted(jobject s, const jvalue *a) { (void)s; (void)a; return I(2); } // MEDIA_MOUNTED
static jvalue blast_files_dir(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char p[300];
    return L(jstr(data_path(p, sizeof(p), "files")));
}
static jvalue blast_external_dir(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char p[300];
    return L(jstr(data_path(p, sizeof(p), "external")));
}
static jvalue blast_version(jobject s, const jvalue *a) {
    (void)s; (void)a;
    extern const char *droid_version_name; // app_main.c
    return L(jstr(droid_version_name && droid_version_name[0] ? droid_version_name : "1.0"));
}
static jvalue blast_lang(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr(droid_lang())); }
static jvalue blast_locale(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr(droid_locale_id())); }
static jvalue blast_model(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("Pixel 5")); }
static jvalue blast_maker(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("Google")); }
static jvalue blast_api(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("30")); }
static jvalue blast_os(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("11")); }
static jvalue blast_arch(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("arm64-v8a")); }
static jvalue blast_fpu(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("neon")); }
// AssetManager.openFd(name): an AssetFileDescriptor - its fd, start and length in the object's
// fields (0 length, 1 start, 2 fd). No such asset: null (Java throws FileNotFoundException).
int apk_asset_fd(const char *asset_name, const char *cache_dir, int64_t *start, int64_t *len); // apk.c
static jvalue am_open_fd(jobject s, const jvalue *a) {
    (void)s;
    const char *name = cstr(a[0].l);
    char cache[300];
    int64_t start = 0, len = 0;
    int fd = name ? apk_asset_fd(name, data_path(cache, sizeof(cache), "assetcache"), &start, &len) : -1;
    droid_log("java: AssetManager.openFd(%s) -> fd %d, at %lld, %lld bytes", name ? name : "?", fd,
              (long long)start, (long long)len);
    if (fd < 0) return L(NULL);
    jobj *o = new_obj("android/content/res/AssetFileDescriptor");
    o->field[0].j = len, o->field[1].j = start, o->field[2].i = fd;
    return L((jobject)o);
}
static jobj *afd(jobject s) {
    jobj *o = (jobj *)s;
    return o && o->magic == JOBJ_MAGIC ? o : NULL;
}
static jvalue afd_length(jobject s, const jvalue *a) { (void)a; jobj *o = afd(s); return J(o ? o->field[0].j : -1); }
static jvalue afd_start(jobject s, const jvalue *a) { (void)a; jobj *o = afd(s); return J(o ? o->field[1].j : 0); }
static jvalue afd_close(jobject s, const jvalue *a) {
    (void)a;
    jobj *o = afd(s);
    if (o && o->field[2].i > 0) close(o->field[2].i), o->field[2].i = -1;
    return V();
}
static jvalue afd_parcel_fd(jobject s, const jvalue *a) { (void)a; jobj *o = afd(s); return I(o ? o->field[2].i : -1); }
// EA's Blast: VirtualKeyboardAndroidDelegate.UserSetVisible(true) - the game wants Android's
// keyboard (a player's name). The console's own keyboard opens; what was typed goes to the game as
// its Java does: KeyboardAndroid.NativeOnCharacter(module, char) for each one, then Enter down / up,
// the keyboard's visibility told before and after. (Plants vs. Zombies FREE's "new user" screen
// waited for a keyboard that never came, 2026-11-27.)
static void *blast_sym(const char *name) {
    for (int i = 0; i < arm_module_count(); i++) {
        void *p = so_sym(arm_module(i), name);
        if (p) return arm_callback((uint64_t)(uintptr_t)p);
    }
    return NULL;
}
static volatile int blast_kb_open;
static void *blast_keyboard_run(void *arg) {
    jobject self = arg;
    void *env = arm_jni_env();
    int32_t (*module_id)(void *, jobject) = blast_sym("Java_com_ea_blast_ModuleCatalog_NativeGetModuleTypeIdVirtualKeyboard");
    void (*on_char)(void *, jobject, int32_t, int32_t) = blast_sym("Java_com_ea_blast_KeyboardAndroid_NativeOnCharacter");
    void (*key_down)(void *, jobject, int32_t, int32_t, int32_t) = blast_sym("Java_com_ea_blast_KeyboardAndroid_NativeOnKeyDown");
    void (*key_up)(void *, jobject, int32_t, int32_t, int32_t) = blast_sym("Java_com_ea_blast_KeyboardAndroid_NativeOnKeyUp");
    void (*visible)(void *, jobject, int32_t, uint8_t) = blast_sym("Java_com_ea_blast_KeyboardAndroid_NativeOnKeyboardVisibilityChanged");
    const int32_t mod = module_id ? module_id(env, (jobject)find_class("com/ea/blast/ModuleCatalog")) : 0;
    char typed[256];
    if (visible) visible(env, self, mod, 1);
    int rc = droid_keyboard_ask(NULL, "", 0, typed, sizeof(typed));
    if (rc < 0) { // no keyboard on this console: a name typed for the player, so the game goes on
        snprintf(typed, sizeof(typed), "Player");
        rc = 1;
        droid_log("java: Blast keyboard: none on this console, \"%s\" typed for you", typed);
    }
    if (rc == 1 && on_char) {
        for (const unsigned char *p = (const unsigned char *)typed; *p;) { // UTF-8 -> code points
            int32_t c;
            if (*p < 0x80) c = *p++;
            else if ((*p & 0xe0) == 0xc0 && p[1]) c = (*p & 0x1f) << 6 | (p[1] & 0x3f), p += 2;
            else if ((*p & 0xf0) == 0xe0 && p[1] && p[2]) c = (*p & 0x0f) << 12 | (p[1] & 0x3f) << 6 | (p[2] & 0x3f), p += 3;
            else { p++; continue; }
            on_char(env, self, mod, c);
        }
        if (key_down) key_down(env, self, mod, 66, 1); // KEYCODE_ENTER, from the virtual keyboard
        if (key_up) key_up(env, self, mod, 66, 1);
    }
    if (visible) visible(env, self, mod, 0);
    droid_log("java: Blast keyboard: %s", rc == 1 ? "text given to the game" : rc == 0 ? "cancelled" : "no keyboard on this console");
    blast_kb_open = 0;
    return NULL;
}
static jvalue blast_keyboard_show(jobject self, const jvalue *a) {
    if (!a[0].z || blast_kb_open) return V(); // hide, or one open already
    blast_kb_open = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, blast_keyboard_run, self) == 0) pthread_detach(t);
    else blast_kb_open = 0;
    return V();
}
static jvalue blast_keyboard_visible(jobject s, const jvalue *a) { (void)s; (void)a; return Z(blast_kb_open ? JNI_TRUE : JNI_FALSE); }
// ---- Epic Online Services (com.epicgames.mobile.eossdk.EOSSDK): the SDK's Java side ------------
// Any game with libEOSSDK.so signs in through it (Among Us: its guest and Epic accounts, its online
// play). verifyPlatformsOptions answered false by the stub was EOS_InvalidParameters: no platform,
// every sign-in failed, the game offered offline only (2026-11-27). As its Java: the options are
// kept and it says yes; the keychain (the saved login, Android's encrypted preferences) is a file
// per key in the game's folder; the OS, the store it came from, the screen's orientation.
static void eos_key_path(const char *key, char *out, size_t n) {
    char dir[300], safe[96];
    size_t o = 0;
    for (const char *p = key ? key : ""; *p && o + 1 < sizeof(safe); p++)
        safe[o++] = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' ? *p : '_';
    safe[o] = 0;
    mkdir(data_path(dir, sizeof(dir), "eos_keychain"), 0777);
    snprintf(out, n, "%s/%s", dir, safe[0] ? safe : "_");
}
static jvalue eos_keychain_read(jobject s, const jvalue *a) {
    (void)s;
    char path[420];
    eos_key_path(cstr(a[0].l), path, sizeof(path));
    FILE *f = fopen(path, "rb");
    droid_log("java: EOS keychain read %s: %s", cstr(a[0].l) ? cstr(a[0].l) : "?", f ? "found" : "nothing saved");
    if (!f) return L(jstr("")); // (its Java: getString(key, ""))
    static __thread char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    return L(jstr(buf));
}
static jvalue eos_keychain_write(jobject s, const jvalue *a) {
    (void)s;
    char path[420];
    const char *v = cstr(a[1].l);
    eos_key_path(cstr(a[0].l), path, sizeof(path));
    FILE *f = fopen(path, "wb");
    droid_log("java: EOS keychain write %s (%zu chars): %s", cstr(a[0].l) ? cstr(a[0].l) : "?", v ? strlen(v) : 0, f ? "saved" : "FAILED");
    if (!f) return Z(JNI_FALSE);
    if (v) fwrite(v, 1, strlen(v), f);
    fclose(f);
    return Z(JNI_TRUE);
}
static jvalue eos_true(jobject s, const jvalue *a) { (void)s; (void)a; return Z(JNI_TRUE); }
static jvalue eos_landscape(jobject s, const jvalue *a) { (void)s; (void)a; return I(droid_game_w >= droid_game_h ? 2 : 1); } // Configuration.ORIENTATION_*
static jvalue eos_os(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("11")); } // Build.VERSION.RELEASE (API 30)
static jvalue eos_market(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("com.android.vending")); }
// PrewarmURL / LaunchURL: Chrome's custom tab for the Epic account's web login. No browser here:
// "no custom tab" (LaunchUrlResult.CUSTOM_TAB_EXCEPTION), as its Java on a phone without one.
static jvalue eos_no_tab(jobject s, const jvalue *a) {
    (void)s;
    droid_log("java: EOS: a web login asked (%s): no browser on this console", cstr(a[0].l) ? cstr(a[0].l) : "?");
    return J(4);
}
// getRealMetrics(DisplayMetrics): FalsoJNI's DisplayMetrics fields (widthPixels...) are fixed already
static jvalue language_tag(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_locale_tag())); }

extern const char *java_apk_path; // jni_impl.c
extern const char *java_package; // jni_impl.c
extern int droid_java_version_code; // jni_impl.c
extern const char *droid_java_version_name; // jni_impl.c
static jvalue pm_object(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static jobject pm;
    if (!pm) pm = (jobject)new_obj("com/epicgames/ue4/PackageManager"); // (Unreal only: others keep FalsoJNI's)
    return L(pm);
}
static jvalue pi_object(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static jobject pi;
    if (!pi) pi = (jobject)new_obj("com/epicgames/ue4/PackageInfo");
    return L(pi);
}
// The packages a phone really has installed, the ones every Android ships plus the store apps a
// Redmi 24049RN28L carries (its own list, from `pm list packages`). Easy Anti-Cheat walks it
// looking for root managers, emulators and cheat tools; an empty list is a device unlike any other.
static const char *const phone_packages[] = {
    "com.epicgames.fortnite", "com.android.vending", "com.google.android.gms",
    "com.google.android.gsf", "com.google.android.gsf.login", "com.google.android.packageinstaller",
    "com.google.android.permissioncontroller", "com.google.android.webview", "com.android.webview",
    "com.google.android.syncadapters.contacts", "com.google.android.syncadapters.calendar",
    "com.google.android.backuptransport", "com.google.android.configupdater",
    "com.google.android.ext.services", "com.google.android.ext.shared", "com.google.android.partnersetup",
    "com.google.android.apps.maps", "com.google.android.apps.photos", "com.google.android.apps.docs",
    "com.google.android.apps.youtube.music", "com.google.android.youtube", "com.google.android.gm",
    "com.google.android.calendar", "com.google.android.contacts", "com.google.android.dialer",
    "com.google.android.apps.messaging", "com.google.android.deskclock", "com.google.android.calculator",
    "com.google.android.keep", "com.google.android.videos", "com.google.android.apps.restore",
    "com.google.android.modulemetadata", "com.google.android.networkstack.permissionconfig",
    "com.google.android.apps.wellbeing", "com.google.android.inputmethod.latin",
    "com.google.android.tts", "com.google.android.printservice.recommendation", "com.google.android.markup",
    "com.android.chrome", "com.android.vending.installer", "com.android.settings",
    "com.android.shell", "com.android.systemui", "com.android.phone", "com.android.bluetooth",
    "com.android.providers.settings", "com.android.providers.media", "com.android.providers.contacts",
    "com.android.providers.calendar", "com.android.providers.downloads", "com.android.providers.telephony",
    "com.android.keychain", "com.android.certinstaller", "com.android.packageinstaller",
    "com.android.documentui", "com.android.externalstorage", "com.android.webview",
    "com.android.wallpaper", "com.android.wallpaperbackup", "com.android.mms.service",
    "com.miui.home", "com.miui.securitycenter", "com.miui.gallery", "com.miui.calculator",
    "com.miui.notes", "com.miui.weather2", "com.miui.player", "com.miui.videoplayer",
    "com.miui.screenrecorder", "com.miui.securityadd", "com.miui.packageinstaller",
    "com.miui.miwallpaper", "com.miui.cloudservice", "com.miui.cloudbackup",
    "com.miui.extraphoto", "com.miui.fm", "com.miui.compass", "com.miui.bugreport",
    "com.xiaomi.mipicks", "com.xiaomi.misettings", "com.xiaomi.xmsf", "com.xiaomi.account",
    "com.xiaomi.finddevice", "com.xiaomi.scanner", "com.xiaomi.glgm", "com.xiaomi.mircs",
    "com.mi.globalbrowser", "com.miui.cleanmaster", "com.miui.mediaeditor",
    "com.termux", "com.android.documentsui", "com.android.launcher3",
};
static jobj *new_list(const char *cls); // (below: the java/util lists)
static void list_push(jobj *l, jobject v);
static jvalue pm_installed(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobj *list = new_list("java/util/ArrayList");
    if (!list) return L(NULL);
    const int n = (int)(sizeof(phone_packages) / sizeof(phone_packages[0]));
    for (int i = 0; i < n; i++) {
        jobj *pi = new_obj("com/epicgames/ue4/PackageInfo");
        if (!pi) break;
        pi->field[0].l = (jobject)jstr(phone_packages[i]);
        list_push(list, (jobject)pi);
    }
    static int told;
    if (told++ < 3) droid_log("java: getInstalledPackages -> %d package(s)", n);
    return L((jobject)list);
}
static jvalue pm_for_uid(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobj *arr = new_obj("[Ljava/lang/String;");
    return L((jobject)arr);
}
static jvalue pi_long_version(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jvalue v; v.j = (jlong)droid_java_version_code;
    return v;
}
static jvalue ai_object(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static jobject ai;
    if (!ai) ai = (jobject)new_obj("com/epicgames/ue4/ApplicationInfo");
    return L(ai);
}
static jvalue ctx_package_name(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr(java_package ? java_package : ""));
}
static jvalue ctx_version_code(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jvalue v; v.i = droid_java_version_code;
    return v;
}
static jvalue env_ext_storage(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr("file:/sdcard"));
}
static jvalue ctx_dir_files(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char p[300], u[310];
    snprintf(u, sizeof(u), "file:%s", game_path(p, sizeof(p), "files"));
    mkdir(p, 0777);
    return L(jstr(u));
}
static jvalue ctx_dir_cache(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char p[300], u[310];
    snprintf(u, sizeof(u), "file:%s", game_path(p, sizeof(p), "cache"));
    mkdir(p, 0777);
    return L(jstr(u));
}
static jvalue ctx_dir_obb(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char p[300], u[310];
    snprintf(u, sizeof(u), "file:%s", game_path(p, sizeof(p), "obb"));
    return L(jstr(u));
}
static jvalue ctx_dir_data(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr(game_dir));
}
static jvalue ctx_apk_path(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr(java_apk_path ? java_apk_path : ""));
}

// GameActivity.AndroidThunkJava_GetMetaData* (Unreal): the manifest's <meta-data> values. Unreal
// counts on its own (ue4.displaymetrics.dpi split on commas, element 0 read unchecked: a null
// answer was a read at 0 in ComputePhysicalScreenDensity)
#include "apk.h"
#include "game_file.h"
static int ue_meta(jobject key, char *out, size_t n, long *num) {
    static uint8_t *man;
    static size_t man_len;
    if (!man) man = apk_load("AndroidManifest.xml", &man_len);
    const char *k = cstr(key);
    int got = 0;
    // the keys GameActivity.java works out itself instead of reading the manifest (Unreal 5 names
    // them "unreal.*": Fortnite parsed "unreal.displaymetrics.dpi" into xdpi,ydpi,densityDpi and read
    // the first of none - a read at 0x8, its game thread's end, 2026-11-29)
    if (k && !strcmp(k, "ue4.displaymetrics.dpi")) { // DisplayMetrics xdpi,ydpi: a phone's 320
        snprintf(out, n, "320.0,320.0");
        *num = 320;
        got = 1;
    } else if (k && !strcmp(k, "unreal.displaymetrics.dpi")) { // xdpi,ydpi,densityDpi ("###.##" each)
        snprintf(out, n, "320,320,320");
        *num = 320;
        got = 1;
    } else if (k && !strcmp(k, "unreal.displaymetrics.metrics")) { // DisplayMetrics' public fields, "name;value;..."
        snprintf(out, n, "density;2.0;densityDpi;320;heightPixels;%d;scaledDensity;2.0;widthPixels;%d;xdpi;320.0;ydpi;320.0",
                 droid_game_h, droid_game_w);
        got = 1;
    } else if (k && !strcmp(k, "unreal.display")) { // Display's (no public fields), then its real size
        snprintf(out, n, "realWidth;%d;realHeight;%d", droid_game_w, droid_game_h);
        got = 1;
    } else if (k && (!strcmp(k, "audiomanager.framesPerBuffer") || !strcmp(k, "audiomanager.optimalSampleRate"))) {
        // AudioManager's output buffer and rate, as audio_property answers them (our OpenSL mixer's
        // 256 frames at 48 kHz). Unanswered, Unreal's audio mixer used 4-frame buffers: its two audio
        // threads spun on 12000 callbacks a second, about two cores (Fortnite, 2026-11-29)
        *num = k[13] == 'f' ? 256 : 48000;
        snprintf(out, n, "%ld", *num);
        got = 1;
    } else if (k && (!strcmp(k, "ue4.getUsedMemory") || !strcmp(k, "unreal.getUsedMemory"))) {
        // KB in use (GameActivity: Debug.MemoryInfo.getTotalPss, in KB). Answered as 1 GB in bytes once:
        // Fortnite read 1 TB in use ("CPU:1048576.00MB" in its memory heartbeat), streamed its textures
        // and characters out and in again all the time and kept everything low (2026-11-29)
        long droid_mem_used_kb(void); // guest_heap.c
        *num = droid_mem_used_kb();
        snprintf(out, n, "%ld", *num);
        got = 1;
    } else {
        got = man && k && axml_meta(man, man_len, k, out, n, num);
    }
    static int told;
    if (told++ < 40) droid_log("java: manifest meta-data %s = %s", k ? k : "(null)", got ? out : "(none)");
    return got;
}
// Fortnite's own platform checks, all of them missing (each answered "0 / null" from the stub):
// GetMarketSource says which store installed the game (Android's is 0: Google Play's manifest
// carries market=googleplay), GetInstalledStores the same as a bit set, IGPI whether Google Play
// Integrity is in use (on a phone it is 1: Fortnite asks the store for an integrity token),
// GetAndroidId the ANDROID_ID the game sends itself, and GetFunnelId / GetAdvertisingId the ids
// its analytics carry. A game that answers 0 to all of them is not one from a store.

// ---- the rest of Unreal's Java surface, all of it missing (each answered "0 / null") ----------
// AndroidThunkJava_* is Unreal's own Java: the game asks for these by name and a phone answers
// every one. Hydroid's table had the ones its other games use and nothing for these, so Fortnite's
// platform checks (store, integrity, device) read "null" on every call - a device no phone is.
static jvalue ue_str_empty(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
static jvalue ue_long_zero(jobject s, const jvalue *a) { (void)s; (void)a; jvalue v; v.j = 0; return v; }
static jvalue ue_float_zero(jobject s, const jvalue *a) { (void)s; (void)a; jvalue v; v.f = 0.0f; return v; }
static jvalue ue_timezone(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("America/Mexico_City")); }
static jvalue ue_orientation(jobject s, const jvalue *a) { (void)s; (void)a; return I(1); } // portrait
static jvalue ue_referrer(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("google-play")); }
static jvalue ue_fontdir(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("/system/fonts")); }
static jvalue ue_false_val(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
static jvalue ue_int_zero(jobject s, const jvalue *a) { (void)s; (void)a; return I(0); }
static jvalue ue_int_one(jobject s, const jvalue *a) { (void)s; (void)a; return I(1); }
static jvalue ue_null_val(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }
static jvalue ue_true_noop(jobject s, const jvalue *a) { (void)s; (void)a; return Z(1); }
static jvalue ue_abn_dir(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char p[300];
    game_path(p, sizeof(p), "files");
    mkdir(p, 0777);
    return L(jstr(p));
}
static jvalue ue_clipboard_paste(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
// AndroidThunkJava_GetInputDeviceInfo(int): a real device id's info. The DualSense the console
// reports; the phone has the same shape for its touchscreen.
static jvalue ue_input_device_info(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("com/epicgames/unreal/GameActivity$InputDeviceInfo"));
}
// SharedPreferences (read/write): the phone keeps them; a null here made the game think its saved
// settings never existed. FalsoJNI's SharedPreferences object already answers the get/set calls,
// these are the GameActivity-level helpers that reach it.
static jvalue ue_pref_str(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
static jvalue ue_pref_int(jobject s, const jvalue *a) { (void)s; (void)a; return a && a[2].l ? a[2] : I(0); }
static jvalue ue_pref_bool(jobject s, const jvalue *a) { (void)s; (void)a; return (a && a[2].i) ? Z(1) : Z(0); }
// PSO program service (Unreal's shader pipeline): the phone answers "ready" and "not failed".
static jvalue ue_pso_ready(jobject s, const jvalue *a) { (void)s; (void)a; return Z(1); }
static jvalue ue_pso_failed(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
// EOS overlay (the in-game browser): nothing is shown on a console, and that is what "no" means.
static jvalue eos_overlay_dpi(jobject s, const jvalue *a) { (void)s; (void)a; jvalue v; v.f = 1.0f; return v; }
// Google Play Games: a phone without it answers every call with nothing to report.
static jvalue gpg_void(jobject s, const jvalue *a) { (void)s; (void)a; return V(); }
// java.lang.Thread.currentThread(): the object FalsoJNI already models for the running thread.
static jvalue thread_current(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("java/lang/Thread"));
}
// java.lang.reflect.Proxy.isProxyClass: the game uses it to tell a hook apart from a real object
// (a hooked service is a dynamic proxy). Nothing here is one, so the honest answer is "no".
static jvalue proxy_is_proxy(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }


// ---- Into the Dead 2 (Unity + Firebase + Tapjoy + FMOD): 111 methods it asks for --------------
// Every one of these was answered by the empty stub ("answers 0 / null"). The engine's own loop,
// com.unity3d.player.UnityPlayer.executeMainThreadJobs, is among them: without it the game drew
// its splash screen and stayed there (the log's UnityMain thread inside pread64, every job worker
// waiting on it).
static jvalue up_main_jobs(jobject s, const jvalue *a) { (void)s; (void)a; return V(); }
static jvalue up_game_state(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
static jvalue up_network_proxy(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
static jvalue up_is_uaal(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
static jvalue up_load_lib(jobject s, const jvalue *a) { (void)s; (void)a; return Z(1); }
// com.pikpok.Utilities: the two folders the game writes its settings and downloads to
static jvalue pikpok_ext_path(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char p2[300], u[320];
    game_path(p2, sizeof(p2), "files");
    mkdir(p2, 0777);
    snprintf(u, sizeof(u), "%s", p2);
    return L(jstr(u));
}
static jvalue pikpok_int_path(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L(jstr("/data/data/com.pikpok.dr2.play"));
}
// Firebase / Crashlytics / Analytics / Messaging / Tapjoy / advertising: a phone answers each of
// these, and every one is a call the game awaits. Nothing to report here, so: done, empty or zero.
static jvalue fb_null_task(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }
static jvalue fb_app(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("com/google/firebase/FirebaseApp")); }
static jvalue fb_options(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("com/google/firebase/FirebaseOptions")); }
static jvalue fb_builder(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("com/google/firebase/FirebaseOptions$Builder")); }
static jvalue fb_str_empty(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
static jvalue fb_true(jobject s, const jvalue *a) { (void)s; (void)a; return Z(1); }
static jvalue fb_set(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("java/util/HashSet")); }
static jvalue fmod_am(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("org/fmod/FmodAndroidAudioManager")); }
// android.view / graphics / database / media: the view calls River (DR2) makes on its activity
static jvalue view_int_zero(jobject s, const jvalue *a) { (void)s; (void)a; return I(0); }
static jvalue view_rect_w(jobject s, const jvalue *a) { (void)s; (void)a; return I(1920); }
static jvalue view_rect_h(jobject s, const jvalue *a) { (void)s; (void)a; return I(1080); }
static jvalue cursor_zero(jobject s, const jvalue *a) { (void)s; (void)a; return I(0); }
static jvalue cursor_false(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
static jvalue uri_build(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/net/Uri")); }
static jvalue uri_builder(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/net/Uri$Builder")); }
static jvalue locale_list(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/os/LocaleList")); }
static jvalue locale_one(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("java/util/Locale")); }
static jvalue sensor_null(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }
static jvalue file_uri(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("java/net/URI")); }
static jvalue url_obj(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("java/net/URL")); }
static jvalue stack_trace_el(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("java/lang/StackTraceElement")); }
static jvalue dex_loader(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("dalvik/system/DexClassLoader")); }
static jvalue classloader_find(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }
static jvalue activity_code_cache(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("java/io/File"));
}
static jvalue activity_null(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }
static jvalue media_route_info(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/media/MediaRouter$RouteInfo")); }
static jvalue display_obj(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/view/Display")); }
static jvalue window_metrics(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/view/WindowMetrics")); }
static jvalue rect_obj(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/graphics/Rect")); }
static jvalue pfd_zero(jobject s, const jvalue *a) { (void)s; (void)a; return I(-1); }
static jvalue ad_id_info(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }


// ---- Roblox (com.roblox.*): its own Java, asked for by name through JNI --------------------
// Roblox runs its Java inside the APK; there is no VM here, so every one of these was answered by
// the empty stub ("0 / null") and its startup waited (SessionReporter, NativeGLJavaInterface,
// MediaCodecInfoUtils, the OTA and system-dialog classes). They are answered the way a phone
// answers them: nothing to report, nothing to show, "ready".
static jvalue rb_void(jobject s, const jvalue *a) { (void)s; (void)a; return V(); }
// NativeQuoteInterface.requestResponse(byte[]) -> byte[]: Roblox hands its quote layer a request
// and waits for the answer before it writes anything to the network. Answered null, the caller
// never sends (the session sits at "0 B out" and the server drops it at 120 s). The same array
// goes back: the layer's own parsing then sees a well-formed (empty) answer.
static jvalue rb_quote_response(jobject s, const jvalue *a) {
    (void)s;
    return (a && a[0].l) ? L(a[0].l) : L(NULL);
}
// android/os/LocaleList.size(): one locale here
static jvalue rb_locale_size(jobject s, const jvalue *a) { (void)s; (void)a; return I(1); }
// org/fmod/FMOD.getAssetManager(): the APK's asset manager (FMOD reads its banks from it)
static jvalue rb_fmod_assets(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("android/content/res/AssetManager"));
}
static jvalue rb_false(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
static jvalue rb_true(jobject s, const jvalue *a) { (void)s; (void)a; return Z(1); }
static jvalue rb_zero(jobject s, const jvalue *a) { (void)s; (void)a; return I(0); }
static jvalue rb_long_zero(jobject s, const jvalue *a) { (void)s; (void)a; jvalue v; v.j = 0; return v; }
static jvalue rb_null(jobject s, const jvalue *a) { (void)s; (void)a; return L(NULL); }
static jvalue rb_empty_str(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
static jvalue rb_version(jobject s, const jvalue *a) {
    (void)s; (void)a;
    extern const char *droid_java_version_name; // jni_impl.c
    const char *v = droid_java_version_name && droid_java_version_name[0] ? droid_java_version_name : "2.600.0";
    return L(jstr(v));
}
// com.roblox.client.startup.NativeHelper: the shell's own callbacks. Each one tells the game an
// app milestone happened; here the milestones are ours, so they are acknowledged and recorded.
static jvalue rb_main_activity(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("com/roblox/client/startup/MainGameActivity"));
}
static jvalue rb_native_helper(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("com/roblox/client/startup/NativeHelper"));
}
// InitParams / StartAppParams: the values the engine reads off them. A phone answers false/false/
// false for potato/tablet/VR and 0 for the pioneer place id.
static jvalue rb_vr_context(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("android/app/Activity"));
}
// IPlatformSystemDialogHandler (the native system dialogs): available, and every request is
// dismissed at once - a phone with no dialog queue.
static jvalue rb_dialog_ctor(jobject s, const jvalue *a) { (void)s; (void)a; return V(); }
// NativePurchaseContext.create(..): the object the purchase prompt takes
static jvalue rb_purchase_ctx(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("com/roblox/engine/jni/autovalue/NativePurchaseContext"));
}
// Locale.getScript / getVariant: a phone in Spanish (Mexico) answers latn / ""
static jvalue rb_locale_script(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("Latn")); }
// androidx WindowInsetsCompat$Type constants: the inset type ids Android uses
static jvalue rb_inset_status_bars(jobject s, const jvalue *a) { (void)s; (void)a; return I(1); }
static jvalue rb_inset_nav_bars(jobject s, const jvalue *a) { (void)s; (void)a; return I(2); }
static jvalue rb_inset_caption(jobject s, const jvalue *a) { (void)s; (void)a; return I(4); }
static jvalue rb_inset_ime(jobject s, const jvalue *a) { (void)s; (void)a; return I(8); }
static jvalue rb_inset_system_bars(jobject s, const jvalue *a) { (void)s; (void)a; return I(3); }
static jvalue rb_inset_system_gestures(jobject s, const jvalue *a) { (void)s; (void)a; return I(16); }
static jvalue rb_inset_mandatory_gestures(jobject s, const jvalue *a) { (void)s; (void)a; return I(32); }
static jvalue rb_inset_tappable(jobject s, const jvalue *a) { (void)s; (void)a; return I(64); }
static jvalue rb_inset_display_cutout(jobject s, const jvalue *a) { (void)s; (void)a; return I(128); }
// GameActivity (androidx) insets and IME helpers
static jvalue rb_insets(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("androidx/core/graphics/Insets"));
}
// MediaCodecInfoUtils.getVideoCodecs(): the codecs a phone advertises. An empty array meant "no
// codecs at all" and Roblox waited; one H.264 entry is what every Android has.
static jvalue rb_video_codecs(jobject s, const jvalue *a) {
    (void)s; (void)a;
    return L((jobject)new_obj("[Lcom/roblox/engine/jni/video/VideoCodecCapability;"));
}
// NetworkUtils.getPublicIPv4Addresseses(): the phone's own public address is asked from inside the
// game; an empty string makes Roblox try its fallback endpoints.
static jvalue rb_public_ip(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("")); }
// SessionReporter: the last account that used this install (none here) and the report itself.
static jvalue rb_session_report(jobject s, const jvalue *a) { (void)s; (void)a; return V(); }

static jvalue ue_market_source(jobject self, const jvalue *a) { (void)self; (void)a; return I(0); }
static jvalue ue_installed_stores(jobject self, const jvalue *a) { (void)self; (void)a; return I(1); }
static jvalue ue_igpi(jobject self, const jvalue *a) { (void)self; (void)a; return Z(1); }
static jvalue ue_android_id(jobject self, const jvalue *a) {
    (void)self; (void)a;
    extern const char *java_android_id(void); // (Android's own, stable across launches)
    return L(jstr(java_android_id()));
}
static jvalue ue_funnel_id(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("")); }
static jvalue ue_advertising_id(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr("00000000-0000-0000-0000-000000000000"));
}
static jvalue ue_true(jobject self, const jvalue *a) { (void)self; (void)a; return Z(1); }
static jvalue ue_meta_string(jobject self, const jvalue *a) {
    (void)self;
    char v[512];
    long num = 0;
    return L(ue_meta(a[0].l, v, sizeof(v), &num) ? jstr(v) : NULL);
}
static jvalue ue_meta_int(jobject self, const jvalue *a) {
    (void)self;
    char v[512];
    long num = 0;
    jvalue r;
    r.j = 0;
    r.i = ue_meta(a[0].l, v, sizeof(v), &num) ? (jint)num : 0;
    return r;
}
static jvalue ue_meta_bool(jobject self, const jvalue *a) {
    (void)self;
    char v[512];
    long num = 0;
    return Z(ue_meta(a[0].l, v, sizeof(v), &num) && (num != 0 || !strcmp(v, "true")));
}
static jvalue ue_meta_has(jobject self, const jvalue *a) {
    (void)self;
    char v[512];
    long num = 0;
    return Z(ue_meta(a[0].l, v, sizeof(v), &num));
}

static jvalue obb_dirs(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobjectArray arr = jni->NewObjectArray(&jni, 1, NULL, NULL);
    char obb[300], url[310];
    snprintf(url, sizeof(url), "file:%s", game_path(obb, sizeof(obb), "obb"));
    jni->SetObjectArrayElement(&jni, arr, 0, (jobject)strdup(url));
    return L(arr);
}

// ---- SharedPreferences (Unity's PlayerPrefs = the game's saves) --------------------------
// One store per name, kept in APP0/data/prefs/<name>.txt as lines "<type> <key>\t<value>"
// (type: i int, l long, f float, b boolean, s string).

typedef struct {
    char type;
    char *key, *value;
} pref;

typedef struct prefs_store {
    char name[128];
    pref *items;
    int count, cap;
    struct prefs_store *next;
} prefs_store;

static prefs_store *stores;
static pthread_mutex_t prefs_lock = PTHREAD_MUTEX_INITIALIZER;

static void prefs_path(const prefs_store *st, char *out, size_t n) {
    snprintf(out, n, "%s/prefs/%s.txt", game_data_dir, st->name);
}

static void prefs_put_raw(prefs_store *st, char type, const char *key, const char *value) {
    for (int i = 0; i < st->count; i++)
        if (strcmp(st->items[i].key, key) == 0) {
            free(st->items[i].value);
            st->items[i].value = strdup(value);
            st->items[i].type = type;
            return;
        }
    if (st->count == st->cap) st->items = realloc(st->items, sizeof(pref) * (size_t)(st->cap = st->cap ? st->cap * 2 : 16));
    st->items[st->count].type = type;
    st->items[st->count].key = strdup(key);
    st->items[st->count].value = strdup(value);
    st->count++;
}

static prefs_store *prefs_open(const char *name) {
    pthread_mutex_lock(&prefs_lock);
    prefs_store *st = stores;
    while (st && strcmp(st->name, name) != 0) st = st->next;
    if (!st) {
        st = calloc(1, sizeof(*st));
        snprintf(st->name, sizeof(st->name), "%s", name);
        st->next = stores;
        stores = st;
        char path[512];
        prefs_path(st, path, sizeof(path));
        FILE *f = fopen(path, "r");
        if (f) {
            // a line of any length: a 4 KB line buffer cut long values short and the rest of
            // the line was lost - Stumble Guys saves its controls as 4 KB of JSON ("ClassicInput"),
            // read back cut: "JSON parse error: Invalid value", its start stopped (2026-11-27)
            size_t cap = 4096, len = 0;
            char *line = malloc(cap), chunk[4096];
            while (line && fgets(chunk, sizeof(chunk), f)) {
                const size_t n = strlen(chunk);
                if (len + n + 1 > cap) {
                    char *grown = realloc(line, (cap = (len + n + 1) * 2));
                    if (!grown) break;
                    line = grown;
                }
                memcpy(line + len, chunk, n + 1);
                len += n;
                if (len && line[len - 1] != '\n' && !feof(f)) continue; // (the line goes on)
                line[strcspn(line, "\n")] = 0;
                len = 0;
                char *tab = strchr(line, '\t');
                if (strlen(line) < 3 || line[1] != ' ' || !tab) continue;
                // a line of exactly 4095 characters was cut by that old buffer and saved so: its
                // value is a broken piece, dropped (the game's default instead)
                if (strlen(line) == 4095) {
                    *tab = 0;
                    droid_log("java: SharedPreferences %s: %s was cut by an older Hydroid, dropped", name, line + 2);
                    continue;
                }
                *tab = 0;
                prefs_put_raw(st, line[0], line + 2, tab + 1);
            }
            free(line);
            fclose(f);
        }
        droid_log("java: SharedPreferences %s (%d saved values)", name, st->count);
    }
    pthread_mutex_unlock(&prefs_lock);
    return st;
}

static void prefs_save(prefs_store *st) {
    char path[512];
    char dir[300];
    mkdir(data_path(dir, sizeof(dir), "prefs"), 0777);
    prefs_path(st, path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < st->count; i++)
        fprintf(f, "%c %s\t%s\n", st->items[i].type, st->items[i].key, st->items[i].value);
    fclose(f);
}

static const pref *prefs_find(prefs_store *st, const char *key) {
    for (int i = 0; i < st->count; i++)
        if (strcmp(st->items[i].key, key) == 0) return &st->items[i];
    return NULL;
}

static prefs_store *store_of(jobject self) {
    jobj *o = as_obj(self);
    return o ? (prefs_store *)o->asset : NULL;
}

static jvalue sp_get(jobject self, const jvalue *a) {
    (void)a;
    jobj *p = new_obj("android/content/SharedPreferences");
    p->asset = prefs_open(self ? java_text(a[0].l) : "prefs");
    return L(p);
}
static jvalue sp_get_activity(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobj *p = new_obj("android/content/SharedPreferences");
    p->asset = prefs_open("activity");
    return L(p);
}
static jvalue sp_edit(jobject self, const jvalue *a) {
    (void)a;
    jobj *e = new_obj("android/content/SharedPreferences$Editor");
    e->asset = store_of(self);
    return L(e);
}

// A value is read back only as the type it was saved with: on Android getString of an int
// throws (ClassCastException) and Unity's PlayerPrefs gives the default. (Subway read its
// int language setting as the culture "1".)
#define SP_FIND(t)                                                  \
    prefs_store *st = store_of(self);                               \
    const pref *p = st ? prefs_find(st, java_text(a[0].l)) : NULL; \
    if (p && p->type != (t)) p = NULL
static jvalue sp_get_int(jobject self, const jvalue *a) { SP_FIND('i'); return I(p ? atoi(p->value) : a[1].i); }
static jvalue sp_get_long(jobject self, const jvalue *a) { SP_FIND('l'); return J(p ? strtoll(p->value, NULL, 10) : a[1].j); }
static jvalue sp_get_float(jobject self, const jvalue *a) {
    SP_FIND('f');
    jvalue v;
    v.j = 0;
    v.f = p ? strtof(p->value, NULL) : a[1].f;
    return v;
}
static jvalue sp_get_bool(jobject self, const jvalue *a) { SP_FIND('b'); return Z(p ? p->value[0] == '1' : a[1].z); }
static jvalue sp_get_string(jobject self, const jvalue *a) { SP_FIND('s'); return L(p ? jstr(p->value) : a[1].l); }
static jvalue sp_contains(jobject self, const jvalue *a) {
    prefs_store *st = store_of(self);
    return Z(st && prefs_find(st, java_text(a[0].l)) != NULL);
}

static void ed_put(jobject self, const jvalue *a, char type, const char *value) {
    prefs_store *st = store_of(self);
    if (!st) return;
    pthread_mutex_lock(&prefs_lock);
    prefs_put_raw(st, type, java_text(a[0].l), value);
    pthread_mutex_unlock(&prefs_lock);
}
static jvalue ed_put_int(jobject self, const jvalue *a) {
    char t[24];
    snprintf(t, sizeof(t), "%d", a[1].i);
    ed_put(self, a, 'i', t);
    return L(self);
}
static jvalue ed_put_long(jobject self, const jvalue *a) {
    char t[32];
    snprintf(t, sizeof(t), "%lld", (long long)a[1].j);
    ed_put(self, a, 'l', t);
    return L(self);
}
static jvalue ed_put_float(jobject self, const jvalue *a) {
    char t[48];
    snprintf(t, sizeof(t), "%.9g", (double)a[1].f);
    ed_put(self, a, 'f', t);
    return L(self);
}
static jvalue ed_put_bool(jobject self, const jvalue *a) {
    ed_put(self, a, 'b', a[1].z ? "1" : "0");
    return L(self);
}
static jvalue ed_put_string(jobject self, const jvalue *a) {
    ed_put(self, a, 's', a[1].l ? java_text(a[1].l) : "");
    return L(self);
}
// Mortar's KeyStore (Halfbrick's Java: a key-value store kept on the device): a store of ours,
// saved like SharedPreferences (prefs/MortarKeyStore.txt). Jetpack Joyride Classic reads it while it loads.
static jvalue mortar_ks_get(jobject self, const jvalue *a) { // static String GetValue(String key)
    (void)self;
    prefs_store *st = prefs_open("MortarKeyStore");
    const char *key = java_text(a[0].l);
    pthread_mutex_lock(&prefs_lock);
    const pref *p = key ? prefs_find(st, key) : NULL;
    char *v = p ? strdup(p->value) : NULL;
    pthread_mutex_unlock(&prefs_lock);
    jvalue r = L(v ? jstr(v) : NULL);
    free(v);
    return r;
}
static jvalue mortar_ks_set(jobject self, const jvalue *a) { // static boolean SetValue(String key, String value)
    (void)self;
    prefs_store *st = prefs_open("MortarKeyStore");
    const char *key = java_text(a[0].l);
    if (!key) return Z(JNI_FALSE);
    pthread_mutex_lock(&prefs_lock);
    prefs_put_raw(st, 's', key, a[1].l ? java_text(a[1].l) : "");
    prefs_save(st);
    pthread_mutex_unlock(&prefs_lock);
    return Z(JNI_TRUE);
}

// Mortar's Halfbrick ID: HBSupport.RequestHBID() asks for it, Java answers later through the game's
// GooglePlayServicesUtility.OnHBIDResult(String) (Jetpack Joyride Classic's loading waits for it).
// The answer: an id of this console, made once and kept (MortarKeyStore "hydroid_hbid"); the call
// itself is made by mortar_host.c on its next frame, on the game's thread, as Java would.
volatile int droid_mortar_hbid_wanted;
static jvalue mortar_request_hbid(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_mortar_hbid_wanted = 1;
    droid_log("java: mortar RequestHBID: answered on the next frame");
    return V();
}
// GooglePlaySignIn.SignIn(activity): no Google Play Games here - started, then failed (a phone
// without it); mortar_host.c calls the game's OnSignInStarted / OnSignInFailed on its next frame.
volatile int droid_mortar_signin_wanted; // 1 the quiet sign-in, 2 the manual one (a button / a retry)
static jvalue mortar_sign_in_manually(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_mortar_signin_wanted |= 2;
    droid_log("java: mortar GooglePlaySignIn.SignInManually: no Google Play Games (fails on the next frame)");
    return V();
}
static jvalue mortar_sign_in(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_mortar_signin_wanted |= 1;
    droid_log("java: mortar GooglePlaySignIn.SignIn: no Google Play Games (fails on the next frame)");
    return V();
}
// GooglePlaySnapshotManager.Open(context, name, create) -> a request id; Java answers later through
// the game's OnSnapshotOpened(id, result). No Google Play Games here: the result says isSuccess false
// (every other field null) and the game keeps its save on the console (Jetpack Joyride Classic's
// UserManager waited for this answer: its loading screen forever). mortar_host.c sends it.
#define MORTAR_ANSWERS 32
volatile int droid_mortar_answer_kind[MORTAR_ANSWERS], droid_mortar_answer_id[MORTAR_ANSWERS], droid_mortar_answers;
static int mortar_request_next;
static jvalue mortar_queue(int kind, const char *what) { // a request id; its answer queued for mortar_host.c
    const int id = ++mortar_request_next;
    if (droid_mortar_answers < MORTAR_ANSWERS) {
        droid_mortar_answer_kind[droid_mortar_answers] = kind;
        droid_mortar_answer_id[droid_mortar_answers] = id;
        droid_mortar_answers++;
    }
    droid_log("java: mortar %s: request %d, fails on the next frame (no Google Play Games)", what, id);
    jvalue r;
    r.j = 0;
    r.i = id;
    return r;
}
static jvalue mortar_snapshot_open(jobject self, const jvalue *a) { // (context, name, create)
    (void)self;
    (void)a;
    return mortar_queue(1, "GooglePlaySnapshotManager.Open");
}
// GooglePlayAchievementsManager.Load(activity, force) -> a request id, answered through the game's
// OnLoadCompleted(id, result): isSuccessful false, achievements an empty List (the game reads its
// size() whatever the result: null would crash). Jetpack Joyride Classic's menu waited on it.
static jvalue mortar_achievements_load(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    return mortar_queue(2, "GooglePlayAchievementsManager.Load");
}
static jobj *new_list(const char *cls); // (below: the java/util lists)
jobject droid_mortar_achievements_failed(void) {
    jobj *r = new_obj("com/halfbrick/mortar/AchievementsLoadResult");
    r->field[1].l = (jobject)new_list("java/util/ArrayList");
    return (jobject)r;
}
jobject droid_mortar_snapshot_failed(void) { // the result: isSuccess false, nothing else
    return (jobject)new_obj("com/halfbrick/mortar/SnapshotOpenResult");
}

// FirebaseAuth.getCurrentUser(): the stubs' empty FirebaseUser meant "signed in" - Jetpack Joyride
// Classic then asked for its token (getIdToken, a Task never done) and its Halfbrick+ check kept the
// title menu behind its "processing" overlay. There: null, nobody signed in (an offline phone). Every
// other game keeps the empty user it had (Fruit Ninja plays with it).
static jvalue fb_current_user(jobject self, const jvalue *a) {
    (void)self; (void)a;
    if (java_package && !strncmp(java_package, "com.halfbrick.jetpack", 21)) return L(NULL);
    return L((jobject)new_obj("com/google/firebase/auth/FirebaseUser"));
}

jobject droid_mortar_hbid(void) {
    prefs_store *st = prefs_open("MortarKeyStore");
    char id[40];
    pthread_mutex_lock(&prefs_lock);
    const pref *p = prefs_find(st, "hydroid_hbid");
    if (p) {
        snprintf(id, sizeof(id), "%s", p->value);
    } else {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        uint64_t x = (uint64_t)t.tv_sec * 1000000007u ^ (uint64_t)t.tv_nsec ^ 0x9e3779b97f4a7c15ull;
        for (int i = 0; i < 32; i++) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            id[i] = "0123456789abcdef"[x & 15];
        }
        id[32] = 0;
        prefs_put_raw(st, 's', "hydroid_hbid", id);
        prefs_save(st);
    }
    pthread_mutex_unlock(&prefs_lock);
    return jstr(id);
}

static jvalue ed_remove(jobject self, const jvalue *a) {
    prefs_store *st = store_of(self);
    if (st) {
        pthread_mutex_lock(&prefs_lock);
        for (int i = 0; i < st->count; i++)
            if (strcmp(st->items[i].key, java_text(a[0].l)) == 0) {
                free(st->items[i].key);
                free(st->items[i].value);
                st->items[i] = st->items[--st->count];
                break;
            }
        pthread_mutex_unlock(&prefs_lock);
    }
    return L(self);
}
static jvalue ed_clear(jobject self, const jvalue *a) {
    (void)a;
    prefs_store *st = store_of(self);
    if (st) {
        pthread_mutex_lock(&prefs_lock);
        for (int i = 0; i < st->count; i++) {
            free(st->items[i].key);
            free(st->items[i].value);
        }
        st->count = 0;
        pthread_mutex_unlock(&prefs_lock);
    }
    return L(self);
}
static jvalue ed_apply(jobject self, const jvalue *a) {
    (void)a;
    prefs_store *st = store_of(self);
    if (st) {
        pthread_mutex_lock(&prefs_lock);
        prefs_save(st);
        pthread_mutex_unlock(&prefs_lock);
    }
    return V();
}
static jvalue ed_commit(jobject self, const jvalue *a) {
    ed_apply(self, a);
    return Z(JNI_TRUE);
}

// getAll(): Map -> entrySet() -> iterator() -> Map.Entry (key, boxed value)
static jvalue sp_get_all(jobject self, const jvalue *a) {
    (void)a;
    jobj *m = new_obj("java/util/Map");
    m->asset = store_of(self);
    return L(m);
}
static jvalue m_entries(jobject self, const jvalue *a);
static jvalue l_iterator(jobject self, const jvalue *a);
static jvalue map_entry_set(jobject self, const jvalue *a) {
    if (as_obj(self) && as_obj(self)->mark == 0x4d415020) return m_entries(self, a); // a HashMap / Bundle
    (void)a;
    jobj *s = new_obj("java/util/Set");
    s->asset = as_obj(self) ? as_obj(self)->asset : NULL;
    return L(s);
}
static jvalue set_iterator(jobject self, const jvalue *a) {
    if (as_obj(self) && (as_obj(self)->mark == 0x56494557 || as_obj(self)->mark == 0x4c495354)) return l_iterator(self, a);
    (void)a;
    jobj *it = new_obj("java/util/Iterator");
    it->asset = as_obj(self) ? as_obj(self)->asset : NULL;
    it->mark = 0; // next index
    return L(it);
}
static int view_count(jobj *it);
static jobject view_item(jobj *it, int n);
static jvalue it_has_next(jobject self, const jvalue *a) {
    (void)a;
    jobj *it = as_obj(self);
    if (it && it->field[1].i == 1) return Z(it->mark < view_count(it)); // a list / map's
    prefs_store *st = it ? (prefs_store *)it->asset : NULL;
    return Z(st && it->mark < st->count);
}
static jvalue it_next(jobject self, const jvalue *a) {
    (void)a;
    jobj *it = as_obj(self);
    if (it && it->field[1].i == 1) return L(it->mark < view_count(it) ? view_item(it, (int)it->mark++) : NULL);
    prefs_store *st = it ? (prefs_store *)it->asset : NULL;
    if (!st || it->mark >= st->count) return L(NULL);
    jobj *e = new_obj("java/util/Map$Entry");
    e->asset = &st->items[it->mark++];
    return L(e);
}
static jvalue entry_key(jobject self, const jvalue *a) {
    (void)a;
    jobj *e = as_obj(self);
    if (e && !e->asset) return L(e->field[0].l); // a map's entry
    return L(e ? jstr(((pref *)e->asset)->key) : NULL);
}
static jvalue entry_value(jobject self, const jvalue *a) {
    (void)a;
    jobj *e = as_obj(self);
    if (e && !e->asset) return L(e->field[1].l); // a map's entry
    if (!e) return L(NULL);
    const pref *p = e->asset;
    if (p->type == 's') return L(jstr(p->value));
    const char *cls = p->type == 'i' ? "java/lang/Integer" : p->type == 'l' ? "java/lang/Long"
                    : p->type == 'f' ? "java/lang/Float" : "java/lang/Boolean";
    jobj *box = new_obj(cls);
    box->buf = strdup(p->value);
    return L(box);
}
static const char *box_text(jobject self) {
    jobj *b = as_obj(self);
    return b && b->buf ? b->buf : "0";
}
static jvalue box_int(jobject self, const jvalue *a) { (void)a; return I(atoi(box_text(self))); }
static jvalue box_long(jobject self, const jvalue *a) { (void)a; return J(strtoll(box_text(self), NULL, 10)); }
static jvalue box_float(jobject self, const jvalue *a) {
    (void)a;
    jvalue v;
    v.j = 0;
    v.f = strtof(box_text(self), NULL);
    return v;
}
static jvalue box_bool(jobject self, const jvalue *a) { (void)a; return Z(box_text(self)[0] == '1'); }

// ---- com.google.androidgamesdk.ChoreographerCallback: vsync for Unity's frame pacer ------
// Native code makes one with a cookie and posts it; at the next 60 Hz tick our
// "Choreographer" thread calls the native nOnChoreographer(cookie, frameTimeNanos).

void *jni_find_native(const char *name); // jni_impl.c (RegisterNatives)
void *arm_jni_env(void);                 // arm_imports.c

static jobject proxy_call(jobject proxy, const char *method, int argc, const jobject *args);
static jobject box_long_new(int64_t v);

#define MAX_FRAME_CBS 64
static jobject frame_cbs[MAX_FRAME_CBS];
static int64_t frame_due[MAX_FRAME_CBS]; // ns
static int frame_cb_count;
static pthread_mutex_t frame_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t frame_once = PTHREAD_ONCE_INIT;

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

// The screen's refresh, as the game's swaps see it: a swap with interval 1 returns
// just after a vblank (gles_bridge.c tells us). The ticks keep to that rhythm, not
// to a clock of their own (two clocks drifting: frames shown 1 or 3 refreshes, judder).
#define VSYNC_NS 16666667LL
static volatile int64_t vsync_seen; // ns of the last vblank a swap waited for

void java_vsync(int64_t t) { vsync_seen = t; }

// The PS5 screen's own vblank (gles_bridge.c sets it once the screen is up): the
// ticks wait for it - 60 a second (every second vblank at 120 Hz). NULL: our clock.
int (*droid_wait_vblank)(void);
volatile int64_t droid_vblank_ns; // the last real vblank the Choreographer saw (MONOTONIC ns)
int droid_vblank_hz = 60;

// the first tick after now, on the vblank grid (+1 ms: work starts right after it)
static int64_t next_tick(int64_t prev) {
    int64_t now = now_ns(), v = vsync_seen;
    if (!v || now - v > 1000000000LL) return prev + VSYNC_NS; // no swaps lately: own clock
    int64_t at = v + 1000000;
    if (at <= now) at += ((now - at) / VSYNC_NS + 1) * VSYNC_NS;
    if (at - prev < VSYNC_NS / 2) at += VSYNC_NS; // never two ticks in one refresh
    return at;
}

// The tick's frame time, as Android's Choreographer gives it: on the screen's rhythm,
// not the moment our thread woke (that wobbles a few ms, and Unity's 30 fps pacer then
// takes 35 ms for one frame, 31 for the next). A slow follower of the real ticks.
static int64_t smooth_tick(int64_t woke) {
    static int64_t t, period;
    if (!t || woke - t > 4 * VSYNC_NS || woke < t) { // first, or after a gap: start again
        t = woke;
        period = VSYNC_NS;
        return t;
    }
    int64_t ahead = t + period, err = woke - ahead;
    int64_t steps = 1;
    while (err > period / 2 && steps < 4) { // a tick missed: as many periods on
        ahead += period;
        err -= period;
        steps++;
    }
    t = ahead + err / 16;    // follow slowly: the wobble goes, the real rhythm stays
    period += err / 256;     // and learn the true period (59.94 Hz or 60)
    if (period < VSYNC_NS * 9 / 10) period = VSYNC_NS * 9 / 10;
    if (period > VSYNC_NS * 11 / 10) period = VSYNC_NS * 11 / 10;
    return t;
}

static void *choreographer_thread(void *arg) {
    (void)arg;
    typedef void (*on_frame_fn)(void *env, jobject self, jlong cookie, jlong nanos);
    on_frame_fn on_frame = NULL;
    int64_t next = now_ns();
    arm_thread_role("Choreographer");
    for (;;) {
        arm_sig_point(); // the game's GC pause, between ticks
        int (*vblank)(void) = droid_wait_vblank;
        int on_vblank = 0;
        // vblanks per tick: the screen's rate as measured. Vulkan games' screen is taken for 60 Hz
        // (gles_bridge.c droid_screen_ready), but the PS5 may run it at 120: a tick at each vblank
        // was then 120 a second with frame times 16.7 ms apart, and Unity's pacer made 60 fps that
        // looked like 30 (2026-10-31, Subway Surfers). Of each 120 vblank waits: over 40% under
        // 11.5 ms apart is 120 Hz (two vblanks a tick), none 60 Hz.
        static int per_tick; // 0: as droid_vblank_hz says
        static int64_t last_v, shorts, waits;
        if (vblank) {
            on_vblank = 1;
            const int per = per_tick ? per_tick : droid_vblank_hz >= 120 ? 2 : 1;
            for (int i = 0; i < per; i++) {
                if (vblank() != 0) {
                    droid_log("java: vblank wait failed: the Choreographer keeps its own clock");
                    droid_wait_vblank = NULL;
                    on_vblank = 0;
                    break;
                }
                const int64_t tv = now_ns(), d = last_v ? tv - last_v : 0;
                last_v = tv;
                if (d > 2000000 && d < 40000000) {
                    shorts += d < 11500000;
                    if (++waits == 120) {
                        const int p = shorts * 100 > waits * 40 ? 2 : 1;
                        if (p != per_tick)
                            droid_log("java: the screen refreshes at %s: the Choreographer ticks every %d vblank(s), 60 a second",
                                      p == 2 ? "120 Hz" : "60 Hz", p);
                        per_tick = p;
                        shorts = waits = 0;
                    }
                }
            }
            if (on_vblank) {
                int64_t at = now_ns();
                static int64_t first_at, count;
                if (!first_at) first_at = at;
                if (++count % 600 == 0) // the screen's real refresh, measured
                    droid_log("java: vblank: %.2f Hz measured over %lld waits",
                              count * 1e9 / (double)(at - first_at), (long long)count);
                droid_vblank_ns = at;
            }
            next = smooth_tick(now_ns());
        }
        if (!on_vblank) {
            next = next_tick(next);
            int64_t wait = next - now_ns();
            if (wait > 0) {
                struct timespec ts = { (time_t)(wait / 1000000000LL), (long)(wait % 1000000000LL) };
                nanosleep(&ts, NULL);
            } else {
                next = now_ns();
            }
        }
        if (!on_frame) on_frame = (on_frame_fn)jni_find_native("nOnChoreographer");
        static unsigned long ticks;
        if (++ticks % 120 == 1) droid_log("java: Choreographer tick %lu, %d callback(s) waiting", ticks, frame_cb_count);
        jobject due[MAX_FRAME_CBS];
        int n = 0;
        pthread_mutex_lock(&frame_lock);
        for (int i = 0; i < frame_cb_count;) { // a posted callback fires once
            if (frame_due[i] <= next) {
                due[n++] = frame_cbs[i];
                frame_cbs[i] = frame_cbs[--frame_cb_count];
                frame_due[i] = frame_due[frame_cb_count];
            } else {
                i++;
            }
        }
        pthread_mutex_unlock(&frame_lock);
        for (int i = 0; i < n; i++) {
            jobj *cb = as_obj(due[i]);
            if (cb && strcmp(cb->cls, "com/google/androidgamesdk/ChoreographerCallback") == 0) {
                if (on_frame) on_frame(arm_jni_env(), due[i], (jlong)cb->mark, (jlong)next);
            } else { // a FrameCallback proxy: doFrame(long frameTimeNanos)
                jobject t = box_long_new(next);
                proxy_call(due[i], "doFrame", 1, &t);
            }
        }
    }
    return NULL;
}

static void start_choreographer(void) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 2 << 20);
    pthread_t t;
    pthread_create(&t, &a, choreographer_thread, NULL);
    droid_log("java: Choreographer running (60 Hz)");
}

static void post_frame(jobject self, int64_t delay_ns) {
    pthread_once(&frame_once, start_choreographer);
    pthread_mutex_lock(&frame_lock);
    if (frame_cb_count < MAX_FRAME_CBS) {
        frame_cbs[frame_cb_count] = self;
        frame_due[frame_cb_count] = now_ns() + delay_ns;
        frame_cb_count++;
    }
    pthread_mutex_unlock(&frame_lock);
}

static jvalue cc_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *cb = new_obj("com/google/androidgamesdk/ChoreographerCallback");
    cb->mark = a[0].j; // the cookie
    droid_log("java: ChoreographerCallback(cookie %#llx)", (unsigned long long)a[0].j);
    return L(cb);
}
static jvalue cc_post(jobject self, const jvalue *a) { (void)a; post_frame(self, 0); return V(); }

// com.google.androidgamesdk.SwappyDisplayManager (Swappy's Java side, from its own dex): Android's
// one lists the display's modes in its constructor and tells the native side
// (nSetSupportedRefreshPeriods); Swappy waits for that list before its first paced swap. Not told
// (a stub object), Fortnite's RHI thread waited for ever after its first frame (2026-11-29).
// Here: one mode, the screen's refresh.
static jvalue sdm_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *o = new_obj("com/google/androidgamesdk/SwappyDisplayManager");
    o->mark = a[0].j; // the native SwappyDisplayManager
    const jvalue me = L(o);
    extern int droid_vblank_hz; // (60: every second vblank at 120 Hz)
    const jlong period = 1000000000LL / (droid_vblank_hz > 0 ? droid_vblank_hz : 60);
    jlongArray periods = jni->NewLongArray(&jni, 1);
    jintArray ids = jni->NewIntArray(&jni, 1);
    const jint id = 1;
    jni->SetLongArrayRegion(&jni, periods, 0, 1, &period);
    jni->SetIntArrayRegion(&jni, ids, 0, 1, &id);
    void (*set)(void *, jobject, jlong, jobject, jobject) =
        (void (*)(void *, jobject, jlong, jobject, jobject))blast_sym("Java_com_google_androidgamesdk_SwappyDisplayManager_nSetSupportedRefreshPeriods");
    if (!set) set = (void (*)(void *, jobject, jlong, jobject, jobject))jni_find_native("nSetSupportedRefreshPeriods");
    droid_log("java: SwappyDisplayManager(cookie %#llx): its supported refresh period %lld ns told%s", (unsigned long long)a[0].j,
              (long long)period, set ? "" : " - no nSetSupportedRefreshPeriods found");
    if (set) set(arm_jni_env(), me.l, a[0].j, (jobject)periods, (jobject)ids);
    return me;
}
static jvalue cc_post_delayed(jobject self, const jvalue *a) { post_frame(self, a[0].j * 1000000LL); return V(); }

// ---- Unity's Java proxies: interface objects whose methods run native code --------------
// ReflectionHelper.newProxyInstance(player, ptr, iface): a call to the proxy's method
// is nativeProxyInvoke(ptr, methodName, args) (registered by libunity).

static jclass find_class(const char *name);

static jvalue new_proxy(jobject self, const jvalue *a) {
    (void)self;
    jobj *p = new_obj("java/lang/reflect/Proxy");
    p->mark = a[1].j; // Unity's handle
    return L(p);
}

// JNIBridge.newInterfaceProxy(ptr, Class[] interfaces): its calls go to the native
// JNIBridge.invoke(ptr, interface, Method, args); the Method object only has a name.
static jvalue new_bridge_proxy(jobject self, const jvalue *a) {
    (void)self;
    jobj *p = new_obj("java/lang/reflect/Proxy");
    p->mark = a[0].j;
    p->asset = (void *)1; // the JNIBridge kind
    // all its interfaces (Unity's UnityChoreographer one is Handler.Callback + FrameCallback)
    int n = a[1].l ? jni->GetArrayLength(&jni, (jarray)a[1].l) : 0;
    jobject *ifs = calloc(n > 0 ? n : 1, sizeof(jobject));
    for (int i = 0; i < n; i++) ifs[i] = jni->GetObjectArrayElement(&jni, (jobjectArray)a[1].l, i);
    p->ref = n > 0 ? ifs[0] : NULL;
    p->buf = (char *)ifs;
    p->len = n;
    return L(p);
}
// ---- interface methods: real IDs, calls go to the proxy ------------------------------------
// Callbacks / listeners / Runnable have no code here; an ID per (class, name, signature)
// makes a call on one of Unity's proxies reach the proxy (boxed args, unboxed result),
// and FromReflectedMethod(Method) maps the proxy's Method back to the same ID.

typedef struct {
    char cls[96], name[64], sig[160];
    jobject reflected; // its one java.lang.reflect.Method (Unity compares them by identity)
    int stub;          // a method we have no code for (java_stub_method): it answers 0 / null
} dyn_method;
#define MAX_DYN 4096
static dyn_method dyn[MAX_DYN];
static int dyn_count;
static pthread_mutex_t dyn_lock = PTHREAD_MUTEX_INITIALIZER;

static int is_interface_like(const char *cls) {
    return strcmp(cls, "java/lang/Runnable") == 0 || strstr(cls, "Callback") || strstr(cls, "Listener");
}

jmethodID java_dynamic_method(jclass c, const char *name, const char *sig) {
    const char *cls = !placeholder(c) ? (const char *)c : NULL;
    if (!cls || java_is_string((jobject)c) || !is_interface_like(cls) || name[0] == '<') return NULL;
    pthread_mutex_lock(&dyn_lock);
    dyn_method *found = NULL;
    for (int i = 0; i < dyn_count && !found; i++) {
        if (strcmp(dyn[i].cls, cls) != 0 || strcmp(dyn[i].name, name) != 0) continue;
        if (!dyn[i].sig[0]) snprintf(dyn[i].sig, sizeof(dyn[i].sig), "%s", sig); // made by FromReflectedMethod
        if (strcmp(dyn[i].sig, sig) == 0) found = &dyn[i];
    }
    if (!found && dyn_count < MAX_DYN) {
        found = &dyn[dyn_count++];
        snprintf(found->cls, sizeof(found->cls), "%s", cls);
        snprintf(found->name, sizeof(found->name), "%s", name);
        snprintf(found->sig, sizeof(found->sig), "%s", sig);
        droid_log("java: interface method %s.%s%s (calls go to proxies)", cls, name, sig);
    }
    pthread_mutex_unlock(&dyn_lock);
    return (jmethodID)found;
}

// A Java method we have no code for: an ID anyway, as on a phone, where it exists (plugins
// like Firebase look up dozens at start and give up on a missing one). Called, it does
// nothing and answers 0 / null (logged, the first time each).
jmethodID java_stub_method(jclass c, const char *name, const char *sig) {
    const char *cls = c && !placeholder(c) && !java_is_string((jobject)c) ? (const char *)c : "?";
    pthread_mutex_lock(&dyn_lock);
    dyn_method *found = NULL;
    for (int i = 0; i < dyn_count && !found; i++)
        if (dyn[i].stub && strcmp(dyn[i].cls, cls) == 0 && strcmp(dyn[i].name, name) == 0 &&
            strcmp(dyn[i].sig, sig) == 0)
            found = &dyn[i];
    if (!found && dyn_count < MAX_DYN) {
        found = &dyn[dyn_count++];
        snprintf(found->cls, sizeof(found->cls), "%s", cls);
        snprintf(found->name, sizeof(found->name), "%s", name);
        snprintf(found->sig, sizeof(found->sig), "%s", sig);
        found->stub = 1;
    }
    pthread_mutex_unlock(&dyn_lock);
    return (jmethodID)found;
}

static int is_dynamic(jmethodID id) {
    return (const dyn_method *)id >= dyn && (const dyn_method *)id < dyn + MAX_DYN;
}

// The Method object of an interface method: made once, the same one every time.
static jobject dyn_reflected(dyn_method *d) {
    if (!d->reflected) {
        jobj *m = new_obj("java/lang/reflect/Method");
        m->buf = strdup(d->name);
        m->ref = find_class(d->cls); // its interface
        d->reflected = (jobject)m;
    }
    return d->reflected;
}

// (iface, name) -> that interface method (made if Unity hasn't asked for it yet)
static dyn_method *dyn_find(const char *iface, const char *name) {
    dyn_method *d = NULL;
    pthread_mutex_lock(&dyn_lock);
    for (int i = 0; i < dyn_count && !d; i++)
        if (strcmp(dyn[i].name, name) == 0 && (!iface || strcmp(dyn[i].cls, iface) == 0)) d = &dyn[i];
    if (!d && iface && dyn_count < MAX_DYN) {
        d = &dyn[dyn_count++];
        snprintf(d->cls, sizeof(d->cls), "%s", iface);
        snprintf(d->name, sizeof(d->name), "%s", name);
        d->sig[0] = 0;
    }
    pthread_mutex_unlock(&dyn_lock);
    return d;
}

// ToReflectedMethod(cls, id): an interface method's own Method object
jobject java_to_reflected(jmethodID id) {
    return is_dynamic(id) ? dyn_reflected((dyn_method *)id) : NULL;
}

static jvalue method_equals(jobject self, const jvalue *a) { return Z(self == a[0].l); }
static jvalue method_hash(jobject self, const jvalue *a) { (void)a; return I((jint)((uintptr_t)self >> 4)); }

// ---- java.io.File: a path (a String, as getFilesDir gives); FileOutputStream: an fd ---------
static jvalue file_new(jobject self, const jvalue *a) { // (String)
    (void)self;
    return L(jstr(cstr(a[0].l) ? cstr(a[0].l) : ""));
}
// a File: its path ("file:<path>" is how getObbDirs and others mark one - Genshin Impact took
// "file:" for part of the path, walked up it and never reached "/": out of stack)
static const char *fpath(jobject o) {
    const char *p = cstr(o);
    return p && !strncmp(p, "file:", 5) ? p + 5 : p;
}
static jvalue file_new_child(jobject self, const jvalue *a) { // (File / String parent, String name)
    (void)self;
    const char *dir = fpath(a[0].l), *name = cstr(a[1].l);
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir ? dir : "", name ? name : "");
    return L(jstr(path));
}
static jvalue file_path(jobject self, const jvalue *a) { // (a "file:" one: its path without the mark)
    (void)a;
    const char *p = cstr(self), *f = fpath(self);
    return L(p && f != p ? jstr(f) : self);
}
static jvalue file_exists(jobject self, const jvalue *a) {
    (void)a;
    struct stat st;
    return Z(fpath(self) && stat(fpath(self), &st) == 0);
}
static jvalue file_is_dir(jobject self, const jvalue *a) {
    (void)a;
    struct stat st;
    return Z(fpath(self) && stat(fpath(self), &st) == 0 && S_ISDIR(st.st_mode));
}
static jvalue file_length(jobject self, const jvalue *a) {
    (void)a;
    struct stat st;
    jvalue v;
    v.j = fpath(self) && stat(fpath(self), &st) == 0 ? (jlong)st.st_size : 0;
    return v;
}
static jvalue file_delete(jobject self, const jvalue *a) {
    (void)a;
    const char *p = fpath(self);
    return Z(p && (unlink(p) == 0 || rmdir(p) == 0));
}
static jvalue file_mkdirs(jobject self, const jvalue *a) {
    (void)a;
    const char *p = fpath(self);
    if (!p) return Z(0);
    char t[1024];
    snprintf(t, sizeof(t), "%s", p);
    for (char *c = t + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(t, 0777); *c = '/'; }
    return Z(mkdir(t, 0777) == 0);
}
static jvalue file_mkdir(jobject self, const jvalue *a) { (void)a; return Z(fpath(self) && mkdir(fpath(self), 0777) == 0); }

static jobject fos_open(const char *path, int append) {
    int fd = path ? open(path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0644) : -1;
    static int logged;
    if (logged++ < 20) droid_log("java: FileOutputStream %s -> fd %d", path ? path : "(null)", fd);
    jobj *o = new_obj("java/io/FileOutputStream");
    o->mark = fd;
    return (jobject)o;
}
static jvalue fos_new(jobject self, const jvalue *a) { (void)self; return L(fos_open(cstr(a[0].l), 0)); }
static jvalue fos_new_append(jobject self, const jvalue *a) { (void)self; return L(fos_open(cstr(a[0].l), a[1].z)); }
static jvalue fos_write_part(jobject self, const jvalue *a) { // ([B, offset, count)
    jobj *o = as_obj(self);
    if (!o || o->mark < 0 || !a[0].l || a[2].i <= 0) return V();
    jbyte *b = jni->GetByteArrayElements(&jni, (jbyteArray)a[0].l, NULL);
    if (b) {
        if (write((int)o->mark, b + a[1].i, (size_t)a[2].i) < 0) droid_log("java: FileOutputStream write failed");
        jni->ReleaseByteArrayElements(&jni, (jbyteArray)a[0].l, b, JNI_ABORT);
    }
    return V();
}
static jvalue fos_write_all(jobject self, const jvalue *a) { // ([B)
    jvalue b[3];
    b[0] = a[0];
    b[1].i = 0;
    b[2].i = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0;
    return fos_write_part(self, b);
}
static jvalue fos_write_byte(jobject self, const jvalue *a) {
    jobj *o = as_obj(self);
    unsigned char c = (unsigned char)a[0].i;
    if (o && o->mark >= 0 && write((int)o->mark, &c, 1) < 0) droid_log("java: FileOutputStream write failed");
    return V();
}
static jvalue fos_close(jobject self, const jvalue *a) {
    (void)a;
    jobj *o = as_obj(self);
    if (o && o->mark >= 0) {
        close((int)o->mark);
        o->mark = -1;
    }
    return V();
}

// Subway Surfers' save-data helper (KilooPlatformAndroidBridge): where its user data lives
static jvalue userdata_path(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char p[600];
    return L(jstr(data_path(p, sizeof(p), "files")));
}

// Subway Surfers' vibration (com.sybo.nativevibration.VibrationPlugin): on the DualSense's motors.
// Everything "supported" (it asks only about custom waveforms, and with a no it never vibrates).
void droid_pad_rumble(float strength, int ms); // app_main.c
static jvalue vib_yes(jobject self, const jvalue *a) { // (the game asked: logged once)
    (void)self; (void)a;
    static int told;
    if (!told++) droid_log("java: vibration: the game asked whether it's supported: yes");
    return Z(1);
}
static jvalue vib_ms(jobject self, const jvalue *a) { // Vibrate(int ms)
    (void)self;
    const int ms = a[0].i < 10 ? 10 : a[0].i > 1000 ? 1000 : a[0].i;
    static int told;
    if (told++ < 5) droid_log("java: vibration: %d ms", a[0].i);
    droid_pad_rumble(0.6f, ms);
    return V();
}
// VibrateWithWaveForm(long[] timings, int[] amplitudes, int repeat): Android's waveform - segments of
// a length (ms) and a strength (0-255, -1 the default). On the DualSense: one buzz as long as the
// pattern up to its last strong segment, at its strongest (a repeating one: once, 1 s at most).
static jvalue vib_wave(jobject self, const jvalue *a) {
    (void)self;
    const int n = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0;
    const int na = a[1].l ? jni->GetArrayLength(&jni, (jarray)a[1].l) : 0;
    const jlong *t = n ? jni->GetLongArrayElements(&jni, (jlongArray)a[0].l, NULL) : NULL;
    const jint *amp = na ? jni->GetIntArrayElements(&jni, (jintArray)a[1].l, NULL) : NULL;
    long total = 0, upto = 0;
    int strongest = 0;
    for (int i = 0; t && i < n; i++) {
        total += t[i] > 0 ? (long)t[i] : 0;
        const int s = amp && i < na ? (amp[i] < 0 ? 160 : amp[i]) : 160;
        if (s > 0) {
            upto = total;
            if (s > strongest) strongest = s;
        }
    }
    static int told;
    if (told++ < 8) droid_log("java: vibration waveform: %d segments, %ld ms on, strongest %d, repeat %d", n, upto, strongest, a[2].i);
    if (upto > 0 && strongest > 0) droid_pad_rumble(strongest / 255.0f, (int)(upto > 1000 ? 1000 : upto));
    return V();
}
static jvalue vib_effect(jobject self, const jvalue *a) { // VibrateWithPredefinedEffect(String)
    (void)self;
    const char *e = a[0].l ? cstr(a[0].l) : "";
    float s = 0.5f;
    int ms = 40;
    if (droid_strcasestr(e, "heavy")) s = 0.9f, ms = 70;
    else if (droid_strcasestr(e, "double")) s = 0.6f, ms = 90;
    else if (droid_strcasestr(e, "tick") || droid_strcasestr(e, "light") || droid_strcasestr(e, "soft")) s = 0.3f, ms = 20;
    static char told[8][32];
    for (int i = 0; i < 8; i++) { // each effect's name once in the log
        if (!strncmp(told[i], e, sizeof(told[i]) - 1)) break;
        if (!told[i][0]) {
            snprintf(told[i], sizeof(told[i]), "%s", e);
            droid_log("java: vibration effect \"%s\": %.1f for %d ms", e, s, ms);
            break;
        }
    }
    droid_pad_rumble(s, ms);
    return V();
}

// Android's own Vibrator (Unity's Handheld.Vibrate, Rovio's rumbler): on the DualSense's motors,
// for VIBRATOR_GAMES (per_game). VibrationEffect.createOneShot / createWaveform keep their length
// and strength; vibrate(effect) plays the last one made (games make it and play it at once).
#define VIBRATOR_GAMES "com.nekki.vector,com.rovio.baba,com.roblox.client"
static int vib_last_ms = 40;
static float vib_last_s = 0.6f;
static jvalue avib_has(jobject self, const jvalue *a) { // Vibrator.hasVibrator / hasAmplitudeControl
    (void)self; (void)a;
    static int told;
    if (!told++) droid_log("java: Vibrator: the game asked about the vibrator: yes (the DualSense)");
    return Z(1);
}
static jvalue avib_one_shot(jobject self, const jvalue *a) { // VibrationEffect.createOneShot(long ms, int amp)
    (void)self;
    vib_last_ms = a[0].j < 10 ? 10 : a[0].j > 1000 ? 1000 : (int)a[0].j;
    vib_last_s = a[1].i < 0 ? 0.6f : a[1].i / 255.0f;
    return L((jobject)new_obj("android/os/VibrationEffect"));
}
static jvalue avib_wave(jobject self, const jvalue *a) { // VibrationEffect.createWaveform(long[], int[]?, int)
    (void)self;
    const int n = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0;
    const jlong *t = n ? jni->GetLongArrayElements(&jni, (jlongArray)a[0].l, NULL) : NULL;
    long total = 0;
    for (int i = 0; t && i < n; i++) total += t[i] > 0 ? (long)t[i] : 0;
    vib_last_ms = total < 10 ? 10 : total > 1000 ? 1000 : (int)total;
    vib_last_s = 0.6f;
    return L((jobject)new_obj("android/os/VibrationEffect"));
}
static jvalue avib_vibrate(jobject self, const jvalue *a) { // vibrate(long ms) / vibrate(VibrationEffect...)
    (void)self;
    int ms = vib_last_ms;
    float st = vib_last_s;
    static int told;
    if (told++ < 10) droid_log("java: Vibrator.vibrate: %d ms at %.2f (the DualSense)", ms, st);
    droid_pad_rumble(st, ms);
    (void)a;
    return V();
}
static jvalue avib_vibrate_ms(jobject self, const jvalue *a) { // vibrate(long ms)
    vib_last_ms = a[0].j < 10 ? 10 : a[0].j > 1000 ? 1000 : (int)a[0].j;
    vib_last_s = 0.6f;
    return avib_vibrate(self, a);
}
static jvalue avib_cancel(jobject self, const jvalue *a) { // Vibrator.cancel()
    (void)self; (void)a;
    extern void droid_pad_rumble_motors(float large, float small, int ms);
    droid_pad_rumble_motors(0.0f, 0.0f, 0);
    return V();
}
static jvalue avib_predefined(jobject self, const jvalue *a) { // VibrationEffect.createPredefined(int effectId)
    (void)self;
    // EFFECT_CLICK=0, EFFECT_DOUBLE_CLICK=1, EFFECT_TICK=2, EFFECT_HEAVY_CLICK=5
    vib_last_ms = a[0].i == 2 ? 15 : a[0].i == 5 ? 55 : 30;
    vib_last_s = a[0].i == 2 ? 0.3f : a[0].i == 5 ? 0.85f : 0.55f;
    return L((jobject)new_obj("android/os/VibrationEffect"));
}

// Roblox HapticProtocol MessageBus RawCallback handlers (registered in gameactivity_host.c)
extern void rbx_haptic_on_message(int kind, const char *json);
static jvalue rbx_hap_cb_support(jobject self, const jvalue *a) {
    (void)self; rbx_haptic_on_message(0, cstr(a[0].l)); return V();
}
static jvalue rbx_hap_cb_motors(jobject self, const jvalue *a) {
    (void)self; rbx_haptic_on_message(1, cstr(a[0].l)); return V();
}
static jvalue rbx_hap_cb_singleton(jobject self, const jvalue *a) {
    (void)self; rbx_haptic_on_message(2, cstr(a[0].l)); return V();
}
static jvalue rbx_hap_cb_state(jobject self, const jvalue *a) {
    (void)self; rbx_haptic_on_message(3, cstr(a[0].l)); return V();
}

// Roblox WebViewProtocol MessageBus RawCallback handlers & NativeGLJavaInterface overlay hooks
extern void rbx_webview_on_message(int kind, const char *json);
extern void rbx_webview_on_overlay(const char *arg0, const char *arg1);
static jvalue rbx_wv_cb_avail(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    static int n_logged;
    if (n_logged < 8) {
        n_logged++;
        droid_log("roblox: WebView isAvailable queried -> true");
    }
    return L(jstr("{\"available\":true}"));
}
static jvalue rbx_acc_cb_devint_avail(jobject self, const jvalue *a) {
    (void)self;
    droid_log("roblox: AccountProtocol DeviceIntegrityAvailable queried (%.96s) -> support:false", cstr(a[0].l));
    return L(jstr("{\"support\":false}"));
}
static jvalue rbx_acc_cb_devint_tok(jobject self, const jvalue *a) {
    (void)self;
    droid_log("roblox: AccountProtocol GetDeviceIntegrityToken queried (%.128s)", cstr(a[0].l));
    return L(jstr("{}"));
}
static jvalue rbx_wv_cb_open(jobject self, const jvalue *a) {
    (void)self; rbx_webview_on_message(1, cstr(a[0].l)); return V();
}
static jvalue rbx_wv_cb_mutate(jobject self, const jvalue *a) {
    (void)self; rbx_webview_on_message(2, cstr(a[0].l)); return V();
}
static jvalue rbx_wv_cb_close(jobject self, const jvalue *a) {
    (void)self; rbx_webview_on_message(3, cstr(a[0].l)); return V();
}
static jvalue rbx_open_native_overlay(jobject self, const jvalue *a) {
    (void)self; rbx_webview_on_overlay(cstr(a[0].l), cstr(a[1].l)); return V();
}
static jvalue rbx_app_bridge_notif(jobject self, const jvalue *a) {
    (void)self;
    const char *k = cstr(a[0].l), *v = cstr(a[1].l);
    static int n_logged;
    int relevant = (strstr(k, "challenge") || strstr(k, "Challenge") ||
                    strstr(k, "captcha") || strstr(k, "Captcha") ||
                    strstr(k, "webview") || strstr(k, "WebView") ||
                    strstr(k, "overlay") || strstr(k, "Overlay"));
    if (relevant || n_logged < 16) {
        n_logged++;
        droid_log("roblox: onAppBridgeNotification(%.64s, %.160s)", k, v);
    }
    return V();
}

// ---- the trusted root certificates (HTTPS): Android's Java trust store ----------------
// Unity's TLS asks Java for them: TrustManagerFactory -> getTrustManagers -> an
// X509TrustManager -> getAcceptedIssuers -> each X509Certificate's getEncoded (DER).
// Ours: Mozilla's list (curl's cacert.pem, MPL-2.0) in the app's assets/certs.
typedef struct {
    unsigned char *der;
    int len;
} root_cert;
static root_cert *roots;
static int root_count;

static int b64(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static void load_roots_once(void) { // the PEM file, read once (load_roots)
    FILE *f = fopen(APP0 "/assets/certs/cacert.pem", "r");
    if (!f) {
        droid_log("java: no root certificates (assets/certs/cacert.pem): HTTPS servers won't be trusted");
        return;
    }
    char line[256];
    unsigned char *der = NULL;
    int len = 0, cap = 0, in = 0;
    unsigned bits = 0;
    int nbits = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "-----BEGIN CERTIFICATE-----")) {
            in = 1;
            len = 0;
            bits = 0;
            nbits = 0;
            cap = 4096;
            der = malloc((size_t)cap);
            continue;
        }
        if (strstr(line, "-----END CERTIFICATE-----")) {
            if (in && der) {
                root_cert *r = realloc(roots, (size_t)(root_count + 1) * sizeof(root_cert));
                if (r) {
                    roots = r;
                    roots[root_count].der = der;
                    roots[root_count].len = len;
                    root_count++;
                    der = NULL;
                }
            }
            free(der);
            der = NULL;
            in = 0;
            continue;
        }
        if (!in || !der) continue;
        for (char *c = line; *c; c++) {
            int v = b64((unsigned char)*c);
            if (v < 0) continue;
            bits = (bits << 6) | (unsigned)v;
            nbits += 6;
            if (nbits >= 8) {
                nbits -= 8;
                if (len == cap) {
                    unsigned char *g = realloc(der, (size_t)cap * 2);
                    if (!g) break;
                    der = g;
                    cap *= 2;
                }
                der[len++] = (unsigned char)(bits >> nbits);
            }
        }
    }
    free(der);
    fclose(f);
    droid_log("java: %d root certificates for HTTPS", root_count);
}

static void load_roots(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, load_roots_once);
}

static jvalue tmf_algorithm(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("PKIX")); }
static jvalue tmf_instance(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("javax/net/ssl/TrustManagerFactory"));
}
static jvalue tmf_trust_managers(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobjectArray arr = jni->NewObjectArray(&jni, 1, NULL, NULL);
    jni->SetObjectArrayElement(&jni, arr, 0, (jobject)new_obj("javax/net/ssl/X509TrustManager"));
    return L((jobject)arr);
}
static jvalue tm_issuers(jobject self, const jvalue *a) {
    (void)self; (void)a;
    load_roots();
    jobjectArray arr = jni->NewObjectArray(&jni, root_count, NULL, NULL);
    for (int i = 0; i < root_count; i++) {
        jobj *c = new_obj("java/security/cert/X509Certificate");
        c->mark = i;
        jni->SetObjectArrayElement(&jni, arr, i, (jobject)c);
    }
    return L((jobject)arr);
}
static jvalue cert_encoded(jobject self, const jvalue *a) {
    (void)a;
    jobj *c = as_obj(self);
    if (!c || c->mark < 0 || c->mark >= root_count) return L(NULL);
    const root_cert *r = &roots[c->mark];
    jbyteArray b = jni->NewByteArray(&jni, r->len);
    jni->SetByteArrayRegion(&jni, b, 0, r->len, (const jbyte *)r->der);
    return L((jobject)b);
}

// ---- Uri.decode: %XX escapes -------------------------------------------------------------
static int b16(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static jvalue uri_decode(jobject self, const jvalue *a) {
    (void)self;
    const char *in = cstr(a[0].l);
    if (!in) return L(NULL);
    size_t n = strlen(in);
    char *out = malloc(n + 1);
    if (!out) return L(NULL);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        int hi = i + 2 < n + 1 && in[i] == '%' ? b16(in[i + 1]) : -1;
        int lo = hi >= 0 ? b16(in[i + 2]) : -1;
        if (lo >= 0) {
            out[k++] = (char)(hi * 16 + lo);
            i += 2;
        } else {
            out[k++] = in[i];
        }
    }
    out[k] = 0;
    jvalue v = L(jstr(out));
    free(out);
    return v;
}

// Uri.encode: everything but letters, digits and _-!.~'()* as %XX (UTF-8 bytes), as Android.
// (It answered its own class before: "android/net/Uri" for every string, and Unity's
// PlayerPrefs encodes every key with it, so all of a game's settings were one.)
static jvalue uri_encode(jobject self, const jvalue *a) {
    (void)self;
    const char *in = cstr(a[0].l);
    if (!in) return L(NULL);
    size_t n = strlen(in);
    char *out = malloc(n * 3 + 1);
    if (!out) return L(NULL);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("_-!.~'()*", c)) {
            out[k++] = (char)c;
        } else {
            out[k++] = '%';
            out[k++] = "0123456789ABCDEF"[c >> 4];
            out[k++] = "0123456789ABCDEF"[c & 15];
        }
    }
    out[k] = 0;
    jvalue v = L(jstr(out));
    free(out);
    return v;
}

// ---- a device ID: one per console, random, kept in the app's data -----------------------
// (Settings.Secure ANDROID_ID, and games' own helpers that read it: Shadow Fight 2's
// DeviceUniqueID.GetID came back empty)
static char the_id[17];

static void make_device_id(void) {
    FILE *f = fopen(APP0 "/data/device_id.txt", "r");
    if (f) {
        if (fscanf(f, "%16s", the_id) != 1) the_id[0] = 0;
        fclose(f);
    }
    if (strlen(the_id) == 16) return;
    unsigned long long x = (unsigned long long)time(NULL) * 6364136223846793005ull ^ (unsigned long long)(uintptr_t)&f;
    for (int i = 0; i < 16; i++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        the_id[i] = "0123456789abcdef"[(x >> 59) & 15];
    }
    the_id[16] = 0;
    f = fopen(APP0 "/data/device_id.txt", "w");
    if (f) {
        fprintf(f, "%s\n", the_id);
        fclose(f);
    }
    droid_log("java: device id %s (new)", the_id);
}

static const char *android_device_id(void); // (below)
// the same id, for the Unreal thunk that asks for it by name
const char *java_android_id(void) { return android_device_id(); }
static const char *android_device_id(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, make_device_id);
    return the_id;
}

// Rovio's Beacon SDK (Angry Birds 2): com.rovio.beacon.DeviceInfo, as its Java gives them (read
// with Apktool): the files folder, and the device facts as JSON. Null for either threw in
// Beacon.DeviceInfo's type initializer, the SDK never started ("Oops! Something went wrong!").
static const char *android_device_id(void);
static jvalue beacon_data_path(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char p[300];
    game_path(p, sizeof(p), "files");
    mkdir(p, 0777);
    return L(jstr(p));
}
static jvalue beacon_platform_ids(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char j[1024];
    snprintf(j, sizeof(j),
             "{\"androidId\":\"%s\",\"buildId\":\"Build/RQ3A.211001.001\",\"installSource\":\"com.android.vending\","
             "\"bundleId\":\"%s\",\"carrierName\":\"\",\"networkType\":\"wifi\",\"installationTime\":1760000000000,"
             "\"lastUpdatedTime\":1760000000000,\"displayWidth\":1920,\"displayHeight\":1080,\"displayPPI\":160,"
             "\"locale\":\"%s\",\"osName\":\"Android\",\"osVersion\":\"11\",\"deviceModel\":\"Pixel 5\","
             "\"deviceManufacturer\":\"Google\",\"isChromeOS\":false,\"isDemoMode\":false}",
             android_device_id(), java_package ? java_package : "", droid_locale_id());
    return L(jstr(j));
}

static jvalue device_id_answer(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr(android_device_id()));
}
// Vector 2's com/nekki/DeviceUniqueID.GetID (null: its startup stopped on a
// NotImplementedException after the server checks); its own entry, gated per game
static jvalue nekki_v2_device_id(jobject self, const jvalue *a) { return device_id_answer(self, a); }

// Settings.Secure.getString(resolver, name): android_id; others unknown (null)
static jvalue secure_string(jobject self, const jvalue *a) {
    (void)self;
    const char *name = cstr(a[1].l);
    return L(name && !strcmp(name, "android_id") ? jstr(android_device_id()) : NULL);
}

// Context.getContentResolver(): the object Settings.Secure.getString takes. Easy Anti-Cheat asks
// for it to read Settings.Secure's android_id (its hardware id: libeac.so+0x75e0c reads it), and
// without one it falls back on an id of its own, new every launch - a device that changes its
// identity each time, which is what its "untrusted platform" report is about. It needs no state.
static jvalue context_resolver(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("android/content/ContentResolver"));
}
// ContentResolver.call / query / getType: nothing to give here (no provider answers), and a null
// is what a setting that does not exist gives the game anyway. (answer_null at line 898 is the
// same answer; this one is here so the ContentResolver rows read together.)
// ActivityThread.currentActivityThread().getApplication(): where libEAC (+0x75d10, via jvm#6)
// starts when it walks to the app's Context for the resolver above. The class is in the Android
// framework (not this APK's Java), so its two lookups have to be answered here.
// currentActivityThread is static; getApplication is not.
static jvalue activity_thread(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("android/app/ActivityThread"));
}
static jvalue activity_thread_app(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("android/app/Application"));
}
// ServiceManager.getService(name): the binder handle of a system service. EAC enumerates these to
// find a hooked or missing one (a phone answers "package", "activity", "window" and so on).
static jvalue service_manager(jobject self, const jvalue *a) {
    (void)self;
    const char *n = a ? cstr(a[0].l) : NULL;
    static int told;
    if (told++ < 8) droid_log("java: ServiceManager.getService(%s)", n ? n : "?");
    return L((jobject)new_obj("android/os/Binder"));
}

// ---- the language and region: English, US (a locale plugin's own answers) ---------------
static jvalue locale_language(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_lang())); }
static jvalue locale_region(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_country())); }
static jvalue locale_id(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_locale_id())); }
static jvalue locale_currency(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("USD")); }
static jvalue locale_currency_symbol(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("$")); }

// ---- PackageManager.hasSystemFeature: what this "device" has --------------------------
// Vulkan (unless the game's settings say GLES: then Unity picks OpenGL ES), a touchscreen,
// Wi-Fi; no phone, camera, GPS or sensors.
extern int droid_vulkan_wanted; // app_main.c
#define PLAY_PC_GAMES "com.nekki.vector,com.rovio.baba" // (Angry Birds 2: its gamepad code, 2026-11-01) // (the same as unity_host.c PAD_KEYBOARD_GAMES)
static jvalue has_feature(jobject self, const jvalue *a) {
    (void)self;
    const char *f = cstr(a[0].l);
    int yes = 0;
    if (f) {
        if (!strncmp(f, "android.hardware.vulkan", 23)) yes = droid_vulkan_wanted;
        else if (!strncmp(f, "android.hardware.touchscreen", 28) || !strcmp(f, "android.hardware.wifi") ||
                 !strcmp(f, "android.hardware.faketouch") || !strncmp(f, "android.hardware.opengles", 25) ||
                 !strcmp(f, "android.hardware.gamepad"))
            yes = 1;
        else if (!strcmp(f, "android.hardware.sensor.accelerometer") || !strcmp(f, "android.hardware.sensor.gyroscope"))
            yes = droid_motion_wanted(); // (sensors.c: the DualSense's motion)
        // Google Play Games on PC: games built for it turn on their keyboard play only there
        // (Vector: its W A S D / Q in levels; its menu keys work anywhere). unity_host.c
        // PAD_KEYBOARD_GAMES sends the DualSense as those keys.
        else if (!strcmp(f, "com.google.android.play.feature.HPE_EXPERIENCE"))
            yes = droid_game_in(PLAY_PC_GAMES) != 0;
        static int told;
        if (told++ < 30) droid_log("java: hasSystemFeature(%s) -> %s", f, yes ? "yes" : "no");
    }
    return Z(yes);
}

// ---- PackageManager: which store installed us (games check it; Google Play's answer)
static jvalue install_source(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("android/content/pm/InstallSourceInfo"));
}
static jvalue play_store(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("com.android.vending")); }

// The APK's signing certificate, Base64(SHA-1) (app_main.c reads it from the APK): Nekki's
// SecurityManager.GetSignature (Shadow Fight 2 hashes it; null stopped the start)
char droid_apk_signature[64];
static jvalue apk_signature_answer(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr(droid_apk_signature));
}

// PackageInfo.signingInfo / .signatures: the APK's certificate (Shadow Fight 3 hashes it and
// sends it with create_player: an empty one was "InvalidFingerprint", "download from the store")
extern unsigned char *droid_apk_cert;
extern unsigned droid_apk_cert_len;
static jobject sig_array(void) {
    jobjectArray arr = jni->NewObjectArray(&jni, 1, NULL, NULL);
    jni->SetObjectArrayElement(&jni, arr, 0, (jobject)new_obj("android/content/pm/Signature"));
    return arr;
}
jobject java_signing_info(void) { return (jobject)new_obj("android/content/pm/SigningInfo"); }
jobject java_signatures(void) { return sig_array(); }
static jvalue signers(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(sig_array());
}
static jvalue sig_bytes(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jsize n = (jsize)droid_apk_cert_len;
    jbyteArray b = jni->NewByteArray(&jni, n);
    if (n) jni->SetByteArrayRegion(&jni, b, 0, n, (const jbyte *)droid_apk_cert);
    return L(b);
}
static jvalue sig_chars(jobject self, const jvalue *a) { // toCharsString: the bytes in hex
    (void)self; (void)a;
    char *t = malloc(droid_apk_cert_len * 2 + 1);
    if (!t) return L(jstr(""));
    for (unsigned i = 0; i < droid_apk_cert_len; i++) sprintf(t + 2 * i, "%02x", droid_apk_cert[i]);
    t[droid_apk_cert_len * 2] = 0;
    jobject r = jstr(t);
    free(t);
    return L(r);
}
static jvalue sig_hash(jobject self, const jvalue *a) { // Arrays.hashCode of the bytes, as Java's
    (void)self; (void)a;
    int32_t h = 1;
    for (unsigned i = 0; i < droid_apk_cert_len; i++) h = (int32_t)((uint32_t)h * 31u + (uint32_t)(int8_t)droid_apk_cert[i]);
    return I(h);
}

// ---- Google's consent library (UMP): no consent form here, consent OBTAINED (3), ads may be
// requested; a game waits for its consent step before it goes on (Shadow Fight 2: black)
static jvalue ump_info(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static jobject info;
    if (!info) info = (jobject)new_obj("com/google/android/ump/ConsentInformation");
    return L(info);
}
static jvalue ump_status(jobject self, const jvalue *a) { (void)self; (void)a; return I(3); }
// Google's Unity UMP plugin (com.google.unity.ump.UnityConsentForm(activity, callback)): no form
// needed (consent obtained above), dismissed at once without an error - Temple Run 2's screen sat
// dimmed behind the form that never came.
static jvalue ump_form_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *f = new_obj("com/google/unity/ump/UnityConsentForm");
    f->field[0].l = a[1].l; // the C# callback
    return L((jobject)f);
}
static jvalue ump_form_show(jobject self, const jvalue *a) {
    (void)a;
    jobj *f = as_obj(self);
    droid_log("java: UMP consent form: not needed (dismissed, no error)");
    jobject none = NULL;
    if (f && f->field[0].l) proxy_call(f->field[0].l, "onConsentFormDismissed", 1, &none);
    return V();
}
// Google Mobile Ads, the "next gen" Unity plugin (com.google.unity.ads.nextgen.UnityMobileAds):
// initialize(activity, listener) -> listener.onAdapterInitializationComplete(status) at once, the
// status with no adapters (no ad network here). Temple Run 2 waited for it behind its dimmed screen.
static jobj *new_map(const char *cls);
static jvalue gma_init(jobject self, const jvalue *a) {
    (void)self;
    droid_log("java: Google Mobile Ads initialize: done (no adapters)");
    jobject status = (jobject)new_obj("com/google/android/libraries/ads/mobile/sdk/initialization/InitializationStatus");
    if (a[1].l) proxy_call(a[1].l, "onAdapterInitializationComplete", 1, &status);
    return V();
}
static jvalue gma_status_map(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_map("java/util/HashMap")); }
// requestConsentInfoUpdate(activity, parameters, onSuccess, onFailure): done, onSuccess
static jvalue ump_update(jobject self, const jvalue *a) {
    (void)self;
    droid_log("java: UMP consent update: done (consent obtained)");
    proxy_call(a[2].l, "onConsentInfoUpdateSuccess", 0, NULL);
    return V();
}

// Rovio's Beacon billing (Angry Birds 2): GooglePlayBillingProvider(listener).initialize(skus, subs)
// answers on the listener; with no Google Play billing here: onInitializeError, as a phone without
// the Play Store. Nothing answered, the game's startup waited on it.
static jvalue rovio_billing_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *o = new_obj("com/rovio/beacon/billing/GooglePlayBillingProvider");
    o->field[0].l = a[0].l;
    return L((jobject)o);
}
static jvalue rovio_billing_init(jobject self, const jvalue *a) {
    (void)a;
    jobj *o = as_obj(self);
    jobject why = jstr("BILLING_UNAVAILABLE");
    droid_log("java: Rovio billing initialize: no Google Play billing (onInitializeError)");
    if (o && o->field[0].l) proxy_call(o->field[0].l, "onInitializeError", 1, &why);
    return V();
}

// SurfaceTexture / Surface: a video's picture for the game's texture (video_tex.c). Unity's
// VideoPlayer: SurfaceTexture(its texture) -> Surface(it) -> the decoder's output; on each
// onFrameAvailable it calls updateTexImage on its GL thread. Video games only (VIDEO_GAMES).
#define ST_CLASS "android/graphics/SurfaceTexture"
static video_surface *st_of(jobject st) {
    jobj *o = as_obj(st);
    return o && o->cls && !strcmp(o->cls, ST_CLASS) ? (video_surface *)(intptr_t)o->field[0].j : NULL;
}
static jvalue st_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *o = new_obj(ST_CLASS);
    o->field[0].j = (jlong)(intptr_t)vsurf_new((unsigned)a[0].i);
    return L((jobject)o);
}
static jvalue st_listener(jobject self, const jvalue *a) {
    vsurf_set_listener(st_of(self), a[0].l, self);
    return V();
}
static jvalue st_update(jobject self, const jvalue *a) {
    (void)a;
    vsurf_update(st_of(self));
    return V();
}
static jvalue st_matrix(jobject self, const jvalue *a) { // as a decoder's picture: upside down in t
    (void)self;
    static const jfloat m[16] = { 1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1 };
    if (a[0].l) jni->SetFloatArrayRegion(&jni, (jfloatArray)a[0].l, 0, 16, m);
    return V();
}
static jvalue st_timestamp(jobject self, const jvalue *a) {
    (void)a;
    return J(vsurf_timestamp_ns(st_of(self)));
}
static jvalue st_nothing(jobject self, const jvalue *a) { (void)self; (void)a; return V(); }
static jvalue surface_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *o = new_obj("android/view/Surface");
    o->field[0].l = a[0].l;
    return L((jobject)o);
}
// mediandk.c's ANativeWindow_fromSurface: the video picture behind a Surface, or NULL
void *java_surface_video(jobject surface) {
    jobj *o = as_obj(surface);
    if (!o || !o->cls || strcmp(o->cls, "android/view/Surface")) return NULL;
    return st_of(o->field[0].l);
}
// UnityPlayer.showVideoPlayer(file, color, control, scaling, isURL, offset, length): our
// full-screen player (video_player.c); Unity waits while it plays. Video player games only.
int video_player_start(const char *file, int bg, int control, int scaling, int is_url, int offset, int length);
static jvalue unity_show_video(jobject self, const jvalue *a) {
    (void)self;
    return Z(video_player_start(cstr(a[0].l), a[1].i, a[2].i, a[3].i, a[4].z, a[5].i, a[6].i) ? JNI_TRUE : JNI_FALSE);
}
void java_frame_available(void *listener, void *self) {
    jobject st = (jobject)self;
    proxy_call((jobject)listener, "onFrameAvailable", 1, &st);
}

// UnityPlayer.UnitySendMessage(object, method, text): Unity's own native (queued for the
// game's main thread), what plugins' Java code answers C# with
static void unity_send_message(const char *object, const char *method, const char *text) {
    typedef void (*send_fn)(void *env, jclass cls, jobject obj, jobject meth, jobject msg);
    static send_fn send;
    if (!send) send = (send_fn)jni_find_native("nativeUnitySendMessage");
    if (!send) return;
    // the text: a byte[] in newer Unity, a String in older (2017: "(...String;String;String;)V";
    // Genshin Impact's got our bytes as a string - a NullReferenceException box at its login)
    const char *jni_native_signature(const char *name); // jni_impl.c
    jobject msg;
    // (the String form for miHoYo's games only; every other game had the bytes and works so.
    // Imangi's too when their Unity takes a String: Harbor Master's 2018.3 read our bytes as
    // garbage, its config JSON failed and it stayed on the loading picture)
    const char *sig = jni_native_signature("nativeUnitySendMessage");
    const int imangi = java_package && strncmp(java_package, "com.imangi.", 11) == 0;
    if (!((droid_quirks & QUIRK_MIHOYO) || (imangi && sig && sig[0])) || strstr(sig ? sig : "", "[B")) {
        jsize n = (jsize)strlen(text);
        jbyteArray b = jni->NewByteArray(&jni, n);
        jni->SetByteArrayRegion(&jni, b, 0, n, (const jbyte *)text);
        msg = b;
    } else {
        msg = jstr(text);
    }
    send(arm_jni_env(), find_class("com/unity3d/player/UnityPlayer"), jstr(object), jstr(method), msg);
}

// Imangi's ImangiXLSHelper (imangi_xls.c: its own code, apktool of Temple Run 2): Parse / ParseList
// decode the game's shipped configs on an AsyncTask and answer by UnitySendMessage to
// "ImangiXLSHelper" (OnParseComplete / OnParseListComplete; "" when it fails, as its onPostExecute)
typedef struct { char *text; int list; } xls_job;
static void *xls_run(void *arg) {
    xls_job *j = arg;
    int n = 0;
    char *r = j->list ? imangi_xls_parse_list(j->text, &n) : imangi_xls_parse(j->text);
    droid_log("java: ImangiXLSHelper.%s: %s (%d file(s), %zu bytes)", j->list ? "ParseList" : "Parse",
              r ? "decoded" : "failed", j->list ? n : 1, r ? strlen(r) : 0);
    droid_log("java: ImangiXLSHelper in %zu chars, out: %.400s", strlen(j->text), r ? r : "");
    unity_send_message("ImangiXLSHelper", j->list ? "OnParseListComplete" : "OnParseComplete", r ? r : "");
    free(r);
    free(j->text);
    free(j);
    return NULL;
}
static void xls_start(const jvalue *a, int list) {
    xls_job *j = malloc(sizeof(*j));
    if (!j) return;
    const char *t = java_text(a[0].l);
    j->text = strdup(t ? t : "");
    j->list = list;
    pthread_t th;
    if (pthread_create(&th, NULL, xls_run, j) == 0) pthread_detach(th);
    else { free(j->text); free(j); }
}
// Imangi's ImangiFileSystem (its Java: getFilesDir / getExternalFilesDir .getAbsolutePath()): the
// game's data folder for both, as Unity's persistentDataPath here. Null was Temple Run 2's
// ArgumentNullException ("path1", its privacy manager's save file) and its loading picture forever.
static char imangi_provider[256];
static const char *ifs_dir(void) { return game_data_dir[0] ? game_data_dir : game_dir; }
static jvalue ifs_data_path(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(ifs_dir())); }
static jvalue ifs_internal_full(jobject self, const jvalue *a) { // (unused, name): internal/name
    (void)self;
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", ifs_dir(), java_text(a[1].l) ? java_text(a[1].l) : "");
    return L(jstr(p));
}
static jvalue ifs_external_full(jobject self, const jvalue *a) { // (folder, name): external/folder/name
    (void)self;
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s/%s", ifs_dir(), java_text(a[0].l) ? java_text(a[0].l) : "",
             java_text(a[1].l) ? java_text(a[1].l) : "");
    return L(jstr(p));
}

// Sonic Dash (SEGA's gamelib SLGlobal, Hardlight's HLUnityCore): what its Java answers on a
// phone. Null for all of them: an ArgumentNullException (the country) and "Player ID is still
// null or empty" (the Android ID), the loading picture forever. Sonic Dash only (per_game).
static jvalue sega_android_id(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(android_device_id())); }

// Scopely's SDK (Stumble Guys, and its other games): com.scopely.unity.AndroidNativeInfo's
// getNativeProperties(activity) is the device as 15 name / value pairs in one String[30], sent
// with the login. Unanswered it was null: "Unable to create native properties dictionary", and
// the login refused by the server (POST /user/login/v2: 400, "couldn't connect", 2026-11-27).
// The names and their order are its Java's (read from the game's classes8.dex).
static jvalue scopely_native_properties(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char build[32], zone[32];
    snprintf(build, sizeof(build), "%d", droid_java_version_code);
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    snprintf(zone, sizeof(zone), "%ld", (long)local.tm_gmtoff); // seconds east of UTC (TimeZone.getOffset / 1000)
    const char *id = android_device_id();
    const char *pairs[30] = {
        "deviceCarrier", "", "deviceBrand", "Google", "deviceModel", "Pixel 5",
        "deviceManufacturer", "Google", "androidId", id, "deviceId", id, "appBuildNumber", build,
        "locale", droid_locale_id(), "adId", "", "adTrackingEnabled", "false", "idForVendor", "",
        "macAddress", "02:00:00:00:00:00", "openGLVersion", "OpenGL ES 3.2", "isRooted", "false",
        "timeZoneOffset", zone,
    };
    jobjectArray arr = jni->NewObjectArray(&jni, 30, NULL, NULL);
    for (int i = 0; i < 30; i++) jni->SetObjectArrayElement(&jni, arr, i, jstr(pairs[i]));
    droid_log("java: Scopely's device properties given (build %s, time zone %s s)", build, zone);
    return L((jobject)arr);
}
static jvalue sega_ad_id(jobject self, const jvalue *a) { // ad tracking off, as a phone can say
    (void)self; (void)a;
    return L(jstr("00000000-0000-0000-0000-000000000000"));
}
static jvalue sega_storage(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(ifs_dir())); }
static jvalue sega_locale(jobject self, const jvalue *a) { (void)self; (void)a; return I(1); } // LocaleID_US (en_US)
static jvalue sega_connected(jobject self, const jvalue *a) { (void)self; (void)a; return Z(JNI_TRUE); }
static jvalue hl_country(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_country())); }
static jvalue hl_dp_to_px(jobject self, const jvalue *a) { (void)self; return I((jint)(a[0].f * 2.0f + 0.5f)); } // density 2
// Hardlight's Google consent (hlcompliance.ConsentManagementPlatformGoogle): consent not
// required, as Google's UMP answers outside the EU - the game heard nothing after "Agree" and
// waited. Its listener object hears "requested", then "success", as from the phone's UMP.
static char hl_cmp_listener[128];
static jvalue hl_cmp_init(jobject self, const jvalue *a) {
    (void)self;
    snprintf(hl_cmp_listener, sizeof(hl_cmp_listener), "%s", java_text(a[0].l) ? java_text(a[0].l) : "");
    return V();
}
static jvalue hl_cmp_request(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: Hardlight consent: not required (%s hears requested + success)", hl_cmp_listener);
    if (hl_cmp_listener[0]) {
        unity_send_message(hl_cmp_listener, "Native_OnRequestedConsent", "");
        unity_send_message(hl_cmp_listener, "Native_OnRequestConsentSuccess", "");
    }
    return V();
}
static jvalue hl_cmp_status(jobject self, const jvalue *a) { (void)self; (void)a; return I(1); } // NOT_REQUIRED
// Dragon Ball Legends (Dimps' TRAD): its permission dialogs, answered as a phone that had granted them
// (its Java checks each one; all granted, it tells its object OnRequestPermissionsResult "0" and the
// game goes on: unanswered it waited at its loading screen); its notch insets: none on a TV
static jvalue dimps_permissions(jobject self, const jvalue *a) { // (String[] permissions, String object)
    (void)self;
    const char *obj = java_text(a[1].l);
    droid_log("java: Dimps permissions: granted (%s hears OnRequestPermissionsResult 0)", obj ? obj : "?");
    if (obj && obj[0]) unity_send_message(obj, "OnRequestPermissionsResult", "0");
    return V();
}
static jvalue dimps_permission_11(jobject self, const jvalue *a) { // (String permission, String object)
    (void)self;
    const char *obj = java_text(a[1].l);
    droid_log("java: Dimps permission (11+): granted (%s hears 0)", obj ? obj : "?");
    if (obj && obj[0]) unity_send_message(obj, "OnRequestPermissionsResult", "0");
    return V();
}
static jvalue dimps_zero(jobject self, const jvalue *a) { (void)self; (void)a; return I(0); } // granted / no inset
// the Unity player's view (its mUnityPlayer: the activity stands in for both): gree's web view plugin
// asks for it at the title screen's tap and measures it; null, its C# threw and the tap went nowhere
static jvalue unity_player_view(jobject self, const jvalue *a) { (void)a; return L(self); }
// gree's web view (Dragon Ball Legends' "Create User Data"): there's no browser, so its pages are told
// they started and loaded (its C# polls GetMessage for "CallOnStarted:url" / "CallOnLoaded:url"); the
// pages and scripts it asks for are logged, to see what the game waits on
static char gree_msgs[8][1024];
static int gree_head, gree_count;
static int gree_on_puzzle; // the page loaded last is the game's captcha page (its login.php)
static pthread_mutex_t gree_lock = PTHREAD_MUTEX_INITIALIZER;
static void gree_push(const char *kind, const char *text) {
    pthread_mutex_lock(&gree_lock);
    if (gree_count < 8) {
        snprintf(gree_msgs[(gree_head + gree_count) % 8], sizeof gree_msgs[0], "%s:%s", kind, text ? text : "");
        gree_count++;
    }
    pthread_mutex_unlock(&gree_lock);
}
static jvalue gree_load_url(jobject self, const jvalue *a) {
    (void)self;
    const char *url = java_text(a[0].l);
    droid_log("java: web view: LoadURL %s", url ? url : "(null)");
    gree_on_puzzle = url && strstr(url, "/login.php") != NULL;
    gree_push("CallOnStarted", url);
    gree_push("CallOnLoaded", url);
    return V();
}
static jvalue gree_eval_js(jobject self, const jvalue *a) {
    (void)self;
    const char *js = java_text(a[0].l);
    droid_log("java: web view: EvaluateJS %.900s", js ? js : "(null)");
    return V();
}
// a page's answer to the game: its captcha page, solved in a browser, ends with
// window.location = "unity:<answer>"; that answer, put in data/webview_answer.txt, reaches the
// game as a phone's web view gives it ("CallFromJS:<answer>")
// Only the captcha page gets it (the game's other pages, its privacy page first, would take it);
// the file stays: the game's server took a saved answer again for a new player
static jobject gree_answer(void) {
    if (!gree_on_puzzle) return NULL;
    static char m[8200];
    FILE *f = fopen(APP0 "/data/webview_answer.txt", "r");
    if (!f) return NULL;
    gree_on_puzzle = 0;
    static char t[8192];
    size_t n = fread(t, 1, sizeof t - 1, f);
    fclose(f);
    t[n] = 0;
    while (n && (t[n - 1] == '\n' || t[n - 1] == '\r' || t[n - 1] == ' ' || t[n - 1] == '"')) t[--n] = 0;
    const char *ans = t;
    while (*ans == ' ' || *ans == '"') ans++;
    if (!strncmp(ans, "unity:", 6)) ans += 6;
    snprintf(m, sizeof m, "CallFromJS:%s", ans);
    droid_log("java: web view: the page's answer (%zu letters) goes to the game", strlen(ans));
    return jstr(m);
}
static jvalue gree_get_message(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char m[1024];
    pthread_mutex_lock(&gree_lock);
    if (!gree_count) { pthread_mutex_unlock(&gree_lock); return L(gree_answer()); }
    memcpy(m, gree_msgs[gree_head], sizeof m);
    gree_head = (gree_head + 1) % 8, gree_count--;
    pthread_mutex_unlock(&gree_lock);
    droid_log("java: web view: message %.200s", m);
    return L(jstr(m));
}
static jvalue gree_destroy(jobject self, const jvalue *a) {
    (void)self; (void)a;
    gree_on_puzzle = 0;
    pthread_mutex_lock(&gree_lock);
    gree_head = gree_count = 0;
    pthread_mutex_unlock(&gree_lock);
    return V();
}
static jvalue gree_true(jobject self, const jvalue *a) { (void)self; (void)a; return I(1); }
static jvalue gree_void(jobject self, const jvalue *a) { (void)self; (void)a; return V(); }
static jvalue hl_language(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_lang())); }
// UNO (NetEase's com.netease.tools.Utility): free space in MB (0 was its "insufficient storage"),
// its UUID and "app opened" record (SharedPreferences unoConfig on a phone: files of ours here),
// the country. UNO only.
static void uno_file(char *out, size_t n, const char *name) {
    char rel[200], dir[512];
    game_path(dir, sizeof(dir), "files");
    mkdir(dir, 0777);
    snprintf(rel, sizeof(rel), "files/uno_%s", name);
    game_path(out, n, rel);
}
static jobject uno_load(const char *name, const char *dflt) {
    char p[512], v[256];
    uno_file(p, sizeof(p), name);
    FILE *f = fopen(p, "r");
    size_t k = f ? fread(v, 1, sizeof(v) - 1, f) : 0;
    if (f) fclose(f);
    v[k] = 0;
    return jstr(f ? v : dflt);
}
static void uno_save(const char *name, jobject text) {
    char p[512];
    uno_file(p, sizeof(p), name);
    FILE *f = fopen(p, "w");
    if (f) {
        fputs(java_text(text) ? java_text(text) : "", f);
        fclose(f);
    }
}
static jvalue uno_free_mb(jobject self, const jvalue *a) { (void)self; (void)a; return J(16384); }
static jvalue uno_uuid_load(jobject self, const jvalue *a) { (void)self; (void)a; return L(uno_load("uuid", "")); }
static jvalue uno_uuid_save(jobject self, const jvalue *a) { (void)self; uno_save("uuid", a[0].l); return V(); }
static jvalue uno_opened_load(jobject self, const jvalue *a) { (void)self; (void)a; return L(uno_load("opened", "NO")); }
static jvalue uno_opened_save(jobject self, const jvalue *a) { (void)self; uno_save("opened", a[0].l); return V(); }
static jvalue uno_country(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("US")); }
// Sonic Boom's own plugin (com.sega.sonicboomandroid.plugin): HLUtils' locale (en_US: its US = 2)
// and BoomDeviceIdentifier, a file of the game's files folder ("" if none). Null / false: an
// ArgumentNullException and "Failed to save the boom server identifier on device"
static jvalue boom_locale(jobject self, const jvalue *a) { (void)self; (void)a; return I(2); }
static jvalue boom_locale_text(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_locale_id())); }
static jvalue boom_country(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("US")); }
static void boom_id_path(char *out, size_t n) { game_path(out, n, "files/sonic_boom_device_identifier"); }
static jvalue boom_id_get(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char p[512], id[128] = "";
    boom_id_path(p, sizeof(p));
    FILE *f = fopen(p, "r");
    if (f) {
        const size_t k = fread(id, 1, sizeof(id) - 1, f);
        id[k] = 0;
        fclose(f);
    }
    return L(jstr(id));
}
static jvalue boom_id_set(jobject self, const jvalue *a) {
    (void)self;
    char p[512], dir[512];
    game_path(dir, sizeof(dir), "files");
    mkdir(dir, 0777);
    boom_id_path(p, sizeof(p));
    FILE *f = fopen(p, "w");
    if (f) {
        fputs(java_text(a[0].l) ? java_text(a[0].l) : "", f);
        fclose(f);
    }
    return Z(f ? JNI_TRUE : JNI_FALSE);
}
// SEGA's Google Play Games sign-in (SLSocialInterface.Authenticate -> GooglePlayInterface): no
// Play Games here, so it ends as a phone's failed sign-in, "Community" hears
// OnGameCenterAuthenticateComplete "false" (online, the PS5 waited on the loading picture for it)
static jvalue sega_gp_auth(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: SEGA Google Play sign-in: not signed in (Community hears false)");
    unity_send_message("Community", "OnGameCenterAuthenticateComplete", "false");
    return V();
}
static jvalue sega_gp_no(jobject self, const jvalue *a) { (void)self; (void)a; return Z(JNI_FALSE); }
// SEGA's DashServerIdentifier: the account id the game's server gave, in a file of the game's
// files folder ("production": sonic_dash_server_identifier, else ..._<environment>); "" if none
static void dash_id_path(char *out, size_t n, const char *env) {
    char rel[200];
    if (!env || !strcmp(env, "production")) snprintf(rel, sizeof(rel), "files/sonic_dash_server_identifier");
    else snprintf(rel, sizeof(rel), "files/sonic_dash_server_identifier_%s", env);
    game_path(out, n, rel);
}
static jvalue dash_id_get(jobject self, const jvalue *a) {
    (void)self;
    char p[512], id[51] = "";
    dash_id_path(p, sizeof(p), java_text(a[0].l));
    FILE *f = fopen(p, "r");
    if (f) {
        const size_t k = fread(id, 1, 50, f);
        id[k] = 0;
        fclose(f);
    }
    return L(jstr(id));
}
static jvalue dash_id_set(jobject self, const jvalue *a) { // (id, environment)
    (void)self;
    char p[512], dir[512];
    game_path(dir, sizeof(dir), "files");
    mkdir(dir, 0777);
    dash_id_path(p, sizeof(p), java_text(a[1].l));
    FILE *f = fopen(p, "w");
    if (f) {
        fputs(java_text(a[0].l) ? java_text(a[0].l) : "", f);
        fclose(f);
    }
    return Z(f ? JNI_TRUE : JNI_FALSE);
}
static jvalue hl_cmp_complete(jobject self, const jvalue *a) { (void)self; (void)a; return Z(JNI_TRUE); }
static jvalue ifs_set_provider(jobject self, const jvalue *a) {
    (void)self;
    snprintf(imangi_provider, sizeof(imangi_provider), "%s", java_text(a[0].l) ? java_text(a[0].l) : "");
    return V();
}
static jvalue ifs_get_provider(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(imangi_provider)); }

static jvalue xls_parse(jobject self, const jvalue *a) { (void)self; xls_start(a, 0); return V(); }
static jvalue xls_parse_list(jobject self, const jvalue *a) { (void)self; xls_start(a, 1); return V(); }

// Prime31's Etcetera plugin (com.prime31.EtceteraPlugin: native Android dialogs, toasts, review
// asks), answered as its Java does through UnitySendMessage to "EtceteraAndroidManager". No dialogs
// here: an alert's positive button pressed at once, a prompt finished with its text. Its null
// instance() was Temple Run 1's NullReferenceException in its privacy flow - input off, frozen.
static jvalue p31_instance(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static jobject inst;
    if (!inst) inst = (jobject)new_obj("com/prime31/EtceteraPlugin");
    return L(inst);
}
// The Infinity Blade III / II ports (com.ib3port.game, com.ib2port.game; MIT, iOS UE3 on Android):
// their GameActivity's Java, as their native code calls it on the activity.
// showAlert(id, title, message, buttons[], cancel, style, text): no dialogs here: logged, and
// answered with its cancel button (else the first) through the game's nativeAlertResult, a moment
// later on a thread of its own (as Android's UI thread would: the game waits for it after the call).
// httpRequest (ClashMob's server): offline (null), the game plays without it.
typedef struct { jint id, button; jobject text; } ib_alert;
static void *ib_alert_answer(void *arg) {
    ib_alert *al = arg;
    usleep(100000);
    typedef void (*result_fn)(void *env, jclass cls, jint id, jint button, jobject text);
    static result_fn result;
    if (!result) result = (result_fn)jni_find_native("nativeAlertResult");
    if (result) result(arm_jni_env(), find_class(droid_game_in("com.ib2port.") ? "com/ib2port/game/GameActivity" : droid_game_in("com.ib1port.") ? "com/ib1port/game/GameActivity" : "com/ib3port/game/GameActivity"), al->id, al->button, al->text);
    else droid_log("java: ib alert %d: no nativeAlertResult registered", al->id);
    free(al);
    return NULL;
}
static jvalue ib_show_alert(jobject self, const jvalue *a) {
    (void)self;
    ib_alert *al = malloc(sizeof(*al));
    if (!al) return V();
    al->id = a[0].i, al->button = a[4].i >= 0 ? a[4].i : 0, al->text = a[6].l;
    const char *title = cstr(a[1].l), *msg = cstr(a[2].l);
    droid_log("java: ib alert %d \"%s\": \"%.300s\" (style %d) -> button %d", al->id, title ? title : "", msg ? msg : "",
              a[5].i, al->button);
    pthread_t t;
    if (pthread_create(&t, NULL, ib_alert_answer, al) == 0) pthread_detach(t);
    else free(al);
    return V();
}
// Glu Central Services' consent (csdk.glucentralservices.util.AndroidPlatform: EA / Glu games,
// Plants vs. Zombies FREE): the game asks Java for Google's privacy form and waits on its natives'
// answer. No forms here: answered as outside the EU (no form needed, nothing to accept), a moment
// later on a thread of its own as Android's UI thread would - the game sat on a black screen,
// waiting (2026-11-27).
typedef struct { int kind; jlong handle, handle2; jobject self; } glu_consent;
static void *glu_consent_answer(void *arg) {
    glu_consent *c = arg;
    usleep(50000);
    void *env = arm_jni_env();
    if (c->kind == 0) { // requestCMPConsentInfo -> onRequestCMPConsentInfoComplete(handle, shouldShow)
        void (*done)(void *, jobject, jlong, jboolean) = jni_find_native("onRequestCMPConsentInfoComplete");
        if (done) done(env, c->self, c->handle, JNI_FALSE);
        droid_log("java: Glu consent: CMP info answered (no form needed)%s", done ? "" : " - its native is missing");
    } else if (c->kind == 1) { // showConsent -> onShowConsentComplete(handle, status), deleteConsentCallbacks
        void (*done)(void *, jobject, jlong, jobject) = jni_find_native("onShowConsentComplete");
        void (*del)(void *, jobject, jlong, jlong) = jni_find_native("deleteConsentCallbacks");
        // what consentform.html's JavaScript sends when the user accepts the terms and its age gate
        // (dismissConsentModal(result): result.terms = "yes", .privacy = "showATT", .date_of_birth a
        // year-month): an adult who agreed. An empty status was taken as an error ("showError").
        void (*event)(void *, jobject, jlong, jobject) = jni_find_native("onConsentEvent");
        if (event) event(env, c->self, c->handle2, jstr("NOTICE_ACCEPTED"));
        if (done) done(env, c->self, c->handle, jstr("{\"terms\":\"yes\",\"privacy\":\"showATT\",\"date_of_birth\":\"1990-01\"}"));
        if (del) del(env, c->self, c->handle, c->handle2);
        droid_log("java: Glu consent: terms and age gate accepted%s", done ? "" : " - its native is missing");
    } else { // showCMPConsentForm -> onShowCMPConsentFormComplete(handle, ok, five strings)
        void (*done)(void *, jobject, jlong, jboolean, jobject, jobject, jobject, jobject, jobject) =
            jni_find_native("onShowCMPConsentFormComplete");
        if (done) done(env, c->self, c->handle, JNI_TRUE, jstr(""), jstr(""), jstr(""), jstr(""), jstr(""));
        droid_log("java: Glu consent: CMP form answered%s", done ? "" : " - its native is missing");
    }
    free(c);
    return NULL;
}
static jvalue glu_consent_start(int kind, jobject self, const jvalue *a) {
    glu_consent *c = malloc(sizeof(*c));
    if (!c) return V();
    c->kind = kind, c->handle = a[0].j, c->handle2 = kind == 1 ? a[1].j : 0, c->self = self;
    pthread_t t;
    if (pthread_create(&t, NULL, glu_consent_answer, c) == 0) pthread_detach(t);
    else free(c);
    return V();
}
// Glu Central Services' other asynchronous calls: the game calls Java, Java answers later through
// a native. Answered as its Java does with no service / no network, a moment later on a thread of
// their own. scheduleEvent is Glu's own clock (a Timer calling onTimerEvent after the delay): never
// firing, its logic never moved on.
typedef struct { int kind; jlong a, b; jobject self; } glu_call;
static void *glu_call_answer(void *arg) {
    glu_call *c = arg;
    void *env;
    if (c->kind == 3) { // scheduleEvent(delay ms, handle) -> onTimerEvent(handle)
        jlong ms = c->a < 0 ? 0 : c->a > 600000 ? 600000 : c->a;
        usleep((useconds_t)(ms * 1000));
        env = arm_jni_env();
        void (*fire)(void *, jobject, jlong) = jni_find_native("onTimerEvent");
        if (fire) fire(env, c->self, c->b);
        free(c);
        return NULL;
    }
    usleep(20000);
    env = arm_jni_env();
    if (c->kind == 0) { // getAgeRange -> onAgeRangeComplete(handle, false, 0, 0, true, null, error)
        void (*done)(void *, jobject, jlong, jboolean, jlong, jlong, jboolean, jobject, jobject) = jni_find_native("onAgeRangeComplete");
        if (done) done(env, c->self, c->a, JNI_FALSE, 0, 0, JNI_TRUE, NULL, jstr("android_error_generic"));
        droid_log("java: Glu: age range answered (not available)%s", done ? "" : " - its native is missing");
    } else if (c->kind == 1) { // sendHTTPRequest -> onHTTPResponse(handle, 0, null, null): no network
        void (*done)(void *, jobject, jlong, jint, jobject, jobject) = jni_find_native("onHTTPResponse");
        if (done) done(env, c->self, c->b, 0, NULL, NULL);
    } else if (c->kind == 2) { // downloadFile -> onDownloadResponse(handle, 0, ""): as its Java on failure
        void (*done)(void *, jobject, jlong, jint, jobject) = jni_find_native("onDownloadResponse");
        if (done) done(env, c->self, c->b, 0, jstr(""));
    }
    free(c);
    return NULL;
}
static jvalue glu_call_start(int kind, jobject self, jlong a, jlong b) {
    glu_call *c = malloc(sizeof(*c));
    if (!c) return V();
    c->kind = kind, c->a = a, c->b = b, c->self = self;
    pthread_t t;
    if (pthread_create(&t, NULL, glu_call_answer, c) == 0) pthread_detach(t);
    else free(c);
    return V();
}
static jvalue glu_age_range(jobject self, const jvalue *a) { return glu_call_start(0, self, a[0].j, 0); }
static jvalue glu_http(jobject self, const jvalue *a) { return glu_call_start(1, self, a[4].j, a[5].j); }
static jvalue glu_download(jobject self, const jvalue *a) { return glu_call_start(2, self, a[2].j, a[3].j); }
static jvalue glu_schedule(jobject self, const jvalue *a) { return glu_call_start(3, self, a[0].j, a[1].j); }
static jvalue glu_true(jobject s, const jvalue *a) { (void)s; (void)a; return Z(JNI_TRUE); }
static jvalue glu_files(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char p[300];
    return L(jstr(data_path(p, sizeof(p), "files")));
}
static jvalue glu_package(jobject s, const jvalue *a) {
    (void)s; (void)a;
    extern const char *java_package; // jni_impl.c
    return L(jstr(java_package ? java_package : ""));
}
static jvalue glu_version(jobject s, const jvalue *a) {
    (void)s; (void)a;
    extern const char *droid_version_name; // app_main.c
    return L(jstr(droid_version_name && droid_version_name[0] ? droid_version_name : "1.0"));
}
static jvalue glu_uuid(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char u[40];
    unsigned r[4];
    for (int i = 0; i < 4; i++) r[i] = (unsigned)rand() ^ ((unsigned)rand() << 16);
    snprintf(u, sizeof(u), "%08x-%04x-4%03x-a%03x-%04x%08x", r[0], r[1] & 0xffff, r[1] >> 20, r[2] & 0xfff, r[2] >> 16, r[3]);
    return L(jstr(u));
}
static jvalue glu_cores(jobject s, const jvalue *a) { (void)s; (void)a; return I(8); }
static jvalue glu_tier(jobject s, const jvalue *a) { (void)s; (void)a; return I(2); }
static jvalue glu_screen(jobject s, const jvalue *a) {
    (void)s; (void)a;
    char t[32];
    snprintf(t, sizeof(t), "%dx%d", droid_game_w, droid_game_h);
    return L(jstr(t));
}
static jvalue glu_ram(jobject s, const jvalue *a) {
    (void)s; (void)a;
    jvalue v;
    v.d = 8192.0; // MB
    return v;
}
static jvalue glu_cmp_info(jobject self, const jvalue *a) { return glu_consent_start(0, self, a); }
static jvalue glu_show_consent(jobject self, const jvalue *a) { return glu_consent_start(1, self, a); }
static jvalue glu_cmp_form(jobject self, const jvalue *a) { return glu_consent_start(2, self, a); }
static jvalue ib_http(jobject self, const jvalue *a) {
    (void)self;
    const char *method = cstr(a[0].l), *url = cstr(a[1].l);
    static int told;
    if (told++ < 10) droid_log("java: ib httpRequest %s %s: offline", method ? method : "?", url ? url : "?");
    return L(NULL);
}

static jvalue p31_show_alert(jobject self, const jvalue *a) { // (title, message, positive, negative)
    (void)self;
    const char *pos = cstr(a[2].l);
    droid_log("java: Etcetera alert \"%s\": \"%s\" -> \"%s\" pressed", cstr(a[0].l) ? cstr(a[0].l) : "",
              cstr(a[1].l) ? cstr(a[1].l) : "", pos ? pos : "");
    unity_send_message("EtceteraAndroidManager", "alertButtonClicked", pos ? pos : "");
    return V();
}
static jvalue p31_show_prompt(jobject self, const jvalue *a) { // (title, message, hint, text, positive, negative)
    (void)self;
    const char *text = cstr(a[3].l);
    droid_log("java: Etcetera prompt \"%s\" -> \"%s\"", cstr(a[0].l) ? cstr(a[0].l) : "", text ? text : "");
    unity_send_message("EtceteraAndroidManager", "promptFinishedWithText", text ? text : "");
    return V();
}
static jvalue p31_nothing(jobject self, const jvalue *a) { (void)self; (void)a; return V(); }

// Stan's Assets native popups: ShowMessage(title, message, "button|button|...", theme). No
// Android dialogs here: the yes button pressed at once (agree / accept / OK / yes / continue,
// else the first); the plugin answers with its text (Shadow Fight 2's terms of use waited)
static jvalue mnp_show_message(jobject self, const jvalue *a) {
    (void)self;
    const char *title = cstr(a[0].l), *buttons = cstr(a[2].l);
    static const char *const yes[] = { "agree", "accept", "ok", "yes", "continue" };
    char pick[128] = "OK", tok[128];
    int found = 0;
    for (size_t y = 0; y < sizeof(yes) / sizeof(yes[0]) && !found && buttons; y++)
        for (const char *p = buttons; *p && !found;) {
            size_t n = strcspn(p, "|");
            snprintf(tok, sizeof(tok), "%.*s", (int)(n < sizeof(tok) - 1 ? n : sizeof(tok) - 1), p);
            char low[128];
            size_t k = 0;
            for (; tok[k] && k < sizeof(low) - 1; k++) low[k] = (char)tolower((unsigned char)tok[k]);
            low[k] = 0;
            const char *w = strstr(low, yes[y]); // a whole word ("User Agreement" isn't "agree")
            size_t wl = strlen(yes[y]);
            if (w && (w == low || !isalpha((unsigned char)w[-1])) && !isalpha((unsigned char)w[wl])) {
                snprintf(pick, sizeof(pick), "%s", tok);
                found = 1;
            }
            p += n + (p[n] == '|');
        }
    if (!found && buttons && *buttons) snprintf(pick, sizeof(pick), "%.*s", (int)strcspn(buttons, "|"), buttons);
    droid_log("java: popup \"%s\" (%s): \"%s\" pressed", title ? title : "", buttons ? buttons : "", pick);
    unity_send_message("AndroidPopUp", "onPopUpCallBack", pick);
    return V();
}

// UnityPlayer.getNetworkConnectivity: Unity's NetworkReachability, 2 = local network (Wi-Fi /
// Ethernet); 0 told games "no internet" and they skipped their downloads
static jvalue network_lan(jobject self, const jvalue *a) { (void)self; (void)a; return I(settings.offline ? 0 : 2); }
// Unreal's GameActivity.AndroidThunkJava_GetNetworkConnectionType: its ENetworkConnectionType
// (1 none, 2 airplane mode, 3 cell, 4 Wi-Fi, 7 Ethernet). Unity's 2 told Unreal "airplane mode":
// Fortnite's online status went to Disabled (2026-11-28)
static jvalue ue_network_type(jobject self, const jvalue *a) { (void)self; (void)a; return I(settings.offline ? 1 : 4); }

// An Unreal game's fatal error text, found in its library's writable memory (GErrorHist & co.:
// "Assertion failed: ... [File:...]", "Fatal error: ..."), UTF-16 or plain: its log may not be open
// yet when the error comes (Fortnite's came before "Log file open", 2026-11-29), so it is read here
#include <elf.h>
void java_engine_error_text(void) {
    extern uint64_t arm_guest_reg(int i); // arm_cpu.cpp
    const char *name = NULL;
    so_module *m = arm_module_at(arm_guest_reg(30), &name, NULL);
    if (!m || !m->phdr) return;
    static const char *const marks[] = { "Assertion failed", "Fatal error", "Ensure condition failed", "[File:" };
    int shown = 0;
    char last[420] = "";
    const Elf64_Phdr *ph = (const Elf64_Phdr *)m->phdr;
    for (int s = 0; s < m->phnum && shown < 6; s++) {
        if (ph[s].p_type != PT_LOAD || !(ph[s].p_flags & PF_W)) continue;
        const uint8_t *lo = (const uint8_t *)(uintptr_t)(m->bias + ph[s].p_vaddr), *hi = lo + ph[s].p_memsz;
        for (size_t k = 0; k < sizeof(marks) / sizeof(marks[0]) && shown < 6; k++) {
            const char *w = marks[k];
            const size_t n = strlen(w);
            for (int wide = 0; wide < 2 && shown < 6; wide++) {
                const size_t step = wide ? 2 : 1;
                for (const uint8_t *p = lo; p + n * step < hi && shown < 6; p++) {
                    if (*p != (uint8_t)w[0]) continue;
                    size_t i = 1;
                    while (i < n && p[i * step] == (uint8_t)w[i] && (!wide || p[i * step - 1] == 0)) i++;
                    if (i < n || (wide && p[1] != 0)) continue;
                    char text[420];
                    size_t t = 0;
                    for (const uint8_t *q = p; q + step <= hi && t < sizeof(text) - 1; q += step) {
                        const unsigned c = wide ? (unsigned)q[0] | (unsigned)q[1] << 8 : q[0];
                        if (!c) break;
                        text[t++] = c >= 32 && c < 127 ? (char)c : c == 10 || c == 13 ? ' ' : '?';
                    }
                    text[t] = 0;
                    if (t < n + 2 || !strcmp(text, last)) continue;
                    snprintf(last, sizeof(last), "%s", text);
                    droid_log("java:   its error text (%s, %s): %s", name ? name : "?", wide ? "UTF-16" : "bytes", text);
                    shown++;
                    p += t * step;
                }
            }
        }
    }
    if (!shown) droid_log("java:   no error text found in %s's memory", name ? name : "its library");
}

// Unreal's GameActivity.AndroidThunkJava_AddNetworkListener: Android's ConnectivityManager callback;
// the network there from the start, so the game's nativeNetworkChanged is called once, as
// Android's first onAvailable is. A stub left Fortnite on its "Downloading" screen with no
// connection made at all: it waits to hear of a network (2026-11-29).
static void *ue_network_told(void *arg) {
    (void)arg;
    usleep(300000);
    typedef void (*changed_fn)(void *env, jobject self);
    changed_fn changed = (changed_fn)jni_find_native("nativeNetworkChanged");
    if (changed) {
        droid_log("java: network listener: the game told the network is there (nativeNetworkChanged)");
        changed(arm_jni_env(), find_class("com/epicgames/unreal/GameActivity"));
    } else droid_log("java: network listener: no nativeNetworkChanged registered");
    return NULL;
}
static jvalue ue_add_network_listener(jobject self, const jvalue *a) {
    (void)self; (void)a;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1 << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, ue_network_told, NULL);
    pthread_attr_destroy(&at);
    jvalue r = { 0 };
    return r;
}

// Unreal's kept sign-in (WebAuthStoreCredentials / WebAuthGetId / WebAuthGetToken: Android's
// SharedPreferences): kept in the game's folder (webauth.txt, "env<TAB>id<TAB>token" lines), so a
// sign-in lasts from one launch to the next. (Stubs: Fortnite asked for a sign-in every time, 2026-11-29.)
static pthread_mutex_t webauth_lock = PTHREAD_MUTEX_INITIALIZER;
static int webauth_find(const char *env, char *id, size_t idn, char *tok, size_t tokn) {
    char p[512], line[4096];
    FILE *f = fopen(game_path(p, sizeof p, "webauth.txt"), "r");
    if (!f) return 0;
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t1 || !t2) continue;
        *t1 = *t2 = 0;
        if (strcmp(line, env)) continue;
        if (id) snprintf(id, idn, "%s", t1 + 1);
        if (tok) snprintf(tok, tokn, "%s", t2 + 1);
        found = 1;
    }
    fclose(f);
    return found;
}
static jvalue ue_webauth_store(jobject self, const jvalue *a) {
    (void)self;
    const char *id = cstr(a[0].l), *tok = cstr(a[1].l), *env = cstr(a[2].l);
    jvalue r = { 0 };
    if (!env) return r;
    pthread_mutex_lock(&webauth_lock);
    char p[512], tmp[520], line[4096];
    game_path(p, sizeof p, "webauth.txt");
    snprintf(tmp, sizeof tmp, "%s.new", p);
    FILE *in = fopen(p, "r"), *out = fopen(tmp, "w");
    if (out) {
        while (in && fgets(line, sizeof line, in)) { // the other environments' lines kept
            char *t = strchr(line, '\t');
            if (t && (size_t)(t - line) == strlen(env) && !strncmp(line, env, strlen(env))) continue;
            fputs(line, out);
        }
        if (id && *id && tok && *tok && !strpbrk(id, "\t\n") && !strpbrk(tok, "\t\n")) fprintf(out, "%s\t%s\t%s\n", env, id, tok);
        fclose(out);
        rename(tmp, p);
    }
    if (in) fclose(in);
    pthread_mutex_unlock(&webauth_lock);
    droid_log("java: web sign-in kept for %s (%s)", env, id && *id ? "an account" : "cleared");
    return r;
}
static jvalue ue_webauth_get(jobject self, const jvalue *a, int token) {
    (void)self;
    const char *env = cstr(a[0].l);
    char id[256] = "", tok[3500] = "";
    pthread_mutex_lock(&webauth_lock);
    const int have = env && webauth_find(env, id, sizeof id, tok, sizeof tok);
    pthread_mutex_unlock(&webauth_lock);
    jvalue r = { 0 };
    if (have) r.l = (jobject)jstr(token ? tok : id);
    memset(tok, 0, sizeof tok);
    return r;
}
static jvalue ue_webauth_get_id(jobject self, const jvalue *a) { return ue_webauth_get(self, a, 0); }
// WebAuthClearCredentials(environment): the sign-in kept for it forgotten (the game's logout). Missing,
// Fortnite's logout left the old sign-in kept: the next start tried it, "unable to login" (2026-11-29)
static jvalue ue_webauth_clear(jobject self, const jvalue *a) {
    jvalue b[3];
    b[0].l = NULL, b[1].l = NULL, b[2] = a[0]; // (no id, no token: the environment's line dropped)
    return ue_webauth_store(self, b);
}
static jvalue ue_webauth_get_token(jobject self, const jvalue *a) { return ue_webauth_get(self, a, 1); }

// Unreal's web sign-in (GameActivity.AndroidThunkJava_StartAuthSession(url, scheme): Android opens
// a browser tab, and the page's redirect to scheme://... comes back to the game's
// handleAuthSessionResponse). No browser in the game here: the account's own sign-in done on the
// user's phone or PC, on the same service - its authorization code, which Epic shows for the
// game's client at /id/api/redirect once signed in, typed on the console's keyboard and handed back
// as the redirect would be. No password passes through the console. (Fortnite's "Sign in" waited
// for ever: a stub, 2026-11-29.)
static char ue_auth_scheme[128], ue_auth_client[64];
static void *ue_auth_session(void *arg) {
    (void)arg;
    char msg[600], code[2048] = "", url[512] = "";
    int k = 0;
    // On a phone first: the QR code on the game's screen opens this console's page, which links to
    // Epic's sign-in (it ends on Epic's page with the code) and takes the code pasted back
    int plain_client = ue_auth_client[0] != 0;
    for (const char *t = ue_auth_client; *t; t++)
        if (!isalnum((unsigned char)*t)) plain_client = 0;
    if (plain_client) {
        char link[400];
        snprintf(link, sizeof link,
                 "https://www.epicgames.com/id/login?redirectUrl=https%%3A%%2F%%2Fwww.epicgames.com%%2Fid%%2Fapi%%2Fredirect"
                 "%%3FclientId%%3D%s%%26responseType%%3Dcode",
                 ue_auth_client);
        droid_log("java: web sign-in: the code asked on a phone page (client %s)", ue_auth_client);
        k = droid_web_code("Epic", link, "Sign in to Epic Games",
                           "When it shows a page of text, copy the authorizationCode (or all of it) and paste it here:", code,
                           sizeof code, 300);
    }
    if (k != 1) { // (no phone: the console's keyboard)
        snprintf(msg, sizeof msg,
                 "Epic sign-in: on your phone or PC, sign in at epicgames.com, then open "
                 "epicgames.com/id/api/redirect?clientId=%s&responseType=code and type the authorizationCode it shows",
                 ue_auth_client);
        droid_show(msg);
        droid_log("java: web sign-in: the code asked on the console's keyboard (client %s)", ue_auth_client);
        k = droid_keyboard_ask("Epic authorizationCode (from epicgames.com/id/api/redirect)", "", 120, code, sizeof code);
    }
    // the code alone, from what was typed (the bare code, the redirect address, or the page's JSON)
    char *c = code, *q;
    if ((q = strstr(code, "authorizationCode\":\""))) c = q + 20;
    else if ((q = strstr(code, "code="))) c = q + 5;
    while (*c == ' ' || *c == '"') c++;
    c[strcspn(c, "\"&\r\n ")] = 0;
    if (k == 1 && *c) snprintf(url, sizeof url, "%s://epic/auth?code=%s", ue_auth_scheme, c);
    droid_log("java: web sign-in: %s", url[0] ? "a code given back to the game" : "cancelled");
    typedef void (*response_fn)(void *env, jobject self, jobject redirect);
    response_fn back = (response_fn)jni_find_native("handleAuthSessionResponse");
    if (back) back(arm_jni_env(), find_class("com/epicgames/unreal/GameActivity"), (jobject)jstr(url));
    else droid_log("java: web sign-in: no handleAuthSessionResponse registered");
    memset(code, 0, sizeof code);
    memset(url, 0, sizeof url);
    return NULL;
}
static jvalue ue_start_auth_session(jobject self, const jvalue *a) {
    (void)self;
    const char *u = cstr(a[0].l), *sch = cstr(a[1].l);
    snprintf(ue_auth_scheme, sizeof ue_auth_scheme, "%s", sch && *sch ? sch : "eos");
    ue_auth_client[0] = 0;
    const char *ci = u ? strstr(u, "client_id=") : NULL;
    if (ci) {
        snprintf(ue_auth_client, sizeof ue_auth_client, "%s", ci + 10);
        ue_auth_client[strcspn(ue_auth_client, "&")] = 0;
    }
    if (!sch || !*sch) { // the scheme from the address's redirect_uri (eos.<client>://...)
        const char *r = u ? strstr(u, "redirect_uri=") : NULL;
        if (r) {
            snprintf(ue_auth_scheme, sizeof ue_auth_scheme, "%s", r + 13);
            char *e = strstr(ue_auth_scheme, "://");
            if (e) *e = 0;
        }
    }
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1 << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, ue_auth_session, NULL);
    pthread_attr_destroy(&at);
    jvalue r = { 0 };
    return r;
}

// Unreal's virtual keyboard (GameActivity.AndroidThunkJava_ShowVirtualKeyboardInput / ...InputDialog
// (inputType, label, contents)): Android's soft keyboard. Here the console's keyboard on a thread of its
// own; what was typed goes back as Android's GameActivity gives it: the dialog's through
// nativeVirtualKeyboardResult(ok, text), the in-place one's through nativeVirtualKeyboardChanged(text),
// then Enter (nativeVirtualKeyboardSendKey 66) and nativeVirtualKeyboardVisible(false). Unanswered (stubs),
// no keyboard ever came up: no chat, no text fields (Fortnite, 2026-11-29). Nothing typed is logged.
static volatile int ue_kb_open;
typedef struct { int dialog; char label[160], text[512]; } ue_kb_ask;
static void *ue_kb_thread(void *arg) {
    ue_kb_ask *q = arg;
    char typed[512] = "";
    const int k = droid_keyboard_ask(q->label[0] ? q->label : NULL, q->text, 256, typed, sizeof typed);
    void *env = arm_jni_env();
    jobject cls = find_class("com/epicgames/unreal/GameActivity");
    droid_log("java: virtual keyboard (%s): %s", q->dialog ? "dialog" : "in place", k == 1 ? "text given back" : "cancelled");
    if (q->dialog) {
        void (*result)(void *, jobject, int, jobject) = (void (*)(void *, jobject, int, jobject))jni_find_native("nativeVirtualKeyboardResult");
        if (result) result(env, cls, k == 1, (jobject)jstr(k == 1 ? typed : q->text));
    } else {
        void (*changed)(void *, jobject, jobject) = (void (*)(void *, jobject, jobject))jni_find_native("nativeVirtualKeyboardChanged");
        void (*key)(void *, jobject, int) = (void (*)(void *, jobject, int))jni_find_native("nativeVirtualKeyboardSendKey");
        void (*visible)(void *, jobject, int) = (void (*)(void *, jobject, int))jni_find_native("nativeVirtualKeyboardVisible");
        if (k == 1 && changed) changed(env, cls, (jobject)jstr(typed));
        if (k == 1 && key) key(env, cls, 66); // KEYCODE_ENTER: the text sent
        if (visible) visible(env, cls, 0);
    }
    memset(typed, 0, sizeof typed);
    memset(q, 0, sizeof *q);
    free(q);
    ue_kb_open = 0;
    return NULL;
}
static void ue_kb_show(const jvalue *a, int dialog) {
    if (__atomic_exchange_n(&ue_kb_open, 1, __ATOMIC_ACQ_REL)) return; // (one at a time)
    ue_kb_ask *q = calloc(1, sizeof *q);
    if (!q) {
        ue_kb_open = 0;
        return;
    }
    q->dialog = dialog;
    const char *label = cstr(a[1].l), *contents = cstr(a[2].l);
    snprintf(q->label, sizeof q->label, "%s", label ? label : "");
    snprintf(q->text, sizeof q->text, "%s", contents ? contents : "");
    if (!dialog) {
        void (*visible)(void *, jobject, int) = (void (*)(void *, jobject, int))jni_find_native("nativeVirtualKeyboardVisible");
        if (visible) visible(arm_jni_env(), find_class("com/epicgames/unreal/GameActivity"), 1);
    }
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1 << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, ue_kb_thread, q) != 0) {
        free(q);
        ue_kb_open = 0;
    }
    pthread_attr_destroy(&at);
}
static jvalue ue_kb_show_inline(jobject self, const jvalue *a) {
    (void)self;
    ue_kb_show(a, 0);
    jvalue r = { 0 };
    return r;
}
static jvalue ue_kb_show_dialog(jobject self, const jvalue *a) {
    (void)self;
    ue_kb_show(a, 1);
    jvalue r = { 0 };
    return r;
}

// Unreal's display refresh rates (GameActivity.AndroidThunkJava_GetSupportedNativeDisplayRefreshRates,
// ...GetNativeDisplayRefreshRate, ...SetNativeDisplayRefreshRate): its frame pacer (FAndroidOpenGLFramePacer)
// picks the frame rates it can pace from these. Unanswered, the list was empty and every frame-rate
// setting came out as 30 Hz pacing (Fortnite's 60 fps mode at 30, its RHI thread asleep a third of the
// time, 2026-11-29). The screen runs at 60 Hz (gles_bridge.c asks for it at eglInitialize).
static jvalue ue_refresh_rates(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jintArray arr = jni->NewIntArray(&jni, 1);
    jint rates[1] = { 60 };
    jni->SetIntArrayRegion(&jni, arr, 0, 1, rates);
    return L((jobject)arr);
}
static jvalue ue_refresh_rate(jobject self, const jvalue *a) { (void)self; (void)a; return I(60); }
static jvalue ue_set_refresh_rate(jobject self, const jvalue *a) {
    (void)self;
    static int told;
    if (told++ < 4) droid_log("java: the game asks for a %d Hz screen (it runs at 60)", a[0].i);
    jvalue r = { 0 };
    r.z = a[0].i == 60;
    return r;
}

// Unreal's runtime permissions (its AndroidPermission plugin: PermissionHelper.checkPermission):
// granted - the console asks for none, every one is had. Answered "no" (a stub's 0), Fortnite
// waited on its "Downloading" screen for a permission never asked (2026-11-29).
static jvalue ue_check_permission(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static int told;
    if (!told++) droid_log("java: PermissionHelper.checkPermission: granted (all of them are, here)");
    jvalue r = { 0 };
    r.z = 1;
    return r;
}

// Unreal's GameActivity.AndroidThunkJava_SetDesiredViewSize(width, height): Android's
// SurfaceHolder.setFixedSize - the game's frame that size, the screen showing it scaled (gles_bridge.c)
static jvalue ue_set_desired_view_size(jobject self, const jvalue *a) {
    (void)self;
    void droid_view_size(int w, int h); // gles_bridge.c
    droid_view_size(a[0].i, a[1].i);
    jvalue r = { 0 };
    return r;
}

// Unreal's GameActivity.AndroidThunkJava_ForceQuit: Java's System.exit - the game quits itself
// (FAndroidMisc::RequestExit(true): after a fatal error of its own). Answered as a stub it went on,
// and its game thread logged "RequestExit(1, FDebug::ProcessFatalError)" 130 000 times instead
// (Fortnite, 2026-11-28). Where the quit came from goes to the log first, then the title ends.
static jvalue ue_force_quit(jobject self, const jvalue *a) {
    (void)self; (void)a;
    extern void arm_guest_fp_chain(const char *why); // arm_cpu.cpp
    droid_log("java: the game quits itself (GameActivity.ForceQuit, Java's System.exit)");
    arm_guest_fp_chain("ForceQuit");
    java_engine_error_text();
    const char *tname;
    uint64_t tlr, a0, a1, a2, ret;
    for (int i = 0; arm_trace_get(i, &tname, &tlr, &a0, &a1, &a2, &ret); i++) {
        const char *mod = NULL;
        so_module *m = arm_module_at(tlr, &mod, NULL);
        droid_log("java:   before it: %s(%#llx, %#llx, %#llx) -> %#llx from %s+%#llx", tname, (unsigned long long)a0,
                  (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)ret, mod ? mod : "?",
                  (unsigned long long)(m ? tlr - (uint64_t)(uintptr_t)m->base : tlr));
    }
    void droid_log_flush(void); // app_main.c: the log is written behind; flushed first, or this never reaches it
    droid_log_flush();
    void droid_log_flush(void); // app_main.c (the log is written behind: what was just said, written now)
    droid_log_flush();
    fflush(NULL);
    void droid_run_marker_clear(void); // app_main.c (it ended by itself)
    droid_run_marker_clear();
    _exit(0);
    return V();
}

// ConnectivityManager: the console's network as Wi-Fi, connected (none with the game's offline
// setting). Unanswered, NetworkInfo.isConnected was 0: Genshin Impact's "CheckCanReachNetwork
// Failed", error 9905 "no network" before its resource download
// (miHoYo's games only. Every other game keeps what the stubs gave it before - an empty object,
// "not connected" - and works so: Vector waited at "connecting" once these answered for all)
#define NET_OLD (!(droid_quirks & QUIRK_MIHOYO))
static jvalue net_active_info(jobject self, const jvalue *a) {
    (void)self; (void)a;
    if (NET_OLD) return L(new_obj("android/net/NetworkInfo"));
    return L(settings.offline ? NULL : new_obj("android/net/NetworkInfo"));
}
static jvalue net_active_network(jobject self, const jvalue *a) {
    (void)self; (void)a;
    if (NET_OLD) return L(new_obj("android/net/Network"));
    return L(settings.offline ? NULL : new_obj("android/net/Network"));
}
static jvalue net_capabilities(jobject self, const jvalue *a) {
    (void)self; (void)a;
    if (NET_OLD) return L(new_obj("android/net/NetworkCapabilities"));
    return L(settings.offline ? NULL : new_obj("android/net/NetworkCapabilities"));
}
static jvalue net_connected(jobject self, const jvalue *a) { (void)self; (void)a; return Z(NET_OLD ? 0 : !settings.offline); }
static jvalue net_type_wifi(jobject self, const jvalue *a) { (void)self; (void)a; return I(NET_OLD ? 0 : 1); } // TYPE_WIFI
static jvalue net_type_name(jobject self, const jvalue *a) { (void)self; (void)a; return L(NET_OLD ? NULL : jstr("WIFI")); }

// ---- System.load / loadLibrary: the library loaded, its JNI_OnLoad run (once) -----------
// Plugins keep the JavaVM they get there (Firebase: without it, a NULL VM call).
int java_jni_onload(void *so_module_ptr) {
    so_module *m = so_module_ptr;
    static so_module *done[64];
    static int n_done;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!m) return -1;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n_done; i++)
        if (done[i] == m) {
            pthread_mutex_unlock(&lock);
            return 0;
        }
    if (n_done < 64) done[n_done++] = m;
    pthread_mutex_unlock(&lock);
    void *onload = so_sym(m, "JNI_OnLoad");
    if (!onload) return 0;
    typedef jint (*onload_fn)(void *, void *);
    jint version = ((onload_fn)arm_callback((uint64_t)(uintptr_t)onload))(arm_java_vm(), NULL);
    droid_log("java: JNI_OnLoad of a library = %#x", version);
    return 0;
}

static void load_library(const char *base) {
    so_module *m = arm_module_load(base);
    droid_log("java: System.load %s -> %s", base, m ? "loaded" : "not in the APK");
    java_jni_onload(m);
}

static jvalue sys_load(jobject self, const jvalue *a) { // (path)
    (void)self;
    const char *path = cstr(a[0].l);
    if (path) {
        const char *base = strrchr(path, '/');
        load_library(base ? base + 1 : path);
    }
    return V();
}

static jvalue sys_load_library(jobject self, const jvalue *a) { // (name): lib<name>.so
    (void)self;
    const char *name = cstr(a[0].l);
    if (name) {
        char base[160];
        snprintf(base, sizeof(base), "lib%s.so", name);
        load_library(base);
    }
    return V();
}

// ---- Unity's ReflectionHelper (unity-classes.jar, Java code we don't have) ----------------
// C#'s AndroidJavaObject / AndroidJavaClass find every method and field through it:
// getMethodID(class, name, signature, static) -> a Method, then FromReflectedMethod -> its ID.
// Ours: the same lookup as GetMethodID, its ID kept in the Method (or Field) object.
// Not found: null (Unity's would throw NoSuchMethodError; C# then gets a zero ID).
jmethodID droid_jni_method_id(jclass c, const char *name, const char *sig, int is_static); // arm_imports.c
jfieldID droid_jni_field_id(jclass c, const char *name, const char *sig, int is_static);
#define REFLECTED_ID ((void *)2) // jobj.asset: a looked-up Method / Field, its ID in mark

static jobject reflected(const char *kind, jobject owner, const char *name, const char *sig, void *id) {
    jobj *m = new_obj(kind);
    m->buf = strdup(name);
    m->ref = owner; // getDeclaringClass
    m->asset = REFLECTED_ID;
    m->mark = (int64_t)(intptr_t)id;
    m->field[0].l = (jobject)strdup(sig); // getFieldSignature
    return (jobject)m;
}

static int reflect_logged;

static jvalue rh_method(jobject self, const jvalue *a) { // (Class, name, signature, isStatic)
    (void)self;
    const char *name = cstr(a[1].l), *sig = cstr(a[2].l);
    if (!a[0].l || !name || !sig) return L(NULL);
    jmethodID id = droid_jni_method_id((jclass)a[0].l, name, sig, a[3].z);
    if (reflect_logged++ < 80)
        droid_log("java: reflect %s%s.%s%s -> %s", a[3].z ? "static " : "",
                  placeholder(a[0].l) || java_is_string(a[0].l) ? "?" : (const char *)a[0].l, name, sig,
                  id ? "found" : "none");
    return L(id ? reflected("java/lang/reflect/Method", a[0].l, name, sig, id) : NULL);
}

static jvalue rh_constructor(jobject self, const jvalue *a) { // (Class, signature)
    (void)self;
    const char *sig = cstr(a[1].l);
    if (!a[0].l || !sig) return L(NULL);
    jmethodID id = droid_jni_method_id((jclass)a[0].l, "<init>", sig, 0);
    if (reflect_logged++ < 80) droid_log("java: reflect new %s -> %s", sig, id ? "found" : "none");
    return L(id ? reflected("java/lang/reflect/Constructor", a[0].l, "<init>", sig, id) : NULL);
}

static jvalue rh_field(jobject self, const jvalue *a) { // (Class, name, signature, isStatic)
    (void)self;
    const char *name = cstr(a[1].l), *sig = cstr(a[2].l);
    if (!a[0].l || !name || !sig) return L(NULL);
    jfieldID id = droid_jni_field_id((jclass)a[0].l, name, sig, a[3].z);
    if (reflect_logged++ < 80)
        droid_log("java: reflect field %s %s -> %s", name, sig, id ? "found" : "none");
    return L(id ? reflected("java/lang/reflect/Field", a[0].l, name, sig, id) : NULL);
}

static jvalue rh_field_signature(jobject self, const jvalue *a) { // (Field)
    (void)self;
    jobj *f = as_obj(a[0].l);
    return L(jstr(f && f->asset == REFLECTED_ID && f->field[0].l ? (const char *)f->field[0].l : ""));
}

static jvalue declaring_class(jobject self, const jvalue *a) {
    (void)a;
    jobj *m = as_obj(self);
    return L(m ? m->ref : NULL);
}

jfieldID java_from_reflected_field(jobject field) {
    jobj *f = as_obj(field);
    return f && f->asset == REFLECTED_ID ? (jfieldID)(intptr_t)f->mark : NULL;
}

// FromReflectedMethod: our Method (name, interface in ref) -> that interface method's ID
jmethodID java_from_reflected(jobject method) {
    jobj *m = as_obj(method);
    if (m && m->asset == REFLECTED_ID) return (jmethodID)(intptr_t)m->mark; // ReflectionHelper's
    if (!m || !m->buf) return NULL;
    const char *iface = !placeholder(m->ref) && !java_is_string(m->ref) ? (const char *)m->ref : NULL;
    jmethodID any = NULL;
    pthread_mutex_lock(&dyn_lock);
    for (int i = 0; i < dyn_count; i++) {
        if (strcmp(dyn[i].name, m->buf) != 0) continue;
        if (iface && strcmp(dyn[i].cls, iface) == 0) {
            any = (jmethodID)&dyn[i];
            break;
        }
        if (!any && !iface) any = (jmethodID)&dyn[i];
    }
    // Not asked for yet (Unity asks FromReflectedMethod first, GetMethodID after):
    // made now, its signature filled in by that GetMethodID.
    if (!any && iface && dyn_count < MAX_DYN) {
        dyn_method *d = &dyn[dyn_count++];
        snprintf(d->cls, sizeof(d->cls), "%s", iface);
        snprintf(d->name, sizeof(d->name), "%s", m->buf);
        d->sig[0] = 0;
        any = (jmethodID)d;
    }
    pthread_mutex_unlock(&dyn_lock);
    return any;
}

static jobject box(char kind, jvalue v) {
    char t[48];
    const char *cls;
    switch (kind) {
    case 'Z': cls = "java/lang/Boolean"; snprintf(t, sizeof(t), "%d", v.z ? 1 : 0); break;
    case 'J': cls = "java/lang/Long"; snprintf(t, sizeof(t), "%lld", (long long)v.j); break;
    case 'F': cls = "java/lang/Float"; snprintf(t, sizeof(t), "%.9g", (double)v.f); break;
    case 'D': cls = "java/lang/Double"; snprintf(t, sizeof(t), "%.17g", v.d); break;
    case 'B': cls = "java/lang/Byte"; snprintf(t, sizeof(t), "%d", (int)v.b); break;
    case 'S': cls = "java/lang/Short"; snprintf(t, sizeof(t), "%d", (int)v.s); break;
    case 'C': cls = "java/lang/Character"; snprintf(t, sizeof(t), "%d", (int)v.c); break;
    default: cls = "java/lang/Integer"; snprintf(t, sizeof(t), "%d", v.i); break;
    }
    jobj *b = new_obj(cls);
    b->buf = strdup(t);
    return (jobject)b;
}

// ---- JavaMap (the debug tool): every Java call we only stub, counted, as a worklist ----
// tools.txt "JavaMap": javamap.txt in the game's folder, every 15 s while new calls come:
// each method we don't really answer (class, name, signature), how often the game called it
// and what it got (0 / null, an empty object, itself) - what the plugin library needs next.
#define JMAP_MAX 1024
static struct { const void *m; const char *cls, *name, *sig, *answer; unsigned long n; } jmap[JMAP_MAX];
static int jmap_count, jmap_dirty;
static pthread_mutex_t jmap_lock = PTHREAD_MUTEX_INITIALIZER;
static int jmap_cmp(const void *a, const void *b) {
    unsigned long x = ((const typeof(jmap[0]) *)a)->n, y = ((const typeof(jmap[0]) *)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void javamap_note(const void *m, const char *cls, const char *name, const char *sig, const char *answer) {
    static int on = -1;
    if (on < 0) on = droid_tool("JavaMap");
    if (!on) return;
    pthread_mutex_lock(&jmap_lock);
    int i = 0;
    while (i < jmap_count && jmap[i].m != m) i++;
    if (i == jmap_count && jmap_count < JMAP_MAX) {
        jmap[i].m = m, jmap[i].cls = cls ? cls : "?", jmap[i].name = name, jmap[i].sig = sig;
        jmap[i].answer = answer, jmap[i].n = 0;
        jmap_count++;
        jmap_dirty = 1;
    }
    if (i < jmap_count) jmap[i].n++;
    static int64_t last;
    int64_t t = now_ns();
    if (jmap_dirty && t - last > 15000000000LL) { // the file again (new calls since)
        last = t;
        jmap_dirty = 0;
        static typeof(jmap[0]) copy[JMAP_MAX];
        memcpy(copy, jmap, sizeof(jmap[0]) * (size_t)jmap_count);
        int n = jmap_count;
        qsort(copy, (size_t)n, sizeof(copy[0]), jmap_cmp);
        char path[300];
        FILE *f = fopen(game_path(path, sizeof(path), "javamap.txt"), "w");
        if (f) {
            fprintf(f, "# JavaMap: Java calls this game made that we only stub (most called first)\n"
                       "# calls  answer        class.method signature\n");
            for (int k = 0; k < n; k++)
                fprintf(f, "%7lu  %-12s  %s.%s%s\n", copy[k].n, copy[k].answer, copy[k].cls, copy[k].name, copy[k].sig);
            fclose(f);
            droid_log("JavaMap: %d stubbed Java methods so far (javamap.txt)", n);
        }
    }
    pthread_mutex_unlock(&jmap_lock);
}

static jvalue dyn_call(const dyn_method *m, jobject self, const jvalue *args) {
    jobj *so = as_obj(self);
    if (m->stub && (!strcmp(m->name, "setText") || !strcmp(m->name, "setCaption") ||
                    !strcmp(m->name, "addButton"))) {
        const char *t = cstr(args[0].l);
        droid_log("java: dialog %s = \"%s\"", m->name, t ? t : "(null)");
    }
    // a method the game registered as native itself (RegisterNatives), called through JNI: on
    // Android that runs the native code. Mortar starts its threads so (AndroidThread calls
    // NativeGameLib.native_threadEntry(J) on the new thread: stubbed, the thread never ran and
    // Fruit Ninja 2.8.9's first frame waited on its semaphore for ever). Names "native..." with
    // the registered signature, integer / object arguments only (no float registers here).
    if (m->stub && m->name && !strncmp(m->name, "native", 6) && m->sig) {
        const char *jni_native_signature(const char *name);
        void *fn = jni_find_native(m->name);
        if (fn && !strcmp(jni_native_signature(m->name), m->sig)) {
            uint64_t x[6] = { 0 };
            int argc = 0, ok = 1;
            for (const char *p = m->sig + 1; *p && *p != ')' && ok; p++) {
                char c = *p;
                if (c == '[') {
                    while (*p == '[') p++;
                    c = '[';
                    if (*p == 'L') p = strchr(p, ';');
                } else if (c == 'L') p = strchr(p, ';');
                if (!p || c == 'F' || c == 'D' || argc >= 6) { ok = 0; break; }
                x[argc] = c == 'J' ? (uint64_t)args[argc].j : c == 'L' || c == '[' ? (uint64_t)(uintptr_t)args[argc].l
                        : c == 'Z' ? args[argc].z : c == 'B' ? (uint64_t)(int64_t)args[argc].b
                        : c == 'C' ? args[argc].c : c == 'S' ? (uint64_t)(int64_t)args[argc].s : (uint64_t)(int64_t)args[argc].i;
                argc++;
            }
            if (ok) {
                static int told;
                if (told++ < 20) droid_log("java: %s%s: the game's own native, run", m->name, m->sig);
                typedef uint64_t (*nat6)(void *, void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
                uint64_t r = ((nat6)fn)(arm_jni_env(), self ? self : (jobject)m->cls, x[0], x[1], x[2], x[3], x[4], x[5]);
                jvalue z;
                z.j = (jlong)r;
                return z;
            }
        }
    }
    // a game's own Java log helper (Temple Run 2's ImangiAndroidLog.Log(String), and the like):
    // its text in our log - the game's own story of where it stops (it was swallowed)
    if (m->stub && m->sig && !strncmp(m->sig, "(Ljava/lang/String;", 19) && strstr(m->sig, ")V") &&
        (!strcasecmp(m->name, "log") || !strcmp(m->name, "d") || !strcmp(m->name, "i") || !strcmp(m->name, "w") ||
         !strcmp(m->name, "e") || !strcasecmp(m->name, "debug") || !strcasecmp(m->name, "info") ||
         !strcasecmp(m->name, "warn") || !strcasecmp(m->name, "error") || !strcasecmp(m->name, "logDebug") ||
         !strcasecmp(m->name, "logError"))) {
        int two = !strncmp(m->sig, "(Ljava/lang/String;Ljava/lang/String;", 37); // (tag, text)
        const char *t = cstr(args[two].l);
        droid_log("[game] %s%s%s", two ? cstr(args[0].l) : "", two ? ": " : "", t ? t : "(null)");
        jvalue z;
        z.j = 0;
        return z;
    }
    if (m->stub && !(so && strcmp(so->cls, "java/lang/reflect/Proxy") == 0)) {
        static const dyn_method *told[256];
        static int n_told;
        int seen = 0;
        for (int i = 0; i < n_told && !seen; i++) seen = told[i] == m;
        jvalue z;
        z.j = 0;
        // a constructor, or an object answer (getInstance...): an object of that class, one
        // per method (null would be a NullReferenceException in the C# that asked); strings,
        // arrays and plain Object: null
        const char *ret = strchr(m->sig, ')');
        // Builders (Google Play Billing's BillingClient.newBuilder(...).setListener(...).build(),
        // and the like): newBuilder / builder() make an object of <class>$Builder; on one, every
        // call answers the builder itself, and build() an object of <class>. Before, newBuilder
        // gave a plain Object, setListener on it null, and Shadow Fight 3 stopped on the
        // NullReferenceException ("unrecoverable error, restart game")
        size_t bl = so ? strlen(so->cls) : 0;
        int on_builder = so && bl > 8 && !strcmp(so->cls + bl - 8, "$Builder");
        if (on_builder && ret && ret[1] == 'L') {
            if (!strncmp(m->name, "build", 5)) {
                char made[128];
                snprintf(made, sizeof(made), "%.*s", (int)(bl - 8), so->cls);
                z.l = (jobject)new_obj(strdup(made));
            } else {
                z.l = self;
            }
            javamap_note(m, m->cls, m->name, m->sig, "builder");
            return z;
        }
        if ((!strcmp(m->name, "newBuilder") || !strcmp(m->name, "builder")) && ret && ret[1] == 'L' && m->cls) {
            char made[128];
            snprintf(made, sizeof(made), "%s$Builder", m->cls);
            z.l = (jobject)new_obj(strdup(made));
            if (!seen && n_told < 256) {
                told[n_told++] = m;
                droid_log("java: stub %s.%s called: answers a %s", m->cls, m->name, made);
            }
            javamap_note(m, m->cls, m->name, m->sig, "a builder");
            return z;
        }
        char rcls[128] = { 0 };
        if (strcmp(m->name, "<init>") == 0) snprintf(rcls, sizeof(rcls), "%s", m->cls);
        else if (ret && ret[1] == 'L') {
            const char *e = strchr(ret + 2, ';');
            if (e && e - (ret + 2) < (long)sizeof(rcls)) memcpy(rcls, ret + 2, (size_t)(e - (ret + 2)));
            for (char *c = rcls; *c; c++) if (*c == '.') *c = '/';
            // strings: null (no text to make up). A plain Object answer (C#'s AndroidJavaObject
            // asks so for everything): null ("none", as getLastNotificationIntent is on a normal
            // start), except from what makes or hands out a helper (getInstance, get...Impl,
            // ...Manager, create..., new...): an empty object the C# can call on
            if (!strcmp(rcls, "java/lang/String") || !strcmp(rcls, "java/lang/CharSequence")) rcls[0] = 0;
            if (!strcmp(rcls, "java/lang/Object")) {
                const char *n = m->name;
                size_t nl = strlen(n);
                int maker = !strcmp(n, "getInstance") || !strcmp(n, "getDefault") || !strncasecmp(n, "create", 6) ||
                            !strncmp(n, "new", 3) || strstr(n, "Manager") || (nl > 4 && !strcmp(n + nl - 4, "Impl")) ||
                            !strcmp(n, "GetInstance") || (nl > 8 && !strcmp(n + nl - 8, "Instance"));
                if (!maker) rcls[0] = 0;
            }
            // a lookup ("get X from Y", "the last one", find...): none, as on a normal start
            // (getNotificationFromIntent: an object there meant "opened by a notification")
            const char *n = m->name;
            if (strstr(n, "From") || !strncmp(n, "getLast", 7) || !strncmp(n, "find", 4) || !strncmp(n, "lookup", 6) ||
                !strncmp(n, "peek", 4) || !strncmp(n, "poll", 4))
                rcls[0] = 0;
        }
        // a builder (setTitle(...) answering the same Builder): the object itself, so a chain of
        // calls goes on (notifications, ad requests, analytics events, URIs...)
        if (rcls[0] && so && strcmp(m->name, "<init>") != 0 && m->cls && !strcmp(rcls, m->cls)) {
            if (!seen && n_told < 256) {
                told[n_told++] = m;
                droid_log("java: stub %s.%s%s called: answers itself (a builder)", m->cls, m->name, m->sig);
            }
            z.l = self;
            javamap_note(m, m->cls, m->name, m->sig, "itself");
            return z;
        }
        if (rcls[0] && strcmp(rcls, "?") != 0) {
            static struct { const dyn_method *m; jobject o; } made[512];
            static int n_made;
            static pthread_mutex_t made_lock = PTHREAD_MUTEX_INITIALIZER;
            pthread_mutex_lock(&made_lock);
            for (int i = 0; i < n_made && !z.l; i++)
                if (made[i].m == m && strcmp(m->name, "<init>") != 0) z.l = made[i].o;
            if (!z.l) {
                z.l = (jobject)new_obj(strdup(rcls));
                if (n_made < 512) { made[n_made].m = m; made[n_made].o = z.l; n_made++; }
            }
            pthread_mutex_unlock(&made_lock);
        }
        if (!seen && n_told < 256) {
            told[n_told++] = m;
            droid_log("java: stub %s.%s%s called: answers %s", m->cls, m->name, m->sig,
                      z.l ? "an empty object" : "0 / null");
        }
        javamap_note(m, m->cls, m->name, m->sig, z.l ? "empty object" : "0 / null");
        return z;
    }
    static int logged;
    if (logged < 60) {
        logged++;
        droid_log("java: interface call %s.%s%s on %s", m->cls, m->name, m->sig,
                  as_obj(self) ? as_obj(self)->cls : "a FalsoJNI object");
    }
    char k[16];
    int n = java_arg_kinds(m->sig, k, 16);
    jobject objs[16];
    for (int i = 0; i < n; i++) objs[i] = k[i] == 'L' ? args[i].l : box(k[i], args[i]);
    jobject r = proxy_call(self, m->name, n, objs);
    const char *ret = strchr(m->sig, ')');
    char rk = ret ? ret[1] : 'V';
    jvalue v;
    v.j = 0;
    if (rk == 'L' || rk == '[') v.l = r;
    else if (rk != 'V' && r) {
        jobj *b = as_obj(r);
        const char *t = b && b->buf ? b->buf : "0";
        if (rk == 'J') v.j = strtoll(t, NULL, 10);
        else if (rk == 'F') v.f = strtof(t, NULL);
        else if (rk == 'D') v.d = strtod(t, NULL);
        else if (rk == 'Z') v.z = t[0] == '1';
        else v.i = atoi(t);
    }
    return v;
}

// new Boolean(z) / Integer(i) / Long(j) / Float(f) / Double(d), and valueOf()
static jvalue box_z(jobject self, const jvalue *a) { (void)self; return L(box('Z', a[0])); }
static jvalue box_i(jobject self, const jvalue *a) { (void)self; return L(box('I', a[0])); }
static jvalue box_j(jobject self, const jvalue *a) { (void)self; return L(box('J', a[0])); }
static jvalue box_f(jobject self, const jvalue *a) { (void)self; return L(box('F', a[0])); }
static jvalue box_d(jobject self, const jvalue *a) { (void)self; return L(box('D', a[0])); }

static jvalue method_get_name(jobject self, const jvalue *a) {
    (void)a;
    jobj *m = as_obj(self);
    return L(jstr(m && m->buf ? m->buf : ""));
}

// Which of a JNIBridge proxy's interfaces declares this method: one Unity asked GetMethodID
// for, else a known Android one, else the first.
static jobject bridge_iface(jobj *p, const char *method) {
    jobject *ifs = (jobject *)p->buf;
    int n = (int)p->len;
    if (n <= 1 || !ifs) return p->ref;
    static const struct { const char *method, *iface; } known[] = {
        {"doFrame", "android/view/Choreographer$FrameCallback"},
        {"handleMessage", "android/os/Handler$Callback"},
        {"run", "java/lang/Runnable"},
    };
    pthread_mutex_lock(&dyn_lock);
    jobject hit = NULL;
    for (int i = 0; i < n && !hit; i++) {
        if (placeholder(ifs[i]) || java_is_string(ifs[i])) continue;
        for (int k = 0; k < dyn_count && !hit; k++)
            if (dyn[k].sig[0] && strcmp(dyn[k].name, method) == 0 && strcmp(dyn[k].cls, (const char *)ifs[i]) == 0)
                hit = ifs[i];
    }
    pthread_mutex_unlock(&dyn_lock);
    for (size_t k = 0; !hit && k < sizeof(known) / sizeof(known[0]); k++)
        if (strcmp(known[k].method, method) == 0)
            for (int i = 0; i < n && !hit; i++)
                if (!placeholder(ifs[i]) && !java_is_string(ifs[i]) && strcmp((const char *)ifs[i], known[k].iface) == 0)
                    hit = ifs[i];
    return hit ? hit : p->ref;
}

static jobject proxy_call(jobject proxy, const char *method, int argc, const jobject *args) {
    typedef jobject (*invoke_fn)(void *env, jclass cls, jlong ptr, jobject name, jobject args);
    typedef jobject (*bridge_fn)(void *env, jclass cls, jlong ptr, jobject iface, jobject method, jobject args);
    static invoke_fn invoke;
    static bridge_fn bridge;
    jobj *p = as_obj(proxy);
    if (!p || strcmp(p->cls, "java/lang/reflect/Proxy") != 0) {
        droid_log("java: %s() on a %s: no Java code to run it", method, p ? p->cls : "FalsoJNI object");
        return NULL;
    }
    jobjectArray arr = jni->NewObjectArray(&jni, argc, NULL, NULL);
    for (int i = 0; i < argc; i++) jni->SetObjectArrayElement(&jni, arr, i, args[i]);
    static int logged;
    if (logged < 60) {
        logged++;
        droid_log("java: proxy %s %s() (%d args)", p->asset == (void *)1 ? "JNIBridge" : "ReflectionHelper",
                  method, argc);
    }
    if (p->asset == (void *)1) {
        if (!bridge) bridge = (bridge_fn)jni_find_native("invoke");
        if (!bridge) return NULL;
        jobject cls = bridge_iface(p, method); // the interface declaring it (getDeclaringClass)
        const char *iface = cls && !placeholder(cls) && !java_is_string(cls) ? (const char *)cls : NULL;
        dyn_method *d = dyn_find(iface, method);
        jobject m = d ? dyn_reflected(d) : NULL;
        return bridge(arm_jni_env(), find_class("bitter/jnibridge/JNIBridge"), (jlong)p->mark, cls, m, arr);
    }
    if (!invoke) invoke = (invoke_fn)jni_find_native("nativeProxyInvoke");
    if (!invoke) return NULL;
    return invoke(arm_jni_env(), find_class("com/unity3d/player/ReflectionHelper"), (jlong)p->mark, jstr(method), arr);
}

static jobject box_long_new(int64_t v) {
    char t[32];
    snprintf(t, sizeof(t), "%lld", (long long)v);
    jobj *b = new_obj("java/lang/Long");
    b->buf = strdup(t);
    return (jobject)b;
}

// ---- Looper / Handler / Message / HandlerThread: a thread with a message queue ----------

typedef struct qitem {
    int64_t due;
    jobject runnable, msg;
    jobject target, arg; // or a listener's method to call (Google Tasks' callbacks)
    const char *method;
    struct qitem *next;
} qitem;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    qitem *head;
    int started;
    char name[64];
} looper;

static looper *looper_new(const char *name) {
    looper *l = calloc(1, sizeof(*l));
    pthread_mutex_init(&l->lock, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&l->cond, &ca);
    snprintf(l->name, sizeof(l->name), "%s", name);
    return l;
}

static void looper_post(looper *l, jobject runnable, jobject msg, int64_t delay_ns) {
    if (!l) return;
    qitem *it = calloc(1, sizeof(*it));
    it->due = now_ns() + delay_ns;
    it->runnable = runnable;
    it->msg = msg;
    pthread_mutex_lock(&l->lock);
    qitem **at = &l->head;
    while (*at && (*at)->due <= it->due) at = &(*at)->next;
    it->next = *at;
    *at = it;
    pthread_cond_signal(&l->cond);
    pthread_mutex_unlock(&l->lock);
}

static void dispatch(qitem *it) {
    if (it->method) {
        proxy_call(it->target, it->method, it->arg ? 1 : 0, it->arg ? &it->arg : NULL);
        return;
    }
    if (it->runnable) {
        proxy_call(it->runnable, "run", 0, NULL);
        return;
    }
    jobj *m = as_obj(it->msg);
    jobj *h = m ? as_obj(m->ref) : NULL;
    if (h && h->ref) proxy_call(h->ref, "handleMessage", 1, &it->msg);
    else droid_log("java: a Message (what %d) for a Handler without a callback", m ? m->field[0].i : -1);
}

static looper *main_looper(void);
static void *looper_thread(void *arg) {
    looper *l = arg;
    droid_log("java: Looper thread '%s' running", l->name);
    static char roles[8][80];
    static int n_roles;
    if (n_roles < 8) {
        snprintf(roles[n_roles], sizeof(roles[0]), "Looper %s", l->name);
        arm_thread_role(roles[n_roles++]);
    }
    for (;;) {
        pthread_mutex_lock(&l->lock);
        // waits of at most 5 ms: the game's GC pause (a signal) is taken between them
        while (!l->head || l->head->due > now_ns()) {
            int64_t due = l->head ? l->head->due : now_ns() + 5000000;
            if (due > now_ns() + 5000000) due = now_ns() + 5000000;
            struct timespec ts = { (time_t)(due / 1000000000LL), (long)(due % 1000000000LL) };
            pthread_cond_timedwait(&l->cond, &l->lock, &ts);
            pthread_mutex_unlock(&l->lock);
            arm_sig_point();
            if (l == main_looper()) { // the native looper's sensor queues (Android's main thread serves them)
                void droid_sensors_serve(void);
                droid_sensors_serve();
            }
            pthread_mutex_lock(&l->lock);
        }
        qitem *it = l->head;
        l->head = it->next;
        pthread_mutex_unlock(&l->lock);
        dispatch(it);
        free(it);
    }
    return NULL;
}

static void looper_start(looper *l) {
    if (!l || l->started) return;
    l->started = 1;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 4 << 20);
    pthread_t t;
    pthread_create(&t, &a, looper_thread, l);
}

static looper *main_looper(void);
// a listener's method, called on the main thread after delay_ns (as Android calls them)
static void looper_post_call(looper *l, jobject target, const char *method, jobject arg, int64_t delay_ns) {
    if (!l || !target) return;
    qitem *it = calloc(1, sizeof(*it));
    it->due = now_ns() + delay_ns;
    it->target = target;
    it->method = method;
    it->arg = arg;
    pthread_mutex_lock(&l->lock);
    qitem **at = &l->head;
    while (*at && (*at)->due <= it->due) at = &(*at)->next;
    it->next = *at;
    *at = it;
    pthread_cond_signal(&l->cond);
    pthread_mutex_unlock(&l->lock);
}

static looper *main_looper(void) {
    static looper *m;
    if (!m) {
        m = looper_new("main");
        looper_start(m);
    }
    return m;
}

static jobject looper_obj(looper *l) {
    jobj *o = new_obj("android/os/Looper");
    o->asset = l;
    return (jobject)o;
}
static looper *looper_of(jobject o) {
    jobj *j = as_obj(o);
    if (!j) return main_looper();
    if (strcmp(j->cls, "android/os/Handler") == 0 || strcmp(j->cls, "android/os/Looper") == 0 ||
        strcmp(j->cls, "android/os/HandlerThread") == 0)
        return j->asset ? (looper *)j->asset : main_looper();
    return main_looper();
}

static jvalue get_main_looper(jobject self, const jvalue *a) { (void)self; (void)a; return L(looper_obj(main_looper())); }
static jvalue ht_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *t = new_obj("android/os/HandlerThread");
    t->asset = looper_new(a[0].l ? java_text(a[0].l) : "HandlerThread");
    return L(t);
}
static jvalue thread_start(jobject self, const jvalue *a) {
    (void)a;
    jobj *t = as_obj(self);
    if (t && strcmp(t->cls, "android/os/HandlerThread") == 0) looper_start(t->asset);
    else droid_log("java: Thread.start() on a %s: no Java code to run", t ? t->cls : "FalsoJNI object");
    return V();
}
static jvalue ht_get_looper(jobject self, const jvalue *a) { (void)a; return L(looper_obj(looper_of(self))); }

static jvalue handler_new(jobject self, const jvalue *a, int has_looper, int has_cb) {
    (void)self;
    jobj *h = new_obj("android/os/Handler");
    h->asset = has_looper ? looper_of(a[0].l) : main_looper();
    h->ref = has_cb ? a[1].l : NULL;
    return L(h);
}
static jvalue handler_new0(jobject self, const jvalue *a) { return handler_new(self, a, 0, 0); }
static jvalue handler_new1(jobject self, const jvalue *a) { return handler_new(self, a, 1, 0); }
static jvalue handler_new2(jobject self, const jvalue *a) { return handler_new(self, a, 1, 1); }

static jvalue handler_post(jobject self, const jvalue *a) { looper_post(looper_of(self), a[0].l, NULL, 0); return Z(JNI_TRUE); }
static jvalue handler_post_delayed(jobject self, const jvalue *a) {
    looper_post(looper_of(self), a[0].l, NULL, a[1].j * 1000000LL);
    return Z(JNI_TRUE);
}

static jobject message_new(jobject handler, jint what, jint arg1, jint arg2, jobject obj) {
    jobj *m = new_obj("android/os/Message");
    m->ref = handler;
    m->field[0].i = what;
    m->field[1].i = arg1;
    m->field[2].i = arg2;
    m->field[3].l = obj;
    return (jobject)m;
}
static jvalue obtain1(jobject self, const jvalue *a) { return L(message_new(self, a[0].i, 0, 0, NULL)); }
static jvalue obtain2(jobject self, const jvalue *a) { return L(message_new(self, a[0].i, 0, 0, a[1].l)); }
static jvalue obtain3(jobject self, const jvalue *a) { return L(message_new(self, a[0].i, a[1].i, a[2].i, NULL)); }
static jvalue obtain4(jobject self, const jvalue *a) { return L(message_new(self, a[0].i, a[1].i, a[2].i, a[3].l)); }
static jvalue send_to_target(jobject self, const jvalue *a) {
    (void)a;
    jobj *m = as_obj(self);
    if (m) looper_post(looper_of(m->ref), NULL, self, 0);
    return V();
}
static jvalue send_message(jobject self, const jvalue *a) {
    jobj *m = as_obj(a[0].l);
    if (m) {
        m->ref = self;
        looper_post(looper_of(self), NULL, a[0].l, 0);
    }
    return Z(JNI_TRUE);
}
static jvalue send_message_delayed(jobject self, const jvalue *a) {
    jobj *m = as_obj(a[0].l);
    if (m) {
        m->ref = self;
        looper_post(looper_of(self), NULL, a[0].l, a[1].j * 1000000LL);
    }
    return Z(JNI_TRUE);
}
static jvalue send_empty(jobject self, const jvalue *a) {
    looper_post(looper_of(self), NULL, message_new(self, a[0].i, 0, 0, NULL), 0);
    return Z(JNI_TRUE);
}
static jvalue send_empty_delayed(jobject self, const jvalue *a) {
    looper_post(looper_of(self), NULL, message_new(self, a[0].i, 0, 0, NULL), a[1].j * 1000000LL);
    return Z(JNI_TRUE);
}
static jvalue run_on_ui(jobject self, const jvalue *a) {
    (void)self;
    looper_post(main_looper(), a[0].l, NULL, 0);
    return V();
}

// android.view.Choreographer: postFrameCallback(cb) -> cb.doFrame(nanos) at the next tick
static jvalue nano_time(jobject self, const jvalue *a) { (void)self; (void)a; return J(now_ns()); }
// android.os.SystemClock: uptime and elapsed time in ms (Geometry Dash asks uptimeMillis per touch)
static jvalue uptime_ms(jobject self, const jvalue *a) { (void)self; (void)a; return J(now_ns() / 1000000); }

static jvalue choreo_get(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(new_obj("android/view/Choreographer"));
}
static jvalue choreo_post(jobject self, const jvalue *a) { (void)self; post_frame(a[0].l, 0); return V(); }
static jvalue choreo_post_delayed(jobject self, const jvalue *a) {
    (void)self;
    post_frame(a[0].l, a[1].j * 1000000LL);
    return V();
}

// new String(byte[], charset)
static jvalue string_from_bytes(jobject self, const jvalue *a) {
    (void)self;
    jsize n = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0;
    char *t = calloc((size_t)n + 1, 1);
    if (n) jni->GetByteArrayRegion(&jni, (jbyteArray)a[0].l, 0, n, (jbyte *)t);
    jobject s = jstr(t);
    free(t);
    return L(s);
}

// ---- the table -------------------------------------------------------------------------

#define IS "java/io/InputStream"
// ---- java.nio direct ByteBuffers: memory the native side reads and writes -----------
// (FalsoJNI has none.) The address is in asset, the capacity in len.

jobject java_new_direct_buffer(void *address, int64_t capacity) {
    jobj *b = new_obj("java/nio/DirectByteBuffer");
    b->asset = address;
    b->len = (size_t)capacity;
    return (jobject)b;
}
static int is_direct(jobj *b) { return b && strcmp(b->cls, "java/nio/DirectByteBuffer") == 0; }
void *java_direct_address(jobject o) { jobj *b = as_obj(o); return is_direct(b) ? b->asset : NULL; }
int64_t java_direct_capacity(jobject o) { jobj *b = as_obj(o); return is_direct(b) ? (int64_t)b->len : -1; }

// ---- org.fmod.FMODAudioDevice: FMOD's Java output (what fmod.jar does) ----------------
// A thread asks FMOD for blocks - fmodProcess(ByteBuffer), registered by libunity -
// and plays them: 16-bit stereo at FMOD's rate on a PS5 audio port of its own.

int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t handle, const void *buf);

#define FMOD_GRAIN 256 // frames per PS5 audio output
static volatile int fmod_running;
static pthread_t fmod_thread_id;

static void *fmod_thread(void *arg) {
    jobject self = (jobject)arg;
    typedef jint (*info_fn)(void *env, jobject self, jint what);
    typedef jint (*process_fn)(void *env, jobject self, jobject buffer);
    info_fn info = (info_fn)jni_find_native("fmodGetInfo");
    process_fn process = (process_fn)jni_find_native("fmodProcess");
    if (!info || !process) {
        droid_log("java: FMOD audio: natives fmodGetInfo/fmodProcess missing");
        return NULL;
    }
    int got[6];
    for (int i = 0; i < 6; i++) got[i] = info(arm_jni_env(), self, i);
    int rate = got[0] > 0 ? got[0] : 48000, block = got[1] > 0 && got[1] <= 8192 ? got[1] : 1024;
    droid_log("java: FMOD audio: info %d %d %d %d %d %d -> %d Hz, blocks of %d frames", got[0], got[1], got[2],
              got[3], got[4], got[5], rate, block);
    sceAudioOutInit();
    int port = sceAudioOutOpen(0xff, 0, 0, FMOD_GRAIN, 48000, 1); // 16-bit stereo, 48 kHz (the PS5's)
    droid_log("java: FMOD audio: PS5 audio port %#x", port);
    if (port < 0) return NULL;
    // The block FMOD fills: 16-bit stereo is block * 4 bytes; room for 8 channels of
    // floats besides, so a bigger write never runs past it. A marker shows what it wrote.
    size_t room = (size_t)block * 8 * 4 + 4096;
    unsigned char *raw = malloc(room);
    jobject buffer = java_new_direct_buffer(raw, (int64_t)block * 4);
    int is_float = -1; // found from the first blocks' size
    float *fifo = malloc(sizeof(float) * 2 * (8192 + 4));
    int have = 0, blocks = 0;
    double pos = 0, step = (double)rate / 48000; // FMOD's frames per PS5 frame
    int16_t out[FMOD_GRAIN * 2];
    while (fmod_running) {
        while (have < (int)(pos + step * FMOD_GRAIN) + 2) { // enough FMOD frames for a grain
            memset(raw, 0xA5, room);
            int r = process(arm_jni_env(), self, buffer);
            size_t wrote = room;
            while (wrote > 0 && raw[wrote - 1] == 0xA5) wrote--;
            if (blocks++ < 4)
                droid_log("java: FMOD audio: fmodProcess -> %d, %zu bytes written (block %d frames)", r, wrote, block);
            if (is_float < 0 && wrote > (size_t)block * 4 + 64) is_float = 1;
            else if (is_float < 0 && blocks >= 8) is_float = 0;
            if (have + block > 8192) have = 0; // never: the port drains it
            for (int i = 0; i < block * 2; i++)
                fifo[have * 2 + i] = is_float == 1 ? ((float *)raw)[i] : ((int16_t *)raw)[i] / 32768.0f;
            have += block;
        }
        for (int f = 0; f < FMOD_GRAIN; f++, pos += step) { // linear resampling to 48 kHz
            int i = (int)pos;
            float t = (float)(pos - i);
            for (int c = 0; c < 2; c++) {
                float v = fifo[i * 2 + c] * (1 - t) + fifo[(i + 1) * 2 + c] * t;
                v = v > 1 ? 1 : v < -1 ? -1 : v;
                out[f * 2 + c] = (int16_t)(v * 32767);
            }
        }
        int used = (int)pos;
        pos -= used;
        have -= used;
        memmove(fifo, fifo + used * 2, sizeof(float) * 2 * (size_t)have);
        droid_audio_mute_if_paused(out, FMOD_GRAIN); // (the Quick menu open: silent)
        droid_audio_output(port, out, FMOD_GRAIN); // blocks for one grain: the clock (the TV, or the controller too)
        arm_sig_point();              // the game's GC pause, between blocks
    }
    droid_log("java: FMOD audio stopped");
    return NULL;
}

// ---- com.halfbrick.mortar.MortarAudioMixerOut: Mortar's own mixer, written out -------------
// Mortar mixes its sound itself and hands Java blocks of 16-bit stereo (WriteData(short[])) for
// an AudioTrack, whose write blocks while it plays - the audio thread's clock. Stubbed, write
// returned at once: no sound, and the audio thread spun (160 000 JNI calls in 5 s, a core).
// Here: a PS5 audio port at 48 kHz (the rate GetNativeSampleRate tells it), the blocking output.
#define MORTAR_GRAIN 256
static struct { int port, rate, have; int16_t buf[MORTAR_GRAIN * 2]; double pos; int16_t last[2]; } mortar_out;
static jvalue mortar_rate(jobject self, const jvalue *a) { (void)self; (void)a; return I(48000); }
static jvalue mortar_create(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("com/halfbrick/mortar/MortarAudioMixerOut"));
}
static jvalue mortar_init(jobject self, const jvalue *a) {
    (void)self;
    mortar_out.rate = a[0].i > 0 ? a[0].i : 48000;
    if (mortar_out.port <= 0) {
        sceAudioOutInit();
        mortar_out.port = sceAudioOutOpen(0xff, 0, 0, MORTAR_GRAIN, 48000, 1); // 16-bit stereo
    }
    droid_log("java: Mortar audio: %d Hz in, PS5 audio port %#x", mortar_out.rate, mortar_out.port);
    return I(mortar_out.rate);
}
static jvalue mortar_write(jobject self, const jvalue *a) {
    (void)self;
    if (mortar_out.port <= 0 || !a[0].l) return V();
    jsize n = jni->GetArrayLength(&jni, a[0].l) / 2; // frames
    static int16_t *in;
    static jsize in_cap;
    if (n > in_cap) {
        in = realloc(in, (size_t)n * 4);
        in_cap = n;
    }
    jni->GetShortArrayRegion(&jni, a[0].l, 0, n * 2, in);
    const double step = (double)mortar_out.rate / 48000;
    for (double p = mortar_out.pos; p < n; p += step) { // (nearest frame: 48 kHz in is a copy)
        int i = (int)p;
        mortar_out.buf[mortar_out.have * 2] = in[i * 2];
        mortar_out.buf[mortar_out.have * 2 + 1] = in[i * 2 + 1];
        if (++mortar_out.have == MORTAR_GRAIN) {
            droid_audio_mute_if_paused(mortar_out.buf, MORTAR_GRAIN); // (the Quick menu open: silent)
            droid_audio_output(mortar_out.port, mortar_out.buf, MORTAR_GRAIN); // blocks for one grain: the clock
            mortar_out.have = 0;
        }
        mortar_out.pos = p + step - n; // carried into the next block
    }
    return V();
}

// Mortar's HttpClient (Java we don't have): the game sends a request, then reads the object's
// IsFinished every frame (Jetpack Joyride Classic's loading waited on it forever). Here a request
// is over at once, failed as on a phone with no network: IsFinished true, nothing else.
static jvalue mortar_http_new(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("com/halfbrick/mortar/HttpClient"));
}

static jvalue mortar_http_request(jobject self, const jvalue *a) { // (url, method, headers, body, timeout, id)
    jobj *j = as_obj(self);
    static int told;
    if (told++ < 8) droid_log("java: mortar HttpClient %s %s: no network (finished, failed)", cstr(a[1].l) ? cstr(a[1].l) : "?",
                              cstr(a[0].l) ? cstr(a[0].l) : "?");
    if (j) {
        j->field[1].j = a[4].j;                       // RequestPointer: the game's request, given back
        j->field[2].l = jni->NewByteArray(&jni, 0); // Result: no bytes
        j->field[0].z = JNI_TRUE;                     // IsFinished (last: the game reads the rest then)
    }
    return V();
}

static jvalue fmod_new(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: new org.fmod.FMODAudioDevice");
    return L((jobject)new_obj("org/fmod/FMODAudioDevice"));
}
static jvalue fmod_start(jobject self, const jvalue *a) {
    (void)a;
    if (!fmod_running) {
        fmod_running = 1;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 2 << 20);
        pthread_create(&fmod_thread_id, &at, fmod_thread, self);
        droid_log("java: FMOD audio started");
    }
    return V();
}
static jvalue fmod_stop(jobject self, const jvalue *a) { (void)self; (void)a; fmod_running = 0; return V(); }
static jvalue fmod_is_running(jobject self, const jvalue *a) { (void)self; (void)a; return Z(fmod_running); }
// the microphone: none (FMOD needs the methods to be there)
static jvalue fmod_no_record(jobject self, const jvalue *a) { (void)self; (void)a; return I(-1); }
static jvalue fmod_stop_record(jobject self, const jvalue *a) { (void)self; (void)a; return V(); }

// ---- input: android.view.MotionEvent / KeyEvent / InputDevice -----------------------
// Unity reads an event through these getters (nativeInjectEvent(event, display)).
// Two devices: 1 = the touchscreen (DualSense touchpad and the game's touch map),
// 2 = the DualSense as a gamepad.

#define ME "android/view/MotionEvent"
#define KE "android/view/KeyEvent"
#define ID "android/view/InputDevice"
#define MR "android/view/InputDevice$MotionRange"
#define MAX_POINTERS 8

typedef struct {
    int action, source, device, count, tool, buttons;
    int ids[MAX_POINTERS];
    float x[MAX_POINTERS], y[MAX_POINTERS];
    float axes[48];
    int64_t time, down_time; // ns
} motion_data;

typedef struct {
    int action, keycode, source, device, repeat, meta;
    int64_t time, down_time;
} key_data;

static motion_data *motion_of(jobject o) {
    jobj *j = as_obj(o);
    return j && strcmp(j->cls, ME) == 0 ? (motion_data *)j->buf : NULL;
}
static key_data *key_of(jobject o) {
    jobj *j = as_obj(o);
    return j && strcmp(j->cls, KE) == 0 ? (key_data *)j->buf : NULL;
}

jobject java_motion_event(int action, int source, int device, int count, const int *ids, const float *x,
                          const float *y, const float *axes, int64_t time_ns, int64_t down_ns) {
    jobj *o = new_obj(ME);
    motion_data *m = calloc(1, sizeof(*m));
    m->action = action;
    m->source = source;
    m->device = device;
    m->count = count > MAX_POINTERS ? MAX_POINTERS : count;
    m->tool = source == 0x1002 ? 1 : 0; // TOOL_TYPE_FINGER for the touchscreen
    for (int i = 0; i < m->count; i++) {
        m->ids[i] = ids ? ids[i] : i;
        m->x[i] = x ? x[i] : 0;
        m->y[i] = y ? y[i] : 0;
    }
    if (axes) memcpy(m->axes, axes, sizeof(m->axes));
    m->time = time_ns;
    m->down_time = down_ns;
    o->buf = (char *)m;
    return (jobject)o;
}

// An event we made, gone (its copy from obtain() too, when that one is passed here)
void java_free_event(jobject o) {
    jobj *j = as_obj(o);
    if (!j || (strcmp(j->cls, ME) != 0 && strcmp(j->cls, KE) != 0)) return;
    free(j->buf);
    j->buf = NULL;
    j->magic = 0; // a late use shows as "not our object", not as freed memory
    free(j);
}

jobject java_key_event(int action, int keycode, int source, int device, int repeat, int64_t time_ns,
                       int64_t down_ns) {
    jobj *o = new_obj(KE);
    key_data *k = calloc(1, sizeof(*k));
    k->action = action;
    k->keycode = keycode;
    k->source = source;
    k->device = device;
    k->repeat = repeat;
    k->time = time_ns;
    k->down_time = down_ns;
    o->buf = (char *)k;
    return (jobject)o;
}

static jvalue F(float f) { jvalue v; v.j = 0; v.f = f; return v; }

// cocos2d-x: the screen's refresh (RobTop's activity; unanswered 0, the director's frame time became
// 1/0 and Geometry Dash's smooth fix fed inf into its physics: a level froze a second in), and the
// frame time the engine asks for (cocos_host.c paces to it)
double cocos_anim_interval = 1.0 / 60;
static jvalue cc_refresh_rate(jobject self, const jvalue *a) { (void)self; (void)a; return F(60.0f); }
static jvalue cc_set_interval(jobject self, const jvalue *a) {
    (void)self;
    if (a[0].d > 0.001 && a[0].d < 1) cocos_anim_interval = a[0].d;
    droid_log("java: cocos2d-x frame time %.4f s asked", a[0].d);
    return V();
}
static int ptr_index(const motion_data *m, int i) { return i >= 0 && i < m->count ? i : 0; }

// pointer i's axis (AXIS_X 0, AXIS_Y 1, pressure 2, size 3, touch major 4); joystick axes
static float motion_axis(const motion_data *m, int axis, int i) {
    i = ptr_index(m, i);
    if (m->source == 0x1002) {
        switch (axis) {
        case 0: return m->x[i];
        case 1: return m->y[i];
        case 2: return 1.0f;
        case 3: return 0.05f;
        case 4: case 5: return 20.0f;
        default: return 0;
        }
    }
    return axis >= 0 && axis < 48 ? m->axes[axis] : 0;
}

static jvalue me_action(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return I(m ? m->action : 0); }
static jvalue me_action_masked(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return I(m ? m->action & 0xff : 0); }
static jvalue me_action_index(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return I(m ? (m->action >> 8) & 0xff : 0); }
static jvalue me_count(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return I(m ? m->count : 0); }
static jvalue me_pointer_id(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return I(m ? m->ids[ptr_index(m, a[0].i)] : 0); }
static jvalue me_find_pointer(jobject s, const jvalue *a) {
    motion_data *m = motion_of(s);
    for (int i = 0; m && i < m->count; i++)
        if (m->ids[i] == a[0].i) return I(i);
    return I(-1);
}
static jvalue me_x0(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return F(m ? motion_axis(m, 0, 0) : 0); }
static jvalue me_y0(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return F(m ? motion_axis(m, 1, 0) : 0); }
static jvalue me_x(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, 0, a[0].i) : 0); }
static jvalue me_y(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, 1, a[0].i) : 0); }
static jvalue me_axis0(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, a[0].i, 0) : 0); }
static jvalue me_axis(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, a[0].i, a[1].i) : 0); }
static jvalue me_pressure0(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return F(m ? motion_axis(m, 2, 0) : 0); }
static jvalue me_pressure(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, 2, a[0].i) : 0); }
static jvalue me_size(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, 3, a[0].i) : 0); }
static jvalue me_touch_major(jobject s, const jvalue *a) { motion_data *m = motion_of(s); return F(m ? motion_axis(m, 4, a[0].i) : 0); }
static jvalue me_orientation(jobject s, const jvalue *a) { (void)s; (void)a; return F(0); }
static jvalue me_tool(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return I(m ? m->tool : 0); }
static jvalue me_buttons(jobject s, const jvalue *a) { (void)a; motion_data *m = motion_of(s); return I(m ? m->buttons : 0); }
static jvalue me_obtain(jobject s, const jvalue *a) { // MotionEvent.obtain(other): a copy
    (void)s;
    motion_data *m = motion_of(a[0].l);
    if (!m) return L(NULL);
    jobject c = java_motion_event(m->action, m->source, m->device, m->count, m->ids, m->x, m->y, m->axes,
                                  m->time, m->down_time);
    return L(c);
}
static jvalue ie_zero(jobject s, const jvalue *a) { (void)s; (void)a; return I(0); }
static jvalue ie_void(jobject s, const jvalue *a) { (void)s; (void)a; return V(); }

// InputEvent's own: either kind
static jvalue ie_source(jobject s, const jvalue *a) {
    (void)a;
    motion_data *m = motion_of(s);
    key_data *k = key_of(s);
    return I(m ? m->source : k ? k->source : 0);
}
static jvalue ie_device_id(jobject s, const jvalue *a) {
    (void)a;
    motion_data *m = motion_of(s);
    key_data *k = key_of(s);
    return I(m ? m->device : k ? k->device : 0);
}
static jvalue ie_time(jobject s, const jvalue *a) { // ms, like Android
    (void)a;
    motion_data *m = motion_of(s);
    key_data *k = key_of(s);
    return J((m ? m->time : k ? k->time : 0) / 1000000);
}
static jvalue ie_time_nanos(jobject s, const jvalue *a) {
    (void)a;
    motion_data *m = motion_of(s);
    key_data *k = key_of(s);
    return J(m ? m->time : k ? k->time : 0);
}
static jvalue ie_down_time(jobject s, const jvalue *a) {
    (void)a;
    motion_data *m = motion_of(s);
    key_data *k = key_of(s);
    return J((m ? m->down_time : k ? k->down_time : 0) / 1000000);
}
static jvalue ie_from_source(jobject s, const jvalue *a) {
    int src = ie_source(s, a).i;
    return Z((src & a[0].i) == a[0].i);
}
static jobject input_device(int id);
static jvalue ie_device(jobject s, const jvalue *a) { return L(input_device(ie_device_id(s, a).i)); }

static jvalue ke_action(jobject s, const jvalue *a) { (void)a; key_data *k = key_of(s); return I(k ? k->action : 0); }
static jvalue ke_keycode(jobject s, const jvalue *a) { (void)a; key_data *k = key_of(s); return I(k ? k->keycode : 0); }
static jvalue ke_repeat(jobject s, const jvalue *a) { (void)a; key_data *k = key_of(s); return I(k ? k->repeat : 0); }
static jvalue ke_meta(jobject s, const jvalue *a) { (void)a; key_data *k = key_of(s); return I(k ? k->meta : 0); }
static jvalue ke_unicode(jobject s, const jvalue *a) {
    (void)a;
    key_data *k = key_of(s);
    if (!k) return I(0);
    if (k->keycode == 62) return I(' ');           // SPACE
    if (k->keycode == 66) return I('\n');          // ENTER
    return I(0);
}
static jvalue ke_char_map(jobject s, const jvalue *a) { (void)s; (void)a; return L((jobject)new_obj("android/view/KeyCharacterMap")); }

// InputDevice: 1 touchscreen, 2 DualSense
static jobject devices[3];
static jobject input_device(int id) {
    if (id < 1 || id > 2) return NULL;
    if (!devices[id]) {
        jobj *d = new_obj(ID);
        d->mark = id;
        devices[id] = (jobject)d;
    }
    return devices[id];
}
static int device_id(jobject s) { jobj *j = as_obj(s); return j ? (int)j->mark : 0; }
static jvalue id_ids(jobject s, const jvalue *a) {
    (void)s; (void)a;
    jintArray arr = jni->NewIntArray(&jni, 2);
    jint ids[2] = { 1, 2 };
    jni->SetIntArrayRegion(&jni, arr, 0, 2, ids);
    return L((jobject)arr);
}
static jvalue id_get(jobject s, const jvalue *a) { (void)s; return L(input_device(a[0].i)); }
static jvalue id_id(jobject s, const jvalue *a) { (void)a; return I(device_id(s)); }
static jvalue id_name(jobject s, const jvalue *a) {
    (void)a;
    return L(jstr(device_id(s) == 2 ? "DualSense Wireless Controller" : "pixel-touchscreen"));
}
static jvalue id_descriptor(jobject s, const jvalue *a) {
    (void)a;
    return L(jstr(device_id(s) == 2 ? "pixel-dualsense-0" : "pixel-touchscreen-0"));
}
static jvalue id_vendor(jobject s, const jvalue *a) { (void)a; return I(device_id(s) == 2 ? 0x054c : 0); }
static jvalue id_product(jobject s, const jvalue *a) { (void)a; return I(device_id(s) == 2 ? 0x0ce6 : 0); }
static jvalue id_sources(jobject s, const jvalue *a) {
    (void)a;
    return I(device_id(s) == 2 ? (0x401 | 0x1000010) : 0x1002); // GAMEPAD|JOYSTICK : TOUCHSCREEN
}
static jvalue id_supports(jobject s, const jvalue *a) { return Z((id_sources(s, a).i & a[0].i) == a[0].i); }
static jvalue id_keyboard(jobject s, const jvalue *a) { (void)a; return I(device_id(s) == 2 ? 1 : 0); } // NON_ALPHABETIC
static jvalue id_false(jobject s, const jvalue *a) { (void)s; (void)a; return Z(0); }
static jvalue id_true(jobject s, const jvalue *a) { (void)s; (void)a; return Z(1); }
static jvalue id_controller(jobject s, const jvalue *a) { (void)a; return I(device_id(s) == 2 ? 1 : 0); }
static jvalue id_range(jobject s, const jvalue *a) {
    int dev = device_id(s), axis = a[0].i;
    float lo, hi;
    if (dev == 1) {
        if (axis == 0) { lo = 0; hi = 1919; }
        else if (axis == 1) { lo = 0; hi = 1079; }
        else if (axis == 2 || axis == 3) { lo = 0; hi = 1; }
        else return L(NULL);
    } else {
        if (axis == 0 || axis == 1 || axis == 11 || axis == 14 || axis == 15 || axis == 16) { lo = -1; hi = 1; }
        else if (axis == 17 || axis == 18 || axis == 22 || axis == 23) { lo = 0; hi = 1; }
        else return L(NULL);
    }
    jobj *r = new_obj(MR);
    r->mark = axis;
    r->field[0].f = lo;
    r->field[1].f = hi;
    r->field[2].i = dev == 1 ? 0x1002 : 0x1000010;
    return L((jobject)r);
}
// getMotionRanges(): every axis the device has (a List of the ranges above). hasKeys(int[]): which
// of those keys it can press - as a DualSense under Android's own driver (hid-playstation): the
// four face buttons as A / B / X / Y, L1 R1 L2 R2, the stick clicks, Start, Select, Mode; the D-pad
// is its hat axes, not keys. Rewired asks both to tell that layout from the pad's raw one; with no
// answer its Android helper threw ("DualShock 4 support may not work correctly") and Among Us's
// buttons did other things than its screen said (2026-11-27).
static void list_push(jobj *l, jobject v);
static jvalue id_ranges(jobject s, const jvalue *a) {
    (void)a;
    static const int pad_axes_list[] = { 0, 1, 11, 14, 15, 16, 17, 18, 22, 23 }, touch_axes[] = { 0, 1, 2, 3 };
    const int pad = device_id(s) == 2;
    jobj *list = new_list("java/util/ArrayList");
    for (int i = 0; i < (pad ? 10 : 4); i++) {
        jvalue arg[1];
        arg[0].i = pad ? pad_axes_list[i] : touch_axes[i];
        jvalue r = id_range(s, arg);
        if (r.l) list_push(list, r.l);
    }
    return L((jobject)list);
}
static jvalue id_has_keys(jobject s, const jvalue *a) {
    static const int pad_keys[] = { 96, 97, 99, 100, 102, 103, 104, 105, 106, 107, 108, 109, 110 };
    const int n = a[0].l ? jni->GetArrayLength(&jni, (jarray)a[0].l) : 0, pad = device_id(s) == 2;
    jbooleanArray out = jni->NewBooleanArray(&jni, n);
    const jint *keys = n ? jni->GetIntArrayElements(&jni, (jintArray)a[0].l, NULL) : NULL;
    for (int i = 0; i < n; i++) {
        jboolean has = 0;
        for (size_t k = 0; pad && k < sizeof(pad_keys) / sizeof(pad_keys[0]); k++) has |= keys[i] == pad_keys[k];
        jni->SetBooleanArrayRegion(&jni, out, i, 1, &has);
    }
    return L((jobject)out);
}
static jvalue mr_axis(jobject s, const jvalue *a) { (void)a; jobj *j = as_obj(s); return I(j ? (int)j->mark : 0); }
static jvalue mr_min(jobject s, const jvalue *a) { (void)a; jobj *j = as_obj(s); return F(j ? j->field[0].f : 0); }
static jvalue mr_max(jobject s, const jvalue *a) { (void)a; jobj *j = as_obj(s); return F(j ? j->field[1].f : 0); }
static jvalue mr_range(jobject s, const jvalue *a) { (void)a; jobj *j = as_obj(s); return F(j ? j->field[1].f - j->field[0].f : 0); }
static jvalue mr_flat(jobject s, const jvalue *a) { (void)a; jobj *j = as_obj(s); return F(j && j->field[0].f < 0 ? 0.05f : 0); }
static jvalue mr_zero_f(jobject s, const jvalue *a) { (void)s; (void)a; return F(0); }
static jvalue mr_source(jobject s, const jvalue *a) { (void)a; jobj *j = as_obj(s); return I(j ? j->field[2].i : 0); }


// ---- the plugin library, part 1: what every game's plugins pass around ---------------------
// Java's lists and maps, boxed numbers, dates, exceptions; Android's Bundle, Intent extras and
// Uri. Real working ones (a plugin keeps values in them and reads them back). A list keeps its
// objects in buf (len of them, room for cap); a map, Bundle or Intent keeps key/value pairs.
#define TAG_LIST 0x4c495354
#define TAG_MAP 0x4d415020
#define TAG_VIEW 0x56494557
typedef struct { jobject k, v; } kv_pair;

static int same_obj(jobject a, jobject b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (java_is_string(a) && java_is_string(b)) return !strcmp(java_text(a), java_text(b));
    jobj *x = as_obj(a), *y = as_obj(b);
    return x && y && x->mark != TAG_LIST && x->mark != TAG_MAP && x->buf && y->buf && x->cls && y->cls &&
           !strcmp(x->cls, y->cls) && !strcmp(x->buf, y->buf); // boxed numbers
}

static jobj *list_of(jobject o) { jobj *j = as_obj(o); return j && j->mark == TAG_LIST ? j : NULL; }
static jobj *map_of(jobject o) { jobj *j = as_obj(o); return j && j->mark == TAG_MAP ? j : NULL; }
static jobj *new_list(const char *cls) { jobj *j = new_obj(cls); j->mark = TAG_LIST; return j; }
static jobj *new_map(const char *cls) { jobj *j = new_obj(cls); j->mark = TAG_MAP; return j; }

static int grow(jobj *j, size_t each) {
    if (j->len < j->cap) return 1;
    size_t c = j->cap ? j->cap * 2 : 8;
    char *b = realloc(j->buf, c * each);
    if (!b) return 0;
    j->buf = b;
    j->cap = c;
    return 1;
}
static void list_push(jobj *l, jobject v) {
    if (grow(l, sizeof(jobject))) ((jobject *)l->buf)[l->len++] = v;
}
static kv_pair *map_find(jobj *m, jobject k) {
    for (size_t i = 0; m && i < m->len; i++)
        if (same_obj(((kv_pair *)m->buf)[i].k, k)) return &((kv_pair *)m->buf)[i];
    return NULL;
}
static jobject map_set(jobj *m, jobject k, jobject v) {
    if (!m) return NULL;
    kv_pair *e = map_find(m, k);
    if (e) {
        jobject old = e->v;
        e->v = v;
        return old;
    }
    if (grow(m, sizeof(kv_pair))) ((kv_pair *)m->buf)[m->len++] = (kv_pair){ k, v };
    return NULL;
}
static jobject map_take(jobj *m, jobject k) {
    kv_pair *e = map_find(m, k);
    if (!e) return NULL;
    jobject old = e->v;
    size_t i = (size_t)(e - (kv_pair *)m->buf);
    memmove(e, e + 1, (m->len - i - 1) * sizeof(kv_pair));
    m->len--;
    return old;
}

// lists: ArrayList, LinkedList, List, Collection
static jvalue l_new(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_list("java/util/ArrayList")); }
static jvalue l_add(jobject self, const jvalue *a) { jobj *l = list_of(self); if (l) list_push(l, a[0].l); return Z(l != NULL); }
static jvalue l_add_at(jobject self, const jvalue *a) {
    jobj *l = list_of(self);
    if (!l || a[0].i < 0 || (size_t)a[0].i > l->len || !grow(l, sizeof(jobject))) return V();
    jobject *v = (jobject *)l->buf;
    memmove(v + a[0].i + 1, v + a[0].i, (l->len - (size_t)a[0].i) * sizeof(jobject));
    v[a[0].i] = a[1].l;
    l->len++;
    return V();
}
static jvalue l_get(jobject self, const jvalue *a) {
    jobj *l = list_of(self);
    return L(l && a[0].i >= 0 && (size_t)a[0].i < l->len ? ((jobject *)l->buf)[a[0].i] : NULL);
}
static jvalue l_set(jobject self, const jvalue *a) {
    jobj *l = list_of(self);
    if (!l || a[0].i < 0 || (size_t)a[0].i >= l->len) return L(NULL);
    jobject old = ((jobject *)l->buf)[a[0].i];
    ((jobject *)l->buf)[a[0].i] = a[1].l;
    return L(old);
}
static jvalue l_remove_at(jobject self, const jvalue *a) {
    jobj *l = list_of(self);
    if (!l || a[0].i < 0 || (size_t)a[0].i >= l->len) return L(NULL);
    jobject *v = (jobject *)l->buf, old = v[a[0].i];
    memmove(v + a[0].i, v + a[0].i + 1, (l->len - (size_t)a[0].i - 1) * sizeof(jobject));
    l->len--;
    return L(old);
}
static jvalue l_size(jobject self, const jvalue *a) {
    (void)a;
    jobj *l = list_of(self), *m = map_of(self);
    return I(l ? (jint)l->len : m ? (jint)m->len : 0);
}
static jvalue l_is_empty(jobject self, const jvalue *a) { return Z(l_size(self, a).i == 0); }
static jvalue l_clear(jobject self, const jvalue *a) {
    (void)a;
    jobj *j = as_obj(self);
    if (j && (j->mark == TAG_LIST || j->mark == TAG_MAP)) j->len = 0;
    return V();
}
static jvalue l_contains(jobject self, const jvalue *a) {
    jobj *l = list_of(self);
    for (size_t i = 0; l && i < l->len; i++)
        if (same_obj(((jobject *)l->buf)[i], a[0].l)) return Z(JNI_TRUE);
    return Z(JNI_FALSE);
}
static jvalue l_to_array(jobject self, const jvalue *a) {
    (void)a;
    jobj *l = list_of(self);
    jobjectArray arr = jni->NewObjectArray(&jni, l ? (jsize)l->len : 0, NULL, NULL);
    for (size_t i = 0; l && i < l->len; i++) jni->SetObjectArrayElement(&jni, arr, (jsize)i, ((jobject *)l->buf)[i]);
    return L(arr);
}
// a view of a list or map to iterate: mode 0 the list, 1 the keys, 2 the values, 3 the entries
static jobject view(jobject of, int mode, const char *cls) {
    jobj *v = new_obj(cls);
    v->mark = TAG_VIEW;
    v->ref = of;
    v->field[0].i = mode;
    return (jobject)v;
}
static jvalue l_iterator(jobject self, const jvalue *a) {
    (void)a;
    jobj *s = as_obj(self);
    jobject of = s && s->mark == TAG_VIEW ? s->ref : self;
    int mode = s && s->mark == TAG_VIEW ? s->field[0].i : 0;
    jobj *it = new_obj("java/util/Iterator");
    it->ref = of;
    it->field[0].i = mode;
    it->field[1].i = 1; // ours (not a SharedPreferences store's)
    return L((jobject)it);
}
// the n-th thing a view gives (NULL past the end)
static int view_count(jobj *it) {
    jobj *l = list_of(it->ref), *m = map_of(it->ref);
    return l ? (int)l->len : m ? (int)m->len : 0;
}
static jobject view_item(jobj *it, int n) {
    jobj *l = list_of(it->ref), *m = map_of(it->ref);
    if (l) return ((jobject *)l->buf)[n];
    if (!m) return NULL;
    kv_pair *e = &((kv_pair *)m->buf)[n];
    if (it->field[0].i == 1) return e->k;
    if (it->field[0].i == 2) return e->v;
    jobj *en = new_obj("java/util/Map$Entry");
    en->field[0].l = e->k;
    en->field[1].l = e->v;
    return (jobject)en;
}

// maps: HashMap, Map, LinkedHashMap, TreeMap (and Bundle / Intent extras share them)
static jvalue m_new(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_map("java/util/HashMap")); }
static jvalue m_put(jobject self, const jvalue *a) { return L(map_set(map_of(self), a[0].l, a[1].l)); }
static jvalue m_get(jobject self, const jvalue *a) { kv_pair *e = map_find(map_of(self), a[0].l); return L(e ? e->v : NULL); }
static jvalue m_contains(jobject self, const jvalue *a) { return Z(map_find(map_of(self), a[0].l) != NULL); }
static jvalue m_remove(jobject self, const jvalue *a) { return L(map_take(map_of(self), a[0].l)); }
static jvalue m_key_set(jobject self, const jvalue *a) { (void)a; return L(view(self, 1, "java/util/Set")); }
static jvalue m_values(jobject self, const jvalue *a) { (void)a; return L(view(self, 2, "java/util/Collection")); }
static jvalue m_entries(jobject self, const jvalue *a) { (void)a; return L(view(self, 3, "java/util/Set")); }

// boxed numbers' values, and new Byte / Short / Character
static jvalue box_b(jobject self, const jvalue *a) { (void)self; return L(box('B', a[0])); }
static jvalue box_s(jobject self, const jvalue *a) { (void)self; return L(box('S', a[0])); }
static jvalue box_c(jobject self, const jvalue *a) { (void)self; return L(box('C', a[0])); }
static jvalue unbox_b(jobject self, const jvalue *a) { (void)a; jvalue v; v.j = 0; v.b = (jbyte)atoi(box_text(self)); return v; }
static jvalue unbox_s(jobject self, const jvalue *a) { (void)a; jvalue v; v.j = 0; v.s = (jshort)atoi(box_text(self)); return v; }
static jvalue unbox_c(jobject self, const jvalue *a) { (void)a; jvalue v; v.j = 0; v.c = (jchar)atoi(box_text(self)); return v; }
static jvalue unbox_d(jobject self, const jvalue *a) { (void)a; jvalue v; v.d = strtod(box_text(self), NULL); return v; }
static jvalue box_to_string(jobject self, const jvalue *a) { (void)a; return L(jstr(box_text(self))); }

// java.util.Date (milliseconds in mark), System.identityHashCode
static jvalue date_now(jobject self, const jvalue *a) {
    (void)self; (void)a;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    jobj *d = new_obj("java/util/Date");
    d->mark = (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
    return L((jobject)d);
}
static jvalue date_at(jobject self, const jvalue *a) { (void)self; jobj *d = new_obj("java/util/Date"); d->mark = a[0].j; return L((jobject)d); }
static jvalue date_time(jobject self, const jvalue *a) { (void)a; jobj *d = as_obj(self); return J(d ? d->mark : 0); }
static jvalue identity_hash(jobject self, const jvalue *a) { (void)self; return I((jint)(((uintptr_t)a[0].l >> 4) & 0x7fffffff)); }

// exceptions: their message (the plugins log them, Firebase records them)
static jvalue exc_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *e = new_obj("java/lang/Exception");
    const char *msg = a && a[0].l ? cstr(a[0].l) : NULL;
    e->buf = strdup(msg ? msg : "");
    return L((jobject)e);
}
static jvalue exc_message(jobject self, const jvalue *a) { (void)a; jobj *e = as_obj(self); return L(e && e->buf ? jstr(e->buf) : NULL); }

// Bundle: typed puts and gets over a map (values boxed)
static jvalue bundle_new(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_map("android/os/Bundle")); }
static jvalue bundle_copy(jobject self, const jvalue *a) {
    (void)self;
    jobj *b = new_map("android/os/Bundle"), *from = map_of(a[0].l);
    for (size_t i = 0; from && i < from->len; i++) map_set(b, ((kv_pair *)from->buf)[i].k, ((kv_pair *)from->buf)[i].v);
    return L((jobject)b);
}
static jvalue b_put_obj(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, a[1].l); return V(); }
static jvalue b_put_i(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('I', a[1])); return V(); }
static jvalue b_put_j(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('J', a[1])); return V(); }
static jvalue b_put_z(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('Z', a[1])); return V(); }
static jvalue b_put_f(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('F', a[1])); return V(); }
static jvalue b_put_d(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('D', a[1])); return V(); }
static jvalue b_put_all(jobject self, const jvalue *a) {
    jobj *to = map_of(self), *from = map_of(a[0].l);
    for (size_t i = 0; to && from && i < from->len; i++) map_set(to, ((kv_pair *)from->buf)[i].k, ((kv_pair *)from->buf)[i].v);
    return V();
}
static const char *b_text(jobject self, jobject key) { kv_pair *e = map_find(map_of(self), key); return e && e->v ? box_text(e->v) : NULL; }
static jvalue b_get_obj(jobject self, const jvalue *a) { kv_pair *e = map_find(map_of(self), a[0].l); return L(e ? e->v : NULL); }
static jvalue b_get_str(jobject self, const jvalue *a) {
    kv_pair *e = map_find(map_of(self), a[0].l);
    return L(e && e->v && java_is_string(e->v) ? e->v : NULL);
}
static jvalue b_get_str_or(jobject self, const jvalue *a) { jvalue r = b_get_str(self, a); return r.l ? r : L(a[1].l); }
static jvalue b_get_i(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); return I(t ? atoi(t) : 0); }
static jvalue b_get_i_or(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); return I(t ? atoi(t) : a[1].i); }
static jvalue b_get_j(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); return J(t ? strtoll(t, NULL, 10) : 0); }
static jvalue b_get_j_or(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); return J(t ? strtoll(t, NULL, 10) : a[1].j); }
static jvalue b_get_z(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); return Z(t && t[0] == '1'); }
static jvalue b_get_z_or(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); return Z(t ? t[0] == '1' : a[1].z); }
static jvalue b_get_f(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); jvalue v; v.j = 0; v.f = t ? strtof(t, NULL) : 0; return v; }
static jvalue b_get_d(jobject self, const jvalue *a) { const char *t = b_text(self, a[0].l); jvalue v; v.d = t ? strtod(t, NULL) : 0; return v; }

// Intent: its action (field 0), data Uri (field 1), flags (field 2) and extras (a map)
static jvalue intent_new(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_map("android/content/Intent")); }
static jvalue intent_new_action(jobject self, const jvalue *a) {
    jobj *i = (jobj *)intent_new(self, a).l;
    i->field[0].l = a[0].l;
    return L((jobject)i);
}
static jvalue intent_self(jobject self, const jvalue *a) { (void)a; return L(self); }
static jvalue intent_set_action(jobject self, const jvalue *a) { jobj *i = map_of(self); if (i) i->field[0].l = a[0].l; return L(self); }
static jvalue intent_action(jobject self, const jvalue *a) { (void)a; jobj *i = map_of(self); return L(i ? i->field[0].l : NULL); }
static jvalue intent_set_data(jobject self, const jvalue *a) { jobj *i = map_of(self); if (i) i->field[1].l = a[0].l; return L(self); }
static jvalue intent_data(jobject self, const jvalue *a) { (void)a; jobj *i = map_of(self); return L(i ? i->field[1].l : NULL); }
static jvalue intent_flags(jobject self, const jvalue *a) { jobj *i = map_of(self); if (i) i->field[2].i |= a[0].i; return L(self); }
static jvalue intent_get_flags(jobject self, const jvalue *a) { (void)a; jobj *i = map_of(self); return I(i ? i->field[2].i : 0); }
static jvalue i_put_obj(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, a[1].l); return L(self); }
static jvalue i_put_i(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('I', a[1])); return L(self); }
static jvalue i_put_j(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('J', a[1])); return L(self); }
static jvalue i_put_z(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('Z', a[1])); return L(self); }
static jvalue i_put_f(jobject self, const jvalue *a) { map_set(map_of(self), a[0].l, box('F', a[1])); return L(self); }
static jvalue i_extras(jobject self, const jvalue *a) {
    (void)a;
    jobj *i = map_of(self);
    if (!i || !i->len) return L(NULL); // no extras: null, as Android answers
    jvalue from = L(self);
    return bundle_copy(NULL, &from);
}

// Uri: its text, and the parts a plugin asks for (scheme://host/path?query)
static jvalue uri_parse(jobject self, const jvalue *a) {
    (void)self;
    const char *t = a[0].l ? cstr(a[0].l) : NULL;
    if (!t) return L(NULL);
    jobj *u = new_obj("android/net/Uri");
    u->buf = strdup(t);
    return L((jobject)u);
}
static const char *uri_text(jobject self) { jobj *u = as_obj(self); return u && u->buf ? u->buf : ""; }
static jvalue uri_to_string(jobject self, const jvalue *a) { (void)a; return L(jstr(uri_text(self))); }
static jvalue uri_scheme(jobject self, const jvalue *a) {
    (void)a;
    const char *t = uri_text(self), *c = strstr(t, "://");
    if (!c) c = strchr(t, ':');
    if (!c) return L(NULL);
    char s[64];
    snprintf(s, sizeof(s), "%.*s", (int)(c - t), t);
    return L(jstr(s));
}
static jvalue uri_host(jobject self, const jvalue *a) {
    (void)a;
    const char *t = uri_text(self), *c = strstr(t, "://");
    if (!c) return L(NULL);
    c += 3;
    char h[256];
    snprintf(h, sizeof(h), "%.*s", (int)strcspn(c, "/?#:"), c);
    return L(jstr(h));
}
static jvalue uri_path(jobject self, const jvalue *a) {
    (void)a;
    const char *t = uri_text(self), *c = strstr(t, "://");
    c = c ? strchr(c + 3, '/') : t;
    if (!c) return L(jstr(""));
    char path[512];
    snprintf(path, sizeof(path), "%.*s", (int)strcspn(c, "?#"), c);
    return L(jstr(path));
}
static jvalue uri_query_param(jobject self, const jvalue *a) {
    const char *t = uri_text(self), *q = strchr(t, '?'), *k = a[0].l ? cstr(a[0].l) : NULL;
    if (!q || !k) return L(NULL);
    size_t kl = strlen(k);
    for (const char *p = q + 1; *p;) {
        size_t n = strcspn(p, "&#");
        if (n > kl && !strncmp(p, k, kl) && p[kl] == '=') {
            char v[512];
            snprintf(v, sizeof(v), "%.*s", (int)(n - kl - 1), p + kl + 1);
            return L(jstr(v));
        }
        p += n;
        if (*p != '&') break;
        p++;
    }
    return L(NULL);
}


// ---- the plugin library, part 2: Firebase's C++ glue, Unity's asset packs -----------------
#define GMS_TASK_CLASS "com/google/android/gms/tasks/Task"
// Firebase's C++ SDK carries its own Java helpers (unpacked at run time as app_resources_lib.jar)
// and waits on them: CppThreadDispatcher runs a C++ function on a thread for it, and a
// JniResultCallback reports a Java Task's result. Ours run the function, and report every
// Task as "not available" (there's no Google service here), so Firebase's waits end.
typedef struct {
    int kind; // 0: nativeFunction(fn, data); 1: nativeOnResult (a Task failed); 2: (it succeeded)
    jobject self;
    jlong fn, data;
    jobject result; // kind 2: the Task's result
} fb_job;

static void *fb_job_run(void *arg) {
    fb_job *j = arg;
    usleep(2000); // after the call that made it has returned
    if (j->kind == 0) {
        typedef void (*native_fn)(void *env, jclass cls, jlong fn, jlong data);
        native_fn f = (native_fn)jni_find_native("nativeFunction");
        if (f) f(arm_jni_env(), find_class("com/google/firebase/app/internal/cpp/CppThreadDispatcherContext"), j->fn, j->data);
    } else {
        typedef void (*result_fn)(void *env, jobject self, jobject result, jboolean ok, jboolean cancelled,
                                  jobject status, jlong fn, jlong data);
        result_fn f = (result_fn)jni_find_native("nativeOnResult");
        if (f && j->kind == 2) f(arm_jni_env(), j->self, j->result, JNI_TRUE, JNI_FALSE, NULL, j->fn, j->data);
        else if (f) f(arm_jni_env(), j->self, NULL, JNI_FALSE, JNI_FALSE, jstr("Google Play services are not available"), j->fn, j->data);
    }
    free(j);
    return NULL;
}
static void fb_start(int kind, jobject self, jlong fn, jlong data, jobject result) {
    fb_job *j = malloc(sizeof(*j));
    if (!j) return;
    *j = (fb_job){ kind, self, fn, data, result };
    pthread_t t;
    if (pthread_create(&t, NULL, fb_job_run, j) == 0) pthread_detach(t);
    else free(j);
}

// Firebase Auth's listeners (JniAuthStateListener / JniIdTokenListener, C++ data in their long):
// on a phone FirebaseAuth calls a listener once as soon as it's added, with the state now
// (nobody signed in here) - the C++ side waits for that first call. Jetpack Joyride Classic's
// Halfbrick+ check (its title menu behind "processing"); other games as before (none called).
static int fb_auth_listeners_on(void) {
    return java_package && !strncmp(java_package, "com.halfbrick.jetpack", 21);
}
static jvalue fb_listener_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *l = new_obj("com/google/firebase/auth/internal/cpp/JniAuthStateListener");
    l->field[0].j = a[0].j;
    return L((jobject)l);
}
static jvalue fb_token_listener_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *l = new_obj("com/google/firebase/auth/internal/cpp/JniIdTokenListener");
    l->field[0].j = a[0].j;
    return L((jobject)l);
}
typedef struct { jobject listener; jlong data; const char *native; } fb_listen;
static void *fb_listen_run(void *arg) {
    fb_listen *l = arg;
    usleep(2000); // after addAuthStateListener has returned
    typedef void (*changed_fn)(void *env, jobject self, jlong data);
    changed_fn f = (changed_fn)jni_find_native(l->native);
    if (f) f(arm_jni_env(), l->listener, l->data);
    droid_log("java: Firebase Auth: %s(nobody signed in) %s", l->native, f ? "called" : "not registered");
    free(l);
    return NULL;
}
static void fb_listen_start(jobject listener, const char *native) {
    jobj *o = as_obj(listener);
    if (!fb_auth_listeners_on() || !o) return;
    fb_listen *l = malloc(sizeof(*l));
    if (!l) return;
    *l = (fb_listen){ listener, o->field[0].j, native };
    pthread_t t;
    if (pthread_create(&t, NULL, fb_listen_run, l) == 0) pthread_detach(t);
    else free(l);
}
static jvalue fb_add_auth_listener(jobject self, const jvalue *a) {
    (void)self;
    fb_listen_start(a[0].l, "nativeOnAuthStateChanged");
    return V();
}
static jvalue fb_add_token_listener(jobject self, const jvalue *a) {
    (void)self;
    fb_listen_start(a[0].l, "nativeOnIdTokenChanged");
    return V();
}

static jvalue fb_ctx_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *c = new_obj("com/google/firebase/app/internal/cpp/CppThreadDispatcherContext");
    c->field[0].j = a[0].j; // the function
    c->field[1].j = a[1].j; // its data
    c->field[2].j = a[2].j; // the cancel function
    return L((jobject)c);
}
static void fb_dispatch(jobject ctx) {
    jobj *c = as_obj(ctx);
    if (!c || c->field[3].i++) return; // once
    static int told;
    if (told++ < 8) droid_log("java: Firebase: runs its C++ function %#llx", (unsigned long long)c->field[0].j);
    fb_start(0, NULL, c->field[0].j, c->field[1].j, NULL);
}
static jvalue fb_run_main(jobject self, const jvalue *a) { (void)self; fb_dispatch(a[1].l); return V(); }
static jvalue fb_run_background(jobject self, const jvalue *a) { (void)self; fb_dispatch(a[0].l); return V(); }

static jvalue fb_result_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *r = new_obj("com/google/firebase/app/internal/cpp/JniResultCallback");
    jobj *task = as_obj(a[0].l);
    if (task && task->field[0].i == 1) { // one of ours that finishes well (Remote Config below)
        fb_start(2, (jobject)r, a[1].j, a[2].j, task->field[1].l);
        return L((jobject)r);
    }
    static int told;
    if (told++ < 8) droid_log("java: Firebase: a Task's result asked for: \"not available\"");
    fb_start(1, (jobject)r, a[1].j, a[2].j, NULL);
    return L((jobject)r);
}

// Firebase Remote Config (com.google.firebase.remoteconfig): the game's settings from Google's
// servers. None here: as a phone offline - its own defaults (setDefaultsAsync), the fetch
// fails, the other Tasks finish well at once. With no
// answer the C++ side never got an instance: Fruit Ninja waited on "remote config fetch pending".
#define FRC "com/google/firebase/remoteconfig/"
static jobj *rc_self(void) {
    static jobj *rc;
    if (!rc) {
        rc = new_obj(FRC "FirebaseRemoteConfig");
        rc->field[0].l = (jobject)new_map("java/util/HashMap"); // the defaults
        droid_log("java: Firebase Remote Config: the game's own defaults (no server here)");
    }
    return rc;
}
static jobject rc_task(jobject result) {
    jobj *t = new_obj(GMS_TASK_CLASS);
    t->field[0].i = 1; // finishes well
    t->field[1].l = result;
    return (jobject)t;
}
// FirebaseAnalytics.getAppInstanceId(): on a phone a Task that finishes well even offline (the id
// is made on the device). Ours failed like every Task: Temple Run 2's FirebaseInit then never called
// the game back (task.Exception set: return) - its loading picture forever. Imangi's games: an id
// made once and kept (prefs/FirebaseAnalytics.txt); every other game as before (the Task fails).
static jvalue fa_app_instance_id(jobject self, const jvalue *a) {
    (void)self; (void)a;
    if (!java_package || strncmp(java_package, "com.imangi.", 11) != 0) return L((jobject)new_obj(GMS_TASK_CLASS));
    prefs_store *st = prefs_open("FirebaseAnalytics");
    char id[40];
    pthread_mutex_lock(&prefs_lock);
    const pref *p = prefs_find(st, "app_instance_id");
    if (p) {
        snprintf(id, sizeof(id), "%s", p->value);
    } else {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        uint64_t x = (uint64_t)t.tv_sec * 2654435761u ^ (uint64_t)t.tv_nsec ^ 0x5bd1e9955bd1e995ull;
        for (int i = 0; i < 32; i++) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            id[i] = "0123456789abcdef"[x & 15];
        }
        id[32] = 0;
        prefs_put_raw(st, 's', "app_instance_id", id);
        prefs_save(st);
    }
    pthread_mutex_unlock(&prefs_lock);
    droid_log("java: FirebaseAnalytics.getAppInstanceId: %s (finished well)", id);
    return L(rc_task(jstr(id)));
}
static jvalue rc_instance(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)rc_self()); }
static jvalue rc_task_void(jobject self, const jvalue *a) { (void)self; (void)a; return L(rc_task(NULL)); }
// fetch: fails as a phone offline (the game takes its offline path); a "fetched" empty config
// read every key as "" - Fruit Ninja's bool.Parse("") threw, a black screen
static jvalue rc_task_fail(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_obj(GMS_TASK_CLASS)); }
// the games firebase_rc.c fetches for: fetch finishes well once its fetch is in (waits up to 10 s);
// activate / fetchAndActivate say whether the values changed (a Boolean)
static jvalue rc_fetch(jobject self, const jvalue *a) {
    if (!frc_enabled()) return rc_task_fail(self, a);
    return frc_wait(10000) ? L(rc_task(NULL)) : rc_task_fail(self, a);
}
static jvalue rc_bool_task(int z) {
    jvalue b;
    b.j = 0;
    b.z = z ? JNI_TRUE : JNI_FALSE;
    return L(rc_task(box('Z', b)));
}
static jvalue rc_fetch_activate(jobject self, const jvalue *a) {
    if (!frc_enabled()) return rc_task_fail(self, a);
    if (!frc_wait(10000)) return rc_task_fail(self, a);
    frc_activate();
    return rc_bool_task(1);
}
static jvalue rc_defaults_res(jobject self, const jvalue *a) { // setDefaultsAsync(R.xml.<defaults>): not read yet
    (void)self;
    droid_log("java: Remote Config: defaults from resource %#x (not read yet)", a[0].i);
    return L(rc_task(NULL));
}
static jvalue rc_task_false(jobject self, const jvalue *a) {
    (void)self; (void)a;
    if (frc_enabled()) return rc_bool_task(frc_activate());
    jvalue no;
    no.j = 0;
    no.z = JNI_FALSE;
    return L(rc_task(box('Z', no)));
}
static jvalue rc_info(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_obj(FRC "FirebaseRemoteConfigInfo")); }
static jvalue rc_task_info(jobject self, const jvalue *a) { return L(rc_task(rc_info(self, a).l)); }
static jvalue rc_set_defaults(jobject self, const jvalue *a) {
    (void)self;
    jobj *m = map_of(a[0].l), *d = map_of(rc_self()->field[0].l);
    for (size_t i = 0; m && i < m->len; i++) map_set(d, ((kv_pair *)m->buf)[i].k, ((kv_pair *)m->buf)[i].v);
    droid_log("java: Firebase Remote Config: %zu default(s)", d ? d->len : 0);
    return L(rc_task(NULL));
}
// a value: Google's (firebase_rc.c, the games it fetches for: source REMOTE 2), else the game's
// default (DEFAULT 1), else none (STATIC 0)
static jobject rc_value_of(jobject key) {
    jobj *v = new_obj(FRC "FirebaseRemoteConfigValue");
    const char *remote = frc_value(java_text(key));
    if (remote) {
        v->field[0].l = jstr(remote);
        v->field[1].i = 2;
        return (jobject)v;
    }
    kv_pair *e = map_find(map_of(rc_self()->field[0].l), key);
    v->field[0].l = e ? e->v : NULL;
    v->field[1].i = e != NULL;
    return (jobject)v;
}
static const char *rc_text(jobject self) { // a value's text: a String, or a box ("1" for true)
    jobj *v = as_obj(self);
    jobject d = v ? v->field[0].l : NULL;
    if (!d) return "";
    jobj *b = as_obj(d);
    if (b && b->cls && !strcmp(b->cls, "java/lang/Boolean")) // Android's text: "true" / "false" (not 1 / 0:
        return box_text(d)[0] == '1' ? "true" : "false"; // C#'s bool.Parse failed on it, Fruit Ninja)
    return b ? box_text(d) : java_text(d);
}
static jvalue rc_get_value(jobject self, const jvalue *a) {
    (void)self;
    jobject v = rc_value_of(a[0].l);
    static int told;
    if (told++ < 80) droid_log("java: Remote Config: %s = \"%s\"", java_text(a[0].l), rc_text(v));
    return L(v);
}
static jvalue rc_v_string(jobject self, const jvalue *a) { (void)a; return L(jstr(rc_text(self))); }
static jvalue rc_v_bool(jobject self, const jvalue *a) {
    (void)a;
    const char *t = rc_text(self);
    return Z(!strcmp(t, "1") || !strcasecmp(t, "true") || !strcasecmp(t, "yes") || !strcasecmp(t, "on"));
}
static jvalue rc_v_long(jobject self, const jvalue *a) { (void)a; return J(strtoll(rc_text(self), NULL, 10)); }
static jvalue rc_v_double(jobject self, const jvalue *a) {
    (void)a;
    jvalue v;
    v.d = strtod(rc_text(self), NULL);
    return v;
}
static jvalue rc_v_bytes(jobject self, const jvalue *a) {
    (void)a;
    const char *t = rc_text(self);
    jsize n = (jsize)strlen(t);
    jbyteArray b = jni->NewByteArray(&jni, n);
    if (b && n) jni->SetByteArrayRegion(&jni, b, 0, n, (const jbyte *)t);
    return L(b);
}
static jvalue rc_v_source(jobject self, const jvalue *a) { // VALUE_SOURCE_REMOTE 2, DEFAULT 1, STATIC 0
    (void)a;
    jobj *v = as_obj(self);
    return I(v ? v->field[1].i : 0);
}
static jvalue rc_get_string(jobject self, const jvalue *a) { return rc_v_string(rc_value_of(a[0].l), NULL); (void)self; }
static jvalue rc_get_bool(jobject self, const jvalue *a) { return rc_v_bool(rc_value_of(a[0].l), NULL); (void)self; }
static jvalue rc_get_long(jobject self, const jvalue *a) { return rc_v_long(rc_value_of(a[0].l), NULL); (void)self; }
static jvalue rc_get_double(jobject self, const jvalue *a) { return rc_v_double(rc_value_of(a[0].l), NULL); (void)self; }
static jvalue rc_get_all(jobject self, const jvalue *a) {
    (void)self; (void)a;
    jobj *d = map_of(rc_self()->field[0].l), *all = new_map("java/util/HashMap");
    for (size_t i = 0; d && i < d->len; i++) {
        jobject k = ((kv_pair *)d->buf)[i].k;
        map_set(all, k, rc_value_of(k));
    }
    for (int i = 0; i < frc_count(); i++) { // (Google's keys the defaults don't have)
        jobject k = jstr(frc_key(i));
        if (!map_find(all, k)) map_set(all, k, rc_value_of(k));
    }
    return L((jobject)all);
}
static jvalue rc_keys(jobject self, const jvalue *a) { // getKeysByPrefix: the defaults' keys
    (void)self;
    const char *prefix = a[0].l ? java_text(a[0].l) : "";
    jobj *d = map_of(rc_self()->field[0].l), *keys = new_map("java/util/HashMap");
    for (size_t i = 0; d && i < d->len; i++) {
        jobject k = ((kv_pair *)d->buf)[i].k;
        if (!strncmp(java_text(k), prefix, strlen(prefix))) map_set(keys, k, k);
    }
    for (int i = 0; i < frc_count(); i++)
        if (!strncmp(frc_key(i), prefix, strlen(prefix))) {
            jobject k = jstr(frc_key(i));
            if (!map_find(keys, k)) map_set(keys, k, k);
        }
    jvalue none;
    none.j = 0;
    return m_key_set((jobject)keys, &none);
}
static jvalue rc_fetch_status(jobject self, const jvalue *a) { (void)self; (void)a; return I(-1); } // SUCCESS
static jvalue rc_fetch_time(jobject self, const jvalue *a) { (void)self; (void)a; return J(0); }
static jvalue rc_settings(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_obj(FRC "FirebaseRemoteConfigSettings")); }
static jvalue rc_timeout(jobject self, const jvalue *a) { (void)self; (void)a; return J(60); }
static jvalue rc_interval(jobject self, const jvalue *a) { (void)self; (void)a; return J(43200); }
static jvalue rc_builder(jobject self, const jvalue *a) { (void)a; return L(self); }
static jvalue rc_registration(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj(FRC "ConfigUpdateListenerRegistration"));
}


// ---- the plugin library, part 3: device-info helpers (Nekki's SystemInfo) -----------------
// Shadow Fight 2 asks its own Java helper about the device (Build fields, storage paths,
// installed apps, GL strings). The answers are what Android would say on this device: a
// Pixel 5 by Sony, no other apps installed, its paths. (Null answers: a C#
// NullReferenceException right after its server check, and the game stopped there.)
static jvalue si_text(const char *t) { return L(jstr(t)); }
static jvalue si_board(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("a591"); }
static jvalue si_bootloader(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("locked"); }
static jvalue si_brand(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("Google"); }
static jvalue si_device(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("falcon"); }
static jvalue si_fingerprint(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("google/falcon/pixelap:11/RP1A/1:user/release-keys"); }
static jvalue si_model(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("Pixel 5"); }
static jvalue si_maker(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("Google"); }
static jvalue si_data_path(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("/data/"); }
static jvalue si_ext_path(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("/storage/emulated/0/"); }
static jvalue si_gl_vendor(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("ARM"); }
static jvalue si_gl_renderer(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("Adreno GPU"); }
static jvalue si_gl_version(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("OpenGL ES 3.2"); }
static jvalue si_gl_sl(jobject s, const jvalue *a) { (void)s; (void)a; return si_text("OpenGL ES GLSL ES 3.20"); }
static jvalue si_prop_default(jobject s, const jvalue *a) { (void)s; return L(a[1].l); } // getProp(name, default)


// ---- the plugin library, part 4: Google's Tasks, and small device answers ----------------
// A Task (Play Games, Billing, Firebase's Java side, Play Core...) is a result to come; the
// plugin adds listeners and waits for them. No Google services here: every Task finishes at
// once as failed ("not available"), its listeners called on the main thread like Android's.
#define GMS_TASK "com/google/android/gms/tasks/Task"
static jobject task_error(void) {
    static jobject e;
    if (!e) {
        jvalue m = L(jstr("Google Play services are not available on this device"));
        e = exc_new(NULL, &m).l;
    }
    return e;
}
static jvalue task_on_success(jobject self, const jvalue *a) { (void)a; return L(self); } // never succeeds
static jvalue task_on_failure(jobject self, const jvalue *a) {
    looper_post_call(main_looper(), a[0].l, "onFailure", task_error(), 1000000);
    return L(self);
}
static jvalue task_on_failure2(jobject self, const jvalue *a) { // (Activity / Executor, listener)
    looper_post_call(main_looper(), a[1].l, "onFailure", task_error(), 1000000);
    return L(self);
}
// Google Play Games (the plugin's HelperFragment.fetchToken): a PendingResult whose callback
// hears at once "sign-in required" (4), so the game goes on signed out (Vector waited on
// "connecting": null was a NullReferenceException and the callback never came)
static jvalue pgs_fetch_token(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: Play Games sign-in: not on this console (sign-in required)");
    return L((jobject)new_obj("com/google/android/gms/common/api/PendingResult"));
}
static jvalue pgs_set_callback(jobject self, const jvalue *a) {
    (void)self;
    looper_post_call(main_looper(), a[0].l, "onResult", (jobject)new_obj("com/google/games/bridge/TokenResult"), 1000000);
    return V();
}
// Play Games v2 (PlayGames.getGamesSignInClient(activity)): a client whose isAuthenticated /
// signIn / requestServerSideAccess are Tasks that fail at once (signed out). Null was Angry
// Birds 2's NullReferenceException in Rovio's BeaconAuthentication ("Oops! Something went wrong!")
static jvalue pgs_client(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: Play Games v2 sign-in client: signed out (no Play services)");
    return L((jobject)new_obj("com/google/android/gms/games/GamesSignInClient"));
}
static jvalue pgs_task(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_obj(GMS_TASK)); }
static jvalue pgs_status(jobject self, const jvalue *a) { (void)self; (void)a; return I(4); } // SIGN_IN_REQUIRED
// Play Integrity (Google's certificate that the device and the app are genuine; only Google Play
// on a certified phone can issue one). As a phone with no Play Store: the manager is there, and
// its token requests are Tasks that fail at once. Null made the plugin throw ("javaTask must not
// be null", Fruit Ninja, 2026-11-27) instead of hearing "no token".
// GoogleApiAvailability.isGooglePlayServicesAvailable: the truth, SERVICE_MISSING (1) - no Google
// Play services here. "SUCCESS" (0, the stub's 0) sent Stumble Guys down its Google sign-in path,
// which never came: its login asked without a Google token, refused (400,
// GOOGLE_AUTHENTICATION_TOKEN_MISSING), where a phone without Google services logs in as a guest
// (2026-11-27). Firebase's own check (its C++ library asks) keeps hearing "available": Hydroid
// answers Firebase's services itself (firebase_rc.c and the Java stand-ins).
void arm_call_from(char *out, size_t n); // arm_cpu.cpp: the ARM caller, "library+offset"
static jvalue gms_available(jobject self, const jvalue *a) {
    (void)self; (void)a;
    char from[64] = "";
    arm_call_from(from, sizeof(from));
    const int firebase = strstr(from, "Firebase") != NULL || strstr(from, "firebase") != NULL;
    static int told;
    if (told++ < 4) droid_log("java: Google Play services asked (from %s): %s", from, firebase ? "available (Firebase's check)" : "missing (SERVICE_MISSING)");
    return I(firebase ? 0 : 1);
}
// Scopely's SDK asks the device things through listeners (C# proxies) and waits for their
// answers: unanswered, its start never finished those steps. As a phone with no Google services:
// not an emulator, no advertising id (tracking off), no app-set id. Answered a moment later, on
// a thread of their own (as the Java's background answers).
typedef struct { jobject proxy; const char *method; int argc; jobject args[3]; } later_call;
static void *later_call_thread(void *arg) {
    later_call *c = arg;
    struct timespec t = { 0, 80 * 1000 * 1000 };
    nanosleep(&t, NULL);
    (void)proxy_call(c->proxy, c->method, c->argc, c->args);
    free(c);
    return NULL;
}
static void call_later(jobject proxy, const char *method, int argc, jobject a0, jobject a1, jobject a2) {
    if (!proxy) return;
    later_call *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->proxy = proxy, c->method = method, c->argc = argc;
    c->args[0] = a0, c->args[1] = a1, c->args[2] = a2;
    pthread_t th;
    if (pthread_create(&th, NULL, later_call_thread, c) == 0) pthread_detach(th);
    else free(c);
}
static jobject boxed_bool(int v) { jvalue x; x.z = v ? JNI_TRUE : JNI_FALSE; return box('Z', x); }
static jvalue scopely_is_emulator(jobject self, const jvalue *a) { (void)self; call_later(a[0].l, "onIsEmulator", 2, boxed_bool(0), jstr(""), NULL); return V(); }
static jvalue scopely_ad_info(jobject self, const jvalue *a) { (void)self; call_later(a[0].l, "onGoogleAdvertisingInfo", 3, jstr(""), boxed_bool(1), jstr("")); return V(); }
static jvalue scopely_ad_result(jobject self, const jvalue *a) { (void)self; call_later(a[0].l, "onAdvertisingIdInfoResult", 3, jstr(""), boxed_bool(1), jstr("")); return V(); }
static jvalue scopely_app_set_id(jobject self, const jvalue *a) { (void)self; call_later(a[0].l, "onAppSetId", 2, jstr(""), jstr(""), NULL); return V(); }
static jvalue gms_error_text(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("SERVICE_MISSING")); }
static jvalue integrity_manager_like_gaa(jobject self, const jvalue *a) { (void)self; (void)a; return L((jobject)new_obj("com/google/android/gms/common/GoogleApiAvailability")); }
static jvalue integrity_manager(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: Play Integrity asked: not on this console (its token requests fail, as with no Play Store)");
    return L((jobject)new_obj("com/google/android/play/core/integrity/StandardIntegrityManager"));
}
static jvalue pgs_null_text(jobject self, const jvalue *a) { (void)self; (void)a; return L(NULL); }

// UMP's getPrivacyOptionsRequirementStatus: an enum, NOT_REQUIRED (1); null was a
// NullReferenceException that stopped Vector's ads step
static jvalue ump_privacy(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L((jobject)new_obj("com/google/android/ump/ConsentInformation$PrivacyOptionsRequirementStatus"));
}
static jvalue ump_privacy_ordinal(jobject self, const jvalue *a) { (void)self; (void)a; return I(1); }
static jvalue ump_privacy_name(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("NOT_REQUIRED")); }

// Billing: no store here, said at once ("billing unavailable", 3) - a game waits for the
// answer (Vector: "loading..." for ever on Nekki's BillingHelper.Connect)
static jvalue nekki_billing_connect(jobject self, const jvalue *a) { // IConnectingCallback.onResult(int, Boolean)
    (void)self;
    jvalue code, no;
    code.j = 0;
    code.i = 3;
    no.j = 0;
    no.z = JNI_FALSE;
    jobject args[2] = { box('I', code), box('Z', no) };
    droid_log("java: Nekki billing connect: no store (3)");
    if (a[0].l) proxy_call(a[0].l, "onResult", 2, args);
    return V();
}
// Beacon's DeviceInfo.getAsyncIdentifiers(advertising, AsyncIdsListener): Java looks the ids up
// on a thread of its own and calls onComplete(adId, trackingEnabled, userAgent, appSetId); with
// no answer Angry Birds 2 stayed on its loading screen. Ad tracking off, as a phone that opted out.
static jvalue beacon_async_ids(jobject self, const jvalue *a) {
    (void)self;
    jvalue no;
    no.j = 0;
    no.z = JNI_FALSE;
    jobject args[4] = { jstr("00000000-0000-0000-0000-000000000000"), box('Z', no),
                        jstr("Mozilla/5.0 (Linux; Android 11; Pixel 5) AppleWebKit/537.36 (KHTML, like Gecko) "
                             "Version/4.0 Chrome/120.0.0.0 Mobile Safari/537.36"),
                        jstr("") };
    droid_log("java: Beacon async ids: answered (ad tracking off)");
    if (a[1].l) proxy_call(a[1].l, "onComplete", 4, args);
    return V();
}
// Facebook's Unity SDK: FB.Init(params) ends in FB.OnInitialized -> UnitySendMessage(
// "UnityFacebookSDKPlugin", "OnInitComplete", {key_hash}) (read with Apktool); the C# side waits
// for it (Angry Birds 2: "Starting up..." for ever). Initialized, nobody logged in.
static jvalue fb_init(jobject self, const jvalue *a) {
    (void)self; (void)a;
    droid_log("java: Facebook SDK init: done (no login)");
    unity_send_message("UnityFacebookSDKPlugin", "OnInitComplete", "{\"key_hash\":\"\"}");
    return V();
}
static jvalue fb_sdk_version(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("18.0.0")); }
static jvalue beacon_locale(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_locale_id())); }
static jvalue beacon_empty(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("")); }

static jvalue billing_start(jobject self, const jvalue *a) { // BillingClientStateListener.onBillingSetupFinished
    (void)self;
    droid_log("java: BillingClient.startConnection: no store (3)");
    looper_post_call(main_looper(), a[0].l, "onBillingSetupFinished",
                     (jobject)new_obj("com/android/billingclient/api/BillingResult"), 1000000);
    return V();
}
static jvalue billing_code(jobject self, const jvalue *a) { (void)self; (void)a; return I(3); } // BILLING_UNAVAILABLE
static jvalue billing_message(jobject self, const jvalue *a) {
    (void)self; (void)a;
    return L(jstr("Billing is not available on this device"));
}

static jvalue task_on_complete(jobject self, const jvalue *a) {
    looper_post_call(main_looper(), a[0].l, "onComplete", self, 1000000);
    return L(self);
}
static jvalue task_on_complete2(jobject self, const jvalue *a) {
    looper_post_call(main_looper(), a[1].l, "onComplete", self, 1000000);
    return L(self);
}
static jvalue task_exception(jobject self, const jvalue *a) { (void)self; (void)a; return L(task_error()); }

static jvalue dev_chipset(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("Snapdragon")); }
static jvalue dev_maker(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("Google")); }
static jvalue disk_free_mb(jobject s, const jvalue *a) { (void)s; (void)a; return I(32 * 1024); } // 32 GB free


// ---- the plugin library: Nekki's IdHelper (Vector, Shadow Fight 3 / 4, Shades) -------------
// GetFullID is the phone's Android ID (Android 8+: Settings.Secure android_id). Answered null,
// Vector's C# threw "Unsupported platform" and stayed on its background.
static jvalue nekki_model(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("Pixel 5")); }
static jvalue nekki_serial(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("unknown")); }
static jvalue nekki_mac(jobject s, const jvalue *a) { (void)s; (void)a; return L(jstr("unavailable")); }


// ---- the plugin library: Nekki's activity and secure store (Shadow Fight 3) ---------------
// GetLibraryFolder: the game's native libraries' folder (null: C#'s Path.Combine(null, ...)
// threw, the game showed "unrecoverable error, restart" again and again).
static jvalue nekki_lib_folder(jobject s, const jvalue *a) {
    (void)s; (void)a;
    extern const char *java_lib_dir; // jni_impl.c
    return L(jstr(java_lib_dir));
}
// KeyChainSecureHelper: Android's keystore-encrypted values, by key and alias. Ours: kept as
// they are in the game's folder (keychain.txt, hex), so what the game writes it reads back.
#define KC_MAX 256
static struct { char *key; char *value; } kc[KC_MAX];
static int kc_count = -1;
static pthread_mutex_t kc_lock = PTHREAD_MUTEX_INITIALIZER;
static void kc_hex(const char *in, char *out) {
    static const char d[] = "0123456789abcdef";
    for (; *in; in++) *out++ = d[(unsigned char)*in >> 4], *out++ = d[(unsigned char)*in & 15];
    *out = 0;
}
static char *kc_unhex(const char *in) {
    size_t n = strlen(in) / 2;
    char *o = malloc(n + 1);
    for (size_t i = 0; o && i < n; i++) {
        unsigned v = 0;
        sscanf(in + i * 2, "%2x", &v);
        o[i] = (char)v;
    }
    if (o) o[n] = 0;
    return o;
}
static void kc_load(void) {
    if (kc_count >= 0) return;
    kc_count = 0;
    char path[300];
    FILE *f = fopen(data_path(path, sizeof(path), "keychain.txt"), "r");
    if (!f) return;
    static char line[65536];
    while (fgets(line, sizeof(line), f) && kc_count < KC_MAX) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        tab[1 + strcspn(tab + 1, "\r\n")] = 0;
        kc[kc_count].key = kc_unhex(line);
        kc[kc_count].value = kc_unhex(tab + 1);
        kc_count++;
    }
    fclose(f);
}
static void kc_save(void) {
    char path[300];
    FILE *f = fopen(data_path(path, sizeof(path), "keychain.txt"), "w");
    if (!f) return;
    for (int i = 0; i < kc_count; i++) {
        char *a = malloc(strlen(kc[i].key) * 2 + 1), *b = malloc(strlen(kc[i].value) * 2 + 1);
        if (a && b) {
            kc_hex(kc[i].key, a);
            kc_hex(kc[i].value, b);
            fprintf(f, "%s\t%s\n", a, b);
        }
        free(a);
        free(b);
    }
    fclose(f);
}
static char *kc_name(const jvalue *a) { // its key: both names the game gives
    const char *x = cstr(a[0].l), *y = cstr(a[1].l);
    size_t n = strlen(x ? x : "") + strlen(y ? y : "") + 2;
    char *k = malloc(n);
    if (k) snprintf(k, n, "%s|%s", x ? x : "", y ? y : "");
    return k;
}
static jvalue kc_read(jobject s, const jvalue *a) { // (String, String) -> String or null
    (void)s;
    char *k = kc_name(a);
    jobject r = NULL;
    pthread_mutex_lock(&kc_lock);
    kc_load();
    for (int i = 0; k && i < kc_count && !r; i++)
        if (!strcmp(kc[i].key, k)) r = jstr(kc[i].value);
    pthread_mutex_unlock(&kc_lock);
    free(k);
    return L(r);
}
static jvalue kc_write(jobject s, const jvalue *a) { // (String, String, String value)
    (void)s;
    char *k = kc_name(a);
    const char *v = cstr(a[2].l);
    if (!k) return L(NULL);
    pthread_mutex_lock(&kc_lock);
    kc_load();
    int i = 0;
    while (i < kc_count && strcmp(kc[i].key, k)) i++;
    if (i == kc_count && kc_count < KC_MAX) kc[kc_count++].key = strdup(k);
    if (i < kc_count) {
        free(kc[i].value);
        kc[i].value = strdup(v ? v : "");
        kc_save();
    }
    pthread_mutex_unlock(&kc_lock);
    free(k);
    return L(NULL);
}


// ---- the on-screen keyboard (UnityPlayer.showSoftInput): for now, a name typed for you -----
// A game asks for text (a player name...): Android's keyboard would show, then report the
// text (nativeSetInputString) and close (nativeSoftInputClosed). Ours answers at once with
// the text the game gave, or "Player" and 4 digits - Shadow Fight 3's name field
// waited for a keyboard that never came. (Next: the PS5's own keyboard, sceImeDialog.)
static void *soft_input_run(void *arg) {
    char *text = arg;
    usleep(300000); // after the game has opened its field
    // the console's own keyboard, with the game's text to start from; without one (or cancelled
    // with nothing typed), the name made up for the game as before
    {
        char typed[512];
        const int made_up = !strncmp(text, "Player", 9);
        if (droid_keyboard_ask(NULL, made_up ? "" : text, 0, typed, sizeof(typed)) == 1 && typed[0]) {
            free(text);
            text = strdup(typed);
        }
    }
    typedef void (*set_fn)(void *env, jobject self, jobject s);
    typedef void (*closed_fn)(void *env, jobject self);
    set_fn set = (set_fn)jni_find_native("nativeSetInputString");
    closed_fn closed = (closed_fn)jni_find_native("nativeSoftInputClosed");
    jobject player = find_class("com/unity3d/player/UnityPlayer");
    if (set) set(arm_jni_env(), player, jstr(text));
    droid_log("keyboard: %zu character(s) given to the game%s", strlen(text), set ? "" : " (no nativeSetInputString)"); // (never the text: a password)
    if (closed) closed(arm_jni_env(), player);
    free(text);
    return NULL;
}
static jvalue soft_input(jobject self, const jvalue *a) { // (String text, int type, ... String placeholder, int limit, ...)
    (void)self;
    const char *given = cstr(a[0].l);
    char name[32];
    if (given && given[0]) snprintf(name, sizeof(name), "%.31s", given);
    else snprintf(name, sizeof(name), "Player%04d", (int)(now_ns() / 1000 % 10000));
    int limit = a[7].i;
    if (limit > 0 && limit < (int)sizeof(name)) name[limit] = 0;
    pthread_t t;
    char *copy = strdup(name);
    if (copy && pthread_create(&t, NULL, soft_input_run, copy) == 0) pthread_detach(t);
    else free(copy);
    return L(NULL);
}

// King's engine (further down, by per_game)
static jvalue king_anr_new(jobject self, const jvalue *a);
static jvalue king_anr_active(jobject self, const jvalue *a);
static jvalue king_anr_schedule(jobject self, const jvalue *a);
static jvalue king_cache_dir(jobject self, const jvalue *a);
static jvalue king_home_dir(jobject self, const jvalue *a);
static jvalue king_shared_dir(jobject self, const jvalue *a);
static jvalue king_language(jobject self, const jvalue *a);
static jvalue king_country(jobject self, const jvalue *a);
static jvalue king_version(jobject self, const jvalue *a);
static jvalue king_res_scale(jobject self, const jvalue *a);
static jvalue rbx_locale(jobject self, const jvalue *a);
static jvalue rbx_empty_string(jobject self, const jvalue *a);
static jvalue rbx_platform(jobject self, const jvalue *a);
static jvalue rbx_theme(jobject self, const jvalue *a);
static jvalue rbx_zero_long(jobject self, const jvalue *a);
static jvalue rbx_zero_int(jobject self, const jvalue *a);
static jvalue rbx_false(jobject self, const jvalue *a);
static jvalue rbx_process_ms(jobject self, const jvalue *a);

// forwards for the Roblox parameter objects (defined further down, used by methods[])
static jvalue rb_base_url(jobject self, const jvalue *a);
static jvalue rb_build_variant(jobject self, const jvalue *a);
static jvalue rb_user_agent(jobject self, const jvalue *a);
static jvalue rbx_platform_params(jobject self, const jvalue *a);
static jvalue rbx_device_params(jobject self, const jvalue *a);
static jvalue rbx_device_static_params(jobject self, const jvalue *a);

// ---- the signed-in account (memory only; never logged) -------------------------------------
static long long rbx_user_id;
static char rbx_user_name[96], rbx_user_display[96];
static pthread_mutex_t rbx_user_lock = PTHREAD_MUTEX_INITIALIZER;

// A JSON key compared ignoring case: the server sends "userId" and "userid" in different places.
static int rbx_key_is(const char *k, size_t kl, const char *want) {
    size_t wl = strlen(want);
    if (kl != wl) return 0;
    for (size_t i = 0; i < kl; i++) if (((k[i] >= 'A' && k[i] <= 'Z') ? k[i] + 32 : k[i]) != want[i]) return 0;
    return 1;
}

void rbx_session_mark(int logged_in); // gameactivity_host.c
void rbx_keyboard_open(long long handle, const char *initial); // gameactivity_host.c
void rbx_keyboard_hidden(void);       // gameactivity_host.c
void rbx_on_game_did_leave(void);     // gameactivity_host.c
void rbx_on_experience_start(void);   // gameactivity_host.c
static jvalue rbx_game_did_leave(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    rbx_on_game_did_leave();
    return V();
}
static jvalue rbx_experience_start(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    rbx_on_experience_start();
    return V();
}

// NativeHelper.gameActivity_onDidLogInReceived(String): the account as JSON. The id, the user
// name and the display name are kept in memory and never logged (the log would carry them).
static jvalue rbx_login_data(jobject self, const jvalue *a) {
    (void)self;
    const char *j = cstr(a[0].l);
    if (!j) return V();
    long long id = 0;
    char name[96] = "", disp[96] = "";
    for (const char *p = j; *p; p++) {
        if (*p != '"') continue;
        const char *k = ++p;
        while (*p && !(*p == '"' && p[-1] != '\\')) p++;
        size_t kl = (size_t)(p - k);
        const char *q = p + 1;
        while (*q == ' ') q++;
        if (*q != ':') continue; // (a string value, not a key)
        q++;
        while (*q == ' ') q++;
        if (*q == '"') {
            const char *vs = q + 1, *e = vs;
            while (*e && !(*e == '"' && e[-1] != '\\')) e++;
            size_t vl = (size_t)(e - vs);
            if (!name[0] && rbx_key_is(k, kl, "username"))
                snprintf(name, sizeof(name), "%.*s", (int)(vl < sizeof(name) - 1 ? vl : sizeof(name) - 1), vs);
            if (!disp[0] && rbx_key_is(k, kl, "displayname"))
                snprintf(disp, sizeof(disp), "%.*s", (int)(vl < sizeof(disp) - 1 ? vl : sizeof(disp) - 1), vs);
        } else if (*q >= '0' && *q <= '9') {
            if (rbx_key_is(k, kl, "userid") || rbx_key_is(k, kl, "id") || rbx_key_is(k, kl, "user_id"))
                id = strtoll(q, NULL, 10);
        }
    }
    pthread_mutex_lock(&rbx_user_lock);
    if (id) rbx_user_id = id;
    if (name[0]) snprintf(rbx_user_name, sizeof(rbx_user_name), "%s", name);
    if (disp[0]) snprintf(rbx_user_display, sizeof(rbx_user_display), "%s", disp);
    pthread_mutex_unlock(&rbx_user_lock);
    rbx_session_mark(1);
    droid_log("roblox: signed in (user id %s, name %s, display name %s; kept in memory)",
              id ? "found" : "not found", name[0] ? "found" : "not found", disp[0] ? "found" : "not found");
    memset(name, 0, sizeof(name));
    memset(disp, 0, sizeof(disp));
    return V();
}

// NativeHelper.gameActivity_onDidLogOutReceived(): the account is forgotten.
static jvalue rbx_logout_data(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    pthread_mutex_lock(&rbx_user_lock);
    const long long was = rbx_user_id;
    rbx_user_id = 0;
    rbx_user_name[0] = rbx_user_display[0] = 0;
    pthread_mutex_unlock(&rbx_user_lock);
    if (was) rbx_session_mark(0);
    droid_log("roblox: signed out (the account forgotten)");
    return V();
}

// NativeHelper.gameActivity_onFlagsFailed(): the flag fetch failed. Nothing to retry here; the
// answer is what lets the caller stop waiting for flags that are not coming.
static jvalue rbx_flags_failed(jobject self, const jvalue *a) { (void)self; (void)a; return V(); }

// NativeHelper.gameActivity_hideKeyboard() / showKeyboard(J, Z, [B, NativeTextBoxInfo)
static jvalue rbx_hide_keyboard(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    rbx_keyboard_hidden();
    return V();
}
static jvalue rbx_show_keyboard(jobject self, const jvalue *a) {
    (void)self;
    char initial[512] = "";
    if (a[2].l) {
        jsize n = jni->GetArrayLength(&jni, (jarray)a[2].l);
        jbyte *b = n > 0 ? jni->GetByteArrayElements(&jni, (jbyteArray)a[2].l, NULL) : NULL;
        if (b) {
            if (n > (jsize)sizeof(initial) - 1) n = (jsize)sizeof(initial) - 1;
            memcpy(initial, b, (size_t)n);
            initial[n] = 0;
            jni->ReleaseByteArrayElements(&jni, (jbyteArray)a[2].l, b, 2 /* JNI_ABORT */);
        }
    }
    rbx_keyboard_open((long long)a[0].j, initial);
    memset(initial, 0, sizeof(initial));
    return V();
}

// StartAppParams.surface(): the Surface the engine draws into (gameactivity_host.c made it).
void *gameactivity_surface_object(void); // gameactivity_host.c: the Surface it made
static jvalue rbx_surface(jobject self, const jvalue *a) {
    (void)self;
    (void)a;
    return L((jobject)gameactivity_surface_object());
}

static const jmeth methods[] = {
    // the on-screen keyboard
    { "com/unity3d/player/UnityPlayer", "showSoftInput", "(Ljava/lang/String;IZZZZLjava/lang/String;IZZ)V", soft_input },
    { "com/unity3d/player/UnityPlayer", "showSoftInput", "(Ljava/lang/String;IZZZZLjava/lang/String;IZ)V", soft_input },
    // the plugin library: Nekki's activity, its secure store
    { "com/unity3d/player/UnityPlayerActivity", "GetLibraryFolder", "()Ljava/lang/String;", nekki_lib_folder },
    { "com/nekki/keychainsecure/KeyChainSecureHelper", "readDecryptedString",
      "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", kc_read },
    { "com/nekki/keychainsecure/KeyChainSecureHelper", "writeEncryptedString",
      "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", kc_write },
    // the plugin library: Nekki's IdHelper
#define NID "com/nekki/unityplugins/IdHelperUnityApi"
    { NID, "GetFullID", "(Ljava/lang/String;)Ljava/lang/String;", device_id_answer },
    { NID, "GetAndroidID", "()Ljava/lang/String;", device_id_answer },
    { NID, "GetDeviceModel", "()Ljava/lang/String;", nekki_model },
    { NID, "GetBuildSerial", "()Ljava/lang/String;", nekki_serial },
    { NID, "GetMacAdress", "()Ljava/lang/String;", nekki_mac },
    // the plugin library, part 4 (Google's Tasks, small device answers)
#define TSK GMS_TASK
#define TL(x) "Lcom/google/android/gms/tasks/" x ";)Lcom/google/android/gms/tasks/Task;"
    { TSK, "addOnSuccessListener", "(" TL("OnSuccessListener"), task_on_success },
    { TSK, "addOnSuccessListener", "(Landroid/app/Activity;" TL("OnSuccessListener"), task_on_success },
    { TSK, "addOnSuccessListener", "(Ljava/util/concurrent/Executor;" TL("OnSuccessListener"), task_on_success },
    { TSK, "addOnFailureListener", "(" TL("OnFailureListener"), task_on_failure },
    { TSK, "addOnFailureListener", "(Landroid/app/Activity;" TL("OnFailureListener"), task_on_failure2 },
    { TSK, "addOnFailureListener", "(Ljava/util/concurrent/Executor;" TL("OnFailureListener"), task_on_failure2 },
    { TSK, "addOnCompleteListener", "(" TL("OnCompleteListener"), task_on_complete },
    { TSK, "addOnCompleteListener", "(Landroid/app/Activity;" TL("OnCompleteListener"), task_on_complete2 },
    { TSK, "addOnCompleteListener", "(Ljava/util/concurrent/Executor;" TL("OnCompleteListener"), task_on_complete2 },
    { TSK, "addOnCanceledListener", "(" TL("OnCanceledListener"), task_on_success },
#define PGC "com/google/android/gms/games/GamesSignInClient"
    { "com/google/android/gms/games/PlayGames", "getGamesSignInClient", "(Landroid/app/Activity;)Lcom/google/android/gms/games/GamesSignInClient;", pgs_client },
    { "com/google/android/gms/games/PlayGames", "getGamesSignInClient", "(Lcom.unity3d.player.UnityPlayerActivity;)Ljava/lang/Object;", pgs_client },
#define GAA "com/google/android/gms/common/GoogleApiAvailability"
    { GAA, "getInstance", "()L" GAA ";", integrity_manager_like_gaa },
    { GAA, "getInstance", "()Ljava/lang/Object;", integrity_manager_like_gaa },
    { NULL, "isGooglePlayServicesAvailable", "(Landroid/content/Context;)I", gms_available },
    { NULL, "isGooglePlayServicesAvailable", "(Landroid/content/Context;I)I", gms_available },
    { NULL, "isGooglePlayServicesAvailable", "(Lcom/unity3d/player/UnityPlayerActivity;)I", gms_available },
    { NULL, "isGooglePlayServicesAvailable", "(Lcom/unity3d/player/UnityPlayerActivity;I)I", gms_available },
    { NULL, "isUserResolvableError", "(I)Z", answer_false },
    { NULL, "getErrorString", "(I)Ljava/lang/String;", gms_error_text },
#define PIM "com/google/android/play/core/integrity/"
    { PIM "IntegrityManagerFactory", "createStandard", "(Landroid/content/Context;)L" PIM "StandardIntegrityManager;", integrity_manager },
    { PIM "IntegrityManagerFactory", "createStandard", "(Lcom/unity3d/player/UnityPlayerActivity;)Ljava/lang/Object;", integrity_manager },
    { PIM "IntegrityManagerFactory", "create", "(Landroid/content/Context;)L" PIM "IntegrityManager;", integrity_manager },
    { PIM "IntegrityManagerFactory", "create", "(Lcom/unity3d/player/UnityPlayerActivity;)Ljava/lang/Object;", integrity_manager },
    { NULL, "prepareIntegrityToken", "(L" PIM "StandardIntegrityManager$PrepareIntegrityTokenRequest;)Lcom/google/android/gms/tasks/Task;", pgs_task },
    { NULL, "prepareIntegrityToken", "(L" PIM "StandardIntegrityManager$PrepareIntegrityTokenRequest;)Ljava/lang/Object;", pgs_task },
    { NULL, "requestIntegrityToken", "(L" PIM "IntegrityTokenRequest;)Lcom/google/android/gms/tasks/Task;", pgs_task },
    { NULL, "requestIntegrityToken", "(L" PIM "IntegrityTokenRequest;)Ljava/lang/Object;", pgs_task },
    { PGC, "isAuthenticated", "()Lcom/google/android/gms/tasks/Task;", pgs_task },
    { PGC, "isAuthenticated", "()Ljava/lang/Object;", pgs_task },
    { PGC, "signIn", "()Lcom/google/android/gms/tasks/Task;", pgs_task },
    { PGC, "signIn", "()Ljava/lang/Object;", pgs_task },
    { PGC, "requestServerSideAccess", "(Ljava/lang/String;Z)Lcom/google/android/gms/tasks/Task;", pgs_task },
    { TSK, "isComplete", "()Z", answer_true }, { TSK, "isSuccessful", "()Z", answer_false },
    { TSK, "isCanceled", "()Z", answer_false }, { TSK, "getResult", "()Ljava/lang/Object;", answer_null },
    { TSK, "getException", "()Ljava/lang/Exception;", task_exception },
    { "com/sybo/analytics/ChipsetUtils", "GetChipsetName", "()Ljava/lang/String;", dev_chipset },
    { "com/sybo/nativeutils/NativeUtilsPlugin", "GetManufacturer", "()Ljava/lang/String;", dev_maker },
    { "com/dikra/diskutils/DiskUtils", "availableSpace", "(Z)I", disk_free_mb },
    { "com/dikra/diskutils/DiskUtils", "totalSpace", "(Z)I", disk_free_mb },
    // the plugin library, part 3: Nekki's SystemInfo (device info, Shadow Fight 2)
#define NSI "com/nekki/utils/system/SystemInfo"
    { NSI, "BBd", "()Ljava/lang/String;", si_board }, { NSI, "BBl", "()Ljava/lang/String;", si_bootloader },
    { NSI, "BBr", "()Ljava/lang/String;", si_brand }, { NSI, "BDv", "()Ljava/lang/String;", si_device },
    { NSI, "BFp", "()Ljava/lang/String;", si_fingerprint }, { NSI, "BHd", "()Ljava/lang/String;", si_device },
    { NSI, "BHs", "()Ljava/lang/String;", si_device }, { NSI, "BMd", "()Ljava/lang/String;", si_model },
    { NSI, "BMn", "()Ljava/lang/String;", si_maker }, { NSI, "BPr", "()Ljava/lang/String;", si_device },
    { NSI, "GetIPN", "()Ljava/lang/String;", play_store },
    { NSI, "dtP", "()Ljava/lang/String;", si_data_path }, { NSI, "extP", "()Ljava/lang/String;", si_ext_path },
    { NSI, "checkBPackageName", "(Ljava/lang/String;)Ljava/lang/String;", answer_empty_string },
    { NSI, "CheckLIForPack", "(Ljava/lang/String;)Z", answer_false },
    { NSI, "getDrDt", "(Ljava/lang/String;)Ljava/lang/String;", answer_null }, // a file that isn't there
    { NSI, "getGl", "()Ljava/lang/String;", si_gl_vendor }, { NSI, "getGlV", "()Ljava/lang/String;", si_gl_renderer },
    { NSI, "getGlVer", "()Ljava/lang/String;", si_gl_version }, { NSI, "getGlSVer", "()Ljava/lang/String;", si_gl_sl },
    { NSI, "getProp", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", si_prop_default },
    // the plugin library, part 2 (Firebase's C++ glue, Unity's asset packs, Google services)
#define FBC "com/google/firebase/app/internal/cpp/"
    { FBC "CppThreadDispatcherContext", "<init>", "(JJJ)V", fb_ctx_new },
    { FBC "CppThreadDispatcherContext", "acquireExecuteCancelLock", "()Z", answer_true },
    { FBC "CppThreadDispatcherContext", "releaseExecuteCancelLock", "()V", answer_void },
    { FBC "CppThreadDispatcherContext", "cancel", "()V", answer_void },
    { FBC "CppThreadDispatcher", "runOnMainThread",
      "(Landroid/app/Activity;Lcom/google/firebase/app/internal/cpp/CppThreadDispatcherContext;)V", fb_run_main },
    { FBC "CppThreadDispatcher", "runOnBackgroundThread",
      "(Lcom/google/firebase/app/internal/cpp/CppThreadDispatcherContext;)V", fb_run_background },
    { FBC "JniResultCallback", "<init>", "(Lcom/google/android/gms/tasks/Task;JJ)V", fb_result_new },
    { FBC "JniResultCallback", "cancel", "()V", answer_void },
    // Mortar's sound out (Fruit Ninja 2.x, Jetpack Joyride)
#define MAO "com/halfbrick/mortar/MortarAudioMixerOut"
    { MAO, "GetNativeSampleRate", "()I", mortar_rate },
    { MAO, "Create", "()L" MAO ";", mortar_create },
    { MAO, "Init", "(I)I", mortar_init },
    { MAO, "WriteData", "([S)V", mortar_write },
    { "com/halfbrick/mortar/HttpClient", "<init>", "()V", mortar_http_new },
    { "com/halfbrick/mortar/HttpClient", "HttpRequest", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[BJI)V",
      mortar_http_request },
    // Mortar's consent form (Google UMP): none to show, done (Jetpack Joyride Classic waits on it)
    { "com/halfbrick/mortar/ConsentManagementPlatform", "Done", "()Z", answer_true },
    { "com/halfbrick/mortar/HBSupport", "RequestHBID", "()V", mortar_request_hbid },
    { "com/google/firebase/auth/FirebaseAuth", "getCurrentUser", "()Lcom/google/firebase/auth/FirebaseUser;", fb_current_user },
    { "com/google/firebase/auth/internal/cpp/JniAuthStateListener", "<init>", "(J)V", fb_listener_new },
    { "com/google/firebase/auth/internal/cpp/JniIdTokenListener", "<init>", "(J)V", fb_token_listener_new },
    { "com/google/firebase/auth/FirebaseAuth", "addAuthStateListener", "(Lcom/google/firebase/auth/FirebaseAuth$AuthStateListener;)V",
      fb_add_auth_listener },
    { "com/google/firebase/auth/FirebaseAuth", "addIdTokenListener", "(Lcom/google/firebase/auth/FirebaseAuth$IdTokenListener;)V",
      fb_add_token_listener },
    // the notification permission (Android 13's prompt), asked every frame until it's true: handled
    { "com/halfbrick/mortar/NotificationPermission", "RequestNotificationPermission", "()Z", answer_true },
    { "com/halfbrick/mortar/GooglePlaySignIn", "SignIn", "(Landroid/app/Activity;)V", mortar_sign_in },
    { "com/halfbrick/mortar/GooglePlaySnapshotManager", "Open", "(Landroid/content/Context;Ljava/lang/String;Z)I",
      mortar_snapshot_open },
    { "com/halfbrick/mortar/GooglePlayAchievementsManager", "Load", "(Landroid/app/Activity;Z)I", mortar_achievements_load },
    { "com/halfbrick/mortar/GooglePlaySignIn", "SignInManually", "(Landroid/app/Activity;)V", mortar_sign_in_manually },
    { "com/halfbrick/mortar/KeyStore", "GetValue", "(Ljava/lang/String;)Ljava/lang/String;", mortar_ks_get },
    { "com/halfbrick/mortar/KeyStore", "SetValue", "(Ljava/lang/String;Ljava/lang/String;)Z", mortar_ks_set },
    // Firebase Remote Config: the game's own defaults, every Task finished well
    { FRC "FirebaseRemoteConfig", "getInstance", "()L" FRC "FirebaseRemoteConfig;", rc_instance },
    { FRC "FirebaseRemoteConfig", "getInstance", "(Lcom/google/firebase/FirebaseApp;)L" FRC "FirebaseRemoteConfig;", rc_instance },
#define IFS "com/imangi/imangiutilities/ImangiFileSystem"
    { IFS, "GetInternalPersistantDataPath", "()Ljava/lang/String;", ifs_data_path },
    { IFS, "GetExternalPersistantDataPath", "()Ljava/lang/String;", ifs_data_path },
    { IFS, "GetInternalFullPath", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", ifs_internal_full },
    { IFS, "GetExternalFullPath", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", ifs_external_full },
    { IFS, "SetFileProviderName", "(Ljava/lang/String;)V", ifs_set_provider },
    { IFS, "GetFileProviderName", "()Ljava/lang/String;", ifs_get_provider },
    { "com/rovio/beacon/billing/GooglePlayBillingProvider", "<init>",
      "(Lcom/rovio/beacon/billing/GooglePlayBillingListener;)V", rovio_billing_new },
    { ST_CLASS, "<init>", "(I)V", st_new },
    { ST_CLASS, "setOnFrameAvailableListener", "(Landroid/graphics/SurfaceTexture$OnFrameAvailableListener;)V", st_listener },
    { ST_CLASS, "setOnFrameAvailableListener",
      "(Landroid/graphics/SurfaceTexture$OnFrameAvailableListener;Landroid/os/Handler;)V", st_listener },
    { ST_CLASS, "updateTexImage", "()V", st_update },
    { ST_CLASS, "getTransformMatrix", "([F)V", st_matrix },
    { ST_CLASS, "getTimestamp", "()J", st_timestamp },
    { ST_CLASS, "release", "()V", st_nothing },
    { "android/view/Surface", "<init>", "(Landroid/graphics/SurfaceTexture;)V", surface_new },
    { "com/unity3d/player/UnityPlayer", "showVideoPlayer", "(Ljava/lang/String;IIIZII)Z", unity_show_video },
    { "com/sega/gamelib/SLGlobal", "GetAndroidID", "()Ljava/lang/String;", sega_android_id },
    { "com/scopely/unity/AndroidNativeInfo", "getNativeProperties", "(Landroid/app/Activity;)[Ljava/lang/String;", scopely_native_properties },
    { "com/scopely/core/AndroidProvidersNativeLayer", "getIsEmulator", "(Lcom/scopely/core/OnIsEmulatorListener;)V", scopely_is_emulator },
    { "com/scopely/core/AndroidProvidersNativeLayer", "getGoogleAdvertisingInfo", "(Lcom/scopely/core/OnGoogleAdvertisingInfoListener;)V", scopely_ad_info },
    { "com/scopely/core/AndroidProvidersNativeLayer", "getAppSetId", "(Lcom/scopely/core/OnAppSetIdListener;)V", scopely_app_set_id },
    { "com/scopely/unity/UnitySupport", "updateAdvertisingIdInfo", "(Lcom/scopely/unity/UnitySupport$AdvertisingIdInfoCallback;)V", scopely_ad_result },
    { "com/scopely/unity/AndroidNativeInfo", "getNativeProperties", "(Lcom/unity3d/player/UnityPlayerActivity;)[Ljava/lang/String;", scopely_native_properties },
    { "com/sega/gamelib/SLGlobal", "GetAdvertisingID", "()Ljava/lang/String;", sega_ad_id },
    { "com/sega/gamelib/SLGlobal", "GetInternalStoragePath", "()Ljava/lang/String;", sega_storage },
    { "com/sega/gamelib/SLGlobal", "GetExternalStoragePath", "()Ljava/lang/String;", sega_storage },
    { "com/sega/gamelib/SLGlobal", "GetCurrentLocale", "()I", sega_locale },
    { "com/sega/gamelib/SLGlobal", "IsConnected", "()Z", sega_connected },
    { "hardlight/hlcore/HLUnityCore", "Unity_GetISO2CountryCode", "()Ljava/lang/String;", hl_country },
    { "hardlight/hlcore/HLUnityCore", "Unity_GetPixelsFromNativeUnitDistance", "(F)I", hl_dp_to_px },
#define HL_CMP "com/hardlight/hlcompliance/ConsentManagementPlatformGoogle"
    { HL_CMP, "Unity_CMPInitialise", "(Ljava/lang/String;Z)V", hl_cmp_init },
    { HL_CMP, "Unity_CMPRequestConsent", "(ZZ)V", hl_cmp_request },
    { HL_CMP, "Unity_CMPGetConsentStatus", "()I", hl_cmp_status },
    { HL_CMP, "Unity_CMPIsConsentFlowComplete", "()Z", hl_cmp_complete },
    { "hardlight/hlcore/HLUnityCore", "Unity_GetLanguageCode", "()Ljava/lang/String;", hl_language },
#define DIMPS "jp/co/dimps/trad/common/TRADRuntimePermissionController"
    { DIMPS, "ShowPermissionsDialog", "([Ljava/lang/String;Ljava/lang/String;)V", dimps_permissions },
    { DIMPS, "ShowPermissionsDialog", "(Ljava.lang.Object;Ljava/lang/String;)V", dimps_permissions }, // (from its C#: dots)
    { DIMPS, "ShowPermissionDialogFor11OrGreater", "(Ljava.lang.String;Ljava/lang/String;)V", dimps_permission_11 },
    { DIMPS, "ShowPermissionDialogFor11OrGreater", "(Ljava/lang/String;Ljava/lang/String;)V", dimps_permission_11 },
    { DIMPS, "GetPermissionResult", "([Ljava/lang/String;)I", dimps_zero },
    { "jp/co/dimps/safearea/SafeArea", "GetSafeInsetTop", "()I", dimps_zero },
    { "jp/co/dimps/safearea/SafeArea", "GetSafeInsetBottom", "()I", dimps_zero },
    { "com/unity3d/player/UnityPlayerActivity", "checkSelfPermission", "(Ljava/lang/String;)I", dimps_zero },
    { "com/unity3d/player/UnityPlayerActivity", "getView", "()Ljava/lang/Object;", unity_player_view },
#define GREE "net/gree/unitywebview/CWebViewPlugin"
    { GREE, "Init", "(Ljava/lang/String;ZZILjava/lang/String;I)V", gree_void },
    { GREE, "SetURLPattern", "(Ljava/lang/String;Ljava/lang/Object;Ljava/lang/Object;)Z", gree_true },
    { GREE, "LoadURL", "(Ljava/lang/String;)V", gree_load_url },
    { GREE, "EvaluateJS", "(Ljava/lang/String;)V", gree_eval_js },
    { GREE, "GetMessage", "()Ljava/lang/String;", gree_get_message },
    { GREE, "SetVisibility", "(Z)V", gree_void },
    { GREE, "SetMargins", "(IIII)V", gree_void },
    { GREE, "Destroy", "()V", gree_destroy },
#define NETEASE "com/netease/tools/Utility"
    { NETEASE, "GetFreeDiskSpace", "()J", uno_free_mb },
    { NETEASE, "GetFreeDiskSpace_Internal", "()J", uno_free_mb },
    { NETEASE, "LoadUUIDFromLocal", "()Ljava/lang/String;", uno_uuid_load },
    { NETEASE, "SaveUUIDToLocal", "(Ljava/lang/String;)V", uno_uuid_save },
    { NETEASE, "LoadAppOpenRecord", "()Ljava/lang/String;", uno_opened_load },
    { NETEASE, "SaveAppOpenRecord", "(Ljava/lang/String;)V", uno_opened_save },
    { NETEASE, "GetNativeCountryCode", "()Ljava/lang/String;", uno_country },
#define BOOM "com/sega/sonicboomandroid/plugin/"
    { BOOM "HLUtils", "GetCurrentLocale", "()I", boom_locale },
    { BOOM "HLUtils", "GetCurrentLocaleString", "()Ljava/lang/String;", boom_locale_text },
    { BOOM "HLUtils", "GetCurrentLanguageCode", "()Ljava/lang/String;", hl_language },
    { BOOM "HLUtils", "GetISOLocale_TwoDigit", "()Ljava/lang/String;", boom_country },
    { BOOM "BoomDeviceIdentifier", "GetBoomDeviceIdentifier", "()Ljava/lang/String;", boom_id_get },
    { BOOM "BoomDeviceIdentifier", "SetBoomDeviceIdentifier", "(Ljava/lang/String;)Z", boom_id_set },
    { "com/sega/gamelib/social/SLSocialInterface", "Authenticate", "()V", sega_gp_auth },
#define KC "com/king/core/"
    { KC "AppNotRespondingTaskProcessor", "<init>", "(J)V", king_anr_new },
    { KC "AppNotRespondingTaskProcessor", "setActive", "(Z)V", king_anr_active },
    { KC "AppNotRespondingTaskProcessor", "scheduleTaskOnUiThread", "()V", king_anr_schedule },
    { KC "FileSystem", "getCacheDirectory", "()Ljava/lang/String;", king_cache_dir },
    { KC "FileSystem", "getHomeDirectory", "()Ljava/lang/String;", king_home_dir },
    { KC "FileSystem", "getSharedDirectory", "()Ljava/lang/String;", king_shared_dir },
    { "com/king/abm/internal/DefaultFileSystem", "getDefaultAppDirectory", "(Landroid/app/Activity;)Ljava/lang/String;",
      king_home_dir }, // (null: its tracking files written to "/")
    { KC "DeviceLocale", "getLanguageCode", "()Ljava/lang/String;", king_language },
    { KC "DeviceLocale", "getCountryCode", "()Ljava/lang/String;", king_country },
    { KC "AndroidCallstackUtils", "getPackageVersionName", "(Landroid/content/Context;)Ljava/lang/String;", king_version },
    { "com/king/candycrushsaga/CandyCrushSagaActivity", "getDisplayResolutionScale", "()F", king_res_scale },
    // Roblox (libroblox.so asks the Java side at start-up: locale, signed-in user, process age)
#define RBXLOC "com/roblox/engine/jni/locale/NativeLocaleJavaInterface"
#define RBXUSR "com/roblox/engine/jni/user/NativeUserJavaInterface"
    { RBXLOC, "getLocale", "()Ljava/lang/String;", rbx_locale },
    { RBXLOC, "getRobloxLocale", "()Ljava/lang/String;", rbx_locale },
    { RBXLOC, "getGameLocale", "()Ljava/lang/String;", rbx_locale },
    { RBXUSR, "getUserId", "()J", rbx_zero_long },
    { RBXUSR, "getIsUnder13", "()Z", rbx_false },
    { RBXUSR, "getUsername", "()Ljava/lang/String;", rbx_empty_string },
    { RBXUSR, "getDisplayName", "()Ljava/lang/String;", rbx_empty_string },
    { RBXUSR, "getAlternateName", "()Ljava/lang/String;", rbx_empty_string },
    { RBXUSR, "getPlatformName", "()Ljava/lang/String;", rbx_platform },
    { RBXUSR, "getMembershipType", "()I", rbx_zero_int },
    { RBXUSR, "getHasRobloxSubscription", "()Z", rbx_false },
    { RBXUSR, "getTheme", "()Ljava/lang/String;", rbx_theme },
    { "com/roblox/universalapp/logging/LoggingProtocol", "getProcessTimestamp", "()J", rbx_process_ms },
    { "com/sega/gamelib/social/SLSocialInterface", "IsSignedIntoGooglePlay", "()Z", sega_gp_no },
    { "com/sega/gamelib/social/SLSocialInterface", "IsSigningIntoGooglePlay", "()Z", sega_gp_no },
    { "com/sega/gamelib/identifiers/DashServerIdentifier", "GetDashServerIdentifier", "(Ljava/lang/String;)Ljava/lang/String;", dash_id_get },
    { "com/sega/gamelib/identifiers/DashServerIdentifier", "SetDashServerIdentifier", "(Ljava/lang/String;Ljava/lang/String;)Z", dash_id_set },
    { "com/rovio/beacon/billing/GooglePlayBillingProvider", "initialize", "([Ljava/lang/String;[Ljava/lang/String;)V",
      rovio_billing_init },
#define IB_ALERT_SIG "(ILjava/lang/String;Ljava/lang/String;[Ljava/lang/String;IILjava/lang/String;)V"
#define IB_HTTP_SIG "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[BI)[B"
    { "android/app/NativeActivity", "showAlert", IB_ALERT_SIG, ib_show_alert },
    { "com/ib3port/game/GameActivity", "showAlert", IB_ALERT_SIG, ib_show_alert },
    { "com/ib2port/game/GameActivity", "showAlert", IB_ALERT_SIG, ib_show_alert },
    { "com/ib1port/game/GameActivity", "showAlert", IB_ALERT_SIG, ib_show_alert },
    { "android/app/NativeActivity", "httpRequest", IB_HTTP_SIG, ib_http },
    { "com/ib3port/game/GameActivity", "httpRequest", IB_HTTP_SIG, ib_http },
    { "com/ib2port/game/GameActivity", "httpRequest", IB_HTTP_SIG, ib_http },
    { "com/ib1port/game/GameActivity", "httpRequest", IB_HTTP_SIG, ib_http },
#define P31 "com/prime31/EtceteraPlugin"
    { P31, "instance", "()L" P31 ";", p31_instance },
    { P31, "instance", "()Ljava/lang/Object;", p31_instance },
    { P31, "showAlert", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", p31_show_alert },
    { P31, "showAlertPrompt", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
      p31_show_prompt },
    { P31, "showToast", "(Ljava/lang/String;Z)V", p31_nothing },
    { P31, "showProgressDialog", "(Ljava/lang/String;Ljava/lang/String;)V", p31_nothing },
    { P31, "hideProgressDialog", "()V", p31_nothing },
    { P31, "resetAskForReview", "()V", p31_nothing },
    { P31, "askForReview", "(IIILjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", p31_nothing },
    { P31, "askForReviewNow", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", p31_nothing },
    { "com/imangi/imangiutilities/ImangiXLSHelper", "Parse", "(Ljava/lang/String;)V", xls_parse },
    { "com/imangi/imangiutilities/ImangiXLSHelper", "ParseList", "(Ljava/lang/String;)V", xls_parse_list },
    { "com/google/firebase/analytics/FirebaseAnalytics", "getAppInstanceId", "()L" GMS_TASK_CLASS ";", fa_app_instance_id },
    { FRC "FirebaseRemoteConfig", "ensureInitialized", "()L" GMS_TASK_CLASS ";", rc_task_info },
    { FRC "FirebaseRemoteConfig", "activate", "()L" GMS_TASK_CLASS ";", rc_task_false },
    { FRC "FirebaseRemoteConfig", "fetchAndActivate", "()L" GMS_TASK_CLASS ";", rc_fetch_activate },
    { FRC "FirebaseRemoteConfig", "fetch", "()L" GMS_TASK_CLASS ";", rc_fetch },
    { FRC "FirebaseRemoteConfig", "fetch", "(J)L" GMS_TASK_CLASS ";", rc_fetch },
    { FRC "FirebaseRemoteConfig", "setDefaultsAsync", "(I)L" GMS_TASK_CLASS ";", rc_defaults_res },
    { FRC "FirebaseRemoteConfig", "setDefaultsAsync", "(Ljava/util/Map;)L" GMS_TASK_CLASS ";", rc_set_defaults },
    { FRC "FirebaseRemoteConfig", "setConfigSettingsAsync", "(L" FRC "FirebaseRemoteConfigSettings;)L" GMS_TASK_CLASS ";", rc_task_void },
    { FRC "FirebaseRemoteConfig", "reset", "()L" GMS_TASK_CLASS ";", rc_task_void },
    { FRC "FirebaseRemoteConfig", "getValue", "(Ljava/lang/String;)L" FRC "FirebaseRemoteConfigValue;", rc_get_value },
    { FRC "FirebaseRemoteConfig", "getString", "(Ljava/lang/String;)Ljava/lang/String;", rc_get_string },
    { FRC "FirebaseRemoteConfig", "getBoolean", "(Ljava/lang/String;)Z", rc_get_bool },
    { FRC "FirebaseRemoteConfig", "getLong", "(Ljava/lang/String;)J", rc_get_long },
    { FRC "FirebaseRemoteConfig", "getDouble", "(Ljava/lang/String;)D", rc_get_double },
    { FRC "FirebaseRemoteConfig", "getAll", "()Ljava/util/Map;", rc_get_all },
    { FRC "FirebaseRemoteConfig", "getKeysByPrefix", "(Ljava/lang/String;)Ljava/util/Set;", rc_keys },
    { FRC "FirebaseRemoteConfig", "getInfo", "()L" FRC "FirebaseRemoteConfigInfo;", rc_info },
    { FRC "FirebaseRemoteConfig", "addOnConfigUpdateListener",
      "(L" FRC "ConfigUpdateListener;)L" FRC "ConfigUpdateListenerRegistration;", rc_registration },
    { FRC "ConfigUpdateListenerRegistration", "remove", "()V", answer_void },
    { FRC "internal/cpp/JniConfigUpdateListener", "<init>", "(J)V", rc_registration },
    { FRC "FirebaseRemoteConfigValue", "asString", "()Ljava/lang/String;", rc_v_string },
    { FRC "FirebaseRemoteConfigValue", "asBoolean", "()Z", rc_v_bool },
    { FRC "FirebaseRemoteConfigValue", "asLong", "()J", rc_v_long },
    { FRC "FirebaseRemoteConfigValue", "asDouble", "()D", rc_v_double },
    { FRC "FirebaseRemoteConfigValue", "asByteArray", "()[B", rc_v_bytes },
    { FRC "FirebaseRemoteConfigValue", "getSource", "()I", rc_v_source },
    { FRC "FirebaseRemoteConfigInfo", "getLastFetchStatus", "()I", rc_fetch_status },
    { FRC "FirebaseRemoteConfigInfo", "getFetchTimeMillis", "()J", rc_fetch_time },
    { FRC "FirebaseRemoteConfigInfo", "getConfigSettings", "()L" FRC "FirebaseRemoteConfigSettings;", rc_settings },
    { FRC "FirebaseRemoteConfigSettings", "getFetchTimeoutInSeconds", "()J", rc_timeout },
    { FRC "FirebaseRemoteConfigSettings", "getMinimumFetchIntervalInSeconds", "()J", rc_interval },
    { FRC "FirebaseRemoteConfigSettings$Builder", "<init>", "()V", rc_settings },
    { FRC "FirebaseRemoteConfigSettings$Builder", "setFetchTimeoutInSeconds", "(J)L" FRC "FirebaseRemoteConfigSettings$Builder;", rc_builder },
    { FRC "FirebaseRemoteConfigSettings$Builder", "setMinimumFetchIntervalInSeconds", "(J)L" FRC "FirebaseRemoteConfigSettings$Builder;", rc_builder },
    { FRC "FirebaseRemoteConfigSettings$Builder", "build", "()L" FRC "FirebaseRemoteConfigSettings;", rc_settings },
    { FBC "GoogleApiAvailabilityHelper", "makeGooglePlayServicesAvailable", "(Landroid/app/Activity;)Z", answer_false },
    { FBC "GoogleApiAvailabilityHelper", "stopCallbacks", "()V", answer_void },
    { FBC "Log", "shutdown", "()V", answer_void },
    // Unity's Play Asset Delivery: no Play Core here; install-time packs are split APKs it reads
    { "com/unity3d/player/PlayAssetDeliveryUnityWrapper", "playCoreApiMissing", "()Z", answer_true },
    // the plugin library, part 1 (lists, maps, boxes, dates, exceptions, Bundle, Intent, Uri)
#define LST "java/util/List"
#define MAP "java/util/Map"
    { "java/util/ArrayList", "<init>", "()V", l_new }, { "java/util/ArrayList", "<init>", "(I)V", l_new },
    { "java/util/LinkedList", "<init>", "()V", l_new },
    { LST, "add", "(Ljava/lang/Object;)Z", l_add }, { LST, "add", "(ILjava/lang/Object;)V", l_add_at },
    { LST, "get", "(I)Ljava/lang/Object;", l_get }, { LST, "set", "(ILjava/lang/Object;)Ljava/lang/Object;", l_set },
    { LST, "remove", "(I)Ljava/lang/Object;", l_remove_at }, { LST, "size", "()I", l_size },
    { LST, "isEmpty", "()Z", l_is_empty }, { LST, "clear", "()V", l_clear },
    { LST, "contains", "(Ljava/lang/Object;)Z", l_contains }, { LST, "toArray", "()[Ljava/lang/Object;", l_to_array },
    { LST, "iterator", "()Ljava/util/Iterator;", l_iterator },
    { "java/util/Collection", "iterator", "()Ljava/util/Iterator;", l_iterator },
    { "java/util/Collection", "size", "()I", l_size },
    { "java/util/HashMap", "<init>", "()V", m_new }, { "java/util/HashMap", "<init>", "(I)V", m_new },
    { "java/util/LinkedHashMap", "<init>", "()V", m_new }, { "java/util/TreeMap", "<init>", "()V", m_new },
    { MAP, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", m_put },
    { MAP, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", m_get },
    { MAP, "containsKey", "(Ljava/lang/Object;)Z", m_contains },
    { MAP, "remove", "(Ljava/lang/Object;)Ljava/lang/Object;", m_remove },
    { MAP, "size", "()I", l_size }, { MAP, "isEmpty", "()Z", l_is_empty }, { MAP, "clear", "()V", l_clear },
    { MAP, "keySet", "()Ljava/util/Set;", m_key_set }, { MAP, "values", "()Ljava/util/Collection;", m_values },
    { "java/lang/Byte", "<init>", "(B)V", box_b }, { "java/lang/Byte", "valueOf", "(B)Ljava/lang/Byte;", box_b },
    { "java/lang/Short", "<init>", "(S)V", box_s }, { "java/lang/Short", "valueOf", "(S)Ljava/lang/Short;", box_s },
    { "java/lang/Character", "<init>", "(C)V", box_c }, { "java/lang/Character", "valueOf", "(C)Ljava/lang/Character;", box_c },
    { "java/lang/Byte", "byteValue", "()B", unbox_b }, { "java/lang/Short", "shortValue", "()S", unbox_s },
    { "java/lang/Character", "charValue", "()C", unbox_c }, { "java/lang/Double", "doubleValue", "()D", unbox_d },
    { "java/lang/Number", "intValue", "()I", box_int }, { "java/lang/Number", "longValue", "()J", box_long },
    { "java/lang/Number", "doubleValue", "()D", unbox_d },
    { "java/lang/Integer", "toString", "()Ljava/lang/String;", box_to_string },
    { "java/lang/Long", "toString", "()Ljava/lang/String;", box_to_string },
    { "java/lang/Double", "toString", "()Ljava/lang/String;", box_to_string },
    { "java/lang/Float", "toString", "()Ljava/lang/String;", box_to_string },
    { "java/util/Date", "<init>", "()V", date_now }, { "java/util/Date", "<init>", "(J)V", date_at },
    { "java/util/Date", "getTime", "()J", date_time },
    { "java/lang/System", "identityHashCode", "(Ljava/lang/Object;)I", identity_hash },
    { "java/lang/Exception", "<init>", "(Ljava/lang/String;)V", exc_new },
    { "java/lang/Throwable", "<init>", "(Ljava/lang/String;)V", exc_new },
    { "java/lang/RuntimeException", "<init>", "(Ljava/lang/String;)V", exc_new },
    { "java/lang/Throwable", "getMessage", "()Ljava/lang/String;", exc_message },
    { "java/lang/Throwable", "getLocalizedMessage", "()Ljava/lang/String;", exc_message },
    { "java/lang/Throwable", "setStackTrace", "([Ljava/lang/StackTraceElement;)V", answer_void },
#define BND "android/os/Bundle"
    { BND, "<init>", "()V", bundle_new }, { BND, "<init>", "(Landroid/os/Bundle;)V", bundle_copy },
    { BND, "putString", "(Ljava/lang/String;Ljava/lang/String;)V", b_put_obj },
    { BND, "putInt", "(Ljava/lang/String;I)V", b_put_i }, { BND, "putLong", "(Ljava/lang/String;J)V", b_put_j },
    { BND, "putBoolean", "(Ljava/lang/String;Z)V", b_put_z }, { BND, "putFloat", "(Ljava/lang/String;F)V", b_put_f },
    { BND, "putDouble", "(Ljava/lang/String;D)V", b_put_d },
    { BND, "putBundle", "(Ljava/lang/String;Landroid/os/Bundle;)V", b_put_obj },
    { BND, "putParcelable", "(Ljava/lang/String;Landroid/os/Parcelable;)V", b_put_obj },
    { BND, "putParcelableArrayList", "(Ljava/lang/String;Ljava/util/ArrayList;)V", b_put_obj },
    { BND, "putStringArray", "(Ljava/lang/String;[Ljava/lang/String;)V", b_put_obj },
    { BND, "putSerializable", "(Ljava/lang/String;Ljava/io/Serializable;)V", b_put_obj },
    { BND, "putAll", "(Landroid/os/Bundle;)V", b_put_all },
    { BND, "getString", "(Ljava/lang/String;)Ljava/lang/String;", b_get_str },
    { BND, "getString", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", b_get_str_or },
    { BND, "getInt", "(Ljava/lang/String;)I", b_get_i }, { BND, "getInt", "(Ljava/lang/String;I)I", b_get_i_or },
    { BND, "getLong", "(Ljava/lang/String;)J", b_get_j }, { BND, "getLong", "(Ljava/lang/String;J)J", b_get_j_or },
    { BND, "getBoolean", "(Ljava/lang/String;)Z", b_get_z }, { BND, "getBoolean", "(Ljava/lang/String;Z)Z", b_get_z_or },
    { BND, "getFloat", "(Ljava/lang/String;)F", b_get_f }, { BND, "getDouble", "(Ljava/lang/String;)D", b_get_d },
    { BND, "getBundle", "(Ljava/lang/String;)Landroid/os/Bundle;", b_get_obj },
    { BND, "get", "(Ljava/lang/String;)Ljava/lang/Object;", b_get_obj },
    { BND, "containsKey", "(Ljava/lang/String;)Z", m_contains }, { BND, "remove", "(Ljava/lang/String;)V", m_remove },
    { BND, "keySet", "()Ljava/util/Set;", m_key_set }, { BND, "size", "()I", l_size },
    { BND, "isEmpty", "()Z", l_is_empty }, { BND, "clear", "()V", l_clear },
#define INT "android/content/Intent"
    { INT, "<init>", "()V", intent_new }, { INT, "<init>", "(Ljava/lang/String;)V", intent_new_action },
    { INT, "<init>", "(Landroid/content/Context;Ljava/lang/Class;)V", intent_new },
    { INT, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V", intent_new_action },
    { INT, "setAction", "(Ljava/lang/String;)Landroid/content/Intent;", intent_set_action },
    { INT, "getAction", "()Ljava/lang/String;", intent_action },
    { INT, "setData", "(Landroid/net/Uri;)Landroid/content/Intent;", intent_set_data },
    { INT, "getData", "()Landroid/net/Uri;", intent_data },
    { INT, "setFlags", "(I)Landroid/content/Intent;", intent_flags }, { INT, "addFlags", "(I)Landroid/content/Intent;", intent_flags },
    { INT, "getFlags", "()I", intent_get_flags },
    { INT, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;", intent_self },
    { INT, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;", intent_self },
    { INT, "setClass", "(Landroid/content/Context;Ljava/lang/Class;)Landroid/content/Intent;", intent_self },
    { INT, "putExtra", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;", i_put_obj },
    { INT, "putExtra", "(Ljava/lang/String;I)Landroid/content/Intent;", i_put_i },
    { INT, "putExtra", "(Ljava/lang/String;J)Landroid/content/Intent;", i_put_j },
    { INT, "putExtra", "(Ljava/lang/String;Z)Landroid/content/Intent;", i_put_z },
    { INT, "putExtra", "(Ljava/lang/String;F)Landroid/content/Intent;", i_put_f },
    { INT, "putExtra", "(Ljava/lang/String;Landroid/os/Bundle;)Landroid/content/Intent;", i_put_obj },
    { INT, "putExtra", "(Ljava/lang/String;Landroid/os/Parcelable;)Landroid/content/Intent;", i_put_obj },
    { INT, "putExtras", "(Landroid/os/Bundle;)Landroid/content/Intent;", intent_self },
    { INT, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;", b_get_str },
    { INT, "getIntExtra", "(Ljava/lang/String;I)I", b_get_i_or },
    { INT, "getLongExtra", "(Ljava/lang/String;J)J", b_get_j_or },
    { INT, "getBooleanExtra", "(Ljava/lang/String;Z)Z", b_get_z_or },
    { INT, "hasExtra", "(Ljava/lang/String;)Z", m_contains },
    { INT, "getExtras", "()Landroid/os/Bundle;", i_extras },
    { "android/net/Uri", "parse", "(Ljava/lang/String;)Landroid/net/Uri;", uri_parse },
    { "android/net/Uri", "toString", "()Ljava/lang/String;", uri_to_string },
    { "android/net/Uri", "getScheme", "()Ljava/lang/String;", uri_scheme },
    { "android/net/Uri", "getHost", "()Ljava/lang/String;", uri_host },
    { "android/net/Uri", "getPath", "()Ljava/lang/String;", uri_path },
    { "android/net/Uri", "getQueryParameter", "(Ljava/lang/String;)Ljava/lang/String;", uri_query_param },
    { "java/lang/Class", "isArray", "()Z", answer_false },
    { "org/fmod/FMODAudioDevice", "<init>", "()V", fmod_new },
    { "org/fmod/FMODAudioDevice", "start", "()V", fmod_start },
    { "org/fmod/FMODAudioDevice", "stop", "()V", fmod_stop },
    { "org/fmod/FMODAudioDevice", "close", "()V", fmod_stop },
    { "org/fmod/FMODAudioDevice", "isRunning", "()Z", fmod_is_running },
    { "org/fmod/FMODAudioDevice", "startAudioRecord", "(III)I", fmod_no_record },
    { "org/fmod/FMODAudioDevice", "stopAudioRecord", "()V", fmod_stop_record },
    { ME, "getAction", "()I", me_action },
    { ME, "getActionMasked", "()I", me_action_masked },
    { ME, "getActionIndex", "()I", me_action_index },
    { ME, "getPointerCount", "()I", me_count },
    { ME, "getPointerId", "(I)I", me_pointer_id },
    { ME, "findPointerIndex", "(I)I", me_find_pointer },
    { ME, "getX", "()F", me_x0 },
    { ME, "getY", "()F", me_y0 },
    { ME, "getRawX", "()F", me_x0 },
    { ME, "getRawY", "()F", me_y0 },
    { ME, "getX", "(I)F", me_x },
    { ME, "getY", "(I)F", me_y },
    { ME, "getRawX", "(I)F", me_x },
    { ME, "getRawY", "(I)F", me_y },
    { ME, "getAxisValue", "(I)F", me_axis0 },
    { ME, "getAxisValue", "(II)F", me_axis },
    { ME, "getPressure", "()F", me_pressure0 },
    { ME, "getPressure", "(I)F", me_pressure },
    { ME, "getSize", "(I)F", me_size },
    { ME, "getTouchMajor", "(I)F", me_touch_major },
    { ME, "getTouchMinor", "(I)F", me_touch_major },
    { ME, "getOrientation", "(I)F", me_orientation },
    { ME, "getToolType", "(I)I", me_tool },
    { ME, "getButtonState", "()I", me_buttons },
    { ME, "getHistorySize", "()I", ie_zero },
    { ME, "getFlags", "()I", ie_zero },
    { ME, "getEdgeFlags", "()I", ie_zero },
    { ME, "getMetaState", "()I", ie_zero },
    { ME, "getDownTime", "()J", ie_down_time },
    { ME, "obtain", "(L" ME ";)L" ME ";", me_obtain },
    { ME, "recycle", "()V", ie_void },
    { KE, "getAction", "()I", ke_action },
    { KE, "getKeyCode", "()I", ke_keycode },
    { KE, "getRepeatCount", "()I", ke_repeat },
    { KE, "getMetaState", "()I", ke_meta },
    { KE, "getUnicodeChar", "()I", ke_unicode },
    { KE, "getUnicodeChar", "(I)I", ke_unicode },
    { KE, "getScanCode", "()I", ie_zero },
    { KE, "getFlags", "()I", ie_zero },
    { KE, "getDownTime", "()J", ie_down_time },
    { KE, "getKeyCharacterMap", "()Landroid/view/KeyCharacterMap;", ke_char_map },
    { "android/view/KeyCharacterMap", "get", "(II)I", ie_zero },
    { "android/view/InputEvent", "getSource", "()I", ie_source },
    { "android/view/InputEvent", "getDeviceId", "()I", ie_device_id },
    { "android/view/InputEvent", "getEventTime", "()J", ie_time },
    { "android/view/InputEvent", "getEventTimeNanos", "()J", ie_time_nanos },
    { "android/view/InputEvent", "isFromSource", "(I)Z", ie_from_source },
    { "android/view/InputEvent", "getDevice", "()L" ID ";", ie_device },
    { ME, "getSource", "()I", ie_source },
    { ME, "getDeviceId", "()I", ie_device_id },
    { ME, "getEventTime", "()J", ie_time },
    { ME, "isFromSource", "(I)Z", ie_from_source },
    { ME, "getDevice", "()L" ID ";", ie_device },
    { KE, "getSource", "()I", ie_source },
    { KE, "getDeviceId", "()I", ie_device_id },
    { KE, "getEventTime", "()J", ie_time },
    { KE, "isFromSource", "(I)Z", ie_from_source },
    { KE, "getDevice", "()L" ID ";", ie_device },
    { ID, "getDeviceIds", "()[I", id_ids },
    { ID, "getDevice", "(I)L" ID ";", id_get },
    { ID, "getId", "()I", id_id },
    { ID, "getName", "()Ljava/lang/String;", id_name },
    { ID, "getDescriptor", "()Ljava/lang/String;", id_descriptor },
    { ID, "getVendorId", "()I", id_vendor },
    { ID, "getProductId", "()I", id_product },
    { ID, "getSources", "()I", id_sources },
    { ID, "supportsSource", "(I)Z", id_supports },
    { ID, "getKeyboardType", "()I", id_keyboard },
    { ID, "isVirtual", "()Z", id_false },
    { ID, "isExternal", "()Z", id_true },
    { ID, "isEnabled", "()Z", id_true },
    { ID, "getControllerNumber", "()I", id_controller },
    { ID, "getMotionRanges", "()Ljava/util/List;", id_ranges },
    { ID, "hasKeys", "([I)[Z", id_has_keys },
    { ID, "getMotionRange", "(I)L" MR ";", id_range },
    { ID, "getMotionRange", "(II)L" MR ";", id_range },
    { MR, "getAxis", "()I", mr_axis },
    { MR, "getMin", "()F", mr_min },
    { MR, "getMax", "()F", mr_max },
    { MR, "getRange", "()F", mr_range },
    { MR, "getFlat", "()F", mr_flat },
    { MR, "getFuzz", "()F", mr_zero_f },
    { MR, "getResolution", "()F", mr_zero_f },
    { MR, "getSource", "()I", mr_source },
    { "java/lang/ClassLoader", "findLibrary", "(Ljava/lang/String;)Ljava/lang/String;", cl_find_library },
    { NULL, "getClass", "()Ljava/lang/Class;", get_class },
    // C#'s AndroidJavaObject asks with an Object answer (Call<AndroidJavaObject>("getClass")):
    // Unity builds a call's signature from each argument's getClass().getName()
    { NULL, "getClass", "()Ljava/lang/Object;", get_class },
    { "android/os/Environment", "getExternalStorageState", "()Ljava/lang/String;", storage_mounted },
    { "com/epicgames/ue4/GameActivity", "getPackageName", "()Ljava/lang/String;", ctx_package_name },
    { "com/epicgames/ue4/GameActivity", "getPackageManager", "()Landroid/content/pm/PackageManager;", pm_object },
    { "com/epicgames/ue4/GameActivity", "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;", ai_object },
    { "com/epicgames/ue4/PackageManager", "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;", pi_object },
    { "com/epicgames/ue4/PackageManager", "getApplicationInfo", "(Ljava/lang/String;I)Landroid/content/pm/ApplicationInfo;", ai_object },
    // Easy Anti-Cheat's inventory: it lists every package the device has (looking for root
    // managers, emulators, cheat tools) and reads each one's name, uid and signer. FalsoJNI had no
    // getInstalledPackages, so it got an empty object and its check ran on nothing at all - the one
    // thing no phone does (a Redmi 24049RN28L lists ~300 packages there).
    { "com/epicgames/ue4/PackageManager", "getInstalledPackages", "(I)Ljava/util/List;", pm_installed },
    { NULL, "getInstalledPackages", "(I)Ljava/util/List;", pm_installed },
    { NULL, "getPackagesForUid", "(I)[Ljava/lang/String;", pm_for_uid },
    { "com/epicgames/ue4/PackageInfo", "getLongVersionCode", "()J", pi_long_version },
    { NULL, "getLongVersionCode", "()J", pi_long_version },
    { "com/epicgames/ue4/GameActivity", "getVersionCode", "()I", ctx_version_code },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_GetMetaDataString", "(Ljava/lang/String;)Ljava/lang/String;", ue_meta_string },
    { NULL, "AndroidThunkJava_Fortnite_GetMarketSource", "()I", ue_market_source },
    { NULL, "AndroidThunkJava_Fortnite_GetInstalledStores", "()I", ue_installed_stores },
    { NULL, "AndroidThunkJava_Fortnite_IGPI", "()Z", ue_igpi },
    { NULL, "AndroidThunkJava_AppsFlyer_GetAppsFlyerId", "()Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_ClipboardPaste", "()Ljava/lang/String;", ue_clipboard_paste },
    { NULL, "AndroidThunkJava_ClipboardCopy", "(Ljava/lang/String;)V", answer_void },
    { NULL, "AndroidThunkJava_Firebase_GetToken", "()Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_Firebase_EnableFirebaseAutoInit", "(Z)V", answer_void },
    { NULL, "AndroidThunkJava_Fortnite_IsNotificationPermssionDialogActive", "()Z", ue_false_val },
    { NULL, "AndroidThunkJava_GetCacheDir", "()Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_GetDeviceOrientation", "()I", ue_orientation },
    { NULL, "AndroidThunkJava_GetInstallReferrer", "()Ljava/lang/String;", ue_referrer },
    { NULL, "AndroidThunkJava_GetIntentDataAsString", "()Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_GetIntentExtrasString", "(Ljava/lang/String;)Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_GetIntentExtrasInt", "(Ljava/lang/String;)I", ue_int_zero },
    { NULL, "AndroidThunkJava_GetIntentExtrasBoolean", "(Ljava/lang/String;)Z", ue_false_val },
    { NULL, "AndroidThunkJava_HasIntentExtrasKey", "(Ljava/lang/String;)Z", ue_false_val },
    { NULL, "AndroidThunkJava_GetMetaDataFloat", "(Ljava/lang/String;)F", ue_float_zero },
    { NULL, "AndroidThunkJava_GetMetaDataLong", "(Ljava/lang/String;)J", ue_long_zero },
    { NULL, "AndroidThunkJava_GetSharedPreferenceString", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", ue_pref_str },
    { NULL, "AndroidThunkJava_GetSharedPreferenceInt", "(Ljava/lang/String;Ljava/lang/String;I)I", ue_pref_int },
    { NULL, "AndroidThunkJava_GetSharedPreferenceBoolean", "(Ljava/lang/String;Ljava/lang/String;Z)Z", ue_pref_bool },
    { NULL, "AndroidThunkJava_HasSharedPreference", "(Ljava/lang/String;Ljava/lang/String;)Z", ue_false_val },
    { NULL, "AndroidThunkJava_DeleteSharedPreference", "(Ljava/lang/String;Ljava/lang/String;)V", answer_void },
    { NULL, "AndroidThunkJava_DeleteSharedPreferenceGroup", "(Ljava/lang/String;)V", answer_void },
    { NULL, "AndroidThunkJava_GetTimeZoneId", "()Ljava/lang/String;", ue_timezone },
    { NULL, "AndroidThunkJava_DisableScreenCapture", "(Z)V", answer_void },
    { NULL, "AndroidThunkJava_EnableMotion", "(Z)V", answer_void },
    { NULL, "AndroidThunkJava_GetAssetManager", "()Landroid/content/res/AssetManager;", ue_null_val },
    { NULL, "AndroidThunkJava_GetInputDeviceInfo", "(I)Lcom/epicgames/unreal/GameActivity$InputDeviceInfo;", ue_input_device_info },
    { NULL, "AndroidThunkJava_ShowAdBanner", "(Ljava/lang/String;Z)V", answer_void },
    { NULL, "AndroidThunkJava_HideAdBanner", "()V", answer_void },
    { NULL, "AndroidThunkJava_CloseAdBanner", "()V", answer_void },
    { NULL, "AndroidThunkJava_LoadInterstitialAd", "(Ljava/lang/String;)V", answer_void },
    { NULL, "AndroidThunkJava_IsInterstitialAdAvailable", "()Z", ue_false_val },
    { NULL, "AndroidThunkJava_ShowInterstitialAd", "()V", answer_void },
    { NULL, "AndroidThunkJava_RegisterForRemoteNotifications", "()V", answer_void },
    { NULL, "AndroidThunkJava_UnregisterForRemoteNotifications", "()V", answer_void },
    { NULL, "AndroidThunkJava_IsAllowedRemoteNotifications", "()Z", ue_true_noop },
    { NULL, "AndroidThunkJava_IsScreenCaptureDisabled", "()Z", ue_true_noop },
    { NULL, "AndroidThunkJava_IsOpenXRImmersiveHMDApplication", "()Z", ue_false_val },
    { NULL, "AndroidThunkJava_IsOculusMobileApplication", "()Z", ue_false_val },
    { NULL, "AndroidThunkJava_HasExtraIgnoreView", "()Z", ue_false_val },
    { NULL, "AndroidThunkJava_IapAcknowledgePurchase", "(Ljava/lang/String;)Z", ue_true_noop },
    { NULL, "AndroidThunkJava_IapConsumePurchase", "(Ljava/lang/String;)Z", ue_false_val },
    { NULL, "AndroidThunkJava_IapGetAvailableProducts", "()[Ljava/lang/String;", ue_null_val },
    { NULL, "AndroidThunkJava_IapGetExistingPurchases", "()[Ljava/lang/String;", ue_null_val },
    { NULL, "AndroidThunkJava_IapLaunchPurchaseFlow", "(Ljava/lang/String;Ljava/lang/String;)V", answer_void },
    { NULL, "AndroidThunkJava_IapQueryExistingPurchases", "()V", answer_void },
    { NULL, "AndroidThunkJava_GetAbnormalTerminationDispatchDir", "()Ljava/lang/String;", ue_abn_dir },
    { NULL, "AndroidThunkJava_GetAbnormalTerminationFilename", "()Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_GetAbnormalTerminationJVMFilename", "()Ljava/lang/String;", ue_str_empty },
    { NULL, "AndroidThunkJava_GetAbnormalTerminationRunningDir", "()Ljava/lang/String;", ue_abn_dir },
    { NULL, "AndroidThunkJava_GetAbnormalTerminationEarlyLog", "()Z", ue_false_val },
    { NULL, "AndroidThunkJava_GenerateExitReasonXML", "(ZII)I", ue_int_zero },
    { NULL, "AndroidThunkJava_updateRunningState", "(Ljava/lang/String;)V", answer_void },
    { NULL, "AndroidThunkJava_AreProgramServicesReady", "()Z", ue_pso_ready },
    { NULL, "AndroidThunkJava_HaveServicesFailed", "()Z", ue_pso_failed },
    { NULL, "AndroidThunkJava_StartRemoteProgramLink", "(IZZ)Z", ue_true_noop },
    { NULL, "AndroidThunkJava_StopRemoteProgramLink", "()V", answer_void },
    { NULL, "AndroidThunkJava_OGLRemoteProgramLink", "([BJLjava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)Lcom/epicgames/unreal/psoservices/PSOProgramServiceAccessor$JNIProgramLinkResponse;", ue_null_val },
    { NULL, "AndroidThunkJava_GetFontDirectory", "()Ljava/lang/String;", ue_fontdir },
    // los 7 ultimos que Roblox pide (el requestResponse es el que bloquea el envio)
    { "com/roblox/engine/jni/NativeQuoteInterface", "requestResponse", "([B)[B", rb_quote_response },
    { NULL, "requestResponse", "([B)[B", rb_quote_response },
    { "android/os/LocaleList", "size", "()I", rb_locale_size },
    { NULL, "size", "()I", rb_locale_size },
    { "com/google/androidgamesdk/GameActivity", "finish", "()V", rb_void },
    { NULL, "finish", "()V", rb_void },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onExperienceStart", "()V", rbx_experience_start },
    { NULL, "gameActivity_onExperienceStart", "()V", rbx_experience_start },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler$CppProxy", "<init>", "(J)V", rb_dialog_ctor },
    { NULL, "<init>", "(J)V", rb_dialog_ctor },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler", "isAvailable", "()Z", rb_true },
    { NULL, "isAvailable", "()Z", rb_true },
    { "org/fmod/FMOD", "getAssetManager", "()Landroid/content/res/AssetManager;", rb_fmod_assets },
    { NULL, "getAssetManager", "()Landroid/content/res/AssetManager;", rb_fmod_assets },

    // ---- Into the Dead 2: the Unity player's own loop, its folders, and the SDKs it drives ----
    // (every one answered "0 / null" from the stub; executeMainThreadJobs is the engine's main
    // thread pump, and without it the splash screen never goes away)
    { "com/unity3d/player/UnityPlayer", "executeMainThreadJobs", "()V", up_main_jobs },
    { "com/unity3d/player/UnityPlayer", "shouldSetGameState", "()Z", up_game_state },
    { "com/unity3d/player/UnityPlayer", "getNetworkProxySettings", "(Ljava/lang/String;)Ljava/lang/String;", up_network_proxy },
    { "com/unity3d/player/UnityPlayer", "isUaaLUseCase", "()Z", up_is_uaal },
    { "com/unity3d/player/UnityPlayer", "loadLibrary", "(Ljava/lang/String;)Z", up_load_lib },
    { "com/pikpok/Utilities", "GetExternalStoragePath", "(Lcom/unity3d/player/UnityPlayerActivity;)Ljava/lang/String;", pikpok_ext_path },
    { "com/pikpok/Utilities", "GetInternalStoragePath", "(Lcom/unity3d/player/UnityPlayerActivity;)Ljava/lang/String;", pikpok_int_path },

    // Into the Dead 2's load screen: these were "0 / null" and the game waited, unable to size
    // its window (its AssetBundleManager had already loaded and logged its definition).
    { "android/view/WindowManager", "getMaximumWindowMetrics", "()Landroid/view/WindowMetrics;", window_metrics },
    { "android/view/WindowMetrics", "getBounds", "()Landroid/graphics/Rect;", rect_obj },
    { "android/graphics/Rect", "width", "()I", view_rect_w },
    { "android/graphics/Rect", "height", "()I", view_rect_h },
    { "android/content/res/Configuration", "getLocales", "()Landroid/os/LocaleList;", locale_list },
    { "android/os/LocaleList", "get", "(I)Ljava/util/Locale;", locale_one },
    { "android/view/View", "setOnSystemUiVisibilityChangeListener", "(Landroid/view/View$OnSystemUiVisibilityChangeListener;)V", answer_void },
    { "android/view/View", "getSystemUiVisibility", "()I", view_int_zero },
    { "android/view/View", "setSystemUiVisibility", "(I)V", answer_void },
    { "android/view/Window", "setFlags", "(II)V", answer_void },
    { "com/halfbrick/mortar/HttpClient", "<init>", "()V", answer_void },
    { NULL, "openAssetFileDescriptor", "(Landroid/net/Uri;Ljava/lang/String;)Landroid/content/res/AssetFileDescriptor;", ue_null_val },
    { NULL, "query", "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;", ue_null_val },
    { NULL, "startService", "(Landroid/content/Intent;)Landroid/content/ComponentName;", ue_null_val },
    { NULL, "getLocales", "()Landroid/os/LocaleList;", locale_list },
    { NULL, "get", "(I)Ljava/util/Locale;", locale_one },
    { NULL, "getColumnIndex", "(Ljava/lang/String;)I", cursor_zero },
    { NULL, "moveToFirst", "()Z", cursor_false },
    { NULL, "width", "()I", view_rect_w },
    { NULL, "height", "()I", view_rect_h },
    { NULL, "getSelectedRoute", "(I)Landroid/media/MediaRouter$RouteInfo;", media_route_info },
    { NULL, "getPresentationDisplay", "()Landroid/view/Display;", display_obj },
    { NULL, "getMaximumWindowMetrics", "()Landroid/view/WindowMetrics;", window_metrics },
    { NULL, "detachFd", "()I", pfd_zero },
    { NULL, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V", dex_loader },
    { NULL, "findLoadedClass", "(Ljava/lang/String;)Ljava/lang/Class;", classloader_find },
    { NULL, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V", answer_void },
    { NULL, "<init>", "(Ljava/net/URL;Ljava/lang/String;)V", answer_void },
    { "android/os/ParcelFileDescriptor", "detachFd", "()I", pfd_zero },
    { "dalvik/system/DexClassLoader", "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V", answer_void },
    { "java/lang/ClassLoader", "findLoadedClass", "(Ljava/lang/String;)Ljava/lang/Class;", classloader_find },
    { "java/lang/StackTraceElement", "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V", answer_void },
    { "java/net/URL", "<init>", "(Ljava/net/URL;Ljava/lang/String;)V", answer_void },

    { NULL, "getBounds", "()Landroid/graphics/Rect;", rect_obj },
    { NULL, "setOnSystemUiVisibilityChangeListener", "(Landroid/view/View$OnSystemUiVisibilityChangeListener;)V", answer_void },
    { NULL, "setFlags", "(II)V", answer_void },

    { "com/unity3d/player/PlayAssetDeliveryUnityWrapper", "init", "(Lcom/unity3d/player/UnityPlayer;Landroid/content/Context;)Lcom/unity3d/player/PlayAssetDeliveryUnityWrapper;", ue_null_val },
    { "com/unity3d/player/UnityAccessibilityDelegate", "init", "(Lcom/unity3d/player/UnityPlayer;)Lcom/unity3d/player/UnityAccessibilityDelegate;", ue_null_val },
    { "org/fmod/FmodAndroidAudioManager", "getInstance", "()Lorg/fmod/FmodAndroidAudioManager;", fmod_am },
    { "org/fmod/FmodAndroidAudioManager", "getBluetoothInputDeviceId", "()I", ue_int_zero },
    { "org/fmod/FmodAndroidAudioManager", "isBluetoothInputDeviceAvailable", "()Z", ue_false_val },
    { "org/fmod/FmodAndroidAudioManager", "isBluetoothScoConnected", "()Z", ue_false_val },
    { "org/fmod/FmodAndroidAudioManager", "isBuiltinInputDeviceAvailable", "()Z", fb_true },
    { "org/fmod/FmodAndroidAudioManager", "isBuiltinSpeakerDevice", "(I)Z", ue_false_val },
    { "org/fmod/FmodAndroidAudioManager", "isInputSampleRateAvailable", "(I)Z", ue_false_val },
    { "org/fmod/FmodAndroidAudioManager", "setUseBluetooth", "(Z)V", answer_void },
    { "org/fmod/FmodAndroidAudioManager", "startBluetoothSco", "()V", answer_void },
    { "org/fmod/FmodAndroidAudioManager", "stopBluetoothSco", "()V", answer_void },
    { "com/google/firebase/FirebaseApp", "getInstance", "()Lcom/google/firebase/FirebaseApp;", fb_app },
    { "com/google/firebase/FirebaseApp", "getOptions", "()Lcom/google/firebase/FirebaseOptions;", fb_options },
    { "com/google/firebase/FirebaseOptions", "fromResource", "(Landroid/content/Context;)Lcom/google/firebase/FirebaseOptions;", fb_options },
    { "com/google/firebase/FirebaseOptions$Builder", "build", "()Lcom/google/firebase/FirebaseOptions;", fb_options },
    { "com/google/firebase/analytics/FirebaseAnalytics", "logEvent", "(Ljava/lang/String;Landroid/os/Bundle;)V", answer_void },
    { "com/google/firebase/analytics/FirebaseAnalytics", "setUserId", "(Ljava/lang/String;)V", answer_void },
    { "com/google/firebase/crashlytics/FirebaseCrashlytics", "log", "(Ljava/lang/String;)V", answer_void },
    { "com/google/firebase/crashlytics/FirebaseCrashlytics", "recordException", "(Ljava/lang/Throwable;)V", answer_void },
    { "com/tapjoy/TapjoyConnectUnity", "activate", "(Ljava/lang/String;)V", answer_void },
    { "com/tapjoy/TapjoyConnectUnity", "setLoggingLevel", "(I)V", answer_void },
    { "com/google/android/gms/ads/identifier/AdvertisingIdClient", "getAdvertisingIdInfo", "(Lcom/unity3d/player/UnityPlayerActivity;)Ljava/lang/Object;", ad_id_info },
    { "android/app/Activity", "finish", "()V", answer_void },
    { "android/app/Activity", "getCodeCacheDir", "()Ljava/io/File;", activity_code_cache },
    { "android/view/Window", "setFlags", "(II)V", answer_void },
    { "android/view/View", "setSystemUiVisibility", "(I)V", answer_void },
    { "android/view/View", "getSystemUiVisibility", "()I", view_int_zero },
    { "android/hardware/SensorManager", "getDefaultSensor", "(I)Landroid/hardware/Sensor;", sensor_null },
    { "android/os/Vibrator", "hasVibrator", "()Z", ue_true_noop },
    { "android/net/Uri$Builder", "build", "()Landroid/net/Uri;", uri_build },
    { "android/net/Uri$Builder", "encodedPath", "(Ljava/lang/String;)Landroid/net/Uri$Builder;", uri_builder },
    { "java/io/File", "toURI", "()Ljava/net/URI;", file_uri },
    { "bitter/jnibridge/JNIBridge", "disableInterfaceProxy", "(Ljava/lang/Object;)V", answer_void },
    { "android/content/res/Configuration", "getLocales", "()Landroid/os/LocaleList;", locale_list },
    { NULL, "getLocales", "()Landroid/os/LocaleList;", locale_list },
    { "android/os/LocaleList", "get", "(I)Ljava/util/Locale;", locale_one },
    { NULL, "get", "(I)Ljava/util/Locale;", locale_one },
    { "android/os/LocaleList", "size", "()I", rb_true },
    { NULL, "size", "()I", rb_true },
    { "java/util/Locale", "getScript", "()Ljava/lang/String;", rb_locale_script },
    { NULL, "getScript", "()Ljava/lang/String;", rb_locale_script },
    { "java/util/Locale", "getVariant", "()Ljava/lang/String;", rb_empty_str },
    { NULL, "getVariant", "()Ljava/lang/String;", rb_empty_str },
    { "android/view/KeyEvent", "getModifiers", "()I", rb_zero },
    { NULL, "getModifiers", "()I", rb_zero },
    { "android/view/MotionEvent", "getActionButton", "()I", rb_zero },
    { NULL, "getActionButton", "()I", rb_zero },
    { "android/view/MotionEvent", "getClassification", "()I", rb_zero },
    { NULL, "getClassification", "()I", rb_zero },
    { "android/view/MotionEvent", "getHistoricalAxisValue", "(III)F", ue_float_zero },
    { NULL, "getHistoricalAxisValue", "(III)F", ue_float_zero },
    { "android/view/MotionEvent", "getHistoricalEventTime", "(I)J", rb_long_zero },
    { NULL, "getHistoricalEventTime", "(I)J", rb_long_zero },
    { "android/view/MotionEvent", "getXPrecision", "()F", ue_float_zero },
    { NULL, "getXPrecision", "()F", ue_float_zero },
    { "android/view/MotionEvent", "getYPrecision", "()F", ue_float_zero },
    { NULL, "getYPrecision", "()F", ue_float_zero },
    { "com/google/androidgamesdk/GameActivity", "finish", "()V", rb_void },
    { NULL, "finish", "()V", rb_void },
    { "com/google/androidgamesdk/GameActivity", "getWaterfallInsets", "()Landroidx/core/graphics/Insets;", rb_insets },
    { NULL, "getWaterfallInsets", "()Landroidx/core/graphics/Insets;", rb_insets },
    { "com/google/androidgamesdk/GameActivity", "getWindowInsets", "(I)Landroidx/core/graphics/Insets;", rb_insets },
    { NULL, "getWindowInsets", "(I)Landroidx/core/graphics/Insets;", rb_insets },
    { "com/google/androidgamesdk/GameActivity", "setImeEditorInfoFields", "(III)V", rb_void },
    { NULL, "setImeEditorInfoFields", "(III)V", rb_void },
    { "com/google/androidgamesdk/GameActivity", "setWindowFlags", "(II)V", rb_void },
    { NULL, "setWindowFlags", "(II)V", rb_void },
    { "com/google/androidgamesdk/gametextinput/InputConnection", "restartInput", "()V", rb_void },
    { NULL, "restartInput", "()V", rb_void },
    { "com/google/androidgamesdk/gametextinput/InputConnection", "setSoftKeyboardActive", "(ZI)V", rb_void },
    { NULL, "setSoftKeyboardActive", "(ZI)V", rb_void },
    { "com/google/androidgamesdk/gametextinput/InputConnection", "setState", "(Lcom/google/androidgamesdk/gametextinput/State;)V", rb_void },
    { NULL, "setState", "(Lcom/google/androidgamesdk/gametextinput/State;)V", rb_void },
    { "androidx/core/view/WindowInsetsCompat$Type", "statusBars", "()I", rb_inset_status_bars },
    { NULL, "statusBars", "()I", rb_inset_status_bars },
    { "androidx/core/view/WindowInsetsCompat$Type", "navigationBars", "()I", rb_inset_nav_bars },
    { NULL, "navigationBars", "()I", rb_inset_nav_bars },
    { "androidx/core/view/WindowInsetsCompat$Type", "captionBar", "()I", rb_inset_caption },
    { NULL, "captionBar", "()I", rb_inset_caption },
    { "androidx/core/view/WindowInsetsCompat$Type", "ime", "()I", rb_inset_ime },
    { NULL, "ime", "()I", rb_inset_ime },
    { "androidx/core/view/WindowInsetsCompat$Type", "systemBars", "()I", rb_inset_system_bars },
    { NULL, "systemBars", "()I", rb_inset_system_bars },
    { "androidx/core/view/WindowInsetsCompat$Type", "systemGestures", "()I", rb_inset_system_gestures },
    { NULL, "systemGestures", "()I", rb_inset_system_gestures },
    { "androidx/core/view/WindowInsetsCompat$Type", "mandatorySystemGestures", "()I", rb_inset_mandatory_gestures },
    { NULL, "mandatorySystemGestures", "()I", rb_inset_mandatory_gestures },
    { "androidx/core/view/WindowInsetsCompat$Type", "tappableElement", "()I", rb_inset_tappable },
    { NULL, "tappableElement", "()I", rb_inset_tappable },
    { "androidx/core/view/WindowInsetsCompat$Type", "displayCutout", "()I", rb_inset_display_cutout },
    { NULL, "displayCutout", "()I", rb_inset_display_cutout },
    { "com/roblox/client/startup/MainGameActivity", "bootstrapTheApp", "()V", rb_void },
    { NULL, "bootstrapTheApp", "()V", rb_void },
    { "com/roblox/client/startup/MainGameActivity", "getNativeHelper", "()Lcom/roblox/client/startup/NativeHelper;", rb_native_helper },
    { NULL, "getNativeHelper", "()Lcom/roblox/client/startup/NativeHelper;", rb_native_helper },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onAppReady", "(Ljava/lang/String;)V", rb_void },
    { NULL, "gameActivity_onAppReady", "(Ljava/lang/String;)V", rb_void },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onFlagsLoaded", "(Ljava/nio/ByteBuffer;)V", rb_void },
    { NULL, "gameActivity_onFlagsLoaded", "(Ljava/nio/ByteBuffer;)V", rb_void },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onGameLoaded", "(J)V", rb_void },
    { NULL, "gameActivity_onGameLoaded", "(J)V", rb_void },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onLuaAppDidReturn", "()V", rbx_game_did_leave },
    { NULL, "gameActivity_onLuaAppDidReturn", "()V", rbx_game_did_leave },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onScreenOrientationChanged", "(IZ)V", rb_void },
    { NULL, "gameActivity_onScreenOrientationChanged", "(IZ)V", rb_void },
    { "com/roblox/engine/jni/autovalue/InitParams", "isPotato", "()Z", rb_false },
    { NULL, "isPotato", "()Z", rb_false },
    { "com/roblox/engine/jni/autovalue/InitParams", "isTablet", "()Z", rb_false },
    { NULL, "isTablet", "()Z", rb_false },
    { "com/roblox/engine/jni/autovalue/InitParams", "isVrDevice", "()Z", rb_false },
    { NULL, "isVrDevice", "()Z", rb_false },
    { "com/roblox/engine/jni/autovalue/InitParams", "pioneerPlaceId", "()J", rb_long_zero },
    { NULL, "pioneerPlaceId", "()J", rb_long_zero },
    { "com/roblox/engine/jni/autovalue/StartAppParams", "vrContext", "()Landroid/app/Activity;", rb_vr_context },
    { NULL, "vrContext", "()Landroid/app/Activity;", rb_vr_context },
    { "com/roblox/engine/jni/autovalue/NativePurchaseContext", "create", "(Ljava/lang/String;Ljava/lang/String;Z)Lcom/roblox/engine/jni/autovalue/NativePurchaseContext;", rb_purchase_ctx },
    { NULL, "create", "(Ljava/lang/String;Ljava/lang/String;Z)Lcom/roblox/engine/jni/autovalue/NativePurchaseContext;", rb_purchase_ctx },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "exitGameWithError", "(I)V", rb_void },
    { NULL, "exitGameWithError", "(I)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "gameDidLeave", "()V", rbx_game_did_leave },
    { NULL, "gameDidLeave", "()V", rbx_game_did_leave },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "gameLoadedCallback", "(J)V", rb_void },
    { NULL, "gameLoadedCallback", "(J)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "getMobileAdvertisingId", "()V", rb_void },
    { NULL, "getMobileAdvertisingId", "()V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "getWebViewUserAgent", "()V", rb_void },
    { NULL, "getWebViewUserAgent", "()V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "listenToMotionEvents", "(Ljava/lang/String;)V", rb_void },
    { NULL, "listenToMotionEvents", "(Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "onAppBridgeNotification", "(Ljava/lang/String;Ljava/lang/String;)V", rbx_app_bridge_notif },
    { NULL, "onAppBridgeNotification", "(Ljava/lang/String;Ljava/lang/String;)V", rbx_app_bridge_notif },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "onAppShellReloadNeeded", "()V", rb_void },
    { NULL, "onAppShellReloadNeeded", "()V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "onDataModelNotificationCallback", "(Ljava/lang/String;Ljava/lang/String;)V", rb_void },
    { NULL, "onDataModelNotificationCallback", "(Ljava/lang/String;Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "onExtendedAnalyticsRecvCallback", "([BI)V", rb_void },
    { NULL, "onExtendedAnalyticsRecvCallback", "([BI)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "onVrSessionStateUpdate", "(I)V", rb_void },
    { NULL, "onVrSessionStateUpdate", "(I)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "openNativeOverlay", "(Ljava/lang/String;Ljava/lang/String;)V", rbx_open_native_overlay },
    { NULL, "openNativeOverlay", "(Ljava/lang/String;Ljava/lang/String;)V", rbx_open_native_overlay },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "promptNativePurchase", "(JLjava/lang/String;)V", rb_void },
    { NULL, "promptNativePurchase", "(JLjava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "promptNativePurchase", "(JLjava/lang/String;Ljava/lang/String;)V", rb_void },
    { NULL, "promptNativePurchase", "(JLjava/lang/String;Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "promptNativePurchaseWithContext", "(JLjava/lang/String;Lcom/roblox/engine/jni/autovalue/NativePurchaseContext;)V", rb_void },
    { NULL, "promptNativePurchaseWithContext", "(JLjava/lang/String;Lcom/roblox/engine/jni/autovalue/NativePurchaseContext;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "promptNativePurchaseWithPayload", "(JLjava/lang/String;Ljava/lang/String;)V", rb_void },
    { NULL, "promptNativePurchaseWithPayload", "(JLjava/lang/String;Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "promptNativePurchaseWithPaymentSessionId", "(JLjava/lang/String;Ljava/lang/String;)V", rb_void },
    { NULL, "promptNativePurchaseWithPaymentSessionId", "(JLjava/lang/String;Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "promptNativePurchaseWithPaymentSessionId", "(JLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", rb_void },
    { NULL, "promptNativePurchaseWithPaymentSessionId", "(JLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "saveImageToAlbum", "(Ljava/lang/String;)V", rb_void },
    { NULL, "saveImageToAlbum", "(Ljava/lang/String;)V", rb_void },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "screenOrientationChanged", "(I)V", rb_void },
    { NULL, "screenOrientationChanged", "(I)V", rb_void },
    { "com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "getAppVersion", "()Ljava/lang/String;", rb_version },
    { NULL, "getAppVersion", "()Ljava/lang/String;", rb_version },
    { "com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "getLastLoggedInUser", "()Ljava/lang/String;", rb_empty_str },
    { NULL, "getLastLoggedInUser", "()Ljava/lang/String;", rb_empty_str },
    { "com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "getLastLoggedInUserId", "()Ljava/lang/String;", rb_empty_str },
    { NULL, "getLastLoggedInUserId", "()Ljava/lang/String;", rb_empty_str },
    { "com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "sendSessionReport", "(Ljava/lang/String;Ljava/lang/String;)V", rb_session_report },
    { NULL, "sendSessionReport", "(Ljava/lang/String;Ljava/lang/String;)V", rb_session_report },
    { "com/roblox/engine/jni/reporter/SessionReporterJavaInterface", "setEventTrackingGoogleAnalytics", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;J)V", rb_void },
    { NULL, "setEventTrackingGoogleAnalytics", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;J)V", rb_void },
    { "com/roblox/engine/jni/util/NetworkUtils", "getPublicIPv4Addresseses", "()Ljava/lang/String;", rb_public_ip },
    { NULL, "getPublicIPv4Addresseses", "()Ljava/lang/String;", rb_public_ip },
    { "com/roblox/engine/jni/video/MediaCodecInfoUtils", "getVideoCodecs", "()[Lcom/roblox/engine/jni/video/VideoCodecCapability;", rb_video_codecs },
    { NULL, "getVideoCodecs", "()[Lcom/roblox/engine/jni/video/VideoCodecCapability;", rb_video_codecs },
    { "com/roblox/engine/jni/video/MediaCodecInfoUtils", "hevcHardwareEncodingSupported", "(III)Z", rb_false },
    { NULL, "hevcHardwareEncodingSupported", "(III)Z", rb_false },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler$CppProxy", "<init>", "(J)V", rb_dialog_ctor },
    { NULL, "<init>", "(J)V", rb_dialog_ctor },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler", "dismiss", "(J)V", rb_void },
    { NULL, "dismiss", "(J)V", rb_void },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler", "dismissAll", "()V", rb_void },
    { NULL, "dismissAll", "()V", rb_void },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler", "isAvailable", "()Z", rb_true },
    { NULL, "isAvailable", "()Z", rb_true },
    { "com/roblox/protocols/systemdialogplatforminterface/generated/IPlatformSystemDialogHandler", "open", "(Lcom/roblox/protocols/systemdialogplatforminterface/generated/SystemDialogRequest;Lcom/roblox/protocols/systemdialogplatforminterface/generated/ISystemDialogCallback;)J", rb_long_zero },
    { NULL, "open", "(Lcom/roblox/protocols/systemdialogplatforminterface/generated/SystemDialogRequest;Lcom/roblox/protocols/systemdialogplatforminterface/generated/ISystemDialogCallback;)J", rb_long_zero },
    { "com/roblox/client/scheduledwork/OtaConfigHandler", "onPatchLoadedFromNative", "(Ljava/lang/String;JJ)V", rb_void },
    { NULL, "onPatchLoadedFromNative", "(Ljava/lang/String;JJ)V", rb_void },
    { "com/roblox/client/scheduledwork/OtaConfigHandler", "saveOtaConfigState", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", rb_void },
    { NULL, "saveOtaConfigState", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", rb_void },
    { "com/roblox/universalapp/systemtheme/SystemThemeProtocol", "isSystemThemeAvailable", "()Z", rb_true },
    // These eight were asked for and not found (the log's [JNI error] GetMethodID). Without the
    // login and flags callbacks the caller waits for an answer that never comes.
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onFlagsFailed", "()V", rbx_flags_failed },
    { NULL, "gameActivity_onFlagsFailed", "()V", rbx_flags_failed },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onDidLogInReceived", "(Ljava/lang/String;)V", rbx_login_data },
    { NULL, "gameActivity_onDidLogInReceived", "(Ljava/lang/String;)V", rbx_login_data },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_onDidLogOutReceived", "()V", rbx_logout_data },
    { NULL, "gameActivity_onDidLogOutReceived", "()V", rbx_logout_data },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_hideKeyboard", "()V", rbx_hide_keyboard },
    { NULL, "gameActivity_hideKeyboard", "()V", rbx_hide_keyboard },
    { "com/roblox/client/startup/NativeHelper", "gameActivity_showKeyboard",
      "(JZ[BLcom/roblox/engine/jni/model/NativeTextBoxInfo;)V", rbx_show_keyboard },
    { NULL, "gameActivity_showKeyboard", "(JZ[BLcom/roblox/engine/jni/model/NativeTextBoxInfo;)V", rbx_show_keyboard },
    { "com/roblox/engine/jni/autovalue/StartAppParams", "surface", "()Landroid/view/Surface;", rbx_surface },
    { NULL, "surface", "()Landroid/view/Surface;", rbx_surface },
    { "com/roblox/client/startup/MainGameActivity", "onLuaTextBoxChangedCallback", "(Ljava/lang/String;)V", rb_void },
    { NULL, "onLuaTextBoxChangedCallback", "(Ljava/lang/String;)V", rb_void },
    { "com/roblox/client/startup/MainGameActivity", "onLuaTextBoxPropertyChangedCallback", "()V", rb_void },
    { NULL, "onLuaTextBoxPropertyChangedCallback", "()V", rb_void },
    // InitParams and getDeviceStaticParams: the renderer's device facts (were lost in the merge).
    { "com/roblox/engine/jni/autovalue/InitParams", "baseURL", "()Ljava/lang/String;", rb_base_url },
    { NULL, "baseURL", "()Ljava/lang/String;", rb_base_url },
    { "com/roblox/engine/jni/autovalue/InitParams", "buildVariant", "()Ljava/lang/String;", rb_build_variant },
    { NULL, "buildVariant", "()Ljava/lang/String;", rb_build_variant },
    { "com/roblox/engine/jni/autovalue/InitParams", "userAgent", "()Ljava/lang/String;", rb_user_agent },
    { NULL, "userAgent", "()Ljava/lang/String;", rb_user_agent },
    { "com/roblox/engine/jni/autovalue/InitParams", "platformParams",
      "()Lcom/roblox/engine/jni/model/PlatformParams;", rbx_platform_params },
    { NULL, "platformParams", "()Lcom/roblox/engine/jni/model/PlatformParams;", rbx_platform_params },
    { "com/roblox/engine/jni/autovalue/InitParams", "deviceParams",
      "()Lcom/roblox/engine/jni/model/DeviceParams;", rbx_device_params },
    { NULL, "deviceParams", "()Lcom/roblox/engine/jni/model/DeviceParams;", rbx_device_params },
    { "com/roblox/engine/jni/NativeGLJavaInterface", "getDeviceStaticParams",
      "()Lcom/roblox/engine/jni/model/DeviceStaticParams;", rbx_device_static_params },
    { NULL, "getDeviceStaticParams", "()Lcom/roblox/engine/jni/model/DeviceStaticParams;", rbx_device_static_params },
    { NULL, "isSystemThemeAvailable", "()Z", rb_true },

    // java.lang / java.lang.reflect / javax.security: the JVM classes the game reaches for when it
    // checks what kind of objects it was handed (a hooked service is a dynamic Proxy).
    { "java/lang/Thread", "currentThread", "()Ljava/lang/Thread;", thread_current },
    { NULL, "currentThread", "()Ljava/lang/Thread;", thread_current },
    { "java/lang/reflect/Proxy", "isProxyClass", "(Ljava/lang/Class;)Z", proxy_is_proxy },
    { NULL, "isProxyClass", "(Ljava/lang/Class;)Z", proxy_is_proxy },
    { "javax/security/cert/X509Certificate", "getInstance", "([B)Ljavax/security/cert/X509Certificate;", ue_null_val },
    { NULL, "getInstance", "([B)Ljavax/security/cert/X509Certificate;", ue_null_val },
    // EOS overlay's static surface (the in-game webview): answered as a phone that does not draw it
    { "com/epicgames/mobile/eossdk/EOSOverlay", "GetEnabledForNextLaunch", "()Z", ue_false_val },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "SetEnabledForNextLaunch", "(Z)V", answer_void },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "GetDPIScale", "(JJ)F", eos_overlay_dpi },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "SetValidDomains", "([Ljava/lang/String;)V", answer_void },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "LoadURL", "(JJLjava/lang/String;[Ljava/lang/String;Ljava/lang/String;Lcom/epicgames/mobile/eossdk/EOSOverlayWebviewDisplaySettings;)V", answer_void },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "InvokeJavascriptCallback", "(Ljava/lang/String;JJZ)V", answer_void },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "GetDisplaySettings", "(JJ)Lcom/epicgames/mobile/eossdk/EOSOverlayWebviewDisplaySettings;", ue_null_val },
    { "com/epicgames/mobile/eossdk/EOSOverlay", "SetDisplaySettings", "(JJLcom/epicgames/mobile/eossdk/EOSOverlayWebviewDisplaySettings;)Z", ue_true_noop },
    { "com/epicgames/mobile/eossdk/EOSSDK", "GetMetaDataString", "(Ljava/lang/String;)Ljava/lang/String;", ue_str_empty },
    { "com/epicgames/mobile/eossdk/EOSSDK", "GetMetaDataInt", "(Ljava/lang/String;)I", ue_int_zero },
    // Google Play Games: a phone without the app answers every call with nothing
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "Login", "(JLandroid/app/Activity;Ljava/lang/String;Z)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "QueryAchievements", "(JLandroid/app/Activity;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "QueryEvents", "(JLandroid/app/Activity;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "ShowAchievementsUI", "(JLandroid/app/Activity;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "ShowLeaderboardUI", "(JLandroid/app/Activity;Ljava/lang/String;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "RequestPlayerLeaderboardScore", "(JLandroid/app/Activity;Ljava/lang/String;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "RequestGameStatsUpload", "(Landroid/app/Activity;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "IncrementEvent", "(Landroid/app/Activity;Ljava/lang/String;I)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "RecordGameStatsEvent", "(Landroid/app/Activity;Ljava/lang/String;[Ljava/lang/String;[I[Ljava/lang/String;)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "WriteAchievements", "(JLandroid/app/Activity;[Ljava/lang/String;[I[I)V", gpg_void },
    { "com/epicgames/unreal/GooglePlayGamesWrapper", "SubmitLeaderboardsScores", "(JLandroid/app/Activity;[Ljava/lang/String;[J)V", gpg_void },
    { "com/epicgames/unreal/VolumeReceiver", "startReceiver", "(Landroid/app/Activity;)V", answer_void },
    { "com/epicgames/unreal/VolumeReceiver", "stopReceiver", "(Landroid/app/Activity;)V", answer_void },
    // ActivityThread.getApplication (the direct one the log asked for)
    { "android/app/ActivityThread", "getApplication", "()Landroid/app/Application;", activity_thread_app },
    { NULL, "getApplication", "()Landroid/app/Application;", activity_thread_app },
    { NULL, "AndroidThunkJava_GetAndroidId", "()Ljava/lang/String;", ue_android_id },
    { NULL, "AndroidThunkJava_GetFunnelId", "()Ljava/lang/String;", ue_funnel_id },
    { NULL, "AndroidThunkJava_GetAdvertisingId", "()Ljava/lang/String;", ue_advertising_id },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_Fortnite_GetMarketSource", "()I", ue_market_source },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_Fortnite_GetInstalledStores", "()I", ue_installed_stores },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_Fortnite_IGPI", "()Z", ue_igpi },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_GetAndroidId", "()Ljava/lang/String;", ue_android_id },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_GetFunnelId", "()Ljava/lang/String;", ue_funnel_id },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_GetAdvertisingId", "()Ljava/lang/String;", ue_advertising_id },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_AcquireWifiManagerMulticastLock", "()Z", ue_true },
    { "com/epicgames/unreal/GameActivity", "AndroidThunkJava_DismissSplashScreen", "()V", answer_void },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_GetMetaDataInt", "(Ljava/lang/String;)I", ue_meta_int },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_GetMetaDataBoolean", "(Ljava/lang/String;)Z", ue_meta_bool },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_HasMetaDataKey", "(Ljava/lang/String;)Z", ue_meta_has },
    // (UE: 0 = no connection; Kuro's launcher then gave up on its remote config) 2 = Ethernet
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_GetNetworkConnectionType", "()I", ue_network_type },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_ForceQuit", "()V", ue_force_quit },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_AddNetworkListener", "()V", ue_add_network_listener },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_SetDesiredViewSize", "(II)V", ue_set_desired_view_size },
    { "com/google/vr/sdk/samples/permission/PermissionHelper", "checkPermission", "(Ljava/lang/String;)Z", ue_check_permission },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_StartAuthSession", "(Ljava/lang/String;Ljava/lang/String;)V", ue_start_auth_session },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_WebAuthStoreCredentials", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", ue_webauth_store },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_WebAuthGetId", "(Ljava/lang/String;)Ljava/lang/String;", ue_webauth_get_id },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_WebAuthGetToken", "(Ljava/lang/String;)Ljava/lang/String;", ue_webauth_get_token },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_WebAuthClearCredentials", "(Ljava/lang/String;)V", ue_webauth_clear },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_GetSupportedNativeDisplayRefreshRates", "()[I", ue_refresh_rates },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_GetNativeDisplayRefreshRate", "()I", ue_refresh_rate },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_SetNativeDisplayRefreshRate", "(I)Z", ue_set_refresh_rate },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_ShowVirtualKeyboardInput", "(ILjava/lang/String;Ljava/lang/String;)V", ue_kb_show_inline },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_ShowVirtualKeyboardInputDialog", "(ILjava/lang/String;Ljava/lang/String;)V", ue_kb_show_dialog },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_HideVirtualKeyboardInput", "()V", answer_void },
    { "com/epicgames/ue4/GameActivity", "AndroidThunkJava_HideVirtualKeyboardInputDialog", "()V", answer_void },
    { "android/os/Environment", "getExternalStorageDirectory", "()Ljava/io/File;", env_ext_storage },
    { "com/epicgames/ue4/GameActivity", "getFilesDir", "()Ljava/io/File;", ctx_dir_files },
    { "com/epicgames/ue4/GameActivity", "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;", ctx_dir_files },
    { "com/epicgames/ue4/GameActivity", "getCacheDir", "()Ljava/io/File;", ctx_dir_cache },
    { "com/epicgames/ue4/GameActivity", "getExternalCacheDir", "()Ljava/io/File;", ctx_dir_cache },
    { "com/epicgames/ue4/GameActivity", "getObbDir", "()Ljava/io/File;", ctx_dir_obb },
    { "com/epicgames/ue4/GameActivity", "getDataDir", "()Ljava/io/File;", ctx_dir_data },
    { "com/epicgames/ue4/GameActivity", "getPackageCodePath", "()Ljava/lang/String;", ctx_apk_path },
    { "com/epicgames/ue4/GameActivity", "getPackageResourcePath", "()Ljava/lang/String;", ctx_apk_path },
    { "com/unity3d/player/UnityPlayer", "initializeGoogleAr", "()Z", answer_false },
    { "android/os/Process", "setThreadPriority", "(II)V", answer_void },
    // an app's own uid and the permission/AppOps answers a real Android gives it (granted): EOS/EAC
    // ask them; a method NOT FOUND here is one more "not a real app" tell
    { "android/os/Process", "myUid", "()I", proc_uid },
    // (no class: the caller's object may be a Context, an Activity or the app; pass 1 matches by name)
    { NULL, "checkSelfPermission", "(Ljava/lang/String;)I", answer_zero_int },
    { NULL, "checkOpNoThrow", "(Ljava/lang/String;ILjava/lang/String;)I", answer_zero_int },
    { "android/content/Intent", "getExtras", "()Landroid/os/Bundle;", answer_null },
    { "android/content/Context", "getObbDirs", "()[Ljava/io/File;", obb_dirs },
    { "android/hardware/display/DisplayManager", "getDisplay", "(I)Landroid/view/Display;", display_get },
    { "android/hardware/display/DisplayManager", "registerDisplayListener",
      "(Landroid/hardware/display/DisplayManager$DisplayListener;Landroid/os/Handler;)V", answer_void },
    { "android/view/Display", "getDisplayId", "()I", answer_zero },
    { "android/view/Display", "getRotation", "()I", answer_zero },
    { "android/view/Display", "getWidth", "()I", display_width },
    { "android/view/Display", "getHeight", "()I", display_height },
    // Epic Online Services' Java side (any game with libEOSSDK.so)
    { "com/epicgames/mobile/eossdk/EOSSDK", "verifyPlatformsOptions", "(Ljava/lang/String;)Z", eos_true },
    { "com/epicgames/mobile/eossdk/EOSSDK", "setUserAgent", "(Ljava/lang/String;)V", answer_void },
    { "com/epicgames/mobile/eossdk/EOSSDK", "getDeviceOrientation", "()I", eos_landscape },
    { "com/epicgames/mobile/eossdk/EOSSDK", "GetOSVersion", "()Ljava/lang/String;", eos_os },
    { "com/epicgames/mobile/eossdk/EOSSDK", "GetSalesMarketIdentifier", "()Ljava/lang/String;", eos_market },
    { "com/epicgames/mobile/eossdk/EOSSDK", "Keychain_ReadValue", "(Ljava/lang/String;)Ljava/lang/String;", eos_keychain_read },
    { "com/epicgames/mobile/eossdk/EOSSDK", "Keychain_WriteValue", "(Ljava/lang/String;Ljava/lang/String;)Z", eos_keychain_write },
    { "com/epicgames/mobile/eossdk/EOSSDK", "PrewarmURL", "(Ljava/lang/String;)J", eos_no_tab },
    { "com/epicgames/mobile/eossdk/EOSSDK", "LaunchURL", "(Ljava/lang/String;)J", eos_no_tab },
    // AssetManager.openFd and its AssetFileDescriptor (EA's EAIO indexes its data so)
    { "android/content/res/AssetManager", "openFd", "(Ljava/lang/String;)Landroid/content/res/AssetFileDescriptor;", am_open_fd },
    { "android/content/res/AssetFileDescriptor", "getLength", "()J", afd_length },
    { "android/content/res/AssetFileDescriptor", "getDeclaredLength", "()J", afd_length },
    { "android/content/res/AssetFileDescriptor", "getStartOffset", "()J", afd_start },
    { "android/content/res/AssetFileDescriptor", "close", "()V", afd_close },
    { "android/content/res/AssetFileDescriptor", "getParcelFileDescriptor", "()Landroid/os/ParcelFileDescriptor;", answer_null },
    { "android/os/ParcelFileDescriptor", "getFd", "()I", afd_parcel_fd },
    // Glu Central Services' privacy consent (EA / Glu games): answered, no form
    { "csdk/glucentralservices/util/AndroidPlatform", "requestCMPConsentInfo", "(JLandroid/app/Activity;)V", glu_cmp_info },
    { "csdk/glucentralservices/util/AndroidPlatform", "showConsent", "(JJLandroid/app/Activity;Ljava/lang/String;)V", glu_show_consent },
    { "csdk/glucentralservices/util/AndroidPlatform", "showCMPConsentForm", "(JLandroid/app/Activity;ZZ)V", glu_cmp_form },
    { "csdk/glucentralservices/util/AndroidPlatform", "getAgeRange", "(JJJ)V", glu_age_range },
    { "csdk/glucentralservices/util/AndroidPlatform", "sendHTTPRequest",
      "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;JJ)V", glu_http },
    { "csdk/glucentralservices/util/AndroidPlatform", "downloadFile", "(Ljava/lang/String;Ljava/lang/String;JJZ)V", glu_download },
    { "csdk/glucentralservices/util/AndroidPlatform", "scheduleEvent", "(JJ)V", glu_schedule },
    { "csdk/glucentralservices/util/AndroidPlatform", "checkPrivateDirectoryExists", "(Ljava/lang/String;Z)Z", glu_true },
    { "csdk/glucentralservices/util/AndroidPlatform", "privateFilePath", "()Ljava/lang/String;", glu_files },
    { "csdk/glucentralservices/util/AndroidPlatform", "getApplicationID", "()Ljava/lang/String;", glu_package },
    { "csdk/glucentralservices/util/AndroidPlatform", "getApplicationVersion", "()Ljava/lang/String;", glu_version },
    { "csdk/glucentralservices/util/AndroidPlatform", "generateUUID", "()Ljava/lang/String;", glu_uuid },
    { "csdk/glucentralservices/util/AndroidPlatform", "getCpuCoreCount", "()I", glu_cores },
    { "csdk/glucentralservices/util/AndroidPlatform", "getDeviceTier", "()I", glu_tier },
    { "csdk/glucentralservices/util/AndroidPlatform", "getScreenSize", "()Ljava/lang/String;", glu_screen },
    { "csdk/glucentralservices/util/AndroidPlatform", "getRamAmount", "()D", glu_ram },
    // EA's Blast (Plants vs. Zombies FREE): its Java delegates
    { "com/ea/blast/MainActivity", "GetInstance", "()Lcom/ea/blast/MainActivity;", blast_main_instance },
    { "com/ea/blast/VirtualKeyboardAndroidDelegate", "UserSetVisible", "(Z)V", blast_keyboard_show },
    { "com/ea/blast/VirtualKeyboardAndroidDelegate", "IsVisible", "()Z", blast_keyboard_visible },
    { "com/ea/blast/MainActivity", "getDisplayWidth", "()I", display_width },
    { "com/ea/blast/MainActivity", "getDisplayHeight", "()I", display_height },
    { "com/ea/blast/DisplayAndroidDelegate", "GetCurrentWidth", "()I", display_width },
    { "com/ea/blast/DisplayAndroidDelegate", "GetCurrentHeight", "()I", display_height },
    { "com/ea/blast/DisplayAndroidDelegate", "GetDpiX", "()F", blast_dpi },
    { "com/ea/blast/DisplayAndroidDelegate", "GetDpiY", "()F", blast_dpi },
    { "com/ea/blast/SystemAndroidDelegate", "GetTouchScreenCount", "()I", blast_one },
    { "com/ea/blast/SystemAndroidDelegate", "GetVibratorCount", "()I", blast_one },
    { "com/ea/blast/SystemAndroidDelegate", "GetApplicationVersion", "()Ljava/lang/String;", blast_version },
    { "com/ea/blast/SystemAndroidDelegate", "GetLanguage", "()Ljava/lang/String;", blast_lang },
    { "com/ea/blast/SystemAndroidDelegate", "GetLocale", "()Ljava/lang/String;", blast_locale },
    { "com/ea/blast/SystemAndroidDelegate", "GetDeviceModel", "()Ljava/lang/String;", blast_model },
    { "com/ea/blast/SystemAndroidDelegate", "GetDeviceName", "()Ljava/lang/String;", blast_model },
    { "com/ea/blast/SystemAndroidDelegate", "GetManufacturer", "()Ljava/lang/String;", blast_maker },
    { "com/ea/blast/SystemAndroidDelegate", "GetChipset", "()Ljava/lang/String;", blast_model },
    { "com/ea/blast/SystemAndroidDelegate", "GetFirmware", "()Ljava/lang/String;", blast_os },
    { "com/ea/blast/SystemAndroidDelegate", "GetApiLevel", "()Ljava/lang/String;", blast_api },
    { "com/ea/blast/SystemAndroidDelegate", "GetPlatformVersion", "()Ljava/lang/String;", blast_os },
    { "com/ea/blast/SystemAndroidDelegate", "GetProcessorArchitecture", "()Ljava/lang/String;", blast_arch },
    { "com/ea/blast/SystemAndroidDelegate", "GetHardwareFloatingPointSupport", "()Ljava/lang/String;", blast_fpu },
    { "com/ea/EAMIO/StorageDirectory", "GetInternalStorageDirectory", "()Ljava/lang/String;", blast_files_dir },
    { "com/ea/EAMIO/StorageDirectory", "GetPrimaryExternalStorageDirectory", "()Ljava/lang/String;", blast_external_dir },
    { "com/ea/EAMIO/StorageDirectory", "GetPrimaryExternalStorageDirectoryRoot", "()Ljava/lang/String;", blast_external_dir },
    { "com/ea/EAMIO/StorageDirectory", "GetPrimaryExternalStorageState", "()I", blast_mounted },
    { "android/view/Display", "getRealMetrics", "(Landroid/util/DisplayMetrics;)V", answer_void },
    { "android/view/Display", "getMetrics", "(Landroid/util/DisplayMetrics;)V", answer_void },
    { "android/view/Display", "getRefreshRate", "()F", display_refresh },
    { "android/view/Display", "isWideColorGamut", "()Z", answer_false },
    { "android/view/Display", "isHdr", "()Z", answer_false },
    { "android/view/Display", "getAppVsyncOffsetNanos", "()J", answer_zero_long },
    { "android/view/Display", "getPresentationDeadlineNanos", "()J", answer_zero_long },
    { "android/view/Display", "getSupportedModes", "()[Landroid/view/Display$Mode;", answer_null },
    { "java/lang/String", "<init>", "([BLjava/lang/String;)V", string_from_bytes },
    { "java/lang/String", "<init>", "([B)V", string_from_bytes },
    { "android/net/Uri", "encode", "(Ljava/lang/String;)Ljava/lang/String;", uri_encode },
    { "android/app/Activity", "setRequestedOrientation", "(I)V", act_set_orientation },
    { "android/app/Activity", "runOnUiThread", "(Ljava/lang/Runnable;)V", run_on_ui },
    { "com/unity3d/player/ReflectionHelper", "newProxyInstance",
      "(Lcom/unity3d/player/UnityPlayer;JLjava/lang/Class;)Ljava/lang/Object;", new_proxy },
    { "com/unity3d/player/ReflectionHelper", "newProxyInstance",
      "(Lcom/unity3d/player/UnityPlayer;J[Ljava/lang/Class;)Ljava/lang/Object;", new_proxy },
    { "bitter/jnibridge/JNIBridge", "newInterfaceProxy", "(J[Ljava/lang/Class;)Ljava/lang/Object;", new_bridge_proxy },
    { "java/lang/reflect/Method", "getName", "()Ljava/lang/String;", method_get_name },
    { "com/unity3d/player/ReflectionHelper", "getMethodID",
      "(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/String;Z)Ljava/lang/reflect/Method;", rh_method },
    { "com/unity3d/player/ReflectionHelper", "getConstructorID",
      "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/reflect/Constructor;", rh_constructor },
    { "com/unity3d/player/ReflectionHelper", "getFieldID",
      "(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/String;Z)Ljava/lang/reflect/Field;", rh_field },
    { "com/unity3d/player/ReflectionHelper", "getFieldSignature", "(Ljava/lang/reflect/Field;)Ljava/lang/String;",
      rh_field_signature },
    { "com/unity3d/player/ReflectionHelper", "createInvocationError", "(JZ)Ljava/lang/Object;", answer_null },
    { "java/lang/reflect/Method", "getDeclaringClass", "()Ljava/lang/Class;", declaring_class },
    { "java/lang/reflect/Field", "getDeclaringClass", "()Ljava/lang/Class;", declaring_class },
    { "java/lang/reflect/Constructor", "getDeclaringClass", "()Ljava/lang/Class;", declaring_class },
    { "java/lang/reflect/Field", "getName", "()Ljava/lang/String;", method_get_name },
    { "java/lang/reflect/Method", "equals", "(Ljava/lang/Object;)Z", method_equals },
    { "java/lang/reflect/Method", "hashCode", "()I", method_hash },
    { "java/lang/Boolean", "<init>", "(Z)V", box_z },
    { "java/lang/Boolean", "valueOf", "(Z)Ljava/lang/Boolean;", box_z },
    { "java/lang/Integer", "<init>", "(I)V", box_i },
    { "java/lang/Integer", "valueOf", "(I)Ljava/lang/Integer;", box_i },
    { "java/lang/Integer", "parseInt", "(Ljava/lang/String;)I", integer_parse },
    { "java/lang/Long", "<init>", "(J)V", box_j },
    { "java/lang/Long", "valueOf", "(J)Ljava/lang/Long;", box_j },
    { "java/lang/Float", "<init>", "(F)V", box_f },
    { "java/lang/Float", "valueOf", "(F)Ljava/lang/Float;", box_f },
    { "java/lang/Double", "<init>", "(D)V", box_d },
    { "java/lang/Double", "valueOf", "(D)Ljava/lang/Double;", box_d },
    { "android/os/Looper", "getMainLooper", "()Landroid/os/Looper;", get_main_looper },
    { "android/os/Looper", "myLooper", "()Landroid/os/Looper;", get_main_looper },
    { "android/os/Looper", "quit", "()V", answer_void },
    { "android/os/Looper", "quitSafely", "()V", answer_void },
    { "android/os/HandlerThread", "<init>", "(Ljava/lang/String;)V", ht_new },
    { "android/os/HandlerThread", "<init>", "(Ljava/lang/String;I)V", ht_new },
    { "android/os/HandlerThread", "getLooper", "()Landroid/os/Looper;", ht_get_looper },
    { "android/os/HandlerThread", "quit", "()Z", answer_true },
    { "android/os/HandlerThread", "quitSafely", "()Z", answer_true },
    { "java/lang/Thread", "start", "()V", thread_start },
    { "android/os/HandlerThread", "start", "()V", thread_start },
    { "android/os/Handler", "<init>", "()V", handler_new0 },
    { "android/os/Handler", "<init>", "(Landroid/os/Looper;)V", handler_new1 },
    { "android/os/Handler", "<init>", "(Landroid/os/Looper;Landroid/os/Handler$Callback;)V", handler_new2 },
    { "android/os/Handler", "post", "(Ljava/lang/Runnable;)Z", handler_post },
    { "android/os/Handler", "postAtFrontOfQueue", "(Ljava/lang/Runnable;)Z", handler_post },
    { "android/os/Handler", "postDelayed", "(Ljava/lang/Runnable;J)Z", handler_post_delayed },
    { "android/os/Handler", "obtainMessage", "(I)Landroid/os/Message;", obtain1 },
    { "android/os/Handler", "obtainMessage", "(ILjava/lang/Object;)Landroid/os/Message;", obtain2 },
    { "android/os/Handler", "obtainMessage", "(III)Landroid/os/Message;", obtain3 },
    { "android/os/Handler", "obtainMessage", "(IIILjava/lang/Object;)Landroid/os/Message;", obtain4 },
    { "android/os/Handler", "sendMessage", "(Landroid/os/Message;)Z", send_message },
    { "android/os/Handler", "sendMessageDelayed", "(Landroid/os/Message;J)Z", send_message_delayed },
    { "android/os/Handler", "sendEmptyMessage", "(I)Z", send_empty },
    { "android/os/Handler", "sendEmptyMessageDelayed", "(IJ)Z", send_empty_delayed },
    { "android/os/Handler", "removeMessages", "(I)V", answer_void },
    { "android/os/Handler", "removeCallbacks", "(Ljava/lang/Runnable;)V", answer_void },
    { "android/os/Handler", "removeCallbacksAndMessages", "(Ljava/lang/Object;)V", answer_void },
    { "android/os/Handler", "getLooper", "()Landroid/os/Looper;", ht_get_looper },
    { "android/os/Message", "sendToTarget", "()V", send_to_target },
    { "android/view/Choreographer", "getInstance", "()Landroid/view/Choreographer;", choreo_get },
    { "android/view/Choreographer", "postFrameCallback", "(Landroid/view/Choreographer$FrameCallback;)V", choreo_post },
    { "android/view/Choreographer", "postFrameCallbackDelayed",
      "(Landroid/view/Choreographer$FrameCallback;J)V", choreo_post_delayed },
    { "android/view/Choreographer", "removeFrameCallback", "(Landroid/view/Choreographer$FrameCallback;)V", answer_void },
    { "java/lang/System", "nanoTime", "()J", nano_time },
    { "android/os/SystemClock", "uptimeMillis", "()J", uptime_ms },
    { "com/customRobTop/BaseRobTopActivity", "getDeviceRefreshRate", "()F", cc_refresh_rate },
    // FMOD's Java side (org.fmod.FMOD, set up by FMOD.init(context) on a phone): initialized, and
    // AAudio there - its output then is AAudio (ours), not Java's AudioTrack (Geometry Dash: silent)
    { "com/rovio/androidpermissionsplugin/AndroidPermissions", "instance", "()Ljava/lang/Object;", rovio_permissions },
    { "com/rovio/beacon/DeviceInfo", "getDataPath", "()Ljava/lang/String;", beacon_data_path },
    { "com/rovio/beacon/DeviceInfo", "getAsyncIdentifiers", "(ZLcom/rovio/beacon/DeviceInfo$AsyncIdsListener;)V", beacon_async_ids },
    { "com/rovio/beacon/DeviceInfo", "getAsyncIdentifiers", "(ZLcom.rovio.beacon.DeviceInfo$AsyncIdsListener;)V", beacon_async_ids },
    { "com/rovio/beacon/DeviceInfo", "getMetaInstallReferrer", "()Ljava/lang/String;", beacon_empty },
    { "com/rovio/beacon/Localization", "deviceLocale", "()Ljava/lang/String;", beacon_locale },
    { "com/facebook/unity/FB", "Init", "(Ljava/lang/String;)V", fb_init },
    { "com/facebook/unity/FB", "GetSdkVersion", "()Ljava/lang/String;", fb_sdk_version },
    { "com/facebook/unity/FB", "GetUserID", "()Ljava/lang/String;", beacon_empty },
    { "com/rovio/beacon/DeviceInfo", "getPlatformIdentifiers", "()Ljava/lang/String;", beacon_platform_ids },
    { "org/fmod/FMOD", "checkInit", "()Z", yes },
    { "org/fmod/FMOD", "supportsAAudio", "()Z", yes },
    { "org/fmod/FMOD", "supportsLowLatency", "()Z", yes },
    { "org/cocos2dx/lib/Cocos2dxRenderer", "setAnimationInterval", "(D)V", cc_set_interval },
    { "android/os/SystemClock", "elapsedRealtime", "()J", uptime_ms },
    { "android/media/AudioManager", "getDevices", "(I)[Landroid/media/AudioDeviceInfo;", answer_null },
    { "android/media/AudioManager", "getProperty", "(Ljava/lang/String;)Ljava/lang/String;", audio_property },
    { "android/media/AudioManager", "getStreamVolume", "(I)I", answer_zero },
    // no Bluetooth headset, nothing else playing (the console's own speakers / HDMI)
    { "android/media/AudioManager", "isBluetoothA2dpOn", "()Z", answer_false },
    { "android/media/AudioManager", "isBluetoothScoOn", "()Z", answer_false },
    { "android/media/AudioManager", "isMusicActive", "()Z", answer_false },
    { "com/miHoYo/DeviceInfo/Device", "getMemoryTotal", "()J", mhy_memory_total },
    { "com/miHoYo/DeviceInfo/Device", "getMemoryAvailable", "()J", mhy_memory_available },
    { "com/miHoYo/DeviceInfo/Device", "getMemoryApp", "()J", mhy_memory_app },
    { "android/content/Context", "checkCallingOrSelfPermission", "(Ljava/lang/String;)I", answer_zero },
    { "java/util/Locale", "toLanguageTag", "()Ljava/lang/String;", language_tag },
    { "java/lang/System", "load", "(Ljava/lang/String;)V", sys_load },
    { "android/net/Uri", "decode", "(Ljava/lang/String;)Ljava/lang/String;", uri_decode },
    // PreciseLocale (a common Unity plugin): FalsoJNI's by-name getLanguage said "1" (no such culture)
#define PL "com/kokosoft/preciselocale/PreciseLocale"
    { PL, "getLanguage", "()Ljava/lang/String;", locale_language },
    { PL, "getLanguageID", "()Ljava/lang/String;", locale_id },
    { PL, "getRegion", "()Ljava/lang/String;", locale_region },
    { PL, "getCurrencyCode", "()Ljava/lang/String;", locale_currency },
    { PL, "getCurrencySymbol", "()Ljava/lang/String;", locale_currency_symbol },
    { "java/util/Locale", "getLanguage", "()Ljava/lang/String;", locale_language },
    { "java/util/Locale", "getCountry", "()Ljava/lang/String;", locale_region },
    { "com/nekki/utils/DeviceUniqueID", "GetID", "()Ljava/lang/String;", device_id_answer },
    { "com/nekki/DeviceUniqueID", "GetID", "()Ljava/lang/String;", nekki_v2_device_id },
    { "com/nekki/utils/security/SecurityManager", "GetSignature", "()Ljava/lang/String;", apk_signature_answer },
    { "com/google/android/ump/ConsentInformation", "requestConsentInfoUpdate",
      "(Lcom.unity3d.player.UnityPlayerActivity;Lcom.google.android.ump.ConsentRequestParameters;"
      "Lcom.google.android.ump.ConsentInformation$OnConsentInfoUpdateSuccessListener;"
      "Lcom.google.android.ump.ConsentInformation$OnConsentInfoUpdateFailureListener;)V", ump_update },
    { "com/google/unity/ump/UnityConsentForm", "<init>",
      "(Lcom.unity3d.player.UnityPlayerActivity;Lcom.google.unity.ump.UnityConsentFormCallback;)V", ump_form_new },
    { "com/google/unity/ump/UnityConsentForm", "<init>",
      "(Landroid/app/Activity;Lcom/google/unity/ump/UnityConsentFormCallback;)V", ump_form_new },
    { "com/google/unity/ump/UnityConsentForm", "loadAndShowConsentFormIfRequired", "()V", ump_form_show },
    { "com/google/unity/ads/nextgen/UnityMobileAds", "initialize",
      "(Lcom.unity3d.player.UnityPlayerActivity;Lcom.google.android.libraries.ads.mobile.sdk.initialization.OnAdapterInitializationCompleteListener;)V",
      gma_init },
    { "com/google/android/libraries/ads/mobile/sdk/initialization/InitializationStatus", "getAdapterStatusMap", "()Ljava/util/Map;",
      gma_status_map },
    { "com/google/unity/ump/UnityConsentForm", "showPrivacyOptionsForm", "()V", ump_form_show },
#define UMP_PO "com/google/android/ump/ConsentInformation$PrivacyOptionsRequirementStatus"
    { "com/google/android/ump/ConsentInformation", "getPrivacyOptionsRequirementStatus", "()Ljava/lang/Object;", ump_privacy },
    { "com/google/android/ump/ConsentInformation", "getPrivacyOptionsRequirementStatus", "()L" UMP_PO ";", ump_privacy },
    { UMP_PO, "ordinal", "()I", ump_privacy_ordinal },
    { UMP_PO, "name", "()Ljava/lang/String;", ump_privacy_name },
    { UMP_PO, "toString", "()Ljava/lang/String;", ump_privacy_name },
    { "com/nekki/billing/BillingHelper", "Connect", "(Lcom.nekki.billing.IConnectingCallback;)V", nekki_billing_connect },
    { "com/nekki/billing/BillingHelper", "Connect", "(Lcom/nekki/billing/IConnectingCallback;)V", nekki_billing_connect },
    { "com/nekki/billing/BillingHelper", "IsConnected", "()Z", answer_false },
    { "com/android/billingclient/api/BillingClient", "startConnection",
      "(Lcom.android.billingclient.api.BillingClientStateListener;)V", billing_start },
    { "com/android/billingclient/api/BillingClient", "startConnection",
      "(Lcom/android/billingclient/api/BillingClientStateListener;)V", billing_start },
    { "com/android/billingclient/api/BillingResult", "getResponseCode", "()I", billing_code },
    { "com/android/billingclient/api/BillingResult", "getDebugMessage", "()Ljava/lang/String;", billing_message },
#define PGS_HF "com/google/games/bridge/HelperFragment"
#define PGS_TR "com/google/games/bridge/TokenResult"
#define PGS_PR "com/google/android/gms/common/api/PendingResult"
    { PGS_HF, "fetchToken",
      "(Lcom.unity3d.player.UnityPlayerActivity;ZZZZLjava/lang/String;Z[Ljava/lang/String;ZLjava/lang/Object;)Ljava/lang/Object;",
      pgs_fetch_token },
    { PGS_HF, "fetchToken",
      "(Landroid/app/Activity;ZZZZLjava/lang/String;Z[Ljava/lang/String;ZLjava/lang/String;)Lcom/google/android/gms/common/api/PendingResult;",
      pgs_fetch_token },
    { PGS_PR, "setResultCallback", "(Lcom.google.android.gms.common.api.ResultCallback;)V", pgs_set_callback },
    { PGS_PR, "setResultCallback", "(Lcom/google/android/gms/common/api/ResultCallback;)V", pgs_set_callback },
    { PGS_PR, "setResultCallback", "(Ljava/lang/Object;)V", pgs_set_callback },
    { PGS_TR, "getStatusCode", "()I", pgs_status },
    { PGS_TR, "getAuthCode", "()Ljava/lang/String;", pgs_null_text },
    { PGS_TR, "getEmail", "()Ljava/lang/String;", pgs_null_text },
    { PGS_TR, "getIdToken", "()Ljava/lang/String;", pgs_null_text },
    { "com/nekki/utils/security/SecurityManager", "GetInstallerId", "()Ljava/lang/String;", play_store },
    { "com/unity3d/player/UnityPlayer", "getNetworkConnectivity", "()I", network_lan },
    { "com/stansassets/mnp/NativePopupsManager", "ShowMessage",
      "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V", mnp_show_message },
#define UMP "com/google/android/ump/ConsentInformation"
    { "com/google/android/ump/UserMessagingPlatform", "getConsentInformation",
      "(Lcom.unity3d.player.UnityPlayerActivity;)Ljava/lang/Object;", ump_info },
    { "com/google/android/ump/UserMessagingPlatform", "getConsentInformation",
      "(Landroid/content/Context;)Lcom/google/android/ump/ConsentInformation;", ump_info },
    { UMP, "getConsentStatus", "()I", ump_status },
    { UMP, "canRequestAds", "()Z", answer_true },
    { UMP, "isConsentFormAvailable", "()Z", answer_false },
    { UMP, "reset", "()V", answer_void },
    { UMP, "requestConsentInfoUpdate",
      "(Landroid/app/Activity;Lcom/google/android/ump/ConsentRequestParameters;Lcom/google/android/ump/ConsentInformation$OnConsentInfoUpdateSuccessListener;Lcom/google/android/ump/ConsentInformation$OnConsentInfoUpdateFailureListener;)V",
      ump_update },
    { "android/provider/Settings$Secure", "getString",
      "(Landroid/content/ContentResolver;Ljava/lang/String;)Ljava/lang/String;", secure_string },
    { "android/content/Context", "getContentResolver", "()Landroid/content/ContentResolver;", context_resolver },
    { "android/content/ContextWrapper", "getContentResolver", "()Landroid/content/ContentResolver;", context_resolver },
    { "android/app/Activity", "getContentResolver", "()Landroid/content/ContentResolver;", context_resolver },
    { "android/app/Application", "getContentResolver", "()Landroid/content/ContentResolver;", context_resolver },
    { "android/content/ContentResolver", "call", "(Landroid/net/Uri;Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;", answer_null },
    { "android/content/ContentResolver", "getType", "(Landroid/net/Uri;)Ljava/lang/String;", answer_null },
    { "android/app/ActivityThread", "currentActivityThread", "()Landroid/app/ActivityThread;", activity_thread },
    { "android/app/ActivityThread", "currentApplication", "()Landroid/app/Application;", activity_thread_app },
    // ServiceManager.getService(): Easy Anti-Cheat asks for "package", "activity" and the rest to
    // look for root and hook frameworks through Binder. A phone gives every one back; Hydroid's
    // java_layer had no ServiceManager at all, so the whole check found nothing to look at.
    { "android/os/ServiceManager", "getService", "(Ljava/lang/String;)Landroid/os/IBinder;", service_manager },
    { NULL, "getService", "(Ljava/lang/String;)Landroid/os/IBinder;", service_manager },
    { "android/app/ActivityThread", "getApplication", "()Landroid/app/Application;", activity_thread_app },
    { "javax/net/ssl/TrustManagerFactory", "getDefaultAlgorithm", "()Ljava/lang/String;", tmf_algorithm },
    { "javax/net/ssl/TrustManagerFactory", "getInstance", "(Ljava/lang/String;)Ljavax/net/ssl/TrustManagerFactory;",
      tmf_instance },
    { "javax/net/ssl/TrustManagerFactory", "init", "(Ljava/security/KeyStore;)V", answer_void },
    { "javax/net/ssl/TrustManagerFactory", "getTrustManagers", "()[Ljavax/net/ssl/TrustManager;", tmf_trust_managers },
    { NULL, "getAcceptedIssuers", "()[Ljava/security/cert/X509Certificate;", tm_issuers },
    { NULL, "getEncoded", "()[B", cert_encoded },
    { "java/io/File", "<init>", "(Ljava/lang/String;)V", file_new },
    { "java/io/File", "<init>", "(Ljava/io/File;Ljava/lang/String;)V", file_new_child },
    { "java/io/File", "<init>", "(Ljava/lang/String;Ljava/lang/String;)V", file_new_child },
    { "java/io/File", "getAbsolutePath", "()Ljava/lang/String;", file_path },
    { "java/io/File", "getPath", "()Ljava/lang/String;", file_path },
    { "java/io/File", "getCanonicalPath", "()Ljava/lang/String;", file_path },
    { "java/io/File", "toString", "()Ljava/lang/String;", file_path },
    { "java/io/File", "exists", "()Z", file_exists },
    { "java/io/File", "isDirectory", "()Z", file_is_dir },
    { "java/io/File", "length", "()J", file_length },
    { "java/io/File", "delete", "()Z", file_delete },
    { "java/io/File", "mkdirs", "()Z", file_mkdirs },
    { "java/io/File", "mkdir", "()Z", file_mkdir },
    { "java/io/File", "setWritable", "(Z)Z", answer_true },
    { "java/io/File", "setReadable", "(Z)Z", answer_true },
    { "java/io/File", "setReadOnly", "()Z", answer_true },
    { "java/io/FileOutputStream", "<init>", "(Ljava/io/File;)V", fos_new },
    { "java/io/FileOutputStream", "<init>", "(Ljava/lang/String;)V", fos_new },
    { "java/io/FileOutputStream", "<init>", "(Ljava/io/File;Z)V", fos_new_append },
    { "java/io/FileOutputStream", "<init>", "(Ljava/lang/String;Z)V", fos_new_append },
    { "java/io/FileOutputStream", "write", "([BII)V", fos_write_part },
    { "java/io/FileOutputStream", "write", "([B)V", fos_write_all },
    { "java/io/FileOutputStream", "write", "(I)V", fos_write_byte },
    { "java/io/FileOutputStream", "flush", "()V", answer_void },
    { "java/io/FileOutputStream", "close", "()V", fos_close },
    { "com/sybogames/chili/migration/KilooPlatformAndroidBridge", "getUserdataPath", "()Ljava/lang/String;",
      userdata_path },
    { "com/sybo/nativevibration/VibrationPlugin", "IsStandardVibrationSupported", "()Z", vib_yes },
    { "com/sybo/nativevibration/VibrationPlugin", "ArePredefinedHapticsSupported", "()Z", vib_yes },
    { "com/sybo/nativevibration/VibrationPlugin", "IsVibrationWithCustomWaveFormSupported", "()Z", vib_yes },
    { "com/sybo/nativevibration/VibrationPlugin", "VibrateWithWaveForm", "([J[II)V", vib_wave },
    { "com/sybo/nativevibration/VibrationPlugin", "Vibrate", "(I)V", vib_ms },
    { "com/sybo/nativevibration/VibrationPlugin", "VibrateWithPredefinedEffect", "(Ljava/lang/String;)V", vib_effect },
    { "android/os/Vibrator", "hasVibrator", "()Z", avib_has },
    { "android/os/Vibrator", "hasAmplitudeControl", "()Z", avib_has },
    { "android/os/Vibrator", "vibrate", "(J)V", avib_vibrate_ms },
    { "android/os/Vibrator", "vibrate", "(Landroid/os/VibrationEffect;)V", avib_vibrate },
    { "android/os/Vibrator", "vibrate", "(Landroid.os.VibrationEffect;)V", avib_vibrate },
    { "android/os/Vibrator", "vibrate", "(Landroid/os/VibrationEffect;Landroid/media/AudioAttributes;)V", avib_vibrate },
    { "android/os/Vibrator", "vibrate", "([JI)V", avib_vibrate },
    { "android/os/Vibrator", "cancel", "()V", avib_cancel },
    { "android/os/VibrationEffect", "createOneShot", "(JI)Landroid/os/VibrationEffect;", avib_one_shot },
    { "android/os/VibrationEffect", "createPredefined", "(I)Landroid/os/VibrationEffect;", avib_predefined },
    { "android/os/VibrationEffect", "createWaveform", "([JI)Landroid/os/VibrationEffect;", avib_wave },
    { "android/os/VibrationEffect", "createWaveform", "([J[II)Landroid/os/VibrationEffect;", avib_wave },
    { "com/roblox/ps5/HapticSupportCb", "run", "(Ljava/lang/String;)V", rbx_hap_cb_support },
    { "com/roblox/ps5/HapticMotorsCb", "run", "(Ljava/lang/String;)V", rbx_hap_cb_motors },
    { "com/roblox/ps5/HapticSingletonCb", "run", "(Ljava/lang/String;)V", rbx_hap_cb_singleton },
    { "com/roblox/ps5/HapticStateCb", "run", "(Ljava/lang/String;)V", rbx_hap_cb_state },
    { "com/roblox/ps5/WebViewAvailCb", "run", "(Ljava/lang/String;)Ljava/lang/String;", rbx_wv_cb_avail },
    { "com/roblox/ps5/WebViewOpenCb", "run", "(Ljava/lang/String;)V", rbx_wv_cb_open },
    { "com/roblox/ps5/WebViewMutateCb", "run", "(Ljava/lang/String;)V", rbx_wv_cb_mutate },
    { "com/roblox/ps5/WebViewCloseCb", "run", "(Ljava/lang/String;)V", rbx_wv_cb_close },
    { "com/roblox/ps5/AccountDevIntAvailCb", "run", "(Ljava/lang/String;)Ljava/lang/String;", rbx_acc_cb_devint_avail },
    { "com/roblox/ps5/AccountDevIntTokCb", "run", "(Ljava/lang/String;)Ljava/lang/String;", rbx_acc_cb_devint_tok },
    // C#'s AndroidJavaObject calls these on "java/lang/Object" with Object signatures: any class
    { NULL, "getInstallSourceInfo", "(Ljava/lang/String;)Ljava/lang/Object;", install_source },
    { NULL, "getApkContentsSigners", "()[Landroid/content/pm/Signature;", signers },
    { NULL, "getApkContentsSigners", "()[Ljava/lang/Object;", signers },
    { NULL, "getSigningCertificateHistory", "()[Landroid/content/pm/Signature;", signers },
    { NULL, "getSigningCertificateHistory", "()[Ljava/lang/Object;", signers },
    { NULL, "hasMultipleSigners", "()Z", answer_false },
    { "android/content/pm/Signature", "toByteArray", "()[B", sig_bytes },
    { "android/content/pm/Signature", "toCharsString", "()Ljava/lang/String;", sig_chars },
    { "android/content/pm/Signature", "hashCode", "()I", sig_hash },
    { NULL, "hasSystemFeature", "(Ljava/lang/String;)Z", has_feature },
    { NULL, "hasSystemFeature", "(Ljava/lang/String;I)Z", has_feature },
    { NULL, "getInstallSourceInfo", "(Ljava/lang/String;)Landroid/content/pm/InstallSourceInfo;", install_source },
    { NULL, "getInstallerPackageName", "(Ljava/lang/String;)Ljava/lang/String;", play_store },
    { NULL, "getInstallingPackageName", "()Ljava/lang/String;", play_store },
    { NULL, "getInitiatingPackageName", "()Ljava/lang/String;", play_store },
    { NULL, "getOriginatingPackageName", "()Ljava/lang/String;", play_store },
    { "java/lang/System", "loadLibrary", "(Ljava/lang/String;)V", sys_load_library },
    { "android/os/PowerManager", "isSustainedPerformanceModeSupported", "()Z", answer_false },
    { "android/hardware/input/InputManager", "getInputDeviceIds", "()[I", id_ids },
    { "android/hardware/input/InputManager", "getInputDevice", "(I)L" ID ";", id_get },
    { "android/hardware/input/InputManager", "registerInputDeviceListener",
      "(Landroid/hardware/input/InputManager$InputDeviceListener;Landroid/os/Handler;)V", answer_void },
    { "android/content/res/Resources", "getIdentifier", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I", answer_zero },
    { "com/unity3d/player/UnityPlayer", "startOrientationListener", "(I)Z", answer_false },
    { "com/unity3d/player/UnityPlayer", "getLaunchURL", "()Ljava/lang/String;", answer_null },
    { "com/unity3d/player/UnityPlayer", "startActivityIndicator", "(I)V", answer_void },
    { "com/unity3d/player/UnityPlayer", "stopActivityIndicator", "()V", answer_void },
    { "com/unity3d/player/UnityPlayer", "hideSoftInput", "()V", answer_void },
    { NULL, "clearHFPStat", "()V", answer_void },
#define CC "com/google/androidgamesdk/ChoreographerCallback"
    { CC, "<init>", "(J)V", cc_new },
    { CC, "postFrameCallback", "()V", cc_post },
    { CC, "postFrameCallbackDelayed", "(J)V", cc_post_delayed },
    { CC, "terminate", "()V", answer_void },
    { "com/google/androidgamesdk/SwappyDisplayManager", "<init>", "(JLandroid/app/Activity;)V", sdm_new },
    { "com/google/androidgamesdk/SwappyDisplayManager", "setPreferredDisplayModeId", "(I)V", answer_void },
    { "com/google/androidgamesdk/SwappyDisplayManager", "terminate", "()V", answer_void },
#define SP "android/content/SharedPreferences"
#define ED "android/content/SharedPreferences$Editor"
    { "android/content/Context", "getSharedPreferences", "(Ljava/lang/String;I)L" SP ";", sp_get },
    { "android/app/Activity", "getPreferences", "(I)L" SP ";", sp_get_activity },
    { SP, "edit", "()L" ED ";", sp_edit },
    { SP, "getInt", "(Ljava/lang/String;I)I", sp_get_int },
    { SP, "getLong", "(Ljava/lang/String;J)J", sp_get_long },
    { SP, "getFloat", "(Ljava/lang/String;F)F", sp_get_float },
    { SP, "getBoolean", "(Ljava/lang/String;Z)Z", sp_get_bool },
    { SP, "getString", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", sp_get_string },
    // by reflection the default is an Object (Cut the Rope's SecureStorage): it went to FalsoJNI's
    // by-name answer, not the saved value; C# got null and the game's loading waited forever
    { SP, "getString", "(Ljava/lang/String;Ljava/lang/Object;)Ljava/lang/String;", sp_get_string },
    { SP, "contains", "(Ljava/lang/String;)Z", sp_contains },
    { SP, "getAll", "()Ljava/util/Map;", sp_get_all },
    { ED, "putInt", "(Ljava/lang/String;I)L" ED ";", ed_put_int },
    { ED, "putLong", "(Ljava/lang/String;J)L" ED ";", ed_put_long },
    { ED, "putFloat", "(Ljava/lang/String;F)L" ED ";", ed_put_float },
    { ED, "putBoolean", "(Ljava/lang/String;Z)L" ED ";", ed_put_bool },
    { ED, "putString", "(Ljava/lang/String;Ljava/lang/String;)L" ED ";", ed_put_string },
    { ED, "remove", "(Ljava/lang/String;)L" ED ";", ed_remove },
    { ED, "clear", "()L" ED ";", ed_clear },
    { ED, "apply", "()V", ed_apply },
    { ED, "commit", "()Z", ed_commit },
    { "java/util/Map", "entrySet", "()Ljava/util/Set;", map_entry_set },
    { "java/util/Set", "iterator", "()Ljava/util/Iterator;", set_iterator },
    { "java/util/Iterator", "hasNext", "()Z", it_has_next },
    { "java/util/Iterator", "next", "()Ljava/lang/Object;", it_next },
    { "java/util/Map$Entry", "getKey", "()Ljava/lang/Object;", entry_key },
    { "java/util/Map$Entry", "getValue", "()Ljava/lang/Object;", entry_value },
    { "java/lang/Integer", "intValue", "()I", box_int },
    { "java/lang/Long", "longValue", "()J", box_long },
    { "java/lang/Float", "floatValue", "()F", box_float },
    { "java/lang/Boolean", "booleanValue", "()Z", box_bool },
    { "java/lang/String", "length", "()I", s_length },
    { "java/lang/String", "isEmpty", "()Z", s_is_empty },
    { "java/lang/String", "equals", "(Ljava/lang/Object;)Z", s_equals },
    { "java/lang/String", "equalsIgnoreCase", "(Ljava/lang/String;)Z", s_equals_ic },
    { "java/lang/String", "hashCode", "()I", s_hash },
    { "java/lang/String", "charAt", "(I)C", s_char_at },
    { "java/lang/String", "getBytes", "()[B", s_get_bytes },
    { "java/lang/String", "getBytes", "(Ljava/lang/String;)[B", s_get_bytes },
    { "java/lang/String", "getBytes", "(Ljava/nio/charset/Charset;)[B", s_get_bytes },
    { "java/lang/String", "substring", "(I)Ljava/lang/String;", s_substring1 },
    { "java/lang/String", "substring", "(II)Ljava/lang/String;", s_substring2 },
    { "java/lang/String", "indexOf", "(Ljava/lang/String;)I", s_index_of_str },
    { "java/lang/String", "indexOf", "(I)I", s_index_of_char },
    { "java/lang/String", "lastIndexOf", "(I)I", s_last_index_of_char },
    { "java/lang/String", "startsWith", "(Ljava/lang/String;)Z", s_starts_with },
    { "java/lang/String", "endsWith", "(Ljava/lang/String;)Z", s_ends_with },
    { "java/lang/String", "contains", "(Ljava/lang/CharSequence;)Z", s_contains },
    { "java/lang/String", "toLowerCase", "()Ljava/lang/String;", s_lower },
    { "java/lang/String", "toUpperCase", "()Ljava/lang/String;", s_upper },
    { "java/lang/String", "trim", "()Ljava/lang/String;", s_trim },
    { "java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", s_concat },
    { "java/lang/String", "replace", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Ljava/lang/String;", s_replace },
    { "java/lang/String", "valueOf", "(I)Ljava/lang/String;", s_value_of_int },
    { "java/lang/Class", "forName", "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;", class_for_name },
    { "java/lang/Class", "forName", "(Ljava/lang/String;)Ljava/lang/Class;", class_for_name },
    // Genshin Impact's Unity (its ReflectionHelper): the same, declared to return Object
    { "java/lang/Class", "forName", "(Ljava/lang/String;)Ljava/lang/Object;", class_for_name },
    { "java/lang/Class", "getName", "()Ljava/lang/String;", class_get_name },
    { "java/lang/Class", "getSuperclass", "()Ljava/lang/Class;", class_get_superclass },
    { "java/lang/ClassLoader", "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", class_for_name },
    { "java/lang/Object", "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", object_load_class },
    { "java/lang/StringBuilder", "<init>", "()V", sb_new },
    { "java/lang/StringBuilder", "<init>", "(I)V", sb_new_cap },
    { "java/lang/StringBuilder", "<init>", "(Ljava/lang/String;)V", sb_new_str },
    { "java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;", sb_append_str },
    { "java/lang/StringBuilder", "append", "(Ljava/lang/CharSequence;)Ljava/lang/StringBuilder;", sb_append_str },
    { "java/lang/StringBuilder", "append", "(Ljava/lang/Object;)Ljava/lang/StringBuilder;", sb_append_str },
    { "java/lang/StringBuilder", "append", "(I)Ljava/lang/StringBuilder;", sb_append_int },
    { "java/lang/StringBuilder", "append", "(J)Ljava/lang/StringBuilder;", sb_append_long },
    { "java/lang/StringBuilder", "append", "(C)Ljava/lang/StringBuilder;", sb_append_char },
    { "java/lang/StringBuilder", "append", "(Z)Ljava/lang/StringBuilder;", sb_append_bool },
    { "java/lang/StringBuilder", "append", "(F)Ljava/lang/StringBuilder;", sb_append_float },
    { "java/lang/StringBuilder", "append", "(D)Ljava/lang/StringBuilder;", sb_append_double },
    { "java/lang/StringBuilder", "length", "()I", sb_length },
    { NULL, "toString", "()Ljava/lang/String;", obj_to_string }, // any class
    { "android/content/res/AssetManager", "open", "(Ljava/lang/String;)Ljava/io/InputStream;", am_open },
    { "android/content/res/AssetManager", "list", "(Ljava/lang/String;)[Ljava/lang/String;", am_list },
    { NULL, "open", "(Ljava/lang/String;)Ljava/lang/Object;", am_open }, // (Genshin's Unity, as list)
    { NULL, "open", "(Ljava/lang/String;I)Ljava/lang/Object;", am_open },
    // Genshin's Unity: on its asset object (whose class it sees as Object), declared to return Object
    { NULL, "list", "(Ljava/lang/String;)Ljava/lang/Object;", am_list },
    { "java/lang/reflect/Array", "getLength", "(Ljava/lang/Object;)I", array_get_length },
    { "java/lang/reflect/Array", "newInstance", "(Ljava/lang/Class;I)Ljava/lang/Object;", array_new },
    { "java/lang/reflect/Array", "set", "(Ljava.lang.Object;ILjava.lang.String;)V", array_set }, // (Unity's C#: dots)
    { "java/lang/reflect/Array", "set", "(Ljava/lang/Object;ILjava/lang/Object;)V", array_set },
    { "com/mihoyo/combosdk/ComboForUnity", "invoke", "(Ljava/lang/String;Ljava/lang/String;I)V", combo_invoke },
    { "com/gme/GME/QLog", "getDefaultDir", "()Ljava/lang/String;", gme_default_dir },
    { "com/mihoyo/combosdk/ComboForUnity", "setUnityVersion", "(Ljava/lang/String;)V", combo_set_version },
    { "com/mihoyo/combosdk/ComboForUnity", "invokeReturn", "(Ljava/lang/String;Ljava/lang/Object;)Ljava/lang/String;",
      combo_invoke_return },
    { "com/mihoyo/combosdk/ComboForUnity", "invoke", "(Ljava/lang/String;Ljava/lang/Object;I)V", combo_invoke_obj },
    { "com/nvidia/devtech/NvUtil", "getInstance", "()Lcom/nvidia/devtech/NvUtil;", nv_instance },
    { "com/nvidia/devtech/NvUtil", "hasAppLocalValue", "(Ljava/lang/String;)Z", nv_has },
    { "com/nvidia/devtech/NvUtil", "getAppLocalValue", "(Ljava/lang/String;)Ljava/lang/String;", nv_get },
    { "com/nvidia/devtech/NvUtil", "setAppLocalValue", "(Ljava/lang/String;Ljava/lang/String;)V", nv_set },
#define GPS "com/rockstargames/oswrapper/GamePlatformServices"
    { GPS, "rockstarShowInitial", "()V", rs_initial },
    { GPS, "playlistOpen", "(Ljava/lang/String;)V", rs_playlist },
    { GPS, "rockstarShowGate", "(I)V", rs_gate },
    { GPS, "rockstarSignIn", "()V", rs_sign_in },
    { GPS, "rockstarSignOut", "()V", rs_sign_out },
    { GPS, "rockstarShowCloudDisabled", "()V", rs_cloud_disabled },
    { GPS, "rockstarAccountDeletion", "()V", rs_deletion },
    { GPS, "httpHead", "(ILjava/lang/String;)V", rs_http },
    { GPS, "httpGet", "(ILjava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V", rs_http },
    { GPS, "httpPost", "(ILjava/lang/String;[Ljava/lang/String;[Ljava/lang/String;[B)V", rs_http },
    { "android/net/ConnectivityManager", "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;", net_active_info },
    { "android/net/ConnectivityManager", "getNetworkInfo", "(I)Landroid/net/NetworkInfo;", net_active_info },
    { "android/net/ConnectivityManager", "getActiveNetwork", "()Landroid/net/Network;", net_active_network },
    { "android/net/ConnectivityManager", "getNetworkCapabilities", "(Landroid/net/Network;)Landroid/net/NetworkCapabilities;", net_capabilities },
    { "android/net/NetworkCapabilities", "hasCapability", "(I)Z", net_connected },
    { "android/net/NetworkCapabilities", "hasTransport", "(I)Z", net_connected },
    { "android/net/NetworkInfo", "isConnected", "()Z", net_connected },
    { "android/net/NetworkInfo", "isConnectedOrConnecting", "()Z", net_connected },
    { "android/net/NetworkInfo", "isAvailable", "()Z", net_connected },
    { "android/net/NetworkInfo", "getType", "()I", net_type_wifi },
    { "android/net/NetworkInfo", "getTypeName", "()Ljava/lang/String;", net_type_name },
    { "com/miHoYo/DeviceInfo/Device", "getStorageTotalSize", "()J", device_storage_total },
    { "com/miHoYo/DeviceInfo/Device", "getStorageAvailableSize", "()J", device_storage_free },
    { "java/lang/reflect/Array", "get", "(Ljava/lang/Object;I)Ljava/lang/Object;", array_get },
    { "java/lang/reflect/Array", "get", "(Ljava/lang/Object;I)Ljava/lang/String;", array_get }, // (Genshin's Unity)
    { "android/content/res/AssetManager", "open", "(Ljava/lang/String;I)Ljava/io/InputStream;", am_open },
    { IS, "read", "([B)I", in_read_all },
    { IS, "read", "([BII)I", in_read_part },
    { IS, "read", "()I", in_read_byte },
    { IS, "available", "()I", in_available },
    { IS, "skip", "(J)J", in_skip },
    { IS, "mark", "(I)V", in_mark },
    { IS, "reset", "()V", in_reset },
    { IS, "markSupported", "()Z", yes },
    { IS, "close", "()V", in_close },
    { "java/util/Scanner", "<init>", "(Ljava/io/InputStream;Ljava/lang/String;)V", sc_new },
    { "java/util/Scanner", "<init>", "(Ljava/io/InputStream;)V", sc_new },
    { "java/util/Scanner", "useDelimiter", "(Ljava/lang/String;)Ljava/util/Scanner;", sc_self },
    { "java/util/Scanner", "next", "()Ljava/lang/String;", sc_next },
    { "java/util/Scanner", "hasNext", "()Z", sc_has_next },
    { "java/util/Scanner", "close", "()V", sc_close },
};
#define N_METHODS (sizeof(methods) / sizeof(methods[0]))

// Subclasses we hand out: an AssetInputStream is an InputStream.
static int class_matches(const char *want, const char *have) {
    if (!want || !have) return 1;
    if (strcmp(want, have) == 0) return 1;
    // Unreal 5's Java package (com.epicgames.unreal) is Unreal 4's (com.epicgames.ue4) renamed:
    // the answers written for the one are the other's too (Fortnite's GameActivity found none of
    // them: no network, no paths, 2026-11-28)
    if (!strncmp(want, "com/epicgames/ue4/", 18) && !strncmp(have, "com/epicgames/unreal/", 21) && !strcmp(want + 18, have + 21))
        return 1;
    if (strcmp(want, "android/view/InputEvent") == 0 && (strcmp(have, ME) == 0 || strcmp(have, KE) == 0)) return 1;
    if (strcmp(want, IS) == 0 && strstr(have, "InputStream")) return 1;
    // lists, maps and sets as their interfaces (java/util/List.size on an ArrayList)
    static const char *const lists[] = { "java/util/ArrayList", "java/util/LinkedList", "java/util/Vector", NULL };
    static const char *const maps[] = { "java/util/HashMap", "java/util/LinkedHashMap", "java/util/TreeMap",
                                        "java/util/Hashtable", "java/util/concurrent/ConcurrentHashMap", NULL };
    if (!strcmp(want, "java/util/List") || !strcmp(want, "java/util/Collection") || !strcmp(want, "java/lang/Iterable"))
        for (int i = 0; lists[i]; i++) if (!strcmp(have, lists[i])) return 1;
    if (!strcmp(want, "java/util/Map"))
        for (int i = 0; maps[i]; i++) if (!strcmp(have, maps[i])) return 1;
    if (!strcmp(want, "java/util/Collection") && (!strcmp(have, "java/util/Set") || !strcmp(have, "java/util/HashSet")))
        return 1;
    if (!strcmp(want, "java/lang/Number") && !strncmp(have, "java/lang/", 10)) return 1;
    if (!strcmp(want, "java/lang/Throwable") && strstr(have, "Exception")) return 1;
    // Unity's activity is an Activity (and a Context): runOnUiThread & co. on it
    if (!strcmp(have, "com/unity3d/player/UnityPlayerActivity") &&
        (!strcmp(want, "android/app/Activity") || !strcmp(want, "android/content/Context")))
        return 1;
    return 0;
}

// signatures with dots for slashes (Genshin Impact's Unity: "(Ljava.lang.Object;)I"): the same
static int sig_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (*a != *b && !((*a == '.' || *a == '/') && (*b == '.' || *b == '/'))) return 0;
    return *a == *b;
}

// ---- King's engine (Candy Crush Saga): its com.king.core Java ---------------------------------
// The "app not responding" watchdog: scheduleTaskOnUiThread asks the UI thread to call back
// onTaskRunOnUiThread(handle); never answered, the game took itself for hung (an ANR report a
// second). Ours: a small thread of ours as the UI thread, the callback a moment later.
static void *king_native(const char *name) {
    for (int i = 0; i < arm_module_count(); i++) {
        void *p = so_sym(arm_module(i), name);
        if (p) return arm_module(i)->arm64 ? arm_callback((uint64_t)(uintptr_t)p) : p;
    }
    return NULL;
}
static pthread_mutex_t king_ui_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t king_ui_cond = PTHREAD_COND_INITIALIZER;
static jobj *king_ui_due[32];
static int king_ui_n;
static void *king_ui_thread(void *arg) {
    (void)arg;
    typedef void (*run_fn)(void *, void *, jlong);
    run_fn run = (run_fn)king_native("Java_com_king_core_AppNotRespondingTaskProcessor_onTaskRunOnUiThread");
    void *env = arm_jni_env();
    for (;;) {
        pthread_mutex_lock(&king_ui_lock);
        while (!king_ui_n) pthread_cond_wait(&king_ui_cond, &king_ui_lock);
        jobj *o = king_ui_due[--king_ui_n];
        pthread_mutex_unlock(&king_ui_lock);
        if (run && o && o->field[1].z) run(env, (jobject)o, o->field[0].j);
    }
    return NULL;
}
static jvalue king_anr_new(jobject self, const jvalue *a) {
    (void)self;
    jobj *o = new_obj("com/king/core/AppNotRespondingTaskProcessor");
    o->field[0].j = a[0].j; // its native handler
    o->field[1].z = 1;      // active
    return L((jobject)o);
}
static jvalue king_anr_active(jobject self, const jvalue *a) {
    jobj *o = as_obj(self);
    if (o) o->field[1].z = a[0].z;
    return V();
}
static jvalue king_anr_schedule(jobject self, const jvalue *a) {
    (void)a;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static pthread_t t;
    void king_ui_start(void);
    pthread_once(&once, king_ui_start);
    (void)t;
    pthread_mutex_lock(&king_ui_lock);
    if (king_ui_n < 32) king_ui_due[king_ui_n++] = as_obj(self);
    pthread_cond_signal(&king_ui_cond);
    pthread_mutex_unlock(&king_ui_lock);
    return V();
}
void king_ui_start(void) {
    pthread_t t;
    pthread_create(&t, NULL, king_ui_thread, NULL);
    droid_log("java: King's UI thread (its watchdog's callbacks) started");
}
static jvalue king_dir(const char *sub) { // a folder of the game's, with its "/"
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", ifs_dir(), sub);
    mkdir(p, 0777);
    strncat(p, "/", sizeof(p) - strlen(p) - 1);
    return L(jstr(p));
}
static jvalue king_cache_dir(jobject self, const jvalue *a) { (void)self; (void)a; return king_dir("cache"); }
static jvalue king_home_dir(jobject self, const jvalue *a) { (void)self; (void)a; return king_dir("files"); }
static jvalue king_shared_dir(jobject self, const jvalue *a) { (void)self; (void)a; return king_dir("shared"); }
static jvalue king_language(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_lang())); }
static jvalue king_country(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_country())); }
static jvalue king_version(jobject self, const jvalue *a) {
    (void)self; (void)a;
    extern const char *droid_version_name; // app_main.c
    return L(jstr(droid_version_name && droid_version_name[0] ? droid_version_name : "1.0"));
}
static jvalue king_res_scale(jobject self, const jvalue *a) { (void)self; (void)a; return F(1.0f); }

// Roblox: nobody signed in (the real app's NativeUserJavaInterface with no account: id 0, empty names,
// no membership), the device's locale, the process age in ms (SystemClock.elapsedRealtime() - start)
static jvalue rbx_locale(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr(droid_roblox_locale())); }
static jvalue rbx_empty_string(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("")); }
static jvalue rbx_platform(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("Android")); }
static jvalue rbx_theme(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("Dark")); }
static jvalue rbx_zero_long(jobject self, const jvalue *a) { (void)self; (void)a; return J(0); }
static jvalue rbx_zero_int(jobject self, const jvalue *a) { (void)self; (void)a; return I(0); }
static jvalue rbx_false(jobject self, const jvalue *a) { (void)self; (void)a; return Z(0); }
static jvalue rbx_process_ms(jobject self, const jvalue *a) {
    (void)self; (void)a;
    static long long t0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (!t0) t0 = now - 3000;
    return J(now - t0);
}

// Answers made for some games only: every other game never sees them and keeps what it had
// before they came (a fix for one game broke others: Shadow Fight 4, Subway Surfers)
static const struct { jvalue (*fn)(jobject, const jvalue *); const char *sig_has, *games; } per_game[] = {
    { ump_form_new, NULL, "com.imangi." },   { ump_form_show, NULL, "com.imangi." },
    { gma_init, NULL, "com.imangi." },       { gma_status_map, NULL, "com.imangi." },
    { p31_instance, NULL, "com.imangi." },   { p31_show_alert, NULL, "com.imangi." },
    { p31_show_prompt, NULL, "com.imangi." }, { p31_nothing, NULL, "com.imangi." },
    { fa_app_instance_id, NULL, "com.imangi." },
    { sp_get_string, "Ljava/lang/Object;)", "com.zeptolab." }, // getString(String, Object): Cut the Rope's
    { rovio_billing_new, NULL, "com.rovio.baba" }, { rovio_billing_init, NULL, "com.rovio.baba" },
    { avib_has, NULL, VIBRATOR_GAMES }, { avib_one_shot, NULL, VIBRATOR_GAMES }, { avib_wave, NULL, VIBRATOR_GAMES },
    { avib_vibrate, NULL, VIBRATOR_GAMES }, { avib_vibrate_ms, NULL, VIBRATOR_GAMES },
    { avib_cancel, NULL, VIBRATOR_GAMES }, { avib_predefined, NULL, VIBRATOR_GAMES },
    { nekki_v2_device_id, NULL, "com.nekki.vector2" },
    { st_new, NULL, VIDEO_GAMES }, { st_listener, NULL, VIDEO_GAMES }, { st_update, NULL, VIDEO_GAMES },
    { st_matrix, NULL, VIDEO_GAMES }, { st_timestamp, NULL, VIDEO_GAMES }, { st_nothing, NULL, VIDEO_GAMES },
    { surface_new, NULL, VIDEO_GAMES }, { unity_show_video, NULL, "com.nekki.vector2" },
    { sega_android_id, NULL, "com.sega.sonicdash" }, { sega_ad_id, NULL, "com.sega.sonicdash" },
    { sega_storage, NULL, "com.sega.sonicdash" }, { sega_locale, NULL, "com.sega.sonicdash" },
    // Hardlight's own (HLUnityCore, its Google consent): both of its Sonic games
#define HARDLIGHT_GAMES "com.sega.sonicdash,com.sega.sonicboomandroid"
    { sega_connected, NULL, "com.sega.sonicdash" }, { hl_country, NULL, HARDLIGHT_GAMES },
    { hl_dp_to_px, NULL, HARDLIGHT_GAMES }, { hl_cmp_init, NULL, HARDLIGHT_GAMES },
    { hl_cmp_request, NULL, HARDLIGHT_GAMES }, { hl_cmp_status, NULL, HARDLIGHT_GAMES },
    { hl_cmp_complete, NULL, HARDLIGHT_GAMES }, { hl_language, NULL, HARDLIGHT_GAMES },
    { boom_locale, NULL, "com.sega.sonicboomandroid" }, { boom_locale_text, NULL, "com.sega.sonicboomandroid" },
    { boom_country, NULL, "com.sega.sonicboomandroid" }, { boom_id_get, NULL, "com.sega.sonicboomandroid" },
    { boom_id_set, NULL, "com.sega.sonicboomandroid" },
    { uno_free_mb, NULL, "com.matteljv.uno" }, { uno_uuid_load, NULL, "com.matteljv.uno" },
    { uno_uuid_save, NULL, "com.matteljv.uno" }, { uno_opened_load, NULL, "com.matteljv.uno" },
    { uno_opened_save, NULL, "com.matteljv.uno" }, { uno_country, NULL, "com.matteljv.uno" },
    { dash_id_get, NULL, "com.sega.sonicdash" }, { dash_id_set, NULL, "com.sega.sonicdash" },
    { sega_gp_auth, NULL, "com.sega.sonicdash" }, { sega_gp_no, NULL, "com.sega.sonicdash" },
#define KING "com.king.candycrushsaga"
    { king_anr_new, NULL, KING }, { king_anr_active, NULL, KING }, { king_anr_schedule, NULL, KING },
    { king_cache_dir, NULL, KING }, { king_home_dir, NULL, KING }, { king_shared_dir, NULL, KING },
    { king_language, NULL, KING }, { king_country, NULL, KING }, { king_version, NULL, KING },
    { king_res_scale, NULL, KING }, { object_load_class, NULL, KING },
#define ROBLOX "com.roblox."
    { rbx_locale, NULL, ROBLOX }, { rbx_empty_string, NULL, ROBLOX }, { rbx_platform, NULL, ROBLOX },
    { rbx_theme, NULL, ROBLOX }, { rbx_zero_long, NULL, ROBLOX }, { rbx_zero_int, NULL, ROBLOX },
    { rbx_false, NULL, ROBLOX }, { rbx_process_ms, NULL, ROBLOX },
};
static int not_for_this_game(const jmeth *m) {
    for (size_t i = 0; i < sizeof(per_game) / sizeof(per_game[0]); i++)
        if (m->fn == per_game[i].fn && (!per_game[i].sig_has || strstr(m->sig, per_game[i].sig_has)))
            return !droid_game_in(per_game[i].games);
    return 0;
}

// By name and signature alone, ignoring the class. Unreal's own thunks (AndroidThunkJava_*) live in
// whichever package its Java uses, and java_method's two passes miss them when the class handle
// does not compare equal: answered from the stub ("answers 0 / null") while the phone answers 1.
jmethodID java_method_any(const char *name, const char *sig) {
    for (size_t i = 0; i < N_METHODS; i++) {
        const jmeth *m = &methods[i];
        if (strcmp(m->name, name) != 0 || !sig_eq(m->sig, sig)) continue;
        if (not_for_this_game(m)) continue;
        return (jmethodID)m;
    }
    return NULL;
}
jmethodID java_method(jclass cls, const char *name, const char *sig) {
    const char *cname = !placeholder(cls) ? (const char *)cls : NULL;
    if (cname && as_obj((jobject)cls)) cname = as_obj((jobject)cls)->cls;
    for (size_t pass = 0; pass < 2; pass++) // the class's own first, then by name + signature
        for (size_t i = 0; i < N_METHODS; i++) {
            const jmeth *m = &methods[i];
            if (strcmp(m->name, name) != 0 || !sig_eq(m->sig, sig)) continue;
            // Unreal's answer (/sdcard); every other game keeps FalsoJNI's, as before
            if (m->fn == env_ext_storage && !(droid_quirks & QUIRK_UNREAL)) continue;
            if (not_for_this_game(m)) continue;
            if (pass == 0 ? (cname && m->cls && class_matches(m->cls, cname)) : (!m->cls || !cname))
                return (jmethodID)m;
        }
    // Unity's ReflectionHelper from C#: the return type written as Object ("...)Ljava/lang/Object;")
    // for a method returning some class (Angry Birds 2: Task.addOnSuccessListener went to the empty
    // stub, its listener never ran). Only when nothing matched above: the same arguments, any
    // object result, the class's own entry.
    const char *ret = strrchr(sig, ')');
    if (cname && ret && !strcmp(ret, ")Ljava/lang/Object;")) {
        size_t args = (size_t)(ret - sig) + 1; // "(...)"
        for (size_t i = 0; i < N_METHODS; i++) {
            const jmeth *m = &methods[i];
            if (strcmp(m->name, name) != 0 || !m->cls || !class_matches(m->cls, cname) || not_for_this_game(m)) continue;
            const char *mret = strrchr(m->sig, ')');
            if (!mret || (size_t)(mret - m->sig) + 1 != args || (mret[1] != 'L' && mret[1] != '[')) continue;
            char head[256];
            if (args >= sizeof(head)) continue;
            memcpy(head, m->sig, args);
            head[args] = 0;
            char want[256];
            memcpy(want, sig, args);
            want[args] = 0;
            if (sig_eq(head, want)) return (jmethodID)m;
        }
    }
    return NULL;
}

// the APK scanner's list (tools/apk_scan.py): every Java method we answer, "class name sig"
void java_known_dump(FILE *f) {
    for (size_t i = 0; i < N_METHODS; i++)
        fprintf(f, "%s %s %s\n", methods[i].cls ? methods[i].cls : "*", methods[i].name, methods[i].sig);
}

int java_is_ours(jmethodID id) {
    return ((const jmeth *)id >= methods && (const jmeth *)id < methods + N_METHODS) || is_dynamic(id);
}

const char *java_sig(jmethodID id) {
    if (is_dynamic(id)) return ((const dyn_method *)id)->sig;
    return java_is_ours(id) ? ((const jmeth *)id)->sig : NULL;
}

// The Java calls in progress, a slot a thread: a game thread stuck in one of our answers (the
// thread report says "outside ARM code: in our C code", no calls) names it (java_busy_report)
#define BUSY_SLOTS 64
static struct { pthread_t th; const char *cls, *name, *sig; int64_t since; } busy[BUSY_SLOTS];
static pthread_mutex_t busy_lock = PTHREAD_MUTEX_INITIALIZER;
// each thread's own slot, taken once (no lock per call); only its outermost call counts (an
// answer calling back into Java stays the one shown)
static _Thread_local int busy_slot = -2, busy_depth;
static int busy_enter(const char *cls, const char *name, const char *sig) {
    if (busy_slot == -2) {
        busy_slot = -1;
        pthread_mutex_lock(&busy_lock);
        for (int i = 0; i < BUSY_SLOTS && busy_slot < 0; i++)
            if (!busy[i].th) busy[i].th = pthread_self(), busy_slot = i;
        pthread_mutex_unlock(&busy_lock);
    }
    if (busy_slot < 0 || busy_depth++) return -1;
    busy[busy_slot].cls = cls, busy[busy_slot].name = name, busy[busy_slot].sig = sig;
    __atomic_store_n(&busy[busy_slot].since, now_ns(), __ATOMIC_RELEASE);
    return busy_slot;
}
static void busy_leave(int slot) {
    if (busy_slot >= 0) busy_depth--;
    if (slot >= 0) __atomic_store_n(&busy[slot].since, 0, __ATOMIC_RELEASE);
}
void java_busy_report(void) { // (unity_host.c's thread report): the calls running for over 2 s
    int64_t t = now_ns();
    for (int i = 0; i < BUSY_SLOTS; i++) {
        const int64_t since = __atomic_load_n(&busy[i].since, __ATOMIC_ACQUIRE);
        if (since && t - since > 2000000000LL)
            droid_log("java: STILL IN %s.%s%s for %.1f s [pthread %p]", busy[i].cls ? busy[i].cls : "?", busy[i].name,
                      busy[i].sig ? busy[i].sig : "", (t - since) / 1e9, (void *)busy[i].th);
    }
}

jvalue java_call(jmethodID id, jobject self, const jvalue *args) {
    if (is_dynamic(id)) {
        const int slot = busy_enter("(dynamic)", "call", "");
        jvalue r = dyn_call((const dyn_method *)id, self, args);
        busy_leave(slot);
        return r;
    }
    static int traced;
    const jmeth *m = (const jmeth *)id;
    static int input_traced; // the input classes: what Unity asks of an event
    int input_cls = m->cls && (!strncmp(m->cls, "android/view/MotionEvent", 24) || !strncmp(m->cls, "android/view/KeyEvent", 21) ||
                               !strncmp(m->cls, "android/view/Input", 18));
    // a touch event's calls apart (the pad's events used the 120 up while a game loaded)
    static int touch_traced;
    const motion_data *tm = input_cls ? motion_of(self) : NULL;
    if (tm && tm->source == 0x1002 && touch_traced < 200) {
        touch_traced++;
        droid_log("java: touch call %s.%s%s (action %d)", m->cls, m->name, m->sig, tm->action);
    } else if (input_cls && input_traced < 120) {
        input_traced++;
        droid_log("java: input call %s.%s%s", m->cls, m->name, m->sig);
    } else if (traced < 300) {
        traced++;
        droid_log("java: call %s.%s%s self %p arg0 %#llx", m->cls ? m->cls : "*", m->name, m->sig, self,
                  (unsigned long long)(args ? args[0].j : 0));
    }
    const int slot = busy_enter(m->cls, m->name, m->sig);
    jvalue r = m->fn(self, args);
    busy_leave(slot);
    return r;
}

int java_is_object(jobject o) { return as_obj(o) != NULL; }

// Our objects: their class. A class: java/lang/Class. FalsoJNI's objects
// (strings naming what they stand for, e.g. "com/unity3d/player/UnityPlayerActivity"):
// that name, or java/lang/Object for "file:..." and other non-class strings.
jclass java_class_of(jobject o) {
    if (placeholder(o)) return find_class("java/lang/Object");
    jobj *j = as_obj(o);
    if (j) return find_class(j->cls);
    if (java_is_string(o)) return find_class("java/lang/String");
    if (is_class(o)) return find_class("java/lang/Class");
    const char *s = (const char *)o;
    size_t n = strnlen(s, 200);
    int looks_like_class = n > 2 && n < 200 && strchr(s, '/') && !strchr(s, ':') && !strchr(s, ' ');
    return find_class(looks_like_class ? s : "java/lang/Object");
}

jboolean java_instance_of(jobject o, jclass cls) {
    jobj *j = as_obj(o);
    if (!o) return JNI_FALSE;
    const char *want = !placeholder(cls) ? (const char *)cls : NULL;
    if (!j) return JNI_TRUE; // FalsoJNI's objects: Context / Activity checks pass
    if (!want || strcmp(want, "java/lang/Object") == 0) return JNI_TRUE;
    if (strcmp(j->cls, "java/lang/reflect/Proxy") == 0) return JNI_TRUE; // it implements what it was made for
    return class_matches(want, j->cls) ? JNI_TRUE : JNI_FALSE;
}

// Per-object fields of our classes (FalsoJNI keeps fields per name, for everyone).
static const struct {
    const char *cls, *name;
    int slot;
} our_fields[] = {
    { "android/os/Message", "what", 0 },
    { "android/os/Message", "arg1", 1 },
    { "android/os/Message", "arg2", 2 },
    { "android/os/Message", "obj", 3 },
    { "com/epicgames/ue4/GameActivity", "VersionCode", 4 },
    { "com/epicgames/ue4/PackageInfo", "versionCode", 5 },
    { "com/epicgames/ue4/PackageInfo", "versionName", 6 },
    { "com/epicgames/ue4/PackageInfo", "packageName", 7 },
    { "com/epicgames/ue4/ApplicationInfo", "packageName", 8 },
    { "com/halfbrick/mortar/HttpClient", "IsFinished", 0 },
    { "com/halfbrick/mortar/HttpClient", "RequestPointer", 1 },
    { "com/halfbrick/mortar/HttpClient", "Result", 2 },
    // the snapshot open result (all zero: a failure): isSuccess, data, snapshot, conflict, conflicting*Data
    { "com/halfbrick/mortar/SnapshotOpenResult", "isSuccess", 0 },
    { "com/halfbrick/mortar/SnapshotOpenResult", "data", 1 },
    { "com/halfbrick/mortar/SnapshotOpenResult", "snapshot", 2 },
    { "com/halfbrick/mortar/SnapshotOpenResult", "conflict", 3 },
    { "com/halfbrick/mortar/SnapshotOpenResult", "conflictingServerData", 1 },
    { "com/halfbrick/mortar/SnapshotOpenResult", "conflictingLocalData", 1 },
    { "com/halfbrick/mortar/AchievementsLoadResult", "isSuccessful", 0 },
    { "com/halfbrick/mortar/AchievementsLoadResult", "achievements", 1 },
    // Roblox's device-parameter objects. They were lost when the java_layer files were merged;
    // with no osVersion the engine reads null and drops Vulkan ("Android version is too old
    // to activate Vulkan"), the renderer falls back to GLES and the screen is black.
    { "com/roblox/engine/jni/model/DeviceParams", "appBuildVariant", 0 },
    { "com/roblox/engine/jni/model/DeviceParams", "appVersion", 1 },
    { "com/roblox/engine/jni/model/DeviceParams", "country", 2 },
    { "com/roblox/engine/jni/model/DeviceParams", "cpu64Bit", 3 },
    { "com/roblox/engine/jni/model/DeviceParams", "deviceName", 4 },
    { "com/roblox/engine/jni/model/DeviceParams", "deviceSku", 5 },
    { "com/roblox/engine/jni/model/DeviceParams", "deviceTotalMemoryMB", 6 },
    { "com/roblox/engine/jni/model/DeviceParams", "displayPhysicalHeightPixels", 7 },
    { "com/roblox/engine/jni/model/DeviceParams", "displayPhysicalWidthPixels", 8 },
    { "com/roblox/engine/jni/model/DeviceParams", "displayResolution", 9 },
    { "com/roblox/engine/jni/model/DeviceParams", "isChrome", 10 },
    { "com/roblox/engine/jni/model/DeviceParams", "isLowRamDevice", 11 },
    { "com/roblox/engine/jni/model/DeviceParams", "largeMemoryClass", 12 },
    { "com/roblox/engine/jni/model/DeviceParams", "lowMemoryKillerBackgroundAppThreshold", 13 },
    { "com/roblox/engine/jni/model/DeviceParams", "lowMemoryKillerForegroundAppThreshold", 14 },
    { "com/roblox/engine/jni/model/DeviceParams", "manufacturer", 15 },
    { "com/roblox/engine/jni/model/DeviceParams", "memoryClass", 16 },
    { "com/roblox/engine/jni/model/DeviceParams", "networkType", 17 },
    { "com/roblox/engine/jni/model/DeviceParams", "osVersion", 18 },
    { "com/roblox/engine/jni/model/DeviceParams", "socModel", 19 },
    { "com/roblox/engine/jni/model/DeviceParams", "testDeviceName", 20 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "appBuildVariant", 0 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "appVersion", 1 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "cpu64Bit", 2 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "deviceName", 3 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "deviceSku", 4 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "manufacturer", 5 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "osVersion", 6 },
    { "com/roblox/engine/jni/model/DeviceStaticParams", "socModel", 7 },
    { "com/roblox/engine/jni/model/PlatformParams", "assetFolderPath", 0 },
    { "com/roblox/engine/jni/model/PlatformParams", "dpiScale", 1 },
    { "com/roblox/engine/jni/model/PlatformParams", "isKeyboardDevice", 2 },
    { "com/roblox/engine/jni/model/PlatformParams", "isMouseDevice", 3 },
    { "com/roblox/engine/jni/model/PlatformParams", "isTouchDevice", 4 },
    { "com/roblox/engine/jni/model/PlatformParams", "viewportHeightMm", 5 },
    { "com/roblox/engine/jni/model/PlatformParams", "viewportWidthMm", 6 },
};
#define N_FIELDS (sizeof(our_fields) / sizeof(our_fields[0]))

jfieldID java_field(jclass cls, const char *name) {
    const char *cname = !placeholder(cls) ? (const char *)cls : NULL;
    if (!cname) return NULL;
    for (size_t i = 0; i < N_FIELDS; i++)
        if (strcmp(our_fields[i].cls, cname) == 0 && strcmp(our_fields[i].name, name) == 0)
            return (jfieldID)&our_fields[i];
    return NULL;
}

int java_is_our_field(jfieldID f) {
    return (const void *)f >= (const void *)our_fields && (const void *)f < (const void *)(our_fields + N_FIELDS);
}

jvalue java_get_field(jobject o, jfieldID f) {
    jobj *j = as_obj(o);
    jvalue zero;
    zero.j = 0;
    const __typeof__(our_fields[0]) *ff = (const __typeof__(our_fields[0]) *)f;
    if (!strncmp(ff->cls, "com/epicgames/", 14) && (!strcmp(ff->name, "VersionCode") || !strcmp(ff->name, "versionCode"))) { zero.i = droid_java_version_code; return zero; }
    if (!strncmp(ff->cls, "com/epicgames/", 14) && !strcmp(ff->name, "versionName")) { zero.l = jstr(droid_java_version_name ? droid_java_version_name : ""); return zero; }
    if (!strncmp(ff->cls, "com/epicgames/", 14) && !strcmp(ff->name, "packageName")) { zero.l = jstr(java_package ? java_package : ""); return zero; }
    int slot = ff->slot;
    return j ? j->field[slot] : zero;
}

void java_set_field(jobject o, jfieldID f, jvalue v) {
    jobj *j = as_obj(o);
    if (j) j->field[((const __typeof__(our_fields[0]) *)f)->slot] = v;
}

// Arguments from a signature: "(Ljava/lang/String;IJ)V" -> classes in order.
int java_arg_kinds(const char *sig, char *kinds, int max) {
    int n = 0;
    const char *s = sig ? strchr(sig, '(') : NULL;
    if (!s) return 0;
    for (s++; *s && *s != ')' && n < max;) {
        char k = *s;
        if (*s == '[') {
            while (*s == '[') s++;
            if (*s == 'L') s = strchr(s, ';');
            if (!s) break;
            s++;
            kinds[n++] = 'L';
            continue;
        }
        if (k == 'L') {
            s = strchr(s, ';');
            if (!s) break;
            s++;
            kinds[n++] = 'L';
            continue;
        }
        kinds[n++] = k;
        s++;
    }
    return n;
}

// ---- las funciones que gameactivity_host.c espera de Roblox ------------------------------
// (definidas en el java_layer del arbol del orquestador; se perdieron al copiar el mio y el
//  enlazador las pide: son los objetos que su motor usa para armarse)
void rbx_user_restore(long long id, const char *name, const char *disp) {
    (void)id; (void)name; (void)disp;
}
void *java_rbx_empty_list(void) { return (void *)new_list("java/util/ArrayList"); }

// InitParams' own strings (also lost in the merge): the base URL, the build variant and the
// user agent, as the real app answers them.
static jvalue rb_base_url(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("https://www.roblox.com")); }
static jvalue rb_build_variant(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("GoogleAndroidApp")); }
static jvalue rb_user_agent(jobject self, const jvalue *a) { (void)self; (void)a; return L(jstr("Roblox/AndroidApp")); }

// The device objects the engine reads before it picks a renderer. They must carry their
// public fields in jobj.field[] (our_fields above maps the names to the slots); an object
// with every field null is a device whose osVersion is empty, and the engine answers that
// by dropping Vulkan and falling back to GLES (a black screen here).
const char *gameactivity_rbx_assets(void); // gameactivity_host.c: the unpacked assets/ folder

static char rbx_osv[8];
static const char *rbx_os_version(void) {
    // The SDK int, NOT the release name: Roblox compares DeviceParams.osVersion against an API
    // level, and "11" read as API 11 is a phone older than Android 6 ("update your device to
int jni_build_sdk_int(void); // jni_impl.c: the platform's API level
    // Android 8 or above"). jni_build_sdk_int() is the same number Build.VERSION.SDK_INT gives,
    // so the two cannot disagree.
    snprintf(rbx_osv, sizeof(rbx_osv), "%d", jni_build_sdk_int());
    return rbx_osv;
}

static jvalue rbx_platform_params_body(void) {
    jobj *o = new_obj("com/roblox/engine/jni/model/PlatformParams");
    const char *assets = gameactivity_rbx_assets();
    o->field[0].l = jstr(assets && assets[0] ? assets : "");
    o->field[1].f = 1.0f; // dpiScale
    o->field[2].z = 0;    // keyboard: no (gamepad plus the pad's touch emulation)
    o->field[3].z = 0;    // mouse: no
    o->field[4].z = 1;    // touch: yes
    o->field[5].i = 65;   // viewport height mm (1080 px at 420 dpi)
    o->field[6].i = 116;  // viewport width mm (1920 px)
    return L((jobject)o);
}

static jvalue rbx_device_params_body(void) {
    extern const char *droid_version_name; // app_main.c
    jobj *o = new_obj("com/roblox/engine/jni/model/DeviceParams");
    o->field[0].l = jstr("GoogleAndroidApp");
    o->field[1].l = jstr(droid_version_name && droid_version_name[0] ? droid_version_name : "2.748.1527");
    o->field[2].l = jstr(strlen(droid_country()) == 2 ? droid_country() : "US"); // (a country: "419" isn't one)
    o->field[3].z = 1;                  // cpu64Bit
    o->field[4].l = jstr("24049RN28L"); // deviceName (the Build model)
    o->field[5].l = jstr("");
    o->field[6].i = 16384;              // deviceTotalMemoryMB (PS5 16 GB -> top memory/texture tier)
    o->field[7].i = 1080;
    o->field[8].i = 1920;
    o->field[9].l = jstr("1920x1080");
    o->field[10].z = 0;
    o->field[11].z = 0;
    o->field[12].i = 1024;              // largeMemoryClass
    o->field[15].l = jstr("Xiaomi");
    o->field[16].i = 512;               // memoryClass
    o->field[17].l = jstr("WIFI");
    o->field[18].l = jstr(rbx_os_version()); // osVersion: the one the SDK check reads
    o->field[19].l = jstr("");
    o->field[20].l = jstr("");
    return L((jobject)o);
}

static jvalue rbx_device_static_params_body(void) {
    extern const char *droid_version_name; // app_main.c
    jobj *o = new_obj("com/roblox/engine/jni/model/DeviceStaticParams");
    o->field[0].l = jstr("GoogleAndroidApp");
    o->field[1].l = jstr(droid_version_name && droid_version_name[0] ? droid_version_name : "2.748.1527");
    o->field[2].z = 1;                  // cpu64Bit
    o->field[3].l = jstr("24049RN28L");
    o->field[4].l = jstr("");
    o->field[5].l = jstr("Xiaomi");
    o->field[6].l = jstr(rbx_os_version()); // osVersion
    o->field[7].l = jstr("");
    return L((jobject)o);
}

static jvalue rbx_platform_params(jobject self, const jvalue *a) { (void)self; (void)a; return rbx_platform_params_body(); }
static jvalue rbx_device_params(jobject self, const jvalue *a) { (void)self; (void)a; return rbx_device_params_body(); }
static jvalue rbx_device_static_params(jobject self, const jvalue *a) { (void)self; (void)a; return rbx_device_static_params_body(); }

void *java_rbx_platform_params(void) { return rbx_platform_params_body().l; }
void *java_rbx_device_params(void) { return rbx_device_params_body().l; }

// la cuenta guardada: ninguna aqui (el juego pide una sesion nueva)
void rbx_user_snapshot(long long *id, char *name, size_t nl, char *disp, size_t dl) {
    if (id) *id = 0;
    if (name && nl) name[0] = 0;
    if (disp && dl) disp[0] = 0;
}
