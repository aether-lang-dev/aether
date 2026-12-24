#!/bin/sh
# contrib.midi against fake_seq.c, a stand-in for ALSA's sequencer with two
# keyboards fed from a fifo, so the inputs, the messages and their times are
# checked on a machine with no MIDI hardware. Linux only (the ALSA backend);
# elsewhere the module has no inputs, which test_midi.ae checks unaided.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ "$(uname -s)" != "Linux" ]; then
    echo "  [SKIP] contrib_midi: the ALSA backend is Linux's"
    exit 0
fi
if [ ! -x "$AE" ]; then
    echo "  [SKIP] contrib_midi: ae not built"
    exit 0
fi
CC="${CC:-cc}"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
if ! "$CC" -shared -fPIC "$ROOT/contrib/midi/fake_seq.c" -o "$tmp/fake_seq.so" 2> "$tmp/cc.log"; then
    echo "  [FAIL] contrib_midi: fake_seq.c does not build"
    tail -5 "$tmp/cc.log" | sed 's/^/        /'
    exit 1
fi
mkfifo "$tmp/keys" || { echo "  [SKIP] contrib_midi: no mkfifo"; exit 0; }

fail=0
out="$(cd "$ROOT" && AETHER_HOME="$ROOT" "$AE" run contrib/midi/test_midi.ae 2>&1)"
if ! printf '%s' "$out" | grep -q "1 passing"; then
    echo "  [FAIL] contrib_midi: without a sequencer"
    printf '%s\n' "$out" | tail -8 | sed 's/^/        /'
    fail=1
fi
out="$(cd "$ROOT" && AETHER_HOME="$ROOT" AETHER_MIDI_LIB="$tmp/fake_seq.so" FAKE_MIDI="$tmp/keys" \
       timeout 120 "$AE" run contrib/midi/test_midi.ae 2>&1)"
if ! printf '%s' "$out" | grep -q "3 passing" || printf '%s' "$out" | grep -q "failing"; then
    echo "  [FAIL] contrib_midi: with the fake keyboards"
    printf '%s\n' "$out" | tail -12 | sed 's/^/        /'
    fail=1
fi
if [ "$fail" = 0 ]; then
    echo "  [PASS] contrib_midi: no sequencer, and two fake keyboards heard with their times"
fi
exit $fail
