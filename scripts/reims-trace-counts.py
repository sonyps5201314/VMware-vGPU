"""Per-frame rates of rt's counts (rtcounts/rtmetrics) over two windows of a trace, in seconds from
the first cbdone commit: barriers, passes, over-copies and their bytes, submissions.

Usage: python -I reims-trace-counts.py TRACE FROM:TO:FPS [FROM:TO:FPS ...]  (seconds as
reims-trace-gpu.py numbers them, and the frame rate the window ran at)"""
import sys

path, *windows = sys.argv[1:]
counts, metrics, cbdone_first, presents = [], [], None, []
for line in open(path, encoding="utf-8", errors="replace"):
    p = line.split()
    if len(p) < 3:
        continue
    t, kind = int(p[0]), p[2]
    if kind == "rtcounts":
        counts.append((t, list(map(int, p[3:]))))
    elif kind == "rtmetrics":
        metrics.append((t, list(map(int, p[3:]))))
    elif kind == "cbdone" and cbdone_first is None:
        cbdone_first = int(p[5])
    elif kind == "cenc":
        pass

t0 = cbdone_first


def at(series, s):
    want = t0 + int(s * 1e9)
    return min(series, key=lambda x: abs(x[0] - want))


for w in windows:
    a, b, fps = (float(x) for x in w.split(":"))
    (ta, ca), (tb, cb) = at(counts, a), at(counts, b)
    (_, ma), (_, mb) = at(metrics, a), at(metrics, b)
    secs = (tb - ta) / 1e9
    frames = secs * fps
    d = lambda i: (cb[i] - ca[i]) / frames
    dm = lambda i: (mb[i] - ma[i]) / frames
    print(f"window {a:.0f}-{b:.0f} s ({secs:.1f} s, {frames:.0f} frames at {fps:.0f} fps), per frame:")
    print(f"  barriers {d(22):.1f}, passes {d(23):.1f}, over-copies {d(24):.2f} ({d(25)/1e6:.2f} MB), "
          f"submit infos {dm(5):.1f}, submissions {dm(6):.1f}, pipelines made {dm(7):.2f}")
    print(f"  takes {d(1):.2f} ({d(2)/1e6:.2f} MB), zero writes {d(5):.2f}, texture clears {d(11):.2f}, "
          f"blocks made {d(18):.2f}")
    print(f"  over-copy causes: {[round(d(i), 2) for i in range(26, len(cb) - 7)]}")
    print(f"  gauges now: {cb[-7:]}")
