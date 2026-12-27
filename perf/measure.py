"""Counts what one OxPHP image does per request and stores the night's file.

    python3 -m perf.measure --image REF --repo DIR [--control REF] [--force]
    python3 -m perf.measure --image REF --repo DIR --adhoc [--only GLOB]

Prints cell names and outcomes, never a number: it runs in a public log, and the
results go to a private repository.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import re
import subprocess
import sys
from collections.abc import Callable
from datetime import datetime, timezone
from pathlib import Path

from perf.compare import control_cells_of
from perf.matrix import (
    HERE, LOADS, LONG_BLOCKS, LONG_PER_SCENARIO, LONG_SCENARIOS, SERIES, WARMUP_WINDOWS, Cell, cells, control_cells,
)  # fmt: skip
from perf.server import BadResponse, Server, docker

# (on, kind) from opcache_get_status(); kind is the JIT's trigger: 0 compiles a
# whole script on load, 5 is tracing.
JIT_STATE = {"disable": (False, 0), "function": (True, 0), "tracing": (True, 5)}


class WrongState(Exception):
    """The server does not run what the cell's name says."""


def check_state(server: Server, cell: Cell) -> dict:
    probe = json.loads(server.get("probe"))
    state = (probe["jit_on"], probe["jit_kind"], probe["worker"])
    expected = (*JIT_STATE[cell.jit], cell.mode == "worker")
    if state != expected:
        raise WrongState(f"(jit on, jit kind, worker) is {state}, expected {expected}")
    return probe


def check_body(server: Server, scenario: str) -> None:
    body = server.get(scenario)
    if body != LOADS[scenario].body:
        raise BadResponse(f"{scenario} answered {body[:200]!r}")


def measure_counts(image: str, cell: Cell, server) -> dict:
    load = LOADS[cell.scenario]
    result: dict = {"requests": load.requests}
    # strace slows the server and valgrind makes system calls of its own, so
    # each tool gets a container to itself.
    for tool, key in (("callgrind", "ir"), ("strace", "syscalls")):
        with server(image, cell, tool) as s:
            check_state(s, cell)
            check_body(s, cell.scenario)
            s.load(cell.scenario, 1, load.warmup)
            s.start_counting()
            s.load(cell.scenario, 1, load.requests)
            result[key] = s.stop_counting()
            if tool == "callgrind":
                result["jit_used"] = check_state(s, cell)["jit_used"]
    return result


def measure_warmup(image: str, cell: Cell, server) -> dict:
    windows = []
    with server(image, cell, "callgrind") as s:
        s.start_counting()
        for first, last in WARMUP_WINDOWS:
            s.load(cell.scenario, first, last)
            windows.append({"from": first, "to": last, "ir": s.window()})
        # Checked last: a check before the first window would warm it.
        check_body(s, cell.scenario)
        return {"windows": windows, "jit_used": check_state(s, cell)["jit_used"]}


def slope(samples: list[float]) -> float:
    """Least-squares growth per 1000 requests, first quarter left out as warm-up."""
    skip = len(samples) // 4
    ys = samples[skip:]
    mean_x, mean_y = (len(ys) - 1) / 2, sum(ys) / len(ys)
    per_block = sum((x - mean_x) * (y - mean_y) for x, y in enumerate(ys)) / sum(
        (x - mean_x) ** 2 for x in range(len(ys))
    )
    return round(per_block * 1000 / (LONG_PER_SCENARIO * len(LONG_SCENARIOS)), 3)


def measure_long(image: str, cell: Cell, server) -> dict:
    result: dict = {"rss_kb": [], "mem_real": [], "mem_used": []}
    with server(image, cell, "none") as s:
        check_state(s, cell)
        for scenario in LONG_SCENARIOS:
            check_body(s, scenario)
        for _ in range(LONG_BLOCKS):
            for scenario in LONG_SCENARIOS:
                s.load(scenario, 1, LONG_PER_SCENARIO)
            probe = json.loads(s.get("probe"))
            result["rss_kb"].append(s.rss_kb())
            result["mem_real"].append(probe["mem_real"])
            result["mem_used"].append(probe["mem_used"])
            result["jit_used"] = probe["jit_used"]
    result["rss_slope"] = slope(result["rss_kb"])
    result["mem_used_slope"] = slope(result["mem_used"])
    return result


MEASURE = {"counts": measure_counts, "warmup": measure_warmup, "long": measure_long}


def measure_all(image: str, wanted: list[Cell], server=Server, log: Callable[[str], None] = print) -> tuple[dict, dict]:
    done, failed = {}, {}
    for cell in wanted:
        try:
            done[cell.id] = MEASURE[cell.kind](image, cell, server)
            log(f"{cell.id} recorded")
        except Exception as e:
            failed[cell.id] = f"{type(e).__name__}: {e}"
            log(f"{cell.id} failed: {type(e).__name__}")
    return done, failed


def nightly_commit(version: str) -> str | None:
    match = re.fullmatch(r"0\.0\.0-nightly\.\d+\+([0-9a-f]{8})", version)
    return match[1] if match else None


def in_main(source: Path, commit: str) -> bool:
    """A nightly dispatched on a branch leaves that branch's image under the
    nightly tag; its counts do not belong between two nights of main."""
    check = ["git", "-C", str(source), "merge-base", "--is-ancestor", commit, "origin/main"]
    return subprocess.run(check, capture_output=True).returncode == 0


def night_path(repo: Path, php: str, date: str, commit: str) -> Path:
    """The commit's file in the current series, whatever day it was measured on."""
    folder = repo / "data" / php
    name = f"{commit}_s{SERIES}.json"
    return next(folder.glob(f"*_{name}"), folder / f"{date}_{name}")


def measured(night: dict) -> int:
    return len(night["cells"]) + len(control_cells_of(night))


def describe(text: str) -> dict:
    """What the image says about itself. Both versions become part of a file
    name, and the image can be any that was asked for."""
    php_version, version, valgrind, kernel, arch, cpu = (line.strip() for line in text.splitlines())
    version = version.removeprefix("oxphp ")
    if not re.fullmatch(r"\d+\.\d+\.[\w.+-]+", php_version) or not re.fullmatch(r"[\w.+-]+", version):
        raise ValueError("the image reports a malformed version")
    return {
        "version": version,
        "env": {
            "php_version": php_version,
            "valgrind": valgrind.removeprefix("valgrind-"),
            "kernel": kernel,
            "arch": arch,
            "cpu": cpu.split(":", 1)[-1].strip(),
        },
    }


def prepare(ref: str) -> tuple[str, dict]:
    """Pulls the image and adds the tools; returns the local tag and what is in it."""
    docker("pull", "-q", ref, timeout=900)
    pinned = docker("image", "inspect", "-f", "{{index .RepoDigests 0}}", ref).strip()
    digest = pinned.split("@", 1)[1]
    tag = f"perf-counts:local-{digest[7:19]}"
    docker("build", "-q", "--load", "--build-arg", f"IMAGE={pinned}", "-t", tag, str(HERE), timeout=900)
    text = docker(
        "run", "--rm", tag, "sh", "-c",
        "php -r 'echo PHP_VERSION, PHP_EOL;'; oxphp --version | head -1; valgrind --version; uname -r; uname -m;"
        " grep -m1 'model name' /proc/cpuinfo || echo unknown",
    )  # fmt: skip
    return tag, {**describe(text), "image": {"ref": ref, "digest": digest}}


def measure_control(ref: str) -> dict:
    """The control only tells whether the environment moved, so losing it must
    not lose the night."""
    try:
        tag, about = prepare(ref)
        done, failed = measure_all(tag, control_cells(), log=lambda line: print(f"control {line}"))
        return {**about, "cells": done, "failed": failed}
    except Exception as e:
        print(f"control failed: {type(e).__name__}")
        return {"cells": {}, "failed": {"image": f"{type(e).__name__}: {e}"}}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--image", required=True)
    parser.add_argument("--repo", required=True, type=Path, help="checkout of the history repository")
    parser.add_argument("--control", help="release image whose counts should not move")
    parser.add_argument("--force", action="store_true", help="measure a commit the series already has")
    parser.add_argument("--adhoc", action="store_true", help="store outside the series")
    parser.add_argument("--only", help="glob over cell names; needs --adhoc")
    args = parser.parse_args(argv)
    if args.only and not args.adhoc:
        parser.error("--only leaves cells out, so it needs --adhoc")

    # Into a CI log, print() would hold everything back until the end of the run.
    sys.stdout.reconfigure(line_buffering=True)
    now = datetime.now(timezone.utc)
    tag, about = prepare(args.image)
    php = ".".join(about["env"]["php_version"].split(".")[:2])
    commit = nightly_commit(about["version"])
    stored = None
    if args.adhoc:
        path = args.repo / "adhoc" / php / f"{now:%Y-%m-%dT%H%M%S}_{about['version']}.json"
    else:
        if not commit or not in_main(HERE, commit):
            print(f"PHP {php}: the image is not a nightly of main, nothing stored")
            return 1
        path = night_path(args.repo, php, f"{now:%Y-%m-%d}", commit)
        stored = json.loads(path.read_text()) if path.exists() else None
        if stored and not stored["failed"] and not args.force:
            print(f"PHP {php}: {commit} skipped, already in the series")
            return 0

    wanted = [c for c in cells() if fnmatch.fnmatch(c.id, args.only or "*")]
    done, failed = measure_all(tag, wanted)
    if not done:
        print(f"PHP {php}: no cell was measured, nothing stored")
        return 1
    night = {
        "schema": 1,
        "series": SERIES,
        "php": php,
        "date": path.name[:10],
        "commit": commit,
        **about,
        "cells": done,
        "failed": failed,
        "control": measure_control(args.control) if args.control else None,
    }
    if stored and measured(night) < measured(stored):
        print(f"PHP {php}: more cells failed than in the stored night, which is kept")
        return 0
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(night, indent=1, sort_keys=True) + "\n")
    print(f"PHP {php}: recorded")
    return 0


if __name__ == "__main__":
    sys.exit(main())
