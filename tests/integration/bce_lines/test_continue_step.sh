#!/bin/sh
# A `while` loop that takes its step early on the way to the next test,
# `if c { i = i + 1; continue }`, keeps `i < n` for the statements after
# that `if` (ae3d#1607): only `continue` follows the early step, so every
# later statement sees i as the loop's condition left it. An early step
# with no `continue` after it, of another stride, or with an index between
# it and the `continue`, still keeps the check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > cont.ae <<'AE'
skip_odd(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    t = 0
    i = 0
    while i < n {
        if v[i] % 2 == 1 { i = i + 1; continue }
        t = t + v[i]
        i = i + 1
    }
    return t
}
no_continue(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    t = 0
    i = 0
    while i < n {
        if t > 4 { i = i + 1 }
        t = t + v[i]
        i = i + 1
    }
    return t
}
other_stride(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    t = 0
    i = 0
    while i < n {
        if t > 4 { i = i + 2; continue }
        t = t + v[i]
        i = i + 1
    }
    return t
}
index_after_step(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    t = 0
    i = 0
    while i < n {
        if t > 4 { i = i + 1; t = t + v[i]; continue }
        t = t + v[i]
        i = i + 1
    }
    return t
}
main() {
    xs = make([]int, 8)
    for (k = 0; k < 8; k++) { xs[k] = k + 1 }
    println(skip_odd(xs as ptr, 6))
    println(other_stride(xs as ptr, 4))
    try { println(no_continue(xs as ptr, 4)) } catch e { println("no_continue refused") }
    try { println(index_after_step(xs as ptr, 4)) } catch e { println("index_after_step refused") }
}
AE

"$compiler" --bce-lines cont.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^cont\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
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
expect 6 "0 1" "the early step's condition"
expect 7 "0 1" "after the early step and continue"
# Kept.
expect 18 "1 0" "an early step with no continue"
expect 29 "1 0" "an early step of another stride"
expect 39 "1 0" "an index after the early step"
expect 40 "1 0" "after an early step with an index in its block"

out=$("$ae" run cont.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '12\n6\nno_continue refused\nindex_after_step refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: an early step before continue keeps the loop's bound"
