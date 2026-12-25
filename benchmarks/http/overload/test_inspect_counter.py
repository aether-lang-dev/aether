"""Deterministic checks of the Linux diagnostic, without requiring perf."""
from pathlib import Path
import gc
import gzip
import hashlib
import json
import tempfile
import unittest
import weakref
from unittest.mock import Mock, patch

import inspect_counter as ic


def task(mask, cpu, born=1):
    return dict(start_ticks=born, cpus=mask, voluntary=cpu + 3, involuntary=cpu,
                schedstat=[cpu, cpu * 2, cpu // 2])


class Diagnostics(unittest.TestCase):
    def test_collect_before_each_server(self):
        # Leave unreachable cycles from earlier samples and check at launch.
        # No real processes or wall-clock assertions.
        class Cycle:
            pass

        class StopLaunch(Exception):
            pass

        def check_launch(*args, **kwargs):
            self.assertIsNone(previous())
            raise StopLaunch

        with patch.object(ic.run.psutil, "Process"), \
             patch.object(ic.run.subprocess, "Popen", side_effect=check_launch):
            enabled = gc.isenabled()
            gc.disable()
            try:
                for mode in ("hot", "spread"):
                    for steps in (0, 150000):
                        cycle = Cycle()
                        cycle.loop = cycle
                        gc.collect()  # Promote the live object before releasing it.
                        previous = weakref.ref(cycle)
                        del cycle
                        self.assertIsNotNone(previous())
                        with self.assertRaises(StopLaunch):
                            ic.run.run(Path("dummy"), [0, 1], mode, 300, None, steps)
            finally:
                if enabled:
                    gc.enable()

    def test_profile_requires_same_client_collection_policy(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            binary = folder / "program"
            binary.write_bytes(b"fixture")
            hashes = {"aether": hashlib.sha256(binary.read_bytes()).hexdigest()}
            config = dict(binaries=hashes, clients=16, waves=300, cpus=[0, 1],
                          client_cpus=[2, 3], initial_workers=None)
            for policy in ("automatic", "before_server"):
                for filename, steps in (("run", 150000), ("increment", 0)):
                    with gzip.open(folder / (filename + ".json.gz"), "wt") as f:
                        json.dump(dict(config, steps=steps, client_gc=policy), f)
                if policy == "automatic":
                    with self.assertRaisesRegex(ValueError, "collection"):
                        ic.verify(folder, {"aether": binary})
                else:
                    self.assertEqual(ic.verify(folder, {"aether": binary})["client_gc"], policy)

    def test_stat_name_and_nested_masks(self):
        with tempfile.TemporaryDirectory() as tmp:
            stat = Path(tmp) / "stat"
            stat.write_bytes(b"91 (worker ) x) R " + b"1 " * 18 + b"12345 1000 2000\n")
            self.assertEqual(ic.start_ticks(stat.parent), 12345)
        self.assertEqual(ic.mask("2,4-6,10"), {2, 4, 5, 6, 10})
        with self.assertRaises(ValueError):
            ic.mask("5-3")

    def test_reuse_growth_and_cpu_balance(self):
        before = {"1": task("0", 10), "2": task("0-1", 90), "3": task("1", 15),
                  "4": task("1", 10)}
        after = {"1": task("0", 28), "2": task("1", 6, born=2), "4": task("0-1", 14),
                 "5": task("0,1", 8)}
        result = ic.account(before, after, [0, 1], 35)
        self.assertEqual(result["exited"], ["2", "3"])
        self.assertEqual(result["residual_ns"], -1)
        self.assertEqual(result["outside"], [])
        groups = result["groups"]
        self.assertEqual(groups["existing_pinned"], dict(threads=["1"], cpu_ns=18,
                         runnable_ns=36, slices=9, voluntary=18, involuntary=18))
        self.assertEqual(groups["new_pinned"]["cpu_ns"], 6)
        self.assertEqual(groups["existing_changed"]["cpu_ns"], 4)
        self.assertEqual(groups["new_shared"]["cpu_ns"], 8)

    def test_missing_and_decreasing_counters(self):
        before = {"1": task("0", 3), "2": {"exited": True}}
        after = {"1": task("0", 4), "3": {"exited": True}}
        after["1"]["schedstat"] = None
        result = ic.account(before, after, [0, 1], 17)
        self.assertEqual(result["incomplete"], ["1", "2"])
        self.assertEqual(result["exited"], ["3"])
        self.assertEqual(result["residual_ns"], 17)
        self.assertEqual(result["groups"]["existing_pinned"]["voluntary"], 1)
        after["1"]["schedstat"] = [2, 8, 4]
        with self.assertRaisesRegex(ValueError, "decreasing cpu_ns"):
            ic.account(before, after, [0, 1], 17)

    def test_budget_violation_recorded_before_failure(self):
        def run(*args, observe):
            with observe(Mock(pid=1)):
                return dict(summary=dict(accepted=17, rejected=0, client_timeouts=0,
                                         unavailable=0, failed_probes=0))
        cfg = dict(cpus=[1, 3], waves=1, initial_workers=None)
        for masks in [("1,4", "3"), ("1", "1-3")]:
            snapshots = [{"1": task(m, i)} for i, m in enumerate(masks)]
            with self.subTest(masks=masks), tempfile.TemporaryDirectory() as tmp, \
                 patch.object(ic, "snapshot", side_effect=snapshots), \
                 patch.object(ic.shutil, "which", return_value=None), \
                 patch.object(ic.run, "cpu", side_effect=[0.1, 0.2]), \
                 patch.object(ic.run, "run", side_effect=run):
                folder = Path(tmp) / "case"
                with self.assertRaisesRegex(RuntimeError, "CPU budget"):
                    ic.inspect("server", cfg, folder, "hot", 0)
                report = json.loads((folder / "diagnostic.json").read_text())
                self.assertEqual(report["accounting"]["process_ns"], 100000000)
                self.assertTrue(report["accounting"]["outside"])

    def test_perf_requires_samples(self):
        for text, ok in [("# Overhead  Samples\n# lost 0.00%\n", False),
                         ("   0.00%   0  server [.] step", False),
                         ("  73.62%  17  server [.] step", True)]:
            with self.subTest(report=text), tempfile.TemporaryDirectory() as tmp:
                recorder = Mock(returncode=0)
                recorder.poll.return_value = None
                report = Mock(returncode=0, stdout=text)
                result = {}
                with patch.object(ic.shutil, "which", return_value="perf"), \
                     patch.object(ic.subprocess, "Popen", return_value=recorder), \
                     patch.object(ic.subprocess, "run", return_value=report):
                    with ic.sample(1234, Path(tmp), result):
                        pass
                self.assertEqual(result["samples"] == "see symbols.txt", ok)


if __name__ == "__main__":
    unittest.main()
