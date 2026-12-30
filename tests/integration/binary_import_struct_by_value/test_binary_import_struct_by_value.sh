#!/bin/sh
# #4290: a compiled package whose structs hold another of its structs by value,
# used by the package's other modules. An importer of the library was refused,
# "module 'aebi_pk_core' has no type 'Model'": the check that leaves out what
# needs a C header's type (#4112) read the module's own names, `Mat`, and
# looked for them among the program's, where the merge had made them
# `<module>_Mat`. So `Model { m: Mat }` counted as holding an unknown type.
#
# Here such a struct is a field, a parameter, a result, a tuple's part, an
# array's element and another module's field, named with its module and bare
# through a selective import, and two modules each have an enum `Kind`. A
# struct that does hold a header's type, two modules deep, is still left out,
# and a call that needs it says why.
set -eu
root=$(cd "$(dirname "$0")/../../.." && pwd)
ae="$root/build/ae"
name=binary_import_struct_by_value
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

mkdir -p src/pk/core src/pk/anim src/pk/deep lib/hw
cat > lib/hw/hwapi.h <<'C'
#ifndef HWAPI_H
#define HWAPI_H
typedef struct HwReq { unsigned int bits; } HwReq;
#endif
C
cat > lib/hw/module.ae <<'AE'
@c_include("hwapi.h")

exports (HwReq)

extern struct HwReq @c_import {
    bits: uint32
}
AE
cat > src/pk/core/module.ae <<'AE'
import std.mem
import hw

exports (Mat, Model, Kind, Slot, model, whole, mat, sum, bits)

enum Kind {
    ONE = 1,
    TWO = 2
}

struct Mat {
    x: float
}

struct Model {
    m: Mat
    pair: Mat[2]
    k: Kind
}

struct Slot {
    req: HwReq
}

whole(x: float) -> Model {
    r = Model { m: Mat { x: x }, k: Kind.TWO }
    r.pair[1].x = x * 10.0
    return r
}

model(x: float) -> *Model {
    m = heap.new(Model)
    m.m.x = x
    m.k = Kind.ONE
    return m
}

mat(x: float) -> Mat {
    return Mat { x: x }
}

sum(a: Mat, b: Mat) -> float {
    return a.x + b.x
}

bits(s: Slot) -> uint32 {
    return s.req.bits
}
AE
cat > src/pk/anim/module.ae <<'AE'
import pk.core

exports (Pose, Kind, of, held, back, two, pose, kind)

enum Kind {
    ONE = 11,
    TWO = 12
}

struct Pose {
    base: core.Mat
    model: core.Model
    k: Kind
}

of(m: *core.Model) -> float {
    return m.m.x
}

held(m: core.Mat) -> float {
    return m.x
}

back(x: float) -> core.Mat {
    return core.mat(x)
}

two(x: float) -> (core.Mat, int) {
    return core.mat(x), 9
}

pose(x: float) -> Pose {
    return Pose { base: core.mat(x), model: core.whole(x), k: Kind.TWO }
}

kind(p: Pose) -> int {
    return (p.k as int) * 100 + (p.model.k as int)
}
AE
cat > src/pk/deep/module.ae <<'AE'
import pk.core (Mat, Model, Slot)
import pk.anim

exports (Scene, scene, first, at, Rack, rack_bits)

struct Scene {
    pose: anim.Pose
    extra: Mat
}

struct Rack {
    slot: Slot
}

scene(x: float) -> Scene {
    return Scene { pose: anim.pose(x), extra: Mat { x: x + 1.0 } }
}

first(s: Scene) -> Model {
    return s.pose.model
}

at(s: *Scene) -> float {
    return s.extra.x
}

rack_bits(r: Rack) -> uint32 {
    return r.slot.req.bits
}
AE
"$ae" build --emit=lib --package pk --lib lib -o "libpk$so" > lib.log 2>&1 \
    || fail "the library did not build" lib.log
rm -rf src lib

cat > app.ae <<'AE'
import pk.core
import pk.anim
import pk.deep

main() {
    m = core.model(2.0)
    println("${anim.of(m)} ${m.k as int}")
    heap.free(m)
    a = core.mat(3.0)
    b, n = anim.two(4.0)
    println("${anim.held(a)} ${core.sum(a, anim.back(5.0))} ${b.x} ${n}")
    p = anim.pose(6.0)
    println("${p.base.x} ${p.model.m.x} ${p.model.pair[1].x} ${anim.kind(p)}")
    s = deep.scene(7.0)
    println("${deep.first(s).m.x} ${deep.at(&s)} ${s.pose.base.x}")
}
AE
"$ae" check app.ae > check.log 2>&1 || fail "ae check of the importer" check.log
"$ae" run app.ae > run.log 2>&1 || fail "ae run of the importer" run.log
tr -d '\r' < run.log > got.log
for line in "2 1" "3 8 4 9" "6 6 60 1202" "7 8 7"; do
    grep -qx "$line" got.log || fail "the importer did not print '$line'" got.log
done

# Alone, so that no other module of the package brings the struct in.
cat > one.ae <<'AE'
import pk.deep

main() {
    println("${deep.first(deep.scene(7.0)).m.x}")
}
AE
"$ae" run one.ae > one.log 2>&1 || fail "an importer of one module" one.log
tr -d '\r' < one.log | grep -qx '7' || fail "an importer of one module printed" one.log

# A header's struct is still one the importer has to have the module for.
cat > needs.ae <<'AE'
import pk.deep

main() {
    println("${deep.rack_bits(3)}")
}
AE
if "$ae" check needs.ae > needs.log 2>&1; then fail "a call passing a struct that holds a header's was accepted" needs.log; fi
grep -q "'deep.rack_bits' passes a 'Rack' by value" needs.log || fail "the refusal does not name the type" needs.log
echo "  [PASS] $name: a package's structs hold and pass one another by value"
