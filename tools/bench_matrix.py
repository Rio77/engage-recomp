#!/usr/bin/env python3
"""Interleaved benchmark of several variants (install dir + runtime) over the recorded scenes.

bench_matrix.py --out DIR --variant NAME:RUNDIR_SUFFIX:RUNTIME ... [--scene NAME ...] [--passes 3]
RUNDIR_SUFFIX names the pair run<suffix>-amiibo-test / run<suffix>-heavy. Every pass starts from the same saves
(the .inicial snapshot of run-amiibo-test / run-heavy).
SPDX-License-Identifier: MIT
"""
import argparse
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import sys

from bench_ab import (DEFAULT_SOMNIEL_TEST, cpu_per_frame, parse_frametime_csv, run_replay_csv, summarize_rows)

SCENES = {  # name: (install, first frame, last frame)
    'somniel-heavy': ('heavy', 3700, 4600),
    'somniel-plaza': ('amiibo-test', 2850, 3750),
    'florra-explore': ('amiibo-test', 2400, 3300),
    'combat': ('amiibo-test', 2400, 3300),
}
COLS = ('fps', 'min_1s_fps', 'p99_dt_ms', 'gt18_2_pct', 'gt25_cnt', 'draws', 'hilo', 'cpu')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--variant', action='append', required=True)
    p.add_argument('--scene', action='append', choices=SCENES)
    p.add_argument('--passes', type=int, default=3)
    p.add_argument('--somniel-test', type=Path, default=DEFAULT_SOMNIEL_TEST)
    args = p.parse_args()
    top, out = args.somniel_test.resolve(), args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    if subprocess.run(['pgrep', '-x', 'engage-recomp'], stdout=subprocess.DEVNULL).returncode == 0:
        sys.exit('engage-recomp is already running')
    variants = [v.split(':') for v in args.variant]
    results, hangs = {}, {}
    for scene in args.scene or SCENES:
        install, lo, hi = SCENES[scene]
        snapshot = top / f'run-{install}/save.inicial'
        for n in range(1, args.passes + 1):
            for name, suffix, runtime in variants:
                run_dir = f'run{suffix}-{install}'
                save = top / run_dir / 'save'
                if save.parent.parent != top or not snapshot.is_dir():
                    sys.exit(f'unexpected save location {save}')
                shutil.rmtree(save)
                shutil.copytree(snapshot, save)
                csv = out / f'{scene}_{name}_{n}.csv'
                try:
                    samples = run_replay_csv(top, f'{scene}_{name}_{n}', run_dir, runtime,
                                             top / f'build/rec-{scene}.txt', {}, csv, min_end_frame=hi + 40)
                except RuntimeError as e:  # a hang: keep the log, do not repeat the pass, give up on the second one
                    shutil.copy(top / run_dir / 'fe3hrecomp.log', out / f'HANG_{scene}_{name}_{n}.log')
                    hangs[name] = hangs.get(name, 0) + 1
                    print(f'{scene} {name} {n}: HANG ({e})', flush=True)
                    if hangs[name] > 1 or subprocess.run(['pgrep', '-x', 'engage-recomp']).returncode == 0:
                        sys.exit(f'stopping: {hangs}')
                    continue
                s = summarize_rows(parse_frametime_csv(csv, min_frame=lo, max_frame=hi))
                cpu = cpu_per_frame(samples, lo, hi)
                s['hilo'], s['cpu'] = cpu or (float('nan'), float('nan'))
                results.setdefault(scene, {}).setdefault(name, []).append(s)
                print(f'{scene} {name} {n}: ' + ' '.join(f'{c}={s[c]:.2f}' for c in COLS), flush=True)
                (out / 'results.json').write_text(json.dumps(results, indent=1))
    for scene, by_name in results.items():
        print(f'\n== {scene} (mediana)')
        print(f'{"":12}' + ''.join(f'{c:>12}' for c in COLS))
        for name, runs in by_name.items():
            print(f'{name:12}' + ''.join(f'{statistics.median(r[c] for r in runs):12.2f}' for c in COLS))


if __name__ == '__main__':
    main()
