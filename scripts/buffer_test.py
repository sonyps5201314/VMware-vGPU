"""复核客体发送的可变区间读写和 GPU 填充、复制、释放及复用。"""
from pathlib import Path
import json
import secrets
import subprocess
import re
import sys
from client_test import ROOT, HOST, CLIENT
from prepare_tahoe import digest, check

GUEST = CLIENT.with_name("buffer-guest.exe")


def run(folder):
    folder.mkdir(parents=True,exist_ok=True)
    log = folder/"buffer-host.log"
    seed = 1+secrets.randbelow(255)
    with log.open("xb") as file, subprocess.Popen(
            [HOST,str(seed),"--listen","127.0.0.1:0","--peer","127.0.0.1"],
            stdout=subprocess.PIPE,stderr=file) as host:
        try:
            line=host.stdout.readline().decode().strip()
            check(line.startswith("LISTEN 127.0.0.1:"),"没有打开回环监听")
            result=subprocess.run([GUEST,line.split()[1]],capture_output=True,timeout=60)
            (folder/"buffer-client.log").write_bytes(result.stdout+result.stderr)
            check(result.returncode==0 and result.stdout.startswith(b"RGFXPASS ") and
                  host.wait(timeout=12)==0,"两端未成功完成缓冲区验证")
        finally:
            if host.poll() is None:
                host.kill()
    matches = re.findall(r"^RGFX05 created=(\d+) slots=(\d+) submits=(\d+) upload=(\d+) readback=(\d+)$",
                         log.read_text(encoding="utf8",errors="replace"),re.M)
    check(len(matches)==1, "缺少唯一的宿主统计")
    counts=tuple(map(int,matches[0]))
    check(counts==(65,2,64*3,65536+53*64,(64*2+1)*65536),"对象、提交或读写量不符")
    data = dict(mode="Windows loopback", seed=seed,
                host_sha256=digest(HOST), guest_sha256=digest(GUEST),
                counts=dict(zip(["created","slots","gpu_submissions","upload_bytes","readback_bytes"],counts)),
                host_log_sha256=digest(log),client_log_sha256=digest(folder/"buffer-client.log"))
    (folder/"buffers.json").write_text(json.dumps(data,indent=2)+"\n",encoding="utf8",newline="\n")
    print(result.stdout.decode().strip())


if __name__=='__main__':
    if len(sys.argv)>1:
        run(Path(sys.argv[1]))
    else:
        run(ROOT/"artifacts"/("buffers-"+secrets.token_hex(6)))
