#!/usr/bin/env python3
"""Reproducible A/B benchmark harness (>=3 interleaved passes) for Engage Recomp.

Parses LARECOMP_FRAMETIME_LOG CSVs and [vk] fps logs across scenes
(somniel-plaza, florra, combat, boot) and compares baseline vs candidate.
SPDX-License-Identifier: MIT
"""
import argparse
import csv
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import time


# The test bench sits next to the source tree, so a copied workspace never touches the one it came from.
DEFAULT_SOMNIEL_TEST = Path(os.environ.get('ENGAGE_SOMNIEL_TEST')
                            or Path(__file__).resolve().parents[2] / 'somniel-test')


def parse_frametime_csv(path: Path, *, min_frame: int = 0, max_frame: int = 10**9, min_draws: int = 0):
    rows = []
    with path.open('r', encoding='utf-8', newline='') as f:
        reader = csv.DictReader(f)
        for row in reader:
            frame = int(row['frame'])
            if frame < min_frame or frame > max_frame:
                continue
            draws = int(row['draws'])
            if draws < min_draws:
                continue
            dt = float(row['dt_ms'])
            if dt <= 0.0:
                continue
            rows.append({
                'frame': frame,
                'dt_ms': dt,
                'draws': draws,
                'passes': int(row['passes']),
                'flushes': int(row['flushes']),
                'submit_cpu_ms': float(row['submit_cpu_ms']),
                'upload_kb': float(row['upload_kb']),
                'wait_ms': float(row['wait_ms']),
            })
    return rows


def percentile(sorted_vals, pct):
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    idx = (len(sorted_vals) - 1) * pct / 100.0
    lo = int(math.floor(idx))
    hi = int(math.ceil(idx))
    if lo == hi:
        return sorted_vals[lo]
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (idx - lo)


def summarize_rows(rows):
    if not rows:
        return None
    dts = sorted(r['dt_ms'] for r in rows)
    mean_dt = statistics.fmean(dts)
    fps = 1000.0 / mean_dt if mean_dt > 0 else 0.0
    win_fps = []
    acc_ms = 0.0
    acc_f = 0
    for r in rows:
        acc_ms += r['dt_ms']
        acc_f += 1
        if acc_ms >= 1000.0:
            win_fps.append(acc_f * 1000.0 / acc_ms)
            acc_ms = 0.0
            acc_f = 0
    min_1s_fps = min(win_fps) if win_fps else fps
    gt18_2_pct = 100.0 * sum(1 for d in dts if d > 18.2) / len(dts)
    gt25_cnt = float(sum(1 for d in dts if d > 25.0))
    return {
        'frames': len(rows),
        'fps': fps,
        'min_1s_fps': min_1s_fps,
        'mean_dt_ms': mean_dt,
        'median_dt_ms': statistics.median(dts),
        'p95_dt_ms': percentile(dts, 95.0),
        'p99_dt_ms': percentile(dts, 99.0),
        'max_dt_ms': dts[-1],
        'gt18_2_pct': gt18_2_pct,
        'gt25_cnt': gt25_cnt,
        'draws': statistics.fmean(r['draws'] for r in rows),
        'passes': statistics.fmean(r['passes'] for r in rows),
        'flushes': statistics.fmean(r['flushes'] for r in rows),
        'submit_cpu_ms': statistics.fmean(r['submit_cpu_ms'] for r in rows),
        'upload_kb': statistics.fmean(r['upload_kb'] for r in rows),
        'wait_ms': statistics.fmean(r['wait_ms'] for r in rows),
    }


def aggregate_runs(summaries):
    valid = [s for s in summaries if s is not None]
    if not valid:
        return None
    keys = ('fps', 'min_1s_fps', 'mean_dt_ms', 'median_dt_ms', 'p95_dt_ms', 'p99_dt_ms',
            'max_dt_ms', 'gt18_2_pct', 'gt25_cnt', 'draws', 'passes', 'flushes',
            'submit_cpu_ms', 'upload_kb', 'wait_ms')
    out = {'passes_count': len(valid), 'frames_per_pass': int(statistics.fmean(s['frames'] for s in valid))}
    for k in keys:
        vals = [s[k] for s in valid]
        out[k] = statistics.median(vals)
        out[f'{k}_mean'] = statistics.fmean(vals)
        out[f'{k}_stdev'] = statistics.pstdev(vals) if len(vals) > 1 else 0.0
    return out


def print_comparison(name_a, agg_a, name_b, agg_b):
    print(f'\n=== A/B Summary: {name_a} ({agg_a["passes_count"]}x, {agg_a["frames_per_pass"]} fr) vs {name_b} ({agg_b["passes_count"]}x, {agg_b["frames_per_pass"]} fr) ===')
    fmt = '{:<16} {:>12} {:>12} {:>10}'
    print(fmt.format('Metric', name_a, name_b, 'Delta'))
    print('-' * 54)
    metrics = [
        ('fps', 'FPS (med)', '{:.2f}', True),
        ('min_1s_fps', 'min 1s FPS', '{:.2f}', True),
        ('mean_dt_ms', 'mean dt (ms)', '{:.3f}', False),
        ('median_dt_ms', 'p50 dt (ms)', '{:.3f}', False),
        ('p95_dt_ms', 'p95 dt (ms)', '{:.3f}', False),
        ('p99_dt_ms', 'p99 dt (ms)', '{:.3f}', False),
        ('max_dt_ms', 'max dt (ms)', '{:.3f}', False),
        ('gt18_2_pct', '>18.2ms (%)', '{:.2f}', False),
        ('gt25_cnt', '>25ms (cnt)', '{:.1f}', False),
        ('draws', 'draws/frame', '{:.1f}', False),
        ('passes', 'passes/frame', '{:.1f}', False),
        ('flushes', 'flushes/frame', '{:.2f}', False),
        ('submit_cpu_ms', 'submit cpu ms', '{:.3f}', False),
        ('upload_kb', 'upload KB/fr', '{:.1f}', False),
        ('wait_ms', 'GPU wait ms', '{:.3f}', False),
    ]
    for key, label, fstr, higher_better in metrics:
        va = agg_a[key]
        vb = agg_b[key]
        pct = ((vb - va) / va * 100.0) if va else 0.0
        sign = '+' if pct >= 0 else ''
        print(fmt.format(label, fstr.format(va), fstr.format(vb), f'{sign}{pct:.1f}%'))


def thread_cpu_ns(pid):
    """CPU time of each thread (ns): unlike FPS it has no 60 Hz ceiling."""
    out = {}
    for path in Path(f'/proc/{pid}/task').glob('*/schedstat'):
        try:
            out[path.parent.name] = int(path.read_text().split()[0])
        except (OSError, ValueError, IndexError):
            pass
    return out


def cpu_per_frame(samples, min_frame, max_frame):
    """Returns (busiest thread, whole process) CPU ms per frame inside the window, or None."""
    inside = [s for s in samples if min_frame <= s[0] <= max_frame]
    if len(inside) < 5 or inside[-1][0] - inside[0][0] < 200:
        return None
    (f0, t0), (f1, t1) = inside[0], inside[-1]
    used = [t1[k] - t0[k] for k in t1 if k in t0]
    frames = f1 - f0
    return max(used) / frames / 1e6, sum(used) / frames / 1e6


def run_replay_csv(somniel_test: Path, tag: str, run_dir: str, runtime: str, rec_path: Path,
                   extra_env: dict, csv_out: Path, stop_after_rec_end: bool = True,
                   min_end_frame: int = 0):
    env_args = [f'{k}={v}' for k, v in extra_env.items()]
    env_args.append(f'LARECOMP_FRAMETIME_LOG={csv_out}')
    # Fast headless-like replay without 40x capture-series stalls when benchmarking:
    d = somniel_test / run_dir
    build_dir = d / 'build'
    build_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(rec_path, build_dir / 'test-input.txt')
    log_path = d / 'fe3hrecomp.log'
    log_path.unlink(missing_ok=True)
    csv_out.unlink(missing_ok=True)

    # Parse last frame touched by recording
    last_frame = 0
    for token in rec_path.read_text().strip().split(','):
        if not token:
            continue
        parts = token.split(':')
        if len(parts) >= 3:
            last_frame = max(last_frame, int(parts[0]) + int(parts[2]))
    end_frame = last_frame + 600 if stop_after_rec_end else last_frame + 60
    if min_end_frame > end_frame:
        end_frame = min_end_frame

    run_env = os.environ.copy()
    run_env.update({
        'ENGAGE_TEST_INSTALL': run_dir,
        'ENGAGE_TEST_RUNTIME': runtime,
        'LARECOMP_NO_AUDIO': '1',
        'LARECOMP_FPS_INTERVAL': '1',
        'LARECOMP_FRAMETIME_LOG': str(csv_out),
    })
    run_env.update(extra_env)

    stdout_log = build_dir / f'bench_{tag}.stdout.log'
    with stdout_log.open('w') as sf:
        proc = subprocess.Popen(
            [str(somniel_test / 'build/play-depth.sh')],
            cwd=somniel_test,
            env=run_env,
            stdout=sf,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
    try:
        prev_f = -1
        still = 0
        cpu_samples = []
        deadline = time.monotonic() + max(240.0, 60.0 + end_frame / 25.0)  # long recordings
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                raise RuntimeError(f'{tag}: game exited prematurely with code {proc.returncode}')
            cur_f = -1
            if csv_out.is_file():
                try:
                    lines = csv_out.read_text().splitlines()
                    if len(lines) > 1:
                        cur_f = int(lines[-1].split(',', 1)[0])
                except (OSError, ValueError):
                    pass
            if cur_f > 0:
                cpu_samples.append((cur_f, thread_cpu_ns(proc.pid)))
            if cur_f >= end_frame:
                prev_f = cur_f
                break
            if cur_f == prev_f:
                still += 1
            else:
                still = 0
                prev_f = cur_f
            if still >= 60:
                raise RuntimeError(f'{tag}: stalled at frame {cur_f}')
            time.sleep(1.0)
        if prev_f < end_frame:
            raise RuntimeError(f'{tag}: timed out at frame {prev_f} < {end_frame}')
    finally:
        try:
            os.killpg(proc.pid, 15)
        except OSError:
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, 9)
            except OSError:
                pass
            proc.wait()
        subprocess.run(['pkill', '-x', 'engage-recomp'], check=False)
        time.sleep(1.0)
    return cpu_samples


def main():
    p = argparse.ArgumentParser(description='A/B frametime CSV comparator and runner.')
    p.add_argument('--csv-a', nargs='+', type=Path, help='Baseline CSV files')
    p.add_argument('--csv-b', nargs='+', type=Path, help='Candidate CSV files')
    p.add_argument('--name-a', default='baseline')
    p.add_argument('--name-b', default='candidate')
    p.add_argument('--min-frame', type=int, default=0)
    p.add_argument('--max-frame', type=int, default=10**9)
    p.add_argument('--end-frame', type=int, default=0, help='Minimum end frame to capture (default: max(rec+600, min_frame+750))')
    p.add_argument('--min-draws', type=int, default=0)
    p.add_argument('--run', action='store_true', help='Execute interleaved A/B replays')
    p.add_argument('--somniel-test', type=Path, default=DEFAULT_SOMNIEL_TEST)
    p.add_argument('--run-dir', default='run-amiibo-test', help='Install dir of both sides')
    p.add_argument('--run-dir-a', help='Install dir of A (its own engagegame.so)')
    p.add_argument('--run-dir-b', help='Install dir of B (its own engagegame.so)')
    p.add_argument('--runtime-a', default='perf035-base-runtime')
    p.add_argument('--runtime-b', default='perf035-cand-runtime')
    p.add_argument('--rec', type=Path, help='Input recording script path')
    p.add_argument('--passes', type=int, default=3)
    p.add_argument('--env-a', action='append', default=[], help='KEY=VAL for A')
    p.add_argument('--env-b', action='append', default=[], help='KEY=VAL for B')
    p.add_argument('--out-dir', type=Path)
    args = p.parse_args()

    if args.run:
        if args.passes < 3:
            p.error('--passes must be >= 3')
        if not args.rec:
            p.error('--rec is required with --run')
        out_dir = args.out_dir or (args.somniel_test / 'build/bench_ab')
        out_dir = out_dir.resolve()  # the game runs from its install dir
        args.rec = args.rec.resolve()
        out_dir.mkdir(parents=True, exist_ok=True)
        env_a = dict(item.split('=', 1) for item in args.env_a)
        env_b = dict(item.split('=', 1) for item in args.env_b)
        target_end = args.end_frame if args.end_frame > 0 else (args.min_frame + 750 if args.min_frame > 0 else 0)
        csv_a, csv_b = [], []
        cpu = {'a': [], 'b': []}
        hi = min(args.max_frame, target_end or args.max_frame)
        for idx in range(1, args.passes + 1):
            for side, run_dir, runtime, env_map, lst in (
                (args.name_a, args.run_dir_a or args.run_dir, args.runtime_a, env_a, csv_a),
                (args.name_b, args.run_dir_b or args.run_dir, args.runtime_b, env_b, csv_b),
            ):
                p_csv = out_dir / f'{side}_pass{idx}.csv'
                print(f'[bench] running {side} pass {idx}/{args.passes}...', flush=True)
                for attempt in range(2):
                    try:
                        samples = run_replay_csv(args.somniel_test, f'{side}_{idx}', run_dir,
                                       runtime, args.rec, env_map, p_csv, min_end_frame=target_end)
                        cpu['a' if lst is csv_a else 'b'].append(cpu_per_frame(samples, args.min_frame, hi))
                        break
                    except RuntimeError as exc:
                        if attempt == 0 and 'stalled at frame' in str(exc):
                            print(f'[bench] WARN: {exc}; retrying once...', flush=True)
                            continue
                        raise
                lst.append(p_csv)
        args.csv_a = csv_a
        args.csv_b = csv_b

    if not args.csv_a or not args.csv_b:
        p.error('Provide --csv-a/--csv-b or --run')

    sums_a = [summarize_rows(parse_frametime_csv(x, min_frame=args.min_frame, max_frame=args.max_frame, min_draws=args.min_draws)) for x in args.csv_a]
    sums_b = [summarize_rows(parse_frametime_csv(x, min_frame=args.min_frame, max_frame=args.max_frame, min_draws=args.min_draws)) for x in args.csv_b]
    agg_a = aggregate_runs(sums_a)
    agg_b = aggregate_runs(sums_b)
    if not agg_a or not agg_b:
        print('No matching frames found in CSVs.', file=sys.stderr)
        sys.exit(1)
    print_comparison(args.name_a, agg_a, args.name_b, agg_b)
    if args.run:
        for label, i in (('hilo max ms/fr', 0), ('CPU total ms/fr', 1)):
            va, vb = ([c[i] for c in cpu[k] if c] for k in 'ab')
            if va and vb:
                a, b = statistics.median(va), statistics.median(vb)
                print(f'{label:<16} {a:>12.3f} {b:>12.3f} {100 * (b - a) / a:>+9.1f}%'
                      f'   A {[round(x, 2) for x in va]} B {[round(x, 2) for x in vb]}')


if __name__ == '__main__':
    main()
