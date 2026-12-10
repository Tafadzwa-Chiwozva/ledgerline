#!/usr/bin/env python3
"""Fold a `perf script` dump into an SVG flamegraph. No third-party code."""

import sys
from collections import Counter
from pathlib import Path


def fold(script_text):
    stacks = Counter()
    current = []
    for line in script_text.splitlines():
        if not line.strip():
            if current:
                stacks[tuple(reversed(current))] += 1
                current = []
            continue
        if line[:1].isspace():
            name = line.strip()
            if " " in name:
                name = name.split(" ", 1)[1]
            name = name.split(" (")[0]
            current.append(name[:72] or "?")
        else:
            if current:
                stacks[tuple(reversed(current))] += 1
                current = []
    if current:
        stacks[tuple(reversed(current))] += 1
    return stacks


class Node:
    def __init__(self):
        self.children = {}
        self.self_count = 0
        self.total = 0

    def add(self, stack, count):
        self.total += count
        node = self
        for frame in stack:
            node = node.children.setdefault(frame, Node())
            node.total += count
        node.self_count += count


def render(stacks, title):
    root = Node()
    for stack, count in stacks.items():
        root.add(stack, count)
    total = root.total or 1
    width = 1000
    row_h = 16
    depth = 1

    def measure(node, d):
        nonlocal depth
        depth = max(depth, d)
        for child in node.children.values():
            measure(child, d + 1)

    measure(root, 1)
    height = 36 + depth * row_h + 16
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">',
        '<rect width="100%" height="100%" fill="#fafaf9"/>',
        f'<text x="12" y="20" font-size="14" font-family="ui-sans-serif, sans-serif" fill="#1c1917">{title}</text>',
    ]
    usable = width - 16

    def color(name):
        if "OrderBook" in name or "applyMix" in name or "take" in name or "rest" in name:
            return "#0f766e"
        if "ReferenceBook" in name:
            return "#b45309"
        return "#5eead4"

    def draw(node, x, level):
        kids = sorted(node.children.items(), key=lambda kv: kv[1].total, reverse=True)
        cursor = x
        for name, child in kids:
            w = usable * (child.total / total)
            if w < 0.8:
                cursor += w
                continue
            y = 28 + (depth - level) * row_h
            parts.append(
                f'<rect x="{cursor:.2f}" y="{y}" width="{max(w - 0.4, 0.4):.2f}" height="{row_h - 1}" '
                f'fill="{color(name)}" stroke="#fafaf9"><title>{name} ({child.total})</title></rect>'
            )
            if w > 56:
                parts.append(
                    f'<text x="{cursor + 2:.1f}" y="{y + 12}" font-size="10" '
                    f'font-family="ui-monospace, monospace" fill="#134e4a">{name}</text>'
                )
            draw(child, cursor, level + 1)
            cursor += w

    draw(root, 8, 1)
    parts.append("</svg>")
    return "\n".join(parts)


def main():
    src, dest = sys.argv[1], sys.argv[2]
    title = sys.argv[3] if len(sys.argv) > 3 else "Fast book, tight window, service loop"
    stacks = fold(Path(src).read_text(errors="replace"))
    if not stacks:
        print("no stacks in perf script", file=sys.stderr)
        return 1
    Path(dest).write_text(render(stacks, title))
    print(f"wrote {dest} ({sum(stacks.values())} samples, {len(stacks)} stacks)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
