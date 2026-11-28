#!/bin/sh
# The C aetherc emits follows from the source alone (#3890), so a mirror of a
# release's generated C can be regenerated and compared by anyone:
#
#   1. --file-prefix-map=OLD=NEW: a program compiled by absolute path from
#      another directory, with the stdlib found through AETHER_HOME, gives C
#      byte-identical to the one compiled from the root by relative path.
#      Without the map it differs, which shows the map is what does it.
#   2. String literals are named by their content: adding one renames no
#      other, so every `_ae_slit_` definition of literals_a.ae is in
#      literals_b.ae's C unchanged. Ordinal names (`_ae_slit_<i>`)
#      renumbered all of them after the new one.
#   3. A malformed --file-prefix-map is refused.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AETHERC="$ROOT/build/aetherc"
if [ ! -x "$AETHERC" ]; then echo "  [SKIP] emitted_c_determinism: $AETHERC not built"; exit 0; fi
case "$(uname -s)" in
    # MSYS rewrites the map's path arguments, and the C is target-independent
    # (make check-emitted-c), so the Linux and macOS legs cover it.
    MINGW*|MSYS*|CYGWIN*) echo "  [SKIP] emitted_c_determinism: checked on the Linux and macOS legs"; exit 0 ;;
esac
. "$ROOT/tests/lib/same_bytes.sh"
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT
mkdir "$TMPDIR/elsewhere"
REL="tests/integration/emitted_c_determinism"

# 1. The working directory and the install prefix stay out of the C. The
#    fixture imports std.string so a stdlib module's paths are in it too.
(cd "$ROOT" && "$AETHERC" "$REL/literals_a.ae" "$TMPDIR/ref.c") >"$TMPDIR/log" 2>&1 ||
    { echo "  [FAIL] emitted_c_determinism: literals_a.ae does not compile"; sed 's/^/    /' "$TMPDIR/log" | head -6; exit 1; }
(cd "$TMPDIR/elsewhere" && AETHER_HOME="$ROOT" "$AETHERC" "--file-prefix-map=$ROOT/=" \
    "$ROOT/$REL/literals_a.ae" "$TMPDIR/mapped.c") >"$TMPDIR/log" 2>&1 ||
    { echo "  [FAIL] emitted_c_determinism: the mapped compile failed"; sed 's/^/    /' "$TMPDIR/log" | head -6; exit 1; }
if ! same_bytes "$TMPDIR/ref.c" "$TMPDIR/mapped.c"; then
    echo "  [FAIL] emitted_c_determinism: --file-prefix-map left a path in the C:"
    grep -n "$ROOT" "$TMPDIR/mapped.c" | sed -n '1,8s/^/    /p'; exit 1
fi
(cd "$TMPDIR/elsewhere" && AETHER_HOME="$ROOT" "$AETHERC" "$ROOT/$REL/literals_a.ae" "$TMPDIR/unmapped.c") >/dev/null 2>&1
if same_bytes "$TMPDIR/ref.c" "$TMPDIR/unmapped.c" || ! grep -q "\"$ROOT/" "$TMPDIR/unmapped.c"; then
    echo "  [FAIL] emitted_c_determinism: without the map the C should carry $ROOT"; exit 1
fi

# 2. One added literal renames no other.
(cd "$ROOT" && "$AETHERC" "$REL/literals_b.ae" "$TMPDIR/b.c") >"$TMPDIR/log" 2>&1 ||
    { echo "  [FAIL] emitted_c_determinism: literals_b.ae does not compile"; exit 1; }
grep '^static const .* _ae_slit_' "$TMPDIR/ref.c" | LC_ALL=C sort >"$TMPDIR/a.defs"
grep '^static const .* _ae_slit_' "$TMPDIR/b.c" | LC_ALL=C sort >"$TMPDIR/b.defs"
[ -s "$TMPDIR/a.defs" ] || { echo "  [FAIL] emitted_c_determinism: no _ae_slit_ definitions in literals_a.ae's C"; exit 1; }
gone="$(LC_ALL=C comm -23 "$TMPDIR/a.defs" "$TMPDIR/b.defs")"
if [ -n "$gone" ]; then
    echo "  [FAIL] emitted_c_determinism: adding a literal changed the definitions of others:"
    printf '%s\n' "$gone" | sed -n '1,6s/^/    /p'; exit 1
fi
LC_ALL=C comm -13 "$TMPDIR/a.defs" "$TMPDIR/b.defs" | grep -q '"added"' ||
    { echo "  [FAIL] emitted_c_determinism: the added literal has no definition of its own"; exit 1; }

# 3. Malformed maps are refused, not ignored.
for bad in "--file-prefix-map=noequals" "--file-prefix-map==new"; do
    if "$AETHERC" "$bad" "$ROOT/$REL/literals_a.ae" "$TMPDIR/bad.c" >"$TMPDIR/log" 2>&1; then
        echo "  [FAIL] emitted_c_determinism: $bad was accepted"; exit 1
    fi
    grep -q 'file-prefix-map' "$TMPDIR/log" ||
        { echo "  [FAIL] emitted_c_determinism: $bad refused without naming the flag"; exit 1; }
done

echo "  [PASS] emitted_c_determinism: no directory or prefix in the C, literal names follow content"
exit 0
