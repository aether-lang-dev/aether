/* std.audio — playback substrate (v1) + mixer tier (#2205).
 *
 * The device/decode layer is C by necessity — the runtime-stays-C hard
 * line (docs/cross-references/audio.md §6): a real audio backend pulls
 * samples on a realtime thread that must not allocate or block, so no
 * Aether-emitted code can run there. This header is the FFI surface the
 * `std.audio` module binds; the implementation carries a self-contained
 * WAV decoder and a NULL (silent, deterministic) backend that is the
 * default and the CI/test path. A real device backend (ALSA/CoreAudio/
 * WASAPI, or vendored miniaudio) slots in behind the same surface without
 * changing the Aether API. */
#ifndef AETHER_AUDIO_H
#define AETHER_AUDIO_H

#include <stdint.h>

/* Engine lifecycle. open() picks a backend (null unless a real one is
 * compiled in and available); returns 1 on success, 0 on failure. */
int  aether_audio_open(void);
void aether_audio_close(void);
/* 1 if the active backend is the null (silent) backend — lets tests and
 * headless callers assert deterministic behaviour. */
int  aether_audio_is_null_backend(void);

/* Decode `length` bytes of `data` (a WAV byte string) into a new sound
 * handle. Returns the handle (opaque pointer) or NULL on failure; the
 * failure reason is available via aether_audio_last_error(). The caller
 * owns the handle until aether_audio_unload(). */
void* aether_audio_load_wav(const char* data, int length);
const char* aether_audio_last_error(void);
void  aether_audio_unload(void* sound);

/* Transport. play() starts/resumes; pause() halts keeping position;
 * stop() halts and rewinds to 0. Each returns 1 on success, 0 on a null
 * handle. */
int aether_audio_play(void* sound);
int aether_audio_pause(void* sound);
int aether_audio_stop(void* sound);
int aether_audio_is_playing(void* sound);

/* Volume in [0.0, 1.0] (clamped). */
int    aether_audio_set_volume(void* sound, double v);
double aether_audio_get_volume(void* sound);

/* Position / duration in FRAMES and in NANOSECONDS (for Aether's
 * Duration). seek() clamps to [0, total_frames]. */
int64_t aether_audio_position_ns(void* sound);
int64_t aether_audio_duration_ns(void* sound);
int     aether_audio_seek_ns(void* sound, int64_t ns);

int aether_audio_channels(void* sound);
int aether_audio_sample_rate(void* sound);

/* ---- mixer tier (#2205): what a game engine's mixer needs per source ---- */

/* Pan in [-1.0, 1.0] (clamped), equal-power (Web Audio StereoPannerNode
 * law): a mono source at 0 sits centred at -3 dB in each ear, at -1 wholly
 * in the left; a stereo source passes through unchanged at 0 and folds the
 * far channel into the near one as it moves. Applied in a C node between
 * the sound and its group, on the mixer thread. Only the first two output
 * channels are panned. */
int    aether_audio_set_pan(void* sound, double pan);
double aether_audio_get_pan(void* sound);

/* Glide the pan from where it is to `pan` over `ms`, starting at the next
 * mixed frame, at equal power all along (#4288). A set_pan just before it
 * says where it starts. 0 ms is set_pan; a negative `ms` or a NaN pan is
 * refused. get_pan reads the pan it glides to. */
int    aether_audio_pan_ms(void* sound, double pan, int64_t ms);

/* Playback-rate ratio (> 0): 2.0 plays an octave up at double speed, 0.5 an
 * octave down at half. A ratio <= 0 is refused. */
int    aether_audio_set_pitch(void* sound, double ratio);
/* On RESAMPLER_SINC, glide to this playback rate over ms output time.
 * Zero is set_pitch on either resampler. get_pitch reads the target. */
int    aether_audio_pitch_ms(void* sound, double ratio, int64_t ms);
double aether_audio_get_pitch(void* sound);

/* Loop back to the start on reaching the end (engines, rain, wind). */
int aether_audio_set_looping(void* sound, int on);
int aether_audio_is_looping(void* sound);

/* Fade the volume from `from` to `to` over `ms`, starting now. A `from` of
 * -1.0 means "from wherever the volume is now". */
int aether_audio_fade_ms(void* sound, double from, double to, int64_t ms);

/* Frames of the SOURCE the mixer has consumed since load, across loops —
 * the "frames it would have played" a headless test holds a mix to. */
int64_t aether_audio_played_frames(void* sound);

/* Groups / buses (music, effects, ambience, voice): a volume applied to
 * every source assigned to the group. A group must outlive the sources
 * assigned to it: reassign or unload them before freeing it. */
void*  aether_audio_group_new(void);
void   aether_audio_group_free(void* group);
int    aether_audio_group_set_volume(void* group, double v);
double aether_audio_group_get_volume(void* group);
/* Route `sound` through `group`; NULL routes it straight to the output. */
int    aether_audio_set_group(void* sound, void* group);

/* A second sound over what `sound` plays (#4220), from the same sample on:
 * the same bytes or the same queue, with a volume, fade, pan, pitch, filter,
 * taps and group of its own. It is made stopped, and takes the first's place
 * at the first pass of the mix it plays in, to the bit (a play, a mix, both
 * heard as one). After that the two are apart, and either can be unloaded.
 * A queue's frame is let go once every sound playing it has. It starts with
 * the first's pitch and looping, and everything else as a new sound's.
 * NULL, with last_error set, on a refusal. */
void*  aether_audio_twin(void* sound);

/* Queue source: a bounded ring of PCM the program pushes into as the sound
 * plays (music from a decoder, a procedural wind). `capacity_frames` bounds
 * the ring. Reads past what has been pushed play silence and are counted as
 * underruns rather than ending the sound. Not seekable; duration is 0. */
void*   aether_audio_stream_open(int sample_rate, int channels, int format,
                                 int capacity_frames);
/* Push `length` bytes of interleaved samples (whole frames only). Returns
 * the number of FRAMES accepted (fewer than offered when the ring is
 * full), or -1 and sets last_error on a bad argument. */
int     aether_audio_stream_push(void* sound, const char* data, int length);
int     aether_audio_stream_queued(void* sound);
int     aether_audio_stream_capacity(void* sound);
int64_t aether_audio_stream_underruns(void* sound);
/* The stream's frame leaving the speakers at `ns` of the monotonic clock, for
 * lining up what is played with what is captured. */
int64_t aether_audio_stream_heard_at(void* sound, int64_t ns);

/* Capture: an input device beside the engine, its frames crossing on a ring of
 * `capacity_frames`. `id` is one capture_devices names, or "" for the system's
 * choice. Frames are f32 in the ring and doubles out of it. */
char*   aether_audio_capture_devices(void);
void*   aether_audio_capture_open(const char* id, int sample_rate, int capacity_frames);
void    aether_audio_capture_close(void* capture);
int     aether_audio_capture_channels(void* capture);
int     aether_audio_capture_available(void* capture);
int     aether_audio_capture_read(void* capture, void* out, int frames);
int64_t aether_audio_capture_taken_at(void* capture, int64_t ns);
int64_t aether_audio_capture_overruns(void* capture);

/* Generator source (#4074): a stream source whose frames a closure makes,
 * `fill(state, out, frames)` writing `frames` interleaved f32 frames into
 * `out`. It runs on a worker the runtime owns (render's thread on a
 * headless engine), never on the mixer's; the frames cross on the stream's
 * ring. `fill` is the compiler's closure value, passed by value as std.worker
 * passes it; the generator holds its reference until it is unloaded.
 * `ring_frames` is the ring's length, 0 for the default (a tenth of a second,
 * at least 4096 frames); one shorter than two passes of the device is made
 * that long (stream_capacity reads what it is). Returns
 * NULL and sets last_error on a refusal. */
typedef struct { void (*fn)(void); void* env; } AetherAudioFill;
void*   aether_audio_generator_open(int sample_rate, int channels, AetherAudioFill fill,
                                    void* state, int ring_frames);
int     aether_audio_is_generator(void* sound);

/* Headless engine: no device, no mixer thread, nothing advances until
 * render() pulls frames through the mixer. Deterministic — the CI path for
 * holding a mix to numbers. is_null_backend() is also true here. */
int aether_audio_open_headless(int sample_rate, int channels);
int aether_audio_is_headless(void);
/* Mix `frames` frames of output (headless only). Returns frames rendered.
 * The rendered block is kept for rendered_peak() / rendered_sample(). */
int    aether_audio_render(int frames);
double aether_audio_rendered_peak(int channel);
double aether_audio_rendered_sample(int frame, int channel);

/* Master limiter (#4020): a look-ahead peak limiter on the final mix, off
 * until set_limiter. `ceiling_db` in [-60, 0] dBFS, `release_ms` in
 * [1, 5000]. While on, the output is late by limiter_latency_frames()
 * (5 ms of frames at the engine's rate). Each returns 1, or 0 with
 * last_error set. */
int aether_audio_set_limiter(double ceiling_db, double release_ms);
int aether_audio_limiter_off(void);
int aether_audio_limiter_latency_frames(void);

/* The resampler each source's rate conversion, pitch and Doppler go
 * through (#4149): 0 linear, miniaudio's straight line between samples
 * (the default), or 1 sinc, a band-limited windowed-sinc read. Set before
 * open (or open_headless); an open engine refuses it. Returns 1, or 0 with
 * last_error set. aether_audio_resampler() is the one set. */
int aether_audio_set_resampler(int kind);
int aether_audio_resampler(void);

/* How many milliseconds the device asks for at a time, 1 to 200; 0, as it is
 * until this is called, for miniaudio's own (10). It asks for a few such
 * periods ahead, so a short one is sooner heard and sooner dry. For the engine
 * the next open makes, and inputs opened after it; a device may round it.
 * Returns 1, or 0 with last_error set. */
int aether_audio_set_period(int ms);
int aether_audio_period(void);

/* Per-source filter and delayed taps (#4082). Each source has two biquad
 * stages on its own output and up to four taps: copies of that filtered
 * output read later from a delay line of the source's own, each with a
 * gain, a pan and a one-stage filter of its own, summed into the source's
 * group. `kind` is 0 (off), 1 (low-pass) or 2 (high-shelf), RBJ cookbook
 * forms at `hz` (in (0, rate / 2)), `q` (> 0) and, for the shelf, `gain_db`
 * (in [-96, 24]); and 3 (high-pass, #3816). A tap's `delay_ms` is in [0, 2000]; its gain is any
 * finite number, 0 turning it off. Every setting glides to its new value
 * over 50 ms on the mixer's side; a silent tap takes a new delay at once.
 * A source with taps keeps rendering them after a stop or its end, until
 * the longest delay has drained (is_sounding). All off by default, and a
 * source never given one mixes exactly as before. Each returns 1, or 0
 * with last_error set. */
int aether_audio_filter(void* sound, int stage, int kind, double hz, double q,
                        double gain_db);
int aether_audio_tap(void* sound, int index, double delay_ms, double gain, double pan);
int aether_audio_tap_filter(void* sound, int index, int kind, double hz, double q,
                            double gain_db);
/* Spreads tap `index`'s copy in time (#4263): `amount` is 0, the exact copy
 * and the default, to 1. The copy goes through four all-passes before the
 * tap's filter, so its level by frequency stays; it starts at the tap's
 * delay, and its middle comes about 7 ms * amount later. */
int aether_audio_tap_diffusion(void* sound, int index, double amount);
/* The same two stages on a group: everything routed through it (#3816). */
int aether_audio_group_filter(void* group, int stage, int kind, double hz, double q,
                              double gain_db);
/* 1 while the source plays or its taps are still draining. */
int aether_audio_is_sounding(void* sound);

#endif /* AETHER_AUDIO_H */
