#!/bin/sh
# tests/run_macos_leaks.sh — macOS leaks(1) gate for the memory-
# ownership regression suite (#468).
#
# Why this exists: macOS has no working leak sanitizer. Apple's
# bundled clang ships ASan WITHOUT LeakSanitizer, and upstream LLVM's
# LSan hangs on Apple Silicon (sanitizers#1026, LLVM discourse 73148).
# Linux CI gets leak coverage from Valgrind (`make test-valgrind`) and
# ASan-with-LSan; macOS got nothing — which is exactly how the #471
# CI failures slipped past local macOS runs. Apple's `leaks(1)` tool
# is the one detector that works here: it inspects the heap at exit
# with no rebuild and no sanitizer flag.
#
# Scope: the FULL tests/regression suite. Every regression program is
# built with `ae build` (release -O2) and run under
# `MallocStackLogging=1 leaks --atExit`; a non-zero leak count fails the
# gate. One audited side-list qualifies this:
#
#   tests/leaks_exclude.txt  — programs leaks(1) cannot run (they fork
#                              child processes; leaks --atExit hangs).
#                              Leak-checked on Linux CI instead.
#
# MallocStackLogging adds ~10x runtime, so the full sweep is slower than
# the old curated subset — but it is the only way a new leak in an
# un-curated program fails locally rather than slipping to CI. The
# programs are checked side by side, one per core (LEAKS_JOBS to choose),
# which is what keeps the sweep inside CI's time cap as the suite grows.
#
# Skips cleanly (exit 0) on non-Darwin hosts.

# NOTE: deliberately no `set -e`. Every build / leaks invocation has its
# exit code captured and handled explicitly below, and leaks(1) itself
# exits non-zero whenever it reports leaks, which this gate reports with
# the allocation stacks rather than stopping at the first.

if [ "$(uname -s)" != "Darwin" ]; then
    echo "[SKIP] test-macos-leaks: leaks(1) is macOS-only (Linux uses Valgrind/ASan)"
    exit 0
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
AE="$ROOT/build/ae"
REG="$ROOT/tests/regression"

if [ ! -x "$AE" ]; then
    echo "[SKIP] test-macos-leaks: build/ae not built (run: make ae)"
    exit 0
fi

EXCLUDE_FILE="$ROOT/tests/leaks_exclude.txt"

# True if $1 is listed in leaks_exclude.txt.
is_excluded() {
    [ -f "$EXCLUDE_FILE" ] || return 1
    grep -qE "^[[:space:]]*$1[[:space:]]*$" "$EXCLUDE_FILE"
}

# Per-step timeout with a PROCESS-GROUP kill so a stuck step can't hang
# the whole CI job until the 6-hour ceiling. This must kill the group,
# not just the direct child: `leaks --atExit -- prog` forks `prog`, and a
# plain `timeout`/`gtimeout` (or single-pid kill) only kills `leaks` —
# leaving `prog` orphaned and still holding the captured output open, so
# the caller hangs anyway. We fork the command into its OWN process group
# and, on timeout, `kill -KILL` the whole group (-pid), taking `leaks`
# AND `prog` down together. perl ships on every macOS runner. Exit code
# 124 == timed out. With BOUNDED_DIAG set, the command it names runs first,
# with the group's id as its last argument, while the group still runs: a
# hang is looked at before it is killed (#3202).
run_bounded() {
    _secs="$1"; shift
    perl -e '
        use POSIX ();
        my $s = shift @ARGV;
        my $pid = fork();
        if (!defined $pid) { exit 127; }
        if ($pid == 0) { POSIX::setpgid(0, 0); exec(@ARGV); exit 127; }
        my $timed_out = 0;
        local $SIG{ALRM} = sub {
            $timed_out = 1;
            system("sh", "-c", "$ENV{BOUNDED_DIAG} $pid") if $ENV{BOUNDED_DIAG};
            kill("KILL", -$pid);
        };
        alarm($s);
        waitpid($pid, 0);
        my $rc = $?;
        alarm(0);
        exit(124) if $timed_out;
        exit( ($rc & 127) ? (128 + ($rc & 127)) : ($rc >> 8) );
    ' "$_secs" "$@"
}

# Build timeout is generous (cold stdlib relink on a loaded runner);
# leaks(1) + MallocStackLogging runs ~10x slower than the bare program.
BUILD_TIMEOUT=240
LEAKS_TIMEOUT=120

# Build and leak-check one regression program. Prints its progress line at
# once and its verdict as one block when done, and leaves a marker in
# $tmpdir -- pass_<t>, fail_<t> or skip_<t> -- for the parent to count.
check_one() {
    t="$1"
    src="$REG/$t.ae"
    if [ ! -f "$src" ]; then
        echo "  [MISS] $t.ae not found — skipping"
        return
    fi
    if is_excluded "$t"; then
        echo "  [SKIP] $t: excluded (forks subprocesses — leak-checked on Linux CI)"
        : >"$tmpdir/skip_$t"
        return
    fi
    bin="$tmpdir/$t"
    report="$tmpdir/report_$t"
    # Newline-terminated progress line (NOT \r) so it flushes and is
    # visible in the non-TTY CI log — every test in flight is named, so a
    # slow/stuck step is obvious from the live output.
    echo "  [ .. ] $t: build + leak-check ..."
    run_bounded "$BUILD_TIMEOUT" "$AE" build "$src" -o "$bin" >"$tmpdir/build_$t.log" 2>&1
    brc=$?
    if [ "$brc" -eq 124 ]; then
        echo "  [FAIL] $t: build TIMED OUT (>${BUILD_TIMEOUT}s)"
        : >"$tmpdir/fail_$t"
        return
    elif [ "$brc" -ne 0 ]; then
        {
            echo "  [FAIL] $t: build failed"
            sed 's/^/      /' "$tmpdir/build_$t.log" | tail -10
        } >"$report"
        cat "$report"
        : >"$tmpdir/fail_$t"
        return
    fi
    # Capture via a FILE, not a `$(...)` pipe: with a pipe, a leaks(1) run
    # whose target program doesn't exit would orphan the program holding
    # the pipe's write end, and the command substitution would block even
    # after run_bounded kills the process group. A file has no such reader
    # dependency — the shell waits only for run_bounded.
    lk_out="$tmpdir/leaks_$t.out"
    diag_out="$tmpdir/diag_$t.out"
    MallocStackLogging=1 BOUNDED_DIAG="sh '$0' --diag '$diag_out' '$bin'" \
        run_bounded "$LEAKS_TIMEOUT" leaks --atExit -- "$bin" >"$lk_out" 2>&1
    lrc=$?
    if [ "$lrc" -eq 124 ]; then
        # Where it stopped: the output so far, and the processes and stacks
        # --diag took before the kill (#3202), so a hang names its cause
        # rather than only its time.
        {
            echo "  [FAIL] $t: leaks(1) TIMED OUT (>${LEAKS_TIMEOUT}s) — program did not exit"
            echo "      output so far:"
            tail -20 "$lk_out" | sed 's/^/        /'
            [ -f "$diag_out" ] && head -200 "$diag_out" | sed 's/^/      /'
        } >"$report"
        cat "$report"
        # `leaks` runs the target in its own process group, so the
        # run_bounded group-kill above won't reach an orphaned target —
        # reap it by path so a stuck program can't accumulate across the
        # run. (Harmless if already gone.)
        # kill-ok: macOS only, and the target is no job of this shell
        pkill -9 -f "$bin" 2>/dev/null || true
        : >"$tmpdir/fail_$t"
        return
    fi
    # `leaks` prints "Process N: K leaks for B total leaked bytes."
    # A failed tool, missing summary or second summary is not a clean run.
    count="$(sed -nE 's/^Process [0-9]+: ([0-9]+) leaks? for [0-9]+ total leaked bytes?.*/\1/p' "$lk_out")"
    case "$count" in
        ''|*[!0-9]*)
            echo "  [FAIL] $t: missing or ambiguous leaks summary (exit $lrc)"
            tail -20 "$lk_out"
            : >"$tmpdir/fail_$t"
            return ;;
    esac
    if [ "$count" = 0 ] && [ "$lrc" -ne 0 ]; then
        echo "  [FAIL] $t: leaks exited $lrc"
        tail -20 "$lk_out"
        : >"$tmpdir/fail_$t"
    elif [ "$count" = 0 ]; then
        echo "  [PASS] $t: 0 leaks"
        : >"$tmpdir/pass_$t"
    else
        {
            echo "  [FAIL] $t: $count leaks"
            grep -E "leaks? for" "$lk_out" | head -1 | sed 's/^/      /'
            # Each leak's allocation stack, as MallocStackLogging recorded
            # it, so the report names the code that allocated the block,
            # not only the allocator it went through.
            awk '/^STACK OF /{show=1} show{print} /^$/{show=0}' "$lk_out" |
                head -80 | sed 's/^/      /'
        } >"$report"
        cat "$report"
        : >"$tmpdir/fail_$t"
    fi
    rm -f "$bin" "$lk_out" "$tmpdir/build_$t.log"
}

# What a timed-out leaks(1) run was doing, taken by run_bounded before it
# kills the run: `--diag OUT BIN PGID` writes to OUT every process of the
# run's group or running BIN (leaks itself, the program, the copies of
# itself a program spawns), each with a sample(1) of its stacks.
if [ "${1:-}" = "--diag" ]; then
    out="$2"; bin="$3"; pgid="$4"
    unset MallocStackLogging
    pids="$(ps -A -o pid=,pgid=,command= |
        awk -v g="$pgid" -v b="$bin" '($2 == g || index($0, b)) && !/--diag/ { print $1 }')"
    {
        echo "processes (pid ppid pgid stat elapsed command):"
        for pid in $pids; do
            ps -o pid=,ppid=,pgid=,stat=,etime=,command= -p "$pid" 2>/dev/null | sed 's/^/  /'
        done
        for pid in $pids; do
            echo "stacks of $pid:"
            sample "$pid" 1 2>&1 | sed -n '/^Call graph:/,/^Total number in stack/p' |
                head -80 | sed 's/^/  /'
        done
    } >"$out" 2>&1
    exit 0
fi

# A worker: `run_macos_leaks.sh --one TEST TMPDIR`, one per program, run
# by the fan-out below.
if [ "${1:-}" = "--one" ]; then
    tmpdir="$3"
    check_one "$2"
    exit 0
fi

echo "=================================================="
echo "macOS leaks(1) gate — full regression suite"
echo "=================================================="

tmpdir="$(mktemp -d)" || exit 2
trap 'rm -rf "$tmpdir"' EXIT

# Select the shard once in the parent. Doing this before --one made
# every worker rescan the suite and launch one basename per source.
for f in "$REG"/test_*.ae; do
    [ -f "$f" ] || exit 2
    name=${f##*/}
    printf '%s\n' "${name%.ae}" || exit 2
done > "$tmpdir/all" || exit 2
# Keep the tie order identical even when the two hosts collate digits
# and underscores differently.
LC_ALL=C sort "$tmpdir/all" > "$tmpdir/sorted" || exit 2
sh "$ROOT/tests/scripts/sweep_shard.sh" < "$tmpdir/sorted" > "$tmpdir/list" || exit 2
expected=$(wc -l < "$tmpdir/list") || exit 2
[ "$expected" -gt 0 ] || { echo "[FAIL] empty leak shard"; exit 2; }

# The programs are independent, so they are checked side by side, one per
# core: the suite is several hundred programs and leaks(1) with
# MallocStackLogging is ~10x the bare run, so one at a time outgrows the
# step's time cap as the suite grows. LEAKS_JOBS overrides the count.
jobs="${LEAKS_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 2)}"
echo "$expected programs, $jobs at a time"
xargs -P "$jobs" -I{} sh "$0" --one {} "$tmpdir" < "$tmpdir/list" || exit 2

covered=$(ls "$tmpdir" | grep -c -E '^pass_|^fail_')
excluded=$(ls "$tmpdir" | grep -c '^skip_')
fails=$(ls "$tmpdir" | grep -c '^fail_')

echo "--------------------------------------------------"
echo "covered $covered programs, $excluded excluded, $fails failed"
if [ "$((covered + excluded))" -ne "$expected" ]; then
    echo "[FAIL] incomplete macOS leak sweep (expected $expected verdicts)"
    exit 1
fi
if [ "$fails" -ne 0 ]; then
    echo "FAIL: macOS leaks gate failed:"
    ls "$tmpdir" | sed -n 's/^fail_/  /p'
    exit 1
fi
echo "PASS: macOS leaks gate clean"
