#!/bin/sh
# A program whose --extra list still names C that an imported module now
# compiles in itself (@source) fails at the link with duplicate symbols.
# The same FILE given twice is merged (merge_source_lists); a different file
# beside the module's source that defines the same symbols cannot be, and
# the linker's wall named neither the --extra list nor the module. After a
# failed link, ae names each --extra file that sits beside a module's
# @source file, and says nothing about one that does not.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
NAME=extra_beside_module_source
[ -x "$AE" ] || { echo "  [SKIP] $NAME: ae not built"; exit 0; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK" || true' EXIT
export AETHER_HOME="$ROOT"
cp -R "$SCRIPT_DIR/lib" "$SCRIPT_DIR/other" "$SCRIPT_DIR/app.ae" "$WORK/"
cd "$WORK" || exit 1

fail() {
    echo "  [FAIL] $NAME: $1"
    if [ -n "$2" ] && [ -f "$2" ]; then sed 's/^/    /' "$2" | head -30; fi
    exit 1
}

# The module's own source named again: merged, builds, no hint.
"$AE" build --lib lib app.ae -o same --extra lib/m/m.c > same.log 2>&1 \
    || fail "the module's own source given again did not build" same.log
grep -q "hint:" same.log && fail "a hint for a file that was merged" same.log
[ "$(./same)" = "7" ] || fail "the merged build printed $(./same)"

# A file beside the module's source with the same symbol: fails, named.
"$AE" build --lib lib app.ae -o beside --extra lib/m/m_old.c > beside.log 2>&1 \
    && fail "a duplicate definition linked"
grep -q "^hint: --extra names files beside the C an imported module" beside.log \
    || fail "no hint after the duplicate link" beside.log
grep -q -- "--extra lib/m/m_old.c" beside.log || fail "the hint does not name m_old.c" beside.log
grep -q "beside @source .*m\.c" beside.log || fail "the hint does not name the module's m.c" beside.log

# ae run takes the same --extra list and says the same.
"$AE" run --lib lib app.ae --extra lib/m/m_old.c > run.log 2>&1 \
    && fail "ae run linked a duplicate definition"
grep -q -- "--extra lib/m/m_old.c" run.log || fail "ae run gave no hint" run.log

# The same symbol from a file elsewhere: fails, but nothing beside, no hint.
"$AE" build --lib lib app.ae -o elsewhere --extra other/dup.c > elsewhere.log 2>&1 \
    && fail "a duplicate definition from elsewhere linked"
grep -q "hint: --extra" elsewhere.log && fail "a hint for a file not beside any module source" elsewhere.log

echo "  [PASS] $NAME: an --extra file beside a module's @source is named after a failed link"
