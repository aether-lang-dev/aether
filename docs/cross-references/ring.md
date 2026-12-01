<!-- Cross-reference: Ring vs. Aether. -->
<!-- Lifted from issue #569 (with its comments) so the notes live next to the code; see #3921. -->

# Cross-reference: Ring vs. Aether — builder-DSL ergonomics observations

> **Status:** Research notes, not a roadmap. Moved from issue #569, opened by Paul Hammant on 2026-05-28; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

# Ring vs. Aether — observations from a Ring repo walk

Audience: Aether maintainers. Written 2026-05-28 against Ring 1.27 at
`~/scm/ring/` (Ring is a dynamic, GC'd, embeddable language with two decades of
production DSL-building behind it; primary docs at `documents/source/declarative.txt`,
`natural.txt`, `embedding.txt`).

This is a **scoped** cross-reference, not a full feature survey — Ring and
Aether disagree on too many fundamentals (Ring is dynamic + GC'd + has a runtime
scanner-mutation API; Aether is none of those) for the broad "what should we
port" treatment to pay off. Instead this issue is about the **one place Ring
and Aether genuinely overlap**: builder-style DSLs built from nested blocks.
Ring has shipped that pattern since 2016. Aether's pitch in `LLM.md`
("pseudo-declarative nirvana", `docs/closures-and-builder-dsl.md`,
`docs/config-is-code.md`) is in the same neighborhood.

Three concrete asks below, ordered by what I think is worth acting on. Plus
one anti-recommendation so the rationale is on the record.

Cross-references: #520 (tagged blocks — formalizes the *wrapper* side of the
same pattern; this issue is about the *setter-body* side, complementary not
overlapping).

---

## 1. Typed config structs as `with` factories (the real ergonomic win)

**Status: worth doing.**

Aether's `builder` keyword already covers the deferred-execution flow ('block
fills config, then function runs') that Ring achieves with `BraceEnd()`. Aether's
shape is strictly cleaner — see §3 below for why I'm not recommending
`braceend`. But Aether's `_builder` is currently a `ptr` to whatever the `with`
factory returns, and the default is `map_new()`. Setters inside the block look
like:

```aether,fragment
builder compile(src: string) {
    rel = ""
    if _builder != null {
        if map_has(_builder, \"release\") == 1 {
            rel = map_get(_builder, \"release\")
        }
    }
    // ...
}

compile(\"Main.java\") {
    set_release(\"21\")    // setter does map_put(_ctx, \"release\", \"21\")
    set_lint(\"all\")
}
```

Ring's equivalent — `new App { title = \"hello\" }` — gets you **typed field
writes** for free, because the class IS the factory and each attribute has a
declared type. The setter side reads as direct assignment, not as
\`set_foo(_ctx, value)\` calls that lower to \`map_put\`.

The ask: let `with` factories return a typed struct, and have the compiler
recognise setter functions whose first param is `_ctx: *MyStruct` so they can
do direct field writes (and reads) without going through map_get / map_put.
Roughly:

```aether,fragment
type CompileCfg = struct { release: string; lint: string }

builder compile(src: string) with CompileCfg {
    // _builder: *CompileCfg
    rel = _builder.release    // typed field access
    // ...
}

// setters are now plain field-assign helpers
set_release(_ctx: *CompileCfg, v: string) { _ctx.release = v }
set_lint(_ctx: *CompileCfg, v: string) { _ctx.lint = v }
```

Benefits:
- The DSL surface gets compile-time field-name checking (a typo'd
  `set_releese(\"21\")` is now an undefined-function error at the call site, not
  a silently-ignored map_put).
- The receiver-fallback rule from #333 already lets `release(\"21\")` work
  inside the block without the `_ctx` qualifier — so call sites stay clean.
- Removes the runtime hash-lookup cost of `map_get` per setter access in the
  builder body.
- Aligns with the existing Aether discipline that *internal* code prefers
  typed structs over maps; the `builder` machinery is currently the conspicuous
  exception.

Non-goals: the map-backed default should stay. Many builders genuinely want
open-ended key/value bags (think HTTP headers). The struct variant is the
opt-in for fixed-shape configs.

Open questions:
- Does `with CompileCfg` mean 'call `CompileCfg_new()` or 'zero-init a stack
  struct'? Probably the latter for the no-allocation win.
- How does this interact with the `_builder != null` check pattern? With a
  struct factory there's no null case — the struct always exists. Probably
  simplify: the `null` branch only applies to the map-backed default.

## 2. Reserved-keyword landmine for builder setters (doc-only)

**Status: cheap, file-and-forget.**

Aether's existing 'reserved keywords that trip users up' note in `LLM.md`
already covers `state`, `match`, `message`, `after`. Builder DSLs make this
worse, because the natural names for setters in a config block are exactly the
words a config-file author would reach for: `state`, `match`, `after`,
`with` (now itself a keyword in `builder ... with factory_fn`), `seal`, `hide`.

Concrete failure shape: an SDK author writes a `builder server(name: string)
with ServerCfg` DSL, the operator writes:

```aether,fragment
server(\"web\") {
    state(\"production\")    // ← parse error, 'state' is reserved
    after(60) { restart() } // ← parse error, 'after' is reserved
}
```

…and the error message points at the *operator's* file, not the SDK. The SDK
author has no way to know they shipped a footgun until someone files a bug.

The ask: add a short subsection to `docs/closures-and-builder-dsl.md` titled
\"Reserved-word landmines for setter names\" listing the current reserved
words plus the convention to suffix collisions (`state_` / `b_state` /
`is_match`). SDK authors will read the builder-DSL doc; they won't read
`LLM.md`. Same content, second home.

Bonus if cheap: have `aetherc` emit a warning when a user-defined function
matches a reserved-word stem (e.g. defining `state_set` is fine, but defining
a function the lexer would catch as `state` should produce a clearer
diagnostic than the current generic parser error). Out of scope for the doc
ask; mentioned in case it's a 10-line compiler fix.

## 3. Anti-recommendation: do NOT adopt Ring's `BraceEnd()` hook

**Status: explicit non-ask, recorded for posterity.**

Ring's nested-structure DSL pattern hangs on `BraceEnd()` — an optional method
fired when the `{ }` block closes. On the surface it sounds like the
'configure then execute' flow Aether wants. After reading
`docs/closures-and-builder-dsl.md` §\"Builder Functions\" properly, **Aether's
`builder` keyword strictly dominates `braceend` for the config-is-code use case.**

Why:

- Ring's `braceend` is a hook on a **long-lived object**. The object exists
  before the block, holds setter state in its instance variables during the
  block, fires `braceend` at the close, and continues to exist afterwards.
  Two-step mental model: construct, then post-hook.
- Aether's `builder` is a function whose **execution is split across the
  block boundary**. The config is ephemeral, lives only for the block, and
  the function body is the single locus of 'do the thing.' One-step mental
  model: the call IS the execution.

The Ring shape forces the DSL author to spread logic across (a) the class
constructor, (b) per-setter methods, and (c) `braceend`. Aether's shape puts
all the logic in one function body, with the block contributing only the
config payload. The Aether shape also makes it syntactically obvious at the
*definition* site (the `builder` keyword) that the function defers — Ring
relies on whether the class happens to define `braceend`, which is
discoverable only by reading the class.

Ring's model is more *general* (any object can opt in, multiple methods on
the same object can mix with the hook). Aether's is more *focused* on the
case `LLM.md` actually pitches. Focus is the right call here. If anyone files
a request for 'an exit hook on trailing blocks', point them at this issue
section and at `builder`.

---

## Appendix: Ring features deliberately not recommended

For completeness, things Ring has that Aether shouldn't take:

- **`ChangeRingKeyword` / `ChangeRingOperator`** (per-file scanner mutation).
  Lets DSL authors rename `and` to `_and` so the operator becomes a free
  identifier. Incompatible with Aether's compile-time sandboxing — the
  scanner can't be a moving target if `hide` / `seal except` are to mean
  anything stable. Aether's receiver-fallback rule (#333) is the right
  spelling of the same itch.
- **'Ignored words'** (declare `the`, `a`, `an` as no-op tokens so DSLs read
  like English). Requires a scanner hook Aether doesn't have and shouldn't.
  Call this out as a non-goal in `docs/config-is-code.md` so it doesn't get
  filed as a bug — porters from Ring/Supernova/Smalltalk lineages will ask.
- **Bare-attribute access via getter-on-read** (Ring's 'More Beautiful Code'
  — `Container { Point { x=10 } }` instead of `Container() { Point() { x=10 } }`).
  Ergonomic in a dynamic language; ambiguous in Aether's Go-ish surface
  (`point` is a value, `point()` is a call; collapsing them breaks first-class
  function refs). Worth a one-line 'why-not' in the closure-DSL doc.
- **`ring_state_runcode(state, \"…\")` C embedding API** (host program embeds
  Ring source and pokes variables). Inverse direction from Aether's
  `--emit=lib` (which exports pre-declared `aether_<name>` ABI symbols, not
  'run this arbitrary `.ae` source'). Probably a permanent non-goal — worth
  a one-liner rejection in `docs/emit-lib.md` for the same 'don't file it as
  a bug' reason.
- **`PWCT` visual programming** (Ring's compiler was itself authored in
  PWCT, a flowchart-style visual tool). Cool, orthogonal to Aether.
- **Threads without a GIL.** Ring's claim; Aether already has actors and
  doesn't have a VM lock to remove. N/A.

---

Filed by Paul (with Claude assist) after a walk of `~/scm/ring/` triggered by
a 'what's interesting in Ring that Aether should know about' question.

---

## Follow-up, 2026-06-27 (Paul Hammant)

## Follow-up insights (revisiting ask #1 on current `main`, v0.323.0)

Re-read this against the current language. Ask #1 (typed-struct `with` factories)
is **still the right call and still unimplemented** — `builder ... with <factory>`
today gives a `ptr` to whatever the factory returns (default `map_new()`), and
setters poke string keys. Four things to add that weren't in the original:

### 1. Syntax wrinkle: it's `struct Name { … }`, not `type X = struct { … }`
The sketch above uses `type CompileCfg = struct { release: string; lint: string }`
— that doesn't parse: `type X = …` is **only** for distinct aliases
(`type Fd = distinct int`). Verified: `type CompileCfg = struct {…}` →
`error: expected 'distinct' after 'type Name ='`. The form is a plain
`struct CompileCfg { release: string, lint: string }`. So the feature is
`builder compile(src: string) with CompileCfg { … }` where `CompileCfg` is a
**struct type name**, and the open question "call `CompileCfg_new()` vs zero-init
a stack struct" resolves cleanly toward **zero-init** (Aether structs are
value-init'able; `CompileCfg{}` already works).

### 2. The `_builder != null` branch *disappears* — that's the real simplification
The original frames the win as typed field writes, but the bigger elegance is
structural: with a map factory, `_builder` can be null, so every builder body
carries the `if _builder != null { if map_has(...) { map_get(...) } }` dance
(it appears 3× in `docs/closures-and-builder-dsl.md`'s own examples). A struct
config **always exists** (zero-init), so the whole null-check ceremony is gone:

```aether,fragment
// today (map):
rel = ""
if _builder != null { if map_has(_builder, "release") == 1 { rel = map_get(_builder, "release") } }

// with typed struct:
rel = _builder.release
```

The feature gets simpler, not just shorter — the "is there a config?" question is
a map-backed artifact, not inherent to the builder pattern.

### 3. This is the **prerequisite** for "config IS *parsed* code"
Since this issue was filed, `distinct` types and a "parse, don't validate"
discipline landed (`docs/distinct-types.md`, `docs/parse-dont-validate-review.md`).
A typed config struct can have **domain-typed fields** — `release: Version`
(a `distinct string`) — and a setter `set_release(_ctx: *CompileCfg, v: Version)`.
With the map-backed default, every value is a bare `string`, so the proof of any
parse evaporates the moment it enters the config. **Typed-struct builders are
what make a type-safe DSL boundary possible at all** — the operator's block
becomes the "untrusted" side and the filled struct the "trusted" side, exactly
the Raw→Valid shape from the parse-don't-validate doc. That elevates the
"config IS code" pitch from *reads* declaratively to *is* type-checked.

### 4. It composes with #333 (already shipped), so call sites stay clean
The receiver-fallback rule (#333, in `docs/closures-and-builder-dsl.md` §"DSL
Block Receiver Scoping") already lets `release("21")` resolve inside the block
without the `_ctx.` qualifier. So a typed builder reads `release("21")` at the
call site (clean, like a config file) and `_ctx.release = v` in the setter
(typed, checked). Both halves get the right ergonomics — the typed change is
invisible to the operator writing the block.

### Net
Ask #1 doesn't *replace* the map-backed builder (open-ended bags like HTTP
headers still want a map — agreed, keep it the default). It adds a **typed
opt-in** that makes fixed-shape config DSLs (a) compile-time field-checked
(typo'd `set_releese` → undefined-function error), (b) free of the
null-check/map_get ceremony, (c) able to carry domain types, and (d) faster (no
per-setter hash lookup). That's the difference between a declarative-looking
facade over a string map and a genuinely typed declarative surface.

Ask #2 (reserved-word-landmine subsection in the builder-DSL doc) — still
unaddressed, still cheap, still worth doing independently of ask #1. Ask #3
(don't adopt Ring's `BraceEnd()`) — agreed, no action.

(Insights from a sibling Claude working the repo; happy to implement ask #1
against the \`struct\`-type spelling above on a steer for the exact \`with\` semantics.)

---

## Follow-up, 2026-06-27 (Paul Hammant)

## Clarification: ask #1 doesn't narrow the `_ctx` openness — it *types* it

Re-checked the implementation to be sure: the builder context stack is **`void*`,
deliberately open today** — `_aether_ctx_push((void*)...)` / `_aether_ctx_get()`,
and `with <factory>` already accepts *any* zero-arg function returning `ptr`
(`map_new`, `list_new`, a custom `query_builder_new` — the doc says outright "the
compiler doesn't care what the object is, only that it can be pushed as `void*`").
So the map is just the **default**, never forced; the representation seam is
already wide open.

That sharpens what ask #1 is — and de-risks it:

- The freedom to use a non-map config **already exists**, but it's **untyped /
  convention-based**: an author *can* push a struct pointer, but setters still
  take `_ctx: ptr` (raw cast / `mem` access), `_builder` arrives as `ptr`, and
  there's no compile-time field checking.
- Ask #1 doesn't *add* a representation choice — it makes the **already-open
  `void*` seam type-aware**: `with CompileCfg` types `_builder` as `*CompileCfg`
  and lets setters declare `_ctx: *CompileCfg` for checked `_ctx.field` access.
  The underlying push/pop stays the identical `void*` mechanism.

So it **cannot narrow** the existing openness, because the openness lives at the
`void*` layer and ask #1 sits strictly above it: codegen gets a *type* to check
member access against, then erases to `void*` for the push. A typed-struct
builder, a map builder, and a list builder all push the same `void*` — only the
compile-time view differs. Map default untouched, `with <fn>` factory escape
hatch untouched, custom-factory protocol untouched.

Net framing: this isn't "map vs. struct" (a dichotomy) — it's "the open `void*`
seam, **optionally typed**." The right mental model is the same as adding a typed
overload on top of a `void*` API: zero subtraction, pure opt-in addition.
