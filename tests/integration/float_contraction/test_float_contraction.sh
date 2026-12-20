#!/bin/sh
# #4092: a float operation is rounded on its own whatever the C compiler and
# -O level. Clang's default contracted `a * b + c` into a fused multiply-add,
# which -O2 folded on constants, so `ae run` and `ae build` printed different
# bits; GCC contracts wherever the target has FMA. Every compile line now
# carries -ffp-contract=off, and the generated C pins it for Clang with
# #pragma STDC FP_CONTRACT OFF. math.fma is the fused result, asked for.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=float_contraction
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

EXPECTED="0.000000
0.000000
55.511151"

# One configuration: $1 a label, $2 the C compiler (empty for ae's own),
# $3 the [build] cflags (empty for none).
check() {
    dir="$WORK/$1"
    mkdir -p "$dir"
    cp "$SCRIPT_DIR/contraction.ae" "$dir/"
    if [ -n "$3" ]; then printf '[build]\ncflags = "%s"\n' "$3" > "$dir/aether.toml"; fi
    for mode in run build; do
        if [ "$mode" = run ]; then
            out="$(cd "$dir" && AE_CC="$2" "$AE" run contraction.ae 2>"$dir/$mode.log")" \
                || fail "$1: ae run" "$dir/$mode.log"
        else
            (cd "$dir" && AE_CC="$2" "$AE" build contraction.ae -o app >"$dir/$mode.log" 2>&1) \
                || fail "$1: ae build" "$dir/$mode.log"
            out="$(cd "$dir" && ./app)" || fail "$1: the built program failed"
        fi
        out="$(printf '%s' "$out" | tr -d '\r')"
        [ "$out" = "$EXPECTED" ] || fail "$1: ae $mode printed
$out
expected
$EXPECTED"
    done
}

check default "" ""

# A target with FMA, where a contracting compiler emits the instruction.
# aarch64 always has it; x86_64 only from Haswell, so -mfma only where the
# CPU running the test has it.
FMA=""
case "$(uname -m)" in
    x86_64|amd64)
        if grep -qw fma /proc/cpuinfo 2>/dev/null; then FMA="-mfma"
        elif [ "$(sysctl -n hw.optional.fma 2>/dev/null)" = 1 ]; then FMA="-mfma"; fi ;;
esac
[ -n "$FMA" ] && check fma "" "$FMA"

# Clang contracts by default: the configuration that disagreed. Not in a
# sanitizer sweep (AETHER_SANITIZER, tests/scripts/sanitizer_sweep.sh): its
# libaether.a is GCC's sanitized build, which clang cannot link.
if [ -z "$AETHER_SANITIZER" ] && command -v clang >/dev/null 2>&1; then
    check clang clang ""
    [ -n "$FMA" ] && check clang_fma clang "$FMA"
    # Clang's own default put back after ae's flag: the generated C's
    # #pragma STDC FP_CONTRACT OFF still holds, as it does for a build that
    # compiles aetherc output without ae's flags.
    check clang_pragma clang "$FMA -ffp-contract=on"
fi

# A build system compiling aetherc output itself takes it from ae cflags.
"$AE" cflags --cflags 2>/dev/null | grep -q -- "-ffp-contract=off" \
    || fail "ae cflags --cflags lacks -ffp-contract=off"

echo "  [PASS] $NAME: a * b + c is rounded twice under ae run and ae build, every compiler; math.fma once"
