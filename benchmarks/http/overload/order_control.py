"""Manual increment-only order control. These traces are never benchmark evidence."""
import gc
import gzip
import hashlib
import itertools
import json
import math
from pathlib import Path
import platform
import sys

import compare
import run

# S and T mean stock and trial. G always means the same Go build.
# Reverse the order of the four blocks for a second pass.
BLOCKS = ("SS", "ST", "TS", "TT", "TT", "TS", "ST", "SS")
ORDERS = tuple(itertools.permutations("LGR"))
WAVES = 300


def plan():
    for block, (left, right) in enumerate(BLOCKS, 1):
        sources = dict(L=left, R=right, G="G")
        for number, order in enumerate(ORDERS, 1):
            for mode in compare.MODES:
                for position, slot in enumerate(order, 1):
                    yield dict(block=block, round=number, mode=mode, position=position,
                               slot=slot, build=sources[slot])


def hashes(paths):
    return {k: hashlib.sha256(v.read_bytes()).hexdigest() for k, v in paths.items()}


def validate(record, expected, seen):
    if any(record[k] != v for k, v in expected.items()):
        raise ValueError("unexpected placement")
    rows = record["rows"]
    if len(rows) != WAVES + 4 or any(len(batch) != 16 for batch, _ in rows):
        raise ValueError("incomplete wave")
    fingerprint = hashlib.sha256(json.dumps(rows, separators=(",", ":")).encode()).digest()
    if fingerprint in seen:
        raise ValueError("reused observations")
    seen.add(fingerprint)
    if len(record["collections"]) != 3 or any(type(n) is not int or n < 0 for n in record["collections"]):
        raise ValueError("invalid GC counts")
    if record["origin_error_ns"] < 0 or any(end < start for start, end in record["major_gc_ns"]):
        raise ValueError("invalid GC span")
    s = record["summary"]
    if any(s[k] for k in ("failed_probes", "unavailable", "client_timeouts")):
        raise ValueError("unsuccessful requests")
    if s["accepted"] + s["rejected"] != WAVES * 17:
        raise ValueError("response count")
    for k in ("seconds", "accepted_per_s", *compare.COSTS):
        if not math.isfinite(s[k]) or s[k] <= 0:
            raise ValueError(k)
    compare.check_observations(record, 0, 1, 0, str(expected))


def observe(binary, cores, mode):
    # The driver reads process CPU just before and just after the elapsed
    # interval. Bound the clock origin without wrapping per-request clocks.
    cpu, stamps, events = run.cpu, [], []

    def observe_cpu(proc):
        if stamps:
            stamps.append(run.CLOCK())
        value = cpu(proc)
        if not stamps:
            stamps.append(run.CLOCK())
        return value

    def on_collection(phase, info):
        if info["generation"] == 2:
            events.append((phase, run.CLOCK()))

    gc.callbacks.append(on_collection)
    run.cpu = observe_cpu
    try:
        record = run.run(binary, cores, mode, WAVES, None, 0)
    finally:
        run.cpu = cpu
        gc.callbacks.remove(on_collection)
    lower, finish = stamps
    upper = finish - round(record["summary"]["seconds"] * 1e9)
    if lower > upper or len(events) % 2:
        raise ValueError("invalid measurement interval")
    record["origin_error_ns"] = upper - lower
    spans = []
    for (phase, t), (end, u) in zip(events[::2], events[1::2]):
        if phase != "start" or end != "stop" or u < t:
            raise ValueError("unpaired collection")
        spans.append([t - lower, u - lower])
    record["major_gc_ns"] = spans
    return record


def sample(paths, out, block):
    if sys.platform != "linux" or run.CLIENTS != 16:
        raise RuntimeError("expected Linux and 16 clients")
    process = run.psutil.Process()
    original = process.cpu_affinity()
    if sorted(original) != [0, 1, 2, 3]:
        raise RuntimeError("expected four CPUs")
    ids = hashes(paths)
    if set(ids) != set("STG") or len(set(ids.values())) != 3:
        raise RuntimeError("need exactly three distinct builds")
    cores, load = [0, 1], [2, 3]

    def background():
        return run.psutil.cpu_percent(interval=1, percpu=True)

    if block not in range(1, len(BLOCKS) + 1):
        raise ValueError("unknown block")
    out.mkdir()
    info = dict(diagnostic="increment-order", cpus=cores, client_cpus=load,
                clients=16, steps=0, waves=WAVES, initial_workers=None,
                builds=ids, client_gc=run.CLIENT_GC, block=block, blocks=BLOCKS, python=platform.python_version(),
                release=platform.release(), psutil=run.psutil.__version__)
    try:
        process.cpu_affinity(load)
        info["before"] = background()
        records = []
        for expected in plan():
            if expected["block"] != block:
                continue
            before = gc.get_stats()
            record = observe(paths[expected["build"]], cores, expected["mode"])
            record["collections"] = [b["collections"] - a["collections"]
                                     for a, b in zip(before, gc.get_stats(), strict=True)]
            record.update(expected)
            records.append(record)
            print(expected, record["summary"], flush=True)
        info["after"] = background()
        with gzip.open(out / "rows.jsonl.gz", "wt", compresslevel=1) as f:
            for record in records:
                f.write(json.dumps(record, separators=(",", ":")) + "\n")
    finally:
        process.cpu_affinity(original)
    if hashes(paths) != ids:
        raise RuntimeError("binary changed")
    (out / "info.json").write_text(json.dumps(info, indent=2))
    seen = set()
    with gzip.open(out / "rows.jsonl.gz", "rt") as f:
        layout = (row for row in plan() if row["block"] == block)
        for line, expected in zip(f, layout, strict=True):
            validate(json.loads(line), expected, seen)
    print("Validated", len(seen), "runs")


if __name__ == "__main__":
    number = int(sys.argv[1])
    sample(dict(S=Path("counter-stock"), T=Path("counter-trial"), G=Path("counter-go")),
           Path("order-control") / str(number), number)
