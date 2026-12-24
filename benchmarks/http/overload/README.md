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
