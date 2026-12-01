<!-- Cross-reference: Cyrus vs. Aether. -->
<!-- Lifted from issue #1603 (with its comments) so the notes live next to the code; see #3921. -->

# Test-infrastructure lessons from Cyrus: in-file expectations, per-test compiler args, an ABI conformance matrix, and an Unimplemented diagnostic level

> **Status:** Research notes, not a roadmap. Moved from issue #1603, opened by Paul Hammant on 2026-08-15; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

Survey of [cyrus-lang/Cyrus](https://github.com/cyrus-lang/Cyrus) (a systems language in the same rough space: no GC, C ABI, LLVM backend) for anything worth adopting. Four candidates, ranked by measured payoff. Nothing here is a language-design proposal — see "What we should NOT copy" at the end.

**Provenance, since it bears on how much weight to give this:** Cyrus started Dec 2024, has ~2,243 commits, 30 releases, 12 contributors, and is at version 0.0.4. So these are conventions that have survived 20 months of iteration, not fresh ideas. (My first read said "one squashed commit, no track record" — that was an artifact of a `--depth 1` clone, corrected here.)

---

## 1. Expected output declared IN the test file — the big one

A Cyrus test is the whole test:

```cyrus
// @stdout: sum=7, sub=-3, mul=10, div=0, rem=2

import std::libc{printf};

pub fn main() {
    const a = 2; const b = 5;
    printf("sum=%d, sub=%d, mul=%d, div=%d, rem=%d\n", a+b, a-b, a*b, a/b, a%b);
}
```

279 test files, three directives (`@stdout`, `@stderr`, `@compilerArgs`), one **495-line** Python runner.

### What the same coverage costs us today

| | count |
|---|---|
| `tests/integration/` directories | 391 |
| hand-written `test_*.sh` harnesses | 323 |
| **total lines of shell harness** | **24,946** |
| harnesses that ONLY build-and-grep-stdout | **166** |
| harnesses genuinely needing shell (servers, ports, valgrind, `nm`, checksums) | 44 |

So **~40% of the suite is a 60-line shell file wrapping what one comment could say.** The remaining 44 keep their scripts — this proposal does not touch them.

### Why this is worth doing beyond the line count

- **The expectation moves next to the code it describes.** Today it lives in a sibling file, so reading a test means reading two files and mentally joining them on a `grep -q` string.
- **It removes a recurring footgun.** A standalone `.ae` fixture with no `main()`, or one that fails by design, must be added to `tests/ae_sweep_prune.txt` or the bulk sweep runs it and reports a spurious failure. That list is now **175 entries**, and forgetting an entry is a known trap ("passes local, fails CI = the tell"). A directive-driven runner knows what a file expects, so most of those entries stop being necessary.
- **It stops us hand-rolling harness boilerplate.** Every new harness re-implements `mktemp` + `trap` + `fail()` + ANSI-stripping. Three were written in a single session recently (`spec_why_message`, `ae_add_release_artifact`, `fn_value_rename`); two were pure grep-for-a-string and would have been one directive each.
- **We already reach for this convention informally.** 12 `.ae` files carry `// expect: null`-style comments that nothing enforces — the idea is already here, just without a runner behind it.

### Shape

Start additive, no migration required:

```
// @stdout: 42 43
// @exit: 0
```

`make test-ae` reads directives when present and behaves exactly as now when absent. Convert opportunistically; the 44 shell-y ones never convert. `@stderr` matters for a case we hit recently — asserting *failure* text, which a passing suite cannot observe.

## 2. `@compilerArgs:` — per-test compiler flags

Their ABI tests pull in a C sidecar declaratively:

```
// @compilerArgs: -z=./tests/abi/structs_library.c
```

Ours needs a bespoke script to pass `--extra foo.c`. This composes with #1 and removes another class of near-identical harness.

## 3. A real ABI conformance matrix

Cyrus keeps **9 paired `.cyrus`/`.c` files** — structs, unions, enums, variadic, lambdas, pointers, globals, many-args, basic types — each compiled by a real C compiler and linked against.

We have ~17 `c_*` / `extern_*` integration dirs, but as ad-hoc points rather than a matrix, so coverage gaps are invisible. Given C-ABI fidelity is Aether's central bet — and given #1590 (weak `aether_lib_meta`), #1366 (extern collisions) and #1598 (renamed functions as values) were all ABI-boundary bugs found by downstream users rather than by us — a systematic per-category matrix is the obvious shape. Bonus: it would have caught #1598's extern half, which *linked cleanly and segfaulted*.

## 4. An `Unimplemented` diagnostic level

Cyrus's diagnostics have three levels — `Error`, `Warning`, **`Unimplemented`** — plus an `@unimplemented` intrinsic that traps at runtime with file/line.

We currently have no way to say "this is a real gap, not your mistake." Live example: `--emit=lib` capability stubs report their feature as "unavailable" in a way indistinguishable from a genuine failure, and the FreeBSD/Windows cross builds ship exactly those stubs. A distinct level makes "not built yet" greppable and honest, and pairs well with the "a check that cannot fail is theatre" principle already applied elsewhere in this repo.

---

## What we should NOT copy

The language-design headlines — generics, interfaces, dynamic dispatch, monomorphization, `->` vs `.` for pointer indirection, "zero runtime" — are a different set of bets and several cut directly against ours:

- **`->` vs `.`** is deliberately *more* syntax to surface pointer indirection. Aether's actor model deliberately hides it.
- **"No runtime"** is incompatible with our scheduler, which is the product, not an implementation detail.
- **Generics/interfaces** are a large surface with no current demand in our issue tracker.

This is a divergent-goals judgement, not a quality one; Cyrus looks well-built for what it is aiming at.

## Suggested sequencing

1 and 2 together (one runner change, immediately useful, additive). 4 is small and independent. 3 is the largest but has the best defect-prevention argument, and could start by simply organising the existing 17 dirs into a named matrix and filling the visible holes.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

---

## Follow-up, 2026-10-01 (Paul Hammant)

Re-surveyed against a fresh clone of Cyrus (HEAD `60d6ef2`, 2026-09-28) and Aether `main` at 0.749.0. Two things to report: Cyrus has moved in a direction that strengthens item 1 and adds a mechanism we didn't have in August, and on our side nothing from this issue landed while the cost it measured grew by two thirds.

(Provenance note: the fresh clone is `--depth 1` again, the trap the body already warns about, so the repo numbers below are from the GitHub API, not the clone: ~2,460 commits, 12 contributors, last push 2026-09-29, releases are now nightlies.)

## What changed in Cyrus

**They started self-hosting, and the test format carried across unchanged.** `toolchain/stage1` is a 2,294-line Cyrus compiler (lexer, parser, analyzer, codegen scaffolding), beside the ~60k-line Rust `stage0`. Tests split into `tests/stage0` (373 files) and `tests/stage1` (188 files), and a stage1 test is the same file with the same directive, run by a different binary. That is the strongest argument for in-file expectations I've seen: the expectation is runner-independent, so a test survives a change of compiler. Self-hosting is not an Aether direction (the compiler stays C), but the property is what matters: a test that is just a file can be pointed at anything.

**The runner grew from 495 to 1,976 lines and the directive set from 3 to 9:**

| Directive | Uses | What it is |
|---|---|---|
| `// @stdout:` | 336 | as before |
| `// @parse` + `/*@parse … @parse*/` | 182 | **snapshot block**: expected AST dump, or for `failures/` tests the rendered diagnostic including caret lines |
| `// @compilerArgs:` | 12 | now also `--profile=debug` / `--profile=release` / `--module-merge-mode=separate`: same program under several compiler configurations |
| `// @stderr:` | 10 | with `\n` escapes; used to pin runtime trap text (`hit UNIMPLEMENTED code at file:line`) |
| `// @tokenize` block | 6 | lexer snapshot |
| `//~ ERROR msg` / `//~ WARNING` / `//~ UNIMPLEMENTED` | 6 files | **inline diagnostic annotation on the offending line**, rustc-style, with `^`/`v` adjusters to point at a neighbouring line |
| `@stdin`, `@args`, `@beforeCompile` | 0 | defined, unused |

Plus `--repeat N` on the runner, and a `tests/stage0/issues/#NNN.cyrus` regression dir (we already do this: 41 `test_issueNNNN_*.ae` in `tests/regression/`).

The ABI matrix (item 3) is unchanged: the same 9 paired `.c` libraries, now under `tests/stage0/core/abi/`. The `Unimplemented` level (item 4) is unchanged and still exits non-zero like an error, rendered as its own word.

## What changed here

Nothing from the four items landed. The measured cost grew:

| | August | now |
|---|---|---|
| `tests/integration/` directories | 391 | **522** |
| hand-written `test_*.sh` | 323 | **470** |
| lines of shell harness | 24,946 | **41,994** (+68%) |
| `ae_sweep_prune.txt` entries | 175 | **218** |
| `.ae` files with any `// @…` directive | 0 | 0 |
| harnesses with no server/port/valgrind/nm/cksum (rough grep) | 166 | ~132 of 470 |
| harnesses that exist to assert a diagnostic (`*_reject`, `*_diag*`, `*_warn*`, `*_error*`) | – | 34 |

Three things did land that change the shape of the proposal:

1. **`ae test` exists now** (`docs/testing.md`): discovers `test_*.ae` / `*_test.ae`, pass/fail by exit code only. This is the natural home for a directive reader, rather than teaching `make test-ae`'s shell sweep. Run from the repo root today it reports `tests/integration/aether_extern_struct_import/test_aether_extern_struct_import.ae FAIL (compile)`, because that directory has a `lib/` sidecar that `tests/scripts/run_ae_test.sh` knows to `cd` into and `ae test` does not. That is the item-2 problem in miniature: the compile configuration lives outside the file. A `// @compilerArgs:` line (or `ae test` learning the `lib/` rule) fixes it.
2. **`--emit=ast` emits post-typecheck JSON**, with one shell test (`aetherc_emit_ast`). That is the raw material for Cyrus's `@parse` snapshot blocks. #1604 (Roc, multi-stage snapshot tests) asks for the same thing from a different source; these two issues should share one runner, not grow two.
3. **The parser does recover**: a file with two syntax errors reports both (`E0100` twice). So `//~ ERROR` annotations would be meaningful here, not just a single-error check.

## A gap the `//~ ERROR` form would have exposed

Probing for recovery, I found that `ae check` reports `OK: no errors` for

```aether,fragment
f() { return nope1 }
```

The undefined identifier is caught only by gcc (`error: ‘nope1’ undeclared`), mapped back to the `.ae` line. `aether_diagnostics.h` defines `ERR_UNDEFINED_VARIABLE = 2002`, and `typechecker.c` never emits it. A test written as `return nope1 //~ ERROR undefined variable` would fail today and tell us so. Our 34 diagnostic-asserting harnesses each grep for a string after a full build; none can pin a diagnostic to a line, so a diagnostic that moves, or that gcc produces instead of us, is invisible. I don't think this is filed; happy to open it separately.

## Revised proposal

- **Item 1, reaffirmed, re-homed in `ae test`.** Read `@stdout`, `@stderr`, `@exit`, `@compilerArgs` from the file; behave as now when absent. Add `//~ ERROR|WARNING msg` line annotations in the same change: they are what converts the 34 diagnostic harnesses, and they are the only form that can test parser recovery and diagnostic placement. Convert opportunistically; the server/valgrind/`nm` harnesses never convert.
- **Item 2 folds into item 1** (`@compilerArgs`), with the note that `aether.toml` `[build] cflags` already gives a per-*directory* mechanism (`ae_run_cflags` tests it); the gap is per-file, and `--lib` / `--extra` / `-D` are the flags tests actually need.
- **Snapshot blocks go to #1604**, with `--emit=ast` as the producer. Cyrus's `failures/` tests, where the snapshot is the rendered diagnostic, are worth copying: they pin caret rendering, which nothing tests here.
- **Item 3 (ABI matrix) unchanged** and still the best defect-prevention argument; we now have 24 ad-hoc `c_*`/`extern_*` dirs (was 17), still no named matrix.
- **Item 4 (Unimplemented) is cheaper than proposed.** We have numbered codes in ranges (1xxx parse, 2xxx type, 3xxx codegen) and `ERR_CODEGEN_UNSUPPORTED = 3001` already is the "not built" case. A distinct range or a distinct word in the renderer gets the greppability without a new level enum. Cyrus pairs the level with a runtime `@unimplemented` trap whose text tests pin via `@stderr`; we have `panic` for the runtime half.
- **New, low priority:** `@compilerArgs: --profile=…` as "run this test under several configurations" is a per-file version of our global `HARDEN=1` / valgrind lanes. Worth remembering if a test ever needs to assert it passes under both; not worth building ahead of that.

The body's numbers are now stale; I can refresh it to the table above if that's wanted.
