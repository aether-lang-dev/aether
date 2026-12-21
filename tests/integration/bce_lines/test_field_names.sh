#!/bin/sh
# A field that shares a name with a local view or its index is not the
# local (ae3d#1607). `p.n`, and `P { n: 1 }`, name a field of P: they
# neither rebind the view `n` nor change its length, so `n[0]` stays
# proven. The prover took any node carrying the name as a rebinding, so a
# function that read `p.n` lost the proof for its local `n`, and renaming
# the local brought it back. A real rebinding still keeps the check.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > fields.ae <<'AE'
struct P {
    n: int
    i: int
}

plain(c: ptr) -> int {
    n = (c as int[])[0..4]
    return n[0]
}
field_read(c: ptr, p: *P) -> int {
    n = (c as int[])[0..4]
    return n[0] + p.n
}
field_literal(c: ptr) -> int {
    n = (c as int[])[0..4]
    q = P { n: 1, i: 2 }
    return n[1] + q.i
}
index_field(c: ptr, p: *P) -> int {
    s = (c as int[])[0..8]
    t = 0
    for (i = 0; i < 8; i++) {
        t = t + s[i] + p.i
    }
    return t
}
rebound(c: ptr, d: ptr) -> int {
    n = (c as int[])[0..4]
    n = (d as int[])[0..2]
    return n[3]
}
main() {
    xs = make([]int, 8)
    for (k = 0; k < 8; k++) { xs[k] = k }
    p = P { n: 10, i: 1 }
    println(plain(xs as ptr) + field_read(xs as ptr, &p) + field_literal(xs as ptr) +
            index_field(xs as ptr, &p))
    try { println(rebound(xs as ptr, xs as ptr)) } catch e { println("rebound refused") }
}
AE

"$compiler" --bce-lines fields.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^fields\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1 ($3): want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
line() { grep -n "$1" fields.ae | head -1 | cut -d: -f1; }

expect "$(line 'return n\[0\]$')" "0 1" "no field read"
expect "$(line 'return n\[0\] + p.n')" "0 1" "p.n read beside view n"
expect "$(line 'return n\[1\] + q.i')" "0 1" "P { n: ... } beside view n"
expect "$(line 's\[i\] + p.i')" "0 1" "p.i read beside index i"
expect "$(line 'return n\[3\]')" "1 0" "real rebinding keeps the check"

out=$("$ae" run fields.ae 2>&1) || { echo "$out"; exit 1; }
[ "$out" = "$(printf '49\nrebound refused')" ] || { echo "unexpected output: $out" >&2; exit 1; }
echo "  [PASS] bce_lines: field names are not the local view or index"
