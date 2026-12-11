# Aether Architecture

This document provides an overview of Aether's compiler pipeline, runtime design, and key architectural decisions. [A tour of the compiler](compiler-tour.md) follows one program through the same stages and names the function at each step.

## System Overview

```
+--------------------------------------------------------+
|                    Aether Compiler                     |
|                                                        |
|  .ae -> Lexer -> Parser -> ModuleOrch -> TypeCheck -+  |
|                                                    |   |
|         .c  <- CodeGen <- Optimizer <--------------+   |
+--------------------------------------------------------+
                          |
+--------------------------------------------------------+
|                       GCC/Clang                        |
|              .c source -> native binary                |
+--------------------------------------------------------+
                          |
+--------------------------------------------------------+
|                     Aether Runtime                     |
|  Scheduler -> Actors -> Memory Pools -> Message Passing|
+--------------------------------------------------------+
```

## Compiler Pipeline

### 1. Lexer (`compiler/parser/lexer.c`)

**Purpose:** Convert source text into tokens

**Input:** Raw Aether source code (`.ae` file)

**Output:** Stream of tokens

**Process:**
1. Read source character by character
2. Identify token boundaries (whitespace, operators, keywords)
3. Classify tokens (identifier, number, string, keyword, operator)
4. Track line and column numbers for error reporting

`lexer_tokenize` lexes a whole source into a heap array that grows with the
input; the main file, every imported module and every `${...}` expression go
through it, so the only bound on a source file's size is memory.

**Example:**
```aether,fragment
x = 42 + y
```

Produces tokens:
```
IDENTIFIER("x") EQUALS NUMBER(42) PLUS IDENTIFIER("y")
```

**Key Files:**
- `compiler/parser/lexer.c` - Implementation
- `compiler/parser/tokens.h` - Token type definitions

### 2. Parser (`compiler/parser/parser.c`)

**Purpose:** Build Abstract Syntax Tree (AST) from tokens

**Input:** Token stream from lexer

**Output:** AST representing program structure

**Process:**
1. Consume tokens in order
2. Apply grammar rules (recursive descent parsing)
3. Build tree structure with each node representing a language construct
4. Report syntax errors with location information

**Key Concepts:**
- **Recursive Descent:** Each grammar rule is a function
- **Precedence Climbing:** Handles operator precedence
- **Error Recovery:** Attempts to continue parsing after errors

**Key Files:**
- `compiler/parser/parser.c` - Implementation
- `compiler/ast.h` - AST node definitions

### 2.5 Module Orchestrator (`compiler/aether_module.c`)

**Purpose:** Resolve all imports, parse module files, cache ASTs, detect circular dependencies

**Input:** AST from parser (scanned for `AST_IMPORT_STATEMENT` nodes)

**Output:** Populated `global_module_registry` with cached module ASTs

**Process:**
1. Scan program AST for import statements
2. Resolve each import to a file path (stdlib paths, lib/, src/)
3. Parse each module file (lex → parse → AST) with lexer state save/restore
4. Cache parsed ASTs in `global_module_registry`
5. Recursively process each module's own imports
6. Build dependency graph and detect circular imports via DFS

**Key Files:**
- `compiler/aether_module.c` - Orchestration, resolution, parsing, dependency graph
- `compiler/aether_module.h` - Module registry, dependency graph types

### 3. Type Checker (`compiler/analysis/typechecker.c`)

**Purpose:** Infer and verify types for local variables

**Input:** AST from parser

**Output:** Type-annotated AST

**Process:**
1. Two-pass: first collects declarations, then checks all nodes
2. Constraint-based type inference (Hindley-Milner style, max 100 iterations)
3. Report type errors with location information

**Key Algorithms:**
- **Type Inference:** Automatic type deduction for local variables
- **Two-Pass Checking:** Declarations collected before use-sites are checked

**Key Files:**
- `compiler/analysis/typechecker.c` - Type checking (two-pass)
- `compiler/analysis/type_inference.c` - Constraint-based inference

### 4. Optimizer (`compiler/codegen/optimizer.c`)

**Purpose:** Apply AST-level optimizations before code generation

**Input:** Type-checked AST

**Output:** Optimized AST

**Optimizations (always on):**

1. **Constant Folding**, `2 + 3 * 4` → `14` at compile time
2. **Dead Code Elimination**, `if false { ... }` block removed
3. **Tail Call Detection**, identifies recursive tail calls (detection only; loop transformation is pending)

**Optimizations (applied during codegen, `compiler/codegen/codegen_stmt.c`):**

4. **Arithmetic Series Collapse**, `while i < n { acc += C; i++ }` → O(1) closed form
5. **Linear Counter Sum**, `while i < n { total += i; i++ }` → triangular-number formula

**Key Files:**
- `compiler/codegen/optimizer.c` - AST-level passes
- `compiler/codegen/codegen_stmt.c` - Series and linear loop collapse

### 5. Code Generator (`compiler/codegen/codegen.c`)

**Purpose:** Generate C code from AST

**Input:** Optimized AST

**Output:** C source code (`.c` file)

**Process:**
1. Walk AST in depth-first order
2. Generate equivalent C code for each node
3. Emit actor runtime calls for actor constructs
4. Generate computed goto dispatch tables for message handlers
5. Detect single-int messages and emit inline fast paths

**Key Features:**
- Computed goto dispatch for message handlers
- Inline single-int message encoding (no payload allocation)
- `scheduler_send_local` / `scheduler_send_remote` routing based on `current_core_id`
- Locality-aware actor placement via `scheduler_spawn_actor` (caller's core, or core 0 for main thread)
- NUMA-aware actor allocation with derived-struct size

**Key Files:**
- `compiler/codegen/codegen.c` - Entry point and includes
- `compiler/codegen/codegen_expr.c` - Expression generation
- `compiler/codegen/codegen_stmt.c` - Statement generation and loop optimizations
- `compiler/codegen/codegen_actor.c` - Actor dispatch tables
- `compiler/codegen/codegen_func.c` - Function definitions
- `compiler/codegen/codegen.h` - API

**Deterministic output:**

The same compiler build given the same source emits byte-identical C,
every time. Two invariants make this true, and both are load-bearing:

1. **Emission order tracks AST/source order.** No codegen pass (or
   analysis pass that feeds codegen) iterates a hash-keyed container to
   emit declarations, helpers, string literals, or dedup tables. If a
   future pass needs keyed lookup, it must still emit in source order.
2. **No volatile metadata reaches emitted text.** The compiler bakes no
   timestamps, hostnames, or absolute build paths into generated C. The
   version string flows through the build-generated
   `runtime/aether_version.h` (numeric components only), not through
   codegen.

Scope boundary: the guarantee is per compiler build. A different
`aetherc` build (new version, different optimization passes) may emit
different C; the downstream C compiler's binary output is out of scope.

The property is enforced in CI by
`tests/integration/emit_c_determinism/test_emit_c_determinism.sh`,
which compiles a corpus twice and byte-compares the results, and
rejects timestamp macros outright.

## Runtime Architecture

### Actor System

**Design:** Lightweight process model with per-core scheduling

**Key Components:**

1. **Actor Structure** (`runtime/scheduler/multicore_scheduler.h`)

   The scheduler is handed a pointer to an actor and casts it to `ActorBase*`,
   so every actor struct starts with `ActorBase`'s fields. They are declared
   once, in the `AETHER_ACTOR_BASE_FIELDS` macro, and an actor struct expands
   the macro first; a hand-copied list drifts the moment a field is added.
   ```c
   typedef struct {
       AETHER_ACTOR_BASE_FIELDS
       int count;                       // the actor's own state follows
   } CounterActor;
   ```
   The fields, in order: `active`, `id`, `mailbox`, `step`, `step_payload`, `reply_slot`, `timer_slot`, `step_type`, `step_lock`, `step_inline`, `exit_flags`, `ready_queued`, `scheduler_owned`, `dead`, `mailbox_bound`, `assigned_core`, `auto_process`, `inflight`, `migrate_to`, `mailbox_pending`, `full_drops`, `thread_parked`, `incarnation`, `inbox`, `death_watch`, `thread`, `timeout_ns`, `last_activity_ns`, `alloc_size`, `destroy_state`, `release_message`, `spsc_queue`. The header comments each one.

2. **Message Structure** (`runtime/actors/actor_state_machine.h`)
   ```c
   typedef struct {
       int type;
       int sender_id;
       intptr_t payload_int;
       void* payload_ptr;
       struct {
           void* data;
           int size;
           int owned;   // AETHER_MSG_ZC_BORROWED, _OWNED, or AETHER_MSG_INLINE (#3534)
       } zerocopy;
       void* _reply_slot;
   } Message;
   ```

3. **Message Queue** (`runtime/scheduler/lockfree_queue.h`)
   - Lock-free SPSC ring buffer with cache-line aligned head/tail
   - Batch enqueue and dequeue to reduce atomic operations
   - Power-of-2 sizing with bitwise AND masking

4. **Message Dispatch** (generated code)
   - Computed goto dispatch table for direct label jumps
   - Message ID read from `msg.type` (not pointer dereference)

### Scheduler

**Design:** Partitioned multicore scheduler with work stealing and message-driven migration

**Architecture:**
```
+---------------------------------------------------------+
|              Partitioned Scheduler                      |
|  +------------+------------+------------+------------+  |
|  |  Core 0    |  Core 1    |  Core 2    |  Core 3    |  |
|  |  [A1, A2]  |  [A3, A4]  |  [A5, A6]  |  [A7]      |  |
|  |  (local)   |  (local)   |  (local)   |  (idle)    |  |
|  |            |            |  <- steal --------+     |  |
|  +------------+------------+------------+------------+  |
+---------------------------------------------------------+
```

**Locality-Aware Placement:**
1. Actors placed on the caller's core at spawn time
2. Main thread spawns default to core 0, keeping top-level actor groups co-located
3. Actors spawned from within actor handlers inherit the parent's core
4. Each core processes only its local actors in the fast path
5. Same-core messages delivered directly to mailbox (no queue overhead)
6. Cross-core messages enqueued to target core's lock-free incoming queue

**Message-Driven Migration:**
1. Cross-core sender sets `migrate_to` hint on target actor, requesting migration to the sender's core
2. Owning scheduler checks migration hints after coalesce-buffer processing (targeted, O(batch_size)) and when it takes the actor from its ready list (#3540): a move that fails is pushed again and asked on the next pass
3. Actor relocated using ascending core-id lock ordering with non-blocking try-lock
4. Migrated-actor messages forwarded with spin-retry to prevent drops

**Work Stealing (idle cores, #3967):**
1. A core whose ready list holds two or more actors publishes the count (`runnable`), and wakes one parked core when no other core is spinning, as Go's scheduler wakes an idle P for new work (the waking core is not counted as spinning, as Go's spinning M leaves the count before its `wakep`)
2. A spinning core, every 16 idle passes, asks the core with the largest count to share, by a word on that core (`steal_ask`); one ask stands at a time. A core about to park looks once more, after publishing `parked`, for a count nobody has asked for yet, and spins again to ask if it finds one; with the fence on the publishing side, a core whose spin ended as the work appeared does not sleep through it
3. The busy core reads the word between two entries of its ready pass and hands the asker up to half of the entries left (at most 128), from the end of the pass, each moved by `move_actor` as every move is made. Only actors with messages waiting move: an entry with nothing to step (a registration's) stays where the program placed it, and a tail with no work publishes no count until the next pass
4. An actor moves only when no message it sent is still on its way through a core's queues (#3240), which its own mark tells: a send stamps the sender with its core's generation, and the core's next look at its outbound queues that finds them empty settles every stamp before it
5. A send steps its target inline once per step of the sender, as Go's `runnext` holds one goroutine: the rest wait on the ready list, where an idle core can take them, so a parent's fan-out is not run child after child on its own core

**NUMA-Aware Allocation:**
1. Detects NUMA topology at scheduler initialization
2. Allocates actor structures on the NUMA node local to the assigned core
3. Falls back to standard malloc on single-node systems
4. Platform support: Linux (libnuma), Windows (VirtualAllocExNuma), macOS (fallback)

**Key Files:**
- `runtime/scheduler/multicore_scheduler.c` - Multi-core implementation
- `runtime/scheduler/aether_scheduler_coop.c` - Cooperative single-threaded backend
- `runtime/scheduler/multicore_scheduler.h` - API and data structures (shared by both)
- `runtime/scheduler/lockfree_queue.h` - Cross-core message queue
- `runtime/aether_numa.c` - NUMA detection and allocation

### Cooperative Scheduler (Threadless Platforms)

For platforms without pthreads (WebAssembly, embedded, bare-metal), the cooperative scheduler (`aether_scheduler_coop.c`) implements the same API as the multi-core scheduler but runs everything on a single thread.

**Architecture:**
```
+-----------------------------------+
|    Cooperative Scheduler          |
|  +---------+---------+---------+  |
|  | Actor 1 | Actor 2 | Actor 3 |  |
|  | (poll)  | (poll)  | (poll)  |  |
|  +---------+---------+---------+  |
|  All on core 0, round-robin poll  |
+-----------------------------------+
```

**Key Differences from Multi-Core:**
- `scheduler_init()` forces `num_cores = 1`
- `scheduler_start()` / `scheduler_stop()` are no-ops (no threads to manage)
- A send queues: into the actor's mailbox, and past its 32 messages into its inbox (an unbounded FIFO); it never runs a handler (#3112)
- `scheduler_wait()` drains via `aether_scheduler_poll()` loop
- All sends are local (no cross-core queues, no migration)
- Ask/reply polls until reply_ready

**Selection:** The Makefile selects the scheduler based on `PLATFORM` or auto-detects `AETHER_NO_THREADING` in `EXTRA_CFLAGS`. Only one scheduler .c file is compiled into the binary. Users can also use `ae build --target wasm` for Emscripten builds.

### Actor Timeouts

Actors with `receive { ... } after N -> { ... }` carry `timeout_ns` and `last_activity_ns` fields in `ActorBase`. The generated step function checks `_aether_clock_ns()` before `mailbox_receive()`. If the idle duration exceeds the threshold, the timeout handler fires (one-shot, cancelled when any message arrives). The cooperative scheduler polls timeout-active actors even when their mailbox is empty; the multicore one keeps each core's armed countdowns in a min-heap of deadlines (#3540), fires the due ones each pass, and parks no longer than until the earliest.

### Cooperative Preemption

1. **Scheduler-side**: after a delivery, a core steps one actor at most 64 messages in a row, and stops sooner when messages from other cores are waiting. While a core delivers a run of one actor's messages (up to 512 from one pass), it steps the actor each time its mailbox fills, under neither bound, so that run is handled in order before the core goes on. The bound counts messages, not time; `AETHER_PREEMPT` and `AETHER_PREEMPT_MS` are read into the configuration but have had no effect since #3090.
2. **Codegen-side** (`aetherc --preempt`): a yield to the operating system (`sched_yield()`, `SwitchToThread` on Windows) at loop back-edges, every 10,000 iterations. Other threads get the CPU during a long loop; the actors of the same core still wait for the handler to return. Without `--preempt` the code is not generated.

### Platform Detection (Tier 0)

`runtime/config/aether_optimization_config.h` defines compile-time `AETHER_HAS_*` flags that gate all platform-dependent code. These are resolved before any other header is included.

| Flag | Default 1 when | Default 0 when |
|------|----------------|----------------|
| `AETHER_HAS_THREADS` | Linux/macOS/Windows | `__EMSCRIPTEN__`, `-DAETHER_NO_THREADING` |
| `AETHER_HAS_ATOMICS` | C11 stdatomic available | `__STDC_NO_ATOMICS__`, `-DAETHER_NO_ATOMICS` |
| `AETHER_HAS_FILESYSTEM` | Hosted platforms | `-DAETHER_NO_FILESYSTEM` |
| `AETHER_HAS_NETWORKING` | Linux/macOS/Windows | `__EMSCRIPTEN__`, `-DAETHER_NO_NETWORKING` |
| `AETHER_HAS_NUMA` | Linux/Windows | macOS, `__EMSCRIPTEN__`, `-DAETHER_NO_NUMA` |
| `AETHER_HAS_SIMD` | x86_64/aarch64 | `-DAETHER_NO_SIMD`, `__EMSCRIPTEN__` |
| `AETHER_HAS_AFFINITY` | Linux/macOS/Windows | `-DAETHER_NO_AFFINITY`, `__EMSCRIPTEN__` |
| `AETHER_HAS_GETENV` | Hosted platforms | `-DAETHER_NO_GETENV`, freestanding |
| `AETHER_HAS_MALLOC` | Everywhere | `-DAETHER_NO_MALLOC` |

When `AETHER_HAS_ATOMICS == 0`, `<stdatomic.h>` is replaced with fallback typedefs (`atomic_int` → `volatile int`). When `AETHER_HAS_THREADS == 0`, `aether_thread.h` provides no-op pthread stubs via macro redirects.

On Windows `aether_thread.h` implements pthreads with Win32 primitives and includes `windows.h` for them, but a program's generated C defines `AETHER_THREAD_TYPES_ONLY` and gets the types alone: `pthread_t`, `pthread_mutex_t` and `pthread_cond_t` are declared with the layout of `HANDLE`, `CRITICAL_SECTION` and `CONDITION_VARIABLE` (checked with static asserts where `windows.h` is included), and the few Windows services a program needs (console setup, the monotonic clock, the preemption yield, an actor's own thread) are runtime functions. mingw-w64's `winnt.h` includes every x86 intrinsics header GCC ships, and keeping `windows.h` out of the program's C took about 80,000 lines off every build (#2673).

### Memory Management

**Message Payloads:**
- A typed message whose struct fits the bytes from `payload_int` up to `zerocopy.owned` (28 on 64-bit targets) travels in the message, marked `AETHER_MSG_INLINE`, with no heap copy (#3534)
- Any other typed message's payload is a heap copy made by the send
- `aether_free_message` frees it (`free()`) once the message is handled or dropped
- No payload pool: an actor can move to another core after a message is sent, so a pooled payload would be released by a thread that does not own the pool (#3374)

**Actor Allocation:**
- `scheduler_spawn_actor` allocates via `aether_numa_alloc_aligned` with the full derived-struct size, on a 64-byte boundary (generated actor structs are declared `aligned(64)`)
- NUMA-aware placement on the local node of the assigned core
- Falls back to standard allocation on non-NUMA systems

**Ownership of strings, closures and composites** (the rules are in
[memory-management.md](memory-management.md#values-the-program-owns), the
design and its record in [design/ownership-model.md](design/ownership-model.md)):
- Every string is an `AetherString` with a header (`std/string/aether_string_abi.h`): a magic, a `ref_count`, the length and the capacity. A literal is emitted as a static one whose count is `AETHER_STRING_PINNED_REFS`, so it is never counted or freed.
- Every place owns one reference. A take (a store, a return) moves a fresh value, retains a counted string and copies a plain C string (`aether_uniform_heap_str` in the generated C); a store releases the value it replaces, and a scope exit releases what its locals hold. Counting a string no other thread can reach is inline in the generated code; a string stored where other threads read it is published (`AETHER_STRING_SHARED_BIT`) and counted atomically from then on.
- Closure environments carry an atomic count. Structs, tuples, optionals, sums and fixed-size arrays that own strings or closures get one generated retain and one drop per type (`compiler/codegen/codegen_own.c`; a sum's apply its variant struct's to the variant its tag names), which every place uses.
- No analysis reads another function's body: what a call does with its arguments and what it hands back is decided by the callee's signature, and C boundaries by the extern's annotations (`@heap`, `@retain`, `@aether`).
- A caught panic releases what the scopes it leaves hold through the unwind journal (`runtime/actors/aether_unwind.h`), which records places, not values.

### Performance Optimizations

The runtime implements these optimization strategies in the active code paths:

1. **Batch Dequeue** - Reduce atomic operations from N to 1 per batch
2. **Adaptive Batching** - Scale batch size with load (64 to 512 messages a pass)
3. **Direct Mailbox Delivery** - Same-core messages bypass the queue
4. **Computed Goto Dispatch** - Direct label jumps for message handlers
5. **Inline Single-Int Messages** - No payload allocation for common messages
6. **Message-Driven Migration** - Co-locate communicating actors
7. **Optimized Spinlock** - PAUSE/YIELD hints during spin-wait
8. **Cache Line Alignment** - Prevent false sharing on shared structures
9. **Relaxed Atomic Ordering** - Avoid barriers on non-critical counters

See [runtime-optimizations.md](runtime-optimizations.md) for implementation details.

## Module System

**Design:** Static module resolution with circular import detection

**Resolution Process:**
1. Parse import statement, e.g. `import std.collections`.
2. Search paths: `std/collections/module.ae` first, then `./collections/module.ae` relative to the importer, then `contrib/<name>/module.ae` for contrib modules.
3. Load and parse the module if it isn't already loaded.
4. Build the dependency graph and detect circular imports via DFS with visited tracking.
5. Merge the module's exported functions and constants into the program AST with namespace-prefixed names (`module.func` → `module_func` internally).
6. Emit C declarations/definitions for the merged symbols at codegen.

**Key Files:**
- `compiler/aether_module.c` - Module resolution
- `compiler/aether_module.h` - Module API

## Design Decisions

### Why Compile to C?

**Advantages:**
- Leverage mature C compilers (GCC, Clang)
- Access to optimizations (inlining, loop unrolling, auto-vectorization)
- Portable across platforms
- Direct FFI with C libraries

**Disadvantages:**
- Two-stage compilation adds latency
- Debugging requires looking at generated C
- Some optimizations harder to implement at the source level

### Why Work Stealing?

**Advantages:**
- Automatic load balancing for uneven workloads
- Cache-friendly for local work
- Non-blocking: failed steals do not block progress

**How it is shaped, and what it cannot do (#3967):** spawns land on the
spawning core, which keeps a parent's messages to its children local, so a
fan-out starts on one core and spreads only by stealing. An idle core asks
and the busy core gives, between two steps, because only an actor's own core
moves it (#3090). What one step does cannot be split: a single long handler
keeps its core until it returns, and the actors it feeds spread once it has.
The skynet benchmark (a tree of 1,111 actors that sums a million leaves) runs
in about 57% of the time it took when an idle core looked only after 5,000
empty passes, at a core that had taken 100 queued messages, and took one actor
per look: 561 to 322 ns per message (Windows, 24 threads, medians of 21
runs), of which the per-thread actor chunks of the same change give 425 to
322. Ping-pong, which never has two actors ready and whose only new work is
the inline-step check, measures 1 to 2 ns slower of its 45 ns per message.

**Alternatives Considered:**
- Round-robin: poor load balancing
- Per-core task queue: no load balancing
- Global queue: high contention

### Why Lock-Free Queues?

**Advantages:**
- No mutex contention in the message-passing hot path
- Scales with core count
- Batch operations amortize atomic overhead

**Disadvantages:**
- Complexity (memory ordering, ABA considerations)
- Requires careful attention to cache line alignment

## Trade-Offs

### Compilation Speed vs Runtime Performance
- **Choice:** Favor runtime performance
- **Implication:** Two-stage compilation with aggressive optimization flags
- **Mitigation:** Incremental builds, parallel compilation

### Memory Safety vs Performance
- **Choice:** Compiler-managed reference counting for the values a program owns, explicit frees (with `defer`) for handles, arenas where many allocations share a lifetime; no tracing GC
- **Implication:** Deterministic cleanup, no GC pauses; a reference cycle is not reclaimed
- **Mitigation:** The ownership grid (`tests/ownership_grid/`) in CI on every pull request, and Valgrind and AddressSanitizer during development

### Portability vs Optimization
- **Choice:** Portable C11 code with platform-specific branches
- **Implication:** Platform-specific intrinsics guarded by `#if` directives
- **Mitigation:** Fallback paths for all platform-specific code

## References

- Type Inference: Pierce & Turner (2000)
- Michael-Scott Queue: Michael & Scott (1996)
- Work Stealing: Blumofe & Leiserson (1999)
- Actor Model: Hewitt, Bishop, Steiger (1973)
- Arena Allocation: Hanson (1990)
