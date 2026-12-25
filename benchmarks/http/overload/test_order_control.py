"""Regression checks for the manual order diagnostic, with no timing."""
import contextlib
from copy import deepcopy
import io
from pathlib import Path
import tempfile
import itertools
import unittest
from unittest.mock import patch

import order_control as control
import test_compare


class Order(unittest.TestCase):
    @patch.object(control, "WAVES", 1)
    @patch.object(control.sys, "platform", "linux")
    @patch.object(control.run.psutil, "cpu_percent", return_value=[0] * 4)
    @patch.object(control.run.psutil, "Process")
    def test_execution(self, process, usage):
        process.return_value.cpu_affinity.return_value = [0, 1, 2, 3]
        with tempfile.TemporaryDirectory() as d, contextlib.redirect_stdout(io.StringIO()):
            root = Path(d)
            paths = {k: root / k for k in "STG"}
            for k, p in paths.items():
                p.write_text(k)
            for i in range(1, 9):
                observations = test_compare.session()["runs"]
                for row in observations:
                    row.update(origin_error_ns=0, major_gc_ns=[])
                layout = [r for r in control.plan() if r["block"] == i]
                with patch.object(control, "observe", side_effect=observations) as execute:
                    control.sample(paths, root / str(i), i)
                    self.assertEqual([c.args for c in execute.call_args_list],
                                     [(paths[r["build"]], [0, 1], r["mode"])
                                      for r in layout])
                process.return_value.cpu_affinity.assert_called_with([0, 1, 2, 3])
            with self.assertRaisesRegex(RuntimeError, "distinct"):
                control.sample(dict(paths, T=paths["S"]), root / "bad", 1)

    def test_timing_bounds(self):
        def fake(binary, cores, mode, waves, workers, steps):
            self.assertEqual((waves, workers, steps), (300, None, 0))
            for phase in ("start", "stop"):
                control.run.cpu(None)
                if phase == "start":
                    for what in ("start", "stop"):
                        control.gc.callbacks[-1](what, {"generation": 2})
            return {"summary": {"seconds": 0.000010}}

        callbacks = list(control.gc.callbacks)
        with patch.object(control.run, "cpu", return_value=0) as cpu, \
             patch.object(control.run, "CLOCK", side_effect=[100, 500, 900, 10107]), \
             patch.object(control.run, "run", side_effect=fake):
            row = control.observe("binary", [0, 1], "hot")
            self.assertIs(control.run.cpu, cpu)
        self.assertEqual(control.gc.callbacks, callbacks)
        self.assertEqual(row["major_gc_ns"], [[400, 800]])
        self.assertEqual(row["origin_error_ns"], 7)

    def test_layout(self):
        blocks = ("SS", "ST", "TS", "TT", "TT", "TS", "ST", "SS")
        rows = list(control.plan())
        self.assertEqual(len(rows), 288)
        for i, block in enumerate(blocks, 1):
            for j, order in enumerate(itertools.permutations("LGR"), 1):
                for mode in ("hot", "spread"):
                    group = [r for r in rows if (r["block"], r["round"], r["mode"]) == (i, j, mode)]
                    self.assertEqual([r["position"] for r in group], [1, 2, 3])
                    self.assertEqual(tuple(r["slot"] for r in group), order)
                    self.assertEqual([r["build"] for r in group],
                                     [(block[0] + "G" + block[1])["LGR".index(k)] for k in order])

    @patch.object(control, "WAVES", 1)
    def test_replay(self):
        header = next(control.plan())
        record = test_compare.session()["runs"][0]
        record.update(header, collections=[2, 1, 0], origin_error_ns=0, major_gc_ns=[])
        seen = set()
        control.validate(record, header, seen)
        with self.assertRaisesRegex(ValueError, "reused"):
            control.validate(record, header, seen)
        with self.assertRaisesRegex(ValueError, "GC counts"):
            control.validate({**record, "collections": [0, 1, -1]}, header, set())
        for field in header:
            with self.assertRaisesRegex(ValueError, "placement"):
                control.validate({**record, field: "bad"}, header, set())
        for field in ("accepted_per_s", "rejected", "client_timeouts", "p99_ms"):
            corrupted = deepcopy(record)
            corrupted["summary"][field] += 1
            with self.assertRaises(ValueError):
                control.validate(corrupted, header, set())
        record["rows"][-1][1][1] = 429
        with self.assertRaisesRegex(ValueError, "probe"):
            control.validate(record, header, set())


if __name__ == "__main__":
    unittest.main()
