#!/usr/bin/env python3
"""Draw the M4 latency sweep from bench-results/m4-latency-sweep.csv."""

import csv
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RESULTS = ROOT / "bench-results"
CHARTS = ROOT / "docs" / "charts"


def read_csv(path):
    with path.open() as handle:
        return list(csv.DictReader(handle))


def svg_text(x, y, text, size=12, anchor="start", fill="#1c1917"):
    safe = text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    return (
        f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" text-anchor="{anchor}" '
        f'fill="{fill}" font-family="ui-sans-serif, sans-serif">{safe}</text>'
    )


def latency_label(ns):
    ns = int(ns)
    if ns == 0:
        return "0"
    if ns < 1_000_000:
        return f"{ns / 1_000:.0f} µs"
    if ns < 1_000_000_000:
        return f"{ns / 1_000_000:.0f} ms"
    return f"{ns / 1_000_000_000:.0f} s"


def money(atoms):
    return int(atoms) / 100_000_000.0


def sweep(rows):
    pts = [(int(row["latency_ns"]), money(row["pnl_atoms"])) for row in rows]
    if not pts:
        return None
    width, height = 760, 460
    left, right, top, bottom = 72, 24, 64, 72
    plot_w = width - left - right
    plot_h = height - top - bottom
    values = [p[1] for p in pts]
    y_lo = min(min(values) * 1.15, -0.5)
    y_hi = max(0.4, max(values) * 0.1)
    if y_hi <= y_lo:
        y_hi = y_lo + 1

    def Y(value):
        return top + plot_h * (1 - (value - y_lo) / (y_hi - y_lo))

    zero = Y(0)
    slot = plot_w / len(pts)
    bar_w = slot * 0.56
    parts = [
        f'<rect width="100%" height="100%" fill="#fafaf9"/>',
        svg_text(left, 28, "Out-of-sample PnL against simulated latency", 16),
        svg_text(left, 48, "BTC-USD, threshold frozen on the first half. 10 ms is the pre-specified row.", 12, "start", "#57534e"),
        f'<line x1="{left}" y1="{zero:.1f}" x2="{width - right}" y2="{zero:.1f}" stroke="#a8a29e" stroke-width="1"/>',
        svg_text(left - 8, zero + 4, "0", 11, "end", "#57534e"),
    ]
    for tick in range(4):
        value = y_lo + (y_hi - y_lo) * tick / 3
        y = Y(value)
        parts.append(
            f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e7e5e4" stroke-width="1"/>'
        )
        parts.append(svg_text(left - 8, y + 4, f"{value:.1f}", 11, "end", "#57534e"))
    for i, (latency, pnl) in enumerate(pts):
        cx = left + slot * i + slot / 2
        y = Y(pnl)
        color = "#9f1239" if latency == 10_000_000 else "#be123c"
        top_y = min(y, zero)
        height_px = abs(zero - y)
        parts.append(
            f'<rect x="{cx - bar_w / 2:.1f}" y="{top_y:.1f}" width="{bar_w:.1f}" '
            f'height="{max(height_px, 1):.1f}" fill="{color}"/>'
        )
        label_y = y + 14 if pnl < 0 else y - 6
        parts.append(svg_text(cx, label_y, f"{pnl:.2f}", 11, "middle", "#1c1917"))
        parts.append(svg_text(cx, height - 36, latency_label(latency), 12, "middle"))
    parts.append(svg_text(width / 2, height - 16, "Simulated one-way order delay", 12, "middle", "#44403c"))
    parts.append(
        f'<text x="18" y="{height / 2:.0f}" font-size="12" fill="#44403c" '
        f'font-family="ui-sans-serif, sans-serif" transform="rotate(-90 18,{height / 2:.0f})" '
        f'text-anchor="middle">Held-out PnL (USD)</text>'
    )
    body = "\n".join(parts)
    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}">\n{body}\n</svg>\n'
    )


def main():
    rows = read_csv(RESULTS / "m4-latency-sweep.csv")
    chart = sweep(rows)
    if chart is None:
        raise SystemExit("no sweep rows")
    CHARTS.mkdir(parents=True, exist_ok=True)
    (CHARTS / "m4-latency-sweep.svg").write_text(chart)


if __name__ == "__main__":
    main()
