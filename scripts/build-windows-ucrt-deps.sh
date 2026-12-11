#!/bin/sh
# Build the static zlib and OpenSSL the Windows release's UCRT runtime links
# (#4013), with the C compiler `ae` installs when none is on PATH.
#
#   scripts/build-windows-ucrt-deps.sh <compiler-bin-dir> <prefix> [<download-dir>]
#
# <compiler-bin-dir> holds that compiler's gcc.exe and ar.exe (ae puts it in
# %USERPROFILE%\.aether\tools\mingw64\bin; WINLIBS_TAG in tools/ae.c pins it).
# <prefix> receives include/, lib/libz.a, lib/libssl.a, lib/libcrypto.a and
# lib/pkgconfig/{zlib,openssl,libssl,libcrypto}.pc. A prefix that already
# holds the stamp below for these versions and this compiler is left as it is,
# so CI can cache it.
#
# Why: the release's libaether.a is built by MSYS2 MINGW64 (msvcrt), which a
# UCRT compiler cannot link (archive_crt_check, #3813), and that compiler,
# WinLibs, ships no OpenSSL or zlib, so a program linking `-lssl -lcrypto -lz`
# found none. These are the libraries the UCRT lib/ of the release carries
# beside its own libaether.a (scripts/stage-windows-ucrt.sh).
#
# The versions follow the MSYS2 packages the msvcrt archive is built against
# (OpenSSL 3.6, zlib 1.3.2), so both archives are built against the same
# library lines. The digests are pinned and checked before anything is
# unpacked: OpenSSL's as published beside the tarball, zlib's of the release
# asset whose signature (Mark Adler, 5ED4 6A67 21D3 6558 7791 E2AA 783F CD8E
# 58BC AFBA) verified when the pin was taken.
#
# Needs a POSIX shell with perl and make (MSYS2: OpenSSL's Configure for
# mingw64 is run with MSYS2's perl, as MSYS2's own packages are built).
set -eu

ZLIB_VERSION=1.3.2
ZLIB_SHA256=bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
ZLIB_URL="https://github.com/madler/zlib/releases/download/v$ZLIB_VERSION/zlib-$ZLIB_VERSION.tar.gz"
OPENSSL_VERSION=3.6.5
OPENSSL_SHA256=a2157c2830efdec3788939b00c9b0638306d3f0bbb76dc4832ee503bb397df98
OPENSSL_URL="https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL_VERSION/openssl-$OPENSSL_VERSION.tar.gz"

[ $# -ge 2 ] || { echo "usage: $0 <compiler-bin-dir> <prefix> [<download-dir>]" >&2; exit 2; }
ccbin="$(cd "$1" && pwd)"
prefix="$2"
dl="${3:-$prefix.dl}"
[ -x "$ccbin/gcc.exe" ] || [ -x "$ccbin/gcc" ] || { echo "$0: no gcc in $ccbin" >&2; exit 1; }
command -v perl >/dev/null 2>&1 || { echo "$0: OpenSSL's Configure needs perl" >&2; exit 1; }

PATH="$ccbin:$PATH"
export PATH
cc_id="$(gcc -dumpmachine) $(gcc -dumpfullversion)"
case "$(gcc -dM -E -include _mingw.h - </dev/null 2>/dev/null | grep -c '_UCRT\b')" in
    0) echo "$0: $ccbin/gcc does not target UCRT ($cc_id)" >&2; exit 1 ;;
esac

stamp="zlib $ZLIB_VERSION $ZLIB_SHA256; openssl $OPENSSL_VERSION $OPENSSL_SHA256; $cc_id"
if [ -f "$prefix/.stamp" ] && [ "$(cat "$prefix/.stamp")" = "$stamp" ]; then
    echo "$prefix: up to date ($stamp)"
    exit 0
fi
rm -rf "$prefix"
mkdir -p "$prefix/include" "$prefix/lib/pkgconfig" "$dl"
prefix="$(cd "$prefix" && pwd)"

# fetch URL FILE SHA256: downloads unless present, then checks the digest.
fetch() {
    [ -f "$dl/$2" ] || curl -fsSL --retry 5 --retry-delay 5 -o "$dl/$2.part" "$1"
    [ -f "$dl/$2" ] || mv "$dl/$2.part" "$dl/$2"
    got="$(sha256sum "$dl/$2" | cut -d' ' -f1)"
    if [ "$got" != "$3" ]; then
        echo "$0: $2 has SHA-256 $got, not the pinned $3" >&2
        rm -f "$dl/$2"
        exit 1
    fi
}
fetch "$ZLIB_URL" "zlib-$ZLIB_VERSION.tar.gz" "$ZLIB_SHA256"
fetch "$OPENSSL_URL" "openssl-$OPENSSL_VERSION.tar.gz" "$OPENSSL_SHA256"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
jobs="${BUILD_PAR:-$(nproc 2>/dev/null || echo 2)}"

# zlib: its own MinGW makefile, the static library only.
tar -xzf "$dl/zlib-$ZLIB_VERSION.tar.gz" -C "$work"
(cd "$work/zlib-$ZLIB_VERSION" &&
    make -f win32/Makefile.gcc -j"$jobs" libz.a CC=gcc AR=ar RC=windres >/dev/null)
cp "$work/zlib-$ZLIB_VERSION/zlib.h" "$work/zlib-$ZLIB_VERSION/zconf.h" "$prefix/include/"
cp "$work/zlib-$ZLIB_VERSION/libz.a" "$prefix/lib/"
cat > "$prefix/lib/pkgconfig/zlib.pc" <<EOF
prefix=$prefix
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: $ZLIB_VERSION
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF

# OpenSSL: static libraries and headers, no apps, tests or docs.
tar -xzf "$dl/openssl-$OPENSSL_VERSION.tar.gz" -C "$work"
(cd "$work/openssl-$OPENSSL_VERSION" &&
    CC=gcc AR=ar RANLIB=ranlib RC=windres perl Configure mingw64 no-shared no-tests no-docs \
        no-apps --prefix="$prefix" --libdir=lib --openssldir="$prefix/ssl" >/dev/null &&
    make -j"$jobs" build_libs >/dev/null &&
    make install_dev >/dev/null)
for f in libssl.a libcrypto.a pkgconfig/openssl.pc pkgconfig/libssl.pc pkgconfig/libcrypto.pc; do
    [ -f "$prefix/lib/$f" ] || { echo "$0: OpenSSL installed no lib/$f" >&2; exit 1; }
done
# install_dev puts the shared import libraries' names nowhere here (no-shared),
# and the static archives are what a -static link takes.
rm -f "$prefix"/lib/*.dll.a

printf '%s\n' "$stamp" > "$prefix/.stamp"
echo "$prefix: $stamp"
