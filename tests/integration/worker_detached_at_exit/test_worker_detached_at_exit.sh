#!/bin/sh
# A run_detached job still inside its job at exit keeps its thread's node
# referenced (#3989).
#
# std.worker's exit handler joins its own threads that have finished and
# detaches those still inside their jobs, which end with the process. It
# then cleared the list, so a detached thread that went on to finish left
# its node and its job referenced by nothing: macOS leaks(1) reported them
# as a root leak from own_spawn's calloc (ae3d's test_particles). shim.c
# holds the job until that handler has run, lets it finish, and asks
# std.worker how many detached nodes it still holds: one. Where the
# toolchain has ASan, the probe also runs under LeakSanitizer, which
# reports the node and job as leaked if nothing holds them.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] worker_detached_at_exit: $AE not built"
    exit 0
fi

tmpdir="$(mktemp -d)"
trap 'rm -rf "$tmpdir"' EXIT
cd "$SCRIPT_DIR" || exit 1

fail=0
check_log() {  # label, exit code
    if [ "$2" -ne 0 ] || ! grep -q "^started" "$tmpdir/run.log" ||
       ! grep -q "^job_back=1 detached=1" "$tmpdir/run.log"; then
        echo "  [FAIL] worker_detached_at_exit: $1 (exit $2)"
        sed 's/^/    /' "$tmpdir/run.log" | head -30
        fail=1
    fi
}

if ! AETHER_HOME="$ROOT" "$AE" build probe.ae -o "$tmpdir/probe" --extra shim.c \
        >"$tmpdir/build.log" 2>&1; then
    echo "  [FAIL] worker_detached_at_exit: build failed"
    sed 's/^/    /' "$tmpdir/build.log" | head -15
    exit 1
fi
"$tmpdir/probe" >"$tmpdir/run.log" 2>&1
check_log "the detached thread's node is not held" $?

# Under LeakSanitizer, where the toolchain has it: a node or job nothing
# references is a reported leak and exit 23. MinGW cannot link ASan, and
# Apple's clang has ASan without LeakSanitizer; both skip this half.
if AETHER_HOME="$ROOT" AETHER_CFLAGS_EXTRA="-fsanitize=address -g" \
       AETHER_LDFLAGS_EXTRA="-fsanitize=address" \
       "$AE" build probe.ae -o "$tmpdir/probe_asan" --extra shim.c \
       >"$tmpdir/build_asan.log" 2>&1; then
    ASAN_OPTIONS=detect_leaks=1:exitcode=23 "$tmpdir/probe_asan" >"$tmpdir/run.log" 2>&1
    rc=$?
    if ! grep -q "detect_leaks is not supported" "$tmpdir/run.log"; then
        check_log "LeakSanitizer reports the node or job at exit" $rc
    fi
fi

if [ "$fail" = 0 ]; then
    echo "  [PASS] worker_detached_at_exit: a thread detached at exit keeps its node referenced"
fi
exit $fail
