"""Summarize LOLLIPOP_TRACE=frametime (new game frames, not repeated presents).

Example: python tools/frame_times.py build/astra-audit/perf60-baseline/trace.log
The default window is the 'profile' control command through the next trainer status.
No slow frames are discarded. The first interval crossing the start marker is omitted.
"""
import argparse
import json
import math
import re
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("log", type=Path)
parser.add_argument("--after", default="[control] profile")
parser.add_argument("--before", default="[control] trainer status")
args = parser.parse_args()
active = False
complete = False
frames = []
for line in args.log.read_text(errors="replace").splitlines():
    if not active:
        if args.after in line:
            active = True
        continue
    if args.before in line:
        complete = True
        break
    match = re.search(r"\[frametime\] ([0-9.]+) ms", line)
    if match:
        frames.append(float(match[1]))
frames = frames[1:]
if not complete:
    raise SystemExit("Measurement window has not ended; wait for the stop marker before reporting results")
if len(frames) < 2 or min(frames) <= 0:
    raise SystemExit("Insufficient positive game-frame intervals in the requested window")
ordered = sorted(frames)
def percentile(p):
    index = (len(ordered) - 1) * p
    lo, hi = math.floor(index), math.ceil(index)
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (index - lo)
slow = ordered[-max(1, math.ceil(len(ordered) * 0.01)):]
print(json.dumps({
    "frames": len(frames), "seconds": round(sum(frames) / 1000, 3),
    "average_fps": round(1000 * len(frames) / sum(frames), 2),
    "one_percent_low_fps": round(1000 * len(slow) / sum(slow), 2),
    "p50_ms": round(percentile(0.5), 3), "p95_ms": round(percentile(0.95), 3),
    "p99_ms": round(percentile(0.99), 3), "max_ms": max(frames),
    "over_20_ms": sum(t > 20 for t in frames),
    "over_25_ms": sum(t > 25 for t in frames),
    "over_33_33_ms": sum(t > 1000 / 30 for t in frames),
}, indent=2))
