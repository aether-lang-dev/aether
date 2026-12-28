#!/bin/sh
# `ae check` reports what `ae build` reports, with the same verdict (#4251).
# Some errors are found where the C is written, and check stopped before
# that: it said OK to a file the build then refused.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=check_matches_build
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cd "$WORK"
export AETHER_HOME="$ROOT" AETHER_NO_HELP_HINT=1

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# refused <name> <text>: check and build both refuse $1.ae, with one report.
refused() {
    if "$AE" check "$1.ae" > "$1.check" 2>&1; then fail "$1: check accepts it" "$1.check"; fi
    if "$AE" build "$1.ae" -o "$1.out" > "$1.build" 2>&1; then fail "$1: build accepts it" "$1.build"; fi
    grep -F "$2" "$1.check" > /dev/null || fail "$1: check does not say '$2'" "$1.check"
    c="$(grep '^error' "$1.check")"
    b="$(grep '^error' "$1.build")"
    [ "$c" = "$b" ] || fail "$1: check and build report different errors" "$1.build"
}

# One local, a struct in a branch and an int in a loop: the report of #4251.
cat > struct_and_int.ae <<'E'
struct Station { heading: float }

station() -> Station { return Station { heading: 1.5 } }

step(on: bool, n: int) -> int {
    if on {
        st = station()
        println("${st.heading}")
    }
    k = 0
    while k < n {
        st = k
        if st == 1 { st = 3 }
        k = k + st + 1
    }
    return k
}

main() { println("${step(true, 5)}") }
E
refused struct_and_int "cannot bind 'st' as int"

# A function that takes the name an actor's spawn function has in C.
cat > spawn_name.ae <<'E'
actor Counter {
    state n = 0
    receive { Reset() -> { n = 0 } }
}
message Reset {}
spawn_Counter() -> int { return 1 }
main() { println("${spawn_Counter()}") }
E
refused spawn_name "spawn"

# An integer whose name another body binds to a float (#4248): one double in
# C, which has no `&` for it. The C compiler said so, and check did not.
# body_use <name> <statement>
body_use() {
    cat > "$1.ae" <<E
one() -> float { return 1.5 }
main() {
    if 1 == 1 {
        b = one()
        println("\${b}")
    }
    k = 0
    while k < 1 {
        b = 1
        $2
        k = k + 1
    }
}
E
}
body_use bit_and 'println("${b & 1}")'
refused bit_and "'&' needs an integer, and 'b' is a float"
body_use bit_not 'println("${~b}")'
refused bit_not "'~' needs an integer, and 'b' is a float"
body_use remainder 'b %= 2'
refused remainder "'%=' needs an integer, and 'b' is a float"
body_use switched 'switch b { case 1: println("one") default: println("other") }'
refused switched "'switch' needs an integer, and 'b' is a float"

# A file the build takes is OK, and leaves nothing behind.
mkdir clean
echo 'main() { println("fine") }' > clean/fine.ae
"$AE" check clean/fine.ae > fine.check 2>&1 || fail "a good file is refused" fine.check
grep "OK: no errors" fine.check > /dev/null || fail "a good file is not said to be OK" fine.check
[ "$(ls clean)" = "fine.ae" ] || fail "check left a file behind"

echo "  [PASS] $NAME: check gives the build's errors and verdict"
