#!/bin/sh
# #3892: a package library's C defines only the module constants it names.
#
# With --lib-package=<pkg> every constant of a package module is the
# library's, so the sweep that drops the imported constants nothing names
# (imported_const_unused) kept all of them, and each one no function body
# named was a file-scope static nothing referenced: the library's catalog
# records a constant's value as text, never the static. The stdlib built as
# one package library had 112 of them, -Wunused-const-variable (and
# -Wunused-variable for a string) under -Wall, so it could not be built with
# -Wall -Werror. Now such a constant stays in the program for the catalog
# and gets no static. A constant is named by its merged name or the name its
# module declared it by, not by any `_` tail of it, and not by a string
# literal's text: those kept 12 of the 112.
#
# The package kit has two modules: kit.core names SCALE in a function and
# leaves an int, a string and an array constant unnamed; kit.text names
# GREETING, and DERIVED, which the entry names, over BASE, and leaves
# EVENT_END, whose tail `END` a parameter spells and whose name a string
# holds: neither is a use. Pinned:
#   1. the C compiles with -Wall -Werror on each of gcc and clang that is
#      installed;
#   2. it defines a static for SCALE, GREETING and kit.text's DERIVED,
#      which functions name, and the entry's own BASE and T2, and for no
#      other constant: not kit.core's or kit.text's BASE, which a spelling
#      of the entry's BASE kept when a module's constant was matched by the
#      bare name its module wrote, nor kit.text's BASE and kit.core's A1,
#      which only DERIVED's and T2's initializers name (through an alias for
#      A1): the C writes them there as their values, so a static of either
#      was one nothing referenced (#3892's own example);
#   3. the catalog still records every constant the package exports.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
NAME=lib_package_unused_const

if [ ! -x "$AETHERC" ] || [ ! -x "$AE" ]; then
    echo "  [SKIP] $NAME: compiler not built"
    exit 0
fi

CCS=""
for cc in gcc clang; do
    command -v "$cc" >/dev/null 2>&1 && CCS="$CCS $cc"
done
if [ -z "$CCS" ]; then
    echo "  [SKIP] $NAME: neither gcc nor clang is installed"
    exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fail=0

if ! (cd "$SCRIPT_DIR" && "$AETHERC" --emit=csrc --lib-package=kit entry.ae "$TMP/kit.c") \
        >"$TMP/aetherc.log" 2>&1; then
    echo "  [FAIL] $NAME: aetherc refused the package library"
    head -20 "$TMP/aetherc.log" | sed 's/^/          /'
    exit 1
fi

for cc in $CCS; do
    # Asked of this compiler: GCC takes flags Clang refuses.
    cflags=$(AETHER_HOME="$ROOT" "$AE" cflags --cflags --cc "$cc")
    # shellcheck disable=SC2086
    if ! "$cc" -c -Wall -Werror $cflags "$TMP/kit.c" -o "$TMP/kit.$cc.o" >"$TMP/$cc.log" 2>&1; then
        echo "  [FAIL] $NAME: the package library's C does not compile with $cc -Wall -Werror"
        grep -E 'error' "$TMP/$cc.log" | head -10 | sed 's/^/          /'
        fail=1
    fi
done

got=$(grep -oE '^static const [^=]* ae_const_[A-Za-z0-9_]+' "$TMP/kit.c" | sed 's/.* //; s/\[\]$//' |
      LC_ALL=C sort | tr '\n' ' ' | sed 's/ $//')
want="ae_const_BASE ae_const_T2 ae_const_core_SCALE ae_const_text_DERIVED ae_const_text_GREETING"
if [ "$got" != "$want" ]; then
    echo "  [FAIL] $NAME: the C defines '$got', expected only '$want'"
    fail=1
fi

catalog=$(sed -n '/_aether_lib_consts\[\] = {/,/^};/p' "$TMP/kit.c")
for c in SCALE UNUSED_LIMIT UNUSED_NAME BASE A1 DERIVED GREETING EVENT_END; do
    printf '%s\n' "$catalog" | grep -q "{ \"$c\"," || {
        echo "  [FAIL] $NAME: the catalog does not record $c"
        fail=1
    }
done

[ "$fail" = 0 ] || exit 1
echo "  [PASS] $NAME: only the constants the C names get a static; the catalog keeps all; -Wall -Werror on$CCS"
exit 0
