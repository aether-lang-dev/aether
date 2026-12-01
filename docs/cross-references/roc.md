<!-- Cross-reference: Roc vs. Aether. -->
<!-- Lifted from issue #1604 (with its comments) so the notes live next to the code; see #3921. -->

# Lessons from Roc: multi-stage snapshot tests, a rule-shaped agent doc, and a compiler Glossary

> **Status:** Research notes, not a roadmap. Moved from issue #1604, opened by Paul Hammant on 2026-08-15; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

Survey of [roc-lang/roc](https://github.com/roc-lang/roc) for adoptable practice, as a companion to the Cyrus survey in #1603. Roc is a very different language (pure functional, managed, platform/app split) so almost none of the *language* design transfers — but its **compiler-engineering practice** is mature and several pieces are directly applicable.

Provenance: ~47,000 commits, active today, 817k lines of Zig across 619 files, corporate sponsors, pre-0.1 but long-running. This is settled practice, not a new project's experiment.

---

## 1. Multi-stage snapshot tests — the big one

Roc's primary test strategy is **386 snapshot files**, each a markdown document holding one input snippet and the pinned output of *every compiler stage*:

```markdown
# META
description=..., type=snippet
# SOURCE
~~~roc
foo =
    "one"
~~~
# EXPECTED
NIL
# PROBLEMS
NIL
# TOKENS
LowerIdent,OpAssign,StringStart,StringPart,StringEnd,EndOfFile,
# PARSE
(file (statements (s-decl (p-ident (raw "foo")) (e-string ...))))
# FORMATTED
...
# CANONICALIZE
...
# TYPES
(inferred-types (defs (patt (type "Str"))))
```

Regenerated with one command (`zig build run-snapshot-tool`); the reviewer's job is to read the *diff* and confirm the change was intended. Their own framing is the useful part:

> **Verify Correctness** (unit tests, narrow, single function) vs **Validate Behaviour** (snapshots, "relevant debug-level information depth and multiple-compiler-stage breadth").

### Why this fits Aether specifically

**We already have the hard parts and don't use them.** `aetherc --dump-ast`, `--emit=ast` (post-typecheck JSON) and `--emit=inspect` all exist. I checked whether their output is snapshot-grade:

- `--dump-ast` output: **deterministic** across runs, human-readable, carries types and line/col.
- Generated C: **deterministic** across runs.
- Only hazard found: `#line` directives embed absolute source paths (2 lines in a small sample) — trivially normalised.

So this needs no compiler change to start. And exactly **one** test in the tree currently pins any of these surfaces (`tests/integration/aetherc_emit_ast/`).

**It targets our actual defect profile.** The bugs that have hurt recently were mid-pipeline and invisible until the C compiler or a downstream user complained:

- #1598 — a rename pass rewrote definitions but not value references (found by aeo, presented as an error in generated C naming a symbol the user never wrote).
- #1590 — `aether_lib_meta` emitted with wrong linkage (found by avn at link time).
- #1366 / #279 — extern and reserved-name collisions.

Every one of those would surface as a *reviewable diff in a snapshot* the moment the pass changed, rather than as a stranger's bug report weeks later. A snapshot pinning the emitted C for a leading-underscore function passed as a value would have caught #1598 in the PR that broke it.

**It composes with #1603.** Cyrus's `// @stdout:` directive covers *runtime behaviour* of a whole program; Roc's snapshots cover *compiler-stage output*. They're complementary, and the Cyrus one is the cheaper first step.

### Suggested shape

Start with the stages we can already emit, on a small corpus (20–30 files) covering the codegen passes with a bug history: name mangling/renames, extern collisions, closure lowering, tuple returns, builder/trailing-block desugaring.

```
tests/snapshots/rename_underscore_fn_as_value.md
  # SOURCE / # AST / # EMITTED_C (normalised) / # PROBLEMS
```

Plus `make snapshots` to regenerate and `make check-snapshots` to verify. Non-negotiable if we do it: **normalise absolute paths** and keep regeneration one command, or the files rot.

## 2. A rule-shaped agent doc, separate from the orientation doc

Roc keeps `AGENTS.md` (11 lines) + `AGENT.md`/`.rules` (98 lines, byte-identical copies for different tools). They are *categorical prohibitions*, not orientation:

> - Workarounds are categorically forbidden in this code base.
> - Fallbacks are categorically forbidden in every stage of compilation other than specifically parsing and error reporting.
> - Heuristics are categorically forbidden in every stage other than parsing and error reporting.
> - Every compiler stage must consume explicit data produced by earlier stages rather than trying to recover, guess, reconstruct, approximate, or "best effort" its way to missing information.
> - Backends are categorically forbidden from thinking about reference counting in any way other than dumbly following the explicit LIR `incref`/`decref` statements.
> - When `zig build minici` fails in one section, fix and rerun *that section* until it passes; only then rerun the full build — so the full run finds the next failure rather than being the retry loop.

Ours (`LLM.md`, 618 lines) is orientation-shaped — "how Aether works, idioms that bite" — and genuinely good at that. But its **Invariants to not break** section is at line 583, and phrased descriptively. The two documents are doing different jobs and only one of ours exists.

Worth considering, drawn from rules we've actually needed and re-derived repeatedly:

- Verify an install by **compiling**, never by `--version` (see #1602 — this cost the aeo line a nine-step diagnosis, and it's at least the third time).
- A check that cannot fail is worse than no check (the "always-SKIP test is theatre" principle).
- `[skip actions]` is branch-commits only, never a PR title.
- Don't claim a fix works without running the failing case first *and* confirming the test fails without the fix.
- Prefer fixing the cause over widening a tolerance/timeout.

Roc's `AGENTS.md` + `.rules` duplication also solves a practical problem: different agent tools look for different filenames. Ours only exists as `LLM.md`, which most tools won't find by convention.

One rule of theirs I'd explicitly **not** adopt: *"All use of git is strictly forbidden for diagnostic purposes... Whether an issue existed before is irrelevant."* That's the opposite of how we work, and correctly so — establishing that `windows_crt_symbols` and `http_server_h2` fail on clean `main` is what stopped two unrelated failures from being blamed on a codegen PR this week. Their rule presumably reflects a different failure mode (agents rabbit-holing in history); noting it as a considered rejection rather than an oversight.

## 3. A compiler Glossary as a first-class doc

`Glossary.md` defines the vocabulary — IR, interning, canonicalisation, compiler phase vs pass, symbol, type variable, monomorphisation — with short examples. It's aimed at newcomers to *the compiler*, not to the language.

We have `docs/` covering features well, but a contributor (or agent) meeting `codegen_expr.c` has no single place that defines our terms of art: what a *pass* is here, what `_ctx` injection means, what "the drain" is for closures, what a *builder* is versus a trailing block. That vocabulary currently lives in scattered comments and in people's heads — and this session alone I've had to reconstruct "transient-callback drain" and "owned-list coercion" from source comments.

Cheap to start, high leverage for onboarding.

## Also noted, lower priority

- **`//!` module docs on every file and a `README.md` in every source directory**, enforced by convention. Ours are inconsistent.
- **REPL snapshots** (`type=repl`) — a session transcript as a test, with `»` prompts and `---`-separated expected outputs. We have REPL tests; this is a tidier format if they ever grow.

## What NOT to copy

Roc's language design is nearly orthogonal to ours: pure functional, immutable-by-default, managed memory with refcounting, a platform/application split where the host owns `main`, no direct C-style pointers. The one superficially tempting idea — the platform/app split — is a *different* thing from our `--emit=lib` host embedding, and adopting its vocabulary would confuse rather than clarify.

## Sequencing

1 is the substantial one and pairs naturally with #1603's directive runner (shared harness, shared normalisation). 2 and 3 are documentation work that could land immediately and independently, and 2 is the one with the best cost/benefit ratio today.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

---

## Follow-up, 2026-10-01 (Paul Hammant)

**Re-analysis against a fresh snapshot (2026-10-01).** `not-ours/roc` is now the 2026-10-01 tree (HEAD = roc PR #11952). Still a shallow single-commit clone, so still no commit-history or churn citations — everything below is measured off the tree. Scale moved a lot in seven weeks: **845 Zig files / 1.02M LOC** (was 619 / 817k, +37% files), the Rust compiler is gone (`crates/` absent, 11 stray `.rs`), and three large design documents appeared at the root. The three recommendations hold; one got stronger, one got cheaper to start, and one correction to the survey's own measurements is owed.

## 1. Snapshot tests — they went further than the survey described

| | August survey | 2026-10-01 |
|---|---|---|
| snapshot files | 386 | **1,326** (`test/snapshots/`) |
| types | snippet, repl, file, expr | + **`mono`** (11), `docs` (21), `header` (13), `statement` (12), `dev_object` (10), `reporting` (4), `package` (3) |
| stages pinned | TOKENS, PARSE, FORMATTED, CANONICALIZE, TYPES | + **`# MONO`** (post-check monomorphisation output), `# OUTPUT` for the 321 REPL transcripts |
| regeneration | `zig build run-snapshot-tool` | same, plus `--update-expected` and `--trace-eval` |
| drift | "or the files rot" (my caveat) | **a CI step fails if tracked snapshots differ from fresh regeneration** (`CheckSnapshotDiffStep` in `build.zig`: *"Tracked snapshots changed after regeneration. Run 'zig build run-snapshot-tool' and commit the result."*) |

The last row is the important one. The survey said one-command regeneration was non-negotiable or the corpus rots; they made rot a build failure. 3.4× growth in seven weeks while the pipeline was being rewritten is the evidence that the gate works — the corpus is what let them rewrite the pipeline.

**Our side, since August:** no `tests/snapshots/`, no `make snapshots`. Tests pinning an emit surface: two now (`aetherc_emit_ast`, `cross_lib_no_spurious_unresolved`), was one. #1603's `// @stdout:` directive runner — the "cheaper first step" — is still open and unimplemented. So neither this item nor its prerequisite moved.

**But the harness got built anyway, for a different reason.** #2303 (`.aea` artifacts, #1746) ships a **front-end fingerprint** — a build-time hash of the lexer, parser and AST sources — and `tests/integration/aea_artifacts/test_aea_artifacts.sh` asserts **byte-identical generated C and byte-identical diagnostics** with and without artifacts, using `cksum` rather than `cmp`/`diff` because the Windows MSYS2 lane has no diffutils. That is a one-slice snapshot gate for emitted C and for diagnostics, with the cross-platform byte-compare and the stage-the-install plumbing already solved. The cheapest start is now: lift that comparison machinery into a `tests/snapshots/` corpus of emitted C for the codegen passes with a bug history (renames, extern collisions, closure lowering, tuple returns, builder desugaring). Same recommendation as August; the first 20 files are now an afternoon, not a harness project.

## 2. The rule-shaped agent doc — the strongest new finding

`AGENTS.md` is still 11 lines and `AGENT.md` = `.rules` still 98 lines byte-identical, but the content moved. The categorical prohibitions survived verbatim; the git-forbidden-for-diagnostics rule survived (still a considered rejection on our side — bisecting against clean `main` is how we avoided misattributing failures this week too). Two rules are new:

- Fuzzers must compose small typed constructs randomly; no catalog-style scenario emitters.
- **"Never add a probe-then-mutate rewrite to the checker without a rule declared in `design.md`'s *Solver-Mutating Rewrites* section."** And it is enforced by signature, not by review memory: `Store.dangerousSetVarRedirect(comptime rule: RedirectRule, …)` takes an enum member; every call site names one (`.hosted_try_question_widening`, `.row_union_normalization`); adding a member requires a `design.md` declaration and a Rewrite Inventory update in the same change. Eight references in `src/`.

That is a **design document made load-bearing**: the code cites the doc by name, so a diff that quietly changes typing policy shows up at review as a new enum member rather than as a plausible-looking fix. The motivation in `design.md` §Solver-Mutating Rewrites is exactly our #1598 shape — "a probe-then-mutate rewrite is indistinguishable at review time from a change to the language's typing rules: it passes its own repro, and nothing flags that policy changed." `design.md` is 19,379 lines / 43 sections; `reunify.md` (2,328) carries a *premise ledger: what verification established* so settled facts aren't re-litigated — the same instinct as our evidence-based `AETHER_PIN` comments and `asks/REPLY-*.md` RESOLVED updates.

**Our side, since August:** the aether root still has only `LLM.md` (661 lines, was 618) and `CONTRIBUTING.md` (913); no `AGENTS.md`/`AGENT.md`/`.rules`/`CLAUDE.md` (the workspace-level `AGENTS.md` one directory up is orientation, not rules). *Invariants to not break* is still at line 626 and still descriptive — good content (`--emit=lib` capability-empty, `aether_<name>()` mangling stable, `std.json` insertion order, every emitted C symbol WASM-linkable), wrong shape and wrong position. Of the five rules the survey proposed writing down, **one is done**: `[skip actions]` for docs-only commits is now `CONTRIBUTING.md` § "Docs-only PRs", HEAD-commit-only with cautions, and Paul applied it live today (#2339). The other four — verify an install by compiling not `--version`; a check that cannot fail is theatre; prove the test fails without the fix; fix the cause not the tolerance — are not written anywhere I can grep. They keep being re-derived instead: writing #2339 today, two candidate entries were dropped because they *didn't* reproduce when actually run, which is rule four doing its job by hand.

Recommendation unchanged and sharpened: a ~15-line `AGENTS.md` in the aether root (plus `.rules`/`CLAUDE.md` copies so every tool finds it), categorical, with the five rules and the *Invariants* section promoted into it; `LLM.md` stays orientation. One thought from the `RedirectRule` pattern, offered not recommended: our analogue of a review-invisible policy change is a codegen rename pass (#1598 rewrote definitions and not references). A `RenameRule`-style enum that every rename site must cite would make the next one a visible enum member. Fit is partial — we have no type solver with a mutation primitive — so it earns a look, not a slot.

## 3. Glossary — unchanged, still cheap

Theirs grew to 647 lines / 60 headings. We still have none (`docs/` has no glossary; the terms the survey listed — pass, `_ctx` injection, the closure drain, builder vs trailing block — are still in comments and heads). `docs/edge-cases.md` (#2339) just landed as a sibling prose doc with an explicit "how to add an entry" rule; a `docs/glossary.md` with the same discipline is the natural next one.

## Corrections to the survey's own measurements

- **"A `README.md` in every source directory, enforced by convention" was overstated.** Roc: 30 of 91 `src/` directories (33%). The `//!` module-doc claim holds: **844 of 845** files start with one. On READMEs we are *ahead* for `std/` — #1523's census has 85/85 modules covered (79 written, 6 waived) — and behind for the compiler: of `compiler/`, `compiler/{parser,codegen,analysis}`, `runtime/`, `runtime/{actors,scheduler}`, `tools/`, `tests/`, only `runtime/actors` has one.
- The four bugs cited as motivation (#1598, #1590, #1366, #279) are all closed; the argument was about detection latency, not state, and stands.
- REPL snapshots: 321 now, with `# OUTPUT` sections. Still "if ours grow".

## What not to copy — one addition

Unchanged on the language design. New: `experiments.md` (425 lines of simdjson-style parser-optimisation experiments) — our parser is not the bottleneck (#2303 measured ~190 ms → ~160 ms for 40 modules, with type-check, codegen and the C compile unaffected). `design.md`'s LIR/ARC/backend material is the managed-memory half we deliberately don't have.

## Sequencing, revised

2 first — it is a 15-line file and the rules are being paid for in re-derivation weekly. 3 is an afternoon. 1 is still the substantial one, but its entry cost dropped to "reuse `test_aea_artifacts.sh`'s compare harness on 20 emitted-C files", and #1603's directive runner is no longer the prerequisite it looked like.
