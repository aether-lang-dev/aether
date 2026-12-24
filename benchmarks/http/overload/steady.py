"""Look for reversals on the five existing actor workloads, using two runtime builds."""
import argparse
import json
import os
import re
import statistics
import subprocess
from pathlib import Path

MESSAGES = 1_000_000
SUM = MESSAGES * (MESSAGES - 1) // 2
EXPECTED = {"ping_pong": SUM, "counting": MESSAGES, "thread_ring": MESSAGES + 1,
            "fork_join": SUM, "skynet": SUM}


def measure(binary, pattern):
    output = subprocess.check_output(
        [str(binary.resolve())], text=True, timeout=60,
        env=dict(os.environ, BENCHMARK_MESSAGES=str(MESSAGES), SKYNET_LEAVES=str(MESSAGES)))
    checksum = re.search(r"Checksum:\s*(\d+)", output)
    rate = re.search(r"Throughput:\s*([\d.]+)", output)
    if (not checksum or int(checksum[1]) != EXPECTED[pattern] or not rate
            or float(rate[1]) <= 0 or "INCOMPLETE" in output or "VALIDATION FAILED" in output
            or (pattern == "skynet" and not re.search(r"concurrency units:\s*1111\b", output))):
        raise ValueError(f"{binary}: {output}")
    return float(rate[1])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stock", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--out", type=Path, default=Path("steady.json"))
    args = parser.parse_args()
    data = {}
    for pattern in EXPECTED:
        paths = [args.stock / pattern, args.candidate / pattern]
        if paths[0].read_bytes() == paths[1].read_bytes():
            raise ValueError(f"{pattern}: identical builds")
        for binary in paths:
            measure(binary, pattern)
        pairs = []
        for i in range(26 if pattern == "skynet" else 12):
            order = paths[::-1] if i % 2 else paths
            results = {p: measure(p, pattern) for p in order}
            pairs.append([results[p] for p in paths])
        data[pattern] = pairs
        changes = [100 * (b/a - 1) for a, b in pairs]
        print(pattern, "median change %.2f%%, worst %.2f%%, slower rounds" %
              (statistics.median(changes), min(changes)),
              [i+1 for i, d in enumerate(changes) if d < 0])
    args.out.write_text(json.dumps(data, indent=2) + "\n", encoding="utf8")


if __name__ == "__main__":
    main()
