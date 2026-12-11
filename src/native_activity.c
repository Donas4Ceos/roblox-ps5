// native_activity.c — Android's NativeActivity for a game built on
// android_native_app_glue: the activity and its callbacks, the looper the
// game thread polls (ALooper), the input queue (AInputQueue) the DualSense
// feeds, and AConfiguration.

#include "native_activity.h"
#include "droid_locale.h"
#include "arm_cpu.h"

#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "game_settings.h"
#include "android_shim.h"

void arm_sig_point(void); // arm_cpu.cpp: the GC pause for a thread between waits

// ---- ALooper: poll() over the fds the game added, one looper per thread -----------------
// As Android: each thread that prepares one has its own, with a pipe ALooper_wake writes to
// (Shadow Fight 3: Unity stopped a thread of its looping in ALooper_pollOnce(-1) with
// ALooper_wake, then joined it; ours had one looper for everyone and a wake that did nothing:
// the join waited forever, the game's downloads with it). The wait goes in short steps: the
// game's GC pause reaches the thread between them.

#define ALOOPER_POLL_WAKE (-1)
#define ALOOPER_POLL_CALLBACK (-2)
#define ALOOPER_POLL_TIMEOUT (-3)
#define ALOOPER_POLL_ERROR (-4)
#define ALOOPER_EVENT_INPUT 1
#define MAX_FDS 16

typedef int (*looper_callback)(int fd, int events, void *data);

typedef struct {
    struct {
        int fd, ident, events;
        looper_callback callback;
        void *data;
    } fds[MAX_FDS];
    int count;
    int wake[2]; // ALooper_wake's pipe (-1: not made yet)
    pthread_mutex_t lock;
    struct droid_choreographer *choreo; // its AChoreographer (made by AChoreographer_getInstance)
} droid_looper;

static int choreo_due(droid_looper *l, int64_t *wait_ns); // (below: the AChoreographer)
void droid_activity_low_memory(void); // (below: onLowMemory)

static droid_looper the_looper = { .wake = { -1, -1 }, .lock = PTHREAD_MUTEX_INITIALIZER }; // the first thread's
static int the_looper_taken;
static __thread droid_looper *my_looper;

static int looper_trace(void) {
    static int on = -1;
    extern int droid_x86_game; // X86Native: on while its frames stop after the first (stage 16)
    if (on < 0) on = getenv("DROID_LOOPER_TRACE") != NULL || droid_x86_game;
    static int lines;
    return on && lines++ < 300;
}

static void looper_wake_pipe(droid_looper *l) {
    if (l->wake[0] >= 0) return;
    if (pipe(l->wake) != 0) {
        l->wake[0] = l->wake[1] = -1;
        return;
    }
    fcntl(l->wake[0], F_SETFL, fcntl(l->wake[0], F_GETFL) | O_NONBLOCK);
    fcntl(l->wake[1], F_SETFL, fcntl(l->wake[1], F_GETFL) | O_NONBLOCK);
}

static void *ALooper_prepare(int opts) {
    (void)opts;
    if (my_looper) return my_looper;
    if (!__atomic_exchange_n(&the_looper_taken, 1, __ATOMIC_ACQ_REL)) {
        my_looper = &the_looper;
    } else {
        droid_looper *l = calloc(1, sizeof(*l));
        if (!l) return &the_looper;
        pthread_mutex_init(&l->lock, NULL);
        l->wake[0] = l->wake[1] = -1;
        my_looper = l;
    }
    looper_wake_pipe(my_looper);
    if (looper_trace()) droid_log("looper: prepare thread %lu -> %p (wake %d/%d)", (unsigned long)pthread_self(),
                                  (void *)my_looper, my_looper->wake[0], my_looper->wake[1]);
    return my_looper;
}

// a thread that never prepared one (the UI thread: Java made its looper) shares the first
static void *ALooper_forThread(void) { return my_looper ? my_looper : (void *)&the_looper; }

static int ALooper_addFd(droid_looper *l, int fd, int ident, int events, looper_callback cb,
                         void *data) {
    if (!l) l = &the_looper;
    pthread_mutex_lock(&l->lock);
    int i;
    for (i = 0; i < l->count && l->fds[i].fd != fd; i++) {}
    if (i == l->count) {
        if (l->count == MAX_FDS) {
            pthread_mutex_unlock(&l->lock);
            return -1;
        }
        l->count++;
    }
    l->fds[i].fd = fd;
    l->fds[i].ident = ident;
    l->fds[i].events = events;
    // an ARM64 game's callback runs in the JIT
    l->fds[i].callback = droid_arm_game ? (looper_callback)arm_callback((uint64_t)cb) : cb;
    l->fds[i].data = data;
    pthread_mutex_unlock(&l->lock);
    if (looper_trace()) droid_log("looper: addFd %p thread %lu fd %d ident %d cb %p data %p", (void *)l,
                                  (unsigned long)pthread_self(), fd, ident, (void *)cb, data);
    if (l->wake[1] >= 0) { char b = 1; (void)!write(l->wake[1], &b, 1); } // a poll under way sees it
    return 1;
}

// sensors.c: its queues' pipes on the game's looper
int droid_looper_add_fd(void *looper, int fd, int ident, void *callback, void *data) {
    return ALooper_addFd((droid_looper *)looper, fd, ident, 1 /* ALOOPER_EVENT_INPUT */, (looper_callback)callback, data);
}
static int ALooper_removeFd(droid_looper *l, int fd);
int droid_looper_remove_fd(void *looper, int fd) { return ALooper_removeFd((droid_looper *)looper, fd); }
static int ALooper_removeFd(droid_looper *l, int fd) {
    if (!l) l = &the_looper;
    pthread_mutex_lock(&l->lock);
    for (int i = 0; i < l->count; i++) {
        if (l->fds[i].fd != fd) continue;
        l->fds[i] = l->fds[--l->count];
        pthread_mutex_unlock(&l->lock);
        return 1;
    }
    pthread_mutex_unlock(&l->lock);
    return 0;
}

static int64_t looper_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int looper_poll_once(int timeout_ms, int *out_fd, int *out_events, void **out_data) {
    droid_looper *l = my_looper ? my_looper : &the_looper;
    extern int droid_x86_game;
    if (droid_x86_game) { // its callbacks are the library's own native code: a 1 MB signal stack here too
        void x86_altstack_here(void); // x86_imports.c
        x86_altstack_here();
    }
    { // which loopers get polled, by which threads (once each: a queue on one nobody polls is never read)
        static struct { void *l; unsigned long th; } seen[16];
        static int nseen;
        int k = 0;
        for (; k < nseen && !(seen[k].l == l && seen[k].th == (unsigned long)pthread_self()); k++) {
        }
        if (k == nseen && nseen < 16) {
            seen[nseen].l = l, seen[nseen].th = (unsigned long)pthread_self(), nseen++;
            droid_log("looper: %p polled by thread %lu (%d fds)", (void *)l, (unsigned long)pthread_self(), l->count);
        }
    }
    int64_t until = timeout_ms < 0 ? -1 : looper_now_ms() + timeout_ms;
    for (;;) {
        struct pollfd p[MAX_FDS + 1];
        pthread_mutex_lock(&l->lock);
        int n = l->count;
        for (int i = 0; i < n; i++) {
            p[i].fd = l->fds[i].fd;
            p[i].events = POLLIN;
            p[i].revents = 0;
        }
        pthread_mutex_unlock(&l->lock);
        int wake_at = -1;
        if (l->wake[0] >= 0) {
            wake_at = n;
            p[n].fd = l->wake[0];
            p[n].events = POLLIN;
            p[n].revents = 0;
        }
        int total = n + (wake_at >= 0);
        int step = 20; // ms: the GC's pause between steps
        if (until >= 0) {
            int64_t left = until - looper_now_ms();
            if (left <= 0) step = 0;
            else if (left < step) step = (int)left;
        }
        if (l->choreo) { // the AChoreographer's callbacks: run here, on its thread, at their vblank
            int64_t wait = 0;
            if (choreo_due(l, &wait)) return ALOOPER_POLL_CALLBACK;
            if (wait > 0) {
                const int64_t ms = (wait + 999999) / 1000000;
                if (ms < step) step = (int)ms;
            }
        }
        int r = poll(p, (nfds_t)total, step);
        arm_sig_point();
        if (r < 0 && errno != EINTR) return ALOOPER_POLL_ERROR;
        if (r <= 0) {
            if (until >= 0 && looper_now_ms() >= until) return ALOOPER_POLL_TIMEOUT;
            continue;
        }
        if (wake_at >= 0 && (p[wake_at].revents & POLLIN)) { // woken: the pipe emptied
            char b[64];
            while (read(l->wake[0], b, sizeof(b)) > 0) {}
            if (r == 1) return ALOOPER_POLL_WAKE;
        }
        for (int i = 0; i < n; i++) {
            if (!(p[i].revents & POLLIN)) continue;
            pthread_mutex_lock(&l->lock);
            int k;
            for (k = 0; k < l->count && l->fds[k].fd != p[i].fd; k++) {}
            if (k == l->count) {
                pthread_mutex_unlock(&l->lock);
                continue;
            }
            int ident = l->fds[k].ident;
            looper_callback cb = l->fds[k].callback;
            void *data = l->fds[k].data;
            pthread_mutex_unlock(&l->lock);
            if (cb) {
                if (cb(p[i].fd, ALOOPER_EVENT_INPUT, data) == 0) ALooper_removeFd(l, p[i].fd);
                return ALOOPER_POLL_CALLBACK;
            }
            if (out_fd) *out_fd = p[i].fd;
            if (out_events) *out_events = ALOOPER_EVENT_INPUT;
            if (out_data) *out_data = data;
            if (looper_trace()) droid_log("looper: poll %p thread %lu -> fd %d ident %d", (void *)l,
                                          (unsigned long)pthread_self(), p[i].fd, ident);
            return ident;
        }
        if (wake_at >= 0 && (p[wake_at].revents & POLLIN)) return ALOOPER_POLL_WAKE;
    }
}

// A zero-timeout poll in a tight loop: Roblox's android_main called ALooper_pollOnce(0) ~250 000
// times a second with nothing to read, a whole CPU spinning - and on the console that CPU can be
// the SMT sibling of the render thread's (2026-12-09). After 64 in a row that found nothing, each
// waits up to 1 ms instead: an fd that becomes ready (input, ALooper_wake) still ends it at once,
// and a callback that falls due runs as before. Anything found: back to answering at once.
static int ALooper_pollOnce(int timeout_ms, int *out_fd, int *out_events, void **out_data) {
    static __thread int idle_polls;
    const int r = looper_poll_once(timeout_ms == 0 && idle_polls >= 64 ? 1 : timeout_ms, out_fd, out_events, out_data);
    if (timeout_ms == 0 && r == ALOOPER_POLL_TIMEOUT) {
        if (idle_polls < 64) idle_polls++;
    } else {
        idle_polls = 0;
    }
    return r;
}

static int ALooper_pollAll(int timeout_ms, int *out_fd, int *out_events, void **out_data) {
    int r;
    while ((r = ALooper_pollOnce(timeout_ms, out_fd, out_events, out_data)) ==
           ALOOPER_POLL_CALLBACK) {}
    return r;
}

static void ALooper_wake(droid_looper *l) {
    if (!l) l = &the_looper;
    looper_wake_pipe(l);
    if (l->wake[1] >= 0) {
        char b = 1;
        (void)!write(l->wake[1], &b, 1);
    }
}
static void ALooper_acquire(droid_looper *l) { (void)l; }
static void ALooper_release(droid_looper *l) { (void)l; }

// ---- AChoreographer: the NDK's frame clock --------------------------------------------------
// Unreal 5 takes its frame times from it on a looper thread of its own: NULL was its fatal error at
// start ("Choreographer was null (wrong thread?)", Fortnite, 2026-11-29). A thread's looper has one;
// what is posted to it runs in that thread's ALooper_pollOnce at the screen's next vblank (the one
// java_layer.c's Choreographer saw), with that vblank's time. Unreal games only: Swappy (Unity's
// frame pacing) takes the Java Choreographer when this one is NULL, as it always did here.
extern volatile int64_t droid_vblank_ns; // java_layer.c: the last vblank (MONOTONIC ns)
#define CHOREO_PERIOD 16666667LL
#define CHOREO_MAX 64
enum { CB_FRAME, CB_VSYNC, CB_RATE };
typedef struct droid_choreographer {
    struct { void *fn, *data; int64_t due; int kind; } cbs[CHOREO_MAX];
    int n;
    pthread_mutex_t lock;
    droid_looper *l;
    struct { void *fn, *data; } rates[8];
    int n_rates;
    int64_t vsync_id;
} droid_choreographer;
typedef struct { int64_t frame_ns, vsync_id; } choreo_frame_data; // AChoreographerFrameCallbackData

static int64_t choreo_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}
// the first vblank at or after t (the screen's own grid when it is known, else a 60 Hz one)
static int64_t choreo_vblank_after(int64_t t) {
    const int64_t v = droid_vblank_ns;
    if (v && t - v < 1000000000LL && t - v > -1000000000LL) {
        if (t <= v) return v;
        return v + ((t - v + CHOREO_PERIOD - 1) / CHOREO_PERIOD) * CHOREO_PERIOD;
    }
    return ((t + CHOREO_PERIOD - 1) / CHOREO_PERIOD) * CHOREO_PERIOD;
}
static void *choreo_fn(void *fn) { return droid_arm_game ? arm_callback((uint64_t)fn) : fn; }

static droid_choreographer *AChoreographer_getInstance(void) {
    if (!(droid_quirks & QUIRK_UNREAL)) return NULL; // (as before for every other game)
    { // Swappy (Android's frame pacing library): NULL, as always here - it then takes the Java
        // Choreographer (java_layer.c), its way in Unity games; on ours Fortnite's RHI thread
        // crashed in Swappy's pthread_mutex_unlock (2026-11-29)
        extern uint64_t arm_guest_reg(int i);
        extern void *arm_module_at(uint64_t addr, const char **name, const char **path);
        const char *who = NULL;
        // Now given to Swappy too (tools.txt "NoSwappyChoreographer": NULL as before): without it
        // Swappy (Android 11's path) never got the refresh rate (AChoreographer_registerRefreshRateCallback),
        // so its display timings stayed 0; a setting changed later (the game's setUseAffinity)
        // restarted its filter threads with a 0 refresh period, and one spun for ever in
        // "while (t < now) t += period": half the CPU, Fortnite under 1 fps (2026-11-29)
        if (arm_module_at(arm_guest_reg(30), &who, NULL) && who && strstr(who, "swappy")) {
            if (droid_tool("NoSwappyChoreographer")) return NULL;
            static int told;
            droid_looper *sl = my_looper ? my_looper : &the_looper;
            if (told++ < 4) droid_log("choreographer: Swappy takes the native one (thread %lu, looper %p, %s)", (unsigned long)pthread_self(),
                                      (void *)sl, sl->choreo ? "the looper's one" : "a new one");
        }
    }
    droid_looper *l = my_looper ? my_looper : (droid_looper *)ALooper_prepare(0); // (Android: the thread's looper)
    if (!l->choreo) {
        droid_choreographer *c = calloc(1, sizeof(*c));
        if (!c) return NULL;
        pthread_mutex_init(&c->lock, NULL);
        c->l = l;
        l->choreo = c;
        droid_log("choreographer: one for thread %lu (its looper %p): frame callbacks at the screen's vblanks",
                  (unsigned long)pthread_self(), (void *)l);
    }
    return l->choreo;
}
static unsigned long choreo_posted[3], choreo_ran[3];
static void choreo_post(droid_choreographer *c, void *fn, void *data, int64_t delay_ms, int kind) {
    if (!c || !fn) return;
    __atomic_add_fetch(&choreo_posted[kind], 1, __ATOMIC_RELAXED);
    if (choreo_posted[kind] <= 3)
        droid_log("choreographer: a %s callback posted (thread %lu, delay %lld ms, looper %p, %d waiting)",
                  kind == CB_FRAME ? "frame" : kind == CB_VSYNC ? "vsync" : "refresh-rate", (unsigned long)pthread_self(),
                  (long long)delay_ms, (void *)c->l, c->n);
    pthread_mutex_lock(&c->lock);
    if (c->n < CHOREO_MAX) {
        c->cbs[c->n].fn = choreo_fn(fn);
        c->cbs[c->n].data = data;
        c->cbs[c->n].due = choreo_now() + (delay_ms > 0 ? delay_ms * 1000000LL : 0);
        c->cbs[c->n].kind = kind;
        c->n++;
    }
    pthread_mutex_unlock(&c->lock);
    if (c->l->wake[1] >= 0) { char b = 1; (void)!write(c->l->wake[1], &b, 1); } // (a poll under way: its wait again)
}
static void AChoreographer_postFrameCallback(droid_choreographer *c, void *fn, void *data) { choreo_post(c, fn, data, 0, CB_FRAME); }
static void AChoreographer_postFrameCallback64(droid_choreographer *c, void *fn, void *data) { choreo_post(c, fn, data, 0, CB_FRAME); }
static void AChoreographer_postFrameCallbackDelayed(droid_choreographer *c, void *fn, void *data, long ms) {
    choreo_post(c, fn, data, ms, CB_FRAME);
}
static void AChoreographer_postFrameCallbackDelayed64(droid_choreographer *c, void *fn, void *data, uint32_t ms) {
    choreo_post(c, fn, data, ms, CB_FRAME);
}
static int AChoreographer_postVsyncCallback(droid_choreographer *c, void *fn, void *data) {
    choreo_post(c, fn, data, 0, CB_VSYNC);
    return 0;
}
// the refresh rate's listeners: told the rate (60 Hz) once, on the looper's thread
static void AChoreographer_registerRefreshRateCallback(droid_choreographer *c, void *fn, void *data) {
    if (!c || !fn) return;
    pthread_mutex_lock(&c->lock);
    if (c->n_rates < 8) c->rates[c->n_rates].fn = fn, c->rates[c->n_rates].data = data, c->n_rates++;
    pthread_mutex_unlock(&c->lock);
    choreo_post(c, fn, data, 0, CB_RATE);
}
static void AChoreographer_unregisterRefreshRateCallback(droid_choreographer *c, void *fn, void *data) {
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < c->n_rates; i++)
        if (c->rates[i].fn == fn && c->rates[i].data == data) c->rates[i] = c->rates[--c->n_rates];
    void *host = choreo_fn(fn);
    for (int i = 0; i < c->n;)
        if (c->cbs[i].kind == CB_RATE && c->cbs[i].fn == host && c->cbs[i].data == data) c->cbs[i] = c->cbs[--c->n];
        else i++;
    pthread_mutex_unlock(&c->lock);
}
static int64_t AChoreographerFrameCallbackData_getFrameTimeNanos(const choreo_frame_data *d) { return d ? d->frame_ns : 0; }
static size_t AChoreographerFrameCallbackData_getFrameTimelinesLength(const choreo_frame_data *d) { (void)d; return 1; }
static size_t AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex(const choreo_frame_data *d) { (void)d; return 0; }
static int64_t AChoreographerFrameCallbackData_getFrameTimelineVsyncId(const choreo_frame_data *d, size_t i) {
    (void)i;
    return d ? d->vsync_id : 0;
}
static int64_t AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(const choreo_frame_data *d, size_t i) {
    (void)i;
    return d ? d->frame_ns + 2 * CHOREO_PERIOD : 0;
}
static int64_t AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos(const choreo_frame_data *d, size_t i) {
    (void)i;
    return d ? d->frame_ns + CHOREO_PERIOD : 0;
}

// in ALooper_pollOnce of the looper's thread: the callbacks whose vblank has come, run now (1),
// else how long until the next one (*wait_ns; 0: none waiting)
static int choreo_due(droid_looper *l, int64_t *wait_ns) {
    droid_choreographer *c = l->choreo;
    *wait_ns = 0;
    if (!c) return 0;
    struct { void *fn, *data; int kind; } run[CHOREO_MAX];
    int n = 0;
    const int64_t now = choreo_now();
    int64_t frame = 0, next = 0;
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < c->n;) {
        const int64_t at = c->cbs[i].kind == CB_RATE ? c->cbs[i].due : choreo_vblank_after(c->cbs[i].due);
        if (at <= now) {
            run[n].fn = c->cbs[i].fn, run[n].data = c->cbs[i].data, run[n].kind = c->cbs[i].kind, n++;
            if (at > frame) frame = at;
            c->cbs[i] = c->cbs[--c->n];
        } else {
            if (!next || at < next) next = at;
            i++;
        }
    }
    const int64_t id = n ? ++c->vsync_id : 0;
    pthread_mutex_unlock(&c->lock);
    if (!n) {
        *wait_ns = next ? next - now : 0;
        return 0;
    }
    if (!frame) frame = now;
    static int told;
    if (told++ < 3) droid_log("choreographer: frame callbacks run (%d, frame time %lld)", n, (long long)frame);
    choreo_frame_data d = { frame, id };
    for (int i = 0; i < n; i++) __atomic_add_fetch(&choreo_ran[run[i].kind], 1, __ATOMIC_RELAXED);
    {
        static int64_t said;
        extern int droid_x86_game;
        if (now - said > (droid_x86_game ? 1000000000LL : 5000000000LL)) {
            said = now;
            droid_log("choreographer: callbacks posted / run so far: frame %lu / %lu, vsync %lu / %lu, refresh-rate %lu / %lu (thread %lu)",
                      choreo_posted[0], choreo_ran[0], choreo_posted[1], choreo_ran[1], choreo_posted[2], choreo_ran[2],
                      (unsigned long)pthread_self());
        }
    }
    for (int i = 0; i < n; i++) {
        if (run[i].kind == CB_FRAME) ((void (*)(int64_t, void *))run[i].fn)(frame, run[i].data);
        else if (run[i].kind == CB_VSYNC) ((void (*)(const void *, void *))run[i].fn)(&d, run[i].data);
        else ((void (*)(int64_t, void *))run[i].fn)(CHOREO_PERIOD, run[i].data);
    }
    return 1;
}

// ---- AInputQueue: events from the DualSense, a pipe wakes the looper ----

#define QUEUE_SIZE 256

typedef struct {
    int fds[2];
    droid_input_event events[QUEUE_SIZE];
    unsigned head, tail;
    pthread_mutex_t lock;
} droid_input_queue;

static droid_input_queue the_queue = { .fds = { -1, -1 }, .lock = PTHREAD_MUTEX_INITIALIZER };

static void AInputQueue_attachLooper(droid_input_queue *q, droid_looper *l, int ident,
                                     looper_callback cb, void *data) {
    droid_log("activity: input queue attached to looper %p (ident %d, callback %p, fd %d)", (void *)l, ident,
              (void *)cb, q->fds[0]);
    ALooper_addFd(l, q->fds[0], ident, ALOOPER_EVENT_INPUT, cb, data);
}

static void AInputQueue_detachLooper(droid_input_queue *q) {
    ALooper_removeFd(&the_looper, q->fds[0]);
}

static int AInputQueue_hasEvents(droid_input_queue *q) {
    return q->head != q->tail ? 1 : 0;
}

static int AInputQueue_getEvent(droid_input_queue *q, droid_input_event **out) {
    char byte;
    pthread_mutex_lock(&q->lock);
    if (q->head == q->tail) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    (void)read(q->fds[0], &byte, 1);
    *out = &q->events[q->tail % QUEUE_SIZE];
    q->tail++;
    pthread_mutex_unlock(&q->lock);
    static int told; // the first events the game takes (where the pad stops, if it does)
    if (told++ < 12)
        droid_log("activity: the game takes an input event: type %d, source %#x, key %d, action %d", (*out)->type,
                  (*out)->source, (*out)->keycode, (*out)->action);
    return 0;
}

static int AInputQueue_preDispatchEvent(droid_input_queue *q, droid_input_event *e) {
    (void)q; (void)e;
    return 0;
}

static void AInputQueue_finishEvent(droid_input_queue *q, droid_input_event *e, int handled) {
    (void)q; (void)e; (void)handled;
}

static droid_window window; // (set up below)
void activity_push_input(const droid_input_event *in) {
    droid_input_queue *q = &the_queue;
    if (q->fds[1] < 0) return;
    // Unreal games: our touch (fingers, 0-1 positions: the PC's mouse, the touchpad) as Android's
    // touchscreen MotionEvent, the first finger (it came as an unknown type: UE's buttons never
    // clicked). Other games: as before (Unity, cocos, GTA have their own input paths).
    droid_input_event touch;
    const droid_input_event *e = in;
    // The Infinity Blade ports: the touchpad does nothing (the user: as a touchscreen and its click
    // as Select it kept opening the port's menus during fights; the right stick slashes)
    static int ib_game = -1;
    if (ib_game < 0) ib_game = droid_game_in("com.ib3port.,com.ib2port.,com.ib1port.") != 0;
    if (ib_game && in->type == 1 && in->keycode == 109) return;
    if (in->type == DROID_EVENT_TOUCH && (droid_quirks & QUIRK_UNREAL)) {
        static int down;
        static float last_x, last_y;
        int now = in->axes[0] > 0;
        if (!now && !down) return;
        if (now) {
            last_x = in->axes[1] * (float)window.width;
            last_y = in->axes[2] * (float)window.height;
        }
        memset(&touch, 0, sizeof(touch));
        touch.type = 2;          // AINPUT_EVENT_TYPE_MOTION
        touch.source = 0x1002;   // AINPUT_SOURCE_TOUCHSCREEN
        touch.action = now ? (down ? 2 : 0) : 1; // MOVE / DOWN / UP
        touch.axes[0] = last_x;  // AXIS_X (getX)
        touch.axes[1] = last_y;  // AXIS_Y (getY)
        touch.axes[2] = now ? 1.0f : 0.0f; // AXIS_PRESSURE
        down = now;
        e = &touch;
    }
    pthread_mutex_lock(&q->lock);
    int queued = 0;
    if (q->head - q->tail < QUEUE_SIZE) {
        q->events[q->head % QUEUE_SIZE] = *e;
        q->head++;
        char byte = 1;
        (void)write(q->fds[1], &byte, 1);
        queued = 1;
    }
    const unsigned waiting = q->head - q->tail;
    pthread_mutex_unlock(&q->lock);
    static int told; // the first events queued, and a full queue (the game never takes them)
    if (e->type == 1 && told < 12) {
        told++;
        droid_log("activity: pad event queued: key %d, action %d, source %#x (%u waiting)", e->keycode, e->action, e->source,
                  waiting);
    }
    static int full_told;
    if (!queued && full_told++ < 3) droid_log("activity: input queue full (%u waiting): the game doesn't take its events", waiting);
}

// ---- AConfiguration: a TV, landscape, English -----------------------------

typedef struct { int unused; } droid_config;

static droid_config *AConfiguration_new(void) { return calloc(1, sizeof(droid_config)); }
static void AConfiguration_delete(droid_config *c) { free(c); }
static void AConfiguration_fromAssetManager(droid_config *c, void *am) { (void)c; (void)am; }
static int32_t cfg_zero(droid_config *c) { (void)c; return 0; }
static int32_t AConfiguration_getOrientation(droid_config *c) { (void)c; return phone_view() ? 1 : 2; } // port / land
static int32_t AConfiguration_getDensity(droid_config *c) { (void)c; return 320; }
static int32_t AConfiguration_getScreenSize(droid_config *c) { (void)c; return 4; } // xlarge
static int32_t AConfiguration_getSdkVersion(droid_config *c) { (void)c; return 30; }
static int32_t AConfiguration_getUiModeType(droid_config *c) { (void)c; return 4; } // TV
static int32_t AConfiguration_getTouchscreen(droid_config *c) { (void)c; return 1; } // none
static void AConfiguration_getLanguage(droid_config *c, char *out) { (void)c; out[0] = droid_lang()[0]; out[1] = droid_lang()[1]; }
static void AConfiguration_getCountry(droid_config *c, char *out) { // (two letters: "419" has none - US)
    (void)c;
    const char *k = strlen(droid_country()) == 2 ? droid_country() : "US";
    out[0] = k[0], out[1] = k[1];
}

// ---- the activity --------------------------------------------------------

static droid_activity_callbacks callbacks;
static droid_activity activity;
static droid_window window = { .width = 1920, .height = 1080 };
static char obb_dir[300];

void activity_set_obb(const char *dir) { snprintf(obb_dir, sizeof(obb_dir), "%s", dir); }

static int32_t ANativeWindow_getWidth(droid_window *w) { return w->width; }
static int32_t ANativeWindow_getHeight(droid_window *w) { return w->height; }
static int32_t ANativeWindow_getFormat(droid_window *w) { (void)w; return 1; } // RGBA_8888
static int32_t ANativeWindow_setBuffersGeometry(droid_window *w, int32_t wd, int32_t h, int32_t f) {
    (void)w; (void)wd; (void)h; (void)f;
    return 0;
}
static void ANativeWindow_acquire(droid_window *w) { (void)w; }
static void ANativeWindow_release(droid_window *w) { (void)w; }
static void ANativeActivity_finish(droid_activity *a) { (void)a; droid_log("game asked to finish"); }
static void ANativeActivity_setWindowFlags(droid_activity *a, uint32_t add, uint32_t remove) {
    (void)a; (void)add; (void)remove;
}

// (its size: the game's screen, 1080x1920 in the phone view; set when it's first asked for)
static droid_window *sized(void) {
    window.width = droid_game_w, window.height = droid_game_h;
    return &window;
}
droid_window *activity_window(void) { return sized(); }
void *activity_window_ptr(void) { return sized(); }

// set by the app: run after the native onCreate, before onStart (an Unreal game's GameActivity
// natives, as its Java onCreate sets them)
void (*activity_after_create)(void);

int activity_start(void *on_create, void *vm, void *env, void *clazz) {
    if (pipe(the_queue.fds) != 0) {
        droid_log("activity: input pipe failed");
        return -1;
    }
    activity.callbacks = &callbacks;
    activity.vm = vm;
    activity.env = env;
    activity.clazz = clazz;
    activity.internal_data_path = game_dir;
    activity.external_data_path = game_dir;
    activity.sdk_version = 30;
    activity.asset_manager = (void *)&activity; // non-NULL; no assets read yet
    activity.obb_path = obb_dir[0] ? obb_dir : game_dir;

    typedef void (*create_fn)(droid_activity *, void *, size_t);
    extern int droid_in_activity_create; // arm_cpu.cpp: the thread made now is the app's main thread
    droid_in_activity_create = 1;
    ((create_fn)on_create)(&activity, NULL, 0);
    droid_in_activity_create = 0;
    droid_log("activity: onCreate done, starting the lifecycle");
    if (droid_arm_game) {
        void **cb = (void **)&callbacks;
        for (size_t i = 0; i < sizeof(callbacks) / sizeof(void *); i++)
            cb[i] = arm_callback((uint64_t)cb[i]);
    }

    if (activity_after_create) activity_after_create(); // (what Java's onCreate does after it)
    if (callbacks.on_start) callbacks.on_start(&activity);
    if (callbacks.on_resume) callbacks.on_resume(&activity);
    if (callbacks.on_input_queue_created) callbacks.on_input_queue_created(&activity, &the_queue);
    if (callbacks.on_native_window_created) callbacks.on_native_window_created(&activity, &window);
    if (callbacks.on_window_focus_changed) callbacks.on_window_focus_changed(&activity, 1);
    droid_log("activity: resumed, window and input queue given");
    return 0;
}

#define E(name) { #name, (void *)name }
static const struct { const char *name; void *fn; } table[] = {
    E(ALooper_prepare), E(ALooper_forThread), E(ALooper_addFd), E(ALooper_removeFd),
    E(ALooper_pollOnce), E(ALooper_pollAll), E(ALooper_wake), E(ALooper_acquire),
    E(ALooper_release),
    E(AChoreographer_getInstance), E(AChoreographer_postFrameCallback), E(AChoreographer_postFrameCallback64),
    E(AChoreographer_postFrameCallbackDelayed), E(AChoreographer_postFrameCallbackDelayed64),
    E(AChoreographer_postVsyncCallback), E(AChoreographer_registerRefreshRateCallback),
    E(AChoreographer_unregisterRefreshRateCallback), E(AChoreographerFrameCallbackData_getFrameTimeNanos),
    E(AChoreographerFrameCallbackData_getFrameTimelinesLength),
    E(AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex),
    E(AChoreographerFrameCallbackData_getFrameTimelineVsyncId),
    E(AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos),
    E(AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos),
    E(AInputQueue_attachLooper), E(AInputQueue_detachLooper), E(AInputQueue_hasEvents),
    E(AInputQueue_getEvent), E(AInputQueue_preDispatchEvent), E(AInputQueue_finishEvent),
    E(AConfiguration_new), E(AConfiguration_delete), E(AConfiguration_fromAssetManager),
    E(AConfiguration_getOrientation), E(AConfiguration_getDensity),
    E(AConfiguration_getScreenSize), E(AConfiguration_getSdkVersion),
    E(AConfiguration_getUiModeType), E(AConfiguration_getTouchscreen),
    E(AConfiguration_getLanguage), E(AConfiguration_getCountry),
    { "AConfiguration_getMcc", (void *)cfg_zero }, { "AConfiguration_getMnc", (void *)cfg_zero },
    { "AConfiguration_getKeyboard", (void *)cfg_zero },
    { "AConfiguration_getNavigation", (void *)cfg_zero },
    { "AConfiguration_getKeysHidden", (void *)cfg_zero },
    { "AConfiguration_getNavHidden", (void *)cfg_zero },
    { "AConfiguration_getScreenLong", (void *)cfg_zero },
    { "AConfiguration_getUiModeNight", (void *)cfg_zero },
    E(ANativeWindow_getWidth), E(ANativeWindow_getHeight), E(ANativeWindow_getFormat),
    E(ANativeWindow_setBuffersGeometry), E(ANativeWindow_acquire), E(ANativeWindow_release),
    E(ANativeActivity_finish), E(ANativeActivity_setWindowFlags),
};

void *activity_resolve(const char *name) {
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0) return table[i].fn;
    return NULL;
}

// Android's onLowMemory: the activity's callback (native_app_glue writes APP_CMD_LOW_MEMORY to its pipe:
// any thread may call it), when the console's memory is low (guest_heap.c's memory report)
void droid_activity_low_memory(void) {
    if (callbacks.on_low_memory) callbacks.on_low_memory(&activity);
}
