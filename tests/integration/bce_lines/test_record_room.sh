#!/bin/sh
# Room for a record of eight at x (ae3d#1607): a rejecting guard
# `x < 0 || x > v.len - 8` proves v[x] through v[x + 7], as `x >= v.len - 7`
# does, and the record itself, `v[x..x + 8]`, is made with no test: 0 <= x,
# and x + 7 is an index of v, so x + 8 is at most v.len and does not wrap.
# `x + 7 >= v.len` can wrap and stays kept; so does a record one longer,
# a start that is not x, or a guard with no lower side.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > room.ae <<'AE'
room_for(v: int[], x: int) -> int {
    if x < 0 || x > v.len - 8 { return -1 }
    r = v[x..x + 8]
    return v[x] + v[x + 7] + r[7]
}
inner(v: int[], x: int) -> int {
    if x < 0 || x > v.len - 8 { return -1 }
    r = v[x + 2..x + 8]
    return r[5]
}
wrapping(v: int[], x: int) -> int {
    if x < 0 || x + 7 >= v.len { return -1 }
    r = v[x..x + 8]
    return v[x + 7] + r[0]
}
too_long(v: int[], x: int) -> int {
    if x < 0 || x > v.len - 8 { return -1 }
    r = v[x..x + 9]
    return r[0]
}
other_start(v: int[], x: int, y: int) -> int {
    if x < 0 || x > v.len - 8 { return -1 }
    r = v[y..x + 8]
    return r[0]
}
no_lower(v: int[], x: int) -> int {
    if x > v.len - 8 { return -1 }
    r = v[x..x + 8]
    return v[x] + r.len
}
main() {
    xs = make([]int, 10)
    for (k = 0; k < 10; k++) { xs[k] = k + 1 }
    println(room_for(xs, 2))
    println(room_for(xs, 3))
    println(inner(xs, 1))
    println(wrapping(xs, 2))
    try { println(too_long(xs, 2)) } catch e { println("too_long refused") }
    try { println(other_start(xs, 1, -1)) } catch e { println("other_start refused") }
    try { println(no_lower(xs, -1)) } catch e { println("no_lower refused") }
}
AE

"$compiler" --bce-lines room.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^room\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1 ($3): want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
# Proven.
expect 3 "0 1" "the record v[x..x + 8]"
expect 4 "0 3" "v[x], v[x + 7] and the record's r[7]"
expect 8 "0 1" "a record inside the room, v[x + 2..x + 8]"
# Kept.
expect 13 "1 0" "x + 7 >= v.len can wrap: the record"
expect 14 "1 1" "x + 7 >= v.len can wrap: v[x + 7] (r[0] is the record's)"
expect 18 "1 0" "a record one longer than the room"
expect 23 "1 0" "a record that does not start at x"
expect 28 "1 0" "no lower side: the record"
expect 29 "1 0" "no lower side: v[x]"

out=$("$ae" run room.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '23\n-1\n9\n13\ntoo_long refused\nother_start refused\nno_lower refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
# @checkfree: the record and every read of it, under one guard.
cat > cf.ae <<'AE'
@checkfree
room_for(v: int[], x: int) -> int {
    if x < 0 || x > v.len - 8 { return -1 }
    r = v[x..x + 8]
    return v[x] + v[x + 7] + r[7]
}
main() { println(room_for(make([]int, 8), 0)) }
AE
"$compiler" --check cf.ae 2> cf.err || { cat cf.err; exit 1; }
sed 's/x + 8\]/x + 9]/' cf.ae > cf_long.ae
if "$compiler" --check cf_long.ae 2> cf_long.err; then
    echo "@checkfree accepted a record longer than the room" >&2
    exit 1
fi
echo "  [PASS] bce_lines: room for a record"
