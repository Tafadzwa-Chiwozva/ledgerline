#!/usr/bin/env python3
"""Draw the M5 fee sweep from bench-results/m5-fee-sweep.csv."""

import csv
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RESULTS = ROOT / "bench-results"
CHARTS = ROOT / "docs" / "charts"


def svg_text(x, y, text, size=12, anchor="start", fill="#1c1917"):
    safe = text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    return (
        f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" text-anchor="{anchor}" '
        f'fill="{fill}" font-family="ui-sans-serif, sans-serif">{safe}</text>'
    )


def main():
    rows = list(csv.DictReader((RESULTS / "m5-fee-sweep.csv").open()))
    if not rows:
        raise SystemExit("no fee rows")
    values = [int(row["pnl_atoms"]) / 100_000_000.0 for row in rows]
    width, height = 980, 480
    left, right, top, bottom = 72, 20, 64, 88
    plot_w = width - left - right
    plot_h = height - top - bottom
    y_lo = min(min(values) * 1.12, -0.5)
    y_hi = max(0.5, max(values) * 1.15 if max(values) > 0 else 0.5)
    if y_hi <= y_lo:
        y_hi = y_lo + 1

    def Y(value):
        return top + plot_h * (1 - (value - y_lo) / (y_hi - y_lo))

    zero = Y(0)
    slot = plot_w / len(rows)
    bar_w = slot * 0.62
    parts = [
        '<rect width="100%" height="100%" fill="#fafaf9"/>',
        svg_text(left, 28, "Held-out PnL against the published Coinbase spot fee ladder", 16),
        svg_text(left, 48, "Threshold frozen on the train half at the Intro tier. Not retuned.", 12, "start", "#57534e"),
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
    for i, (row, pnl) in enumerate(zip(rows, values)):
        cx = left + slot * i + slot / 2
        y = Y(pnl)
        color = "#9f1239" if pnl < 0 else "#047857"
        top_y = min(y, zero)
        parts.append(
            f'<rect x="{cx - bar_w / 2:.1f}" y="{top_y:.1f}" width="{bar_w:.1f}" '
            f'height="{max(abs(zero - y), 1):.1f}" fill="{color}"/>'
        )
        label_y = y + 14 if pnl < 0 else y - 8
        parts.append(svg_text(cx, label_y, f"{pnl:.2f}", 10, "middle"))
        parts.append(
            f'<text x="{cx:.1f}" y="{height - 64:.1f}" font-size="11" fill="#1c1917" '
            f'font-family="ui-sans-serif, sans-serif" text-anchor="end" '
            f'transform="rotate(-40 {cx:.1f},{height - 64:.1f})">{row["name"]}</text>'
        )
    parts.append(svg_text(width / 2, height - 14, "Spot fee tier, dearest first, then a zero-fee row", 12, "middle", "#44403c"))
    parts.append(
        f'<text x="18" y="{height / 2:.0f}" font-size="12" fill="#44403c" '
        f'font-family="ui-sans-serif, sans-serif" transform="rotate(-90 18,{height / 2:.0f})" '
        f'text-anchor="middle">Held-out PnL (USD)</text>'
    )
    body = "\n".join(parts)
    CHARTS.mkdir(parents=True, exist_ok=True)
    (CHARTS / "m5-fee-breakeven.svg").write_text(
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}">\n{body}\n</svg>\n'
    )


if __name__ == "__main__":
    main()
