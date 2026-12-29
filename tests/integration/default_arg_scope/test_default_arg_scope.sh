#!/bin/sh
# Regression for #4083: a default argument is filled into each call that
# leaves it out, and its names are the declaring function's. It used to be
# checked in the caller's scope:
#   - a module the function's file imports, under its name or an alias, was
#     "Undefined function" in a caller that does not import it;
#   - the module's own unexported function, extern and constant likewise;
#   - a default naming another parameter (`b: int = a + 1`) silently read
#     the caller's local of that name (f(1) gave 102, not an error);
#   - the error stood at the default's line and column under the caller's
#     file name.
# Now main.ae, which imports defarg.lib alone, gets every default from
# defarg.lib's scope (its locals of the same names left alone), and a
# default that names a parameter is refused at its own file, line and
# column.
# A call that names its arguments fills the ones it leaves out the same way
# (they were still read in the caller's scope, BASE from its local).
# A default is checked where it is written, once, whether or not a call
# takes it, a number in it by its type: unused_defaults.ae used to pass,
# or to say `cannot cast unknown`. typed_defaults.ae has the ones whose
# meaning comes from the parameter's type, none of them refused.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
EXE="${EXE_EXT:-}"
if [ -z "$EXE" ] && [ ! -x "$ROOT/build/ae" ] && [ -x "$ROOT/build/ae.exe" ]; then
    EXE=".exe"
fi
AE="$ROOT/build/ae$EXE"
if [ ! -x "$AE" ]; then
    echo "  [SKIP] default_arg_scope: ae not built"
    exit 0
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT
cd "$SCRIPT_DIR" || exit 1
fail=0

if ! "$AE" build main.ae -o "$TMPDIR/main" >"$TMPDIR/build.log" 2>&1; then
    echo "  [FAIL] default_arg_scope: a default naming what only its module sees does not build"
    head -12 "$TMPDIR/build.log" | sed 's/^/        /'
    exit 1
fi
got="$("$TMPDIR/main$EXE" 2>&1)"
want="scaled 2
aliased 8
private 5
extern 6
const 11 local 99 1000
explicit 6 3
named 1/10/2/4 1/10/3/7"
if [ "$got" != "$want" ]; then
    echo "  [FAIL] default_arg_scope: expected:"
    echo "$want" | sed 's/^/        /'
    echo "      got:"
    echo "$got" | sed 's/^/        /'
    fail=1
else
    echo "  [PASS] default_arg_scope: defaults resolve in their function's module"
fi

# A default naming another parameter: refused, at the default in the file
# it is written in, a module's or the program's own.
check_refused() {
    src="$1"; at="$2"
    if "$AE" build "$src" -o "$TMPDIR/refused" >"$TMPDIR/refused.log" 2>&1; then
        echo "  [FAIL] default_arg_scope: $src built; a default read another parameter"
        fail=1
        return
    fi
    if ! grep -q "Undefined variable 'a'" "$TMPDIR/refused.log" ||
       ! grep -q -- "--> $at" "$TMPDIR/refused.log" ||
       ! grep -q "a default argument cannot read the function's other parameters" "$TMPDIR/refused.log"; then
        echo "  [FAIL] default_arg_scope: $src: expected the refusal at $at with the default's hint, got:"
        head -8 "$TMPDIR/refused.log" | sed 's/^/        /'
        fail=1
        return
    fi
    echo "  [PASS] default_arg_scope: $src refused at $at"
}
check_refused paramref.ae "src/defarg/bad/module.ae:6:22"
check_refused local_paramref.ae "local_paramref.ae:1:20"

"$AE" check unused_defaults.ae >"$TMPDIR/unused.log" 2>&1
unused_ok=1
[ "$(grep -c '^error\[' "$TMPDIR/unused.log")" = 4 ] || unused_ok=0
for want in "cast operand must be a .ptr. value" "Undefined variable 'no_such_name'" \
            "Undefined function 'no_such_function'" "expected int, got string"; do
    [ "$(grep -c "$want" "$TMPDIR/unused.log")" = 1 ] || unused_ok=0
done
for at in 5:26 9:25 13:33 17:21; do
    grep -q -- "--> unused_defaults.ae:$at" "$TMPDIR/unused.log" || unused_ok=0
done
if [ "$unused_ok" = 1 ]; then
    echo "  [PASS] default_arg_scope: a wrong default is refused once, where it is written"
else
    echo "  [FAIL] default_arg_scope: unused_defaults.ae: expected each of its 4 defaults refused once, got:"
    grep -A1 '^error' "$TMPDIR/unused.log" | sed 's/^/        /'
    fail=1
fi

got="$("$AE" run typed_defaults.ae 2>&1)"
want="1 true false 3 true 0.5 2.5
4 8 a4! 1 5 10"
if [ "$got" = "$want" ]; then
    echo "  [PASS] default_arg_scope: defaults typed by their parameter"
else
    echo "  [FAIL] default_arg_scope: typed_defaults.ae, got:"
    echo "$got" | sed 's/^/        /'
    fail=1
fi

exit $fail
