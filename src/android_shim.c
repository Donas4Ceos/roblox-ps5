// android_shim.c — the PS5 side of the Android NDK calls a game imports:
// input events (libandroid) and AAudio (libaaudio), plus the libc names.

#include "arm_cpu.h"
#include "game_settings.h"
#include "android_shim.h"

#include <pthread.h>
#include <unistd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t len, uint32_t freq,
                    uint32_t param);
int sceAudioOutOutput(int32_t handle, const void *buf);
int sceAudioOutClose(int32_t handle);
int sceKernelUsleep(uint32_t us);
int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);

// ---- input ---------------------------------------------------------------

int32_t AInputEvent_getType(const droid_input_event *e) { return e->type; }
int32_t AInputEvent_getSource(const droid_input_event *e) { return e->source; }
int32_t AInputEvent_getDeviceId(const droid_input_event *e) { (void)e; return 1; }
int32_t AKeyEvent_getAction(const droid_input_event *e) { return e->action; }
int32_t AKeyEvent_getKeyCode(const droid_input_event *e) { return e->keycode; }
int32_t AKeyEvent_getRepeatCount(const droid_input_event *e) { (void)e; return 0; }
int32_t AKeyEvent_getMetaState(const droid_input_event *e) { (void)e; return 0; }
int32_t AMotionEvent_getAction(const droid_input_event *e) { return e->action; }
size_t AMotionEvent_getPointerCount(const droid_input_event *e) { (void)e; return 1; }
float AMotionEvent_getAxisValue(const droid_input_event *e, int32_t axis, size_t pointer) {
    (void)pointer;
    return (axis >= 0 && axis < DROID_AXES) ? e->axes[axis] : 0.0f;
}
float AMotionEvent_getX(const droid_input_event *e, size_t p) { (void)p; return e->axes[0]; }
float AMotionEvent_getY(const droid_input_event *e, size_t p) { (void)p; return e->axes[1]; }
int32_t AMotionEvent_getPointerId(const droid_input_event *e, size_t p) { (void)e; return (int32_t)p; }
// (PUBG Mobile imports these two; unanswered they were 0) - no flags; the event's time: now, as
// it is read (events are read as they come)
int32_t AMotionEvent_getFlags(const droid_input_event *e) { (void)e; return 0; }
int64_t AMotionEvent_getEventTime(const droid_input_event *e) {
    (void)e;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

// ---- AAudio --------------------------------------------------------------

#define AAUDIO_OK 0
#define AAUDIO_ERROR_ILLEGAL_ARGUMENT (-898)
#define AAUDIO_ERROR_NO_MEMORY (-887)
#define AAUDIO_ERROR_UNAVAILABLE (-889)
#define AAUDIO_FORMAT_PCM_I16 1
#define AAUDIO_FORMAT_PCM_FLOAT 2
#define AAUDIO_STREAM_STATE_OPEN 2
#define AAUDIO_STREAM_STATE_STARTED 4
#define AAUDIO_STREAM_STATE_STOPPED 10
#define AAUDIO_STREAM_STATE_CLOSED 12
#define GRAIN 256

typedef int32_t (*aaudio_callback)(void *stream, void *user, void *data, int32_t frames);
#define RS_CAP 8192 // frames a resampled stream may hold waiting (see rs_push)
static int16_t to_i16(float v);

typedef struct {
    int32_t format, channels, rate;
    aaudio_callback callback;
    void *user;
} aaudio_builder;

typedef struct {
    aaudio_builder cfg;
    int port;
    volatile int state;
    pthread_t thread;
    int has_thread; // a callback stream's own output thread (a write stream: the game's writes play)
    uint64_t frames_written;
    int16_t pend[GRAIN * 2]; // a write stream's frames until a grain is full
    int npend;
    // a stream at another rate than the port's 48 kHz: its frames (stereo float) wait here and are
    // resampled (linear) to the port's rate - a phone's AAudio takes any rate and converts it
    float rs_in[RS_CAP * 2];
    int rs_n;      // frames waiting
    double rs_pos; // where the next output frame is, in waiting frames
} aaudio_stream;

// ---- resampling for streams not at 48 kHz ----
// the game's frames (its format, 1 or 2 channels) into the stream's queue as stereo float
static void rs_push(aaudio_stream *s, const void *data, int frames) {
    const int ch = s->cfg.channels;
    const float *f = data;
    const int16_t *i16 = data;
    if (frames > RS_CAP - s->rs_n) frames = RS_CAP - s->rs_n; // (full: the rest dropped, never past the end)
    for (int k = 0; k < frames; k++)
        for (int c = 0; c < 2; c++) {
            const int src = k * ch + (ch == 1 ? 0 : c);
            s->rs_in[2 * (s->rs_n + k) + c] = s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? f[src] : i16[src] / 32768.0f;
        }
    s->rs_n += frames;
}
// enough waiting for one grain at 48 kHz?
static int rs_ready(const aaudio_stream *s) {
    const double step = s->cfg.rate / 48000.0;
    return (int)(s->rs_pos + step * (GRAIN - 1)) + 1 < s->rs_n;
}
// one grain at 48 kHz out of the queue (rs_ready first)
static void rs_pull(aaudio_stream *s, int16_t *out) {
    const double step = s->cfg.rate / 48000.0;
    double pos = s->rs_pos;
    for (int i = 0; i < GRAIN; i++, pos += step) {
        const int k = (int)pos;
        const float t = (float)(pos - k);
        for (int c = 0; c < 2; c++)
            out[2 * i + c] = to_i16(s->rs_in[2 * k + c] + (s->rs_in[2 * (k + 1) + c] - s->rs_in[2 * k + c]) * t);
    }
    const int used = (int)pos; // frames wholly behind: gone
    memmove(s->rs_in, s->rs_in + 2 * used, sizeof(float) * 2 * (size_t)(s->rs_n - used));
    s->rs_n -= used;
    s->rs_pos = pos - used;
}

static int audio_inited;

int32_t AAudio_createStreamBuilder(aaudio_builder **out) {
    aaudio_builder *b = calloc(1, sizeof(*b));
    if (!b) return AAUDIO_ERROR_NO_MEMORY;
    b->format = AAUDIO_FORMAT_PCM_FLOAT;
    b->channels = 2;
    b->rate = 48000;
    *out = b;
    return AAUDIO_OK;
}
void AAudioStreamBuilder_setFormat(aaudio_builder *b, int32_t f) { b->format = f; }
void AAudioStreamBuilder_setChannelCount(aaudio_builder *b, int32_t n) { b->channels = n; }
void AAudioStreamBuilder_setSamplesPerFrame(aaudio_builder *b, int32_t n) { b->channels = n; }
void AAudioStreamBuilder_setSampleRate(aaudio_builder *b, int32_t r) { b->rate = r; }
void AAudioStreamBuilder_setDataCallback(aaudio_builder *b, aaudio_callback cb, void *user) {
    b->callback = cb;
    b->user = user;
}
void AAudioStreamBuilder_setIgnored(aaudio_builder *b, int32_t v) { (void)b; (void)v; }
int32_t AAudioStreamBuilder_delete(aaudio_builder *b) { free(b); return AAUDIO_OK; }

int32_t AAudioStreamBuilder_openStream(aaudio_builder *b, aaudio_stream **out) {
    // The PS5 port is 48 kHz, 16-bit stereo (as VLC/XPSemu open it). Another rate is resampled
    // (rs_*): a phone's AAudio takes any. Refused, FMOD's output failed to start at 24 kHz (Unity's
    // "FMOD failed to initialize the output device", Into the Dead 2, 2026-12-02).
    if (b->rate == 0) b->rate = 48000; // (AAUDIO_UNSPECIFIED: the device's)
    if (b->rate < 8000 || b->rate > 192000 || b->channels < 1 || b->channels > 2 ||
        (b->format != AAUDIO_FORMAT_PCM_FLOAT && b->format != AAUDIO_FORMAT_PCM_I16))
        return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (!audio_inited) {
        sceAudioOutInit();
        audio_inited = 1;
    }
    int port = sceAudioOutOpen(0xff, 0, 0, GRAIN, 48000, 1);
    droid_log("AAudio: open %d ch, format %d, %d Hz%s -> sceAudioOut port %#x", b->channels, b->format, b->rate,
              b->rate != 48000 ? " (resampled to 48000)" : "", port);
    if (port < 0) return AAUDIO_ERROR_UNAVAILABLE;
    aaudio_stream *s = calloc(1, sizeof(*s));
    if (!s) return AAUDIO_ERROR_NO_MEMORY;
    s->cfg = *b;
    s->port = port;
    s->state = AAUDIO_STREAM_STATE_OPEN;
    *out = s;
    return AAUDIO_OK;
}

static int16_t to_i16(float v) {
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (int16_t)(v * 32767.0f);
}

// (held back instead, FMOD's AAudio callbacks stopped for the pause: after one of 5 s Geometry
// Dash stayed silent - FMOD took its stream for dead)
extern volatile int droid_game_paused; // quick_menu.c
void droid_audio_mute_if_paused(int16_t *stereo, int frames) {
    if (droid_game_paused) memset(stereo, 0, sizeof(int16_t) * 2 * (size_t)frames);
}

// ---- the DualSense's speaker (the game's Audio output: Controller or Both) -----------------
// Every audio loop (OpenSL's mixer, AAudio, FMOD, Mortar, the video player) sends its blocks
// through droid_audio_output. Its TV port stays its clock whatever the setting: that output
// still blocks for one block (Controller: it plays silence), so no game's timing changes. The
// speaker is one port for the whole game, on a thread of its own: a mono copy of each loop's
// blocks waits in that loop's queue here, and the thread sums the queues a grain at a time and
// plays them, its own blocking output its clock - the TV never waits for the controller.
// The port's type and format (the SDK has no header for them: Sony's SceAudioOutPortType and
// SCE_AUDIO_OUT_PARAM_FORMAT_*, as the PS4's): MAIN 0, BGM 1, VOICE 2, PERSONAL 3, PADSPK 4, AUX
// 127; S16_MONO 0, S16_STEREO 1. MAIN is the system's (user 0xff); a pad speaker belongs to a
// user - the one the controller was opened for (app_main.c's pad_open: the initial user).
#define AUDIO_PORT_PADSPK 4    // SCE_AUDIO_OUT_PORT_TYPE_PADSPK
#define AUDIO_FMT_S16_MONO 0   // SCE_AUDIO_OUT_PARAM_FORMAT_S16_MONO (the DualSense has one speaker)
#define AUDIO_FMT_S16_STEREO 1 // SCE_AUDIO_OUT_PARAM_FORMAT_S16_STEREO (tried when mono is refused)
#define PAD_GRAIN 256          // frames the speaker plays at a time (~5 ms)
#define PAD_FEEDS 8            // audio loops at once (each TV port has a queue of its own)
#define PAD_QUEUE 4096         // frames a queue holds (85 ms)
#define PAD_BLOCK_MAX 2048     // the biggest block a loop sends (a port's longest)

typedef struct {
    int tv_port;   // the loop's TV port (-1: a free queue)
    unsigned last; // when it was last fed (the feeds' count): the stalest one is reused
    int r, n;      // where the oldest frame is, how many wait
    int block;     // the loop's block: the queue fills to two grains more than that before it plays,
                   // so a loop sending 1024 frames at a time (the video player), or one a few ms late,
                   // doesn't run it dry
    int primed;    // playing (else filling up first)
    int16_t q[PAD_QUEUE];
} pad_queue;

static pthread_mutex_t pad_lock = PTHREAD_MUTEX_INITIALIZER;
static pad_queue pad_queues[PAD_FEEDS];
static unsigned pad_fed;
static volatile int pad_port = -1; // the speaker's port while it plays (-1: none, the TV plays it all)
static volatile int pad_started;   // its thread

static int pad_wanted(int mode) { return mode == AUDIO_OUT_PAD || mode == AUDIO_OUT_BOTH; }

// The speaker's thread: it opens and closes the port as the setting changes (the Quick menu),
// so only this thread ever touches it.
static void *pad_speaker_thread(void *arg) {
    (void)arg;
    int port = -1, stereo = 0, mode_was = -1, failed = 0;
    double due = 0; // when the speaker's next grain is due (real time)
    int32_t acc[PAD_GRAIN];
    int16_t out[PAD_GRAIN * 2];
    for (;;) {
        const int mode = settings.audio_out;
        if (mode != mode_was) failed = 0, mode_was = mode; // a new choice: a refused port is tried again
        if (pad_wanted(mode) && port < 0 && !failed) {
            int32_t user = -1;
            int gu = sceUserServiceGetInitialUser(&user);
            if (gu != 0) { // (the controller not read yet: app_main.c hadn't started the user service)
                sceUserServiceInitialize(NULL);
                gu = sceUserServiceGetInitialUser(&user);
            }
            sceAudioOutInit(); // (again: harmless)
            const int mono_rc = sceAudioOutOpen(user, AUDIO_PORT_PADSPK, 0, PAD_GRAIN, 48000, AUDIO_FMT_S16_MONO);
            int stereo_rc = 0;
            port = mono_rc, stereo = 0;
            if (port < 0) {
                stereo_rc = sceAudioOutOpen(user, AUDIO_PORT_PADSPK, 0, PAD_GRAIN, 48000, AUDIO_FMT_S16_STEREO);
                port = stereo_rc, stereo = 1;
            }
            if (port < 0) {
                failed = 1; // until the setting changes: the TV plays it all meanwhile
                droid_log("audio: the controller's speaker would not open (user %d, %#x; mono %#x, stereo %#x): "
                          "the game's sound stays on the TV", user, gu, mono_rc, stereo_rc);
            } else {
                pthread_mutex_lock(&pad_lock); // empty queues: nothing from an earlier time plays
                for (int i = 0; i < PAD_FEEDS; i++) pad_queues[i].tv_port = -1, pad_queues[i].n = 0, pad_queues[i].primed = 0;
                pthread_mutex_unlock(&pad_lock);
                droid_log("audio: the controller's speaker on port %#x (user %d, %s)", port, user, stereo ? "stereo" : "mono");
                pad_port = port;
            }
        }
        if (!pad_wanted(mode) && port >= 0) { // back to the TV: the port goes
            pad_port = -1;
            sceAudioOutClose(port);
            port = -1;
            droid_log("audio: the controller's speaker closed: the game's sound on the TV");
        }
        if (port < 0) { // nothing to play: the setting looked at again in a while
            struct timespec d = { 0, 50 * 1000000L };
            nanosleep(&d, NULL);
            continue;
        }
        memset(acc, 0, sizeof(acc));
        pthread_mutex_lock(&pad_lock);
        for (int i = 0; i < PAD_FEEDS; i++) {
            pad_queue *q = &pad_queues[i];
            if (q->tv_port < 0) continue;
            if (!q->primed && q->n >= q->block + 2 * PAD_GRAIN) q->primed = 1;
            if (!q->primed) continue;
            const int k = q->n < PAD_GRAIN ? q->n : PAD_GRAIN;
            for (int j = 0; j < k; j++) acc[j] += q->q[(q->r + j) % PAD_QUEUE];
            q->r = (q->r + k) % PAD_QUEUE, q->n -= k;
            if (k < PAD_GRAIN) q->primed = 0; // ran dry (the loop stopped, or came late): it fills up again first
        }
        pthread_mutex_unlock(&pad_lock);
        for (int j = 0; j < PAD_GRAIN; j++) {
            const int v = acc[j] > 32767 ? 32767 : acc[j] < -32768 ? -32768 : acc[j];
            if (stereo) out[2 * j] = out[2 * j + 1] = (int16_t)v;
            else out[j] = (int16_t)v;
        }
        const int rc = sceAudioOutOutput(port, out); // blocks for one grain: the speaker's clock
        if (rc < 0) { // (the controller gone, say): the port goes, the TV plays it all until the setting changes
            pad_port = -1;
            sceAudioOutClose(port);
            port = -1, failed = 1;
            droid_log("audio: the controller's speaker stopped taking sound (%#x): the game's sound back on the TV", rc);
            continue;
        }
        { // a port that doesn't wait (no speaker behind it) mustn't spin a core: kept to real time
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            const double now = t.tv_sec + t.tv_nsec / 1e9;
            due = due && due > now - 0.1 ? due + PAD_GRAIN / 48000.0 : now; // (behind: from now)
            if (due > now + 0.05) { // more than 50 ms ahead: a blocking port never is
                struct timespec d = { 0, (long)((due - now - 0.02) * 1e9) };
                nanosleep(&d, NULL);
            }
        }
    }
    return NULL;
}

static void pad_speaker_start(void) {
    pthread_mutex_lock(&pad_lock);
    if (!pad_started) {
        pad_started = 1; // (once: a thread that won't start leaves the TV playing)
        pthread_t t;
        if (pthread_create(&t, NULL, pad_speaker_thread, NULL) == 0) pthread_detach(t);
        else droid_log("audio: no thread for the controller's speaker: the game's sound stays on the TV");
    }
    pthread_mutex_unlock(&pad_lock);
}

// a loop's block into its queue, as mono (the speaker is one: left and right together)
static void pad_speaker_put(int tv_port, const int16_t *stereo, int frames) {
    pthread_mutex_lock(&pad_lock);
    pad_queue *q = NULL;
    for (int i = 0; i < PAD_FEEDS && !q; i++)
        if (pad_queues[i].tv_port == tv_port) q = &pad_queues[i];
    if (!q) { // a loop new here: a free queue, else the one fed longest ago
        q = &pad_queues[0];
        for (int i = 0; i < PAD_FEEDS; i++) {
            if (pad_queues[i].tv_port < 0) { q = &pad_queues[i]; break; }
            if (pad_queues[i].last < q->last) q = &pad_queues[i];
        }
        q->tv_port = tv_port, q->r = q->n = 0, q->block = 0, q->primed = 0;
    }
    q->last = ++pad_fed;
    if (frames > q->block) q->block = frames;
    // a few grains more than it needs (the TV's clock a touch ahead of the speaker's): the oldest
    // go, so the controller never drifts behind the picture
    const int most = q->block + 6 * PAD_GRAIN; // (at most 2048 + 1536: within PAD_QUEUE)
    if (q->n + frames > most) {
        const int drop = q->n + frames - most;
        q->r = (q->r + drop) % PAD_QUEUE, q->n -= drop;
    }
    int w = (q->r + q->n) % PAD_QUEUE;
    for (int i = 0; i < frames; i++, w = (w + 1) % PAD_QUEUE)
        q->q[w] = (int16_t)(((int)stereo[2 * i] + stereo[2 * i + 1]) / 2);
    q->n += frames;
    pthread_mutex_unlock(&pad_lock);
}

int droid_audio_output(int tv_port, const int16_t *stereo, int frames) {
    static const int16_t silence[PAD_BLOCK_MAX * 2];
    const int mode = settings.audio_out; // (each block: the Quick menu's change is heard at once)
    if (!pad_wanted(mode) || frames <= 0 || frames > PAD_BLOCK_MAX) return sceAudioOutOutput(tv_port, stereo);
    if (!pad_started) pad_speaker_start();
    if (pad_port < 0) return sceAudioOutOutput(tv_port, stereo); // not open (yet, or refused): the TV
    pad_speaker_put(tv_port, stereo, frames);
    return sceAudioOutOutput(tv_port, mode == AUDIO_OUT_PAD ? silence : stereo); // blocks: the loop's clock
}

static void *audio_thread(void *arg) {
    aaudio_stream *s = arg;
    arm_thread_role("AAudio");
    float fbuf[GRAIN * 2];
    int16_t ibuf[GRAIN * 2];
    int16_t out[GRAIN * 2];
    static __thread float rbuf[GRAIN * 4 * 2]; // a resampled stream's callback block (up to 192 kHz)
    while (s->state == AAUDIO_STREAM_STATE_STARTED) {
        int ch = s->cfg.channels;
        if (s->cfg.rate != 48000) { // the game's blocks at its rate, until a 48 kHz grain can be made
            const int n_in = (GRAIN * s->cfg.rate + 47999) / 48000;
            while (!rs_ready(s) && s->state == AAUDIO_STREAM_STATE_STARTED) {
                memset(rbuf, 0, sizeof(rbuf));
                if (s->cfg.callback) s->cfg.callback(s, s->cfg.user, rbuf, n_in);
                rs_push(s, rbuf, n_in);
                s->frames_written += (uint64_t)n_in;
            }
            if (s->state != AAUDIO_STREAM_STATE_STARTED) break;
            rs_pull(s, out);
        } else {
            void *data = s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? (void *)fbuf : (void *)ibuf;
            memset(data, 0, sizeof(fbuf));
            if (s->cfg.callback) s->cfg.callback(s, s->cfg.user, data, GRAIN);
            for (int i = 0; i < GRAIN; i++) {
                for (int c = 0; c < 2; c++) {
                    int src = i * ch + (ch == 1 ? 0 : c);
                    out[2 * i + c] = s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? to_i16(fbuf[src])
                                                                             : ibuf[src];
                }
            }
        }
        { // every ~5 s: how loud the game's sound was (0: it sends silence)
            static __thread int grains, peak;
            for (int i = 0; i < GRAIN * 2; i++) {
                int v = out[i] < 0 ? -out[i] : out[i];
                if (v > peak) peak = v;
            }
            if (++grains == 940) {
                droid_log("AAudio: port %#x, last 5 s: loudest sample %d of 32767", s->port, peak);
                grains = peak = 0;
            }
        }
        droid_audio_mute_if_paused(out, GRAIN); // (the Quick menu open: silent)
        droid_audio_output(s->port, out, GRAIN); // blocks for one grain: the clock
        arm_sig_point();                 // the game's GC pause, between blocks
        if (s->cfg.rate == 48000) s->frames_written += GRAIN; // (resampled: counted at the game's rate above)
    }
    return NULL;
}

int32_t AAudioStream_requestStart(aaudio_stream *s) {
    if (s->state == AAUDIO_STREAM_STATE_STARTED) return AAUDIO_OK;
    s->state = AAUDIO_STREAM_STATE_STARTED;
    if (!s->cfg.callback) { // a write stream: AAudioStream_write plays (no thread on the same port)
        droid_log("AAudio: port %#x started, the game writes to it", s->port);
        return AAUDIO_OK;
    }
    if (pthread_create(&s->thread, NULL, audio_thread, s) != 0) {
        s->state = AAUDIO_STREAM_STATE_OPEN;
        return AAUDIO_ERROR_UNAVAILABLE;
    }
    s->has_thread = 1;
    return AAUDIO_OK;
}
int32_t AAudioStream_requestStop(aaudio_stream *s) {
    if (!s) return AAUDIO_OK;
    if (s->state == AAUDIO_STREAM_STATE_STARTED) {
        droid_log("AAudio: port %#x stopped by the game", s->port);
        s->state = AAUDIO_STREAM_STATE_STOPPED;
        if (s->has_thread) pthread_join(s->thread, NULL);
        s->has_thread = 0;
    }
    return AAUDIO_OK;
}
// AAudioStream_write (a stream without a data callback: the Infinity Blade ports' mixer): the frames
// into 256-frame grains, each played on the stream's port as it fills - sceAudioOutOutput blocks
// for one grain, as a blocking write on a phone waits for room. All frames are taken.
int32_t AAudioStream_write(aaudio_stream *s, const void *buffer, int32_t frames, int64_t timeout_ns) {
    (void)timeout_ns;
    if (!s || !buffer || frames < 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    if (s->state != AAUDIO_STREAM_STATE_STARTED) return -895; // AAUDIO_ERROR_INVALID_STATE
    if (s->cfg.rate != 48000) { // another rate: resampled, a grain played as each is ready
        const size_t fsize = (s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? sizeof(float) : sizeof(int16_t)) * (size_t)s->cfg.channels;
        for (int32_t done = 0; done < frames;) {
            int32_t n = frames - done;
            if (n > RS_CAP / 2) n = RS_CAP / 2;
            rs_push(s, (const char *)buffer + fsize * (size_t)done, n);
            done += n;
            while (rs_ready(s)) {
                int16_t grain[GRAIN * 2];
                rs_pull(s, grain);
                droid_audio_mute_if_paused(grain, GRAIN);
                droid_audio_output(s->port, grain, GRAIN);
            }
        }
        s->frames_written += (uint64_t)frames;
        return frames;
    }
    const int ch = s->cfg.channels;
    const float *f = buffer;
    const int16_t *i16 = buffer;
    for (int32_t k = 0; k < frames; k++) {
        for (int c = 0; c < 2; c++) {
            const int src = k * ch + (ch == 1 ? 0 : c);
            s->pend[2 * s->npend + c] = s->cfg.format == AAUDIO_FORMAT_PCM_FLOAT ? to_i16(f[src]) : i16[src];
        }
        if (++s->npend == GRAIN) {
            droid_audio_mute_if_paused(s->pend, GRAIN);
            droid_audio_output(s->port, s->pend, GRAIN);
            s->frames_written += GRAIN;
            s->npend = 0;
        }
    }
    static int told;
    if (!told++) droid_log("AAudio: port %#x, the game's first write: %d frames", s->port, frames);
    return frames;
}
int32_t AAudioStream_requestPause(aaudio_stream *s) { return AAudioStream_requestStop(s); }
int32_t AAudioStream_close(aaudio_stream *s) {
    if (!s) return AAUDIO_OK;
    AAudioStream_requestStop(s);
    if (s->port >= 0) {
        sceAudioOutClose(s->port);
        s->port = -1;
    }
    free(s);
    return AAUDIO_OK;
}
int32_t AAudioStream_getState(aaudio_stream *s) { return s->state; }
int32_t AAudioStream_getSampleRate(aaudio_stream *s) { return s->cfg.rate; }
int32_t AAudioStream_getChannelCount(aaudio_stream *s) { return s->cfg.channels; }
int32_t AAudioStream_getFormat(aaudio_stream *s) { return s->cfg.format; }
int32_t AAudioStream_getFramesPerBurst(aaudio_stream *s) { (void)s; return GRAIN; }
int32_t AAudioStream_getBufferSizeInFrames(aaudio_stream *s) { (void)s; return GRAIN * 2; }
int64_t AAudioStream_getFramesWritten(aaudio_stream *s) { return (int64_t)s->frames_written; }
const char *AAudio_convertResultToText(int32_t r) { return r == AAUDIO_OK ? "AAUDIO_OK" : "AAUDIO_ERROR"; }
// the rest of AAudio a full user asks (FMOD): settings taken and ignored, answers of a phone's
// shared low-latency stream (missing ones came out NULL through dlsym: FMOD called address 0)
static void aaudio_builder_ignore3(aaudio_builder *b, void *x, void *y) { (void)b; (void)x; (void)y; }
static int32_t aaudio_zero(aaudio_stream *s) { (void)s; return 0; }
static int32_t aaudio_ok(aaudio_stream *s) { (void)s; return AAUDIO_OK; }
static int32_t AAudioStream_getPerformanceMode(aaudio_stream *s) { (void)s; return 12; } // LOW_LATENCY
static int32_t AAudioStream_getSharingMode(aaudio_stream *s) { (void)s; return 1; }      // SHARED
static int32_t AAudioStream_getBufferCapacityInFrames(aaudio_stream *s) { (void)s; return GRAIN * 4; }
static int32_t AAudioStream_getFramesPerDataCallback(aaudio_stream *s) { (void)s; return GRAIN; }
static int32_t AAudioStream_setBufferSizeInFrames(aaudio_stream *s, int32_t n) { (void)s; return n < GRAIN * 2 ? n : GRAIN * 2; }
static int32_t AAudioStream_waitForStateChange(aaudio_stream *s, int32_t input, int32_t *next, int64_t ns) {
    (void)input; (void)ns;
    if (next) *next = s->state;
    return AAUDIO_OK;
}
static int32_t AAudioStream_getTimestamp(aaudio_stream *s, int32_t clock, int64_t *frame, int64_t *ns) {
    (void)s; (void)clock; (void)frame; (void)ns;
    return -895; // AAUDIO_ERROR_INVALID_STATE: no timestamp yet (allowed)
}

// ---- liblog --------------------------------------------------------------

static const char *log_level(int prio) {
    static const char *names[] = { "?", "?", "V", "D", "I", "W", "E", "F" };
    return (prio >= 0 && prio < 8) ? names[prio] : "?";
}

// Info and up by default: games log thousands of Debug/Verbose lines (Endless
// Tunnel dumps every vertex when a scene starts), and each one written to the
// console's disk stalled the game. /app0/data/debug-log brings them back.
static int log_min_prio(void) {
    static int min = -1;
    if (min < 0) {
        min = settings.debug_log ? 2 : 4;
    }
    return min;
}

void rbx_signin_hint(int challenge); // gameactivity_host.c
void arm_threads_report(void);       // arm_cpu.cpp
void rbx_gp_rejoin(void);            // gameactivity_host.c: a teleport / new server, announce the pad again
void rbx_gp_home_leave(void);        // gameactivity_host.c: starting to leave a game (stop haptics immediately)
void rbx_gp_home_return(void);       // gameactivity_host.c: onLuaAppDidReturn (Home active again: rebind UserInput + pad)
void rbx_haptics_on_game(void);      // gameactivity_host.c: push DualSense haptics state once a game DataModel loads
void rbx_engine_created(void);       // gameactivity_host.c: android_main made its NativeEngine
void droid_io_quiet(int ms);         // linux_abi.c: pause background cache flush/unlink during transitions
// Leaving an experience freezes the screen for 7 to 110 s (the menu's scene, "Future is bright", made
// late), then its pictures and videos slow to come: sample what every thread is doing from the leave
// until 30 s after the menu draws again - every second for 20 s, then every 3 s, at most 60 samples -
// with deep stacks, for the next fix. Debug only: tools.txt "LeaveScope".
static int leave_sampler_busy;
static volatile int leave_menu_seen;
extern volatile int arm_report_deep; // arm_cpu.cpp: longer stacks in the thread report
static void *leave_sampler(void *arg) {
    (void)arg;
    arm_report_deep = 1;
    int menu_at = -1, at = 0; // (seconds since the leave)
    for (int i = 0; i < 60; i++) {
        const int step = i < 20 ? 1 : 3;
        usleep((useconds_t)step * 1000 * 1000);
        at += step;
        droid_log("leave-sample %d (%d s after the leave):", i, at);
        arm_threads_report();
        if (__atomic_load_n(&leave_menu_seen, __ATOMIC_ACQUIRE)) { // then 30 s more: the menu's pictures loading
            if (menu_at < 0) menu_at = at;
            else if (at - menu_at >= 30) break;
        }
    }
    arm_report_deep = 0;
    __atomic_store_n(&leave_sampler_busy, 0, __ATOMIC_RELEASE);
    return NULL;
}
// Roblox's servers turned this version away (libroblox 2.748's own texts, as its disconnect reasons):
// a new version asked for the next start (game_update.h: checked with Roblox's server first, then
// downloaded and checked by Roblox's certificate). Once a run; the game goes on as it is.
static int rbx_too_old_seen;
static void rbx_too_old_check(const char *text) {
    if (rbx_too_old_seen || !text) return;
    const int too_old = strstr(text, "Please upgrade to the latest version of Roblox") ||
                        strstr(text, "Disconnected due to unsupported version") || strstr(text, "DisconnectWrongVersion") ||
                        strstr(text, "DisconnectProtocolMismatch") || strstr(text, "Error_IncompatibleProtocol") ||
                        strstr(text, "ConnectIncompatibleProtocolVersion");
    if (!too_old) return;
    extern int droid_game_in(const char *list); // game_settings.c
    if (!droid_game_in("com.roblox.")) return;
    rbx_too_old_seen = 1;
    extern const char *droid_version_name; // app_main.c: the APK's versionName
    char why[600];
    snprintf(why, sizeof(why), "auto %s\n%.500s", droid_version_name && droid_version_name[0] ? droid_version_name : "?", text);
    int update_request(const char *marker, const char *why); // game_update.c
    const int r = update_request("/data/hydroid/update-needed.txt", why);
    droid_log("roblox: its server says this version is too old (\"%.200s\"): update asked for the next start (rc %d)", text, r);
    void droid_notice(const char *text); // app_main.c
    droid_notice("Roblox says this version is too old: it updates itself the next time you open the app");
}

int __android_log_write(int prio, const char *tag, const char *text) {
    if (text && (strstr(text, "ersion") || strstr(text, "Protocol"))) rbx_too_old_check(text); // (version / Version)
    if (text && strstr(text, "[android_main] Create a new NativeEngine")) rbx_engine_created();
    if (text && (strstr(text, "returnToLuaApp: (stage:UGCGame)") || strstr(text, "leaveUGCGameInternal"))) {
        rbx_gp_home_leave();
        droid_io_quiet(12000);
    }
    if (text && strstr(text, "launchUGCGame:"))
        droid_io_quiet(12000);
    if (text && strstr(text, "onLuaAppDidReturn"))
        rbx_gp_home_return();
    if (text && strstr(text, "onGameLoaded: placeId:") && !strstr(text, "placeId:0."))
        rbx_haptics_on_game();
    if (text && (strstr(text, "doTeleport") || strstr(text, "Teleported") || strstr(text, "Client:Disconnect"))) rbx_gp_rejoin();
    if (tag && text && tag[0] == 'R' && !strcmp(tag, "Roblox") && strstr(text, "SingleSurfaceApp] leaveUGCGameInternal")) {
        extern int droid_tool(const char *name); // game_settings.c: tools.txt "LeaveScope" turns the sampler on
        if (droid_tool("LeaveScope") && !__atomic_exchange_n(&leave_sampler_busy, 1, __ATOMIC_ACQ_REL)) {
            __atomic_store_n(&leave_menu_seen, 0, __ATOMIC_RELEASE);
            pthread_t t;
            if (pthread_create(&t, NULL, leave_sampler, NULL) == 0) pthread_detach(t);
            else __atomic_store_n(&leave_sampler_busy, 0, __ATOMIC_RELEASE);
        }
    }
    if (tag && text && tag[0] == 'R' && __atomic_load_n(&leave_sampler_busy, __ATOMIC_ACQUIRE) &&
        (strstr(text, "] Future is bright") || strstr(text, "] Terrain TextureAtlas")))
        __atomic_store_n(&leave_menu_seen, 1, __ATOMIC_RELEASE);
    if (tag && text && tag[0] == 'R' && !strcmp(tag, "Roblox") && strstr(text, "type(APP_READY")) { // (Roblox's own log line)
        if (strstr(text, "data(ChallengeHybridWebView)")) rbx_signin_hint(1);
        else if (strstr(text, "data(Landing)") || strstr(text, "data(Login)")) rbx_signin_hint(0);
    }
    if (prio < log_min_prio()) return 1;
    // Suppress repetitive RbxStorage FileCache::remove ENOENT ("error: No error") spam that floods external android.log.
    if (tag && text && tag[0] == 'R' && strstr(text, "FileCache::remove [ERROR] failed to remove file") &&
        strstr(text, "error: No error")) {
        static unsigned fc_err;
        const unsigned n = __atomic_add_fetch(&fc_err, 1, __ATOMIC_RELAXED);
        if (n > 5) {
            if (n % 500 == 0) droid_log("[I/Roblox] (suppressed %u FileCache::remove 'No error' messages)", n);
            return 1;
        }
    }
    // Rate-limit noisy per-frame Lua / Roblox log floods (some experiences emit 500+ lines/s of
    // script errors, growing android.log past 50 MB in minutes). Debug log (/app0/data/debug-log)
    // keeps every line. Always exempt challenge / gamejoin / WebView diagnostic lines.
    int keep_diag = text && (strstr(text, "challengedByGcs") || strstr(text, "gamejoin") ||
                             strstr(text, "GenericChallenge") || strstr(text, "Challenge") ||
                             strstr(text, "WebView") || strstr(text, "BrowserService") ||
                             strstr(text, "DeviceIntegrity") || strstr(text, "status:403") ||
                             strstr(text, "HttpTraceError"));
    if (!settings.debug_log && !keep_diag && prio <= 5 && tag && tag[0] == 'R' && !strcmp(tag, "Roblox")) {
        static time_t win_sec;
        static unsigned win_cnt, dropped;
        const time_t now = time(NULL);
        if (now != __atomic_load_n(&win_sec, __ATOMIC_RELAXED)) {
            __atomic_store_n(&win_sec, now, __ATOMIC_RELAXED);
            __atomic_store_n(&win_cnt, 0, __ATOMIC_RELAXED);
            const unsigned d = __atomic_exchange_n(&dropped, 0, __ATOMIC_RELAXED);
            if (d > 0) droid_log("[I/Roblox] (suppressed %u noisy Roblox log lines in the last burst)", d);
        }
        if (__atomic_add_fetch(&win_cnt, 1, __ATOMIC_RELAXED) > 30) {
            __atomic_add_fetch(&dropped, 1, __ATOMIC_RELAXED);
            return 1;
        }
    }
    droid_log("[%s/%s] %s", log_level(prio), tag ? tag : "", text ? text : "");
    return 1;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    if (prio < log_min_prio()) return 1;
    char text[1024];
    vsnprintf(text, sizeof(text), fmt, ap);
    return __android_log_write(prio, tag, text);
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = __android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

void __android_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
    char text[1024] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(text, sizeof(text), fmt, ap);
        va_end(ap);
    }
    droid_log("[ASSERT/%s] %s %s", tag ? tag : "", cond ? cond : "", text);
}

// ---- the name table ------------------------------------------------------

#define E(name) { #name, (void *)name }
static const struct { const char *name; void *fn; } table[] = {
    E(AInputEvent_getType), E(AInputEvent_getSource), E(AInputEvent_getDeviceId),
    E(AKeyEvent_getAction), E(AKeyEvent_getKeyCode), E(AKeyEvent_getRepeatCount),
    E(AKeyEvent_getMetaState), E(AMotionEvent_getAction), E(AMotionEvent_getPointerCount),
    E(AMotionEvent_getAxisValue), E(AMotionEvent_getX), E(AMotionEvent_getY), E(AMotionEvent_getFlags), E(AMotionEvent_getEventTime),
    E(AMotionEvent_getPointerId),
    E(AAudio_createStreamBuilder), E(AAudioStreamBuilder_setFormat),
    E(AAudioStreamBuilder_setChannelCount), E(AAudioStreamBuilder_setSamplesPerFrame),
    E(AAudioStreamBuilder_setSampleRate), E(AAudioStreamBuilder_setDataCallback),
    { "AAudioStreamBuilder_setPerformanceMode", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setSharingMode", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setDirection", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setBufferCapacityInFrames", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setUsage", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setContentType", (void *)AAudioStreamBuilder_setIgnored },
    E(AAudioStreamBuilder_delete), E(AAudioStreamBuilder_openStream),
    E(AAudioStream_requestStart), E(AAudioStream_requestStop), E(AAudioStream_requestPause),
    E(AAudioStream_close), E(AAudioStream_getState), E(AAudioStream_getSampleRate),
    E(AAudioStream_getChannelCount), E(AAudioStream_getFormat),
    E(AAudioStream_getFramesPerBurst), E(AAudioStream_getBufferSizeInFrames),
    E(AAudioStream_getFramesWritten), E(AAudio_convertResultToText), E(AAudioStream_write),
    { "AAudioStreamBuilder_setErrorCallback", (void *)aaudio_builder_ignore3 },
    { "AAudioStreamBuilder_setDeviceId", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setFramesPerDataCallback", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setInputPreset", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setAllowedCapturePolicy", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setSessionId", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setPrivacySensitive", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStreamBuilder_setChannelMask", (void *)AAudioStreamBuilder_setIgnored },
    { "AAudioStream_getDeviceId", (void *)aaudio_zero }, { "AAudioStream_getXRunCount", (void *)aaudio_zero },
    { "AAudioStream_getFramesRead", (void *)aaudio_zero }, { "AAudioStream_getSessionId", (void *)aaudio_zero },
    { "AAudioStream_requestFlush", (void *)aaudio_ok }, { "AAudioStream_release", (void *)aaudio_ok },
    E(AAudioStream_getPerformanceMode), E(AAudioStream_getSharingMode), E(AAudioStream_getBufferCapacityInFrames),
    E(AAudioStream_getFramesPerDataCallback), E(AAudioStream_setBufferSizeInFrames),
    E(AAudioStream_waitForStateChange), E(AAudioStream_getTimestamp),
    E(__android_log_write), E(__android_log_vprint), E(__android_log_print),
    E(__android_log_assert),
    E(memset), E(memcpy), E(memcmp), // (memmove: bionic_shim.c's b_memmove, Candy Crush's own)
    E(strlen), E(strcmp), E(malloc),
    E(calloc), E(free), E(realloc),
};

void *bionic_resolve(const char *name);
void *activity_resolve(const char *name);
void *egl_resolve(const char *name);
void *opensl_resolve(const char *name);
void *apk_resolve(const char *name);
void *mediandk_resolve(const char *name); // mediandk.c: Unity's VideoPlayer

void *droid_resolve(const char *name) {
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0) return table[i].fn;
    void *p;
    void *texspy_wrap(const char *name, void *real); // texspy.c (tools.txt "TexSpy")
    void *video_gl_wrap(const char *name, void *real); // video_tex.c (video games only)
    int phone_gl_wants(const char *name);             // phone_gl.c (the phone view)
    void *phone_gl_wrap(const char *name, void *real, void *(*resolver)(const char *));
    if (phone_gl_wants(name) && (p = egl_resolve(name))) return phone_gl_wrap(name, p, egl_resolve);
    if ((!strncmp(name, "glTex", 5) || !strncmp(name, "glCompressedTex", 15)) && (p = egl_resolve(name)))
        return video_gl_wrap(name, texspy_wrap(name, p)); // (the same egl_resolve as below; TexSpy / video in between)
    if ((p = bionic_resolve(name)) || (p = activity_resolve(name)) || (p = egl_resolve(name)) ||
        (p = opensl_resolve(name)) || (p = apk_resolve(name)) || (p = mediandk_resolve(name)))
        return video_gl_wrap(name, p);
    return NULL;
}
