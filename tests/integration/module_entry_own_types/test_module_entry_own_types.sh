#!/bin/sh
# #4284: a module file's own struct or enum, written under the module's own
# prefix (`twin.Point`, `twin.Color.RED`), is its own when the file is run or
# checked directly, as it is when a program imports it. It was taken for the
# type of an import that shares the last segment: an enum gave the import's
# value with no error, and a struct was refused. Without such an import, the
# enum was refused too. #4275 was the same for functions and constants.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=module_entry_own_types

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] $NAME: $AE not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
export AETHER_HOME="$ROOT" AETHER_CACHE_DIR="$tmp/cache" AETHER_LIB_DIR="$tmp/lib"
mkdir -p "$tmp/lib/sub/twin" "$tmp/lib/sub/hue" "$tmp/lib/twin" "$tmp/lib/hue" "$tmp/lib/lone"
fail=0

bad() {
    echo "  [FAIL] $NAME: $1"
    printf '%s\n' "$2" | head -12 | sed 's/^/        /'
    fail=1
}

# The module `$1`, imported by a program and then run and checked directly,
# prints `$2` both ways. Its messages go apart: importing `hue` warns that a
# qualified call there could mean either module.
both_ways() {
    printf 'import %s\n\nmain() {\n    %s.go()\n}\n' "$1" "$1" > "$tmp/use.ae"
    out="$("$AE" run "$tmp/use.ae" 2>"$tmp/err" | tr -d '\r')"
    [ "$out" = "$2" ] || bad "$1 imported (want '$2')" "$out$(cat "$tmp/err")"
    out="$("$AE" run "$tmp/lib/$1/module.ae" 2>"$tmp/err" | tr -d '\r')"
    [ "$out" = "$2" ] || bad "$1 run directly (want '$2')" "$out$(cat "$tmp/err")"
    out="$("$AE" check "$tmp/lib/$1/module.ae" 2>&1)" || bad "ae check refused $1" "$out"
}

# 1. Beside an aliased import with a struct and an enum of the same names: in
#    a literal, a parameter, a result, a pointer, an array and a field. `Kept`
#    is not exported, and the module still names it under its own prefix.
cat > "$tmp/lib/sub/twin/module.ae" <<'AE'
exports (Point, Color, Kept)

struct Point {
    far: int
}

struct Kept {
    far: int
}

enum Color {
    RED = 100,
    BLUE = 101
}
AE

cat > "$tmp/lib/twin/module.ae" <<'AE'
import sub.twin as low

exports (Point, Color, go)

struct Point {
    x: int
}

struct Kept {
    y: int
}

struct Box {
    p: twin.Point
}

enum Color {
    RED = 1,
    GREEN = 2
}

by_value(p: twin.Point) -> int {
    return p.x
}

by_pointer(p: *twin.Point) -> int {
    return p.x
}

made(x: int) -> twin.Point {
    return Point { x: x }
}

number(c: twin.Color) -> int {
    return c as int
}

go() {
    p = twin.Point { x: 1 }
    far = low.Point { far: 100 }
    b = Box { p: made(4) }
    kept = twin.Kept { y: 6 }
    list = make([]twin.Point, 2)
    list[0].x = 5
    println("${by_value(twin.Point { x: 2 })} ${by_pointer(&p)} ${b.p.x} ${list[0].x} ${kept.y} ${far.far}")
    red = twin.Color.RED as int
    low_red = low.Color.RED as int
    println("${red} ${low_red} ${number(twin.Color.GREEN)}")
}

main() {
    go()
}
AE

both_ways twin "2 1 4 5 6 100
1 100 2"

# 2. The import unaliased, so both write `hue`: the file's own come first.
cat > "$tmp/lib/sub/hue/module.ae" <<'AE'
exports (Tint, Far, Shade)

enum Tint {
    DARK = 100
}

enum Shade {
    DEEP = 7
}

struct Far {
    n: int
}
AE

cat > "$tmp/lib/hue/module.ae" <<'AE'
import sub.hue

exports (Tint, go)

enum Tint {
    DARK = 1
}

go() {
    println("${hue.Tint.DARK as int}")
}

main() {
    go()
}
AE

both_ways hue "1"

# 3. With no import at all.
cat > "$tmp/lib/lone/module.ae" <<'AE'
exports (Color, go)

enum Color {
    RED = 1,
    GREEN = 2
}

go() {
    println("${lone.Color.GREEN as int}")
}

main() {
    go()
}
AE

both_ways lone "2"

# 4. A member only the import's enum has is not the file's.
cat > "$tmp/lib/twin/wrong.ae" <<'AE'
import sub.twin as low

exports (Color)

enum Color {
    RED = 1
}

main() {
    println("${wrong.Color.BLUE as int} ${low.Color.BLUE as int}")
}
AE

if "$AE" check "$tmp/lib/twin/wrong.ae" >/dev/null 2>&1; then
    bad "ae check gave the file's own enum a member of the import's" ""
fi

# 5. A name the file does not define still reaches the import (#1780), and a
#    plain program (no exports list) is no module: `hue` is the import there.
cat > "$tmp/hue.ae" <<'AE'
import sub.hue

exports (go)

go() {
    f = hue.Far { n: 5 }
    println("${f.n} ${hue.Shade.DEEP as int}")
}

main() {
    go()
}
AE

out="$("$AE" run "$tmp/hue.ae" 2>&1 | tr -d '\r')"
[ "$out" = "5 7" ] || bad "names only the import defines (want '5 7')" "$out"

mkdir -p "$tmp/plain"
cat > "$tmp/plain/hue.ae" <<'AE'
import sub.hue

enum Tint {
    DARK = 1
}

main() {
    println("${Tint.DARK as int} ${hue.Tint.DARK as int}")
}
AE

out="$("$AE" run "$tmp/plain/hue.ae" 2>&1 | tr -d '\r')"
[ "$out" = "1 100" ] || bad "a plain program's prefix is its import (want '1 100')" "$out"

[ "$fail" -eq 0 ] && echo "  [PASS] $NAME: a module file run directly takes its own structs and enums for its own"
exit "$fail"
