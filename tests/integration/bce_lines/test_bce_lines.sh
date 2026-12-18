#!/bin/sh
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
ae="$root/build/ae"
compiler="$root/build/aetherc"
. "$root/tests/lib/same_bytes.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"
cat > kernel.ae <<'AE'
probe(a: int[4], s: int[], i: int, p: ptr, t: string) -> int {
    a[i]++
    s[i] += a[i]
    v = s[0..i]
    x = (p as int[])[i]
    for item in v { x = x + item }
    return a[1] + s[i] + t[i] + x
}
main() {
    int[4] a = [1, 2, 3, 4]
    println(probe(a, a, 1, a, "x"))
}
AE

# Both copies of probe have an array increment. Count it once. The
# compound assignment computes two slice addresses, a read and a write.
"$ae" check --bce-lines kernel.ae > check.out 2> check.err
test ! -s check.out
test ! -e kernel.c
grep -F 'kernel.ae:2  kept=1 elided=0 unchecked=0' check.err
grep -F 'col 6  array write' check.err
grep -F 'kernel.ae:3  kept=3 elided=0 unchecked=0' check.err
grep -F 'slice write  general body keeps a check' check.err
grep -F 'slice range  range not proven' check.err
grep -F 'slice read  unbounded view, sentinel test emitted' check.err
grep -F 'kernel.ae:6  kept=1 elided=0 unchecked=0' check.err
grep -F 'kernel.ae:7  kept=2 elided=1 unchecked=0' check.err
grep -F 'string read' check.err
grep -F 'bce: kept=8 elided=1 unchecked=1' check.err

"$compiler" kernel.ae plain.c
"$compiler" --bce-lines kernel.ae reported.c 2> report.err
same_bytes plain.c reported.c
same_bytes check.err report.err
# Warm the binary cache before requesting the report.
"$ae" build kernel.ae -o kernel
"$ae" build --bce-lines kernel.ae -o kernel 2> build.err
grep -F 'bce: kept=8 elided=1 unchecked=1' build.err
test "$(./kernel)" = 14

mkdir -p lib/access
cat > lib/access/module.ae <<'AE'
exports(read_at)
read_at(s: int[], i: int) -> int { return s[i] }
AE
cat > imported.ae <<'AE'
import access
main() { println(access.read_at([7], 0)) }
AE
"$ae" check --bce-lines imported.ae 2> imported.err
grep -E 'access[/\\]module.ae:2  kept=1' imported.err
echo 'main() {}' > empty.ae
"$ae" check --bce-lines empty.ae 2> empty.err
grep -F 'bce: kept=0 elided=0 unchecked=0' empty.err
echo 'main() { println(unknown_name) }' > bad.ae
if "$ae" check --bce-lines bad.ae 2> bad.err; then exit 1; fi
if grep -q '^bce:' bad.err; then exit 1; fi
# Compare the decisions with the actual helpers, including a surviving
# read-only guard on a bounds-proven store.
cat > ranges.ae <<'AE'
import std.string
sum(xs: int[]) -> int {
    total = 0
    for i in 0..xs.len { total = total + xs[i] }
    return total
}
schedule(a: int[4]) -> int {
    t = 0
    j = 1
    while j < 4 {
        t = t + a[j - 1] + a[j] + a[j + 1]
        j = j + 1
    }
    return t
}
early(xs: int[], i: int) -> int {
    if i < 0 || i >= xs.len { return 0 }
    return xs[i]
}
guarded(xs: int[], i: int) -> int {
    if i >= 0 && i < xs.len { return xs[i] }
    return 0
}
contracted(xs: int[], i: int) -> int requires i >= 0 && i < xs.len {
    return xs[i]
}
write_all(xs: byte[]) {
    for i in 0..xs.len { xs[i] = 65 }
}
other(xs: int[], ys: int[]) -> int {
    for i in 0..xs.len { return xs[i] + ys[i] }
    return 0
}
rebound(xs: int[]) -> int {
    for i in 0..xs.len {
        xs = []
        return xs[i]
    }
    return 0
}
mutate(xs: int[]) -> int {
    for i in 0..xs.len {
        i = i + 1
        return xs[i]
    }
    return 0
}
off_by_one(xs: int[]) -> int {
    for i in 0..xs.len { return xs[i + 1] }
    return 0
}
changed(xs: int[]) -> int {
    for i in 0..xs.len {
        i++
        return xs[i]
    }
    return 0
}
saved(xs: int[]) -> int {
    n = xs.len
    for i in 0..n { return xs[i] }
    return 0
}
stale(xs: int[]) -> int {
    n = xs.len
    xs = []
    for i in 0..n { return xs[i] }
    return 0
}
expanded(xs: int[]) -> int {
    n = xs.len
    for i in 0..n {
        n = n + 1
        return xs[i]
    }
    return 0
}
escaped(xs: int[]) -> int {
    i = 0
    alias = &i
    if i >= 0 && i < xs.len {
        (alias as int[])[0] = 999
        return xs[i]
    }
    return 0
}
wide(a: int[4]) -> int {
    for i in 0..4 { return a[i + 2147483647] }
    return 0
}
main() {
    int[4] a = [1, 2, 3, 4]
    println(sum(a))
    println(sum([]))
    println(guarded(a, 2) + early(a, -1) + contracted(a, 1))
    try { println(schedule(a)) } catch e { println("offset") }
    try { println(other(a, [])) } catch e { println("second") }
    try { println(rebound(a)) } catch e { println("rebind") }
    try { println(mutate([1])) } catch e { println("mutation") }
    try { println(off_by_one([1])) } catch e { println("past") }
    try { write_all(string.bytes("hello")) } catch e { println("readonly") }
    try { println(stale(a)) } catch e { println("stale") }
    try { println(escaped(a)) } catch e { println("alias") }
    println(saved([7]))
}
AE
"$compiler" --bce-lines ranges.ae ranges.c 2> ranges.err
for line in 4 18 21 25 28 61; do
    grep -F "ranges.ae:$line  kept=0 elided=1" ranges.err
done
grep -F 'ranges.ae:11  kept=1 elided=2' ranges.err
grep -F 'ranges.ae:31  kept=1 elided=1' ranges.err
for line in 37 44 49 55 67 74 83 88; do
    grep -F "ranges.ae:$line  kept=1 elided=0" ranges.err
done
grep -q 'aether_slice_view_at_w(xs,' ranges.c
grep -q 'aether_slice_at(ys,' ranges.c
if grep -q 'aether_slice_at(xs, .*"ranges.ae", 4)' ranges.c; then exit 1; fi
"$compiler" --no-contracts --bce-lines ranges.ae disabled.c 2> disabled.err
grep -F 'ranges.ae:25  kept=1 elided=0' disabled.err
grep -q 'aether_slice_at(xs, .*"ranges.ae", 25)' disabled.c
"$ae" run ranges.ae > actual
cat > expected <<'OUT'
10
0
5
offset
second
rebind
mutation
past
readonly
stale
alias
7
OUT
tr -d '\r' < actual > normalized
same_bytes expected normalized
echo '  [PASS] bce_lines'
