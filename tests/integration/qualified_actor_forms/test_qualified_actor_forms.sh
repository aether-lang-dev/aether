#!/bin/sh
# #3950: an actor and messages from a module named with the module's name in
# the three actor forms: `spawn(mod.Actor())`, `ref ! mod.Msg { ... }` and
# `ref ? mod.Msg { ... }`, as the unqualified forms are and as every other
# name from a module may be written. Before, the spawn stopped with
# "Expected LEFT_PAREN, got DOT", the send was read as the postfix unwrap and
# the ask as a ternary.
#
# main.ae: qualified and bare forms side by side; alias.ae: the same through
# `import notes as n`; trysend.ae: try_send with a qualified message.
# unimported.ae and missing.ae each hold a qualifier error, reported as for
# `mod.T`; ternary.ae keeps the ternary hint for `c ? mod.X : y`.
# reply.ae: a receive arm and a reply naming the module's messages
# qualified mean what the bare ones do; reply_field.ae reads a field of what
# such a reply gives, its first field (an int), and is refused as for the
# unqualified reply (it was read as a struct value the C compiler refused).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
fail=0

# expect_run FILE EXPECTED: the program runs and prints EXPECTED (one line)
expect_run() {
    out=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" run "$1" 2>&1 )
    got=$(printf '%s\n' "$out" | grep -v '^[[:space:]]*$' | tr '\n' ' ' | sed 's/ *$//')
    if [ "$got" != "$2" ]; then
        echo "  [FAIL] qualified_actor_forms: $1 expected '$2', got:"
        echo "$out" | head -20 | sed 's/^/          /'
        fail=1
    fi
}
expect_run main.ae "qualified 6 bare 1"
expect_run alias.ae "alias 42"
expect_run trysend.ae "try_send '' 3"
expect_run reply.ae "reply 10"

# expect_error FILE LINE MESSAGE: the build fails, at FILE:LINE, with MESSAGE
expect_error() {
    out=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" build "$1" -o "${TMPDIR:-/tmp}/qaf_$$" 2>&1 )
    rc=$?
    rm -f "${TMPDIR:-/tmp}/qaf_$$" "${TMPDIR:-/tmp}/qaf_$$.exe"
    if [ "$rc" -eq 0 ] || ! printf '%s\n' "$out" | grep -qF -- "$3" ||
       ! printf '%s\n' "$out" | grep -qF -- "--> $1:$2:"; then
        echo "  [FAIL] qualified_actor_forms: $1 should fail at line $2 with: $3"
        echo "$out" | head -12 | sed 's/^/          /'
        fail=1
    fi
}
expect_error unimported.ae 3 "unknown module 'chat' in the type 'chat.Notes'"
expect_error missing.ae 4 "module 'notes' has no type 'Bye'"
expect_error ternary.ae 5 "Aether does not have a ternary operator"
expect_error reply_field.ae 14 "Type 'int' has no field 'v'"

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] qualified_actor_forms: spawn, send and ask take a module-qualified actor or message"
exit 0
