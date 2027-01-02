# std.audio

Audio playback: open a device, load samples, play them, and the mixer tier a
game engine needs per source: pan, pitch, looping, groups, a queue source,
and a headless engine that holds a mix to numbers.

The backend is chosen at build time. When none is available the module falls
back to a **null backend** that accepts everything and produces no sound:
`is_null_backend()` reports which you have, so a program can warn rather than
appearing broken.

The example **compiles but is not run** in CI: playback needs a device, and a
build machine has none.

```aether
import std.audio
import std.fs

main() {
    if audio.is_null_backend() {
        println("no audio backend in this build")
    }

    // One global device: open takes no handle and returns a bool.
    if !audio.open() {
        println("could not open the device: ${audio.last_error()}")
        return
    }

    // load_wav takes the BYTES, not a path: read the file yourself,
    // which keeps the module out of the filesystem. Despite the name it
    // sniffs the container: WAV, MP3, FLAC and OGG Vorbis all load here.
    data, dlen, rerr = fs.read_binary("chime.wav")
    if rerr != "" {
        println("read failed: ${rerr}")
        audio.close()
        return
    }

    source = audio.load_wav(data, dlen) or {
        println("decode failed: ${audio.last_error()}")
        audio.close()
        return
    }

    audio.play(source)
    println("duration: ${audio.duration_ms(source)}ms")

    audio.unload(source)
    audio.close()
}
```

`load_wav` decodes a WAV container from bytes; `load_pcm` takes raw samples
with an explicit format (one of the `FORMAT_*` constants) for audio that
arrives already decoded. Both return `ptr!`, so a corrupt file is a value to
handle rather than a crash.

The device is process-global: `open` and `close` take no handle. Sources are
individual, loaded and `unload`ed separately, and `play`/`pause`/`stop` act on
one.

Every call can come from any thread, actors included. `close` waits for the
calls under way to finish and refuses new ones from the moment it starts; an
`open` that comes during a `close` waits for it. A source or group still live
at `close` is taken out of the mix first: calls on it afterwards fail with
`last_error()` "audio: the source's engine was closed" (even after another
`open`), and `unload` or `group_free` still frees it.

`last_error()` returns the backend's own diagnostic, which is more specific
than the error string when a device refuses to open.

## The mixer tier: what a game engine needs per source

A source on a game object and a listener on the camera need more than a
volume. Each source also has a `pan` (equal-power, the Web Audio
StereoPannerNode law, so the engine can compute its expected numbers from
the spec), a `pitch` ratio (Doppler, an engine note), `looping` (rain, wind)
and a `fade_ms`. Sources are routed through **groups** (music, effects,
ambience, voice) each with a volume and a filter of its own (below). A group runs no resampler,
so a grouped source plays sample for sample as a direct one under either
resampler (#4160). A volume, a group's and a fade's ends are linear gains
of 0 or more: 1 plays a source as it is, and
over 1 amplifies, so a quiet source can be brought up (#4077). What keeps a
loud mix under full scale is the limiter (`set_limiter`), not the volumes.

`pan` sets the pan in one sample. A source that is sounding then ticks: one
ear steps down as the other steps up. `pan_ms(src, p, ms)` glides from where
the pan is to `p`, a sample at a time and at equal power all along (#4288).
A program that places its sources once a frame gives it the frame's length.
To start from somewhere else, call `pan` first. A source whose pan is not
moving mixes to the bit as it did.

With `RESAMPLER_SINC`, `pitch_ms(src, ratio, ms)` changes the playback
rate over that many milliseconds of output (#4344). A passing engine can
move from the start of a frame to the end without a pitch step every tick.
Call `pitch` first for an immediate starting note, then give `pitch_ms`
the rate at the end of the interval. A target known only at the current
tick arrives one glide later. The mixer does no prediction.

A different target starts at the reached rate. Repeating the current
target lets the move finish. `get_pitch` reports the requested ratio.
A duration of zero behaves like `pitch` on either resampler. A positive
duration with the default linear resampler returns false.

```aether,fragment
import std.audio

main() {
    _ = audio.open()
    effects, _ = audio.group_new()
    _ = audio.group_volume(effects, 0.8)

    engine, _ = audio.load_wav(engine_wav, engine_len)
    _ = audio.set_group(engine, effects)
    _ = audio.looping(engine, true)
    _ = audio.play(engine)

    // Each tick, from the listener's frame:
    _ = audio.pan_ms(engine, -0.3, 16)  // a little to the left, over the tick
    _ = audio.pitch(engine, 1.2)     // revving

    audio.unload(engine)
    audio.group_free(effects)
    audio.close()
}
```

`load_wav` decodes as the mixer pulls, so a long track costs its encoded
size and needs no separate streaming path. For audio that does not exist yet
(a procedural wind, a decoder of your own) `stream_open` makes a **queue
source**: a bounded ring the program `stream_push`es PCM into while it plays.
An empty ring plays silence and counts an underrun (`stream_underruns`)
rather than ending the sound.

When the program can make the frames on demand (an engine note from a
waveguide at the car's revs, wind, any synthesis), `generator_open` makes a
**generator** (#4074): a stream whose ring a closure fills as the mix needs
it, so the game's own thread no longer makes the sound frame by frame.
`fill` never runs on the mixer's thread, which must not wait or allocate
(docs/cross-references/audio.md §6): on a device engine a worker the runtime
owns calls it, woken by the mix when the ring is half empty, and on a
headless engine `render` calls it before each part of the mix, so a test
holds it to numbers. Its parameters reach it through the program's own
atomics.

```aether,fragment
import std.audio
import std.math
import std.sync

// rev: an atomic cell the game thread sets; phase: the waveform's state.
engine, _ = audio.generator_open(48000, 1, |st: ptr, out: ptr, frames: int| {
    o = out as f32[]
    hz = (sync.atomic_load(rev) as float) / 60.0 * 4.0   // four cylinders
    i = 0
    while i < frames {
        o[i] = (0.3 * math.sin(next_phase(st, hz))) as f32
        i = i + 1
    }
}, phase)
_ = audio.play(engine)
```

What `fill` made is heard after it has crossed the ring, so a control is heard
late by what stands there. `generator_open` takes the ring's length as its last
argument, `ring_frames` (#4301); 0, the default, is a tenth of a second and at
least 4096 frames. Measured on Windows at 44,100 Hz with the device's usual
10 ms period, nothing else heard, 6 seconds each:

| `ring_frames` | frames standing | mean | silent frames |
| --- | --- | --- | --- |
| 0 (4410) | 2490 to 4410 | 78 ms | 0 |
| 2048 | 1088 to 2048 | 35 ms | 0 |
| 1024 | 544 to 1024 | 23 ms | 0 |

The device's own buffer comes on top. The least is two passes of the device:
1024 frames at 10 ms, more where its period is longer. A shorter ring asked for
is made that long, and `stream_capacity` reads the length given. The shorter it
is, the sooner it runs dry when the machine holds the worker up
(`stream_underruns` counts it), and a pitch above 1.0 plays it sooner still:
2048 is a good first choice for a game.

## One source heard twice: twins

`twin(src)` makes a second source that plays what `src` is playing, from the
same sample on, with a volume, fade, pan, pitch, filter, taps and group of
its own (#4220). It is how one source is heard from two places at once: a
cut between two cameras mixed over half a second, or two players on one
screen.

```aether,fragment
// The camera cuts. Each source is heard from the new place through a twin
// while the old one fades.
new, _ = audio.twin(engine)
_ = audio.pan(new, 0.6)
_ = audio.pitch(new, 0.97)
_ = audio.fade_ms(new, 0.0, 1.0, 500)
_ = audio.play(new)
_ = audio.fade_ms(engine, -1.0, 0.0, 500)
// Half a second later:
audio.unload(engine)
```

A twin is made stopped, and takes its place when it is played, at the next
mix: with both at volume 0.5 the mix is what `src` alone at 1.0 gives, to
the sample. It starts with `src`'s pitch and looping, and the rest as a new
source has it. Until it is played, `position_ms` and `stream_queued` say
where `src` is; a `seek_ms` or a `stop` gives it a place of its own instead.
From there the two are apart, and either can be unloaded first.

- **Loaded sources** share the bytes given to `load_wav` or `load_pcm`,
  freed with the last of them.
- **Streams** share one queue. A frame's room is free once every one of them
  has played it, so `stream_push`, to any of them, takes what the one
  furthest behind has room for. `stream_queued` and `stream_underruns` are
  each one's own.
- **Generators** share the frames `fill` makes, so it still runs once a
  frame. They are kept while the two are up to 10 seconds apart.

A paused twin of a stream or a generator holds the frames it has yet to
play, and the other runs dry after a queue's length (10 seconds for a
generator): unload the one you are done with.

`std/audio/test_audio_twin.ae` holds each kind of source, under both
resamplers, against the same source played alone, sample by sample.

## Holding a mix to numbers

`open_headless(rate, channels)` opens an engine with no device and no mixer
thread: nothing advances until `render(frames)` pulls frames through the
mixer, so a test's numbers follow from the calls it made, the way a
renderer's pixels do. After a render, `rendered_peak(channel)` and
`rendered_sample(frame, channel)` read the block back, and per source the
last applied `get_volume`, `get_pan`, `get_pitch` and the `played_frames`
are all readable.

```aether,fragment
_ = audio.open_headless(8000, 2)
src, _ = audio.load_pcm(pcm, n, 8000, 1, audio.FORMAT_S16) // constant 0.125
_ = audio.play(src)
_ = audio.render(1000)
// a mono source at pan 0 sits at cos(pi/4) in each ear
assert near(audio.rendered_peak(0), 0.125 * 0.7071)
assert audio.played_frames(src) == 1000
```

The sound reads its source a block (512 frames) ahead of the output, so
`position_ms` and `stream_queued` can lead what has been rendered by up to
a block; `played_frames` is exact.

## Keeping the mix under full scale

Twenty sources at a sensible level each can still sum past full scale, and
past 1.0 a device clips. `set_limiter(ceiling_db, release_ms)` turns on a
look-ahead peak limiter on the engine's final mix, after every group and
source: no sample leaves above the ceiling, however much the sources sum
to. It is off until called, on `open` and `open_headless` engines alike.

```aether,fragment
_ = audio.open()
_ = audio.set_limiter(-0.3, 50.0)   // ceiling -0.3 dBFS, 50 ms release
```

- **How it limits.** It looks 5 ms ahead and ramps the gain down over those
  5 ms, so a peak is met at the ceiling rather than clipped. The gain is
  taken from the loudest channel and applied to all of them, so the stereo
  image holds.
- **No pumping.** After a peak the gain holds for 50 ms before it recovers,
  so a steady loud tone down to 20 Hz gets a steady gain, not one that
  rises and falls with each cycle. It then recovers with the time constant
  `release_ms` (1 to 5000).
- **Transparent below the ceiling.** A mix that never reaches the ceiling
  comes out bit-identical, only later.
- **Latency.** While it is on, the output is `limiter_latency_frames()`
  frames late: 5 ms, 240 frames at 48 kHz. Turning it on or off while
  sources play shifts the output by that much at once, so set it before
  playback. `limiter_off()` turns it off.

`ceiling_db` is in [-60, 0]; a value out of range, or no open engine,
returns false with `last_error`. `std/audio/test_audio_limiter.ae` holds it
to these numbers on a headless engine.

## Resampling: rate, pitch and Doppler

A source made at another rate than the engine's, a `pitch`, and a Doppler
shift all read the source between its samples. Two resamplers do it,
chosen for the whole engine before it opens:

```aether,fragment
_ = audio.set_resampler(audio.RESAMPLER_SINC)
_ = audio.open()
```

- **`RESAMPLER_LINEAR`** (the default) draws a straight line between two
  samples. It is cheap, but its response is sinc squared: a 15 kHz tone
  from a 44.1 kHz source plays 3.4 dB down, and under a pitch of 1.125
  (a car at about 40 m/s coming closer) 2.9 dB down. What it cuts it also
  folds back: 20 kHz read at a pitch of 1.5 leaves an 18 kHz image only
  4 dB under the source.
- **`RESAMPLER_SINC`** reads through a band-limited windowed sinc
  (Smith's bandlimited interpolation, a Kaiser window, 16 zero crossings a
  side). The top stays within 0.1 dB to 15 kHz, from a 44.1 kHz source
  and under a pitch. When the pitch rises the kernel widens by the pitch,
  so its cutoff is the output's Nyquist: the 18 kHz image above is 88 dB
  down. A tone just past Nyquist (25 kHz, read from 20 kHz at 1.25) folds
  partly, 12 dB down, into the top kHz above 20 kHz.
- **A source at the engine's rate and a pitch of 1** passes unchanged
  either way. The sinc plays it on time; the linear resampler one frame
  late.
- **A pitch is played to the nearest millionth**, times the source's rate
  over the engine's, by both. Before #4266 it was the thousandth below: at
  a pitch of 0.1 a glide moved in steps of 1 %, and a 44.1 kHz source in a
  48 kHz mix played 0.08 % flat once its pitch had been set.
- **Cost.** The sinc reads 32 source frames for each frame it makes at a
  pitch of 1 or below, and more as the pitch rises (64 at 2, up to 256 at
  8; above 8 it keeps the cutoff of 8). A source at the engine's rate and a
  pitch of exactly 1 is copied. One mono source in the mix of a headless
  48 kHz engine, in ns a frame on an i7-13700K:

  | pitch | linear | sinc | sinc before #4265 |
  | --- | --- | --- | --- |
  | 0.7 | 8 | 22 | 87 |
  | 1 | 7 | 9 | 81 |
  | 1.01 | 8 | 40 | 88 |
  | 2 | 12 | 57 | 184 |
  | 4 | 15 | 91 | 344 |
  | 8 | 29 | 154 | 658 |

An engine that is open refuses `set_resampler` (each source takes the
engine's resampler when it is made), as does a kind that is not one of the
two; both return false with `last_error`. `resampler()` reads back the one
set. `std/audio/test_audio_resample.ae` holds both to these numbers on a
headless engine.

## A source's acoustics: filters and delayed taps

What a game needs to place a sound in a scene, per source, mixed on the
engine's own thread (#4082):

- **Two filter stages** on the source itself, for air absorption by
  distance, fitted onto a low-pass and a high-shelf.
- **Up to four taps**: copies of the filtered source heard later, each with
  a gain, a pan and a filter of its own. One tap is one first reflection
  off a large face of the scene, as an image source: delayed by the extra
  path over the speed of sound, filtered by what the face absorbs.

```aether,fragment
// Air absorption 40 m away: highs drop, a little low-pass on top.
_ = audio.filter(src, 0, audio.FILTER_HIGH_SHELF, 4000.0, 0.7071, -9.0)
_ = audio.filter(src, 1, audio.FILTER_LOW_PASS, 12000.0, 0.7071, 0.0)

// A wall 17 m further along the reflected path: 50 ms later, from the left,
// at half the level, its highs absorbed.
_ = audio.tap(src, 0, 50.0, 0.5, -0.8)
_ = audio.tap_filter(src, 0, audio.FILTER_LOW_PASS, 3000.0, 0.7071, 0.0)
```

`filter(src, stage, kind, hz, q, gain_db)` sets stage 0 or 1:
`FILTER_LOW_PASS`, `FILTER_HIGH_PASS`, `FILTER_HIGH_SHELF` (`gain_db` in
[-96, 24] above `hz`) or `FILTER_OFF`. `hz` is in (0, sample_rate / 2) and `q` above 0 (0.7071 is a
Butterworth low-pass and a shelf with no bump). `tap(src, index, delay_ms,
gain, pan)` sets tap 0 to 3: `delay_ms` in [0, 2000], any finite `gain` (a
negative one inverts the copy; 0 fades it out and turns it off), `pan` in
[-1, 1] with the equal-power law of `pan`. `tap_filter` sets a tap's one
stage as `filter` sets a source's. A refused setting returns false with
`last_error`.

`group_filter(group, stage, kind, hz, q, gain_db)` is the same two stages on
everything routed through a group, after the group's volume (#3816): the
world heard from under water is one call, and its cutoff can follow the
listener as they go down.

```aether,fragment
_ = audio.group_filter(world, 0, audio.FILTER_LOW_PASS, 600.0, 0.7071, 0.0)
// Up again:
_ = audio.group_filter(world, 0, audio.FILTER_OFF, 0.0, 0.0, 0.0)
```

`tap_diffusion(src, index, amount)` spreads a tap's copy in time, from 0
(the exact copy, the default) to 1 (#4263). A tap is its source again, so
one that is about as strong and a few milliseconds late makes a comb with
it, even hollows that sweep as either moves, heard as a flanger. A real
wall scatters part of what it sends back.

```aether,fragment
_ = audio.tap(src, 0, 1.5, 0.97, -0.3)   // the road, half a metre below
_ = audio.tap_diffusion(src, 0, 0.5)
```

The copy goes through four short all-passes (Schroeder's, 0.7 to 3.1 ms at
an amount of 1) before the tap's filter, so it stays as strong at every
frequency: within 0.001 dB, by test. It starts at the tap's delay, and its
middle comes about 7 ms times `amount` later. The comb of a source and its
tap at 0.97 of it, as the ripple of the level from 1 to 8 kHz over 250 Hz
bands, in dB rms:

| the tap's delay | exact | 0.5 | 1 |
| --- | --- | --- | --- |
| 0.5 ms | 5.0 | 1.1 | 0.6 |
| 1.5 ms | 3.0 | 0.5 | 0.5 |
| 2.5 ms | 1.5 | 0.5 | 0.4 |

Each tap of each source spreads in a way of its own, so reflections do not
comb each other; a twin's taps spread as those of the source it was made
from. Move the amount a little at a time while it is heard: from 0 to 1 in
one call bends the copy for 50 ms, and a steady tone swells by up to 6 dB.

- **Every setting glides** to its new value over 50 ms on the mixer's
  side, so a source moved every frame changes smoothly. A tap's delay moved
  each frame moves at a steady speed, which is the Doppler shift of a
  moving image source. Repeating a target leaves its glide on schedule.
  For example, a gain set to zero reaches silence in 50 ms even if the
  delay and pan keep changing. A silent tap takes a new delay at once.
- **The filters are the RBJ cookbook's magnitudes** (Robert
  Bristow-Johnson's "Audio EQ Cookbook"), computed as a linear trapezoidal
  state-variable filter (Andrew Simper, Cytomic). It has the same response
  as the cookbook's biquad, and its coefficients can glide without the
  biquad's overshoot: swept from 8 kHz to 300 Hz in one step, a low-pass
  moves its output no more from one sample to the next than the filtered
  sine does (the biquad, gliding the same way, rang to 1.6 times that).
- **A tap reads the source after its volume, fade and filter stages**, as
  one channel (a stereo source's mean), and is summed with the source into
  its group. A delay that is a whole number of frames is exact; between
  frames it is read with a cubic (Catmull-Rom) interpolation.
- **The tail.** After `stop`, a pause or the source's end, its taps keep
  sounding until the longest delay has drained. `is_sounding(src)` stays
  true until then, while `is_playing` says false as before. `unload` ends
  it at once. A source with filters and no taps is silent within one mixer
  block of its stop.
- **Off is exact.** A source never given a filter or a tap mixes exactly as
  it did before #4082, and so does one whose filters and taps were all
  turned off again: it runs the same code.
- **Memory.** The first tap gives the source a 2 s delay line at the
  engine's rate, 384 KB at 48 kHz, freed by `unload`. Filters alone take
  4.6 KB. The first amount of diffusion above 0 adds 9 KB.
- **Threads.** A setting reaches the mixer through a triple buffer: the
  call never waits on the mix, and the mix never waits on a call.

Cost per source per frame on the mixer's thread, 32 mono sources at 48 kHz
for 10 s on a headless engine (`-O2`, Windows/MinGW, i7-13700K, best of
three):

| Source | ns per frame |
| --- | --- |
| plain | 4.1 |
| plain, its pan gliding | 6.0 |
| two filter stages | 9.0 |
| two filter stages and four filtered taps | 39 |
| each tap that diffuses, beside that | 6 |

`std/audio/test_audio_fx.ae` holds all of this to numbers: the RBJ
magnitudes at four frequencies, a group's, the exact and fractional delays,
the glides, the tail and off being exact. `std/audio/test_audio_diffusion.ae`
does the same for the diffusion.

## Recording, and lining it up with what played

`capture_open(id, rate, frames)` opens an input beside the engine: its
thread puts what the microphone hears on a ring of `frames`, and
`capture_read(c, out, n)` takes up to `n` frames off it, interleaved, into a
`float[]`. A program too slow for the ring loses what there was no room for,
never blocks the device, and is told by `capture_overruns(c)`.
`capture_devices()` lists the inputs, `"id\tname"` to a line, the system's
choice first; `""` opens that one.

To know what was playing as each recorded frame was heard, ask both clocks
at the same instant: `capture_taken_at(c, ns)` is the frame the microphone
had heard at `ns` (by `os.now_monotonic_ns`), and `stream_heard_at(s, ns)`
the stream's frame leaving the speakers then.

`set_period(ms)` says how many milliseconds the device asks for at a time
(1 to 200, default 10), before `open`: a short period is heard sooner and
runs dry sooner. `period()` reads it back.

`std/audio/test_audio_capture.ae` and `test_audio_period.ae` cover these; the
loopback part (playing and recording the same thing) runs with
`AETHER_TEST_LOOPBACK=1` on a machine whose default input hears its output.

## Exports

`open`, `open_headless`, `close`, `is_null_backend`, `is_headless`,
`load_wav`, `load_pcm`, `unload`, `play`, `pause`, `stop`, `is_playing`,
`volume`, `get_volume`, `pan`, `pan_ms`, `get_pan`, `pitch`, `get_pitch`, `looping`,
`is_looping`, `fade_ms`, `played_frames`, `seek_ms`, `position_ms`,
`duration_ms`, `channels`, `sample_rate`, `group_new`, `group_free`,
`group_volume`, `group_get_volume`, `group_filter`, `set_group`, `twin`, `stream_open`,
`stream_push`, `stream_queued`, `stream_capacity`, `stream_underruns`,
`generator_open`, `is_generator`, `render`, `rendered_peak`,
`rendered_sample`, `set_limiter`, `limiter_off`, `limiter_latency_frames`,
`set_resampler`, `resampler`, `filter`, `tap`, `tap_filter`, `tap_diffusion`, `is_sounding`,
`stream_heard_at`, `capture_devices`, `capture_open`, `capture_close`,
`capture_channels`, `capture_available`, `capture_read`, `capture_taken_at`,
`capture_overruns`, `set_period`, `period`, `last_error`, and the `FORMAT_*`, `RESAMPLER_*` and `FILTER_*` constants.
