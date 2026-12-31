#!/bin/sh
# A local bound once is as fixed as a parameter where its one declaration
# dominates the read: `n = k + 1; v = (p as T[])[0..n]` and a loop
# `i < n` prove v[i] (ae3d#1607, the commonest kept check there). Each
# read sees the value of the declaration's latest run, and running it
# again means entering its block again, which makes the view and the loop
# again too. A local written again, captured by a closure or with its
# address taken still keeps the check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > locals.ae <<'AE'
local_count(p: ptr, k: int) -> int {
    n = k + 1
    v = (p as int[])[0..n]
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
per_row(p: ptr, rows: int) -> int {
    t = 0
    for (j = 0; j < rows; j++) {
        n = j + 1
        v = (p as int[])[0..n]
        i = 0
        while i < n {
            t = t + v[i]
            i = i + 1
        }
    }
    return t
}
guarded(p: ptr, k: int, i: int) -> int {
    n = k * 2
    v = (p as int[])[0..n]
    if i < 0 || i >= n { return -1 }
    return v[i]
}
rewritten(p: ptr, k: int) -> int {
    n = k
    v = (p as int[])[0..n]
    n = n + 1
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
bumped(p: ptr, k: int) -> int {
    n = k
    v = (p as int[])[0..n]
    n++
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
captured(p: ptr, k: int) -> int {
    n = k
    v = (p as int[])[0..n]
    f = | z: int | { return n + z }
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t + f(0) - n
}
addressed(p: ptr, k: int) -> int {
    n = k
    v = (p as int[])[0..n]
    _q = &n
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
main() {
    xs = make([]int, 16)
    for (k = 0; k < 16; k++) { xs[k] = k + 1 }
    println(local_count(xs as ptr, 3))
    println(per_row(xs as ptr, 3))
    println(guarded(xs as ptr, 2, 3))
    println(guarded(xs as ptr, 2, 4))
    println(captured(xs as ptr, 3))
    println(addressed(xs as ptr, 3))
    try { println(rewritten(xs as ptr, 3)) } catch e { println("rewritten refused") }
    try { println(bumped(xs as ptr, 3)) } catch e { println("bumped refused") }
}
AE

"$compiler" --bce-lines locals.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^locals\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 5 "0 1" "loop to a local bound once"
expect 15 "0 1" "a local bound once per iteration, the view made beside it"
expect 25 "0 1" "a rejecting guard on a local bound once"
# Kept.
expect 32 "1 0" "the local written again"
expect 40 "1 0" "n++"
expect 48 "1 0" "captured by a closure"
expect 56 "1 0" "address taken"

out=$("$ae" run locals.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '10\n10\n4\n-1\n6\n6\nrewritten refused\nbumped refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: a local bound once bounds a view and a loop"
