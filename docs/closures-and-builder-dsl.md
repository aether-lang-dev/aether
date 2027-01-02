# Closures and Builder-Style DSL in Aether

Aether supports closures, trailing blocks, and a builder-style DSL pattern inspired by
Smalltalk's blocks, Ruby's blocks/procs, and Groovy's closures. This document is the
primer for that pseudo-declarative style. It has two halves:

- **What the language offers.** The four trailing-block forms (immediate, closure,
  `callback` and `quote`), the two kinds of function that take them (regular and
  `builder`), and the machinery behind them: the builder context stack, `_ctx`
  injection, receiver scoping, ref cells and UFCS.
- **Where it is used.** [The idioms across the Aether family](#the-idioms-across-the-aether-family)
  shows each form at work in a real program: a test suite, a server's config, a
  build file, an infrastructure composition, a UI, a 3D scene, GPU shaders and
  compute kernels.

`quote`, the form that hands a block over as a tree instead of running it, has a
reference of its own, [quote.md](quote.md); this page introduces it and links there.

The compact name for this whole language feature, closures + trailing blocks executing
in the caller's context to give pseudo-declarative scripts, is **"DSL with scope"**,
the term Yukihiro "Matz" Matsumoto (Ruby's creator) said he's always used for it. See
[Paul Hammant's "That Ruby and Groovy Language Feature" (2024-02-14)][matz-dsl-scope]
for the genealogy from Smalltalk through Ruby, Groovy, Kotlin, SwiftUI, and the
side-by-side calculator-app comparison across each.

(Another lens on the same idea, less catchy but mechanically descriptive: *"closure
with context"*, the trailing block is a closure that runs with an implicit
context object available to its body, which is what `_ctx: ptr` injection and the
builder context stack provide in Aether.)

[matz-dsl-scope]: https://paulhammant.com/2024/02/14/that-ruby-and-groovy-language-feature

## Quick reckoner (LLM cheat-sheet)

Two **independent** axes describe every trailing-block usage:

**Axis 1, Trailing-block form (what the *caller* writes after `)`):**

| Form | Syntax | Runs | Captures |
|------|--------|------|----------|
| **Immediate** | `func() { body }` | Inline, as DSL structure | Sees enclosing scope directly (it's just inline code) |
| **Closure (parameterised)** | `func() \|x\| { body }` or `\|x\| -> expr` | Later, when invoked via `call(...)` | Explicit parameters; captures enclosing locals: shared when a closure sets one, copied when they are only read |
| **Callback** | `func() callback { body }` (optionally `callback \|x\|` or `callback \|x\| -> expr`) | Later, when invoked via `call(...)` | Implicit capture of enclosing-scope locals (closure with no required params) |
| **Quote** | `func() quote \| x: T \| { body }` (or `quote -> expr`, `quote { body }`) | Never: the function receives a tree describing the body ([quote.md](quote.md)) | Each enclosing variable read is a capture whose cell is the variable itself |

**Axis 2, Trailing-block-accepting function (what the *definition* declares):**

| Flavour | Definition | Order | Block provides | Function provides |
|---------|------------|-------|----------------|--------------------|
| **Regular** | plain `func(...)` (often `_ctx: ptr` for auto-injection) | Function first, then block | Decoration / children | The container/value to fill |
| **Builder** | `builder func(...)` (optionally `with <factory>` for the config object) | **Block first**, then function | Configuration (a config object filled via setter calls) | The action that uses the filled config |

**The axes multiply.** Any of the three forms that run (immediate, closure, callback) on
the call side can target either flavour on the definition side, giving six legal
combinations. Builder is not a trailing-block form. It's a function-side contract that
any of those three forms can attach to. The fourth form, `quote`, is outside the second
axis: its block never runs, and the function (whose last parameter is a `quote.Tree`)
reads it as a tree instead ([Quote blocks](#quote-blocks-code-as-data), [quote.md](quote.md)).

**Related supporting machinery (covered later):**

- **Builder context stack** (`_ctx: ptr` auto-injection, `builder_context()`, `_aether_ctx_push/pop`)
  wires parents to children automatically inside Immediate trailing blocks.
- **Block-receiver scoping**, `receiver.method(...) { body }` falls back through `<receiver>_<name>` for bare-name calls inside `body`.
- **Ref cells** (`ref(v)` / `ref_get` / `ref_set`), shared mutable state for what isn't a captured local (a captured local that a closure sets is shared already).
- **Boxed closures** (`box_closure` / `unbox_closure`), heap-allocate a closure so it can be stored in `std.list` / struct fields.
- **`fn` type**, the parameter type for "this function takes a closure"; invoked with `call(fn_var, args...)`.

**Same-line rule** (line 100+): a trailing block is attached to a call only when `{`
appears on the same line as the call's closing `)`. A `{` on the next line is an
independent block. This is what stops `result = build()\n{ ... }` from greedily
consuming the bare block as `build`'s closure. The `()` is never optional:
`serve { port(1) }` is the name `serve` and then a bare block, and a
function's name alone as a statement calls nothing, so it is an error at
the name, bare or qualified (`my_lib.serve`), that says to write
`serve() { ... }` (#3188).

**Separate axis, fluent method chaining (UFCS):** the two axes above are the
*block* DSL (a trailing block fills structure). The *value-chain* primitive is
orthogonal: `x.f(args)` desugars to `f(x, args)` when `f`'s first parameter
matches `typeof(x)`, so calls chain left-to-right
(`expect(5).to_equal(5).to_be_gt(0)`). It works on imported library surfaces
and is a strict last-resort that never shadows a module/field call. See
[Fluent Method Chaining (UFCS)](#fluent-method-chaining-ufcs).

## Background

The builder-style DSL pattern, where nested blocks of code describe structure
declaratively while retaining full imperative power, originated in Smalltalk's
block-based APIs, was popularized by Ruby (Shoes, Sinatra, RSpec), and refined by
Groovy (SwingBuilder, MarkupBuilder). Kotlin (Compose, TornadoFX) and Swift (SwiftUI)
carry the tradition forward.

The defining characteristic: **functions accept trailing blocks that execute in the
context of the caller**, creating a nested, readable structure without explicit
parent-child wiring.

## Closure Syntax

Aether closures use pipe-delimited parameters with arrow or block bodies:

```aether,fragment
// Arrow closure (single expression, returns value)
doubler = | x: int | -> x * 2

// Arrow closure with a block: returns its last value, as a function's
// `-> { ... }` body does
scaled = | x: int | -> {
    y = x * 3
    y + 1
}

// An arrow body that ends in a statement returns nothing: an assignment
// (`count = count + 1`, `count += 1`, a new local), a call of a function
// that returns nothing, or a `match` whose arms all end in one. This one
// stores into the captured `count`.
count = 0
bump = || -> { count = count + 1 }

// Block closure (multiple statements; returns only what it `return`s)
greeter = | name: string | {
    println("Hello ${name}")
}

// No-parameter closure
action = || {
    println("done")
}
```

Closures capture variables from their enclosing scope:

```aether,fragment
base = 100
adder = | x: int | -> x + base    // captures 'base'
result = call(adder, 42)         // 142
```

What a capture is depends on what the closures do with it:

- **A local that some closure sets is shared.** The function and every closure
  that captures it, those made inside other closures too, read and write one
  variable, whoever sets it and whenever. Setting is `n = ...`, `n += 1`, a
  `push` into a slice, or a store into a field of a struct or an element of a
  `T[N]` array that the variable holds by value.
- **A local that closures only read is copied** when the closure is made. The
  function may set it afterwards, and the closure keeps what it had. A handle or a
  pointer is copied too, so both still reach the one thing it points at.

```aether
main() {
    copied = 1
    show = || { println("copied ${copied}") }
    copied = 2
    show()

    shared = 1
    add = || { shared = shared + 1 }
    tell = || { println("shared ${shared}") }
    shared = 5
    add()
    tell()
    println("and here ${shared}")
}
```
```output
copied 1
shared 6
and here 6
```

## Invoking Closures

Use the `call()` builtin:

```aether,fragment
doubler = | x: int | -> x * 2
result = call(doubler, 21)    // 42
```

A `fn` with no signature, a parameter `f: fn` or a struct's field, says nothing of
what the closure takes and returns. The place the result goes into says it: a typed
binding (`let s: string = call(f)`), a cast (`call(f) as *P`, `call(f) as bool`), a `return`, an argument,
a field, each also through the branches of an `if` or a `match`. With nothing to say it,
as in `s = call(f)`, the result is an `int`, and the compiler warns. An array given to
such a closure reaches a slice parameter (`names: string[]`) with its length.

A closure-typed local is called directly too, `doubler(21)`, and so is a closure kept in a struct field (`cb: fn`): `h.cb(21)` is the same call as `call(h.cb, 21)`, on a struct value or through a pointer to one.

## Closures as Function Parameters

Functions declare closure parameters with the `fn` type:

```aether
apply(x: int, f: fn) {
    return call(f, x)
}

apply_twice(x: int, f: fn) {
    return call(f, call(f, x))
}

main() {
    doubler = | x: int | -> x * 2
    println(apply(21, doubler))         // 42
    println(apply_twice(3, doubler))    // 12
}
```

## Trailing Blocks

Any function call can be followed by a block `{ ... }`. This is the foundation of
the builder DSL pattern:

```aether,fragment
setup("config") {
    println("initializing")
    // arbitrary code here
}
```

There are four forms with different semantics: the immediate block, which runs
inline; the closure and the `callback`, which make a closure to run later; and the
`quote`, which is never run but handed over as a tree.

### Immediate blocks (DSL structure)

A bare `{ }` after a function call runs immediately, inline:

```aether,fragment
panel("title") {
    button("OK")       // runs now, during construction
    button("Cancel")
}
```

Because the block runs inline, it is not a function of its own: a `return` in
it returns from the function the call is written in, and is one of that
function's returns. A function with no written result type whose only `return`
with a value is in a trailing block returns that value, typed from it, and one
that returns a value from a block on one path must return one on every path
(the missing-return check). Inside a closure, a block's `return` is the
closure's.

```aether,run
scope(tag: int) -> int {
    return tag
}

first_positive(a: int, b: int) {
    scope(1) {
        if a > 0 {
            return a
        }
    }
    return b
}

main() {
    println("${first_positive(3, 4)} ${first_positive(0, 4)}")
}
```
```output
3 4
```

### Same-line rule for trailing blocks

A trailing block `{ ... }` is recognised as part of a function call only
when `{` appears on the **same source line** as the call's closing `)`.
A `{` on a later line is parsed as an independent block, not as a
trailing closure for the preceding call.

```aether,fragment
result = build() { ... }    // trailing closure of build()

result = build()
{ ... }                     // independent block, runs after build()
```

Why: this rule lets ordinary statements like

```aether,fragment
base_body = read_blob(repo, sha)
{
    n = string.length(base_body)
    // …
}
```

keep the obvious lexical scoping, the bare block sees `base_body`,
because it was never folded into `read_blob`'s argument list. Without
the same-line rule, the parser greedily consumed any `{` that followed
a call as a trailing closure (whether the call was an assignment RHS
or a statement), and the block body could not see the variable being
declared by the enclosing assignment.

When a `{` on a later line follows a call directly, the compiler emits
a warning suggesting the user move the `{` to the call's line if they
intended a trailing closure. This makes the typical foot-gun
(intending a closure but writing the brace on the next line)
self-diagnosing.

### Closure blocks (callbacks)

A `|| { }` or `|params| { }` after a function call creates a real closure that is
passed as an argument, it runs later when invoked:

```aether,fragment
save_handler = || { println("saved!") }
button("Save", save_handler)

// Later...
call(save_handler)    // prints "saved!"
```

This mirrors Groovy's `actionPerformed: { ... }` pattern.

### Callback blocks

The `callback` keyword before a trailing block creates a real closure (hoisted,
with variable capture) without requiring explicit parameters. This is the third
trailing-block mode; the fourth, `quote`, is [below](#quote-blocks-code-as-data):

| Mode | Syntax | Semantics |
|------|--------|-----------|
| Immediate | `func() { block }` | Runs inline as DSL structure |
| Closure | `func() \|x\| { block }` | Real closure with explicit params |
| Callback | `func() callback { block }` | Real closure, captures from scope |
| Quote | `func() quote \| x: T \| { block }` | Not run: handed over as a tree ([quote.md](quote.md)) |

```aether,fragment
counter = ref(0)

btn("increment") callback { ref_set(counter, ref_get(counter) + 1) }
btn("decrement") callback { ref_set(counter, ref_get(counter) - 1) }
```

The callbacks capture `counter` from the enclosing scope. No need to thread it
through as an explicit parameter. At the call site, `call(handler)` is enough.

Callback blocks also support explicit params and arrow bodies:

```aether,fragment
// With params, invoked as call(adder, 3, 4)
store(action) callback | a: int, b: int | { return a + b }

// Arrow body, shorthand for single-expression callbacks
store(action) callback | x: int | -> x * 2
```

### Quote blocks (code as data)

The other three forms run the block, now or later. `quote` hands it over unrun. The
compiler type-checks the block as ordinary Aether, then passes the function a
**tree describing it**: each node with the type the checker gave it, each call
recorded rather than made, and each outer variable the block reads as a capture whose
cell is the variable itself. The receiving function's last parameter is a
`quote.Tree`, and what it does with the tree is library code: write it out as GLSL,
SQL or C, evaluate it, print it.

```aether,run
import std.quote

where(table: string, t: quote.Tree) {
    defer quote.free(t)
    println("${table}: ${quote.to_source(t)}")
    println("captures ${quote.capture_count(t)}, limit is ${quote.get_int(quote.capture_named(t, "limit"))}")
}

main() {
    limit = 30
    where("people") quote | age: int | -> age > limit
}
```
```output
people: | age: int | {
    return age > limit
}
captures 1, limit is 30
```

A query builder would turn that tree into `WHERE age > ?` with `limit` bound as the
parameter; a shader library turns its captures into uniforms, which it reads afresh
each frame because the cell is the variable. `@quotable` marks a helper function
whose body travels in the tree too, so a back end can write it out beside the
quote. The subset a quote may contain, the node kinds, captures, helpers, the
hash and the errors are in [quote.md](quote.md); its first real user, ae3d's
shaders and compute kernels, is [below](#3d-scenes-shaders-and-kernels-ae3d).

## DSL Block Receiver Scoping

When a trailing closure is bound to a member-access call,
`receiver.method(args) { body }` bare-name function references
inside `body` fall back through the receiver's namespace before
erroring as undefined. Resolution order:

1. A name the program binds itself, walking out from the block: the
   block's own locals and closure params, the locals and parameters of
   the function (and of any block) it is written in, and the program's
   own top-level functions, types, constants and `var`s, declared before
   or after the call.
2. `<receiver>_<name>`, the innermost block's receiver first, then the
   receivers of the blocks around it.
3. What else the file scope holds: builtins, names the program's imports
   bound.
4. Otherwise: undefined-name error.

So a program's own function comes before the receiver's of the same
name: in `blk.run("x") { return note(n) }` beside the program's
`note(n: int) -> int`, `note` is the program's, and the function returns
its int. Where the program binds nothing of that name, `note` is
`blk.note`. A local of the name hides the receiver's function as it hides
the program's own outside a block: `note = 3` and then `note(n)` in the
block is refused, naming `blk.note`; call it `blk.note(n)` or rename the
local. Inside a module's body, the module's own functions are its
program.

Pre-fix, every downstream project consuming an SDK module had to
write a two-line import preamble:

```aether,fragment
import bash
import bash (script, jobs, env)        // ← this companion line

main() {
    b = build.start()
    bash.test(b) {
        script("test_a.sh")             // resolves via the (script, jobs, env) tuple
        jobs(8)
    }
}
```

Post-fix, the second `import bash (...)` line is unnecessary,
bare-name calls inside the trailing block fall back to
`bash_script` / `bash_jobs` automatically:

```aether,fragment
import bash

main() {
    b = build.start()
    bash.test(b) {
        script("test_a.sh")             // resolves via the receiver fallback
        jobs(8)                         // (no companion import needed)
    }
}
```

Pure additive. Existing code with explicit selective imports
keeps working unchanged; existing qualified calls
(`bash.script("x")` inside the block) still resolve via the
`module.func` path; the program's own definitions (locals, parameters,
top-level functions) still shadow the receiver fallback.

Receiver resolution: the prefix is checked first as a visible
namespace (the `bash` case above); if not, the prefix's typed-value
struct name (e.g. `b: Builder` → receiver = `Builder`).

Nested DSL blocks stack naturally: `outer.method(o) { mark("o");
inner.method(i) { note("i") } }` resolves `mark` as
`outer_mark` and `note` as `inner_note` the inner block's
receiver wins for inner-namespace names; outer's receiver applies
to outer-namespace names. A name the program binds comes before both.

## Higher-Order Functions

Closures enable functional patterns with standard library collections:

```aether
import std.list

// User-defined each, map, filter
each(l: ptr, f: fn) {
    n = list.size(l)
    for (i = 0; i < n; i++) {
        val, _ = list.get(l, i)    // list.get returns (value, err)
        call(f, val)
    }
}

map(l: ptr, f: fn) {
    result = list.new()
    n = list.size(l)
    for (i = 0; i < n; i++) {
        val, _ = list.get(l, i)
        list.add(result, call(f, val))
    }
    return result
}

filter(l: ptr, f: fn) {
    result = list.new()
    n = list.size(l)
    for (i = 0; i < n; i++) {
        val, _ = list.get(l, i)
        if call(f, val) != 0 { list.add(result, val) }
    }
    return result
}

main() {
    nums = list.new()
    list.add(nums, 1)
    list.add(nums, 2)
    list.add(nums, 3)
    list.add(nums, 4)
    list.add(nums, 5)

    each(nums) | x: int | { print("${x} ") }
    // 1 2 3 4 5

    doubled = map(nums) | x: int | -> x * 2
    // [2, 4, 6, 8, 10]

    big = filter(nums) | x: int | -> x > 2
    // [3, 4, 5]
}
```

## Builder Context Stack

When a function call has a trailing block, Aether automatically pushes the function's
return value onto a **builder context stack** before executing the block, and pops it
when the block is left, however it is left: falling off the end, a `return` from
inside it, or a `break`/`continue` to a loop outside it. The pop runs after the
block's own `defer`s. Library functions can access the current context via
`builder_context()`. A value that is no number or pointer (a struct, a tuple, an
optional, a sum, an array, a closure) cannot be a context: the block of such a
call runs after it with a null one.

This enables automatic parent-child wiring without the caller specifying parents:

```aether
import std.list

frame(title: string) {
    children = list.new()
    return children
}

// _ctx: ptr as first param means "auto-inject builder context"
panel(_ctx: ptr, title: string) {
    children = list.new()
    if _ctx != null { list.add(_ctx, children) }
    return children
}

button(_ctx: ptr, label: string) {
    if _ctx != null { list.add(_ctx, 1) }
}

main() {
    root = frame("App") {
        panel("Controls") {
            button("OK")
            button("Cancel")
        }
    }
    // root -> [panel_children -> [button, button]]
}
```

## Invisible Context Injection

The `_ctx: ptr` convention is the key to making builder DSLs feel declarative.
When a function's first parameter is named `_ctx` with type `ptr`:

1. **The parameter is hidden from callers**, it doesn't count toward arity:
   in a trailing block the call gives the parameters after `_ctx`, and any
   defaults among them fill what it leaves out (`item("a")` for
   `item(_ctx, name, kind = "plain")`). A call that passes the context
   itself first (`_ctx` or `builder_context()`), or gives every parameter,
   passes it explicitly
2. **Inside trailing blocks**, the compiler auto-injects `builder_context()` as the
   first argument
3. **Outside trailing blocks**, the function can still be called explicitly with a
   context value

This means the user writes:

```aether,fragment
frame("Address") {
    panel("Enter your address:") {
        label("Street:")
        textfield("Evergreen Terrace", 20)
        label("Number:")
        textfield("742", 5)
    }
    panel("Actions") {
        button("Save")
        button("Cancel")
    }
}
```

And the compiler generates:

```c
frame("Address");
_aether_ctx_push(frame_result);
{
    panel(_aether_ctx_get(), "Enter your address:");
    _aether_ctx_push(panel_result);
    {
        label(_aether_ctx_get(), "Street:");
        textfield(_aether_ctx_get(), "Evergreen Terrace", 20);
        // ...
    }
    _aether_ctx_pop();
    // ...
}
_aether_ctx_pop();
```

## Builder Functions, "Configure Then Execute"

Regular trailing blocks run the function first, then decorate the result. **Builder
functions** flip this: the block runs first to fill a configuration, then the function
executes with that configuration.

This is the second flavor of trailing-block function, toggled by the `builder` keyword
on the definition:

| | When does it run? | Block provides | Function provides |
|---------|-------------------------------|---------------------|------------------------|
| Regular | Function first, block second | Decoration/children | The container to fill |
| Builder | Block first, function second | Configuration | The action to perform |

### Defining a builder function

```aether,fragment
import std.map

builder compile(src: string) {
    // _builder is implicitly available, it's the config the block filled
    // It's null when called without a trailing block
    rel = ""
    if _builder != null {
        if map_has(_builder, "release") == 1 {
            rel, _ = map.get_string(_builder, "release")
        }
    }
    println("compiling ${src} with release=${rel}")
}
```

The `_builder` parameter is compiler-injected (like `_ctx` for builder functions).
The caller never sees it.

### Calling a builder function

```aether,fragment
// With trailing block, block fills config, then compile() runs
compile("Main.java") {
    set_release("21")
    set_lint("all")
}

// Without trailing block, _builder is null, zero-config
compile("Test.java")
```

The call's arguments are evaluated after the block, left to right, just
before the function runs, whether the call is a statement of its own or a
value used inside an expression (`println(compile("Main.java") { ... })`).

The setter functions (`set_release`, `set_lint`) are regular DSL functions
with `_ctx: ptr` they work on whatever was pushed to the context stack. The
compiler creates the config object (currently a map), pushes it, runs the block,
pops, then calls the function with the filled config.

### Builder functions can return values

```aether,fragment
builder make_greeting(name: string): string {
    prefix = "Hello"
    if _builder != null {
        if map_has(_builder, "prefix") == 1 {
            prefix, _ = map.get_string(_builder, "prefix")
        }
    }
    return "${prefix}, ${name}!"
}

main() {
    g = make_greeting("Alice") {
        set_option("prefix", "Hi")
    }
    println(g)  // "Hi, Alice!"
}
```

### Choosing the config factory with `with`

By default, the compiler creates the config object via `map_new()`. The `with`
clause lets the SDK author specify any zero-argument factory function:

```aether,fragment
// Default, map_new
builder compile(src: string) { ... }

// List, ordered collection of flags
builder run_command(name: string) with list_new { ... }

// Custom builder, any user-defined factory
query_builder_new() {
    m = map_new()
    map_put_raw(m, "_type", "query")
    return m
}
builder execute_query(db: string) with query_builder_new { ... }
```

The factory just needs to be a zero-argument function returning `ptr`. The
trailing block's setter functions and the builder function body must agree on the
protocol, the compiler doesn't care what the object is, only that it can be
pushed to the context stack as `void*`.

### Leaving the block early

The builder takes the config when the block ends. A `return`, `break` or
`continue` that leaves the block skips the builder, so the call itself
releases the config on that way out: with `map_free` for the default
`map_new`, and with `<stem>_free` for a `<stem>_new` factory the program
defines or declares with one `ptr` parameter (`list_new` and `list_free`, or a
`query_builder_free(m: ptr)` beside `query_builder_new` above). In a nested
builder call's block, the way out releases both calls' configs. A factory
named otherwise has no release the compiler can find, and an early exit
leaves its object unreleased (#2802), so pair a custom factory with its
`_free`.

A panic that leaves the block skips the builder too. Whatever catches it, a
`try` or the barrier of an actor's step when the handler has none, the
builder context stack is put back to its depth where the panic is caught,
and the configs of the blocks the panic abandoned are released with the
same function; a block after the `try`, or the next handler on the actor's
thread, fills its own call's config. Before (#2810), each caught panic left
an entry on the stack, and after 64 of them a block's setters filled the
config of a call a panic had abandoned; until #3574 a handler that panicked
inside blocks left them on its thread's stack, unreleased.

### Generated code

For `compile("Main.java") { set_release("21") }`, the compiler generates:

```c
{
    void* _bcfg = map_new();         // 1. create config
    _aether_ctx_push(_bcfg);         // 2. push as context
    {
        set_release(_aether_ctx_get(), "21");  // 3. block fills config
    }
    _aether_ctx_pop();               // 4. pop
    compile("Main.java", _bcfg);     // 5. function runs with filled config
}
```

Compare with the regular trailing block pattern:

```c
_aether_ctx_push((void*)(intptr_t)frame("App"));  // 1. function runs
{
    panel(_aether_ctx_get(), "Controls");           // 2. block decorates
}
_aether_ctx_pop();                                  // 3. pop
```

## Ref Cells, Shared Mutable State for Closures

Aether heap-promotes a captured variable that a closure **assigns to**: the
enclosing binding and every closure capturing it then share one heap cell, so
`count = count + 1` inside a closure is visible to the outer scope and to
sibling closures (the Ruby/Groovy model). A push into a captured slice
(`xs.push(v)`) is such a write too (#3568): the outer scope sees what the
closure pushed. A simple named local needs no ref cell to share mutable state
this way. A capture the closure only reads stays a cheap aliased copy.

**Ref cells** are for shared mutable state that isn't a plain captured local:
a value passed explicitly as a `ptr` argument to callbacks (UI event
handlers), threaded through a struct field, or handed across an actor
boundary:

```aether,fragment
count = ref(0)           // heap-allocated mutable cell
defer ref_free(count)

inc = | r: ptr | { ref_set(r, ref_get(r) + 1) }

call(inc, count)         // mutates shared state
call(inc, count)
println(ref_get(count))  // 2
```

Ref cells work because the pointer is copied into each closure: all closures
holding the same pointer see the same heap location.

**API:**
- `ref(value)` create a ref cell (heap-allocated `intptr_t`)
- `ref_get(r)` read the value, as `long`: the cell is pointer-wide, so a value
  above 2^31 comes back whole
- `ref_set(r, value)` write a new value
- `ref_free(r)` free the cell (or use `defer ref_free(r)`)

### Lazy Values

`lazy` defers a computation until something asks for it, and remembers the
answer. The closure runs at most once, however many times it is forced:

```aether,fragment
expensive = || { return fib(35) }

value = lazy(expensive)
defer thunk_free(value)

println(force(value))    // runs the closure
println(force(value))    // the remembered result, no second run
```

**API:**
- `lazy(closure)` wrap a zero-argument closure in a thunk
- `force(t)` evaluate on first call, return the remembered value after, as
  `long` (the thunk holds a pointer-wide value)
- `thunk_free(t)` free the thunk (or use `defer thunk_free(t)`)

Both the cell and the thunk hold one machine word, so they carry an integer or
a pointer. A `string` or a struct goes in as a `ptr` to storage the program
owns for at least as long as the cell.

### Storing Closures in Collections

Closures are structs (not pointers), so they can't be stored directly in
`std.list`. Use `box_closure()` / `unbox_closure()` to heap-allocate:

```aether,fragment
import std.list

handlers = list.new()
action = | x: ptr | { ref_set(x, ref_get(x) + 1) }
list.add(handlers, box_closure(action))

// Later: retrieve and invoke
boxed = list.get_raw(handlers, 0)
handler = unbox_closure(boxed)
call(handler, some_ref)
```

### Interactive Calculator Example

Combining ref cells, boxed closures, and the builder DSL:

```aether,fragment
num  = ref(0)
prev = ref(0)
op   = ref(0)

digit  = | n: ptr, d: int | { ref_set(n, ref_get(n) * 10 + d) }
set_op = | n: ptr, p: ptr, o: ptr, v: int | {
    ref_set(p, ref_get(n)); ref_set(n, 0); ref_set(o, v)
}

g = grid() {
    btn("7") | n: ptr, p: ptr, o: ptr | { call(digit, n, 7) }
    btn("+") | n: ptr, p: ptr, o: ptr | { call(set_op, n, p, o, PLUS) }
    btn("=") | n: ptr, p: ptr, o: ptr | {
        v = ref_get(n); pv = ref_get(p); ov = ref_get(o)
        if ov == PLUS  { v = pv + v }
        if ov == MINUS { v = pv - v }
        ref_set(n, v); ref_set(p, 0); ref_set(o, 0)
    }
}

// Event loop: press button → invoke its callback
handler = unbox_closure(list.get_raw(list.get_raw(g, 1), cur))
call(handler, num, prev, op)
```

Each button's behavior is declared alongside the button, not in a separate
dispatch table. The ref cells provide shared mutable state across all callbacks.

## Fluent Method Chaining (UFCS)

Everything above describes the **block** DSL, a function accepts a trailing
block that fills structure (`describe("x") { ... }`). UFCS adds the
orthogonal **value-chain** primitive: calling a method on a value and getting
a value back, so calls read left-to-right like prose
(`expect(5).to_equal(5).to_be_gt(0)`). This is the shape every fluent
assertion / query / builder API is built on. It composes with the
trailing-block forms but is distinct from them.

**The rule.** `x.f(args)` desugars to `f(x, args)` when `f` is a free
function whose **first parameter type matches `typeof(x)`**. No new
declaration syntax: any existing free function whose first parameter is the
receiver type is callable in method position.

```aether,fragment
struct Subject { v: int, ok: int }
expect(n: int) -> Subject { return Subject { v: n, ok: 1 } }
// returns the receiver, so calls chain (the fluent-interface contract)
to_equal(s: Subject, want: int) -> Subject {
    ok = s.ok
    if s.v != want { ok = 0 }
    return Subject { v: s.v, ok: ok }
}

expect(5).to_equal(5)            // -> to_equal(expect(5), 5)
expect(5).to_equal(5).to_be_gt(0) // chains: each step returns a Subject
```

The receiver can be any expression, a call result (`expect(5).to_*`), a
stored value (`s = expect(5); s.to_equal(5)`), or a pointer
(`c.bump()` → `bump(c)` for `c: *Counter`, mutating in place).

**Works across the import boundary.** The fluent surface is normally provided
by a *library* and chained in *consumer* code, a test framework's matchers,
a query API's combinators. `value.method()` resolves a `method` exported by
an imported module whose first parameter matches `typeof(value)`, honoring the
same visibility as a normal qualified `mod.method(value)` call:

```aether,fragment
import assert
r = assert.expect_int(5).to_equal(5).to_be_gt(0)  // matchers imported, chain local
```

**Resolution & precedence.** UFCS is a strict *last resort*: module-qualified
calls (`string.length(s)`), struct-field access, and function-pointer-field
dispatch all keep priority. A dotted call only falls back to UFCS when it
would otherwise be an "Undefined function", so nothing that compiled before
changes meaning. Same-file functions win over imported ones; a receiver whose
type doesn't match the candidate's first parameter declines cleanly (no
silent coercion). There is no codegen change: the rewritten `f(x, args)` is an
ordinary call, and a small by-value struct threaded through an N-step chain is
N register-width copies the C backend elides, fluent chains are cheap.

**Ambient state for a facade.** A fluent facade often carries a shared
"current context" cell (set by `init()`, read by the chained matchers). Use a
module-level `var` (which persists across the import boundary) or
`std.config` for that, see [Ref Cells](#ref-cells-shared-mutable-state-for-closures)
for the closure-capture case.

## The idioms across the Aether family

Everything above is the language. This section is the style in use: each form, and
each kind of function that takes one, at work in a real program, in this repository
or in a sibling one. The snippets are taken from those programs, trimmed; each links
to its source.

| Where | What the block is | Forms used |
|---|---|---|
| [std.spec](#a-test-suite-stdspec) | a test suite | immediate (`describe`), `callback` (`it`) |
| [avn's server](#a-servers-config-avn) | a server's config | `builder` |
| [aeb](#a-build-file-aeb) | a module's build | immediate, with `_ctx` setters |
| [aeo](#an-infrastructure-composition-aeo) | a tree of VMs and containers | immediate, nested |
| [aether-ui](#a-user-interface-aether-ui) | a window | immediate, `callback` |
| [ae3d](#3d-scenes-shaders-and-kernels-ae3d) | a 3D scene; GPU shaders and kernels | immediate, nested; `quote` with `@quotable` helpers |

### A test suite: std.spec

`std.spec`, Aether's BDD framework (grown from
[aeocha](https://github.com/aether-lang-dev/aeocha)), is the smallest example and the
one in this tree. `describe` takes an immediate block, so the cases register as it
runs; each `it` takes a `callback`, so its body runs later, when the suite does
([std/spec/README.md](../std/spec/README.md)):

```aether,fragment
fw = spec.init()

spec.describe(fw, "arithmetic") {
    spec.it("adds") callback {
        spec.assert_eq(2 + 2, 4, "2+2")
    }
}

return spec.run_summary(fw)
```

### A server's config: avn

[avn](https://github.com/aether-lang-dev/avn), the Subversion port, starts its
server with a `builder` function. The operator's config is the trailing block, an
ordinary Aether program ([Config IS Code](config-is-code.md)):

```aether,fragment
avnserver.serve() {
    host("127.0.0.1")
    port(9990)
    superuser_token(os.getenv("SUPER_TOKEN"))   // computed when the config runs
    repo("alpha", "/srv/alpha")
}
```

The definition is two lines: the block fills `_builder`, then the body hands it to
the same function the explicit API uses
([avnserver/module.ae](https://github.com/aether-lang-dev/avn/blob/main/avnserver/module.ae)):

```aether,fragment
builder serve(_ctx: ptr) -> int {
    return serve_opts(_builder)
}
```

### A build file: aeb

[aeb](https://github.com/aether-lang-dev/aeb), the build system, reads each module's
`.build.ae`. The file reads as declarations, and when a module needs more, the rest
of the language is there: here, a variable, an environment lookup with a fallback,
a shell-out and an early failure, between two declarations
([tools/resolver/.build.ae](https://github.com/aether-lang-dev/aeb/blob/main/tools/resolver/.build.ae)):

```aether,fragment
aeb(cap, os) {
    bldr.build() {
        bld_commit = "fbdec72210e163994d003fb718c2c99c78686fed"
        cache_root = os.getenv("XDG_CACHE_HOME")
        if string.length(cache_root) == 0 {
            cache_root = string.concat(os.getenv("HOME"), "/.cache")
        }
        bld_jar = "${cache_root}/aeb/bld-src/${bld_commit}/bld.jar"
        rc = os.system("sh '${source_dir()}/bld-from-source.sh' '${bld_commit}' '${bld_jar}'")
        if rc != 0 {
            bldr.fail("could not build bld at ${bld_commit} from source (exit ${rc})")
            return 1
        }
        java.jar_vendored(bld_jar)
        java.javac() { no_module_info() }
    }
}
```

### An infrastructure composition: aeo

[aeo](https://github.com/aether-lang-dev/aeo), the orchestrator, takes a tree of
machines as nested immediate blocks: the nesting is the hierarchy, a container inside
a VM inside the system, and each node's settings go inside its block
([examples/agent_nested_min.ae](https://github.com/aether-lang-dev/aeo/blob/main/examples/agent_nested_min.ae)):

```aether,fragment
aeo_orchestration() {
    system("agent_nested_min") {
        vm = kvm_vm("vm") {
            cpus(2)
            memory("2G")
            image(_disk())
            ctr = container("ctr") {
                image("docker.io/library/debian:stable-slim")
            }
        }
    }
}
```

### A user interface: aether-ui

[aether-ui](https://github.com/aether-lang-dev/aether-ui) is the shape this page's
`panel`/`button` examples sketch, on GTK4, AppKit and Win32. Layout is immediate
blocks; each button's action is a `callback` declared beside the button
([examples/counter/counter.ae](https://github.com/aether-lang-dev/aether-ui/blob/main/examples/counter/counter.ae)):

```aether,fragment
counter = ui.ui_state(0)

ui.window("Perry Counter", 400, 200) {
    ui.vstack(10) {
        ui.text_bound(counter, "Count: ", "")
        ui.hstack(5) {
            ui.btn("+1") callback {
                ui.ui_set(counter, ui.ui_get(counter) + 1)
            }
            ui.btn("Reset") callback {
                ui.ui_set(counter, 0)
            }
        }
    }
}
```

### 3D scenes, shaders and kernels: ae3d

[ae3d](https://github.com/aether-lang-dev/ae3d), the 3D engine, uses two of the
forms for two different jobs.

**A scene is immediate blocks.** `ae3d.scenedsl` writes a scene as the shape it is: a
block's nesting is the hierarchy, and what a model carries goes inside its block
([docs/scenes-in-code.md](https://github.com/aether-lang-dev/ae3d/blob/main/docs/scenes-in-code.md)):

```aether,fragment
s = scene() {
    sun(0.4, 0.8, 0.5)
    camera(0.0, 20.0, 90.0) { look_at(0.0, 0.0, 0.0) }
    cube(1.0) {
        scale(20.0)
        polished_metal(0.85, 0.35, 0.2)
        component("Spinner") { field("pitch", 18.0) field("yaw", 30.0) }
    }
}
objects = scenedsl.place(e, s)
```

**A shader is a `quote`.** Every one of ae3d's render passes (bloom, FXAA, TAA,
SSAO, the sky, the sea, the crowds) is written in Aether as a quote, and its small
shared functions are `@quotable`. ae3d writes the tree out as GLSL (compiled to
SPIR-V for Vulkan) and can also evaluate it on the CPU. The shader's inputs are the
quote's captures, here `resolution` and `time`, so no list of uniforms is kept by
hand ([examples/lib/screenpass/module.ae](https://github.com/aether-lang-dev/ae3d/blob/main/examples/lib/screenpass/module.ae)):

```aether,fragment
@quotable
ring_colour(d: float, t: float) -> vec3 {
    wave = sin(d * 0.08 - t * 3.0) * 0.5 + 0.5
    fade = 1.0 / (1.0 + d * 0.004)
    return clamp_v3(vec3(wave, wave * 0.6 + 0.2, 1.0 - wave) * fade, splat3(0.0), splat3(1.0))
}

rings(resolution: vec2, time: float) -> *GpuShader {
    return fragment("screen_rings") quote | uv: vec2 | {
        at = frag_coord()
        frag = vec2(at.x, if screen_y_sign() > 0.0 { resolution.y - at.y } else { at.y })
        centre = vec2(resolution.x * (0.5 + cos(time * 0.7) * 0.25), resolution.y * (0.5 + sin(time * 0.7) * 0.25))
        return vec4(ring_colour(length_v2(frag - centre), time), 1.0)
    }
}
```

**A compute kernel is a `quote` too**, run once for each index of a range. One
source runs three ways: on the GPU through Vulkan compute; natively, as the quote
written out as an ordinary Aether function; and by evaluating its tree. Native and
evaluated agree to the bit, and the GPU to within a few units in the last place of a
single ([docs/compute.md](https://github.com/aether-lang-dev/ae3d/blob/main/docs/compute.md)):

```aether,fragment
// a = tanh(b + W x), an index for each output of each sample
forward(x: Floats, w: Floats, b: Floats, a: Floats, ins: int, outs: int) -> *GpuShader {
    return kernel("forward") quote | i: int | {
        s = i / outs
        j = i - s * outs
        acc = floats_at_i(b, j)
        k = 0
        while k < 8192 {
            if k >= ins { break }
            acc = acc + floats_at_i(w, j * ins + k) * floats_at_i(x, s * ins + k)
            k = k + 1
        }
        floats_set(a, i, tanh(acc))
    }
}
```

The SPIR-V and the native code are made when the program is built, not when it
runs: a small generator beside the program (`ae3d.quotegen`) builds the trees and
writes an Aether module the program imports. Each generated entry carries the hash
of the tree it was made from, so a shader edited without the generator being run
again is refused by name (a pass when it is made, a kernel when it is dispatched)
instead of running stale code.

## Comparison with Other Languages

For the broader "why this shape exists" comparison against Lisp,
Smalltalk, Rust, and Zig, see
[`closure-lineage-and-runtime-tradeoffs.md`](design/closure-lineage-and-runtime-tradeoffs.md).

| Feature | Smalltalk | Ruby | Groovy | Aether |
|---------|-----------|------|--------|--------|
| Block/closure syntax | `[:x | x * 2]` | `{|x| x * 2}` | `{x -> x * 2}` | `\|x\| -> x * 2` |
| Trailing block | `do: [...]` | `method do ... end` | `method { ... }` | `method() { ... }` |
| Implicit receiver | `self` in block | `instance_eval` | Delegate | `_ctx: ptr` convention |
| Builder pattern | Cascades | Shoes, Sinatra | SwingBuilder | Trailing blocks + context stack |
| Fluent method chain | Cascades (`;`) | method chaining | method chaining | UFCS (`x.f()` → `f(x)`) |
| Callback storage | Block variables | Procs/lambdas | Closures | `fn` type + `call()` |
| Shared mutable state | Instance vars | `@variables` | Delegate fields | `ref()` cells |

## Implementation Notes

Closures compile to C as:
- A `_AeClosure` struct: `{ void (*fn)(void); void* env; }`
- Hoisted static functions: `_closure_fn_N(void* _ae_env_p, params...)`, whose
  first line names the environment typed (`_closure_env_N* _ae_env`), so the
  function has the type a closure value is called through
- Heap-allocated environment structs for captured variables
- NULL environment for zero-capture closures

The builder context stack is each thread's own C array:
- `_aether_ctx_push(void*)` / `_aether_ctx_pop()` / `_aether_ctx_get()`
- Blocks on different threads (actors on different scheduler threads) never
  see each other's contexts, and `builder_depth()` counts the thread's own
- The first 64 levels are the thread's own storage, with no allocation; a
  deeper stack goes on the heap until the blocks are half that deep again,
  so nesting has no fixed limit and a thread whose blocks have all ended
  holds no heap for it

Trailing blocks (parameterless `{ }`) are inlined at the call site, no closure
allocation, no function pointer overhead. They are pure syntactic sugar for
sequential code with automatic context management.

Ref cells compile to:
- `ref(val)` → `malloc(sizeof(intptr_t))` + store
- `ref_get(r)` → `*(intptr_t*)r`
- `ref_set(r, val)` → `*(intptr_t*)r = val`
- `ref_free(r)` → `free(r)`

Closure boxing:
- `box_closure(c)` → heap-allocates an `_AeClosure` struct, returns `void*`
- `unbox_closure(p)` → dereferences back to `_AeClosure`

Additional builtins for interactive programs:
- `read_char()` → `getchar()` (blocking single-character input)
- `raw_mode()` / `cooked_mode()` → terminal mode switching (Unix `termios`)
- `char_at(str)` → ASCII value of first character
- `str_eq(a, b)` → string equality (returns 0 or 1)
