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
cat > subrange.ae <<'AE'
get(a: int[8]) -> int { return a[2..5][2] }
from(a: int[8]) -> int { return a[2..][0] }
to(a: int[8]) -> int { return a[..5][4] }
main() {
    int[8] a = [1,2,3,4,5,6,7,8]
    println(get(a) + from(a) + to(a))
}
AE
"$compiler" --bce-lines subrange.ae subrange.c 2> report
grep -F 'bce: kept=3 elided=3 unchecked=0' report
test "$(grep -c 'aether_slice_sub(' subrange.c)" -eq 2
test "$(grep -c 'aether_slice_from(' subrange.c)" -eq 1
if grep -q 'aether_slice_at(' subrange.c; then exit 1; fi
"$ae" run subrange.ae | tr -d '\r' | grep -x 13
cat > outside.ae <<'AE'
@checkfree
bad(a: int[8]) -> int { return a[2..5][3] }
main() {}
AE
if "$compiler" --check outside.ae 2> err; then exit 1; fi
grep -F '@checkfree: slice read' err
cat > dynamic.ae <<'AE'
@checkfree
bad(a: int[8], i: int) -> int { return a[2..5][i] }
main() {}
AE
if "$compiler" --check dynamic.ae 2> err; then exit 1; fi
grep -F '@checkfree: slice read' err
cat > invalid_range.ae <<'AE'
f(a: int[8]) -> int { return a[6..10][0] }
main() {}
AE
"$compiler" --bce-lines invalid_range.ae invalid_range.c 2> report
grep -F 'bce: kept=2 elided=0 unchecked=0' report
grep -q 'aether_slice_sub(' invalid_range.c
grep -q 'aether_slice_at(' invalid_range.c

# Use the smallest possible length, including a moving four-element window.
cat > windows.ae <<'AE'
windows(a: int[8]) -> int {
    total = 0
    for i in 0..3 {
        total = total + a[2..5][i]
        total = total + a[i..][5]
        total = total + a[..i + 1][0]
    }
    for (i = 0; i < 8; i += 4) {
        for j in 0..4 {
            a[i..i + 4][j] = j
            total = total + a[i..i + 4][j]
        }
    }
    return total
}
main() {
    int[8] a = [1,2,3,4,5,6,7,8]
    println(windows(a))
}
AE
"$compiler" --bce-lines windows.ae windows.c 2> report
grep -F 'bce: kept=5 elided=5 unchecked=0' report
grep -q 'aether_slice_view_at_w(aether_slice_sub(' windows.c
if grep -E 'aether_slice_at(_w)?\(' windows.c; then exit 1; fi
"$ae" run windows.ae | tr -d '\r' | grep -x 48

# The last lane is one past the end. The first failing store must panic.
sed 's/j in 0..4/j in 0..5/;s/println(windows(a))/try { println(windows(a)) } catch e { println("tail") }/' windows.ae > tail.ae
"$compiler" --bce-lines tail.ae tail.c 2> report
grep -F 'bce: kept=7 elided=3 unchecked=0' report
grep -q 'aether_slice_at_w(' tail.c
"$ae" run tail.ae | tr -d '\r' | grep -x tail

cat > uncertain.ae <<'AE'
probe(a: int[8]) -> int {
    total = 0
    for i in 0..3 {
        total = total + a[i..][6]
        total = total + a[..i][0]
        total = total + a[i..i + 7][0]
        total = total + a[i..i + 2147483647][0]
        total = total + a[2..5][i - 1]
    }
    return total
}
main() {}
AE
"$compiler" --bce-lines uncertain.ae uncertain.c 2> report
grep -F 'bce: kept=10 elided=0 unchecked=0' report

# An explicit upper bound fixes the length only after construction succeeds.
cat > closed.ae <<'AE'
closed(xs: int[]) -> int {
    total = 0
    for i in 0..3 { total = total + xs[2..5][i] }
    return total
}
main() {
    println(closed([1,2,3,4,5]))
    try { println(closed([1,2])) } catch e { println("short") }
}
AE
"$compiler" --bce-lines closed.ae closed.c 2> report
grep -F 'bce: kept=1 elided=1 unchecked=0' report
grep -q 'aether_slice_view_at(aether_slice_sub(' closed.c
"$ae" run closed.ae > actual
printf '%s\n' 12 short > expected
tr -d '\r' < actual > normalized
same_bytes expected normalized

sed 's/2\.\.5/2../' closed.ae > open.ae
"$compiler" --bce-lines open.ae open.c 2> report
grep -F 'bce: kept=2 elided=0 unchecked=0' report
grep -q 'aether_slice_at(aether_slice_from(' open.c
# A proven store must still reject a read-only derived view.
cat > readonly.ae <<'AE'
import std.string
write(xs: byte[], i: int) {
    if i >= 0 && i < 3 { xs[1..4][i] = 65 }
}
main() {
    try { write(string.bytes("hello"), 1) } catch e { println("readonly") }
}
AE
"$compiler" --bce-lines readonly.ae readonly.c 2> report
grep -F 'readonly.ae:3  kept=1 elided=1 unchecked=0' report
grep -q 'aether_slice_view_at_w(aether_slice_sub(xs,' readonly.c
"$ae" run readonly.ae | tr -d '\r' | grep -x readonly
echo '  [PASS] subrange_proofs'
