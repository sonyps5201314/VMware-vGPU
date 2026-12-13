"""在相同 GPU 填充工作量下比较一个队列和两个队列，核对每轮事件与环回绕。"""
from datetime import datetime
import json
from pathlib import Path
import re
import secrets
import statistics
import subprocess
import sys
from client_test import HOST, CLIENT, ROOT
from prepare_tahoe import check, digest

QUEUE = CLIENT.with_name("queue-guest.exe")
WARM = 32
COUNT = 4064


def sample(folder, step, width, seed):
    rounds = (COUNT + WARM)//width
    name = f"queue-{step}-{width}"
    log = folder / (name+".log")
    with log.open("xb") as err, subprocess.Popen(
            [HOST,str(seed),"--listen","127.0.0.1:0","--peer","127.0.0.1"],
            stdout=subprocess.PIPE,stderr=err) as p:
        try:
            line = p.stdout.readline().decode().strip()
            check(line.startswith("LISTEN 127.0.0.1:"), "未监听本机")
            result = subprocess.run([QUEUE,line.split()[1],str(width),str(rounds)],
                                    capture_output=True,timeout=90)
            (folder/(name+".txt")).write_bytes(result.stdout+result.stderr)
            check(result.returncode==0 and p.wait(timeout=10)==0,f"进程失败，见 {log}")
        finally:
            if p.poll() is None:
                p.kill()
    lines = result.stdout.decode().splitlines()
    check(lines[-1] == "RGFXPASS" and len(lines)==rounds+1, "缺少客体轮次或最终确认")
    gpu = [0,0]
    durations = []
    for expected, line in enumerate(lines[:-1], 1):
        index,ns,a,b = map(int,line.split())
        check(index == expected and ns > 0 and a >= 0 and b >= 0 and (width==2 or not b),
              "客体轮号或计时不符")
        gpu[0]+=a
        gpu[1]+=b
        if index > WARM//width:
            durations.append(ns)
    text = log.read_text(encoding="utf8",errors="replace")
    summary = re.findall(r"^RGFX04 queues=(\d+) rounds=(\d+) checked=(\d+) observed_first=\[(\d+), (\d+)\] gpu_ns=\[(\d+), (\d+)\]$",text,re.M)
    check(len(summary)==1, "缺少唯一的宿主记录")
    w,n,size,x,y,ga,gb = map(int,summary[0])
    check((w,n,size,x+y,ga,gb)==(width,rounds,(COUNT+WARM)*65536,rounds,*gpu),
          "两端的完成计时或回读量不同")
    check(ga>0 and (gb>0 if width==2 else gb==0 and not y), "队列未执行")
    rings = []
    for i,length,sq,cq in re.findall(r"^RING (\d+) size=(\d+) posted=(\d+) consumed=(\d+)$",text,re.M):
        lane,capacity,uploaded,read = map(int,(i,length,sq,cq))
        check(lane==len(rings) and uploaded>=n*104 and read>=n*72 and
              min(uploaded,read)>capacity>0, "提交环或完成环没有完整回绕")
        rings.append(dict(lane=lane,capacity=capacity,posted=uploaded,consumed=read,
                          submit_wraps=uploaded//capacity,complete_wraps=read//capacity))
    check(len(rings)==w and len(durations)*w==COUNT, "环或样本数不符")
    ns=sorted(durations)
    return dict(width=w, rounds_including_warmup=n,checked_bytes=size,
                first_observed_including_warmup=[x,y],gpu_ns_including_warmup=gpu,
                ring_counters=rings,measured_rounds=len(durations),measured_commands=COUNT,
                round_p50_us=statistics.median(ns)/1000,round_p99_us=ns[(99*len(ns)-1)//100]/1000,
                commands_per_second=round(COUNT*1e9/sum(ns),2))


def main():
    folder = Path(sys.argv[1]) if len(sys.argv)>1 else ROOT/"artifacts"/datetime.now().strftime("queues-%Y%m%d-%H%M%S-%f")
    folder.mkdir(exist_ok=True)
    seed=secrets.randbelow(127)+1
    records=[]
    for step,width in enumerate((1,2,2,1)):
        result=sample(folder,step,width,seed)
        print(width,result["commands_per_second"],result["first_observed_including_warmup"],flush=True)
        records.append(result)
    report=dict(mode="Windows loopback",guest_sha256=digest(QUEUE),host_sha256=digest(HOST),
                seed=seed,warmup_commands_per_sample=WARM,records=records)
    (folder/"queues.json").write_text(json.dumps(report,indent=2)+"\n",encoding="utf8",newline="\n")
    print(folder)


if __name__ == "__main__":
    main()
