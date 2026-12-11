#!/bin/sh
# #4018: a message is a value.
#
# `a = Add { n: 2, s: "hi" }` gives `a` the message's type. `a.n` reads a
# field, `c ! a`, `try_send(c, a)`, `c ? a` and `reply a` send it, and it is
# copied, passed, returned and held like any struct value. A send reads the
# value's fields, as `c ! Add { n: a.n, s: a.s }` would, so the value keeps
# its own strings and is released when its scope ends. The literal's fields
# are checked where it is written: an unknown field or a wrong type is
# refused there. Before #4018 a kept literal was refused outright, and
# before #4030 it compiled with no type and failed at each use.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=message_literal_place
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

expect_error() {  # file, pattern, label
    out="$(AETHER_HOME="$ROOT" "$AETHERC" "$1" "$tmp/out.c" 2>&1)"
    if ! printf '%s' "$out" | grep -q "$2"; then
        echo "  [FAIL] $NAME: $3"
        printf '%s\n' "$out" | grep -E "^error|-->" | head -4 | sed 's/^/        /'
        fail=1
    fi
}

expect_run() {  # file, expected last line, label
    out="$(AETHER_HOME="$ROOT" "$AE" run "$1" 2>&1)"
    if ! printf '%s\n' "$out" | grep -qx "$2"; then
        echo "  [FAIL] $NAME: $3"
        printf '%s\n' "$out" | grep -v '^$' | tail -6 | sed 's/^/        /'
        fail=1
    fi
}

# Every use of a message value, with the leak check over rounds.
expect_run "$SCRIPT_DIR/values.ae" "ok" "a message value does not work as a value"

# The smallest kept literal, sent.
cat > "$tmp/kept.ae" <<'AE'
message Add { n: int }
actor C { receive { Add(n) -> { println("got ${n}") } } }
main() {
    a = Add { n: 2 }
    c = spawn(C())
    c ! a
    wait_for_idle()
}
AE
expect_run "$tmp/kept.ae" "got 2" "a message literal kept in a local is not sent"

# A closure field: the value and its copy each hold the closure, every send
# carries it, and nothing is left behind over rounds.
cat > "$tmp/closure.ae" <<'AE'
import std.mem
message Job { f: fn, tag: string }
message Done {}
message Sum { v: int }
actor W {
    state total = 0
    receive {
        Job(f, tag) -> { total = total + call(f, 2) }
        Done() -> { reply Sum { v: total } }
    }
}
round(w: actor_ref[W], k: int) {
    base = k
    j = Job { f: |x: int| -> x + base, tag: "t${k}" }
    j2 = j
    w ! j
    w ! j2
}
main() {
    w = spawn(W())
    for i in 0..10 { round(w, i) }
    wait_for_idle()
    int got = w ? Done {}
    long grown = 0
    if mem.heap_in_use_exact() {
        grown = mem.steady_growth(|| {
                round(w, 7)
                wait_for_idle()
            }, 4)
    }
    println("sum ${got} grown ${grown}")
}
AE
expect_run "$tmp/closure.ae" "sum 130 grown 0" "a message value with a closure field is not sent whole, or leaks"

# A message's value code (its forward typedef and its copy and release) is
# emitted only for a message the program holds as a value: a program that
# only sends literals compiles to the C it did before messages were values.
c_has() {  # file, pattern: 0 when the C aetherc writes for file has pattern
    AETHER_HOME="$ROOT" "$AETHERC" "$1" "$tmp/shape.c" >/dev/null 2>&1 &&
        grep -q "$2" "$tmp/shape.c"
}
cat > "$tmp/sent.ae" <<'AE'
message Note { n: int, s: string }
actor C { receive { Note(n, s) -> { println(s) } } }
main() {
    c = spawn(C())
    c ! Note { n: 1, s: "hi" }
    wait_for_idle()
    println("${sizeof(Note)}")
}
AE
if c_has "$tmp/sent.ae" "_aether_copy_Note\|typedef struct Note Note;"; then
    echo "  [FAIL] $NAME: a program sending only literals carries a message value's code"
    fail=1
fi
if ! c_has "$SCRIPT_DIR/values.ae" "_aether_copy_Note"; then
    echo "  [FAIL] $NAME: a program holding a message value lacks its copy"
    fail=1
fi

# The literal's fields are checked at the literal.
cat > "$tmp/unknown.ae" <<'AE'
message Add { n: int }
main() {
    a = Add { m: 2 }
}
AE
expect_error "$tmp/unknown.ae" "message 'Add' has no field 'm'; its fields are n" \
    "an unknown field of a kept message literal was not refused"
expect_error "$tmp/unknown.ae" "unknown.ae:3:15" \
    "the unknown field is not refused at the literal"

cat > "$tmp/wrongtype.ae" <<'AE'
message Add { n: int }
main() {
    a = Add { n: "x" }
    println("${a.n}")
}
AE
expect_error "$tmp/wrongtype.ae" "field 'n' of 'Add' is int: it cannot take a value of type string" \
    "a wrong field type in a kept message literal was not refused"

cat > "$tmp/nofield.ae" <<'AE'
message Add { n: int }
main() {
    a = Add { n: 1 }
    println("${a.m}")
}
AE
expect_error "$tmp/nofield.ae" "message 'Add' has no field 'm'" \
    "a read of a missing field of a message value was not refused"

# What is not a message is not sent.
cat > "$tmp/notmsg.ae" <<'AE'
message Add { n: int }
actor C { receive { Add(n) -> { println("${n}") } } }
main() {
    c = spawn(C())
    x = 5
    c ! x
}
AE
expect_error "$tmp/notmsg.ae" "this value is a int, and a send or an ask takes a message" \
    "an int was sent as a message"

# A value computed inside an expression is sent from a name: the send reads
# its fields, so it is bound once and released.
cat > "$tmp/nested.ae" <<'AE'
message Get { k: int }
message Got { v: int }
actor C { receive { Get(k) -> { reply Got { v: k } } } }
mk(k: int) -> Get {
    return Get { k: k }
}
main() {
    c = spawn(C())
    if (c ? mk(1)) == 1 {
        println("one")
    }
}
AE
expect_error "$tmp/nested.ae" "computed inside an expression, and it is sent from a name or a field" \
    "an ask of a value computed inside an expression was not refused"

# An owned field is moved into a message, not copied, so such a message is
# built where it is sent.
cat > "$tmp/owned.ae" <<'AE'
import std.bytes
type Buf = owned ptr drop bytes.free
message Chunk { data: Buf }
main() {
    b = bytes.new(64) as Buf
    m = Chunk { data: move b }
}
AE
expect_error "$tmp/owned.ae" "message 'Chunk' holds an owned value in field 'data'" \
    "a message with an owned field was kept as a value"

# Near miss: every place a message literal goes still compiles and runs.
cat > "$tmp/places.ae" <<'AE'
message Add { n: int }
message Get {}
message Got { v: int }
actor C {
    state total = 0
    receive {
        Add(n) -> { total = total + n }
        Get -> { reply Got { v: total } }
    }
}
main() {
    c = spawn(C())
    c ! Add { n: 2 }
    try_send(c, Add { n: 3 })
    wait_for_idle()
    r = c ? Get {}
    println("total ${r}")
}
AE
expect_run "$tmp/places.ae" "total 5" "a send, try_send, ask or reply literal no longer works"

# Near miss: c ? a : b is still a ternary, refused as before.
cat > "$tmp/ternary.ae" <<'AE'
main() {
    c = 1
    a = 2
    b = 3
    r = c ? a : b
}
AE
expect_error "$tmp/ternary.ae" "does not have a ternary operator" "c ? a : b is no longer refused as a ternary"

[ "$fail" = 0 ] && echo "  [PASS] $NAME: a message is a value; its literal is checked where it is written"
exit $fail
