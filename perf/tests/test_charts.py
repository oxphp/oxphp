import re
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

from perf.charts import CHARTS, line_chart, write_charts
from perf.compare import control_moves
from perf.matrix import LOADS, cells
from perf.tests.test_report import LONG_CELL, cell, night

DATES = ["2026-12-26", "2026-12-27", "2026-12-28"]


def chart(values, marks=frozenset(), dates=None):
    return line_chart("cpu", dates or [f"d{i}" for i in range(len(values))], {"classic": {"tracing": values}}, set(marks))


def full_night(day, factor=1.0):
    made = {}
    for c in cells():
        if c.kind == "counts":
            ir = {"php": int(1_000_000 * factor), "async": 500_000, "runtime": 30_000}
            made[c.id] = cell(LOADS[c.scenario].requests, ir, {"php": {"openat": 100, "futex": 7}})
        elif c.kind == "long":
            made[c.id] = LONG_CELL
    return night(f"2026-{day // 28 + 1:02}-{day % 28 + 1:02}", f"{day:08}", made)


class LineChartTest(unittest.TestCase):
    def test_chart_is_well_formed_and_indexed_to_the_first_point(self):
        svg = chart([200, 201, 202], dates=DATES)
        ET.fromstring(svg)
        self.assertIn("+1.0%", svg)
        self.assertIn("2026-12-26", svg)

    def test_index_starts_at_the_first_night_that_has_data(self):
        self.assertIn("+50.0%", chart([None, 2, 3]))

    def test_gap_breaks_the_line(self):
        self.assertEqual(chart([1, 1, 1, 1, 1]).count('class="line'), 1)
        self.assertEqual(chart([1, 1, None, 1, 1]).count('class="line'), 2)

    def test_lone_point_is_still_visible(self):
        self.assertEqual(chart([1, 1, None, 1, None, 1, 1]).count("<circle"), 2)

    def test_series_without_data_does_not_break_the_chart(self):
        ET.fromstring(chart([None, None]))
        self.assertIn("no data", chart([None, None]))

    def test_environment_change_is_marked(self):
        self.assertEqual(chart([1, 1, 1], marks={1}).count('class="env-change"'), 1)
        self.assertNotIn('class="env-change"', chart([1, 1, 1]))

    def test_environment_change_is_found_past_a_night_without_a_control(self):
        nights = [night(control_ir=n) for n in (100_000, 100_000, 100_000, 110_000, 110_000)]
        self.assertEqual(control_moves(nights), {3})
        nights[3]["control"] = {"cells": {}, "failed": {"image": "CommandFailed: pull"}}
        self.assertEqual(control_moves(nights), {4})

    def test_nothing_reads_as_minus_zero(self):
        self.assertNotIn("-0.0%", chart([100_000, 99_999]))

    def test_title_is_escaped(self):
        ET.fromstring(line_chart("a < b & c", ["d"], {"classic": {"x": [1]}}, set()))


class WriteChartsTest(unittest.TestCase):
    def write(self, nights):
        with tempfile.TemporaryDirectory() as tmp:
            paths = write_charts({"8.5": nights}, Path(tmp))
            return {str(p.relative_to(tmp)): p.read_text() for p in paths}

    def test_files_per_php(self):
        names = {f"{s}-{kind}" for s in LOADS for kind in ("ir", "syscalls")} | {"async-pool-ir", "long-memory"}
        self.assertEqual(len(names), 14)
        self.assertEqual(set(CHARTS), names)
        files = self.write([full_night(1), full_night(2)])
        self.assertEqual(set(files), {f"charts/8.5/{n}.svg" for n in names})
        for svg in files.values():
            ET.fromstring(svg)

    def test_window_is_ninety_nights(self):
        svg = self.write([full_night(d, 2.0 if d < 30 else 1.0) for d in range(120)])["charts/8.5/cpu-ir.svg"]
        self.assertIn("2026-02-03", svg)
        self.assertNotIn("2026-01-01", svg)
        self.assertNotIn("-50.0%", svg)
        points = re.search(r'class="line[^"]*" d="([^"]*)"', svg)[1]
        self.assertEqual(len(re.findall(r"[ML]", points)), 90)

    def test_waits_stay_out_of_the_syscall_chart(self):
        nights = [full_night(1), full_night(2)]
        for c in nights[1]["cells"].values():
            if "syscalls" in c:
                c["syscalls"]["php"]["futex"] = 9000
        self.assertIn("+0.0%", self.write(nights)["charts/8.5/cpu-syscalls.svg"])


if __name__ == "__main__":
    unittest.main()
