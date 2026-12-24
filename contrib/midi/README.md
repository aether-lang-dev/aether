# contrib.midi

What is played on the MIDI keyboards plugged in: the inputs there are, and
each message with the time it came.

```aether,fragment
import contrib.midi

why = midi.open("My app")          // "" or why there is no MIDI
n = midi.scan()                    // the inputs there are now
println(midi.port_name(0))         // as a person sees it; port_id(i) lasts
midi.listen(0, true)
got, msg, ns, from = midi.take()   // the oldest message not taken
if got && midi.is_on(msg) {
    println("note ${midi.note_of(msg)} at ${ns}")
}
midi.close()
```

A message is `status | first << 8 | second << 16`, as on the wire: a note on
is `0x9n`, off `0x8n` (or an on with no velocity), a controller `0xBn`. Each
carries the time it came by `os.now_monotonic_ns`, however late it is taken,
so a program that looks every 20 ms still knows to the millisecond when a key
went down. `dropped()` counts messages lost because nobody took them.

Linux only, through the ALSA sequencer: `libasound` is loaded when it is
there (set `AETHER_MIDI_LIB` to load another), so building needs nothing.
Anywhere else, and on a Linux with no sequencer, there are no inputs and
`open` says why.

`test_midi.ae` checks a machine with no sequencer. With `fake_seq.c`, a
stand-in for the sequencer with two keyboards fed from a fifo, it checks the
inputs and the messages too: `tests/integration/contrib_midi` builds it and
runs both.

Contributed with the Slint DAW port; not part of `libaether.a`, like the rest
of `contrib/`.
