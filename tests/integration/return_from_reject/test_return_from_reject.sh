#!/bin/sh
# `return E from f` is refused wherever some call path could reach it with no
# call of f on it, or where its E is no result f could give: each case below
# must fail to compile, with the message that says which.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE_TMP="$(mktemp -d)"
trap 'rm -rf "$AE_TMP"' EXIT
cd "$AE_TMP" || exit 1

fail=0

# `f` returns through `g`; `k` calls `g`.
prelude='f(n: int) -> (int, string) { return g(n), "" }
g(n: int) -> int {
    if n == 1 { return 0, "e" from f }
    return n
}
k(n: int) -> int { return g(n) + 1 }'

# refuse NAME MESSAGE...: the program on stdin, after the prelude, is refused
# with every MESSAGE.
refuse() {
    name=$1
    shift
    { printf '%s\n' "$prelude"; cat; } > "$name.ae"
    out=$(AETHER_HOME="" "$ROOT/build/ae" build $flags "$name.ae" -o "$name.out" 2>&1)
    if [ $? -eq 0 ]; then
        echo "  [FAIL] $name: compiled"
        fail=1
        return
    fi
    for want in "$@"; do
        case "$out" in
            *"$want"*) ;;
            *)
                echo "  [FAIL] $name: no '$want' in:"
                echo "$out" | sed 's/^/    /'
                fail=1
                return ;;
        esac
    done
    echo "  [PASS] $name"
}
flags=""

refuse from_main "'g' returns from 'f' (from_main.ae:3), but this call is not inside a call of 'f'" \
    "call path: main -> k -> g" <<'EOF'
main() { println(k(2)) }
EOF

refuse closure "not inside a call of 'f'" "a closure may be called from anywhere" <<'EOF'
main() {
    c = |x: int| -> k(x)
    println(call(c, 2))
}
EOF

refuse return_in_closure "\`return ... from f\` in a closure" <<'EOF'
main() {
    c = |x: int| { return 0, "z" from f }
    call(c, 1)
}
EOF

refuse callback_block "not inside a call of 'f'" "call path: h -> g" <<'EOF'
each(c: fn) { call(c, 1) }
h() { each() callback { g(1) } }
main() { h() }
EOF

refuse fn_value "'g' is used as a value, and it returns from 'f'" <<'EOF'
apply(c: fn(int) -> int) -> int { return c(1) }
main() { println(apply(g)) }
EOF

refuse actor_handler "call path: A -> k -> g" "an actor's handler starts a call path" <<'EOF'
message Go { n: int }
actor A {
    state t = 0
    receive { Go(n) -> { t = k(n) } }
}
main() {
    a = spawn(A())
    a ! Go { n: 1 }
}
EOF

refuse defer_body "call path: h -> g" "a \`defer\` runs while a function is being left" <<'EOF'
h(n: int) -> int {
    defer g(1)
    return n
}
main() { println(h(1)) }
EOF

refuse contract "a guard or a contract is evaluated as" <<'EOF'
h(n: int) -> int requires g(n) > 0 { return n }
main() { println(h(1)) }
EOF

refuse c_callback "'cc' is a \`@c_callback\`, which C calls" <<'EOF'
@c_callback cc(n: int) -> int { return g(n) }
main() { a, b = f(1)
    println("${a}${b}") }
EOF

flags="--emit=lib"
refuse library_export "'g' is an export of this library, and it returns from 'f'" "name it 'g_'" <<'EOF'
h(n: int) -> int { return n }
EOF
flags=""

refuse no_such_function "'nothing' is no function of this module" <<'EOF'
h(n: int) -> int { return 0, "x" from nothing }
main() { println(h(1)) }
EOF

refuse cannot_fail "'z' returns int, which has no error to give" <<'EOF'
z(n: int) -> int { return h(n) }
h(n: int) -> int { return 0, "x" from z }
main() { println(z(1)) }
EOF

refuse empty_error "\`return ... from\` gives no error" <<'EOF'
h(n: int) -> int { return 0, "" from f }
main() { println(h(1)) }
EOF

refuse success_value "\`return ... from\` gives no error" <<'EOF'
z(n: int) -> int! { return h(n) }
h(n: int) -> int { return 4 from z }
main() { println(z(1)!) }
EOF

refuse wrong_type "value 1 here is string, not int" <<'EOF'
h(n: int) -> int { return "a", "x" from f }
main() { println(h(1)) }
EOF

refuse slice_value "\`return ... from\` gives a slice" <<'EOF'
z(n: int) -> (int[], string) { return h(n), "" }
h(n: int) -> int[] {
    s = make([]int, 3)
    return s, "x" from z
}
main() {
    a, b = z(1)
    println("${a.len}${b}")
}
EOF

# A module's export may not return past it, and a function returns from one of
# its own module only.
mkdir -p inner outer
printf 'exports (parse, step)\n' > inner/module.ae
cat >> inner/module.ae <<'EOF'
parse(n: int) -> (int, string) { return step(n), "" }
step(n: int) -> int {
    if n == 1 { return 0, "mod" from parse }
    return n
}
EOF
sed 's/exports (parse, step)/exports (parse)/' inner/module.ae > outer/module.ae
refuse module_export "'inner.step' is exported, and it returns from 'inner.parse'" <<'EOF'
import inner
main() {
    a, b = inner.parse(1)
    println("${a}${b}")
}
EOF
refuse other_module "'outer.parse' is another module's function" <<'EOF'
import outer
h(n: int) -> int { return 0, "x" from outer.parse }
main() { println(h(1)) }
EOF

# And what is fine: the same module, its step not exported; a `null` slice;
# `from` the function itself, a plain return with a warning.
cat > fine.ae <<'EOF'
import outer
z(n: int) -> (int[], string) { return h(n), "" }
h(n: int) -> int[] { return null, "none" from z }
own(n: int) -> (int, string) { return n, "own" from own }
main() {
    a, b = outer.parse(1)
    c, d = outer.parse(4)
    s, e = z(1)
    i, j = own(5)
    println("${a}${b} ${c}${d} ${s.len}${e} ${i}${j}")
}
EOF
out=$(AETHER_HOME="" "$ROOT/build/ae" run fine.ae 2>&1)
case "$out" in
    *"is a plain \`return\`"*"0mod 4 0none 5own"*) echo "  [PASS] fine" ;;
    *)
        echo "  [FAIL] fine:"
        echo "$out" | sed 's/^/    /'
        fail=1 ;;
esac

# `ae check` names what returns through each target.
out=$(AETHER_HOME="" "$ROOT/build/ae" check outer/module.ae 2>&1)
case "$out" in
    *"'parse' is returned from by: step"*) echo "  [PASS] check lists them" ;;
    *)
        echo "  [FAIL] check: $out"
        fail=1 ;;
esac

exit $fail
