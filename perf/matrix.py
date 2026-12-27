"""What is measured: the cells, their load, and the series they belong to."""

from __future__ import annotations

import hashlib
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent

# Nights are compared only within one series. Any change to the pages, the ini
# files or the numbers below makes the counts incomparable, so it needs a new
# number here and the new FINGERPRINT; test_matrix.py fails until both are done.
SERIES = 1
FINGERPRINT = "eae9024f5eaae88a"

MODES = ("classic", "worker")
JITS = ("disable", "function", "tracing")


@dataclass(frozen=True)
class Load:
    warmup: int
    requests: int
    body: str
    async_workers: int


LOADS = {
    "hello": Load(500, 1000, "ok", 0),
    "cpu": Load(100, 100, "cpu:4166415082", 0),
    "fibers-1": Load(100, 100, "fibers:28533459173", 0),
    "fibers-10": Load(100, 100, "fibers:28533459173", 0),
    "fibers-100": Load(100, 100, "fibers:28533459173", 0),
    "async": Load(100, 200, "async:1572609024", 1),
}

WARMUP_SCENARIOS = ("cpu", "fibers-10")
WARMUP_WINDOWS = ((1, 1), (2, 10), (11, 100), (101, 300))

LONG_SCENARIOS = ("cpu", "fibers-10", "async")
LONG_BLOCKS = 20
LONG_PER_SCENARIO = 334


@dataclass(frozen=True)
class Cell:
    kind: str
    mode: str
    jit: str
    scenario: str

    @property
    def id(self) -> str:
        return f"{self.kind}/{self.mode}/{self.jit}/{self.scenario}"


def cells() -> list[Cell]:
    grid = [(m, j) for m in MODES for j in JITS]
    return (
        [Cell("counts", m, j, s) for m, j in grid for s in LOADS]
        + [Cell("warmup", m, j, s) for m, j in grid if j != "disable" for s in WARMUP_SCENARIOS]
        + [Cell("long", m, j, "long") for m, j in grid]
    )


def control_cells() -> list[Cell]:
    return [Cell("counts", "classic", j, s) for j in ("disable", "tracing") for s in ("hello", "cpu")]


def fingerprint() -> str:
    digest = hashlib.sha256()
    for path in sorted([*(HERE / "www").glob("*.php"), *(HERE / "ini").glob("*.ini")]):
        digest.update(path.name.encode() + b"\0" + path.read_bytes() + b"\0")
    digest.update(repr((LOADS, WARMUP_SCENARIOS, WARMUP_WINDOWS, LONG_SCENARIOS, LONG_BLOCKS, LONG_PER_SCENARIO)).encode())
    return digest.hexdigest()[:16]
