#!/bin/sh
# One guard can bound an index and the offsets after it: `at >= s.len - C`
# (rejecting, or `at < s.len - C` in a `requires`) proves s[at + k] for
# 0 <= k <= C, and `j >= s.len / W` proves s[j * W + k] for k < W. A record
# view `r = xs[at..at + C]` has length C, so r[0] .. r[C - 1] need no check.
# `at + C >= s.len` is not accepted: `int` wraps, so for an `at` near
# INT_MAX the sum is negative and the guard lets it through.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > offsets.ae <<'AE'
struct Rec {
    at: int
}
var g_at = 0

toes(s: float[], at: int) -> float {
    if at < 0 || at >= s.len - 3 { return -1.0 }
    return s[at] + s[at + 1] + s[2 + at] + s[at + 3]
}
offset(s: float[], at: int, k: int) -> float {
    if at < 0 || at >= s.len - 3 || k < 0 || k >= 4 { return -1.0 }
    return s[at + k]
}
pose(s: float[], j: int, k: int) -> float {
    if j < 0 || j >= s.len / 10 || k < 0 || k >= 10 { return -1.0 }
    return s[j * 10 + 3] + s[j * 10 + k]
}
cols(p: ptr, n: int, at: int) -> float {
    if at < 0 || at >= n - 2 { return -1.0 }
    s = (p as float[])[0..n]
    return s[at] + s[at + 2]
}
req(s: float[], at: int) -> float
    requires at >= 0 && at < s.len - 3 {
    return s[at] + s[at + 3]
}
record(xs: float[], at: int) -> float {
    r = xs[at..at + 4]
    return r[0] + r[3]
}
record_field(xs: float[], q: Rec) -> float {
    r = xs[q.at..q.at + 4]
    return r[3]
}
consts(p: ptr) -> float {
    m = (p as float[])[4..20]
    return m[0] + m[15]
}
past(s: float[], at: int) -> float {
    if at < 0 || at >= s.len - 3 { return -1.0 }
    return s[at + 4]
}
offset_far(s: float[], at: int, k: int) -> float {
    if at < 0 || at >= s.len - 2 || k < 0 || k >= 4 { return -1.0 }
    return s[at + k]
}
moved(s: float[], at: int) -> float {
    if at < 0 || at >= s.len - 3 { return -1.0 }
    at = at + 1
    return s[at + 3]
}
wrapping(s: float[], at: int) -> float {
    if at < 0 || at + 3 >= s.len { return -1.0 }
    return s[at + 3]
}
lane(s: float[], j: int) -> float {
    if j < 0 || j >= s.len / 4 { return -1.0 }
    return s[j * 4 + 4]
}
record_past(xs: float[], at: int) -> float {
    r = xs[at..at + 4]
    return r[4]
}
record_ptr(xs: float[], p: *Rec) -> float {
    r = xs[p.at..p.at + 4]
    return r[3]
}
record_global(xs: float[]) -> float {
    r = xs[g_at..g_at + 4]
    return r[3]
}
main() {
    xs = make([]float, 40)
    for (k = 0; k < 40; k++) { xs[k] = k as float }
    println(toes(xs, 2))
    println(toes(xs, 37))
    println(offset(xs, 36, 3))
    println(pose(xs, 3, 9))
    println(cols(xs as ptr, 40, 37))
    println(req(xs, 36))
    println(record(xs, 5))
    println(record_field(xs, Rec { at: 10 }))
    println(consts(xs as ptr))
    try { println(past(xs, 36)) } catch e { println("past refused") }
    try { println(record(xs, 37)) } catch e { println("record refused") }
    try { println(req(xs, 37)) } catch e { println("req refused") }
}
AE

"$compiler" --bce-lines offsets.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^offsets\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 8 "0 4"    # at, at + 1, 2 + at, at + 3 under at < s.len - 3
expect 12 "0 1"   # at + k, k in 0..3
expect 16 "0 2"   # j * 10 + 3 and j * 10 + k under j < s.len / 10
expect 20 "0 1"   # the view: at < n - 2 shows n >= 3
expect 21 "0 2"   # at, at + 2 under at < n - 2, the view's length n
expect 25 "0 2"   # the same from a requires
expect 28 "1 0"   # a record of a slice still checks at + 4 <= xs.len ...
expect 29 "0 2"   # ... and has length 4
expect 32 "1 0"
expect 33 "0 1"   # a record starting at a field of a struct value
expect 36 "0 1"   # a constant view [4..20] ...
expect 37 "0 2"   # ... has length 16
# Kept.
expect 41 "1 0"   # at + 4, one past the guard's room
expect 45 "1 0"   # k up to 3, room for 2
expect 50 "1 0"   # at changes after the guard
expect 54 "1 0"   # at + 3 >= s.len may wrap
expect 58 "1 0"   # lane 4 of groups of 4
expect 62 "1 0"   # r[4] of a record of 4
expect 66 "1 0"   # p.at through a pointer: making r may run code that changes it
expect 70 "1 0"   # a module global: the same

"$ae" run offsets.ae > actual
printf '%s\n' 14.000000 -1.000000 39.000000 72.000000 76.000000 75.000000 13.000000 13.000000 \
    23.000000 "past refused" "record refused" "req refused" > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# @checkfree: a strided read under one guard.
cat > cf.ae <<'AE'
@checkfree
toes(s: float[], at: int) -> float {
    if at < 0 || at >= s.len - 3 { return -1.0 }
    return s[at] + s[at + 3]
}
main() {
    xs = make([]float, 8)
    println(toes(xs, 4))
}
AE
"$compiler" --check cf.ae 2> cf.err || { cat cf.err; exit 1; }
sed 's/s\[at + 3\]/s[at + 4]/' cf.ae > cf_past.ae
if "$compiler" --check cf_past.ae 2> cf_past.err; then
    echo "@checkfree accepted an offset past the guard's room" >&2
    exit 1
fi
grep -q 'general body keeps a check' cf_past.err || { cat cf_past.err; exit 1; }
