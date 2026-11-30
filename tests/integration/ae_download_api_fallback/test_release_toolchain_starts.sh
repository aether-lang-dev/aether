#!/bin/bash
# A release whose toolchain does not start on this machine is not installed
# (#3899), by `ae version install` (and so `ae install` and `ae upgrade`,
# which switches only after an install succeeds) or by get.sh.
#
# The 0.948.0 to 0.953.0 macOS arm64 releases loaded Homebrew's libnghttp2,
# brotli, openssl@4, pcre2 and zstd by absolute path; on a Mac without those
# formulae dyld aborted ae and aetherc at launch, and `ae upgrade` installed
# and switched to them all the same. The release here (mock_github.py, the
# web mode, as test_release_digest_verified.sh uses) has an aetherc that
# fails the way such a binary does: it prints dyld's message and aborts, and
# its file names the Homebrew library, as the load commands of the real one
# did. Pinned, for ae and (on POSIX) for get.sh:
#   1. the install is refused and nothing is left behind,
#   2. the output names the binary that did not start and what it printed,
#   3. it prints the `brew install` line for the formula the binary loads.
# A release whose toolchain starts installs as before: the other tests here
# install one. Nothing touches the public internet; HOME and USERPROFILE are
# redirected so the real ~/.aether is never touched.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
. "$ROOT/tests/lib/portable.sh"
. "$ROOT/tests/lib/server_jobs.sh"
AE="$ROOT/build/ae"
[ -x "$AE" ] || [ -x "$AE.exe" ] || { echo "  [SKIP] release_toolchain_starts: ae not built"; exit 0; }
command -v python3 >/dev/null 2>&1 || { echo "  [SKIP] release_toolchain_starts: python3 needed for the mock"; exit 0; }
command -v curl >/dev/null 2>&1 || { echo "  [SKIP] release_toolchain_starts: curl needed"; exit 0; }

WIN=0
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) WIN=1 ;;
esac
native_path() {
    if [ "$WIN" = 1 ]; then cygpath -m "$1"; else printf '%s' "$1"; fi
}

TMP="$(mktemp -d)"
SRV_PID=""
cleanup() { stop_server "$SRV_PID"; rm -rf "$TMP"; return 0; }
trap cleanup EXIT
fail() {
    echo "  [FAIL] release_toolchain_starts: $1"
    [ -n "$2" ] && [ -f "$2" ] && sed 's/^/        /' "$2"
    exit 1
}

PLAT="$("$AE" version 2>&1 | tr -d '\r' | sed -n 's/^Platform:[[:space:]]*//p' | head -1)"
[ -n "$PLAT" ] || { echo "  [SKIP] release_toolchain_starts: cannot read the platform from 'ae version'"; exit 0; }
[ "$PLAT" = unsupported ] && { echo "  [SKIP] release_toolchain_starts: no release build for this host ($(uname -s))"; exit 0; }

DYLD_MSG='dyld[4242]: Library not loaded: /opt/homebrew/opt/libnghttp2/lib/libnghttp2.14.dylib'
mkdir -p "$TMP/pkg/bin" "$TMP/pkg/lib/aether" "$TMP/pkg/share/aether" "$TMP/rel"
{ printf '!<arch>\n'; head_c 70000 /dev/urandom; } > "$TMP/pkg/lib/aether/libaether.a"
head_c 20000 /dev/urandom > "$TMP/pkg/share/aether/pad.bin"
echo 0.9.9 > "$TMP/pkg/VERSION"
case "$PLAT" in
    windows*)
        # Windows runs only executables, so the two stand-ins are compiled:
        # an ae that prints and exits 0, an aetherc that fails as above.
        CC_BIN="${CC:-gcc}"
        command -v "$CC_BIN" >/dev/null 2>&1 \
            || { echo "  [SKIP] release_toolchain_starts: no C compiler for the Windows stand-ins"; exit 0; }
        cat > "$TMP/standin.c" <<EOF
#include <stdio.h>
int main(void) {
#ifdef FAIL
    fprintf(stderr, "%s\n", "$DYLD_MSG");
    return 134;
#else
    puts("ae 0.9.9");
    return 0;
#endif
}
EOF
        "$CC_BIN" -o "$TMP/pkg/bin/ae.exe" "$TMP/standin.c" || fail "could not build the ae stand-in"
        "$CC_BIN" -DFAIL -o "$TMP/pkg/bin/aetherc.exe" "$TMP/standin.c" || fail "could not build the aetherc stand-in"
        ASSET="aether-0.9.9-$PLAT.zip"
        powershell -NoProfile -Command "Compress-Archive -Path '$(native_path "$TMP/pkg")/*' -DestinationPath '$(native_path "$TMP/rel/$ASSET")'" \
            >/dev/null 2>&1 || fail "could not make the zip"
        ;;
    *)
        printf '#!/bin/sh\necho ae 0.9.9\n' > "$TMP/pkg/bin/ae"
        printf '#!/bin/sh\necho "%s" >&2\nexit 134\n' "$DYLD_MSG" > "$TMP/pkg/bin/aetherc"
        chmod 755 "$TMP/pkg/bin/ae" "$TMP/pkg/bin/aetherc"
        ASSET="aether-0.9.9-$PLAT.tar.gz"
        ( cd "$TMP/pkg" && COPYFILE_DISABLE=1 tar -czf "$TMP/rel/$ASSET" . ) || fail "could not make the archive"
        ;;
esac

PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
BASE="http://127.0.0.1:$PORT"
: > "$TMP/rel/requests.log"
python3 "$SCRIPT_DIR/mock_github.py" "$PORT" "$(native_path "$TMP/rel")" web >/dev/null 2>&1 &
SRV_PID=$!
i=0
until curl -s -o /dev/null "$BASE/" 2>/dev/null; do
    i=$((i + 1))
    [ "$i" -lt 50 ] || { echo "  [SKIP] release_toolchain_starts: mock server did not start"; exit 0; }
    sleep 0.1
done

# ae ---------------------------------------------------------------------------
H="$TMP/home"; mkdir -p "$H"
( env -u GITHUB_TOKEN -u GH_TOKEN HOME="$H" USERPROFILE="$(native_path "$H")" \
    AE_GITHUB_WEB_BASE="$BASE" AE_GITHUB_API_BASE="$BASE" \
    "$AE" version install v0.9.9 ) > "$TMP/ae.log" 2>&1 \
    && fail "ae installed a toolchain that does not start" "$TMP/ae.log"
grep -q "does not start on this machine" "$TMP/ae.log" || fail "ae did not say the toolchain does not start" "$TMP/ae.log"
grep -q "Library not loaded" "$TMP/ae.log" || fail "ae did not show what the binary printed" "$TMP/ae.log"
grep -q "brew install libnghttp2" "$TMP/ae.log" || fail "ae did not name the formula to install" "$TMP/ae.log"
[ -e "$H/.aether/versions/v0.9.9" ] && fail "a toolchain that does not start was left installed" "$TMP/ae.log"

# get.sh -----------------------------------------------------------------------
# get.sh installs prebuilt .tar.gz archives on Linux, macOS and FreeBSD only.
if [ "$WIN" = 0 ] && [ -f "$ROOT/get.sh" ]; then
    PFX="$TMP/prefix"
    ( env -u GITHUB_TOKEN -u GH_TOKEN PREFIX="$PFX" AE_GITHUB_WEB_BASE="$BASE" \
        AE_GITHUB_API_BASE="$BASE" sh "$ROOT/get.sh" v0.9.9 ) > "$TMP/get.log" 2>&1 \
        && fail "get.sh installed a toolchain that does not start" "$TMP/get.log"
    grep -q "does not start on this machine" "$TMP/get.log" || fail "get.sh did not say the toolchain does not start" "$TMP/get.log"
    grep -q "brew install libnghttp2" "$TMP/get.log" || fail "get.sh did not name the formula to install" "$TMP/get.log"
    [ -e "$PFX/bin/ae" ] && fail "get.sh installed a toolchain that does not start" "$TMP/get.log"
    grep -q "from source" "$TMP/get.log" && fail "get.sh fell back to a source build" "$TMP/get.log"
fi

echo "  [PASS] release_toolchain_starts: a toolchain that does not start is refused, with the brew line"
exit 0
