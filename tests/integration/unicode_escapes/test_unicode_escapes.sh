#!/bin/sh
# A malformed `\u` escape in a string literal is one compile error, at the
# escape's backslash, naming it.
#
# `\uXXXX` takes exactly four hex digits and `\u{...}` one to six. A wrong
# shape, a surrogate (U+D800 to U+DFFF, which has no UTF-8 form of its own)
# and a value past U+10FFFF are each refused, in a plain literal and in the
# text of an interpolated one. Before `\u` existed every one of these
# compiled, as the letter `u` and the text after it.
# tests/syntax/test_escape_unicode.ae runs the forms that are right.
#
# The backslash is written as $B: a shell's printf or echo may expand `\u`
# itself and hide what is being tested.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] unicode_escapes: aetherc not built"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

B="$(printf '\134')"
fail=0

# refuse NAME TEXT MESSAGE COLUMN: `x = "TEXT"` on line 2 is refused with
# one error, E0100 MESSAGE, at 2:COLUMN.
refuse() {
    name="$1"; text="$2"; message="$3"; column="$4"
    {
        printf 'main() {\n'
        printf '    x = "%s"\n' "$text"
        printf '    println(x)\n}\n'
    } > "$TMP/$name.ae"
    out="$("$AETHERC" --check "$TMP/$name.ae" 2>&1)"
    rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "  [FAIL] $name: compiled"
        fail=1
        return
    fi
    errors=$(printf '%s\n' "$out" | grep -c '^error')
    first=$(printf '%s\n' "$out" | grep -m1 '^error')
    at=$(printf '%s\n' "$out" | grep -m1 -- '-->' | sed 's/.*\.ae://')
    if [ "$first" != "error[E0100]: $message" ]; then
        echo "  [FAIL] $name: expected \"$message\", got: $first"
        fail=1
        return
    fi
    if [ "$at" != "2:$column" ]; then
        echo "  [FAIL] $name: reported at $at, expected 2:$column"
        fail=1
        return
    fi
    if [ "$errors" -ne 1 ]; then
        echo "  [FAIL] $name: expected 1 error, got $errors"
        fail=1
        return
    fi
    echo "  [PASS] $name"
}

SHAPE="malformed \`${B}u\` escape"
RANGE="\`${B}u\` escape out of range: the largest code point is U+10FFFF"
SURROGATE="\`${B}u\` escape names a surrogate (U+D800 to U+DFFF), which is not a character"

# The backslash is column 12, after `    x = "ab`.
refuse three_digits      "ab${B}u12g"          "$SHAPE"     12
refuse no_digits         "ab${B}u"             "$SHAPE"     12
refuse not_hex           "ab${B}uZZZZ"         "$SHAPE"     12
refuse empty_braces      "ab${B}u{}"           "$SHAPE"     12
refuse seven_digits      "ab${B}u{1234567}"    "$SHAPE"     12
refuse unclosed_brace    "ab${B}u{41 cd"       "$SHAPE"     12
refuse not_hex_braced    "ab${B}u{4G}"         "$SHAPE"     12
refuse surrogate_low     "ab${B}uD800"         "$SURROGATE" 12
refuse surrogate_high    "ab${B}u{DFFF}"       "$SURROGATE" 12
refuse past_max          "ab${B}u{110000}"     "$RANGE"     12
refuse past_max_six      "ab${B}u{FFFFFF}"     "$RANGE"     12
# In the text of an interpolated string, before and after the `${}`.
refuse interp_before     "ab${B}uD800 \${n}"   "$SURROGATE" 12
refuse interp_after      "\${n} ${B}u{110000}" "$RANGE"     15
# In a string literal nested in a `${}`, which the interpolation re-lexes:
# its error is reported as itself, not as a stray token in the expression.
refuse interp_nested     "\${\"${B}uD800\"}"   "$SURROGATE" 13

# The help line says how a `\u` is written.
printf 'main() {\n    x = "%su12"\n}\n' "$B" > "$TMP/help.ae"
if "$AETHERC" --check "$TMP/help.ae" 2>&1 | grep -qF "help: write ${B}uXXXX with exactly four hex digits"; then
    echo "  [PASS] help"
else
    echo "  [FAIL] help: no help line saying how a ${B}u escape is written"
    fail=1
fi

exit $fail
