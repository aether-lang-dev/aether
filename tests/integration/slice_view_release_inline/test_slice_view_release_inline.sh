#!/bin/sh
# #3853: a view's release is inline. Ten routines each hold four views
# (`ptr as T[]`, as a collision routine's accessors return) and return from
# thirty places, each releasing them. The program is generated large on
# purpose: GCC limits how far a function and a unit may grow by inlining,
# and with the release as plain `static inline` it left
# aether_slice_release out of line in a program of this size (40 calls on
# 0.945.0), a call per view per return, though a view owns nothing. Built
# at -O2 the program must make no call to it: a view's release is the flag
# test and the clearing of the place, always inline; a slice holding a
# reference goes through aether_slice_unref, whose rare paths are cold.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="${AE:-$ROOT/build/ae}"
NAME=slice_view_release_inline

if [ ! -x "$AE" ] && [ ! -x "$AE.exe" ]; then
    echo "  [SKIP] $NAME: $AE not built"
    exit 0
fi
OBJDUMP="$(command -v objdump || command -v llvm-objdump || true)"
if [ -z "$OBJDUMP" ]; then
    echo "  [SKIP] $NAME: no objdump"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
export AETHER_HOME="${AETHER_HOME_UNDER_TEST:-$ROOT}"

# views.ae's accessors and main, with a separation() that calls ten
# generated routines of thirty phases each.
src="$tmp/big.ae"
sed -n '1,/^\/\/ BEGIN separation/p' "$SCRIPT_DIR/views.ae" > "$src"
{
    f=0
    while [ $f -lt 10 ]; do
        echo "sep$f(a: *Hull, b: *Hull, limit: float) -> float {"
        echo '    pa = hull_points(a)'
        echo '    pb = hull_points(b)'
        echo '    planes = hull_planes(a)'
        echo '    edges = hull_edges(b)'
        echo '    n = a.count'
        echo '    if n <= 0 { return 0.0 }'
        echo '    best = -1000000.0'
        k=0
        while [ $k -lt 30 ]; do
            echo "    i$k = 0"
            echo "    while i$k < n {"
            echo "        s$k = planes[i$k * 4] * pb[(i$k + $k) % b.count * 3] + planes[i$k * 4 + 1] * pa[i$k * 3 + 1] - planes[i$k * 4 + 3]"
            echo "        e$k = edges[(i$k * 2 + $k) % (b.count * 2)]"
            echo "        if s$k > limit + $k.0 + $f.0 { return s$k + e$k as float }"
            echo "        if s$k > best { best = s$k }"
            echo "        i$k = i$k + 1"
            echo "    }"
            k=$((k + 1))
        done
        echo '    return best'
        echo '}'
        f=$((f + 1))
    done
    echo 'separation(a: *Hull, b: *Hull, limit: float) -> float {'
    echo '    t = 0.0'
    f=0
    while [ $f -lt 10 ]; do
        echo "    t = t + sep$f(a, b, limit)"
        f=$((f + 1))
    done
    echo '    return t'
    echo '}'
} >> "$src"
sed -n '/^\/\/ END separation/,$p' "$SCRIPT_DIR/views.ae" >> "$src"

if ! "$AE" build "$src" -o "$tmp/views" > "$tmp/build.log" 2>&1; then
    echo "  [FAIL] $NAME: the generated program did not build:"
    grep -m5 -i "error" "$tmp/build.log" | sed 's/^/        /'
    exit 1
fi
# The .exe first: under MSYS, `[ -f views ]` is true of views.exe, and
# objdump given `views` reads nothing.
exe="$tmp/views.exe"
[ -f "$exe" ] || exe="$tmp/views"
out="$("$exe" 2>&1 | tr -d '\r')"
case "$out" in
    "separation "*) ;;
    *) echo "  [FAIL] $NAME: the program printed '$out'"; exit 1 ;;
esac

# Calls to the release itself (ELF, PE and Mach-O spellings), not to its
# counted half. A disassembly that fails, or names no function of the
# program, would read as no calls: both are failures.
if ! "$OBJDUMP" -d "$exe" > "$tmp/dis.txt" 2> "$tmp/dis.err" || ! grep -q '<_\{0,1\}main>' "$tmp/dis.txt"; then
    echo "  [FAIL] $NAME: could not disassemble $exe:"
    head -3 "$tmp/dis.err" | sed 's/^/        /'
    exit 1
fi
calls=$(grep -E 'call.*<_?aether_slice_release>' "$tmp/dis.txt" | wc -l | tr -d ' ')
if [ "$calls" != "0" ]; then
    echo "  [FAIL] $NAME: the -O2 program calls aether_slice_release $calls time(s); a view's release must be inline"
    exit 1
fi
echo "  [PASS] $NAME: a view's release is inline at -O2 in a large routine (no call to aether_slice_release)"
exit 0
