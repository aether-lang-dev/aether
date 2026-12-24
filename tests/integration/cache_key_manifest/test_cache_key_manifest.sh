#!/bin/sh
# The build cache's key covers lib/aether_manifest.o. `ae build` links that
# object (the Windows UTF-8 code page, #2077) into every program from beside
# libaether.a when it is there; adding it changed every program, and the key
# did not see it, so programs built without it were served on until the cache
# was emptied, and the same when one is taken away. Against a staged release in a temporary folder, so nothing
# else that rebuilds archives in build/ can move the key under the test. On a
# Unix the object is never linked, so a stand-in file does.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
BUILD="$ROOT/build"

if [ ! -x "$BUILD/ae" ] && [ ! -x "$BUILD/ae.exe" ]; then
    echo "  [SKIP] cache_key_manifest: ae not built"
    exit 0
fi
EXE=""
[ -x "$BUILD/ae.exe" ] && EXE=".exe"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
if ! sh "$ROOT/scripts/stage-release.sh" "$BUILD" "$tmp/rel" > "$tmp/stage.log" 2>&1; then
    echo "  [FAIL] cache_key_manifest: could not stage a release"
    tail -5 "$tmp/stage.log" | sed 's/^/        /'
    exit 1
fi
printf 'main() {\n    println("hi")\n}\n' > "$tmp/x.ae"
AETHER_CACHE_DIR="$tmp/cache"
export AETHER_CACHE_DIR

build() { (cd "$tmp" && AETHER_HOME="$tmp/rel" "./rel/bin/ae$EXE" build x.ae -o "$1$EXE" 2>&1); }

fail=0
build one >/dev/null
out="$(build two)"
if ! printf '%s' "$out" | grep -q "cache hit"; then
    echo "  [FAIL] cache_key_manifest: an identical second build missed the cache"
    printf '%s\n' "$out" | tail -3 | sed 's/^/        /'
    fail=1
fi
# Windows stages a real object, which the build links: take it away (the
# key must see that too). Elsewhere add a stand-in, which nothing links.
if [ -f "$tmp/rel/lib/aether_manifest.o" ]; then
    rm -f "$tmp/rel/lib/aether_manifest.o"
else
    echo "a manifest object" > "$tmp/rel/lib/aether_manifest.o"
fi
out="$(build three)"
if printf '%s' "$out" | grep -q "cache hit"; then
    echo "  [FAIL] cache_key_manifest: a changed lib/aether_manifest.o was served a cached program"
    fail=1
fi
if [ "$fail" = 0 ]; then
    echo "  [PASS] cache_key_manifest: the key changes with lib/aether_manifest.o"
fi
exit $fail
