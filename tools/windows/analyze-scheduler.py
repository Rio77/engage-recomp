"""Compare WPR thread states with the guest's frame timestamps."""
import argparse
import csv
from pathlib import Path
from statistics import mean


def overlap(intervals, start, end):
    return sum(max(0, min(end, b) - max(start, a)) for a, b in intervals)


def summarize(events, frames, frequency):
    with frames.open(newline="") as stream:
        rows = [r for r in csv.DictReader(stream) if 2140 <= int(r["frame"]) < 2450]
    if len(rows) < 2 or len({r["tid"] for r in rows}) != 1:
        raise ValueError(f"Expected one presenting thread in {frames}")
    tid = int(rows[0]["tid"])
    run, ready = [], []
    running_since = ready_since = None
    for event in events:
        t = int(event["ticks"]) * 1_000_000_000 // frequency
        incoming, outgoing = int(event["incoming"]), int(event["outgoing"])
        if event["event"] == "ready":
            if incoming == tid and ready_since is None and running_since is None:
                ready_since = t
            continue
        if outgoing == tid:
            if running_since is not None:
                run.append((running_since, t))
            running_since = None
            if int(event["old_state"]) in (1, 3, 7):
                ready_since = t
        if incoming == tid:
            if ready_since is not None:
                ready.append((ready_since, t))
                ready_since = None
            running_since = t
    start, end = int(rows[0]["mono_ns"]), int(rows[-1]["mono_ns"])
    if not any(a < end and b > start for a, b in run):
        raise ValueError(f"WPR and frame timestamps do not overlap in {frames}")
    samples = []
    for a, b in zip(rows, rows[1:]):
        start, end = int(a["mono_ns"]), int(b["mono_ns"])
        cpu = overlap(run, start, end)
        delay = overlap(ready, start, end)
        samples.append(tuple(x / 1e6 for x in (end - start, cpu, delay, end - start - cpu - delay)))
    print(frames.parent.name, "thread", tid, "frames", len(samples))
    print("Mean ms: wall, running, ready, other:", *(round(mean(c), 3) for c in zip(*samples)))
    slow = [r for r in samples if r[0] > 25]
    print("Frames >25 ms:", len(slow), "mean ms:", [round(mean(c), 3) for c in zip(*slow)])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("events", type=Path)
    parser.add_argument("frequency", type=int)
    parser.add_argument("frames", type=Path, nargs="+")
    args = parser.parse_args()
    with args.events.open(newline="", encoding="utf-8-sig") as stream:
        events = sorted(csv.DictReader(stream), key=lambda e: int(e["ticks"]))
    for frames in args.frames:
        summarize(events, frames, args.frequency)


if __name__ == "__main__":
    main()
