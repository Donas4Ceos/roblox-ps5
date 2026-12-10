// ps5_keyboard.c — the PS5's own on-screen keyboard (libSceImeDialog) for a game that asks
// Android for its soft keyboard: one call, the text typed (UTF-8), for any engine's host.
//
// The dialog's parameters and the way to reach the library (the system loads it as a module, its
// functions looked up in it: a fake-signed title may not load a system library by path) are PC5's,
// tested on the console (bornaradusin/PC5, title/pc5_game_ps5.c, LGPL-2.1-or-later).

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "android_shim.h"

#ifndef DROID_PC

// SceImeDialogParam: the user, the keyboard's kind, languages, Enter's label, the input method, a
// filter, the options, the longest text and its buffer (UTF-16), where the panel goes on a
// 1920x1080 screen and from which of its edges, a placeholder and a title (UTF-16).
typedef struct {
    int32_t user_id, type;
    uint64_t languages;
    int32_t enter_label, input_method;
    void *filter;
    uint32_t option, max_text_length;
    uint16_t *text;
    float x, y;
    int32_t horizontal, vertical;
    const uint16_t *placeholder, *title;
    int8_t reserved[16];
} ime_param;
_Static_assert(sizeof(ime_param) == 96, "SceImeDialogParam is 96 bytes");
typedef struct { int32_t end_status; int8_t reserved[12]; } ime_result;
enum { IME_MODULE = 0x0096, IME_RUNNING = 1, IME_FINISHED = 2, IME_END_OK = 0, IME_CENTER = 1, IME_BOTTOM = 2,
       COMMON_DIALOG_ALREADY = (int)0x80B80002 };

int sceSysmoduleLoadModule(uint16_t id);
int sceUserServiceGetInitialUser(int32_t *user);
// libSceImeDialog's own functions, linked as any system library's (the SDK's stub library): the
// system binds them when the module is loaded (sceSysmoduleLoadModule), as a PS5 title does.
// (Looking them up by name - sceKernelDlsym, PC5's way - found none from a Hydroid title:
// "init 0 status 0 result 0 term 0", 2026-11-27. PC5's title runs with more rights.)
int sceImeDialogInit(const ime_param *param, const void *extended);
int sceImeDialogGetStatus(void);
int sceImeDialogGetResult(ime_result *result);
int sceImeDialogAbort(void);
int sceImeDialogTerm(void);

static struct {
    int looked, status;
    int (*init)(const ime_param *, const void *);
    int (*get_status)(void);
    int (*get_result)(ime_result *);
    int (*abort)(void);
    int (*term)(void);
    int (*common_init)(void);
} ime;

static int ime_find(void) {
    if (ime.looked) return ime.status == 0;
    ime.looked = 1;
    ime.status = sceSysmoduleLoadModule(IME_MODULE);
    droid_log("keyboard: the console's keyboard module: %s (%#x)", ime.status == 0 ? "loaded" : "not loaded", (unsigned)ime.status);
    if (ime.status != 0) return 0;
    // the functions' slots now: the console may leave them empty (the module came after the
    // title's start) - then there is no keyboard, never a jump to 0
    void *droid_import_now(const char *name); // app_main.c
    static const char *const needed[] = { "sceImeDialogInit", "sceImeDialogGetStatus", "sceImeDialogGetResult", "sceImeDialogTerm" };
    for (size_t i = 0; i < sizeof(needed) / sizeof(needed[0]); i++)
        if (!droid_import_now(needed[i])) {
            droid_log("keyboard: %s still has no code after the module was loaded: no keyboard", needed[i]);
            ime.status = -2;
            return 0;
        }
    droid_log("keyboard: the module's functions are there");
    ime.init = sceImeDialogInit;
    ime.get_status = sceImeDialogGetStatus;
    ime.get_result = sceImeDialogGetResult;
    ime.abort = sceImeDialogAbort;
    ime.term = sceImeDialogTerm;
    ime.common_init = NULL; // (not needed by the keyboard's own dialog; PC5 called it only when found)
    return 1;
}

// UTF-8 <-> UTF-16 (the Basic Multilingual Plane and surrogate pairs)
static size_t to_utf16(const char *s, uint16_t *out, size_t room) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    while (*p && n + 2 < room) {
        uint32_t c;
        if (*p < 0x80) c = *p++;
        else if ((*p & 0xe0) == 0xc0 && p[1]) c = (uint32_t)(*p & 0x1f) << 6 | (p[1] & 0x3f), p += 2;
        else if ((*p & 0xf0) == 0xe0 && p[1] && p[2]) c = (uint32_t)(*p & 0x0f) << 12 | (uint32_t)(p[1] & 0x3f) << 6 | (p[2] & 0x3f), p += 3;
        else if ((*p & 0xf8) == 0xf0 && p[1] && p[2] && p[3])
            c = (uint32_t)(*p & 0x07) << 18 | (uint32_t)(p[1] & 0x3f) << 12 | (uint32_t)(p[2] & 0x3f) << 6 | (p[3] & 0x3f), p += 4;
        else { p++; continue; }
        if (c >= 0x10000) {
            c -= 0x10000;
            out[n++] = (uint16_t)(0xd800 | (c >> 10));
            out[n++] = (uint16_t)(0xdc00 | (c & 0x3ff));
        } else out[n++] = (uint16_t)c;
    }
    out[n] = 0;
    return n;
}

static void to_utf8(const uint16_t *s, char *out, size_t room) {
    size_t n = 0;
    while (*s && n + 5 < room) {
        uint32_t c = *s++;
        if (c >= 0xd800 && c < 0xdc00 && *s >= 0xdc00 && *s < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (*s++ - 0xdc00);
        if (c < 0x80) out[n++] = (char)c;
        else if (c < 0x800) out[n++] = (char)(0xc0 | c >> 6), out[n++] = (char)(0x80 | (c & 0x3f));
        else if (c < 0x10000) out[n++] = (char)(0xe0 | c >> 12), out[n++] = (char)(0x80 | ((c >> 6) & 0x3f)), out[n++] = (char)(0x80 | (c & 0x3f));
        else out[n++] = (char)(0xf0 | c >> 18), out[n++] = (char)(0x80 | ((c >> 12) & 0x3f)), out[n++] = (char)(0x80 | ((c >> 6) & 0x3f)), out[n++] = (char)(0x80 | (c & 0x3f));
    }
    out[n] = 0;
}

// The console's keyboard, until the user is done: 1 = text typed (in out, UTF-8), 0 = cancelled,
// below 0 = no keyboard on this console (the caller's own stand-in then). One at a time.
int droid_keyboard_ask(const char *title, const char *initial, int max_chars, char *out, size_t out_room) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    static uint16_t text[512], title16[128];
    if (out_room) out[0] = 0;
    pthread_mutex_lock(&one);
    if (!ime_find()) {
        pthread_mutex_unlock(&one);
        return ime.status < 0 ? ime.status : -1;
    }
    if (ime.common_init) {
        int rc = ime.common_init();
        if (rc && rc != COMMON_DIALOG_ALREADY) droid_log("keyboard: common dialog rc %#x", (unsigned)rc);
    }
    to_utf16(initial, text, sizeof(text) / sizeof(text[0]));
    to_utf16(title && *title ? title : "Type into the game", title16, sizeof(title16) / sizeof(title16[0]));
    ime_param param;
    memset(&param, 0, sizeof(param));
    param.user_id = -1;
    (void)sceUserServiceGetInitialUser(&param.user_id);
    const uint32_t cap = (uint32_t)(sizeof(text) / sizeof(text[0])) - 1;
    param.max_text_length = max_chars > 0 && (uint32_t)max_chars < cap ? (uint32_t)max_chars : cap;
    param.text = text;
    param.x = 960.0f; // at the bottom, in the middle
    param.y = 1040.0f;
    param.horizontal = IME_CENTER;
    param.vertical = IME_BOTTOM;
    param.title = title16;
    int rc = ime.init(&param, NULL);
    if (rc < 0) {
        droid_log("keyboard: the console's keyboard didn't open (%#x)", (unsigned)rc);
        pthread_mutex_unlock(&one);
        return rc;
    }
    droid_log("keyboard: open");
    const struct timespec tick = { 0, 16000000 };
    int status;
    for (int i = 0; (status = ime.get_status()) == IME_RUNNING && i < 60 * 60 * 10; i++) nanosleep(&tick, NULL); // 10 min at most
    if (status == IME_RUNNING && ime.abort) {
        (void)ime.abort();
        for (int i = 0; i < 60 && (status = ime.get_status()) == IME_RUNNING; i++) nanosleep(&tick, NULL);
    }
    ime_result result;
    memset(&result, 0, sizeof(result));
    rc = status == IME_FINISHED ? ime.get_result(&result) : -1;
    (void)ime.term();
    const int ok = rc >= 0 && result.end_status == IME_END_OK;
    if (ok) to_utf8(text, out, out_room);
    // never the text itself: it can be a password (it was, in the log: Genshin Impact's sign-in, 2026-11-27)
    droid_log("keyboard: closed (%s)%s", ok ? "text typed" : rc < 0 ? "no result" : "cancelled", ok ? ", its length only is logged" : "");
    if (ok) droid_log("keyboard: %zu character(s)", strlen(out));
    pthread_mutex_unlock(&one);
    return ok ? 1 : rc < 0 ? rc : 0;
}

#else // the PC test runner: no console keyboard

int droid_keyboard_ask(const char *title, const char *initial, int max_chars, char *out, size_t out_room) {
    (void)title; (void)initial; (void)max_chars;
    if (out_room) out[0] = 0;
    return -1;
}

#endif
