#!/bin/sh
# Test that `hide` and `seal except` directives correctly REJECT code that
# tries to reach a name they've blocked. Each case writes a tiny .ae file
# that should fail to compile, then asserts the compiler exited non-zero.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
# A directory of its own, not fixed /tmp paths: two sweeps at once (two
# checkouts, or parallel agents) overwrote each other's files (#2770).
AE_TMP="$(mktemp -d)"
trap 'rm -rf "$AE_TMP"' EXIT

pass=0
fail=0

run_reject() {
    case_name="$1"
    src_file="$2"
    if AETHER_HOME="" "$ROOT/build/ae" build "$src_file" -o $AE_TMP/ae_hide_out 2>/dev/null; then
        echo "  [FAIL] $case_name should have been rejected"
        fail=$((fail + 1))
    else
        echo "  [PASS] $case_name correctly rejected"
        pass=$((pass + 1))
    fi
}

# Rejected, and for the hide: the diagnostic names the hidden name, so a
# compiler that cannot parse the case does not pass it.
run_reject_hidden() {
    case_name="$1"
    src_file="$2"
    if AETHER_HOME="" "$ROOT/build/ae" build "$src_file" -o $AE_TMP/ae_hide_out > $AE_TMP/ae_hide_log 2>&1; then
        echo "  [FAIL] $case_name should have been rejected"
        fail=$((fail + 1))
    elif grep -q "is hidden in this scope" $AE_TMP/ae_hide_log; then
        echo "  [PASS] $case_name correctly rejected as hidden"
        pass=$((pass + 1))
    else
        echo "  [FAIL] $case_name was rejected, but not as hidden:"
        sed 's/^/      /' $AE_TMP/ae_hide_log | head -5
        fail=$((fail + 1))
    fi
}

run_accept() {
    case_name="$1"
    src_file="$2"
    if AETHER_HOME="" "$ROOT/build/ae" build "$src_file" -o $AE_TMP/ae_hide_out 2>/dev/null; then
        echo "  [PASS] $case_name correctly accepted"
        pass=$((pass + 1))
    else
        echo "  [FAIL] $case_name should have been accepted"
        fail=$((fail + 1))
    fi
}

# Accepted, and the program prints what it should: a binding the compiler
# admits must also be the binding the generated code uses.
run_accept_output() {
    case_name="$1"
    src_file="$2"
    want="$3"
    if ! AETHER_HOME="" "$ROOT/build/ae" build "$src_file" -o $AE_TMP/ae_hide_out > $AE_TMP/ae_hide_log 2>&1; then
        echo "  [FAIL] $case_name should have been accepted:"
        grep error $AE_TMP/ae_hide_log | sed 's/^/      /' | head -5
        fail=$((fail + 1))
        return
    fi
    got="$($AE_TMP/ae_hide_out | tr '\n' ' ')"
    if [ "$got" = "$want" ]; then
        echo "  [PASS] $case_name correctly accepted"
        pass=$((pass + 1))
    else
        echo "  [FAIL] $case_name printed '$got', expected '$want'"
        fail=$((fail + 1))
    fi
}

# Rejected, with a diagnostic that names what the source wrote.
run_reject_message() {
    case_name="$1"
    src_file="$2"
    want="$3"
    if AETHER_HOME="" "$ROOT/build/ae" build "$src_file" -o $AE_TMP/ae_hide_out > $AE_TMP/ae_hide_log 2>&1; then
        echo "  [FAIL] $case_name should have been rejected"
        fail=$((fail + 1))
    elif grep -qF "$want" $AE_TMP/ae_hide_log; then
        echo "  [PASS] $case_name correctly rejected"
        pass=$((pass + 1))
    else
        echo "  [FAIL] $case_name was rejected, but the diagnostic does not say $want:"
        grep error $AE_TMP/ae_hide_log | sed 's/^/      /' | head -5
        fail=$((fail + 1))
    fi
}

# Case 1: direct read of a hidden variable from a nested block
cat > $AE_TMP/ae_hide_read.ae << 'EOF'
extern println(s: string)
main() {
    secret = "abc"
    {
        hide secret
        println(secret)   // E0304: secret is hidden
    }
}
EOF
run_reject "read of hidden variable" $AE_TMP/ae_hide_read.ae

# Case 2: direct write to a hidden variable from a nested block
cat > $AE_TMP/ae_hide_write.ae << 'EOF'
extern println(s: string)
main() {
    secret = "abc"
    {
        hide secret
        secret = "xyz"    // E0304: cannot declare 'secret', it is hidden
    }
}
EOF
run_reject "write to hidden variable" $AE_TMP/ae_hide_write.ae

# Case 3: seal except whitelist excludes a name that the body uses
cat > $AE_TMP/ae_seal_excluded.ae << 'EOF'
extern println(s: string)
main() {
    allowed = "ok"
    forbidden = "no"
    {
        seal except allowed, println
        println(forbidden)   // E0304: forbidden is sealed out
    }
}
EOF
run_reject "seal except excludes used name" $AE_TMP/ae_seal_excluded.ae

# Case 4: hide propagates to nested blocks
cat > $AE_TMP/ae_hide_nested.ae << 'EOF'
extern println(s: string)
main() {
    secret = "abc"
    {
        hide secret
        {
            println(secret)   // E0304: still hidden in deeper nest
        }
    }
}
EOF
run_reject "hide propagates to nested block" $AE_TMP/ae_hide_nested.ae

# Case 5: positive control — visible name in seal whitelist works
cat > $AE_TMP/ae_hide_ok.ae << 'EOF'
extern println(s: string)
main() {
    allowed = "ok"
    {
        seal except allowed, println
        println(allowed)
    }
}
EOF
run_accept "seal except whitelisted name" $AE_TMP/ae_hide_ok.ae

# Case 6: positive control — calling a visible function that USES the hidden var
cat > $AE_TMP/ae_hide_via_helper.ae << 'EOF'
extern println(s: string)
helper(s: string) { println(s) }
main() {
    secret = "abc"
    {
        hide secret
        // helper is visible (we didn't hide it). secret reaches helper
        // through helper's own lexical chain at the call site, not ours.
        helper("via helper")
    }
}
EOF
run_accept "calling visible helper while hiding the var" $AE_TMP/ae_hide_via_helper.ae

# Case 7: hide inside actor receive arm blocks outer state
cat > $AE_TMP/ae_hide_actor_receive.ae << 'EOF'
extern println(s: string)
message Ping {}
actor Server {
    state secret = "do not touch"
    state public_val = "ok"
    receive {
        Ping() -> {
            hide secret
            println(secret)   // E0304: secret is hidden
        }
    }
}
main() {
    s = spawn(Server())
    s ! Ping {}
    wait_for_idle()
}
EOF
run_reject "hide inside actor receive arm" $AE_TMP/ae_hide_actor_receive.ae

# Case 8: seal except inside actor receive arm blocks unlisted state
cat > $AE_TMP/ae_seal_actor_receive.ae << 'EOF'
extern println(s: string)
message Greet { name: string }
actor Greeter {
    state secret = "do not touch"
    state greeting = "hello"
    receive {
        Greet(name) -> {
            seal except name, greeting, println
            println(secret)   // E0304: secret is sealed out
        }
    }
}
main() {
    g = spawn(Greeter())
    g ! Greet { name: "world" }
    wait_for_idle()
}
EOF
run_reject "seal except inside actor receive arm" $AE_TMP/ae_seal_actor_receive.ae

# Case 9: hide on qualified name blocks prefix.member access. (This used
# `hide string`, which failed for the wrong reason: `string` is a reserved
# keyword, so the build stopped at E0100 before any hide check ran.)
cat > $AE_TMP/ae_hide_qualified.ae << 'EOF'
import std.fs
extern println(s: string)
main() {
    {
        hide fs
        println(fs.exists("/tmp"))   // rejected: fs is hidden
    }
}
EOF
run_reject "hide blocks qualified name access" $AE_TMP/ae_hide_qualified.ae

# Cases 10-13: a hidden or sealed-out module prefix stays blocked in every
# block nested inside the hiding one, as a bare name does (case 4). The
# qualified check used to look only at the innermost scope, so one level
# of nesting walked straight past `hide fs`.
cat > $AE_TMP/ae_hide_qualified_nested.ae << 'EOF'
import std.fs
extern println(s: string)
main() {
    {
        hide fs
        {
            println(fs.exists("/tmp"))
        }
    }
}
EOF
run_reject "hide blocks qualified access in a nested block" $AE_TMP/ae_hide_qualified_nested.ae

cat > $AE_TMP/ae_hide_qualified_if.ae << 'EOF'
import std.fs
check() -> int {
    hide fs
    if 1 == 1 {
        return fs.exists("/tmp")
    }
    return 0
}
main() { check() }
EOF
run_reject "hide blocks qualified access in an if body" $AE_TMP/ae_hide_qualified_if.ae

cat > $AE_TMP/ae_hide_qualified_closure.ae << 'EOF'
import std.fs
extern println(s: string)
main() {
    {
        hide fs
        g = || { println(fs.exists("/tmp")) }
        g()
    }
}
EOF
run_reject "hide blocks qualified access in a closure" $AE_TMP/ae_hide_qualified_closure.ae

cat > $AE_TMP/ae_seal_qualified_nested.ae << 'EOF'
import std.fs
extern println(s: string)
main() {
    {
        seal except println
        {
            println(fs.exists("/tmp"))
        }
    }
}
EOF
run_reject "seal except blocks qualified access in a nested block" $AE_TMP/ae_seal_qualified_nested.ae

# Cases 14-15: a hide covers its own block and what is nested in it,
# nothing else; a seal lets its whitelist through at any depth.
cat > $AE_TMP/ae_hide_qualified_sibling.ae << 'EOF'
import std.fs
extern println(s: string)
main() {
    {
        hide fs
        println("no fs here")
    }
    {
        println(fs.exists("/tmp"))
    }
    println(fs.exists("/tmp"))
}
EOF
run_accept "hide on a qualified prefix does not leak to sibling or outer blocks" $AE_TMP/ae_hide_qualified_sibling.ae

cat > $AE_TMP/ae_seal_qualified_whitelisted.ae << 'EOF'
import std.fs
extern println(s: string)
main() {
    {
        seal except println, fs
        {
            println(fs.exists("/tmp"))
        }
    }
}
EOF
run_accept "seal except lets a whitelisted prefix through nested blocks" $AE_TMP/ae_seal_qualified_whitelisted.ae

# Cases 16-19: DSL receiver fallback is still an outward lookup. A hidden or
# sealed-out bare name must not reach the receiver-prefixed function, while a
# name admitted by the seal remains available through that fallback.
mkdir -p $AE_TMP/dsl_helper
cat > $AE_TMP/dsl_helper/module.ae << 'EOF'
exports(run, script)

builder run(label: string) {}

script(_ctx: ptr, name: string) {}
EOF

cat > $AE_TMP/ae_hide_dsl_receiver.ae << 'EOF'
import dsl_helper
main() {
    dsl_helper.run("direct") {
        hide script
        script("blocked")
    }
}
EOF
run_reject "hide blocks DSL receiver fallback" $AE_TMP/ae_hide_dsl_receiver.ae

cat > $AE_TMP/ae_seal_dsl_receiver_nested.ae << 'EOF'
import dsl_helper
main() {
    dsl_helper.run("nested") {
        seal except println
        {
            script("blocked")
        }
    }
}
EOF
run_reject "seal except blocks nested DSL receiver fallback" $AE_TMP/ae_seal_dsl_receiver_nested.ae

cat > $AE_TMP/ae_seal_dsl_receiver_allowed.ae << 'EOF'
import dsl_helper
main() {
    dsl_helper.run("allowed") {
        seal except script
        script("ok")
    }
}
EOF
run_accept "seal except admits whitelisted DSL receiver fallback" $AE_TMP/ae_seal_dsl_receiver_allowed.ae

cat > $AE_TMP/ae_hide_dsl_receiver_outer.ae << 'EOF'
import dsl_helper
main() {
    {
        hide script
        {
            dsl_helper.run("outer") {
                script("blocked")
            }
        }
    }
}
EOF
run_reject "hide blocks DSL receiver fallback across nested scopes" $AE_TMP/ae_hide_dsl_receiver_outer.ae

# Cases 20-22: tuple destructuring is a write to every named slot. It must
# not re-bind an outer name that the current scope hid or sealed out.
cat > $AE_TMP/ae_hide_destructure.ae << 'EOF'
pair() -> (string, int) { return "changed", 1 }
main() {
    secret = "original"
    {
        hide secret
        secret, _ = pair()
    }
}
EOF
run_reject "hide blocks tuple-destructure write" $AE_TMP/ae_hide_destructure.ae

cat > $AE_TMP/ae_seal_destructure.ae << 'EOF'
pair() -> (string, int) { return "changed", 1 }
main() {
    secret = "original"
    {
        seal except pair
        secret, _ = pair()
    }
}
EOF
run_reject "seal except blocks tuple-destructure write" $AE_TMP/ae_seal_destructure.ae

cat > $AE_TMP/ae_seal_local_destructure.ae << 'EOF'
pair() -> (string, int) { return "changed", 1 }
main() {
    {
        seal except pair
        local = "original"
        local, fresh = pair()
    }
}
EOF
run_accept "seal except permits local tuple-destructure bindings" $AE_TMP/ae_seal_local_destructure.ae

# A struct literal writes its struct's name, which a seal must list; a value
# of the struct reached without writing it keeps its type
# (test_seal_codegen_identical.sh). The literal was refused only by
# accident, as a local "of a type the program does not define" (E0302).
cat > $AE_TMP/ae_seal_struct_literal.ae << 'EOF'
struct T { a: int }
f(n: int) -> int {
    seal except n
    e = T { a: n }
    return e.a
}
main() { println("${f(1)}") }
EOF
run_reject_hidden "seal except refuses a literal of an unlisted struct" $AE_TMP/ae_seal_struct_literal.ae

# One member of a module: `hide ns.member` and `import ns hiding (member)`
# deny that member and leave the rest of the module visible (sae's kernel
# imports all of ui but ui.open_url). A module of our own, beside the files.
mkdir -p $AE_TMP/member/shell $AE_TMP/member/kernel
cat > $AE_TMP/member/shell/module.ae << 'EOF'
open_url(u: string) -> int { return 7 }
window(t: string) -> int { return 3 }
EOF

cat > $AE_TMP/member/hide_member_call.ae << 'EOF'
import shell
main() {
    {
        hide shell.open_url
        println("${shell.open_url("u")}")
    }
}
EOF
run_reject_hidden "hide ns.member blocks a call to that member" $AE_TMP/member/hide_member_call.ae

cat > $AE_TMP/member/hide_member_rest.ae << 'EOF'
import shell
main() {
    println("${shell.open_url("u")}")
    {
        hide shell.open_url
        println("${shell.window("t")}")
    }
}
EOF
run_accept "hide ns.member leaves the module's other members" $AE_TMP/member/hide_member_rest.ae

cat > $AE_TMP/member/hide_member_value.ae << 'EOF'
import shell
main() {
    hide shell.open_url
    f = shell.open_url
}
EOF
run_reject_hidden "hide ns.member blocks the member taken as a value" $AE_TMP/member/hide_member_value.ae

cat > $AE_TMP/member/hide_ns_value.ae << 'EOF'
import shell
main() {
    hide shell
    f = shell.window
}
EOF
run_reject_hidden "hide ns blocks a member taken as a value" $AE_TMP/member/hide_ns_value.ae

cat > $AE_TMP/member/hide_member_alias.ae << 'EOF'
import shell as sh
main() {
    hide shell.open_url
    println("${sh.open_url("u")}")
}
EOF
run_reject_hidden "hide ns.member holds through an import alias" $AE_TMP/member/hide_member_alias.ae

cat > $AE_TMP/member/hiding_call.ae << 'EOF'
import shell hiding (open_url)
main() {
    println("${shell.open_url("u")}")
}
EOF
run_reject_hidden "import hiding blocks the member" $AE_TMP/member/hiding_call.ae

cat > $AE_TMP/member/hiding_closure.ae << 'EOF'
import shell hiding (open_url)
run(code: fn) { call(code, null) }
main() {
    run() callback {
        x = shell.open_url("u")
    }
}
EOF
run_reject_hidden "import hiding blocks the member in a trailing block" $AE_TMP/member/hiding_closure.ae

cat > $AE_TMP/member/hiding_actor.ae << 'EOF'
import shell hiding (open_url)
actor A {
    state n = 0
    receive {
        Ping() -> { n = shell.open_url("a") }
    }
}
main() { println("x") }
EOF
run_reject_hidden "import hiding blocks the member in a receive arm" $AE_TMP/member/hiding_actor.ae

cat > $AE_TMP/member/hiding_alias.ae << 'EOF'
import shell as sh hiding (open_url)
main() {
    println("${sh.open_url("u")}")
}
EOF
run_reject_hidden "import as alias hiding blocks the member" $AE_TMP/member/hiding_alias.ae

cat > $AE_TMP/member/hiding_rest.ae << 'EOF'
import shell hiding (open_url)
twice() -> int {
    if shell.window("a") == 3 { return 6 }
    return 0
}
main() {
    println("${shell.window("t")} ${twice()}")
}
EOF
run_accept "import hiding leaves the module's other members" $AE_TMP/member/hiding_rest.ae

cat > $AE_TMP/member/hiding_select.ae << 'EOF'
import shell (window) hiding (open_url)
main() { println("x") }
EOF
run_reject "import hiding is not combined with a selective list" $AE_TMP/member/hiding_select.ae

# The kernel module hides open_url from itself; the program that imports
# it may still call shell.open_url, since the hide is the kernel file's.
# kernel finds shell where the compile runs, so these two run from there.
cd $AE_TMP/member
cat > $AE_TMP/member/kernel/module.ae << 'EOF'
import shell hiding (open_url)
boot() -> int { return shell.window("k") }
EOF
cat > $AE_TMP/member/hiding_per_file.ae << 'EOF'
import kernel
import shell
main() { println("${kernel.boot()} ${shell.open_url("u")}") }
EOF
run_accept "import hiding is the importing file's alone" $AE_TMP/member/hiding_per_file.ae

cat > $AE_TMP/member/kernel/module.ae << 'EOF'
import shell hiding (open_url)
boot() -> int { return shell.open_url("k") }
EOF
run_reject_hidden "import hiding in a module blocks the member there" $AE_TMP/member/hiding_per_file.ae
cd "$ROOT"

# A closure handed to a function of another module. The call is a member
# call, so the closure's body also resolves names through the module as a
# DSL receiver (`mm_<name>`); a seal used to end that whole lookup at the
# sealed scope, so the closure could not see the sealed function's own
# locals (E0300 'ctx'), while the same closure to a function of the file
# could. A name from outside the seal stays refused.
mkdir -p $AE_TMP/sealmod/mm
cat > $AE_TMP/sealmod/mm/module.ae << 'EOF'
exports (run_it, K, S, bump)
const K = 7
const S = "hi"
run_it(f: @keep fn) { f() }
bump(x: int) -> int { return x + K }
EOF
cat > $AE_TMP/sealmod/closure_module_call.ae << 'EOF'
import mm
helper(x: int) -> int { return x + 1 }
f1(p: int, argv: int) -> int {
    seal except p, argv, mm, helper
    ctx = p + 1
    seq = argv
    mm.run_it(|| {
        _x = helper(ctx + seq)
    })
    return 0
}
main() { println(f1(1, 2)) }
EOF
run_accept "closure passed to a module function sees the sealed function's locals" $AE_TMP/sealmod/closure_module_call.ae

cat > $AE_TMP/sealmod/closure_module_outer.ae << 'EOF'
import mm
main() {
    secret = 4
    {
        seal except mm
        mm.run_it(|| {
            _x = secret + 1
        })
    }
}
EOF
run_reject_hidden "closure passed to a module function still cannot reach a sealed-out name" $AE_TMP/sealmod/closure_module_outer.ae

# A module's exported constant through a listed prefix: `seal except mm`
# admits `mm.K` as it admits `mm.bump(p)`. It was refused as "module 'mm'
# has no export 'K'": the constant's merged name `mm_K`, which no seal can
# list, was looked up through the seal. Without `mm` on the list, or under
# `hide mm.K`, it is refused as hidden. Read again after the check (`mm.K as
# uint32`, the type of `s = mm.S`), it was "unknown" under the seal too.
cat > $AE_TMP/sealmod/module_const.ae << 'EOF'
import mm
f1(p: int) -> int {
    seal except p, mm
    a = mm.K
    b = mm.K as uint32
    s = mm.S
    if s == "h${p}" { return 0 }
    return a + (b as int) + mm.bump(p)
}
main() { println(f1(1)) }
EOF
run_accept "seal except admits a listed module's constant" $AE_TMP/sealmod/module_const.ae

cat > $AE_TMP/sealmod/module_const_unlisted.ae << 'EOF'
import mm
f1(p: int) -> int {
    seal except p
    return mm.K
}
main() { println(f1(1)) }
EOF
run_reject_hidden "seal except without the module refuses its constant" $AE_TMP/sealmod/module_const_unlisted.ae

cat > $AE_TMP/sealmod/module_const_hidden.ae << 'EOF'
import mm
f1(p: int) -> int {
    hide mm.K
    return mm.K + mm.bump(p)
}
main() { println(f1(1)) }
EOF
run_reject_hidden "hide ns.member refuses that constant" $AE_TMP/sealmod/module_const_hidden.ae

# A function's own names: a seal on its body admits its parameters and the
# locals hoisted to its top (an arm's local read after the `if`), as a
# closure's seal always admitted its parameters. They had to be listed
# (`seal except p`), and an arm local could not be listed in any useful
# way. A seal on a block nested deeper does not admit them, and `hide`
# still hides a parameter.
cat > $AE_TMP/ae_seal_own_names.ae << 'EOF'
helper(x: int) -> int { return x + 1 }
f1(p: int, q: int) -> int {
    seal except helper
    if p > 0 { x = helper(p) } else { x = q }
    q = q + x
    return q
}
main() {
    seal except f1, println
    println("${f1(1, 2)}")
}
EOF
run_accept "seal except admits the function's parameters and hoisted locals" $AE_TMP/ae_seal_own_names.ae

cat > $AE_TMP/ae_seal_nested_param.ae << 'EOF'
f1(p: int) -> int {
    {
        seal except println
        println("${p}")
    }
    return 0
}
main() { println("${f1(1)}") }
EOF
run_reject_hidden "seal except in a nested block still refuses the function's parameter" $AE_TMP/ae_seal_nested_param.ae

cat > $AE_TMP/ae_hide_param.ae << 'EOF'
f1(p: int) -> int {
    hide p
    return p
}
main() { println("${f1(1)}") }
EOF
run_reject_hidden "hide still hides a parameter" $AE_TMP/ae_hide_param.ae

# A new local named like a file-level name (a function, a const, an extern)
# shadows it, under a seal or beneath a hide, whether bound by `r = ...` or
# by a tuple destructure. The destructure was refused (E0304 'r') though the
# plain binding was accepted; listing `r` would have admitted the outer `r`.
cat > $AE_TMP/ae_seal_tuple_shadow.ae << 'EOF'
extern abs(x: int) -> int
r(x: int) -> int { return x }
const K = 40
pair(x: int) -> (int, string) { return x, "" }
f1(p: int) -> int {
    seal except pair
    r, err = pair(p)
    K, e2 = pair(p + 1)
    abs, e3 = pair(p + 2)
    if err != "" { return 0 }
    return r + K + abs
}
f2(p: int) -> int {
    hide r
    {
        r, err = pair(p)
        return r * 10
    }
}
main() { println("${f1(1)} ${f2(5)} ${r(7)} ${K}") }
EOF
run_accept_output "a destructured local shadows a file-level name" $AE_TMP/ae_seal_tuple_shadow.ae "6 50 7 40 "

# A local of an enclosing block is not shadowed: Aether has no block-level
# shadowing of locals, and a binding of the name beneath a hide or seal
# wrote the hidden outer variable itself (this printed "5 5"). Refused,
# whether bound plainly or destructured. A for loop's own variable and a
# match arm's binding are fresh C variables, and stay accepted.
cat > $AE_TMP/ae_hide_nested_local.ae << 'EOF'
main() {
    x = 1
    c = 1
    if c > 0 {
        hide x
        if c > 0 {
            x = 5
            println("${x}")
        }
    }
    println("${x}")
}
EOF
run_reject_hidden "a nested binding of a hidden outer local" $AE_TMP/ae_hide_nested_local.ae

cat > $AE_TMP/ae_seal_nested_local.ae << 'EOF'
main() {
    x = 1
    c = 1
    if c > 0 {
        seal except println
        x = 5
        println("${x}")
    }
    println("${x}")
}
EOF
run_reject_hidden "a sealed block's binding of an outer local" $AE_TMP/ae_seal_nested_local.ae

cat > $AE_TMP/ae_seal_nested_tuple.ae << 'EOF'
pair(x: int) -> (int, string) { return x, "" }
f1(p: int) -> int {
    c = 1
    if c > 0 {
        seal except pair
        p, err = pair(5)
    }
    return p
}
main() { println("${f1(1)}") }
EOF
run_reject_hidden "a sealed block's destructure of a parameter" $AE_TMP/ae_seal_nested_tuple.ae

cat > $AE_TMP/ae_seal_loop_var.ae << 'EOF'
main() {
    i = 100
    v = 200
    c = 1
    if c > 0 {
        seal except println
        for i in 0..2 { println("${i}") }
        a = [7, 8]
        match a { [v | t] -> println("${v}")  _ -> println("none") }
    }
    println("${i} ${v}")
}
EOF
run_accept_output "a sealed block's loop variable and match binding are fresh" $AE_TMP/ae_seal_loop_var.ae "0 1 7 100 200 "

# A module named in a list by the prefix the source writes for it: its last
# segment, or its `as` alias. services.mq shares its last segment with
# engines.mq, which it imports, so its namespace is `services_mq`; the
# merge rewrote `mq.bump` to `services_mq.bump`, and `seal except mq`
# refused it while `hide mq` hid nothing. An alias was rewritten the same
# way (`engine.low` to `mq.low`).
mkdir -p $AE_TMP/sealtwin/services/mq $AE_TMP/sealtwin/engines/mq $AE_TMP/sealtwin/aevg
cat > $AE_TMP/sealtwin/services/mq/module.ae << 'EOF'
import engines.mq as engine
exports (KIND, bump)
const KIND = 3
bump(x: int) -> int { return engine.low(x) + KIND }
EOF
cat > $AE_TMP/sealtwin/engines/mq/module.ae << 'EOF'
exports (low)
low(x: int) -> int { return x }
EOF
cat > $AE_TMP/sealtwin/aevg/module.ae << 'EOF'
exports (K_SHAPE, shape)
const K_SHAPE = 5
shape(x: int) -> int { return x + K_SHAPE }
EOF
# services.mq's own `import engines.mq` resolves through the library path.
export AETHER_LIB_DIR="$AE_TMP/sealtwin"
cat > $AE_TMP/sealtwin/twin_seal.ae << 'EOF'
import services.mq
f1(p: int) -> int {
    seal except mq
    return mq.bump(p) + mq.KIND
}
main() { println("${f1(1)}") }
EOF
run_accept_output "seal except admits a module sharing its last segment by that segment" $AE_TMP/sealtwin/twin_seal.ae "7 "

cat > $AE_TMP/sealtwin/alias_seal.ae << 'EOF'
import engines.mq as engine
f1(p: int) -> int {
    seal except engine
    return engine.low(p)
}
main() { println("${f1(4)}") }
EOF
run_accept_output "seal except admits a module by its alias" $AE_TMP/sealtwin/alias_seal.ae "4 "

cat > $AE_TMP/sealtwin/twin_hide.ae << 'EOF'
import services.mq
f1(p: int) -> int {
    hide mq
    return mq.bump(p)
}
main() { println("${f1(1)}") }
EOF
run_reject_message "hide of a module sharing its last segment hides it" $AE_TMP/sealtwin/twin_hide.ae "'mq.bump' of module 'services.mq' is hidden"

cat > $AE_TMP/sealtwin/alias_hide.ae << 'EOF'
import engines.mq as engine
f1(p: int) -> int {
    hide engine
    return engine.low(p)
}
main() { println("${f1(1)}") }
EOF
run_reject_hidden "hide of a module's alias hides it" $AE_TMP/sealtwin/alias_hide.ae

cat > $AE_TMP/sealtwin/twin_unlisted.ae << 'EOF'
import services.mq
f1(p: int) -> int {
    seal except println
    return mq.KIND
}
main() { println("${f1(1)}") }
EOF
run_reject_message "a seal without the module still refuses its constant" $AE_TMP/sealtwin/twin_unlisted.ae "'mq.KIND' of module 'services.mq' is hidden"

cat > $AE_TMP/sealtwin/selective_const.ae << 'EOF'
import aevg (K_SHAPE, shape)
f1(p: int) -> int {
    seal except shape
    return shape(p) + K_SHAPE
}
main() { println("${f1(1)}") }
EOF
run_reject_message "a selectively imported constant is named as written" $AE_TMP/sealtwin/selective_const.ae "'K_SHAPE' is hidden"
unset AETHER_LIB_DIR

# A bare name the scope declined is hidden, not undefined: a selective
# import's binding, under its own name or an alias, a file-level function,
# an extern. It was E0301 "Undefined function", which sends the reader
# looking for a typo; aeb seals every build file and keys its "declare it
# in the entrypoint" hint on E0304.
mkdir -p $AE_TMP/bare
cat > $AE_TMP/bare/seal_selective.ae << 'EOF'
import std.os (system)

run_it() -> int {
    seal except println
    return system("true")
}

main() {
    println("${run_it()}")
}
EOF
run_reject_message "a seal refuses a selectively imported function as hidden" $AE_TMP/bare/seal_selective.ae "error[E0304]: 'system' of module 'std.os' is hidden"

cat > $AE_TMP/bare/hide_selective.ae << 'EOF'
import std.os (system)

main() {
    {
        hide system
        _r = system("true")
    }
}
EOF
run_reject_message "a hide refuses a selectively imported function as hidden" $AE_TMP/bare/hide_selective.ae "error[E0304]: 'system' of module 'std.os' is hidden"

cat > $AE_TMP/bare/hide_alias.ae << 'EOF'
import std.os (system as sh)

main() {
    {
        hide sh
        _r = sh("true")
    }
}
EOF
run_reject_message "a hidden import alias is named with its module" $AE_TMP/bare/hide_alias.ae "error[E0304]: 'sh' of module 'std.os' is hidden"

cat > $AE_TMP/bare/seal_alias.ae << 'EOF'
import std.os (system as sh)

run_it() -> int {
    seal except println
    return sh("true")
}

main() {
    println("${run_it()}")
}
EOF
run_reject_message "a seal refuses an import alias as hidden" $AE_TMP/bare/seal_alias.ae "error[E0304]: 'sh' of module 'std.os' is hidden"

cat > $AE_TMP/bare/seal_file_fn.ae << 'EOF'
helper() -> int { return 1 }

run_it() -> int {
    seal except println
    return helper()
}

main() {
    println("${run_it()}")
}
EOF
run_reject_message "a seal refuses a file-level function as hidden" $AE_TMP/bare/seal_file_fn.ae "error[E0304]: 'helper' is hidden"

cat > $AE_TMP/bare/hide_file_fn.ae << 'EOF'
helper() -> int { return 1 }

main() {
    {
        hide helper
        _x = helper()
    }
}
EOF
run_reject_message "a hide refuses a file-level function as hidden" $AE_TMP/bare/hide_file_fn.ae "error[E0304]: 'helper' is hidden"

cat > $AE_TMP/bare/seal_extern.ae << 'EOF'
extern abs(x: int) -> int

run_it() -> int {
    seal except println
    return abs(-1)
}

main() {
    println("${run_it()}")
}
EOF
run_reject_message "a seal refuses an extern as hidden" $AE_TMP/bare/seal_extern.ae "error[E0304]: 'abs' is hidden"

# And a name that resolves nowhere stays undefined inside a seal: not every
# miss there is the seal's.
cat > $AE_TMP/bare/seal_unknown.ae << 'EOF'
run_it() -> int {
    seal except println
    return nope()
}

main() {
    println("${run_it()}")
}
EOF
run_reject_message "an unknown name inside a seal is still undefined" $AE_TMP/bare/seal_unknown.ae "error[E0301]: Undefined function 'nope'"

# Cleanup
rm -f $AE_TMP/ae_hide_*.ae $AE_TMP/ae_seal_*.ae $AE_TMP/ae_hide_out $AE_TMP/ae_hide_log

echo ""
echo "Hide/seal rejection tests: $pass passed, $fail failed"
if [ "$fail" -gt 0 ]; then exit 1; fi
