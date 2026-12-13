#!/bin/sh
# When ae compiles the runtime from source (no usable libaether.a: the
# release's msvcrt archive and the UCRT GCC ae downloads on Windows, or any
# --trace build), programs link as they do against the archive.
#
#   1. A program that grants permissions (std.sandbox) links and runs. The
#      fallback compiled aether_sandbox.c without AETHER_HAS_SANDBOX, which
#      the Makefile passes to every runtime source, so the file compiled to
#      nothing and the link failed: undefined aether_sandbox_push.
#   2. A program that imports std.http links where OpenSSL does not. The
#      fallback compiles the runtime without AETHER_HAS_OPENSSL, so the
#      runtime needs no -lssl, yet the toolchain's baked-in OpenSSL flags
#      were passed and the link failed with "cannot find -lssl". A
#      compiler stand-in that refuses every command naming -lssl or
#      -lcrypto plays the box without OpenSSL; it is a small C program, as
#      a .cmd file would cut the runtime's compile lines at cmd's 8191
#      characters.
#   3. Where OpenSSL does link, the fallback keeps it on the link: a user
#      module's @link("-lssl") still gets the library.
#   4. A program that imports a binary library (`ae build --lib out app.ae`)
#      links it. The Windows fallback's link line left out the libraries the
#      binary-import prepass found, so every call into one was an undefined
#      reference (aether_<lib>_*), on any Windows box whose GCC is on
#      another C runtime than the release's archive. --lib out/libfoo.dll
#      passed as --extra linked it; the archive's link line always had it.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=ae_source_fallback_links

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] $NAME: ae not built"
    exit 0
fi
REAL_CC="$(command -v gcc 2>/dev/null || command -v cc 2>/dev/null)"
if [ -z "$REAL_CC" ]; then
    echo "  [SKIP] $NAME: no gcc or cc"
    exit 0
fi

WIN=0
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) WIN=1 ;;
esac

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
AETHER_CACHE_DIR="$TMP/cache"
export AETHER_CACHE_DIR
unset AETHER_HOME AE_CC CC
fails=0
fail() { echo "  [FAIL] $NAME: $1"; fails=$((fails + 1)); }

# 1. std.sandbox on the runtime compiled from source.
cat > "$TMP/grants.ae" <<'AE'
import std.fs
import std.sandbox

main() {
    grants = sandbox.new("t") {
        grant_fs_read("*.txt")
    }
    sandbox.enforce(grants) callback {
        _, err = fs.read("secret.key")
        if err != "" {
            println("refused")
        }
    }
    sandbox.free(grants)
}
AE
if ! (cd "$TMP" && "$AE" build --trace grants.ae -o grants) > "$TMP/grants.log" 2>&1; then
    fail "a std.sandbox program did not link on the runtime compiled from source: $(grep -m1 -i 'undefined\|error' "$TMP/grants.log" | cut -c1-200)"
elif [ "$("$TMP/grants" 2>/dev/null | tr -d '\r')" != "refused" ]; then
    fail "the std.sandbox program built from source did not print 'refused'"
fi

# 2. std.http where OpenSSL does not link.
cat > "$TMP/http.ae" <<'AE'
import std.http

main() {
    println("http ok")
}
AE
cat > "$TMP/nossl.c" <<'C'
/* A C compiler for a box without OpenSSL: refuses any command that names
 * -lssl or -lcrypto, and runs the real compiler (AE_TEST_REAL_CC) on the
 * rest, with the command line as it came. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
int main(void) {
    const wchar_t* line = GetCommandLineW();
    if (*line == L'"') { line++; while (*line && *line != L'"') line++; if (*line) line++; }
    else { while (*line && *line != L' ' && *line != L'\t') line++; }
    if (wcsstr(line, L"-lssl") || wcsstr(line, L"-lcrypto")) return 1;
    const char* real = getenv("AE_TEST_REAL_CC");
    if (!real) return 2;
    size_t n = strlen(real) + wcslen(line) + 8;
    wchar_t* cmd = malloc(n * sizeof(wchar_t));
    if (!cmd) return 2;
    swprintf(cmd, n, L"\"%hs\"%ls", real, line);
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return 2;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 2;
    GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}
#else
#include <unistd.h>
int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++)
        if (strstr(argv[i], "-lssl") || strstr(argv[i], "-lcrypto")) return 1;
    const char* real = getenv("AE_TEST_REAL_CC");
    if (!real) return 2;
    argv[0] = (char*)real;
    execv(real, argv);
    return 2;
}
#endif
C
mkdir -p "$TMP/nossl"
if ! "$REAL_CC" -O1 -o "$TMP/nossl/cc" "$TMP/nossl.c" > "$TMP/nossl.log" 2>&1; then
    fail "could not build the stand-in compiler"
else
    NOSSL="$TMP/nossl/cc"
    real="$REAL_CC"
    if [ "$WIN" = 1 ]; then
        NOSSL="$(cygpath -m "$TMP/nossl/cc.exe")"
        real="$(cygpath -w "$REAL_CC")"
    fi
    if ! (cd "$TMP" && AE_TEST_REAL_CC="$real" CC="$NOSSL" "$AE" build -v --trace http.ae -o http) > "$TMP/http.log" 2>&1; then
        fail "a std.http program did not link on the runtime compiled from source where OpenSSL does not link: $(grep -m1 -i 'cannot find\|undefined\|error' "$TMP/http.log" | cut -c1-200)"
    elif [ "$("$TMP/http" 2>/dev/null | tr -d '\r')" != "http ok" ]; then
        fail "the std.http program built without OpenSSL did not print 'http ok'"
    elif grep -q -- '-lssl' "$TMP/http.log" &&
         ! grep -q '^\[toolchain\] openssl does not link here' "$TMP/http.log"; then
        fail "-v does not say OpenSSL was left off the link"
    fi
fi

# 3. Where OpenSSL links, it stays on the link.
printf 'int main(void) { return 0; }\n' > "$TMP/probe.c"
static=""
[ "$WIN" = 1 ] && static="-static"   # as ae links on Windows
if "$REAL_CC" $static "$TMP/probe.c" -o "$TMP/probe" -lssl -lcrypto > /dev/null 2>&1; then
    if ! (cd "$TMP" && "$AE" build -v --trace http.ae -o http2) > "$TMP/http2.log" 2>&1; then
        fail "a std.http program did not link on the runtime compiled from source where OpenSSL links"
    elif grep -q '^\[toolchain\] openssl does not link here' "$TMP/http2.log"; then
        fail "OpenSSL links here, but the fallback left it off the link"
    fi
fi

# 4. A binary library imported by a program built on the runtime from source.
EXE=""
SO_EXT=".so"
[ "$(uname -s 2>/dev/null)" = Darwin ] && SO_EXT=".dylib"
[ "$WIN" = 1 ] && { SO_EXT=".dll"; EXE=".exe"; }
mkdir -p "$TMP/binlib/src" "$TMP/binlib/out"
printf 'exports(twice)\n\ntwice(n: int) -> int {\n    return n * 2\n}\n' > "$TMP/binlib/src/twice.ae"
printf 'import twice\n\nmain() {\n    println("${twice.twice(21)}")\n}\n' > "$TMP/binlib/use.ae"
if ! (cd "$TMP/binlib/src" && "$AE" build --emit=lib twice.ae -o "$TMP/binlib/out/libtwice$SO_EXT") \
        > "$TMP/binlib.log" 2>&1; then
    fail "could not build the binary library: $(grep -m1 -i 'error' "$TMP/binlib.log" | cut -c1-200)"
elif ! (cd "$TMP/binlib" && "$AE" build --trace --lib out use.ae -o use) > "$TMP/use.log" 2>&1; then
    fail "a program importing a binary library did not link on the runtime compiled from source: $(grep -m1 -i 'undefined\|error' "$TMP/use.log" | cut -c1-200)"
elif [ "$("$TMP/binlib/use$EXE" 2>/dev/null | tr -d '\r')" != "42" ]; then
    fail "the program importing a binary library, built from source, did not print 42"
fi

if [ "$fails" -eq 0 ]; then
    echo "  [PASS] $NAME"
    exit 0
fi
exit 1
