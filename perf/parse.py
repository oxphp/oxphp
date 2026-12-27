"""Turns the output of callgrind, vgdb and strace into counts per thread role."""

from __future__ import annotations

import re
from collections import Counter, defaultdict
from collections.abc import Iterable


# A thread wakes the event loop by adding 1 to an eventfd (mio 1.2.0), and tokio
# skips it while the loop is already marked as woken (1.53.3, current-thread
# scheduler): how many there are depends on timing, unlike real writes.
WAKEUP = r'"\1\0\0\0\0\0\0\0", 8'


class UnknownThread(Exception):
    """Work done by a thread that cannot be put under a role."""


def scheduler_lwps(text: str) -> dict[int, int]:
    """Valgrind's thread number -> the kernel's, from `vgdb v.info scheduler`.
    The slot of a finished thread stays in the list with lwpid 0."""
    pairs = re.findall(r"^Thread (\d+): status = .*?\(lwpid ([1-9]\d*)\)", text, re.M)
    return {int(thread): int(lwp) for thread, lwp in pairs}


def comms(text: str) -> dict[int, str]:
    """Kernel thread id -> name, from lines of "<tid> <comm>"."""
    return {int(tid): name for tid, name in (line.split(" ", 1) for line in text.splitlines())}


def role(comm: str | None, main: bool) -> str:
    # With one tokio worker the main thread runs the event loop, and its name is
    # the process's: "oxphp", or "callgrind-…" under valgrind.
    if main or comm == "tokio-rt-worker":
        return "runtime"
    if comm and comm.startswith("php-worker-"):
        return "php"
    if comm and comm.startswith("async-worker-"):
        return "async"
    # The kernel cuts a thread name at 15 characters.
    if comm in ("oxphp-superviso", "tracing-appende"):
        return "other"
    raise UnknownThread(f"thread {comm!r} has no role")


def callgrind_roles(dumps: list[str], lwps: dict[int, int], names: dict[int, str]) -> dict[str, int]:
    """Instructions per role over the per-thread files of one dump."""
    total: Counter[str] = Counter()
    for dump in dumps:
        thread = int(re.search(r"^thread: (\d+)", dump, re.M)[1])
        count = int(re.search(r"^totals: (\d+)", dump, re.M)[1])
        if count:
            total[role(names.get(lwps.get(thread)), main=thread == 1)] += count
    return dict(total)


def strace_roles(lines: Iterable[str], names: dict[int, str]) -> dict[str, dict[str, int]]:
    """System calls per role and name. A call split by another thread's output
    ("<unfinished ...>" … "resumed>") is counted where it starts."""
    calls: defaultdict[int, Counter[str]] = defaultdict(Counter)
    names = dict(names)
    for line in lines:
        call = re.match(r"(\d+)\s+(\w+)\(", line)
        if not call:
            continue
        tid = int(call[1])
        calls[tid]["wakeup" if WAKEUP in line else call[2]] += 1
        named = re.search(r'\bprctl\(PR_SET_NAME, "([^"]+)"', line)
        if named:
            names[tid] = named[1]
    total: defaultdict[str, Counter[str]] = defaultdict(Counter)
    for tid, counts in calls.items():
        total[role(names.get(tid), main=tid == 1)].update(counts)
    return {name: dict(counts) for name, counts in total.items()}
