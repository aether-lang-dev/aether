<!-- Cross-reference: Mojo vs. Aether. -->
<!-- Lifted from issue #1973 (with its comments) so the notes live next to the code; see #3921. -->

# Lessons from Mojo, part 2: their compile-time parameter model, and what our stdlib pays for not having one

> **Status:** Research notes, not a roadmap. Moved from issue #1973, opened by Nicolas Maman on 2026-09-09; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

#1649 surveyed Modular's **engineering practice** and concluded that almost nothing transfers except the status-indexed proposal register. This is the other half: their **language model**, and specifically the one part of it that our own tree gives evidence for wanting.

Scope note, so the provenance is clear: this is written against Mojo's published language model and against measurements of this repo. It is not a report on any particular talk, and nothing below is sourced from one.

## The one idea with evidence behind it: compile-time parameters

Mojo separates two kinds of argument. Runtime arguments in `(...)`, and **compile-time parameters** in `[...]`:

```mojo
fn buffer[dtype: DType, size: Int](...) -> ...
```

Parameters are resolved during compilation and the function is specialised per instantiation. Traits bound what a parameter is allowed to be. The result is one definition that monomorphises, rather than one definition per type.

We have no parametric construct at all -- no generics, no traits, no compile-time parameters (grep of `docs/language-reference.md` finds no section for any of them). What that costs is measurable in our own stdlib, and it shows up in two different shapes:

**1. Typed containers are copied per element type.**

| module | lines | exports |
|---|---|---|
| `std/intarr` | 120 | 14 |
| `std/longarr` | 118 | 14 |
| `std/floatarr` | 116 | 14 |

Identical export lists. Erasing the element type from both files leaves 36 differing lines out of 120, and most of those are the `intarr_`/`longarr_` extern prefixes. To be fair to the current state: **I diffed their behaviour and they have not drifted** -- bounds-guarding is identical across all three today. The cost is maintenance rather than a live bug, and a fourth element type is a fourth copy.

**2. General containers give up element typing entirely.**

```aether,fragment
extern list_add_raw(list: ptr, item: ptr) -> int
extern map_put_raw(map: ptr, key: string, value: ptr) -> int
```

`list` and `map` hold `ptr`. There is no element type to check, so nothing catches putting the wrong thing in.

**3. And the inference model has a hole where the parametricity would go.** Filed separately as #1972: a function whose parameter types are inferred from call sites unifies to whichever call site is seen first, so `f(2)` followed by `f(9000000000)` silently returns 410065409. That bug exists *because* one function has to serve every call site with one signature. A parametric story is one principled answer to it (the other, cheaper one is in #1972: make irreconcilable call sites an error and widen where widening is lossless).

These three are the same missing feature seen from three angles, which is why this is worth an issue rather than a note.

## What does not transfer, and why

Recorded so the "we looked and declined" is on file, in the same spirit as #1649:

- **SIMD as a first-class type** (`SIMD[DType.float32, 8]`). Mojo's reason for existing is AI kernels; ours is not. #1050 already put matrix/vector types and `#soa` behind a demand gate, and nothing has demanded them. No change.
- **MLIR as the compiler IR.** We emit C, deliberately -- it is what makes the C interop, the `#line` mapping and the "build with any C compiler" story work. Adopting MLIR would trade all of that away.
- **`fn` vs `def`.** Two function flavours with different strictness exists to court Python users. We have no such constituency and one flavour is a feature.
- **Autotuning / `@unroll` / `@always_inline`.** These are kernel-authoring tools. Our performance work has been in the runtime and the proxy, not in user-written inner loops.

## What might transfer, undecided

**Explicit argument conventions.** Mojo writes ownership into the signature: `borrowed` (default), `inout`, `owned`, with `^` for transfer. We express related things through `@scoped`, `Isolated[T]` (#479) and the heap trackers, but a reader cannot see from a signature whether a function takes, borrows or mutates. This overlaps #1065 (`@uniq`), #1069 (type-level destructors) and #1066 (exclusivity as an effect) -- worth deciding whether the signature is the right place for it, rather than adding a fourth spelling next to those three.

## Suggested next step

Nothing here needs building today. The concrete, cheap move is #1972, which fixes a live wrong-answer bug and can be done without any parametric machinery. Whether we then want compile-time parameters is a genuine design question, and the honest input to it is the table above: three copied modules and two untyped containers is the current price, and it is not yet obviously too high.

---

## Follow-up, 2026-10-01 (Paul Hammant)

**Update against a fresh snapshot (2026-10-01).** Measured off `not-ours/modular` at 2026-09-30 (Mojo 1.2.0.dev2026093005) and this repo at 0.750.0. Four things moved — two on their side, two on ours — and the net effect is that the evidence table in the body understates the cost it was measuring.

## The suggested next step is done

#1972 was fixed in 0.659/0.660 (2026-09-09), by exactly the cheap route this issue recommended: an inferred parameter now takes the **widest numeric kind any call site supplies**, widening only and only among the ranked kinds; an irreconcilable pair is left for the type checker; signed and unsigned 64-bit share a rank and don't widen into each other. The wrong-answer bug is gone without any parametric machinery. That leaves this issue as purely the design question.

## Corrections to the body's description of Mojo

Their surface moved under this survey, so the body's spellings are stale:

- **`fn` vs `def` — they are removing `fn`.** `proposals/fn-to-def-migration.md` (Accepted, 23 Feb 2026): retire `fn`, `def` becomes non-raising, `def raises` is the raising form; a breaking change with a transition period. The stdlib has already been swept: **0 `fn`, 4,370 `def`.** The body's "one flavour is a feature" wasn't just our preference — they reached the same verdict and are paying a breaking change to get there.
- **Argument conventions are no longer `borrowed`/`inout`/`owned`.** The October 2024 resyntax (Implemented) made them `read` (default, so written almost never) / `mut` / `var` (owned) / `ref` / `deinit`. Stdlib census: `var` 1,146, `mut` 340, `ref` 32, `deinit` 13, `read` 1. Worth knowing for the "might transfer" item below: this is the *second* respelling of the same model.
- **`@parameter` is becoming `comptime`.** `comptime` appears 3,387 times in the stdlib, `@parameter` once; `proposals/parameter-to-comptime.md` (Proposed) finishes the migration. The model is unchanged — compile-time parameters in `[...]`, monomorphised, trait-bounded — only the keyword moved. `struct Span[mut: Bool, //, T: AnyType, origin: ...]` is a representative current signature (the `//` is the infer-only separator from `inferred-parameters.md`, Implemented).

The stdlib is **152 parametric structs to 170 plain ones, with 58 traits.** `List[T: AnyType]` and `Dict[K: KeyElement, V: Movable, H: Hasher]` are the generic containers; constraints are `where` clauses (`Copyable where conforms_to(T, Copyable)`), the same shape Odin uses (`where intrinsics.type_is_numeric(E)`, per #1050).

## Corrections to the body's description of us

**"No parametric construct at all" is too strong.** We have compiler-blessed parametric *types*: `T[]` (#1286), `make([]T, n)`, `[E]T`, `bit_set[E]`, `Isolated[T]` — the parser was fixed for `-> Name[T]` return types back in 0.368. What we don't have is any way for *user or stdlib code* to be parametric: no generic function, struct, or constraint. The reference says so twice, in the same words ("v1 is monomorphic; type parameters are a follow-up"). That's the precise gap.

## The evidence table, re-measured — it got worse

| shape | at filing | today |
|---|---|---|
| typed-container copies | intarr/longarr/floatarr, 120/118/116 lines | **four** copies — strarr was already the fourth — at 160/158/156/132 lines |
| why they grew | — | #2301's bounded `array()` view (PR #2317) had to land as three identical hunks in lockstep; `std.sort` now exports **12 functions = 4 element types × 3 operations** (`ints`/`longs`/`floats`/`strings`, `_search`, `_by`) |
| untyped `list`/`map` | `list_add_raw(ptr)`, `map_put_raw(ptr)` | unchanged |

And a new shape, the sharpest one: **`T[]` is a parametric built-in that user code cannot abstract over.** The compiler knows `int[]`, `long[]`, `float[]`, `f32[]`, `uint16[]`, `byte[]` as one construct — but `std.sort` still needs `ints(int[])`, `longs(long[])`, `floats(float[])` as three definitions, and `std.lanes`'s new slice-checked wrappers (PR #2338) are nine functions that differ only in element type and lane count. Mojo's `Span[T]` is the same fat pointer, written once as a struct. Where they got a slice from a generic struct, we built it into the compiler — and then couldn't write a generic function over it. That is this issue's thesis in one example.

It also blocks a stdlib ask: #1649's survey identified `itertools`/`iter` (`zip`, `enumerate`, `chain`, `take`) as a gap, and every one of those is a function generic in `T`. Recording it here rather than there.

## Argument conventions — recommend declining

Two respellings of the same model in 20 months, and ~15 of their 55 proposals are ownership refinements. We express the same facts through `@scoped`, `Isolated[T]` (#479, closed) and the heap trackers, and #1065/#1066/#1069 are still the open design slots. Nothing new argues for a fourth spelling in the signature. Decline, on the record.

One small thing that *might* transfer: `proposals/c-abi-proposal.md` (Implemented) spells calling convention as a function **effect** — `def add(...) abi("C") -> Int32`, alongside `raises`/`async`. We already have an effect-shaped capability gate (`--with=fs,net,os`) and #1066 proposes exclusivity as an effect; our `extern` already implies the C ABI, so there's no gap today. Noting the convergence for whoever picks up #1066.

## Recommendation

At filing the price was "not yet obviously too high." Today it is measurable and **recurring**: the last two weeks landed one change three times (#2317) and nine near-identical functions (#2338), and the next slice-rollout phases in #2301 (I/O, codecs, ~50 cryptography modules) will do the same thing at scale — every `update(data: byte[])` is the same function per digest.

I'd route this to #1050 item 3 as its own RFC, scoped **down**, not to Mojo's model:

- **Parametric functions over `T[]` only**, numeric `T`, monomorphised per instantiation, no traits, no comptime metaprogramming, no generic structs. The smallest thing that lets `std.sort` be one definition and `zip` exist.
- Constraints as a `where` clause reusing the contract evaluator the reference already describes ("trait-bound/concepts-like checking from the contract syntax you already wrote", line ~1403) — Odin's and Mojo's `where` are the same idea, and ours already runs on constant arguments.
- Monomorphisation is friendly to the C backend: one C function per instantiation is what we emit by hand today, four times.

Not proposing to build it in this issue; proposing that the RFC gets written, because the "wait for demand" gate in #1050 has now been tripped by our own stdlib.

---

## Follow-up, 2026-10-01 (Paul Hammant)

**Addendum: the rest of their proposal register, read against our language model.** The two surveys covered the big-ticket items; this is the remaining dozen proposals, sorted by whether they transfer. Language-model items only — stdlib/CI practice stays on #1649.

## Worth taking

**`@unavailable("...")`** (`proposals/unavailable-decorator.md`, Accepted/implemented June 2026). A decorator that turns any reference to a removed declaration into a **compile-time error with an author-written message** at the use site, instead of "unknown name" or "no matching overload". The hard-stop sibling of `@deprecated`; the declaration still takes part in name resolution so the error is targeted.

This fits us *because* we chose not to preserve backward compatibility on the slice rollout. `finish_with_length` changed shape in #2338, `std.sort` dropped its `n` in #2317, and #2301's remaining phases will change ~70 more signatures the same way. Our only mechanism today is the one-shot per-module warning from the `export` migration. `@unavailable` is how a breaking change stays kind without keeping compat: the old name survives as a one-line tombstone naming its replacement. Cost: a small parser/typechecker feature, and tombstones accumulate until swept — a sweep per release is the natural cadence.

**An edge-cases document** (`proposals/edge-case-behaviors.md`, Draft, living). Theirs separates behaviour that is *settled* from behaviour that is *only specified by the implementation*. Proposing a **new `docs/edge-cases.md` in this repo** modelled on it — not a link to theirs. It documents shipped behaviour, so it passes the test that moved `proposed-aea-lib.md` out to the tracker. Candidates from the last two weeks alone: the early-return stale-tuple-slot codegen bug (worked around in OpenDisk-ae, still unfiled), `[0..0]` on an unbounded `.len == -1` cast, `bytes.length` vs `bytes.capacity` as different bounds. Alternative shape: a "settled and unsettled" section inside `language-reference.md`, where the slice section already writes this kind of note. Separate file keeps the reference as the contract and this as its honest footnote; either works.

## Converged independently — nothing to take, worth knowing

- **Bounds checking + negative index is an error** (Implemented): their motivation is identical to #1286's — negative indexing blocks bounds-checking-by-default, so remove it. We made the same call the same month.
- **Struct annotations for serialization** (`annotations.md`, experimental Sept 2026, `reflect[T].field_annotations[i]()`): we shipped `@derive(schema)` + `std.reflect` field tables in 0.744 (#2298) three weeks ahead of their experimental landing. Worth one glance at their reader API as a free design review of ours.
- **Enums + pattern matching** (`enums.md`, `pattern-matching.md`, Aug–Sep 2026, "implementation underway"): what we have as monomorphic-v1 `match` over sum types. They are behind us here; their design notes are again a free review.
- **Explicit `std` imports** (Implemented Dec 2025): we have always required `import std.x`.

## Decline, on the record

- **`@stable` / `--warn-on-unstable-apis`** (Accepted, partial): premature for a language releasing several times a day with a published no-back-compat stance. Revisit if an external consumer base forms.
- **`stdlib-insider-docs`** (Accepted): documents compiler builtins for stdlib authors who can't see the compiler — a two-team problem we don't have.
- **`single-file-extension`** (dropping `.🔥`): no analogue.
- **Removing `mojo test`** (Implemented Oct 2025): they killed a runner that never got adoption. Inverse signal for us — `ae test` + `std.spec` is at 60 co-located specs after #1584 and climbing.

Net: one small language feature (`@unavailable`) and one prose doc. Both are issue-sized; happy to file them if wanted.
