#!/bin/sh
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

# Ae3d test_kernel's batch of 19 samples, 37 inputs per sample. Exercise
# bounded storage here. The actual native shader helpers use raw views.
cat > nested.ae <<'AE'
@checkfree
batch(a: int[703]) -> int {
    total = 0
    for row in 0..19 {
        k = 0
        while k < 37 {
            total = total + a[row * 37 + k]
            k += 1
        }
    }
    return total
}
@checkfree
lanes(a: int[24]) -> int {
    total = 0
    for (i = 0; i < 24; i += 4) {
        for j in 0..4 { total = total + a[i + j] }
    }
    return total
}
@checkfree
triples(xs: int[]) -> int {
    total = 0
    for i in 0..xs.len / 3 {
        for lane in 0..3 {
            total = total + xs[3 * i + lane]
            xs[i * 3 + lane] = lane
        }
    }
    return total
}
@checkfree
odd(a: int[8]) -> int {
    s = 0
    i = 1
    while i < 8 {
        s = s + a[i]
        i = i + 2
    }
    return s
}
@checkfree
lists() -> int {
    n = 0
    for x in [1, 2] {
        for y in [3, 4] { n = n + x * y }
    }
    return n
}
main() {
    int[703] samples
    for i in 0..703 { samples[i] = i }
    println(batch(samples))
    int[24] a
    for i in 0..24 { a[i] = i }
    println(lanes(a))
    println(odd([1,2,3,4,5,6,7,8]))
    println(lists())
    println(triples([]))
    println(triples([7]))
    println(triples([1,2,3,4,5,6,7]))
}
AE
"$compiler" --bce-lines nested.ae nested.c 2> report || { cat report; exit 1; }
grep -F 'bce: kept=0 elided=9 unchecked=0' report
if grep -E 'aether_array_index\(|aether_slice_at(_w)?\(' nested.c; then exit 1; fi
grep -q 'aether_slice_view_at_w(xs,' nested.c
"$ae" run nested.ae > actual
printf '%s\n' 246753 276 20 21 0 0 21 > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized

# Every mutation must lose a proof. Checking the diagnostic also ensures
# that an unrelated type or syntax error cannot pass the test.
reject() {
    sed "$1" nested.ae > broken.ae
    if "$compiler" --check broken.ae 2> err; then
        echo "unexpected proof for $1" >&2
        exit 1
    fi
    grep -F "@checkfree: $2" err >/dev/null || { cat err; exit 1; }
}
reject 's/row \* 37/row * 38/' 'array read'
reject 's/i += 4/i += 3/' 'array read'
reject 's/i += 4/i += 0/' 'array read'
reject 's/j in 0..4/i in 0..4/;s/a\[i + j\]/a[i + 23]/' 'array read'
reject 's/k += 1/row = row + 1; k += 1/' 'array read'
reject 's/j in 0..4/j in 0..5/' 'array read'
reject 's/lane in 0..3/lane in 0..4/' 'slice read'
reject 's/3 \* i/4 * i/' 'slice read'
reject 's/total = total + xs/xs = []; total = total + xs/' 'slice write'
reject 's/i = i + 2/i = i + 2147483647/' 'array read'
reject 's/row \* 37/(row * 2147483647) % 37/' 'array read'

cat > partial.ae <<'AE'
partial(a: int[10]) -> int {
    i = 0
    while i < 10 {
        for k in 0..4 { a[i + k] = 1 }
        i += 4
    }
    return 0
}
main() {
    int[10] a
    try { println(partial(a)) } catch e { println("tail") }
}
AE
"$compiler" --bce-lines partial.ae partial.c 2> report
grep -F 'bce: kept=1 elided=0 unchecked=0' report
grep -q 'aether_array_index(' partial.c
"$ae" run partial.ae | tr -d '\r' | grep -x tail
# Inspect actual ML-KEM and SHA-3 sites. Locate them by source text so
# inserting unrelated lines above a kernel doesn't change the test.
cd "$root"
"$compiler" --check --bce-lines tests/integration/crypto_mlkem/test_crypto_mlkem.ae 2> "$tmp/mlkem"
site() {
    src=std/cryptography/$1/module.ae
    line=$(awk -v needle="$2" 'index($0, needle) { print NR; exit }' "$src")
    test -n "$line"
    tr '\134' '/' < "$tmp/mlkem" | grep -F "$1/module.ae:$line  $3"
}
site mlkem 'z = ZETAS[64 + i]' 'kept=0 elided=1'
site sha3 'b1 = c.bb[((x + 1) % 5) + 5 * y]' 'kept=0 elided=1'
# A counter carried across stages and a caller-supplied polyvec base
# remain outside the proof. Both checks must survive.
site mlkem 'zeta = ZETAS[k]' 'kept=1 elided=0'
site mlkem 'u = mul_mont(zeta, pv[base + jj + len])' 'kept=1 elided=0'
echo '  [PASS] nested_ranges'
