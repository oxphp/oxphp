"""One OxPHP container per measurement, driven from outside through docker."""

from __future__ import annotations

import subprocess
import time
import uuid
from collections import Counter

from perf.matrix import CALLGRIND, HERE, LOADS, SERVER_ENV, STRACE, WORKER_ENV, Cell
from perf.parse import callgrind_roles, comms, scheduler_lwps, strace_roles

URL = "http://127.0.0.1:8080"
# A server that accepts and never answers has to fail its cell soon: half the
# matrix may hang the same way, and the job has 90 minutes for all of it.
READY_SECONDS = 60
FIRST_ANSWER_SECONDS = 10
ANSWER_SECONDS = 30


class BadResponse(Exception):
    """A request was refused, failed, or answered with something else."""


class CommandFailed(Exception):
    pass


def docker(*args: str, timeout: int = 300) -> str:
    done = subprocess.run(["docker", *args], capture_output=True, text=True, errors="replace", timeout=timeout)
    if done.returncode:
        raise CommandFailed(f"docker {args[0]} exited {done.returncode}: {done.stderr.strip()[-500:]}")
    return done.stdout


def check_responses(output: str, count: int, length: int) -> None:
    """`output` has "<status> <body length>" per request. A cheap error page in
    the middle of a run would otherwise pass for a faster server."""
    seen = Counter(output.splitlines())
    if seen != {f"200 {length}": count}:
        raise BadResponse(f"expected {count} x '200 {length}', got {dict(seen)}")


class Server:
    def __init__(self, image: str, cell: Cell, tool: str):
        self.image, self.cell, self.tool = image, cell, tool
        self.name = f"perf-counts-{uuid.uuid4().hex[:12]}"
        self.dumps = 0
        self.names: dict[int, str] = {}
        self.lwps: dict[int, int] = {}

    def __enter__(self) -> Server:
        load = LOADS.get(self.cell.scenario)
        env = {**SERVER_ENV, "ASYNC_WORKERS": str(load.async_workers if load else 1)}
        if self.cell.mode == "worker":
            env |= WORKER_ENV
        try:
            docker(
                "run", "-d", "--name", self.name,
                "--cap-add", "SYS_PTRACE", "--security-opt", "seccomp=unconfined",
                *(arg for key, value in env.items() for arg in ("-e", f"{key}={value}")),
                "-v", f"{HERE}/www:/srv:ro",
                "-v", f"{HERE}/ini/{self.cell.jit}.ini:/usr/local/etc/php/conf.d/zz-perf.ini:ro",
                self.image,
                *(CALLGRIND if self.tool == "callgrind" else []), "oxphp", "serve", "--user=root",
            )  # fmt: skip
            self._wait_until_ready()
        except BaseException:
            self._remove()
            raise
        return self

    def __exit__(self, *exc) -> None:
        self._remove()

    def _remove(self) -> None:
        subprocess.run(["docker", "rm", "-f", self.name], capture_output=True)

    def _wait_until_ready(self) -> None:
        deadline = time.monotonic() + READY_SECONDS
        while time.monotonic() < deadline:
            try:
                answer = self._curl("hello", "", FIRST_ANSWER_SECONDS)
                return check_responses(answer, 1, len(LOADS["hello"].body))
            except (CommandFailed, BadResponse):
                time.sleep(0.2)
        # `docker logs` keeps the container's two streams apart, and either can
        # hold the reason.
        logs = subprocess.run(
            ["docker", "logs", "--tail", "20", self.name],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=60,
        ).stdout  # fmt: skip
        raise CommandFailed(f"server did not start: {logs}")

    def _curl(self, name: str, query: str, seconds: int) -> str:
        # --max-time is per request, so a run also has to end at the first failed one.
        limits = ("--max-time", str(seconds), "--fail-early")
        wanted = r"%{http_code} %{size_download}\n"
        url = f"{URL}/{name}.php{query}"
        return docker("exec", self.name, "curl", "-s", *limits, "-o", "/dev/null", "-w", wanted, url)

    def sh(self, command: str) -> str:
        return docker("exec", self.name, "sh", "-c", command)

    def get(self, name: str) -> str:
        return docker("exec", self.name, "curl", "-sf", "--max-time", str(ANSWER_SECONDS), f"{URL}/{name}.php")

    def load(self, name: str, first: int, last: int) -> None:
        """Sequential requests over one keep-alive connection."""
        answers = self._curl(name, f"?[{first}-{last}]", ANSWER_SECONDS)
        check_responses(answers, last - first + 1, len(LOADS[name].body))

    def rss_kb(self) -> int:
        return int(self.sh(r"sed -n 's/^VmRSS:[^0-9]*\([0-9]*\).*/\1/p' /proc/1/status"))

    def start_counting(self) -> None:
        self._threads()
        if self.tool == "callgrind":
            self.sh("callgrind_control -i on")
            return
        docker("exec", "-d", self.name, *STRACE)
        # Every thread has to be traced before the first counted request.
        self.sh(
            "for i in $(seq 100); do"
            " grep -q '^TracerPid:[^0-9]*0$' /proc/1/task/*/status || exit 0; sleep 0.1;"
            " done; echo 'strace did not attach' >&2; exit 1"
        )

    def window(self) -> dict[str, int]:
        """Instructions per role since the last window; a dump zeroes the counters."""
        self.sh("callgrind_control -d")
        self.dumps += 1
        self._threads()
        dumps = self.sh(
            f"for f in /tmp/cg.1.{self.dumps}-*; do grep -E '^(thread|totals): ' $f; echo --; done"
        ).split("--\n")
        return callgrind_roles([d for d in dumps if d.strip()], self.lwps, self.names)

    def stop_counting(self) -> dict:
        if self.tool == "callgrind":
            counts = self.window()
            self.sh("callgrind_control -i off")
            return counts
        self._threads()
        self.sh("pkill -INT strace; while pgrep strace >/dev/null; do sleep 0.1; done")
        return strace_roles(self.sh("cat /tmp/strace.log").splitlines(), self.names)

    def _threads(self) -> None:
        """Adds the threads alive now: one seen before the count can be gone
        after it (tokio's blocking pool), and the other way round."""
        listing = 'for t in /proc/1/task/*; do c=$(cat $t/comm 2>/dev/null) && echo "${t##*/} $c"; done; true'
        self.names = {**self.names, **comms(self.sh(listing))}
        if self.tool == "callgrind":
            self.lwps = {**self.lwps, **scheduler_lwps(self.sh("vgdb v.info scheduler 2>/dev/null"))}
