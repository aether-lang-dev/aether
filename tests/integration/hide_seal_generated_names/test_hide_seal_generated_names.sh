#!/bin/sh
# hide and seal decide an actor and an enum member by the name written, not
# by the one the compiler makes of it.
#
# `spawn(W())` is a call of `spawn_W`, and `Green` where a Color is wanted is
# `Color_Green`. `seal except W` refused the spawn, naming spawn_W, while
# `hide W`, `hide Color` and `hide mod` let all of them through.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ]; then
    echo "  [SKIP] hide_seal_generated_names: ae not built"
    exit 0
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cp -r "$SCRIPT_DIR/lib" "$TMP/lib"
cd "$TMP" || exit 1
fail=0
n=0

# program <import> <main body>
program() {
    cat > t.ae <<AE
$1
enum Color { Red, Green }
message Go { n: int }
actor W { receive { Go(n) -> { println("got \${n}") } } }
struct Box { c: Color }
show(c: Color) { println("shown \${c == Color.Green}") }
paint() -> Color { return Color.Green }
spawn_x() -> int { return 1 }
x() -> int { return 2 }
main() {
    $2
}
AE
}
# refused <name> <import> <body>: E0304 naming <name>, and it alone.
refused() {
    n=$((n + 1))
    program "$2" "$3"
    out="$("$AE" check t.ae 2>&1)"
    if ! printf '%s\n' "$out" | grep -qF "error[E0304]: '$1' is hidden in this scope"; then
        echo "  [FAIL] should hide '$1': $3"
        printf '%s\n' "$out" | grep -E '^error|^OK' | head -3 | sed 's/^/        /'
        fail=1
    fi
}
allowed() {
    n=$((n + 1))
    program "$1" "$2"
    out="$("$AE" check t.ae 2>&1)" || {
        echo "  [FAIL] should compile: $2"
        printf '%s\n' "$out" | grep -E '^error' | head -3 | sed 's/^/        /'
        fail=1
    }
}

# An actor of the file.
refused W "" '{ hide W
    w = spawn(W()) }'
refused W "" '{ seal except println
    w = spawn(W()) }'
refused W "" 'f = || { hide W
        w = spawn(W()) }
    f()'
refused W "" '{ hide W
        { w = spawn(W()) } }'
allowed "" '{ seal except W, Go
    w = spawn(W())
    w ! Go { n: 1 } }'
# The generated name still works in a list, as the only one that did.
allowed "" '{ seal except spawn_W
    w = spawn(W()) }'
refused W "" '{ hide spawn_W
    w = spawn(W()) }'
# A function whose name begins so is itself.
refused spawn_x "" '{ seal except x, println
    println("${spawn_x()}") }'

# An enum of the file, written bare.
refused Color "" '{ hide Color
    let d: Color = Green }'
refused Color "" '{ hide Color
    show(Green) }'
refused Color "" 'c = paint()
    { hide Color
    println("${c == Green}") }'
refused Color "" '{ seal except show
    show(Green) }'
allowed "" '{ seal except Color, show
    show(Green) }'
allowed "" '{ seal except Color, show
    show(Color.Green) }'

# A module's.
refused am "import am" '{ hide am
    w = spawn(am.MW()) }'
refused am.MW "import am" '{ hide am.MW
    w = spawn(am.MW()) }'
refused z "import am as z" '{ hide z
    w = spawn(z.MW()) }'
refused MW "import am (MW)" '{ hide MW
    w = spawn(MW()) }'
allowed "import am" '{ seal except am
    w = spawn(am.MW()) }'
allowed "import am as z" '{ seal except z
    w = spawn(z.MW()) }'
refused am "import am" '{ hide am
    h = am.Hue.Cool }'
refused am "import am" '{ hide am
    let h: am.Hue = Cool }'
refused am.Hue "import am" '{ hide am.Hue
    h = am.Hue.Cool }'
refused am.Hue "import am" '{ seal except println
    h = am.Hue.Cool }'
refused z "import am as z" '{ hide z
    h = z.Hue.Cool }'
allowed "import am" '{ seal except am
    h = am.Hue.Cool }'
allowed "import am as z" '{ seal except z
    let h: z.Hue = Cool }'
allowed "import am (Hue)" '{ seal except Hue
    h = Hue.Cool }'

[ $fail -eq 0 ] && echo "  [PASS] hide_seal_generated_names: $n programs"
exit $fail
