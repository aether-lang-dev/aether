#!/bin/sh
# Two views with one count (ae3d#1607): with `v = (p as T[])[0..n]` and
# `w = (q as T[])[0..n]`, a loop on `i < v.len` bounds w[i] as well, since
# both views have length n and n has one value wherever it is read. A
# second view made with another count, or a shorter one, keeps its check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > two.ae <<'AE'
dot(p: ptr, q: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    w = (q as int[])[0..n]
    t = 0
    for (i = 0; i < v.len; i++) { t = t + v[i] * w[i] }
    return t
}
fixed(p: ptr, q: ptr) -> int {
    v = (p as int[])[0..4]
    w = (q as int[])[0..4]
    t = 0
    for (i = 0; i < w.len; i++) { t = t + v[i] }
    return t
}
other_count(p: ptr, q: ptr, n: int, m: int) -> int {
    v = (p as int[])[0..n]
    w = (q as int[])[0..m]
    t = 0
    for (i = 0; i < v.len; i++) { t = t + w[i] }
    return t
}
shorter(p: ptr, q: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    w = (q as int[])[0..n - 1]
    t = 0
    for (i = 0; i < v.len; i++) { t = t + w[i] }
    return t
}
main() {
    xs = make([]int, 8)
    for (k = 0; k < 8; k++) { xs[k] = k + 1 }
    println(dot(xs as ptr, xs as ptr, 3))
    println(fixed(xs as ptr, xs as ptr))
    try { println(other_count(xs as ptr, xs as ptr, 3, 2)) } catch e { println("other_count refused") }
    try { println(shorter(xs as ptr, xs as ptr, 3)) } catch e { println("shorter refused") }
}
AE

"$compiler" --bce-lines two.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^two\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 5 "0 2" "v[i] and w[i] under i < v.len, both of length n"
expect 12 "0 1" "v[i] under i < w.len, both of length 4"
# Kept.
expect 19 "1 0" "w made with another count"
expect 26 "1 0" "w one shorter"

out=$("$ae" run two.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '14\n10\nother_count refused\nshorter refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: two views with one count"
