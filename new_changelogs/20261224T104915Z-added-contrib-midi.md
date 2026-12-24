- **`contrib.midi`: MIDI keyboard input** through the ALSA sequencer on
  Linux (loaded at run time, so nothing to build against), with each
  message's arrival time. Elsewhere it has no inputs. `fake_seq.c` stands
  in for the sequencer in its tests.
