#!/bin/sh
# #3931: messages from the main thread, with every thread of the program on
# one CPU, are not held up by threads that cannot make progress.
#
# A program has a core per CPU it finds and its main thread besides. A core
# with nothing to do spun 2 ms before it parked, never giving up the CPU, so
# wherever there were more threads with work than CPUs (4 cores and the main
# thread on a 4-CPU runner, or a program confined to fewer CPUs than it
# found) the main thread, or the core whose queue it was waiting to fill,
# waited out that spin at every batch: fork-join ran 1.69M messages a second
# on the cross-language suite's runner. On one CPU 200000 messages took 3.8 s
# on a Windows desktop; the spin now yields the processor, and they take
# about 20 ms there. The bound is 1 s, for the best of up to three runs: on a
# shared runner one run can lose the CPU to the tests beside it (under TSan,
# 1048 ms, 2026-12-24), and the fault this is for was every run.
#
# stream.ae sends 1000000 messages to one actor, whose core shares the CPU
# with the main thread: the suite's counting when the main thread lands on
# the counter's CPU. The idle core yielded only after 1024 passes, longer
# than the gaps between the main thread's batches, and the main thread
# waiting on the full channel yielded every 1000 looks, so the two handed
# the CPU over about once per channel's worth of messages. It is held to
# 3 times the same stream on the process's CPUs.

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

# build PROGRAM: builds PROGRAM.ae with one_cpu.c into $TMP.
build() {
    if ! AETHER_HOME="$ROOT" "$AE" build "$SCRIPT_DIR/$1.ae" -o "$TMP/$1$EXE" \
            --extra "$SCRIPT_DIR/one_cpu.c" >"$TMP/build.log" 2>&1; then
        echo "  [FAIL] $NAME: $1.ae: build failed"
        sed 's/^/    /' "$TMP/build.log" | head -20
        exit 1
    fi
}

# run PROGRAM MESSAGES: runs it, checks its sum (0 + 1 + ... + MESSAGES-1),
# and leaves its time in ms in $ms.
run() {
    out=$($TIMEOUT "$TMP/$1$EXE" 2>&1)
    rc=$?
    case "$out" in
        skip:*) echo "  [SKIP] $NAME: ${out#skip: }"; exit 0 ;;
    esac
    want_sum=$(($2 * ($2 - 1) / 2))
    sum=$(printf '%s\n' "$out" | sed -n 's/^sum //p' | tr -d '\r')
    ms=$(printf '%s\n' "$out" | sed -n 's/^elapsed_ms //p' | tr -d '\r')
    if [ "$rc" != 0 ] || [ "$sum" != "$want_sum" ] || [ -z "$ms" ]; then
        echo "  [FAIL] $NAME: $1.ae exited $rc or delivered a wrong sum (want $want_sum)"
        printf '%s\n' "$out" | head -10 | sed 's/^/    /'
        exit 1
    fi
}

build fanout
times=""
for _ in 1 2 3; do
    run fanout 200000
    times="$times $ms"
    if [ "$ms" -lt 1000 ]; then break; fi
done
if [ "$ms" -ge 1000 ]; then
    echo "  [FAIL] $NAME: 200000 messages on one CPU took$times ms (bound 1000, best of three): idle cores held the CPU"
    exit 1
fi
echo "  [PASS] $NAME: 200000 messages fanned out on one CPU in $ms ms"

# The stream on one CPU against the same stream on the process's CPUs: a
# ratio, so a slow runner moves both. On a Windows desktop 1000000 messages
# took 119 ms on one CPU and 16 to 20 ms on its CPUs before, 20 ms on one
# CPU after. The bound is 3 times, plus 20 ms for a run short enough that a
# timer tick or a page fault is a large part of it. Each side is the best of
# three runs: on a shared CI runner one run can lose the CPU for tens of ms
# to something else (Windows, 278 ms against 80, 2026-12-05), and the fault
# this is for was every run, 6 times and more.
build stream
best() {
    b=""
    for _ in 1 2 3; do
        run stream 1000000
        if [ -z "$b" ] || [ "$ms" -lt "$b" ]; then b=$ms; fi
    done
    ms=$b
}
best
one=$ms
STREAM_ANY_CPU=1
export STREAM_ANY_CPU
best
any=$ms
unset STREAM_ANY_CPU
if [ "$one" -gt $((any * 3 + 20)) ]; then
    echo "  [FAIL] $NAME: 1000000 messages to one actor took $one ms on one CPU against $any ms on the process's CPUs (bound 3x + 20 ms): the threads sharing the CPU held it"
    exit 1
fi
echo "  [PASS] $NAME: 1000000 messages to one actor on one CPU in $one ms ($any ms on the process's CPUs)"
exit 0
