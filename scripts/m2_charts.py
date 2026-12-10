#!/usr/bin/env python3
"""Draw the M2 charts from bench-results CSVs. No third-party packages."""

import csv
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RESULTS = ROOT / "bench-results"
CHARTS = ROOT / "docs" / "charts"


def read_csv(path):
    with path.open() as f:
        return list(csv.DictReader(f))


def svg_text(x, y, text, size=12, anchor="start", fill="#1c1917"):
    return (
        f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" text-anchor="{anchor}" '
        f'fill="{fill}" font-family="ui-sans-serif, sans-serif">{text}</text>'
    )


def polyline(points, color, width=2):
    coords = " ".join(f"{x:.1f},{y:.1f}" for x, y in points)
    return (
        f'<polyline fill="none" stroke="{color}" stroke-width="{width}" '
        f'stroke-linejoin="round" stroke-linecap="round" points="{coords}"/>'
    )


def frame(title, xlabel, ylabel, body, width=760, height=440):
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">
<rect width="100%" height="100%" fill="#fafaf9"/>
{svg_text(48, 28, title, 16)}
{body}
{svg_text(width / 2, height - 12, xlabel, 12, "middle", "#44403c")}
<text x="18" y="{height / 2:.0f}" font-size="12" fill="#44403c" font-family="ui-sans-serif, sans-serif" transform="rotate(-90 18,{height / 2:.0f})" text-anchor="middle">{ylabel}</text>
</svg>
'''


def nice_max(value):
    if value <= 0:
        return 1.0
    scale = 10 ** int(__import__("math").log10(value))
    for step in (1, 2, 2.5, 5, 10):
        if step * scale >= value:
            return step * scale
    return 10 * scale


def latency_vs_load(rows):
    # open-loop p99, one line per book/window
    series = {}
    for row in rows:
        if row["mode"] != "open":
            continue
        key = f"{row['book']} {row['window']}"
        series.setdefault(key, []).append(
            (float(row["offered_msgs_per_s"]) / 1e6, float(row["p99_ns"]))
        )
    colors = {
        "fast tight": "#0f766e",
        "fast wide": "#0369a1",
        "map tight": "#b45309",
        "map wide": "#9f1239",
    }
    width, height = 760, 440
    left, right, top, bottom = 72, 24, 48, 48
    plot_w, plot_h = width - left - right, height - top - bottom
    xmax = max(x for pts in series.values() for x, _ in pts)
    ymax = max(y for pts in series.values() for _, y in pts)
    y_hi = 10 ** math.ceil(math.log10(max(ymax, 10)))
    y_lo = 10.0
    body = []

    def X(x):
        return left + plot_w * (x / xmax)

    def Y(y):
        y = min(max(y, y_lo), y_hi)
        return top + plot_h * (1 - (math.log10(y) - math.log10(y_lo)) / (math.log10(y_hi) - math.log10(y_lo)))

    tick = y_lo
    while tick <= y_hi * 1.001:
        y = Y(tick)
        body.append(f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e7e5e4"/>')
        label = f"{int(tick)}" if tick < 1000 else f"{int(tick / 1000)} us" if tick < 1_000_000 else f"{int(tick / 1_000_000)} ms"
        body.append(svg_text(left - 8, y + 4, label, 11, "end", "#57534e"))
        tick *= 10
    for i in range(5):
        xv = xmax * i / 4
        x = X(xv)
        body.append(svg_text(x, height - bottom + 16, f"{xv:.0f}", 11, "middle", "#57534e"))
    legend_x = left
    for i, (key, pts) in enumerate(series.items()):
        pts = sorted(pts)
        body.append(polyline([(X(x), Y(y)) for x, y in pts], colors.get(key, "#444")))
        body.append(
            f'<rect x="{legend_x}" y="36" width="12" height="8" fill="{colors.get(key, "#444")}"/>'
        )
        body.append(svg_text(legend_x + 16, 44, key, 11))
        legend_x += 120
    return frame(
        "Open-loop p99 versus offered load",
        "Offered load (million messages / second)",
        "p99 ns",
        "\n".join(body),
        width,
        height,
    )


def percentile_plot(rows, offered):
    want = {"fast tight", "map tight"}
    metrics = [("p50_ns", "p50"), ("p99_ns", "p99"), ("p99_9_ns", "p99.9"),
               ("p99_99_ns", "p99.99"), ("max_ns", "max")]
    picked = {}
    for row in rows:
        if row["mode"] != "open" or row["window"] != "tight":
            continue
        if abs(float(row["offered_msgs_per_s"]) - offered) > 1:
            continue
        picked[row["book"]] = row
    if len(picked) < 2:
        return None
    width, height = 760, 440
    left, right, top, bottom = 72, 24, 56, 48
    plot_w = width - left - right
    plot_h = height - top - bottom
    ymax = max(float(picked[b][col]) for b in picked for col, _ in metrics)
    y_hi = 10 ** math.ceil(math.log10(max(ymax, 10)))
    y_lo = 10.0
    body = []

    def Y(y):
        y = min(max(y, y_lo), y_hi)
        return top + plot_h * (1 - (math.log10(y) - math.log10(y_lo)) / (math.log10(y_hi) - math.log10(y_lo)))

    tick = y_lo
    while tick <= y_hi * 1.001:
        y = Y(tick)
        body.append(f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e7e5e4"/>')
        label = f"{tick:.0f}" if tick < 1000 else f"{int(tick / 1000)} us" if tick < 1_000_000 else f"{int(tick / 1_000_000)} ms"
        body.append(svg_text(left - 8, y + 4, label, 11, "end", "#57534e"))
        tick *= 10
    n = len(metrics)
    gap = plot_w / n
    colors = {"fast": "#0f766e", "map": "#b45309"}
    for i, (col, label) in enumerate(metrics):
        cx = left + gap * i + gap / 2
        for j, book in enumerate(("fast", "map")):
            val = float(picked[book][col])
            bw = 22
            x = cx - bw + j * (bw + 4)
            y = Y(val)
            h = (top + plot_h) - y
            body.append(
                f'<rect x="{x:.1f}" y="{y:.1f}" width="{bw}" height="{h:.1f}" fill="{colors[book]}"/>'
            )
        body.append(svg_text(cx, height - bottom + 16, label, 11, "middle", "#57534e"))
    body.append(f'<rect x="{left}" y="36" width="12" height="8" fill="#0f766e"/>')
    body.append(svg_text(left + 16, 44, "fast book", 11))
    body.append(f'<rect x="{left + 110}" y="36" width="12" height="8" fill="#b45309"/>')
    body.append(svg_text(left + 126, 44, "std::map book", 11))
    millions = offered / 1e6
    return frame(
        f"Latency percentiles at {millions:.0f}M msgs/s offered, tight window",
        "Percentile",
        "nanoseconds",
        "\n".join(body),
        width,
        height,
    )


def cdf_plot(rows):
    # one curve per book at the lowest offered rate present for both, tight window
    series = {}
    for row in rows:
        if row["window"] != "tight":
            continue
        key = (row["book"], float(row["offered_msgs_per_s"]))
        series.setdefault(key, []).append((float(row["cdf"]), float(row["latency_ns"])))
    books = {b for b, _ in series}
    if "fast" not in books or "map" not in books:
        return None
    rates = sorted({r for b, r in series if b == "fast"} & {r for b, r in series if b == "map"})
    if not rates:
        return None
    # Prefer a mid load if present, else the first.
    rate = rates[len(rates) // 3]
    width, height = 760, 440
    left, right, top, bottom = 64, 24, 48, 48
    plot_w, plot_h = width - left - right, height - top - bottom
    curves = {}
    for book in ("fast", "map"):
        pts = sorted(series[(book, rate)])
        curves[book] = pts
    ymax = max(y for pts in curves.values() for p, y in pts if p <= 0.999)
    y_hi = 10 ** math.ceil(math.log10(max(ymax, 10)))
    y_lo = 10.0
    body = []

    def X(p):
        return left + plot_w * p

    def Y(y):
        y = min(max(y, y_lo), y_hi)
        return top + plot_h * (1 - (math.log10(y) - math.log10(y_lo)) / (math.log10(y_hi) - math.log10(y_lo)))

    tick = y_lo
    while tick <= y_hi * 1.001:
        y = Y(tick)
        body.append(f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e7e5e4"/>')
        label = f"{int(tick)}" if tick < 1000 else f"{int(tick / 1000)} us" if tick < 1_000_000 else f"{int(tick / 1_000_000)} ms"
        body.append(svg_text(left - 8, y + 4, label, 11, "end", "#57534e"))
        tick *= 10
    for p, label in ((0.5, "p50"), (0.9, "p90"), (0.99, "p99")):
        body.append(svg_text(X(p), height - bottom + 16, label, 11, "middle", "#57534e"))
    colors = {"fast": "#0f766e", "map": "#b45309"}
    for book, pts in curves.items():
        # Draw up to p99.9 so the max outlier does not flatten the curve.
        drawn = [(X(p), Y(y)) for p, y in pts if p <= 0.999]
        if drawn:
            body.append(polyline(drawn, colors[book]))
    body.append(f'<rect x="{left}" y="36" width="12" height="8" fill="#0f766e"/>')
    body.append(svg_text(left + 16, 44, "fast book", 11))
    body.append(f'<rect x="{left + 110}" y="36" width="12" height="8" fill="#b45309"/>')
    body.append(svg_text(left + 126, 44, "std::map book", 11))
    millions = rate / 1e6
    return frame(
        f"Latency CDF up to p99.9, tight window, {millions:.1f}M msgs/s offered",
        "Cumulative probability",
        "nanoseconds",
        "\n".join(body),
        width,
        height,
    )


def harness_bars(rows):
    from statistics import median

    groups = {}
    for row in rows:
        groups.setdefault((row["window"], row["scenario"]), []).append(float(row["throughput_mmsgs"]))
    scenarios = ["static", "normal", "swing-25", "swing-40", "flash-crash"]
    windows = [w for w in ("wide", "tight") if any(k[0] == w for k in groups)]
    if not windows:
        return None
    width, height = 760, 440
    left, right, top, bottom = 64, 24, 56, 64
    plot_w, plot_h = width - left - right, height - top - bottom
    ymax = nice_max(max(median(v) for v in groups.values()))
    body = []

    def Y(y):
        return top + plot_h * (1 - y / ymax)

    for i in range(5):
        yv = ymax * i / 4
        y = Y(yv)
        body.append(f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e7e5e4"/>')
        body.append(svg_text(left - 8, y + 4, f"{yv:.0f}", 11, "end", "#57534e"))
    colors = {"wide": "#0369a1", "tight": "#0f766e"}
    n = len(scenarios)
    gap = plot_w / n
    bw = 18
    for i, scen in enumerate(scenarios):
        cx = left + gap * i + gap / 2
        for j, window in enumerate(windows):
            vals = groups.get((window, scen))
            if not vals:
                continue
            val = median(vals)
            x = cx - (len(windows) * (bw + 4)) / 2 + j * (bw + 4)
            y = Y(val)
            h = top + plot_h - y
            body.append(f'<rect x="{x:.1f}" y="{y:.1f}" width="{bw}" height="{h:.1f}" fill="{colors[window]}"/>')
        body.append(svg_text(cx, height - bottom + 18, scen, 11, "middle", "#57534e"))
    lx = left
    for window in windows:
        body.append(f'<rect x="{lx}" y="36" width="12" height="8" fill="{colors[window]}"/>')
        body.append(svg_text(lx + 16, 44, f"{window} window", 11))
        lx += 140
    return frame(
        "Harness throughput, median of 10, seed 23",
        "Scenario",
        "million messages / second",
        "\n".join(body),
        width,
        height,
    )


def main():
    CHARTS.mkdir(parents=True, exist_ok=True)
    latency_path = RESULTS / "open_loop.csv"
    if latency_path.exists():
        rows = read_csv(latency_path)
        (CHARTS / "latency_vs_load.svg").write_text(latency_vs_load(rows))
        # Percentile chart at 2M offered if that row exists, else the first rate.
        offered = 2_000_000
        if not any(abs(float(r["offered_msgs_per_s"]) - offered) < 1 for r in rows):
            offered = float(rows[1]["offered_msgs_per_s"]) if len(rows) > 1 else offered
        chart = percentile_plot(rows, offered)
        if chart:
            (CHARTS / "latency_percentiles.svg").write_text(chart)
    cdf_path = RESULTS / "open_loop_cdf.csv"
    if cdf_path.exists():
        chart = cdf_plot(read_csv(cdf_path))
        if chart:
            (CHARTS / "latency_cdf.svg").write_text(chart)
    harness_path = RESULTS / "harness_throughput.csv"
    if harness_path.exists():
        chart = harness_bars(read_csv(harness_path))
        if chart:
            (CHARTS / "harness_throughput.svg").write_text(chart)
    print(f"wrote charts under {CHARTS}")


if __name__ == "__main__":
    sys.exit(main())
