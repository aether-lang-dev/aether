#!/bin/sh
# #4081: four double lanes (f64x4) and their mask (i64x4).
#
# aephysics solves joints four at a time in double precision (#409), and
# std.lanes had no four-wide double: with AVX2 the double path was stuck at
# two lanes. This checks:
#
#   1. Every operation gives the exact value: -0.0, NaN, min/max's rule (a
#      NaN or a tie gives `b`), both edges of a slice load, a sum in lane
#      order, the integer lanes' operators, lane writes, compound assignment.
#      A joint row computed wide is the scalar row in every lane, bit for bit,
#      with no flag asked for (#4092 rounds each float operation), at -O0
#      and -O2.
#   2. On x86-64, the generated C with -mavx2 is four-wide in one register
#      (ymm vmulpd / vsqrtpd), never fused into an FMA (AVX2 has none), and
#      moves no slice element with vmovapd; without -mavx2 it is two packed
#      f64x2 halves, its comparison packed (cmppd, never comisd).
#   3. Where the CPU has AVX2, `[build] cflags = "-mavx2"` prints the same
#      results, and so does `-mavx2 -mfma` where it has FMA too, and a module imported at `@target("avx2")`,
#      holding f64x4 in a struct, computes the same bits as the build's own
#      copy, with its ymm code inside the copy only.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
[ -f "$AE.exe" ] && AE="$AE.exe"
[ -f "$AETHERC.exe" ] && AETHERC="$AETHERC.exe"

if [ ! -f "$AE" ]; then
    echo "  [SKIP] lane_wide_f64: $AE not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0
export AETHER_HOME="$ROOT"

cat > "$tmp/main.ae" <<'AE'
import std.lanes

// Takes and returns the type by value: a real function boundary.
kernel(a: f64x4, b: f64x4) -> f64x4 {
    return lanes.f64sqrt4(a * b)
}

clamp(a: f64x4) -> f64x4 {
    keep = a > 0.0
    return lanes.f64select4(keep, a, lanes.f64splat4(0.0))
}

scale(s: f64x4[], k: f64x4) {
    i = 0
    while i < s.len {
        s[i] = s[i] * k
        i = i + 1
    }
}

// One joint row, wide: what aephysics#409 runs four at a time.
row(j: f64x4, v: f64x4, m: f64x4, bias: f64x4) -> f64x4 {
    return (bias - j * v) * m + v / m
}

row_scalar(j: float, v: float, m: float, bias: float) -> float {
    return (bias - j * v) * m + v / m
}

main() {
    v = lanes.f64x4(1.0, 2.0, 3.0, 4.0)
    println("lanes ${lanes.f64lane4(v, 0)} ${lanes.f64lane4(v, 1)} ${lanes.f64lane4(v, 2)} ${lanes.f64lane4(v, 3)} xyzw ${v.x} ${v.y} ${v.z} ${v.w}")

    w = v * lanes.f64splat4(2.0) - lanes.f64splat4(1.0)
    println("arith ${lanes.f64lane4(w, 0)} ${lanes.f64lane4(w, 3)} sum ${lanes.f64sum4(w)} div ${lanes.f64lane4(v / lanes.f64splat4(2.0), 3)}")

    r = kernel(lanes.f64x4(1.0, 4.0, 9.0, 16.0), lanes.f64splat4(1.0))
    println("sqrt ${r.x} ${r.y} ${r.z} ${r.w}")
    a = lanes.f64abs4(lanes.f64x4(-1.5, -0.0, 2.5, -4.0))
    println("abs ${a.x} ${a.y} ${a.z} ${a.w} sum ${lanes.f64sum4(a)}")
    n = lanes.f64lane4(lanes.f64sqrt4(lanes.f64splat4(-1.0)), 2)
    println("nan ${n != n}")

    m = v > lanes.f64splat4(2.5)
    s = lanes.f64select4(m, v, lanes.f64splat4(0.0))
    println("select ${s.x} ${s.y} ${s.z} ${s.w} mask ${lanes.i64lane4(m, 1)} ${lanes.i64lane4(m, 2)}")
    println("any ${lanes.i64any4(m)} all ${lanes.i64all4(m)} none ${lanes.i64any4(lanes.f64lt4(v, lanes.f64splat4(0.0)))} every ${lanes.i64all4(lanes.f64ge4(v, lanes.f64splat4(1.0)))}")
    both = lanes.i64and4(m, lanes.f64lt4(v, lanes.f64splat4(3.5)))
    either = lanes.i64or4(lanes.f64eq4(v, lanes.f64splat4(1.0)), lanes.f64eq4(v, lanes.f64splat4(4.0)))
    println("masks ${lanes.i64lane4(both, 2)} ${lanes.i64lane4(both, 3)} ${lanes.i64lane4(either, 0)} ${lanes.i64lane4(either, 3)} ${lanes.i64lane4(lanes.i64not4(either), 3)}")
    lo = lanes.f64min4(v, lanes.f64splat4(2.0))
    hi = lanes.f64max4(v, lanes.f64splat4(2.0))
    println("minmax ${lo.w} ${hi.x} le ${lanes.i64lane4(lanes.f64le4(v, lanes.f64splat4(2.0)), 1)} gt ${lanes.i64lane4(lanes.f64gt4(v, lanes.f64splat4(2.0)), 1)}")
    // min/max with a NaN or a tie: `b`, min2's rule.
    nanv = lanes.f64splat4(n)
    mn = lanes.f64min4(nanv, v)
    mz = lanes.f64min4(lanes.f64splat4(0.0), lanes.f64splat4(-0.0))
    println("minrule ${mn.x} ${mn.w} ${lanes.f64lane4(lanes.f64abs4(mz), 0)} ${1.0 / mz.x}")

    acc = lanes.f64splat4(1.0)
    acc += v
    acc *= 2.0
    acc -= 1.0
    acc /= 2.0
    neg = -acc
    inv = ~m
    q = m * 2
    rq = q % 3
    iv = lanes.i64x4(10, 20, 30, 40) + lanes.i64splat4(1)
    println("ops ${acc.x} ${acc.w} ${neg.w} ${lanes.f64sum4(clamp(neg))} ${lanes.f64sum4(clamp(acc))} ${inv.x} ${lanes.i64lane4(inv, 3)} ${lanes.i64lane4(q, 3)} ${lanes.i64lane4(rq, 3)} ${iv.x} ${iv.w} ${lanes.i64lane4(iv / 2, 3)}")

    v2 = v
    v2.x = 9.0
    v2.z += 1.0
    v2.w -= 0.5
    println("write ${v2.x} ${v2.y} ${v2.z} ${v2.w} sum ${lanes.f64sum4(v2)}")

    heap = make([]f64x4, 3)
    heap[0] = v
    heap[2] = lanes.f64splat4(1.5)
    scale(heap, lanes.f64splat4(2.0))
    println("heap ${lanes.f64sum4(heap[0])} ${lanes.f64sum4(heap[2])}")
    free(heap)

    buf = make([]float, 7)
    lanes.f64store4_slice(buf, 2, v)
    back = lanes.f64load4_slice(buf, 2)
    println("slice ${buf[1]} ${buf[2]} ${buf[5]} ${lanes.f64sum4(back)}")
    caught = false
    try {
        _x = lanes.f64load4_slice(buf, 4)   // needs elements 4..7, buf has 7
    } catch e {
        caught = true
    }
    println("bounds ${caught}")
    free(buf)

    // Bit for bit against scalar double code, on values whose products and
    // quotients round: the wide row is the scalar row in every lane.
    js = [0.1, 0.7, 1.3, 2.9]
    vs = [1.0 / 3.0, 0.2, 7.1, 1e-3]
    ms = [3.3, 0.9, 1.7, 11.0]
    bs = [0.05, 2.2, 0.333, 9.75]
    wide = row(lanes.f64x4(js[0], js[1], js[2], js[3]), lanes.f64x4(vs[0], vs[1], vs[2], vs[3]),
               lanes.f64x4(ms[0], ms[1], ms[2], ms[3]), lanes.f64x4(bs[0], bs[1], bs[2], bs[3]))
    same = 0
    k = 0
    while k < 4 {
        if lanes.f64lane4(wide, k) == row_scalar(js[k], vs[k], ms[k], bs[k]) { same = same + 1 }
        k = k + 1
    }
    println("scalar ${same} of 4")
}
AE

expected="lanes 1 2 3 4 xyzw 1 2 3 4
arith 1 7 sum 16 div 2
sqrt 1 2 3 4
abs 1.5 0 2.5 4 sum 8
nan true
select 0 0 3 4 mask 0 -1
any true all false none false every true
masks -1 0 -1 -1 0
minmax 2 2 le -1 gt 0
minrule 1 4 0 -inf
ops 1.5 4.5 -4.5 0 12 -1 0 -2 -2 11 41 20
write 9 2 4 3.5 sum 18.5
heap 20 12
slice 0 1 4 10
bounds true
scalar 4 of 4"

filter() { grep -v -E "^warning|^ *-->|^ *[0-9]* [|]|^ *[|]|^Type checking|^$"; }

# The last line compares the wide row with scalar code bit for bit, which
# holds because each float operation is rounded on its own (#4092). Before
# it, clang's default `-ffp-contract=on` made `(bias - j * v) * m + v / m`,
# one expression in the scalar row, two llvm.fmuladd calls, which -O2 folded
# fused on constants with no FMA in the target: lane 2 was one bit off on
# macOS clang. The wide row is separate operations, never contracted. Run at
# -O0 (`ae run`) and at -O2 (`ae build`), so the optimizing build is checked
# on every host, with no flag of the program's own.
mkdir -p "$tmp/base"
cp "$tmp/main.ae" "$tmp/base/main.ae"
out="$(cd "$tmp/base" && "$AE" run main.ae 2>&1 | tr -d '\r' | filter)"
if [ "$out" != "$expected" ]; then
    echo "  [FAIL] lane_wide_f64: unexpected results"
    printf 'got:\n%s\nwant:\n%s\n' "$out" "$expected" | sed 's/^/        /'
    fail=1
fi
if (cd "$tmp/base" && "$AE" build main.ae -o "$tmp/base/main" >"$tmp/base/build.log" 2>&1); then
    out_o2="$("$tmp/base/main" 2>&1 | tr -d '\r' | filter)"
    if [ "$out_o2" != "$expected" ]; then
        echo "  [FAIL] lane_wide_f64: the optimized build prints different results"
        printf 'got:\n%s\n' "$out_o2" | sed 's/^/        /'
        fail=1
    fi
else
    echo "  [FAIL] lane_wide_f64: the optimized build failed:"
    grep -m5 -iE "error" "$tmp/base/build.log" | sed 's/^/        /'
    fail=1
fi

# A lane type in a diagnostic is spelled as the source spells it: one name
# bound as f64x2 in one branch and f64x4 in another used to read "cannot
# bind 'x' as UNKNOWN: it is bound as UNKNOWN", for every lane type.
cat > "$tmp/rebind.ae" <<'AE'
import std.lanes

main() {
    k = 0
    while k < 2 {
        if k == 0 {
            x = lanes.splat2(1.0)
            println("${x.x}")
        } else {
            x = lanes.f64splat4(2.0)
            println("${x.x}")
        }
        k = k + 1
    }
}
AE
sed -e 's/lanes.splat2(1.0)/lanes.splat4(1.0)/; s/lanes.f64splat4(2.0)/lanes.splat8(2.0)/' "$tmp/rebind.ae" > "$tmp/rebind8.ae"
for pair in "rebind f64x4 f64x2" "rebind8 f32x8 f32x4"; do
    set -- $pair
    msg="$("$AETHERC" "$tmp/$1.ae" "$tmp/$1.c" 2>&1 | tr -d '\r')"
    if ! printf '%s\n' "$msg" | grep -qF "cannot bind 'x' as $2: it is bound as $3 in another branch"; then
        echo "  [FAIL] lane_wide_f64: the re-bind error does not name $2 and $3"
        printf '%s\n' "$msg" | grep -m2 "cannot bind" | sed 's/^/        /'
        fail=1
    fi
done

# 3b's module: a struct of f64x4, scalars and pointers across the copies.
mkdir -p "$tmp/tgt"
cat > "$tmp/tgt/wide64.ae" <<'AE'
import std.lanes

exports (solve, native)

// A joint row's three axes, four joints at a time.
struct RowW {
    jx: f64x4
    jy: f64x4
    jz: f64x4
}

row_load(p: ptr, at: long) -> RowW {
    return RowW { jx: lanes.f64load4(p, at), jy: lanes.f64load4(p, at + 4), jz: lanes.f64load4(p, at + 8) }
}

// Scalars and pointers in and out only: an f64x4 differs between copies.
solve(p: ptr, n: int) -> float {
    acc = lanes.f64splat4(0.0)
    i = 0
    while i < n {
        r = row_load(p, (i * 12) as long)
        acc = acc + lanes.f64sqrt4(r.jx * r.jx + r.jy * r.jy + r.jz * r.jz) / (r.jx - 0.5)
        i = i + 1
    }
    return lanes.f64sum4(acc)
}

native() -> bool { return lanes.native8() }
AE
cat > "$tmp/tgt/main.ae" <<'AE'
import std.lanes
import wide64
@target("avx2") import wide64 as w4
extern malloc(n: int) -> ptr
extern free(p: ptr)

main() {
    raw = malloc(8 * 48)
    buf = raw as float[]
    i = 0
    while i < 48 { buf[i] = ((i * 7) % 13) as float * 0.37 + 1.0 / 3.0; i = i + 1 }
    a = wide64.solve(raw, 4)
    println("plain native ${wide64.native()}")
    if lanes.cpu_has_avx2() {
        b = w4.solve(raw, 4)
        println("copy same ${a == b} native ${w4.native()}")
    } else {
        println("copy not run: no AVX2")
    }
    free(raw)
}
AE

case "$(uname -m 2>/dev/null)" in
    x86_64|amd64|AMD64)
        # 2. Instruction-level width checks on the generated C. Not under a
        # sanitizer sweep: there `gcc` is its wrapper (sanitizer_sweep.sh),
        # which instruments every compile, and instrumented code is not the
        # shape these read (ASan's checks on the by-value loads left the
        # kernel without sqrtpd). The value checks above and the runs below
        # still run instrumented.
        if [ -n "${AETHER_SANITIZER:-}" ]; then
            echo "  [SKIP] lane_wide_f64: instruction checks (gcc is the $AETHER_SANITIZER wrapper, which instruments the code read)"
        elif "$AETHERC" "$tmp/main.ae" "$tmp/out.c" >/dev/null 2>&1 && command -v gcc >/dev/null 2>&1; then
            if gcc -O2 -mavx2 -fwrapv -S -o "$tmp/out.s" $("$AE" cflags --cflags 2>/dev/null) "$tmp/out.c" 2>"$tmp/s.err"; then
                kern="$(sed -n '/^_\{0,1\}kernel:/,/ret/p' "$tmp/out.s")"
                for want in 'vmulpd.*%ymm' 'vsqrtpd.*%ymm'; do
                    if ! printf '%s\n' "$kern" | grep -qE "$want"; then
                        echo "  [FAIL] lane_wide_f64: with -mavx2 the kernel has no '$want' (not four-wide)"
                        printf '%s\n' "$kern" | head -20 | sed 's/^/        /'
                        fail=1
                    fi
                done
                sc="$(sed -n '/^_\{0,1\}scale:/,/ret/p' "$tmp/out.s")"
                if ! printf '%s\n' "$sc" | grep -qE 'vmulpd.*%ymm'; then
                    echo "  [FAIL] lane_wide_f64: with -mavx2, scale is not four-wide"
                    fail=1
                fi
                heap_moves="$(printf '%s\n' "$sc" | grep -E 'vmovapd[^;]*%ymm' | grep -vE '\(%(rsp|rbp)\)')"
                if [ -n "$heap_moves" ]; then
                    echo "  [FAIL] lane_wide_f64: with -mavx2, scale moves a slice element with vmovapd (faults on 16-byte-aligned heap)"
                    printf '%s\n' "$heap_moves" | head -3 | sed 's/^/        /'
                    fail=1
                fi
                if sed -n '/^_\{0,1\}row:/,/ret/p' "$tmp/out.s" | grep -qE 'vfn?m(add|sub)'; then
                    echo "  [FAIL] lane_wide_f64: with -mavx2 (no FMA) the row has a fused multiply-add"
                    fail=1
                fi
            else
                echo "  [FAIL] lane_wide_f64: the generated C did not compile with -mavx2:"
                head -5 "$tmp/s.err" | sed 's/^/        /'
                fail=1
            fi
            if gcc -O2 -fwrapv -S -o "$tmp/out_sse.s" $("$AE" cflags --cflags 2>/dev/null) "$tmp/out.c" 2>"$tmp/sse.err"; then
                kern="$(sed -n '/^_\{0,1\}kernel:/,/ret/p' "$tmp/out_sse.s")"
                if [ "$(printf '%s\n' "$kern" | grep -cE '[^v]sqrtpd|^[[:space:]]sqrtpd')" -lt 2 ]; then
                    echo "  [FAIL] lane_wide_f64: without -mavx2 the kernel is not two packed halves (sqrtpd)"
                    printf '%s\n' "$kern" | head -20 | sed 's/^/        /'
                    fail=1
                fi
                cl="$(sed -n '/^_\{0,1\}clamp:/,/ret/p' "$tmp/out_sse.s")"
                if ! printf '%s\n' "$cl" | grep -qE 'cmp[a-z]*pd'; then
                    echo "  [FAIL] lane_wide_f64: without -mavx2, clamp has no packed compare (cmp*pd)"
                    printf '%s\n' "$cl" | head -20 | sed 's/^/        /'
                    fail=1
                fi
                if printf '%s\n' "$cl" | grep -qE 'u?comisd'; then
                    echo "  [FAIL] lane_wide_f64: without -mavx2, clamp compares one lane at a time (comisd)"
                    fail=1
                fi
            else
                echo "  [FAIL] lane_wide_f64: the generated C did not compile without -mavx2:"
                head -5 "$tmp/sse.err" | sed 's/^/        /'
                fail=1
            fi
        fi

        # 3. The aether.toml route and the @target copy, where the CPU runs them.
        cat > "$tmp/probe.c" <<'C'
int main(void) {
    __builtin_cpu_init();
    if (!__builtin_cpu_supports("avx2")) return 1;
    return __builtin_cpu_supports("fma") ? 0 : 2;
}
C
        has_avx2=0
        has_fma=0
        if command -v gcc >/dev/null 2>&1 && gcc -o "$tmp/probe" "$tmp/probe.c" 2>/dev/null; then
            "$tmp/probe"
            case $? in 0) has_avx2=1; has_fma=1 ;; 2) has_avx2=1 ;; esac
        fi
        if [ "$has_avx2" -eq 1 ]; then
            # With FMA in the target the scalar row is where GCC would fuse
            # (its own default contracts there): the same bits all the same.
            wide_flags="-mavx2"
            [ "$has_fma" -eq 1 ] && wide_flags="-mavx2|-mavx2 -mfma"
            IFS='|'
            for cf in $wide_flags; do
                unset IFS
                rm -rf "$tmp/avx"
                mkdir -p "$tmp/avx"
                cp "$tmp/main.ae" "$tmp/avx/main.ae"
                printf '[package]\nname = "lane_wide_f64"\nversion = "0.1.0"\n\n[build]\ncflags = "%s"\n' "$cf" > "$tmp/avx/aether.toml"
                if (cd "$tmp/avx" && "$AE" build main.ae -o "$tmp/avx/main" >"$tmp/avx/build.log" 2>&1); then
                    out_avx="$("$tmp/avx/main" 2>&1 | tr -d '\r' | filter)"
                    if [ "$out_avx" != "$expected" ]; then
                        echo "  [FAIL] lane_wide_f64: the $cf build prints different results"
                        printf 'got:\n%s\n' "$out_avx" | sed 's/^/        /'
                        fail=1
                    fi
                else
                    echo "  [FAIL] lane_wide_f64: the [build] cflags = \"$cf\" build failed:"
                    grep -m5 -iE "error" "$tmp/avx/build.log" | sed 's/^/        /'
                    fail=1
                fi
            done
            unset IFS
            # The @target copy: same bits, AVX2 code (ae build optimizes, so
            # Win64 GCC compiles the copy's 256-bit locals too).
            native=true
            case "${AE_CC:-}" in *AETHER_GCC_COMPAT=0*) native=false ;; esac
            if (cd "$tmp/tgt" && "$AE" build main.ae -o "$tmp/tgt/main" >"$tmp/tgt/build.log" 2>&1); then
                out_t="$("$tmp/tgt/main" 2>&1 | tr -d '\r')"
                want_t="plain native false
copy same true native $native"
                if [ "$out_t" != "$want_t" ]; then
                    echo "  [FAIL] lane_wide_f64: the @target(\"avx2\") copy disagrees"
                    printf 'got:\n%s\nwant:\n%s\n' "$out_t" "$want_t" | sed 's/^/        /'
                    fail=1
                fi
            else
                echo "  [FAIL] lane_wide_f64: the @target(\"avx2\") program did not build:"
                grep -m8 -iE "error" "$tmp/tgt/build.log" | sed 's/^/        /'
                fail=1
            fi
        else
            echo "  [SKIP-AVX2] lane_wide_f64: this CPU has no AVX2; the -mavx2 and @target runs are skipped (the instruction checks above still ran)"
        fi
        # The @target copy's ymm code stays inside the copy.
        if command -v gcc >/dev/null 2>&1 && (cd "$tmp/tgt" && "$AETHERC" main.ae "$tmp/tgt.c" >/dev/null 2>&1); then
            if gcc -O2 -fwrapv -S -o "$tmp/tgt.s" $("$AE" cflags --cflags 2>/dev/null) "$tmp/tgt.c" 2>"$tmp/tgt.err"; then
                counts="$(awk '/^[A-Za-z_][A-Za-z0-9_.]*:/ && !/^L[A-Za-z_]*[0-9]/ { fn = $0 }
                               /ymm/ { if (fn ~ /__avx2/) copy++; else rest++ }
                               END { printf "%d %d", copy + 0, rest + 0 }' "$tmp/tgt.s")"
                if [ "${counts% *}" -eq 0 ]; then
                    echo "  [FAIL] lane_wide_f64: the @target copy has no ymm instruction"
                    fail=1
                fi
                if [ "${counts#* }" -ne 0 ]; then
                    echo "  [FAIL] lane_wide_f64: ${counts#* } ymm instructions outside the @target copy"
                    fail=1
                fi
            else
                echo "  [FAIL] lane_wide_f64: the @target program's C did not compile:"
                head -5 "$tmp/tgt.err" | sed 's/^/        /'
                fail=1
            fi
            # #3023: the copy's 256-bit double locals build at every level.
            # GCC on Win64 cannot compile them without optimization, so
            # there at -O0 the copy is plain code (native false) and still
            # computes the same bits.
            win_gcc=0
            case "$(uname -s 2>/dev/null)" in
                MINGW*|MSYS*|CYGWIN*)
                    gcc -dM -E - </dev/null 2>/dev/null | grep -q __clang__ || win_gcc=1 ;;
            esac
            for cf in "-O0" "-O2"; do
                copy_native=true
                case "$cf" in -O0) [ "$win_gcc" -eq 1 ] && copy_native=false ;; esac
                rm -f "$tmp/lvl" "$tmp/lvl.exe"
                if ! gcc $cf -fwrapv -o "$tmp/lvl" $("$AE" cflags --cflags 2>/dev/null) "$tmp/tgt.c" \
                        $("$AE" cflags --libs 2>/dev/null) >"$tmp/lvl.err" 2>&1; then
                    echo "  [FAIL] lane_wide_f64: the @target program's C did not build at $cf:"
                    grep -m3 -E "error|internal compiler" "$tmp/lvl.err" | sed 's/^/        /'
                    fail=1
                    continue
                fi
                [ "$has_avx2" -eq 1 ] || continue
                out_l="$("$tmp/lvl" 2>&1 | tr -d '\r')"
                want_l="plain native false
copy same true native $copy_native"
                if [ "$out_l" != "$want_l" ]; then
                    echo "  [FAIL] lane_wide_f64: the @target program gives wrong answers at $cf"
                    printf 'got:\n%s\nwant:\n%s\n' "$out_l" "$want_l" | sed 's/^/        /'
                    fail=1
                fi
            done
        fi
        ;;
esac

if [ "$fail" = 0 ]; then
    if [ -n "${AETHER_SANITIZER:-}" ]; then
        echo "  [PASS] lane_wide_f64: f64x4/i64x4 give exact results, the scalar bits, under $AETHER_SANITIZER (instruction checks skipped)"
    else
        echo "  [PASS] lane_wide_f64: f64x4/i64x4 give exact results, the scalar bits; four-wide (ymm) with -mavx2 and in an @target copy, packed halves without"
    fi
fi
exit $fail
