#!/bin/sh
# A view of a raw pointer made with an explicit end, `(p as T[])[0..n]`,
# has length n: an index a guard or loop bounds by that same n (a constant,
# a local or parameter bound once, or a field of a struct value nothing
# writes) needs no check. A rejecting guard bounds the statements after it.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

# ae3d's shaderlib keeps a buffer as { data: ptr, count: int } and tests
# the count by hand before each index of the raw view.
cat > views.ae <<'AE'
struct Floats {
    data: ptr
    count: int
}

at_count(b: Floats, i: int) -> float {
    if b.data == null || i < 0 || i >= b.count { return 0.0 }
    s = (b.data as f32[])[0..b.count]
    return s[i] as float
}
set_count(b: Floats, i: int, v: float) -> int {
    if b.data == null || i < 0 || i >= b.count { return 0 }
    s = (b.data as f32[])[0..b.count]
    s[i] = v as f32
    return 1
}
sum_n(p: ptr, n: int) -> float {
    s = (p as f32[])[0..n]
    t = 0.0
    for (i = 0; i < n; i++) { t = t + (s[i] as float) }
    return t
}
sum_field(b: Floats) -> float {
    s = (b.data as f32[])[..b.count]
    t = 0.0
    i = 0
    while i < b.count {
        t = t + (s[i] as float)
        i = i + 1
    }
    return t
}
diagonal(p: ptr) -> float {
    c = (p as f32[])[0..16]
    return (c[0] + c[5] + c[10] + c[15]) as float
}
lane(p: ptr, i: int) -> float {
    s = (p as f32[])[0..8]
    if i < 0 || i >= 8 { return -1.0 }
    return s[i] as float
}
main() {
    buf = make([]f32, 16)
    for (k = 0; k < 16; k++) { buf[k] = k as f32 }
    b = Floats { data: buf as ptr, count: 16 }
    println(at_count(b, 3))
    println(at_count(b, 16))
    println(set_count(b, 2, 7.0))
    println(set_count(b, -1, 7.0))
    println(sum_n(buf as ptr, 4))
    println(sum_field(b))
    println(diagonal(buf as ptr))
    println(lane(buf as ptr, 7))
    println(lane(buf as ptr, 8))
}
AE
# Every index in the six functions above: at_count 1, set_count 1, sum_n 1,
# sum_field 1, diagonal 4, lane 1. main's own loop is a separate count.
elided_in() {
    "$compiler" --bce-lines "$1" out.c 2> report || { cat report; exit 1; }
    awk -v from=6 -v to=41 '
        match($0, /\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] >= from && f[2] <= to) { kept += f[4]; elided += f[6] }
        }
        END { printf "%d %d\n", kept, elided }' report
}
# All 9 indexes are proven, and 4 of the six views are made with no range
# check (a guard or a constant shows 0 <= end): sum_n and sum_field know
# nothing of the count before the view, so those two keep theirs.
[ "$(elided_in views.ae)" = "2 13" ] || { echo "got $(elided_in views.ae)"; cat report; exit 1; }
"$ae" run views.ae > actual
printf '%s\n' 3.000000 0.000000 1 0 11.000000 125.000000 30.000000 7.000000 -1.000000 > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# Each mutation must cost at least one proof (more than 2 kept), and
# still compile: an unrelated error would show as a failed compile.
lost_proof() {
    got=$(elided_in broken.ae)
    [ "${got% *}" -gt 2 ] || { echo "unexpected proof for $1: $got" >&2; exit 1; }
}
reject() {
    sed "$1" views.ae > broken.ae
    lost_proof "$1"
}
# A guard missing a side, or bounding by another count.
reject 's/ || i < 0 || i >= b.count { return 0.0 }/ || i >= b.count { return 0.0 }/'
reject 's/s = (b.data as f32\[\])\[0..b.count\]$/s = (b.data as f32[])[0..b.count + 1]/'
reject 's/    if i < 0 || i >= 8 { return -1.0 }/    if i < 0 || i >= 9 { return -1.0 }/'
reject 's/return (c\[0\] + c\[5\]/return (c[16] + c[5]/'
# A view that does not start at 0.
reject 's/s = (p as f32\[\])\[0..n\]/s = (p as f32[])[1..n]/'
# The bound changes between the view and the index.
reject 's/    s = (p as f32\[\])\[0..n\]/    s = (p as f32[])[0..n]; n = n + 1/'
reject 's/    s = (b.data as f32\[\])\[..b.count\]/    s = (b.data as f32[])[..b.count]; b.count = b.count + 1/'
reject 's/    s = (b.data as f32\[\])\[..b.count\]/    s = (b.data as f32[])[..b.count]; b.count++/'
# The index changes after the guard.
reject 's/    s = (b.data as f32\[\])\[0..b.count\]$/    s = (b.data as f32[])[0..b.count]; i = i + 1/'
# The view is grown, or rebound.
reject 's/    s\[i\] = v as f32/    s = (b.data as f32[])[0..1]; s[i] = v as f32/'
# A pointer to the struct: a call could change the count.
reject 's/^set_count(b: Floats,/set_count(b: *Floats,/; s/println(set_count(b,/println(set_count(\&b,/'
# A closure could reach the bound.
# (awk, not sed: BSD sed has no `0,/re/` first-match address.)
awk '!done && $0 == "    t = 0.0" { print "    t = 0.0; _f = || { return n }"; done = 1; next } { print }' \
    views.ae > broken.ae
lost_proof 'closure capturing n'
# A guard that does not return.
reject 's/ || i < 0 || i >= b.count { return 0.0 }/ || i < 0 || i >= b.count { println("x") }/'

# A guard that returns may still fall through to an index it does not
# bound: that one keeps its check and fires.
cat > overrun.ae <<'AE'
pick(p: ptr, n: int, i: int) -> int {
    if i < 0 || i >= n { return -1 }
    s = (p as int[])[0..n]
    return s[i + 1]
}
main() {
    buf = make([]int, 4)
    println(pick(buf as ptr, 4, 1))
    try { println(pick(buf as ptr, 4, 3)) } catch e { println("overrun") }
}
AE
"$ae" run overrun.ae > actual
printf '%s\n' 0 overrun > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# A loop can read a view before the statement that makes it runs again:
# there it is the previous pass's view, made with an older bound, and the
# index keeps its check, and fires. A local bound once whose declaration
# comes before both the view and the guard is fixed, and proves its index.
cat > stale.ae <<'AE'
grow(k: int) -> int { return 2 + k }
stale(p: ptr, i: int) -> int {
    k = 0
    while k < 3 {
        n = grow(k)
        if i >= 0 && i < n { return s[i] }
        s = (p as int[])[0..n]
        k = k + 1
    }
    return 0
}
local(p: ptr, i: int) -> int {
    n = 2
    s = (p as int[])[0..n]
    if i < 0 || i >= n { return -1 }
    return s[i]
}
main() {
    buf = make([]int, 8)
    try { println(stale(buf as ptr, 2)) } catch e { println("overrun") }
    println(local(buf as ptr, 1))
}
AE
"$compiler" --bce-lines stale.ae stale.c 2> report || { cat report; exit 1; }
grep -F 'stale.ae:6  kept=1 elided=0' report || { cat report; exit 1; }
grep -F 'stale.ae:16  kept=0 elided=1' report || { cat report; exit 1; }
"$ae" run stale.ae > actual
printf '%s\n' overrun 0 > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# @checkfree follows the ownership pass's intrinsics: a local copy of a
# slice is no unknown call.
cat > copy.ae <<'AE'
@checkfree
lengths(xs: int[]) -> int {
    ys = xs
    return ys.len + xs.len
}
main() { println(lengths([1, 2, 3])) }
AE
"$compiler" --check copy.ae 2> err || { cat err; exit 1; }
