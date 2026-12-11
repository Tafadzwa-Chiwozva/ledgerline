#!/usr/bin/env python3
"""Bar chart of worst-case harness throughput from a v2 head-to-head CSV.

The CSV columns are engine, scenario, rep, throughput (M msgs/s). Worst case
is the lowest scenario median. This is the machine the CSV was measured on,
not the published Graviton 4 table.
"""

import csv
import statistics
import sys
from collections import defaultdict
from pathlib import Path


def load(path):
    by = defaultdict(lambda: defaultdict(list))
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            if not row["throughput"]:
                continue
            by[row["engine"]][row["scenario"]].append(float(row["throughput"]))
    return by


def worst(scenarios):
    medians = {name: statistics.median(vals) for name, vals in scenarios.items() if vals}
    if not medians:
        return None, {}
    name = min(medians, key=medians.get)
    return name, medians


def svg(ranked, hardware, title):
    width, height = 900, 440
    left, right, top, bottom = 176, 150, 64, 36
    plot_w = width - left - right
    plot_h = height - top - bottom
    peak = max(v for _, v, _ in ranked) * 1.18
    colors = {
        "ledgerline-v2": "#0f766e",
        "ledgerline-v2-pgo": "#115e59",
        "ledgerline-v1": "#0369a1",
        "map-book": "#b45309",
    }
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">',
        '<rect width="100%" height="100%" fill="#fafaf9"/>',
        '<text x="48" y="28" font-size="16" fill="#1c1917" font-family="ui-sans-serif, sans-serif">'
        f"{title}</text>",
        f'<text x="48" y="46" font-size="11" fill="#57534e" font-family="ui-sans-serif, sans-serif">{hardware}</text>',
    ]
    n = max(len(ranked), 1)
    gap = 10
    bar_h = min(28, (plot_h - gap * (n - 1)) / n)
    for i, (name, value, scenario) in enumerate(ranked):
        y = top + i * (bar_h + gap)
        w = plot_w * (value / peak)
        color = colors.get(name, "#44403c")
        parts.append(
            f'<rect x="{left}" y="{y:.1f}" width="{w:.1f}" height="{bar_h:.1f}" fill="{color}"/>'
        )
        parts.append(
            f'<text x="{left - 8}" y="{y + bar_h * 0.68:.1f}" font-size="12" text-anchor="end" '
            f'fill="#1c1917" font-family="ui-sans-serif, sans-serif">{name}</text>'
        )
        parts.append(
            f'<text x="{left + w + 6:.1f}" y="{y + bar_h * 0.68:.1f}" font-size="12" '
            f'fill="#1c1917" font-family="ui-sans-serif, sans-serif">{value:.2f}  ({scenario})</text>'
        )
    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def main():
    src = Path(sys.argv[1])
    dest = Path(sys.argv[2])
    hardware = sys.argv[3] if len(sys.argv) > 3 else "x86_64 KVM, not Graviton 4"
    title = sys.argv[4] if len(sys.argv) > 4 else "Worst-case harness throughput, this machine"
    by = load(src)
    ranked = []
    for engine, scenarios in by.items():
        scenario, medians = worst(scenarios)
        if scenario is None:
            continue
        ranked.append((engine, medians[scenario], scenario))
    ranked.sort(key=lambda item: item[1], reverse=True)
    dest.write_text(svg(ranked, hardware, title))
    for name, value, scenario in ranked:
        print(f"{name}\t{value:.4f}\t{scenario}")


if __name__ == "__main__":
    main()
