#!/bin/sh
# What a send goes to (#4018).
#
# A message value is sent wherever its literal is: `!` through an `int` or a
# `ptr` holding a reference, try_send to an actor reference. `!` checked no
# target at all, so it compiled with a string and sent to its bytes; it is
# now refused there as a send statement refuses it, and try_send keeps its
# own check.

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

# Literal and value: `!` through an int state and a ptr field, try_send to
# an actor reference: 1 + 2 + 4 + 8 + 16 + 32.
out="$(AETHER_HOME="$ROOT" "$AE" run "$SCRIPT_DIR/targets.ae" 2>&1)"
if ! printf '%s\n' "$out" | grep -qx "sum 63"; then
    echo "  [FAIL] $NAME: a message value is not sent where its literal is"
    printf '%s\n' "$out" | grep -v '^$' | tail -6 | sed 's/^/        /'
    fail=1
fi

# A string holds no actor reference: both forms refuse it at the target,
# each with its own text.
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
    if [ "$form" = bang ]; then want="Cannot send to 'k': expected an actor reference"
    else want="ref is not an actor reference"; fi
    if ! printf '%s' "$err" | grep -q "$want"; then
        echo "  [FAIL] $NAME: a send ($form) to a string was not refused at the target"
        printf '%s\n' "$err" | grep -E "^error|-->" | head -3 | sed 's/^/        /'
        fail=1
    fi
done

[ "$fail" = 0 ] && echo "  [PASS] $NAME: a message value goes where its literal goes; a string target is refused"
exit $fail
