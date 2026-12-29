#!/bin/sh
# #4261: `ae test` could not build a test that imports a compiled package:
# it never looked for the library, which `ae run`, `ae build` and `ae check`
# do, so the import was unresolved ("FAIL (compile)").
#
# One run builds one program per test, so what a test imports is linked into
# it alone: a test after it links none of it, one that imports it again
# works, and a library that is refused fails its own test and no other.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=ae_test_compiled_package
if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] $NAME: ae not built"
    exit 0
fi
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll" ;;
    Darwin) SO_EXT=".dylib" ;;
    *)      SO_EXT=".so" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cd "$WORK" || exit 1
export AETHER_HOME="$ROOT"
fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

mkdir -p source/crate
cat > source/crate/module.ae <<'EOF'
exports (twice, count)

var hits = 0

twice(n: int, by: int = 2) -> int {
    hits = hits + 1
    return n * by
}

count() -> int {
    return hits
}
EOF
# Its struct holds a string, which a library on its own copy of the runtime
# cannot hand over: the import is refused.
cat > source/refused.ae <<'EOF'
import std.string

struct Tag {
    name: string
}

tag(k: int) -> Tag {
    return Tag { name: string.concat("t", string.from_int(k)) }
}

main() {
}
EOF
cat > crate_test.ae <<'EOF'
import crate

main() {
    if crate.twice(4) != 8 || crate.twice(4, 3) != 12 || crate.count() != 2 {
        exit(1)
    }
}
EOF
cat > plain_test.ae <<'EOF'
main() {
    println("plain")
}
EOF
cat > refused_test.ae <<'EOF'
import refused

main() {
    println(refused.tag(7).name)
}
EOF
"$AE" build --emit=lib --package crate --shared-runtime --lib source -o "libcrate$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package crate" lib.log
"$AE" build --emit=lib source/refused.ae -o "librefused$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib refused.ae" lib.log

"$AE" test crate_test.ae plain_test.ae crate_test.ae >ok.log 2>&1 \
    || fail "a test that imports a compiled package did not pass" ok.log
grep -q "3 passed, 0 failed, 3 total" ok.log || fail "expected 3 passed" ok.log

"$AE" test crate_test.ae refused_test.ae plain_test.ae crate_test.ae >mixed.log 2>&1 \
    && fail "a refused library passed its test" mixed.log
grep -q "3 passed, 1 failed, 4 total" mixed.log \
    || fail "a refused library should fail its own test and no other" mixed.log
grep -q "refused_test.ae *FAIL (compile)" mixed.log || fail "the wrong test failed" mixed.log
grep -q "which holds strings" mixed.log || fail "the refusal was not said" mixed.log

# The commands of the two builds: the library is in the first one's alone.
"$AE" -v test crate_test.ae plain_test.ae >verbose.log 2>&1 || fail "ae -v test" verbose.log
n="$(grep '^\[cmd\]' verbose.log | grep -c "libcrate$SO_EXT")"
[ "$n" = 1 ] || fail "libcrate$SO_EXT is on $n link lines, expected 1" verbose.log

echo "  [PASS] $NAME: each test links the compiled packages it imports, and no other"
