/* std.audio playback substrate + mixer tier — see aether_audio.h.
 *
 * Backed by vendored miniaudio (std/audio/miniaudio.h — public domain /
 * MIT-0, David Reid). miniaudio's high-level engine (ma_engine / ma_sound)
 * provides device output + decode (wav/mp3/flac) + per-sound volume/seek in
 * one battle-tested layer, so this glue is bindings, not logic. The device
 * pulls samples on miniaudio's own realtime thread — the runtime-stays-C
 * hard line (docs/cross-references/audio.md §6): no Aether-emitted code runs
 * there; control (play/pause/volume/seek) flows in through ma_engine's own
 * atomics.
 *
 * Backend selection: open() first tries a real device; if none initialises
 * (headless CI, no sound card), it falls back to miniaudio's NULL backend so
 * every transport/seek/position behaviour stays deterministic and testable.
 * is_null_backend() reports which path won. All Aether-facing allocations go
 * through the caps allocator; miniaudio's own allocations use its default
 * (they are below the FFI line, like OpenSSL's). */
#include "aether_audio.h"
#include "../../runtime/aether_resource_caps.h"
#include "../../runtime/utils/aether_thread.h"
#include "../../runtime/utils/aether_once.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

/* Gives back the reference to a closure's environment that an `@retain`
 * parameter handed over (runtime/aether_closure_abi.h). */
extern void aether_closure_env_free(void* env);

/* WASI has no audio device, and miniaudio's device layer reaches for
 * pthread_attr_setschedparam / sched_get_priority_max to raise its audio
 * thread's priority — none of which wasi-libc declares (#1655). MA_NO_DEVICE_IO
 * is not a way out: it removes ma_context/ma_backend, which this file's own
 * null-backend fallback uses.
 *
 * So the module is stubbed wholesale on wasi, reporting the SAME shape it
 * already reports on a box with no sound card: is_null_backend() true and a
 * last_error() explaining why. Callers that already handle the null backend
 * need no wasi-specific code. */
#if defined(__wasi__)

#include <stdint.h>   /* int64_t, used by the seek stub */

int aether_audio_open(void) { return 0; }
void aether_audio_close(void) { }
int aether_audio_is_null_backend(void) { return 1; }
const char* aether_audio_last_error(void) {
    return "audio is unavailable on wasm32-wasi (no device, no threads)";
}
void* aether_audio_load_wav(const char* d, int n) { (void)d; (void)n; return NULL; }
void* aether_audio_load_pcm(const char* d, int n, int ch, int sr, int bits) {
    (void)d; (void)n; (void)ch; (void)sr; (void)bits; return NULL;
}
void aether_audio_unload(void* s) { (void)s; }
int aether_audio_play(void* s) { (void)s; return 0; }
int aether_audio_pause(void* s) { (void)s; return 0; }
int aether_audio_stop(void* s) { (void)s; return 0; }
int aether_audio_is_playing(void* s) { (void)s; return 0; }
int aether_audio_set_volume(void* s, double v) { (void)s; (void)v; return 0; }
double aether_audio_get_volume(void* s) { (void)s; return 0.0; }
int aether_audio_seek_ns(void* s, int64_t ns) { (void)s; (void)ns; return 0; }
int aether_audio_channels(void* s) { (void)s; return 0; }
int aether_audio_sample_rate(void* s) { (void)s; return 0; }
int aether_audio_set_pan(void* s, double p) { (void)s; (void)p; return 0; }
int aether_audio_pan_ms(void* s, double p, int64_t ms) { (void)s; (void)p; (void)ms; return 0; }
double aether_audio_get_pan(void* s) { (void)s; return 0.0; }
int aether_audio_set_pitch(void* s, double r) { (void)s; (void)r; return 0; }
int aether_audio_pitch_ms(void* s, double r, int64_t ms) { (void)s; (void)r; (void)ms; return 0; }
double aether_audio_get_pitch(void* s) { (void)s; return 1.0; }
int aether_audio_set_looping(void* s, int on) { (void)s; (void)on; return 0; }
int aether_audio_is_looping(void* s) { (void)s; return 0; }
int aether_audio_fade_ms(void* s, double a, double b, int64_t ms) {
    (void)s; (void)a; (void)b; (void)ms; return 0;
}
int64_t aether_audio_played_frames(void* s) { (void)s; return 0; }
void* aether_audio_group_new(void) { return NULL; }
void aether_audio_group_free(void* g) { (void)g; }
int aether_audio_group_set_volume(void* g, double v) { (void)g; (void)v; return 0; }
double aether_audio_group_get_volume(void* g) { (void)g; return 0.0; }
int aether_audio_set_group(void* s, void* g) { (void)s; (void)g; return 0; }
void* aether_audio_stream_open(int sr, int ch, int fmt, int cap) {
    (void)sr; (void)ch; (void)fmt; (void)cap; return NULL;
}
int aether_audio_stream_push(void* s, const char* d, int n) { (void)s; (void)d; (void)n; return -1; }
int aether_audio_stream_queued(void* s) { (void)s; return 0; }
int aether_audio_stream_capacity(void* s) { (void)s; return 0; }
int64_t aether_audio_stream_underruns(void* s) { (void)s; return 0; }
int64_t aether_audio_stream_heard_at(void* s, int64_t ns) { (void)s; (void)ns; return 0; }
char* aether_audio_capture_devices(void) { return NULL; }
void* aether_audio_capture_open(const char* id, int sr, int cap) { (void)id; (void)sr; (void)cap; return NULL; }
void aether_audio_capture_close(void* c) { (void)c; }
int aether_audio_capture_channels(void* c) { (void)c; return 0; }
int aether_audio_capture_available(void* c) { (void)c; return 0; }
int aether_audio_capture_read(void* c, void* out, int frames) { (void)c; (void)out; (void)frames; return 0; }
int64_t aether_audio_capture_taken_at(void* c, int64_t ns) { (void)c; (void)ns; return 0; }
int64_t aether_audio_capture_overruns(void* c) { (void)c; return 0; }
int aether_audio_open_headless(int sr, int ch) { (void)sr; (void)ch; return 0; }
int aether_audio_is_headless(void) { return 0; }
void* aether_audio_generator_open(int sr, int ch, AetherAudioFill fill, void* state, int ring) {
    (void)ring;
    (void)sr; (void)ch; (void)state;
    if (fill.env) aether_closure_env_free(fill.env);
    return NULL;
}
int aether_audio_is_generator(void* s) { (void)s; return 0; }
int aether_audio_render(int frames) { (void)frames; return 0; }
double aether_audio_rendered_peak(int ch) { (void)ch; return 0.0; }
double aether_audio_rendered_sample(int f, int ch) { (void)f; (void)ch; return 0.0; }
int aether_audio_set_limiter(double c, double r) { (void)c; (void)r; return 0; }
int aether_audio_limiter_off(void) { return 0; }
int aether_audio_limiter_latency_frames(void) { return 0; }
int aether_audio_set_resampler(int kind) { (void)kind; return 0; }
int aether_audio_resampler(void) { return 0; }
int aether_audio_set_period(int ms) { (void)ms; return 0; }
int aether_audio_period(void) { return 0; }
int aether_audio_filter(void* s, int st, int k, double hz, double q, double g) {
    (void)s; (void)st; (void)k; (void)hz; (void)q; (void)g; return 0;
}
int aether_audio_tap(void* s, int i, double d, double g, double p) {
    (void)s; (void)i; (void)d; (void)g; (void)p; return 0;
}
int aether_audio_tap_filter(void* s, int i, int k, double hz, double q, double g) {
    (void)s; (void)i; (void)k; (void)hz; (void)q; (void)g; return 0;
}
int aether_audio_tap_diffusion(void* s, int i, double a) {
    (void)s; (void)i; (void)a; return 0;
}
int aether_audio_is_sounding(void* s) { (void)s; return 0; }
void* aether_audio_twin(void* s) { (void)s; return NULL; }
int aether_audio_group_filter(void* g, int st, int k, double hz, double q, double gain) {
    (void)g; (void)st; (void)k; (void)hz; (void)q; (void)gain; return 0;
}

#else

/* OGG Vorbis (#2364). miniaudio decodes Vorbis through stb_vorbis (vendored
 * beside it, std/audio/stb_vorbis.c, public domain / MIT; upstream
 * nothings/stb's v1.25, byte for byte, which is newer than miniaudio's
 * extras/ copy and checks a seek offset against the stream's length rather
 * than forming the pointer first). stb_vorbis's declarations go in before
 * miniaudio's implementation, which keys its Vorbis decoder on them, and its
 * implementation after, as miniaudio documents. */
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

#define MINIAUDIO_IMPLEMENTATION
/* Trim the build: we only need decoding + playback, no capture/encoding/
 * resource-manager niceties beyond what ma_engine needs by default. */
#define MA_NO_ENCODING
/* WASI has no audio device and no threads. miniaudio's device layer reaches
 * for pthread_attr_setschedparam / sched_get_priority_max to raise its audio
 * thread's priority, none of which wasi-libc declares (#1655). MA_NO_DEVICE_IO
 * drops the whole backend layer — the same warn-and-degrade posture the cross
 * path already takes for CoreAudio on a macos target, where zig's SDK stubs
 * omit the Apple-licensed framework headers. Decoding still builds; playback
 * reports unavailable at runtime, which is correct for a target with no
 * audio device to play to. */
#include "miniaudio.h"

/* stb_vorbis's implementation, after miniaudio's (see above). It guards a
 * seek against pointer overflow with `start + loc < start`, which clang
 * proves always false and warns about by default; every build that
 * compiles this file (the -Werror release build among them) would refuse
 * it. Vendored code is quieted here, not edited. */
#undef STB_VORBIS_HEADER_ONLY
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wtautological-compare"
#endif
#include "stb_vorbis.c"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* ---- engine ------------------------------------------------------------ */

static ma_engine g_engine;
static ma_context g_null_ctx;
static int g_is_null = 0;
static int g_headless = 0;
/* Every call writes it, on whatever thread the program makes the call
 * from: an atomic pointer, each value a string literal. */
static _Atomic(const char*) g_audio_err = "";

/* Headless render block (aether_audio_render): the last mix pulled through
 * the graph, kept so a test can read peaks and samples back. Under
 * g_engine_lock. */
static float*  g_render = NULL;
static size_t  g_render_bytes = 0;        /* allocation size, for the caps free */
static size_t  g_render_cap_frames = 0;   /* allocated capacity, frames */
static size_t  g_render_frames = 0;       /* frames in the last render */
#define AUDIO_RENDER_MAX_FRAMES (1u << 22) /* ~87 s at 48 kHz; bounds the block */

/* ---- the engine's lifetime (#3690) --------------------------------------
 *
 * The engine is one per process, and open, close and every call that uses
 * it can come from any thread: the program's, an actor's, a worker's. It
 * used to be a set of plain globals with no guard, so a close on one thread
 * uninitialised the engine under a load, a play or a render on another, and
 * two opens at once both initialised it.
 *
 * g_engine_lock guards the engine's state: whether it is open (g_engine_ready),
 * whether a close is under way (g_engine_closing), how it was opened
 * (g_is_null, g_headless), the headless render block, and the count of calls
 * using it now (g_engine_users). open, open_headless and close run under it.
 * Every other call that uses the engine or a source or group made on it takes
 * a reference first (engine_enter), which fails once the engine is closed or
 * closing, and gives it back after (engine_leave); a close waits, the lock
 * released, until no reference is held, and an open that comes during a close
 * waits for it to finish. The calls themselves do not hold the lock: two
 * threads playing two sounds go on side by side, as miniaudio's engine allows,
 * and its mixer thread never takes this lock.
 *
 * A program that opens, plays and closes on one thread does exactly what it
 * did: the reference is taken and given back inside each call. What changes
 * is what a close does to the sources and groups still live (the engine keeps
 * a list of them under the lock): it takes them out of the graph before it
 * frees the engine, where it used to free the graph under them, and a call on
 * one afterwards (a contract violation that read freed memory) now refuses,
 * with last_error "audio: the source's engine was closed". It can still be
 * unloaded, or a group freed, as before.
 *
 * The lock is made once, by the first call on any thread (aether_once, #3680):
 * the Windows thread shim's mutex has no static initialiser. */
static aether_once_t   g_engine_lock_once = AETHER_ONCE_INIT;
static pthread_mutex_t g_engine_lock;
static pthread_cond_t  g_engine_idle;     /* signalled when users reach 0, and at a close's end */
static pthread_mutex_t g_twin_lock;       /* the program's side of the twins ("twins", below) */
static int g_engine_ready = 0;
/* The sounds this engine has made, twins left out: from 0 again after a
 * close, so a headless render repeats (a tap's diffusion takes its lengths
 * from it). */
static atomic_uint g_voices;
static int g_engine_closing = 0;
static int g_engine_users = 0;

static void engine_lock(void) {
    if (aether_once_begin(&g_engine_lock_once)) {
        pthread_mutex_init(&g_engine_lock, NULL);
        pthread_cond_init(&g_engine_idle, NULL);
        pthread_mutex_init(&g_twin_lock, NULL);
        aether_once_done(&g_engine_lock_once);
    }
    pthread_mutex_lock(&g_engine_lock);
}

static void engine_unlock(void) {
    pthread_mutex_unlock(&g_engine_lock);
}

/* An open, or a close that finds a close already under way, waits for that
 * one to finish; called with the lock held. */
static void engine_wait_close(void) {
    while (g_engine_closing) pthread_cond_wait(&g_engine_idle, &g_engine_lock);
}

/* A reference to the open engine for one call: 0, with last_error set, when
 * it is not open (or is closing). */
static int engine_enter(void) {
    engine_lock();
    int ok = g_engine_ready && !g_engine_closing;
    if (ok) g_engine_users++;
    engine_unlock();
    if (!ok) g_audio_err = "audio: engine not open";
    return ok;
}

static void engine_leave(void) {
    engine_lock();
    if (--g_engine_users == 0) pthread_cond_broadcast(&g_engine_idle);
    engine_unlock();
}

/* The generator source's part in a render, a close and an unload (#4074;
 * "generator source", below). */
struct AudioGen;
static void gen_fill_pass(int worker);
static ma_uint32 gen_render_chunk(void);
static void gen_render_begin(void);
static void gen_render_end(void);
static void gen_engine_closing(void);
static void gen_unregister(struct AudioGen* g);
static void gen_free(struct AudioGen* g);

/* The twins waiting for their place take it, before a pass of the mix
 * (#4220; "twins", below). */
static void twins_join(int wait);

/* ---- master limiter (#4020) ---------------------------------------------
 *
 * A look-ahead peak limiter on the engine's final mix, off until
 * set_limiter turns it on. It runs as the engine's onProcess hook, which
 * miniaudio calls in place on every block ma_engine_read_pcm_frames
 * produces: on the device's thread for a device engine, inside render() for
 * a headless one. That is after the endpoint and its master volume, so
 * nothing is mixed after it.
 *
 * Per frame, the gain the frame needs is ceiling / peak, the peak taken over
 * every channel, so the stereo image holds. Then:
 *   1. the minimum of that gain over the last H frames (a 50 ms hold: the
 *      peaks of a 20 Hz tone are 25 ms apart, so a steady tone down to 20 Hz
 *      always has one in the window and the gain does not move between them,
 *      which is what pumping is);
 *   2. a release: the gain falls at once and rises toward that minimum with
 *      the time constant release_ms;
 *   3. the mean of the last W = D + 1 of those, which turns each fall into
 *      a straight ramp over D frames instead of a step;
 *   4. applied to the mix delayed by D frames (5 ms, the look-ahead).
 * A peak at frame p needs gain g. Every value of step 1 from p to p + H - 1
 * is at most g, step 2 never raises a value above step 1's, and the mean
 * that reaches the delayed frame p covers frames p to p + D, inside that
 * span, so the frame is scaled by at most g: no sample leaves past the
 * ceiling. The ceiling is held as a float and the gain math is in double,
 * so rounding to the float output cannot carry a sample over it. A mix that
 * never passes the ceiling keeps a gain of exactly 1.0, and comes out
 * bit-identical, D frames late.
 *
 * The state is the audio thread's alone. It is made at open and freed at
 * close, under g_engine_lock, while the limiter is off: a device engine's
 * thread may be running blocks by then, but limiter_process returns before
 * it touches any buffer unless `on` is set, and set_limiter sets it only
 * after the buffers exist. Close frees them after ma_engine_uninit has
 * stopped the device. set_limiter and limiter_off only write the atomics
 * below. Turning it on asks the audio thread to start from
 * a clean state, which shifts the output by the look-ahead at that moment;
 * set it before playback, or accept that step. */
#define LIMITER_LOOKAHEAD_MS 5.0
#define LIMITER_HOLD_MS      50.0

typedef struct {
    /* Sized at open from the engine's rate and channels. */
    ma_uint32  ch;
    ma_uint32  D;          /* look-ahead, frames: the delay */
    ma_uint32  W;          /* D + 1: the ramp's mean */
    ma_uint32  H;          /* the hold, frames, >= W */
    float*     delay;      /* D frames, interleaved ring */
    double*    ramp;       /* W gains, ring */
    double*    hold_val;   /* the hold's monotonic queue: values... */
    ma_uint64* hold_at;    /* ...and the frame each entered at */
    size_t     bytes;      /* the one allocation, for the caps free */
    void*      mem;
    /* The audio thread's running state. */
    ma_uint64  t;          /* frames processed since the last reset */
    ma_uint32  di, ri;     /* delay and ramp ring positions */
    ma_uint32  qh, qn;     /* hold queue head and length */
    double     ramp_sum;
    double     rel;        /* step 2's output for the last frame */
    /* Written by set_limiter / limiter_off, read by the audio thread. */
    _Atomic int    on;
    _Atomic int    reset;
    _Atomic float  ceiling;     /* linear, (0, 1] */
    _Atomic float  release_k;   /* 1 - exp(-1 / (release frames)) */
} Limiter;

static Limiter g_lim;   /* the buffers and sizes under g_engine_lock */

static void limiter_reset(Limiter* lim) {
    memset(lim->delay, 0, (size_t)lim->D * lim->ch * sizeof(float));
    for (ma_uint32 i = 0; i < lim->W; i++) lim->ramp[i] = 1.0;
    lim->ramp_sum = (double)lim->W;
    lim->t = 0;
    lim->di = lim->ri = 0;
    lim->qh = lim->qn = 0;
    lim->rel = 1.0;
}

static void limiter_process(void* user, float* buf, ma_uint64 frames) {
    Limiter* lim = (Limiter*)user;
    if (!atomic_load(&lim->on)) return;
    if (atomic_exchange(&lim->reset, 0)) limiter_reset(lim);
    const ma_uint32 ch = lim->ch;
    const float ceil_f = atomic_load(&lim->ceiling);
    const double ceil = (double)ceil_f;
    const double k = (double)atomic_load(&lim->release_k);
    for (ma_uint64 i = 0; i < frames; i++) {
        float* f = buf + i * ch;
        double peak = 0.0;
        for (ma_uint32 c = 0; c < ch; c++) {
            double a = fabs((double)f[c]);
            if (a > peak) peak = a;
        }
        double need = peak > ceil ? ceil / peak : 1.0;

        /* 1. The minimum over the last H frames: a queue of increasing
         * values, each newer than the one before it. */
        ma_uint64 t = lim->t++;
        if (lim->qn > 0 && lim->hold_at[lim->qh] + lim->H <= t) {   /* left the window */
            lim->qh = (lim->qh + 1) % lim->H;
            lim->qn--;
        }
        while (lim->qn > 0) {
            ma_uint32 tail = (lim->qh + lim->qn - 1) % lim->H;
            if (lim->hold_val[tail] < need) break;
            lim->qn--;
        }
        ma_uint32 at = (lim->qh + lim->qn) % lim->H;
        lim->hold_val[at] = need;
        lim->hold_at[at] = t;
        lim->qn++;
        double held = lim->hold_val[lim->qh];

        /* 2. Down at once, up with the release. */
        double rel = held < lim->rel ? held : lim->rel + k * (held - lim->rel);
        lim->rel = rel;

        /* 3. The mean of the last W. The running sum is recomputed once per
         * lap of the ring, so rounding cannot build up over a long mix. */
        lim->ramp_sum += rel - lim->ramp[lim->ri];
        lim->ramp[lim->ri] = rel;
        if (++lim->ri == lim->W) {
            lim->ri = 0;
            double s = 0.0;
            for (ma_uint32 j = 0; j < lim->W; j++) s += lim->ramp[j];
            lim->ramp_sum = s;
        }
        double g = lim->ramp_sum / (double)lim->W;
        if (g > 1.0) g = 1.0;

        /* 4. Applied to the frame D back. */
        float* d = lim->delay + (size_t)lim->di * ch;
        for (ma_uint32 c = 0; c < ch; c++) {
            float in = f[c];
            f[c] = g == 1.0 ? d[c] : (float)((double)d[c] * g);
            d[c] = in;
        }
        if (++lim->di == lim->D) lim->di = 0;
    }
}

/* Sizes and allocates the limiter for the open engine; the lock held and
 * the limiter off, so a block in flight does not read what this writes. A
 * failure leaves it unavailable (set_limiter says so) and the engine open. */
static void limiter_make_locked(void) {
    Limiter* lim = &g_lim;
    ma_uint32 sr = ma_engine_get_sample_rate(&g_engine);
    ma_uint32 ch = ma_engine_get_channels(&g_engine);
    ma_uint32 D = (ma_uint32)(sr * LIMITER_LOOKAHEAD_MS / 1000.0 + 0.5);
    if (D < 1) D = 1;
    ma_uint32 H = (ma_uint32)(sr * LIMITER_HOLD_MS / 1000.0 + 0.5);
    if (H < D + 1) H = D + 1;
    size_t bytes = (size_t)D * ch * sizeof(float)
                 + (size_t)(D + 1) * sizeof(double)
                 + (size_t)H * (sizeof(double) + sizeof(ma_uint64));
    /* Doubles and 64-bit counters first, so each array is aligned. */
    void* mem = aether_caps_malloc(bytes);
    if (!mem) return;
    char* p = (char*)mem;
    lim->hold_at  = (ma_uint64*)p; p += (size_t)H * sizeof(ma_uint64);
    lim->hold_val = (double*)p;    p += (size_t)H * sizeof(double);
    lim->ramp     = (double*)p;    p += (size_t)(D + 1) * sizeof(double);
    lim->delay    = (float*)p;
    lim->mem = mem;
    lim->bytes = bytes;
    lim->ch = ch;
    lim->D = D;
    lim->W = D + 1;
    lim->H = H;
    limiter_reset(lim);
    atomic_store(&lim->reset, 0);
    atomic_store(&lim->on, 0);
}

/* After ma_engine_uninit: the device has stopped, no block is in flight. */
static void limiter_free_locked(void) {
    Limiter* lim = &g_lim;
    atomic_store(&lim->on, 0);
    if (lim->mem) aether_caps_free(lim->mem, lim->bytes);
    lim->mem = NULL;
    lim->bytes = 0;
}

/* ---- band-limited resampling (#4149) ------------------------------------
 *
 * Each sound's engine node reads its source at basePitch * pitch * doppler
 * source frames per output frame (a source at another rate than the engine,
 * `pitch`, a Doppler shift), through the ma_resampler in
 * ma_engine_config.pitchResampling. miniaudio's default there is its linear
 * resampler with no low pass ("biquads becoming unstable"): a straight line
 * between samples, whose response is sinc squared, (sin x / x)^2 with
 * x = pi f / rate: -3.4 dB at 15 kHz from a 44.1 kHz source.
 *
 * RESAMPLER_SINC installs this backend instead: Smith's bandlimited
 * interpolation. Each output frame at source time t is
 *
 *     sum over j of x[j] * h((t - j) / s) / s,   s = max(1, ratio)
 *
 * with h a Kaiser-windowed sinc of SINC_HALF zero crossings a side, read
 * from a table of SINC_PHASES entries per crossing with linear
 * interpolation between entries. At a ratio of 1 or below the cutoff is the
 * source's Nyquist; above 1 (the source read faster, a rising pitch) the
 * kernel widens by the ratio, so its cutoff is the output's Nyquist and
 * what lies above it is filtered, not folded. The widening stops at
 * SINC_MAX_STRETCH; past that a source is read with the cutoff of
 * SINC_MAX_STRETCH. At a ratio of exactly 1 every tap falls on a table
 * entry that is 0, except the centre's 1: the source passes unchanged.
 *
 * Output frame k is the source at time k * ratio (no delay): the backend
 * reads SINC_HALF * s frames ahead of t, which the engine node supplies by
 * asking get_required_input_frame_count first. Time is kept exactly, as
 * the linear resampler keeps it: a whole part, an index into the history,
 * and a remainder over the output rate. The history keeps SINC_WMAX
 * frames behind t for the widest kernel.
 *
 * The weights are most of the time (#4265). At a ratio of 1 or below, tap k
 * is k whole crossings from tap 0, so all of a frame's taps stand at one
 * place between two entries: g_sinc_rows holds the table by that place, the
 * 32 taps of each side by side, and a frame's weights are a line between
 * two rows. Above 1 the taps are SINC_PHASES / s entries apart, a step
 * kept in fixed point. Both are done four at a time, and the four sums of a
 * frame are added in one order on every target, so a render is the same
 * bits on each. */
#define SINC_HALF        16
#define SINC_PHASES      512
#define SINC_MAX_STRETCH 8
#define SINC_WMAX        (SINC_HALF * SINC_MAX_STRETCH)
#define SINC_CAP         (2 * SINC_WMAX + 256)   /* history frames a channel */
#define SINC_BETA        9.0

#define SINC_TAPS        (2 * SINC_HALF)         /* at a ratio of 1 or below */

/* The kernel's right half, then zeros for as far past its end as a frame's
 * last taps are read (sinc_weights). */
static float g_sinc_table[(SINC_HALF + 5) * SINC_PHASES];
/* Row p: the weights at p / SINC_PHASES past a source frame, the tap
 * SINC_HALF - 1 frames behind it first. */
static float g_sinc_rows[SINC_PHASES + 1][SINC_TAPS];
static aether_once_t g_sinc_table_once = AETHER_ONCE_INIT;

/* I0, the modified Bessel function of order 0, by its series. */
static double sinc_bessel_i0(double x) {
    double sum = 1.0, term = 1.0, q = x * x / 4.0;
    for (int k = 1; k < 64; k++) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < sum * 1e-17) break;
    }
    return sum;
}

static void sinc_table_make(void) {
    if (!aether_once_begin(&g_sinc_table_once)) return;
    const double pi = 3.14159265358979323846;
    const int n = SINC_HALF * SINC_PHASES;
    double i0b = sinc_bessel_i0(SINC_BETA);
    for (int i = 0; i <= n; i++) {
        double x = (double)i / SINC_PHASES;          /* zero crossings from the centre */
        double s;
        if (i == 0) s = 1.0;
        else if (i % SINC_PHASES == 0) s = 0.0;      /* exact zeros: a ratio of 1 passes the source */
        else s = sin(pi * x) / (pi * x);
        double u = x / SINC_HALF;
        double w = sinc_bessel_i0(SINC_BETA * sqrt(u < 1.0 ? 1.0 - u * u : 0.0)) / i0b;
        g_sinc_table[i] = (float)(s * w);
    }
    for (int p = 0; p <= SINC_PHASES; p++)
        for (int k = 0; k < SINC_HALF; k++) {
            g_sinc_rows[p][SINC_HALF - 1 - k] = g_sinc_table[k * SINC_PHASES + p];
            g_sinc_rows[p][SINC_HALF + k] = g_sinc_table[(k + 1) * SINC_PHASES - p];
        }
    aether_once_done(&g_sinc_table_once);
}

#define FX_DIRTY           4      /* in the triple buffer's index: a new set */

/* A pitch or pan move. A jump (an immediate setter) then a glide before
 * the next mix must leave the start of the glide in the publication. */
typedef struct {
    float     jump, to;
    ma_uint32 jumps, frames;
} GlideSet;

typedef struct {
    ma_uint32 channels;
    ma_uint32 rate_in, rate_out;   /* source frames per output frame: rate_in / rate_out */
    ma_uint64 t_int;               /* the next output's time: a history index ... */
    ma_uint64 t_frac;              /* ... plus t_frac / rate_out */
    ma_uint32 count;               /* frames in the history */
    float* hist;                   /* channel c's frame i at hist[c * SINC_CAP + i] */
    /* Pitch moves (#4344). Until the first glide the engine node sets
     * the rate as usual. From then on the resampler owns the motion. */
    float base;                    /* source rate / engine rate */
    _Atomic float target, current;
    GlideSet want, slot[3];
    int back, front;
    atomic_int mid;
    ma_uint32 jumps, left;
    double to, step;
} SincResampler;

static size_t sinc_heap_size(ma_uint32 channels) {
    return sizeof(SincResampler) + (size_t)channels * SINC_CAP * sizeof(float);
}

static ma_result sinc_on_get_heap_size(void* ud, const ma_resampler_config* cfg, size_t* bytes) {
    (void)ud;
    if (cfg->format != ma_format_f32 || cfg->channels == 0) return MA_INVALID_ARGS;
    *bytes = sinc_heap_size(cfg->channels);
    return MA_SUCCESS;
}

static ma_result sinc_on_reset(void* ud, ma_resampling_backend* b) {
    (void)ud;
    SincResampler* r = (SincResampler*)b;
    /* SINC_WMAX silent frames before the source's first, which is at t. */
    memset(r->hist, 0, (size_t)r->channels * SINC_CAP * sizeof(float));
    r->count = SINC_WMAX;
    r->t_int = SINC_WMAX;
    r->t_frac = 0;
    return MA_SUCCESS;
}

static ma_result sinc_on_init(void* ud, const ma_resampler_config* cfg, void* heap,
                              ma_resampling_backend** out) {
    if (cfg->format != ma_format_f32 || cfg->channels == 0 ||
        cfg->sampleRateIn == 0 || cfg->sampleRateOut == 0) return MA_INVALID_ARGS;
    sinc_table_make();
    SincResampler* r = (SincResampler*)heap;
    r->channels = cfg->channels;
    r->rate_in = cfg->sampleRateIn;
    r->rate_out = cfg->sampleRateOut;
    r->base = (float)r->rate_in / (float)r->rate_out;
    atomic_init(&r->target, 0.0f);
    atomic_init(&r->current, 0.0f);
    r->back = 0;
    r->front = 1;
    atomic_init(&r->mid, 2);
    r->want = (GlideSet){0};
    r->jumps = r->left = 0;
    r->to = 1.0;
    r->step = 0.0;
    r->hist = (float*)(r + 1);
    sinc_on_reset(ud, (ma_resampling_backend*)r);
    *out = (ma_resampling_backend*)r;
    return MA_SUCCESS;
}

static void sinc_on_uninit(void* ud, ma_resampling_backend* b, const ma_allocation_callbacks* a) {
    (void)ud; (void)b; (void)a;   /* the heap is the engine node's */
}

/* The kernel's widening, and the frames it reaches a side of t. */
static double sinc_stretch(const SincResampler* r) {
    double s = (double)r->rate_in / (double)r->rate_out;
    if (s < 1.0) s = 1.0;
    if (s > SINC_MAX_STRETCH) s = SINC_MAX_STRETCH;
    return s;
}

static ma_uint32 sinc_reach(const SincResampler* r) {
    return (ma_uint32)ceil(SINC_HALF * sinc_stretch(r));
}

static ma_result sinc_on_set_rate(void* ud, ma_resampling_backend* b, ma_uint32 in, ma_uint32 out) {
    (void)ud;
    SincResampler* r = (SincResampler*)b;
    if (in == 0 || out == 0) return MA_INVALID_ARGS;
    /* The remainder is over the output rate: carry it to the new one. */
    r->t_frac = r->t_frac * out / r->rate_out;
    if (r->t_frac >= out) r->t_frac = out - 1;
    r->rate_in = in;
    r->rate_out = out;
    return MA_SUCCESS;
}

/* Same rounding as ma_resampler_set_rate_ratio, including the coarser
 * denominator above 4294. Carry the phase even across a change of scale. */
static void sinc_pitch_rate(SincResampler* r) {
    float ratio = r->base * (float)(r->to - r->step * r->left);
    ma_uint32 d = ratio < 4294.0f ? 1000000 : 1000;
    ma_uint32 n = (ma_uint32)((double)ratio * d + 0.5);
    if (r->rate_out == d) r->rate_in = n;
    else sinc_on_set_rate(NULL, (ma_resampling_backend*)r, n, d);
}

static void sinc_pitch_take(SincResampler* r) {
    if (!(atomic_load_explicit(&r->mid, memory_order_relaxed) & FX_DIRTY)) return;
    r->front = atomic_exchange_explicit(&r->mid, r->front, memory_order_acq_rel) & 3;
    const GlideSet* t = &r->slot[r->front];
    if (t->jumps == r->jumps && t->to == r->to) return;  /* repeated target */
    double from = t->jumps != r->jumps ? t->jump : r->to - r->step * r->left;
    r->jumps = t->jumps;
    r->to = t->to;
    r->left = from == r->to ? 0 : t->frames;
    r->step = r->left ? (r->to - from) / r->left : 0.0;
    if (!r->left) atomic_store(&r->current, (float)r->to);
    sinc_pitch_rate(r);
}

/* Drop history that no kernel reaches: everything over SINC_WMAX behind t. */
static void sinc_compact(SincResampler* r) {
    ma_uint64 drop = r->t_int > SINC_WMAX ? r->t_int - SINC_WMAX : 0;
    if (drop > r->count) drop = r->count;
    if (drop == 0) return;
    for (ma_uint32 c = 0; c < r->channels; c++) {
        float* h = r->hist + (size_t)c * SINC_CAP;
        memmove(h, h + drop, (size_t)(r->count - drop) * sizeof(float));
    }
    r->count -= (ma_uint32)drop;
    r->t_int -= drop;
}

/* Four floats, and four uint32_t. */
#if defined(__SSE2__)
#include <emmintrin.h>
typedef __m128  Sinc4;
typedef __m128i Sinc4u;
#define SINC4_SET(x)       _mm_set1_ps(x)
#define SINC4_LOAD(p)      _mm_loadu_ps(p)
#define SINC4_STORE(p, v)  _mm_storeu_ps((p), (v))
#define SINC4_ADD(a, b)    _mm_add_ps((a), (b))
#define SINC4_SUB(a, b)    _mm_sub_ps((a), (b))
#define SINC4_MUL(a, b)    _mm_mul_ps((a), (b))
#define SINC4U_SET(x)      _mm_set1_epi32((int)(x))
#define SINC4U_OF(a, b, c, d) _mm_set_epi32((int)(d), (int)(c), (int)(b), (int)(a))
#define SINC4U_STORE(p, v) _mm_storeu_si128((__m128i*)(p), (v))
#define SINC4U_ADD(a, b)   _mm_add_epi32((a), (b))
#define SINC4U_AND(a, b)   _mm_and_si128((a), (b))
#define SINC4U_SHR(v, n)   _mm_srli_epi32((v), (n))
#define SINC4U_FLOAT(v)    _mm_cvtepi32_ps(v)       /* values under 2^31 */
/* The entries at t[i[0..3]], and the ones after them. */
static inline void sinc4_pairs(const float* t, const uint32_t* i, Sinc4* at, Sinc4* next) {
    __m128 a = _mm_loadl_pi(_mm_setzero_ps(), (const __m64*)(const void*)(t + i[0]));
    __m128 b = _mm_loadl_pi(_mm_setzero_ps(), (const __m64*)(const void*)(t + i[2]));
    a = _mm_loadh_pi(a, (const __m64*)(const void*)(t + i[1]));
    b = _mm_loadh_pi(b, (const __m64*)(const void*)(t + i[3]));
    *at   = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
    *next = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
}
#elif defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
typedef float32x4_t Sinc4;
typedef uint32x4_t  Sinc4u;
#define SINC4_SET(x)       vdupq_n_f32(x)
#define SINC4_LOAD(p)      vld1q_f32(p)
#define SINC4_STORE(p, v)  vst1q_f32((p), (v))
#define SINC4_ADD(a, b)    vaddq_f32((a), (b))
#define SINC4_SUB(a, b)    vsubq_f32((a), (b))
#define SINC4_MUL(a, b)    vmulq_f32((a), (b))
#define SINC4U_SET(x)      vdupq_n_u32(x)
#define SINC4U_STORE(p, v) vst1q_u32((p), (v))
#define SINC4U_ADD(a, b)   vaddq_u32((a), (b))
#define SINC4U_AND(a, b)   vandq_u32((a), (b))
#define SINC4U_SHR(v, n)   vshrq_n_u32((v), (n))
#define SINC4U_FLOAT(v)    vcvtq_f32_u32(v)
static inline uint32x4_t SINC4U_OF(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    const uint32_t v[4] = { a, b, c, d };
    return vld1q_u32(v);
}
static inline void sinc4_pairs(const float* t, const uint32_t* i, Sinc4* at, Sinc4* next) {
    float32x4_t a = vcombine_f32(vld1_f32(t + i[0]), vld1_f32(t + i[1]));
    float32x4_t b = vcombine_f32(vld1_f32(t + i[2]), vld1_f32(t + i[3]));
    *at   = vuzp1q_f32(a, b);
    *next = vuzp2q_f32(a, b);
}
#else
typedef struct { float v[4]; }    Sinc4;
typedef struct { uint32_t v[4]; } Sinc4u;
#define SINC4_EACH(T, e) T r; for (int i = 0; i < 4; i++) r.v[i] = (e); return r
static inline Sinc4 SINC4_SET(float x)            { SINC4_EACH(Sinc4, x); }
static inline Sinc4 SINC4_LOAD(const float* p)    { SINC4_EACH(Sinc4, p[i]); }
static inline void  SINC4_STORE(float* p, Sinc4 v) { for (int i = 0; i < 4; i++) p[i] = v.v[i]; }
static inline Sinc4 SINC4_ADD(Sinc4 a, Sinc4 b)   { SINC4_EACH(Sinc4, a.v[i] + b.v[i]); }
static inline Sinc4 SINC4_SUB(Sinc4 a, Sinc4 b)   { SINC4_EACH(Sinc4, a.v[i] - b.v[i]); }
static inline Sinc4 SINC4_MUL(Sinc4 a, Sinc4 b)   { SINC4_EACH(Sinc4, a.v[i] * b.v[i]); }
static inline Sinc4u SINC4U_SET(uint32_t x)       { SINC4_EACH(Sinc4u, x); }
static inline Sinc4u SINC4U_OF(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    Sinc4u r = { { a, b, c, d } };
    return r;
}
static inline void  SINC4U_STORE(uint32_t* p, Sinc4u v) { for (int i = 0; i < 4; i++) p[i] = v.v[i]; }
static inline Sinc4u SINC4U_ADD(Sinc4u a, Sinc4u b) { SINC4_EACH(Sinc4u, a.v[i] + b.v[i]); }
static inline Sinc4u SINC4U_AND(Sinc4u a, Sinc4u b) { SINC4_EACH(Sinc4u, a.v[i] & b.v[i]); }
static inline Sinc4u SINC4U_SHR(Sinc4u a, int n)  { SINC4_EACH(Sinc4u, a.v[i] >> n); }
static inline Sinc4 SINC4U_FLOAT(Sinc4u a)        { SINC4_EACH(Sinc4, (float)a.v[i]); }
static inline void sinc4_pairs(const float* t, const uint32_t* i, Sinc4* at, Sinc4* next) {
    for (int k = 0; k < 4; k++) { at->v[k] = t[i[k]]; next->v[k] = t[i[k] + 1]; }
}
#endif

/* The sum of w[k] * h[k], as eight running sums. */
static float sinc_sum(const float* w, const float* h, ma_uint32 taps) {
    Sinc4 a = SINC4_SET(0.0f), b = SINC4_SET(0.0f);
    ma_uint32 k = 0;
    for (; k + 8 <= taps; k += 8) {
        a = SINC4_ADD(a, SINC4_MUL(SINC4_LOAD(w + k), SINC4_LOAD(h + k)));
        b = SINC4_ADD(b, SINC4_MUL(SINC4_LOAD(w + k + 4), SINC4_LOAD(h + k + 4)));
    }
    if (k + 4 <= taps) {
        a = SINC4_ADD(a, SINC4_MUL(SINC4_LOAD(w + k), SINC4_LOAD(h + k)));
        k += 4;
    }
    float four[4];
    SINC4_STORE(four, SINC4_ADD(a, b));
    float sum = (four[0] + four[1]) + (four[2] + four[3]);
    for (; k < taps; k++) sum += w[k] * h[k];
    return sum;
}

/* A place in the table, in entries: 14 bits of index and 18 between that
 * entry and the next. */
#define SINC_FX_BITS 18
#define SINC_FX_ONE  (1u << SINC_FX_BITS)

/* w[k]: the table at `from` + k * `by`, for k < n, four at a time: up to
 * three past w[n - 1] are written. */
static void sinc_weights(float* w, uint32_t from, uint32_t by, ma_uint32 n) {
    uint32_t i[4];
    Sinc4u at = SINC4U_OF(from, from + by, from + 2u * by, from + 3u * by);
    const Sinc4u by4 = SINC4U_SET(4u * by), frac = SINC4U_SET(SINC_FX_ONE - 1u);
    const Sinc4 unit = SINC4_SET(1.0f / (float)SINC_FX_ONE);
    for (ma_uint32 k = 0; k < n; k += 4) {
        Sinc4 lo, hi;
        SINC4U_STORE(i, SINC4U_SHR(at, SINC_FX_BITS));
        sinc4_pairs(g_sinc_table, i, &lo, &hi);
        Sinc4 a = SINC4_MUL(SINC4U_FLOAT(SINC4U_AND(at, frac)), unit);
        SINC4_STORE(w + k, SINC4_ADD(lo, SINC4_MUL(a, SINC4_SUB(hi, lo))));
        at = SINC4U_ADD(at, by4);
    }
}

/* What a run of frames at one ratio shares. */
typedef struct {
    double unit;        /* 1 / rate_out */
    int stretched;
    double step;        /* above 1: table entries from tap to tap */
    uint32_t step_fx;
    float gain;         /* 1 / s */
} SincRate;

static SincRate sinc_rate(const SincResampler* r) {
    SincRate q;
    double s = sinc_stretch(r);
    q.unit = 1.0 / (double)r->rate_out;
    q.stretched = s > 1.0;
    q.step = (double)SINC_PHASES / s;
    q.step_fx = (uint32_t)(q.step * SINC_FX_ONE + 0.5);
    q.gain = (float)(1.0 / s);
    return q;
}

static void sinc_frame(const SincResampler* r, const SincRate* q, ma_uint32 reach, float* out) {
    const ma_uint32 ch = r->channels;
    if (!q->stretched) {
        const float* h = r->hist + (size_t)(r->t_int + 1 - SINC_HALF);
        if (r->t_frac == 0) {
            /* On a source frame every tap but its own is an exact zero. The
             * sum it stands for has no negative zero. */
            for (ma_uint32 c = 0; c < ch; c++)
                out[c] = h[(size_t)c * SINC_CAP + SINC_HALF - 1] + 0.0f;
            return;
        }
        double x = (double)r->t_frac * q->unit * SINC_PHASES;
        int p = (int)x;
        if (p >= SINC_PHASES) p = SINC_PHASES - 1;
        const float* w0 = g_sinc_rows[p];
        const float* w1 = g_sinc_rows[p + 1];
        const Sinc4 a = SINC4_SET((float)(x - p));
        float wts[SINC_TAPS];
        for (int k = 0; k < SINC_TAPS; k += 4) {
            Sinc4 lo = SINC4_LOAD(w0 + k);
            SINC4_STORE(wts + k, SINC4_ADD(lo, SINC4_MUL(a, SINC4_SUB(SINC4_LOAD(w1 + k), lo))));
        }
        for (ma_uint32 c = 0; c < ch; c++)
            out[c] = sinc_sum(wts, h + (size_t)c * SINC_CAP, SINC_TAPS);
        return;
    }
    /* The taps behind t, the farthest first, and those ahead of it. As many
     * on every frame of a run: a count that followed the kernel's end went
     * from one to the next and back, and the loops' ends were mispredicted.
     * Past the kernel's end a weight is 0, for up to a tap past it at the
     * reach and three more to a round four: the history has those behind t
     * (SINC_WMAX is a round four), and those ahead are not summed. */
    float wl[SINC_WMAX], wr[SINC_WMAX];
    const ma_uint32 behind = (reach + 3u) & ~3u;
    double f = (double)r->t_frac * q->unit;
    uint32_t left  = (uint32_t)(f * q->step * SINC_FX_ONE + 0.5);
    uint32_t right = (uint32_t)((1.0 - f) * q->step * SINC_FX_ONE + 0.5);
    sinc_weights(wl, left + (behind - 1) * q->step_fx, 0u - q->step_fx, behind);
    sinc_weights(wr, right, q->step_fx, reach);
    const float* h = r->hist + (size_t)(r->t_int + 1);
    for (ma_uint32 c = 0; c < ch; c++, h += SINC_CAP)
        out[c] = (sinc_sum(wl, h - behind, behind) + sinc_sum(wr, h, reach)) * q->gain;
}

static ma_result sinc_on_process(void* ud, ma_resampling_backend* b, const void* in_,
                                 ma_uint64* n_in, void* out_, ma_uint64* n_out) {
    (void)ud;
    SincResampler* r = (SincResampler*)b;
    const float* in = (const float*)in_;
    float* out = (float*)out_;
    ma_uint64 cap_in = *n_in, cap_out = *n_out, used = 0, made = 0;
    ma_uint32 ch = r->channels;
    sinc_pitch_take(r);
    ma_uint32 moving = r->left;
    ma_uint32 reach = sinc_reach(r);
    SincRate q = sinc_rate(r);
    ma_uint64 whole = r->rate_in / r->rate_out, part = r->rate_in % r->rate_out;
    while (made < cap_out) {
        while (r->count < r->t_int + reach + 1 && used < cap_in) {
            if (r->count == SINC_CAP) sinc_compact(r);
            if (r->count == 0 && r->t_int > SINC_WMAX) {
                /* Behind every kernel already (a ratio over the history):
                 * taken and dropped at once. */
                r->t_int--;
            } else {
                for (ma_uint32 c = 0; c < ch; c++)
                    r->hist[(size_t)c * SINC_CAP + r->count] = in ? in[used * ch + c] : 0.0f;
                r->count++;
            }
            used++;
        }
        if (r->count < r->t_int + reach + 1) break;   /* out of source */
        if (out) sinc_frame(r, &q, reach, out + made * ch);
        made++;
        r->t_int += whole;
        r->t_frac += part;
        if (r->t_frac >= r->rate_out) {
            r->t_frac -= r->rate_out;
            r->t_int++;
        }
        /* Move only after an output frame, including across short input
         * blocks. The antialias kernel follows the rate as it crosses 1. */
        if (r->left) {
            r->left--;
            sinc_pitch_rate(r);
            reach = sinc_reach(r);
            q = sinc_rate(r);
            whole = r->rate_in / r->rate_out;
            part = r->rate_in % r->rate_out;
        }
    }
    if (moving) atomic_store_explicit(&r->current,
        (float)(r->to - r->step * r->left), memory_order_relaxed);
    *n_in = used;
    *n_out = made;
    return MA_SUCCESS;
}

static ma_uint64 sinc_on_latency_in(void* ud, const ma_resampling_backend* b) {
    (void)ud;
    return sinc_reach((const SincResampler*)b);
}

static ma_uint64 sinc_on_latency_out(void* ud, const ma_resampling_backend* b) {
    (void)ud;
    const SincResampler* r = (const SincResampler*)b;
    return (ma_uint64)sinc_reach(r) * r->rate_out / r->rate_in;
}

/* Counts at the current rate. A glide is installed only on a sound node:
 * it pulls from its processing cache until process() produces the output
 * it needs. No converter or group relies on a fixed-rate count for it.
 * The source frames process() takes to make `n` output frames: each frame
 * it takes either extends the history or, when it is behind every kernel,
 * moves t back one, so it takes (t_last + reach + 1) - count. */
static ma_result sinc_on_required_in(void* ud, const ma_resampling_backend* b, ma_uint64 n,
                                     ma_uint64* need) {
    (void)ud;
    const SincResampler* r = (const SincResampler*)b;
    *need = 0;
    if (n == 0) return MA_SUCCESS;
    ma_uint64 T = r->t_int * r->rate_out + r->t_frac + (n - 1) * r->rate_in;
    ma_uint64 want = T / r->rate_out + sinc_reach(r) + 1;
    *need = want > r->count ? want - r->count : 0;
    return MA_SUCCESS;
}

/* The output frames `n` more source frames let process() make: frame k
 * needs floor(t_k) <= count + n - reach - 1. */
static ma_result sinc_on_expected_out(void* ud, const ma_resampling_backend* b, ma_uint64 n,
                                      ma_uint64* made) {
    (void)ud;
    const SincResampler* r = (const SincResampler*)b;
    *made = 0;
    ma_uint64 have = (ma_uint64)r->count + n;
    ma_uint64 reach = sinc_reach(r);
    if (have < reach + 1) return MA_SUCCESS;
    ma_uint64 A = have - reach - 1;
    if (A < r->t_int) return MA_SUCCESS;
    ma_uint64 T0 = r->t_int * r->rate_out + r->t_frac;
    ma_uint64 lim = (A + 1) * r->rate_out;
    *made = (lim - T0 + r->rate_in - 1) / r->rate_in;
    return MA_SUCCESS;
}

static ma_resampling_backend_vtable g_sinc_vtable = {
    sinc_on_get_heap_size, sinc_on_init, sinc_on_uninit, sinc_on_process,
    sinc_on_set_rate, sinc_on_latency_in, sinc_on_latency_out,
    sinc_on_required_in, sinc_on_expected_out, sinc_on_reset
};

/* The resampler a sound's rate, pitch and Doppler go through: set before an
 * engine opens, read when it opens. */
static int g_resampler = 0;   /* AETHER_AUDIO_RESAMPLER_LINEAR */

int aether_audio_set_resampler(int kind) {
    if (kind != 0 && kind != 1) {
        g_audio_err = "audio: the resampler is RESAMPLER_LINEAR (0) or RESAMPLER_SINC (1)";
        return 0;
    }
    engine_lock();
    int open = g_engine_ready;
    if (!open) g_resampler = kind;
    engine_unlock();
    if (open) {
        g_audio_err = "audio: set the resampler before open (each sound takes the engine's when it is made)";
        return 0;
    }
    g_audio_err = "";
    return 1;
}

int aether_audio_resampler(void) {
    engine_lock();
    int k = g_resampler;
    engine_unlock();
    return k;
}

/* The device's period in milliseconds, 0 for miniaudio's: set before an open. */
static int g_period_ms = 0;

int aether_audio_set_period(int ms) {
    if (ms < 0 || ms > 200) {
        g_audio_err = "audio: a period is 1 to 200 ms, or 0 for the default";
        return 0;
    }
    engine_lock();
    int open = g_engine_ready;
    if (!open) g_period_ms = ms;
    engine_unlock();
    if (open) {
        g_audio_err = "audio: set the period before open";
        return 0;
    }
    g_audio_err = "";
    return 1;
}

int aether_audio_period(void) {
    engine_lock();
    int ms = g_period_ms;
    engine_unlock();
    return ms;
}

/* The device's pass: miniaudio's own, after the waiting twins have taken
 * their place (#4220). It never waits for the program: when the program
 * holds the twins, they join at the next pass. */
static void engine_device_pass(ma_device* dev, void* out, const void* in, ma_uint32 frames) {
    twins_join(0);
    ma_engine_data_callback_internal(dev, out, in, frames);
}

static ma_engine_config engine_config_with_limiter(void) {
    ma_engine_config cfg = ma_engine_config_init();
    cfg.dataCallback = engine_device_pass;
    cfg.periodSizeInMilliseconds = (ma_uint32)g_period_ms;
    cfg.onProcess = limiter_process;
    cfg.pProcessUserData = &g_lim;
    if (g_resampler == 1) {
        cfg.pitchResampling = ma_resampler_config_init(ma_format_f32, 0, 0, 0,
                                                       ma_resample_algorithm_custom);
        cfg.pitchResampling.pBackendVTable = &g_sinc_vtable;
    }
    return cfg;
}

int aether_audio_set_limiter(double ceiling_db, double release_ms) {
    if (!(ceiling_db >= -60.0 && ceiling_db <= 0.0)) {
        g_audio_err = "audio: limiter ceiling must be in [-60, 0] dBFS";
        return 0;
    }
    if (!(release_ms >= 1.0 && release_ms <= 5000.0)) {
        g_audio_err = "audio: limiter release must be in [1, 5000] ms";
        return 0;
    }
    if (!engine_enter()) return 0;
    engine_lock();
    int ok = g_lim.mem != NULL;
    double sr = ok ? (double)ma_engine_get_sample_rate(&g_engine) : 0.0;
    engine_unlock();
    if (!ok) {
        engine_leave();
        g_audio_err = "audio: the limiter could not be allocated";
        return 0;
    }
    atomic_store(&g_lim.ceiling, (float)pow(10.0, ceiling_db / 20.0));
    atomic_store(&g_lim.release_k, (float)(1.0 - exp(-1000.0 / (release_ms * sr))));
    if (!atomic_load(&g_lim.on)) {
        atomic_store(&g_lim.reset, 1);
        atomic_store(&g_lim.on, 1);
    }
    engine_leave();
    g_audio_err = "";
    return 1;
}

int aether_audio_limiter_off(void) {
    if (!engine_enter()) return 0;
    atomic_store(&g_lim.on, 0);
    engine_leave();
    g_audio_err = "";
    return 1;
}

int aether_audio_limiter_latency_frames(void) {
    if (!engine_enter()) return 0;
    int v = atomic_load(&g_lim.on) ? (int)g_lim.D : 0;
    engine_leave();
    return v;
}

/* The engine as open() makes it; the lock held. */
static int engine_open_locked(void) {
    if (g_engine_ready) return 1;
    g_audio_err = "";

    /* First attempt: default engine, real device auto-selected. */
    ma_engine_config dev_cfg = engine_config_with_limiter();
    if (ma_engine_init(&dev_cfg, &g_engine) == MA_SUCCESS) {
        g_is_null = 0;
        g_engine_ready = 1;
        limiter_make_locked();
        return 1;
    }

    /* Fallback: force the null backend so headless environments still get a
     * fully-functional (silent) engine: decode, transport, seek, position
     * all work against the null device's steady clock. */
    ma_backend nullBackend = ma_backend_null;
    if (ma_context_init(&nullBackend, 1, NULL, &g_null_ctx) != MA_SUCCESS) {
        g_audio_err = "audio: could not initialise any backend";
        return 0;
    }
    ma_engine_config cfg = engine_config_with_limiter();
    cfg.pContext = &g_null_ctx;
    if (ma_engine_init(&cfg, &g_engine) != MA_SUCCESS) {
        ma_context_uninit(&g_null_ctx);
        g_audio_err = "audio: could not initialise the null engine";
        return 0;
    }
    g_is_null = 1;
    g_engine_ready = 1;
    limiter_make_locked();
    return 1;
}

int aether_audio_open(void) {
    engine_lock();
    engine_wait_close();
    int rc = engine_open_locked();
    engine_unlock();
    return rc;
}

/* Headless: an engine with no device and no mixer thread. Nothing advances
 * until render() pulls frames through the graph, so every number a test
 * reads back (position, played frames, peaks) is a function of the calls it
 * made, not of wall-clock time. This is what lets a headless test hold a mix
 * to numbers the way ae3d's renderers are held to pixels (#2205). */
static int engine_open_headless_locked(int sample_rate, int channels) {
    if (g_engine_ready) { g_audio_err = "audio: engine already open"; return 0; }
    if (sample_rate <= 0) { g_audio_err = "audio: sample_rate must be > 0"; return 0; }
    if (channels <= 0)    { g_audio_err = "audio: channels must be > 0"; return 0; }
    if (channels > MA_MAX_CHANNELS) { g_audio_err = "audio: more channels than miniaudio supports (254)"; return 0; }
    g_audio_err = "";

    ma_engine_config cfg = engine_config_with_limiter();
    cfg.noDevice   = MA_TRUE;
    cfg.channels   = (ma_uint32)channels;
    cfg.sampleRate = (ma_uint32)sample_rate;
    if (ma_engine_init(&cfg, &g_engine) != MA_SUCCESS) {
        g_audio_err = "audio: could not initialise the headless engine";
        return 0;
    }
    g_is_null = 1;
    g_headless = 1;
    g_engine_ready = 1;
    limiter_make_locked();
    return 1;
}

int aether_audio_open_headless(int sample_rate, int channels) {
    engine_lock();
    engine_wait_close();
    int rc = engine_open_headless_locked(sample_rate, channels);
    engine_unlock();
    return rc;
}

static void engine_detach_all_locked(void);   /* after the handle types */

/* Closes the engine once no call is using it: new calls are refused from the
 * moment it starts, the ones under way finish first. Every source and group
 * still live is taken out of the graph before the engine is freed. */
void aether_audio_close(void) {
    engine_lock();
    engine_wait_close();
    if (!g_engine_ready) { engine_unlock(); return; }
    g_engine_closing = 1;
    while (g_engine_users > 0) pthread_cond_wait(&g_engine_idle, &g_engine_lock);
    /* The generators' worker stops without the lock: a fill in a std.audio
     * call takes it, and is refused at once (closing). Opens and other
     * closes wait meanwhile (g_engine_closing). */
    engine_unlock();
    gen_engine_closing();
    engine_lock();
    engine_detach_all_locked();
    if (g_render) {
        aether_caps_free(g_render, g_render_bytes);
        g_render = NULL;
        g_render_bytes = 0;
        g_render_cap_frames = 0;
        g_render_frames = 0;
    }
    ma_engine_uninit(&g_engine);
    limiter_free_locked();   /* the device has stopped: no block in flight */
    if (g_is_null && !g_headless) ma_context_uninit(&g_null_ctx);
    g_engine_ready = 0;
    atomic_store(&g_voices, 0);
    g_is_null = 0;
    g_headless = 0;
    g_engine_closing = 0;
    pthread_cond_broadcast(&g_engine_idle);
    engine_unlock();
}

int aether_audio_is_null_backend(void) {
    engine_lock();
    int v = g_is_null;
    engine_unlock();
    return v;
}

int aether_audio_is_headless(void) {
    engine_lock();
    int v = g_headless;
    engine_unlock();
    return v;
}

/* render and the reads of its block run under the lock: the block is one,
 * shared by every thread that renders. A render with generators (#4074)
 * mixes in chunks of at most half a generator's ring and calls their fills
 * on this thread before each, with the engine's lock let go (a fill may
 * call std.audio); g_render_lock keeps the block one render's meanwhile,
 * and the render's reference keeps a close waiting. */
static int audio_render_locked(int frames);

int aether_audio_render(int frames) {
    gen_render_begin();
    int r = audio_render_locked(frames);
    gen_render_end();
    return r;
}

static int audio_render_locked(int frames) {
    engine_lock();
    if (!g_engine_ready || g_engine_closing || !g_headless) {
        engine_unlock();
        g_audio_err = "audio: render needs a headless engine (open_headless)";
        return 0;
    }
    if (frames <= 0) { engine_unlock(); return 0; }
    if ((unsigned)frames > AUDIO_RENDER_MAX_FRAMES) {
        engine_unlock();
        g_audio_err = "audio: render block too large";
        return 0;
    }
    ma_uint32 ch = ma_engine_get_channels(&g_engine);
    if ((size_t)frames > g_render_cap_frames) {
        if (g_render) aether_caps_free(g_render, g_render_bytes);
        g_render_bytes = (size_t)frames * ch * sizeof(float);
        g_render = (float*)aether_caps_malloc(g_render_bytes);
        if (!g_render) {
            g_render_bytes = 0;
            g_render_cap_frames = 0;
            engine_unlock();
            g_audio_err = "audio: out of memory";
            return 0;
        }
        g_render_cap_frames = (size_t)frames;
    }
    g_engine_users++;   /* a close waits for this render */
    ma_uint64 done = 0;
    for (;;) {
        ma_uint64 want = (ma_uint64)frames - done;
        engine_unlock();
        ma_uint32 chunk = gen_render_chunk();
        if (chunk) {
            if (want > chunk) want = chunk;
            gen_fill_pass(0);
        }
        engine_lock();
        if (g_engine_closing) break;
        ma_uint64 read = 0;
        twins_join(1);
        ma_engine_read_pcm_frames(&g_engine, g_render + (size_t)done * ch, want, &read);
        done += read;
        if (read < want || done >= (ma_uint64)frames) break;
    }
    g_render_frames = (size_t)done;
    if (--g_engine_users == 0) pthread_cond_broadcast(&g_engine_idle);
    engine_unlock();
    return (int)done;
}

double aether_audio_rendered_peak(int channel) {
    engine_lock();
    if (!g_render || !g_engine_ready) { engine_unlock(); return 0.0; }
    ma_uint32 ch = ma_engine_get_channels(&g_engine);
    if (channel < 0 || (ma_uint32)channel >= ch) { engine_unlock(); return 0.0; }
    float peak = 0.0f;
    for (size_t i = 0; i < g_render_frames; i++) {
        float v = g_render[i * ch + (size_t)channel];
        if (v < 0) v = -v;
        if (v > peak) peak = v;
    }
    engine_unlock();
    return (double)peak;
}

double aether_audio_rendered_sample(int frame, int channel) {
    engine_lock();
    if (!g_render || !g_engine_ready) { engine_unlock(); return 0.0; }
    ma_uint32 ch = ma_engine_get_channels(&g_engine);
    if (frame < 0 || (size_t)frame >= g_render_frames ||
        channel < 0 || (ma_uint32)channel >= ch) {
        engine_unlock();
        return 0.0;
    }
    double v = (double)g_render[(size_t)frame * ch + (size_t)channel];
    engine_unlock();
    return v;
}

const char* aether_audio_last_error(void) {
    return g_audio_err;
}

/* ---- queue (stream) data source ---------------------------------------- */

/* PCM the program pushes in while the sound plays: a bounded ring with one
 * writer (stream_push on the program's thread, or a generator's filler) and
 * one reader for each sound that plays it, all on the mixer's thread (or
 * render()'s). Data crosses on a ring, not a call: rule 3 of the
 * realtime-callback contract in docs/cross-references/audio.md §6. An empty
 * ring plays silence and counts the shortfall as underruns rather than
 * ending the sound: a procedural source that falls behind should recover,
 * not stop. The sound pulls from the ring a block (512 frames) ahead of the
 * output, so `queued` and the underrun count lead what has been heard by up
 * to a block.
 *
 * Places are counts of frames since the queue was made, 64 bits, never
 * wrapped: frame f is in the ring at f modulo its capacity. `written` is
 * the writer's; each reader has a place of its own (#4220: a sound and its
 * twins read one queue at their own rates), and a frame's room is free once
 * the reader furthest behind has passed it.
 *
 * The writer finds that reader by walking the queue's list, in the order
 * the readers were made, under the queue's lock, which the mixer never
 * takes. A twin waiting for its place (`waits`) holds none. It takes the
 * place of a reader made before it, on the mixer's thread, before that
 * reader moves on: so a walk that sees the older reader moved on, and comes
 * to the twin after, sees the twin's place too, and never frees a frame the
 * twin has yet to play. */
typedef struct StreamRing {
    struct StreamRing* older;    /* the ring this one replaced */
    ma_uint8*          data;     /* on MA_SIMD_ALIGNMENT, as miniaudio's rings */
    ma_uint32          capacity; /* frames */
    size_t             bytes;    /* the one allocation, for the caps free */
} StreamRing;

struct StreamSource;

typedef struct StreamQueue {
    ma_format            format;
    ma_uint32            channels;
    ma_uint32            rate;
    ma_uint32            bpf;       /* bytes a frame */
    ma_uint32            capacity;  /* frames the writer may be ahead */
    /* The ring now. A generator's grows when its readers drift apart
     * (queue_grow); a ring replaced stays until the queue goes, as the mixer
     * may be reading it: they double, so together they are less than one
     * more of the last. */
    _Atomic(StreamRing*) ring;
    ma_atomic_uint64     written;
    pthread_mutex_t      lock;      /* the list, and the writer's walk of it */
    struct StreamSource* readers;   /* oldest first */
    struct AudioGen*     gen;       /* a generator's filler (#4074), else NULL */
} StreamQueue;

typedef struct StreamSource {
    ma_data_source_base  base;
    StreamQueue*         q;
    struct StreamSource* next;      /* the queue's next reader */
    atomic_int           waits;     /* a twin with no place yet */
    ma_atomic_uint64     frames_read;   /* its place: real frames delivered to the mixer */
    ma_atomic_uint64     underruns;     /* silent frames substituted */
    ma_atomic_uint64     pass_base;     /* frames_read as the device's last pass began */
    ma_atomic_uint64     pass_ns;       /* and when that was; 0 before the first */
} StreamSource;

static StreamRing* ring_new(ma_uint32 capacity, ma_uint32 bpf) {
    size_t bytes = sizeof(StreamRing) + MA_SIMD_ALIGNMENT + (size_t)capacity * bpf;
    StreamRing* r = (StreamRing*)aether_caps_malloc(bytes);
    if (!r) return NULL;
    uintptr_t at = ((uintptr_t)(r + 1) + MA_SIMD_ALIGNMENT - 1) & ~(uintptr_t)(MA_SIMD_ALIGNMENT - 1);
    r->older = NULL;
    r->data = (ma_uint8*)at;
    r->capacity = capacity;
    r->bytes = bytes;
    return r;
}

static StreamQueue* queue_new(int sample_rate, int channels, int format, ma_uint32 capacity) {
    StreamQueue* q = (StreamQueue*)aether_caps_malloc(sizeof(StreamQueue));
    if (!q) return NULL;
    memset(q, 0, sizeof(*q));
    q->format   = (ma_format)format;
    q->channels = (ma_uint32)channels;
    q->rate     = (ma_uint32)sample_rate;
    q->bpf      = ma_get_bytes_per_frame(q->format, q->channels);
    q->capacity = capacity;
    StreamRing* r = ring_new(capacity, q->bpf);
    if (!r) { aether_caps_free(q, sizeof(StreamQueue)); return NULL; }
    atomic_init(&q->ring, r);
    ma_atomic_uint64_set(&q->written, 0);
    pthread_mutex_init(&q->lock, NULL);
    return q;
}

static void queue_free(StreamQueue* q) {
    StreamRing* r = atomic_load(&q->ring);
    while (r) {
        StreamRing* older = r->older;
        aether_caps_free(r, r->bytes);
        r = older;
    }
    pthread_mutex_destroy(&q->lock);
    aether_caps_free(q, sizeof(StreamQueue));
}

static void queue_join(StreamQueue* q, StreamSource* st) {
    pthread_mutex_lock(&q->lock);
    StreamSource** p = &q->readers;
    while (*p) p = &(*p)->next;
    st->q = q;
    st->next = NULL;
    *p = st;
    pthread_mutex_unlock(&q->lock);
}

/* Takes `st` off the queue's readers, once no pass reads it; 1 when it was
 * the last, and the queue is the caller's to free. */
static int queue_leave(StreamSource* st) {
    StreamQueue* q = st->q;
    pthread_mutex_lock(&q->lock);
    StreamSource** p = &q->readers;
    while (*p && *p != st) p = &(*p)->next;
    if (*p) *p = st->next;
    int last = q->readers == NULL;
    pthread_mutex_unlock(&q->lock);
    return last;
}

/* The places of the readers furthest behind and furthest ahead, the lock
 * held; 0 when none has a place. */
static int queue_places(StreamQueue* q, ma_uint64* least, ma_uint64* most) {
    int any = 0;
    for (StreamSource* r = q->readers; r; r = r->next) {
        if (atomic_load(&r->waits)) continue;
        ma_uint64 at = ma_atomic_uint64_get(&r->frames_read);
        if (!any || at < *least) *least = at;
        if (!any || at > *most) *most = at;
        any = 1;
    }
    return any;
}

/* Frames pushed that a reader at `at` has yet to play. */
static ma_uint32 queue_ahead_of(StreamQueue* q, ma_uint64 at) {
    ma_uint64 w = ma_atomic_uint64_get(&q->written);
    return w > at ? (ma_uint32)(w - at) : 0;
}

/* The clock std.os.now_monotonic_ns reads. */
int64_t os_now_monotonic_ns_raw(void);

/* A device pass pulls the mix in several blocks one straight after another:
 * reads further apart than this belong to different passes. */
#define PASS_GAP_NS 1000000

/* After the mixer's read of a generator's ring: wake its filler when the
 * reader has few frames left (the generator section, below). */
static void gen_after_read(struct AudioGen* g, ma_uint32 left);

static ma_result stream_read(ma_data_source* ds, void* out, ma_uint64 n, ma_uint64* read) {
    StreamSource* s = (StreamSource*)ds;
    StreamQueue* q = s->q;
    ma_uint8* dst = (ma_uint8*)out;
    ma_uint64 now = (ma_uint64)os_now_monotonic_ns_raw();
    ma_uint64 at = ma_atomic_uint64_get(&s->frames_read);
    if (now - ma_atomic_uint64_get(&s->pass_ns) > PASS_GAP_NS) {
        ma_atomic_uint64_set(&s->pass_base, at);
        ma_atomic_uint64_set(&s->pass_ns, now);
    }
    /* `written` before the ring: a frame only a new ring holds is counted
     * after that ring is published (queue_grow). */
    ma_uint64 have = queue_ahead_of(q, at);
    StreamRing* ring = atomic_load(&q->ring);
    ma_uint64 done = have < n ? have : n;
    if (dst) {
        ma_uint64 copied = 0;
        while (copied < done) {
            ma_uint32 pos = (ma_uint32)((at + copied) % ring->capacity);
            ma_uint64 run = ring->capacity - pos;
            if (run > done - copied) run = done - copied;
            memcpy(dst + copied * q->bpf, ring->data + (size_t)pos * q->bpf, (size_t)(run * q->bpf));
            copied += run;
        }
        if (done < n) ma_silence_pcm_frames(dst + done * q->bpf, n - done, q->format, q->channels);
    }
    ma_atomic_uint64_set(&s->frames_read, at + done);
    ma_atomic_uint64_fetch_add(&s->underruns, n - done);
    if (q->gen) gen_after_read(q->gen, queue_ahead_of(q, at + done));
    if (read) *read = n;
    return MA_SUCCESS;
}
static ma_result stream_seek(ma_data_source* ds, ma_uint64 frame) {
    (void)ds; (void)frame;
    return MA_NOT_IMPLEMENTED;   /* a queue has no past to seek into */
}
static ma_result stream_format(ma_data_source* ds, ma_format* f, ma_uint32* ch,
                               ma_uint32* rate, ma_channel* map, size_t cap) {
    StreamQueue* q = ((StreamSource*)ds)->q;
    if (f) *f = q->format;
    if (ch) *ch = q->channels;
    if (rate) *rate = q->rate;
    if (map && cap > 0) ma_channel_map_init_standard(ma_standard_channel_map_default, map, cap, q->channels);
    return MA_SUCCESS;
}
static ma_result stream_cursor(ma_data_source* ds, ma_uint64* cur) {
    if (cur) *cur = ma_atomic_uint64_get(&((StreamSource*)ds)->frames_read);
    return MA_SUCCESS;
}
static ma_result stream_length(ma_data_source* ds, ma_uint64* len) {
    (void)ds;
    if (len) *len = 0;
    return MA_NOT_IMPLEMENTED;   /* open-ended: duration reports 0 */
}
static const ma_data_source_vtable g_stream_vtable = {
    stream_read, stream_seek, stream_format, stream_cursor, stream_length, NULL, 0
};

/* ---- pan node ---------------------------------------------------------- */

/* Equal-power panning as a node between the sound and its group. miniaudio's
 * own ma_panner is a linear crossfade in both of its modes; the constant-
 * power law the ask names is the Web Audio StereoPannerNode one, which this
 * reproduces exactly so an engine can compute its expected numbers from the
 * spec:
 *   mono source:  x = (pan+1)/2;  L = m*cos(x*pi/2),  R = m*sin(x*pi/2)
 *   stereo, pan<=0: x = pan+1;    L = l + r*cos(x*pi/2), R = r*sin(x*pi/2)
 *   stereo, pan>0:  x = pan;      L = l*cos(x*pi/2),     R = r + l*sin(x*pi/2)
 * A stereo source at 0 passes through at unity, so the pre-#2205 volume of
 * existing stereo playback is unchanged. `pan` is read atomically: the
 * setter runs on the program's thread, this on the mixer's. Non-stereo
 * engine layouts pass through untouched. */
/* ---- per-source filter and delayed taps (#4082) -------------------------
 *
 * Two biquad stages on a source's output, and up to four taps: copies of
 * that filtered output read later from a delay line of the source's own,
 * each scaled, filtered by one stage of its own and panned, then summed with
 * the source into its group. A game does its acoustics with them: air
 * absorption fitted onto the stages by distance (ISO 9613-1), first
 * reflections as image sources, one tap each, delayed by the extra path over
 * the speed of sound.
 *
 * They run in the pan node, on the mixer's thread, and keep the realtime
 * contract of docs/cross-references/audio.md §6. A setting crosses as data:
 * the program's call computes the stage's coefficients and writes the whole
 * set into a triple buffer (three slots and one atomic index, wait-free on
 * both sides, so the mixer never waits on a writer and never reads a set
 * half-written); the mixer takes the newest set at the start of a block and
 * glides to it.
 *
 * A glide is linear, per frame, over FX_GLIDE_MS, and a new setting restarts
 * it from where the value is. 50 ms is longer than a game frame down to
 * 20 frames a second: a program that moves a tap's delay every frame keeps
 * it moving at a steady speed (the steady pitch shift of a moving image
 * source) instead of stepping and resting, which warbles. Coefficients
 * glide too. A stage is Andrew Simper's linear trapezoidal state variable
 * filter (Cytomic, "SvfLinearTrapOptimised2"): the same bilinear transform
 * of the same analog prototypes as the RBJ cookbook, so the same response,
 * but with integrator states that stay continuous while its coefficients
 * move. A direct-form biquad does not: gliding its coefficients from an
 * 8 kHz low-pass to a 300 Hz one passes through sets that ring, and a 1 kHz
 * sine through it stepped 1.6 times further between two samples than the
 * sine itself. A tap that is silent (its gain 0 now) takes a new delay at
 * once, so a tap moved to another face fades out, moves, and fades in.
 *
 * The delay line is mono (the source's one channel, or the mean of its
 * channels) and is read between samples with a 4-point cubic (Catmull-Rom),
 * exact at a whole number of frames, linear for a delay under 2 frames.
 * It holds FX_MAX_DELAY_MS at the engine's rate and is made at the source's
 * first tap.
 *
 * Diffusion (#4263). A tap is its source again, so beside it, at a like level
 * and some milliseconds late, the two make a comb: even hollows that sweep
 * as either moves, heard as a flanger. A wall scatters part of what it
 * sends back. tap_diffusion runs the tap's copy, before its filter, through
 * four Schroeder all-passes in series (M. R. Schroeder, "Natural Sounding
 * Artificial Reverberation", 1962), v = x - g z and y = g v + z, z being v
 * M frames ago, which spread it in time and leave its level at every
 * frequency. The amount scales the lengths, and no exact copy is mixed
 * beside the spread one: the two are one signal in other phases, and
 * comb by themselves. At 0 every length is 0 and a stage is its input. The
 * lengths glide as a delay does, read between two frames meanwhile, and
 * rest on whole frames, where the stages are all-pass exactly. Each tap of
 * each source has lengths of its own, so that two reflections do not comb
 * each other either; a twin has those of the sound it was made from, so
 * the two together are that sound.
 *
 * The tail. miniaudio processes a node with an input attached every block,
 * whether or not its input gave frames: ma_node_input_bus_read_pcm_frames
 * silences what its attachments did not give and reports the whole block
 * read. So after a stop, a pause or the source's end the pan node still
 * runs, on silence, and the taps drain on their own; nothing has to keep
 * the node alive. is_sounding is true while they do (the source's last
 * sound is less than the longest delay behind, or a tap's filter or its
 * diffusion still rings); the source's own clock and its is_playing are not touched.
 * unload ends the tail at once. Once drained, a block of silence in costs a
 * scan for a nonzero sample and nothing else.
 *
 * Off is exact. Until a source's first filter or tap, its node runs the
 * plain pan below, untouched, and with every stage and tap off again it
 * runs the same code; the graph is never changed. */
#define FX_STAGES          2
#define FX_TAPS            4
#define FX_KIND_OFF        0
#define FX_KIND_LOW_PASS   1
#define FX_KIND_HIGH_SHELF 2
#define FX_KIND_HIGH_PASS  3
#define FX_MAX_DELAY_MS    2000.0
#define FX_GLIDE_MS        50.0
#define FX_DIFF            4      /* all-pass stages of a tap's diffusion */
#define FX_DIFF_G          0.5
#define FX_DIFF_OWN        0.06   /* a tap's own lengths are within this of the full ones */

/* A stage's coefficients: a1 a2 a3 run the filter, m0 m1 m2 mix its input,
 * band-pass and low-pass into the output. The identity's mix is 1 0 0. */
typedef struct { double c[6]; } Svf;

static const Svf g_svf_identity = { { 0.0, 0.0, 0.0, 1.0, 0.0, 0.0 } };

typedef struct {
    int kind;
    Svf sv;         /* the identity when off */
} FxStageSet;

typedef struct {
    double     delay;     /* frames */
    double     gain;      /* 0: off */
    double     gl, gr;    /* the pan's gains, mono law */
    double     spread[FX_DIFF];   /* the diffusion's lengths, whole frames; all 0: none */
    FxStageSet filter;
} FxTapSet;

typedef struct {
    FxStageSet stage[FX_STAGES];
    FxTapSet   tap[FX_TAPS];
} FxSet;

/* A biquad stage on the mixer's side: its coefficients now, where they
 * glide to, the step per frame, and its state per channel. */
typedef struct {
    double c[6], to[6], dc[6];
    ma_uint32 left;      /* frames of glide left */
    int on;              /* runs */
    int off_after;       /* the glide is to the identity: stop at its end */
} StageRun;

typedef struct { double ic1, ic2; } SvfState;

typedef struct {
    double v[4], to[4], dv[4];   /* delay (frames), gain, gl, gr */
    ma_uint32 left[4];           /* frames left to each target */
    int gliding;                 /* how many of left[] are nonzero */
    int on;
    StageRun f;
    SvfState  fs;
    /* The diffusion: its lengths now, where they glide to and the step per
     * frame, over a glide of their own; the ring slot written next; and the
     * frames since a stage last held anything. */
    double m[FX_DIFF], mto[FX_DIFF], dm[FX_DIFF];
    ma_uint32 whole[FX_DIFF];   /* m at rest */
    int diffuse;         /* runs */
    int moving;          /* the lengths glide */
    ma_uint32 mleft;     /* frames of that left */
    ma_uint32 dw, still;
} TapRun;

typedef struct SourceFx {
    /* The program's side, under g_engine_lock: every setting as last made,
     * and the slot it writes next. */
    FxSet      want;
    int        back;
    /* The triple buffer. */
    FxSet      slot[3];
    atomic_int mid;              /* the middle slot, | FX_DIRTY when new */
    /* The mixer's side. */
    int        front;
    ma_uint32  ch;
    ma_uint32  glide;            /* frames */
    double     rate;
    StageRun   stage[FX_STAGES];
    TapRun     tap[FX_TAPS];
    SvfState*   st;               /* stage s, channel c: st[s * ch + c] */
    int        any_on;           /* a stage or a tap runs */
    /* The delay line, made by the first tap: `len` and the zeroed line are
     * written before line_pub is published (release); the mixer loads it
     * once (acquire) into `line`, its own. */
    _Atomic(float*) line_pub;
    float*     line;
    ma_uint32  len, w;
    ma_uint64  quiet;            /* frames since the last nonzero one written */
    int        line_live;        /* written by the last block */
    /* The diffusion's rings, made by the first amount above 0 and crossing
     * as the line does: tap k's stage s at ring[k * ring_tap + ring_off[s]],
     * a power of two long. */
    _Atomic(float*) ring_pub;
    float*     ring;
    ma_uint32  ring_off[FX_DIFF], ring_mask[FX_DIFF], ring_tap;
    size_t     ring_bytes;
    atomic_int sounding;         /* the taps are draining */
    size_t     bytes, line_bytes;
} SourceFx;

/* The RBJ cookbook's low-pass, high-pass and high-shelf (Robert Bristow-Johnson,
 * "Cookbook formulae for audio EQ biquad filter coefficients") in Simper's
 * form: g = tan(pi hz / rate) (times sqrt(A) for the shelf), k = 1 / Q,
 * A = 10^(gain_db / 40). The same transfer function as the cookbook's
 * biquad, which std/audio/test_audio_fx.ae holds it to. */
static Svf svf_design(int kind, double hz, double q, double gain_db, double rate) {
    Svf v = g_svf_identity;
    double k = 1.0 / q;
    double g = tan(MA_PI_D * hz / rate);
    double m0, m1, m2;
    if (kind == FX_KIND_LOW_PASS) {
        m0 = 0.0; m1 = 0.0; m2 = 1.0;
    } else if (kind == FX_KIND_HIGH_PASS) {
        m0 = 1.0; m1 = -k; m2 = -1.0;
    } else if (kind == FX_KIND_HIGH_SHELF) {
        double A = pow(10.0, gain_db / 40.0);
        g *= sqrt(A);
        m0 = A * A;
        m1 = k * (1.0 - A) * A;
        m2 = 1.0 - A * A;
    } else {
        return v;
    }
    double a1 = 1.0 / (1.0 + g * (g + k));
    v.c[0] = a1;
    v.c[1] = g * a1;
    v.c[2] = g * g * a1;
    v.c[3] = m0; v.c[4] = m1; v.c[5] = m2;
    return v;
}

static inline double svf_run(const double* c, SvfState* s, double v0) {
    double v3 = v0 - s->ic2;
    double v1 = c[0] * s->ic1 + c[1] * v3;
    double v2 = s->ic2 + c[1] * s->ic1 + c[2] * v3;
    s->ic1 = 2.0 * v1 - s->ic1;
    s->ic2 = 2.0 * v2 - s->ic2;
    return c[3] * v0 + c[4] * v1 + c[5] * v2;
}

/* Below 1e-30 (-600 dB) a state is 0: a decaying filter fed silence would
 * otherwise reach the subnormals, which x86 runs many times slower. Once a
 * block; no audio filter falls past 2e-308 from 1e-30 in one. */
static inline void svf_flush(SvfState* s) {
    if (fabs(s->ic1) < 1e-30) s->ic1 = 0.0;
    if (fabs(s->ic2) < 1e-30) s->ic2 = 0.0;
}

/* A stage takes a new setting, its state cleared by the caller when it
 * was off. A source's stage fades in from its input (the filter's own a1 to
 * a3, the identity's mix) and out to it (the mix back to 1 0 0); a tap's
 * starts at its setting, as its gain fades in. */
static int stage_retarget(StageRun* r, const FxStageSet* t, ma_uint32 G, int fade_in) {
    double to[6];
    int was_on = r->on;
    if (t->kind == FX_KIND_OFF) {
        if (!r->on || r->off_after) return 0;
        memcpy(to, r->to, sizeof to);
        to[3] = 1.0; to[4] = 0.0; to[5] = 0.0;
        r->off_after = 1;
    } else {
        memcpy(to, t->sv.c, sizeof to);
        if (r->on && !r->off_after && memcmp(r->to, to, sizeof to) == 0) return 0;
        if (!r->on) {
            r->on = 1;
            memcpy(r->c, to, sizeof r->c);
            if (fade_in) { r->c[3] = 1.0; r->c[4] = 0.0; r->c[5] = 0.0; }
        }
        r->off_after = 0;
    }
    for (int k = 0; k < 6; k++) {
        r->to[k] = to[k];
        r->dc[k] = (to[k] - r->c[k]) / (double)G;
    }
    r->left = G;
    return !was_on;
}

/* One frame of a stage's glide; 1 when it has just turned off. */
static inline int stage_step(StageRun* r) {
    if (!r->left) return 0;
    for (int k = 0; k < 6; k++) r->c[k] += r->dc[k];
    if (--r->left == 0) {
        memcpy(r->c, r->to, sizeof r->c);
        if (r->off_after) { r->on = 0; r->off_after = 0; return 1; }
    }
    return 0;
}

/* The delay line at `d` frames before the frame just written. A delay is at
 * most len - 4 frames, so the read is less than one length behind the
 * write: one add wraps it (no division per tap per frame). */
static inline double line_read(const SourceFx* fx, double d) {
    double pos = (double)fx->w - d;
    /* floor without a libm call (x86-64 has no rounding instruction before
     * SSE4.1): the cast truncates toward 0, one lower below it. Exact, as
     * |pos| is far under 2^53. */
    long long i0 = (long long)pos;
    if ((double)i0 > pos) i0--;
    double fr = pos - (double)i0;
    ma_uint32 len = fx->len;
    ma_uint32 i = (ma_uint32)(i0 < 0 ? i0 + (long long)len : i0);
    double x0 = fx->line[i];
    if (fr == 0.0) return x0;
    double x1 = fx->line[i + 1 == len ? 0 : i + 1];
    if (d < 2.0) return x0 + fr * (x1 - x0);
    double xm = fx->line[i == 0 ? len - 1 : i - 1];
    double x2 = fx->line[i + 2 >= len ? i + 2 - len : i + 2];
    double c1 = 0.5 * (x1 - xm);
    double c2 = xm - 2.5 * x0 + 2.0 * x1 - 0.5 * x2;
    double c3 = 0.5 * (x2 - xm) + 1.5 * (x0 - x1);
    return ((c3 * fr + c2) * fr + c1) * fr + x0;
}

/* A ring's value, or 0 near it: as svf_flush, but every frame, for a short
 * stage falls from 1e-30 to the subnormals of a float within one block. */
#define RING_FLUSH(v) (fabs(v) < 1e-30 ? 0.0 : (v))

/* One frame of tap k's diffusion while its lengths glide. Under one frame a
 * length reaches into the value being made, which is then solved for. */
static MA_NO_INLINE double diffuse_gliding(SourceFx* fx, TapRun* r, int k, double x) {
    float* tap = fx->ring + (size_t)k * fx->ring_tap;
    ma_uint32 w = r->dw++;
    double held = 0.0;
    for (int s = 0; s < FX_DIFF; s++) {
        float* ring = tap + fx->ring_off[s];
        ma_uint32 mask = fx->ring_mask[s];
        ma_uint32 i = (ma_uint32)r->m[s];
        double f = r->m[s] - (double)i;
        double v, z;
        if (i == 0) {
            double z1 = ring[(w - 1) & mask];
            v = (x - FX_DIFF_G * f * z1) / (1.0 + FX_DIFF_G * (1.0 - f));
            z = v + f * (z1 - v);
        } else {
            z = ring[(w - i) & mask];
            z += f * (ring[(w - i - 1) & mask] - z);
            v = x - FX_DIFF_G * z;
        }
        x = FX_DIFF_G * v + z;
        v = RING_FLUSH(v);
        held += fabs(v);
        ring[w & mask] = (float)v;
    }
    if (held != 0.0) r->still = 0;
    else if (r->still < UINT32_MAX) r->still++;
    return x;
}

/* The same at rest, the lengths whole frames. A stage's output is taken as
 * g x + (1 - g^2) z, which is g v + z without the wait for v: the stages
 * follow one another, so that chain is what a frame takes. Out of line, as
 * the one above: the mix's loop keeps its registers for the taps that do
 * not diffuse. */
static MA_NO_INLINE double diffuse_resting(SourceFx* fx, TapRun* r, int k, double x) {
    float* tap = fx->ring + (size_t)k * fx->ring_tap;
    ma_uint32 w = r->dw++;
    double held = 0.0;
#define STAGE(s) do {                                                         \
        float* ring = tap + fx->ring_off[s];                                  \
        ma_uint32 mask = fx->ring_mask[s], m = r->whole[s];                   \
        double z = m ? ring[(w - m) & mask] : x / (1.0 + FX_DIFF_G);          \
        double v = x - FX_DIFF_G * z;                                         \
        x = FX_DIFF_G * x + (1.0 - FX_DIFF_G * FX_DIFF_G) * z;                \
        v = RING_FLUSH(v);                                                    \
        held += fabs(v);                                                      \
        ring[w & mask] = (float)v;                                            \
    } while (0)
    STAGE(0); STAGE(1); STAGE(2); STAGE(3);
#undef STAGE
    if (held != 0.0) r->still = 0;
    else if (r->still < UINT32_MAX) r->still++;
    return x;
}

/* The lengths are at their target: at 0, the diffusion is off. */
static void diffuse_rest(TapRun* r) {
    memcpy(r->m, r->mto, sizeof r->m);
    r->moving = 0;
    r->diffuse = 0;
    for (int s = 0; s < FX_DIFF; s++) {
        r->whole[s] = (ma_uint32)r->m[s];
        if (r->whole[s]) r->diffuse = 1;
    }
}

/* A tap that is on takes the lengths of its diffusion: at once when it is
 * silent, and otherwise over the glide. Off, it starts at length 0, where a
 * stage is its input and its ring that input over 1 + g. A length grows by
 * less than a frame each frame, so the one frame before is all of the ring
 * that is read before it is written. A program that sets the tap every frame
 * publishes the same lengths again and again: their glide goes on, where one
 * started anew each time would never end. */
static void diffuse_take(SourceFx* fx, TapRun* r, int k, const FxTapSet* ts, ma_uint32 G) {
    int want = 0, silent = r->v[1] == 0.0;
    for (int s = 0; s < FX_DIFF; s++) if (ts->spread[s] != 0.0) want = 1;
    if (!r->diffuse) {
        if (!want) return;
        if (!fx->ring) fx->ring = atomic_load_explicit(&fx->ring_pub, memory_order_acquire);
        float* tap = fx->ring + (size_t)k * fx->ring_tap;
        memset(tap, 0, fx->ring_tap * sizeof(float));
        memset(r->m, 0, sizeof r->m);
        r->diffuse = 1;
        r->dw = 0;
        r->still = UINT32_MAX;
        if (!silent && fx->line) {
            float v = (float)(line_read(fx, r->v[0]) / (1.0 + FX_DIFF_G));
            for (int s = 0; s < FX_DIFF; s++) tap[fx->ring_off[s] + fx->ring_mask[s]] = v;
            r->still = 0;
        }
    }
    if (r->moving && !silent && memcmp(r->mto, ts->spread, sizeof r->mto) == 0) return;
    memcpy(r->mto, ts->spread, sizeof r->mto);
    if (silent) { diffuse_rest(r); return; }
    r->moving = 0;
    for (int s = 0; s < FX_DIFF; s++) {
        r->dm[s] = (r->mto[s] - r->m[s]) / (double)G;
        if (r->dm[s] != 0.0) r->moving = 1;
    }
    r->mleft = G;
    if (!r->moving) diffuse_rest(r);
}

/* The mixer takes the newest set, if there is one, and starts gliding. */
static void fx_take(SourceFx* fx) {
    if (!(atomic_load_explicit(&fx->mid, memory_order_relaxed) & FX_DIRTY)) return;
    fx->front = atomic_exchange_explicit(&fx->mid, fx->front, memory_order_acq_rel) & 3;
    const FxSet* t = &fx->slot[fx->front];
    ma_uint32 G = fx->glide;
    for (int s = 0; s < FX_STAGES; s++) {
        if (stage_retarget(&fx->stage[s], &t->stage[s], G, 1))
            memset(fx->st + (size_t)s * fx->ch, 0, fx->ch * sizeof(SvfState));
    }
    for (int k = 0; k < FX_TAPS; k++) {
        TapRun* r = &fx->tap[k];
        const FxTapSet* ts = &t->tap[k];
        if (ts->gain == 0.0 && (!r->on || r->v[1] == 0.0)) {
            r->on = 0;
            continue;
        }
        if (!r->on) {
            /* A previous fade may have finished while the delay, filter
             * or diffusion was still moving. Start this tap fresh. */
            memset(r, 0, sizeof *r);
            r->on = 1;
            r->v[0] = ts->delay;
            r->v[2] = ts->gl;
            r->v[3] = ts->gr;
            memcpy(r->to, r->v, sizeof r->to);
        }
        diffuse_take(fx, r, k, ts, G);
        if (r->v[1] == 0.0) {   /* silent: moves at once */
            r->v[0] = r->to[0] = ts->delay;
            r->left[0] = 0;
        }
        /* A publication repeats every setting, including those of the
         * other taps. Only a changed target gets a new deadline. Even
         * a moving reflection must finish fading out on time (#4327). */
        double to[4] = { ts->delay, ts->gain, ts->gl, ts->gr };
        r->gliding = 0;
        for (int j = 0; j < 4; j++) {
            if (r->to[j] != to[j]) {
                r->to[j] = to[j];
                r->left[j] = r->v[j] == to[j] ? 0 : G;
                r->dv[j] = (to[j] - r->v[j]) / (double)G;
            }
            if (r->left[j]) r->gliding++;
        }
        if (stage_retarget(&r->f, &ts->filter, G, 0))
            memset(&r->fs, 0, sizeof r->fs);
    }
    int any = 0;
    for (int s = 0; s < FX_STAGES; s++) any |= fx->stage[s].on;
    for (int k = 0; k < FX_TAPS; k++) any |= fx->tap[k].on;
    fx->any_on = any;
}

/* A source's pan (#4288). `pan` sets it at once, at the next block; `pan_ms`
 * glides to it. A pan set in one sample steps one ear down and the other up,
 * which ticks when a source changes side.
 *
 * What the program last asked crosses to the mixer as a filter's setting
 * does, whole, in a triple buffer. The mixer takes only the newest, so a set
 * says all of it: where the pan was last put at once (`jump`, and `jumps`,
 * which counts those), and where it goes from there. The mixer moves to
 * `jump` when the count is new to it, and otherwise glides from where the
 * pan is, so a glide asked right after a `pan` starts from that pan even
 * when no block ran between the two. */
/* The mixer's side. The pan of the next frame is to - step * left, so a
 * glide ends on `to` exactly, whatever the blocks. */
typedef struct {
    float     to;
    double    step;
    ma_uint32 left;          /* frames of glide left */
    ma_uint32 jumps;
    double    dc, ds;        /* the cosine and sine of one frame's turn */
} PanRun;

typedef struct {
    ma_node_base    base;
    ma_atomic_float pan;      /* as last asked, for get_pan */
    int             mono;     /* the source is 1-channel (upmixed L == R) */
    int             bus;      /* a group's (#3816): the stages, and no pan */
    ma_uint32       voice;    /* counts an engine's sounds, for the diffusion's lengths;
                                 a twin has its origin's */
    _Atomic(SourceFx*) fx;    /* made by the first filter or tap */
    GlideSet        want;     /* the program's side, under g_engine_lock */
    int             back;
    GlideSet        slot[3];  /* the triple buffer, as SourceFx's */
    atomic_int      mid;
    int             front;    /* the mixer's side */
    PanRun          run;
} PanNode;

/* A frame's two gains. The angle turns by the same step every frame, so the
 * power of the two ears stays level all along; within a block it is turned
 * by the sum formulas (four multiplies), from a cosine and a sine taken at
 * the block's first gliding frame. */
typedef struct {
    float  gl, gr;
    int    right;            /* two channels, right of the middle: that law */
    int    turning;
    double c, s;
} PanGains;

/* The gains of a pan at rest, by the source's law. */
static PanGains pan_rest(const PanNode* p) {
    PanGains g = { 0 };
    float pan = p->run.to;
    g.right = !p->mono && !(pan <= 0.0f);
    double x = p->mono ? (pan + 1.0) * 0.5 : g.right ? (double)pan : pan + 1.0;
    g.gl = (float)cos(x * MA_PI_D / 2.0);
    g.gr = (float)sin(x * MA_PI_D / 2.0);
    return g;
}

/* The gains of the next frame of a glide, which it then leaves behind. */
static inline void pan_glide(PanNode* p, PanGains* g) {
    PanRun* r = &p->run;
    double pan = (double)r->to - r->step * (double)r->left;
    int right = !p->mono && pan > 0.0;
    if (g->turning && right == g->right) {
        double c = g->c * r->dc - g->s * r->ds;
        g->s = g->s * r->dc + g->c * r->ds;
        g->c = c;
    } else {   /* the first frame, or the middle crossed: the other law */
        double x = p->mono ? (pan + 1.0) * 0.5 : right ? pan : pan + 1.0;
        g->c = cos(x * MA_PI_D / 2.0);
        g->s = sin(x * MA_PI_D / 2.0);
        g->right = right;
        g->turning = 1;
    }
    g->gl = (float)g->c;
    g->gr = (float)g->s;
    r->left--;
}

/* One frame, by the law of a mono source or of a side of the middle. `out`
 * may be the frame itself. */
static inline void pan_frame(int mono, const PanGains* g, float l, float r, float* out) {
    if (mono) {
        out[0] = l * g->gl;
        out[1] = l * g->gr;
    } else if (!g->right) {
        out[0] = l + r * g->gl;
        out[1] = r * g->gr;
    } else {
        out[0] = l * g->gl;
        out[1] = r + l * g->gr;
    }
}

/* The mixer takes the newest pan, if there is one. */
static void pan_take(PanNode* p) {
    if (!(atomic_load_explicit(&p->mid, memory_order_relaxed) & FX_DIRTY)) return;
    p->front = atomic_exchange_explicit(&p->mid, p->front, memory_order_acq_rel) & 3;
    const GlideSet* t = &p->slot[p->front];
    PanRun* r = &p->run;
    double from = t->jumps != r->jumps ? (double)t->jump
                                       : (double)r->to - r->step * (double)r->left;
    r->jumps = t->jumps;
    r->to = t->to;
    r->left = from == (double)t->to ? 0 : t->frames;
    r->step = r->left ? ((double)t->to - from) / (double)r->left : 0.0;
    double turn = r->step * (p->mono ? 0.5 : 1.0) * MA_PI_D / 2.0;
    r->dc = cos(turn);
    r->ds = sin(turn);
}

static void pan_plain(PanNode* p, const float* src, float* dst, ma_uint32 n, ma_uint32 ch);
static void pan_fx(PanNode* p, SourceFx* fx, const float* src, float* dst, ma_uint32 n,
                   ma_uint32 ch);

static void pan_process(ma_node* node, const float** in, ma_uint32* in_count,
                        float** out, ma_uint32* out_count) {
    PanNode* p = (PanNode*)node;
    ma_uint32 n = *out_count;
    ma_uint32 ch = ma_node_get_output_channels(node, 0);
    SourceFx* fx = atomic_load_explicit(&p->fx, memory_order_acquire);
    pan_take(p);
    if (fx) {
        /* After the take: a tap it turns on was published after its line. */
        fx_take(fx);
        if (!fx->line) fx->line = atomic_load_explicit(&fx->line_pub, memory_order_acquire);
        if (fx->any_on || atomic_load_explicit(&fx->sounding, memory_order_relaxed)) {
            /* A line the plain path left unwritten holds what played
             * before it: the taps start from silence instead. */
            if (fx->line && !fx->line_live) {
                memset(fx->line, 0, (size_t)fx->len * sizeof(float));
                fx->quiet = UINT64_MAX;
            }
            fx->line_live = 1;
            pan_fx(p, fx, in[0], out[0], n, ch);
            *in_count = n;
            return;
        }
        fx->line_live = 0;
    }
    pan_plain(p, in[0], out[0], n, ch);
    *in_count = n;
}

/* The pan of a source with no filter or tap on: the frames of a glide
 * (#4288), then, for a pan at rest, the loops from before #4082,
 * unchanged. */
static void pan_plain(PanNode* p, const float* src, float* dst, ma_uint32 n, ma_uint32 ch) {
    if (ch != 2 || p->bus) {
        ma_copy_pcm_frames(dst, src, n, ma_format_f32, ch);
        return;
    }
    if (p->run.left) {
        PanGains g = { 0 };
        for (; n && p->run.left; n--, src += 2, dst += 2) {
            pan_glide(p, &g);
            pan_frame(p->mono, &g, src[0], src[1], dst);
        }
    }
    float pan = p->run.to;
    if (p->mono) {
        double x = (pan + 1.0) * 0.5;
        float gl = (float)cos(x * MA_PI_D / 2.0), gr = (float)sin(x * MA_PI_D / 2.0);
        for (ma_uint32 i = 0; i < n; i++) {
            float m = src[i * 2];
            dst[i * 2] = m * gl;
            dst[i * 2 + 1] = m * gr;
        }
    } else if (pan <= 0.0f) {
        double x = pan + 1.0;
        float gl = (float)cos(x * MA_PI_D / 2.0), gr = (float)sin(x * MA_PI_D / 2.0);
        for (ma_uint32 i = 0; i < n; i++) {
            float l = src[i * 2], r = src[i * 2 + 1];
            dst[i * 2] = l + r * gl;
            dst[i * 2 + 1] = r * gr;
        }
    } else {
        double x = pan;
        float gl = (float)cos(x * MA_PI_D / 2.0), gr = (float)sin(x * MA_PI_D / 2.0);
        for (ma_uint32 i = 0; i < n; i++) {
            float l = src[i * 2], r = src[i * 2 + 1];
            dst[i * 2] = l * gl;
            dst[i * 2 + 1] = r + l * gr;
        }
    }
}

/* A block of silence into a source whose taps have drained and whose
 * filters hold nothing comes out as silence: no frame is worked. Glides
 * that are under way end at their targets (nothing is heard either way),
 * so a tap faded to 0 turns off. 1 when the block was this. */
static int fx_silent_block(SourceFx* fx, const float* src, float* dst, ma_uint32 n,
                           ma_uint32 ch) {
    if (atomic_load_explicit(&fx->sounding, memory_order_relaxed)) return 0;
    size_t total = (size_t)n * ch;
    for (size_t i = 0; i < total; i++) if (src[i] != 0.0f) return 0;
    for (int s = 0; s < FX_STAGES; s++) {
        if (!fx->stage[s].on) continue;
        for (ma_uint32 c = 0; c < ch; c++) {
            const SvfState* st = fx->st + (size_t)s * ch + c;
            if (st->ic1 != 0.0 || st->ic2 != 0.0) return 0;
        }
    }
    for (int k = 0; k < FX_TAPS; k++) {
        const TapRun* r = &fx->tap[k];
        if (r->on && r->f.on && (r->fs.ic1 != 0.0 || r->fs.ic2 != 0.0)) return 0;
    }
    memset(dst, 0, total * sizeof(float));
    int any = 0;
    for (int s = 0; s < FX_STAGES; s++) {
        StageRun* r = &fx->stage[s];
        if (r->left) {
            memcpy(r->c, r->to, sizeof r->c);
            r->left = 0;
            if (r->off_after) { r->on = 0; r->off_after = 0; }
        }
        any |= r->on;
    }
    for (int k = 0; k < FX_TAPS; k++) {
        TapRun* r = &fx->tap[k];
        if (!r->on) continue;
        if (r->f.left) {
            memcpy(r->f.c, r->f.to, sizeof r->f.c);
            r->f.left = 0;
            if (r->f.off_after) { r->f.on = 0; r->f.off_after = 0; }
        }
        if (r->moving) diffuse_rest(r);
        if (r->gliding) {
            memcpy(r->v, r->to, sizeof r->v);
            memset(r->left, 0, sizeof r->left);
            r->gliding = 0;
            if (r->v[1] == 0.0) { r->on = 0; continue; }
        }
        any = 1;
    }
    fx->any_on = any;
    return 1;
}

/* The pan with the stages and taps: the stages filter into `dst`, the
 * filtered frame goes into the delay line, the pan's law (the same
 * arithmetic as pan_plain) is applied to it in place, and each tap adds its
 * copy. Frame by frame, so a tap of under one frame reads the frame just
 * written. */
static void pan_fx(PanNode* p, SourceFx* fx, const float* src, float* dst, ma_uint32 n,
                   ma_uint32 ch) {
    if (fx_silent_block(fx, src, dst, n, ch)) {
        p->run.left -= p->run.left < n ? p->run.left : n;   /* unheard, it goes on */
        return;
    }
    int mono = p->mono && ch == 2;
    int gliding = p->run.left != 0;
    PanGains g = { 0 };
    if (!gliding) g = pan_rest(p);
    /* The longest delay this block can reach, for the tail. */
    double maxd = 0.0;
    int taps_on = 0;
    for (int k = 0; k < FX_TAPS; k++) {
        TapRun* r = &fx->tap[k];
        if (!r->on) continue;
        taps_on = 1;
        double d = r->v[0] > r->to[0] ? r->v[0] : r->to[0];
        if (d > maxd) maxd = d;
    }
    for (ma_uint32 i = 0; i < n; i++) {
        const float* fi = src + (size_t)i * ch;
        float* fo = dst + (size_t)i * ch;

        /* The source's stages. A mono source upmixed to stereo has L == R:
         * one channel is filtered and copied. */
        ma_uint32 fch = mono ? 1 : ch;
        for (ma_uint32 c = 0; c < fch; c++) {
            double x = fi[c];
            for (int s = 0; s < FX_STAGES; s++) {
                if (fx->stage[s].on) x = svf_run(fx->stage[s].c, fx->st + (size_t)s * ch + c, x);
            }
            fo[c] = (float)x;
        }
        if (mono) fo[1] = fo[0];
        for (int s = 0; s < FX_STAGES; s++) {
            if (stage_step(&fx->stage[s]))
                memset(fx->st + (size_t)s * ch, 0, ch * sizeof(SvfState));
        }

        /* Into the delay line: the source's one channel, or the mean. */
        if (fx->line) {
            float m;
            if (mono || ch == 1) {
                m = fo[0];
            } else {
                double sum = 0.0;
                for (ma_uint32 c = 0; c < ch; c++) sum += fo[c];
                m = (float)(sum / (double)ch);
            }
            fx->w = fx->w + 1 == fx->len ? 0 : fx->w + 1;
            fx->line[fx->w] = m;
            if (m != 0.0f) fx->quiet = 0;
            else if (fx->quiet < UINT64_MAX) fx->quiet++;
        }

        /* The pan, in place. */
        if (gliding) {
            if (p->run.left) pan_glide(p, &g);
            else { g = pan_rest(p); gliding = 0; }
        }
        if (ch == 2 && !p->bus) pan_frame(p->mono, &g, fo[0], fo[1], fo);

        /* The taps. */
        if (!taps_on) continue;
        for (int k = 0; k < FX_TAPS; k++) {
            TapRun* r = &fx->tap[k];
            if (!r->on) continue;
            double y = line_read(fx, r->v[0]);
            if (r->diffuse) y = r->moving ? diffuse_gliding(fx, r, k, y) : diffuse_resting(fx, r, k, y);
            if (r->f.on) y = svf_run(r->f.c, &r->fs, y);
            y *= r->v[1];
            if (ch == 2) {
                fo[0] += (float)(y * r->v[2]);
                fo[1] += (float)(y * r->v[3]);
            } else {
                for (ma_uint32 c = 0; c < ch; c++) fo[c] += (float)y;
            }
            if (stage_step(&r->f)) memset(&r->fs, 0, sizeof r->fs);
            if (r->moving) {
                for (int s = 0; s < FX_DIFF; s++) r->m[s] += r->dm[s];
                if (--r->mleft == 0) diffuse_rest(r);
            }
            if (r->gliding) {
                for (int j = 0; j < 4; j++) {
                    if (!r->left[j]) continue;
                    if (--r->left[j] == 0) {
                        r->v[j] = r->to[j];
                        r->gliding--;
                    } else r->v[j] += r->dv[j];
                }
                if (!r->left[1] && r->v[1] == 0.0) r->on = 0;
            }
        }
    }

    /* Flush what is near 0, then: is anything still on, and are the taps
     * still draining? They are while the last nonzero frame written is
     * within the longest delay (and the 2 frames the cubic reads past it),
     * or while a tap's filter still rings, or its diffusion: while any ring
     * of it holds anything, however long its stage is now. */
    int any = 0;
    for (int s = 0; s < FX_STAGES; s++) {
        if (!fx->stage[s].on) continue;
        any = 1;
        for (ma_uint32 c = 0; c < ch; c++) svf_flush(fx->st + (size_t)s * ch + c);
    }
    int ringing = 0, taps = 0;
    for (int k = 0; k < FX_TAPS; k++) {
        TapRun* r = &fx->tap[k];
        if (!r->on) continue;
        any = 1;
        taps = 1;
        if (r->f.on) {
            svf_flush(&r->fs);
            if (r->fs.ic1 != 0.0 || r->fs.ic2 != 0.0) ringing = 1;
        }
        if (r->diffuse && r->still <= fx->ring_mask[FX_DIFF - 1]) ringing = 1;
    }
    fx->any_on = any;
    int draining = taps && ((double)fx->quiet <= maxd + 3.0 || ringing);
    atomic_store_explicit(&fx->sounding, draining, memory_order_relaxed);
}
static const ma_node_vtable g_pan_vtable = { pan_process, NULL, 1, 1, 0 };

/* ---- sound handle ------------------------------------------------------ */

/* The bytes a loaded sound plays, shared by it and its twins and freed with
 * the last of them. The bytes follow. */
typedef struct {
    size_t     len;
    atomic_int refs;
} AudioBytes;

#define AUDIO_BYTES_HEAD 16   /* the bytes start here, aligned for any sample */
typedef char audio_bytes_head_fits[sizeof(AudioBytes) <= AUDIO_BYTES_HEAD ? 1 : -1];

typedef struct AudioSound {
    ma_sound        sound;
    ma_decoder      decoder;
    ma_audio_buffer buffer;      /* raw-PCM sources use this instead */
    StreamSource    stream;      /* queue sources use this instead */
    PanNode         pan;
    AudioBytes*     bytes;       /* a copy of the input, kept alive */
    int             have_sound;
    int             have_decoder;
    int             have_buffer;
    int             have_stream;
    int             have_pan;
    /* Play count (aether_audio_played_frames). The sound node's local time
     * advances by exactly the frames it produces and is reset to the target
     * by a seek, so "frames played" is that clock summed across the seeks
     * this file issues: `played_base` holds the frames produced before the
     * last seek, `played_mark` the time that seek set. A seek is deferred to
     * the mixer's next pass; while one is pending (the sound's seekTarget is
     * set) the clock still shows the pre-seek reading, which is ignored. */
    ma_uint64       played_base;
    ma_uint64       played_mark;
    /* The engine's list of live sources, under g_engine_lock: a close takes
     * every source still loaded out of the graph before it frees the engine,
     * and marks it detached; every call on it is refused from then on, and
     * unload frees what is left (#3690). */
    struct AudioSound* live_prev;
    struct AudioSound* live_next;
    int             detached;
    /* A twin waiting for its place (#4220, "twins" below). */
    atomic_int         waiting;
    struct AudioSound* origin;      /* the sound whose place it will take */
    struct AudioSound* wait_next;
    int                want_play;   /* played: it joins at the next pass */
} AudioSound;

typedef struct AudioGroup {
    ma_sound_group group;
    PanNode        bus;       /* its filter stages (#3816), after its volume */
    /* The engine's list of live groups, as a source's list (#3690). */
    struct AudioGroup* live_prev;
    struct AudioGroup* live_next;
    int            detached;
} AudioGroup;

static AudioSound* g_live_sounds = NULL;   /* under g_engine_lock */
static AudioGroup* g_live_groups = NULL;   /* under g_engine_lock */

static void live_sound_link_locked(AudioSound* s) {
    s->live_prev = NULL;
    s->live_next = g_live_sounds;
    if (g_live_sounds) g_live_sounds->live_prev = s;
    g_live_sounds = s;
}

static void live_sound_unlink_locked(AudioSound* s) {
    if (s->live_prev) s->live_prev->live_next = s->live_next;
    else g_live_sounds = s->live_next;
    if (s->live_next) s->live_next->live_prev = s->live_prev;
    s->live_prev = s->live_next = NULL;
}

static void live_group_link_locked(AudioGroup* g) {
    g->live_prev = NULL;
    g->live_next = g_live_groups;
    if (g_live_groups) g_live_groups->live_prev = g;
    g_live_groups = g;
}

static void live_group_unlink_locked(AudioGroup* g) {
    if (g->live_prev) g->live_prev->live_next = g->live_next;
    else g_live_groups = g->live_next;
    if (g->live_next) g->live_next->live_prev = g->live_prev;
    g->live_prev = g->live_next = NULL;
}

/* A close takes every live source and group out of the engine's graph before
 * ma_engine_uninit walks it: a node left attached would point the graph at
 * memory the program frees later (or that an unload under way frees now).
 * Sources first, then groups: a source's pan node may feed a group. What a
 * source still owns apart from the graph (decoder, buffer, stream ring,
 * bytes) stays for unload to free. The lock is held and no call holds a
 * reference. */
static void twins_drop_all(void);

static void engine_detach_all_locked(void) {
    twins_drop_all();
    while (g_live_sounds) {
        AudioSound* s = g_live_sounds;
        if (s->have_sound) { ma_sound_uninit(&s->sound); s->have_sound = 0; }
        if (s->have_pan)   { ma_node_uninit(&s->pan, NULL); s->have_pan = 0; }
        s->detached = 1;
        live_sound_unlink_locked(s);
    }
    while (g_live_groups) {
        AudioGroup* g = g_live_groups;
        ma_sound_group_uninit(&g->group);
        ma_node_uninit(&g->bus, NULL);
        g->detached = 1;
        live_group_unlink_locked(g);
    }
}

static ma_uint32 pcm_frame_bytes(int sample_rate, int channels, int format);

/* A pan node's filter and delay line, its node out of the graph: no block
 * reads them from here on. */
static void pan_fx_free(PanNode* p) {
    SourceFx* fx = atomic_load_explicit(&p->fx, memory_order_acquire);
    if (!fx) return;
    float* line = atomic_load_explicit(&fx->line_pub, memory_order_acquire);
    if (line) aether_caps_free(line, fx->line_bytes);
    float* ring = atomic_load_explicit(&fx->ring_pub, memory_order_acquire);
    if (ring) aether_caps_free(ring, fx->ring_bytes);
    aether_caps_free(fx, fx->bytes);
}

/* Release everything a handle holds, in dependency order: the sound and pan
 * node detach from the graph first, then the data sources they read, then
 * the bytes those decode, or the queue, when no twin still plays them. Used
 * by unload and by every failed-load path. */
static void sound_free(AudioSound* s) {
    if (s->have_sound)    ma_sound_uninit(&s->sound);
    if (s->have_pan)      ma_node_uninit(&s->pan, NULL);
    pan_fx_free(&s->pan);
    if (s->have_decoder)  ma_decoder_uninit(&s->decoder);
    if (s->have_buffer)   ma_audio_buffer_uninit(&s->buffer);
    if (s->have_stream) {
        StreamQueue* q = s->stream.q;
        ma_data_source_uninit(&s->stream);
        if (queue_leave(&s->stream)) {
            /* The filler first, so no fill writes the ring freed after it;
             * no read wakes it any more, its readers being gone. */
            struct AudioGen* gen = q->gen;
            if (gen) gen_unregister(gen);
            queue_free(q);
            if (gen) gen_free(gen);
        }
    }
    if (s->bytes && atomic_fetch_sub(&s->bytes->refs, 1) == 1)
        aether_caps_free(s->bytes, AUDIO_BYTES_HEAD + s->bytes->len);
    aether_caps_free(s, sizeof(AudioSound));
}

static AudioSound* sound_alloc(void) {
    AudioSound* s = (AudioSound*)aether_caps_malloc(sizeof(AudioSound));
    if (!s) { g_audio_err = "audio: out of memory"; return NULL; }
    memset(s, 0, sizeof(*s));
    return s;
}

/* Copy the caller's bytes into the handle: ma_decoder_init_memory and
 * ma_audio_buffer both read from the pointer for the sound's whole lifetime. */
static int sound_own_data(AudioSound* s, const char* data, int length) {
    AudioBytes* b = (AudioBytes*)aether_caps_malloc(AUDIO_BYTES_HEAD + (size_t)length);
    if (!b) { g_audio_err = "audio: out of memory"; return 0; }
    memcpy((char*)b + AUDIO_BYTES_HEAD, data, (size_t)length);
    b->len = (size_t)length;
    atomic_init(&b->refs, 1);
    s->bytes = b;
    return 1;
}

static const void* sound_data(const AudioSound* s) {
    return (const char*)s->bytes + AUDIO_BYTES_HEAD;
}

/* A pan node (or a group's bus) between `from` and the engine's output. */
static int pan_node_init(PanNode* p, ma_node* from, int mono, int bus) {
    p->mono = mono;
    p->bus = bus;
    ma_atomic_float_set(&p->pan, 0.0f);
    atomic_store_explicit(&p->fx, NULL, memory_order_relaxed);
    memset(&p->want, 0, sizeof p->want);
    memset(p->slot, 0, sizeof p->slot);
    memset(&p->run, 0, sizeof p->run);
    p->back = 0;
    p->front = 1;
    atomic_init(&p->mid, 2);

    ma_uint32 ch = ma_engine_get_channels(&g_engine);
    ma_node_config nc = ma_node_config_init();
    nc.vtable = &g_pan_vtable;
    nc.pInputChannels = &ch;
    nc.pOutputChannels = &ch;
    if (ma_node_init(ma_engine_get_node_graph(&g_engine), &nc, NULL, p) != MA_SUCCESS) return 0;
    if (ma_node_attach_output_bus(from, 0, p, 0) != MA_SUCCESS ||
        ma_node_attach_output_bus(p, 0, ma_engine_get_endpoint(&g_engine), 0) != MA_SUCCESS) {
        ma_node_uninit(p, NULL);
        return 0;
    }
    return 1;
}

/* Build the playable graph over a data source: sound -> pan node -> output.
 * Spatialization is off — the engine owns the model (#2205), pan/pitch are
 * set by number — so the volume the program sets is the volume it gets. */
static int sound_attach(AudioSound* s, ma_data_source* ds) {
    if (ma_sound_init_from_data_source(&g_engine, ds, MA_SOUND_FLAG_NO_SPATIALIZATION,
                                       NULL, &s->sound) != MA_SUCCESS) {
        g_audio_err = "audio: could not create sound";
        return 0;
    }
    s->have_sound = 1;

    ma_uint32 src_ch = 0;
    ma_data_source_get_data_format(ds, NULL, &src_ch, NULL, NULL, 0);
    if (!pan_node_init(&s->pan, (ma_node*)&s->sound, src_ch == 1, 0)) {
        g_audio_err = "audio: could not attach the sound to the graph";
        return 0;
    }
    s->have_pan = 1;
    if (!s->pan.voice) s->pan.voice = atomic_fetch_add(&g_voices, 1) + 1;
    return 1;
}

/* The data source over the handle's bytes: a decoder of its own, or a PCM
 * buffer with a cursor of its own. */
static int sound_decoder_init(AudioSound* s) {
    if (ma_decoder_init_memory(sound_data(s), s->bytes->len, NULL, &s->decoder) != MA_SUCCESS)
        return 0;
    s->have_decoder = 1;
    return 1;
}

static int sound_buffer_init(AudioSound* s, ma_format fmt, ma_uint32 channels, ma_uint32 rate) {
    ma_audio_buffer_config cfg = ma_audio_buffer_config_init(
        fmt, channels, s->bytes->len / ma_get_bytes_per_frame(fmt, channels), sound_data(s), NULL);
    cfg.sampleRate = rate;
    if (ma_audio_buffer_init(&cfg, &s->buffer) != MA_SUCCESS) return 0;
    s->have_buffer = 1;
    return 1;
}

/* Decode `length` bytes of `data` (wav / mp3 / flac — any format miniaudio
 * recognises) into a playable sound. Returns the handle or NULL, setting
 * g_audio_err on failure. The encoded bytes are copied and owned by the
 * handle so the caller's buffer need not outlive it. */
static void* audio_load_wav_impl(const char* data, int length) {
    if (!data || length <= 0) { g_audio_err = "audio: empty input"; return NULL; }

    AudioSound* s = sound_alloc();
    if (!s) return NULL;
    if (!sound_own_data(s, data, length)) { sound_free(s); return NULL; }

    /* The decoder reads the encoded bytes incrementally as the mixer pulls,
     * so a long track is never decoded whole: this IS the streaming path for
     * music and long ambiences (#2205). */
    if (!sound_decoder_init(s)) {
        sound_free(s);
        g_audio_err = "audio: unsupported or malformed audio data"; return NULL;
    }

    if (!sound_attach(s, &s->decoder)) { sound_free(s); return NULL; }

    g_audio_err = "";
    return s;
}

/* Play PCM samples the CALLER already decoded (asks/pcm-please.md).
 *
 * Every other entry point takes an ENCODED container that miniaudio demuxes
 * itself (load_wav is really ma_decoder_init_memory, so it accepts mp3/flac
 * too). That leaves no way in for samples a *different* decoder produced —
 * which is exactly the case when contrib/avcodec has already demuxed an MP4
 * and holds the audio packets. Without this, an app has to pre-extract a
 * sidecar WAV: ~20 MB for a 21 MB clip, a manual step before playback, and no
 * option at all for a live source with no file to extract from.
 *
 * `format` is a MA_FORMAT_* value; the wrapper exposes the useful ones as
 * constants so callers do not hardcode miniaudio's numbering.
 *
 * Uses ma_audio_buffer rather than ma_decoder, fed to the SAME
 * ma_sound_init_from_data_source the encoded path uses — so play/pause/
 * position_ms/duration_ms/seek_ms/volume all work unchanged. They read
 * s->sound, never the decoder, which is why this drops in cleanly.
 * position_ms in particular keeps working as the A/V-sync master clock. */
static void* audio_load_pcm_impl(const char* data, int length,
                            int sample_rate, int channels, int format) {
    if (!data || length <= 0) { g_audio_err = "audio: empty input"; return NULL; }

    ma_uint32 frame_bytes = pcm_frame_bytes(sample_rate, channels, format);
    if (frame_bytes == 0) return NULL;
    ma_format fmt = (ma_format)format;

    /* A partial trailing frame means the caller mis-computed its buffer;
     * refuse rather than play noise off the end of the last frame. */
    if (((size_t)length % frame_bytes) != 0) {
        g_audio_err = "audio: length is not a whole number of frames";
        return NULL;
    }

    AudioSound* s = sound_alloc();
    if (!s) return NULL;
    if (!sound_own_data(s, data, length)) { sound_free(s); return NULL; }

    if (!sound_buffer_init(s, fmt, (ma_uint32)channels, (ma_uint32)sample_rate)) {
        sound_free(s);
        g_audio_err = "audio: could not create PCM buffer"; return NULL;
    }

    if (!sound_attach(s, &s->buffer)) { sound_free(s); return NULL; }

    g_audio_err = "";
    return s;
}

/* Validate a caller-supplied PCM geometry; shared by load_pcm and stream_open.
 * Returns bytes per frame, or 0 with g_audio_err set. */
static ma_uint32 pcm_frame_bytes(int sample_rate, int channels, int format) {
    if (sample_rate <= 0) { g_audio_err = "audio: sample_rate must be > 0"; return 0; }
    if (channels <= 0)    { g_audio_err = "audio: channels must be > 0"; return 0; }
    if (channels > MA_MAX_CHANNELS) { g_audio_err = "audio: more channels than miniaudio supports (254)"; return 0; }
    ma_format fmt = (ma_format)format;
    if (fmt != ma_format_u8  && fmt != ma_format_s16 && fmt != ma_format_s24 &&
        fmt != ma_format_s32 && fmt != ma_format_f32) {
        g_audio_err = "audio: unsupported PCM format"; return 0;
    }
    return ma_get_bytes_per_frame(fmt, (ma_uint32)channels);
}

/* ---- queue source ------------------------------------------------------ */

/* `s` reads the queue `q`: from its start, or, a twin (`waits`), from the
 * place it is given later. */
static int stream_source_init(AudioSound* s, StreamQueue* q, int waits) {
    StreamSource* st = &s->stream;
    atomic_init(&st->waits, waits);
    ma_atomic_uint64_set(&st->frames_read, 0);
    ma_atomic_uint64_set(&st->underruns, 0);
    ma_data_source_config dc = ma_data_source_config_init();
    dc.vtable = &g_stream_vtable;
    if (ma_data_source_init(&dc, st) != MA_SUCCESS) return 0;
    queue_join(q, st);
    s->have_stream = 1;
    return 1;
}

static void* audio_stream_open_impl(int sample_rate, int channels, int format,
                               int capacity_frames) {
    if (!pcm_frame_bytes(sample_rate, channels, format)) return NULL;
    if (capacity_frames <= 0) { g_audio_err = "audio: capacity must be > 0"; return NULL; }
    /* A ring is at most just under 2 GiB: past that the product of frames
     * and bytes does not fit 32 bits, a size_t where it is that wide. */
    if ((ma_uint64)capacity_frames * pcm_frame_bytes(sample_rate, channels, format)
            > (ma_uint64)(0x7FFFFFFF - (MA_SIMD_ALIGNMENT - 1))) {
        g_audio_err = "audio: stream capacity over the ring's 2 GiB limit"; return NULL;
    }

    AudioSound* s = sound_alloc();
    if (!s) return NULL;

    StreamQueue* q = queue_new(sample_rate, channels, format, (ma_uint32)capacity_frames);
    if (!q) {
        sound_free(s);
        g_audio_err = "audio: could not allocate the stream ring"; return NULL;
    }
    StreamSource* st = &s->stream;
    if (!stream_source_init(s, q, 0)) {
        queue_free(q);
        sound_free(s);
        g_audio_err = "audio: could not create stream"; return NULL;
    }

    if (!sound_attach(s, st)) { sound_free(s); return NULL; }

    g_audio_err = "";
    return s;
}

int aether_audio_stream_push(void* sound, const char* data, int length) {
    if (!sound) { g_audio_err = "audio: null source"; return -1; }
    AudioSound* s = (AudioSound*)sound;
    if (!s->have_stream) { g_audio_err = "audio: not a stream source"; return -1; }
    StreamQueue* q = s->stream.q;
    if (q->gen) { g_audio_err = "audio: a generator's frames come from its fill"; return -1; }
    if (!data || length < 0) { g_audio_err = "audio: empty input"; return -1; }
    if ((ma_uint32)length % q->bpf != 0) {
        g_audio_err = "audio: length is not a whole number of frames"; return -1;
    }
    ma_uint32 total = (ma_uint32)length / q->bpf;
    pthread_mutex_lock(&q->lock);
    ma_uint64 w = ma_atomic_uint64_get(&q->written), least = w, most = w;
    queue_places(q, &least, &most);
    ma_uint32 room = q->capacity - (ma_uint32)(w - least);
    if (total > room) total = room;
    StreamRing* ring = atomic_load(&q->ring);
    ma_uint32 done = 0;
    while (done < total) {
        ma_uint32 pos = (ma_uint32)((w + done) % ring->capacity);
        ma_uint32 run = ring->capacity - pos;
        if (run > total - done) run = total - done;
        memcpy(ring->data + (size_t)pos * q->bpf, data + (size_t)done * q->bpf, (size_t)run * q->bpf);
        done += run;
    }
    ma_atomic_uint64_set(&q->written, w + done);
    pthread_mutex_unlock(&q->lock);
    g_audio_err = "";
    return (int)done;
}

static AudioSound* twin_origin(AudioSound* s);   /* "twins", below */

/* A waiting twin stands where the sound it will join does: that sound, kept
 * from going by the twins' lock until twin_view_end; else `s`. */
static AudioSound* twin_view(AudioSound* s) {
    if (!atomic_load(&s->waiting)) return s;
    pthread_mutex_lock(&g_twin_lock);
    AudioSound* o = twin_origin(s);
    if (o) return o;
    pthread_mutex_unlock(&g_twin_lock);
    return s;
}

static void twin_view_end(const AudioSound* s, const AudioSound* view) {
    if (view != s) pthread_mutex_unlock(&g_twin_lock);
}

int aether_audio_stream_queued(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (!s->have_stream) return 0;
    AudioSound* v = twin_view(s);
    int n = (int)queue_ahead_of(s->stream.q, ma_atomic_uint64_get(&v->stream.frames_read));
    twin_view_end(s, v);
    return n;
}

int aether_audio_stream_capacity(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (!s->have_stream) return 0;
    return (int)s->stream.q->capacity;
}

int64_t aether_audio_stream_underruns(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (!s->have_stream) return 0;
    return (int64_t)ma_atomic_uint64_get(&s->stream.underruns);
}

/* The stream's frame leaving the speakers at `ns`: the one the device's last
 * pass began with, on by the time since, less what the device holds ahead of
 * it. As steady as the clock, where `queued` moves a whole pass at a time. */
int64_t aether_audio_stream_heard_at(void* sound, int64_t ns) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (!s->have_stream || !engine_enter()) return 0;
    AudioSound* v = twin_view(s);
    StreamSource* st = &v->stream;
    int64_t at = (int64_t)ma_atomic_uint64_get(&st->pass_ns);
    int64_t out = 0;
    if (at > 0) {
        double held = 0.0;
        ma_device* dev = ma_engine_get_device(&g_engine);
        if (dev && !g_is_null && dev->playback.internalSampleRate > 0 && dev->playback.internalPeriods > 1) {
            held = (double)dev->playback.internalPeriodSizeInFrames * (dev->playback.internalPeriods - 1)
                   / dev->playback.internalSampleRate;
        }
        double since = (double)(ns - at) / 1e9 - held;
        out = (int64_t)ma_atomic_uint64_get(&st->pass_base) + (int64_t)floor(since * st->q->rate + 0.5);
        int64_t most = (int64_t)ma_atomic_uint64_get(&st->frames_read);
        if (out > most) out = most;     /* nothing past what was there to play */
    }
    twin_view_end(s, v);
    engine_leave();
    return out;
}

/* ---- capture -------------------------------------------------------------
 *
 * An input device of its own, beside the engine: its callback puts what it is
 * given on a lock-free ring as f32 and the program takes it off, so a slow
 * program loses sound (and is told: overruns) but never holds the device up. */
typedef struct {
    ma_context       ctx;
    ma_device        dev;
    ma_pcm_rb        rb;
    ma_uint32        channels;
    ma_uint32        rate;
    ma_atomic_uint64 taken;       /* frames the device has given, dropped ones too */
    ma_atomic_uint64 taken_ns;    /* when it last gave some */
    ma_atomic_uint64 overruns;
} AudioCapture;

static void capture_data(ma_device* dev, void* out, const void* in, ma_uint32 n) {
    (void)out;
    AudioCapture* c = (AudioCapture*)dev->pUserData;
    ma_uint32 done = 0;
    while (done < n) {
        ma_uint32 want = n - done;
        void* dst = NULL;
        if (ma_pcm_rb_acquire_write(&c->rb, &want, &dst) != MA_SUCCESS || want == 0) break;
        memcpy(dst, (const float*)in + (size_t)done * c->channels, (size_t)want * c->channels * sizeof(float));
        ma_pcm_rb_commit_write(&c->rb, want);
        done += want;
    }
    ma_atomic_uint64_fetch_add(&c->overruns, n - done);
    ma_atomic_uint64_fetch_add(&c->taken, n);
    ma_atomic_uint64_set(&c->taken_ns, (ma_uint64)os_now_monotonic_ns_raw());
}

/* Each input as "id\tname\n", the system's own choice first. An id is the
 * name, with "#2" and so on after the first of several alike: it is the same
 * the next time the program runs, which the system's own ids need not be.
 * The text is this file's, and good until the next call. */
static int capture_ids(ma_context* ctx, ma_device_info** infos, ma_uint32* count) {
    ma_device_info* play = NULL;
    ma_uint32 plays = 0;
    return ma_context_get_devices(ctx, &play, &plays, infos, count) == MA_SUCCESS;
}

static void capture_id(const ma_device_info* infos, ma_uint32 i, char* out, size_t cap) {
    int same = 1;
    for (ma_uint32 k = 0; k < i; k++) if (strcmp(infos[k].name, infos[i].name) == 0) same++;
    if (same > 1) snprintf(out, cap, "%s#%d", infos[i].name, same);
    else snprintf(out, cap, "%s", infos[i].name);
    for (char* p = out; *p; p++) if (*p == '\t' || *p == '\n') *p = ' ';
}

static char* g_capture_list;

char* aether_audio_capture_devices(void) {
    ma_context ctx;
    free(g_capture_list);
    g_capture_list = NULL;
    if (ma_context_init(NULL, 0, NULL, &ctx) != MA_SUCCESS) return NULL;
    ma_device_info* infos = NULL;
    ma_uint32 n = 0;
    char* out = NULL;
    if (ctx.backend != ma_backend_null && capture_ids(&ctx, &infos, &n)) {
        size_t cap = (size_t)n * (2 * (MA_MAX_DEVICE_NAME_LENGTH + 16)) + 1;
        out = (char*)malloc(cap);
        if (out) {
            size_t at = 0;
            out[0] = 0;
            for (int first = 1; first >= 0; first--) {
                for (ma_uint32 i = 0; i < n; i++) {
                    char id[MA_MAX_DEVICE_NAME_LENGTH + 16];
                    if ((infos[i].isDefault ? 1 : 0) != first) continue;
                    capture_id(infos, i, id, sizeof id);
                    at += (size_t)snprintf(out + at, cap - at, "%s\t%s\n", id, id);
                }
            }
        }
    }
    ma_context_uninit(&ctx);
    g_capture_list = out;
    return out;
}

void* aether_audio_capture_open(const char* id, int sample_rate, int capacity_frames) {
    g_audio_err = "";
    if (sample_rate < 8000 || sample_rate > 384000 || capacity_frames < 1) {
        g_audio_err = "audio: a capture needs a rate and room for some frames";
        return NULL;
    }
    AudioCapture* c = (AudioCapture*)calloc(1, sizeof(AudioCapture));
    if (!c) { g_audio_err = "audio: out of memory"; return NULL; }
    if (ma_context_init(NULL, 0, NULL, &c->ctx) != MA_SUCCESS) {
        free(c);
        g_audio_err = "audio: no input is available";
        return NULL;
    }
    ma_device_info* infos = NULL;
    ma_uint32 n = 0;
    ma_device_id chosen;
    int found = c->ctx.backend != ma_backend_null && capture_ids(&c->ctx, &infos, &n) && n > 0;
    ma_device_id* want = NULL;
    if (found && id && id[0]) {
        found = 0;
        for (ma_uint32 i = 0; i < n && !found; i++) {
            char name[MA_MAX_DEVICE_NAME_LENGTH + 16];
            capture_id(infos, i, name, sizeof name);
            if (strcmp(name, id) == 0) { chosen = infos[i].id; want = &chosen; found = 1; }
        }
    }
    if (!found) {
        ma_context_uninit(&c->ctx);
        free(c);
        g_audio_err = "audio: that input is not there";
        return NULL;
    }
    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.pDeviceID = want;
    cfg.capture.format = ma_format_f32;
    cfg.capture.channels = 0;               /* as many as it has */
    cfg.sampleRate = (ma_uint32)sample_rate;
    cfg.periodSizeInMilliseconds = (ma_uint32)aether_audio_period();
    cfg.dataCallback = capture_data;
    cfg.pUserData = c;
    if (ma_device_init(&c->ctx, &cfg, &c->dev) != MA_SUCCESS) {
        ma_context_uninit(&c->ctx);
        free(c);
        g_audio_err = "audio: that input could not be opened";
        return NULL;
    }
    c->channels = c->dev.capture.channels;
    c->rate = (ma_uint32)sample_rate;
    if (ma_pcm_rb_init(ma_format_f32, c->channels, (ma_uint32)capacity_frames, NULL, NULL, &c->rb) != MA_SUCCESS) {
        ma_device_uninit(&c->dev);
        ma_context_uninit(&c->ctx);
        free(c);
        g_audio_err = "audio: out of memory";
        return NULL;
    }
    if (ma_device_start(&c->dev) != MA_SUCCESS) {
        aether_audio_capture_close(c);
        g_audio_err = "audio: that input would not start";
        return NULL;
    }
    return c;
}

void aether_audio_capture_close(void* cap) {
    AudioCapture* c = (AudioCapture*)cap;
    if (!c) return;
    ma_device_uninit(&c->dev);              /* returns with its thread ended */
    ma_pcm_rb_uninit(&c->rb);
    ma_context_uninit(&c->ctx);
    free(c);
}

int aether_audio_capture_channels(void* cap) { return cap ? (int)((AudioCapture*)cap)->channels : 0; }
int aether_audio_capture_available(void* cap) { return cap ? (int)ma_pcm_rb_available_read(&((AudioCapture*)cap)->rb) : 0; }
int64_t aether_audio_capture_overruns(void* cap) { return cap ? (int64_t)ma_atomic_uint64_get(&((AudioCapture*)cap)->overruns) : 0; }

/* Up to `frames` frames into `out`, interleaved, as doubles: an Aether float[]. */
int aether_audio_capture_read(void* cap, void* out, int frames) {
    AudioCapture* c = (AudioCapture*)cap;
    double* dst = (double*)out;
    int done = 0;
    if (!c || !dst) return 0;
    while (done < frames) {
        ma_uint32 want = (ma_uint32)(frames - done);
        void* src = NULL;
        if (ma_pcm_rb_acquire_read(&c->rb, &want, &src) != MA_SUCCESS || want == 0) break;
        for (ma_uint32 i = 0; i < want * c->channels; i++) dst[(size_t)done * c->channels + i] = ((const float*)src)[i];
        ma_pcm_rb_commit_read(&c->rb, want);
        done += (int)want;
    }
    return done;
}

/* How many frames had been heard by the microphone at `ns`, counted from the
 * opening: what the device last gave, and the time since. */
int64_t aether_audio_capture_taken_at(void* cap, int64_t ns) {
    AudioCapture* c = (AudioCapture*)cap;
    if (!c) return 0;
    int64_t at = (int64_t)ma_atomic_uint64_get(&c->taken_ns);
    if (at == 0) return 0;
    return (int64_t)ma_atomic_uint64_get(&c->taken) + (int64_t)floor((double)(ns - at) / 1e9 * c->rate + 0.5);
}

/* ---- generator source (#4074) -------------------------------------------
 *
 * A source whose frames the program makes as they are needed: an engine
 * note from a waveguide at the car's revs, wind, anything synthesised. The
 * program gives a `fill(state, out, frames)` closure that writes `frames`
 * interleaved f32 frames into `out`.
 *
 * It is a stream source (above) with a filler, and keeps the realtime
 * contract of docs/cross-references/audio.md §6: no Aether frame runs on
 * the mixer's thread. `fill` runs on a worker the runtime owns, and its
 * frames cross on the stream's ring, written in place (`fill` writes the
 * ring's free space, nothing is copied). The mixer's read
 * wakes the worker, without waiting, when the ring falls below half (sooner
 * in a short one, gen_ring): a
 * flag the read sets once, then one post of a semaphore, which takes no
 * lock (sem_post, dispatch_semaphore_signal, ReleaseSemaphore). An empty
 * ring plays silence and counts underruns, as a stream's does, so the
 * margin a game needs follows the worker's wake-up, not its frame time.
 *
 * On a headless engine there is no worker: render() calls each generator's
 * `fill` on its own thread between the blocks it mixes, so a test holds a
 * generator to numbers as it holds every other source.
 *
 * `fill` may call std.audio (a volume, a position); it must not unload its
 * own generator, or render, which wait for it. Its parameters (revs, load)
 * reach it through the program's own atomics or ring. */

/* The compiler's closure value (_AeClosure, aether_audio.h), passed by
 * value: a call passes `env` ahead of the declared parameters. */
typedef AetherAudioFill AudioFill;

typedef struct AudioGen {
    AudioFill     fill;
    void*         state;
    StreamQueue*  q;
    ma_uint32     low;        /* below this many queued frames the mixer asks */
    int           by_worker;  /* fed by the worker (a device) or render (headless) */
    atomic_int    asked;      /* the mixer asked and the worker has not taken it */
    int           busy;       /* in a fill: under g_gen_lock */
    int           dead;       /* its engine closed: never filled again */
    struct AudioGen* next;    /* the live generators: under g_gen_lock */
} AudioGen;

/* The ring, when no length is asked for: a tenth of a second, and never
 * under 4096 frames, so a render chunk (half of it) stays well over the 512
 * frames a sound reads ahead. */
#define GEN_MIN_FRAMES 4096u

/* The frames a sound pulls from its source at a time (miniaudio's
 * processingCacheCap, for a node graph with no processing size of its own). */
#define SOUND_BLOCK_FRAMES 512u

static aether_once_t   g_gen_once = AETHER_ONCE_INIT;
static pthread_mutex_t g_gen_lock;
static pthread_cond_t  g_gen_idle;    /* broadcast when a fill ends */
static AudioGen*       g_gens = NULL;

/* render() holds this for its whole length: it lets go of the engine's lock
 * between chunks to fill, and the block it writes is one for every thread. */
static pthread_mutex_t g_render_lock;

static void gen_lock(void) {
    if (aether_once_begin(&g_gen_once)) {
        pthread_mutex_init(&g_gen_lock, NULL);
        pthread_cond_init(&g_gen_idle, NULL);
        pthread_mutex_init(&g_render_lock, NULL);
        aether_once_done(&g_gen_once);
    }
    pthread_mutex_lock(&g_gen_lock);
}

static void gen_unlock(void) {
    pthread_mutex_unlock(&g_gen_lock);
}

static void gen_render_begin(void) {
    gen_lock();      /* makes the locks once */
    gen_unlock();
    pthread_mutex_lock(&g_render_lock);
}

static void gen_render_end(void) {
    pthread_mutex_unlock(&g_render_lock);
}

/* How far apart a generator's readers may drift: a sound and its twin
 * (#4220) at pitches of their own, as one source heard from two places is
 * under each place's Doppler shift, part by the difference of the two paths
 * over the speed of sound. Ten seconds is 3.4 km. Past it, or behind a
 * reader that is paused, the reader ahead has silence, as a stream's has
 * when the program cannot push. */
#define GEN_APART_SECONDS 10u

/* A ring of at least `need` frames with what is in the ring now, for the
 * writer, the queue's lock held; the ring as it was when it is over the
 * limit or there is no memory. */
static StreamRing* queue_grow(StreamQueue* q, ma_uint64 need, ma_uint64 least) {
    StreamRing* old = atomic_load(&q->ring);
    ma_uint64 most = (ma_uint64)q->rate * GEN_APART_SECONDS + q->capacity;
    if (most > 0x7FFFFFFFu / q->bpf) most = 0x7FFFFFFFu / q->bpf;
    if (old->capacity >= most) return old;
    ma_uint64 cap = old->capacity;
    while (cap < need && cap < most) cap *= 2;
    if (cap > most) cap = most;
    StreamRing* r = ring_new((ma_uint32)cap, q->bpf);
    if (!r) return old;
    ma_uint64 w = ma_atomic_uint64_get(&q->written);
    for (ma_uint64 at = least; at < w; ) {
        ma_uint32 from = (ma_uint32)(at % old->capacity), to = (ma_uint32)(at % r->capacity);
        ma_uint64 run = w - at;
        if (run > old->capacity - from) run = old->capacity - from;
        if (run > r->capacity - to) run = r->capacity - to;
        memcpy(r->data + (size_t)to * q->bpf, old->data + (size_t)from * q->bpf, (size_t)run * q->bpf);
        at += run;
    }
    r->older = old;
    atomic_store(&q->ring, r);
    return r;
}

/* Writes what the ring has room for through `fill`: at most two runs, to
 * the ring's end and then from its start. The frames made go a ring's
 * length past the reader furthest ahead, so a twin behind it does not bring
 * the program's parameters later. The caller has marked `g` busy. */
static void gen_fill(AudioGen* g) {
    StreamQueue* q = g->q;
    for (int part = 0; part < 2; part++) {
        pthread_mutex_lock(&q->lock);
        ma_uint64 w = ma_atomic_uint64_get(&q->written), least = w, most = w;
        if (!queue_places(q, &least, &most)) { pthread_mutex_unlock(&q->lock); return; }
        ma_uint64 to = most + q->capacity;
        StreamRing* ring = atomic_load(&q->ring);
        if (to - least > ring->capacity) ring = queue_grow(q, to - least, least);
        if (to > least + ring->capacity) to = least + ring->capacity;
        pthread_mutex_unlock(&q->lock);
        if (to <= w) return;
        ma_uint32 pos = (ma_uint32)(w % ring->capacity);
        ma_uint32 want = ring->capacity - pos;
        if (want > to - w) want = (ma_uint32)(to - w);
        ((void (*)(void*, void*, void*, int))g->fill.fn)(g->fill.env, g->state,
                                                         ring->data + (size_t)pos * q->bpf, (int)want);
        ma_atomic_uint64_set(&q->written, w + want);
    }
}

/* One pass over the live generators: the worker's (`worker`), those the
 * mixer asked for; render's, every headless one. Each is filled outside the
 * lock, one filler at a time; an unload waits for it. */
static void gen_fill_pass(int worker) {
    gen_lock();
    for (AudioGen* g = g_gens; g; g = g->next) {
        if (g->by_worker != worker || g->dead) continue;
        if (worker && !atomic_exchange_explicit(&g->asked, 0, memory_order_acq_rel)) continue;
        while (g->busy) pthread_cond_wait(&g_gen_idle, &g_gen_lock);
        g->busy = 1;
        gen_unlock();
        gen_fill(g);
        gen_lock();
        g->busy = 0;
        pthread_cond_broadcast(&g_gen_idle);
        /* g is still listed: an unload waits for busy to clear first. */
    }
    gen_unlock();
}

static SincResampler* sound_sinc(const AudioSound* s) {
    const ma_resampler* r = &s->sound.engineNode.resampler;
    return r->pBackendVTable == &g_sinc_vtable ? (SincResampler*)r->pBackend : NULL;
}

static float sound_pitch(const AudioSound* s) {
    SincResampler* r = sound_sinc(s);
    float wanted = r ? atomic_load(&r->target) : 0.0f;
    return wanted > 0.0f ? wanted : ma_sound_get_pitch(&s->sound);
}

/* The most render mixes between two fills of the headless generators, 0 when
 * there are none: half the shortest ring, and no more than its fastest reader
 * makes of the whole blocks the ring holds. A sound pulls SOUND_BLOCK_FRAMES
 * at a time, `pitch` times its rate over the engine's for a frame of the mix:
 * half a ring of 1500 at pitch 1.5 is three blocks, and it holds two. */
static ma_uint32 gen_render_chunk(void) {
    ma_uint32 chunk = 0;
    double engine_rate = (double)ma_engine_get_sample_rate(&g_engine);
    gen_lock();
    for (AudioGen* g = g_gens; g; g = g->next) {
        if (g->by_worker || g->dead) continue;
        ma_uint32 half = g->q->capacity / 2;
        if (chunk == 0 || half < chunk) chunk = half;
        double fastest = 0.0;
        pthread_mutex_lock(&g->q->lock);
        for (StreamSource* r = g->q->readers; r; r = r->next) {
            const AudioSound* s = (const AudioSound*)((const char*)r - offsetof(AudioSound, stream));
            if (!s->have_sound) continue;
            double pitch = sound_pitch(s);
            /* While falling the next pull can still run at the old rate. */
            SincResampler* rate = sound_sinc(s);
            if (rate) pitch = fmax(pitch, atomic_load(&rate->current));
            if (pitch > fastest) fastest = pitch;
        }
        pthread_mutex_unlock(&g->q->lock);
        double held = (double)(g->q->capacity / SOUND_BLOCK_FRAMES * SOUND_BLOCK_FRAMES) - 2.0;
        double pull = engine_rate > 0.0 ? fastest * (double)g->q->rate / engine_rate : 0.0;
        if (pull > 0.0 && held / pull < (double)chunk)
            chunk = held > pull ? (ma_uint32)(held / pull) : 1;
    }
    gen_unlock();
    return chunk;
}

#if AETHER_HAS_THREADS

/* A wake the mixer gives without waiting or locking. */
#if defined(_WIN32)
#include <windows.h>
typedef HANDLE AudioWake;
static int  wake_init(AudioWake* w) { *w = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL); return *w != NULL; }
static void wake_post(AudioWake* w) { ReleaseSemaphore(*w, 1, NULL); }
static void wake_wait(AudioWake* w) { WaitForSingleObject(*w, INFINITE); }
#elif defined(__APPLE__)
#include <dispatch/dispatch.h>
typedef dispatch_semaphore_t AudioWake;
static int  wake_init(AudioWake* w) { *w = dispatch_semaphore_create(0); return *w != NULL; }
static void wake_post(AudioWake* w) { dispatch_semaphore_signal(*w); }
static void wake_wait(AudioWake* w) { dispatch_semaphore_wait(*w, DISPATCH_TIME_FOREVER); }
#else
#include <errno.h>
#include <semaphore.h>
typedef sem_t AudioWake;
static int  wake_init(AudioWake* w) { return sem_init(w, 0, 0) == 0; }
static void wake_post(AudioWake* w) { sem_post(w); }
static void wake_wait(AudioWake* w) { while (sem_wait(w) != 0 && errno == EINTR) {} }
#endif

/* The worker, under g_gen_lock. The wake is made once and kept for the
 * process: a device's last reads can post it after the worker has stopped,
 * and a later worker takes those as an empty pass. */
static AudioWake g_gen_wake;
static int       g_gen_wake_ready = 0;
static pthread_t g_gen_thread;
static int       g_gen_running = 0;
static int       g_gen_stop = 0;

static void* gen_worker_main(void* arg) {
    (void)arg;
    for (;;) {
        wake_wait(&g_gen_wake);
        gen_lock();
        int stop = g_gen_stop;
        gen_unlock();
        if (stop) return NULL;
        gen_fill_pass(1);
    }
}

/* Starts the worker if it is not running; under g_gen_lock. */
static int gen_worker_start_locked(void) {
    if (g_gen_running) return 1;
    if (!g_gen_wake_ready) {
        if (!wake_init(&g_gen_wake)) return 0;
        g_gen_wake_ready = 1;
    }
    g_gen_stop = 0;
    if (pthread_create(&g_gen_thread, NULL, gen_worker_main, NULL) != 0) return 0;
    g_gen_running = 1;
    return 1;
}

/* Stops the worker, once its pass is over. Called by a close without the
 * engine's lock: a fill may be in a std.audio call, which a closing engine
 * refuses at once. */
static void gen_worker_stop(void) {
    gen_lock();
    if (!g_gen_running) { gen_unlock(); return; }
    g_gen_stop = 1;
    gen_unlock();
    wake_post(&g_gen_wake);
    pthread_join(g_gen_thread, NULL);
    gen_lock();
    g_gen_running = 0;
    g_gen_stop = 0;
    gen_unlock();
}

static void gen_after_read(struct AudioGen* g, ma_uint32 left) {
    if (g->by_worker && left < g->low &&
        !atomic_exchange_explicit(&g->asked, 1, memory_order_acq_rel))
        wake_post(&g_gen_wake);
}

#else   /* no threads: generators are headless only */

static void gen_worker_stop(void) { }
static void gen_after_read(struct AudioGen* g, ma_uint32 left) { (void)g; (void)left; }

#endif

/* An engine's close: the worker stops, and no generator made under it is
 * filled again, even one the program has not unloaded yet (its state may
 * be gone). Called without the engine's lock (gen_worker_stop). */
static void gen_engine_closing(void) {
    gen_worker_stop();
    gen_lock();
    for (AudioGen* g = g_gens; g; g = g->next) {
        while (g->busy) pthread_cond_wait(&g_gen_idle, &g_gen_lock);
        g->dead = 1;
    }
    gen_unlock();
}

/* Takes `g` off the live list once no fill is in it: none starts after. */
static void gen_unregister(AudioGen* g) {
    gen_lock();
    while (g->busy) pthread_cond_wait(&g_gen_idle, &g_gen_lock);
    AudioGen** p = &g_gens;
    while (*p && *p != g) p = &(*p)->next;
    if (*p) *p = g->next;
    gen_unlock();
}

/* Gives back the closure's reference and the generator's memory. */
static void gen_free(AudioGen* g) {
    if (g->fill.env) aether_closure_env_free(g->fill.env);
    aether_caps_free(g, sizeof(AudioGen));
}

/* The most frames of a source at `sample_rate` one pass of the mix pulls: a
 * period of the device, in whole blocks. A headless engine has no period,
 * and mixes in parts of half a ring. The engine's lock held. */
static ma_uint32 gen_pass_frames(int sample_rate) {
    ma_uint64 pull = 1;
    ma_device* dev = g_headless ? NULL : ma_engine_get_device(&g_engine);
    if (dev && dev->playback.internalSampleRate)
        pull = ((ma_uint64)dev->playback.internalPeriodSizeInFrames * (ma_uint32)sample_rate +
                dev->playback.internalSampleRate - 1) / dev->playback.internalSampleRate;
    ma_uint64 blocks = pull / SOUND_BLOCK_FRAMES + (pull % SOUND_BLOCK_FRAMES != 0);
    if (blocks == 0) blocks = 1;
    if (blocks > 0x7FFFFFFFu / 2 / SOUND_BLOCK_FRAMES) blocks = 0x7FFFFFFFu / 2 / SOUND_BLOCK_FRAMES;
    return (ma_uint32)blocks * SOUND_BLOCK_FRAMES;
}

/* The ring's length for the `asked` one (0: the default), and in `*low` the
 * frames left at which the mixer asks for more. A pass that finds `low` left
 * asks for none, the next asks, and the one after must still find a pass's
 * frames: so `low` is two passes, or half the ring when that is more, and a
 * ring shorter than two passes is made that long. */
static ma_uint32 gen_ring(int sample_rate, int asked, ma_uint32 pass, ma_uint32* low) {
    ma_uint64 cap = (ma_uint64)sample_rate / 10;
    if (cap < GEN_MIN_FRAMES) cap = GEN_MIN_FRAMES;
    if (asked > 0) cap = (ma_uint32)asked;
    if (cap < 2 * (ma_uint64)pass) cap = 2 * (ma_uint64)pass;
    if (cap > 0x7FFFFFFFu) cap = 0x7FFFFFFFu;
    *low = (ma_uint32)(cap / 2);
    if (*low < 2 * pass) *low = 2 * pass;
    return (ma_uint32)cap;
}

static void* audio_generator_open_impl(int sample_rate, int channels, AudioFill fill,
                                       void* state, int ring_frames) {
    if (!fill.fn) { g_audio_err = "audio: a generator needs a fill"; return NULL; }
    if (ring_frames < 0) {
        g_audio_err = "audio: a generator's ring is a number of frames, or 0 for the default";
        return NULL;
    }
    if (!pcm_frame_bytes(sample_rate, channels, (int)ma_format_f32)) return NULL;
    engine_lock();
    int headless = g_headless;
    ma_uint32 pass = gen_pass_frames(sample_rate);
    engine_unlock();
#if !AETHER_HAS_THREADS
    if (!headless) {
        g_audio_err = "audio: a generator needs threads, or a headless engine";
        return NULL;
    }
#endif
    ma_uint32 low;
    ma_uint32 cap = gen_ring(sample_rate, ring_frames, pass, &low);

    AudioGen* g = (AudioGen*)aether_caps_malloc(sizeof(AudioGen));
    if (!g) { g_audio_err = "audio: out of memory"; return NULL; }
    memset(g, 0, sizeof(*g));
    AudioSound* s = (AudioSound*)audio_stream_open_impl(sample_rate, channels,
                                                       (int)ma_format_f32, (int)cap);
    if (!s) { aether_caps_free(g, sizeof(AudioGen)); return NULL; }
    g->fill = fill;
    g->state = state;
    g->q = s->stream.q;
    g->low = low;
    g->by_worker = !headless;
    atomic_init(&g->asked, 0);

    gen_lock();
#if AETHER_HAS_THREADS
    if (g->by_worker && !gen_worker_start_locked()) {
        gen_unlock();
        g->fill.env = NULL;          /* the caller gives it back */
        gen_free(g);
        sound_free(s);
        g_audio_err = "audio: could not start the generator's worker";
        return NULL;
    }
#endif
    /* Not playing yet, so no read can see `gen` before it is whole. */
    g->q->gen = g;
    g->next = g_gens;
    g_gens = g;
#if AETHER_HAS_THREADS
    /* Filled before it is played: the worker's first pass. */
    if (g->by_worker) {
        atomic_store_explicit(&g->asked, 1, memory_order_release);
        wake_post(&g_gen_wake);
    }
#endif
    gen_unlock();
    g_audio_err = "";
    return s;
}

/* Hand-written rather than AUDIO_MAKES: the closure's reference is the
 * generator's once it is made, and given back here on every refusal. */
void* aether_audio_generator_open(int sample_rate, int channels, AudioFill fill,
                                  void* state, int ring_frames) {
    if (!engine_enter()) {
        if (fill.env) aether_closure_env_free(fill.env);
        return NULL;
    }
    void* r = audio_generator_open_impl(sample_rate, channels, fill, state, ring_frames);
    if (r) {
        engine_lock();
        live_sound_link_locked((AudioSound*)r);
        engine_unlock();
    } else if (fill.env) {
        aether_closure_env_free(fill.env);
    }
    engine_leave();
    return r;
}

int aether_audio_is_generator(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    return s->have_stream && s->stream.q->gen != NULL;
}

/* ---- twins (#4220) ------------------------------------------------------
 *
 * A twin is a second sound over what a first one plays: the same decoded or
 * encoded bytes, or the same queue, from the same sample on, with a volume,
 * fade, pan, pitch, filter, taps and group of its own. A game hears one
 * source from two places with it (a cut between two cameras, two players on
 * one screen).
 *
 * Where the first is, is more than its data source's cursor. The sound's
 * node has read up to a block ahead of what it has played, and its resampler
 * holds the last frames and the fraction of a frame it stands at. A twin
 * takes all of it (twin_take), so what it plays next is, to the bit, what
 * the first plays next.
 *
 * It takes it at the start of the first pass of the mix it plays in, on the
 * mixer's thread, when no node is in the middle of a block. Taken on the
 * program's thread, the first would have moved on by a pass or more before
 * the twin played, and two copies some milliseconds apart comb-filter. Until
 * then the twin waits: it is on g_twins, and stands where the first does for
 * whoever asks (twin_view).
 *
 * Two locks. g_twin_lock is the program's: it keeps the first from going
 * while a call works on its twin. g_twin_hold guards the list and is what
 * the mixer takes, only by trying: when the program has it, the twins join
 * a pass later, as exactly. The program holds it for a few writes, or, in an
 * unload of the first, while its twins take their places. render() is on the
 * program's thread and waits for it, so what it mixes does not depend on
 * other threads' timing.
 *
 * The mixer's part is a copy of at most a block and the resampler's history.
 * A sound that decodes as it plays has a decoder of its own in its twin,
 * brought to the first's place by `play`, on the program's thread; the
 * mixer decodes the few frames played since. */
static atomic_flag g_twin_hold = ATOMIC_FLAG_INIT;
static atomic_int  g_twins_waiting;
static AudioSound* g_twins = NULL;     /* under g_twin_hold */

/* Over this many frames, a seek; under it, decoding on is cheaper. */
#define TWIN_SKIP_FRAMES 8192u

static int twins_try_hold(void) {
    return !atomic_flag_test_and_set_explicit(&g_twin_hold, memory_order_acquire);
}

static void twins_hold(void) {
    while (!twins_try_hold()) ma_yield();
}

static void twins_release(void) {
    atomic_flag_clear_explicit(&g_twin_hold, memory_order_release);
}

/* Off the list, its place taken or no longer wanted; the list held. */
static void twin_done_held(AudioSound* s) {
    AudioSound** p = &g_twins;
    while (*p && *p != s) p = &(*p)->wait_next;
    if (*p) *p = s->wait_next;
    s->wait_next = NULL;
    s->origin = NULL;
    atomic_store(&s->waiting, 0);
    atomic_fetch_sub(&g_twins_waiting, 1);
}

/* The sound a waiting twin will join, NULL when it does not wait. */
static AudioSound* twin_origin(AudioSound* s) {
    twins_hold();
    AudioSound* o = atomic_load(&s->waiting) ? s->origin : NULL;
    twins_release();
    return o;
}

/* The frame a loaded sound's data source reads next. */
static ma_uint64 sound_next_frame(AudioSound* s) {
    ma_uint64 at = ma_atomic_load_64(&s->sound.seekTarget);
    if (at != MA_SEEK_TARGET_NONE) return at;
    at = 0;
    ma_data_source_get_cursor_in_pcm_frames(s->sound.pDataSource, &at);
    return at;
}

/* Brings a loaded twin's data source to `at`, no pass reading it. */
static void twin_go(AudioSound* s, ma_uint64 at) {
    ma_data_source* ds = s->sound.pDataSource;
    ma_uint64 now = 0;
    ma_data_source_get_cursor_in_pcm_frames(ds, &now);
    if (now == at) return;
    if (s->have_decoder && at > now && at - now <= TWIN_SKIP_FRAMES) {
        while (now < at) {
            ma_uint64 got = 0;
            ma_decoder_read_pcm_frames(&s->decoder, NULL, at - now, &got);
            if (got == 0) return;
            now += got;
        }
        return;
    }
    ma_data_source_seek_to_pcm_frame(ds, at);
}

/* The state of a sound's resampler, copied to its twin's. Both are the
 * engine's kind, at the same channels and rate. */
static void twin_take_resampler(ma_resampler* to, const ma_resampler* from) {
    to->sampleRateIn  = from->sampleRateIn;
    to->sampleRateOut = from->sampleRateOut;
    if (from->pBackendVTable == &g_sinc_vtable) {
        SincResampler* t = (SincResampler*)to->pBackend;
        const SincResampler* f = (const SincResampler*)from->pBackend;
        t->rate_in  = f->rate_in;
        t->rate_out = f->rate_out;
        t->t_int    = f->t_int;
        t->t_frac   = f->t_frac;
        t->count    = f->count;
        memcpy(t->hist, f->hist, (size_t)f->channels * SINC_CAP * sizeof(float));
        return;
    }
    /* The linear one. Its low pass, whose state is not here, is off in an
     * engine's sounds (ma_engine_config_init). */
    ma_linear_resampler* t = &to->state.linear;
    const ma_linear_resampler* f = &from->state.linear;
    t->config.sampleRateIn  = f->config.sampleRateIn;
    t->config.sampleRateOut = f->config.sampleRateOut;
    t->inAdvanceInt  = f->inAdvanceInt;
    t->inAdvanceFrac = f->inAdvanceFrac;
    t->inTimeInt     = f->inTimeInt;
    t->inTimeFrac    = f->inTimeFrac;
    memcpy(t->x0.f32, f->x0.f32, f->config.channels * sizeof(float));
    memcpy(t->x1.f32, f->x1.f32, f->config.channels * sizeof(float));
}

/* The twin `s` takes its origin's place, no pass reading either; the list
 * held. */
static void twin_take(AudioSound* s) {
    AudioSound* o = s->origin;
    ma_sound* a = &o->sound;
    ma_sound* b = &s->sound;
    /* What was read ahead and not played. */
    ma_uint32 ahead = a->processingCacheFramesRemaining;
    if (ahead > b->processingCacheCap) ahead = b->processingCacheCap;
    memcpy(b->pProcessingCache, a->pProcessingCache,
           (size_t)ahead * a->engineNode.resampler.channels * sizeof(float));
    b->processingCacheFramesRemaining = ahead;
    /* The resampler, and the pitch it was last set to: the twin's own is
     * applied from there. */
    twin_take_resampler(&b->engineNode.resampler, &a->engineNode.resampler);
    b->engineNode.oldPitch        = a->engineNode.oldPitch;
    b->engineNode.oldDopplerPitch = a->engineNode.oldDopplerPitch;
    SincResampler* f = sound_sinc(o);
    SincResampler* t = sound_sinc(s);
    if (f && atomic_load(&f->target) > 0.0f) {
        /* Carry a glide over to a twin taking the same note. Its own
         * pending command, if any, still takes precedence at the mix. */
        if (atomic_load(&t->target) > 0.0f) {
            sinc_pitch_take(f);
            t->step = f->step;
            t->left = f->left;
            t->to = f->to;
            if (!(atomic_load(&t->mid) & FX_DIRTY) && t->to != atomic_load(&t->target)) {
                t->left = 0;
                t->to = atomic_load(&t->target);
            }
            sinc_pitch_rate(t);
            atomic_store(&t->current, (float)(t->to - t->step * t->left));
            b->engineNode.oldPitch = ma_sound_get_pitch(b);
        } else b->engineNode.oldPitch = 0.0f;
    }
    ma_atomic_exchange_32(&b->atEnd, ma_atomic_load_32(&a->atEnd));
    /* What it reads next. */
    if (s->have_stream) {
        ma_uint64 at = ma_atomic_uint64_get(&o->stream.frames_read);
        ma_atomic_uint64_set(&s->stream.frames_read, at);
        ma_atomic_uint64_set(&s->stream.pass_base, at);
        atomic_store(&s->stream.waits, 0);   /* after its place (StreamQueue) */
    } else {
        twin_go(s, sound_next_frame(o));
    }
}

static void twins_join(int wait) {
    if (atomic_load_explicit(&g_twins_waiting, memory_order_acquire) == 0) return;
    if (wait) twins_hold();
    else if (!twins_try_hold()) return;
    for (AudioSound* s = g_twins; s; ) {
        AudioSound* next = s->wait_next;
        if (s->want_play) {
            twin_take(s);
            ma_node_set_state(&s->sound, ma_node_state_started);
            twin_done_held(s);
        }
        s = next;
    }
    twins_release();
}

/* `s` goes, its nodes still whole: a twin still waiting for it takes its
 * place now, once it is out of the graph and no pass can move it on. */
static void twins_origin_going(AudioSound* s) {
    /* Always the lock: a call may be reading `s` for its twin (twin_view),
     * even one that has joined since. */
    pthread_mutex_lock(&g_twin_lock);
    if (atomic_load(&g_twins_waiting) == 0) {
        pthread_mutex_unlock(&g_twin_lock);
        return;
    }
    ma_node_detach_output_bus(&s->sound, 0);
    twins_hold();
    if (atomic_load(&s->waiting)) twin_done_held(s);
    for (AudioSound* t = g_twins; t; ) {
        AudioSound* next = t->wait_next;
        if (t->origin == s) {
            twin_take(t);
            if (t->want_play) ma_node_set_state(&t->sound, ma_node_state_started);
            twin_done_held(t);
        }
        t = next;
    }
    twins_release();
    pthread_mutex_unlock(&g_twin_lock);
}

/* The engine closes: no twin joins any more. Each has its origin's place in
 * the queue, for the reads of it that outlive the engine. */
static void twins_drop_all(void) {
    twins_hold();
    while (g_twins) {
        AudioSound* s = g_twins;
        if (s->have_stream) {
            ma_atomic_uint64_set(&s->stream.frames_read,
                                 ma_atomic_uint64_get(&s->origin->stream.frames_read));
            atomic_store(&s->stream.waits, 0);
        }
        twin_done_held(s);
    }
    twins_release();
}

/* A play of a waiting twin: 1 when it is to join at the next pass, 0 when
 * it is an ordinary sound (it joined, or its origin has ended, and a source
 * at its end plays from its start). */
static int twin_play(AudioSound* s) {
    if (!atomic_load(&s->waiting)) return 0;
    pthread_mutex_lock(&g_twin_lock);
    int joins = 0;
    if (atomic_load(&s->waiting) && !s->want_play && !ma_sound_at_end(&s->origin->sound)) {
        /* Not wanted yet, so the mixer leaves it alone. */
        if (s->have_decoder) twin_go(s, sound_next_frame(s->origin));
        joins = 1;
    }
    twins_hold();
    if (atomic_load(&s->waiting)) {
        if (joins || s->want_play) {
            s->want_play = 1;
            joins = 1;
        } else {
            twin_done_held(s);
        }
    } else {
        joins = 1;   /* it joined meanwhile: it plays */
    }
    twins_release();
    pthread_mutex_unlock(&g_twin_lock);
    return joins;
}

/* A pause (`leave` 0: it waits on), or a seek or a stop (1: it has a place
 * of its own from here, and plays on from it if it was played). */
static void twin_hold_off(AudioSound* s, int leave, int play) {
    if (!atomic_load(&s->waiting)) return;
    pthread_mutex_lock(&g_twin_lock);
    twins_hold();
    if (atomic_load(&s->waiting)) {
        if (!play) s->want_play = 0;
        if (leave) {
            if (s->want_play) ma_node_set_state(&s->sound, ma_node_state_started);
            twin_done_held(s);
        }
    }
    twins_release();
    pthread_mutex_unlock(&g_twin_lock);
}

static void* audio_twin_impl(void* sound) {
    if (!sound) { g_audio_err = "audio: null source"; return NULL; }
    AudioSound* o = (AudioSound*)sound;
    AudioSound* s = sound_alloc();
    if (!s) return NULL;
    int ok;
    ma_data_source* ds;
    if (o->have_stream) {
        ok = stream_source_init(s, o->stream.q, 1);
        ds = &s->stream;
    } else {
        s->bytes = o->bytes;
        atomic_fetch_add(&s->bytes->refs, 1);
        if (o->have_decoder) {
            ok = sound_decoder_init(s);
            ds = &s->decoder;
        } else {
            ok = sound_buffer_init(s, o->buffer.ref.format, o->buffer.ref.channels,
                                   o->buffer.ref.sampleRate);
            ds = &s->buffer;
        }
    }
    if (!ok) {
        sound_free(s);
        g_audio_err = "audio: could not create the twin's source";
        return NULL;
    }
    s->pan.voice = o->pan.voice;
    if (!sound_attach(s, ds)) { sound_free(s); return NULL; }
    /* How the first reads its samples; where and how loud it is heard is
     * the twin's own from the start. */
    SincResampler* rate = sound_sinc(s);
    if (rate && atomic_load(&sound_sinc(o)->target) > 0.0f) {
        rate->want.to = sound_pitch(o);
        /* A seek before play gives the twin a cursor of its own. */
        rate->to = rate->want.to;
        sinc_pitch_rate(rate);
        atomic_store(&rate->target, rate->want.to);
    } else ma_sound_set_pitch(&s->sound, sound_pitch(o));
    if (!o->have_stream) ma_sound_set_looping(&s->sound, ma_sound_is_looping(&o->sound));

    pthread_mutex_lock(&g_twin_lock);
    twins_hold();
    /* The twin of a twin that waits, waits for the same sound. */
    s->origin = atomic_load(&o->waiting) ? o->origin : o;
    s->want_play = 0;
    s->wait_next = g_twins;
    g_twins = s;
    atomic_store(&s->waiting, 1);
    atomic_fetch_add(&g_twins_waiting, 1);
    twins_release();
    pthread_mutex_unlock(&g_twin_lock);
    g_audio_err = "";
    return s;
}

static void audio_unload_impl(void* sound) {
    if (!sound) return;
    twins_origin_going((AudioSound*)sound);
    sound_free((AudioSound*)sound);
}

/* Record a seek to `target` for the play count: bank the frames produced
 * since the last seek, and remember the reading a not-yet-applied seek will
 * still show. Every seek this file issues goes through here. */
static int sound_seek_pending(AudioSound* s) {
    return ma_atomic_load_64(&s->sound.seekTarget) != MA_SEEK_TARGET_NONE;
}

static void sound_seek(AudioSound* s, ma_uint64 target) {
    if (!sound_seek_pending(s)) {
        ma_uint64 t = ma_sound_get_time_in_pcm_frames(&s->sound);
        if (t >= s->played_mark) s->played_base += t - s->played_mark;
    }
    /* else: the previous seek has not been applied yet; its frames are banked. */
    s->played_mark = target;
    ma_sound_seek_to_pcm_frame(&s->sound, target);
}

static int64_t audio_played_frames_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (sound_seek_pending(s)) return (int64_t)s->played_base;
    ma_uint64 t = ma_sound_get_time_in_pcm_frames(&s->sound);
    if (t < s->played_mark) return (int64_t)s->played_base;
    return (int64_t)(s->played_base + (t - s->played_mark));
}

/* ---- transport --------------------------------------------------------- */

static int audio_play_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (twin_play(s)) return 1;
    /* If it finished, rewind so play() restarts rather than no-ops. */
    if (ma_sound_at_end(&s->sound)) {
        sound_seek(s, 0);
    }
    return ma_sound_start(&s->sound) == MA_SUCCESS ? 1 : 0;
}

static int audio_pause_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    twin_hold_off(s, 0, 0);
    /* ma_sound_stop halts playback but keeps the cursor — this is "pause". */
    return ma_sound_stop(&s->sound) == MA_SUCCESS ? 1 : 0;
}

static int audio_stop_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    /* A loaded twin that waits is then at the start, as any stopped source;
     * a queue has no start, so its twin waits on. */
    twin_hold_off(s, !s->have_stream, 0);
    ma_sound_stop(&s->sound);
    if (!s->have_stream) sound_seek(s, 0);   /* a queue has nothing to rewind to */
    return 1;
}

/* Playing, or a twin played and joining at the next pass. */
static int sound_playing(AudioSound* s) {
    if (atomic_load(&s->waiting)) {
        twins_hold();
        int wants = atomic_load(&s->waiting) && s->want_play;
        twins_release();
        if (wants) return 1;
    }
    return ma_sound_is_playing(&s->sound) ? 1 : 0;
}

static int audio_is_playing_impl(void* sound) {
    if (!sound) return 0;
    return sound_playing((AudioSound*)sound);
}

/* ---- volume ------------------------------------------------------------ */

/* A volume is a linear gain, 0 or more: over 1 amplifies, as miniaudio's
 * own volume, FMOD's setVolume and Wwise's make-up gain do (#4077). It was
 * held at 1, so a quiet source could not be brought up: one at a thousandth
 * of full scale played that quiet. A mix pushed past full scale is the
 * limiter's to hold (set_limiter), not each source's. */
static int audio_set_volume_impl(void* sound, double v) {
    if (!sound) return 0;
    if (v < 0.0) v = 0.0;
    ma_sound_set_volume(&((AudioSound*)sound)->sound, (float)v);
    return 1;
}

static double audio_get_volume_impl(void* sound) {
    if (!sound) return 0.0;
    return (double)ma_sound_get_volume(&((AudioSound*)sound)->sound);
}

/* ---- position / duration ---------------------------------------------- */

static int sound_sample_rate(AudioSound* s) {
    ma_uint32 rate = 0;
    ma_sound_get_data_format(&s->sound, NULL, NULL, &rate, NULL, 0);
    return (int)rate;
}

static int64_t frames_to_ns(ma_uint64 frames, int rate) {
    if (rate <= 0) return 0;
    return (int64_t)((double)frames * 1000000000.0 / (double)rate);
}

static int64_t audio_position_ns_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    ma_uint64 cur = 0;
    AudioSound* v = twin_view(s);
    ma_sound_get_cursor_in_pcm_frames(&v->sound, &cur);
    twin_view_end(s, v);
    return frames_to_ns(cur, sound_sample_rate(s));
}

static int64_t audio_duration_ns_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    ma_uint64 len = 0;
    ma_sound_get_length_in_pcm_frames(&s->sound, &len);
    return frames_to_ns(len, sound_sample_rate(s));
}

static int audio_seek_ns_impl(void* sound, int64_t ns) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    AudioSound* s = (AudioSound*)sound;
    /* ma_sound defers seeks to the next read, so the stream vtable's refusal
     * would never reach the caller; refuse here instead. */
    if (s->have_stream) { g_audio_err = "audio: a stream cannot seek"; return 0; }
    if (ns < 0) ns = 0;
    int rate = sound_sample_rate(s);
    ma_uint64 len = 0;
    ma_sound_get_length_in_pcm_frames(&s->sound, &len);
    ma_uint64 frame = (ma_uint64)((double)ns * (double)rate / 1000000000.0);
    if (frame > len) frame = len;
    sound_seek(s, frame);
    twin_hold_off(s, 1, 1);   /* a waiting twin goes there instead */
    return 1;
}

static int audio_channels_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    ma_uint32 ch = 0;
    ma_sound_get_data_format(&s->sound, NULL, &ch, NULL, NULL, 0);
    return (int)ch;
}

static int audio_sample_rate_impl(void* sound) {
    if (!sound) return 0;
    return sound_sample_rate((AudioSound*)sound);
}

/* ---- pan / pitch / looping / fade ------------------------------------- */

/* The pan, at once (`ms` 0) or over `ms`, to the mixer (#4288). */
static int audio_pan_ms_impl(void* sound, double pan, int64_t ms) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    if (isnan(pan)) { g_audio_err = "audio: pan must be a number"; return 0; }
    if (ms < 0) { g_audio_err = "audio: pan glide length must be >= 0"; return 0; }
    if (pan < -1.0) pan = -1.0;
    if (pan >  1.0) pan =  1.0;
    double frames = floor((double)ms * (double)ma_engine_get_sample_rate(&g_engine) / 1000.0 + 0.5);
    PanNode* p = &((AudioSound*)sound)->pan;
    engine_lock();
    p->want.to = (float)pan;
    p->want.frames = frames < 4294967295.0 ? (ma_uint32)frames : 4294967295u;
    if (ms == 0) {
        p->want.jump = (float)pan;
        p->want.jumps++;
    }
    p->slot[p->back] = p->want;
    p->back = atomic_exchange_explicit(&p->mid, p->back | FX_DIRTY, memory_order_acq_rel) & 3;
    ma_atomic_float_set(&p->pan, (float)pan);
    engine_unlock();
    return 1;
}

static int audio_set_pan_impl(void* sound, double pan) {
    return audio_pan_ms_impl(sound, pan, 0);
}

static double audio_get_pan_impl(void* sound) {
    if (!sound) return 0.0;
    return (double)ma_atomic_float_get(&((AudioSound*)sound)->pan.pan);
}

static int audio_pitch_ms_impl(void* sound, double ratio, int64_t ms) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    if (!(ratio > 0.0)) { g_audio_err = "audio: pitch ratio must be > 0"; return 0; }
    if (ms < 0) { g_audio_err = "audio: pitch glide length must be >= 0"; return 0; }
    AudioSound* s = (AudioSound*)sound;
    SincResampler* r = sound_sinc(s);
    if (!r) {
        if (ms) { g_audio_err = "audio: pitch glides need RESAMPLER_SINC"; return 0; }
        ma_sound_set_pitch(&s->sound, (float)ratio);
        return 1;
    }
    float rate = r->base * (float)ratio;
    if (!(rate >= 0.0000005 && rate < 4294967.0f)) {
        g_audio_err = "audio: rate outside the resampler's pitch range";
        return 0;
    }
    double frames = floor((double)ms * ma_engine_get_sample_rate(&g_engine) / 1000.0 + 0.5);
    engine_lock();
    if (!ms && !r->want.to) {
        ma_sound_set_pitch(&s->sound, (float)ratio);
        engine_unlock();
        return 1;
    }
    /* Control thread publishes the complete command as for pan_ms.
     * The first glide starts at the last immediate request, even when
     * the engine has yet to apply that request. */
    if (!r->want.to || !ms) {
        r->want.jump = ms ? ma_sound_get_pitch(&s->sound) : (float)ratio;
        r->want.jumps++;
        atomic_store(&r->current, r->want.jump);
    }
    r->want.to = (float)ratio;
    r->want.frames = frames < 4294967295.0 ? (ma_uint32)frames : 4294967295u;
    r->slot[r->back] = r->want;
    r->back = atomic_exchange_explicit(&r->mid, r->back | FX_DIRTY, memory_order_acq_rel) & 3;
    atomic_store(&r->target, r->want.to);
    engine_unlock();
    return 1;
}

static int audio_set_pitch_impl(void* sound, double ratio) {
    return audio_pitch_ms_impl(sound, ratio, 0);
}

static double audio_get_pitch_impl(void* sound) {
    if (!sound) return 1.0;
    return sound_pitch((AudioSound*)sound);
}

static int audio_set_looping_impl(void* sound, int on) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    AudioSound* s = (AudioSound*)sound;
    if (s->have_stream) { g_audio_err = "audio: a stream cannot loop"; return 0; }
    ma_sound_set_looping(&s->sound, on ? MA_TRUE : MA_FALSE);
    return 1;
}

static int audio_is_looping_impl(void* sound) {
    if (!sound) return 0;
    return ma_sound_is_looping(&((AudioSound*)sound)->sound) ? 1 : 0;
}

static int audio_fade_ms_impl(void* sound, double from, double to, int64_t ms) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    if (ms < 0) { g_audio_err = "audio: fade length must be >= 0"; return 0; }
    /* Gains of 0 or more, as a volume is (#4077); a `from` of -1 is the
     * volume now. */
    if (from < 0.0 && from != -1.0) from = 0.0;
    if (to < 0.0) to = 0.0;
    ma_sound_set_fade_in_milliseconds(&((AudioSound*)sound)->sound,
                                      (float)from, (float)to, (ma_uint64)ms);
    return 1;
}

/* ---- filter and taps (#4082; the design is at "per-source filter and
 * delayed taps", above) --------------------------------------------------- */

/* A stage's setting from its arguments, or 0 with last_error. */
static int fx_stage_make(FxStageSet* out, double rate, int kind, double hz, double q,
                         double gain_db) {
    if (kind == FX_KIND_OFF) {
        out->kind = FX_KIND_OFF;
        out->sv = g_svf_identity;
        return 1;
    }
    if (kind != FX_KIND_LOW_PASS && kind != FX_KIND_HIGH_SHELF && kind != FX_KIND_HIGH_PASS) {
        g_audio_err = "audio: unknown filter kind (0 off, 1 low-pass, 2 high-shelf, 3 high-pass)";
        return 0;
    }
    if (!(hz > 0.0 && hz < rate / 2.0)) {
        g_audio_err = "audio: filter frequency must be in (0, sample_rate / 2)";
        return 0;
    }
    if (!(q > 0.0 && isfinite(q))) {
        g_audio_err = "audio: filter q must be > 0";
        return 0;
    }
    if (kind == FX_KIND_HIGH_SHELF && !(gain_db >= -96.0 && gain_db <= 24.0)) {
        g_audio_err = "audio: shelf gain must be in [-96, 24] dB";
        return 0;
    }
    out->kind = kind;
    out->sv = svf_design(kind, hz, q, gain_db, rate);
    return 1;
}

/* The diffusion's stages at an amount of 1. */
static const double g_diff_ms[FX_DIFF] = { 0.7, 1.3, 2.1, 3.1 };

/* The SourceFx of a source or a group, made by its first filter or tap; the
 * lock held. */
static SourceFx* fx_get_locked(PanNode* p) {
    SourceFx* fx = atomic_load_explicit(&p->fx, memory_order_relaxed);
    if (fx) return fx;
    ma_uint32 ch = ma_engine_get_channels(&g_engine);
    size_t bytes = sizeof(SourceFx) + (size_t)FX_STAGES * ch * sizeof(SvfState);
    fx = (SourceFx*)aether_caps_malloc(bytes);
    if (!fx) { g_audio_err = "audio: out of memory"; return NULL; }
    memset(fx, 0, bytes);
    fx->bytes = bytes;
    fx->ch = ch;
    fx->rate = (double)ma_engine_get_sample_rate(&g_engine);
    double g = floor(fx->rate * FX_GLIDE_MS / 1000.0 + 0.5);
    fx->glide = g < 1.0 ? 1u : (ma_uint32)g;
    fx->st = (SvfState*)(fx + 1);   /* SourceFx is 8-aligned, so is its size */
    for (int k = 0; k < FX_STAGES; k++) {
        fx->want.stage[k].kind = FX_KIND_OFF;
        fx->want.stage[k].sv = g_svf_identity;
    }
    for (int k = 0; k < FX_TAPS; k++) {
        fx->want.tap[k].filter.kind = FX_KIND_OFF;
        fx->want.tap[k].filter.sv = g_svf_identity;
    }
    for (int k = 0; k < 3; k++) fx->slot[k] = fx->want;
    fx->back = 0;
    fx->front = 1;
    atomic_init(&fx->mid, 2);
    atomic_init(&fx->sounding, 0);
    atomic_init(&fx->line_pub, (float*)NULL);
    atomic_init(&fx->ring_pub, (float*)NULL);
    for (int s = 0; s < FX_DIFF; s++) {
        /* The longest a stage gets, and the frame past it a glide reads. */
        double most = fx->rate * g_diff_ms[s] / 1000.0 * (1.0 + FX_DIFF_OWN);
        ma_uint32 cap = 4;
        while ((double)cap < most + 3.0) cap *= 2;
        fx->ring_off[s] = fx->ring_tap;
        fx->ring_mask[s] = cap - 1;
        fx->ring_tap += cap;
    }
    fx->quiet = UINT64_MAX;
    atomic_store_explicit(&p->fx, fx, memory_order_release);
    return fx;
}

/* Every setting as it now stands, to the mixer: the back slot is written
 * whole, then swapped for the middle one with the new-set mark. */
static void fx_publish_locked(SourceFx* fx) {
    fx->slot[fx->back] = fx->want;
    fx->back = atomic_exchange_explicit(&fx->mid, fx->back | FX_DIRTY,
                                        memory_order_acq_rel) & 3;
}

/* The delay line, made by the source's first tap; the lock held, before
 * the tap is published. */
static int fx_line_locked(SourceFx* fx) {
    if (atomic_load_explicit(&fx->line_pub, memory_order_relaxed)) return 1;
    ma_uint32 len = (ma_uint32)ceil(fx->rate * FX_MAX_DELAY_MS / 1000.0) + 4u;
    size_t lb = (size_t)len * sizeof(float);
    float* line = (float*)aether_caps_malloc(lb);
    if (!line) { g_audio_err = "audio: out of memory"; return 0; }
    memset(line, 0, lb);
    fx->len = len;
    fx->line_bytes = lb;
    atomic_store_explicit(&fx->line_pub, line, memory_order_release);
    return 1;
}

static int fx_filter(PanNode* p, int stage, int kind, double hz, double q, double gain_db) {
    if (stage < 0 || stage >= FX_STAGES) { g_audio_err = "audio: filter stage must be 0 or 1"; return 0; }
    FxStageSet set;
    if (!fx_stage_make(&set, (double)ma_engine_get_sample_rate(&g_engine), kind, hz, q, gain_db))
        return 0;
    engine_lock();
    SourceFx* fx = atomic_load_explicit(&p->fx, memory_order_relaxed);
    if (!fx && kind == FX_KIND_OFF) { engine_unlock(); g_audio_err = ""; return 1; }
    if (!fx) fx = fx_get_locked(p);
    if (!fx) { engine_unlock(); return 0; }
    fx->want.stage[stage] = set;
    fx_publish_locked(fx);
    engine_unlock();
    g_audio_err = "";
    return 1;
}

static int audio_filter_impl(void* sound, int stage, int kind, double hz, double q,
                             double gain_db) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    return fx_filter(&((AudioSound*)sound)->pan, stage, kind, hz, q, gain_db);
}

static int audio_tap_impl(void* sound, int index, double delay_ms, double gain, double pan) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    AudioSound* s = (AudioSound*)sound;
    if (index < 0 || index >= FX_TAPS) { g_audio_err = "audio: tap index must be 0 to 3"; return 0; }
    if (!(delay_ms >= 0.0 && delay_ms <= FX_MAX_DELAY_MS)) {
        g_audio_err = "audio: tap delay must be in [0, 2000] ms";
        return 0;
    }
    if (!isfinite(gain)) { g_audio_err = "audio: tap gain must be a finite number"; return 0; }
    if (!isfinite(pan))  { g_audio_err = "audio: tap pan must be a finite number"; return 0; }
    if (pan < -1.0) pan = -1.0;
    if (pan > 1.0) pan = 1.0;
    engine_lock();
    SourceFx* fx = atomic_load_explicit(&s->pan.fx, memory_order_relaxed);
    if (!fx && gain == 0.0) { engine_unlock(); g_audio_err = ""; return 1; }
    if (!fx) fx = fx_get_locked(&s->pan);
    if (!fx || (gain != 0.0 && !fx_line_locked(fx))) { engine_unlock(); return 0; }
    FxTapSet* t = &fx->want.tap[index];
    double x = (pan + 1.0) * 0.5;
    t->delay = delay_ms * fx->rate / 1000.0;
    t->gain = gain;
    t->gl = cos(x * MA_PI_D / 2.0);
    t->gr = sin(x * MA_PI_D / 2.0);
    fx_publish_locked(fx);
    engine_unlock();
    g_audio_err = "";
    return 1;
}

static int audio_tap_filter_impl(void* sound, int index, int kind, double hz, double q,
                                 double gain_db) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    AudioSound* s = (AudioSound*)sound;
    if (index < 0 || index >= FX_TAPS) { g_audio_err = "audio: tap index must be 0 to 3"; return 0; }
    FxStageSet set;
    if (!fx_stage_make(&set, (double)ma_engine_get_sample_rate(&g_engine), kind, hz, q, gain_db))
        return 0;
    engine_lock();
    SourceFx* fx = atomic_load_explicit(&s->pan.fx, memory_order_relaxed);
    if (!fx && kind == FX_KIND_OFF) { engine_unlock(); g_audio_err = ""; return 1; }
    if (!fx) fx = fx_get_locked(&s->pan);
    if (!fx) { engine_unlock(); return 0; }
    fx->want.tap[index].filter = set;
    fx_publish_locked(fx);
    engine_unlock();
    g_audio_err = "";
    return 1;
}

/* The lengths of tap `index` of a sound at `amount`: the full ones, each
 * within FX_DIFF_OWN of its nominal by a sequence of its own that spreads
 * successive taps evenly (Roberts' R4: powers of the inverse root of
 * x^5 = x + 1). */
static void diffuse_lengths(double* len, double rate, ma_uint32 voice, int index, double amount) {
    static const double step[FX_DIFF] = {
        0.8566748838545029, 0.7338918566271260, 0.6287067210378087, 0.5385972572236101
    };
    double n = (double)voice * FX_TAPS + index;
    for (int s = 0; s < FX_DIFF; s++) {
        double u = fmod(n * step[s], 1.0);
        double full = rate * g_diff_ms[s] / 1000.0 * (1.0 + FX_DIFF_OWN * (2.0 * u - 1.0));
        len[s] = floor(amount * full + 0.5);
    }
}

static int audio_tap_diffusion_impl(void* sound, int index, double amount) {
    if (!sound) { g_audio_err = "audio: null source"; return 0; }
    AudioSound* s = (AudioSound*)sound;
    if (index < 0 || index >= FX_TAPS) { g_audio_err = "audio: tap index must be 0 to 3"; return 0; }
    if (!(amount >= 0.0 && amount <= 1.0)) {
        g_audio_err = "audio: tap diffusion must be in [0, 1]";
        return 0;
    }
    engine_lock();
    SourceFx* fx = atomic_load_explicit(&s->pan.fx, memory_order_relaxed);
    if (!fx && amount == 0.0) { engine_unlock(); g_audio_err = ""; return 1; }
    if (!fx) fx = fx_get_locked(&s->pan);
    if (!fx) { engine_unlock(); return 0; }
    double len[FX_DIFF];
    diffuse_lengths(len, fx->rate, s->pan.voice, index, amount);
    FxTapSet* t = &fx->want.tap[index];
    /* The same lengths again are no new setting: the glides go on. */
    if (memcmp(t->spread, len, sizeof len) != 0) {
        if (!atomic_load_explicit(&fx->ring_pub, memory_order_relaxed)) {
            size_t rb = (size_t)FX_TAPS * fx->ring_tap * sizeof(float);
            float* ring = (float*)aether_caps_malloc(rb);
            if (!ring) { engine_unlock(); g_audio_err = "audio: out of memory"; return 0; }
            memset(ring, 0, rb);
            fx->ring_bytes = rb;
            atomic_store_explicit(&fx->ring_pub, ring, memory_order_release);
        }
        memcpy(t->spread, len, sizeof len);
        fx_publish_locked(fx);
    }
    engine_unlock();
    g_audio_err = "";
    return 1;
}

static int audio_is_sounding_impl(void* sound) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    if (sound_playing(s)) return 1;
    SourceFx* fx = atomic_load_explicit(&s->pan.fx, memory_order_acquire);
    return fx && atomic_load_explicit(&fx->sounding, memory_order_relaxed) ? 1 : 0;
}

/* ---- groups ------------------------------------------------------------ */

/* A group is a bus with a volume: no position, so no spatializer, and no
 * pitch, so no resampler. A group node is fed as many input frames as it
 * makes output frames (miniaudio's group vtable has no required-input
 * callback), so a resampler that reads ahead, as the sinc one does by its
 * kernel's reach, would make fewer, and the node would pull a second
 * block from its sources to finish: the group would then play its sources
 * a block late (#4160). */
static void* audio_group_new_impl(void) {
    AudioGroup* g = (AudioGroup*)aether_caps_malloc(sizeof(AudioGroup));
    if (!g) { g_audio_err = "audio: out of memory"; return NULL; }
    memset(g, 0, sizeof(*g));
    if (ma_sound_group_init(&g_engine, MA_SOUND_FLAG_NO_SPATIALIZATION | MA_SOUND_FLAG_NO_PITCH,
                            NULL, &g->group)
        != MA_SUCCESS) {
        aether_caps_free(g, sizeof(AudioGroup));
        g_audio_err = "audio: could not create group"; return NULL;
    }
    /* Its stages are a node after it, there from the start: put in later, it
     * would take the group out of the mix for the moment of the change. Off,
     * it passes the group's frames on as they are. */
    if (!pan_node_init(&g->bus, (ma_node*)&g->group, 0, 1)) {
        ma_sound_group_uninit(&g->group);
        aether_caps_free(g, sizeof(AudioGroup));
        g_audio_err = "audio: could not create group"; return NULL;
    }
    g_audio_err = "";
    return g;
}

static int audio_group_filter_impl(void* group, int stage, int kind, double hz, double q,
                                   double gain_db) {
    if (!group) { g_audio_err = "audio: null group"; return 0; }
    return fx_filter(&((AudioGroup*)group)->bus, stage, kind, hz, q, gain_db);
}

static void audio_group_free_impl(void* group) {
    if (!group) return;
    AudioGroup* g = (AudioGroup*)group;
    ma_sound_group_uninit(&g->group);
    ma_node_uninit(&g->bus, NULL);
    pan_fx_free(&g->bus);
    aether_caps_free(g, sizeof(AudioGroup));
}

static int audio_group_set_volume_impl(void* group, double v) {
    if (!group) return 0;
    if (v < 0.0) v = 0.0;   // a gain of 0 or more, as a source's (#4077)
    ma_sound_group_set_volume(&((AudioGroup*)group)->group, (float)v);
    return 1;
}

static double audio_group_get_volume_impl(void* group) {
    if (!group) return 0.0;
    return (double)ma_sound_group_get_volume(&((AudioGroup*)group)->group);
}

static int audio_set_group_impl(void* sound, void* group) {
    if (!sound) return 0;
    AudioSound* s = (AudioSound*)sound;
    ma_node* target = group ? (ma_node*)&((AudioGroup*)group)->group
                            : ma_engine_get_endpoint(&g_engine);
    return ma_node_attach_output_bus(&s->pan, 0, target, 0) == MA_SUCCESS ? 1 : 0;
}


/* ---- the guarded entry points (#3690) ----------------------------------
 *
 * Each takes a reference to the open engine around its implementation, so a
 * close on another thread waits for it, and refuses (with the value a NULL
 * source gives, and last_error "audio: engine not open") once the engine is
 * closed or closing. A source or group the close detached is refused too
 * ("audio: the source's engine was closed"), even when another open has come
 * since: its nodes were in that engine's graph. */

/* A load, a stream or a group made under a reference joins the engine's
 * live list before the reference is given back, so a close that follows
 * finds it. */
#define AUDIO_MAKES(kind, fail, name, params, args)        \
    void* aether_audio_##name params {                       \
        if (!engine_enter()) return fail;                    \
        void* r = audio_##name##_impl args;                  \
        if (r) {                                             \
            engine_lock();                                   \
            live_##kind##_link_locked(r);                    \
            engine_unlock();                                 \
        }                                                    \
        engine_leave();                                      \
        return r;                                            \
    }

/* Whether a handle was detached by a close; read under a reference, which a
 * close waits for, and written by the close under the lock that the
 * reference was taken under. */
static int handle_detached(int detached) {
    if (!detached) return 0;
    g_audio_err = "audio: the source's engine was closed";
    return 1;
}

/* A call on a source (`src`) and/or a group (`grp`) under a reference; a
 * NULL one is the implementation's to answer, as before. */
#define AUDIO_ON(ret, fail, name, params, args, src, grp)                       \
    ret aether_audio_##name params {                                             \
        if (!engine_enter()) return fail;                                        \
        AudioSound* s_ = (AudioSound*)(src);                                     \
        AudioGroup* g_ = (AudioGroup*)(grp);                                     \
        if ((s_ && handle_detached(s_->detached)) ||                             \
            (g_ && handle_detached(g_->detached))) {                             \
            engine_leave();                                                      \
            return fail;                                                         \
        }                                                                        \
        ret r = audio_##name##_impl args;                                        \
        engine_leave();                                                          \
        return r;                                                                \
    }

AUDIO_MAKES(sound, NULL, load_wav, (const char* data, int length), (data, length))
AUDIO_MAKES(sound, NULL, load_pcm,
            (const char* data, int length, int sample_rate, int channels, int format),
            (data, length, sample_rate, channels, format))
AUDIO_MAKES(sound, NULL, stream_open,
            (int sample_rate, int channels, int format, int capacity_frames),
            (sample_rate, channels, format, capacity_frames))

/* Both of the above: made on a source, and joining the live list. */
void* aether_audio_twin(void* sound) {
    if (!engine_enter()) return NULL;
    void* r = NULL;
    if (!sound || !handle_detached(((AudioSound*)sound)->detached))
        r = audio_twin_impl(sound);
    if (r) {
        engine_lock();
        live_sound_link_locked((AudioSound*)r);
        engine_unlock();
    }
    engine_leave();
    return r;
}

AUDIO_ON(int64_t, 0,    played_frames, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    play, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    pause, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    stop, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    is_playing, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    set_volume, (void* sound, double v), (sound, v), sound, NULL)
AUDIO_ON(double,  0.0,  get_volume, (void* sound), (sound), sound, NULL)
AUDIO_ON(int64_t, 0,    position_ns, (void* sound), (sound), sound, NULL)
AUDIO_ON(int64_t, 0,    duration_ns, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    seek_ns, (void* sound, int64_t ns), (sound, ns), sound, NULL)
AUDIO_ON(int,     0,    channels, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    sample_rate, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    set_pan, (void* sound, double pan), (sound, pan), sound, NULL)
AUDIO_ON(int,     0,    pan_ms, (void* sound, double pan, int64_t ms), (sound, pan, ms), sound, NULL)
AUDIO_ON(double,  0.0,  get_pan, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    set_pitch, (void* sound, double ratio), (sound, ratio), sound, NULL)
AUDIO_ON(int,     0,    pitch_ms, (void* sound, double ratio, int64_t ms), (sound, ratio, ms), sound, NULL)
AUDIO_ON(double,  1.0,  get_pitch, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    set_looping, (void* sound, int on), (sound, on), sound, NULL)
AUDIO_ON(int,     0,    is_looping, (void* sound), (sound), sound, NULL)
AUDIO_ON(int,     0,    fade_ms, (void* sound, double from, double to, int64_t ms),
         (sound, from, to, ms), sound, NULL)
AUDIO_ON(int,     0,    filter, (void* sound, int stage, int kind, double hz, double q,
                                 double gain_db),
         (sound, stage, kind, hz, q, gain_db), sound, NULL)
AUDIO_ON(int,     0,    tap, (void* sound, int index, double delay_ms, double gain, double pan),
         (sound, index, delay_ms, gain, pan), sound, NULL)
AUDIO_ON(int,     0,    tap_filter, (void* sound, int index, int kind, double hz, double q,
                                     double gain_db),
         (sound, index, kind, hz, q, gain_db), sound, NULL)
AUDIO_ON(int,     0,    tap_diffusion, (void* sound, int index, double amount),
         (sound, index, amount), sound, NULL)
AUDIO_ON(int,     0,    is_sounding, (void* sound), (sound), sound, NULL)
AUDIO_MAKES(group, NULL, group_new, (void), ())
AUDIO_ON(int,     0,    group_set_volume, (void* group, double v), (group, v), NULL, group)
AUDIO_ON(double,  0.0,  group_get_volume, (void* group), (group), NULL, group)
AUDIO_ON(int,     0,    group_filter, (void* group, int stage, int kind, double hz, double q,
                                       double gain_db),
         (group, stage, kind, hz, q, gain_db), NULL, group)
AUDIO_ON(int,     0,    set_group, (void* sound, void* group), (sound, group), sound, group)

/* Unloading a source, and freeing a group, still free it after its engine
 * is closed (a program that closes first and frees after gets its memory
 * back, as before): the close took it out of the graph, so what is left is
 * the handle's own memory. A live one leaves the list and is freed under a
 * reference, which a close waits for; one that comes during a close waits
 * for it, so it is either still in the graph and freed from it, or already
 * detached. */
void aether_audio_unload(void* sound) {
    if (!sound) return;
    AudioSound* s = (AudioSound*)sound;
    engine_lock();
    engine_wait_close();
    if (s->detached) {
        engine_unlock();
        sound_free(s);
        return;
    }
    live_sound_unlink_locked(s);
    g_engine_users++;
    engine_unlock();
    audio_unload_impl(s);
    engine_leave();
}

void aether_audio_group_free(void* group) {
    if (!group) return;
    AudioGroup* g = (AudioGroup*)group;
    engine_lock();
    engine_wait_close();
    if (g->detached) {
        engine_unlock();
        pan_fx_free(&g->bus);
        aether_caps_free(g, sizeof(AudioGroup));
        return;
    }
    live_group_unlink_locked(g);
    g_engine_users++;
    engine_unlock();
    audio_group_free_impl(g);
    engine_leave();
}

#endif /* __wasi__ */
