"""The report's charts: static SVG, one panel per mode, one line per JIT setting."""

from __future__ import annotations

from collections.abc import Callable
from html import escape
from pathlib import Path

from perf.compare import WAITS, control_moved
from perf.matrix import JITS, LOADS, MODES

NIGHTS = 90
WIDTH, HEIGHT = 880, 270
PANEL_WIDTH, PLOT_TOP, PLOT_BOTTOM = 348, 94, 234
PANEL_X = (64, 512)

# A viewer's theme reaches an <img> only as prefers-color-scheme.
STYLE = """
svg { --surface: #ffffff; --ink: #191919; --muted: #666666; --grid: #e4e4e4;
      --s0: #257de0; --s1: #f47230; --s2: #00b894; }
@media (prefers-color-scheme: dark) {
  svg { --surface: #191919; --ink: #efefef; --muted: #9c9c9c; --grid: #383838;
        --s0: #338ced; --s1: #e76624; --s2: #00a888; }
}
text { font: 12px system-ui, -apple-system, "Segoe UI", sans-serif; fill: var(--muted); }
.title { font-size: 14px; font-weight: 600; fill: var(--ink); }
.panel { fill: var(--ink); }
.grid { stroke: var(--grid); }
.env-change, .env-key { stroke: var(--muted); stroke-width: 1.5; stroke-dasharray: 6 4; }
.line { fill: none; stroke-width: 2; stroke-linejoin: round; stroke-linecap: round; }
.dot { stroke: var(--surface); stroke-width: 2; }
.l0 { stroke: var(--s0); } .l1 { stroke: var(--s1); } .l2 { stroke: var(--s2); }
.f0 { fill: var(--s0); } .f1 { fill: var(--s1); } .f2 { fill: var(--s2); }
"""

Series = dict[str, list]


def indexed(values: list[float | None]) -> list[float | None]:
    """Percent off the first value. The settings differ threefold in absolute
    terms, and a 0.5% shift is invisible on a scale that fits them all."""
    base = next((v for v in values if v), None)
    return [None if v is None or base is None else (v - base) / base * 100 for v in values]


def percent(value: float) -> str:
    return f"{round(value, 1) + 0.0:+.1f}%"  # + 0.0 turns -0.0 into 0.0


def nice_step(span: float) -> float:
    step = 10.0 ** -3
    while True:
        for factor in (1, 2, 5):
            if span / (step * factor) <= 4:
                return step * factor
        step *= 10


def segments(points: list[tuple[float, float] | None]) -> list[list[tuple[float, float]]]:
    runs: list[list[tuple[float, float]]] = [[]]
    for point in points:
        if point is None:
            runs.append([])
        else:
            runs[-1].append(point)
    return [run for run in runs if run]


def line_chart(
    title: str,
    dates: list[str],
    panels: dict[str, Series],
    marks: set[int],
    index: bool = True,
    least_span: float = 1.0,
    fmt: Callable[[float], str] = percent,
) -> str:
    """`marks` are the positions where the environment changed. `least_span` is
    how far the axis reaches at least, each way: noise should look like noise."""
    shown = {p: {n: indexed(v) if index else v for n, v in series.items()} for p, series in panels.items()}
    known = [v for series in shown.values() for values in series.values() for v in values if v is not None]
    low, high = min([-least_span, *known]), max([least_span, *known])
    step = nice_step(high - low)
    ticks = [i * step for i in range(int(low // step), int(-(-high // step)) + 1)]
    low, high = ticks[0], ticks[-1]

    def y(value: float) -> float:
        return round(PLOT_BOTTOM - (value - low) / (high - low) * (PLOT_BOTTOM - PLOT_TOP), 1)

    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} {HEIGHT}" role="img">',
        f"<title>{escape(title)}</title><style>{STYLE}</style>",
        f'<rect width="{WIDTH}" height="{HEIGHT}" fill="var(--surface)"/>',
        f'<text class="title" x="12" y="22">{escape(title)}</text>',
    ]
    if marks:
        out.append(
            f'<line class="env-key" x1="{WIDTH - 172}" x2="{WIDTH - 148}" y1="18" y2="18"/>'
            f'<text x="{WIDTH - 140}" y="22">environment changed</text>'
        )
    for left, (panel, series) in zip(PANEL_X, shown.items()):
        right = left + PANEL_WIDTH

        def x(i: int) -> float:
            return round(left + PANEL_WIDTH * (i / (len(dates) - 1) if len(dates) > 1 else 0.5), 1)

        out.append(f'<text class="panel" x="{left}" y="50">{escape(panel)}</text>')
        for tick in ticks:
            out.append(f'<line class="grid" x1="{left}" x2="{right}" y1="{y(tick)}" y2="{y(tick)}"/>')
            out.append(f'<text x="{left - 6}" y="{y(tick) + 4}" text-anchor="end">{fmt(tick)}</text>')
        out.append(f'<text x="{left}" y="{PLOT_BOTTOM + 22}">{escape(dates[0])}</text>')
        if len(dates) > 1:
            out.append(f'<text x="{right}" y="{PLOT_BOTTOM + 22}" text-anchor="end">{escape(dates[-1])}</text>')
        for i in sorted(marks):
            out.append(f'<line class="env-change" x1="{x(i)}" x2="{x(i)}" y1="{PLOT_TOP}" y2="{PLOT_BOTTOM}"/>')
        for n, (name, values) in enumerate(series.items()):
            points = [None if v is None else (x(i), y(v)) for i, v in enumerate(values)]
            runs = segments(points)
            for run in runs:
                if len(run) > 1:
                    path = "M" + "L".join(f"{px} {py}" for px, py in run)
                    out.append(f'<path class="line l{n}" d="{path}"/>')
            for px, py in [run[0] for run in runs[:-1] if len(run) == 1] + [run[-1] for run in runs[-1:]]:
                out.append(f'<circle class="dot f{n}" cx="{px}" cy="{py}" r="4"/>')
            # The legend carries each line's last value: lines that lie on top
            # of each other leave no room for labels at their ends.
            last = next((fmt(v) for v in reversed(values) if v is not None), "no data")
            key = left + n * 122
            out.append(f'<rect class="f{n}" x="{key}" y="61" width="10" height="10" rx="2"/>')
            out.append(f'<text x="{key + 14}" y="70">{escape(name)} {last}</text>')
    return "\n".join([*out, "</svg>", ""])


def ir(role: str) -> Callable[[dict], float]:
    return lambda cell: cell["ir"].get(role, 0) / cell["requests"]


def php_syscalls(cell: dict) -> float:
    calls = cell["syscalls"].get("php", {})
    return sum(n for name, n in calls.items() if name not in WAITS) / cell["requests"]


# file name -> (title, kind of cell, scenario, value)
CHARTS = {
    **{f"{s}-ir": (f"{s}: PHP thread, instructions per request", "counts", s, ir("php")) for s in LOADS},
    **{f"{s}-syscalls": (f"{s}: PHP thread, system calls per request", "counts", s, php_syscalls) for s in LOADS},
    "async-pool-ir": ("async: pool thread, instructions per request", "counts", "async", ir("async")),
    "long-memory": ("long run: PHP heap growth, bytes per 1000 requests", "long", "long", lambda c: c["mem_used_slope"]),
}


def write_charts(history: dict[str, list[dict]], repo: Path) -> list[Path]:
    written = []
    for php, nights in history.items():
        nights = nights[-NIGHTS:]
        dates = [n["date"] for n in nights]
        marks = {i for i in range(1, len(nights)) if control_moved(nights[i - 1], nights[i])}
        folder = repo / "charts" / php
        folder.mkdir(parents=True, exist_ok=True)
        for name, (title, kind, scenario, value) in CHARTS.items():
            panels = {
                mode: {
                    jit: [
                        value(n["cells"][cell]) if cell in n["cells"] else None
                        for n in nights
                        for cell in (f"{kind}/{mode}/{jit}/{scenario}",)
                    ]
                    for jit in JITS
                }
                for mode in MODES
            }
            absolute = {"index": False, "least_span": 1024.0, "fmt": "{:+,.0f}".format} if kind == "long" else {}
            path = folder / f"{name}.svg"
            path.write_text(line_chart(f"PHP {php} · {title}", dates, panels, marks, **absolute))
            written.append(path)
    return written
