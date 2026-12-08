#!/usr/bin/env python3
"""Numbers for EVALUATION.md from the 2026-12-06 48 h soak on the Pi 5.

Reads the raw tarball the recorder wrote (soak/soak.sh), never an edited copy:
    python3 analyze.py soak-2026-12-06-1117.tar.gz > summary.txt
Evals: #2 data loss, #8 storage growth, #9 CPU and RSS, sensor link quality,
plus the soil/temperature trend and the USB disconnects the verdict warned about.
"""
import csv
import io
import re
import statistics as st
import sys
import tarfile
from collections import Counter, defaultdict

SKIP_S = 3600  # first hour of readings: the probe was moved at 11:19 (faults.log)


def corr(a, b):
    ma, mb = st.mean(a), st.mean(b)
    num = sum((x - ma) * (y - mb) for x, y in zip(a, b))
    den = (sum((x - ma) ** 2 for x in a) * sum((y - mb) ** 2 for y in b)) ** 0.5
    return num / den if den else float("nan")


def main(path):
    tf = tarfile.open(path)
    root = tf.getnames()[0].split("/")[0]

    def text(name):
        return tf.extractfile(f"{root}/{name}").read().decode()

    print(f"source: {path.split('/')[-1]} ({root})")
    print("\n== verdict.txt")
    print(text("verdict.txt").rstrip())

    # #2 data loss
    print("\n== #2 data loss (plog_dump.txt: the soak window; plog_count.txt: whole log)")
    print(text("plog_dump.txt").strip())
    print(text("plog_count.txt").strip())

    # #8 storage growth
    h = list(csv.DictReader(io.StringIO(text("health.csv"))))
    b0, b1 = int(h[0]["plog_bytes"]), int(h[-1]["plog_bytes"])
    secs = int(h[-1]["epoch"]) - int(h[0]["epoch"])
    print("\n== #8 storage growth (health.csv plog_bytes, first row to last)")
    print(f"plog {b0} -> {b1} B over {secs} s = {(b1 - b0) / secs * 86400 / 1000:.1f} KB/day "
          f"(target <= 350 KB/day)")
    print(f"disk free {h[0]['disk_free_kb']} -> {h[-1]['disk_free_kb']} KB")
    temps = [float(r["cpu_temp_c"]) for r in h]
    loads = [float(r["load1"]) for r in h]
    print(f"\n== Pi health (health.csv, {len(h)} rows)")
    print(f"CPU temp {min(temps):.1f}..{max(temps):.1f} C, load1 max {max(loads):.2f}, "
          f"throttled {sorted({r['throttled'] for r in h})}, restarts {sorted({r['restarts'] for r in h})}, "
          f"service {sorted({r['service'] for r in h})}")

    # #9 resource use
    cpu = defaultdict(list)
    rss = defaultdict(list)
    pids = defaultdict(set)
    tick_cpu = defaultdict(float)
    tick = 0
    for line in text("pidstat.log").splitlines():
        if line.startswith("# Time"):
            tick += 1
            continue
        f = line.split()
        if len(f) < 15 or not f[2].isdigit() or f[14].startswith("irq/"):
            continue
        name = f[14]
        cpu[name].append(float(f[7]))
        rss[name].append(int(f[12]))
        pids[name].add(f[2])
        tick_cpu[tick] += float(f[7])
    print("\n== #9 resource use (pidstat.log, every 10 s; %CPU of one core)")
    for n in sorted(cpu):
        print(f"{n:16s} samples {len(cpu[n])}  pids {len(pids[n])}  mean %CPU {st.mean(cpu[n]):.3f}  "
              f"max {max(cpu[n]):.1f}  RSS {rss[n][0]}..{rss[n][-1]} KB (max {max(rss[n])})")
    tot = list(tick_cpu.values())
    print(f"total mean %CPU {st.mean(tot):.3f}, worst 10 s {max(tot):.1f} (target < 5 %); "
          f"sum of max RSS {sum(max(v) for v in rss.values()) / 1024:.1f} MB (target < 50 MB)")

    # readings
    r = list(csv.DictReader(io.StringIO(text("readings.csv"))))
    steps = Counter(int(b["mono_s"]) - int(a["mono_s"]) for a, b in zip(r, r[1:]))
    contig = all(int(b["seq"]) - int(a["seq"]) == 1 for a, b in zip(r, r[1:]))
    print(f"\n== readings.csv ({len(r)} rows, {r[0]['wall']} .. {r[-1]['wall']})")
    print(f"seq contiguous: {contig}; mono_s steps: {dict(steps)}")
    print(f"reads per window n: {dict(Counter(x['n'] for x in r))}; "
          f"flags: {dict(Counter(x['flags'] or '-' for x in r))}; lost: {dict(Counter(x['lost'] or '-' for x in r))}")
    for k in ("soil_pct", "spread_pct", "temp_c", "rh_pct"):
        v = [float(x[k]) for x in r]
        print(f"{k:10s} min {min(v):6.2f}  max {max(v):6.2f}  mean {st.mean(v):6.2f}")

    print(f"\n== soil vs temperature, 4-hourly means (first {SKIP_S // 3600} h skipped: probe moved)")
    rr = [x for x in r if int(x["elapsed_s"]) >= SKIP_S]
    hours = defaultdict(list)
    for x in rr:
        hours[int(x["elapsed_s"]) // 3600].append(x)
    hs = sorted(hours)
    soil = [st.mean(float(x["soil_pct"]) for x in hours[k]) for k in hs]
    temp = [st.mean(float(x["temp_c"]) for x in hours[k]) for k in hs]
    for i in range(0, len(hs), 4):
        print(f"  {hs[i]:2d} h  soil {soil[i]:5.2f} %  temp {temp[i]:5.2f} C")
    print(f"soil {soil[0]:.2f} -> {soil[-1]:.2f} %, temp {temp[0]:.2f} -> {temp[-1]:.2f} C, no watering logged")
    print(f"correlation of hourly means soil~temp {corr(soil, temp):.2f}; "
          f"of hour-to-hour changes {corr([b - a for a, b in zip(soil, soil[1:])], [b - a for a, b in zip(temp, temp[1:])]):.2f}")

    # analyzer
    j = text("journal-full.log")
    print("\n== analyzer and UI events (journal-full.log)")
    print("line kinds:", dict(Counter(re.findall(r"(plant-[a-z]+: [A-Z_]+)", j)).most_common()))
    for line in j.splitlines():
        if re.search(r"plant-analyzer: (STATE|FIT_RESET)", line):
            print(" ", line[:26], line.split(": ", 1)[1][:110])

    # USB
    k = text("kernel-full.log")
    print("\n== USB disconnects (kernel-full.log): which device")
    prod = {}
    for line in k.splitlines():
        m = re.search(r"usb (\S+): Product: (.*)", line)
        if m:
            prod[m.group(1)] = m.group(2)
    for line in k.splitlines():
        m = re.search(r"usb (\S+): USB disconnect, device number (\d+)", line)
        if m:
            print(f"  {line[:26]} port {m.group(1)} device {m.group(2)}: {prod.get(m.group(1), 'unknown')}")
    ids = sorted(set(re.findall(r"idVendor=(\w+), idProduct=(\w+)", k)))
    print(f"vendor:product IDs seen: {ids} (the Pico is 2e8a; it never re-enumerated)")


if __name__ == "__main__":
    main(sys.argv[1])
