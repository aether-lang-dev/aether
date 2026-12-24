#!/bin/sh
# #4190: the lower and the upper side of an index may come from two tests: two
# `requires` clauses, two rejecting guards in a row (either order), an `if`
# inside an `if`, or a clause and a guard. And a loop over a slice has no check
# (#4186). What changes the index between the tests keeps the check, and the
# program still panics on a bad index.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

cat > proven.ae <<'AE'
clauses(xs: int[], i: int) -> int
requires i >= 0
requires i < xs.len
{ return xs[i] }

low_first(xs: int[], i: int) -> int {
    if i < 0 { return -1 }
    if i >= xs.len { return -2 }
    v = xs[i]
    return v
}

high_first(xs: int[], i: int) -> int {
    if i >= xs.len { return -2 }
    if i < 0 { return -1 }
    v = xs[i]
    return v
}

nested(xs: int[], i: int) -> int {
    if i >= 0 {
        if i < xs.len { return xs[i] }
    }
    return -3
}

clause_and_guard(xs: int[], i: int) -> int
requires i >= 0
{
    if i >= xs.len { return -2 }
    v = xs[i]
    return v
}

walk(xs: int[]) -> int {
    t = 0
    for x in xs { t = t + x }
    return t
}

main() {
    let xs: int[] = [10, 20, 30]
    println("${clauses(xs, 2)} ${low_first(xs, -1)} ${low_first(xs, 3)} ${low_first(xs, 0)}")
    println("${high_first(xs, -1)} ${high_first(xs, 3)} ${high_first(xs, 1)}")
    println("${nested(xs, -1)} ${nested(xs, 3)} ${nested(xs, 2)}")
    println("${clause_and_guard(xs, 3)} ${clause_and_guard(xs, 1)} ${walk(xs)}")
}
AE
"$ae" check --bce-lines proven.ae 2> proven.err
grep -F 'bce: kept=0 elided=6 unchecked=0' proven.err || { cat proven.err; exit 1; }
"$ae" run proven.ae | tr -d '\r' > proven.out
printf '30 -1 -2 10\n-1 -2 20\n-3 -3 30\n-2 20 60\n' > want.out
. "$root/tests/lib/same_bytes.sh"
same_bytes want.out proven.out || { cat proven.out; exit 1; }

# Nothing here is proven: the index moves between the two tests, or after
# them, or the two tests are of different indices.
cat > kept.ae <<'AE'
moved_between(xs: int[], n: int) -> int {
    i = n
    if i < 0 { return -1 }
    i = i - 5
    if i >= xs.len { return -2 }
    v = xs[i]
    return v
}

moved_after(xs: int[], n: int) -> int {
    i = n
    if i < 0 { return -1 }
    if i >= xs.len { return -2 }
    i = i + 5
    v = xs[i]
    return v
}

two_names(xs: int[], i: int, j: int) -> int
requires i >= 0
requires j < xs.len
{ return xs[j] }

statement_between(xs: int[], n: int) -> int {
    i = n
    if i >= 0 {
        i = i - 9
        if i < xs.len { return xs[i] }
    }
    return -3
}

main() {
    let xs: int[] = [10, 20, 30]
    try { println(moved_between(xs, 1)) } catch e { println("panic") }
    try { println(moved_after(xs, 1)) } catch e { println("panic") }
    try { println(two_names(xs, 0, -1)) } catch e { println("panic") }
    try { println(statement_between(xs, 1)) } catch e { println("panic") }
}
AE
"$ae" check --bce-lines kept.ae 2> kept.err
grep -F 'bce: kept=4 elided=0 unchecked=0' kept.err || { cat kept.err; exit 1; }
"$ae" run kept.ae | tr -d '\r' > kept.out
printf 'panic\npanic\npanic\npanic\n' > want.out
same_bytes want.out kept.out || { cat kept.out; exit 1; }

# With the clauses dropped, nothing proves the index.
"$root/build/aetherc" --no-contracts --bce-lines proven.ae loose.c 2> loose.err || { cat loose.err; exit 1; }
grep -F 'proven.ae:4  kept=1 elided=0' loose.err || { cat loose.err; exit 1; }
echo "  [PASS] bce_split_guards"
