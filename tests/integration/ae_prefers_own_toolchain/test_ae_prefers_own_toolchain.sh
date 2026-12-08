#!/bin/sh
# An ae whose own prefix holds a whole toolchain runs that toolchain, not the
# one an unrelated $AETHER_HOME names.
#
# install.sh sets AETHER_HOME to ~/.aether. A release archive extracted
# anywhere else and put first on PATH (the README's Windows steps, or a
# second version tried beside an install) then compiled with the install's
# aetherc and runtime: `ae version` warned that ae and aetherc disagreed, and
# every program was built by the older compiler. The ae that lives inside
# $AETHER_HOME is the managed install and still follows $AETHER_HOME, whose
# current/ is what `ae use` switches.
#
# Two prefixes, each an installed layout (bin/ae, bin/aetherc, lib/aether):
#   own    an extracted release;
#   other  the install AETHER_HOME names.
# `ae version` prints the aetherc it resolved; each case checks which one.
# HOME is a scratch directory, so no install of the machine's is read.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=ae_prefers_own_toolchain

EXE=""
[ -f "$ROOT/build/ae.exe" ] && EXE=".exe"
[ -x "$ROOT/build/ae$EXE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }
[ -x "$ROOT/build/aetherc$EXE" ] || { echo "  [SKIP] $NAME: aetherc not built"; exit 0; }

TMP="$(mktemp -d)"
mkdir -p "$TMP/home"
trap 'rm -rf "$TMP"' EXIT

make_prefix() {
    mkdir -p "$1/bin" "$1/lib/aether" "$1/share/aether"
    cp "$ROOT/build/ae$EXE" "$1/bin/ae$EXE"
    cp "$ROOT/build/aetherc$EXE" "$1/bin/aetherc$EXE"
    : > "$1/lib/aether/libaether.a"
}
make_prefix "$TMP/own"
make_prefix "$TMP/other"

# The aetherc line of `ae version`, as a path with forward slashes.
resolved() {
    grep '^aetherc:' "$1" | sed 's/^aetherc:[[:space:]]*//; s/[[:space:]](.*$//; s#\\#/#g'
}

fails=0
check() {   # label, log, expected directory under $TMP
    got="$(resolved "$2")"
    case "$got" in
        *"/$3/bin/aetherc"*) echo "  [PASS] $NAME: $1" ;;
        *) echo "  [FAIL] $NAME: $1: resolved aetherc '$got', expected $3/bin/aetherc"
           sed 's/^/        /' "$2" | head -8
           fails=$((fails + 1)) ;;
    esac
}

# An extracted release with AETHER_HOME naming another install: its own.
env -u AETHER_HOME HOME="$TMP/home" USERPROFILE="$TMP/home" AETHER_HOME="$TMP/other" "$TMP/own/bin/ae$EXE" version \
    >"$TMP/own.log" 2>&1
check "an ae beside a whole toolchain runs it, not AETHER_HOME's" "$TMP/own.log" own

# The ae inside AETHER_HOME: AETHER_HOME's, as before.
env -u AETHER_HOME HOME="$TMP/home" USERPROFILE="$TMP/home" AETHER_HOME="$TMP/other" "$TMP/other/bin/ae$EXE" version \
    >"$TMP/home.log" 2>&1
check "the ae inside AETHER_HOME follows AETHER_HOME" "$TMP/home.log" other

# Without AETHER_HOME, the extracted release is found from where ae is.
env -u AETHER_HOME HOME="$TMP/home" USERPROFILE="$TMP/home" "$TMP/own/bin/ae$EXE" version >"$TMP/none.log" 2>&1
check "without AETHER_HOME, the toolchain beside ae" "$TMP/none.log" own

[ "$fails" -eq 0 ] || exit 1
exit 0
