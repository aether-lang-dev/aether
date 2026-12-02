# Runtime Configuration - Quick Reference

This page covers the C API in `runtime/aether_runtime.h` that records a
runtime configuration, the environment variables the runtime reads, and what
each platform gets. An Aether program needs none of it: the scheduler starts
on its first spawn and sizes itself from the machine.

## The configuration API

```c
#include "runtime/aether_runtime.h"

aether_runtime_init(0, AETHER_FLAG_AUTO_DETECT | AETHER_FLAG_VERBOSE);
const AetherRuntimeInitConfig* config = aether_runtime_get_config();
if (aether_runtime_has_feature(AETHER_FLAG_ENABLE_MWAIT)) { /* ... */ }
aether_runtime_print_config();
aether_runtime_shutdown();
```

`aether_runtime_init(num_cores, flags)` detects the CPU (`cpu_get_info()`),
records a core count (`num_cores`, or the recommended count when it is 0) and
the flags, and with `AETHER_FLAG_VERBOSE` prints them.
`aether_runtime_get_config()` and `aether_runtime_has_feature()` read the
record back. That is all the API does: no scheduler, compiler or standard
library path reads the record, so neither the core count nor any flag below
changes how actors run. The scheduler takes its core count from
`cpu_recommend_cores()` itself, and its mailbox, queues and idle strategy are
the ones [Runtime Optimizations](runtime-optimizations.md) describes, whatever
the flags say. The verbose print lists them as "Recorded flags" and says so.

## Flags

| Flag | Hex | What it does |
|------|-----|--------------|
| `AETHER_FLAG_AUTO_DETECT` | 0x01 | Also records `ENABLE_SIMD` when the CPU has AVX2, `ENABLE_MWAIT` when it has MONITOR/MWAIT, and always `LOCKFREE_MAILBOX` |
| `AETHER_FLAG_LOCKFREE_MAILBOX` | 0x02 | Recorded only. The SPSC mailbox it names is `runtime/actors/lockfree_mailbox.h`, which no scheduler path uses |
| `AETHER_FLAG_LOCKFREE_POOLS` | 0x04 | Deprecated: accepted and ignored. There is no message pool (#3374); a typed message's payload is a heap copy |
| `AETHER_FLAG_ENABLE_SIMD` | 0x08 | Recorded only. No runtime path uses AVX2 |
| `AETHER_FLAG_ENABLE_MWAIT` | 0x10 | Recorded only. No runtime path executes MWAIT; an idle core parks as [Runtime Optimizations](runtime-optimizations.md#progressive-backoff-strategy) describes |
| `AETHER_FLAG_VERBOSE` | 0x20 | Prints the record when `aether_runtime_init` runs |

Combine flags with bitwise OR.

## Example: a mailbox from C

A C program can drive the mailbox in `runtime/actors/actor_state_machine.h`
directly. The configuration call is optional; it changes nothing below it.

```c
#include "runtime/aether_runtime.h"
#include "runtime/actors/actor_state_machine.h"

typedef struct Counter {
    int id;
    atomic_int active;
    Mailbox mailbox;
    int count;
} Counter;

int main() {
    aether_runtime_init(0, AETHER_FLAG_AUTO_DETECT);

    Counter c = {0};
    mailbox_init(&c.mailbox);

    Message msg = {1, 0, 42, NULL};
    mailbox_send(&c.mailbox, msg);
    if (mailbox_receive(&c.mailbox, &msg)) {
        c.count++;
    }

    aether_runtime_shutdown();
    return 0;
}
```

To see the record on a given machine, build and run the example under
`runtime/examples/`:

```bash
gcc -O2 -o runtime_config runtime/examples/runtime_config_example.c \
    runtime/aether_runtime.c runtime/config/aether_optimization_config.c \
    runtime/utils/aether_cpu_detect.c -Iruntime
./runtime_config
```

---

## How It Works Internally

### Where a message goes

Every actor carries one `Mailbox` (the ring buffer in
[`runtime/actors/actor_state_machine.h`](../runtime/actors/actor_state_machine.h)).
The send path in
[`runtime/actors/aether_send_message.c`](../runtime/actors/aether_send_message.c)
picks how it gets there:

```c
// aether_send_message(), abridged
const int my_core = current_core_id;
if (my_core >= 0 && my_core == atomic_load(&actor->assigned_core)) {
    scheduler_send_local(actor, msg);     // same core: straight into the mailbox
} else {
    scheduler_send_remote(actor, msg, my_core);
}
```

Every send takes this path, whatever the number of actors (#3112). A
same-core send goes straight into the mailbox unless a message of the actor
is still in the queues or its overflow, which it then goes behind
([`runtime/scheduler/multicore_scheduler.c`](../runtime/scheduler/multicore_scheduler.c)).

---

## Environment Variables

| Variable | Effect |
|----------|--------|
| `AETHER_SINGLE_CORE` | Every actor spawned without a `core:` of its own is placed on core 0. Work stealing can still move one later |
| `AETHER_VERBOSE` | Print the runtime configuration once, when the scheduler starts (a program compiled with `-DAETHER_VERBOSE` prints it too, once) |
| `AETHER_PREEMPT`, `AETHER_PREEMPT_MS` | Read into the configuration; nothing has acted on them since #3090 removed the drain loop's time check. The bounds on how long a core steps one actor count messages, whatever they say ([Cooperative Preemption](actor-concurrency.md#cooperative-preemption)) |
| `BENCHMARK_MESSAGES` | The message count of the programs in `benchmarks/cross-language` |

---

## Platforms

With threads, the scheduler starts one core thread per CPU the process may
use (its affinity mask and any cgroup CPU quota, #3106), at most 16
(`cpu_recommend_cores()`).

| Platform | Scheduler | Core threads |
|----------|-----------|--------------|
| **Linux** (x86-64, ARM) | One thread per CPU | Bound to a CPU each |
| **macOS** | One thread per CPU; on Apple Silicon the performance and efficiency cores both count | An affinity tag per thread, a hint macOS may override, and the highest QoS class (`QOS_CLASS_USER_INTERACTIVE`) |
| **Windows** | One thread per CPU | An ideal CPU per thread, a hint Windows may override (#3087) |
| **WebAssembly** (Emscripten, WASI) | Cooperative, one thread | n/a |
| **Built with `-DAETHER_NO_THREADING`** | Cooperative, one thread | n/a |

### Cooperative Mode

On platforms without pthreads (WASM, embedded), or when threading is explicitly disabled (`-DAETHER_NO_THREADING`), the cooperative scheduler handles all actor processing on a single thread. Multi-actor programs work correctly, messages are processed cooperatively during `wait_for_idle()`.

```bash
# Force cooperative mode on native (for testing):
make stdlib EXTRA_CFLAGS="-DAETHER_NO_THREADING"
ae run examples/02-actors/02-state.ae

# Build for WebAssembly:
make stdlib PLATFORM=wasm
```

### Platform Capability Flags

All platform-dependent code is gated behind `AETHER_HAS_*` compile-time flags defined in `runtime/config/aether_optimization_config.h`. These are auto-detected but can be overridden:

```bash
# Disable specific features
make stdlib EXTRA_CFLAGS="-DAETHER_NO_FILESYSTEM -DAETHER_NO_NETWORKING"

# Query capabilities at runtime
AETHER_VERBOSE=1 ./program   # a program with actors: printed when its scheduler starts
```

