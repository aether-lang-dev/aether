#!/bin/sh
# #4275: a module file run or checked as the entry file (with an exports(...)
# list) that imports another module sharing its last name must call its own
# definitions for its own module prefix, matching what happens when it is
# imported. Pre-fix, module_assign_namespaces did not count the entry file's
# namespace so the imported module kept the leaf, and entry_self_reference
# only ran as a fallback after imported lookup. Names the entry does not
# define still fall through to the import (#1780).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
NAME=module_entry_same_leaf

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] $NAME: $AETHERC not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
export AETHER_HOME="$ROOT" AETHER_CACHE_DIR="$tmp/cache"
export AETHER_LIB_DIR="$tmp/lib"
mkdir -p "$tmp/lib/sub/twin" "$tmp/lib/twin" "$tmp/lib/sub/same" "$tmp/lib/same" "$tmp/lib/math"
fail=0

bad() {
    echo "  [FAIL] $NAME: $1"
    printf '%s\n' "$2" | head -8 | sed 's/^/        /'
    fail=1
}

# 1. Aliased import sharing the entry module's leaf (exact #4275 repro + consts).
cat > "$tmp/lib/sub/twin/module.ae" <<'AE'
exports (grow, VAL)

const VAL = 100

grow(n: int) -> int {
    return n * 100
}
AE

cat > "$tmp/lib/twin/module.ae" <<'AE'
import sub.twin as low

exports (grow, go, VAL)

const VAL = 2

grow(n: int) -> int {
    return n + 1
}

go() {
    println("${grow(1)} ${twin.grow(1)} ${low.grow(1)} ${twin.VAL} ${low.VAL}")
}

main() {
    go()
}
AE

cat > "$tmp/use_twin.ae" <<'AE'
import twin

main() {
    twin.go()
}
AE

out="$("$AE" run "$tmp/use_twin.ae" 2>&1 | tr -d '\r')"
[ "$out" = "2 2 100 2 100" ] || bad "imported twin.go() gave wrong output (want '2 2 100 2 100')" "$out"

out="$("$AE" run "$tmp/lib/twin/module.ae" 2>&1 | tr -d '\r')"
[ "$out" = "2 2 100 2 100" ] || bad "entry lib/twin/module.ae called imported grow/VAL (want '2 2 100 2 100')" "$out"

out="$("$AE" check "$tmp/lib/twin/module.ae" 2>&1)" || bad "ae check refused lib/twin/module.ae" "$out"

# 2. Unaliased same-leaf import: own names win, undefined names still reach the import (#1780).
cat > "$tmp/lib/sub/same/module.ae" <<'AE'
exports (grow, only_sub, VAL, SUB_VAL)

const VAL = 100
const SUB_VAL = 99

grow(n: int) -> int {
    return n * 100
}

only_sub(n: int) -> int {
    return n * 10
}
AE

cat > "$tmp/lib/same/module.ae" <<'AE'
import sub.same

exports (grow, go, VAL)

const VAL = 2

grow(n: int) -> int {
    return n + 1
}

go() {
    println("${grow(1)} ${same.grow(1)} ${same.only_sub(3)} ${same.VAL} ${same.SUB_VAL}")
}

main() {
    go()
}
AE

out="$("$AE" run "$tmp/lib/same/module.ae" 2>&1 | tr -d '\r')"
[ "$out" = "2 2 30 2 99" ] || bad "unaliased same-leaf entry did not prefer own names with import fallback (want '2 2 30 2 99')" "$out"

# 3. Pinned-leaf stdlib import (std.math keeps leaf 'math'): own name still wins in entry,
#    while names the entry does not define still reach std.math (#1780).
cat > "$tmp/lib/math/module.ae" <<'AE'
import std.math

exports (abs_int, go)

abs_int(n: int) -> int {
    return n + 42
}

go() {
    println("${abs_int(1)} ${math.abs_int(1)} ${math.min_int(7, 3)}")
}

main() {
    go()
}
AE

out="$("$AE" run "$tmp/lib/math/module.ae" 2>&1 | tr -d '\r' | tail -n 1)"
[ "$out" = "43 43 3" ] || bad "pinned-leaf std.math shadowed entry's own math.abs_int (want '43 43 3')" "$out"

# 4. Plain program (no exports list) named twin.ae still reaches imported sub.twin as twin.
cat > "$tmp/twin.ae" <<'AE'
import sub.twin

grow(n: int) -> int {
    return n + 1
}

main() {
    println("${grow(1)} ${twin.grow(1)}")
}
AE

out="$("$AE" run "$tmp/twin.ae" 2>&1 | tr -d '\r')"
[ "$out" = "2 100" ] || bad "plain program without exports(...) should not claim twin namespace (want '2 100')" "$out"

# 5. Unexported own function in entry module is still refused via twin.hidden().
cat > "$tmp/lib/twin/hidden_check.ae" <<'AE'
import sub.twin as low

exports (go)

hidden(n: int) -> int {
    return n + 5
}

go() {
    println("${hidden_check.hidden(1)} ${low.grow(1)}")
}

main() {
    go()
}
AE

if "$AE" check "$tmp/lib/twin/hidden_check.ae" >/dev/null 2>&1; then
    bad "ae check accepted unexported hidden_check.hidden()" ""
fi

[ "$fail" -eq 0 ] && echo "  [PASS] $NAME: entry module namespace wins over same-leaf imports while preserving fallback"
exit "$fail"
