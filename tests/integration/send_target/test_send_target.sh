#!/bin/sh
# One check of what a send goes to, shared by `!` and try_send (#4018).
#
# try_send refused a `ptr` target, and an `int` one, that `!` sent to:
# skynet's `parent: ptr` and an actor's `state parent_ref = 0` hold a
# reference that way. `!` itself checked no target at all, so it took a
# string. Both now take an actor reference, or a `ptr` or `int` holding
# one, and refuse anything else at the target.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=send_target
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
if [ ! -x "$AETHERC" ] && [ -x "$ROOT/build/aetherc.exe" ]; then
    AETHERC="$ROOT/build/aetherc.exe"; AE="$ROOT/build/ae.exe"
fi
if [ ! -x "$AETHERC" ]; then
    echo "  [SKIP] $NAME: aetherc not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

# Literal and value, `!` and try_send, through a ptr field, an int state
# and a ptr parameter: 1 + 2 + 4 + 4 + 8 + 4 + 16.
out="$(AETHER_HOME="$ROOT" "$AE" run "$SCRIPT_DIR/targets.ae" 2>&1)"
if ! printf '%s\n' "$out" | grep -qx "sum 39"; then
    echo "  [FAIL] $NAME: try_send does not go where \`!\` goes"
    printf '%s\n' "$out" | grep -v '^$' | tail -6 | sed 's/^/        /'
    fail=1
fi

# A string holds no actor reference: both forms refuse it at the target.
for form in bang try; do
    {
        echo 'message One { v: int }'
        echo 'actor C { receive { One(v) -> { println("${v}") } } }'
        echo 'go(k: string, m: One) {'
        if [ "$form" = bang ]; then
            echo '    k ! m'
        else
            echo '    err = try_send(k, One { v: 1 })'
            echo '    println(err)'
        fi
        echo '}'
        echo 'main() { }'
    } > "$tmp/$form.ae"
    err="$(AETHER_HOME="$ROOT" "$AETHERC" "$tmp/$form.ae" "$tmp/out.c" 2>&1)"
    if ! printf '%s' "$err" | grep -q "cannot send to 'k': it is a string, and a send goes to an actor reference"; then
        echo "  [FAIL] $NAME: a send ($form) to a string was not refused at the target"
        printf '%s\n' "$err" | grep -E "^error|-->" | head -3 | sed 's/^/        /'
        fail=1
    fi
done

[ "$fail" = 0 ] && echo "  [PASS] $NAME: \`!\` and try_send take the same targets, as literal and value"
exit $fail
