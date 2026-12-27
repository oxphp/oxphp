"""Compares nights and writes the report.

    python3 -m perf.report build DIR        # DIR: checkout of the history repository
    python3 -m perf.report diff A.json B.json

`diff` prints numbers and is for a terminal; `build` runs in a public log and
prints none.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

from perf.charts import CHARTS, write_charts
from perf.compare import (
    IR_PCT, RUNTIME_SYSCALLS_PCT, WAITS, WAITS_PCT, Shift, control_cells_of, control_moved, environment_changes, growing,
    load, missing, pair, per_request, shifts,
)  # fmt: skip

FAR_BACK = 7

COMPARE = "https://github.com/oxphp/oxphp/compare"
COMMIT = "https://github.com/oxphp/oxphp/commit"


def control_line(before: dict, after: dict) -> str:
    changes = environment_changes(before, after)
    listed = f" ({'; '.join(changes)})" if changes else ""
    if not control_cells_of(before).keys() & control_cells_of(after).keys():
        return f"control: no data{listed}"
    if control_moved(before, after):
        return f"**environment changed**: the release image's own counts moved, so read the shifts below with care{listed}"
    return f"control: steady{listed}"


def shift_table(found: list[Shift]) -> list[str]:
    rows = ["| Cell | Metric | Per request | Change | Calls |", "|---|---|---|---|---|"]
    for s in found:
        pct = "new" if s.pct is None else f"{s.pct:+.2f}%"
        rows.append(f"| `{s.cell}` | {s.metric} | {pair(s.before, s.after)} | {pct} | {s.detail} |")
    return rows


def comparison(title: str, before: dict, after: dict) -> list[str]:
    span = f"[{before['commit']}...{after['commit']}]({COMPARE}/{before['commit']}...{after['commit']})"
    lines = [f"### {title}: {before['date']}, {span}", "", control_line(before, after), ""]
    found = shifts(before["cells"], after["cells"])
    lines += shift_table(found) if found else ["No shifts past the thresholds."]
    absent = missing(before["cells"], after["cells"])
    if absent:
        lines += ["", "no data on one side: " + ", ".join(f"`{c}`" for c in absent)]
    return [*lines, ""]


def returned_cells(nights: list[dict]) -> list[str]:
    """Cells the previous night lost, against the last night that has them: the
    night a change lands in can be the one its cell fails in."""
    now = nights[-1]
    waiting = now["cells"].keys() - nights[-2]["cells"].keys()
    lines = []
    for night in reversed(nights[:-2]):
        found = waiting & night["cells"].keys()
        if found:
            pair_of_nights = ({**n, "cells": {c: n["cells"][c] for c in found}} for n in (night, now))
            lines += comparison("Cells with no data last night", *pair_of_nights)
            waiting -= found
    return lines


def release_comparison(now: dict) -> list[str]:
    release = control_cells_of(now)
    if not release:
        return []
    found = shifts(release, now["cells"])
    lines = [f"### Release {now['control']['version']}, measured beside this night", ""]
    lines += [f"Only the cells the release is measured in: {', '.join(f'`{c}`' for c in sorted(release))}.", ""]
    ours, theirs = now["env"]["php_version"], now["control"]["env"]["php_version"]
    if ours != theirs:
        lines += [f"The release runs PHP {theirs} and this night {ours}, so a part of the difference can be PHP's own.", ""]
    return [*lines, *(shift_table(found) if found else ["No shifts past the thresholds."]), ""]


def cell_row(cell_id: str, cell: dict) -> str:
    if "windows" in cell:
        windows = "; ".join(
            f"{w['from']}–{w['to']}: {w['ir'].get('php', 0) / (w['to'] - w['from'] + 1):,.0f}" for w in cell["windows"]
        )
        columns = [windows, "", "", "", ""]
    elif "rss_slope" in cell:
        columns = [f"heap {cell['mem_used_slope']:+g} B, RSS {cell['rss_slope']:+g} KiB per 1000 requests", "", "", "", ""]
    else:
        calls = per_request(cell)
        columns = [f"{cell['ir'].get(role, 0) / cell['requests']:,.0f}" for role in IR_PCT]
        for want_waits in (False, True):
            columns.append(" / ".join(
                f"{sum(v for n, v in calls.get(role, {}).items() if (n in WAITS) == want_waits):.2f}"
                for role in IR_PCT
            ))
    return f"| `{cell_id}` | " + " | ".join(columns) + f" | {cell['jit_used'] / 1024:.1f} |"


def section(php: str, nights: list[dict], latest: dict) -> list[str]:
    now = nights[-1]
    lines = [
        f"## PHP {php}",
        "",
        f"{now['date']}, commit [{now['commit']}]({COMMIT}/{now['commit']}), PHP {now['env']['php_version']}, "
        f"{len(now['cells'])} cells measured, {len(now['failed'])} failed.",
        "",
    ]
    if now["version"] != latest["version"]:
        lines += [
            f"**Not up to date**: there are no counts for the latest measured nightly, "
            f"[{latest['commit']}]({COMMIT}/{latest['commit']}). Everything below is from the last night that has them.",
            "",
        ]
    if len(nights) == 1:
        lines += ["This is the first night of the series: nothing to compare with yet.", ""]
    else:
        lines += comparison("Previous night", nights[-2], now)
        lines += returned_cells(nights)
    if len(nights) > FAR_BACK:
        lines += comparison(f"{FAR_BACK} nights back", nights[-1 - FAR_BACK], now)
    lines += release_comparison(now)
    if now["failed"]:
        lines += ["### Failed cells", ""]
        lines += [f"- `{c}`: `{' '.join(why.split()).replace('`', chr(39))}`" for c, why in sorted(now["failed"].items())]
        lines.append("")
    leaks = growing(now["cells"])
    if leaks:
        lines += ["### Memory grows during the long run", ""]
        lines += [
            f"- `{c}`: heap {now['cells'][c]['mem_used_slope']:+g} B, RSS {now['cells'][c]['rss_slope']:+g} KiB per 1000 requests"
            for c in leaks
        ]
        lines.append("")
    lines += [
        "<details open><summary>Charts</summary>",
        "",
        "Change since the first night shown; the memory chart is in absolute numbers.",
        "",
        *(f'<img src="charts/{php}/{name}.svg" alt="{name}" width="100%">' for name in CHARTS),
        "",
        "</details>",
        "",
        "<details><summary>All cells</summary>",
        "",
        "Columns with three values are PHP / async pool / runtime thread.",
        "",
        "| Cell | Ir PHP | Ir async | Ir runtime | Syscalls | Waits | JIT buffer, KiB |",
        "|---|---|---|---|---|---|---|",
        *(cell_row(c, cell) for c, cell in sorted(now["cells"].items())),
        "",
        "</details>",
        "",
    ]
    return lines


def render(history: dict[str, list[dict]]) -> str:
    lines = [
        "# Performance counts",
        "",
        "Instructions (Ir) and system calls per request on the nightly image, counted under callgrind and strace. "
        "They are not timings: throughput, latency and contention between threads do not show here.",
        "",
        f"Listed as shifts: instructions of the PHP and async threads past {IR_PCT['php']}% and of the runtime thread past "
        f"{IR_PCT['runtime']:g}%; any change in the PHP and async threads' system calls, waits aside; "
        f"their waits past {WAITS_PCT:g}%; the runtime thread's system calls past {RUNTIME_SYSCALLS_PCT:g}%.",
        "",
    ]
    if not history:
        lines += ["No nights yet.", ""]
    # A nightly version starts with the commit's time, so the greatest is the newest.
    latest = max((nights[-1] for nights in history.values()), key=lambda n: n["version"], default=None)
    for php, nights in history.items():
        lines += section(php, nights, latest)
    return "\n".join(lines)


def diff(before: dict, after: dict) -> int:
    found = shifts(before["cells"], after["cells"])
    print(control_line(before, after))
    for s in found:
        pct = "new" if s.pct is None else f"{s.pct:+.2f}%"
        print(f"{s.cell}  {s.metric}  {pair(s.before, s.after)}  {pct}  {s.detail}".rstrip())
    for cell_id in missing(before["cells"], after["cells"]):
        print(f"{cell_id}  no data on one side")
    return 1 if found else 0


def main(argv: list[str]) -> int:
    if len(argv) == 3 and argv[0] == "diff":
        return diff(*(json.loads(Path(p).read_text()) for p in argv[1:]))
    if len(argv) == 2 and argv[0] == "build":
        repo = Path(argv[1])
        history = load(repo)
        (repo / "report.md").write_text(render(history))
        write_charts(history, repo)
        print("report written")
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
