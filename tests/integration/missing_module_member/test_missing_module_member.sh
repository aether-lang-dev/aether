#!/bin/sh
# `mod.name` that the module does not have at all is said to be missing, and
# one it keeps to itself not to be exported; an aliased module is named as
# the source wrote it too. Both were "'nope' is not exported from module
# 'string'", with "add 'export' to the declaration" for no declaration.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ]; then
    echo "  [SKIP] missing_module_member: ae not built"
    exit 0
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/lib/util" "$TMP/lib/open"
cat > "$TMP/lib/util/module.ae" <<'AE'
exports (pub)
import std.string as inner
pub(x: int) -> int { return hidden(x) }
hidden(x: int) -> int { return x + 1 }
AE
echo 'one() -> int { return 1 }' > "$TMP/lib/open/module.ae"
cd "$TMP" || exit 1
fail=0

# says <import> <statement> <first error>
says() {
    printf '%s\nmain() {\n    %s\n}\n' "$1" "$2" > t.ae
    first="$("$AE" check t.ae 2>&1 | grep -m1 '^error')"
    if [ "$first" != "$3" ]; then
        echo "  [FAIL] $1 / $2"
        echo "        want $3"
        echo "        got  $first"
        fail=1
    fi
}

says 'import std.string as s' 's.nope()' \
    "error[E0301]: module 'string' (imported as 's') has no function 'nope'"
says 'import std.string' 'string.nope()' "error[E0301]: module 'string' has no function 'nope'"
says 'import util as u' 'u.nope(1)' \
    "error[E0301]: module 'util' (imported as 'u') has no function 'nope'"
says 'import open' 'open.nope(1)' "error[E0301]: module 'open' has no function 'nope'"
says 'import std.string as s' 'x = s.NOPE' \
    "error[E0300]: module 'string' (imported as 's') has no 'NOPE'"
says 'import std.string (nope)' 'println("a")' \
    "error[E0303]: module 'std.string' has no 'nope' to export"
# There, and private.
says 'import util' 'util.hidden(1)' "error[E0303]: 'hidden' is not exported from module 'util'"
says 'import util as u' 'u.hidden(1)' \
    "error[E0303]: 'hidden' is not exported from module 'util' (imported as 'u')"
says 'import util (hidden)' 'println("a")' \
    "error[E0303]: 'hidden' is not exported from module 'util'"

[ $fail -eq 0 ] && echo "  [PASS] missing_module_member: missing, private and aliased"
exit $fail
