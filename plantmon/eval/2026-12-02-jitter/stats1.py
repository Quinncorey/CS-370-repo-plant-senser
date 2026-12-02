#!/usr/bin/env python3
"""Eval #1 stats from plant-sampler -v output: t=<mono s.ms> tick=N lines.
Usage: stats1.py ticks-idle.txt [ticks-loaded.txt ...]
Interval = difference of consecutive t (ms resolution). Target: mean 1.00 Hz +/- 1%,
p99 interval within 1 s +/- 50 ms."""
import re
import sys

PAT = re.compile(r"^t=(\d+)\.(\d{3}) tick=(\d+)")


def pct(sorted_vals, p):
    i = min(len(sorted_vals) - 1, max(0, round(p / 100 * (len(sorted_vals) - 1))))
    return sorted_vals[i]


for path in sys.argv[1:]:
    ts, ticks = [], []
    with open(path) as f:
        for line in f:
            m = PAT.match(line)
            if m:
                ts.append(int(m.group(1)) * 1000 + int(m.group(2)))
                ticks.append(int(m.group(3)))
    if len(ts) < 2:
        print(f"{path}: fewer than 2 ticks")
        continue
    iv = [b - a for a, b in zip(ts, ts[1:])]
    s = sorted(iv)
    span_s = (ts[-1] - ts[0]) / 1000
    rate = (len(ts) - 1) / span_s
    dev = sorted(abs(x - 1000) for x in iv)
    skipped = sum(b - a - 1 for a, b in zip(ticks, ticks[1:]))
    out50 = sum(1 for d in dev if d > 50)
    print(f"{path}: ticks={len(ts)} span_s={span_s:.3f} rate_hz={rate:.5f} "
          f"({(rate - 1) * 100:+.3f}%) interval_ms min={s[0]} p50={pct(s, 50)} "
          f"p99={pct(s, 99)} max={s[-1]} |dev| p99={pct(dev, 99)} max={dev[-1]} "
          f"outside_50ms={out50} tick_numbers_skipped={skipped}")
