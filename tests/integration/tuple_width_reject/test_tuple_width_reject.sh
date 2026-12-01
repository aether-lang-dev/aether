#!/bin/sh
# Issue #3907: a tuple whose parts are numbers of other widths passed the
# checker where another tuple type goes ((int, int) returned, bound or
# stored as (long, int)), and the C compiler refused it ("invalid
# initializer"): the checker took a tuple part by part, as a binding of each
# part's type, but C holds a tuple as the struct of its parts' types and
# converts no struct into another. One rule decides every place a tuple
# goes, the argument's (tests/integration/argument_c_pass_reject): a value
# goes only into its own struct, a literal is built as the slot's. Each
# place here must be refused by the checker, naming the form that goes, and
# none may reach C. The literals that go are
# tests/regression/test_tuple_literal_slot_ok.ae.
# Pruned from the generic .ae runner (an expected-to-fail source).
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
if [ ! -x "$AE" ] && [ -x "$AE.exe" ]; then AE="$AE.exe"; fi
if [ ! -x "$AE" ]; then echo "  [SKIP] tuple_width_reject: $AE not built"; exit 0; fi
TMPDIR="$(mktemp -d)"; trap 'rm -rf "$TMPDIR"' EXIT

SRC="$SCRIPT_DIR/reject_places.ae"
WANT=9
if "$AE" build "$SRC" -o "$TMPDIR/out" >"$TMPDIR/log" 2>&1; then
    echo "  [FAIL] tuple_width_reject: reject_places.ae compiled (should be rejected)"; exit 1
fi
GOT=$(grep -c "C converts no struct into another: a (int, int) goes only where a (int, int) goes, not a (long, int); build the (long, int) from its parts" "$TMPDIR/log")
if [ "$GOT" -ne "$WANT" ] || ! grep -q "Type checking failed" "$TMPDIR/log" ||
   grep -q "invalid initializer\|incompatible types" "$TMPDIR/log"; then
    echo "  [FAIL] tuple_width_reject: $GOT of $WANT places refused by the checker"
    sed 's/^/    /' "$TMPDIR/log" | head -20; exit 1
fi
echo "  [PASS] tuple_width_reject: a (int, int) refused at all $WANT places a (long, int) goes"
exit 0
