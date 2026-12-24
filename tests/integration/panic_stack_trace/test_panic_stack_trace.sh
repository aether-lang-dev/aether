#!/bin/sh
# Issue #347 regression: aether_panic prints a filtered stack trace
# to stderr before aborting when there's no try/catch frame. The
# trace is best-effort under -O2 (tail-call + inlining can collapse
# user frames), but the "Stack trace" header and at least one frame
# (typically `main`) must always appear; otherwise the runtime
# regressed back to the silent `panic outside any try/catch` line.
#
# Tests the codegen-side `panic("...")` path. Contract violations
# and signal-converted panics use the same fallback printer once
# they reach aether_panic, so this also exercises the runtime
# branch.

set -e

# The runtime captures a trace with backtrace() (libc, or libexecinfo opened
# when needed on FreeBSD) and CaptureStackBackTrace on Windows
# (runtime/actors/aether_panic.c). OpenBSD has no backtrace(), and NetBSD's
# libexecinfo returns no frames when it is opened with dlopen rather than
# linked: there a panic prints its reason without a trace.
case "$(uname -s 2>/dev/null)" in
    NetBSD|OpenBSD)
        echo "  [SKIP] panic_stack_trace: no stack-trace capture on $(uname -s)"
        exit 0 ;;
esac

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR" || true' EXIT

BIN="$TMPDIR/panic_program"
STDERR="$TMPDIR/stderr.log"

if ! AETHER_HOME="$ROOT" "$AE" build "$SCRIPT_DIR/panic_program.ae" -o "$BIN" >/dev/null 2>"$TMPDIR/build.log"; then
    echo "  [FAIL] ae build exited non-zero"
    cat "$TMPDIR/build.log" | head -10
    exit 1
fi

# Expected: process aborts with a non-zero exit code AND emits the
# trace markers on stderr.
if "$BIN" >/dev/null 2>"$STDERR"; then
    echo "  [FAIL] panic program returned 0 — should have aborted"
    cat "$STDERR" | head -10
    exit 1
fi

if ! grep -q "panic outside any try/catch" "$STDERR"; then
    echo "  [FAIL] missing the panic-reason line on stderr"
    cat "$STDERR" | head -10
    exit 1
fi

if ! grep -q "Stack trace" "$STDERR"; then
    echo "  [FAIL] missing 'Stack trace' header on stderr"
    cat "$STDERR" | head -10
    exit 1
fi

# At least one frame line. Frame lines are "  N: name". A regression
# that captured zero frames would still emit the header but no body,
# so we check the body explicitly.
if ! grep -qE '^  0:' "$STDERR"; then
    echo "  [FAIL] no frame entries under the trace header"
    cat "$STDERR" | head -10
    exit 1
fi

# AETHER_STACK_TRACE=0 must suppress the trace (used by tests that
# diff stderr line-for-line and don't want the noise).
SUPPRESSED="$TMPDIR/suppressed.log"
if AETHER_STACK_TRACE=0 "$BIN" >/dev/null 2>"$SUPPRESSED"; then
    echo "  [FAIL] panic program returned 0 under AETHER_STACK_TRACE=0"
    exit 1
fi

if grep -q "Stack trace" "$SUPPRESSED"; then
    echo "  [FAIL] AETHER_STACK_TRACE=0 did not suppress the trace"
    cat "$SUPPRESSED" | head -10
    exit 1
fi

# #4187: the trace names functions that have no dynamic symbol: a module's,
# static in the program, and the body of a recursive one. Not on Windows,
# whose dbghelp reads no symbols from a MinGW program.
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) ;;
    *)
        for flags in "" "--quick"; do
            # shellcheck disable=SC2086
            (cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build $flags recursive_program.ae -o "$TMPDIR/rec") \
                >"$TMPDIR/build.log" 2>&1 || {
                echo "  [FAIL] recursive_program does not build with '$flags'"
                head -10 "$TMPDIR/build.log"
                exit 1
            }
            "$TMPDIR/rec" >/dev/null 2>"$STDERR" || true
            if ! grep -qE '^  [0-9]+: descend$' "$STDERR" || grep -q "__aether_" "$STDERR"; then
                echo "  [FAIL] the recursive function is not named with '$flags'"
                head -20 "$STDERR"
                exit 1
            fi
        done
        # Unoptimised, nothing is inlined: the module's function has a frame.
        if ! grep -qE '^  [0-9]+: digger_bottom$' "$STDERR"; then
            echo "  [FAIL] a module's function is not named"
            head -20 "$STDERR"
            exit 1
        fi ;;
esac

echo "  [PASS] panic stack trace (issue #347)"
