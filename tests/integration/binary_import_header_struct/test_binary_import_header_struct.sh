#!/bin/sh
# #4196: a library export takes and returns a pointer to a struct that a C
# header defines. The catalog leaves the struct out, and an importer without
# the header's module got C naming a type nothing defines, though it never
# called the export. There the pointer is `ptr`; an importer that has the
# module keeps the typed pointer.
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

exports(allocate, same, count)

allocate(req: *HwReq, wanted: int) -> ptr {
    if req.bits == wanted { return null }
    return req as ptr
}

same(req: *HwReq) -> *HwReq { return req }

count(n: int) -> int { return n + 1 }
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
    free(r)
}
AE
"$ae" run typed.ae > typed.log 2>&1 || fail "an importer with the header's module" typed.log
grep -q '^4 true 4' typed.log || fail "an importer with the header's module printed" typed.log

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
echo "  [PASS] $name: a pointer to a header's struct crosses, with its module and without"
