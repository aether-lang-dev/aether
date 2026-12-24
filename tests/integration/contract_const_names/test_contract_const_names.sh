#!/bin/sh
# Names in a contract.
#   #4195: a parameter or local named like a top-level constant is not that
#          constant, and `result` in an `ensures` is the value returned.
#   #4194: a violated contract names its constants as they were written.
#   #4191: a constant `return` that always breaks an `ensures` is W1008.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
ae="$root/build/ae"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export AETHER_CACHE_DIR="$tmp/cache"

fail() { echo "  [FAIL] contract_const_names: $1"; sed 's/^/    /' "$2" | head -12; exit 1; }
# $1 = program, $2 = text its panic must hold
panics() {
    if "$ae" run "$1.ae" > "$1.log" 2>&1; then fail "$1 did not panic" "$1.log"; fi
    grep -qF "$2" "$1.log" || fail "$1: want '$2'" "$1.log"
}
refused() {
    if "$ae" check "$1.ae" > "$1.log" 2>&1; then fail "$1 was accepted" "$1.log"; fi
    grep -qF "$2" "$1.log" || fail "$1: want '$2'" "$1.log"
}

mkdir -p lib/limits
cat > lib/limits/module.ae <<'AE'
exports (cube, plain)
const TOP = 10
const result = 99
cube(n: int) -> int
ensures result < TOP
{ return n * n * n }
plain() -> int { return result }
AE
cat > module_const.ae <<'AE'
import limits
main() {
    println(limits.plain())
    println(limits.cube(1))
    println(limits.cube(3))
}
AE
panics module_const "postcondition_violation: result < TOP in limits.cube"
grep -q '^99' module_const.log || fail "the module's own result" module_const.log

cat > entry_const.ae <<'AE'
const CAP = 64
below(n: int) -> int
requires n < CAP
{ return n }
twice(n: int) -> int { return n * 2 }
main() { println(below(twice(50))) }
AE
panics entry_const "precondition_violation: n < CAP in below"

cat > result_const.ae <<'AE'
const result = 5
same(n: int) -> int
ensures result > 0
{ return n }
twice(n: int) -> int { return n * 2 }
main() { println(same(twice(-3))) }
AE
panics result_const "postcondition_violation: result > 0 in same"

# A parameter named like a constant: correct calls compile and run, and the
# check is still there at run time and at a constant call.
cat > param.ae <<'AE'
const W = 64
over(W: int) -> int
requires W > 100
{ return W }
main() { println(over(200)) }
AE
"$ae" run param.ae > param.log 2>&1 || fail "a correct call was refused" param.log
grep -q '^200' param.log || fail "param" param.log
cat > param_low.ae <<'AE'
const W = 640
over(W: int) -> int
requires W > 100
{ return W }
twice(n: int) -> int { return n * 2 }
main() { println(over(twice(3))) }
AE
panics param_low "precondition_violation: W > 100 in over"
cat > param_call.ae <<'AE'
const W = 640
over(W: int) -> int
requires W > 100
{ return W }
main() { println(over(6)) }
AE
refused param_call "precondition violation at compile time: W > 100 in over"

# The caller's own name is not the constant either.
cat > caller.ae <<'AE'
const W = 6
over(n: int) -> int
requires n > 100
{ return n }
pass(W: int) -> int { return over(W) }
main() { println(pass(200)) }
AE
"$ae" run caller.ae > caller.log 2>&1 || fail "a caller's parameter was read as the constant" caller.log

# The missing return check decides conditions with the same evaluator.
cat > missing.ae <<'AE'
const OK = true
pick(OK: bool) -> int {
    if OK { return 7 }
}
main() { println(pick(false)) }
AE
refused missing "missing return"
sed 's/pick(OK: bool)/pick(b: bool)/' missing.ae > decided.ae
"$ae" run decided.ae > decided.log 2>&1 || fail "a real constant no longer decides" decided.log
grep -q '^7' decided.log || fail "decided" decided.log

# W1008, only where a call can break the clause for certain.
cat > returns.ae <<'AE'
const LOW = 2
neg(n: int) -> int
ensures result >= 0
{
    if n > 3 { return n }
    return -1
}
half() -> float
ensures result > 1.5
{ return 1.0 }
never() -> bool
ensures result
{ return false }
by_const() -> int
ensures result > LOW
{ return LOW }
depends(LOW: int) -> int
ensures result > LOW
{ return 1 }
fine() -> int
ensures result > LOW
{ return 3 }
closure_return() -> int
ensures result > 0
{
    f = || { return -1 }
    return 2 + f()
}
main() { println(depends(0) + fine() + closure_return()) }
AE

"$ae" check returns.ae > returns.log 2>&1 || fail "returns must check" returns.log
test "$(grep -c 'W1008' returns.log)" = 4 || fail "want four W1008" returns.log
for f in neg half never by_const; do
    grep -q "W1008.*of '$f'" returns.log || fail "no W1008 for $f" returns.log
done
echo "  [PASS] contract_const_names"
