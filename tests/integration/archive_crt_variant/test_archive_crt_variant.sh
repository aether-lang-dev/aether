#!/bin/sh
# #4013: a toolchain can carry archives for other C runtimes, each a lib
# directory of its own under the first archive's, with its own
# libaether.crt (the Windows release's lib/ucrt/, built by the compiler `ae`
# installs). When the compiler refuses the first archive's runtime, `ae`
# links the next one it accepts, in name order, before it compiles the
# runtime from source; `ae cflags --libs` names the same directory.
#
# The home here is assembled from this tree: its ae and aetherc, its headers,
# and its archive twice: in lib/aether/ under a record naming a runtime no
# compiler targets ('nocrt'), and in lib/aether/zz/ under its real record.
#   1. The build refuses the first, says so without "compiled from source",
#      links zz/ (its directory on -L), and the program runs.
#   2. `ae cflags --libs` names zz/ for the same compiler.
#   3. With zz/ gone, the first is refused and the runtime would be compiled
#      from source: -v says so (the build itself is not run to the end; the
#      fallback is archive_crt's and runtime_cache's to check).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=archive_crt_variant
EXE=""
[ -x "$ROOT/build/ae" ] || EXE=".exe"
AE="$ROOT/build/ae$EXE"
if [ ! -x "$AE" ] || [ ! -f "$ROOT/build/libaether.a" ] || [ ! -f "$ROOT/build/libaether.crt" ]; then
    echo "  [SKIP] $NAME: no build/ae, libaether.a or libaether.crt (make stdlib)"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
unset AE_CC CC
fails=0
fail() { echo "  [FAIL] $NAME: $1"; fails=$((fails + 1)); }

home="$TMP/home"
lib="$home/lib/aether"
mkdir -p "$home/bin" "$home/share/aether" "$home/include/aether" "$lib/zz"
cp "$ROOT/build/ae$EXE" "$ROOT/build/aetherc$EXE" "$home/bin/"
[ -f "$ROOT/build/MANIFEST" ] && cp "$ROOT/build/MANIFEST" "$home/share/aether/"
# The header the C runtime is asked through (archive_crt_check), where a
# release has it; with none, every archive is linked as it is.
mkdir -p "$home/share/aether/runtime"
cp "$ROOT/runtime/aether_crt_id.h" "$home/share/aether/runtime/"
# The headers, as scripts/stage-release.sh installs them.
cp "$ROOT"/include/*.h "$home/include/aether/"
for tree in runtime std; do
    (cd "$ROOT/$tree" && find . -name '*.h' -print) | while read -r h; do
        mkdir -p "$home/include/aether/$tree/$(dirname "$h")"
        cp "$ROOT/$tree/$h" "$home/include/aether/$tree/$h"
    done
done
cp "$ROOT/build/libaether.a" "$lib/"
cp "$ROOT/build/libaether.a" "$ROOT/build/libaether.crt" "$lib/zz/"
if [ -f "$ROOT/build/libaether_main.a" ]; then
    cp "$ROOT/build/libaether_main.a" "$lib/"
    cp "$ROOT/build/libaether_main.a" "$lib/zz/"
fi
# The first archive's record names no runtime any compiler targets, and no
# compiler that built it, so it is asked about and refused.
printf 'nocrt\n' > "$lib/libaether.crt"

printf 'main() {\n    println("variant ok")\n}\n' > "$TMP/hello.ae"
AETHER_HOME="$home"
AETHER_CACHE_DIR="$TMP/cache"
export AETHER_HOME AETHER_CACHE_DIR

# 1. The build links zz/.
"$home/bin/ae$EXE" -v build "$TMP/hello.ae" -o "$TMP/hello$EXE" > "$TMP/b1.log" 2>&1
rc=$?
tr -d '\r' < "$TMP/b1.log" > "$TMP/b1.txt"
if [ "$rc" != 0 ]; then
    fail "the build failed with a variant archive to link"
    tail -15 "$TMP/b1.txt" | sed 's/^/    /'
else
    grep -q "^\[toolchain\] libaether.a is nocrt;.*: not linked$" "$TMP/b1.txt" ||
        fail "the refusal of the first archive does not say 'not linked': $(grep '^\[toolchain\] libaether.a is nocrt' "$TMP/b1.txt" | head -1)"
    grep -q "^\[toolchain\] another C runtime's archive: .*[/\\]zz[/\\]libaether.a$" "$TMP/b1.txt" ||
        fail "zz/libaether.a was not tried"
    grep -q "compiled from source" "$TMP/b1.txt" &&
        fail "the build fell back to the source with zz/ there"
    grep -q 'aether[/\\]zz"* ' "$TMP/b1.txt" ||
        fail "the link line does not name zz/ on -L"
    out="$("$TMP/hello$EXE" 2>&1 | tr -d '\r')"
    [ "$out" = "variant ok" ] || fail "the program printed '$out'"
fi

# 2. ae cflags --libs, for the same compiler.
libs="$("$home/bin/ae$EXE" cflags --libs 2>/dev/null | tr -d '\r')"
case "$libs" in
    *aether/zz*) ;;
    *) fail "ae cflags --libs does not name zz/: $libs" ;;
esac

# 3. With zz/ gone, the source.
rm -rf "$lib/zz" "$TMP/cache"
"$home/bin/ae$EXE" -v build --quick "$TMP/hello.ae" -o "$TMP/hello2$EXE" > "$TMP/b3.log" 2>&1
tr -d '\r' < "$TMP/b3.log" > "$TMP/b3.txt"
grep -q "^\[toolchain\] libaether.a is nocrt;.*: the runtime is compiled from source$" "$TMP/b3.txt" ||
    fail "with no variant, -v does not say the runtime is compiled from source: $(grep '^\[toolchain\] libaether.a' "$TMP/b3.txt" | head -1)"

if [ "$fails" -gt 0 ]; then
    exit 1
fi
echo "  [PASS] $NAME: a refused archive gives way to another runtime's (build and cflags), and with none to the source"
exit 0
