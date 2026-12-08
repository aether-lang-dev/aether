#!/bin/sh
# `ae init <name>` writes the name into aether.toml's strings and into the
# string src/main.ae prints. A name holding `"` broke both files, and one
# holding `${...}` put an interpolation, code that runs, into the starter
# program. A name is now letters, digits, `-` and `_`, starting with a
# letter, and not a name Windows reserves for a device; anything else is
# refused before a file is made.
#
# The project it makes claims no license the user did not choose (the
# `license` line is a comment to fill in), its .gitignore lists only what
# a build writes, and `ae test` in it, with no tests yet, says what a test
# file is called.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=ae_init_names
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] $NAME: $AE not built"; exit 0; fi
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
cd "$TMP" || exit 1

fails=0
fail() { echo "  [FAIL] $NAME: $1"; fails=$((fails + 1)); }

# Refused, and nothing created.
for bad in 'quo"te' 'in${1}' 'a/b' '9lives' '_x' 'has space' 'con' 'LPT1' ''; do
    if "$AE" init "$bad" >"$TMP/bad.log" 2>&1; then
        fail "ae init '$bad' succeeded"
    elif ! grep -q "letters, digits" "$TMP/bad.log"; then
        fail "ae init '$bad' failed without saying what a name may be:"
        sed 's/^/        /' "$TMP/bad.log" | head -4
    fi
done
left="$(ls -A "$TMP" | grep -v '^bad.log$')"
[ -z "$left" ] || fail "a refused name left files behind: $left"

# Accepted.
for good in my-app my_app2 App; do
    "$AE" init "$good" >"$TMP/good.log" 2>&1 || {
        fail "ae init '$good' failed"; sed 's/^/        /' "$TMP/good.log" | head -4; }
done

TOML="$TMP/my-app/aether.toml"
if [ -f "$TOML" ]; then
    grep -q '^license' "$TOML" && fail "aether.toml claims a license: $(grep '^license' "$TOML")"
    grep -q '^# license' "$TOML" || fail "aether.toml has no commented license line to fill in"
    grep -q 'aether.lock' "$TMP/my-app/.gitignore" && fail ".gitignore lists aether.lock, which nothing writes"
fi

if [ -d "$TMP/my-app" ]; then
    (cd "$TMP/my-app" && "$AE" test >"$TMP/test.log" 2>&1)
    grep -q '_test.ae' "$TMP/test.log" || {
        fail "ae test with no tests does not say what a test file is called:"
        sed 's/^/        /' "$TMP/test.log" | head -4; }
fi

[ "$fails" -eq 0 ] || exit 1
echo "  [PASS] $NAME"
