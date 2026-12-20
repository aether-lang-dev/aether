#!/bin/sh
# A module's @cflags reach its own @source files and the program's generated
# C (which compiles its @c_include headers), and no other module's @source.
# They used to go on the program's one compile line, so one module's flag
# compiled every other module's C: aether-ui's @cflags("-fobjc-arc") made a
# manual retain/release .m of another module fail ("ARC forbids explicit
# message send of 'autorelease'"). amod's C and header require its flag;
# bmod's C refuses it. On macOS, arcm (ARC, says so) and mrrm (manual
# retain/release) build together. With zig, a cross build does the same.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=module_cflags_scope
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
export AETHER_HOME="$ROOT"
cp -R "$SCRIPT_DIR/lib" "$SCRIPT_DIR/app.ae" "$SCRIPT_DIR/objc.ae" "$WORK/"
cd "$WORK" || exit 1

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) exe=app.exe ;;
    *) exe=app ;;
esac
"$AE" build --lib lib app.ae -o "$exe" > app.log 2>&1 || fail "amod and bmod did not build together" app.log
[ "$(./$exe)" = "3" ] || fail "the program printed '$(./$exe)', not 3"
# ae run takes the same path.
[ "$("$AE" run --lib lib app.ae 2>run.log)" = "3" ] || fail "ae run" run.log
# --extra naming a module's own source: still compiled once, with its flags.
"$AE" build --lib lib app.ae -o "x$exe" --extra lib/amod/a.c > extra.log 2>&1 \
    || fail "the module's source named with --extra too" extra.log

if [ "$(uname -s)" = "Darwin" ]; then
    "$AE" build --lib lib objc.ae -o objc > objc.log 2>&1 \
        || fail "an ARC module and a manual retain/release module did not build together" objc.log
    [ "$(./objc)" = "7" ] || fail "the Objective-C program printed '$(./objc)', not 7"
fi

if command -v zig >/dev/null 2>&1; then
    "$AE" build --lib lib app.ae --target=x86_64-windows -o cross.exe > cross.log 2>&1 \
        || fail "the cross build" cross.log
    [ -f cross.exe ] || fail "the cross build wrote no cross.exe" cross.log
fi

echo "  [PASS] $NAME: a module's @cflags reach its own @source and the generated C, no other module's"
