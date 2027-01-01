#!/bin/sh
# A record whose ends are expressions has their difference as its length
# (ae3d#1607): `r = v[i * 8..i * 8 + 8]` has length 8 whatever i is, since
# both ends read the same pure expression with nothing between (a sum that
# wraps fails the range check, which then panics), so r[0] .. r[7] need no
# check. Ends that differ, that call something, or that read a module
# global keep the check; so does r[8].
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > ends.ae <<'AE'
var g = 1
twice(k: int) -> int { return k * 2 }

pure_ends(v: int[], i: int) -> int {
    r = v[i * 8..i * 8 + 8]
    return r[0] + r[7]
}
other_ends(v: int[], i: int) -> int {
    r = v[i * 8..i * 4 + 8]
    return r[0]
}
call_ends(v: int[], i: int) -> int {
    r = v[twice(i)..twice(i) + 8]
    return r[7]
}
global_ends(v: int[]) -> int {
    r = v[g * 2..g * 2 + 8]
    return r[7]
}
past_end(v: int[], i: int) -> int {
    r = v[i * 8..i * 8 + 8]
    return r[8]
}
main() {
    xs = make([]int, 24)
    for (k = 0; k < 24; k++) { xs[k] = k + 1 }
    println(pure_ends(xs, 1))
    println(call_ends(xs, 1))
    println(global_ends(xs))
    try { println(other_ends(xs, 2)) } catch e { println("other_ends refused") }
    try { println(past_end(xs, 1)) } catch e { println("past_end refused") }
}
AE

"$compiler" --bce-lines ends.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^ends\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 6 "0 2" "r[0], r[7] of v[i * 8..i * 8 + 8]"
# Kept.
expect 10 "1 0" "ends that differ"
expect 14 "1 0" "ends that call"
expect 18 "1 0" "ends that read a module global"
expect 22 "1 0" "one past the record"

out=$("$ae" run ends.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '25\n10\n10\nother_ends refused\npast_end refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: a record's ends are expressions"
