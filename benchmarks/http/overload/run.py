"""Run matched HTTP bursts against two local binaries. Requires psutil."""
import argparse
import concurrent.futures
import gc
import gzip
import hashlib
import http.client
import itertools
import json
import math
import os
import platform
import statistics
import subprocess
import threading
import time
from collections import Counter
from contextlib import nullcontext
from pathlib import Path

import psutil

CLIENTS = 16
CLIENT_GC = "before_server"
CLOCK = time.perf_counter_ns


def request(conn, path, key, gate=None):
    if gate:
        gate.wait(timeout=10)
    start = CLOCK()
    try:
        conn.request("POST", path, str(key), {"Content-Type": "text/plain"})
        resp = conn.getresponse()
        body = resp.read().decode()
        status = resp.status
    except TimeoutError:
        conn.close()
        status, body = 0, "client timeout"
    return [key, status, body, start, CLOCK()]


def burst(pool, conns, keys, path):
    gate = threading.Barrier(len(keys) + 1)
    tasks = [pool.submit(request, conn, path, k, gate)
             for conn, k in zip(conns, keys)]
    gate.wait(timeout=10)
    return [t.result() for t in tasks]


def cpu(proc):
    t = proc.cpu_times()
    return t.user + t.system


def peak_bytes(proc):
    if os.name == "nt":
        return proc.memory_info().peak_wset
    for line in Path(f"/proc/{proc.pid}/status").read_text().splitlines():
        if line.startswith("VmHWM:"):
            return int(line.split()[1]) * 1024
    raise RuntimeError("no resident high-water mark")


def measure(proc, port, mode, waves, steps):
    path = "/add" if steps else "/increment"
    conns = [http.client.HTTPConnection("127.0.0.1", port, timeout=6)
             for _ in range(CLIENTS)]
    rows = []
    try:
        with concurrent.futures.ThreadPoolExecutor(CLIENTS) as pool:
            for i, conn in enumerate(conns):
                if request(conn, "/read", i % 8)[1:3] != [200, "0:0"]:
                    raise RuntimeError("unexpected initial counter")
            # Warm up dispatch and keep the first four waves outside the timing.
            for i in range(waves + 4):
                keys = [0 if mode == "hot" else (i+j) % 8 for j in range(CLIENTS)]
                if i == 4:
                    before = cpu(proc)
                    start = CLOCK()
                batch = burst(pool, conns, keys, path)
                probe = request(conns[0], path, keys[0])
                rows.append([batch, probe])
            elapsed = (CLOCK() - start) / 1e9
            used = cpu(proc) - before
            peak = peak_bytes(proc)
            totals = [request(conns[0], "/read", k)[1:3] for k in range(8)]
    finally:
        for conn in conns:
            conn.close()

    # Validate after timing. Each successful write must own one unique position.
    # The work loop is affine modulo 65521. Compute its coefficients once.
    scale, offset = 1, 0
    for i in range(steps):
        scale, offset = scale * 31 % 65521, (offset * 31 + i) % 65521
    ids = [[] for _ in range(8)]
    for batch, probe in rows:
        for k, status, body, _, _ in batch + [probe]:
            if status == 200:
                seq, value = map(int, body.split(":"))
                expected = (scale * seq + offset) % 65521 if steps else seq
                if value != expected:
                    raise ValueError(body)
                ids[k].append(seq)
            elif (status, body) != (429, "full") and status not in (0, 503):
                raise ValueError((status, body))
    for k, seen in enumerate(ids):
        n = len(seen)
        if sorted(seen) != list(range(1, n+1)) or totals[k] != [200, f"{n}:{n}"]:
            raise RuntimeError(f"key {k}: inconsistent replies or unconfirmed writes")

    timed = rows[4:]
    requests = [r for batch, probe in timed for r in batch + [probe]]
    counts = Counter(r[1] for r in requests)
    # A drain probe is the first write attempted after all burst responses.
    recovery = [(probe[4] - min(r[3] for r in batch)) / 1e6
                for batch, probe in timed if probe[1] == 200]
    latency = sorted((r[4]-r[3])/1e6 for batch, _ in timed for r in batch if r[1] == 200)
    if not latency or not recovery:
        raise RuntimeError("no accepted burst or recovery samples")
    summary = dict(accepted=counts[200], rejected=counts[429], client_timeouts=counts[0],
                   unavailable=counts[503], failed_probes=waves-len(recovery),
                   seconds=elapsed, accepted_per_s=counts[200]/elapsed,
                   cpu_us_per_write=used*1e6/counts[200],
                   p50_ms=statistics.median(latency),
                   p99_ms=latency[math.ceil(.99*len(latency))-1],
                   drain_ms=statistics.median(recovery), cpu_s=used,
                   peak_mib=peak/2**20)
    # Store offsets instead of the host's monotonic time.
    for batch, probe in rows:
        for r in batch + [probe]:
            r[3] -= start
            r[4] -= start
    return dict(summary=summary, totals=totals, rows=rows)


def run(binary, cores, mode, waves, workers, steps, observe=None):
    # Earlier samples retain every response. Start each server with a fresh
    # collection cycle so one position in the order does not pay for scanning
    # the accumulated trace. Leave automatic collection enabled as usual.
    gc.collect()
    parent = psutil.Process()
    saved = parent.cpu_affinity()
    env = dict(os.environ, GOMAXPROCS=str(len(cores)))
    env.pop("AETHER_HTTP_WORKERS", None)
    if workers:
        env["AETHER_HTTP_WORKERS"] = str(workers)
    try:
        parent.cpu_affinity(cores)
        child = subprocess.Popen([str(binary.resolve())], stdout=subprocess.PIPE, env=env)
    finally:
        parent.cpu_affinity(saved)
    try:
        proc = psutil.Process(child.pid)
        with concurrent.futures.ThreadPoolExecutor(1) as reader:
            def ready():
                for line in child.stdout:
                    if line.startswith(b"READY "):
                        return int(line.split()[1])
                raise RuntimeError("server exited before binding")
            try:
                port = reader.submit(ready).result(timeout=15)
            except Exception:
                child.kill()
                raise
        if sorted(proc.cpu_affinity()) != sorted(cores):
            raise RuntimeError("server CPU affinity changed")
        initial = proc.num_threads()
        with observe(proc) if observe else nullcontext():
            record = measure(proc, port, mode, waves, steps)
        record.update(threads_start=initial, threads_end=proc.num_threads())
        return record
    finally:
        child.terminate()
        child.wait(timeout=10)
        child.stdout.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("aether", type=Path)
    parser.add_argument("go", type=Path)
    parser.add_argument("--candidate", type=Path, help="second Aether build")
    parser.add_argument("--steps", type=int, choices=(0, 150000), default=150000,
                        help="arithmetic steps on each accepted write, including probes")
    parser.add_argument("--workers", type=int, choices=(8, 16, 32),
                        help="initial Aether HTTP workers (default follows runtime policy)")
    parser.add_argument("--rounds", type=int, default=6)
    parser.add_argument("--waves", type=int, default=300)
    parser.add_argument("--out", type=Path, default=Path("run.json.gz"))
    args = parser.parse_args()
    if args.rounds < 1 or args.waves < 1:
        parser.error("rounds and waves must be positive")
    binaries = {"aether": args.aether, "go": args.go}
    if args.candidate:
        binaries["candidate"] = args.candidate
    if len({p.resolve() for p in binaries.values()}) != len(binaries):
        parser.error("each server needs its own binary")
    fingerprints = {k: hashlib.sha256(p.read_bytes()).hexdigest() for k,p in binaries.items()}
    if len(set(fingerprints.values())) != len(binaries):
        parser.error("identical binaries, check build flags and caches")
    orders = list(itertools.permutations(binaries))
    allowed = sorted(psutil.Process().cpu_affinity())
    if len(allowed) < 2:
        parser.error("need at least one CPU each for server and load generator")
    cores = allowed[:min(4, len(allowed)-max(1, len(allowed)//2))]
    client = sorted(set(allowed)-set(cores))
    psutil.Process().cpu_affinity(client)
    data = dict(os=platform.system(), release=platform.release(), python=platform.python_version(),
                binaries=fingerprints, client_cpus=client, initial_workers=args.workers, steps=args.steps,
                psutil=psutil.__version__, cpus=cores, clients=CLIENTS, waves=args.waves,
                client_gc=CLIENT_GC, runs=[])
    # Sample background usage outside the timed intervals.
    def background():
        usage = psutil.cpu_percent(interval=1, percpu=True)
        return [usage[n] for n in cores]
    data["background_before_pct"] = background()
    for i in range(args.rounds):
        for mode in ("hot", "spread"):
            for name in orders[i % len(orders)]:
                record = run(binaries[name], cores, mode, args.waves, args.workers, args.steps)
                record.update(server=name, mode=mode, round=i+1)
                data["runs"].append(record)
                print(name, mode, json.dumps(record["summary"]), flush=True)
    data["background_after_pct"] = background()
    with gzip.open(args.out, "wt", encoding="utf-8") as out:
        json.dump(data, out, separators=(",", ":"))
    for mode in ("hot", "spread"):
        for name in binaries:
            group = [r["summary"] for r in data["runs"]
                     if r["server"] == name and r["mode"] == mode]
            print(mode, name, "median [min, max]")
            for k in group[0]:
                values = [r[k] for r in group]
                print(f"  {k}: {statistics.median(values):.3f} [{min(values):.3f}, {max(values):.3f}]")


if __name__ == "__main__":
    main()
