#!/bin/sh
# #4274: a module's own function named as a builtin (`release`, `sleep`) is
# the one its calls reach, whether the module is imported, checked or run as
# the file, or built as a library. As the file it was the builtin's call:
# `ae check` refused `release(&h)`, and a library's own `ref_free(h)` was C's
# free(). An `@extern` bound under such a name was the builtin's too. A
# library publishes the function as `aether_<name>`, as it was written.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"
AETHERC="$ROOT/build/aetherc"
NAME=module_own_builtin_name

if [ ! -x "$AETHERC" ] && [ ! -x "$AETHERC.exe" ]; then
    echo "  [SKIP] $NAME: $AETHERC not built"
    exit 0
fi

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp" || true' EXIT
export AETHER_HOME="$ROOT" AETHER_CACHE_DIR="$tmp/cache"
export AETHER_LIB_DIR="$tmp/lib"
mkdir -p "$tmp/lib/owns" "$tmp/lib/select"
fail=0

bad() {
    echo "  [FAIL] $NAME: $1"
    printf '%s\n' "$2" | head -8 | sed 's/^/        /'
    fail=1
}

# Every builtin the compiler lowers by name, as the module's own.
one="isolate consume release call select force lazy typeof is_type convert_type
char_at ref ref_get ref_free box_closure unbox_closure release_closure println
print_char exit sleep free getenv wait_for_idle builder_context builder_depth
thunk_free string_free string_release string_seq_free sandbox_push"
two="str_eq ref_set spawn_sandboxed"
none="read_char raw_mode cooked_mode clock_ns sandbox_install sandbox_uninstall sandbox_pop"
{
    printf 'exports (go)\n\nstruct Held {\n    n: int\n}\n\nvar hits = 0\n\n'
    for n in $one; do printf '%s(h: *Held) {\n    hits = hits + h.n\n}\n\n' "$n"; done
    for n in $two; do printf '%s(h: *Held, k: int) -> int {\n    return h.n + k\n}\n\n' "$n"; done
    for n in $none; do printf '%s() -> int {\n    return 100\n}\n\n' "$n"; done
    printf 'go() {\n    h = Held { n: 1 }\n'
    for n in $one; do printf '    %s(&h)\n' "$n"; done
    for n in $two; do printf '    hits = hits + %s(&h, 10)\n' "$n"; done
    for n in $none; do printf '    hits = hits + %s()\n' "$n"; done
    printf '    print("${hits}\\n")\n}\n'
} > "$tmp/lib/owns/module.ae"
printf 'import owns\n\nmain() {\n    owns.go()\n}\n' > "$tmp/uses.ae"
{ cat "$tmp/lib/owns/module.ae"; printf '\nmain() {\n    go()\n}\n'; } > "$tmp/itself.ae"

out="$("$AE" run "$tmp/uses.ae" 2>&1)"
[ "$out" = 764 ] || bad "an imported module's own functions were not all called (want 764)" "$out"
out="$("$AE" run "$tmp/itself.ae" 2>&1)"
[ "$out" = 764 ] || bad "a module run as the file did not call its own functions (want 764)" "$out"
out="$("$AE" check "$tmp/lib/owns/module.ae" 2>&1)" || bad "ae check refused the module" "$out"

# The shapes a call and a name take: a default left out, recursion, the
# module's own name before the dot, a function value, a local of the name, a
# namespace of the name, and the builtin `free` of a slice.
printf 'exports (K)\n\nconst K = 5\n' > "$tmp/lib/select/module.ae"
cat > "$tmp/edge.ae" <<'AE'
import select

exports (go, release)

struct Held {
    n: int
}

release(h: *Held, by: int = 2) -> int {
    if h.n <= 0 {
        return 0
    }
    h.n = h.n - by
    return 1 + release(h)
}

select(n: int) -> int {
    return n + select.K
}

free(h: *Held) {
    println("free ${h.n}")
}

apply(f: fn(int) -> int, n: int) -> int {
    return f(n)
}

go() {
    h = Held { n: 6 }
    k = Held { n: 4 }
    println("${release(&h)} ${edge.release(&k)} ${select(1)} ${apply(select, 2)}")
    free(&h)
    xs = make([]int, 3)
    free(xs)
    sleep = |n: int| { return n * 2 }
    println("${sleep(21)}")
    inner = |n: int| { return select(n) }
    println("${inner(10)}")
}

main() {
    go()
}
AE
out="$("$AE" run "$tmp/edge.ae" 2>&1 | tr -d '\r')"
[ "$out" = "3 2 6 7
free 0
42
15" ] || bad "a call of a module's own function went elsewhere" "$out"

# A program's `@extern` under a builtin's name is the C function it binds.
cat > "$tmp/bound.ae" <<'AE'
@extern("abs") getenv(n: int) -> int
@extern("abs") sleep(n: int) -> int

main() {
    println("${getenv(-5)} ${sleep(-3)}")
}
AE
out="$("$AE" run "$tmp/bound.ae" 2>&1 | tr -d '\r')"
[ "$out" = "5 3" ] || bad "an @extern bound as a builtin's name was not called" "$out"

# A plain program's function of such a name is refused, as before.
printf 'release(n: int) {\n    println("${n}")\n}\n\nmain() {\n    release(1)\n}\n' > "$tmp/plain.ae"
out="$("$AE" check "$tmp/plain.ae" 2>&1)"
case "$out" in
    *"'release' is a builtin function and cannot be redefined"*) ;;
    *) bad "a program's own release was not refused" "$out" ;;
esac

# A library publishes each under the name it was written with, and calls it.
cat > "$tmp/pub.ae" <<'AE'
exports (free, sleep, total)

free(n: int) -> int {
    return n + 1
}

sleep(n: int) -> int {
    return n + 2
}

total() -> int {
    return free(10) + sleep(20)
}
AE
if out="$("$AETHERC" --emit=lib "$tmp/pub.ae" "$tmp/pub.c" 2>&1)"; then
    for n in free sleep total; do
        grep -q "^int32_t aether_$n(" "$tmp/pub.c" || bad "the library has no aether_$n" "$(grep '^int32_t aether_' "$tmp/pub.c")"
    done
    grep -q "aether_sleep_ms(20)" "$tmp/pub.c" && bad "the library's own sleep call is the builtin's" ""
else
    bad "the library did not compile" "$out"
fi
out="$("$AETHERC" --list-functions "$tmp/pub.ae" "$tmp/none.c" 2>&1 | tr -d '\r' | cut -d'|' -f1 | tr '\n' ' ')"
[ "$out" = "free sleep total " ] || bad "--list-functions does not give the written names" "$out"

# An object exports the C function asked for, by its written name.
if out="$("$AETHERC" --obj-exports=release "$tmp/edge.ae" "$tmp/obj.c" 2>&1)"; then
    grep -q "^int release(Held\*" "$tmp/obj.c" ||
        bad "--obj-exports=release has no C function release" "$(grep 'release(' "$tmp/obj.c")"
else
    bad "--obj-exports=release was refused" "$out"
fi

[ "$fail" -eq 0 ] && echo "  [PASS] $NAME: a module's own functions named as builtins are called and published as written"
exit "$fail"
