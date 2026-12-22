#!/bin/sh
# A module states the flags its C needs, as it states @link and @source:
#   @cflags("...")                          flags for the program's compile
#   @pkg_config("a b")                      pkg-config --cflags and --libs
#   @pkg_config("c", optional, define: "N") the same, plus -DN, only when found
# inside `when target.platform == ...` arms for the targets that need them.
# A required package pkg-config cannot find fails the build, naming it. The
# packages here are the test's own .pc files, so no host library is assumed.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
NAME=module_build_flags
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
export AETHER_HOME="$ROOT"
cp -R "$SCRIPT_DIR/lib" "$SCRIPT_DIR/app.ae" "$SCRIPT_DIR/fw.ae" "$SCRIPT_DIR/needs.ae" "$WORK/"
cd "$WORK" || exit 1

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# What the compiler writes needs no pkg-config: the header lines.
"$AETHERC" --lib lib fw.ae fw.c > fw.log 2>&1 || fail "aetherc fw.ae" fw.log
grep -q '^// aether-link: -framework AppKit -framework Foundation$' fw.c \
    || fail "an @link pair lost its second -framework" fw.c
grep -q '^// aether-cflags: -include stdio.h -include stdlib.h$' fw.c \
    || fail "an @cflags pair lost its second -include" fw.c

"$AETHERC" --lib lib app.ae app.c > app.log 2>&1 || fail "aetherc app.ae" app.log
grep -q '^// aether-cflags: -DUIX_FROM_CFLAGS=7$' app.c || fail "the @cflags line" app.c
grep -q '^// aether-pkg-config: aetest-req$' app.c || fail "the @pkg_config line" app.c
grep -q '^// aether-pkg-config-optional: aetest-opt -DUIX_HAVE_OPT$' app.c \
    || fail "the optional @pkg_config line" app.c
# An arm for another platform adds nothing; for its own, its flags.
"$AETHERC" --target-os=linux --target-arch=aarch64 --target-platform=android \
    --lib lib app.ae android.c > android.log 2>&1 || fail "aetherc for android" android.log
grep -q '^// aether-cflags: -DUIX_FROM_CFLAGS=7 -DUIX_ONLY_ON_ANDROID=1$' android.c \
    || fail "the android arm's @cflags" android.c

# Refused at the directive.
printf '@pkg_config("gtk4 >= 4.6")\nmain() { println(1) }\n' > bad1.ae
"$AETHERC" bad1.ae bad1.c > bad1.log 2>&1 && fail "a version constraint was accepted"
grep -q "@pkg_config names packages only" bad1.log || fail "the version refusal" bad1.log
printf '@cflags("-DA=1; rm -rf x")\nmain() { println(1) }\n' > bad2.ae
"$AETHERC" bad2.ae bad2.c > bad2.log 2>&1 && fail "a shell character in @cflags was accepted"
grep -q "@cflags expects C compiler flags" bad2.log || fail "the @cflags refusal" bad2.log
printf '@pkg_config("x", optional, define: "1X")\nmain() { println(1) }\n' > bad3.ae
"$AETHERC" bad3.ae bad3.c > bad3.log 2>&1 && fail "a define that is no C name was accepted"
grep -q "names one C macro" bad3.log || fail "the define refusal" bad3.log

# The build: pkg-config with the test's own packages.
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
        echo "  [PASS] $NAME: header lines and refusals (the pkg-config build is not run on Windows)"
        exit 0 ;;
esac
command -v pkg-config >/dev/null 2>&1 || {
    echo "  [PASS] $NAME: header lines and refusals (no pkg-config here for the build)"
    exit 0
}
CC_BIN="${AE_CC:-${CC:-cc}}"
mkdir pc
printf 'int aetest_answer(void) { return 42; }\n' > pc/aetest.c
(cd pc && $CC_BIN -c aetest.c -o aetest.o && ar rcs libaetest.a aetest.o) > cc.log 2>&1 \
    || fail "building the test's library" cc.log
cat > pc/aetest-req.pc <<PC
Name: aetest-req
Description: the module_build_flags test's required package
Version: 1.0
Cflags: -DAETEST_REQ=11
Libs: -L$WORK/pc -laetest
PC
cat > pc/aetest-opt.pc <<PC
Name: aetest-opt
Description: the module_build_flags test's optional package
Version: 1.0
Cflags: -DAETEST_OPT=22
Libs:
PC
export PKG_CONFIG_PATH="$WORK/pc"
unset PKG_CONFIG

EXPECTED="cflags=7 req=11 lib=42 opt=22 absent=0 android=0"
OUT="$("$AE" run --lib lib app.ae 2>run.log)" || fail "ae run app.ae" run.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || fail "ae run printed: $OUT (expected $EXPECTED)"
"$AE" build --lib lib app.ae -o app > build.log 2>&1 || fail "ae build app.ae" build.log
OUT="$(./app)" || fail "the built program failed"
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || fail "ae build printed: $OUT (expected $EXPECTED)"

# The cache: what pkg-config answers is part of the key. Unchanged, the run
# is served from the cache; with the optional package gone, it is rebuilt
# without that package's define.
#
# From a toolchain tree and a cache of the test's own, as
# cache_key_runtime_headers does: the key covers build/contrib's archives,
# which install_contrib_resolves rebuilds in the shared tree during the
# sweep, and a run between two of them rightly missed (the v0.1014.0 macOS
# release build failed on it).
. "$ROOT/tests/lib/portable.sh"
TREE="$WORK/tree"
mkdir -p "$TREE/build" || fail "could not make the tree"
for f in ae aetherc libaether.a libaether.crt aether_manifest.o; do
    if [ -f "$ROOT/build/$f" ]; then
        cp "$ROOT/build/$f" "$TREE/build/" || fail "could not copy build/$f"
    fi
done
(cd "$ROOT" && find runtime std include -name '*.h' 2>/dev/null | copy_listed "$TREE") \
    || fail "could not copy the headers"
SHARED_AE="$AE"
AE="$TREE/build/ae"
export AETHER_HOME="$TREE" AETHER_CACHE_DIR="$WORK/cache"
OUT="$("$AE" run --lib lib app.ae 2>cold.log)" || fail "ae run (cold)" cold.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || fail "ae run (cold) printed: $OUT (expected $EXPECTED)"
"$AE" run --verbose --lib lib app.ae > warm.out 2> warm.log || fail "ae run (warm)" warm.log
grep -q "\[cache\] hit" warm.log || fail "an unchanged run was not served from the cache" warm.log
mv pc/aetest-opt.pc pc/aetest-opt.off
OUT="$("$AE" run --lib lib app.ae 2>gone.log)" || fail "ae run without the optional package" gone.log
WANT="cflags=7 req=11 lib=42 opt=0 absent=0 android=0"
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "$WANT" ] \
    || fail "with the optional package removed, ae run printed: $OUT (expected $WANT)"
mv pc/aetest-opt.off pc/aetest-opt.pc
AE="$SHARED_AE"
export AETHER_HOME="$ROOT"
unset AETHER_CACHE_DIR

# A required package pkg-config cannot find fails the build, by name.
"$AE" build --lib lib needs.ae -o needs > needs.log 2>&1 && fail "a missing required package built"
grep -q "pkg-config finds no package 'aetest-missing'" needs.log || fail "the missing package is not named" needs.log
grep -q "undefined reference" needs.log && fail "the missing package reached the link" needs.log
PKG_CONFIG=/nonexistent/pkg-config "$AE" build --lib lib app.ae -o app2 > nopc.log 2>&1 \
    && fail "a build with no pkg-config to run went on"
grep -q "could not run /nonexistent/pkg-config" nopc.log || fail "the missing pkg-config is not named" nopc.log

# A cross build links the modules' @link flags, and runs pkg-config only
# when PKG_CONFIG names the target's.
if command -v zig >/dev/null 2>&1; then
    mkdir -p lib/badlink
    printf 'exports(one)\n@link("-lno_such_lib_xyz")\none() -> int { return 1 }\n' > lib/badlink/module.ae
    printf 'import badlink\nmain() { println(badlink.one()) }\n' > badlink.ae
    "$AE" build --lib lib badlink.ae --target=x86_64-windows -o badlink.exe > cross1.log 2>&1 \
        && fail "a cross build linked without a module's @link library"
    grep -q "no_such_lib_xyz" cross1.log || fail "the cross link did not take the @link flag" cross1.log
    "$AE" build --lib lib app.ae --target=x86_64-windows -o app.exe > cross2.log 2>&1 \
        && fail "a cross build ran the host's pkg-config"
    grep -q "Set PKG_CONFIG to the" cross2.log || fail "the cross pkg-config refusal" cross2.log
fi

echo "  [PASS] $NAME: @cflags, @pkg_config (required, optional, missing) and per-platform arms reach the build"
