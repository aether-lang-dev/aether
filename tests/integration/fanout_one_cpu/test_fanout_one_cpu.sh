#!/bin/sh
# #3931: a fan-out from the main thread, with every thread of the program on
# one CPU, is not held up by idle cores.
#
# A program has a core per CPU it finds and its main thread besides. A core
# with nothing to do spun 2 ms before it parked, never giving up the CPU, so
# wherever there were more threads with work than CPUs (4 cores and the main
# thread on a 4-CPU runner, or a program confined to fewer CPUs than it
# found) the main thread, or the core whose queue it was waiting to fill,
# waited out that spin at every batch: fork-join ran 1.69M messages a second
# on the cross-language suite's runner. On one CPU 200000 messages took 3.8 s
# on a Windows desktop; the spin now yields the processor, and they take
# about 20 ms there. The bound is 1 s.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=fanout_one_cpu
EXE="${EXE_EXT:-}"
if [ -z "$EXE" ] && [ ! -x "$ROOT/build/ae" ] && [ -x "$ROOT/build/ae.exe" ]; then
    EXE=".exe"
fi
AE="$ROOT/build/ae$EXE"
[ -x "$AE" ] || { echo "  [SKIP] $NAME: build/ae not built"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT

. "$ROOT/tests/lib/sweep_timeout.sh"
sweep_timeout_bound TIMEOUT "$ROOT" 60

if ! AETHER_HOME="$ROOT" "$AE" build "$SCRIPT_DIR/fanout.ae" -o "$TMP/fanout$EXE" \
        --extra "$SCRIPT_DIR/one_cpu.c" >"$TMP/build.log" 2>&1; then
    echo "  [FAIL] $NAME: build failed"
    sed 's/^/    /' "$TMP/build.log" | head -20
    exit 1
fi

out=$($TIMEOUT "$TMP/fanout$EXE" 2>&1)
rc=$?
case "$out" in
    skip:*) echo "  [SKIP] $NAME: ${out#skip: }"; exit 0 ;;
esac
want_sum=$((200000 * 199999 / 2))
sum=$(printf '%s\n' "$out" | sed -n 's/^sum //p' | tr -d '\r')
ms=$(printf '%s\n' "$out" | sed -n 's/^elapsed_ms //p' | tr -d '\r')
if [ "$rc" != 0 ] || [ "$sum" != "$want_sum" ] || [ -z "$ms" ]; then
    echo "  [FAIL] $NAME: the run exited $rc or delivered a wrong sum (want $want_sum)"
    printf '%s\n' "$out" | head -10 | sed 's/^/    /'
    exit 1
fi
if [ "$ms" -ge 1000 ]; then
    echo "  [FAIL] $NAME: 200000 messages on one CPU took $ms ms (bound 1000): idle cores held the CPU"
    exit 1
fi
echo "  [PASS] $NAME: 200000 messages fanned out on one CPU in $ms ms"
exit 0
