#!/bin/sh
# Making a view of a raw pointer, `(p as T[])[lo..hi]`, checks only
# 0 <= lo <= hi: the pointer has no extent to check hi against. When the
# facts in force prove both (a constant, a guard on the end itself, or a
# guard `i < end` with `i >= 0`), the view is made with no check, and a
# `@checkfree` accessor over such a view is accepted.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > views.ae <<'AE'
struct Floats {
    data: ptr
    count: int
}

at(b: Floats, i: int) -> float {
    if i < 0 || i >= b.count { return 0.0 }
    s = (b.data as f32[])[0..b.count]
    return s[i] as float
}
window(p: ptr, n: int) -> int {
    if n < 0 || n >= 1000 { return -1 }
    s = (p as int[])[0..n]
    return s.len
}
fixed(p: ptr) -> int {
    s = (p as int[])[2..8]
    t = (p as int[])[3..]
    return s.len + t[0]
}
loose(p: ptr, n: int) -> int {
    s = (p as int[])[0..n]
    return s.len
}
skip(p: ptr, n: int) -> int {
    if n < 0 || n >= 1000 { return -1 }
    s = (p as int[])[1..n]
    return s.len
}
backwards(p: ptr) -> int {
    s = (p as int[])[5..3]
    return s.len
}
main() {
    xs = make([]int, 64)
    for (k = 0; k < 64; k++) { xs[k] = k }
    fs = make([]f32, 4)
    fs[1] = 2.5 as f32
    println(at(Floats { data: fs as ptr, count: 4 }, 1))
    println(window(xs as ptr, 10))
    println(fixed(xs as ptr))
    println(loose(xs as ptr, 7))
    println(skip(xs as ptr, 7))
    try { println(skip(xs as ptr, 0)) } catch e { println("skip 0 refused") }
    try { println(loose(xs as ptr, -1)) } catch e { println("loose -1 refused") }
    try { println(backwards(xs as ptr)) } catch e { println("backwards refused") }
}
AE

# The decision for each view, by line: "<line> <kept> <elided>".
"$compiler" --bce-lines views.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^views\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1: want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
expect 8 "0 1"    # 0 <= i < b.count, so b.count >= 1
expect 13 "0 1"   # a guard on n itself
expect 17 "0 1"   # constants
expect 18 "0 1"   # [3..]: only 3 >= 0 is checked
expect 22 "1 0"   # nothing known of n
expect 27 "1 0"   # n may be 0, below 1
expect 31 "1 0"   # 5 > 3

"$ae" run views.ae > actual
printf '%s\n' 2.500000 10 9 7 6 "skip 0 refused" "loose -1 refused" "backwards refused" > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# @checkfree: the shaderlib accessor shape needs no check at all.
cat > cf.ae <<'AE'
struct Floats {
    data: ptr
    count: int
}

@checkfree
at(b: Floats, i: int) -> float {
    if i < 0 || i >= b.count { return 0.0 }
    s = (b.data as f32[])[0..b.count]
    return s[i] as float
}
main() {
    fs = make([]f32, 4)
    println(at(Floats { data: fs as ptr, count: 4 }, 1))
}
AE
"$compiler" --check cf.ae 2> cf.err || { cat cf.err; exit 1; }

# Without the lower side of the guard, neither i nor b.count is known to
# be nonnegative: the view's range check (and the index's) remain.
sed 's/if i < 0 || i >= b.count/if i >= b.count/' cf.ae > cf_open.ae
if "$compiler" --check cf_open.ae 2> cf_open.err; then
    echo "@checkfree accepted an accessor whose view range is unproven" >&2
    exit 1
fi
grep -q 'slice range' cf_open.err || { cat cf_open.err; exit 1; }
