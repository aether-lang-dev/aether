#!/bin/sh
# #4196: a library export takes and returns a pointer to a struct that a C
# header defines. The catalog leaves the struct out, and an importer without
# the header's module got C naming a type nothing defines, though it never
# called the export. There the pointer is `ptr`; an importer that has the
# module keeps the typed pointer.
#
# #4112: an export that passes such a struct by value, or a library struct
# holding one, has no stand-in without that module, and it stopped every
# program that imports the library, whichever function it called. There the
# export is left out and a call of it says why; `ae check` and `ae inspect`
# read the library as `ae build` does.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
ae="$root/build/ae"
name=binary_import_header_struct
[ -x "$ae" ] || [ -x "$ae.exe" ] || { echo "  [SKIP] $name: ae not built"; exit 0; }
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) so=.dll ;;
    Darwin) so=.dylib ;;
    *) so=.so ;;
esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp" || true' EXIT
cd "$tmp"
export AETHER_HOME="$root" AETHER_CACHE_DIR="$tmp/cache"
fail() { echo "  [FAIL] $name: $1"; sed 's/^/    /' "$2" | head -20; exit 1; }

mkdir -p src/pk/host lib/hw
cat > lib/hw/hwapi.h <<'C'
#ifndef HWAPI_H
#define HWAPI_H
typedef struct HwReq { unsigned long long size; unsigned int bits; } HwReq;
#endif
C
cat > lib/hw/module.ae <<'AE'
@c_include("hwapi.h")

exports(HwReq)

extern struct HwReq @c_import {
    size: uint64
    bits: uint32
}
AE
cat > src/pk/host/module.ae <<'AE'
import hw

exports(allocate, same, count, Slot, sized, fresh, slot_bits, slot_at)

struct Slot { req: HwReq, n: int }

allocate(req: *HwReq, wanted: int) -> ptr {
    if req.bits == wanted { return null }
    return req as ptr
}

same(req: *HwReq) -> *HwReq { return req }

count(n: int) -> int { return n + 1 }

sized(req: HwReq) -> uint32 { return req.bits }

fresh(bits: int) -> (int, HwReq) { return (bits, HwReq { size: 8, bits: bits }) }

slot_bits(s: Slot) -> uint32 { return s.req.bits }

slot_at(s: *Slot) -> int { return s.n }
AE
"$ae" build --emit=lib --package pk -o "libpk$so" > lib.log 2>&1 || fail "the library did not build" lib.log
rm -rf src

cat > typed.ae <<'AE'
import pk.host
import hw

extern calloc(n: size_t, s: size_t) -> ptr

main() {
    r = calloc(1, sizeof(HwReq)) as *HwReq
    r.bits = 4
    println("${host.same(r).bits} ${host.allocate(r, 4) == null} ${host.count(3)}")
    n, made = host.fresh(6)
    slot = host.Slot { req: made, n: 9 }
    println("${n} ${host.sized(made)} ${host.slot_bits(slot)} ${host.slot_at(&slot)}")
    free(r)
}
AE
"$ae" run typed.ae > typed.log 2>&1 || fail "an importer with the header's module" typed.log
grep -q '^4 true 4' typed.log && grep -q '^6 6 6 9' typed.log || fail "an importer with the header's module printed" typed.log

rm -rf lib
cat > plain.ae <<'AE'
import pk.host

extern calloc(n: size_t, s: size_t) -> ptr

main() {
    r = calloc(1, 64)
    q = host.same(r)
    println("${q == r} ${host.allocate(r, 0) == null} ${host.count(3)}")
    free(r)
}
AE
"$ae" run plain.ae > plain.log 2>&1 || fail "an importer without the header's module" plain.log
grep -q '^true true 4' plain.log || fail "an importer without the header's module printed" plain.log
"$ae" check plain.ae > check.log 2>&1 || fail "ae check of an importer without the header's module" check.log
"$ae" inspect plain.ae > inspect.log 2>&1 || fail "ae inspect of an importer of a library" inspect.log

# A call that needs the layout says which type is missing, and nothing else.
cat > needs.ae <<'AE'
import pk.host

main() {
    println("${host.sized(3)}")
}
AE
if "$ae" check needs.ae > needs.log 2>&1; then fail "a call passing the header's struct was accepted" needs.log; fi
grep -q "'host.sized' passes a 'HwReq' by value, a type this program does not define" needs.log \
    || fail "the refusal does not name the missing type" needs.log
[ "$(grep -c '^error' needs.log)" = 1 ] || fail "one call gave more than one error" needs.log
cat > needs_bare.ae <<'AE'
import pk.host (sized)

main() {
    println("${sized(3)}")
}
AE
if "$ae" check needs_bare.ae > needs.log 2>&1; then fail "a bare call passing the header's struct was accepted" needs.log; fi
grep -q "passes a 'HwReq' by value" needs.log || fail "the refusal of a bare call does not name the missing type" needs.log
echo "  [PASS] $name: a header's struct crosses, with its module, and its pointer without"
