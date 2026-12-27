"""Compares two nights: what moved, what is missing, what grows."""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path

from perf.matrix import SERIES

# The thresholds sit above what two runs of one image on different runners differ
# by: 0.49% in the PHP thread, 3.1% in the runtime thread, 16.3% in waits.
IR_PCT = {"php": 0.5, "async": 0.5, "runtime": 5.0}
# How often a thread goes to sleep depends on the scheduler, not on the code
# alone, so these are compared apart from the calls that repeat exactly.
WAITS = {"futex", "nanosleep", "clock_nanosleep", "sched_yield", "epoll_wait", "epoll_pwait", "restart_syscall", "wakeup"}
WAITS_PCT = 25.0
RUNTIME_SYSCALLS_PCT = 1.0
RSS_SLOPE_KB = 64


@dataclass(frozen=True)
class Shift:
    cell: str
    metric: str
    before: float
    after: float
    names: tuple[str, ...] = ()
    detail: str = ""

    @property
    def pct(self) -> float | None:
        return (self.after - self.before) / self.before * 100 if self.before else None


def beyond(before: float, after: float, pct: float) -> bool:
    return abs(after - before) > before * pct / 100


def pair(before: float, after: float) -> str:
    if max(before, after) >= 1000:
        return f"{before:,.0f} → {after:,.0f}"
    digits = 2 if before == after or abs(after - before) >= 0.01 else 4
    return f"{before:.{digits}f} → {after:.{digits}f}"


def per_request(cell: dict) -> dict[str, dict[str, float]]:
    """role -> call -> calls per request."""
    return {
        role: {name: count / cell["requests"] for name, count in calls.items()}
        for role, calls in cell["syscalls"].items()
    }


def ir_shifts(cell_id: str, label: str, before: dict, after: dict, roles=IR_PCT) -> list[Shift]:
    return [
        Shift(cell_id, f"ir {role}{label}", before.get(role, 0), after.get(role, 0))
        for role in roles
        if beyond(before.get(role, 0), after.get(role, 0), IR_PCT[role])
    ]


def syscall_shifts(cell_id: str, before: dict, after: dict) -> list[Shift]:
    found = []
    old, new = per_request(before), per_request(after)
    for role in IR_PCT:
        a, b = old.get(role, {}), new.get(role, {})
        changed = tuple(sorted(n for n in {*a, *b} if n not in WAITS and a.get(n, 0) != b.get(n, 0)))
        calls = [sum(v for n, v in side.items() if n not in WAITS) for side in (a, b)]
        waits = [sum(v for n, v in side.items() if n in WAITS) for side in (a, b)]
        if changed and (role != "runtime" or beyond(*calls, RUNTIME_SYSCALLS_PCT)):
            detail = ", ".join(f"{n} {pair(a.get(n, 0), b.get(n, 0))}" for n in changed)
            found.append(Shift(cell_id, f"syscalls {role}", *calls, changed, detail))
        if role != "runtime" and beyond(*waits, WAITS_PCT):
            found.append(Shift(cell_id, f"waits {role}", *waits))
    return found


def shifts(before: dict, after: dict) -> list[Shift]:
    """Changes past the thresholds between two `cells` maps, common cells only."""
    found = []
    for cell_id in sorted(before.keys() & after.keys()):
        a, b = before[cell_id], after[cell_id]
        if "ir" in a:
            ir = [{role: n / cell["requests"] for role, n in cell["ir"].items()} for cell in (a, b)]
            found += ir_shifts(cell_id, "", *ir) + syscall_shifts(cell_id, a, b)
        for wa, wb in zip(a.get("windows", []), b.get("windows", [])):
            size = wa["to"] - wa["from"] + 1
            ir = [{role: n / size for role, n in w["ir"].items()} for w in (wa, wb)]
            found += ir_shifts(cell_id, f", requests {wa['from']}–{wa['to']}", *ir, roles=("php",))
    return found


def missing(before: dict, after: dict) -> list[str]:
    return sorted(before.keys() ^ after.keys())


def growing(cells: dict) -> list[str]:
    return [
        cell_id
        for cell_id, cell in sorted(cells.items())
        if "rss_slope" in cell and (cell["mem_used_slope"] > 0 or cell["rss_slope"] >= RSS_SLOPE_KB)
    ]


def control_cells_of(night: dict) -> dict:
    return (night["control"] or {}).get("cells", {})


def control_moved(before: dict, after: dict) -> bool:
    return bool(shifts(control_cells_of(before), control_cells_of(after)))


def control_moves(nights: list[dict]) -> set[int]:
    """Positions of the nights whose control moved off its last known counts.
    Those can be older than the night before, which may have lost its control."""
    known: dict = {}
    moved = set()
    for i, night in enumerate(nights):
        if shifts(known, control_cells_of(night)):
            moved.add(i)
        known.update(control_cells_of(night))
    return moved


def environment_changes(before: dict, after: dict) -> list[str]:
    changes = [
        f"{key}: {before['env'].get(key)} → {after['env'].get(key)}"
        for key in sorted({*before["env"], *after["env"]})
        if before["env"].get(key) != after["env"].get(key)
    ]
    a, b = (((n["control"] or {}).get("image") or {}).get("digest") for n in (before, after))
    if a and b and a != b:
        changes.append(f"control image: {a[7:19]} → {b[7:19]}")
    a, b = ((n["control"] or {}).get("version") for n in (before, after))
    if a and b and a != b:
        changes.append(f"control version: {a} → {b}")
    return changes


def load(repo: Path) -> dict[str, list[dict]]:
    """PHP minor -> nights of the current series, oldest first."""
    history = {}
    for folder in sorted((repo / "data").glob("*")):
        nights = [json.loads(path.read_text()) for path in folder.glob("*.json")]
        # A nightly version starts with the commit's time, which orders two commits of one date.
        nights = sorted((n for n in nights if n["series"] == SERIES), key=lambda n: (n["date"], n["version"]))
        if nights:
            history[folder.name] = nights
    return history
