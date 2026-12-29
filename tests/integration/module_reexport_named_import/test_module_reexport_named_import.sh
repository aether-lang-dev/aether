#!/bin/sh
# A module that exports a name two of its imports export re-exports the one
# whose import names it (`import jobs (undo)`), then a glob's, whatever the
# order. It used to be the first import's, so `named.undo` silently ran ui's.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

out=$( cd "$SCRIPT_DIR" && AETHER_HOME="" "$AE" run main.ae 2>&1 | tr -d '\r' )
want='direct ui.undo 0
named ui+jobs.undo 1
arity jobs.redo 2
const 2
unnamed ui.first
other ui
glob ui+jobs.undo 3
alias ui+jobs.undo 4 ui.undo 5
over_glob ui+jobs.undo 6
chain ui+jobs.undo 7'

if [ "$out" != "$want" ]; then
    echo "  [FAIL] module_reexport_named_import: got"
    echo "$out" | head -40 | sed 's/^/          /'
    exit 1
fi
echo "  [PASS] module_reexport_named_import: the import that names a symbol is the one re-exported"
