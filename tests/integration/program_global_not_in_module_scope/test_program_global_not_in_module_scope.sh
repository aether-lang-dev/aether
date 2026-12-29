#!/bin/sh
# A program's top-level `var` is not in an imported module's scope
# (aether-ui asks/aether-program-global-leaks-into-module-scope.md; aether's
# asks/REPLY-aether-program-global-leaks-into-module-scope.md).
#
# A module function's bare `n = ...` binds its own local. The checker and
# codegen resolved it to the importing program's `var n` instead:
#
#   probe_fs_typecheck  `var n = 0` + `import std.fs`: std.fs's pwrite
#                       (`n = fs_pwrite_raw(...)`, 64-bit) failed to
#                       type-check against the program's 32-bit `n` (E0200,
#                       since 0.801 checks every function of every module)
#   probe_fs_corrupt    `var ok = 42`; fs.delete's `ok = file_delete_raw(..)`
#                       wrote the program's global: it printed ok=0
#   probe_module        the same for a module's local (count) and closure-
#                       captured local (total), beside a module global and a
#                       program global of one name (hits), which stay apart
#   probe_slice_var     a program's slice and string `var`s (out, name) named
#                       like a module's locals, imported with a glob: the
#                       ownership pass took a module function's `out =
#                       make(...)` for a store to the program's `out` (a
#                       segfault), and a closure's body, emitted after every
#                       function, read `out` as the program's
#   probe_ptr_var       a program's `ptr` var (g) named like a module
#                       function's local: E0902 took the module's `g = gp as
#                       *Box` for a borrowed parameter stored in the
#                       program's var, and refused the module
#   probe_slice_local   a program's slice `var own` and a module's locals of
#                       that name: the checker took a module's `own = n * 2`
#                       for a store to the program's slice (E0200, E0300)
#   probe_quote_local   a module's quote capturing its local `own`, returned
#                       from the function: taken for the program's global, the
#                       local was not kept for the quote, which read a dead
#                       stack frame
#   probe_quote_write   a program's `var frame` and a module's quote with a
#                       local `frame`: the quote was refused for writing "a
#                       variable it captures" (E0803, #4250)
#
# Each probe must print exactly the program's values unchanged. And a
# module that stores a borrowed `ptr` in its OWN var (lib/gk_own) is still
# refused, whatever the program names its vars.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=program_global_not_in_module_scope
EXE="${EXE_EXT:-}"
if [ -z "$EXE" ] && [ ! -x "$ROOT/build/ae" ] && [ -x "$ROOT/build/ae.exe" ]; then
    EXE=".exe"
fi
AE="$ROOT/build/ae$EXE"
[ -x "$AE" ] || { echo "  [SKIP] $NAME: build/ae not built"; exit 0; }

cd "$ROOT" || exit 1
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" || true' EXIT

fails=0
# check <probe> <expected output, newline-separated>
check() {
    if ! AETHER_LIB_DIR="$SCRIPT_DIR/lib" "$AE" run "$SCRIPT_DIR/$1.ae" > "$TMP/$1.log" 2>&1; then
        echo "  [FAIL] $NAME: $1 did not build or run"
        grep -v '^ *|' "$TMP/$1.log" | head -6 | sed 's/^/        /'
        fails=$((fails + 1))
        return
    fi
    got="$(tr -d '\r' < "$TMP/$1.log" | grep -v -e '^Type checking' -e '^warning' -e '^ *-->' -e '^ *[0-9]* |' -e '^ *|' -e '^$')"
    # Compared as strings, not with diff(1): the Windows CI runners' MSYS2
    # has no diffutils, so `diff: command not found` read as a mismatch.
    if [ "$got" != "$2" ]; then
        echo "  [FAIL] $NAME: $1 printed the wrong values (a module wrote the program's global?)"
        printf '%s\n' "$2" | sed 's/^/        want: /'
        printf '%s\n' "$got" | sed 's/^/        got:  /'
        fails=$((fails + 1))
    fi
}

check probe_fs_typecheck "n=1"
check probe_fs_corrupt "ok=42"
check probe_module "bump=8 closure=3 module_hits=2
count=5 total=9 hits=100"
check probe_slice_var "fill=2 closure=1 label=gs!
out=1:7 name=main"
check probe_ptr_var "read=7 closure=7 g_null=true"
check probe_slice_local "nested=6 plain=1 opened=4
looped=6 closed=5
own=1:9"
check probe_quote_local "a=6 b=10 own=7 k=60301"
check probe_quote_write "captures=0 frame=42 scale=2.5"

# Written here, not kept beside the other probes: the bulk .ae sweep would
# build it, and it is meant to be refused.
cat > "$TMP/probe_ptr_var_own.ae" << 'EOF'
import gk_own

var g: ptr = null

main() {
    b = gk_own.Box { x: 7 }
    println("${gk_own.hold(&b)} ${g == null}")
}
EOF
if AETHER_LIB_DIR="$SCRIPT_DIR/lib" "$AE" run "$TMP/probe_ptr_var_own.ae" > "$TMP/own.log" 2>&1; then
    echo "  [FAIL] $NAME: probe_ptr_var_own: a module keeping a borrowed ptr in its own var was accepted"
    fails=$((fails + 1))
elif ! grep -q "error\[E0902\].*stored in a module-level \`var\`" "$TMP/own.log" ||
     ! grep -q "gk_own/module.ae:10:5" "$TMP/own.log"; then
    echo "  [FAIL] $NAME: probe_ptr_var_own: not E0902 at gk_own/module.ae:10:5:"
    head -6 "$TMP/own.log" | sed 's/^/        /'
    fails=$((fails + 1))
fi

[ "$fails" -eq 0 ] || exit 1
echo "  [PASS] $NAME: a program's globals stay out of its modules' scope"
exit 0
