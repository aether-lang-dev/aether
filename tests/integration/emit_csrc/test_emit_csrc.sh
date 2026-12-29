#!/bin/sh
# Regression: aether#996. build --emit=csrc emits portable C source, a
# catalog header AND a machine-readable JSON catalog, and NOT a native lib.
#
# Asserts:
#   - `ae build --emit=csrc -o out` produces out.c, out.h, out.catalog.json
#     (no gcc, no .so)
#   - out.h declares the aether_<name> catalog prototypes, and compiles in a
#     C file that includes nothing else
#   - out.catalog.json is well-formed JSON carrying the same functions/constants
#     and a capability-provenance array (the binding-generator-friendly surface)
#   - out.c compiles+links against `ae cflags` into a working .so that EXPORTS
#     the catalog symbols (proving the emitted source is genuinely usable)

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

if ! command -v gcc >/dev/null 2>&1 && ! command -v cc >/dev/null 2>&1; then
    echo "  [SKIP] no C compiler on PATH"
    exit 0
fi
CC="$(command -v gcc || command -v cc)"

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR" || true' EXIT

OUT="$TMPDIR/out"
if ! "$AE" build --emit=csrc "$SCRIPT_DIR/mylib.ae" -o "$OUT" >"$TMPDIR/build.log" 2>&1; then
    echo "  [FAIL] ae build --emit=csrc failed:"; cat "$TMPDIR/build.log" | head -10; exit 1
fi

# .c and .h must exist; no .so.
[ -f "$OUT.c" ] || { echo "  [FAIL] no $OUT.c emitted"; exit 1; }
[ -f "$OUT.h" ] || { echo "  [FAIL] no $OUT.h emitted"; exit 1; }
# NB: written as `if` not `[ ... ] && { ... }` — under `set -e` a false `[ ]`
# test at statement level aborts the script (with no output). The `.so`-absent
# case is the PASSING one, so it must not look like a failed command.
if [ -f "$OUT.so" ]; then
    echo "  [FAIL] --emit=csrc unexpectedly produced a .so"; exit 1
fi

# Header declares the catalog prototypes.
grep -q 'aether_add' "$OUT.h" || { echo "  [FAIL] out.h missing aether_add prototype"; cat "$OUT.h"; exit 1; }
grep -q 'aether_greet' "$OUT.h" || { echo "  [FAIL] out.h missing aether_greet prototype"; exit 1; }

grep -q 'double aether_pick(double at\[4\], int32_t i);' "$OUT.h" \
    || { echo "  [FAIL] out.h does not declare aether_pick with its fixed array (#4247)"; cat "$OUT.h"; exit 1; }
# By itself: it named size_t and AetherValue and declared neither, so a host
# whose own includes did not happen to could not compile it.
# The struct an array result is returned in comes with it (#4258).
printf '#include "out.h"\ndouble at_two(double v[4]) { return aether_pick(v, 2); }\nint32_t third(void) { return aether_triple(4).a[2]; }\n' > "$TMPDIR/host.c"
$CC -Wall -Werror -I"$TMPDIR" -c "$TMPDIR/host.c" -o "$TMPDIR/host.o" >"$TMPDIR/host.log" 2>&1 \
    || { echo "  [FAIL] out.h does not compile by itself:"; head -15 "$TMPDIR/host.log"; exit 1; }

# --- JSON catalog (#996): the machine-readable, binding-generator-friendly form
#     of the same aether_lib_meta() surface, emitted alongside the .c and .h. ---
JSON="$OUT.catalog.json"
[ -f "$JSON" ] || { echo "  [FAIL] no $JSON emitted"; exit 1; }

# Strict well-formedness + content when a JSON parser is available; otherwise
# fall back to structural grep so the test still guards on toolchains without
# python3. The strict path also proves the escaping is valid JSON.
# find_python.sh, not `command -v python3`: Windows has no python3.exe from the
# official installer, so the strict path never ran there.
PY="$(sh "$ROOT/tests/scripts/find_python.sh" 2>/dev/null)" || PY=""
if [ -n "$PY" ]; then
    $PY - "$JSON" <<'PYEOF' || { echo "  [FAIL] catalog.json failed strict validation"; cat "$JSON"; exit 1; }
import json, sys
d = json.load(open(sys.argv[1]))
for k in ("schema_version", "aether_version", "primary_source",
          "capabilities", "functions", "closures", "constants"):
    assert k in d, "missing key: " + k
assert isinstance(d["capabilities"], list), "capabilities not a list"
csyms = {f["c_symbol"] for f in d["functions"]}
assert "aether_add" in csyms and "aether_greet" in csyms, "functions missing add/greet: %r" % csyms
sig = {f["aether_name"]: f["signature"] for f in d["functions"]}
assert sig.get("add") == "(int, int) -> int", "wrong add signature: %r" % sig.get("add")
names = {c["name"] for c in d["constants"]}
assert "VERSION" in names, "constant VERSION missing: %r" % names
PYEOF
else
    # No python3, structural grep fallback.
    grep -q '"schema_version"' "$JSON" || { echo "  [FAIL] catalog.json missing schema_version"; cat "$JSON"; exit 1; }
    grep -q '"c_symbol": "aether_add"' "$JSON" || { echo "  [FAIL] catalog.json missing aether_add"; cat "$JSON"; exit 1; }
    grep -q '"c_symbol": "aether_greet"' "$JSON" || { echo "  [FAIL] catalog.json missing aether_greet"; exit 1; }
    grep -q '"capabilities"' "$JSON" || { echo "  [FAIL] catalog.json missing capabilities"; exit 1; }
    grep -q '"VERSION"' "$JSON" || { echo "  [FAIL] catalog.json missing VERSION constant"; exit 1; }
fi

# The emitted C compiles + links against the runtime into a .so that exports
# the catalog symbols.
CFLAGS="$("$AE" cflags 2>/dev/null)"
if ! $CC -fPIC -shared "$OUT.c" $CFLAGS -o "$TMPDIR/lib.so" >"$TMPDIR/cc.log" 2>&1; then
    echo "  [FAIL] emitted .c did not compile against ae cflags:"; cat "$TMPDIR/cc.log" | head -15; exit 1
fi
IS_WINDOWS=0
case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) IS_WINDOWS=1 ;;
esac
if [ "$IS_WINDOWS" = 1 ]; then
    # A DLL's exports are its export table. nm reads the symbol table, which
    # lists every global the image was linked from, exported or not, so on
    # Windows it would pass for a DLL that exports nothing.
    exports="$(objdump -p "$TMPDIR/lib.so" 2>/dev/null | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' || true)"
    if ! printf '%s\n' "$exports" | grep -Eq '[[:space:]]aether_add$'; then
        echo "  [FAIL] built DLL does not export aether_add"
        printf '%s\n' "$exports" | grep -i aether_ | head
        exit 1
    fi
elif command -v nm >/dev/null 2>&1; then
    # Portable symbol dump. `nm -D` is GNU-only — macOS/BSD nm REJECTS it, and a
    # failing command substitution under `set -e` aborts the whole script (with
    # no output), so each `$(...)` must be `|| true`-guarded or it never reaches
    # the fallback. macOS also lists dynamic symbols with plain nm and mangles C
    # names with a leading underscore, so match `aether_add` with an optional one.
    syms="$(nm -D "$TMPDIR/lib.so" 2>/dev/null || true)"
    [ -n "$syms" ] || syms="$(nm -gU "$TMPDIR/lib.so" 2>/dev/null || true)"
    [ -n "$syms" ] || syms="$(nm "$TMPDIR/lib.so" 2>/dev/null || true)"
    if ! printf '%s\n' "$syms" | grep -Eq '(^|[^A-Za-z0-9_])_?aether_add([^A-Za-z0-9_]|$)'; then
        echo "  [FAIL] built .so does not export aether_add"
        printf '%s\n' "$syms" | grep -i aether_ | head
        exit 1
    fi
fi

echo "  [PASS] emit_csrc: .c + catalog .h + .catalog.json emitted, JSON valid, compiles+links, exports resolve"
exit 0
