"""Run with python3 -B -m unittest discover -s scripts/tests -p test_benchmark_locality.py."""

import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import benchmark_locality as bench


class PlacementTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.proc = root / "123"
        self.masks = {123: {0, 1, 2, 3}, 124: {0, 1, 2, 3}, 125: {2, 3}}
        self.original = self.masks.copy()
        for t in self.masks:
            task = self.proc / "task" / str(t)
            task.mkdir(parents=True)
            (task / "stat").write_text(f"{t} (a task) S " + "0 " * 18 + str(t))
        (self.proc / "comm").write_text("firecracker")
        (self.proc / "task/124/comm").write_text("fc_vcpu 0")
        (self.proc / "numa_maps").write_text("0 default anon=100 N0=99 N1=1\n")
        (root / "node/node0").mkdir(parents=True)
        (root / "node/node0/cpulist").write_text("0-2,3\n")
        for cpu in range(4):
            base = root / f"cpu/cpu{cpu}"
            (base / "topology").mkdir(parents=True)
            (base / "topology/thread_siblings_list").write_text(str(cpu))
            cache = base / "cache/index3"
            cache.mkdir(parents=True)
            (cache / "level").write_text("3")
            (cache / "shared_cpu_list").write_text("0-1" if cpu < 2 else "2-3")

        for target, attr, value in [
            (bench, "PROC", root), (bench, "SYS", root),
            (bench.os, "sched_getaffinity", self.masks.__getitem__),
            (bench.os, "sched_setaffinity", self.masks.__setitem__),
            (bench.time, "sleep", lambda _: None),
        ]:
            fix = patch.object(target, attr, value)
            fix.start()
            self.addCleanup(fix.stop)

    def test_host_skips_busier_cache_and_honors_exclusions(self):
        idle = {0: 1, 1: .99, 2: 1, 3: .4}
        self.assertEqual(bench._choose(idle, set(idle), {0}, ()), (1, {0, 1}))
        self.assertEqual(bench._choose(idle, set(idle), {0}, (1,)), (2, {2, 3}))
        with self.assertRaises(RuntimeError):
            bench._choose({0: 1, 1: 0, 2: 0, 3: 0}, set(idle), set(), ())
        with self.assertRaises(RuntimeError):
            bench._choose(dict.fromkeys(idle, .97), set(idle), set(), ())
        (bench.SYS / "cpu/cpu0/topology/thread_siblings_list").write_text("0,1")
        self.assertEqual(bench._llc(0), set())

    def test_outer_placement_and_memory_drift(self):
        (self.proc / "comm").write_text("qemu-system-x86")
        (self.proc / "task/124/comm").write_text("CPU 2/KVM")
        (bench.PROC / "stat").write_text("".join(
            f"cpu{i} 1 0 0 99 0 0 0 0\n" for i in range(4)))
        after = bench._ticks()
        before = dict.fromkeys(after, (0, 0))
        with patch.object(bench, "_ticks", side_effect=[before, after]):
            with self.assertRaisesRegex(RuntimeError, "pages"):
                with bench.placement(123, 124, node=0) as selected:
                    self.assertEqual(selected, 0)
                    self.assertEqual(self.masks, {123: {2, 3}, 124: {0}, 125: {2, 3}})
                    (self.proc / "numa_maps").write_text("0 default anon=100 N1=100")
        self.assertEqual(self.masks, self.original)

    def test_inner_placement_restores_on_workload_error(self):
        with self.assertRaisesRegex(ValueError, "workload"):
            with bench.placement(123, 124, worker_cpu=1):
                self.assertEqual(self.masks, {123: {0, 2, 3}, 124: {1}, 125: {2, 3}})
                raise ValueError("workload")
        self.assertEqual(self.masks, self.original)

    def test_partial_failure_restores_first_thread(self):
        writes = []

        def fail_second(tid, mask):
            writes.append(tid)
            if len(writes) == 2:
                raise PermissionError()
            self.masks[tid] = mask

        with patch.object(bench.os, "sched_setaffinity", fail_second):
            with self.assertRaises(PermissionError):
                with bench.placement(123, 124, worker_cpu=1):
                    self.fail("invalid placement")
        self.assertEqual(len(writes), 3)
        self.assertEqual(self.masks, self.original)

    def test_reject_wrong_vcpu_or_empty_intersection(self):
        with self.assertRaises(RuntimeError):
            with bench.placement(123, 124, worker_cpu=8):
                self.fail("widened cpuset")
        (self.proc / "task/124/comm").write_text("fc_vcpu 1")
        with self.assertRaises(ValueError):
            with bench.placement(123, 124, worker_cpu=0):
                self.fail("wrong thread")
        self.assertEqual(self.masks, self.original)
