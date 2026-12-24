# A bounded HTTP counter under bursts

Sixteen clients send writes to one busy counter or distribute them over eight
counters. When a queue fills, the server must refuse work promptly. Does the
client receive an answer for every accepted update, and how soon can it write
again?

## Reproduce

From this directory on Windows or Linux, install Python 3 with
`psutil` (the sample used Python 3.13.5 and psutil 7.2.2), Aether and Go
1.22 or later. Both binaries serve only on an ephemeral loopback port.

```sh
ae build counter.ae -o counter-ae.exe
go build -o counter-go.exe counter.go
python run.py counter-ae.exe counter-go.exe --out run.json.gz
```

Use a quiet host. The driver reserves up to four of its allowed logical
CPUs for each server and binds itself to the remainder. Go's GOMAXPROCS
matches the server budget. Other processes and sibling hardware threads
can still compete for resources. The JSON includes the CPU sets, binary
hashes and a one-second sample of background utilization on the server
CPUs before and after the run. These samples cannot detect interference
during a round. Keep the per-round ranges and repeat on another host
before drawing a general conclusion.

Run the same binaries with `--steps 0 --out increment.json.gz` to remove
the integer loop. Each request still sends a message, increments a counter
and confirms the sequence number. The `/increment` endpoint returns that
number twice. This control includes HTTP, serialization, queueing and
the load generator. Shorter requests change the degree of contention.
Subtracting the two timings cannot isolate the cost of a single operation.

For a separate diagnostic, repeat with `--workers 16` and a different
output filename. With two server CPUs the default Aether HTTP worker pool
starts at eight threads and can grow while handlers wait. Sixteen lets
every client occupy a worker at once. This changes how requests reach
the mailbox. The queue limit stays at two. Compare the process thread
counts at startup and after the last wave, refusals and latency. Run
the same binaries and alternate which configuration runs first. Keep
these samples separate from the default comparison.

## Where does the CPU time go?

The [comparison workflow](../../../.github/workflows/http-overload.yml)
builds a second copy of the same program with a shorter scheduler spin.
The default core polls for 1,024 passes and then about 2 ms before sleeping.
The candidate tries 64 passes and about 25 microseconds. Parking earlier
may free CPU between bursts at the expense of waking up for the next
request. The only change is to existing build settings in a separate
binary. To repeat from the repository root in a disposable Linux checkout,
build the default first.

```sh
make -j4 compiler ae stdlib
AETHER_CACHE_DIR="$PWD/build/stock-cache" ./build/ae build benchmarks/http/overload/counter.ae -o stock
make -j4 compiler ae stdlib EXTRA_CFLAGS="-DAETHER_IDLE_SPIN_PASSES=64 -DAETHER_IDLE_SPIN_NS=25000ULL"
AETHER_CACHE_DIR="$PWD/build/short-cache" ./build/ae build benchmarks/http/overload/counter.ae -o short
go build -o baseline benchmarks/http/overload/counter.go
python3 benchmarks/http/overload/run.py stock baseline --candidate short
```

The six default rounds cover every ordering of three servers. With two
servers the driver alternates order. Compare accepted writes per second,
CPU microseconds per accepted write, p99 latency and refusals together.
A service can lower its latency by refusing more work. Compare the eight-key
case first, where two arrivals per key fit the waiting slots. The single
key shows the cost of overload. Check continuous message traffic separately
before considering a change to the scheduler defaults.

## Reading a proposed improvement

Compare each round with its peers on the same machine. Repeat the workflow
on independent runners at the same revision and save their artifacts under
different names. Run the following from the directory containing this guide.

```sh
python3 compare.py first/run.json.gz second/run.json.gz
```

The report lists every reversal, including cases where the median improved.
Positive values mean higher accepted throughput, less cost or fewer refusals.
The report requires complete blocks of all six orderings and rejects reused
samples, missing responses, failed probes and mismatched binaries, CPU
counts or settings. It checks the recorded keys, arithmetic, sequence
numbers and final counts, then recalculates the latency and recovery
metrics from the request timestamps. It checks the rates against the
recorded elapsed time and process CPU time. The trace alone cannot verify
those clocks, peak memory, actual worker settings or host independence.
Compare the `increment.json.gz` files in a separate invocation.
Check the environment files, binary hashes,
request counts and host utilization before interpreting a result.

Treat a loss in any round as unresolved. Look for the same direction in
both key distributions, with no increase in refusals, CPU per accepted
request, peak memory, p50, p99 or recovery time. A tiny gain within host
variation is inconclusive even if its direction holds. Report the range and
the baseline alongside any proposed change.

The workflow also builds the five existing actor programs twice with the
same `ae build` settings as the HTTP binaries. After a warmup, `steady.py`
alternates the two runtime builds over 12 pairs per program (26 for Skynet)
at one million messages or leaves, verifies checksums and reports slower
rounds. The raw pairs in `steady.json` are ordered stock then candidate
and use each program's throughput in millions per second. These builds
compare scheduler policies within Aether. The published cross-language
suite uses different compiler flags.

## Inspect the measured binaries on Linux

After timing and the actor suite, the workflow runs a separate diagnostic.
To repeat it from the repository root, use the three original executables
and a directory containing both `run.json.gz` and `increment.json.gz`.

```sh
python3 benchmarks/http/overload/inspect_counter.py stock baseline short observations
```

The script checks both traces against the executables' hashes and reuses
the CPU split, worker setting and wave count. Under `observations/diagnostics`
the `.asm` files show the counter functions from GNU binutils. Each server
runs once per key distribution and arithmetic setting. These runs include
warmup and verification. Keep them out of the paired timing results.

Each `diagnostic.json` includes response counts for the measured waves.
The two thread snapshots bracket the whole exercise, including warmup and
verification. The `accounting` section groups threads by the CPUs each can
use. A single allowed CPU means pinned. The group names describe affinity
only. Use the symbol samples to check which functions consumed CPU.

For a thread present at both endpoints with the same ID and start tick,
the report subtracts its starting counters. It counts the lifetime totals
of new threads separately. It lists exits and incomplete readings, and
fails if a snapshot shows a thread outside the server CPU budget. It cannot
detect a temporary affinity change between snapshots.

Compare CPU nanoseconds, runnable wait nanoseconds, time slices and context
switches across groups. The signed `residual_ns` is process CPU time minus
the CPU time accounted for by thread counters. Threads that exit, rounding
and the time taken to read the counters can all affect this difference.
Some kernels disable wait accounting. A thread asleep waiting for a reply
is outside the run queue.

Where permitted, `perf` samples the server's user-space CPU time. Check
`symbols.txt` for sample counts and the share in the counter handler and
scheduler. The sampler can miss the start of the run. Missing or denied
sampling is reported under `samples` and leaves the scheduler snapshots
available. No kernel setting changes are needed.

## Isolated arithmetic on hosted Linux

After the HTTP, continuous traffic and profiling runs, the comparison
workflow measures the integer loop in separate processes on one server CPU.
Each program takes its loop from the corresponding server source. Before
timing, [the diagnostic](counter_loop.py) compares the linked instructions
with the server disassembly, allowing for register names and alignment
padding. It also checks output bytes and process write counts on a short
run. A mismatch stops collection.

Download the workflow artifact and check `observations/loop-diagnostic.json`.
Require `complete` and all 36 samples. Each of the six rounds uses a
different order of the three builds and runs both 0 and 150,000 steps per
result. Each sample checks all 4,096 results. Compare
`(user_s + system_s) / count` within each round, keeping the two workloads
separate. The two Aether builds use different scheduler settings but do
no actor work here. Differences between them help gauge variability.

Process CPU includes startup, affinity setup, formatting and output.
Retain zeros in the no-arithmetic control and avoid dividing by them.
Use the HTTP traces for accepted writes per second, refusals and latency.

## Workload and accounting

- [Aether](counter.ae) uses an actor per key. [Go](counter.go) uses a
  goroutine per key. Each queue holds two waiting requests in addition to
  the operation in progress. Both reply 429 when full and allow five seconds
  for an answer. The client allows six seconds. There are no retries.
- A POST to `/add` carries a single digit from 0 to 7. Each admitted write
  increments its counter, performs 150,000 steps of integer arithmetic and
  returns both the sequence number and the computed value. This synthetic
  CPU cost makes queue saturation visible on loopback.
- [The driver](run.py) opens 16 HTTP/1.1 connections and checks initial state
  with `/read`. Each wave releases one request per client at a barrier.
  All send key 0 in the hot case. In the spread case client j in wave i
  sends (i+j) mod 8. Actual arrival times depend on the host.
- Once the burst answers, client zero sends one more write to its key. The
  burst-through-probe time runs from the earliest burst request until this
  write succeeds. This includes draining the batch and doing the probe work.
  It gives an upper bound on when the service could accept another write.
- Four warmup waves precede 300 timed waves. Accepted/s includes probes and
  all driver delays. Latencies cover successful burst requests only. Each
  run reports the median and nearest-rank p99. The summary reports medians and ranges
  across runs. CPU is process
  user plus system time over the timed interval. Memory is the process
  high-water mark up through the last probe, including startup.
- After timing, the driver verifies the arithmetic using the equivalent
  affine transformation, checks per-key sequence numbers for gaps or
  duplicates and reads all counters. An unconfirmed change invalidates the
  run even if a client timed out. An ambiguous write cannot be treated as a
  clean refusal.

The compressed observations in `run.json.gz` contain each run's summary,
final counters and waves in order, including warmup. Each wave holds the
burst array and the probe. Each request records key, HTTP status (0 for
client timeout), reply body, start and finish in nanoseconds relative to
the timed interval. To inspect a run without starting a server, use Python.

```python
import gzip, json

with gzip.open("run.json.gz", "rt") as f:
    for run in json.load(f)["runs"]:
        print(run["round"], run["server"], run["mode"], run["summary"])
```
