"""独立进程测试，逐像素核对 Reims 显示回读与两种暂存方式。"""
import argparse
import json
import math
import mmap
from pathlib import Path
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / "artifacts"
LIMIT = 4 * 1024**2
HEADER = struct.Struct("<4sHHQII")
RANGE = struct.Struct("<IIII")
REPLY = struct.Struct("<QQII")


def check(ok, message):
    if not ok:
        raise ValueError(message)


def quantiles(samples):
    data = sorted(samples)
    return {f"p{p}": round(data[math.ceil(p * len(data) / 100) - 1] / 1000, 2) for p in (50, 99)}


def packet(seq, shared, n, image, stage):
    base = ((seq * 473) % (len(image) // 4 - n // 4 + 1)) * 4
    block = bytes((seq % 251, seq * 7 % 256, seq * 13 % 256, 255)) * (n // 4)
    # 两个范围合并进同一批，故意逆序发送，独立验证源和目标偏移。
    cut = n // 2
    offset = 4096 if shared and n < LIMIT else 0
    ranges = b"" if not n else RANGE.pack(offset+cut, base+cut, n-cut, 1) + RANGE.pack(offset, base, cut, 1)
    image[base:base+n] = block
    meta = HEADER.pack(b"VGPU", 1, int(shared), seq, len(ranges)//RANGE.size, offset+n) + ranges
    if shared:
        if n:
            stage[offset:offset+n] = block
        return meta
    return meta + block


def run(exe, side, steps, loops, stage, path):
    cmd = [exe, str(side)]
    if path:
        cmd.append(path)
    label = "mapping" if path else "inline"
    log = WORK / f"reims-{label}-{side}.log"
    results = []
    with log.open("wb") as err, subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err) as p:
        try:
            check(p.stdout.read(4) == b"RDY1", f"宿主未就绪，详见 {log}")
            image = bytearray(side*side*4)
            seq = 1
            for size in steps:
                times, render = [], []
                for _ in range(loops+2):
                    start = time.perf_counter_ns()
                    msg = packet(seq, bool(path), size, image, stage)
                    p.stdin.write(msg)
                    p.stdin.flush()
                    header = p.stdout.read(REPLY.size)
                    check(len(header) == REPLY.size, f"宿主无应答，详见 {log}")
                    got, ns, changed, returned = REPLY.unpack(header)
                    check((got, changed, returned) == (seq, size, len(image)), "完成序号或长度异常")
                    out = p.stdout.read(returned)
                    elapsed = time.perf_counter_ns() - start
                    check(out == image, f"回读不一致 {label} 序号 {seq}")
                    if _ >= 2:
                        times.append(elapsed)
                        render.append(ns)
                    seq += 1
                row = {"mode":label, "width":side, "changed":size, "request":len(msg),
                       "readback":len(image), "samples":loops,
                       "roundtrip_us":quantiles(times), "host_us":quantiles(render)}
                results.append(row)
                print(row, flush=True)
            p.stdin.close()
            check(p.wait(timeout=25) == 0, "宿主退出失败")
        finally:
            if p.poll() is None:
                p.kill()
    return results


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--profile", choices=["debug", "release"], default="debug")
    parser.add_argument("--loops", type=int, default=30)
    args = parser.parse_args()
    check(args.loops>0, "测试次数应为正数")
    exe = ROOT / "target" / args.profile / "bridge.exe"
    WORK.mkdir(exist_ok=True)
    results = []
    with tempfile.TemporaryDirectory(dir=WORK) as td:
        path = Path(td) / "pixels.bin"
        with path.open("w+b") as f:
            f.truncate(LIMIT)
            with mmap.mmap(f.fileno(), LIMIT) as stage:
                for side, sizes in [(128, [65536, 0, 4096, 32768]), (1024, [LIMIT])]:
                    for shared in [False, True]:
                        results.extend(run(exe, side, sizes, args.loops, stage, path if shared else None))
    (WORK / "transport.json").write_text(json.dumps(results, indent=2), encoding="utf-8")


if __name__ == "__main__":
    main()
