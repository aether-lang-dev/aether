#!/bin/sh
# Regression: a closure with no result, called as a statement through an
# untyped `fn` (`call(f, i)` for `f: fn`), was called through an
# `int`-returning C function type: nothing at the call says what the
# target returns, and an unread result defaulted to `int`. The closure is
# defined returning void, and clang's -fsanitize=function stops on the
# mismatch (std.bytes.cursor's `build` had to take its `drop` as a typed
# `fn(ptr)` because of it). Each closure and function of another C result
# that such a call may reach now gets its own branch, called through its
# own type. Skips where the C compiler has no -fsanitize=function that
# traps (Apple clang, gcc).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] closure_statement_call_type: ae not built"; exit 0; }
CLANG="${CLANG:-clang}"
command -v "$CLANG" >/dev/null 2>&1 || { echo "  [SKIP] closure_statement_call_type: no clang"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT INT TERM
SAN="-fsanitize=function -fno-sanitize-recover=function"

# Only a sanitizer that stops on a mismatched call can show anything.
cat > "$TMP/probe.c" <<'PROBE'
static void f(void* e, int x) { (void)e; (void)x; }
int main(void) {
    int (*g)(void*, int) = (int (*)(void*, int))(void (*)(void))f;
    g(0, 1);
    return 0;
}
PROBE
# shellcheck disable=SC2086
if ! "$CLANG" $SAN -g "$TMP/probe.c" -o "$TMP/probe" >/dev/null 2>&1 ||
   "$TMP/probe" >/dev/null 2>&1; then
    echo "  [SKIP] closure_statement_call_type: $CLANG's -fsanitize=function does not trap here"
    exit 0
fi

if ! AE_CC="$CLANG $SAN -g" AETHER_CACHE_DIR="$TMP/cache" \
        "$AE" build "$SCRIPT_DIR/statements.ae" -o "$TMP/statements" >"$TMP/build.log" 2>&1; then
    echo "  [FAIL] closure_statement_call_type: the build failed"
    cat "$TMP/build.log"
    exit 1
fi
out="$("$TMP/statements" 2>&1)"
if [ "$out" != "$(printf 'note true\ntotal 3 scale 1')" ]; then
    echo "  [FAIL] closure_statement_call_type: got [$out]"
    exit 1
fi
echo "  [PASS] closure_statement_call_type: a statement call through fn matches its target's type"
