#!/usr/bin/env python3
"""Replay the benchmark scenes with LARECOMP_FNPROF and keep one profile per scene.
SPDX-License-Identifier: MIT
"""
import argparse
from pathlib import Path
import subprocess
import sys

from bench_ab import DEFAULT_SOMNIEL_TEST, run_replay_csv

SCENES = {
    'somniel-plaza': (2850, 3750),
    'florra-explore': (2400, 3300),
    'combat': (2400, 3300),
    'somniel-heavy': (3700, 4600),  # run-heavy
}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--somniel-test', type=Path, default=DEFAULT_SOMNIEL_TEST)
    p.add_argument('--run-dir', default='run-amiibo-test')
    p.add_argument('--runtime', default='perf035-cand-runtime')
    p.add_argument('--out-dir', type=Path, required=True)
    p.add_argument('--scene', action='append', help='name or name:from:to (default: all known scenes)')
    args = p.parse_args()
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    if subprocess.run(['pgrep', '-x', 'engage-recomp'], stdout=subprocess.DEVNULL).returncode == 0:
        sys.exit('engage-recomp is already running')
    scenes = SCENES
    if args.scene:
        scenes = {}
        for item in args.scene:
            name, *window = item.split(':')
            scenes[name] = tuple(map(int, window)) if window else SCENES[name]
    for name, (lo, hi) in scenes.items():
        prof = out / f'fnprof-{name}.txt'
        prof.unlink(missing_ok=True)
        env = {'LARECOMP_FNPROF': f'{lo}:{hi}', 'LARECOMP_FNPROF_OUT': str(prof)}
        print(f'[fnprof] {name} frames {lo}:{hi}', flush=True)
        run_replay_csv(args.somniel_test, f'fnprof_{name}', args.run_dir, args.runtime,
                       args.somniel_test / f'build/rec-{name}.txt', env,
                       out / f'frames-{name}.csv', min_end_frame=hi + 60)
        if not prof.is_file():
            sys.exit(f'{name}: no profile written')
        print(f'[fnprof] {name}: {len(prof.read_text().splitlines())} functions', flush=True)


if __name__ == '__main__':
    main()
