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
ambience, voice) each with a volume of its own. A volume, a group's and a
fade's ends are linear gains of 0 or more: 1 plays a source as it is, and
over 1 amplifies, so a quiet source can be brought up (#4077). What keeps a
loud mix under full scale is the limiter (`set_limiter`), not the volumes.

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
    _ = audio.pan(engine, -0.3)      // a little to the left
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

## Exports

`open`, `open_headless`, `close`, `is_null_backend`, `is_headless`,
`load_wav`, `load_pcm`, `unload`, `play`, `pause`, `stop`, `is_playing`,
`volume`, `get_volume`, `pan`, `get_pan`, `pitch`, `get_pitch`, `looping`,
`is_looping`, `fade_ms`, `played_frames`, `seek_ms`, `position_ms`,
`duration_ms`, `channels`, `sample_rate`, `group_new`, `group_free`,
`group_volume`, `group_get_volume`, `set_group`, `stream_open`,
`stream_push`, `stream_queued`, `stream_capacity`, `stream_underruns`,
`generator_open`, `is_generator`, `render`, `rendered_peak`, `rendered_sample`, `set_limiter`, `limiter_off`,
`limiter_latency_frames`, `last_error`, and the `FORMAT_*` constants.
