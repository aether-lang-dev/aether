#!/bin/sh
# #333's shadowing rule: in a trailing block passed to a module's function,
# a bare name the program binds itself (its own function, a local, a
# closure bound to a local, a parameter) is the program's, and only a name
# the program does not bind falls back to the receiver's `<receiver>_<name>`.
#
# The receiver was asked first, ahead of everything outside the block, so
# `child.run(h) callback { say(1, 2, 3) }` beside the program's three-argument
# `say` was "Function 'child.say' expects 2 argument(s), got 3", and a
# program's `tag(a)` of the module's own arity built and silently called the
# module's. A local `label` read in the block was the module's function
# `label`, and a parameter likewise.
#
#   main.ae        the program's names win, in each of those shapes, in a
#                  nested block, a builder's block and a module's own body
#   fallback.ae    where the program binds nothing, the receiver's (the
#                  innermost first), through an import alias too
#   alias.ae       the program's function beside a receiver imported `as`
#   serve.ae       the program's function of the receiver's arity with other
#                  argument types (std.guest.child's serve_exports shape):
#                  built, and panicked in the module's function
#   guest_child.ae the same with the real std.guest.child: a worker's own
#                  serve_exports(vm, h) in a child.run(h) block stays its own
#   local_call.ae  a non-callable local hides the receiver's function, as it
#                  hides the program's own outside a block: refused by name

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] dsl_receiver_program_shadows: ae not built"; exit 0; }

# The programs only built land in a directory of the test's own, removed on
# exit. `-o /dev/null` wrote nul.exe into the source tree on Windows (#3959).
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

fails=0

# expect <file> <expected output, lines joined by spaces>
expect() {
    out=$( cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" run --lib lib "$1" 2>&1 )
    rc=$?
    got=$(printf '%s\n' "$out" | grep -v '^[[:space:]]*$' | tr '\n' ' ' | sed 's/ *$//')
    if [ "$rc" -ne 0 ] || [ "$got" != "$2" ]; then
        echo "  [FAIL] dsl_receiver_program_shadows: $1: expected '$2' (rc 0), got rc=$rc:"
        echo "$out" | head -20 | sed 's/^/          /'
        fails=$((fails + 1))
    fi
}

expect main.ae "main.tag 1 main.say 6 var local param p main.closure 2 main.tag 3 main.closure 4 main.say 12 main.opt o build b opt=<unset> user.tag 40 main.tag 9 dsl.tag 10"
expect fallback.ae "dsl.tag 1 dsl.say 3 dsl.label inner.tag 2 inner.note 3 dsl.say 4 build b opt=o dsl.tag 4"
expect alias.ae "main.tag 1 dsl.say 2"
expect serve.ae "main.serve 5"
# guest_child.ae runs std.guest.child over a socket pair, which Windows has no
# implementation of (std_guest and std_guest_invoke skip there for the same
# reason). The resolution it tests happens at compile time, so on Windows it
# is built, not run: a program that resolved serve_exports to the module's
# export would still build, so the build alone proves nothing there, and the
# run on the other platforms is the proof. The platform from uname, never
# from the environment's OS (check_platform_env.py).
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*)
        out=$( cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build --lib lib guest_child.ae -o "$tmp/guest_child" 2>&1 ) ||
            { echo "  [FAIL] dsl_receiver_program_shadows: guest_child.ae did not build:"; echo "$out" | head -20 | sed 's/^/          /'; fails=$((fails + 1)); }
        ;;
    *) expect guest_child.ae "local serve_exports" ;;
esac

out=$( cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AE" build --lib lib local_call.ae -o "$tmp/local_call" 2>&1 )
if [ $? -eq 0 ]; then
    echo "  [FAIL] dsl_receiver_program_shadows: local_call.ae built; a local named tag must hide dsl.tag"
    fails=$((fails + 1))
elif ! printf '%s\n' "$out" | grep -q "'tag' is a local here, which hides the block receiver's function 'dsl.tag'"; then
    echo "  [FAIL] dsl_receiver_program_shadows: local_call.ae refused, but not by name:"
    echo "$out" | head -10 | sed 's/^/          /'
    fails=$((fails + 1))
fi

[ "$fails" -eq 0 ] || exit 1
echo "  [PASS] dsl_receiver_program_shadows: the program's own names come before a block's receiver"
exit 0
