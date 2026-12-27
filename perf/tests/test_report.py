import contextlib
import copy
import io
import json
import re
import tempfile
import unittest
from pathlib import Path

from perf.charts import CHARTS
from perf.compare import control_moved, growing, load, missing, shifts
from perf.matrix import SERIES
from perf.report import main, render

CELL = "counts/classic/tracing/cpu"
LONG = "long/worker/tracing/long"
ENV = {"php_version": "8.5.14", "valgrind": "3.25.1", "kernel": "6.8", "arch": "x86_64", "cpu": "EPYC 7763"}


def cell(requests=100, ir=None, syscalls=None):
    return {"requests": requests, "ir": ir or {}, "syscalls": syscalls or {}, "jit_used": 4096}


def night(date="2026-12-28", commit="aaaaaaaa", cells=None, control_ir=100_000, env=ENV, failed=None, series=SERIES):
    return {
        "schema": 1, "series": series, "php": "8.5", "date": date, "commit": commit,
        "version": f"0.0.0-nightly.202612270703+{commit}", "image": {"ref": "r", "digest": "sha256:1"}, "env": env,
        "cells": cells if cells is not None else {CELL: cell(ir={"php": 1_000_000})}, "failed": failed or {},
        "control": {
            "image": {"ref": "c", "digest": "sha256:2"}, "version": "0.18.0", "env": {**env}, "failed": {},
            "cells": {"counts/classic/disable/hello": cell(ir={"php": control_ir})},
        },
    }


class ShiftsTest(unittest.TestCase):
    def assertFlagged(self, flagged, before, after, metric=None):
        found = shifts({CELL: before}, {CELL: after})
        self.assertEqual(bool(found), flagged, found)
        if metric:
            self.assertEqual([s.metric for s in found], [metric])
        return found

    def test_instruction_thresholds(self):
        for role, before, after, flagged in [
            ("php", 100_000, 100_400, False), ("php", 100_000, 100_600, True), ("php", 100_000, 99_400, True),
            ("async", 100_000, 99_400, True), ("async", 100_000, 99_600, False),
            ("runtime", 30_000, 31_400, False), ("runtime", 30_000, 31_600, True),
            ("other", 100, 900, False),
        ]:
            with self.subTest(role=role, after=after):
                self.assertFlagged(flagged, cell(1, {role: before}), cell(1, {role: after}))

    def test_one_extra_syscall_in_the_php_thread_is_flagged(self):
        before, after = ({"php": {"openat": n, "write": 200}} for n in (200, 201))
        found = self.assertFlagged(True, cell(200, syscalls=before), cell(200, syscalls=after), "syscalls php")
        self.assertEqual(found[0].names, ("openat",))

    def test_wait_calls_are_compared_as_a_sum(self):
        before = cell(200, syscalls={"php": {"futex": 403, "nanosleep": 9}})
        self.assertFlagged(False, before, cell(200, syscalls={"php": {"futex": 401, "nanosleep": 16}}))
        self.assertFlagged(False, before, cell(200, syscalls={"php": {"futex": 500}}))
        self.assertFlagged(True, before, cell(200, syscalls={"php": {"futex": 520}}), "waits php")

    def test_runtime_wakeups_are_never_flagged(self):
        before = {"epoll_pwait": 712, "wakeup": 47, "recvfrom": 202}
        same = {"epoll_pwait": 864, "wakeup": 53, "recvfrom": 202}
        self.assertFlagged(False, cell(syscalls={"runtime": before}), cell(syscalls={"runtime": same}))
        more = {**before, "recvfrom": 210}
        self.assertFlagged(
            True, cell(syscalls={"runtime": before}), cell(syscalls={"runtime": more}), "syscalls runtime"
        )

    def test_new_syscall_has_no_percentage(self):
        before = cell(syscalls={"php": {}})
        after = cell(syscalls={"php": {"openat": 100}})
        found = self.assertFlagged(True, before, after)
        self.assertIsNone(found[0].pct)
        text = render({"8.5": [night("2026-12-27", "aaaaaaaa", {CELL: before}), night(cells={CELL: after})]})
        self.assertIn("0.00 → 1.00", text)
        self.assertNotRegex(text, r"\b(inf|nan|None)\b")

    def test_warmup_windows_use_the_php_threshold(self):
        def warmup(first):
            return {"windows": [{"from": 1, "to": 1, "ir": {"php": first, "runtime": 9}},
                                {"from": 2, "to": 10, "ir": {"php": 9000, "runtime": 9}}], "jit_used": 1}

        found = shifts({"w": warmup(1_000_000)}, {"w": warmup(1_010_000)})
        self.assertEqual([s.metric for s in found], ["ir php, requests 1–1"])

    def test_cell_missing_on_one_side_is_no_data(self):
        before = {CELL: cell(ir={"php": 1})}
        self.assertEqual((shifts(before, {}), shifts({}, before)), ([], []))
        self.assertEqual((missing(before, {}), missing({}, before)), ([CELL], [CELL]))
        text = render({"8.5": [night("2026-12-27", "bbbbbbbb"), night(cells={LONG: LONG_CELL}, failed={CELL: "BadResponse: 529"})]})
        self.assertIn("no data", text)
        self.assertIn("BadResponse: 529", text)
        self.assertNotIn("-100.00%", text)


LONG_CELL = {
    "rss_kb": [40000] * 20, "mem_real": [2097152] * 20, "mem_used": [448960] * 20,
    "rss_slope": 0, "mem_used_slope": 0, "jit_used": 4096,
}


class ReportTest(unittest.TestCase):
    def test_memory_growth_is_flagged_without_a_previous_night(self):
        for change, flagged in [({}, False), ({"mem_used_slope": 1}, True), ({"mem_used_slope": -1}, False),
                                ({"rss_slope": 63}, False), ({"rss_slope": 64}, True)]:
            with self.subTest(change=change):
                self.assertEqual(growing({LONG: {**LONG_CELL, **change}}), [LONG] if flagged else [])
        self.assertIn("grows", render({"8.5": [night(cells={LONG: {**LONG_CELL, "mem_used_slope": 80}})]}))

    def test_shifts_are_marked_when_the_control_moved(self):
        before = night("2026-12-27", "bbbbbbbb")
        moved = night(control_ir=102_000, env={**ENV, "valgrind": "3.26.0"})
        self.assertFalse(control_moved(before, night()))
        self.assertTrue(control_moved(before, moved))
        text = render({"8.5": [before, moved]})
        self.assertIn("environment changed", text)
        self.assertIn("valgrind: 3.25.1 → 3.26.0", text)
        self.assertNotIn("environment changed", render({"8.5": [before, night()]}))

    def test_new_release_is_named_when_the_control_moved(self):
        released = night(control_ir=102_000)
        released["control"]["version"] = "0.19.0"
        text = render({"8.5": [night("2026-12-27", "bbbbbbbb"), released]})
        self.assertIn("control version: 0.18.0 → 0.19.0", text)

    def test_night_is_compared_with_the_release_measured_beside_it(self):
        hello = "counts/classic/disable/hello"
        text = render({"8.5": [night(cells={CELL: cell(ir={"php": 1_000_000}), hello: cell(ir={"php": 110_000})})]})
        part = text.split("### Release 0.18.0")[1].split("###")[0].split("<details")[0]
        self.assertIn(f"| `{hello}` | ir php | 1,000 → 1,100 | +10.00% |", part)
        self.assertNotIn("no data", part)
        self.assertNotIn("### Release", render({"8.5": [{**night(), "control": None}]}))

    def test_release_on_another_php_patch_is_pointed_out(self):
        text = night()
        self.assertNotIn("PHP's own", render({"8.5": [text]}))
        text["control"]["env"]["php_version"] = "8.5.13"
        self.assertIn("The release runs PHP 8.5.13 and this night 8.5.14", render({"8.5": [text]}))

    def test_cell_that_failed_last_night_is_compared_with_the_night_that_has_it(self):
        moved = cell(ir={"php": 1_100_000})
        good = night("2026-12-26", "cccccccc", {CELL: cell(ir={"php": 1_000_000}), LONG: LONG_CELL})
        older = night("2026-12-25", "dddddddd", good["cells"])
        lost = night("2026-12-27", "bbbbbbbb", {LONG: LONG_CELL})
        text = render({"8.5": [older, good, lost, night(cells={CELL: moved, LONG: LONG_CELL})]})
        self.assertEqual(text.count("### Cells with no data last night"), 1)
        part = text.split("### Cells with no data last night: 2026-12-26")[1].split("###")[0]
        self.assertIn("compare/cccccccc...aaaaaaaa", part)
        self.assertIn(f"| `{CELL}` | ir php | 10,000 → 11,000 | +10.00% |", part)
        self.assertNotIn(LONG, part)
        self.assertNotIn("Cells with no data last night", render({"8.5": [good, night(cells=good["cells"])]}))

    def test_php_version_left_out_of_the_latest_night_says_so(self):
        old = {**night("2026-12-27", "bbbbbbbb"), "version": "0.0.0-nightly.202612260703+bbbbbbbb"}
        text = render({"8.4": [old], "8.5": [night()]})
        stale, fresh = text.split("## PHP 8.5")
        self.assertIn("no counts for the latest measured nightly, [aaaaaaaa]", stale)
        self.assertNotIn("latest measured nightly", fresh)
        # The same commit measured a day later on one version leaves neither behind.
        self.assertNotIn("latest measured nightly", render({"8.4": [night("2026-12-27")], "8.5": [night()]}))

    def test_night_without_a_control_still_renders(self):
        lost = night()
        lost["control"] = {"cells": {}, "failed": {"image": "CommandFailed: pull"}}
        for control in (lost["control"], None):
            text = render({"8.5": [night("2026-12-27", "bbbbbbbb"), {**lost, "control": control}]})
            self.assertIn("control: no data", text)

    def test_seventh_night_back_is_compared_too(self):
        nights = [night(f"2026-12-{d:02}", f"{d:08}", {CELL: cell(ir={"php": 1_000_000 + 40_000 * (d > 11)})}) for d in range(10, 20)]
        text = render({"8.5": nights})
        self.assertIn("compare/00000018...00000019", text)
        self.assertIn("compare/00000012...00000019", text)

    def test_other_series_are_not_compared(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp, "data", "8.5")
            folder.mkdir(parents=True)
            for n in (night("2026-12-28", "bbbbbbbb"), night("2026-12-27", "aaaaaaaa"), night("2026-12-26", "cccccccc", series=SERIES - 1)):
                (folder / f"{n['date']}_{n['commit']}.json").write_text(json.dumps(n))
            self.assertEqual([n["date"] for n in load(Path(tmp))["8.5"]], ["2026-12-27", "2026-12-28"])

    def test_two_commits_of_one_day_keep_the_order_they_were_made_in(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp, "data", "8.5")
            folder.mkdir(parents=True)
            for commit, made in (("ed46261f", "202612050703"), ("80c0b6c7", "202612051010")):
                n = {**night("2026-12-05", commit), "version": f"0.0.0-nightly.{made}+{commit}"}
                (folder / f"{n['date']}_{commit}.json").write_text(json.dumps(n))
            self.assertEqual([n["commit"] for n in load(Path(tmp))["8.5"]], ["ed46261f", "80c0b6c7"])

    def test_first_night_renders_without_comparison(self):
        text = render({"8.5": [night()]})
        self.assertIn("first night of the series", text)
        self.assertNotIn("compare/", text)

    def test_render_is_reproducible(self):
        history = {"8.5": [night("2026-12-27", "bbbbbbbb"), night()]}
        self.assertEqual(render(copy.deepcopy(history)), render(history))

    def test_charts_are_embedded(self):
        text = render({"8.5": [night()]})
        self.assertEqual(re.findall(r'src="charts/8\.5/([a-z0-9-]+)\.svg"', text), list(CHARTS))

    def test_build_writes_the_report_and_its_charts(self):
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()) as out:
            folder = Path(tmp, "data", "8.5")
            folder.mkdir(parents=True)
            (folder / "2026-12-28_aaaaaaaa.json").write_text(json.dumps(night()))
            self.assertEqual(main(["build", tmp]), 0)
            report = Path(tmp, "report.md").read_text()
            for path in re.findall(r'src="([^"]+)"', report):
                self.assertTrue(Path(tmp, path).is_file(), path)
            self.assertNotRegex(out.getvalue(), r"\d")

    def test_every_cell_is_in_the_full_table(self):
        text = render({"8.5": [night(cells={CELL: cell(ir={"php": 100_000_000}), LONG: LONG_CELL})]})
        rows = [line for line in text.splitlines() if re.match(r"\| `(counts|long)/", line)]
        self.assertEqual(len(rows), 2)
        self.assertIn("1,000,000", rows[0])


if __name__ == "__main__":
    unittest.main()
