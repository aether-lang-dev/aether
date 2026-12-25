#!/bin/sh
# Issue #3924: `s.len` on a string said "Type 'string' has no field 'len'" and
# "ensure types are compatible", not what to write. The help line now gives
# `string.length(s)` and its import, for `length`, `size` and `count` too. Any
# other field of a string, and every field of an int, a float or a bool, is
# told that the type has no fields.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] string_len_field_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMPDIR"' EXIT

fail() {
    echo "  [FAIL] string_len_field_reject: $1"
    sed 's/^/    /' "$TMPDIR/$name.log" | head -20; exit 1
}

# When mktemp fails, the script must stop before it runs the compiler, or the
# logs would go to /. It says nothing then, so any output means it went on.
if [ -z "$MKTEMP_FAILS" ]; then
    name=mktemp
    mkdir "$TMPDIR/bin"
    printf '#!/bin/sh\nexit 1\n' >"$TMPDIR/bin/mktemp"
    chmod +x "$TMPDIR/bin/mktemp"
    if MKTEMP_FAILS=1 PATH="$TMPDIR/bin:$PATH" sh "$0" >"$TMPDIR/$name.log" 2>&1; then
        fail "the script passes without a temporary directory"
    fi
    [ ! -s "$TMPDIR/$name.log" ] || fail "the script goes on without a temporary directory"
fi

# $1 = source basename, then each text the output must hold
check_rejected() {
    name="$1"; shift
    if "$AE" build "$SCRIPT_DIR/$name.ae" -o "$TMPDIR/out" >"$TMPDIR/$name.log" 2>&1; then
        fail "$name.ae compiled (should be rejected)"
    fi
    for want in "$@"; do
        grep -qF "$want" "$TMPDIR/$name.log" || fail "$name.ae: nothing says: $want"
    done
}

check_rejected reject_len "Type 'string' has no field 'len'" \
    "help: a string's length is \`string.length(s)\`, with \`import std.string\`"
check_rejected reject_other_names "has no field 'length'" "has no field 'size'" \
    "has no field 'count'" "\`string.length(word)\`"
count="$(grep -cF "\`string.length(word)\`" "$TMPDIR/$name.log")"
[ "$count" = 3 ] || fail "$name.ae: $count of 3 errors name string.length"
check_rejected reject_call "\`string.length(s)\`"
check_rejected reject_no_field "a value of type 'string' has no fields"
grep -qF 'string.length' "$TMPDIR/$name.log" && fail "$name.ae: names string.length for a field that is no length"
check_rejected reject_numbers "a value of type 'int' has no fields" \
    "a value of type 'float' has no fields" "a value of type 'bool' has no fields"

name=ok_length
"$AE" build "$SCRIPT_DIR/$name.ae" -o "$TMPDIR/ok" >"$TMPDIR/$name.log" 2>&1 ||
    fail "$name.ae did not build"
[ "$("$TMPDIR/ok" | tr -d '\r')" = "5 3" ] || fail "$name.ae printed something else"

echo "  [PASS] string_len_field_reject: a length read as a field of a string names string.length, and the other built-in types say they have no fields"
exit 0
