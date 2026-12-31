#!/bin/sh
# A bound the prover holds fixed must not be written: `n++`, `n--`,
# `n += 1` and `n = n + 1` each give a parameter `n` a second value, so a
# view made with `n` is no longer as long as a loop to `n` runs. `n++` and
# `n--` are a unary node over the name, not a node that carries it, and the
# prover counted the parameter as bound once: the loop's index was proven
# against the view made with the old `n` and read one past its end.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > writes.ae <<'AE'
fixed(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
bumped(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    n++
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
shrunk(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i]; n-- }
    return t
}
added(p: ptr, n: int) -> int {
    v = (p as int[])[0..n]
    n += 1
    t = 0
    for (i = 0; i < n; i++) { t = t + v[i] }
    return t
}
main() {
    xs = make([]int, 8)
    for (k = 0; k < 8; k++) { xs[k] = k + 1 }
    println(fixed(xs as ptr, 3))
    println(shrunk(xs as ptr, 4))
    try { println(bumped(xs as ptr, 3)) } catch e { println("bumped refused") }
    try { println(added(xs as ptr, 3)) } catch e { println("added refused") }
}
AE

"$compiler" --bce-lines writes.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^writes\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1 ($3): want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
expect 4 "0 1" "n bound once"
expect 11 "1 0" "n++ after the view"
expect 17 "1 0" "n-- in the loop"
expect 24 "1 0" "n += 1 after the view"

out=$("$ae" run writes.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '6\n3\nbumped refused\nadded refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: a written bound is not fixed"
