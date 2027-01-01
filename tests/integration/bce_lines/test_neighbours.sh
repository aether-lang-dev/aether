#!/bin/sh
# The element before and the element after (ae3d#1607). A loop from 1
# proves `v[i - 1]`: i - 1 is at least 0 and below i. A loop to
# `v.len - 1` (or `n - 1` for a view made with `n`) leaves room for
# `v[i + 1]`, as a guard `i >= v.len - 1` does. One step further keeps the
# check, and so does `i - 1` from 0.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > nb.ae <<'AE'
prev_one(v: int[]) -> int {
    t = 0
    for (i = 1; i < v.len; i++) { t = t + v[i - 1] }
    return t
}
next_one(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len - 1; i++) { t = t + v[i + 1] - v[i] }
    return t
}
after_bound(p: ptr, n: int) -> int {
    w = (p as int[])[0..n]
    t = 0
    i = 0
    while i < n - 1 {
        t = t + w[i + 1]
        i = i + 1
    }
    return t
}
before_from_zero(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len; i++) { t = t + v[i - 1] }
    return t
}
two_before(v: int[]) -> int {
    t = 0
    for (i = 1; i < v.len; i++) { t = t + v[i - 2] }
    return t
}
two_after(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len - 1; i++) { t = t + v[i + 2] }
    return t
}
main() {
    xs = make([]int, 4)
    for (k = 0; k < 4; k++) { xs[k] = k + 1 }
    println(prev_one(xs))
    println(next_one(xs))
    println(after_bound(xs as ptr, 4))
    try { println(before_from_zero(xs)) } catch e { println("before_from_zero refused") }
    try { println(two_before(xs)) } catch e { println("two_before refused") }
    try { println(two_after(xs)) } catch e { println("two_after refused") }
}
AE

"$compiler" --bce-lines nb.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^nb\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 3 "0 1" "v[i - 1] from 1"
expect 8 "0 2" "v[i + 1] and v[i] to v.len - 1"
expect 16 "0 1" "w[i + 1] to n - 1"
# Kept.
expect 23 "1 0" "v[i - 1] from 0"
expect 28 "1 0" "v[i - 2] from 1"
expect 33 "1 0" "v[i + 2] to v.len - 1"

out=$("$ae" run nb.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '6\n3\n9\nbefore_from_zero refused\ntwo_before refused\ntwo_after refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: the element before and after"
