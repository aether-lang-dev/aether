# Runtime Optimizations

## Overview

The Aether runtime implements several performance optimizations targeting message-passing overhead, synchronization primitives, and memory access patterns. Each optimization is integrated into the scheduler and message delivery paths.

The optimizations are tiered by how they activate:

- **Tier 0, platform capabilities (compile-time):** `AETHER_HAS_THREADS`, `AETHER_HAS_ATOMICS`, `AETHER_HAS_FILESYSTEM`, `AETHER_HAS_NETWORKING`, `AETHER_HAS_SIMD`, `AETHER_HAS_NUMA`, `AETHER_HAS_AFFINITY`. Auto-detected from the target; any flag can be forced off with `-DAETHER_NO_<FEATURE>` (e.g. `-DAETHER_NO_THREADING`). See [Platform Detection](architecture.md#platform-detection-tier-0).
- **Tier 1, always on:** the Active Optimizations below (direct send, adaptive batching, message coalescing).
- **Tier 2, at startup:** each core's thread is placed on a CPU: bound on Linux, given an affinity tag on macOS and an ideal CPU on Windows (both hints the OS may override, #3087). The runtime also detects AVX2 and MWAIT and records them in its configuration, but no runtime path uses either.
- **Outside the scheduler:** a lock-free mailbox, message deduplication and SIMD batch helpers, as headers C code can call; see [Helpers Outside the Scheduler](#helpers-outside-the-scheduler).

## Active Optimizations

### Every send goes through the scheduler

**Implementation:** `runtime/actors/aether_send_message.c`, `runtime/scheduler/multicore_scheduler.c`

A send (`!`) is asynchronous whatever the number of actors: the payload is
copied to the heap and handed to the scheduler, and the sender goes on while a
scheduler thread runs the handler. The runtime once ran the first actor's
handler inside the sender's `!` until a second actor was spawned ("main-thread
mode"), so a handler that blocked, waiting on something its sender was about
to do, deadlocked a one-actor program, and the order of a program's output
depended on how many actors it had (#3112). The cooperative (no-threads)
runtime queues a send the same way and runs it at the next `wait_for_idle`,
`aether_scheduler_poll` or shutdown.

### Message Payloads

**Implementation:** `runtime/actors/aether_send_message.c`

A typed message whose struct fits the bytes `Message` has from `payload_int` up to `zerocopy.owned` (28 on 64-bit targets, 16 on 32-bit) travels in the message itself, with `zerocopy.owned` set to `AETHER_MSG_INLINE` (#3534): two ints, an int and a string, a reference and a string. The generated step copies it to the actor's `_aether_step_inline` and runs the handler there, so such a send makes no allocation and its handling frees none. Any other typed message's payload is a heap copy, made by the send and freed with `free()` by whoever handles or drops the message (`aether_free_message`). There is no payload pool (#3374): a per-thread pool was tried, but an actor can move to another core after a message is sent, so a pooled payload would be released by a thread that does not own the pool. `AETHER_FLAG_LOCKFREE_POOLS` is accepted and ignored, and `aether_message_pool_stats` reports zeros; both are deprecated.

### Message Coalescing with Batch Dequeue

**Implementation:** `runtime/scheduler/multicore_scheduler.c`, `runtime/scheduler/lockfree_queue.h`

The scheduler drains multiple messages from the lock-free incoming queue in a single batch dequeue operation. This reduces atomic operations from one-per-message to one-per-batch.

```c
#define SCHEDULER_DRAIN_BATCH 512

// Single batch dequeue: 1 atomic store for entire batch
count = queue_dequeue_batch(&incoming_queue, buffer.actors, buffer.messages, batch_size);

for (int i = 0; i < count; i++) {
    // Redirect migrated actors, deliver to the mailbox, or to the inbox of an actor with its own thread
}
```

The batch dequeue reads `head` and `tail` once, copies all available messages, then advances `head` with a single `atomic_store`. This matches the existing batch enqueue pattern used by `queue_enqueue_batch`.

### Batch Send for Fan-Out Patterns

**Implementation:** `runtime/scheduler/multicore_scheduler.c`, `compiler/codegen/codegen.c`

For main thread fan-out patterns (fork-join), batch send reduces atomic operations from N to num_cores. The compiler wraps a `while` or `for` loop (#3826) of a non-actor function in batch start/flush calls when the loop sends and cannot wait between its sends (#3117): it calls nothing, prints nothing, asks nothing and reads no actor's state, and has no `return`, labeled `break` or `continue` (which can leave for an enclosing loop) or closure in it. Sends, arithmetic, assignments, branches and inner loops are fine, the counting and fork-join shape. A loop that sleeps, reads a line or waits between sends is not batched, since its messages would wait for the loop's end.

```c
// Generated code for fork-join pattern:
scheduler_send_batch_start();
while (i < total) {
    worker ! Work { value: i };  // Buffered, not sent immediately
    i = i + 1;
}
scheduler_send_batch_flush();  // Bulk send with one atomic per core
```

The flush snapshots each message's target core, sorts by core using radix sort, then calls `queue_enqueue_batch` for each core. This reduces atomics from N (one per message) to num_cores (one per core). Target cores are read once per message at flush time to produce a consistent snapshot, this prevents buffer overflows that could occur if an actor migrates between the time a message is buffered and the time the batch is flushed.

**Partial batch enqueue:** `queue_enqueue_batch` enqueues as many messages as fit in the queue and returns the count, rather than failing the entire batch when the queue is near full. This lets the common case (queue has room) complete with a single atomic store per core. When the queue can't absorb the full batch, the flush falls back to `scheduler_send_remote` for each remaining message, which handles its own routing and counting. The fallback path is rare in practice because the cross-core queue holds 1024 items.

**Pattern detection:** Only applied outside actor receive handlers, which preserves low-latency actor-to-actor messaging while optimizing main-to-actors fan-out. Inside a batch every send joins it, a message with a payload included (`aether_send_message_batch`), so the loop's sends to one actor arrive in the order they were made; an inner loop joins the outer loop's batch. A send that goes around a pending batch flushes it first, and so does `wait_for_idle()`; opening a batch never drops what one holds. A panic that leaves the loop for a `try` sends the batch from the unwind, in order, and closes it (#3826): the open batch is an entry of the unwind journal, which the loop's end forgets. On a scheduler thread nothing is batched: its sends keep their core's own channel and overflow order.

### Adaptive Batch Size

**Implementation:** `runtime/actors/aether_adaptive_batch.h`

The batch size adjusts dynamically based on queue utilization. Under sustained load it doubles, up to `MAX_BATCH_SIZE` (1024), to amortize overhead; during idle periods it halves, down to 64, to maintain responsiveness. A pass takes at most `SCHEDULER_DRAIN_BATCH` (512, `runtime/scheduler/multicore_scheduler.h`) of them, so a pass delivers 64 to 512 messages.

```c
#define MIN_BATCH_SIZE 64
#define MAX_BATCH_SIZE 1024
```

### Optimized Spinlock with Platform-Specific Yield

**Implementation:** `runtime/scheduler/multicore_scheduler.h`

Custom spinlock using `atomic_flag` with platform-specific CPU yield hints during spin-wait.

```c
static inline void spinlock_lock(OptimizedSpinlock* lock) {
    while (atomic_flag_test_and_set_explicit(&lock->lock, memory_order_acquire)) {
        #if defined(__x86_64__) || defined(_M_X64)
        __asm__ __volatile__("pause" ::: "memory");
        #elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
        #endif
    }
}
```

The `PAUSE` instruction (x86) and `YIELD` instruction (ARM) reduce power consumption during spin-wait and signal the CPU that the thread is in a spin-loop, improving SMT scheduling.

### Lock-Free Cross-Core Queue

**Implementation:** `runtime/scheduler/lockfree_queue.h`

Single-producer, single-consumer ring buffer using atomic head/tail pointers with explicit memory ordering.

```c
typedef struct __attribute__((aligned(64))) {
    atomic_int head;
    char padding1[60];  // Cache line alignment
    atomic_int tail;
    char padding2[60];
    QueueItem items[QUEUE_SIZE];  // QUEUE_SIZE = 1024
} LockFreeQueue;
```

Cache line padding on `head` and `tail` prevents false sharing between producer and consumer cores. Power-of-2 sizing enables bitwise AND masking instead of modulo division.

### Sender-Side Batching (the send buffer)

**Implementation:** `runtime/actors/aether_send_buffer.c`, `scheduler_send_many` in `runtime/scheduler/multicore_scheduler.c`

`send_buffered(actor, msg)` gathers a thread's messages to one actor in a thread-local buffer of `SEND_BUFFER_SIZE` (256), and a flush hands them to `scheduler_send_many`, which sends them as that many single sends would go: counted as sent, behind whatever is queued for the actor, and kept when a queue is full. To an actor of another core, from a core's thread, they are enqueued in one batch (one atomic update), what the queue has no room for waiting in the sender's deferred buffer in order. A flush always empties the buffer (#3292). Same-core messages used to go to a per-actor SPSC queue (`runtime/actors/aether_spsc_queue.h`, `ActorBase.spsc_queue`), outside every ordering rule; nothing fills it now. The buffer is a `static` thread-local of `aether_send_buffer.c`; the inline functions of `aether_send_buffer.h` reach it through `send_buffer_here()`, as every runtime thread-local of more than one field is reached from outside its file (`runtime/actors/aether_frames.h` says why).

### Direct Mailbox Delivery

**Implementation:** `runtime/scheduler/multicore_scheduler.c` (`scheduler_send_local`, `send_through_core`)

When the sender is on the same core as the target actor and is actually running on that core's scheduler thread (verified via `current_core_id`), the message bypasses the incoming queue and goes straight into the actor's mailbox, unless a message of the actor is still in the queues (#3093) or in its overflow (#3241), which it then goes behind. An actor with a thread of its own takes every message in its inbox instead (#2598).

The `current_core_id` guard prevents non-scheduler threads (such as the main thread) from writing to the mailbox concurrently with the scheduler thread, which would be a data race on the non-thread-safe ring buffer.

### Message-Driven Actor Migration

**Implementation:** `runtime/scheduler/multicore_scheduler.c` (`scheduler_send_remote`, scheduler actor loop)

When a cross-core send occurs, the sender sets a `migrate_to` hint on the target actor, requesting migration to the sender's core. The scheduler thread that owns the actor checks migration hints in two places:

1. **After coalesce-buffer processing** (targeted, O(batch_size)): Immediately after delivering and processing messages from the coalesce buffer, the scheduler checks `migrate_to` on each actor it just processed. This provides fast migration response without scanning the full actor list.

2. **From the ready list** (O(actors with work), #3540): a hint the targeted path could not act on (the move failed: a lock was taken, a message of the actor was in flight) pushes the actor on its core's ready list, so the core asks the move again on its next pass. A work steal is served from the same list: the busy core hands an asking idle core actors from the end of its ready pass (#3967). The scheduler used to scan all local actors for pending hints whenever no message arrived through its queues, which loaded every actor of the core, idle ones included, on every idle pass.

Migration uses ascending core-id lock ordering to prevent deadlock between concurrent migration and work-stealing operations. Both locks are acquired via non-blocking try-lock, if either lock is contended, migration is deferred to the next iteration. The actor is always processed before migration is attempted, ensuring progress even under constant migration pressure.

### Inline Single-Field Messages

**Implementation:** `compiler/codegen/codegen.c`

The code generator detects messages with exactly one scalar field that fits in `intptr_t` and emits an inline fast path. Instead of heap-allocating the message payload (malloc + memcpy + free), the field value is stored directly in `Message.payload_int`. The receiver reconstructs the struct on the stack. This eliminates all heap allocation for single-field messages.

**Supported field types** (from `is_inlineable_scalar`): `int`, `int64`, `uint64`, `duration`, and `ptr`. Other types, including `bool` and `actor_ref`, are not inlined and take the heap-allocated payload path.

**Impact:** Eliminates malloc/free for single-field messages, which are the most common pattern in tree-spawn and request-response workloads. Run `make benchmark` to measure the effect on your hardware.

### Computed Goto Dispatch

**Implementation:** `compiler/codegen/codegen_actor.c` (generated code)

The code generator emits a `dispatch_table[256]` with GCC computed goto (`goto *dispatch_table[_msg_id]`) for message handler selection. This replaces indirect function calls or switch statements with direct label jumps. The message ID is read from `msg.type` (`int _msg_id = msg.type;`) rather than dereferencing the payload pointer.

The same lowering applies to interpreter loops written in Aether (#2378;
`compiler/codegen/codegen_stmt.c`, `td_loop_switch`): a `while true { head;
switch sel { ... continue ... } }` loop gets a static label table per loop, and
each `continue` that targets it repeats the head and jumps with `goto
*_ae_td_tbl_N[sel]`. A value with no entry jumps back to the plain `switch`, so
the table is never needed for correctness; under MSVC or
`-DAETHER_NO_THREADED_DISPATCH` the loop compiles as it did before. In an
`--emit=lib` build the call-deadline check that sits at the loop head is
repeated at every threaded dispatch. See the language reference, *Interpreter
dispatch loops*, for the recognised shape.

### Progressive Backoff Strategy

**Implementation:** `runtime/scheduler/multicore_scheduler.c` (`scheduler_thread`)

A core with nothing to do:

1. **Spins with PAUSE/YIELD** for `AETHER_IDLE_SPIN_PASSES` (1024) passes,
   reading no clock: the next message of a round trip or a stream usually
   arrives inside them.
2. **Keeps spinning until `AETHER_IDLE_SPIN_NS` (2 ms)** of idle time.
3. **Parks**, from 1 ms doubling to 32 ms, until a sender wakes it. It
   sleeps on a word of its own (`parked`) with the platform's call for that
   (#3968): `futex` on Linux, `WaitOnAddress` on Windows, `__ulock_wait` on
   macOS, a condition variable elsewhere. The first sender that finds it
   parked takes the word back to 0 and wakes it; the rest of a burst read 0
   and wake no one. The condition variable it slept on cost a waking sender
   a lock, the signal and an unlock, while the woken core went back to sleep
   on the lock the sender still held.

Through the whole spin it yields the processor (`sched_yield`,
`SwitchToThread`) every `AETHER_IDLE_YIELD_PASSES` (16) passes, from the
first (#3931). A program has a core per CPU and its main thread besides, so
another thread with work (the main thread sending a fan-out, or a core whose
queue it waits to fill) is often waiting for this very CPU. Without a yield
it waited out the whole spin, and a fork-join on 4 CPUs ran about 20 times
slower; with a yield only after the first 1024 passes (about 60 us) it still
waited through every gap shorter than those, and a fan-out's gaps are: a
fork-join's cores are given a batch about every 20 us by the main thread. With
nothing else to run, the yield returns at once.

A thread no core owns (the main thread, a foreign C thread) that finds a
core's channel full yields every `AETHER_FULL_YIELD_LOOKS` (16) looks at it
(#3931): a channel fills when its core is not running, and where threads
outnumber CPUs that core may be waiting for this thread's CPU.

A core that has had no work since it started, or since its last park, does
not spin: it parks until a sender wakes it (#3931). The spin is for the
message that comes a moment after the last one, and a core that has had none
has no last. Every core used to spin its 2 ms at the start of a program,
whether or not an actor ever ran on it.

Work stealing is tried while idle, between those steps.

### Cache Line Alignment

**Implementation:** Multiple components

Frequently-accessed shared data structures are aligned to 64-byte cache line boundaries to prevent false sharing.

```c
typedef struct __attribute__((aligned(64))) {
    atomic_flag lock;
    char padding[63];
} OptimizedSpinlock;

#define MAILBOX_SIZE 16   // 16 slots (#3776), small per-actor footprint for scaling to millions
```

### Power-of-2 Buffer Sizing

**Implementation:** All ring buffers

All ring buffers use power-of-2 sizes with bitwise AND masking instead of modulo division.

```c
#define QUEUE_SIZE 1024
#define QUEUE_MASK (QUEUE_SIZE - 1)
int index = (head + 1) & QUEUE_MASK;
```

### Relaxed Atomic Memory Ordering

**Implementation:** `runtime/scheduler/multicore_scheduler.c`

Non-critical atomic operations use `memory_order_relaxed` to avoid unnecessary memory barriers:

```c
// Scheduler idle tracking
atomic_fetch_add_explicit(&sched->idle_cycles, 1, memory_order_relaxed);
atomic_store_explicit(&sched->idle_cycles, 0, memory_order_relaxed);
```

Approximate work counts do not require sequential consistency. Relaxed ordering provides atomicity without the overhead of full memory barriers.

### NUMA-Aware Allocation

**Implementation:** `runtime/aether_numa.c`, `runtime/aether_numa.h`

Actor structures are allocated on the NUMA node local to the assigned core. The topology is detected at scheduler initialization. On systems without NUMA support, allocation falls back to standard `malloc`.

- **Linux:** `numa_alloc_onnode` (requires libnuma)
- **Windows:** `VirtualAllocExNuma`
- **Single-node systems:** Graceful degradation to `malloc`

### Link-Time Optimization

**Implementation:** `benchmarks/cross-language/aether/Makefile`

The benchmark build uses `-flto` for both compilation and linking, enabling cross-translation-unit inlining and dead code elimination.

### CPU Detection Fallback

**Implementation:** `runtime/utils/aether_cpu_detect.c`

The `cpu_recommend_cores` function uses CPUID on x86 and falls back to OS-level APIs (`sysctl` on macOS, `sysconf` on Linux, `GetNativeSystemInfo` on Windows) when CPUID returns zero (ARM, virtualized environments). It then takes no more threads than the CPUs the process may use, `aether_cpu_available()`: the affinity mask (`taskset`, a cpuset cgroup, a Windows job or `start /affinity`) and, on Linux, a cgroup CPU quota (`docker --cpus`, a Kubernetes limit). The cap of 16 still applies. The machine's count started 16 scheduler threads for a 2-CPU container, which then preempted each other (#3106). `std.worker` and the HTTP server size their pools the same way.

### Apple Silicon Core Count and Placement

**Implementation:** `runtime/utils/aether_cpu_detect.c`, `runtime/scheduler/multicore_scheduler.c`

On Apple Silicon the scheduler starts one core thread per CPU, performance and efficiency cores both, up to 16: `cpu_get_info()` counts every CPU (`HW_NCPU`). `cpu_recommend_cores()` has a branch that counts performance cores only (`hw.perflevel0.physicalcpu`), but it runs only when `cpu_get_info()` found no count, which does not happen on macOS. Each core thread runs at `QOS_CLASS_USER_INTERACTIVE`, the highest quality-of-service class, with an affinity tag; both are hints macOS may override.

Whether performance cores alone would serve better has not been measured: GitHub's macOS runners are virtual machines with one performance level (3 CPUs, `hw.nperflevels` 1), so the comparison needs a physical Apple Silicon machine.

**Platform-specific thread affinity:**

| Platform | Mechanism | Binding |
|----------|-----------|---------|
| Linux | `pthread_setaffinity_np` | Hard binding |
| macOS | `thread_policy_set` + QoS | Hint only |
| Windows | `SetThreadIdealProcessor` | Hint only |

Note: macOS does not support hard core pinning by design, and Windows uses a hint by choice: bound to one logical CPU, a scheduler thread could not leave it when another program ran there, and shared it a time slice at a time (#3087). The OS keeps a thread on its CPU and moves it when that CPU is busy.

Linux keeps the hard binding, measured (#3089). On a 4-CPU CI runner, bound and unbound threads were compared under busy loops:
- bound won 7 of the 12 loaded cases (thread ring 10.8 against 7.4 M msg/s beside two loops the kernel placed, skynet up to 2.4x);
- bound lost only where another program's thread was pinned to a scheduler thread's own CPU, by 1.1x to 1.5x;
- on a quiet machine they tied.

Linux moves movable load off a bound thread's CPU, which Windows did not.

On Linux and Windows, scheduler thread i is placed on the i-th CPU the process may run on, counted from its affinity mask when the threads start, not on CPU i (#3106). Under `taskset -c 4-7` the threads stay on CPUs 4 to 7, where binding to CPU 0 escaped the mask. In a cpuset cgroup no binding is refused for a CPU outside the set.

### Per-Core Message Counters

**Implementation:** `runtime/scheduler/multicore_scheduler.c`, `runtime/scheduler/multicore_scheduler.h`

Idle detection uses per-core counters instead of a global atomic counter. This eliminates cache line contention on the message-passing hot path.

```c
typedef struct {
    // ...
    _Atomic uint64_t messages_sent;      // Messages sent FROM this core
    _Atomic uint64_t messages_processed; // Messages processed ON this core
    char counter_padding[48];    // Cache line padding
    // ...
} Scheduler;
```

Each scheduler core adds only to its own counters, so there is no cross-core write contention on the hot path. The counters are declared `_Atomic uint64_t` because they are read cross-thread by the idle check, which keeps torn reads off weakly-ordered architectures (e.g. ARM64). A core's thread is the only writer of its pair, so it adds with a load and a release store, not with an atomic read-modify-write (#3541): `++` on an `_Atomic` is a sequentially consistent one, a lock-prefixed instruction on x86 at every send and every inline step. Threads that are no core's (the main thread, a host's, an actor's own thread) count on shared counters with atomic adds. The `wait_for_idle()` Aether builtin lowers to the C function `scheduler_wait()`, which sums across all cores to determine when all in-flight messages have been processed. `scheduler_wait()` is non-destructive -- it only waits for quiescence and does not stop scheduler threads, so it can be called multiple times between phases of message sending. While messages are pending it sleeps, on a word as a parked core does (#3966), and a thread that handled messages wakes it once it runs out of work: a core after a few passes of its loop with nothing to do, an actor's own thread as it goes idle. Woken, it counts again, and five quiet counts in a row end the wait, as before. It used to poll, a yield between counts, and held a CPU for as long as the actors worked.

```c
// Hot path: no atomic read-modify-write (count_sent, #3541)
if (t_core >= 0) {   // a core's own scheduler thread
    _Atomic uint64_t* c = &schedulers[t_core].messages_sent;
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + 1,
                          memory_order_release);
}

// scheduler_wait(): sum across cores (rare operation)
uint64_t total_sent = 0, total_processed = 0;
for (int i = 0; i < num_cores; i++) {
    total_sent += schedulers[i].messages_sent;
    total_processed += schedulers[i].messages_processed;
}
```

Messages sent from the main thread or any other thread that is no core'"'"'s use a separate atomic counter, and so do the messages such threads handle (an actor'"'"'s own thread), but these paths are infrequent. The pattern follows the Linux kernel's per-CPU counter design for scalable counting.

## Rejected Optimizations

### Manual Prefetching

Benchmarks showed hardware prefetchers handle sequential ring buffer access more effectively than manual `__builtin_prefetch` hints. Manual prefetch introduced pipeline stalls.

### SIMD Message Processing

Message processing is memory-bound. Vectorization overhead exceeded benefits for typical message sizes.

### Actor Pooling (#1332)

Reusing actor allocations across spawn/destroy churn, so a high-churn workload
stops paying malloc/free per actor. Measured before implementing, per the rule
that perf work needs profiling evidence first, and the measurement did not
support it.

Workload: the skynet benchmark at `SKYNET_LEAVES=1000000000`, which constructs
**11.1M actors**, the most spawn-heavy workload in the tree. Sampled with
`sample(1)` on macOS/arm64. Idle frames (`swtch_pri`, `__semwait_signal`,
`scheduler_wait`) are excluded from the denominator, since a pool cannot recover
time nobody is using.

Sampling the **tree-construction phase specifically**, which is where every
spawn happens:

| Frame | Share of non-idle |
|---|---|
| `scheduler_thread` (the scheduler loop) | 70.0% |
| `scheduler_spawn_actor` (self) | 10.1% |
| `tlv_get_addr` (thread-local access) | 6.7% |
| `scheduler_io_poll` | 4.8% |
| **malloc / free, all frames** | **2.9%** |
| `scheduler_register_actor` | 0.2% |

Sampling a whole run mid-flight instead, so steady-state messaging dominates,
puts the allocator at **0.3-0.5%** of non-idle time across two runs.

So the ceiling for actor pooling is roughly 3% of non-idle CPU in the
construction phase of a benchmark built to do nothing but construct actors, and
well under 1% of a realistic run. A pool cannot capture even that much: it still
has to re-initialize the mailbox, atomics, `alloc_size` and the panic/dead flags,
which is most of what `scheduler_spawn_actor`'s own 10% is doing. The allocation
call is the small half of the small number.

Against that, a correct pool has to be size-class bucketed (actors are
variable-size derived structs), preserve NUMA affinity, and handle release
happening on a different core than spawn because work stealing migrates actors
mid-life. The previous attempt (removed in PR #1330) got the layout wrong and
routed NUMA-allocated memory to plain `free()`.

Not worth it at this ratio. Revisit if a profile ever shows allocation as a
double-digit share.

**Where allocation did pay (#3967):** not reuse but the allocation itself, on
Windows. A machine with one NUMA node takes each actor from `_aligned_malloc`,
one call per spawn into the process heap from every core's thread. Actors
spawned for the spawning thread's own core, and the main thread's spawns, now
come from that thread's 256 KB chunks, bump-allocated in order and freed with the scheduler's tables (off
under ASan, which then sees each block). Skynet on Windows went from 425 to
322 ns per message with the chunks, the rest of the change equal (24 threads,
medians of 21 runs). An actor released early leaves its block in the chunk,
kept for the next spawn of its size (#2517) as before. Not measured on macOS
or Linux, where the profile above put the allocator at 3%.

**Side finding worth its own look:** `tlv_get_addr` is 6.7% of non-idle time,
stable across all three samples, and about twice the allocator. Thread-local
variable access is a larger cost in the actor hot path than actor allocation
ever was.

## Helpers Outside the Scheduler

These headers hold working code with tests of their own, but no scheduler or
compiler path calls them: a program gets none of them by setting a flag. The
flags that name them (`AETHER_OPT_LOCKFREE_MAILBOX`, `AETHER_OPT_MESSAGE_DEDUP`,
`AETHER_FLAG_LOCKFREE_MAILBOX`, `AETHER_FLAG_ENABLE_SIMD`) are recorded and
printed by the runtime's configuration and change nothing else. C code that
wants one includes the header and calls it.

**Message Deduplication** (`runtime/actors/aether_message_dedup.h`)
- A sliding window of message fingerprints that tells whether a message was seen
- Tested in `tests/runtime/test_scheduler_optimizations.c`

**Lock-Free Mailbox** (`runtime/actors/lockfree_mailbox.h`)
- A single-producer single-consumer ring of 64 messages, as an alternative to the
  mailbox in `actor_state_machine.h`
- Tested in `tests/runtime/test_lockfree_mailbox.c`

**SIMD Batch Processing** (`runtime/actors/aether_simd_batch.h`)
- Integer operations over a batch of messages with AVX2 (x86) or NEON (ARM)
- Used by `runtime/examples/high_throughput_actor.c`

## Compiler Optimizations

The Aether compiler (`aetherc`) runs its own optimization passes on the AST before emitting C, separate from whatever the downstream C compiler does. All passes are safe-by-default: if a pattern is not recognized, the compiler falls through to normal code generation.

### Hot/Cold Path Fixes (scheduler-level)

**Dead branch in generated send code** (`compiler/codegen/codegen_expr.c`)

Generated code for `actor ! Msg` from the main thread previously emitted:
```c
if (current_core_id >= 0 && current_core_id == atomic_load_explicit(&actor->assigned_core, memory_order_relaxed)) {
    scheduler_send_local(...);   // never taken: main thread has core_id = -1
} else {
    scheduler_send_remote(...);  // always taken
}
```
When the codegen is in a main-function context (`gen->current_actor == NULL`), it now emits the always-taken branch directly, eliminating the dead conditional.

### Arithmetic Series Loop Collapse (`compiler/codegen/codegen_stmt.c`)

Detects `while` loops of the form:

```aether,fragment
while counter < N {          // or <=
    acc1 = acc1 + C1         // loop-invariant addend
    acc2 = acc2 + counter    // or counter * K: a linear sum
    counter = counter + step // a positive integer literal
}
```

and replaces them with the closed form. With `c0` the counter on entry and `T` the trip count, `ceil((N - c0) / step)` for `<` and `floor((N - c0) / step) + 1` for `<=`:

```c
if ((counter) < (N)) {
    /* T computed from the distance N - c0 and the step */
    acc1 = acc1 + C1 * T;
    acc2 = acc2 + (T*c0 + step * T*(T-1)/2);   /* T*(T+1)/2 if acc2's statement follows the increment */
    counter = c0 + step * T;
}
```

The guard keeps everything unchanged when the loop would not run at all. `N` can be any side-effect-free expression, runtime values included, and the counter can start anywhere.

**Only integer loops are collapsed.** The counter, the bound, every accumulator and every addend must be `int` or `long`. Those wrap (`-fwrapv`), and the closed form is computed in `uint64_t`, where each step is exact modulo 2^64, then narrowed to each variable's type, so the result is the loop's to the bit, wrapped accumulators included. A float series is left as a loop: repeated addition rounds at every step and a product does not, so no closed form gives the same answer. Before #2271 a float loop went through `(int64_t)` and ended at its bound (`while a < 0.0 { a = a + 6.28 }` from -0.51 left `0.0`), and an integer step that did not divide the distance stopped at the bound as well.

**The one wrap the closed form cannot follow** is the counter's own last step: when `c0 + step*T` passes the counter type's maximum, the loop wraps round and carries on. That is checked at run time, and the loop then runs as written.

**What the C compiler does with the same loops.** The C equivalent of each shape, 64-bit counters and accumulators, a parameter `n` as the bound, compiled with `-O2 -fwrapv` (#3964):

| Loop | clang 21.1.0 | gcc 16.2.0 | Aether |
|---|---|---|---|
| `while i < 10 { total += 5; i++ }` | closed form | closed form | collapses |
| `while i < n { total += 5; i++ }` | closed form | closed form | collapses |
| `while i < n { a += 3; b += 7; i++ }` | closed form | closed form | collapses |

Both C compilers' scalar evolution turns a sum of loop-invariant addends into its closed form whatever the bound, so for these shapes the Aether collapse gives the same code the C compiler would. It is done before C so that it does not depend on the C compiler's version and level, and the counter sums below are where it adds something under gcc.

**Detection requirements (all must hold):**
1. Condition is `var < bound` or `var <= bound`, both `int` or `long`
2. Every body statement is `target = target + expr` (no other forms)
3. Exactly one statement increments the counter, by a positive integer literal
4. Every accumulator and addend is `int` or `long`
5. Invariant addends do not reference the counter or any other modified variable
6. Bound expression is not modified by any loop body statement
7. No function calls or actor sends in the loop body (sends get batch-send treatment instead)

**Pure counter elimination** is a subcase handled automatically (zero accumulators):

```aether,fragment
i = 0
while i < n { i = i + 1 }   // n can be a runtime variable
```
→ `i` becomes `i + T` without a loop; clang can collapse this only when `n` is a compile-time constant.

**Reported in optimization stats:**
```
Optimization Statistics:
  Series loops collapsed: 3
```

---

### Linear Counter Sum (`compiler/codegen/codegen_stmt.c`)

Detects loops where an accumulator adds the **counter variable itself** (or a scaled version of it):

```aether,fragment
j = 0
total = 0
while j < N {
    total = total + j     // addend IS the induction variable
    j = j + 1
}
```

Replaced with the closed form of the sum of the values the statement sees:

```c
if ((j) < (N)) {
    total = total + (T*j0 + step * T*(T-1)/2);
    j = j0 + step * T;
}
```

That is Σ(k = 0 … T−1) (j₀ + k·step). When the accumulator's statement comes after the increment it sees the stepped value, and the sum runs k = 1 … T, so `T*(T+1)/2`. Any positive integer step works. `T*(T±1)/2` halves whichever factor is even, so it stays exact modulo 2^64 without a 128-bit product.

Also handles a scaled counter: `total = total + j * 3` multiplies the sum by 3. The loop computes `j * 3` in the product's own type, so a scaled sum is collapsed only when that product is at least as wide as the accumulator (an `int` product feeding a `long` accumulator could wrap where the sum does not).

**What the C compiler does with the same loops**, measured as above (#3964):

| Loop | clang 21.1.0 | gcc 16.2.0 | Aether |
|---|---|---|---|
| `while j < n { total += 5; j++ }` | closed form | closed form | series collapse |
| `while j < n { total += j; j++ }` | closed form | loop | linear collapse |
| `while j < n { total += j * 3; j++ }` | closed form | loop | linear collapse (scaled) |
| `while j < n { a += 5; b += j; j++ }` | closed form | loop | both, in one pass |

clang's scalar evolution computes the triangular sum's closed form too (a multiply and a shift, no loop). gcc keeps the loop for every shape that adds the counter, so on Linux and Windows, where gcc builds Aether's C by default, these are the shapes the collapse makes O(1).

**Reported in optimization stats:**
```
Optimization Statistics:
  Linear loops collapsed: 3
```

### Cooperative Preemption

**Implementation:** `runtime/scheduler/multicore_scheduler.c`, `compiler/codegen/codegen_stmt.c`

**Scheduler-side** (always on): after a delivery, a core steps one actor at most 64 messages in a row, and stops sooner when messages from other cores are waiting to be delivered. While a core delivers a run of one actor's messages (up to 512 from one pass), it steps the actor each time its mailbox fills, under neither bound, so that run is handled in order before the core goes on. The bounds count messages, not time.

```c
// both drain loops, abridged
while (actor->mailbox.count > 0 && steps < 64 && actor is still this core's) {
    step the actor;
    if (inbound_pending(sched)) break;   // messages from other cores wait
}
```

`AETHER_PREEMPT` and `AETHER_PREEMPT_MS` are still read into the runtime's configuration, but nothing has acted on them since the drain loop was rewritten for #3090, which removed the time check they enabled.

**Codegen-side** (`aetherc --preempt`): a yield to the operating system (`sched_yield()`, `SwitchToThread` on Windows) at loop back-edges, every 10,000 iterations. Other threads get the CPU during a long loop; the actors of the same core still wait for the handler to return.

```c
// Generated at top of every while/for body when --preempt is active
if (--_aether_reductions <= 0) { _aether_reductions = 10000; sched_yield(); }
```

### Actor Timeouts

**Implementation:** `compiler/codegen/codegen_actor.c`, `runtime/scheduler/multicore_scheduler.h`

`ActorBase` carries `timeout_ns` and `last_activity_ns`. The generated step function checks the nanosecond clock before `mailbox_receive()`. Each core keeps its actors' armed countdowns in a min-heap of deadlines (#3540) and steps an actor whose deadline has passed, with no message to step it for; it parks no longer than until the earliest deadline.

## References

- Lock-Free Programming: Harris, "A Pragmatic Implementation of Non-Blocking Linked-Lists"
- Cache Coherency: Intel 64 and IA-32 Architectures Optimization Reference Manual
- Memory Ordering: C11 Atomic Operations and Memory Model
- Actor Model: Hewitt, Bishop, Steiger (1973)
