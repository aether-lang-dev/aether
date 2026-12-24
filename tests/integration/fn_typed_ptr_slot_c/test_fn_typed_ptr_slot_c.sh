#!/bin/sh
# A function over typed pointers goes into a slot of `ptr` parts at every
# place (tests/regression/test_fn_typed_ptr_param_into_ptr_slot.ae and
# test_fn_typed_ptr_result_into_ptr_slot.ae run them). The C function's
# type is another pointer type than the slot's, so the code generator casts
# its address to the slot's type wherever it goes; uncast, gcc refused a
# struct literal's field and a store ("incompatible pointer type"). Each
# program's C compiles with -Wall -Werror on every one of gcc and clang
# that is installed.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
NAME=fn_typed_ptr_slot_c
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
if [ ! -x "$AETHERC" ] && [ -x "$AETHERC.exe" ]; then AETHERC="$AETHERC.exe"; fi
[ -x "$AETHERC" ] || { echo "  [SKIP] $NAME: aetherc not built"; exit 0; }
CCS=""
for cc in gcc clang; do command -v "$cc" >/dev/null 2>&1 && CCS="$CCS $cc"; done
[ -n "$CCS" ] || { echo "  [SKIP] $NAME: neither gcc nor clang is installed"; exit 0; }
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
fail=0
for prog in test_fn_typed_ptr_param_into_ptr_slot test_fn_typed_ptr_result_into_ptr_slot; do
    if ! "$AETHERC" "$ROOT/tests/regression/$prog.ae" "$TMP/$prog.c" >"$TMP/$prog.log" 2>&1; then
        echo "  [FAIL] $NAME: aetherc refused $prog.ae"; head -10 "$TMP/$prog.log" | sed 's/^/    /'; fail=1; continue
    fi
    for cc in $CCS; do
        # Asked of this compiler: GCC takes flags Clang refuses.
        cflags=$(AETHER_HOME="$ROOT" "$AE" cflags --cflags --cc "$cc")
        # shellcheck disable=SC2086
        if ! "$cc" -c -Wall -Werror $cflags "$TMP/$prog.c" -o "$TMP/$prog.$cc.o" >"$TMP/$prog.$cc.log" 2>&1; then
            echo "  [FAIL] $NAME: $prog.ae's C does not compile with $cc -Wall -Werror"
            grep -E 'error' "$TMP/$prog.$cc.log" | head -6 | sed 's/^/    /'; fail=1
        fi
    done
done
[ "$fail" = 0 ] || exit 1
echo "  [PASS] $NAME: typed pointer functions in ptr slots compile with -Wall -Werror on$CCS"
exit 0
