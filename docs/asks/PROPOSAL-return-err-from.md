# Proposal: `return E from f`, a return across several calls

For Nic. From Paul, 2026-12-30, against Aether 0.1052.0. Claude wrote
this note. No compiler change goes with it.

**Status (2027-01-01):** stages 1 and 2 are built; the language reference
describes the feature. Stage 2 measured on `std.msgpack`, gcc -O2, x86-64, a
document of 4096 small maps unpacked and freed: 143 ms before, 103 ms after
(40 rounds), and the same for a truncated one; `unpack_inner` 26,249 bytes
before, 7,891 after; the program's code 246,668 bytes before, 227,100 after.

## Summary

A function deep in a parser returns an error straight from an outer
call several frames up, and the functions in between keep plain
signatures:

```aether,fragment
fn unpack_inner(c: ptr, depth: int) -> ptr {
    if depth > MAX_DEPTH { return null, "nesting deeper than 256" from unpack }
    ...
}
```

`return E from f` makes `E` the result of the innermost active call of
`f`. `E` must be a value `f` itself could `return`.

- **Rule.** The checker proves that every call to a function that
  returns `from f` happens inside a call to `f`. It follows **direct
  calls only**, as you ruled. A path through a closure, a `callback`
  block, a `fn` value, a C callback, an actor handler, an export or a
  `defer` body is a compile error that names the call chain.
- **Lowering.** `f` keeps a slot (a flag and a value of its result type)
  in its own C frame. Each function on a path gets one hidden pointer
  parameter to it and checks the flag after each call on the path. No
  unwinding, no new thread-local.
- **Cleanup.** Each frame left takes the exit an ordinary `return`
  takes: defers run, owned locals are freed, builder contexts and `try`
  frames are popped. `expr!` already emits this code for its
  propagation.

Measured on `std/msgpack`'s decoder: 113 lines of error threading go, 24
`defer catch` lines come in, 570 lines become 481 (§6).

## 1. Why

A recursive-descent decoder threads `(value, err)` through every helper.
Counted with a script (each block from `if <err> != "" {` to its brace,
plus `string.release(<err>)` lines):

| File | Region | Check blocks | Lines in them | `string.release(err)` |
|---|---|---|---|---|
| `std/msgpack/module.ae` | `unpack_inner`, 728-1297 | 24 | 99 | 9 |
| `std/cbor/module.ae` | decoder, 293-905 | 13 | 54 | 15 |
| `contrib/templating/liquid/module.ae` | whole file | 29 | 123 | 0 |

(Liquid was counted, not studied: its helpers mix real two-string
results with threaded errors, so its row overstates the gain.)

Two costs besides the lines:

- **The success path pays.** A `""` in a helper's error slot is a fresh
  one-byte heap string, so msgpack binds one `ok` and releases each
  child's `""` after each recursive call (comment at
  `std/msgpack/module.ae:729`); cbor does it 15 times. Those lines exist
  only because the error travels with the value.
- **Each check repeats the cleanup.** 27 of msgpack's 99 lines are
  `free(v)` or `free(key)` copied into checks. `defer catch` exists for
  this, but only in a function with an error slot.

## 2. Goose's version

Goose (github.com/aardappel/goose, Apache-2.0; only its design is
described here) has `return E from f` (spec §7.9). In short: the target
is the innermost active call of `f`; a whole-program check in call-graph
order requires every call site of the returning function to lie within
the dynamic extent of a call to `f`; a `thread_fn` starts its own call
path; a C-callable export that needs a target is refused. Each function
on a path gains a hidden discriminant that callers check after the call,
returning at once if it is set. Epilogues and `defer` bodies run, and a
`defer` body may not use the machinery itself. The discriminant is one
thread-local `int` with per-target thread-local channels for the value,
costed in their notes as "one load and a never-taken branch" per call.

The check is easy there because Goose has no closure objects, no
function pointers and no escaping function values. Aether has all
three, and actors, hence the restrictions below.

## 3. Aether today, where this would sit

- **Returns** are parsed in `parse_return_statement`
  (`compiler/parser/parser.c:5565`). `from` is not a keyword, and std
  uses it as a name (`std/fs/module.ae:953`).
- **`expr!` propagation** is `AST_TUPLE_UNWRAP` in `generate_expression`
  (`compiler/codegen/codegen_expr.c:11127`). Its propagating arm (from
  about :11229) hoists the call ahead of the statement, or into a
  statement expression, sets `defer_exit = DEFER_EXIT_ERROR`, calls
  `emit_all_defers` and `emit_try_pops_for_nonlocal_exit`
  (`codegen.c:2150`, :2178), and returns. That is a skipped frame's exit.
- **Defers and owned values share one stack.** `emit_deferred_one`
  (`codegen.c:2048`) emits user defers and the compiler's carriers:
  builder context pops and config releases, heap-string frees, owned
  drops, struct destroys, cell releases. Freeing a skipped frame's owned
  locals is the return exit, not new work.
- **`defer catch`** fires only on a function's error exit, never at a
  plain scope exit (`defer_fires_at_exit`, `codegen.c:2029`), and warns
  where the function has no error slot (`function_can_fail`,
  `typechecker.c:2264`; warning at :2466).
- **Blocks.** `ast_is_own_function` and `ast_is_trailing_block`
  (`compiler/ast.c:1359-1366`): an immediate trailing block runs inline
  in the caller, after the callee returns; a builder block runs inline
  before it. Closures, `callback` blocks and `quote`s are functions of
  their own.
- **Call-graph walks** already run over the merged program:
  `check_effect_tags` and `check_inline_functions`
  (`typechecker.c:10495-10497`), and `order_fn_effects` solves effects
  by strongly connected component (`codegen_expr.c:1587`).
  `call_through_value` (`typechecker.c:12917`) tells a call through a
  value from a call of a function.
- **One translation unit**: imported modules are merged into the program
  (`module_merge_into_program`, `compiler/aether_module.c:5843`), so the
  check sees every call, except across `--emit=lib` and binary imports.

## 4. The proposal

### 4.1 Syntax

```
return <values> from <function>       // <function>: a name, or module.name
```

`from` is read as a word only on the `return`'s line, after a complete
value list, followed by a function name and the end of the statement.
Two expressions side by side are a syntax error today, so nothing that
parses now changes meaning, and `from` stays usable as a name. Rejected:
`return@unpack` (Kotlin's labels) reads badly with several values; `fail
E to f` adds a keyword for what is still a return.

### 4.2 The static rule

For each function `h`, `Need(h)` is a set of target functions:

1. A `return E from f` in `h` adds `f`. (In `f` itself it is a plain
   return, and the checker warns.)
2. A direct call in `h` to `k` adds `Need(k)` minus `{k}`: a call to `f`
   catches what is returned from `f` below it.
3. A call or a `return ... from` in an immediate trailing block or a
   builder block counts as the enclosing function's.

`Need` is the least fixed point over the call graph, solved by strongly
connected component as effects already are. Recursion and mutual
recursion need nothing special: `unpack_inner` calling itself adds
nothing new to its set.

Then each of these must have an empty `Need`, or compilation stops:

- `main`, and every actor handler: a handler starts its own call path,
  and a `send` or `ask` is not a call edge;
- a closure, `callback` block or `quote` body, including one with a
  `return ... from` written in it;
- a function used as a value: passed as `fn`, stored, cast to a C
  function pointer, or marked `@c_callback`;
- an `--emit=lib` export, since a call from C has no target;
- a `defer` body, which runs while a return is in flight: a call there
  on a path would find the flag set and return early itself.

In stage 1 the target must be in the same module as the `return ...
from` (question 2), and a function with a non-empty `Need` is not
exported, so the whole path stays inside one module.

A call through a value adds no edge. That is sound only because a
function with a non-empty `Need` can never become a value; the two rules
go together.

### 4.3 The type rule

`E` is checked as `return E` written in `f` would be: arity, types, the
`T!` auto-wrap. Stage 1 asks that `f` be fallible (`T!`, or a tuple
whose last slot is a `string`); Goose allows any result (question 5).

`E` may not borrow from a frame it leaves. Stage 1 takes the simple
form: no slice view and no `ptr` derived from a skipped function's
parameter. Owned values (a built message) move into the slot, literals
are static, scalars copy.

### 4.4 Lowering

For `unpack -> ptr!` and `unpack_inner` with `Need = {unpack}`:

```c
typedef struct { int set; ae_tup_ptr_str val; } AeFrom_unpack;

ae_tup_ptr_str unpack(const char* s) {
    AeFrom_unpack rf = {0};                      /* this activation's slot */
    void* val = unpack_inner(c, 0, &rf);
    if (rf.set) { /* defers, guarded on rf.val's error slot */ return rf.val; }
    ...
}
void* unpack_inner(void* c, int depth, AeFrom_unpack* rf) {
    if (depth > 256) {
        rf->val = (ae_tup_ptr_str){ NULL, "nesting deeper than 256" };
        rf->set = 1;   /* then this frame's defers, as an error exit */
        return NULL;
    }
    void* key = unpack_inner(c, depth + 1, rf);
    if (rf->set) { /* defers as an error exit, try pops */ return NULL; }
    ...
}
```

- **Innermost target for free.** Each call of `f` makes its own slot and
  passes its own address, so in `f -> g -> f -> g` the inner `f` catches.
  No target numbers and no compare.
- **Several targets**: one hidden pointer per element of `Need(h)`, in a
  fixed order. One is the usual case.
- **Order.** The check comes right after the call, before its result is
  used or the next argument is evaluated (`f(g(), h())`, `g() && h()`).
  `expr!`'s hoisting gives that. A temporary holding a skipped call's
  dummy result (zero of its C type) is registered as owned only after
  the check, so nothing frees it.

**Hidden parameter, not a thread-local.** Goose uses a thread-local. For
Aether I recommend the parameter:

- Generated code names no thread-local (`runtime/actors/aether_frames.h`
  gives the reasons: a Windows DLL cannot import one, and GCC 16.2 for
  mingw miscompiled an extern aggregate). A slot in `AetherFrames` would
  mean a call to `aether_frames_here()` after each call on a path, or
  once per entry kept in a register, which is a parameter by another
  route. On a cooperative build with a task-context port that call goes
  through the port.
- The slot lives in the target's frame and its address travels down the
  same stack. Nothing is shared between threads or tasks, and nothing
  outlives the call.
- The innermost target comes from the frames, not from saving and
  restoring a global.

The cost: it changes the C signature of each function on a path. That
is why §4.2 refuses those functions as values, callbacks and exports, so
the changed ABI is never exposed. It also takes an argument register per
such call. It is a judgement, not a proof (question 1).

### 4.5 What a frame does when it is left

The frame holding the `return ... from` and each frame skipped exit as
`return` does, with `defer_exit = DEFER_EXIT_ERROR`: plain defers run
LIFO; owned locals, heap strings, struct destructors and ref cells are
released; an immediate builder block pops its context and releases its
config, as an early `return` from the block does today; `try` frames
pushed in the function are popped; `defer catch` fires, `defer try` does
not.

One change is needed for that last point: in a function with a non-empty
`Need`, `defer catch` is legal without an error slot and fires on this
exit, and the warning at `typechecker.c:2466` does not apply. That is
what lets msgpack's helpers drop their copied frees.

The target returns `rf.val` and runs its defers with the run-time guard
it uses today when the outcome is not known statically.

A panic in a defer while a return is in flight should behave as it does
with an ordinary return value in flight. Not checked.

### 4.6 Cost where nothing fails

Per call on a path: a pointer argument, a load, a compare and a branch
not taken. Per target activation: a slot of its result's size whose
address escapes into callees. Functions on no path pay nothing. Stage 2
measures it on the msgpack decoder before anything is claimed.

### 4.7 The error when the rule fails

```
error: `unpack_inner` returns from `unpack` (std/msgpack/module.ae:735),
       but this call is not inside a call to `unpack`
  --> app.ae:20:9
   = call path: on_frame -> read_header -> unpack_inner
   = note: `on_frame` is an actor handler; a handler starts a call path of its own
   = help: call `unpack` here, or give `read_header` an error result
```

The other cases point at the closure, the place the function became a
value, or the `defer`.

## 5. What it does not do

- **Closures.** `list.each(xs) |x| { parse_x(x) }`, with `parse_x`
  needing `parse`, is refused even inside `parse`. E0902 already proves
  a closure given to a borrowing `fn` parameter does not outlive the
  call, which is half of what Goose relies on. The other half is
  missing: the higher-order function is generic C that does not check
  the flag and would go on calling the closure.
- It does not replace `T!` or `!`, which stay right for one level and
  for public functions, and it is not an exception: no catch block, the
  error is `f`'s result. It does not cross `--emit=lib`.
- The clause is written per error site: msgpack's 36 inline errors get
  36 `from unpack`s. Longer lines, fewer of them.

## 6. Before and after: msgpack's FixMap

Today (`std/msgpack/module.ae:750-777`, the loop and its return):

```aether,fragment
        while i < sz {
            let key, err_k = unpack_inner(c, depth + 1)
            if err_k != "" {
                free(v)
                return null, err_k
            }
            string.release(err_k) // success-path heap "" from the child; discard
            let val, err_v = unpack_inner(c, depth + 1)
            if err_v != "" {
                free(key)
                free(v)
                return null, err_v
            }
            string.release(err_v)
            list.add_raw(v.map_keys, key)
            list.add_raw(v.map_values, val)
            i = i + 1
        }
        return v as ptr, ok
```

Proposed, with `unpack_inner(c: ptr, depth: int) -> ptr` and one
`defer catch free(v)` after the `heap.new` above the loop:

```aether,fragment
        while i < sz {
            let key = unpack_inner(c, depth + 1)
            defer catch free(key)
            let val = unpack_inner(c, depth + 1)
            list.add_raw(v.map_keys, key)
            list.add_raw(v.map_values, val)
            i = i + 1
        }
        return v as ptr
```

`defer catch free(key)` is safe in the loop: a scope's plain exit does
not fire it, and once `key` is in the list a later failure frees it
through `free(v)`.

Across `unpack_inner` (570 lines):

- removed: 24 check blocks (99 lines), 9 `string.release(err)` lines,
  the `ok` binding and its 4-line comment: 113 lines;
- added: 24 `defer catch` lines (6 containers, 3 map keys, 15 payload
  values, where `read_payload` would itself return `from unpack`);
- changed in place: 36 `return null, "..."` gain `from unpack`, 36
  `return v as ptr, ok` lose `, ok`, 24 calls lose their error binding;
- 570 lines become 481; `unpack` loses 7 more.

cbor's decoder would be similar (13 blocks, 54 lines, 15 releases). Some
of its repeated `free_value(cv)` lines could go with `defer catch` today,
without this feature, and should not be counted for it. These are counts
from the source, not from a compiled conversion.

## 7. Plan

**Stage 1, the smallest useful step.** Direct calls only: parse `return
E from f`, `f` fallible and in the same module; the `Need` fixed point
after `check_inline_functions`; every refusal in §4.2 with its message;
the hidden-parameter lowering through the `expr!` exit path; `defer
catch` legal on a path. Tests, each seen to fail on today's compiler
first (the positive ones fail because `from` does not parse there):

- three frames deep, with recursion and mutual recursion: the innermost
  target catches;
- in each skipped frame, a plain `defer`, a `defer catch` and a `defer
  try` that log: order asserted, `defer try` absent;
- an owned string and a struct with a destructor in a skipped frame,
  under ASan with leak checking;
- a skipped frame inside an immediate builder block: the next builder
  block fills its own config (the shape of #2810's test);
- a skipped frame inside a `try`: a later panic reaches the right `try`;
- `f(g(), h())` with `g` returning from the target never runs `h`;
- refusals, one file each, message asserted: a closure, a `callback`
  block, a `fn` value, an actor handler, a `defer` body, an
  `--emit=lib` export, a `return ... from` inside a closure.

**Stage 2.** Convert msgpack's `unpack_inner`. `test_msgpack.ae` passes
unchanged, under ASan. Measure decode time and binary size against
today and report both, whichever way they go.

**Stage 3, if stage 2 earns it.** cbor's decoder, and whichever of the
narrow picks in §8 stage 2 shows to be too narrow.

## 8. Questions for Nic, answered in his absence

Paul asked for each question to be settled the way Nic would most
likely settle it, so that stage 1 isn't waiting on him. The picks
follow his ruling that this starts narrow and widens only with a real
consumer. Each one is open to his overrule; none is hard to reverse
before stage 1 lands.

1. **Hidden parameter, or a slot in `AetherFrames` reached through
   `aether_frames_here()`?**
   Pick: the hidden parameter. The generated code names no
   thread-locals today, and Nic's own objection to TinyCC was the
   scheduler's `AETHER_TLS`. The parameter keeps the state in the
   frames that own it. Its cost, a changed C signature, falls only on
   functions the rule already refuses as values, callbacks and exports.

2. **Must the target be in the same module, and may a function with a
   non-empty `Need` be exported?**
   Pick: same module only, and such functions are not exported. A
   function that may return through its caller's caller is part of that
   module's private machinery. Allowing it across modules can come later
   if a real parser split over several modules needs it.

3. **Should a target carry a marker saying that it catches?**
   Pick: no marker in stage 1. With targets kept in one module, a search
   for `from unpack` finds every helper that returns through `unpack`.
   `ae check` should list, for each target, the functions that return
   through it. A marker is worth its syntax only if question 2 is opened
   up.

4. **Is "a skipped frame is an error exit"?**
   Pick: yes, always. A skipped frame did not finish, whatever `E`
   carries, so `defer catch` fires. This matches how `expr!` leaves a
   frame today. A `return ... from` whose error slot is the literal `""`
   is a compile error, since it would be a success that unwinds as a
   failure.

5. **Fallible targets only, or any result type as in Goose?**
   Pick: fallible targets only (`T!` or `(..., string)`). That is the
   problem being solved. Goose's wider form, an early result of any
   type, can come later if a search or a parser that isn't fallible
   wants it.

6. **A later step through closures passed to borrowing `fn`
   parameters, or closures refused for good?**
   Pick: refused, and not designed now. The higher-order function is
   ordinary C that would need to learn to stop, and no real consumer has
   asked for it. Revisit only if converting msgpack or cbor shows a
   helper that has to sit behind a closure.
