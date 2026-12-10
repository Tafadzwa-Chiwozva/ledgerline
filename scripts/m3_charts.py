#!/usr/bin/env python3
"""Draw the M3 feed charts from bench-results/m3-latency.csv. No third-party packages."""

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
    safe = (
        text.replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
    )
    return (
        f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" text-anchor="{anchor}" '
        f'fill="{fill}" font-family="ui-sans-serif, sans-serif">{safe}</text>'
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


def ns_label(value):
    if value < 1000:
        return f"{int(value)} ns"
    if value < 1_000_000:
        return f"{value / 1000:.1f} us"
    return f"{value / 1_000_000:.2f} ms"


def log_y(y, y_lo, y_hi, top, plot_h):
    y = min(max(y, y_lo), y_hi)
    return top + plot_h * (1 - (math.log10(y) - math.log10(y_lo)) / (math.log10(y_hi) - math.log10(y_lo)))


def wire_cdf(rows):
    pts = []
    samples = 0
    for row in rows:
        if row["metric"] != "wire_to_book_updates":
            continue
        samples = int(row["samples"])
        if samples <= 0:
            continue
        pts.append((int(row["upper_ns"]), int(row["cumulative"]) / samples))
    if len(pts) < 2:
        return None
    width, height = 760, 440
    left, right, top, bottom = 72, 24, 56, 48
    plot_w = width - left - right
    plot_h = height - top - bottom
    xs = [p[0] for p in pts if p[0] > 0]
    x_lo = 10 ** math.floor(math.log10(min(xs)))
    x_hi = 10 ** math.ceil(math.log10(max(xs)))
    if x_hi <= x_lo:
        x_hi = x_lo * 10

    def X(x):
        x = min(max(x, x_lo), x_hi)
        return left + plot_w * (math.log10(x) - math.log10(x_lo)) / (math.log10(x_hi) - math.log10(x_lo))

    def Y(q):
        return top + plot_h * (1 - q)

    body = []
    for q in (0, 0.5, 0.9, 0.99, 1.0):
        y = Y(q)
        body.append(f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e7e5e4"/>')
        body.append(svg_text(left - 8, y + 4, f"{q:.2f}", 11, "end", "#57534e"))
    tick = x_lo
    while tick <= x_hi * 1.001:
        x = X(tick)
        body.append(f'<line x1="{x:.1f}" y1="{top}" x2="{x:.1f}" y2="{top + plot_h}" stroke="#e7e5e4"/>')
        body.append(svg_text(x, height - bottom + 16, ns_label(tick), 11, "middle", "#57534e"))
        tick *= 10
    coords = " ".join(f"{X(max(x, x_lo)):.1f},{Y(q):.1f}" for x, q in pts)
    body.append(
        f'<polyline fill="none" stroke="#0f766e" stroke-width="2" '
        f'stroke-linejoin="round" stroke-linecap="round" points="{coords}"/>'
    )
    body.append(svg_text(left, 44, f"n={samples} applied updates", 12, "start", "#44403c"))
    return frame(
        "BTC-USD wire-to-book CDF (updates)",
        "Bucket upper bound (log scale)",
        "Cumulative fraction",
        "\n".join(body),
        width,
        height,
    )


def breakdown(summary):
    order = [
        ("queue_updates", "queue"),
        ("parse_updates", "parse"),
        ("apply_updates", "apply"),
        ("wire_to_book_updates", "wire"),
    ]
    by_name = {row["metric"]: row for row in summary}
    rows = [(label, by_name[key]) for key, label in order if key in by_name]
    if len(rows) < 4:
        return None
    width, height = 760, 440
    left, right, top, bottom = 72, 160, 56, 48
    plot_w = width - left - right
    plot_h = height - top - bottom
    values = []
    for _, row in rows:
        values.extend(int(row[col]) for col in ("p50_ns", "p99_ns"))
    positive = [v for v in values if v > 0]
    y_lo = 10 ** math.floor(math.log10(min(positive))) if positive else 1
    y_hi = 10 ** math.ceil(math.log10(max(positive))) if positive else 10
    if y_hi <= y_lo:
        y_hi = y_lo * 10
    body = []
    tick = y_lo
    while tick <= y_hi * 1.001:
        y = log_y(tick, y_lo, y_hi, top, plot_h)
        body.append(f'<line x1="{left}" y1="{y:.1f}" x2="{left + plot_w}" y2="{y:.1f}" stroke="#e7e5e4"/>')
        body.append(svg_text(left - 8, y + 4, ns_label(tick), 11, "end", "#57534e"))
        tick *= 10
    group_w = plot_w / len(rows)
    bar_w = group_w * 0.28
    colors = {"p50": "#0f766e", "p99": "#b45309"}
    for i, (label, row) in enumerate(rows):
        cx = left + group_w * i + group_w / 2
        for j, (col, name) in enumerate((("p50_ns", "p50"), ("p99_ns", "p99"))):
            val = max(int(row[col]), 1)
            y = log_y(val, y_lo, y_hi, top, plot_h)
            x = cx - bar_w - 4 + j * (bar_w + 8)
            body.append(
                f'<rect x="{x:.1f}" y="{y:.1f}" width="{bar_w:.1f}" height="{top + plot_h - y:.1f}" fill="{colors[name]}"/>'
            )
        body.append(svg_text(cx, height - bottom + 16, label, 12, "middle", "#44403c"))
    body.append(f'<rect x="{width - right + 16}" y="70" width="12" height="8" fill="#0f766e"/>')
    body.append(svg_text(width - right + 34, 78, "p50", 12))
    body.append(f'<rect x="{width - right + 16}" y="90" width="12" height="8" fill="#b45309"/>')
    body.append(svg_text(width - right + 34, 98, "p99", 12))
    n = by_name["wire_to_book_updates"]["samples"]
    body.append(svg_text(left, 44, f"n={n} applied updates. Percentile is the bucket upper edge.", 12, "start", "#44403c"))
    return frame(
        "BTC-USD update latency breakdown",
        "Stage",
        "Nanoseconds (log scale)",
        "\n".join(body),
        width,
        height,
    )


def main():
    summary_path = RESULTS / "m3-latency.csv"
    cdf_path = RESULTS / "m3-latency.csv.cdf.csv"
    if not summary_path.exists() or not cdf_path.exists():
        print("missing m3 latency CSVs", file=sys.stderr)
        return 1
    CHARTS.mkdir(parents=True, exist_ok=True)
    summary = read_csv(summary_path)
    cdf = read_csv(cdf_path)
    charts = {
        "m3-wire-cdf.svg": wire_cdf(cdf),
        "m3-breakdown.svg": breakdown(summary),
    }
    for name, svg in charts.items():
        if svg is None:
            print(f"could not draw {name}", file=sys.stderr)
            return 1
        (CHARTS / name).write_text(svg)
        print(CHARTS / name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
