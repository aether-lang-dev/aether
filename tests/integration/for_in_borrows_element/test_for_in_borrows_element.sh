#!/bin/sh
# #4188: `for w in words` over slices takes no reference to the element when
# the body only reads it and can drop nothing, and still takes one when the
# container may let the element go during the step (loops.ae).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
name=for_in_borrows_element
[ -x "$root/build/aetherc" ] || [ -x "$root/build/aetherc.exe" ] || { echo "  [SKIP] $name: not built"; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export AETHER_CACHE_DIR="$tmp/cache"
"$root/build/aetherc" "$here/loops.ae" "$tmp/loops.c" > "$tmp/c.log" 2>&1 || { cat "$tmp/c.log"; exit 1; }
# A function taking a slice is emitted twice, for a view with no length too.
lent=$(grep -c 'AetherSlice w = aether_slice_lend(' "$tmp/loops.c" || :)
own=$(grep -c 'AetherSlice w = aether_slice_copy(' "$tmp/loops.c" || :)
[ "$lent $own" = "4 6" ] || { echo "  [FAIL] $name: $lent loops borrow and $own keep a reference, not 4 and 6"; exit 1; }
"$root/build/ae" run "$here/loops.ae" > "$tmp/out" 2>&1 || { cat "$tmp/out"; echo "  [FAIL] $name: loops.ae"; exit 1; }
got=$(tr -d '\r' < "$tmp/out")
want=$(cat "$here/expected.txt")
[ "$got" = "$want" ] || { echo "  [FAIL] $name: got"; echo "$got"; exit 1; }

# Strings: the loop variable, and an argument read from an element. A loop's
# variable that shares its name with another is `w__aefi<n>` in the C.
"$root/build/aetherc" "$here/strings.ae" "$tmp/strings.c" > "$tmp/c.log" 2>&1 || { cat "$tmp/c.log"; exit 1; }
lent=$(grep -c 'const char\* [abw]\(__aefi[0-9]*\)\{0,1\} = (\*' "$tmp/strings.c" || :)
own=$(grep -c '_ae_new = aether_uniform_heap_str((const char\*)((\*(const char\*\*)' "$tmp/strings.c" || :)
held=$(grep -c '_ae_ad_[0-9]* = (char\*)aether_uniform_heap_str' "$tmp/strings.c" || :)
[ "$lent $own $held" = "10 2 2" ] || { echo "  [FAIL] $name: strings: $lent loops borrow, $own keep a reference and $held arguments are held, not 10, 2 and 2"; exit 1; }
"$root/build/ae" run "$here/strings.ae" > "$tmp/out" 2>&1 || { cat "$tmp/out"; echo "  [FAIL] $name: strings.ae"; exit 1; }
got=$(tr -d '\r' < "$tmp/out")
want="1033 alpha 3
13 12 n14 108
10 5 replaced"
[ "$got" = "$want" ] || { echo "  [FAIL] $name: strings.ae printed"; echo "$got"; exit 1; }
echo "  [PASS] $name: a loop that only reads borrows, one that may drop the element does not"
