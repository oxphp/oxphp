import unittest
from collections import Counter

from perf.matrix import FINGERPRINT, LOADS, cells, control_cells, fingerprint


class MatrixTest(unittest.TestCase):
    def test_series_covers_the_whole_matrix(self):
        ids = [c.id for c in cells()]
        self.assertEqual(len(ids), len(set(ids)))
        self.assertEqual(Counter(c.kind for c in cells()), {"counts": 36, "warmup": 8, "long": 6})
        self.assertIn("counts/worker/function/fibers-100", ids)
        self.assertIn("warmup/worker/tracing/fibers-10", ids)
        self.assertIn("long/classic/disable/long", ids)

    def test_warmup_runs_only_with_jit(self):
        self.assertEqual({c.jit for c in cells() if c.kind == "warmup"}, {"function", "tracing"})

    def test_control_is_hello_and_cpu_in_classic(self):
        self.assertEqual(
            {c.id for c in control_cells()},
            {f"counts/classic/{j}/{s}" for j in ("disable", "tracing") for s in ("hello", "cpu")},
        )

    def test_only_async_needs_the_pool(self):
        self.assertEqual({name for name, load in LOADS.items() if load.async_workers}, {"async"})

    def test_changed_workload_needs_a_new_series(self):
        self.assertEqual(fingerprint(), FINGERPRINT, "workload changed: bump SERIES and update FINGERPRINT")


if __name__ == "__main__":
    unittest.main()
