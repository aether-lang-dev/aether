#!/bin/sh
# #4097: a package library compiles in a dependency that keeps state
# (shared.counter's `var`). A program that imports the dependency from
# source as well had a second copy of that state and no word of it: the
# library stored 42, the program read 0. The catalog (schema 1.15) now
# records the modules whose state a library compiled in, and the importer
# warns. `--package host,shared` exports the dependency with the package,
# and a program with no source of it imports it from the library: one copy.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=binary_import_shared_state
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *)      SO_EXT=".so"; EXE="" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/client" "$WORK/"
cd "$WORK"
export AETHER_HOME="$ROOT"

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# The package alone: the program's own copy of shared.counter is another.
"$AE" build --emit=lib --package host --shared-runtime --lib src -o "client/libhost$SO_EXT" \
    >lib.log 2>&1 || fail "ae build --emit=lib --package host" lib.log
"$AE" lib-info "client/libhost$SO_EXT" >info.log 2>&1 || fail "ae lib-info" info.log
grep -q "Schema:[[:space:]]*1\.15" info.log || fail "the schema is not 1.15" info.log
grep -q -- "- shared.counter" info.log || fail "shared.counter is not recorded as compiled in" info.log
OUT="$(cd client && "$AE" run --lib . main.ae 2>../warn.log)" || fail "ae run against libhost" warn.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "42
0" ] || { echo "$OUT"; fail "the two copies did not print 42 then 0"; }
grep -q "compiled in module shared.counter, which this program compiles from source too" warn.log \
    || fail "no warning of the second copy" warn.log
grep -q "package <its package>,shared.counter" warn.log || fail "the warning names no remedy" warn.log

# Shared: the library exports shared.counter too, and the program has no
# source of it.
mkdir shared
cp client/main.ae shared/
"$AE" build --emit=lib --package host,shared --shared-runtime --lib src -o "shared/libhost$SO_EXT" \
    >lib2.log 2>&1 || fail "ae build --emit=lib --package host,shared" lib2.log
"$AE" lib-info "shared/libhost$SO_EXT" >info2.log 2>&1 || fail "ae lib-info (shared)" info2.log
grep -q "module: shared.counter" info2.log || fail "shared.counter is not exported" info2.log
if grep -q "Compiled-in modules" info2.log; then fail "an exported module is listed as compiled in" info2.log; fi
OUT="$(cd shared && "$AE" run --lib . main.ae 2>../run2.log)" || fail "ae run against the shared libhost" run2.log
[ "$(printf '%s' "$OUT" | tr -d '\r')" = "42
42" ] || { echo "$OUT"; fail "the shared copy did not print 42 twice"; }
if grep -q "Warning" run2.log; then fail "a warning with one copy" run2.log; fi

echo "  [PASS] $NAME: a second copy of a dependency's state is warned of, and --package shares one"
