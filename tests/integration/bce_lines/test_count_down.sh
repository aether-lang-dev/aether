#!/bin/sh
# Counting down, `for (i = v.len - 1; i >= 0; i--)` (ae3d#1607): i is at
# most v.len - 1 and at least 0 wherever the body runs, so `v[i]` needs no
# check; so do a literal start into a fixed array and `n - 1` for a view
# made with `n`. Starting at v.len, stopping below 0, an offset past the
# start, or a body that changes i keeps the check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > down.ae <<'AE'
down(v: int[]) -> int {
    t = 0
    for (i = v.len - 1; i >= 0; i--) { t = t * 10 + v[i] }
    return t
}
down_view(p: ptr, n: int) -> int {
    w = (p as int[])[0..n]
    t = 0
    for (i = n - 2; i >= 1; i -= 1) { t = t + w[i + 1] + w[i - 1] }
    return t
}
down_fixed() -> int {
    let a: int[4] = [1, 2, 3, 4]
    t = 0
    for (i = 3; i >= 0; i = i - 1) { t = t + a[i] }
    return t
}
from_len(v: int[]) -> int {
    t = 0
    for (i = v.len; i >= 0; i--) { t = t + v[i] }
    return t
}
past_start(v: int[]) -> int {
    t = 0
    for (i = v.len - 1; i >= 0; i--) { t = t + v[i + 1] }
    return t
}
moved(v: int[]) -> int {
    t = 0
    for (i = v.len - 1; i >= 0; i--) {
        if t == 0 { i = i + 1 }
        t = t + v[i]
    }
    return t
}
main() {
    xs = make([]int, 4)
    for (k = 0; k < 4; k++) { xs[k] = k + 1 }
    println(down(xs))
    println(down_view(xs as ptr, 4))
    println(down_fixed())
    try { println(from_len(xs)) } catch e { println("from_len refused") }
    try { println(past_start(xs)) } catch e { println("past_start refused") }
    try { println(moved(xs)) } catch e { println("moved refused") }
}
AE

"$compiler" --bce-lines down.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^down\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 3 "0 1" "v.len - 1 down to 0"
expect 9 "0 2" "n - 2 down to 1, one either side"
expect 15 "0 1" "a literal start into a fixed array"
# Kept.
expect 20 "1 0" "from v.len"
expect 25 "1 0" "one past the start"
expect 32 "1 0" "the body changes i"

out=$("$ae" run down.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '4321\n10\n10\nfrom_len refused\npast_start refused\nmoved refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: counting down"
