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


def read_session(path, seen, configurations):
    with gzip.open(path, "rb") as f:
        data = json.load(f)
    if set(data["binaries"]) != set(SERVERS) or len(set(data["binaries"].values())) != 3:
        raise ValueError(f"{path}: three distinct binaries required")
    if set(data["cpus"]) & set(data["client_cpus"]):
        raise ValueError(f"{path}: load generator shares a logical CPU with the server")
    configurations.add((data["clients"], data["waves"], data.get("initial_workers"),
                        data.get("steps", 150000), len(data["cpus"]), len(data["client_cpus"]),
                        tuple(sorted(data["binaries"].items()))))
    if len(configurations) != 1:
        raise ValueError(f"{path}: need matching binaries, workload, CPU counts and worker settings")
    samples = {}
    orders = {}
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
