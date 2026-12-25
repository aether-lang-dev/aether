#!/bin/sh
# Issue #3925: `json.parse(...)` in a file without `import std.json` said only
# "Undefined function", with a help line about spelling, and then a second
# error, that a call of type 'unknown' is not a tuple. Now the one error names
# the import. A prefix that is no std module, and a lone undefined name that
# happens to be one, get no import suggested. A call that is fine but returns
# one value still says it is not a tuple.
# Pruned from the generic .ae runner (these are expected-to-fail sources).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] missing_std_import_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)" || exit 1
trap 'rm -rf "$TMPDIR"' EXIT

fail() {
    echo "  [FAIL] missing_std_import_reject: $1"
    sed 's/^/    /' "$TMPDIR/$name.log" | head -12; exit 1
}

# When mktemp fails, the script must stop before it runs the compiler, or the
# logs would go to /. It says nothing then, so any output means it went on.
if [ -z "$MKTEMP_FAILS" ]; then
    name=mktemp
    mkdir "$TMPDIR/bin"
    printf '#!/bin/sh\nexit 1\n' >"$TMPDIR/bin/mktemp"
    chmod +x "$TMPDIR/bin/mktemp"
    if MKTEMP_FAILS=1 PATH="$TMPDIR/bin:$PATH" sh "$0" >"$TMPDIR/$name.log" 2>&1; then
        fail "the script passes without a temporary directory"
    fi
    [ ! -s "$TMPDIR/$name.log" ] || fail "the script goes on without a temporary directory"
fi

# $1 = source basename, $2 = the text its one error must hold
check_one_error() {
    name="$1"
    if "$AE" build "$SCRIPT_DIR/$name.ae" -o "$TMPDIR/out" >"$TMPDIR/$name.log" 2>&1; then
        fail "$name.ae compiled (should be rejected)"
    fi
    grep -qF "$2" "$TMPDIR/$name.log" || fail "$name.ae: no error saying: $2"
    count="$(grep -cE '^error(\[|:)' "$TMPDIR/$name.log")"
    [ "$count" = 1 ] || fail "$name.ae: $count errors, expected 1"
}

check_one_error reject_parse "Undefined function 'json.parse'"
grep -qF "'json.parse' needs \`import std.json\`" "$TMPDIR/$name.log" ||
    fail "$name.ae: the missing import is not named"

check_one_error reject_not_std "Undefined function 'jsn.parse'"
grep -qF 'import std' "$TMPDIR/$name.log" && fail "$name.ae: suggests an import that does not exist"

check_one_error reject_case "Undefined function 'JSON.parse'"
grep -qF 'import std' "$TMPDIR/$name.log" && fail "$name.ae: suggests an import that does not exist"

check_one_error reject_variable "Undefined variable 'path'"
grep -qF 'import std' "$TMPDIR/$name.log" && fail "$name.ae: suggests an import for a variable"

check_one_error reject_not_tuple "cannot destructure, 'one' returns 'int', not a tuple"

name=ok_imported
"$AE" build "$SCRIPT_DIR/$name.ae" -o "$TMPDIR/ok" >"$TMPDIR/$name.log" 2>&1 ||
    fail "$name.ae did not build"
[ "$("$TMPDIR/ok" | tr -d '\r')" = "err=[]" ] || fail "$name.ae printed something else"

echo "  [PASS] missing_std_import_reject: a std module called without its import is one error, which names the import"
exit 0
