#!/bin/sh
# `@inline` on a function definition (#3849).
#
# A small hot helper that GCC's heuristics leave out of line (aephysics'
# gather_bodies stayed a call at all 18 sites of its wide contact solver)
# could not be asked for inline: there was no annotation for it. `@inline`
# emits the function `static` with AETHER_ALWAYS_INLINE (`inline` plus
# always_inline under GCC and Clang, __forceinline under MSVC), prototype and
# definition alike, at every -O level. This checks:
#
#   1. The generated C: the macro, a module function and a trailing-underscore
#      one emitted `static AETHER_ALWAYS_INLINE`; a program function, which
#      keeps its external symbol, emitted as an always-inline body
#      (`<name>__aether_inline`) that its callers in the unit call, plus the
#      external definition under its own name, as is a @c_callback (whose
#      definition stays weak); stacking with @pure and @c_callback in either
#      order. Built at -O0 and -O2, no function calls any of them; a plain
#      function stays a call at -O0 (the check sees calls).
#   2. The program prints what it prints with every `@inline` taken out;
#      `export @inline` and `@inline export` are one function, in a module
#      and in the file being compiled, where neither is called at -O0 or
#      -O2; `__func__` and a contract's message name the function, with
#      @inline as without.
#   3. An effect tag stacked with @inline, in either order, is still checked.
#   4. Each case @inline cannot apply to is a compile error that says why,
#      an exported function of the file being compiled included.
#   5. A function marked @inline in a module imported at @target("avx2") is
#      inlined within that copy, the copy inlines the build's own @inline
#      helpers, and a call to it from outside the copy is refused.
#   6. An --emit=lib library keeps the export of an @inline function, one
#      written with `export` too: the library defines aether_<name>, a C
#      host links and calls it, and no call to it is left in the library.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
[ -f "$AE.exe" ] && AE="$AE.exe"
[ -f "$AETHERC.exe" ] && AETHERC="$AETHERC.exe"
CC_BIN="${CC:-cc}"
command -v "$CC_BIN" >/dev/null 2>&1 || CC_BIN=gcc
# The -O levels the call checks compile at. Under test-tsan the compiler is
# a wrapper that appends -O1 after the caller's flags (TSan wants an
# optimised build, tests/scripts/sanitizer_sweep.sh), so no -O0 build exists
# there: a plain function is inlined at "-O0" and the check that proves the
# call detector sees calls cannot hold. Those runs check -O2 (built -O1),
# where always_inline is checked the same way.
LEVELS="-O0 -O2"
[ "${AETHER_SANITIZER:-}" = tsan ] && LEVELS="-O2"

if [ ! -f "$AE" ] || [ ! -f "$AETHERC" ]; then
    echo "  [SKIP] inline_annotation: ae or aetherc not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
fail=0
export AETHER_HOME="$ROOT"
bad() { echo "  [FAIL] inline_annotation: $1"; fail=1; }

# A call from any function to `name` in an assembly file: `call name`,
# `call name@PLT`, `callq`, a tail `jmp`, or Mach-O's `_name` and arm64's
# `bl` / `b`.
calls_to() {   # <file.s> <name>
    grep -Eq "^[[:space:]]+(callq?|jmpq?|bl|b)[[:space:]]+_?$2(@PLT)?[[:space:]]*\$" "$1"
}

# ---- 1. generated C and the calls left at -O0 and -O2 ----
mkdir -p "$tmp/gen"
cat > "$tmp/gen/mathx.ae" <<'AE'
exports (dot, use_dot, sum2)

@inline
dot(ax: float, ay: float, bx: float, by: float) -> float {
    return ax * bx + ay * by
}

// A slice the body indexes: a checked body and an unchecked view (#3029).
@inline
sum2(xs: int[]) -> int {
    return xs[0] + xs[1]
}

use_dot(x: float) -> float {
    return dot(x, x, 1.0, 2.0)
}
AE
cat > "$tmp/gen/main.ae" <<'AE'
import mathx

@inline
helper(x: int) -> int {
    return x * 3 + 1
}

@inline
local_(x: int) -> int {
    return x - 1
}

@inline @pure
sq(x: int) -> int {
    return x * x
}

@pure @inline
cube(x: int) -> int {
    return x * sq(x)
}

@inline
@c_callback("my_tick")
tick(x: int) -> int {
    return x + 7
}

@c_callback
@inline
tock(x: int) -> int {
    return x + 9
}

plain(x: int) -> int {
    return x * 3 + 1
}

main() {
    s = 0
    i = 0
    while i < 10 {
        s = s + helper(i) + local_(i) + cube(i) + tick(i) + tock(i)
        i = i + 1
    }
    int[2] two = [3, 4]
    println("${s} ${plain(4)} ${helper(4)} ${mathx.dot(1.0, 2.0, 3.0, 4.0)} ${mathx.use_dot(2.0)} ${mathx.sum2(two)}")
}
AE
if ! (cd "$tmp/gen" && "$AETHERC" main.ae "$tmp/gen/out.c" >"$tmp/gen/c.log" 2>&1); then
    bad "aetherc failed on the @inline program:"
    head -8 "$tmp/gen/c.log" | sed 's/^/        /'
else
    c="$tmp/gen/out.c"
    grep -q "define AETHER_ALWAYS_INLINE inline __attribute__((always_inline))" "$c" ||
        bad "no AETHER_ALWAYS_INLINE for GCC and Clang (inline + always_inline)"
    grep -q "define AETHER_ALWAYS_INLINE __forceinline" "$c" ||
        bad "no AETHER_ALWAYS_INLINE for MSVC (__forceinline)"
    for fn in mathx_dot local_ mathx_sum2; do
        n=$(grep -c "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED [A-Za-z0-9_]* $fn(" "$c")
        [ "$n" = "2" ] || bad "$fn should be static AETHER_ALWAYS_INLINE in prototype and definition (found $n)"
    done
    grep -q "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED [A-Za-z0-9_]* mathx_sum2__aether_view(" "$c" ||
        bad "the unchecked view of an @inline function should be always-inline too"
    # Program functions keep their external symbol: an always-inline body
    # and an external definition under the function's own name calling it.
    for fn in helper sq cube; do
        n=$(grep -c "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED int ${fn}__aether_inline(" "$c")
        [ "$n" = "2" ] || bad "$fn's body should be a static AETHER_ALWAYS_INLINE ${fn}__aether_inline, prototype and definition (found $n)"
        grep -q "^int $fn(int _ae_arg0) {" "$c" ||
            bad "$fn lost its external definition under its own name"
        grep -q "return ${fn}__aether_inline(_ae_arg0);" "$c" ||
            bad "$fn's external definition does not call its inline body"
    done
    # A @c_callback keeps its weak external symbol, the one it binds.
    for sym in my_tick tock; do
        n=$(grep -c "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED int ${sym}__aether_inline(" "$c")
        [ "$n" = "2" ] || bad "the @c_callback $sym's body should be static AETHER_ALWAYS_INLINE (found $n)"
        grep -q "^AETHER_WEAK_DEF int $sym(int _ae_arg0) {" "$c" ||
            bad "the @c_callback $sym lost its weak external definition"
    done
    grep -q "AETHER_ALWAYS_INLINE.* plain(" "$c" && bad "a function without @inline became always-inline"
    grep -q "static.* plain(" "$c" && bad "a program function without @inline became static"
    for lvl in $LEVELS; do
        s="$tmp/gen/out$lvl.s"
        if ! "$CC_BIN" $lvl -fwrapv -S -o "$s" $("$AE" cflags --cflags 2>/dev/null) "$c" 2>"$tmp/gen/s.err"; then
            bad "the generated C did not compile at $lvl:"
            head -5 "$tmp/gen/s.err" | sed 's/^/        /'
            continue
        fi
        for fn in mathx_dot mathx_sum2 mathx_sum2__aether_view local_ sq sq__aether_inline cube cube__aether_inline helper helper__aether_inline \
                  my_tick my_tick__aether_inline tock tock__aether_inline; do
            calls_to "$s" "$fn" && bad "$fn is still called at $lvl"
        done
        if [ "$lvl" = "-O0" ] && ! calls_to "$s" plain; then
            bad "the plain function is not a call at -O0: the call check sees nothing"
        fi
    done
fi

# ---- 2. the same output with every @inline taken out ----
mkdir -p "$tmp/gen_plain"
for f in mathx.ae main.ae; do
    grep -v "^@inline\$" "$tmp/gen/$f" | sed 's/^@inline @pure$/@pure/; s/^@pure @inline$/@pure/' > "$tmp/gen_plain/$f"
done
with="$(cd "$tmp/gen" && "$AE" run main.ae 2>&1 | tr -d '\r' | tail -1)"
without="$(cd "$tmp/gen_plain" && "$AE" run main.ae 2>&1 | tr -d '\r' | tail -1)"
case "$with" in
    "2455 13 13 "*) ;;
    *) bad "the @inline program printed '$with'" ;;
esac
[ "$with" = "$without" ] || bad "the program printed '$with' with @inline and '$without' without"

# ---- 2b. `export @inline` marks the function as `@inline export` does ----
mkdir -p "$tmp/ord"
cat > "$tmp/ord/ordm.ae" <<'AE'
export @inline first(x: int) -> int {
    return x + 1
}

@inline export second(x: int) -> int {
    return x * 2
}
AE
cat > "$tmp/ord/main.ae" <<'AE'
import ordm

main() {
    println("${ordm.first(4)} ${ordm.second(4)}")
}
AE
if ! (cd "$tmp/ord" && "$AETHERC" main.ae "$tmp/ord/out.c" >"$tmp/ord/c.log" 2>&1); then
    bad "aetherc refused \`export @inline\` or \`@inline export\`:"
    head -5 "$tmp/ord/c.log" | sed 's/^/        /'
else
    for fn in ordm_first ordm_second; do
        n=$(grep -c "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED [A-Za-z0-9_]* $fn(" "$tmp/ord/out.c")
        [ "$n" = "2" ] || bad "$fn should be always-inline whichever side of export @inline stands (found $n)"
    done
    got="$(cd "$tmp/ord" && "$AE" run main.ae 2>&1 | tr -d '\r' | tail -1)"
    [ "$got" = "5 8" ] || bad "the export @inline program printed '$got'"
fi

# ---- 2c. a function's name, as __func__ and in a contract's message ----
# A program function's body is emitted under a C name of its own
# (`<name>__aether_inline`); what the program prints names the function.
mkdir -p "$tmp/fname" "$tmp/fname_plain"
cat > "$tmp/fname/namem.ae" <<'AE'
exports (who)

@inline
who() -> string {
    return __func__
}
AE
cat > "$tmp/fname/main.ae" <<'AE'
import namem

@inline
helper() -> string {
    return __func__
}

@inline
guard(n: int) -> int requires n > 0 {
    return n
}

main() {
    println("${helper()} ${namem.who()} ${guard(1)}")
    k = 0
    i = 0
    while i < 2 {
        k = k - 1
        i = i + 1
    }
    println("${guard(k)}")
}
AE
for f in namem.ae main.ae; do
    grep -v "^@inline\$" "$tmp/fname/$f" > "$tmp/fname_plain/$f"
done
fname_run() {   # <dir>: the name line and the contract's message
    (cd "$1" && "$AE" run main.ae 2>&1) | tr -d '\r' | grep -E "^helper |^[a-z_]+__aether_inline |violation"
}
with="$(fname_run "$tmp/fname")"
without="$(fname_run "$tmp/fname_plain")"
case "$with" in
    "helper namem_who 1"*"precondition_violation: n > 0 in guard"*) ;;
    *) bad "__func__ or a contract's message did not name the @inline function: '$with'" ;;
esac
[ "$with" = "$without" ] || bad "a function's name printed '$with' with @inline and '$without' without"

# ---- 2d. `export @inline` in the file being compiled ----
# The entry file's `export` wrappers are taken off before the checker runs
# (#2699), so an exported @inline function there is checked and inlined as
# any other, whichever side of `export` @inline stands.
mkdir -p "$tmp/entry"
cat > "$tmp/entry/main.ae" <<'AE'
export @inline hot(x: int) -> int {
    return x * 3 + 1
}

@inline export warm(x: int) -> int {
    return x + 5
}

main() {
    println("${hot(4)} ${warm(4)}")
}
AE
if ! (cd "$tmp/entry" && "$AETHERC" main.ae "$tmp/entry/out.c" >"$tmp/entry/c.log" 2>&1); then
    bad "aetherc refused \`export @inline\` in the entry file:"
    head -5 "$tmp/entry/c.log" | sed 's/^/        /'
else
    for fn in hot warm; do
        n=$(grep -c "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED int ${fn}__aether_inline(" "$tmp/entry/out.c")
        [ "$n" = "2" ] || bad "the entry file's exported $fn should have an always-inline body (found $n)"
        grep -q "^int $fn(int _ae_arg0) {" "$tmp/entry/out.c" || bad "the entry file's exported $fn lost its external definition"
    done
    for lvl in $LEVELS; do
        s="$tmp/entry/out$lvl.s"
        if ! "$CC_BIN" $lvl -fwrapv -S -o "$s" $("$AE" cflags --cflags 2>/dev/null) "$tmp/entry/out.c" 2>"$tmp/entry/s.err"; then
            bad "the entry file's export @inline C did not compile at $lvl:"
            head -5 "$tmp/entry/s.err" | sed 's/^/        /'
            continue
        fi
        for fn in hot hot__aether_inline warm warm__aether_inline; do
            calls_to "$s" "$fn" && bad "the entry file's exported $fn is still called from main at $lvl"
        done
    done
    got="$(cd "$tmp/entry" && "$AE" run main.ae 2>&1 | tr -d '\r' | tail -1)"
    [ "$got" = "13 9" ] || bad "the entry file's export @inline program printed '$got'"
fi

# ---- 3 and 4. compile errors ----
expect_error() {   # <case> <message substring>
    if (cd "$tmp/$1" && "$AE" build main.ae -o "$tmp/$1/main" >"$tmp/$1/build.log" 2>&1); then
        bad "$1 built, want an error naming '$2'"
    elif ! grep -qF -- "$2" "$tmp/$1/build.log"; then
        bad "$1 failed without naming '$2':"
        grep -m5 -iE "error" "$tmp/$1/build.log" | sed 's/^/        /'
    fi
}
case_src() {   # <case>, source on stdin
    mkdir -p "$tmp/$1"
    cat > "$tmp/$1/main.ae"
}

case_src effect_first <<'AE'
import std.file
@no_fs @inline
peek(p: string) -> bool { return file.exists(p) }
main() { println("${peek("x")}") }
AE
expect_error effect_first "is declared \`@no_fs\`"
case_src effect_last <<'AE'
import std.file
@inline @no_fs
peek(p: string) -> bool { return file.exists(p) }
main() { println("${peek("x")}") }
AE
expect_error effect_last "is declared \`@no_fs\`"

case_src recursive <<'AE'
@inline
fact(n: int) -> int {
    if n <= 1 { return 1 }
    return n * fact(n - 1)
}
main() { println("${fact(5)}") }
AE
expect_error recursive "@inline function 'fact' calls itself"
case_src cycle <<'AE'
@inline
ping(n: int) -> int {
    if n <= 0 { return 0 }
    return pong(n - 1) + 1
}
@inline
pong(n: int) -> int {
    if n <= 0 { return 0 }
    return ping(n - 1) + 1
}
main() { println("${ping(5)}") }
AE
expect_error cycle "reaches itself through @inline calls: ping -> pong -> ping"
case_src extern <<'AE'
@inline
extern abs(x: int) -> int
main() { println("${abs(-1)}") }
AE
expect_error extern "@inline applies to a function Aether defines, not an extern"
case_src at_extern <<'AE'
@inline @extern("abs") my_abs(x: int) -> int
main() { println("${my_abs(-1)}") }
AE
expect_error at_extern "@inline applies to a function Aether defines, not an extern"
case_src actor <<'AE'
message Ping { by: int }
@inline
actor Counter {
    state n = 0
    receive { Ping(by) -> { n = n + by } }
}
main() { println("x") }
AE
expect_error actor "@inline applies to a function definition, not an actor"
case_src handler <<'AE'
message Ping { by: int }
actor Counter {
    state n = 0
    @inline
    receive { Ping(by) -> { n = n + by } }
}
main() { println("x") }
AE
expect_error handler "@inline goes on a function definition at the top level or in a module"
case_src builder <<'AE'
@inline
builder setup(name: string) {
    println(name)
}
main() { setup("x") }
AE
expect_error builder "@inline does not apply to a builder function"
case_src main_fn <<'AE'
@inline
main() { println("x") }
AE
expect_error main_fn "@inline on main"
case_src clauses <<'AE'
@inline
pick(0) -> 10
pick(n) -> n
main() { println("${pick(0)} ${pick(3)}") }
AE
expect_error clauses "'pick' is written as several clauses"
case_src variadic <<'AE'
@inline
count_args(n: int, ...) -> int { return n }
main() { println("${count_args(1, 2)}") }
AE
expect_error variadic "@inline function 'count_args' takes a variable argument list"
case_src try_body <<'AE'
@inline
guarded(x: int) -> int {
    try {
        if x < 0 { panic("negative") }
    } catch e {
        return 0
    }
    return x
}
main() { println("${guarded(3)}") }
AE
expect_error try_body "@inline function 'guarded' holds a \`try\`"
# The same refusals on an exported function of the entry file, either order:
# Aether's message, not a C compiler's on the generated code.
case_src export_try <<'AE'
export @inline guarded(x: int) -> int {
    try {
        if x < 0 { panic("negative") }
    } catch e {
        return 0
    }
    return x
}
main() { println("${guarded(3)}") }
AE
expect_error export_try "@inline function 'guarded' holds a \`try\`"
case_src export_variadic <<'AE'
@inline export count_args(n: int, ...) -> int { return n }
main() { println("${count_args(1, 2)}") }
AE
expect_error export_variadic "@inline function 'count_args' takes a variable argument list"

# ---- 5. @target("avx2") ----
x86=0
case "$(uname -m 2>/dev/null)" in x86_64|amd64|i686|i386) x86=1 ;; esac
mkdir -p "$tmp/tgt"
cat > "$tmp/tgt/util.ae" <<'AE'
exports (scale)
@inline
scale(x: float) -> float { return x * 0.5 }
AE
cat > "$tmp/tgt/wide.ae" <<'AE'
import std.lanes
import util
exports (run, h, bias)

@inline
h(p: ptr, at: long) -> f32x8 {
    return lanes.load8(p, at) * lanes.load8(p, at) + lanes.splat8(1.0)
}

@inline
bias(x: float) -> float {
    return x + 1.0
}

run(p: ptr, n: int) -> float {
    acc = lanes.splat8(0.0)
    i = 0
    while i < n {
        acc = acc + h(p, (i * 8) as long)
        i = i + 1
    }
    return bias(util.scale(lanes.sum8(acc) as float))
}
AE
cat > "$tmp/tgt/main.ae" <<'AE'
import std.lanes
import wide
@target("avx2") import wide as w8
extern malloc(n: int) -> ptr
extern free(p: ptr)

main() {
    raw = malloc(4 * 64)
    buf = raw as f32[]
    i = 0
    while i < 64 { buf[i] = ((i * 7) % 13) as f32 * 0.25; i = i + 1 }
    a = wide.run(raw, 8)
    if lanes.cpu_has_avx2() {
        println("same ${a == w8.run(raw, 8)}")
    } else {
        println("same true")
    }
    free(raw)
}
AE
if ! (cd "$tmp/tgt" && "$AE" build main.ae -o "$tmp/tgt/main" >"$tmp/tgt/build.log" 2>&1); then
    bad "the @target program with @inline helpers did not build:"
    grep -m8 -iE "error" "$tmp/tgt/build.log" | sed 's/^/        /'
else
    got="$("$tmp/tgt/main" 2>&1 | tr -d '\r')"
    [ "$got" = "same true" ] || bad "the @target copy and the build's own disagree: '$got'"
fi
if [ "$x86" -eq 1 ] && (cd "$tmp/tgt" && "$AETHERC" main.ae "$tmp/tgt/out.c" >/dev/null 2>&1); then
    n=$(grep -c "^static AETHER_ALWAYS_INLINE AETHER_MAYBE_UNUSED [A-Za-z0-9_]* wide__avx2_h(" "$tmp/tgt/out.c")
    [ "$n" = "2" ] || bad "the @target copy's h should be static AETHER_ALWAYS_INLINE (found $n)"
    if "$CC_BIN" -O2 -fwrapv -S -o "$tmp/tgt/out.s" $("$AE" cflags --cflags 2>/dev/null) "$tmp/tgt/out.c" 2>"$tmp/tgt/s.err"; then
        for fn in wide__avx2_h wide__avx2_bias wide_h wide_bias util_scale; do
            calls_to "$tmp/tgt/out.s" "$fn" && bad "$fn is still called at -O2 (from its own copy or from the AVX2 copy)"
        done
    else
        bad "the @target program's C did not compile at -O2:"
        head -5 "$tmp/tgt/s.err" | sed 's/^/        /'
    fi
fi
mkdir -p "$tmp/tgt_cross"
cp "$tmp/tgt/util.ae" "$tmp/tgt/wide.ae" "$tmp/tgt_cross/"
cat > "$tmp/tgt_cross/main.ae" <<'AE'
import std.lanes
import wide
@target("avx2") import wide as w8
extern malloc(n: int) -> ptr

main() {
    raw = malloc(4 * 64)
    println("${w8.bias(1.0)} ${wide.run(raw, 1)}")
}
AE
expect_error tgt_cross "'bias' is @inline in a module imported at @target(\"avx2\") and is called from outside that copy"

# ---- 6. --emit=lib keeps the export ----
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT) SO_EXT=".dll"; EXE=".exe" ;;
    Darwin) SO_EXT=".dylib"; EXE="" ;;
    *) SO_EXT=".so"; EXE="" ;;
esac
mkdir -p "$tmp/lib"
cat > "$tmp/lib/calc.ae" <<'AE'
@inline
twice(n: int) -> int {
    return n * 2
}

quad(n: int) -> int {
    return twice(twice(n))
}

// Written as an export, either order (#2699 takes the wrapper off).
export @inline thrice(n: int) -> int {
    return n * 3
}

@inline export sixfold(n: int) -> int {
    return twice(thrice(n))
}
AE
cat > "$tmp/lib/host.c" <<'C'
#include <stdio.h>
#include <stdint.h>
int32_t aether_twice(int32_t n);
int32_t aether_quad(int32_t n);
int32_t aether_thrice(int32_t n);
int32_t aether_sixfold(int32_t n);
int main(void) {
    printf("OK %d %d %d %d\n", (int)aether_twice(3), (int)aether_quad(3),
           (int)aether_thrice(3), (int)aether_sixfold(3));
    return 0;
}
C
if ! (cd "$tmp/lib" && "$AETHERC" --emit=lib calc.ae "$tmp/lib/calc.c" >c.log 2>&1); then
    bad "aetherc --emit=lib of the @inline exports failed:"
    head -5 "$tmp/lib/c.log" | sed 's/^/        /'
else
    for lvl in $LEVELS; do
        s="$tmp/lib/calc$lvl.s"
        if ! "$CC_BIN" $lvl -fwrapv -S -o "$s" $("$AE" cflags --cflags 2>/dev/null) "$tmp/lib/calc.c" 2>"$tmp/lib/s.err"; then
            bad "the library's C did not compile at $lvl:"
            head -5 "$tmp/lib/s.err" | sed 's/^/        /'
            continue
        fi
        for fn in twice twice__aether_inline thrice thrice__aether_inline sixfold sixfold__aether_inline; do
            calls_to "$s" "$fn" && bad "the library still calls $fn at $lvl"
        done
    done
fi
if ! (cd "$tmp/lib" && "$AE" build --emit=lib calc.ae -o "libcalc$SO_EXT" >build.log 2>&1); then
    bad "ae build --emit=lib of an @inline function failed:"
    head -8 "$tmp/lib/build.log" | sed 's/^/        /'
else
    if command -v nm >/dev/null 2>&1; then
        for fn in twice thrice sixfold; do
            nm "$tmp/lib/libcalc$SO_EXT" 2>/dev/null | grep -Eq " T _?aether_$fn\$" ||
                bad "the library does not define aether_$fn"
        done
    fi
    if ! (cd "$tmp/lib" && "$CC_BIN" host.c "./libcalc$SO_EXT" -Wl,-rpath,"$tmp/lib" -o "host$EXE" >cc.log 2>&1); then
        bad "a C host does not link against the @inline export:"
        head -5 "$tmp/lib/cc.log" | sed 's/^/        /'
    else
        got="$(cd "$tmp/lib" && "./host$EXE" 2>&1 | tr -d '\r')"
        [ "$got" = "OK 6 12 9 18" ] || bad "the host called the @inline exports and got '$got'"
    fi
fi

if [ "$fail" = 0 ]; then
    echo "  [PASS] inline_annotation: @inline emits always-inline C, stacks with effect tags, refuses what it cannot inline, keeps exports"
fi
exit $fail
