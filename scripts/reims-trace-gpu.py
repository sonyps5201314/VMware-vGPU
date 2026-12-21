"""Reims trace analysis: per second, the GPU busy time (union of cbdone GPU intervals), cb counts,
and the longest command buffers' GPU times; with cenc op counts per second.

Usage: python -I reims-trace-gpu.py TRACE  (TRACE is the file REIMS_VGPU_TRACE named for the host)"""
import collections
import sys

path = sys.argv[1]
cbs = []  # (commit_at, gpu_start, gpu_end, kernel_start, kernel_end, done_at)
cenc = []  # (t, ops, encoders)
presents = []
for line in open(path, encoding="utf-8", errors="replace"):
    p = line.split()
    if len(p) < 3:
        continue
    t, kind = int(p[0]), p[2]
    v = p[3:]
    if kind == "cbdone":
        _, _, at, ks, ke, gs, ge = map(int, v[:7])
        cbs.append((at, gs, ge, ks, ke, t))
    elif kind == "cenc":
        cenc.append((t, int(v[3]), int(v[4]), int(v[2])))
    elif kind == "winpresent":
        presents.append(t)

t0 = min(c[0] for c in cbs)
sec = lambda t: (t - t0) // 1_000_000_000
by = collections.defaultdict(list)
for c in cbs:
    by[sec(c[0])].append(c)
enc = collections.defaultdict(lambda: [0, 0, 0, 0])
for t, ops, encs, nbytes in cenc:
    e = enc[sec(t)]
    e[0] += 1
    e[1] += ops
    e[2] += encs
    e[3] += nbytes
pres = collections.Counter(sec(t) for t in presents)

print("s   cbs  gpu-busy-ms  max-cb-ms  commit->gpu-start p50 ms  done-gpu_end p50 ms  cenc  ops  encs  opMB  presents")
for s in sorted(by):
    xs = by[s]
    iv = sorted((g0, g1) for _, g0, g1, *_ in xs if g0 and g1 >= g0)
    busy, cur = 0, None
    for a, b in iv:
        if cur is None or a > cur[1]:
            if cur:
                busy += cur[1] - cur[0]
            cur = [a, b]
        else:
            cur[1] = max(cur[1], b)
    if cur:
        busy += cur[1] - cur[0]
    longest = max((g1 - g0 for _, g0, g1, *_ in xs if g0), default=0)
    lag = sorted(g0 - at for at, g0, *_ in xs if g0)
    tail = sorted(done - g1 for _, _, g1, _, _, done in xs if g1)
    e = enc.get(s, [0, 0, 0, 0])
    print(f"{s:3d} {len(xs):4d} {busy/1e6:11.1f} {longest/1e6:10.2f} {lag[len(lag)//2]/1e6 if lag else 0:24.2f} "
          f"{tail[len(tail)//2]/1e6 if tail else 0:20.2f} {e[0]:5d} {e[1]:5d} {e[2]:5d} {e[3]/1e6:5.1f} {pres.get(s, 0):9d}")
