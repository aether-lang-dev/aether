#!/bin/sh
# Add the UCRT lib directory to a staged Windows release (#4013).
#
#   scripts/stage-windows-ucrt.sh <compiler-bin-dir> <deps-prefix> <release-dir>
#
# <release-dir> is what scripts/stage-release.sh staged from the MSYS2
# MINGW64 build: its lib/ holds libaether.a for msvcrt and mingw-w64 15.
# <compiler-bin-dir> is the compiler `ae` installs when none is on PATH
# (WinLibs, UCRT, WINLIBS_TAG in tools/ae.c); <deps-prefix> holds the zlib
# and OpenSSL scripts/build-windows-ucrt-deps.sh built with it.
#
# This tree is built again, whole, with that compiler first on PATH and
# pkg-config seeing only <deps-prefix>, and staged with stage-release.sh, the
# one definition of a release's lib/. Its lib/ becomes <release-dir>/lib/ucrt/
# with libssl.a, libcrypto.a and libz.a beside it. `ae` links that directory
# when the compiler refuses the first archive's C runtime (archive_crt_check),
# and a program that needs TLS or zlib finds the libraries on the same -L:
# WinLibs has neither, and before this a build with it compiled the runtime
# from source, with no OpenSSL and no zlib.
#
# Checked before anything is added: the new archive records UCRT, and it needs
# the same OpenSSL and zlib symbols as the first, so both runtimes were built
# with the same features.
#
# Run from the tree's root, in a POSIX shell with make (MSYS2).
set -eu

[ $# -eq 3 ] || { echo "usage: $0 <compiler-bin-dir> <deps-prefix> <release-dir>" >&2; exit 2; }
ccbin="$(cd "$1" && pwd)"
deps="$(cd "$2" && pwd)"
rel="$(cd "$3" && pwd)"
# The tree is the working directory: the release workflow runs this script
# from its own commit, outside the tree it stages (#4013).
root="$(pwd)"
[ -f "$root/Makefile" ] && [ -d "$root/runtime" ] || { echo "$0: run it from the root of an Aether tree" >&2; exit 2; }
[ -f "$rel/lib/libaether.a" ] || { echo "$0: no lib/libaether.a in $rel" >&2; exit 1; }
for f in libssl.a libcrypto.a libz.a pkgconfig/openssl.pc pkgconfig/zlib.pc; do
    [ -f "$deps/lib/$f" ] || { echo "$0: no lib/$f in $deps" >&2; exit 1; }
done

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
src="$work/src"
mkdir -p "$src"
# The tree as it is, without its builds.
(cd "$root" && tar --exclude=./build --exclude=./.git -cf - .) | tar -xf - -C "$src"

jobs="${BUILD_PAR:-$(nproc 2>/dev/null || echo 2)}"
(
    cd "$src"
    PATH="$ccbin:$PATH"
    PKG_CONFIG_LIBDIR="$deps/lib/pkgconfig"
    PKG_CONFIG_PATH=""
    # By path: the contrib archives' build defaults to `cc`, which WinLibs
    # does not have and MSYS2 does (its msvcrt compiler).
    CC="$ccbin/gcc"
    export PATH PKG_CONFIG_LIBDIR PKG_CONFIG_PATH CC
    # CC on the command line, over the Makefile's own pick, which wraps the
    # first gcc on PATH in the first ccache there: WinLibs ships one.
    make -j"$jobs" stdlib YAML=vendored CC="$CC" >"$work/build.log" 2>&1 || {
        tail -40 "$work/build.log" >&2
        echo "$0: the UCRT build failed" >&2
        exit 1
    }
    sh scripts/stage-release.sh build "$work/stage" --contrib-archives >"$work/stage.log" 2>&1 || {
        tail -40 "$work/stage.log" >&2
        echo "$0: staging the UCRT build failed" >&2
        exit 1
    }
) || exit 1

new="$work/stage/lib"
crt="$(head -n 1 "$new/libaether.crt" | tr -d '\r')"
[ "$crt" = "ucrt" ] || {
    echo "$0: the archive $ccbin/gcc built records '$crt', not ucrt" >&2; exit 1; }

# The OpenSSL and zlib symbols an archive needs, by name ('__imp_' dropped:
# how a header declares a function does not change which one is needed).
deps_defined="$work/deps.syms"
"$ccbin/nm" --defined-only "$deps/lib/libssl.a" "$deps/lib/libcrypto.a" "$deps/lib/libz.a" 2>/dev/null |
    awk 'NF == 3 { print $3 }' | sort -u > "$deps_defined"
needs() {
    "$ccbin/nm" -u "$1" 2>/dev/null | awk '{ print $NF }' | sed 's/^__imp_//' | sort -u |
        comm -12 - "$deps_defined"
}
needs "$rel/lib/libaether.a" > "$work/first.needs"
needs "$new/libaether.a" > "$work/ucrt.needs"
# comm, of coreutils: MSYS2's base has no cmp or diff.
only_first="$(comm -23 "$work/first.needs" "$work/ucrt.needs")"
only_ucrt="$(comm -13 "$work/first.needs" "$work/ucrt.needs")"
if [ -n "$only_first$only_ucrt" ]; then
    [ -z "$only_first" ] || printf 'only the first needs: %s\n' $only_first | head -20 >&2
    [ -z "$only_ucrt" ] || printf 'only the UCRT one needs: %s\n' $only_ucrt | head -20 >&2
    echo "$0: the UCRT archive needs other OpenSSL or zlib symbols than the first: the two were built with different features" >&2
    exit 1
fi
[ -s "$work/ucrt.needs" ] || {
    echo "$0: neither archive needs OpenSSL or zlib: the build found neither" >&2; exit 1; }

rm -rf "$rel/lib/ucrt"
mkdir -p "$rel/lib/ucrt"
(cd "$new" && tar -cf - .) | tar -xf - -C "$rel/lib/ucrt"
cp "$deps/lib/libssl.a" "$deps/lib/libcrypto.a" "$deps/lib/libz.a" "$rel/lib/ucrt/"
echo "$rel/lib/ucrt: $(cat "$rel/lib/ucrt/libaether.crt" | tr '\r\n' '  ')($(wc -l < "$work/ucrt.needs") OpenSSL and zlib symbols, as the first archive)"
