#!/bin/sh
# #4192: `--contract-lines` lists every `requires` and `ensures` in the
# generated C, proven or checked at run time, and why. It changes no C.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
name=contract_lines
[ -x "$root/build/ae" ] || [ -x "$root/build/ae.exe" ] || { echo "  [SKIP] $name: not built"; exit 0; }
. "$root/tests/lib/same_bytes.sh"
export AETHER_HOME="$root"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export AETHER_CACHE_DIR="$tmp/cache"
cd "$tmp"
fail() { echo "  [FAIL] $name: $1"; [ -z "${2:-}" ] || cat "$2"; exit 1; }

cat > k.ae <<'AE'
const MAX = 16
const MIN = 4
var limit = 10

valid(n: int) -> bool { return n > 0 }

at(xs: int[], i: int) -> int requires i >= 0 && i < xs.len { return xs[i] }

grow(n: int) -> int
    requires MAX > MIN
    requires valid(n)
    ensures result >= n
{
    if n > 8 { return n + 1 }
    return n * 2
}

half(n: int where n % 2 == 0) -> int { return n / 2 }

capped(n: int) -> int requires limit > 0 ensures MAX == 16 { return n }

main() {
    xs = [1, 2, 3]
    println("${at(xs, 1)} ${grow(3)} ${half(4)} ${capped(2)}")
}
AE
cat > want <<'EOF'
k.ae:7  checked  requires i >= 0 && i < xs.len in at  (depends on the parameter i)
k.ae:10  proven   requires MAX > MIN in grow
k.ae:11  checked  requires valid(n) in grow  (calls valid)
k.ae:12  checked  ensures result >= n in grow  (depends on the result)
k.ae:18  checked  requires n % 2 == 0 in half  (depends on the parameter n)
k.ae:20  checked  requires limit > 0 in capped  (depends on limit)
k.ae:20  proven   ensures MAX == 16 in capped
contracts: checked=5 proven=2
EOF
"$root/build/ae" check --contract-lines k.ae > out 2> got.raw || fail "ae check" got.raw
[ ! -s out ] || fail "the report is on stdout" out
tr -d '\r' < got.raw > got
same_bytes want got || fail "ae check printed" got

# A build prints the same, on a warm cache too.
for i in 1 2; do
    "$root/build/ae" build --contract-lines -o k k.ae > build.log 2>&1 || fail "ae build" build.log
    grep -q "^contracts: checked=5 proven=2" build.log || fail "build $i has no report" build.log
done

"$root/build/aetherc" k.ae plain.c > /dev/null 2>&1 || fail "aetherc"
"$root/build/aetherc" --contract-lines k.ae report.c > /dev/null 2>&1 || fail "aetherc --contract-lines"
same_bytes plain.c report.c || fail "the report changes the C"

"$root/build/aetherc" --no-contracts --check --contract-lines k.ae > off 2>&1 || fail "--no-contracts" off
grep -q "^contracts: none checked (--no-contracts)" off || fail "--no-contracts printed" off
echo "  [PASS] $name: each clause is reported as proven or checked, and the C is the same"
