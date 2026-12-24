#!/bin/sh
# Regression (#4111): GCC 15 and 16 at -O2 give a function the constant one of
# its callers passes in place of the argument another passes, once the argument
# went through a clamp (interprocedural bit propagation). ae gives every GCC
# `-fno-ipa-bit-cp`, and `ae cflags` prints it.
#
#   1. mesh.ae, the reported mesh builder: an optimised `ae build` counts 900
#      and 324, where both came out as 324.
#   2. clamped_argument.c, the reduction, answers right at -O2 and -Os with the
#      flags `ae cflags` gives.
#   3. `ae cflags` carries the flag for a GCC, whatever this GCC's version, and
#      not for a Clang.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
ae="$root/build/ae"
name=gcc_ipa_bit_cp
[ -x "$ae" ] || [ -x "$ae.exe" ] || { echo "  [SKIP] $name: ae not built"; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export AETHER_CACHE_DIR="$tmp/cache"
cp -r "$here/lib" "$here/mesh.ae" "$tmp/"
cd "$tmp"

"$ae" build mesh.ae -o mesh > build.log 2>&1 || { tail -5 build.log; echo "  [FAIL] $name: mesh.ae did not build"; exit 1; }
got=$(./mesh | tr -d '\r')
[ "$got" = "high 900 low 324" ] || { echo "  [FAIL] $name: an optimised build counted '$got'"; exit 1; }

cc=${AE_CC:-${CC:-gcc}}
if $cc -dM -E -x c /dev/null 2>/dev/null | grep -q __clang__ ||
   ! echo 'int x;' | $cc --param relation-block-limit=0 -fno-ipa-bit-cp -Werror -x c -fsyntax-only - > /dev/null 2>&1; then
    echo "  [PASS] $name: the mesh counts (the C compiler is not a GCC 12 or later)"
    exit 0
fi
flags=$("$ae" cflags --cflags --cc "$cc" 2>/dev/null)
case " $flags " in
    *" -fno-ipa-bit-cp "*) ;;
    *) echo "  [FAIL] $name: ae cflags does not print -fno-ipa-bit-cp"; exit 1 ;;
esac
# Clang does not know the flag: the same GCC made to look like Clang gets none.
flags_clang=$("$ae" cflags --cflags --cc "$cc -D__clang__=1" 2>/dev/null)
case " $flags_clang " in
    *"ipa-bit-cp"*) echo "  [FAIL] $name: ae cflags gives a compiler that is not GCC -fno-ipa-bit-cp"; exit 1 ;;
    *" -I"*) ;;
    *) echo "  [FAIL] $name: ae cflags --cc for a Clang printed no flags"; exit 1 ;;
esac
for opt in -O2 -Os; do
    # shellcheck disable=SC2086 # the flags are words
    $cc $opt $flags "$here/clamped_argument.c" -o reduced > cc.log 2>&1 || { tail -5 cc.log; exit 1; }
    got=$(./reduced | tr -d '\r')
    [ "$got" = "40 20" ] || { echo "  [FAIL] $name: the reduction at $opt answered '$got', not '40 20'"; exit 1; }
done
echo "  [PASS] $name: the mesh counts and the reduction are right, and ae cflags carries the flag"
