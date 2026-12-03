#!/bin/sh
# The purity and effect walks count a call that reaches a std capability
# module's extern however it is spelled once checked. The checker rewrites
# `fs.file_exists(p)` to its C name, `file_exists`, and since the walks run
# after checking (#3900) that call had no namespace left to read: `__pure`
# said a function reading the filesystem was pure (0.959.0 said not), and
# so did a caller and a module function doing the same. Each walk now reads
# the module the callee was declared in: `__pure`, the effect tags (`@no_fs`)
# and `--emit=effects`. A call through a value stays #3900's: no call of the
# function of its name (tests/regression/test_pure_call_through_value.ae).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
fail=0

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] pure_std_extern: ae not built"
    exit 0
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

out=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" run main.ae 2>&1 | tr -d '\r' | tail -n 1 )
want="direct false wrapper false module false caller false pure true"
if [ "$out" != "$want" ]; then
    echo "  [FAIL] pure_std_extern: __pure printed '$out', want '$want'"
    fail=1
fi

# expect_error FILE MESSAGE: the build of FILE fails with MESSAGE
expect_error() {
    msg=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" build "$1" -o "$TMP/t" 2>&1 )
    rc=$?
    if [ "$rc" -eq 0 ] || ! printf '%s\n' "$msg" | grep -qF -- "$2"; then
        echo "  [FAIL] pure_std_extern: $1 should be refused with: $2"
        printf '%s\n' "$msg" | head -8 | sed 's/^/        /'
        fail=1
    fi
}
expect_error tag_direct.ae "function 'direct' is declared \`@no_fs\` (or \`@pure\`) but reaches a \`fs\` operation through \`fs.file_exists\`"
expect_error tag_module.ae "function 'via_module' is declared \`@no_fs\` (or \`@pure\`) but reaches a \`fs\` operation through \`fs.file_exists\`"

effects=$( cd "$SCRIPT_DIR" && AETHER_HOME="$ROOT" "$AETHERC" --emit=effects main.ae "$TMP/e.c" 2>&1 )
for fn in direct wrapper via_module calls_direct; do
    if ! printf '%s\n' "$effects" | grep -q "\"$fn\": { \"pure\": false, \"extern\": false, \"reaches\": \[\"fs\"\] }"; then
        echo "  [FAIL] pure_std_extern: --emit=effects does not say $fn reaches fs"
        printf '%s\n' "$effects" | grep "\"$fn\"" | sed 's/^/        /'
        fail=1
    fi
done

[ "$fail" -eq 0 ] || exit 1
echo "  [PASS] pure_std_extern: a call reaching a std capability extern counts in __pure, effect tags and --emit=effects"
exit 0
