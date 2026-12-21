"""宿主端：只读映射运行中虚拟机的 .vmem，定位客体 guest_marker 锁定的那一页，连续采样其计数器。

用法：python host_scan.py <vmem 路径> <nonce 十六进制> [--samples N]
输出 JSON：页在文件中的偏移、扫描耗时、计数器采样序列与是否单调递增。
"""

import argparse
import json
import mmap
import struct
import time

MAGIC = b"JKVMEMPROBE-v1\0\0"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vmem")
    ap.add_argument("nonce")
    ap.add_argument("--samples", type=int, default=40)
    ap.add_argument("--interval", type=float, default=0.05)
    opts = ap.parse_args()
    needle = MAGIC + bytes.fromhex(opts.nonce)
    with open(opts.vmem, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        t0 = time.perf_counter()
        hits, at = [], m.find(needle)
        while at != -1:
            hits.append(at)
            at = m.find(needle, at + 1)
        scan = time.perf_counter() - t0
        result = dict(size=len(m), scan_seconds=round(scan, 3), hits=hits)
        if len(hits) == 1:
            base = hits[0] + len(needle)
            samples = []
            for _ in range(opts.samples):
                counter, host = struct.unpack_from("<QQ", m, base)
                samples.append([round(time.perf_counter() - t0, 4), counter, host])
                time.sleep(opts.interval)
            counters = [s[1] for s in samples]
            result.update(page_aligned=hits[0] % 4096 == 0, samples=samples,
                          monotonic=all(b >= a for a, b in zip(counters, counters[1:])),
                          advanced=counters[-1] - counters[0])
        print(json.dumps(result, indent=1))


if __name__ == "__main__":
    main()
