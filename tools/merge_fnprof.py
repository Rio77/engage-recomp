#!/usr/bin/env python3
"""Merge LARECOMP_FNPROF profiles into a link order of guest functions (synthetic f_<addr> names only).

Counts are normalised per scene, so one busy scene does not decide the order alone. Split functions (f_X_pK, f_X_r)
have no FN_ENTER of their own: with --symbols (an nm listing of a built engagegame.so) their parts follow f_X.
SPDX-License-Identifier: MIT
"""
import argparse
from pathlib import Path
import re
from collections import defaultdict


def merge(profiles):
    weight = defaultdict(float)
    for path in profiles:
        rows = [line.split() for line in path.read_text().splitlines() if line.strip()]
        total = sum(int(n) for _, n in rows)
        if not total:
            raise ValueError(f'{path}: empty profile')
        for addr, n in rows:
            weight[int(addr, 16)] += int(n) / total
    return sorted(weight, key=lambda a: (-weight[a], a)), weight


def part_names(symbols):
    parts = defaultdict(list)
    for name in re.findall(r'\b(f_[0-9a-f]+_(?:p\d+|r))$', symbols, re.M):
        parts[int(name.split('_')[1], 16)].append(name)
    key = lambda n: (0, 0) if n.endswith('_r') else (1, int(n.rsplit('_p', 1)[1]))
    return {a: sorted(set(v), key=key) for a, v in parts.items()}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('profiles', nargs='+', type=Path)
    p.add_argument('--symbols', type=Path, help='output of nm on engagegame.so')
    p.add_argument('--top', type=int, default=8000)
    p.add_argument('--out', type=Path, required=True)
    args = p.parse_args()
    order, weight = merge(args.profiles)
    parts = part_names(args.symbols.read_text()) if args.symbols else {}
    lines = []
    for addr in order[:args.top]:
        lines.append(f'f_{addr:x}')
        lines += parts.get(addr, [])
    args.out.write_text('\n'.join(lines) + '\n')
    kept = sum(weight[a] for a in order[:args.top]) / sum(weight.values())
    print(f'{len(order)} functions, {min(len(order), args.top)} kept ({100 * kept:.2f}% of calls), '
          f'{len(lines)} symbols with split parts')


if __name__ == '__main__':
    main()
