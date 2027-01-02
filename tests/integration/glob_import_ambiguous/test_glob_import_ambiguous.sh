#!/bin/sh
# Two modules imported whole, `import one (*)` and `import two (*)`, that both
# export a name: a bare use of it was the first import's, with no word of it,
# so swapping the two lines changed what the program did. The use is an error
# that names both modules. A name nothing uses, or one that a selective
# import, the file itself or a local says, is not ambiguous.
#
# In a module a star written ahead of a selective import took the name from
# it, so the other module's function ran: the import that says the name wins,
# as in a program. Two selective imports of one name are the same error as
# two stars; the first was taken in silence. One declaration reached through
# both is no clash.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] glob_import_ambiguous: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMPDIR"' EXIT
cd "$SCRIPT_DIR" || exit 1

fail() {
    echo "  [FAIL] glob_import_ambiguous: $1"
    sed 's/^/    /' "$TMPDIR/log" | head -12; exit 1
}

# $1 = source basename, $2.. = texts its one error must hold
rejects() {
    name="$1"; shift
    if "$AE" build "$name.ae" -o "$TMPDIR/out" >"$TMPDIR/log" 2>&1; then
        fail "$name.ae compiled (should be rejected)"
    fi
    for want in "$@"; do
        grep -qF "$want" "$TMPDIR/log" || fail "$name.ae: does not say: $want"
    done
    count="$(grep -cE '^error(\[|:)' "$TMPDIR/log")"
    [ "$count" = 1 ] || fail "$name.ae: $count errors, expected 1"
}

# $1 = source basename, $2 = what it prints
runs() {
    "$AE" run "$1.ae" >"$TMPDIR/log" 2>&1 || fail "$1.ae did not run"
    [ "$(tr -d '\r' <"$TMPDIR/log")" = "$2" ] || fail "$1.ae printed something else than: $2"
}

rejects reject_call "'who' is ambiguous here" 'import one (*)' 'import two (*)' 'one.who or two.who'
rejects reject_const "'SIZE' is ambiguous here" 'two.SIZE or one.SIZE'
rejects reject_in_module "'who' is ambiguous here" 'mid'
rejects reject_std "'length' is ambiguous here" 'string.length or bytes.length'
runs ok_told_apart "11 22 one two 2 5 me 9
one"
runs ok_named "two 3"
runs ok_named_over_star "two 2 22 / two 1 11 / two"
rejects reject_picked_twice "'who' is ambiguous here" 'import one (who)' 'import two (who)' \
    'one.who or two.who' 'import two (who as two_who)'
rejects reject_picked_alias "'w' is ambiguous here" 'import one (SIZE as w)' 'import two (only_two as w)' \
    'one.SIZE or two.only_two'
rejects reject_picked_in_module "'who' is ambiguous here" 'picks_both'
runs ok_picked_twice "one two 1 2"

echo "  [PASS] glob_import_ambiguous: a bare name two imports bring in is an error that names both"
exit 0
