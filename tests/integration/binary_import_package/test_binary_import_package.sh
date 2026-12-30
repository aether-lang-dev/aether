#!/bin/sh
# #2297: a package of modules built as one library, imported by module.
#
# `ae build --emit=lib --package gamekit` builds every module under
# src/gamekit/ (gamekit.core, gamekit.math) into libgamekit. Each module's
# exported functions get a stable wrapper, aether_gamekit_core__create, and
# the catalog (schema 1.4) says which module each belongs to; private ones
# (not in an exports list, or `_`-suffixed) stay out. A host's
# `import gamekit.core` with no source then resolves to the library.
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
[ -x "$AE" ] || { echo "  [SKIP] binary_import_package: ae not built"; exit 0; }

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *)      SO_EXT=".so"; EXE="" ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
cp -R "$SCRIPT_DIR/src" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK"

fail() {
    echo "  [FAIL] binary_import_package: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

AETHER_HOME="$ROOT" "$AE" build --emit=lib --package gamekit -o "libgamekit$SO_EXT" >lib.log 2>&1 \
    || fail "ae build --emit=lib --package gamekit" lib.log
[ -f "libgamekit$SO_EXT" ] || fail "libgamekit$SO_EXT not produced"

INFO="$(AETHER_HOME="$ROOT" "$AE" lib-info "./libgamekit$SO_EXT" 2>&1)" || fail "ae lib-info"
# 1.11: every catalog has the outcome slot (#2956) and the host ABI, the runtime ABI and the duties (#2957); an export returning a
# string (1.9, #2931), core.label never using its config (1.8, #2860) and
# the package's module records (1.6) are there too.
# 1.12: the package's structs are named by their module's path and their
# records say which module declares them, so the importer declares
# gamekit.math's Vec2 in math's stub and names it from core's.
echo "$INFO" | grep -q "Schema:[[:space:]]*1\.12" || { echo "$INFO"; fail "schema is not 1.12"; }
echo "$INFO" | grep -q "Requires:.*module_structs" || { echo "$INFO"; fail "module_structs is not a duty"; }
echo "$INFO" | grep -q "gamekit_math__Vec2" || { echo "$INFO"; fail "Vec2 is not named by its module's path"; }
echo "$INFO" | grep -q "String release:[[:space:]]*aether_gamekit_string_release" || { echo "$INFO"; fail "no string release named for gamekit"; }
echo "$INFO" | grep -q "config: never used" || { echo "$INFO"; fail "core.label is not recorded as never using its config"; }
echo "$INFO" | grep -q "c_symbol: aether_gamekit_core__create" \
    || { echo "$INFO"; fail "core.create is not exported as aether_gamekit_core__create"; }
echo "$INFO" | grep -q "module: gamekit.math" || { echo "$INFO"; fail "no function is attributed to gamekit.math"; }
echo "$INFO" | grep -q "\[builder\] label" || { echo "$INFO"; fail "core.label is not recorded as a builder (#2349)"; }
case "$INFO" in
    *secret*)       echo "$INFO"; fail "core.secret is not in core's exports list but was exported" ;;
    *half_*)        echo "$INFO"; fail "math.half_ is private by its suffix but was exported" ;;
    *HIDDEN_LIMIT*) echo "$INFO"; fail "core.HIDDEN_LIMIT is not exported but was cataloged" ;;
esac

rm -rf src   # every import of gamekit.* now resolves to the library

OUT="$(AETHER_HOME="$ROOT" "$AE" run app.ae 2>run.log)" || { echo "$OUT"; fail "ae run app.ae" run.log; }
echo "$OUT" | grep -q "^OK" || { echo "$OUT"; fail "ae run app.ae did not pass its checks"; }

AETHER_HOME="$ROOT" "$AE" build app.ae -o app >app.log 2>&1 || fail "ae build app.ae" app.log
OUT2="$(./app$EXE 2>&1)" || { echo "$OUT2"; fail "the built host failed"; }
echo "$OUT2" | grep -q "^OK" || { echo "$OUT2"; fail "the built host did not pass its checks"; }

# The package by its own name, no module of it having that name: one module of
# all the functions, while each name is in one of them. A name in two was
# refused as "this clause of 'pair_get' can never run", at a line the program
# has not got; it says which modules to import.
mkdir -p src/pair/a src/pair/b
printf 'exports (get, only)\n\nget() -> int { return 1 }\n\nonly() -> int { return 11 }\n' > src/pair/a/module.ae
printf 'exports (other)\n\nother(x: int) -> int { return x }\n' > src/pair/b/module.ae
printf 'import pair\n\nmain() { println("${pair.get()} ${pair.only()} ${pair.other(5)}") }\n' > whole.ae
AETHER_HOME="$ROOT" "$AE" build --emit=lib --package pair -o "libpair$SO_EXT" >pair.log 2>&1 \
    || fail "ae build --emit=lib --package pair" pair.log
mv src src_
AETHER_HOME="$ROOT" "$AE" run whole.ae >whole.log 2>&1 || fail "a package imported by its own name" whole.log
[ "$(tr -d '\r' < whole.log)" = "1 11 5" ] || fail "a package imported by its own name printed something else" whole.log
mv src_ src
printf 'exports (get)\n\nget() -> int { return 2 }\n' > src/pair/b/module.ae
AETHER_HOME="$ROOT" "$AE" build --emit=lib --package pair -o "libpair$SO_EXT" >pair.log 2>&1 \
    || fail "ae build --emit=lib --package pair, a name in two modules" pair.log
rm -rf src
if AETHER_HOME="$ROOT" "$AE" check whole.ae >two.log 2>&1; then
    fail "a package with a name in two modules was imported by its own name" two.log
fi
grep -q '`get` is in both `pair.a` and `pair.b`: import the modules the program uses, as in `import pair.a`' two.log \
    || fail "the refusal does not say which modules to import" two.log
if grep -q "clause" two.log; then fail "the refusal still speaks of clauses" two.log; fi
printf 'import pair.a\nimport pair.b\n\nmain() { println("${a.get()} ${b.get()}") }\n' > each.ae
AETHER_HOME="$ROOT" "$AE" run each.ae >each.log 2>&1 || fail "the two modules, each by its name" each.log
[ "$(tr -d '\r' < each.log)" = "1 2" ] || fail "the two modules printed something else" each.log

echo "  [PASS] binary_import_package: a package library serves its modules by name"
