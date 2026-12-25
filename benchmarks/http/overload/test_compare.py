"""Exercise the report on small traces without running a timed server."""
import gzip
import itertools
import json
from pathlib import Path
import tempfile
import unittest

import compare


def session():
    data = dict(os="test", binaries={name: str(i) * 64 for i, name in enumerate(compare.SERVERS)},
                cpus=[0, 1], client_cpus=[2, 3], steps=0, clients=16, waves=1,
                background_before_pct=[0, 0], background_after_pct=[0, 0], runs=[])
    for number, order in enumerate(itertools.permutations(compare.SERVERS), 1):
        for mode in compare.MODES:
            for server in order:
                counts = [0] * 8
                rows = []
                hot = mode == "hot"
                accepted = 3 if hot else 17
                for wave in range(5):
                    start = (wave - 4) * 3000 + len(data["runs"])
                    batch = []
                    for i in range(16):
                        key = 0 if hot else (wave + i) % 8
                        if hot and i >= 2:
                            batch.append([key, 429, "full", start, start + 500])
                        else:
                            counts[key] += 1
                            n = counts[key]
                            batch.append([key, 200, f"{n}:{n}", start, start + 1000])
                    key = batch[0][0]
                    counts[key] += 1
                    n = counts[key]
                    rows.append([batch, [key, 200, f"{n}:{n}", start + 1200, start + 1800]])
                summary = dict(accepted=accepted, rejected=17-accepted, client_timeouts=0,
                               unavailable=0, failed_probes=0, seconds=0.000003,
                               accepted_per_s=accepted/0.000003, cpu_s=0.000002,
                               cpu_us_per_write=2/accepted, peak_mib=5,
                               p50_ms=0.001, p99_ms=0.001, drain_ms=0.0018)
                data["runs"].append(dict(mode=mode, round=number, server=server, rows=rows,
                                         summary=summary, totals=[[200, f"{n}:{n}"] for n in counts]))
    return data


class Report(unittest.TestCase):
    def read(self, data, configurations=None):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "session.json.gz"
            with gzip.open(path, "wt", compresslevel=1) as f:
                json.dump(data, f)
            return compare.read_session(path, set(), set() if configurations is None else configurations)

    def test_all_orders(self):
        data = session()
        # Responses in a burst can complete in a different order.
        batch = data["runs"][0]["rows"][4][0]
        batch[0], batch[1] = batch[1], batch[0]
        samples, rounds = self.read(data)
        self.assertEqual((len(samples), rounds), (36, 6))

    def test_mislabeled_work(self):
        data = session()
        data["steps"] = 150000
        with self.assertRaisesRegex(ValueError, "arithmetic"):
            self.read(data)

    def test_mixed_settings(self):
        configurations = set()
        self.read(session(), configurations)
        for name, value in [("initial_workers", 16), ("steps", 150000),
                            ("dispatch", "coordinated"), ("client_gc", "before_server"),
                            ("cpus", [0])]:
            with self.subTest(name=name):
                data = session()
                data[name] = value
                with self.assertRaisesRegex(ValueError, "need matching"):
                    self.read(data, configurations.copy())

    def test_invalid_settings(self):
        for name, value in [("cpus", [0, 0]), ("client_cpus", []),
                            ("initial_workers", -1), ("steps", 1), ("client_gc", "unknown")]:
            with self.subTest(name=name):
                data = session()
                data[name] = value
                with self.assertRaisesRegex(ValueError, "invalid CPU|unsupported workload"):
                    self.read(data)

    def test_bad_observations(self):
        for reason, path, value in [
            ("key", ("rows", 4, 0, 0, 0), 1),
            ("probe", ("rows", 4, 1, slice(1, 3)), [429, "full"]),
            ("sequence", ("rows", 0, 0, 1, 2), "1:1"),
            ("totals", ("totals", 0, 1), "2:2"),
            ("timing", ("rows", 4, 1, 3), 200),
            ("refusal", ("rows", 4, 0, 2, 2), "busy"),
        ]:
            with self.subTest(reason=reason):
                data = session()
                target = data["runs"][0]
                for index in path[:-1]:
                    target = target[index]
                target[path[-1]] = value
                with self.assertRaisesRegex(ValueError, reason):
                    self.read(data)

    def test_summary_must_match(self):
        for metric in ("accepted_per_s", "cpu_us_per_write", "p50_ms", "p99_ms", "drain_ms", "accepted"):
            with self.subTest(metric=metric):
                data = session()
                summary = data["runs"][0]["summary"]
                summary[metric] *= 2
                if metric == "accepted":
                    summary["rejected"] = 17 - summary["accepted"]
                with self.assertRaisesRegex(ValueError, metric):
                    self.read(data)


if __name__ == "__main__":
    unittest.main()
