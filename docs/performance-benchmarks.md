# Performance benchmarks

This page holds the latest results of the cross-language message-passing suite in [benchmarks/cross-language](../benchmarks/cross-language/), how they were measured and how to read them, and what changed in Aether's runtime because of them. The suite's rules, each language's technique and the audits behind them are in [FAIRNESS.md](../benchmarks/cross-language/FAIRNESS.md).

For a service with network requests and bounded queues, see the
[HTTP counter under bursts](../benchmarks/http/overload/README.md).
It reports accepted writes, refusals, tail latency, CPU and memory for
Aether and Go with one busy key and eight independent keys.

## Results

Measured on 2 December 2026 with Aether 0.962.0 and the changes of #3971 (released in 0.965.0), by the `Benchmarks` workflow on GitHub's ubuntu-24.04 runner: an Intel Xeon 6975P-C with 4 vCPUs, two threads a core. 1,000,000 messages; one warm-up run, then 5 timed runs of every language and pattern, 25 for skynet ([run 46995496305](https://github.com/aether-lang-dev/aether/actions/runs/46995496305); its artifact holds the results JSON with every run's value, the toolchain versions and the build flags).

The [five original result files](../benchmarks/results/2026-12-02/) preserve
the individual samples for all 55 entries. Use the [suite at the measured
commit](https://github.com/aether-lang-dev/aether/tree/40fb137c3bcf49adb9b2a58bc3a210e49e6d5575/benchmarks/cross-language)
to inspect the implementations that produced them.

Each table covers one pattern. Rows are grouped by tier and ordered by throughput within it. Throughput is the median of the timed runs, in millions a second, with the range of the runs and their coefficient of variation (CV). Per CPU-s is millions per second of CPU time, user and system across every thread, after the cost of starting and exiting is taken off (see [Measurement](#measurement)). Memory is the peak resident set of the process.

### Ping-pong

Millions of round trips a second.

| Tier | Language | Throughput | Range | CV | Per CPU-s | Memory (MB) |
|---|---|---:|---:|---:|---:|---:|
| Runtime | Aether | 16.44 | 16.30-16.46 | 0.4% | 16.13 | 2.9 |
| Runtime | Go | 3.47 | 3.47-3.51 | 0.5% | 2.98 | 1.9 |
| Runtime | Elixir | 1.69 | 1.66-1.69 | 0.8% | 1.69 | 78.0 |
| Runtime | Erlang | 1.66 | 1.64-1.67 | 0.7% | 1.65 | 55.4 |
| Runtime | Pony | 1.00 | 0.96-1.03 | 2.8% | 0.50 | 3.5 |
| Threads + queue | C++ | 8.25 | 6.61-9.31 | 13.2% | 4.13 | 4.0 |
| Threads + queue | Rust | 8.16 | 6.76-9.39 | 12.5% | 4.08 | 2.2 |
| Threads + queue | Zig | 3.95 | 3.42-4.07 | 7.3% | 1.98 | 1.3 |
| Threads + queue | C | 3.47 | 3.25-4.40 | 13.8% | 1.74 | 1.7 |
| Threads + queue | Scala | 2.04 | 1.75-2.82 | 20.1% | 0.99 | 139.0 |
| Threads + queue | Java | 1.66 | 1.59-2.15 | 13.4% | 0.83 | 95.7 |

### Counting

Millions of messages a second.

| Tier | Language | Throughput | Range | CV | Per CPU-s | Memory (MB) |
|---|---|---:|---:|---:|---:|---:|
| Runtime | Aether | 49.52 | 42.34-49.95 | 6.8% | 25.00 | 3.0 |
| Runtime | Go | 24.01 | 22.21-25.36 | 5.0% | 16.39 | 1.9 |
| Runtime | Pony | 13.47 | 13.10-13.90 | 2.5% | 6.76 | 3.5 |
| Runtime | Erlang | 10.16 | 8.04-10.33 | 12.6% | 7.81 | 56.1 |
| Runtime | Elixir | 8.38 | 7.17-10.48 | 14.1% | 4.98 | 79.0 |
| Threads + queue | C++ | 79.00 | 76.72-86.57 | 4.8% | 40.00 | 4.0 |
| Threads + queue | C | 24.30 | 24.18-24.69 | 1.0% | 12.35 | 1.8 |
| Threads + queue | Zig | 23.66 | 23.61-69.25 | 56.7% | 11.90 | 1.0 |
| Threads + queue | Rust | 23.06 | 22.89-23.79 | 1.5% | 11.63 | 2.2 |
| Threads + queue | Java | 5.03 | 4.61-7.46 | 23.1% | 2.33 | 83.3 |
| Threads + queue | Scala | 4.61 | 4.15-6.30 | 20.5% | 2.27 | 95.3 |

### Thread ring

Millions of hops a second.

| Tier | Language | Throughput | Range | CV | Per CPU-s | Memory (MB) |
|---|---|---:|---:|---:|---:|---:|
| Runtime | Aether | 23.58 | 23.56-23.62 | 0.1% | 20.83 | 3.0 |
| Runtime | Go | 6.99 | 6.95-7.00 | 0.3% | 6.06 | 2.3 |
| Runtime | Elixir | 3.28 | 3.28-3.30 | 0.3% | 3.30 | 79.0 |
| Runtime | Erlang | 3.28 | 3.27-3.30 | 0.4% | 3.13 | 55.9 |
| Runtime | Pony | 1.91 | 1.90-1.94 | 0.9% | 0.95 | 3.7 |
| Threads + queue | Java | 0.96 | 0.81-0.96 | 7.0% | 0.37 | 87.3 |
| Threads + queue | Scala | 0.88 | 0.85-0.93 | 3.6% | 0.36 | 106.8 |
| Threads + queue | Zig | 0.20 | 0.17-0.23 | 13.3% | 0.22 | 26.5 |
| Threads + queue | Rust | 0.16 | 0.15-0.19 | 9.1% | 0.18 | 3.0 |
| Threads + queue | C | 0.13 | 0.12-0.16 | 11.2% | 0.14 | 2.5 |
| Threads + queue | C++ | 0.13 | 0.12-0.14 | 6.3% | 0.15 | 4.4 |

### Fork-join

Millions of messages a second.

| Tier | Language | Throughput | Range | CV | Per CPU-s | Memory (MB) |
|---|---|---:|---:|---:|---:|---:|
| Runtime | Aether | 20.19 | 19.19-21.24 | 3.7% | 5.08 | 3.1 |
| Runtime | Go | 19.04 | 18.72-19.31 | 1.2% | 8.06 | 2.0 |
| Runtime | Pony | 15.38 | 14.96-25.18 | 25.6% | 7.63 | 3.5 |
| Runtime | Erlang | 1.63 | 1.56-1.78 | 4.9% | 0.68 | 57.5 |
| Runtime | Elixir | 1.58 | 1.58-1.61 | 1.0% | 0.63 | 81.0 |
| Threads + queue | C | 23.92 | 23.58-24.80 | 1.9% | 6.06 | 1.9 |
| Threads + queue | C++ | 21.97 | 21.77-22.82 | 2.0% | 5.59 | 4.0 |
| Threads + queue | Rust | 9.77 | 9.13-10.19 | 4.2% | 2.46 | 2.5 |
| Threads + queue | Zig | 9.52 | 9.04-10.67 | 6.6% | 2.42 | 2.9 |
| Threads + queue | Scala | 3.37 | 1.66-3.54 | 25.8% | 0.93 | 94.0 |
| Threads + queue | Java | 2.89 | 2.39-6.98 | 52.5% | 0.80 | 83.3 |

### Skynet

Millions of units created and collected a second. CPU per unit is not given: less start-up and exit, the runtimes' runs read 0 to 10 ms of CPU each, near the resolution of the measurement.

| Tier | Language | Throughput | Range | CV | Memory (MB) |
|---|---|---:|---:|---:|---:|
| Runtime | Aether | 1.43 | 1.34-1.61 | 4.6% | 4.0 |
| Runtime | Pony | 1.35 | 1.28-1.70 | 6.1% | 5.2 |
| Runtime | Go | 1.34 | 1.06-1.70 | 10.9% | 3.3 |
| Runtime | Elixir | 0.53 | 0.47-0.56 | 3.9% | 80.8 |
| Runtime | Erlang | 0.49 | 0.45-0.51 | 3.2% | 56.9 |
| Threads + queue | Scala | 0.09 | 0.05-0.10 | 16.3% | 67.3 |
| Threads + queue | Java | 0.06 | 0.04-0.11 | 34.1% | 44.4 |
| Threads + queue | C | 0.04 | 0.04-0.04 | 0.0% | 5.8 |
| Threads + queue | C++ | 0.04 | 0.04-0.04 | 0.0% | 7.6 |
| Threads + queue | Rust | 0.03 | 0.03-0.03 | 0.0% | 6.6 |
| Threads + queue | Zig | 0.01 | 0.01-0.02 | 34.0% | 97.8 |

### Where Aether is behind

- Fork-join: Aether's median is 6% above Go's, with ranges of 19.19 to 21.24 and 18.72 to 19.31, and Pony's runs spread from 14.96 to 25.18; this run does not order the three. Aether spends the most CPU per message of them: 5.08 million messages per CPU-second against Go's 8.06 and Pony's 7.63.
- Counting: C++'s two threads on a single-producer ring deliver 79.00 million messages a second, 1.6 times Aether's 49.52. That entry has no scheduler, no mailbox any sender may use and no migration, which is the cost the floor shows.
- Skynet: Aether, Pony and Go fall within one another's ranges.

## Reading the results

- Compare within a tier. The [fairness rules](../benchmarks/cross-language/FAIRNESS.md#two-tiers) group runtimes that schedule their own units separately from implementations built with threads and queues. For instance, the Rust entry measures standard library threads communicating through a ring buffer. A Rust actor framework could behave differently.
- Check what happens when a sender gets ahead. In the December run the [Go counter](https://github.com/aether-lang-dev/aether/blob/40fb137c3bcf49adb9b2a58bc3a210e49e6d5575/benchmarks/cross-language/go/counting.go) waits when its 1,024-slot channel fills. The [Aether counter](https://github.com/aether-lang-dev/aether/blob/40fb137c3bcf49adb9b2a58bc3a210e49e6d5575/benchmarks/cross-language/aether/counting.ae) uses the default unbounded mailbox. Aether can keep pending messages in memory. A [bounded mailbox](actor-concurrency.md#a-bounded-mailbox) refuses excess messages immediately. Throughput alone cannot tell you how much memory a burst will need or how long a request will wait.
- Compare within a run. GitHub's hosted runners change CPU model from run to run; the published runs so far landed on an Intel Xeon Platinum 8370C, an AMD EPYC 7763, an AMD EPYC 9V74 and an Intel Xeon 6975P-C, which differ in clock, cache and memory latency. Figures from different runs do not compare, and a before-and-after needs the same CPU model or both builds in one run.
- Read throughput and CPU together. A runtime whose idle threads spin keeps its cores busy: its wall-clock rate can look good while each message costs more CPU. The Per CPU-s column shows that cost (FAIRNESS.md, rule 11).
- Read the spread. A CV above about 10% means the runs disagree, often in two groups. The median of five can then fall in either group, and the range says more than the median. Zig's counting (23.61 to 69.25) and Java's fork-join (2.39 to 6.98) above are such rows.
- Limits. One machine with 4 vCPUs; 1,000,000 messages; no I/O, no allocation-heavy messages, no distribution across machines. The suite measures the cost of handing a message from one unit to another under five shapes of traffic, not application performance.

## Fork-join: why Aether was ninth, and what changed

In the run on 1 December 2026 ([run 46693274891](https://github.com/aether-lang-dev/aether/actions/runs/46693274891), Aether 0.958.0, Xeon 8370C), Aether ran fork-join at 1.69 million messages a second, ninth of eleven, with 2.28 s of CPU a run. In the same run it placed first or second in the other four patterns.

The cause ([#3931](https://github.com/aether-lang-dev/aether/issues/3931)): a program has one scheduler thread per CPU and its main thread besides, so on 4 CPUs there are five runnable threads whenever every core has had work. A core with nothing to do spun for up to 2 ms before parking, holding its CPU. In fork-join the main thread sends batches to all four cores; a core that could not get a CPU fell behind, its channel filled, and the main thread waited on the full channel while that core waited behind another core's spin. On 4 CPUs, 700 to 850 ms of a 0.9 s run were the main thread waiting on full channels, about 2 ms each, the length of the spin.

Four changes, each measured against the commit before it with the suite's programs as the suite builds them, 1,000,000 messages, interleaved runs, the median (the full tables are in the commit messages of [#3971](https://github.com/aether-lang-dev/aether/pull/3971/commits)). Fork-join in millions of messages a second, and millions per CPU-second:

| Change | Measured on | Before | After |
|---|---|---|---|
| An idle core's spin yields the processor (`sched_yield`, `SwitchToThread`) | 4 cores on 4 CPUs | 1.01, 0.27 | 20.52, 4.92 |
| It yields from its first pass, every 16 passes, not after 1,024 | Windows 11, i7-13700K, 4 CPUs | 16.44, 5.24 | 27.76, 8.85 |
| The main thread yields every 16 looks at a full channel, not every 1,000 | the same | 27.76, 8.85 | 32.25, 9.77 |
| A core starts parked, and spins only after it has had work | the same | 30.84, 8.60 | 30.23, 14.69 |

No other pattern got slower beyond its range at any step; the thread ring and skynet got faster at some. Run by the `Benchmarks` workflow with these changes in, on the same CPU model as the 1.69 (Xeon 8370C, [run 46933984291](https://github.com/aether-lang-dev/aether/actions/runs/46933984291), the branch of #3971 with the four changes and before the three below), fork-join ran at 16.20 million messages a second with 0.24 s of CPU.

Three later changes cut the CPU that waiting costs: a parked core sleeps on a word of its own and a burst of sends wakes it once ([#3968](https://github.com/aether-lang-dev/aether/issues/3968)), `scheduler_start` sleeps while the cores start ([#3969](https://github.com/aether-lang-dev/aether/issues/3969)), and `wait_for_idle` sleeps while the actors work instead of polling ([#3966](https://github.com/aether-lang-dev/aether/issues/3966)). Their effect on fork-join's throughput was not measured apart from the rest: the full run above is on a CPU model no earlier run used.

What remains is the CPU per message, where Go and Pony spend less.

## The patterns

Ping-pong, counting, the thread ring and fork-join come from the Savina suite (Imam and Sarkar, 2014); skynet is Temerev's skynet benchmark. N is `BENCHMARK_MESSAGES`, 1,000,000 by default.

| Pattern | Units | What happens | The rate counts | Aether source |
|---|---|---|---|---|
| Ping-pong | 2 | One message goes back and forth between two units, N round trips | round trips a second | `aether/ping_pong.ae` |
| Counting | 1 | The main thread sends N messages to one unit, which counts them | messages a second | `aether/counting.ae` |
| Thread ring | 100 | One token travels N hops around a ring of 100 units | hops a second | `aether/thread_ring.ae` |
| Fork-join | 8 | The main thread sends N messages round-robin to 8 units, each summing what it receives | messages a second | `aether/fork_join.ae` |
| Skynet | 1,111 | A 10-ary tree over 1,000,000 leaves: each node creates 10 children until a subtree holds 1,000 leaves, which it sums in a loop; results flow back up | units a second | `aether/skynet.ae` |

Ping-pong and the thread ring are latency-bound: one message is in flight at a time, so they measure a hand-off. Counting and fork-join are throughput-bound: the sender runs ahead of the receivers. Skynet measures creating units and gathering their results; every language creates the same 1,111 units and divides by that count.

## Languages

All eleven languages implement all five patterns.

| Language | Runtime | Concurrency model | Build |
|----------|---------|-------------------|-------|
| Aether | Native (Aether runtime) | Actors on the runtime's scheduler, one thread per usable CPU up to 16 | `-O3 -march=native -flto` |
| C | Native (pthread) | A thread per unit, single-sender mailboxes on C11 atomics | `-O3 -march=native -flto` |
| C++ | Native (std::thread) | A thread per unit, single-sender mailboxes on `std::atomic` | `-O3 -march=native -flto` |
| Go | Go runtime | Goroutines with buffered channels | `go build` |
| Rust | Native (std::thread) | A thread per unit, single-sender mailboxes on `std` atomics | release profile, fat LTO, `target-cpu=native` |
| Java | JVM | Platform threads and `LinkedTransferQueue`; virtual threads for the ring; `ForkJoinPool` for skynet | `javac`, the JIT |
| Zig | Native (std.Thread) | A thread per unit, single-sender mailboxes on `std.atomic` | `ReleaseFast`, native CPU |
| Elixir | BEAM VM | Lightweight processes and mailboxes | the JIT |
| Erlang | BEAM VM | Lightweight processes and mailboxes | `erlc`, the JIT |
| Pony | Native (Pony runtime) | GC-free actors, reference capabilities | `ponyc` release |
| Scala | JVM | As Java, through `java.util.concurrent` | `sbt compile`, the JIT |

## Methodology

[FAIRNESS.md](../benchmarks/cross-language/FAIRNESS.md) holds the suite's rules, each language's technique and why, and the audits that produced them, with every alternative measured.

### Statistics

Each benchmark runs 5 times (`BENCH_RUNS`) after 1 warm-up run (`BENCH_WARMUP`), the same for every language; skynet runs 25 times (`BENCH_SKYNET_RUNS`), because a run of the fastest entries takes under a millisecond and a median of five is mostly scheduling jitter. The median throughput is reported, with the minimum, the maximum and the coefficient of variation. Every run's value is stored.

| Metric | Description |
|--------|-------------|
| Throughput (M/s) | Units of work a second (round trips, messages, hops or units, by pattern), the median of the runs |
| Per CPU-s (M/CPU-s) | The same per second of CPU time, user and system across every thread, start-up and exit taken off |
| ns/msg | Wall-clock nanoseconds per unit of work, the inverse of throughput; a latency only where one message is in flight at a time |
| CPU s | CPU time of a run, start-up included |
| Memory (MB) | Peak resident set size |
| Relative (%) | Percentage of the fastest throughput in the row's own tier |
| CV% | Coefficient of variation (sample standard deviation over the mean, times 100): run-to-run stability |
| Range | Minimum and maximum throughput across the runs |
| Efficiency | Throughput per MB of memory |

The CV bands the results page colours by are general statistical bands, the same for every language:

- under 5%: the runs agree, and the median stands for them;
- 5% to 15%: read the median with the range;
- over 15%: the runs disagree (shared-host noise, OS scheduling, a bimodal result); read the range, not the median.

### Measurement

- Wall-clock time from each language's monotonic clock, around the creation of the units and every message.
- CPU time from bash's `time`, user and system in milliseconds, for the process and every thread. Per CPU-s takes off the median CPU time of three runs at 1,000 messages, which is what a process's start, a VM's boot and its exit cost, so it covers the same work the wall-clock rate does (#3965). Per CPU-s is not given where a run's CPU time less that is under a millisecond, nor at all when `BENCHMARK_MESSAGES` is 1,000 or fewer, where a timed run is all start-up and exit.
- Peak memory from `/usr/bin/time` (`-v` on Linux, `-l` on macOS). On Windows neither CPU nor memory is measured: MSYS's `/usr/bin/time` sees only itself and reads 0 s and about 5 MB for any native program.
- Every run's checksum is checked against the value a correct run prints (skynet: 499,999,500,000 for 1,000,000 leaves, and 1,111 units); a wrong one is reported as `[FAIL]` and not measured.

### Fairness

- Standard library only; the same message count (`BENCHMARK_MESSAGES`), units and messages in every language.
- Each language is built by its own build file at its release level for the host CPU; the runner passes no flags and records each build's.
- Skynet divides by the units created, the same 1,111 everywhere.
- Each language's technique follows a rule set by the shape of the work, not picked per pattern from the results: the thread-per-unit languages share one mailbox design that spins, then sleeps, where the units fit the cores, and sleeps at once where they do not.
- The results JSON records the methodology, the toolchain versions and the build flags.

## Running the suite

```bash
make benchmark                                            # every language and pattern; serves the results at http://localhost:8080
BENCH_LANGS=aether,go BENCH_PATTERNS=fork_join make benchmark
BENCHMARK_MESSAGES=10000000 BENCH_RUNS=10 make benchmark
BENCH_WARMUP=3 make benchmark                             # warm-up runs, the same for every language
```

[config.md](../benchmarks/cross-language/config.md) lists the toolchains each language needs. The runner (`run_benchmarks.ae`) and the results server (`visualize/server.ae`) are Aether programs using the standard library only. Results go to `benchmarks/cross-language/visualize/results_<pattern>.json`. The `Benchmarks` workflow runs the full suite on demand (`workflow_dispatch`) and uploads that JSON as an artifact; on a pull request that touches the suite it runs every language once at 10,000 messages, which checks that each builds and prints a correct result, and measures nothing.

To build and run one Aether program:

```bash
cd benchmarks/cross-language/aether
make fork_join && BENCHMARK_MESSAGES=1000000 ./fork_join
```

### The results page

`make benchmark` serves the results at `http://localhost:8080`: a tab per pattern; a summary of Aether's place among the runtimes, its throughput, CPU per message, memory efficiency, and the runtimes whose ranges overlap Aether's; throughput and memory charts; and a table sortable by any column, with each row's tier, rank within its tier and toolchain (the build flags in its tooltip).

## What Aether's runtime does on these paths

| Mechanism | Effect | Where |
|---|---|---|
| Batched sends from a loop | A `while` or `for` loop outside an actor that sends without waiting collects its sends and hands them to each core in one enqueue, grouped by target core (#3117, #3826): counting's and fork-join's send loops | `compiler/codegen/codegen_stmt.c`, `runtime/scheduler/multicore_scheduler.c` |
| Partial batch enqueue | `queue_enqueue_batch` takes as many as fit; the rest wait in the sender's deferred sends, in order | `runtime/scheduler/lockfree_queue.h` |
| Per-core-pair channels | Each core has a single-producer single-consumer ring from every other core, and one more that threads no core owns share under a lock | `runtime/scheduler/lockfree_queue.h`, `runtime/scheduler/multicore_scheduler.c` |
| Inline payloads | A message struct of up to 28 bytes on 64-bit targets, its type tag included, travels inside the message, with no heap copy (#3534) | `runtime/actors/aether_send_message.c` |
| Work inlining | A send to an actor on the sender's own core steps the receiver at once, skipping the drain loop | `runtime/scheduler/multicore_scheduler.c` |
| Message-driven migration | A sender's core asks for the receiver, so communicating actors gather on one core and their sends turn local; the thread ring gathers in its first lap (#3090) | `runtime/scheduler/multicore_scheduler.c` |
| Adaptive batching | A core takes 64 to 512 messages a pass, by how full its queues run | `runtime/actors/aether_adaptive_batch.h` |
| Idle cores | A core spins briefly after work, yielding the processor every 16 passes, then parks on a word of its own; it starts parked (#3931, #3968) | `runtime/scheduler/multicore_scheduler.c` |
| Computed-goto dispatch | A receive's message handlers are reached through a GCC computed-goto table | `compiler/codegen/codegen_actor.c` |
| Core id in locals | `current_core_id` is read once into a local, avoiding repeated thread-local lookups (`tlv_get_addr` on macOS) | `runtime/scheduler/multicore_scheduler.c` |

## See also

- [Runtime optimizations](runtime-optimizations.md): what the scheduler and the compiler do, and what was tried and rejected.
- [Scheduler quick reference](scheduler-quick-reference.md).
- [Savina: An Actor Benchmark Suite](https://dl.acm.org/doi/10.1145/2687357.2687368) (Imam and Sarkar, 2014).
- [Skynet](https://github.com/atemerev/skynet) (Temerev).
