#!/bin/sh
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
ae="$root/build/ae"
compiler="$root/build/aetherc"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

reject() {
    expected=$1
    shift
    if "$@" >out 2>err; then
        echo "Unexpected success: $*" >&2
        exit 1
    fi
    grep -F '@checkfree:' err >/dev/null && grep -F "$expected" err >/dev/null || {
        cat err >&2
        exit 1
    }
}

cat > sum.ae <<'AE'
@pure @checkfree
sum(xs: int[]) -> long {
    long total = 0
    for i in 0..xs.len {
        total = total + xs[i]
    }
    return total
}
main() { println(sum([1, 2, 3])) }
AE
"$ae" check sum.ae
"$ae" build sum.ae -o sum
test "$(./sum)" = 6
sed 's/xs\[i\]/xs[i + 1]/' sum.ae > broken.ae
reject 'slice read' "$ae" check broken.ae
grep -F '@checkfree on broken.ae:1' err
test "$(grep -c '@checkfree: slice read' err)" = 1
reject 'slice read' "$ae" build broken.ae -o broken
test ! -e broken
reject 'slice read' "$ae" check --bce-lines broken.ae
grep -F 'bce: kept=1' err
reject 'slice read' "$ae" build --bce-lines broken.ae -o broken

# The back edge terminates. A diamond reaches one site per root.
cat > recursive.ae <<'AE'
leaf(xs: int[], n: int) -> int {
    if n > 1 { return helper(xs, n - 1) }
    return xs[n]
}
helper(xs: int[], n: int) -> int { return leaf(xs, n) }
@checkfree
first(xs: int[], n: int) -> int { return helper(xs, n) + helper(xs, n) }
@checkfree
second(xs: int[], n: int) -> int { return leaf(xs, n) }
main() {}
AE
reject 'first -> helper -> leaf' "$ae" check recursive.ae
grep -F 'second -> leaf' err
test "$(grep -c '@checkfree: slice read' err)" = 2
sed 's/return xs\[n\]/return n/' recursive.ae > clean.ae
"$ae" check clean.ae

cat > other.ae <<'AE'
write_at(a: int[], i: int) { a[i] = 7 }
@checkfree
later(a: int[], i: int) { defer write_at(a, i) }
@checkfree
cut(a: int[], i: int) -> int { v = a[0..i]; return v.len }
@checkfree
raw(p: ptr, i: int) -> int { return (p as int[])[i] }
@checkfree
choose(0) -> 1
choose(n: int) -> n + "xx"[n]
extern abs(n: int) -> int
@checkfree
opaque(n: int) -> int { return abs(n) }
@checkfree
invoke(fp: fn(int) -> int, n: int) -> int { return fp(n) }
main() {}
AE
reject 'later -> write_at' "$ae" check other.ae
grep -F 'slice write' err
grep -F 'slice range' err
grep -F 'unbounded view, sentinel' err
grep -F 'string read' err
grep -F "cannot verify call to 'abs'" err
grep -F "cannot verify call to 'fp'" err

mkdir -p lib/access
cat > lib/access/module.ae <<'AE'
exports(read_at)
read_at(xs: int[], i: int) -> int { return xs[i] }
AE
cat > imported.ae <<'AE'
import access
@checkfree
kernel(a: int[], i: int) -> int { return access.read_at(a, i) }
main() {}
AE
reject 'kernel -> access_read_at' "$ae" check imported.ae
grep -E 'access[/\\]module.ae:2:' err

cat > closure.ae <<'AE'
@checkfree
kernel(a: int[], i: int) -> int {
    f = |x: int| -> a[x]
    return call(f, i)
}
main() {}
AE
reject 'kernel -> closure' "$ae" check closure.ae
sed 's/return call(f, i)/return i/' closure.ae > unused.ae
"$ae" check unused.ae
sed 's/a\[x\]/x + 1/' closure.ae > safe.ae
"$ae" check safe.ae

cat > selected.ae <<'AE'
@checkfree
selected(a: int[], i: int) -> int {
    when target.os == "imaginary" { return a[i] } else { return i }
}
@checkfree
contracted(xs: int[], i: int) -> int requires i >= 0 && i < xs.len {
    return xs[i]
}
main() {}
AE
"$ae" check selected.ae
reject 'contracted' "$compiler" --check --no-contracts selected.ae
echo 'checkfree passed'
