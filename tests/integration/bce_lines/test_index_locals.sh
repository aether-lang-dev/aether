#!/bin/sh
# A local that holds an index expression is read as that expression
# (ae3d#1607): `at = i * 8` under `i < v.len / 8` proves `v[at]`,
# `v[at + 7]` and the record `v[at..at + 8]`, as `v[i * 8 + 7]` is proven.
# The local is bound once and declared where the loop's fact holds i
# unchanged, from a pure expression. Declared before the loop, written
# again, an offset past the stride, or made by a call, it keeps the check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > locs.ae <<'AE'
stride(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len / 8; i++) {
        at = i * 8
        r = v[at..at + 8]
        t = t + v[at] + v[at + 7] + r[7]
    }
    return t
}
offset(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len - 2; i++) {
        j = i + 1
        t = t + v[j + 1]
    }
    return t
}
before_loop(v: int[], i: int) -> int {
    at = i * 8
    t = 0
    for (i = 0; i < v.len / 8; i++) { t = t + v[at + 7] }
    return t
}
written(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len / 8; i++) {
        at = i * 8
        at = at + 1
        t = t + v[at + 7]
    }
    return t
}
past_stride(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len / 8; i++) {
        at = i * 8 + 1
        t = t + v[at + 7]
    }
    return t
}
twice(k: int) -> int { return k * 2 }
by_call(v: int[]) -> int {
    t = 0
    for (i = 0; i < v.len / 8; i++) {
        at = twice(i)
        t = t + v[at]
    }
    return t
}
main() {
    xs = make([]int, 16)
    for (k = 0; k < 16; k++) { xs[k] = k + 1 }
    println(stride(xs))
    println(offset(xs))
    println(before_loop(xs, 1))
    println(by_call(xs))
    try { println(written(xs)) } catch e { println("written refused") }
    try { println(past_stride(xs)) } catch e { println("past_stride refused") }
}
AE

"$compiler" --bce-lines locs.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^locs\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 5 "0 1" "the record v[at..at + 8]"
expect 6 "0 3" "v[at], v[at + 7], r[7]"
expect 14 "0 1" "v[j + 1] for j = i + 1 under i < v.len - 2"
# Kept.
expect 21 "1 0" "declared before the loop"
expect 29 "1 0" "written again"
expect 37 "1 0" "an offset past the stride"
expect 46 "1 0" "made by a call"

out=$("$ae" run locs.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '58\n133\n32\n4\nwritten refused\npast_stride refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: a local holding an index expression"
