#!/bin/sh
# The build cache's key covers what a C file it compiles includes from beside
# itself, and what that includes in turn: a module's `@source` file, and an
# --extra one. Only the C file's own contents were keyed, so an edit to a part
# it was made of (`#include "inner.c"`) served the old program until
# `ae cache clear`.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -f "$ROOT/build/ae.exe" ] && AE="$ROOT/build/ae.exe"
if [ ! -f "$AE" ]; then
    echo "  [SKIP] cache_key_source_includes: ae not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT INT TERM
export AETHER_CACHE_DIR="$tmp/cache"
# A toolchain of its own: an archive that another test builds in build/contrib
# moves the key (tests/lib/own_toolchain.sh).
. "$ROOT/tests/lib/own_toolchain.sh"
own_toolchain "$tmp/tree" || { echo "  [FAIL] cache_key_source_includes: could not copy the toolchain"; exit 1; }
mkdir -p "$tmp/proj/lib/withc/parts" || exit 1
cd "$tmp/proj" || exit 1

fail() { echo "  [FAIL] cache_key_source_includes: $1"; exit 1; }

cat > lib/withc/module.ae <<'AE'
@source("answer.c")
exports (answer)
extern withc_answer() -> int
answer() -> int { return withc_answer() }
AE
printf '#include "parts/inner.c"\nint withc_answer(void) { return inner(); }\n' > lib/withc/answer.c
printf '#include "deep.h"\nstatic int inner(void) { return DEEP + 1; }\n' > lib/withc/parts/inner.c
printf '#define DEEP 10\n' > lib/withc/parts/deep.h
cat > main.ae <<'AE'
import withc
main() { println("${withc.answer()}") }
AE

printf '#include "ex_inner.c"\nint ex_answer(void) { return ex_inner(); }\n' > ex.c
printf 'static int ex_inner(void) { return 50; }\n' > ex_inner.c
cat > ex.ae <<'AE'
extern ex_answer() -> int
main() { println("${ex_answer()}") }
AE

# expect <answer> <what> <build arguments>: build, twice so that the second is
# keyed as a later build is, and run.
expect() {
    want="$1"; what="$2"; shift 2
    for _ in 1 2; do
        "$AE" build -v "$@" -o "$tmp/p" > "$tmp/log" 2>&1 || { tail -20 "$tmp/log"; fail "$what: did not build"; }
    done
    got="$("$tmp/p" | tr -d '\r')"
    [ "$got" = "$want" ] || fail "$what: the program says '$got', want $want"
}

expect 11 "the first build" main.ae
grep -q "\[cache\] hit" "$tmp/log" || fail "an unchanged program was not served from the cache"
printf '#include "deep.h"\nstatic int inner(void) { return DEEP + 2; }\n' > lib/withc/parts/inner.c
expect 12 "an edited .c that the @source file includes" main.ae
printf '#define DEEP 20\n' > lib/withc/parts/deep.h
expect 22 "an edited header that file includes in turn" main.ae

expect 50 "the first --extra build" ex.ae --extra ex.c
grep -q "\[cache\] hit" "$tmp/log" || fail "an unchanged --extra program was not served from the cache"
printf 'static int ex_inner(void) { return 51; }\n' > ex_inner.c
expect 51 "an edited .c that the --extra file includes" ex.ae --extra ex.c

echo "  [PASS] cache_key_source_includes: an edit to a file that a compiled C file includes is seen"
