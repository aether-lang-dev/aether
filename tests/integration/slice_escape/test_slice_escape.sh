#!/bin/sh
# A slice of a function's own storage must not outlive the function (E0900).
#
# An array literal in a slice slot and a function's own fixed-size array
# live in its frame. A slice of either that left the function viewed memory
# the next call reused: `gs = [11, 22, 33]` in `fill()`, then a call that
# fills its own frame, printed `first 0` for `gs[0]`. A module-level `T[]`
# could not hold even the empty slice before #2785, so this came with it;
# a returned slice of a local array dangled before that too. Each way a view
# can leave the frame is refused at the value that leaves: a return, a store
# to a module-level `var`, a store to a field of something the function did
# not make for itself, and a closure that captured such a slice. A slice used
# while the function runs, passed down, or of a slice parameter or a `make`
# buffer, compiles and runs as before. A fixed-size array parameter is the
# function's own copy, so a slice of it is refused too. What a name holds
# where it leaves decides: one re-bound to a `make` buffer before it leaves
# is no view any more, when it is on every path to the exit.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
AE="$ROOT/build/ae"

[ -x "$AE" ] || { echo "  [SKIP] slice_escape: ae not built"; exit 0; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0

# refused <name> <line:col> <text>: `ae check` refuses <name>.ae with E0900
# at that position, its message containing <text>.
refused() {
    name="$1"; at="$2"; text="$3"
    out=$(cd "$TMP" && "$AE" check "$name.ae" 2>&1)
    if [ $? -eq 0 ]; then
        echo "  [FAIL] $name: accepted"
        echo "$out" | sed 's/^/        /'
        fails=$((fails + 1)); return
    fi
    case "$out" in
        *"error[E0900]"*"$text"*"$name.ae:$at"*) ;;
        *) echo "  [FAIL] $name: not E0900 \"$text\" at $at:"
           echo "$out" | sed 's/^/        /'
           fails=$((fails + 1)) ;;
    esac
}

cat > "$TMP/global_literal.ae" <<'AE'
var gs: int[] = null

fill() {
    gs = [11, 22, 33]
}

main() {
    fill()
    println("${gs.len}")
}
AE
refused global_literal 4:10 "the module-level \`gs\` is given a slice of the storage of 'fill' (an array literal)"

# warned <name> <line>...: `ae check` accepts <name>.ae with W1011 at those
# lines and no other.
warned() {
    name="$1"; shift
    out=$(cd "$TMP" && "$AE" check "$name.ae" 2>&1)
    rc=$?
    got=$(echo "$out" | grep -A1 'warning\[W1011\]' | sed -n "s/.*$name\.ae:\([0-9]*\):.*/\1/p" | tr '\n' ' ')
    if [ "$rc" -ne 0 ] || [ "$got" != "$* " ]; then
        echo "  [FAIL] $name: exit $rc, W1011 at lines '$got', expected '$* '"
        echo "$out" | sed 's/^/        /'
        fails=$((fails + 1))
    fi
}

# #4294: an array of the sender's own frame, named in a message sent with `!`:
# the actor may read it once the sender has returned. Not a literal, a `make`
# buffer or a state's slice, nor an array of `main`, which outlasts the
# message, unless its loop's next turn writes over it.
cat > "$TMP/sent_array.ae" <<'AE'
message Put { data: int[] }
struct H { d: int[] }
message PutH { h: H }

actor Sink {
    receive {
        Put(data) -> { println(data.len) }
        PutH(h) -> { println(h.d.len) }
    }
}

actor Relay {
    state to: actor_ref[Sink] = null
    state keep: int[] = []
    receive {
        Put(data) -> {
            let t: int[2] = [1, 2]
            to ! Put { data: t }
            keep = t
            to ! Put { data: keep }
            to ! Put { data: data }
            to ! PutH { h: H { d: [1, 2] } }
        }
    }
}

fire(s: actor_ref[Sink], n: int) {
    let t: int[3] = [n, 2, 3]
    s ! Put { data: t }
    s ! Put { data: t[1..] }
    s ! Put { data: [n, n] }
    xs = make([]int, 2)
    s ! Put { data: xs }
    h = H { d: t }
    s ! PutH { h: h }
}

main() {
    s = spawn(Sink())
    let t: int[3] = [1, 2, 3]
    s ! Put { data: t }
    for i in 0..2 {
        let u: int[2] = [i, i]
        s ! Put { data: u }
        s ! Put { data: t }
    }
    fire(s, 1)
    wait_for_idle()
}
AE
warned sent_array 18 29 30 35 44

cat > "$TMP/global_array.ae" <<'AE'
var gs: int[] = null

fill() {
    arr = [5, 6, 7]
    gs = arr
}

main() {
    fill()
    println("${gs.len}")
}
AE
refused global_array 5:10 "the module-level \`gs\` is given a slice of the storage of 'fill' (the array \`arr\`)"

cat > "$TMP/return_literal.ae" <<'AE'
lit() -> int[] {
    return [1, 2, 3]
}

main() {
    println("${lit().len}")
}
AE
refused return_literal 2:12 "'lit' returns a slice of its own storage (an array literal)"

cat > "$TMP/return_local.ae" <<'AE'
loc() -> int[] {
    let a: int[3] = [4, 5, 6]
    s = a[0..2]
    return s
}

main() {
    println("${loc().len}")
}
AE
refused return_local 4:12 "'loc' returns a slice of its own storage (\`s\`, which holds a slice of it)"

cat > "$TMP/field.ae" <<'AE'
extern malloc(n: long) -> ptr

struct Bag {
    xs: int[]
}

fill(b: *Bag) {
    let a: int[3] = [7, 8, 9]
    b.xs = a
}

main() {
    b = malloc(sizeof(Bag)) as *Bag
    fill(b)
    println("${b.xs.len}")
}
AE
refused field 9:12 "a field of \`b\`, which outlives 'fill', is given a slice of its own storage (the array \`a\`)"

cat > "$TMP/struct_value.ae" <<'AE'
struct Bag {
    xs: int[]
}

wrap() -> Bag {
    let a: int[3] = [7, 8, 9]
    b = Bag { xs: a }
    return b
}

main() {
    println("${wrap().xs.len}")
}
AE
refused struct_value 8:12 "'wrap' returns a slice of its own storage (\`b\`, which holds a slice of it)"

cat > "$TMP/capture.ae" <<'AE'
counter() -> fn {
    let a: int[3] = [7, 8, 9]
    s = a[0..3]
    return || { return s.len }
}

main() {
    println("${call(counter())}")
}
AE
refused capture 4:12 "'counter' returns a slice of its own storage (a closure that captured a slice of it)"

cat > "$TMP/array_param.ae" <<'AE'
first_two(a: int[3]) -> int[] {
    return a[0..2]
}

main() {
    s = first_two([11, 22, 33])
    println("${s[0]} ${s[1]}")
}
AE
refused array_param 2:13 "'first_two' returns a slice of its own storage (the array parameter \`a\`, its own copy)"

# The value an `or` or a `??` gives is what leaves too: `return o ?? a` gave
# the caller the function's own array, and read what had run since.
cat > "$TMP/or_array.ae" <<'AE'
parse(ok: bool) -> int[]! { if !ok { return [], "bad" } return make([]int, 2) }
pick(ok: bool) -> int[] {
    let a: int[2] = [1, 2]
    return parse(ok) or a
}
main() { println("${pick(false).len}") }
AE
refused or_array 4:12 "'pick' returns a slice of its own storage (a slice of it that \`or\` may give)"

cat > "$TMP/or_block.ae" <<'AE'
parse(ok: bool) -> int[]! { if !ok { return [], "bad" } return make([]int, 2) }
pick(ok: bool) -> int[] {
    v = parse(ok) or { [1, 2] }
    return v
}
main() { println("${pick(false).len}") }
AE
refused or_block 4:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/coalesce.ae" <<'AE'
pick(o: int[]?) -> int[] {
    let a: int[2] = [1, 2]
    return o ?? a
}
main() { println("${pick(none).len}") }
AE
refused coalesce 3:14 "'pick' returns a slice of its own storage (a slice of it that \`??\` may give)"

cat > "$TMP/branch_keeps.ae" <<'AE'
pick(n: int, c: bool) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    if c {
        v = make([]int, n)
    }
    return v
}

main() {
    println("${pick(2, true).len}")
}
AE
refused branch_keeps 7:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/loop_keeps.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, n)
    i = 0
    while i < n {
        if i == 1 {
            break
        }
        v = arr
        i = i + 1
    }
    return v
}

main() {
    println("${pick(3).len}")
}
AE
refused loop_keeps 12:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# What stays in the frame, or views storage that outlives it, runs.
cat > "$TMP/stays.ae" <<'AE'
struct Bag {
    xs: int[]
}

total(xs: int[]) -> int {
    s = 0
    for i in 0..xs.len {
        s = s + xs[i]
    }
    return s
}

made(n: int) -> int[] {
    return make([]int, n)
}

local_use() -> int {
    let a: int[3] = [4, 5, 6]
    s = a[0..2]
    b = Bag { xs: a }
    k = || { return s.len }
    return total(a) + s.len + b.xs.len + call(k) + total([1, 2])
}

main() {
    m = made(4)
    println("stays ${m.len} ${local_use()}")
    free(m)
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run stays.ae 2>&1)
case "$out" in
    *"stays 4 25"*) ;;
    *) echo "  [FAIL] stays: not \"stays 4 25\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# A name re-bound to storage that outlives the frame before it leaves holds
# no view of the frame any more: what it holds where it leaves decides.
cat > "$TMP/rebound.ae" <<'AE'
struct Holder {
    data: int[]
    n: int
}

fill(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    t = v[0] + v[1]
    v = make([]int, n)
    v[0] = t
    return v
}

keep(n: int) -> Holder {
    arr = [1, 2, 3]
    h = Holder { data: arr, n: 0 }
    h.n = h.data[1]
    h.data = make([]int, n)
    h.data[0] = h.n
    return h
}

both(n: int, c: bool) -> int[] {
    arr = [5, 6, 7]
    let v: int[] = arr
    k = v[2]
    if c {
        v = make([]int, n)
    } else {
        v = make([]int, n + 1)
    }
    v[0] = k
    return v
}

main() {
    s = fill(3)
    h = keep(4)
    b = both(2, false)
    println("rebound ${s[0]} ${s.len} ${h.data[0]} ${h.data.len} ${b[0]} ${b.len}")
    free(s)
    free(h.data)
    free(b)
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run rebound.ae 2>&1)
case "$out" in
    *"rebound 3 3 2 4 7 3"*) ;;
    *) echo "  [FAIL] rebound: not \"rebound 3 3 2 4 7 3\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# A call of a closure the function binds counts what the closure re-binds
# for sure (#2837): a name it binds on every way through its body, before
# any `return`, holds what the closure gave it after the call. Its stores of
# a view already taint the name from where it is written on, so the call
# only ever takes views away. The name is the function's own when the
# function binds it ahead of the closure, in a block around it, and the
# closure does not declare one of its own first.
cat > "$TMP/closure_rebinds.ae" <<'AE'
struct Holder {
    data: int[]
}

pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        v = make([]int, 4)
    }
    reset()
    return v
}

field() -> Holder {
    arr = [1, 2, 3]
    h = Holder { data: arr }
    reset = || {
        h.data = make([]int, 6)
    }
    reset()
    return h
}

both(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        if n > 0 {
            v = make([]int, 5)
        } else {
            v = make([]int, 7)
        }
    }
    reset()
    return v
}

arms(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        match n {
            0 -> { v = make([]int, 8) }
            _ -> { v = make([]int, 9) }
        }
    }
    reset()
    return v
}

main() {
    a = pick()
    h = field()
    b = both(1)
    c = arms(0)
    println("closure rebinds ${a.len} ${h.data.len} ${b.len} ${c.len}")
    free(a)
    free(h.data)
    free(b)
    free(c)
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run closure_rebinds.ae 2>&1)
case "$out" in
    *"closure rebinds 4 6 5 8"*) ;;
    *) echo "  [FAIL] closure_rebinds: not \"closure rebinds 4 6 5 8\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# Re-bound back to a view, whether at the end, under a loop, in a match arm
# or by a nested closure the body calls: the store taints the name, and the
# call clears nothing that counts.
cat > "$TMP/closure_rebind_loop.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        v = make([]int, 4)
        i = 0
        while i < n {
            v = arr
            i = i + 1
        }
    }
    reset()
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused closure_rebind_loop 13:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_rebind_arm.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        v = make([]int, 4)
        match n {
            0 -> { v = arr }
            _ -> { }
        }
    }
    reset()
    return v
}

main() {
    println("${pick(0).len}")
}
AE
refused closure_rebind_arm 12:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_nested_back.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        v = make([]int, 4)
        inner = || {
            v = arr
        }
        inner()
    }
    reset()
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_nested_back 12:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# A closure written before `let v` binds a `v` of its own: the call leaves
# the function's `v` as it was.
cat > "$TMP/closure_own_v.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    reset = || {
        v = make([]int, 4)
        println("${v.len}")
    }
    let v: int[] = arr
    reset()
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_own_v 9:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# The callee is the closure the name holds at the call: one bound in a
# branch the call is not in is not followed, and neither is a body that
# may return before its re-bind.
cat > "$TMP/closure_branch_bound.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || { }
    if n > 0 {
        reset = || {
            v = make([]int, 4)
        }
    }
    reset()
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused closure_branch_bound 11:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_module_fn.ae" <<'AE'
reset() {
    println("the module's reset")
}

pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    if n > 0 {
        reset = || {
            v = make([]int, 4)
        }
    }
    reset()
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused closure_module_fn 14:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_returns_first.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        if n > 0 {
            return
        }
        v = make([]int, 4)
    }
    reset()
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused closure_returns_first 11:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# A `try` handler starts from the state after any statement of its body:
# the panic may come after `v = arr` and before the re-bind, a statement's
# own (the `make` may panic) or a closure call's. Joined with the body's end
# only, both were accepted and returned a slice of the frame.
cat > "$TMP/try_rebind.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 2)
    try {
        v = arr
        v = make([]int, n)
    } catch e {
        println(e)
    }
    return v
}

main() {
    println("${pick(4).len}")
}
AE
refused try_rebind 10:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_try.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 2)
    reset = || {
        v = make([]int, 4)
    }
    try {
        v = arr
        reset()
    } catch e {
        println(e)
    }
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_try 13:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# Re-bound back to a view after the `make`, re-bound on one branch only, or
# called on one path only: a view may stand after the call.
cat > "$TMP/closure_rebind_back.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        v = make([]int, 4)
        v = arr
    }
    reset()
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_rebind_back 9:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_if.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        if n > 0 {
            v = make([]int, 4)
        }
    }
    reset()
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused closure_if 10:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/call_maybe.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = arr
    reset = || {
        v = make([]int, 4)
    }
    if n > 0 {
        reset()
    }
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused call_maybe 10:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# A closure that may store a slice of the frame's storage into one of its
# names gives that name a view from where the closure is written on,
# whenever it is called, or whether. A store a closure makes through a
# pointer is judged as the same store written in the function is.
cat > "$TMP/closure_stores.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 4)
    setview = || {
        v = arr
    }
    setview()
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_stores 8:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_never_called.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 4)
    setview = || {
        v = arr
    }
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_never_called 7:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_ptr_store.ae" <<'AE'
struct Holder {
    data: int[]
}

pick() -> Holder {
    arr = [1, 2, 3]
    h = Holder { data: make([]int, 2) }
    hp = &h
    setv = || {
        hp.data = arr
    }
    setv()
    return h
}

main() {
    println("${pick().data.len}")
}
AE
refused closure_ptr_store 10:19 "a field of \`hp\`, which may outlive 'pick', is given by this closure a slice of the storage of 'pick' (the array \`arr\`)"

cat > "$TMP/closure_safe.ae" <<'AE'
fresh() -> int[] {
    let v: int[] = make([]int, 4)
    reset = || {
        v = make([]int, 5)
    }
    reset()
    return v
}

summed() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 4)
    total = 0
    add = || {
        total = total + arr[0] + arr[2]
    }
    add()
    v[0] = total
    return v
}

main() {
    a = fresh()
    b = summed()
    println("closure safe ${a.len} ${b[0]}")
    free(a)
    free(b)
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run closure_safe.ae 2>&1)
case "$out" in
    *"closure safe 5 4"*) ;;
    *) echo "  [FAIL] closure_safe: not \"closure safe 5 4\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# Only a view of the frame's own storage taints: a closure storing a slice
# parameter, a slice of one, a field given one, a closure parameter the
# closure is called with a non-view for, a slice of a `make` buffer, a local
# holding one, a module-level `var` or `[]` leaves the name as it was.
cat > "$TMP/closure_not_views.ae" <<'AE'
struct Holder {
    data: int[]
}

var gs: int[] = null

from_param(xs: int[]) -> int[] {
    let v: int[] = make([]int, 2)
    set = || {
        v = xs
    }
    set()
    return v
}

from_param_slice(xs: int[]) -> int[] {
    let v: int[] = make([]int, 2)
    set = || {
        v = xs[0..3]
    }
    set()
    return v
}

field_from_param(xs: int[]) -> Holder {
    h = Holder { data: make([]int, 1) }
    set = || {
        h.data = xs
    }
    set()
    return h
}

closure_param(xs: int[]) -> int[] {
    let v: int[] = make([]int, 2)
    set = |s: int[]| {
        v = s
    }
    set(xs)
    return v
}

from_buffer() -> int[] {
    buf = make([]int, 8)
    let v: int[] = make([]int, 2)
    set = || {
        v = buf[0..4]
    }
    set()
    return v
}

from_local() -> int[] {
    a = make([]int, 5)
    let v: int[] = make([]int, 2)
    set = || {
        v = a
    }
    set()
    return v
}

from_global() -> int[] {
    let v: int[] = make([]int, 2)
    set = || {
        v = gs
    }
    set()
    return v
}

to_empty() -> int[] {
    let v: int[] = make([]int, 2)
    set = || {
        v = []
    }
    set()
    return v
}

main() {
    xs = make([]int, 6)
    gs = make([]int, 7)
    println("safe ${from_param(xs).len} ${from_param_slice(xs).len} ${field_from_param(xs).data.len} ${closure_param(xs).len} ${from_buffer().len} ${from_local().len} ${from_global().len} ${to_empty().len}")
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run closure_not_views.ae 2>&1)
case "$out" in
    *"safe 6 3 6 6 4 5 7 0"*) ;;
    *) echo "  [FAIL] closure_not_views: not \"safe 6 3 6 6 4 5 7 0\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

cat > "$TMP/closure_local_view.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 2)
    set = || {
        let w: int[] = arr
        v = w
    }
    set()
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_local_view 9:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_param_view.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 2)
    set = |s: int[]| {
        v = s
    }
    set(arr)
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_param_view 8:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_nested_store.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 2)
    outer = || {
        inner = || {
            v = arr
        }
        inner()
    }
    outer()
    return v
}

main() {
    println("${pick().len}")
}
AE
refused closure_nested_store 11:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

cat > "$TMP/closure_in_loop.ae" <<'AE'
pick(n: int) -> int[] {
    arr = [1, 2, 3]
    let v: int[] = make([]int, 2)
    i = 0
    while i < n {
        set = || {
            v = arr
        }
        set()
        i = i + 1
    }
    return v
}

main() {
    println("${pick(1).len}")
}
AE
refused closure_in_loop 12:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# #2846: a closure's own frame ends when it returns. Its own array literal,
# stored into a variable of the frame it is written in (directly or through
# a local of its own), would view the closure's freed stack.
cat > "$TMP/closure_own_literal.ae" <<'AE'
main() {
    let v: int[] = make([]int, 3)
    set = || {
        v = [7, 8, 9]
    }
    set()
    println("${v[0]}")
}
AE
refused closure_own_literal 4:13 "\`v\`, a variable of 'main', is given by this closure a slice of its own storage (an array literal)"

cat > "$TMP/closure_own_literal_local.ae" <<'AE'
f() -> int[] {
    let v: int[] = make([]int, 2)
    st = || {
        t = [4, 5, 6]
        v = t
    }
    st()
    return v
}

main() {
    println("${f().len}")
}
AE
refused closure_own_literal_local 5:13 "\`v\`, a variable of 'f', is given by this closure a slice of its own storage (the array \`t\`)"

# #2846: a bare binding inside a closure of a name the frame does not have is
# the closure's own local, and carries a view of the frame's storage as a
# written-type one does.
cat > "$TMP/closure_inferred_local.ae" <<'AE'
f(n: int) -> int[] {
    arr = [1, 2, 3]
    let w: int[] = arr
    let v: int[] = make([]int, 2)
    st = || {
        t = w
        v = t
    }
    st()
    return v
}

main() {
    println("${f(1).len}")
}
AE
refused closure_inferred_local 10:12 "'f' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# #2846: a closure the frame binds, returning a view of the frame's storage:
# its call's result is that view.
cat > "$TMP/closure_call_result.ae" <<'AE'
pick() -> int[] {
    arr = [1, 2, 3]
    get = || {
        let w: int[] = arr
        return w
    }
    return call(get)
}

main() {
    println("${pick().len}")
}
AE
refused closure_call_result 7:12 "'pick' returns a slice of its own storage (what \`get\` returns, a slice of it)"

# The closure's own slices used inside it, a buffer the closure makes stored
# out, and a closure returning a `make` buffer stay accepted.
cat > "$TMP/closure_own_ok.ae" <<'AE'
fill() -> int[] {
    let v: int[] = make([]int, 2)
    st = || {
        t = [4, 5, 6]
        total = t[0] + t[2]
        v = make([]int, total)
    }
    st()
    return v
}

fresh() -> int[] {
    get = || {
        return make([]int, 3)
    }
    return call(get)
}

main() {
    println("own ok ${fill().len} ${fresh().len}")
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run closure_own_ok.ae 2>&1)
case "$out" in
    *"own ok 10 3"*) ;;
    *) echo "  [FAIL] closure_own_ok: not \"own ok 10 3\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# A literal of string constants returned is refused too (the array of
# pointers is in the frame), and the hint names the form that is not:
# `const NAMES[] = [...]`, static storage in the function or the module.
cat > "$TMP/names_literal.ae" <<'AE'
names() -> string[] {
    return ["a", "b", "c"]
}

main() {
    println("${names().len}")
}
AE
refused names_literal 2:12 "'names' returns a slice of its own storage (an array literal)"
out=$(cd "$TMP" && "$AE" check names_literal.ae 2>&1)
case "$out" in
    *'const NAMES[] = [...]'*) ;;
    *) echo "  [FAIL] names_literal: the hint does not name const NAMES[]:"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac
cat > "$TMP/names_const.ae" <<'AE'
const KINDS[] = ["x", "y"]

names() -> string[] {
    const NAMES[] = ["a", "b", "c"]
    return NAMES
}

kinds() -> string[] {
    return KINDS
}

main() {
    n = names()
    k = kinds()
    println("const ok ${n.len} ${n[2]} ${k.len} ${k[1]}")
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run names_const.ae 2>&1)
case "$out" in
    *"const ok 3 c 2 y"*) ;;
    *) echo "  [FAIL] names_const: not \"const ok 3 c 2 y\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# `xs.push(v)` stores `v`: onto a module-level slice of slices it leaves
# the frame as a store to the global does. An array pushed onto a slice of
# slices is a slice of it, as in any slice slot (left an array, its row was
# C's `{1, 2}` where a slice was wanted, and did not build).
cat > "$TMP/push_global.ae" <<'AE'
var rows: long[][] = []

fill() {
    rows.push([1, 2, 3])
}

main() {
    fill()
    println("${rows.len}")
}
AE
refused push_global 4:15 "the module-level \`rows\` is given a slice of the storage of 'fill' (an array literal)"

# A typed declaration of a module-level \`var\`'s name binds the global, as
# a bare binding does: a view of the frame stored that way leaves it (it
# was taken for a new local, and the slice outlived the frame unrefused).
cat > "$TMP/typed_global.ae" <<'AE'
var held: long[] = []

keep() {
    long[3] arr = [1, 2, 3]
    long[] held = arr
}

main() {
    keep()
    println("${held.len}")
}
AE
refused typed_global 5:19 "the module-level \`held\` is given a slice of the storage of 'keep' (the array \`arr\`)"

# A function that stores its slice parameter where it outlives the call
# keeps what it is given, and so does one that hands it to such a function:
# a slice of the caller's storage given to either dangled once the caller
# returned (the rows read back as stack addresses).
cat > "$TMP/kept_param.ae" <<'AE'
var kept: long[][] = []

keep(xs: long[]) {
    kept.push(xs)
}

pass_on(ys: long[]) {
    keep(ys)
}

fill() {
    pass_on([4, 5, 6])
}

main() {
    fill()
    println("${kept.len}")
}
AE
refused kept_param 12:13 "'fill' gives \`pass_on\` a slice of its own storage (an array literal), and \`pass_on\` keeps it past the call"

cat > "$TMP/kept_field.ae" <<'AE'
struct Box {
    rows: long[][]
}

put(b: *Box, xs: long[]) {
    b.rows.push(xs)
}

fill(b: *Box) {
    long[2] arr = [7, 8]
    put(b, arr)
}

main() {
    b = Box { rows: [] }
    fill(&b)
    println("${b.rows.len}")
}
AE
refused kept_field 11:12 "'fill' gives \`put\` a slice of its own storage (the array \`arr\`), and \`put\` keeps it past the call"

cat > "$TMP/push_returned.ae" <<'AE'
rows() -> long[][] {
    long[][] out
    out.push([1, 2])
    return out
}

main() {
    r = rows()
    println("${r.len}")
}
AE
refused push_returned 4:12 "'rows' returns a slice of its own storage (\`out\`, which holds a slice of it)"

# Rows pushed onto a local and used while the function runs, a literal given
# to a function that only reads it, and a `make` buffer given to one that
# keeps it, compile and run.
cat > "$TMP/push_local.ae" <<'AE'
var kept: long[][] = []

keep(xs: long[]) {
    kept.push(xs)
}

total(xs: long[]) -> long {
    long t = 0
    for x in xs {
        t = t + x
    }
    return t
}

sum_rows() -> float {
    float[][] out
    out.push([1.0, 2.0])
    p = [3.0, 4.0]
    out.push(p)
    t = 0.0
    for r in out {
        for x in r {
            t = t + x
        }
    }
    return t
}

main() {
    m = make([]long, 3)
    m[0] = 4
    keep(m)
    println("push ok ${sum_rows()} ${total([1, 2, 3])} ${kept[0][0]}")
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run push_local.ae 2>&1)
case "$out" in
    *"push ok 10 6 4"*) ;;
    *) echo "  [FAIL] push_local: not \"push ok 10 6 4\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# A closure that is passed on is called from anywhere, so a parameter it stores
# may be a view of the function's storage: only when the function has some. A
# closure stored from `done: fn` in one with no array was refused.
cat > "$TMP/passed_on_no_storage.ae" <<'AE'
import std.heap

struct W { tell: fn }
struct H { ask: fn }

made(w: @keep *W) -> H {
    return H { ask: |done: @keep fn| { w.tell = done } }
}

nested(w: @keep *W) -> H {
    return H { ask: |done: @keep fn| {
            set = |d: @keep fn| { w.tell = d }
            set(done)
        } }
}

main() {
    w = heap.new(W)
    h = made(w)
    f = h.ask
    call(f, |k: int| { println("told ${k}") })
    call(w.tell, 7)
    h2 = nested(w)
    g = h2.ask
    call(g, |k: int| { println("nested ${k}") })
    call(w.tell, 8)
    heap.free(w)
}
AE
out=$(cd "$TMP" && AETHER_HOME="$ROOT" "$AE" run passed_on_no_storage.ae 2>&1)
case "$out" in
    *"told 7"*"nested 8"*) ;;
    *) echo "  [FAIL] passed_on_no_storage: not \"told 7\" and \"nested 8\":"
       echo "$out" | sed 's/^/        /'
       fails=$((fails + 1)) ;;
esac

# With an array of its own, it may be: `give` calls the closure with one.
cat > "$TMP/passed_on_storage.ae" <<'AE'
give(set: fn, xs: int[]) { call(set, xs) }

pick() -> int[] {
    let arr: int[3] = [1, 2, 3]
    let v: int[] = make([]int, 2)
    give(|s: int[]| { v = s }, arr)
    return v
}

main() { println("${pick().len}") }
AE
refused passed_on_storage 7:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

# The array may be a closure's own, which the closure nested in it is given.
cat > "$TMP/passed_on_inner_storage.ae" <<'AE'
pick() -> int[] {
    let v: int[] = make([]int, 2)
    outer = || {
        let arr: int[3] = [1, 2, 3]
        inner = |s: int[]| { v = s }
        inner(arr)
    }
    outer()
    return v
}

main() { println("${pick().len}") }
AE
refused passed_on_inner_storage 9:12 "'pick' returns a slice of its own storage (\`v\`, which holds a slice of it)"

[ "$fails" -eq 0 ] || exit 1
echo "  [PASS] slice_escape: a slice of a function's own storage stays in it"
