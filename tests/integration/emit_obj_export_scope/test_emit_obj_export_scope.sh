#!/bin/sh
# `ae build --emit=obj --export=<name>`: the object keeps external linkage
# for the exported functions only. Every other function is static, and the
# library ABI (aether_<name> stubs, the aether_lib_meta catalog, the outcome
# and check hooks) is left out, so any number of such objects link into one
# program. Before this, every top-level function stayed a (hidden) external
# and every object carried the library ABI, so two objects defining the same
# helper, or any two at all (aether_lib_meta), failed the link.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="${AE:-$ROOT/build/ae}"

if [ ! -x "$AE" ]; then
    echo "  [SKIP] emit_obj_export_scope: ae not built"
    exit 0
fi
LIB="$ROOT/build/libaether.a"
if [ ! -f "$LIB" ]; then
    echo "  [SKIP] emit_obj_export_scope: libaether.a not built"
    exit 0
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

for u in a:alpha b:beta; do
    f=${u%%:*}; e=${u#*:}
    if ! "$AE" build "$SCRIPT_DIR/$f.ae" --emit=obj --export="$e" -o "$TMPDIR/$f.o" >"$TMPDIR/$f.log" 2>&1; then
        echo "  [FAIL] emit_obj_export_scope: $f.ae did not build"
        sed 's/^/        /' "$TMPDIR/$f.log" | head -10
        exit 1
    fi
done

# The defined external symbols: the export, and nothing of Aether's own.
for u in a:alpha b:beta; do
    f=${u%%:*}; e=${u#*:}
    globals=$(nm -g "$TMPDIR/$f.o" 2>/dev/null | awk '$2 ~ /^[TDBCRS]$/ {print $3}' | sed 's/^_//')
    if ! printf '%s\n' "$globals" | grep -qx "$e"; then
        echo "  [FAIL] emit_obj_export_scope: $f.o does not export $e"
        printf '%s\n' "$globals" | sed 's/^/        /'
        exit 1
    fi
    extra=$(printf '%s\n' "$globals" | grep -vx "$e" | grep -v '^$')
    if [ -n "$extra" ]; then
        echo "  [FAIL] emit_obj_export_scope: $f.o exports more than $e:"
        printf '%s\n' "$extra" | sed 's/^/        /'
        exit 1
    fi
done

DEPS=$("$AE" cflags --libs 2>/dev/null | tr ' ' '\n' \
       | grep -v -e '^-laether$' -e '^-laether_main$' | tr '\n' ' ')
if ! sh -c "${CC:-cc} -o \"$TMPDIR/consume\" \"$SCRIPT_DIR/consume.c\" \"$TMPDIR/a.o\" \"$TMPDIR/b.o\" \"$LIB\" $DEPS -lpthread -lm" \
        >"$TMPDIR/link.log" 2>&1; then
    echo "  [FAIL] emit_obj_export_scope: the two objects do not link into one program"
    grep -v "^ld: warning" "$TMPDIR/link.log" | head -8 | sed 's/^/        /'
    exit 1
fi
out=$("$TMPDIR/consume" 2>&1)
if [ "$out" != "ok" ]; then
    echo "  [FAIL] emit_obj_export_scope: consumer printed '$out', want 'ok'"
    exit 1
fi

# An export that names no function is refused, with the name.
if "$AE" build "$SCRIPT_DIR/a.ae" --emit=obj --export=nosuch -o "$TMPDIR/x.o" >"$TMPDIR/x.log" 2>&1; then
    echo "  [FAIL] emit_obj_export_scope: --export=nosuch built"
    exit 1
fi
if ! grep -q "export=nosuch names no top-level function" "$TMPDIR/x.log"; then
    echo "  [FAIL] emit_obj_export_scope: --export=nosuch refused without saying why:"
    sed 's/^/        /' "$TMPDIR/x.log" | head -5
    exit 1
fi

echo "  [PASS] emit_obj_export_scope: two objects, one export each, link into one program"
