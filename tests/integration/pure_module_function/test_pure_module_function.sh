#!/bin/sh
# #3952: `__pure(f)` judges a module's function by the same purity scan as
# the program's own, named as a call to it is named (qualified, through an
# alias, selectively imported, and bare in the module's own body); a name
# that resolves to no function is an error naming it, with the closest name.
# Before, a module function folded to `false` (and `mod.f` did not parse),
# and `__pure(nosuch)` compiled to `false` with no diagnostic.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
fail=0

# expect_run FILE EXPECTED: the program runs and prints EXPECTED (lines joined)
expect_run() {
    out=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" run "$1" 2>&1 )
    got=$(printf '%s\n' "$out" | tr -d '\r' | grep -v '^[[:space:]]*$' | tr '\n' '|')
    if [ "$got" != "$2" ]; then
        echo "  [FAIL] pure_module_function: $1 expected '$2', got:"
        echo "$out" | head -20 | sed 's/^/          /'
        fail=1
    fi
}
expect_run main.ae "local true|qualified true false false|inside true|"
expect_run selective.ae "selective true false|"
expect_run alias.ae "alias true false|"

# expect_error FILE LINE MESSAGE HINT: the build fails at FILE:LINE with both
expect_error() {
    out=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" build "$1" -o "${TMPDIR:-/tmp}/pmf_$$" 2>&1 )
    rc=$?
    rm -f "${TMPDIR:-/tmp}/pmf_$$" "${TMPDIR:-/tmp}/pmf_$$.exe"
    if [ "$rc" -eq 0 ] || ! printf '%s\n' "$out" | grep -qF -- "$3" ||
       ! printf '%s\n' "$out" | grep -qF -- "$4" ||
       ! printf '%s\n' "$out" | grep -qF -- "--> $1:$2:"; then
        echo "  [FAIL] pure_module_function: $1 should fail at line $2 with: $3 / $4"
        echo "$out" | head -12 | sed 's/^/          /'
        fail=1
    fi
}
expect_error nosuch.ae 6 "\`__pure\` names no function 'local_aera'" "did you mean 'local_area'?"
expect_error nosuch_mod.ae 4 "\`__pure\` names no function 'shapes.aera'" "did you mean 'shapes.area'?"
expect_error notfn.ae 3 "\`__pure\` takes a function, and 'width' is not one" "name a function"

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] pure_module_function: a module's function is judged by the purity scan; a name of no function is an error"
exit 0
