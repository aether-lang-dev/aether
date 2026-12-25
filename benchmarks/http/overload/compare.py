"""Compare matched observations. A reversed pair must remain visible."""
import argparse
import gzip
import hashlib
import itertools
import json
import math
import statistics
from pathlib import Path

MODES = ("hot", "spread")
COSTS = ("cpu_us_per_write", "p50_ms", "p99_ms", "drain_ms", "peak_mib")
SERVERS = ("aether", "go", "candidate")


def check_observations(record, steps, scale, offset, label):
    """Replay the recorded requests before trusting a paired result."""
    summary = record["summary"]
    counts = [0] * 8
    latencies, drains = [], []
    accepted = 0
    previous = None
    for i, (batch, probe) in enumerate(record["rows"]):
        first = min(r[3] for r in batch)
        if ((previous is not None and first < previous) or probe[3] < max(r[4] for r in batch)
                or (i < 4 and probe[4] > 0) or (i >= 4 and first < 0)):
            raise ValueError(f"{label}: inconsistent wave timing at {i}")
        previous = probe[4]
        if probe[1] != 200:
            raise ValueError(f"{label}: failed probe at {i}")
        if i >= 4:
            drains.append((probe[4] - first) / 1e6)
        # Only the order within a concurrent burst is unconstrained. The
        # probe follows all of its writes and precedes the next burst.
        pending = [[] for _ in counts]
        for j, (key, status, body, start, end) in enumerate(batch + [probe]):
            client = j if j < len(batch) else 0  # Client zero sends the probe.
            expected_key = 0 if record["mode"] == "hot" else (i + client) % 8
            if key != expected_key:
                raise ValueError(f"{label}: wrong key at wave {i}, request {j}")
            if start >= end:
                raise ValueError(f"{label}: invalid request timing at {i}")
            if status == 429:
                if body != "full":
                    raise ValueError(f"{label}: invalid refusal at {i}")
                continue
            if status != 200:
                raise ValueError(f"{label}: unexpected status {status} at {i}")
            seq, value = map(int, body.split(":"))
            if value != ((scale * seq + offset) % 65521 if steps else seq):
                raise ValueError(f"{label}: wrong arithmetic result at {i}")
            if j == len(batch) and seq != counts[key] + len(pending[key]) + 1:
                raise ValueError(f"{label}: wrong probe sequence at {i}")
            pending[key].append(seq)
            if i >= 4:
                accepted += 1
                if j < len(batch):
                    latencies.append((end - start) / 1e6)
        for key, seqs in enumerate(pending):
            for seq in sorted(seqs):
                counts[key] += 1
                if seq != counts[key]:
                    raise ValueError(f"{label}: broken sequence for key {key} at {i}")
    if record["totals"] != [[200, f"{n}:{n}"] for n in counts]:
        raise ValueError(f"{label}: inconsistent final totals")
    seconds = summary["seconds"]
    if not latencies or not math.isfinite(seconds) or round(seconds * 1e9) < previous:
        raise ValueError(f"{label}: invalid timing interval")
    if accepted != summary["accepted"]:
        raise ValueError(f"{label}: accepted count disagrees with responses")
    latencies.sort()
    derived = dict(accepted_per_s=accepted / seconds,
                   cpu_us_per_write=summary["cpu_s"] * 1e6 / accepted,
                   p50_ms=statistics.median(latencies),
                   p99_ms=latencies[math.ceil(.99 * len(latencies)) - 1],
                   drain_ms=statistics.median(drains))
    for name, value in derived.items():
        if not math.isclose(summary[name], value, rel_tol=1e-12):
            raise ValueError(f"{label}: inconsistent {name}")


def read_session(path, seen, configurations):
    with gzip.open(path, "rb") as f:
        data = json.load(f)
    if set(data["binaries"]) != set(SERVERS) or len(set(data["binaries"].values())) != 3:
        raise ValueError(f"{path}: three distinct binaries required")
    for name in ("cpus", "client_cpus"):
        if not data[name] or len(set(data[name])) != len(data[name]):
            raise ValueError(f"{path}: invalid CPU list {name}")
    if set(data["cpus"]) & set(data["client_cpus"]):
        raise ValueError(f"{path}: load generator shares a logical CPU with the server")
    steps = data.get("steps", 150000)  # Original traces only ran /add.
    client_gc = data.get("client_gc", "automatic")
    if (client_gc not in ("automatic", "before_server") or steps not in (0, 150000)
            or data["clients"] != 16 or data["waves"] < 1
            or data.get("initial_workers") not in (None, 8, 16, 32)):
        raise ValueError(f"{path}: unsupported workload")
    configurations.add((data["clients"], data["waves"], data.get("initial_workers"),
                        steps, len(data["cpus"]), len(data["client_cpus"]),
                        data.get("dispatch", "threaded"), client_gc,
                        tuple(sorted(data["binaries"].items()))))
    if len(configurations) != 1:
        raise ValueError(f"{path}: need matching binaries, workload, CPU counts, "
                         "worker settings and client collection policy")
    samples = {}
    orders = {}
    scale, offset = 1, 0
    for i in range(steps):
        scale, offset = scale * 31 % 65521, (offset * 31 + i) % 65521
    for record in data["runs"]:
        mode, number, server = record["mode"], record["round"], record["server"]
        key = mode, number, server
        if key in samples:
            raise ValueError(f"{path}: duplicate measurement {key}")
        rows = record["rows"]
        fingerprint = hashlib.sha256(json.dumps(rows, separators=(",", ":")).encode()).digest()
        if fingerprint in seen:
            raise ValueError(f"{path}: reused observations {key}")
        seen.add(fingerprint)
        summary = record["summary"]
        expected = data["waves"] * (data["clients"] + 1)
        if len(rows) != data["waves"] + 4 or any(len(r[0]) != data["clients"] for r in rows):
            raise ValueError(f"{path}: incomplete trace {key}")
        if any(summary[k] for k in ("client_timeouts", "unavailable", "failed_probes")):
            raise ValueError(f"{path}: failed requests or probes {key}")
        if summary["accepted"] + summary["rejected"] != expected:
            raise ValueError(f"{path}: missing responses {key}")
        for metric in ("accepted_per_s", *COSTS):
            value = summary[metric]
            if not math.isfinite(value) or value <= 0:
                raise ValueError(f"{path}: invalid {metric} in {key}")
        check_observations(record, steps, scale, offset, f"{path}: {key}")
        samples[key] = summary
        orders.setdefault((mode, number), []).append(server)
    rounds = len(samples) // 6
    expected = set(itertools.product(MODES, range(1, rounds+1), SERVERS))
    if not rounds or rounds % 6 or set(samples) != expected:
        raise ValueError(f"{path}: need complete blocks of six paired rounds")
    for mode in MODES:
        for start in range(1, rounds+1, 6):
            actual = {tuple(orders[mode, i]) for i in range(start, start+6)}
            if actual != set(itertools.permutations(SERVERS)):
                raise ValueError(f"{path}: imbalanced server order")
    print(path, data["os"], data["cpus"], "background CPU % before/after",
          data["background_before_pct"], data["background_after_pct"])
    return samples, rounds


def compare(sessions, target, baseline):
    print(f"\n{target} vs {baseline}. Positive changes favor {target}.")
    consistent = True
    for mode in MODES:
        pairs = [(f"{n}/{r}", samples[mode, r, baseline], samples[mode, r, target])
                 for n, (samples, rounds) in enumerate(sessions, 1)
                 for r in range(1, rounds+1)]
        for metric in ("accepted_per_s", *COSTS, "rejected"):
            def delta(a, b):
                if metric == "rejected":
                    return a[metric] - b[metric]
                sign = 1 if metric == "accepted_per_s" else -1
                return sign * 100 * (b[metric] / a[metric] - 1)
            changes = [(label, delta(a, b)) for label, a, b in pairs]
            values = [d for _, d in changes]
            losses = [label for label, d in changes if d < 0]
            if losses or (metric == "accepted_per_s" and min(values) <= 0):
                consistent = False
            unit = "requests" if metric == "rejected" else "%"
            print(f"{mode} {metric} ({unit}) median {statistics.median(values):+.3f}, "
                  f"worst {min(values):+.3f}, best {max(values):+.3f}, "
                  f"slower or costlier session/round {', '.join(losses) or 'none'}")
    if not consistent:
        print("Mixed or flat. No across-the-board gain.")
    elif len(sessions) < 2:
        print("One session only. Repeat on a separate runner.")
    else:
        print("Direction held in the supplied HTTP runs. Review effect sizes, host noise, "
              "independence and continuous workloads before changing any default.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    args = parser.parse_args()
    seen = set()
    configurations = set()
    sessions = [read_session(path, seen, configurations) for path in args.files]
    compare(sessions, "aether", "go")
    compare(sessions, "candidate", "aether")
    compare(sessions, "candidate", "go")


if __name__ == "__main__":
    main()
