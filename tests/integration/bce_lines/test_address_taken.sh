#!/bin/sh
# An address taken in a function costs only the proofs that rest on what
# it can reach (ae3d#1607). `&o.inner` through a pointer `o` reaches no
# local; `&s[0]` points at a slice's element, never its header; `&c` of an
# unrelated local reaches that local alone. Every one of them used to keep
# every check in the function. An address of the bound, the index, the
# view or the struct a bound is read from still keeps the check: a callee
# that keeps the pointer can write through it at any later point.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > addr.ae <<'AE'
struct Inner { a: int }
struct Outer { inner: Inner, n: int }
struct Floats { data: ptr, count: int }
peek(i: *Inner) -> int { return i.a }
poke(q: ptr) { (q as int[])[0] = 5 }

through_pointer(o: *Outer, p: ptr) -> int {
    v = (p as int[])[0..8]
    n = peek(&o.inner)
    return v[3] + n
}
unrelated_local(p: ptr, k: int) -> int {
    v = (p as int[])[0..k]
    c = Inner { a: 4 }
    t = peek(&c)
    for (i = 0; i < k; i++) { t = t + v[i] }
    return t
}
element(p: ptr, k: int) -> int {
    v = (p as int[])[0..k]
    poke(&v[0])
    t = 0
    for (i = 0; i < k; i++) { t = t + v[i] }
    return t
}
bound_addressed(p: ptr, k: int) -> int {
    n = k
    v = (p as int[])[0..n]
    poke(&n)
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
param_addressed(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    poke(&n)
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
index_addressed(p: ptr, k: int) -> int {
    v = (p as int[])[0..k]
    t = 0
    i = 0
    poke(&i)
    while i < k {
        t = t + v[i]
        i = i + 1
    }
    return t
}
struct_addressed(b: Floats, i: int) -> int {
    s = (b.data as int[])[0..b.count]
    poke(&b.count)
    if i < 0 || i >= b.count { return -1 }
    return s[i]
}
main() {
    xs = make([]int, 16)
    for (k = 0; k < 16; k++) { xs[k] = k + 1 }
    o = Outer { inner: Inner { a: 1 }, n: 2 }
    println(through_pointer(&o, xs as ptr))
    println(unrelated_local(xs as ptr, 3))
    println(element(xs as ptr, 3))
    println(index_addressed(xs as ptr, 3))
    try { println(bound_addressed(xs as ptr, 3)) } catch e { println("bound refused") }
    try { println(param_addressed(xs as ptr, 3)) } catch e { println("param refused") }
    try { println(struct_addressed(Floats { data: xs as ptr, count: 2 }, 4)) } catch e { println("struct refused") }
}
AE

"$compiler" --bce-lines addr.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^addr\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1 ($3): want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
line() { grep -n "$1" addr.ae | head -1 | cut -d: -f1; }
# Proven.
expect "$(line 'return v\[3\] + n')" "0 1" "&o.inner through a pointer"
expect 16 "0 1" "& of an unrelated local"
expect 23 "0 1" "& of a slice's element"
# Kept.
expect 31 "1 0" "& of the bound"
expect 38 "1 0" "& of the parameter bound"
expect 47 "1 0" "& of the index"
expect 56 "1 0" "& of the struct a bound is read from"

out=$("$ae" run addr.ae 2>&1) || { echo "$out"; exit 1; }
# element: v[0] becomes 5 (5 + 2 + 3); index_addressed: i starts at 5, past k.
[ "$out" = "$(printf '5\n10\n10\n0\nbound refused\nparam refused\nstruct refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: an address costs only the proofs it can reach"
