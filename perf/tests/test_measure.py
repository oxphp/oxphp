import contextlib
import io
import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from perf.matrix import LOADS, SERIES, Cell
from perf.measure import describe, in_main, main, measure_all, nightly_commit, night_path, slope
from perf.server import BadResponse, check_responses

TRACING_CPU = Cell("counts", "classic", "tracing", "cpu")
FUNCTION_CPU = Cell("counts", "classic", "function", "cpu")
WORKER_CPU = Cell("counts", "worker", "tracing", "cpu")
WARMUP_CPU = Cell("warmup", "classic", "tracing", "cpu")
LONG = Cell("long", "worker", "tracing", "long")


def fake(jit_on=True, jit_kind=5, worker=False, body=None, error=None, mem_used=lambda n: 1000, calls=None):
    """A server that answers like a healthy one except for what is given."""
    calls = [] if calls is None else calls

    class FakeServer:
        def __init__(self, image, cell, tool):
            self.tool, self.probes = tool, 0

        def __enter__(self):
            return self

        def __exit__(self, *exc):
            return None

        def get(self, name):
            calls.append(f"get {name}")
            if name != "probe":
                return LOADS[name].body if body is None else body
            self.probes += 1
            return json.dumps({
                "jit_on": jit_on, "jit_kind": jit_kind, "jit_used": 4096, "worker": worker,
                "mem_real": 2097152, "mem_used": mem_used(self.probes), "php": "8.5.14",
            })

        def load(self, name, first, last):
            calls.append(f"load {first}-{last}")
            if error:
                raise error

        def rss_kb(self):
            return 40000

        def start_counting(self):
            calls.append("start")

        def window(self):
            calls.append("window")
            return {"php": 100}

        def stop_counting(self):
            return {"php": 700} if self.tool == "callgrind" else {"php": {"futex": 3}}

    return FakeServer


def quiet(_line):
    pass


class MeasureCellTest(unittest.TestCase):
    def assertNotRecorded(self, cell, server):
        cells, failed = measure_all("img", [cell], server=server, log=quiet)
        self.assertEqual((cells, list(failed)), ({}, [cell.id]))

    def test_counts_cell(self):
        cells, failed = measure_all("img", [TRACING_CPU], server=fake(), log=quiet)
        self.assertEqual(failed, {})
        self.assertEqual(
            cells,
            {TRACING_CPU.id: {"requests": 100, "ir": {"php": 700}, "syscalls": {"php": {"futex": 3}}, "jit_used": 4096}},
        )

    def test_cell_with_the_wrong_jit_is_not_recorded(self):
        self.assertNotRecorded(TRACING_CPU, fake(jit_on=False, jit_kind=0))

    def test_cell_served_in_the_wrong_mode_is_not_recorded(self):
        self.assertNotRecorded(WORKER_CPU, fake(worker=False))

    def test_cell_with_the_wrong_answer_is_not_recorded(self):
        self.assertNotRecorded(TRACING_CPU, fake(body="cpu:1"))

    def test_cell_with_a_refused_request_is_not_recorded(self):
        self.assertNotRecorded(TRACING_CPU, fake(error=BadResponse("529")))

    def test_function_jit_reports_kind_zero(self):
        self.assertEqual(measure_all("img", [FUNCTION_CPU], server=fake(jit_kind=0), log=quiet)[1], {})

    def test_a_failed_cell_does_not_stop_the_rest(self):
        cells, failed = measure_all("img", [WORKER_CPU, TRACING_CPU], server=fake(), log=quiet)
        self.assertEqual((list(cells), list(failed)), ([TRACING_CPU.id], [WORKER_CPU.id]))

    def test_public_log_carries_no_numbers(self):
        out = []
        _, failed = measure_all(
            "img", [TRACING_CPU], server=fake(error=BadResponse("529 x 37, Ir 1008903")), log=out.append
        )
        self.assertEqual(out, ["counts/classic/tracing/cpu failed: BadResponse"])
        self.assertIn("1008903", failed[TRACING_CPU.id])

    def test_warmup_is_probed_only_after_its_windows(self):
        calls = []
        cells, _ = measure_all("img", [WARMUP_CPU], server=fake(calls=calls), log=quiet)
        self.assertEqual(calls, [
            "start", "load 1-1", "window", "load 2-10", "window",
            "load 11-100", "window", "load 101-300", "window", "get cpu", "get probe",
        ])
        self.assertEqual(cells[WARMUP_CPU.id]["windows"][1], {"from": 2, "to": 10, "ir": {"php": 100}})

    def test_long_run_reports_growth_per_thousand_requests(self):
        cells, failed = measure_all("img", [LONG], server=fake(worker=True, mem_used=lambda n: 1002 * n), log=quiet)
        self.assertEqual(failed, {})
        cell = cells[LONG.id]
        self.assertEqual((len(cell["rss_kb"]), len(cell["mem_used"])), (20, 20))
        self.assertEqual((cell["mem_used_slope"], cell["rss_slope"]), (1000, 0))


class HelpersTest(unittest.TestCase):
    def test_slope_skips_the_first_quarter(self):
        self.assertEqual(slope([900, 500, 100, 100, 100] + [100] * 15), 0)
        self.assertAlmostEqual(slope([10 * i for i in range(20)]), 10 * 1000 / 1002, places=2)

    def test_responses_must_all_be_200_with_the_expected_length(self):
        check_responses("200 14\n" * 3, count=3, length=14)
        for output in ("200 14\n" * 2, "200 14\n200 14\n529 0\n", "200 14\n200 14\n200 90\n"):
            with self.assertRaises(BadResponse):
                check_responses(output, count=3, length=14)

    def test_only_a_nightly_version_names_a_commit(self):
        self.assertEqual(nightly_commit("0.0.0-nightly.202612270703+f27cfa02"), "f27cfa02")
        self.assertIsNone(nightly_commit("0.18.0"))

    def test_image_describes_itself(self):
        text = "8.6.1\noxphp 0.18.0\nvalgrind-3.25.1\n6.11.0-1018-azure\nx86_64\nmodel name\t: AMD EPYC 7763\n"
        about = describe(text)
        self.assertEqual(about["version"], "0.18.0")
        self.assertEqual(about["env"]["php_version"], "8.6.1")
        self.assertEqual(about["env"]["cpu"], "AMD EPYC 7763")

    def test_version_that_is_a_path_is_refused(self):
        rest = "valgrind-3.25.1\n6.11\nx86_64\nunknown\n"
        for versions in ("8.5.14\noxphp ../../data/8.5/x\n", "/etc.d.1\noxphp 0.18.0\n"):
            with self.assertRaises(ValueError):
                describe(versions + rest)

    def test_commit_measured_again_keeps_its_file_within_one_series(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp, "data/8.5")
            folder.mkdir(parents=True)
            (folder / f"2026-12-28_f27cfa02_s{SERIES - 1}.json").write_text("{}")
            new = folder / f"2026-12-28_f27cfa02_s{SERIES}.json"
            self.assertEqual(night_path(Path(tmp), "8.5", "2026-12-28", "f27cfa02"), new)
            new.write_text("{}")
            self.assertEqual(night_path(Path(tmp), "8.5", "2026-12-29", "f27cfa02"), new)

    def test_series_refuses_a_commit_outside_main(self):
        with tempfile.TemporaryDirectory() as tmp:
            def git(*args):
                identity = ("-c", "user.name=t", "-c", "user.email=t@example.com")
                return subprocess.run(
                    ("git", "-C", tmp, *identity, *args), check=True, capture_output=True, text=True
                ).stdout.strip()

            git("init", "-q")
            git("commit", "-q", "--allow-empty", "-m", "main")
            main_sha = git("rev-parse", "--short=8", "HEAD")
            git("update-ref", "refs/remotes/origin/main", "HEAD")
            git("commit", "-q", "--allow-empty", "-m", "side")
            side_sha = git("rev-parse", "--short=8", "HEAD")
            self.assertTrue(in_main(Path(tmp), main_sha))
            self.assertFalse(in_main(Path(tmp), side_sha))
            self.assertFalse(in_main(Path(tmp), "deadbeef"))

    def test_partial_run_cannot_enter_the_series(self):
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            main(["--image", "x", "--repo", "/nonexistent", "--only", "counts/*"])


class SeriesTest(unittest.TestCase):
    """main() over a stubbed image: which run leaves its night in the series."""

    ABOUT = {
        "version": "0.0.0-nightly.202612270703+f27cfa02", "env": {"php_version": "8.5.14"},
        "image": {"ref": "r", "digest": "sha256:1"},
    }

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name)

    def run_main(self, measured, failed, *args, control=4):
        """Runs with that many good and failed cells; returns whether it measured at all."""
        result = ({f"good/{i}": {} for i in range(measured)}, {f"bad/{i}": "CommandFailed: x" for i in range(failed)})
        with mock.patch.multiple(
            "perf.measure", prepare=lambda ref: ("tag", self.ABOUT), in_main=lambda *_: True,
            measure_all=mock.Mock(return_value=result),
            measure_control=lambda ref: {"cells": {str(i): {} for i in range(control)}, "failed": {}},
        ), contextlib.redirect_stdout(io.TextIOWrapper(io.BytesIO())):
            self.assertEqual(main(["--image", "r", "--control", "c", "--repo", str(self.repo), *args]), 0)
            from perf import measure
            return measure.measure_all.called

    def stored(self):
        (path,) = self.repo.glob("data/8.5/*.json")
        return len(json.loads(path.read_text())["cells"])

    def test_complete_night_is_not_measured_again(self):
        self.assertTrue(self.run_main(50, 0))
        self.assertFalse(self.run_main(50, 0))

    def test_night_with_failed_cells_is_measured_again(self):
        self.run_main(1, 49)
        self.assertTrue(self.run_main(50, 0))
        self.assertEqual(self.stored(), 50)

    def test_worse_run_does_not_replace_a_better_night(self):
        self.run_main(49, 1)
        self.run_main(1, 49)
        self.assertEqual(self.stored(), 49)
        self.run_main(50, 0)
        self.run_main(1, 49, "--force")
        self.assertEqual(self.stored(), 50)

    def test_forced_run_replaces_an_equal_night(self):
        self.run_main(50, 0)
        (path,) = self.repo.glob("data/8.5/*.json")
        path.write_text(path.read_text().replace("sha256:1", "sha256:0"))
        self.run_main(50, 0, "--force")
        self.assertIn("sha256:1", path.read_text())

    def test_run_that_lost_the_control_does_not_replace_one_that_has_it(self):
        self.run_main(50, 0)
        self.run_main(50, 0, "--force", control=0)
        (path,) = self.repo.glob("data/8.5/*.json")
        self.assertEqual(len(json.loads(path.read_text())["control"]["cells"]), 4)


if __name__ == "__main__":
    unittest.main()
