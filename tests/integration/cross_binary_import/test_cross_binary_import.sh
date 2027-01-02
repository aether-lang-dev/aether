#!/bin/sh
# A program that imports a compiled library, built for another machine
# (RexxAE).
#
# `ae build --target=T app.ae --lib dir` read the library by loading it,
# which the target's own cannot be, and did not put it on the link; and
# AETHER_LDFLAGS_EXTRA never reached a cross link.
#
# Skips without zig. Each artifact compiles the runtime for its target, so
# this builds two libraries and two programs, the targets side by side.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if ! command -v zig >/dev/null 2>&1; then
    echo "  [SKIP] cross_binary_import: zig not on PATH"
    exit 0
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
mkdir "$WORK/src" "$WORK/app" "$WORK/elf" "$WORK/pe"
cp "$SCRIPT_DIR/rich.ae" "$WORK/src/"
cp "$SCRIPT_DIR/app.ae" "$WORK/app/"
cd "$WORK/app"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] cross_binary_import: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then tail -20 "$2" | sed 's/^/    /'; fi
    exit 1
}

both() {   # target, directory, library suffix, program suffix, link flags
    "$AE" build --target="$1" --emit=lib "$WORK/src/rich.ae" -o "$WORK/$2/librich$3" >"$2.lib.log" 2>&1 &&
    AETHER_LDFLAGS_EXTRA="$5" "$AE" build --target="$1" app.ae --lib "$WORK/$2" \
        -o "$WORK/$2/app$4" >"$2.app.log" 2>&1
}
both aarch64-linux elf .so "" "-Wl,-rpath,/from/the/environment" & elf=$!
both x86_64-windows pe .dll .exe "" & pe=$!
wait $elf || { cat elf.lib.log | tail -5; fail "aarch64-linux" elf.app.log; }
wait $pe || { cat pe.lib.log | tail -5; fail "x86_64-windows" pe.app.log; }

if grep -q "unresolved import" elf.app.log pe.app.log; then fail "an import said to be unresolved" elf.app.log; fi

# What the ELF program records: the library by its name, looked for beside
# the program, and the flag from the environment.
if command -v readelf >/dev/null 2>&1; then
    readelf -d "$WORK/elf/app" >dyn.txt
    grep -q 'NEEDED.*\[librich\.so\]' dyn.txt || fail "librich.so is not recorded by its name" dyn.txt
    grep -q 'ORIGIN' dyn.txt || fail "the program does not look beside itself" dyn.txt
    grep -q '/from/the/environment' dyn.txt || fail "AETHER_LDFLAGS_EXTRA did not reach the link" dyn.txt
fi

# The other machine's library: refused by the linker, not taken.
if "$AE" build --target=aarch64-linux app.ae --lib "$WORK/pe" -o no >no.log 2>&1; then
    fail "a directory with only the Windows library was taken for aarch64-linux" no.log
fi

WANT="hi bob 1 12 -7 5"
if command -v qemu-aarch64-static >/dev/null 2>&1 && [ -f /usr/aarch64-linux-gnu/lib/ld-linux-aarch64.so.1 ]; then
    L=/usr/aarch64-linux-gnu/lib
    got="$(qemu-aarch64-static -E LD_LIBRARY_PATH=$L $L/ld-linux-aarch64.so.1 "$WORK/elf/app" 2>run.log)" \
        || fail "the aarch64 program failed" run.log
    [ "$got" = "$WANT" ] || fail "the aarch64 program printed '$got'"
fi

echo "  [PASS] cross_binary_import: programs importing a compiled library, for aarch64-linux and x86_64-windows"
