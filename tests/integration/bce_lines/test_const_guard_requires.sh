#!/bin/sh
# Bounds proofs from constants, multi-index guards and `requires`.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
compiler="$root/build/aetherc"
ae="$root/build/ae"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

# ECC's limb loops run to a `const` (`while i < NMAX` over uint32[NMAX]);
# ChaCha's quarter-round indexes with parameters its contract could bound.
cat > proofs.ae <<'AE'
const N = 4
const LAST = N - 1

struct Limbs {
    v: int[N]
}

@checkfree
fill(a: *Limbs) -> int {
    i = 0
    while i < N {
        a.v[i] = i + 1
        i = i + 1
    }
    return a.v[N - 1] + a.v[LAST] + a.v[0]
}
@checkfree
local_sum() -> int {
    int[N] v
    int total = 0
    for k in 0..N {
        v[k] = k
        total = total + v[k]
    }
    return total
}
@checkfree
pair(xs: int[], i: int, j: int) -> int {
    if j < xs.len && i >= 0 && i < xs.len && j >= 0 {
        return xs[i] + xs[j]
    }
    return -1
}
@checkfree
pair_or_none(xs: int[], i: int, j: int) -> int {
    if i < 0 || i >= xs.len || j < 0 || j >= xs.len {
        return -1
    }
    return xs[i] * xs[j]
}
@checkfree
swap(st: int[], a: int, b: int) -> int requires a >= 0 && a < st.len && b >= 0 && b < st.len {
    t = st[a]
    st[a] = st[b]
    st[b] = t
    return st[a] - st[b]
}
main() {
    Limbs l
    println(fill(&l))
    println(local_sum())
    println(pair([5, 6, 7], 0, 2))
    println(pair([5, 6, 7], 0, 3))
    println(pair_or_none([5, 6, 7], 1, 2))
    println(pair_or_none([5, 6, 7], -1, 2))
    println(swap([1, 2, 3], 0, 2))
}
AE
"$compiler" --bce-lines proofs.ae proofs.c 2> report || { cat report; exit 1; }
grep -F 'bce: kept=0 elided=16 unchecked=0' report || { cat report; exit 1; }
if grep -E 'aether_array_index\(|aether_slice_at(_w)?\(' proofs.c; then exit 1; fi
"$ae" run proofs.ae > actual
printf '%s\n' 9 6 12 -1 42 -1 2 > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }

# Every mutation must lose a proof. Checking the diagnostic also ensures
# that an unrelated type or syntax error cannot pass the test.
reject() {
    sed "$1" proofs.ae > broken.ae
    if "$compiler" ${3:-} --check broken.ae 2> err; then
        echo "unexpected proof for $1 ${3:-}" >&2
        exit 1
    fi
    grep -F "@checkfree: $2" err >/dev/null || { cat err; exit 1; }
}
# A bound the constant does not keep inside the array.
reject 's/while i < N {/while i < N + 1 {/' 'array write'
reject 's/for k in 0..N {/for k in 0..LAST + 2 {/' 'array write'
# A local named like the constant is not the constant.
reject 's/int\[N\] v$/N = 9; int[4] v/' 'array write'
# A guard missing one side of one index.
reject 's/ && j >= 0 {/ {/' 'slice read'
reject 's/ || j < 0 || / || /' 'slice read'
reject 's/i < xs.len \&\& j >= 0/i <= xs.len \&\& j >= 0/' 'slice read'
# A contract that bounds less, or a parameter changed after it held.
reject 's/ \&\& b < st.len {/ {/' 'slice'
reject 's/    t = st\[a\]/    a = a + 1; t = st[a]/' 'slice'
# Under --no-contracts the precondition is not checked, so it proves nothing.
reject 's/^//' 'slice' --no-contracts

# Two modules with a constant of the same name. Each loop is proved
# against its own module's value: K = 4 fits int[4], K = 64 does not, and
# that check must remain and fire.
mkdir -p lib/ma lib/mb
cat > lib/ma/module.ae <<'AE'
exports (fa)
const K = 4

fa() -> int {
    int[4] v
    i = 0
    while i < K {
        v[i] = i
        i = i + 1
    }
    return v[K - 1]
}
AE
cat > lib/mb/module.ae <<'AE'
exports (fb)
const K = 64

fb() -> int {
    int[4] v
    i = 0
    while i < K {
        v[i] = i
        i = i + 1
    }
    return v[3]
}
AE
cat > clash.ae <<'AE'
import ma
import mb

main() {
    println(ma.fa())
    try { println(mb.fb()) } catch e { println("overrun") }
}
AE
"$ae" check --bce-lines clash.ae 2> report || { cat report; exit 1; }
tr '\134' '/' < report > clash_report
grep -F 'lib/ma/module.ae:8  kept=0 elided=1' clash_report
grep -F 'lib/ma/module.ae:11  kept=0 elided=1' clash_report
grep -F 'lib/mb/module.ae:8  kept=1 elided=0' clash_report || { cat clash_report; exit 1; }
"$ae" run clash.ae > actual
printf '%s\n' 3 overrun > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized || { cat normalized; exit 1; }
