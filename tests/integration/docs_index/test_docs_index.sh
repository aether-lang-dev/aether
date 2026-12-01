#!/bin/sh
# docs/README.md is the map of the documentation. Two checks keep it true:
# - every page docs/*.md (and the ownership model, the rules every change
#   follows) is linked from it, so a new page that is not added fails here,
#   naming it;
# - every relative link in it leads to a file or folder that exists, so a
#   renamed or removed page fails here instead of leaving a dead link.
# docs/design/ and docs/cross-references/ are linked as folders.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
MAP="$ROOT/docs/README.md"
if [ ! -f "$MAP" ]; then echo "  [FAIL] docs_index: docs/README.md is missing"; exit 1; fi

missing=""
for page in "$ROOT"/docs/*.md; do
    name="$(basename "$page")"
    [ "$name" = "README.md" ] && continue
    grep -q -e "(${name})" -e "(${name} \"" "$MAP" || missing="$missing $name"
done
grep -q "(design/ownership-model.md)" "$MAP" || missing="$missing design/ownership-model.md"

if [ -n "$missing" ]; then
    echo "  [FAIL] docs_index: not linked from docs/README.md:$missing"
    exit 1
fi

# Every ](target) that is not a URL or a bare #anchor; the #anchor part of
# a link is dropped, the file part must exist relative to docs/.
dead=""
links="$(grep -o '](\([^)#]*\)[^)]*)' "$MAP" | sed 's/^](//; s/)$//; s/[[:space:]][[:space:]]*".*$//; s/#.*$//' | grep -v '^[a-z][a-z]*:' | grep -v '^$')"
for target in $links; do
    [ -e "$ROOT/docs/$target" ] || dead="$dead $target"
done
if [ -n "$dead" ]; then
    echo "  [FAIL] docs_index: links in docs/README.md lead nowhere:$dead"
    exit 1
fi
echo "  [PASS] docs_index"
