#!/bin/sh
# Regression (#4200): a parameter or local named like an extern or an imported
# module's function hid it in the generated C ("called object 'floor' is not a
# function"), and `math.floor` called the program's own `extern floor` when it
# declared one. A module's constant or var read that way gave the parameter's
# value instead (`geo.LIMIT` beside a parameter `geo_LIMIT`).
#
#   1. shadowed.ae runs: each function still reaches the one it names.
#   2. The C of `math.floor` beside an `extern floor` calls std.math's symbol.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
ae="$root/build/ae"
name=extern_name_shadowed
[ -x "$ae" ] || [ -x "$ae.exe" ] || { echo "  [SKIP] $name: ae not built"; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cp -r "$here/lib" "$here/shadowed.ae" "$tmp/"
cd "$tmp"

"$ae" run shadowed.ae > out.log 2>&1 || { tail -10 out.log; echo "  [FAIL] $name: shadowed.ae did not run"; exit 1; }
got=$(tr -d '\r' < out.log)
want="wrap 1.5
symbol 3
module 6
pointer 3
export 10
closure 3
const 40 5 a b 123
enum 7
var 6
own 3
message 7"
[ "$got" = "$want" ] || { echo "  [FAIL] $name: printed:"; echo "$got"; exit 1; }

cat > own.ae <<'AE'
import std.math

extern floor(x: float) -> float

main() { println("${math.floor(2.5)}") }
AE
"$root/build/aetherc" own.ae own.c > own.log 2>&1 || { tail -5 own.log; echo "  [FAIL] $name: own.ae did not compile"; exit 1; }
grep -q 'aether_math_floor_inline(2.5)' own.c || { echo "  [FAIL] $name: math.floor does not call std.math's function"; exit 1; }
echo "  [PASS] $name: a variable named like a C function hides none, and math.floor is std.math's"
