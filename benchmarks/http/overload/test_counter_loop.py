"""Exercise the arithmetic control without collecting any timings."""
import gzip
import itertools
import json
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

import counter_loop as loop

ASM = """0000000000000100 <main.counter>:
 100: mov %eax,%esi
 102: shl $0x5,%eax
 105: sub %esi,%eax
 107: movslq %eax,%rsi
 10a: imul $0xfff1,%esi,%eax
 110: cmp $0x249f0,%edx
 116: jl 100 <main.counter>
"""


class Loop(unittest.TestCase):
    def test_output(self):
        # Each print statement in Aether flushes stdout. Keep the integer
        # and its line ending together, as in Go's single Fprintln write.
        for ext, statement in [('ae', r'print("%d\n", value)'), ('go', 'fmt.Println(value)')]:
            src = Path(__file__).with_name("counter." + ext).read_text()
            code = loop.render(src, ext)
            lines = [line.strip() for line in code.splitlines() if "print" in line.lower()]
            self.assertEqual(lines, [statement])

    def test_exact_output(self):
        for text in ("1", "1\r", "1\r\n", "1\v", "1\n\n"):
            with self.subTest(text=text), \
                 patch.object(loop.sp, "run", return_value=SimpleNamespace(stdout=text.encode(), stderr=b"")), \
                 self.assertRaisesRegex(ValueError, "wrong results"):
                loop.execute(Path("probe"), 1, 1, 0)

    def test_write_counts(self):
        expected = b"1\n2\n"
        for calls, size in [(1, 4), (4, 4), (2, 5), (2, 3), (0, 0)]:
            with self.subTest(calls=calls, size=size), self.assertRaisesRegex(ValueError, "writes"):
                loop.check_writes({"syscw": calls, "wchar": size}, expected)
        loop.check_writes({"syscw": 2, "wchar": 4}, expected)

    def test_parent_io_delta(self):
        # A hosted Linux runner denied access to the exited child's /proc
        # entry. Only the parent's own I/O counters may be read here.
        events = []
        def counters(path):
            if path.as_posix() != "/proc/self/io":
                raise PermissionError(path)
            events.append("read")
            if len(events) == 1:
                return "wchar: 1000\nsyscw: 90\n"
            return "wchar: 1004\nsyscw: 92\n"
        def run(*args, **kwargs):
            self.assertEqual(kwargs, dict(capture_output=True, env={}, timeout=10, check=True))
            events.append("reap")
            return SimpleNamespace(stdout=b"1\n2\n", stderr=b"")
        with patch.object(Path, "read_text", counters), patch.object(loop.sp, "run", side_effect=run):
            self.assertEqual(loop.read_writes(["probe"], {}, b"1\n2\n"), dict(syscw=2, wchar=4))
            self.assertEqual(events, ["read", "reap", "read"])
            with self.assertRaisesRegex(ValueError, "oversized"):
                loop.read_writes(["probe"], {}, b"0" * 513)
            with self.assertRaisesRegex(ValueError, "wrong results"):
                loop.read_writes(["probe"], {}, b"2\n1\n")

    def test_output_timeout(self):
        # subprocess.run kills and waits for a timed-out child. Never
        # report a partial count as a successful preflight.
        with patch.object(Path, "read_text", return_value="wchar: 0\nsyscw: 0\n") as read, \
             patch.object(loop.sp, "run", side_effect=loop.sp.TimeoutExpired(["probe"], 10)), \
             self.assertRaises(loop.sp.TimeoutExpired):
            loop.read_writes(["probe"], {}, b"1\n")
        read.assert_called_once()

    @unittest.skipUnless(loop.sys.platform == "linux", "needs Linux process I/O accounting")
    def test_linux_output(self):
        # Same bytes through the pipe with different write boundaries.
        for writes in (1, 2, 4):
            code = f'import os\nfor i in range({writes}): os.write(1,b"x"*(4//{writes}))'
            io = loop.read_writes([loop.sys.executable, "-I", "-S", "-c", code],
                                  loop.os.environ.copy(), b"xxxx")
            self.assertEqual(io, dict(syscw=writes, wchar=4))

    def test_assembly(self):
        original = loop.extract(ASM)
        renamed = ASM.replace("%esi", "%r9d").replace("%rsi", "%r9")
        renamed = renamed.replace(" 110:", " 10f: nopl 0x0(%rax)\n 110:")
        copy = loop.extract(renamed)
        loop.compare(original, copy)
        self.assertEqual(copy["padding_count"], 1)
        for old, new in [("jl", "jne"), ("%r9d", "%r9"), ("%r9\n", "%r8\n"),
                         ("0x5", "0x4"), ("nopl", "incl"), ("sub", "add")]:
            with self.subTest(old=old), self.assertRaisesRegex(ValueError, "instructions differ"):
                loop.compare(original, loop.extract(renamed.replace(old, new)))
        for bad in ("", ASM * 2, ASM.replace("0x249f0", "0x249f1")):
            with self.assertRaisesRegex(ValueError, "missing or ambiguous"):
                loop.extract(bad)

    def test_partial_trace(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            servers = {s: root / s for s in loop.SERVERS}
            for name, path in servers.items():
                path.write_text(name)
            hashes = {s: loop.digest(p) for s, p in servers.items()}
            for name, steps in [("increment", 0), ("run", 150000)]:
                with gzip.open(root / (name + ".json.gz"), "wt") as f:
                    json.dump(dict(binaries=hashes, steps=steps, os="Linux", clients=16,
                                   waves=300, cpus=[0, 1], client_cpus=[2, 3], initial_workers=None,
                                   runs=[]), f)
            with self.assertRaisesRegex(ValueError, "complete blocks"):
                loop.verify(root, servers)

    def test_orders(self):
        schedule = list(loop.schedule())
        self.assertEqual(len(schedule), 36)
        for work in (0, 150000):
            orders = [tuple(s for r, s, steps in schedule if r == number and steps == work)
                      for number in range(1, 7)]
            self.assertEqual(orders, list(itertools.permutations(loop.SERVERS)))

    def test_linked_profile(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            diag = root / "diagnostics"
            diag.mkdir()
            servers = {name: root / name for name in loop.SERVERS}
            for name, path in servers.items():
                path.write_text(name)
                (diag / (name + ".asm")).write_text(ASM)
            cfg = dict(cpus=[0, 1], client_cpus=[2, 3],
                       binaries={name: loop.digest(p) for name, p in servers.items()})
            def inspection(path, name, server):
                return dict(sha256=loop.digest(path), **loop.extract(ASM))
            def simulated(binary, start, count, steps, core):
                self.assertEqual((core, start, count), (0, 1, loop.N))
                return dict(steps=steps)
            def writes(cmd, env, data):
                self.assertEqual(cmd[:3], ["taskset", "-c", "0"])
                self.assertEqual(env["LOOP_N"], "64")
                return dict(syscw=data.count(b"\n"), wchar=len(data))
            with patch.object(loop, "verify", return_value=cfg), \
                 patch.object(loop.sys, "platform", "linux"), \
                 patch.dict(loop.os.environ, GITHUB_ACTIONS="true", AETHER_RUNNER="github-hosted"), \
                 patch.object(loop, "read_writes", side_effect=writes) as io, \
                 patch.object(loop.os, "sched_getaffinity", create=True, return_value=set(range(4))), \
                 patch.object(loop, "inspect", side_effect=inspection), \
                 patch.object(loop, "execute", side_effect=simulated) as run:
                report = root / "loop-diagnostic.json"
                asm = diag / "go.asm"
                asm.write_text(ASM.replace("shl", "shr"))
                with self.assertRaisesRegex(ValueError, "profile instructions"):
                    loop.measure(root, servers, servers)
                run.assert_not_called()
                self.assertFalse(json.loads(report.read_text())["complete"])
                report.unlink()
                asm.write_text(ASM)
                io.side_effect = None
                io.return_value = dict(syscw=128, wchar=183)
                with self.assertRaisesRegex(ValueError, "writes"):
                    loop.measure(root, servers, servers)
                run.assert_not_called()
                stopped = json.loads(report.read_text())
                self.assertFalse(stopped["complete"])
                self.assertEqual(stopped["output_checks"][0]["syscw"], 128)
                report.unlink()
                io.side_effect = writes
                run.side_effect = [dict(steps=0), InterruptedError("stopped")]
                with self.assertRaises(InterruptedError):
                    loop.measure(root, servers, servers)
                partial = json.loads(report.read_text())
                self.assertFalse(partial["complete"])
                self.assertEqual(partial["samples"], [dict(round=1, server="aether", steps=0)])
                report.unlink()
                run.side_effect = simulated
                loop.measure(root, servers, servers)
                data = json.loads(report.read_text())
                self.assertTrue(data["complete"])
                self.assertEqual([(c["server"], c["steps"]) for c in data["output_checks"]],
                                 list(itertools.product(loop.SERVERS, (0, 150000))))
                self.assertEqual([(s["round"], s["server"], s["steps"]) for s in data["samples"]],
                                 list(loop.schedule()))
                with self.assertRaisesRegex(ValueError, "existing report"):
                    loop.measure(root, servers, servers)

    def test_cpu_accounting(self):
        def record(steps, user, system, wall):
            before = SimpleNamespace(ru_utime=1, ru_stime=2)
            after = SimpleNamespace(ru_utime=1 + user, ru_stime=2 + system)
            resource = SimpleNamespace(RUSAGE_CHILDREN=-1, getrusage=None)
            expected = "\n".join(loop.expected(1, loop.N, steps)) + "\n"
            result = SimpleNamespace(stdout=expected.encode(), stderr=b"")
            with patch.dict(loop.sys.modules, resource=resource), \
                 patch.object(loop.sys, "platform", "linux"), \
                 patch.dict(loop.os.environ, GITHUB_ACTIONS="true", AETHER_RUNNER="github-hosted"), \
                 patch.object(resource, "getrusage", side_effect=[before, after]), \
                 patch.object(loop.time, "monotonic_ns", side_effect=[1, 1 + wall]), \
                 patch.object(loop.sp, "run", return_value=result) as command:
                sample = loop.execute(Path("probe"), 1, loop.N, steps, 3)
                self.assertEqual(command.call_args.args[0][:3], ["taskset", "-c", "3"])
                return sample
        zero = record(0, 0, 0, 1000)
        self.assertEqual((zero["user_s"], zero["system_s"]), (0, 0))
        full = record(150000, 1.5, 0, 1600000000)
        self.assertEqual((full["user_s"], full["system_s"]), (1.5, 0))
        self.assertNotEqual(zero["output_sha256"], full["output_sha256"])
        for bad in [(150000, 0, 0, 1), (0, -0.5, 1, 1), (0, 1, -0.5, 1),
                    (0, 1, 0, 0), (0, float("nan"), 1, 1)]:
            with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, "accounting"):
                record(*bad)

    def test_reference(self):
        for steps in (0, 150000):
            for start in (1, 65521):
                value = start
                for i in range(steps):
                    value = (value * 31 + i) % 65521
                self.assertEqual(loop.expected(start, 1, steps), [str(value)])


if __name__ == "__main__":
    unittest.main()
