"""传入独立产生的 BGRA 帧，检查多次环回绕、上传范围和每帧 GPU 输出。"""
import hashlib
import json
import os
from pathlib import Path
import random
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / "target/release/guest-host.exe"
CLIENT = ROOT / "target/guest/release/vgpu-guest.exe"
TOTAL = 300
FRAME = 128*128*4


def write_test(path):
    rng = random.Random(20261213)
    image = bytearray(rng.randbytes(FRAME))
    ranges = [(0, 0, 128, 128)]
    with path.open("wb") as output:
        output.write(image)
        while len(ranges) < TOTAL:
            index = len(ranges)
            if index == 1:
                rect = (127, 127, 1, 1)
                image[-1] ^= 0xff
            elif index % 5 == 0:
                rect = (0, 0, 0, 0)
            elif index % 29 == 0:
                rect = (0, 0, 128, 128)
                image = bytearray(255-x for x in image)
            else:
                x, y = rng.randrange(128), rng.randrange(128)
                w, h = rng.randint(1,128-x), rng.randint(1,128-y)
                rect = (x, y, w, h)
                for row in range(y,y+h):
                    start = (row*128+x)*4
                    for col in range(start,start+w*4,4):
                        image[col:col+4] = bytes(c ^ 0x5a for c in image[col:col+4])
            ranges.append(rect)
            output.write(image)
    return ranges


def run():
    artifacts = ROOT/"artifacts"
    log = artifacts/"stream-host.log"
    with tempfile.TemporaryDirectory(dir=artifacts) as temp:
        folder = Path(temp)
        path = folder/"input.bgra"
        expected = write_test(path)
        with log.open("wb") as err, subprocess.Popen(
                [HOST, "118", "--listen", "127.0.0.1:0"], stdout=subprocess.PIPE, stderr=err,
                env={**os.environ, "VGPU_CAPTURE_DIR":str(folder)}) as p:
            try:
                endpoint = p.stdout.readline().decode().strip()
                if not endpoint.startswith("LISTEN 127.0.0.1:"):
                    raise RuntimeError(f"宿主启动失败，详见 {log}")
                result = subprocess.run([CLIENT, endpoint.split()[1],path], capture_output=True, timeout=90)
                if result.returncode or b"RGFXPASS" not in result.stdout or p.wait(timeout=15) != 0:
                    raise RuntimeError(f"客户端未完成 {result.stderr!r}，详见 {log}")
            finally:
                if p.poll() is None:
                    p.kill()
        records = log.read_text(encoding="utf8",errors="replace")
        updates = re.findall(r"^UPLOAD (\d+) 矩形 \[([0-9, ]+)\] 像素 (\d+) 命令 (\d+)$",records,re.M)
        if (len(updates)!=TOTAL or records.count("客体确认")!=4+TOTAL or
                records.splitlines().count("RGFXPASS")!=1):
            raise RuntimeError("完成或上传计数不符")
        digest = hashlib.sha256()
        uploaded = commands = 0
        with path.open("rb") as src:
            for index, (seq, area, size, cmd) in enumerate(updates):
                rect = expected[index]
                count = rect[2]*rect[3]*4
                if (int(seq)!=index+5 or tuple(map(int,area.split(",")))!=rect or
                        int(size)!=count or int(cmd)!=(696 if count else 568)):
                    raise RuntimeError(f"帧 {index} 更新范围不符")
                got = (folder/f"frame-{seq}.bgra").read_bytes()
                if src.read(FRAME)!=got:
                    raise RuntimeError(f"帧 {index} GPU 读回不符")
                digest.update(got)
                uploaded+=count
                commands+=int(cmd)
        report = dict(mode="Windows loopback",frames=TOTAL,full_bytes=TOTAL*FRAME,
                      updated_bytes=uploaded,command_bytes=commands,rect_headers=TOTAL*8,
                      unchanged=expected.count((0,0,0,0)),full=expected.count((0,0,128,128)),
                      input_sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
                      output_sha256=digest.hexdigest())
        if report["input_sha256"]!=report["output_sha256"]:
            raise RuntimeError("汇总哈希不符")
        (artifacts/"stream.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8",newline="\n")
        print(report,flush=True)


if __name__ == "__main__":
    run()
