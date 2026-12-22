#!/bin/sh
# #4159: a build that compiles the runtime from source (a compiler on another
# C runtime than libaether.a's, or --trace) ignored --shared-runtime: the
# library and the program each linked a static runtime of their own, each
# with its own scheduler, config and state. Here the state is the program's
# arguments, which its main gives the runtime: the library, on a copy no main
# ran, saw none.
#
# --trace takes the source path with any compiler. The library is built
# --shared-runtime; the program, which imports it, is too. Both must link the
# one shared runtime built from source (`ae build -v`: "[cache] shared
# runtime: ... (built)", then "(hit)"), and the library sees the program's
# arguments, on a first run and on a cached one.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=shared_runtime_from_source
[ -x "$AE" ] || [ -x "$AE.exe" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll" ;;
    Darwin) SO_EXT=".dylib" ;;
    *)      SO_EXT=".so" ;;
esac
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK" || exit 1
export AETHER_HOME="$ROOT"
AETHER_CACHE_DIR="$WORK/cache"
export AETHER_CACHE_DIR
fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}
"$AE" build -v --trace --emit=lib --package rtlib --shared-runtime --with=os --lib src -o "librtlib$SO_EXT" \
    >lib.log 2>&1 || fail "ae build --emit=lib --shared-runtime --trace" lib.log
# The program must find the library, not the source.
mv src source
"$AE" build -v --trace --lib . app.ae -o app >app.log 2>&1 || fail "ae build app.ae against the library" app.log
EXPECTED="one runtime"
for run in first cached; do
    OUT="$("$AE" run --trace --lib . app.ae 2>"run_$run.log")" \
        || fail "the $run run of app.ae failed" "run_$run.log"
    [ "$(printf '%s' "$OUT" | tr -d '\r')" = "$EXPECTED" ] || { echo "$OUT"; fail "the $run run printed the wrong lines"; }
done
grep -q "^\[cache\] shared runtime: .* (built)" lib.log \
    || fail "the library did not link a shared runtime built from source" lib.log
grep -q "^\[cache\] shared runtime: .* (hit)" app.log \
    || fail "the program did not link the library's shared runtime" app.log
echo "  [PASS] $NAME: with the runtime compiled from source, --shared-runtime gives the library and the program one runtime"
