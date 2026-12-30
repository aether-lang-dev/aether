#!/bin/sh
# Regression: a closure was defined as taking its environment as
# `_closure_env_N*` and called, through a closure value, as a function taking
# `void*`. The two function types differ, which C leaves undefined, and
# clang's -fsanitize=function (part of -fsanitize=undefined for C since clang
# 17, and so of the fuzz builds) stops on the first such call. A closure now
# takes `void*` and names it typed in its first line. Skips where the C
# compiler has no -fsanitize=function that traps (Apple clang, gcc).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] closure_call_function_type: ae not built"; exit 0; }
CLANG="${CLANG:-clang}"
command -v "$CLANG" >/dev/null 2>&1 || { echo "  [SKIP] closure_call_function_type: no clang"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT INT TERM
SAN="-fsanitize=function -fno-sanitize-recover=function"

# Only a sanitizer that stops on a mismatched call can show anything.
cat > "$TMP/probe.c" <<'PROBE'
typedef struct Env Env;
static int f(Env* e, int x) { (void)e; return x + 1; }
int main(void) {
    int (*g)(void*, int) = (int (*)(void*, int))(void (*)(void))f;
    return g(0, 1) == 2 ? 0 : 1;
}
PROBE
# shellcheck disable=SC2086
if ! "$CLANG" $SAN -g "$TMP/probe.c" -o "$TMP/probe" >/dev/null 2>&1 ||
   "$TMP/probe" >/dev/null 2>&1; then
    echo "  [SKIP] closure_call_function_type: $CLANG's -fsanitize=function does not trap here"
    exit 0
fi

if ! AE_CC="$CLANG $SAN -g" AETHER_CACHE_DIR="$TMP/cache" \
        "$AE" build "$SCRIPT_DIR/closures.ae" -o "$TMP/closures" >"$TMP/build.log" 2>&1; then
    echo "  [FAIL] closure_call_function_type: the build failed"
    cat "$TMP/build.log"
    exit 1
fi
out="$("$TMP/closures" 2>&1)"
if [ "$out" != "sum 13 true" ]; then
    echo "  [FAIL] closure_call_function_type: got [$out]"
    exit 1
fi
echo "  [PASS] closure_call_function_type: closures called through fn values match their type"
