#!/bin/sh
# A typed declaration of a slice's name where one is in scope. The slice
# pass took it for a new local while codegen stored into the one there: what
# that held was dropped (test_typed_declaration_of_slice_var leaked once a
# parameter bound again held a reference), and an inner block's exit
# released what the outer block went on to read, which left it empty
# (`branch(a, true)` printed 0).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
. "$ROOT/tests/lib/same_bytes.sh"
AE="$ROOT/build/ae"
NAME=slice_typed_redeclare

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export AETHER_CACHE_DIR="$TMP/cache"
fail() { echo "  [FAIL] $NAME: $1"; [ -n "$2" ] && sed 's/^/        /' "$2" | head -20; exit 1; }

"$AE" build "$SCRIPT_DIR/prog.ae" -o "$TMP/prog" > "$TMP/build.log" 2>&1 || fail "build failed" "$TMP/build.log"
"$TMP/prog" 2>&1 | tr -d '\r' > "$TMP/got"
cat > "$TMP/want" <<'W'
in 4
2 2 3 5 4 7 6
4 1 3 6 2 3 5 52 42
3 5 2 2 2 12 12
5 2 9 9 2 4 5
W
same_bytes "$TMP/want" "$TMP/got" || fail "it printed" "$TMP/got"

if [ "$(uname -s)" = Darwin ] && command -v leaks >/dev/null 2>&1; then
    if ! leaks --atExit -- "$TMP/prog" > "$TMP/heap" 2>&1 &&
       grep -qE "[1-9][0-9]* leaks? for" "$TMP/heap"; then
        fail "a buffer leaked" "$TMP/heap"
    fi
elif command -v valgrind >/dev/null 2>&1; then
    valgrind -q --leak-check=full --errors-for-leak-kinds=definite --error-exitcode=9 \
        "$TMP/prog" > /dev/null 2> "$TMP/heap"
    [ $? = 9 ] && fail "valgrind found" "$TMP/heap"
fi
echo "  [PASS] $NAME: a typed declaration of a slice in scope stores into it"
