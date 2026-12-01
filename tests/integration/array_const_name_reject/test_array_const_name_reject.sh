#!/bin/sh
# A `const` holding an array literal is declared with brackets on its name
# (`const NAME[] = [...]`), and one written without them is refused with a
# hint that spells the declaration to write. Declared in an imported
# module, the hint named the merged C name: `const tables_PRIMES[] = [...]`
# for a module that wrote `const PRIMES = [...]`, a name the module cannot
# write. Each source here must be refused naming the name as written.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=array_const_name_reject
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] $NAME: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

# $1 = source basename, $2 = the name as written
check_rejected() {
    src="$1"; want="$2"
    if (cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build "$src.ae" -o "$TMPDIR/out") >"$TMPDIR/$src.log" 2>&1; then
        echo "  [FAIL] $NAME: $src.ae compiled (should be rejected)"; exit 1
    fi
    n=$(grep -cF "const $want[] = [...]" "$TMPDIR/$src.log")
    if [ "$n" -lt 2 ] || grep -q "_$want\[\]" "$TMPDIR/$src.log"; then
        echo "  [FAIL] $NAME: $src.ae: the refusal does not name \`const $want[] = [...]\` as written"
        sed 's/^/    /' "$TMPDIR/$src.log" | head -10; exit 1
    fi
}

check_rejected reject_module_const PRIMES
check_rejected reject_program_const ODDS

echo "  [PASS] $NAME: an array const without brackets is refused, named as written, in a module and a program"
exit 0
