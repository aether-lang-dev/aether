#!/bin/sh
# #3951: an argument to an extern's function pointer parameter is cast to
# the C parameter's type, as one into an Aether function pointer slot is.
# A `*Node` comparator passed the checker where an extern's parameter is
# `fn(ptr, ptr) -> int`, and the call was emitted as written, so the C
# compiler refused it ("expected 'int (*)(const void *, const void *)'").
#
# probe.ae sorts with libc qsort through a `*Node` comparator and through a
# `@c_callback` one (a header declares qsort, so the address goes through
# `void*` to its `const void*` comparator), and calls pair.c's pair_apply,
# whose prototype the program spells (cast to that type). bad_sig.ae passes
# a function C would call with the wrong arguments: refused, naming both
# signatures.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] extern_fnptr_cast: ae not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cd "$SCRIPT_DIR" || exit 1
fail=0

if ! AETHER_HOME="" "$AE" build probe.ae -o "$TMP/probe" >"$TMP/build.log" 2>&1; then
    echo "  [FAIL] extern_fnptr_cast: probe did not build"
    sed 's/^/        /' "$TMP/build.log" | head -15
    exit 1
fi
out=$("$TMP/probe" 2>&1 | tr -d '\r' | tr '\n' '|')
if [ "$out" != "asc 10 20 30|desc 30 20 10|pair 20|" ]; then
    echo "  [FAIL] extern_fnptr_cast: probe printed '$out', want 'asc 10 20 30|desc 30 20 10|pair 20|'"
    fail=1
fi

# expect_error FILE MESSAGE: the build of FILE fails with MESSAGE
expect_error() {
    out=$(AETHER_HOME="" "$AE" build "$1" -o "$TMP/bad" 2>&1)
    rc=$?
    if [ "$rc" -eq 0 ] || ! printf '%s\n' "$out" | grep -qF -- "$2"; then
        echo "  [FAIL] extern_fnptr_cast: $1 should be refused with: $2"
        printf '%s\n' "$out" | head -10 | sed 's/^/        /'
        fail=1
    fi
}
expect_error bad_sig.ae "Argument 4 'cmp' of 'qsort': expected fn(ptr, ptr) -> int, got fn(int, int) -> int"

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] extern_fnptr_cast: a named function into an extern's function pointer is cast, or refused by signature"
exit 0
