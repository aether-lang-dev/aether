#!/bin/sh
# The bounds prover reads 0x hex and 0b binary integer literals as it reads
# decimal ones: as a mask (`T[x & 0xF]`), a constant index (`T[0xF]`) and a
# loop bound (`i < 0x10`). Cryptography code writes its masks in hex; before
# this, `T[x & 0x3f]` kept its check while `T[x & 63]` was proven.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > hx.ae <<'AE'
const TABLE[] = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15]

hex_mask(x: int) -> int {
    return TABLE[x & 0xF]
}
bin_mask(x: int) -> int {
    return TABLE[x & 0b1111]
}
hex_index() -> int {
    return TABLE[0xF]
}
hex_loop() -> int {
    t = 0
    for (i = 0; i < 0x10; i++) { t = t + TABLE[i] }
    return t
}
hex_wide(x: int) -> int {
    return TABLE[x & 0x1F]
}
bin_wide(x: int) -> int {
    return TABLE[x & 0b11111]
}
hex_huge(x: long) -> int {
    return TABLE[x & 0xFFFFFFFFFF]
}
main() {
    println(hex_mask(0x37))
    println(bin_mask(-1))
    println(hex_index())
    println(hex_loop())
    try { println(hex_wide(20)) } catch e { println("hex_wide refused") }
    try { println(bin_wide(21)) } catch e { println("bin_wide refused") }
    try { println(hex_huge(22)) } catch e { println("hex_huge refused") }
}
AE

"$compiler" --bce-lines hx.ae out.c 2> report || { cat report; exit 1; }
decision() {
    awk -v line="$1" '
        match($0, /^hx\.ae:[0-9]+ +kept=[0-9]+ elided=[0-9]+/) {
            split(substr($0, RSTART, RLENGTH), f, /[: =]+/)
            if (f[2] == line) { print f[4], f[6]; found = 1 }
        }
        END { if (!found) print "none" }' report
}
expect() {
    got=$(decision "$1")
    [ "$got" = "$2" ] || { echo "line $1: want kept/elided $2, got $got" >&2; cat report >&2; exit 1; }
}
# Proven.
expect 4 "0 1"    # x & 0xF into 16 entries
expect 7 "0 1"    # x & 0b1111
expect 10 "0 1"   # a constant hex index
expect 14 "0 1"   # a loop to 0x10
# Kept.
expect 18 "1 0"   # x & 0x1F into 16 entries
expect 21 "1 0"   # x & 0b11111
expect 24 "1 0"   # a mask above INT32_MAX is not reasoned about

"$ae" run hx.ae > actual
printf '%s\n' 7 15 15 120 "hex_wide refused" "bin_wide refused" "hex_huge refused" > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# @checkfree accepts a hex-masked table read and rejects a mask too wide.
cat > cf.ae <<'AE'
const TABLE[] = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15]

@checkfree
pick(x: int) -> int {
    return TABLE[x & 0xF]
}
main() {
    println(pick(3))
}
AE
"$compiler" --check cf.ae 2> cf.err || { cat cf.err; exit 1; }
sed 's/0xF\]/0x1F]/' cf.ae > cf_bad.ae
if "$compiler" --check cf_bad.ae 2> cf_bad.err; then
    echo "@checkfree accepted x & 0x1F into 16 entries" >&2
    exit 1
fi
grep -q 'index range not proven' cf_bad.err || { cat cf_bad.err; exit 1; }
echo "  [PASS] bce_lines hex literals"
