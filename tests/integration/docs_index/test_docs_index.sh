#!/bin/sh
# docs/README.md is the map of the documentation: every page of docs/ and
# docs/design/ is linked from it once, so a reader can find a page by what
# it is for. A new page that is not added to the map fails here, naming it.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
MAP="$ROOT/docs/README.md"
if [ ! -f "$MAP" ]; then echo "  [FAIL] docs_index: docs/README.md is missing"; exit 1; fi

missing=""
for page in "$ROOT"/docs/*.md; do
    name="$(basename "$page")"
    [ "$name" = "README.md" ] && continue
    grep -q "(${name})" "$MAP" || missing="$missing $name"
done
# docs/design/ is linked as a folder; its ownership model, the rules every
# change follows, is linked by name.
grep -q "(design/ownership-model.md)" "$MAP" || missing="$missing design/ownership-model.md"

if [ -n "$missing" ]; then
    echo "  [FAIL] docs_index: not linked from docs/README.md:$missing"
    exit 1
fi
echo "  [PASS] docs_index"
