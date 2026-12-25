"""Linux diagnostics on the timed executables. No throughput results from this pass."""
import argparse
from contextlib import contextmanager
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile

import run


def verify(folder, binaries):
    hashes = {name: hashlib.sha256(path.read_bytes()).hexdigest()
              for name, path in binaries.items()}
    configs = []
    for filename, steps in (("run", 150000), ("increment", 0)):
        with gzip.open(folder / (filename + ".json.gz")) as f:
            data = json.load(f)
        if data["binaries"] != hashes or data["steps"] != steps:
            raise ValueError(f"{filename}: binary or workload mismatch")
        if data.get("dispatch", "threaded") != "threaded" or data["clients"] != 16:
            raise ValueError(f"{filename}: expected the 16-client threaded load")
        if data.get("client_gc") != run.CLIENT_GC:
            raise ValueError(f"{filename}: client collection policy mismatch")
        configs.append({k: data[k] for k in
                        ("cpus", "client_cpus", "waves", "initial_workers", "binaries", "client_gc")})
    cfg = configs[0]
    if cfg != configs[1] or set(cfg["cpus"]) & set(cfg["client_cpus"]):
        raise ValueError("mismatched runs or overlapping CPU sets")
    return cfg


def disassemble(binary, name):
    # GCC can inline the handler into the actor step or clone it with a suffix.
    prefixes = ("main.counter",) if name == "go" else ("Counter_handle_Update", "_aether_step_Counter")
    symbols = subprocess.check_output(["nm", str(binary)], text=True)
    wanted = [line.split()[-1] for line in symbols.splitlines()
              if line.split() and line.split()[-1].startswith(prefixes)]
    if not wanted:
        raise ValueError(f"{binary}: no counter symbols found")
    parts = []
    for symbol in wanted:
        body = subprocess.check_output(["objdump", "-d", "--no-show-raw-insn",
                                        "--disassemble=" + symbol, str(binary)], text=True)
        if f"<{symbol}>:" not in body:
            raise ValueError(f"missing disassembly of {symbol}")
        parts.append(body)
    return "\n".join(parts)


def start_ticks(task):
    # Field 22 of /proc/TID/stat. comm can contain spaces and parentheses.
    return int((task / "stat").read_bytes().rsplit(b")", 1)[1].split()[19])


def snapshot(pid):
    # Raw values so thread creation and exits stay visible. schedstat is
    # CPU ns, time runnable but off CPU (ns), and slices. Some kernels
    # omit wait accounting even when the file exists.
    threads = {}
    for task in Path(f"/proc/{pid}/task").iterdir():
        try:
            born = start_ticks(task)
            status = dict(line.split(":", 1) for line in
                          (task / "status").read_text(errors="replace").splitlines() if ":" in line)
            stat = task / "schedstat"
            threads[task.name] = dict(
                start_ticks=born,
                cpus=status["Cpus_allowed_list"].strip(),
                voluntary=int(status["voluntary_ctxt_switches"]),
                involuntary=int(status["nonvoluntary_ctxt_switches"]),
                schedstat=list(map(int, stat.read_text().split())) if stat.exists() else None)
            if start_ticks(task) != born:
                threads[task.name] = {"exited": True}
        except (FileNotFoundError, ProcessLookupError):
            threads[task.name] = {"exited": True}
    return threads


def mask(text):
    cpus = set()
    for item in text.split(","):
        low, _, high = item.partition("-")
        first, last = int(low), int(high or low)
        if last < first:
            raise ValueError(f"bad CPU range {item}")
        cpus.update(range(first, last + 1))
    return cpus


def account(before, after, cores, process_ns):
    """Endpoint observations only. Keep all unaccounted CPU visible."""
    if process_ns < 0:
        raise ValueError("process CPU decreased")
    groups = {}
    exited, incomplete, outside = [], [], []
    for tid in sorted(before.keys() | after.keys(), key=int):
        old, new = before.get(tid), after.get(tid)
        for row in (old, new):
            if row and not row.get("exited") and not mask(row["cpus"]) <= set(cores):
                outside.append([tid, row["cpus"]])
        if old and old.get("exited"):
            incomplete.append(tid)
            continue
        if not new or new.get("exited"):
            exited.append(tid)
            continue
        if old and old["start_ticks"] != new["start_ticks"]:
            exited.append(tid)
            old = None
        current = mask(new["cpus"])
        kind = "pinned" if len(current) == 1 else "shared"
        if old and mask(old["cpus"]) != current:
            kind = "changed"
        key = ("existing_" if old else "new_") + kind
        group = groups.setdefault(key, dict(threads=[], cpu_ns=0, runnable_ns=0,
                                            slices=0, voluntary=0, involuntary=0))
        group["threads"].append(tid)
        for name in ("voluntary", "involuntary"):
            delta = new[name] - (old[name] if old else 0)
            if delta < 0:
                raise ValueError(f"thread {tid}: decreasing {name}")
            group[name] += delta
        if new["schedstat"] is None or (old and old["schedstat"] is None):
            incomplete.append(tid)
            continue
        base = old["schedstat"] if old else [0, 0, 0]
        for name, a, b in zip(("cpu_ns", "runnable_ns", "slices"), base,
                              new["schedstat"], strict=True):
            if b < a:
                raise ValueError(f"thread {tid}: decreasing {name}")
            group[name] += b - a
    observed = sum(g["cpu_ns"] for g in groups.values())
    return dict(groups=groups, exited=exited, incomplete=incomplete, outside=outside,
                process_ns=process_ns, residual_ns=process_ns - observed)


@contextmanager
def sample(pid, folder, result):
    perf = shutil.which("perf")
    if not perf:
        result["samples"] = "unavailable: perf not installed"
        yield
        return
    with tempfile.TemporaryDirectory() as tmp, (folder / "perf.log").open("w") as log:
        raw = str(Path(tmp) / "perf.data")
        proc = subprocess.Popen([perf, "record", "-e", "cpu-clock:u", "-F", "499",
                                 "-p", str(pid), "-o", raw], stderr=log, stdout=log)
        try:
            yield
        finally:
            # Only stop our own recorder. The benchmark owns the server.
            ended = proc.poll() is not None
            if not ended:
                proc.send_signal(signal.SIGINT)
                try:
                    proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    raise
        if ended or proc.returncode not in (0, -signal.SIGINT, 130):
            result["samples"] = f"unavailable: perf record exited {proc.returncode}, see perf.log"
            return
        report = subprocess.run([perf, "report", "--stdio", "-n", "--no-children",
                                 "--sort", "dso,symbol", "-i", raw],
                                stdout=subprocess.PIPE, stderr=log, text=True, timeout=30)
        (folder / "symbols.txt").write_text(report.stdout)
        samples = re.search(r"^[ \t]*\d+(?:[.,]\d+)?%[ \t]+[1-9]\d*[ \t]+\S", report.stdout, re.M)
        result["samples"] = ("see symbols.txt" if report.returncode == 0 and samples
                             else "unavailable: no usable report, see perf.log")


def inspect(binary, cfg, folder, mode, steps):
    folder.mkdir()
    result = {"mode": mode, "steps": steps}

    @contextmanager
    def observe(proc):
        with sample(proc.pid, folder, result):
            start = run.cpu(proc)
            result["before"] = snapshot(proc.pid)
            yield
            result["after"] = snapshot(proc.pid)
            elapsed = round((run.cpu(proc) - start) * 1e9)
            result["accounting"] = account(result["before"], result["after"], cfg["cpus"], elapsed)

    record = run.run(binary, cfg["cpus"], mode, cfg["waves"], cfg["initial_workers"],
                     steps, observe=observe)
    s = record["summary"]
    result["responses"] = {k: s[k] for k in ("accepted", "rejected", "client_timeouts",
                                             "unavailable", "failed_probes")}
    (folder / "diagnostic.json").write_text(json.dumps(result, indent=2))
    print(folder, result["samples"], result["responses"], flush=True)
    if result["accounting"]["outside"]:
        raise RuntimeError(f"{folder}: observed thread outside server CPU budget")
    if any(s[k] for k in ("client_timeouts", "unavailable", "failed_probes")) or (
            s["accepted"] + s["rejected"] != 17 * cfg["waves"]):
        raise RuntimeError(f"{folder}: incomplete profile workload")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("aether", "go", "candidate", "folder"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    binaries = {k: getattr(args, k) for k in ("aether", "go", "candidate")}
    cfg = verify(args.folder, binaries)
    out = args.folder / "diagnostics"
    out.mkdir()
    (out / "config.json").write_text(json.dumps(cfg, indent=2))
    for name, binary in binaries.items():
        (out / (name + ".asm")).write_text(disassemble(binary, name))
    saved = os.sched_getaffinity(0)
    if not set(cfg["client_cpus"] + cfg["cpus"]) <= saved:
        raise ValueError("CPU budget unavailable")
    try:
        os.sched_setaffinity(0, cfg["client_cpus"])
        for steps in (150000, 0):
            for mode in ("hot", "spread"):
                for name, binary in binaries.items():
                    inspect(binary, cfg, out / f"{name}-{mode}-{steps}", mode, steps)
    finally:
        os.sched_setaffinity(0, saved)


if __name__ == "__main__":
    main()
