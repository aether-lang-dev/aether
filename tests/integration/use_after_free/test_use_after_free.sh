#!/bin/sh
# Use after free, double free and dead views are compile errors (#1300).
#
# A local freed on every path that reaches a later use is E0903 there: a
# read, a second free, a free a loop repeats on its next turn, and a read of
# a view (a slice, a cast, the result of an `@into` call) after its storage
# was freed or may have moved. What a call does to its argument is read from
# its declaration (`@frees`, `@moves`, C's free and heap.free), and an
# Aether function's `@frees` and `@moves` are checked against its body
# (E0904). Only faults that happen on every path are reported: the near
# misses at the end must stay quiet.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] use_after_free: $AE not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0

expect_error() {  # file, fixed string, label
    out="$(cd "$tmp" && AETHER_HOME="$ROOT" "$AE" check "$1" 2>&1)"
    if ! printf '%s' "$out" | grep -qF -- "$2"; then
        echo "  [FAIL] use_after_free: $3"
        printf '%s\n' "$out" | grep -E "^error|-->" | head -6 | sed 's/^/        /'
        fail=1
    fi
}

expect_count() {  # file, code, count, label
    n="$(cd "$tmp" && AETHER_HOME="$ROOT" "$AE" check "$1" 2>&1 | grep -c "^error\[$2\]")"
    if [ "$n" != "$3" ]; then
        echo "  [FAIL] use_after_free: $4 ($n, expected $3)"
        (cd "$tmp" && AETHER_HOME="$ROOT" "$AE" check "$1" 2>&1) | grep -E "^error|-->" | head -8 | sed 's/^/        /'
        fail=1
    fi
}

cat > "$tmp/faults.ae" <<'AE'
import std.bytes

extern malloc(n: int) -> ptr

struct Node { v: int }

twice() {
    p = malloc(16)
    free(p)
    free(p)
}

read_after() -> int {
    n = heap.new(Node)
    n.v = 3
    heap.free(n)
    return n.v
}

every_turn(count: int) {
    p = malloc(8)
    i = 0
    while i < count {
        free(p)
        i = i + 1
    }
}

slice_after() -> int {
    buf = make([]int, 4)
    s = buf[1..3]
    free(buf)
    return s[0]
}

cast_after() -> int {
    raw = malloc(8)
    n = raw as *Node
    free(raw)
    return n.v
}

view_after_grow() -> int {
    b = bytes.new(4)
    bytes.set(b, 0, 7)
    v = bytes.view(b)
    bytes.set(b, 100, 1)
    x = v[0]
    bytes.free(b)
    return x
}

buffer_after_free() -> int {
    b = bytes.new(4)
    bytes.free(b)
    return bytes.length(b)
}

main() {
    twice()
}
AE
expect_error faults.ae "error[E0903]: 'p' is freed again: it was freed at line 9" "a second free was not refused"
expect_error faults.ae "faults.ae:10:10" "the second free is not where the error points"
expect_error faults.ae "'n' is used after it was freed at line 16" "a read after heap.free was not refused"
expect_error faults.ae "'p' is freed again: it was freed on the loop's previous turn at line 24" \
    "a free the loop repeats was not refused"
expect_error faults.ae "'s' views the storage of 'buf', which was freed at line 32" \
    "a slice of a freed buffer was not refused"
expect_error faults.ae "'n' views the storage of 'raw', which was freed at line 39" \
    "a cast of a freed pointer was not refused"
expect_error faults.ae "'v' views the storage of 'b', which may have moved at line 47" \
    "a bytes view read after the buffer grew was not refused"
expect_error faults.ae "'b' is used after it was freed at line 55" "a std.bytes buffer read after bytes.free was not refused"
expect_count faults.ae E0903 7 "every fault was not reported once"

# A value handed to std.json's set and push is the container's from then on
# (copied in and freed, adopted, or freed with the refusal), so a read of it
# after the call is a use after free (#3981).
cat > "$tmp/json.ae" <<'AE'
import std.json

read_after_set() -> string {
    doc = json.obj()
    v = json.arr()
    json.set(doc, "a", v)
    x, _ = json.encode(v)
    json.free(doc)
    return x
}

read_after_push() -> string {
    list = json.arr()
    v = json.obj()
    json.push(list, v)
    x, _ = json.encode(v)
    json.free(list)
    return x
}

main() {
    println(read_after_set())
    println(read_after_push())
}
AE
expect_error json.ae "error[E0903]: 'v' is used after it was freed at line 6" "a read after json.set was not refused"
expect_error json.ae "'v' is used after it was freed at line 15" "a read after json.push was not refused"
expect_count json.ae E0903 2 "every json fault was not reported once"

cat > "$tmp/json_fine.ae" <<'AE'
import std.json

main() {
    doc = json.obj()
    inner = json.arr()
    json.push(inner, json.num(0.5))
    json.set(doc, "a", inner)
    not_object = json.arr()
    err = json.set(not_object, "b", json.from_int(7))
    x, _ = json.encode(doc)
    println("${x} ${err}")
    json.free(not_object)
    json.free(doc)
}
AE
expect_count json_fine.ae E0903 0 "a value built and handed to json.set once was reported"
expect_count json_fine.ae E0904 0 "std.json's set and push do not free on every path"
got="$(cd "$tmp" && AETHER_HOME="$ROOT" "$AE" run json_fine.ae 2>&1 | tr -d '\r')"
if [ "$got" != '{"a":[0.5]} not an object' ]; then
    echo "  [FAIL] use_after_free: json.set and push did not run as written (got '$got')"
    fail=1
fi

# The declarations: a function that says it frees must, on every path.
cat > "$tmp/modes.ae" <<'AE'
extern malloc(n: int) -> ptr

release_it(p: @frees ptr) {
    free(p)
}

release_null_ok(p: @frees ptr) {
    if p == null {
        return
    }
    free(p)
}

sometimes(p: @frees ptr, c: int) {
    if c > 0 {
        free(p)
    }
}

swapped(p: @frees ptr) {
    p = malloc(4)
    free(p)
}

grows(p: @moves ptr) -> int {
    return 1
}

main() {
    q = malloc(4)
    release_it(q)
}
AE
expect_error modes.ae "error[E0904]: 'p' is declared \`@frees\`, but a path reaches here without freeing it" \
    "a @frees function that frees on one path only was not refused"
expect_error modes.ae "'p' is declared \`@frees\`, but it is bound to something else before it is freed" \
    "a @frees function that frees something else was not refused"
expect_error modes.ae "'p' is declared \`@moves\`, but no call here may move or free what it points at" \
    "a @moves function that moves nothing was not refused"
expect_count modes.ae E0904 3 "a @frees function that frees on every path (or finds null) was refused"

# A `@frees` parameter may be handed on instead of freed (#4029): stored in a
# field or an element, or given to a parameter that keeps it, on every path.
# The caller's name is gone after the call either way. Stored only in a local
# of the function, it is neither freed nor handed on.
cat > "$tmp/takes.ae" <<'AE'
import std.list

struct Holder { item: ptr }

extern malloc(n: int) -> ptr

into_field(h: *Holder, p: @frees ptr) {
    h.item = p
}

into_list(l: ptr, p: @frees ptr) {
    list.add(l, p)
}

into_list_or_free(l: ptr, p: @frees ptr, ok: int) {
    if ok == 0 {
        free(p)
        return
    }
    list.add(l, p)
}

only_a_local(kept_here: @frees ptr) {
    q = kept_here
}

main() {
    h = malloc(sizeof(Holder)) as *Holder
    into_field(h, malloc(4))
    free(h.item)
    free(h)
}
AE
expect_error takes.ae "error[E0904]: 'kept_here' is declared \`@frees\`, but a path reaches here without freeing it" \
    "a @frees function that keeps its parameter only in a local was not refused"
expect_count takes.ae E0904 1 "a @frees function that hands its parameter on (a field, a list) was refused"
expect_count takes.ae E0902 0 "a @frees parameter stored where it outlives the call was refused as a borrowed one"

# std containers that take a `ptr` declare `@frees` (#4029): msgpack, cbor.
cat > "$tmp/containers.ae" <<'AE'
import std.msgpack
import std.cbor

msgpack_free_after() {
    m = msgpack.map()
    v = msgpack.from_int(7)
    msgpack.map_set(m, "a", v)
    msgpack.free(v)
    msgpack.free(m)
}

cbor_read_after() -> int {
    m = cbor.obj()
    v = cbor.from_int(7)
    cbor.set(m, "a", v)
    n = cbor.get_int(v)
    cbor.free(m)
    return n
}

main() {
    msgpack_free_after()
    println(cbor_read_after())
}
AE
expect_error containers.ae "error[E0903]: 'v' is freed again: it was freed at line 7" \
    "a free of a value msgpack.map_set took was not refused"
expect_error containers.ae "'v' is used after it was freed at line 15" \
    "a read of a value cbor.set took was not refused"
expect_error containers.ae "'cbor.set' takes it (\`@frees\`): it frees it or keeps it" \
    "the help does not say that cbor.set took the value"

# Near misses: nothing here is a fault on every path.
cat > "$tmp/fine.ae" <<'AE'
import std.bytes

extern malloc(n: int) -> ptr

struct Node { v: int }

release_it(p: @frees ptr) {
    free(p)
}

fresh_each_turn(count: int) {
    i = 0
    while i < count {
        p = malloc(8)
        free(p)
        i = i + 1
    }
}

one_branch(c: int) {
    p = malloc(8)
    if c > 0 {
        free(p)
    }
    if c <= 0 {
        free(p)
    }
}

rebound() -> int {
    n = heap.new(Node)
    heap.free(n)
    n = heap.new(Node)
    n.v = 2
    r = n.v
    heap.free(n)
    return r
}

null_after() -> int {
    p = malloc(8)
    free(p)
    if p == null {
        return 1
    }
    return 0
}

view_again() -> int {
    b = bytes.new(4)
    bytes.set(b, 0, 7)
    v = bytes.view(b)
    bytes.set(b, 100, 1)
    v = bytes.view(b)
    x = v[0]
    bytes.free(b)
    return x
}

// An owned slice's own `.len` after `free` is E0906 (slice ownership: the
// free consumes it); a view's `.len` is its own, and stays readable.
slice_len() -> int {
    buf = make([]int, 4)
    s = buf[1..3]
    free(buf)
    return s.len
}

// A view passed beside the buffer it views is read as the call is made,
// before the call may move the buffer (std.bytes' README does this).
self_append() -> int {
    b = bytes.new(4)
    bytes.set(b, 0, 7)
    bytes.set(b, 1, 8)
    v = bytes.view(b)
    bytes.copy_from_slice(b, 2, v)
    n = bytes.length(b)
    bytes.free(b)
    return n
}

through_release() {
    p = malloc(8)
    release_it(p)
    p = malloc(8)
    release_it(p)
}

main() {
    fresh_each_turn(2)
    one_branch(1)
    println(rebound())
    println(null_after())
    println(view_again())
    println(slice_len())
    println(self_append())
    through_release()
}
AE
expect_count fine.ae E0903 0 "a near miss was reported"
got="$(cd "$tmp" && AETHER_HOME="$ROOT" "$AE" run fine.ae 2>&1 | tr -d '\r' | tr '\n' ' ')"
if [ "$got" != "2 0 7 2 4 " ]; then
    echo "  [FAIL] use_after_free: the near misses did not run as written (got '$got')"
    fail=1
fi

if [ "$fail" = 0 ]; then
    echo "  [PASS] use_after_free: freed values, repeated frees and dead views refused; near misses quiet"
fi
exit $fail
