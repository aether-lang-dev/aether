# Bounds-check reporting and `@checkfree`

The implementation covers the [line report](../language-reference.md#bounds-checks-by-source-line) and an initial set of integer range proofs. Both `ae check` and `ae build` now enforce [`@checkfree`](../language-reference.md#requiring-a-check-free-function).
The verifier follows direct calls and simple local closure bindings.
It rejects calls it cannot resolve to an Aether source body, including
runtime builtins. The pilot sites below are candidates for adoption.

## What the report measures

Goose's `--bce-lines` reports checks kept and removed per source line. Its `checkfree fn` also checks callees. Aether can offer the same source-level feedback at its own compiler boundary, where aetherc lowers Aether into C. A check counted as kept may subsequently disappear under GCC, Clang or another C compiler. That boundary gives the report the same meaning for an executable, a library and an `--emit=csrc` build. [Goose CLI reference](https://github.com/aardappel/goose/blob/0c1a7ce2c2e2ca0b0a6d3c7bdf23dae18e89e7e6/docs/command_line.md) · [Goose `checkfree` reference](https://github.com/aardappel/goose/blob/0c1a7ce2c2e2ca0b0a6d3c7bdf23dae18e89e7e6/docs/reference.md#checkfree-fn)

Aether already elides in-range integer literal indices into fixed arrays and emits an unbounded-view body for eligible slice-parameter functions. The general body keeps its guarded indexing. A local emitted-C probe confirmed that `a[1]` on `int[4]` was direct, `a[i]` used `aether_array_index`, and `for i in 0..s.len { … s[i] … }` still used `aether_slice_at` in the general body and `aether_slice_view_at` in the view body. The earlier range-proof proposal gives examples of the next proofs to add. [Array lowering](../../compiler/codegen/codegen_expr.c) · [View specialization](../../compiler/codegen/codegen_func.c) · [Aether #1071](https://github.com/aether-lang-dev/aether/issues/1071)

## 1. Report what aetherc emits today

Add `--bce-lines` to aetherc and forward it from `ae check` and `ae build`.

```text
aetherc --check --bce-lines kernel.ae
ae check --bce-lines kernel.ae
ae build --bce-lines --emit=csrc kernel.ae
```

`--check --bce-lines` runs through the same bounds decisions as C emission and writes no build artifacts or generated C. A build prints the report alongside its usual output and produces its usual artifacts. Write the report to stderr so aetherc can combine it with `--emit-c`, which writes C to stdout. A report with kept checks succeeds. Compilation errors retain their usual status and suppress the report if compilation cannot complete the analysis. A reporting build must run the compiler on a warm binary cache or replay a report stored with the same build inputs. The initial implementation can bypass cache hits for this flag.

Count one check per source operation, even if its predicate tests several inequalities. Print one row per file and line, sorted by display path and numeric line. Include imported source that participates in that compilation. Use the same path mapping as source diagnostics and original source locations for generated copies. For each nonempty row show `kept`, `elided` and `unchecked` counts. Follow the row with columns, operation kinds and reasons for kept or unchecked sites, ordered by column. Use a summary even for zero sites so a successful empty report is visible. The baseline probe puts the literal, dynamic fixed-array access and bounded-loop access on separate lines.

```aether,fragment
fn probe(a: int[4], b: int[], i: int) -> int {
    first = a[1]
    next = a[i]
    for k in 0..b.len {
        first = first + b[k]
    }
    return first + next
}
```

```text
kernel.ae:2  kept=0 elided=1 unchecked=0
kernel.ae:3  kept=1 elided=0 unchecked=0
  col 13  array read  index range not proven
kernel.ae:5  kept=0 elided=1 unchecked=0
bce: kept=1 elided=2 unchecked=0
```

Classify a site as **kept** if any emitted body retains its bounds predicate. Classify it as **elided** if aetherc proves the relevant finite bounds for every emitted instance. Classify an access that already has raw-pointer semantics as **unchecked**. For mixed copies, keep one site count, add the variant detail, and give `kept` precedence, followed by `unchecked`. Use an AST origin identity for deduplication, with the source span and operation kind for display, so nested accesses and two accesses on one line still count independently. Compiler-generated sites use the responsible source construct as their origin. For example, the indexed read made by `for x in xs` belongs to the loop header. Use a reason such as `index range not proven` when the existing lowerer has no finer explanation. Avoid inventing proof failures for analyses that have never run.

| Operation | Reporting boundary |
| --- | --- |
| Fixed-array and slice subscripts | Reads, writes, compound writes and increments. Count a checked place once if lowering computes its address once. Include accesses nested in the base or index. |
| Slice ranges | Count checked bounded or open-ended construction. `s[..]` is a whole view. On a raw view, report surviving numeric range checks while making clear that the source has no known extent. |
| String subscripts | Count the string helper's bounds predicate. `s[s.len]` is legal and returns the terminator, so the upper bound differs from a slice's. |
| Raw typed views | Show a straight `p as T[]` subscript as unchecked. If lowering still emits an unbounded-sentinel test at such a site, show that detail. A generic slice parameter with a checked body still counts as kept. |
| Other predicates and calls | Explicit guards, contracts, read-only-view checks, null checks, pattern-match length tests, and collection or FFI checks implemented inside helpers are outside the bounds count. An Aether helper's own subscripts are reported in its source when that body is in the compilation. |

Record the decision at the code that selects the checked or direct path, including sequenced stores and synthesized reads. Factor any duplicated selection into a shared routine or result. A dry run of that same lowering can serve `--check --bce-lines` initially. This captures generated paths and ties each report entry to the actual emission decision. Keep ordinary `ae check` on its existing fast path through this stage. The report itself must leave generated C and runtime behavior identical.

## 1b. Prove common ranges

The first pass scopes a fact to a top-level loop or guarded block, or to a direct return after a guard. It recognizes a saved length when the local and its source remain stable. On the SHA-2 module the fixed-array rules account for 16 elisions, and the saved length in `update` accounts for the seventeenth. Stable facts carry into nested blocks. Arbitrary control-flow joins and elimination of range construction checks remain future work.

### Nested and strided loops

For a positive constant step, the last visit is `lo + ((limit - 1 - lo) / step) * step` using integer division on a nonempty range. The final increment must also fit. For fixed arrays, the compiler combines inclusive intervals for addition, subtraction, constant multiplication and remainder by a positive constant. Every intermediate must stay in `0..INT32_MAX` inclusive. A slice bound `i < xs.len / width` proves `xs[i * width + lane]` when the lane stays within the group. The compiler follows the same rules for reads and stores.

The [regression driver](../../tests/integration/bce_lines/test_nested_ranges.sh) checks the real ML-KEM `ZETAS[64 + i]` lookup and the nested SHA-3 permutation. The staged NTT counter and caller-supplied polynomial base remain checked. The driver also tests a bounded version of Ae3d's 19 by 37 input layout. Ae3d's own `tests/test_kernel.ae` exercises nested iteration over fixed arrays, including compiler-generated 64-bit counters. Its raw shader views still have no proven extent.

### Indexing a subrange

For an immediate access such as `a[lo..hi][j]`, the [subrange tests](../../tests/integration/bce_lines/test_subrange_proofs.sh) distinguish the range check from the element check. The constructor still validates the range before returning a view. The element check can disappear when the largest possible nonnegative index is smaller than the minimum upper bound minus the maximum lower bound. For `a[i..i + width][j]`, the same stable `i` occurs twice, so the minimum width suffices once the addition is safe.

A fixed array supplies an omitted upper bound. An explicit upper bound also works on a slice parameter because a successful construction establishes the length. A short input still panics at construction and a store still checks for a read-only view.

Add a conservative proof pass after typing and target selection. Have lowering consume its decisions for both the report and C output. Start with known lengths, dominating local guards and canonical induction variables. Support the ordinary `for i in 0..s.len` and `while i < N` idioms, including the simple constant offsets used by the SHA-2 schedule. A second slice requires its own length fact, even when both accesses use the same index. Subranges need all of `0 <= lo <= hi <= len`. A successful length guard on a slice entails a finite bound only where it excludes the unbounded sentinel under Aether's `.len` semantics.

Use Aether integer widths and conversions, including the effective index passed to lowering. An affine fact about `i + c` or `stride * i` requires a proof that the expression cannot wrap at its evaluated width before the index conversion. Use flow-sensitive facts tied to stable binding and slice-header versions. Drop affected facts at reassignment, growth, rebind through alias, or calls and captures that may change a tracked place. At joins keep only facts valid on every incoming edge and handle early exits and loop backedges. Defer general alias inference, nonlinear proofs and caller-specific range propagation until the report shows a need.

Recognize a `requires` or `where` fact only if the compiler has proved it statically or the corresponding runtime guard executes before the access. Run that logic under the effective compiler options. A flag that suppresses a guard, such as aetherc's `--no-contracts`, also removes its facts unless proved independently. Permit equivalent explicit guards and early exits. A guard may keep its own branch outside an inner loop.

Elide the proven bounds predicate while preserving evaluation count, order, address computation, lvalue behavior, read-only checks and ownership on every exit. For example, a slice write may still need to refuse a read-only view after its range is proved. Treat any missing fact as a request for the existing checked lowering. Keep the initial pass to removal at proven sites. Introducing a hoisted panic or a loop version with a different panic point requires a separate semantics proposal because these panics can be caught and stores before them are observable.

## 2. Require the guarantee with `@checkfree`

Use an Aether function attribute, `@checkfree`, on a definition. It requires zero retained compiler-generated bounds checks in every emitted body of that function and in source Aether bodies it may call synchronously. Apply the rule to all clauses of an annotated function, including its executed defers, locally resolved closure calls, compiler-emitted copies and specializations, and paths selected for the target. Ordinary helpers can be checked as callees without adding the attribute. Check known callees to a fixed point across recursion. If any emitted generic body is callable from the checked context, count it, even if a downstream C compiler may inline and fold it away. A closure that is only created or handed back has no synchronous call edge. A spawned actor's later execution is outside that edge. Evaluate call arguments in the function that executes them.

```aether,fragment
@checkfree
sum(xs: int[]) -> long {
    long total = 0
    for i in 0..xs.len {
        total = total + xs[i]
    }
    return total
}
```

Make `ae check` and `ae build` enforce the same verdict for annotated definitions, with or without the report. A kept check is an error at the access, with a note at the annotation and, for a callee, a deterministic call chain. Emit each distinct failing site once per annotated root. Name the missing fact when known, such as the upper bound for `dst[i]`. An unresolved indirect call, extern, or binary import with no inspectable Aether body yields an error at the call. Explicitly unchecked indexing through a raw view also fails verification, so a cast cannot satisfy the attribute by bypassing a checked access. Code proved unreachable in an unbounded-view body, such as the loop in `sum` when `.len` is `-1`, satisfies the rule vacuously. Forming a bounded view over foreign storage still relies on the caller for the extent and lifetime of that allocation.

The attribute verifies the compiler's bounds decisions. Explicit `if` guards, panic calls, arithmetic, read-only checks and function-call overhead may still generate branches. Treat a report about cryptographic code as an inventory of compiler-inserted checks. Continue using the existing constant-time tests and inspect native assembly where instruction shape matters. [Aether crypto testing guidance](../writing-security-sensitive-code.md)

## Pilot sites

| Consumer | What to verify |
| --- | --- |
| ae3d native `kernelcard_forward` and `particles_step` | Compile an Aether entry point that imports the generated native modules. The sample runner `forward_run` calls the generated `forward`, which uses `shaderlib.floats_at_i` and `floats_set`. These helpers check `data`, the index and `count` explicitly, return zero for an out-of-range read or skip an out-of-range write, and access a raw typed view. The report should identify those accesses as unchecked. For a first `@checkfree` pilot, use a small native path over bounded typed slices after validating its dispatch range and dimensions, and preserve the fallback for out-of-range reads and writes. Change `quotegen.native_add` if the pilot is generated. Compare native results via `test_kernel` and inspect or benchmark the native loop. [Native forward](https://github.com/aether-lang-dev/ae3d/blob/42b9a6488c5a7349b36f6062a01396ebae3b0dbb/tests/lib/kernelcard_native/module.ae) · [Particle kernel](https://github.com/aether-lang-dev/ae3d/blob/42b9a6488c5a7349b36f6062a01396ebae3b0dbb/src/ae3d/particlekernels_native/module.ae) · [Accessors](https://github.com/aether-lang-dev/ae3d/blob/42b9a6488c5a7349b36f6062a01396ebae3b0dbb/src/ae3d/shaderlib/module.ae#L966-L973) |
| SHA-2 `process_block_256` and `process_block_512` | Inspect `ctx.w[i]`, `ctx.w[i - 16]` and `K256[i]` or `K512[i]` in the schedule and rounds. The loop bounds and fixed array sizes exercise the first proof increment. The block-load path also calls `bytes.get_be32` or `bytes.get_be64`, with checks inside the bytes implementation. Keep that distinction visible and start the annotation pilot with an inspectable schedule or round kernel. [SHA-2 source](../../std/cryptography/sha2/module.ae) |
| ML-KEM `ntt` and `inv_ntt` | Use `ZETAS[k]` and `pv[base + jj + len]` as report fixtures for a table lookup and a strided slice access. The table counter, nested loop bounds and `j * N` storage relation may exceed the first proof pass. Keep the checks until those facts are proved and use existing conformance and constant-time gates for any change. [ML-KEM source](../../std/cryptography/mlkem/module.ae) |

## Acceptance checks

- Pin report rows for literal elision, dynamic fixed-array indexing, bounded and unbounded slice variants, same-line accesses, an imported function, a string terminator, synthesized iteration, read-modify-write and checked subranges. Compare report-only output to build output for the same target and effective options. Confirm repeated cached builds report the same sites and stdout from `--emit-c` remains valid C.
- Check emitted C for proven and retained sites using both GNU and portable C paths. Run positive and negative cases, including a caught out-of-range panic, empty and one-element inputs, negative and one-past indices, inverted ranges, width overflow, rebinds or growth after a guard, and calls that may mutate a tracked place. Include a side-effecting store with a catch so the failing index still trips at the same point. Confirm read-only rejection survives elision of a store's bounds predicate.
- Show the first proof succeeds on an independently bounded loop and fails to elide after an off-by-one mutation or when a second slice lacks a length relation. Check contract-dependent cases with runtime contracts disabled and enabled. Keep a differential compiler-test path with the new proofs disabled so tests can compare execution and panic behavior.
- Require a successful annotation for a proved loop and an error for a surviving read, write or subrange, a callee with a retained check, an unchecked raw view, and an opaque call. Cover recursion, selected `when` arms, multiple emitted bodies and identical `ae check` and build verdicts. Deliberately break a proof premise and verify that the annotation fails.
