"""Summarize one mac32 Metal log without running the game or loading shaders."""

import argparse
from collections import Counter
import json
import math
from pathlib import Path
import re


def percentile(values, fraction):
    if not values:
        return None
    return round(sorted(values)[math.ceil(len(values) * fraction) - 1] / 1000, 3)


def summarize(lines, skip):
    totals = Counter()
    intervals = []
    passes = []
    slow = []
    previous = None
    frames = 0
    fields = ("frame interval_us draws submitted replaced mirrored assisted unknown "
              "unsupported rejected throttled pass_us direct fx").split()
    for line in lines:
        if "[metal-frame] " not in line:
            continue
        row = dict(re.findall(r"(\w+)=(\d+)", line.split("[metal-frame] ", 1)[1]))
        if any(name not in row for name in fields):
            continue
        row = {name: int(row[name]) for name in fields}
        if previous is not None and row["frame"] <= previous:
            raise ValueError("Multiple runs in log. Supply a separate file for each run.")
        previous = row["frame"]
        if previous <= skip:
            continue
        frames += 1
        for key in fields[2:]:
            totals[key] += row[key]
        passes.append(row["pass_us"])
        if row["interval_us"]:
            intervals.append(row["interval_us"])
            slow.append((row["interval_us"], previous, row["pass_us"]))
    if not frames:
        raise ValueError("No matching frames. Enable RT32_METAL_STATS=1 and check --skip.")
    return {
        "frames": frames,
        "interval_ms": {f"p{p}": percentile(intervals, p / 100) for p in (50, 95, 99, 100)},
        "pass_cpu_ms_p95": percentile(passes, .95),
        "intervals_over_33ms": sum(t > 33333 for t in intervals),
        "intervals_at_least_41_67ms": sum(t >= 41667 for t in intervals),
        "counts": dict(totals),
        "fully_replaced_percent": round(100 * (totals["replaced"] - totals["assisted"]) /
                                        totals["draws"], 3) if totals["draws"] else None,
        "worst_frames": [{"frame": f, "interval_ms": t / 1000, "pass_cpu_ms": p / 1000}
                         for t, f, p in sorted(slow, reverse=True)[:10]],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--skip", type=int, default=0, help="Ignore frame numbers up to this value")
    args = parser.parse_args()
    try:
        with args.log.open(encoding="utf-8", errors="replace") as stream:
            print(json.dumps(summarize(stream, args.skip), indent=2))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
