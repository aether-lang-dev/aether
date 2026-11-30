#!/bin/sh
# Issue #3899: the toolchain's own binaries, ae and aetherc, link the
# system's libraries and nothing else.
#
# History. The macOS arm64 release ae and aetherc recorded Homebrew's
# libnghttp2, brotli, openssl@4, pcre2 and zstd by absolute path
# (/opt/homebrew/opt/...), so on a Mac without those formulae both aborted at
# launch ("dyld: Library not loaded"), and `ae upgrade` left a toolchain that
# could not start. Neither tool calls any of them: aetherc linked the whole of
# std (std.net, std.http, std.regex, the codecs) and so their libraries, and
# ae was linked with the same library list, which macOS's ld keeps whether or
# not anything calls it. Now aetherc links only the std code the compiler
# calls (AETHERC_STD_SRC) and both link only AETHER_SYSTEM_LDFLAGS.
#
# Checked three ways, each where the platform shows it:
#   - no symbol of an optional library is defined in or imported by either
#     binary (nm; a static Windows link shows them as defined, a dynamic one
#     as undefined imports);
#   - an ELF binary records none of them as NEEDED (a linker without
#     --as-needed keeps a library nobody calls);
#   - a Mach-O binary loads nothing outside /usr/lib and /System (otool -L),
#     the rule the release workflow applies to what it ships.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
EXT=""
[ -f "$ROOT/build/aetherc.exe" ] && EXT=".exe"
AE="$ROOT/build/ae$EXT"
AETHERC="$ROOT/build/aetherc$EXT"
if [ ! -f "$AE" ] || [ ! -f "$AETHERC" ]; then
    echo "  [SKIP] toolchain_system_libs: ae or aetherc not built"; exit 0
fi
fail=0

# One entry point of each library the stdlib can link: OpenSSL, zlib,
# nghttp2, PCRE2 (system or vendored), brotli, zstd and a system libfyaml.
SYMS='SSL_CTX_new|inflateInit2_|nghttp2_session_server_new|pcre2_compile_8|BrotliEncoderCreateInstance|BrotliDecoderCreateInstance|ZSTD_createCCtx|ZSTD_createDCtx|fy_document_build_from_string'
# The same libraries by file name, as a load command or NEEDED entry names them.
LIBS='libssl|libcrypto|libz[.-]|libnghttp2|libpcre2|libbrotli|libzstd|libfyaml'

checked=""
if command -v nm >/dev/null 2>&1; then
    for b in "$AE" "$AETHERC"; do
        hits="$(nm "$b" 2>/dev/null | grep -E " _?($SYMS)(@[^ ]*)?\$")"
        if [ -n "$hits" ]; then
            echo "  [FAIL] toolchain_system_libs: $(basename "$b") carries optional-library symbols"
            echo "$hits" | head -8 | sed 's/^/        /'; fail=1
        fi
    done
    checked="$checked symbols"
fi

if command -v otool >/dev/null 2>&1; then
    for b in "$AE" "$AETHERC"; do
        # The first line names the file itself; a sanitizer build's runtime
        # (libclang_rt) is the instrumented build's own and is let through.
        bad="$(otool -L "$b" 2>/dev/null | tail -n +2 | awk '{print $1}' \
               | grep -vE '^/usr/lib/|^/System/' | grep -v 'libclang_rt')"
        if [ -n "$bad" ]; then
            echo "  [FAIL] toolchain_system_libs: $(basename "$b") loads libraries outside /usr/lib and /System"
            echo "$bad" | sed 's/^/        /'; fail=1
        fi
    done
    checked="$checked load-commands"
elif command -v objdump >/dev/null 2>&1 && [ -z "$EXT" ]; then
    for b in "$AE" "$AETHERC"; do
        needed="$(objdump -p "$b" 2>/dev/null | awk '$1 == "NEEDED" {print $2}')"
        bad="$(echo "$needed" | grep -E "^($LIBS)")"
        if [ -n "$bad" ]; then
            echo "  [FAIL] toolchain_system_libs: $(basename "$b") records optional libraries as NEEDED"
            echo "$bad" | sed 's/^/        /'; fail=1
        fi
    done
    checked="$checked NEEDED"
fi

if [ -z "$checked" ]; then
    echo "  [SKIP] toolchain_system_libs: no nm, otool or objdump to read the binaries with"; exit 0
fi
[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] toolchain_system_libs: ae and aetherc link only system libraries (checked:$checked)"
exit 0
