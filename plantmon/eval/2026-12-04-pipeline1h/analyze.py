#!/usr/bin/env python3
"""Summarize the 1 h run: press -> SSE EVENT latency, restarts, fd/RSS drift, pidstat totals."""
import json, re, sys, os, collections

d = sys.argv[1] if len(sys.argv) > 1 else "."
log = open(os.path.join(d, "run.log"), errors="replace").read().splitlines()

presses = [int(m.group(1)) for l in log if (m := re.search(r"BUTTON_PRESS ts_ns=(\d+)", l))]
sse = []
for l in open(os.path.join(d, "sse.out")):
    ts, js = l.split(" ", 1)
    sse.append((int(ts), json.loads(js)))
lat = []
for p in presses:
    after = [t for t, j in sse if t >= p and j["kind"] == 3]
    lat.append((after[0] - p) / 1e6 if after else None)
ok = sorted(x for x in lat if x is not None)
print(f"presses={len(presses)} matched={len(ok)} latency_ms={['%.1f' % x for x in lat if x is not None]}")
if ok:
    p95 = ok[min(len(ok) - 1, int(0.95 * len(ok) + 0.999) - 1)]
    print(f"  min={ok[0]:.1f} median={ok[len(ok)//2]:.1f} max={ok[-1]:.1f} p95(nearest-rank)={p95:.1f} ms")

kinds = collections.Counter(j["kind"] for _, j in sse)
print(f"sse messages={len(sse)} by kind={dict(kinds)} silent_any={any(j['analyzer_silent'] for _, j in sse)}")
print("states seen:", dict(collections.Counter(j["state_name"] for _, j in sse)))
unl = [j for _, j in sse if j["have_data"] and j["soil"] and not (j["flags"] & 1)]
print(f"sse with data but no SYNTH flag: {len(unl)}")

for key in ("RESTART", "GIVE_UP", "EXIT", "MQ_FULL", "SILENT", "FAULT", "ERROR", "STATE from"):
    print(f"{key}: {sum(key in l for l in log)}")
print("analyzer lines without [SYNTH] after first data:",
      sum(1 for l in log if l.startswith("plant-analyzer:") and "[SYNTH]" not in l and "MODEL " in l))

per = collections.defaultdict(list)
for l in open(os.path.join(d, "sample.out")):
    t, pid, name, fds, rss = l.split()
    per[name].append((int(t), int(fds.split("=")[1]), int(rss.split("=")[1] or 0)))
for name, v in per.items():
    late = [x for x in v if x[0] - v[0][0] >= 300]
    print(f"{name:16} fds {min(x[1] for x in late)}..{max(x[1] for x in late)}  "
          f"rss_kb {min(x[2] for x in late)}..{max(x[2] for x in late)} (t>=300s, n={len(late)})")

cpu = collections.defaultdict(list); rss = collections.defaultdict(list)
for l in open(os.path.join(d, "pidstat.out")):
    f = l.split()
    if not f or f[0].startswith("#") or len(f) < 14: continue
    # Time UID PID %usr %system %guest %wait %CPU CPU minflt/s majflt/s VSZ RSS %MEM Command
    cpu[f[-1]].append(float(f[-8])); rss[f[-1]].append(int(f[-3]))
tot = 0.0; totrss = 0
for c in cpu:
    m = sum(cpu[c]) / len(cpu[c]); tot += m; totrss += max(rss[c])
    print(f"pidstat {c:16} mean %CPU {m:.3f}  max RSS {max(rss[c])} KB  samples {len(cpu[c])}")
print(f"pidstat total mean %CPU {tot:.3f} (of one core); sum of max RSS {totrss/1024:.1f} MB")
