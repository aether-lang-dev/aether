#!/bin/sh
# Three more shapes the bounds prover takes:
# - a slice field of a struct-value parameter, `b.data[i]` under a guard
#   or loop on `b.data.len`, when nothing writes a field of `b` and the
#   field is only indexed or read for `.len`;
# - a minimum length, `requires out.len >= N` or a rejecting
#   `if out.len < N { return }`, for constant indexes below N;
# - `x & M` (in 0..M for any x) and `x % N` for an x known to be >= 0.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > fm.ae <<'AE'
struct Buf {
    data: float[]
    tag: int
}
struct Outer {
    buf: Buf
}
const SLOTS = 8
const TABLE[] = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15]

at(b: Buf, i: int) -> float {
    if i < 0 || i >= b.data.len { return -7.0 }
    return b.data[i]
}
put(b: Buf, i: int, v: float) -> int {
    if i < 0 || i >= b.data.len { return 0 }
    b.data[i] = v
    return 1
}
total(b: Buf) -> float {
    t = 0.0
    for (i = 0; i < b.data.len; i++) { t = t + b.data[i] }
    return t
}
deep(o: Outer, i: int) -> float {
    if i < 0 || i >= o.buf.data.len - 1 { return 0.0 }
    return o.buf.data[i] + o.buf.data[i + 1]
}
masked(x: int) -> int {
    return TABLE[x & 15]
}
ring(r: int[], head: int) -> int
    requires r.len >= SLOTS && head >= 0 {
    return r[head % SLOTS]
}
out3(out: float[]) -> int
    requires out.len >= 3 {
    out[0] = 1.0
    out[1] = 2.0
    out[2] = 3.0
    return 3
}
short(out: float[]) -> int {
    if out.len < 4 { return 0 }
    out[3] = 4.0
    return 1
}
rebound(b: Buf, i: int) -> float {
    if i < 0 || i >= b.data.len { return 0.0 }
    b.data = make([]float, 1)
    return b.data[i]
}
by_ptr(b: *Buf, i: int) -> float {
    if i < 0 || i >= b.data.len { return 0.0 }
    return b.data[i]
}
other(b: Buf, c: Buf, i: int) -> float {
    if i < 0 || i >= b.data.len { return 0.0 }
    return c.data[i]
}
sum(xs: float[]) -> float {
    t = 0.0
    for x in xs { t = t + x }
    return t
}
passed(b: Buf, i: int) -> float {
    if i < 0 || i >= b.data.len { return 0.0 }
    return b.data[i] + sum(b.data)
}
masked_wide(x: int) -> int {
    return TABLE[x & 31]
}
ring_neg(r: int[], head: int) -> int
    requires r.len >= SLOTS {
    return r[head % SLOTS]
}
out_past(out: float[]) -> int
    requires out.len >= 3 {
    out[3] = 1.0
    return 1
}
main() {
    xs = make([]float, 4)
    for (k = 0; k < 4; k++) { xs[k] = k as float }
    b = Buf { data: xs, tag: 0 }
    println(at(b, 3))
    println(at(b, 4))
    println(put(b, 0, 9.0))
    println(total(b))
    println(deep(Outer { buf: b }, 2))
    ys = make([]float, 4)
    p = ys as ptr
    println(at(Buf { data: p as float[], tag: 0 }, 2))
    ns = make([]int, 8)
    for (k = 0; k < 8; k++) { ns[k] = k * 10 }
    println(masked(37))
    println(masked(-1))
    println(ring(ns, 13))
    fs = make([]float, 4)
    println(out3(fs))
    println(short(fs))
    try { println(rebound(b, 2)) } catch e { println("rebound refused") }
    try { println(ring_neg(ns, -3)) } catch e { println("ring_neg refused") }
    try { println(masked_wide(20)) } catch e { println("wide refused") }
    try { println(out_past(make([]float, 3))) } catch e { println("out_past refused") }
}
AE

"$compiler" --bce-lines fm.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^fm\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1: want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
# Proven.
expect 13 "0 1"   # b.data[i] under i < b.data.len
expect 17 "0 1"   # an element write is not a field write
expect 22 "0 1"   # a loop to b.data.len
expect 27 "0 2"   # o.buf.data, with an offset
expect 30 "0 1"   # x & 15 into 16 entries
expect 34 "0 1"   # head % SLOTS with head >= 0 and r.len >= SLOTS
expect 38 "0 1"   # out[0..2] under requires out.len >= 3
expect 39 "0 1"
expect 40 "0 1"
expect 45 "0 1"   # out[3] after if out.len < 4 { return }
# Kept.
expect 51 "1 0"   # b.data rebound
expect 55 "0 1"   # through a pointer, nothing between the guard and the index
expect 59 "1 0"   # the guard bounds b.data, not c.data
expect 68 "1 0"   # b.data passed to a call
expect 71 "1 0"   # x & 31 into 16 entries
expect 75 "1 0"   # head may be negative
expect 79 "1 0"   # out[3] with out.len >= 3

# The field holding an unbounded view reads .len as -1: at() returns -7.
"$ae" run fm.ae > actual
printf '%s\n' 3.000000 -7.000000 1 15.000000 5.000000 -7.000000 5 15 50 3 1 \
    "rebound refused" "ring_neg refused" "wide refused" "out_past refused" > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# @checkfree over the three shapes.
cat > cf.ae <<'AE'
struct Buf {
    data: float[]
}
const TABLE[] = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15]

@checkfree
pick(b: Buf, out: int[], i: int, x: int) -> float
    requires out.len >= 2 {
    out[0] = TABLE[x & 15]
    out[1] = TABLE[x % 16]
    if i < 0 || i >= b.data.len { return 0.0 }
    return b.data[i]
}
main() {
    println(pick(Buf { data: make([]float, 2) }, make([]int, 2), 1, 3))
}
AE
if "$compiler" --check cf.ae 2> cf.err; then
    echo "@checkfree accepted x % 16 with x of unknown sign" >&2
    exit 1
fi
grep -q 'index range not proven' cf.err || { cat cf.err; exit 1; }
sed 's/requires out.len >= 2 {/requires out.len >= 2 \&\& x >= 0 \&\& i >= 0 {/' cf.ae > cf_ok.ae
"$compiler" --check cf_ok.ae 2> cf_ok.err || { cat cf_ok.err; exit 1; }
