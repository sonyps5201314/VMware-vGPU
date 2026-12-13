"""按 Apple 校验块并行下载 Intel Tahoe 全量包，中断后重新运行会复查已有内容。"""
import argparse
import concurrent.futures as futures
import hashlib
from http.client import HTTPException
from pathlib import Path
import shutil
import struct
import threading
import time
import urllib.request

BASE = Path(__file__).resolve().parents[1]/"artifacts/offline"
URL = ("https://swcdn.apple.com/content/downloads/02/21/142-54128-A_OWMUBNYT6S/"
       "xlorkwl2msc8dgn34ayr8dk2jm8xka68z3/InstallAssistant.pkg")
SIZE = 18388869343
PIN = "587c5db0ae532e1f1f2c0306eb557fe7b7cf89cb854a66f15b7c524d64349781"
TOC = "37f6e6b8bc3f4d718acc22631404e24b4fe8f8c2"
FINAL = BASE/"InstallAssistant.pkg"
PART = BASE/"tahoe-25G342.pkg.part"
LIST = BASE/"InstallAssistant.pkg.integrityDataV1"


def check(ok, message):
    if not ok:
        raise ValueError(message)


def manifest():
    BASE.mkdir(parents=True,exist_ok=True)
    if not LIST.exists():
        with urllib.request.urlopen(URL+".integrityDataV1",timeout=30) as resp:
            data = resp.read(65536)
        check(hashlib.sha256(data).hexdigest()==PIN,"校验清单摘要不符")
        LIST.write_bytes(data)
    data = LIST.read_bytes()
    check(hashlib.sha256(data).hexdigest()==PIN,"清单和 Apple 目录不匹配")
    magic,header,version,method,signature,_,count,start,end=struct.unpack_from("<4sI4BQQQ",data)
    check((magic,header,version,method,signature,start)==(b"CNKL",36,1,1,2,36),"不支持的分块清单")
    check(end==start+count*36 and data[end:]==hashlib.sha256(data[:end]).digest(),"清单损坏")
    chunks=[]
    at=0
    for size,digest in struct.iter_unpack("<I32s",data[start:end]):
        chunks.append((at,size,digest))
        at+=size
    check(at==SIZE,"清单总长度不符")
    return chunks


def valid(path, chunks):
    check(path.stat().st_size==SIZE,"包长度不符")
    sha=hashlib.sha256()
    with path.open('rb') as f:
        magic,hsize,_,toc_size,_,_=struct.unpack(">4sHHQQI",f.read(28))
        check(magic==b"xar!" and hsize==28 and toc_size<32*1024*1024,"XAR 文件头错误")
        check(hashlib.sha1(f.read(toc_size)).hexdigest()==TOC,"Apple 目录的 XAR 摘要不符")
        f.seek(0)
        for index,(_,size,digest) in enumerate(chunks):
            data=f.read(size)
            check(hashlib.sha256(data).digest()==digest,f"第 {index+1} 块不符")
            sha.update(data)
    print(f"VERIFIED {len(chunks)} chunks, {SIZE} bytes, SHA256 {sha.hexdigest()}",flush=True)


def download(workers, tail=0, skip_tail=0):
    chunks=manifest()
    check(0 <= tail and 0 <= skip_tail and tail+skip_tail <= len(chunks),"辅助分段数超出范围")
    check(tail or not skip_tail,"只有辅助下载可跳过尾部")
    if tail:
        check(PART.is_file() and not FINAL.exists(),"辅助线程只用于已有下载")
    if FINAL.exists():
        return valid(FINAL,chunks)
    if not PART.exists():
        check(shutil.disk_usage(BASE).free>SIZE+8*1024**3,"空间不足")
        with PART.open("xb") as out:
            out.truncate(SIZE)
    check(PART.stat().st_size==SIZE,"分段文件长度异常，保留文件")
    stop=threading.Event()
    def get(index):
        at,n,digest=chunks[index]
        with PART.open("r+b",buffering=0) as out:
            out.seek(at)
            if hashlib.sha256(out.read(n)).digest()==digest:
                return 0
            for attempt in range(8):
                if stop.is_set():
                    return 0
                try:
                    req=urllib.request.Request(URL,headers={"Range":f"bytes={at}-{at+n-1}","Accept-Encoding":"identity"})
                    with urllib.request.urlopen(req,timeout=45) as resp:
                        check(resp.status==206 and resp.headers.get('Content-Range')==f"bytes {at}-{at+n-1}/{SIZE}","分段返回范围错误")
                        data=resp.read(n+1)
                    check(len(data)==n and hashlib.sha256(data).digest()==digest,"分段长度或哈希不符")
                    out.seek(at)
                    check(out.write(data)==n,"磁盘短写")
                    return n
                except (OSError,ValueError,HTTPException) as exc:
                    if attempt==7:
                        stop.set()
                        raise
                    print(f"retry chunk={index} attempt={attempt+1} {exc}",flush=True)
                    stop.wait(min(30,2**attempt))
    started=last=time.monotonic()
    transferred=done=0
    with futures.ThreadPoolExecutor(max_workers=workers) as pool:
        begin=len(chunks)-1-skip_tail
        indices=range(begin,begin-tail,-1) if tail else range(len(chunks))
        target=sum(chunks[i][1] for i in indices)
        jobs={pool.submit(get,i):i for i in indices}
        try:
            for job in futures.as_completed(jobs):
                transferred+=job.result()
                done+=chunks[jobs[job]][1]
                now=time.monotonic()
                if now-last>=10 or done==target:
                    last=now
                    print(time.strftime("%H:%M:%S"),f"{done}/{target} {100*done/target:.2f}% {transferred/(now-started)/1048576:.2f} MiB/s",flush=True)
        finally:
            stop.set()
    if tail:
        return
    valid(PART,chunks)
    check(not FINAL.exists(),"已有同名包，保留下载的分段文件")
    PART.rename(FINAL)


def from_image(image, verify_only):
    from offline_media import installer_files, partitions
    chunks=manifest()
    if not verify_only:
        check(not FINAL.exists() and not PART.exists(),"已有下载文件，保留原件")
        check(shutil.disk_usage(BASE).free>SIZE+8*1024**3,"提取完整包的空间不足")
    with image.open("rb") as src:
        main,_=partitions(src,image.stat().st_size//512)
        pos,size=installer_files(src,*main)[FINAL.name]
        check(size==SIZE,"镜像中安装包长度错误")
        src.seek(pos)
        sha=hashlib.sha256()
        target=None if verify_only else PART.open("xb")
        try:
            for i,(_,n,expected) in enumerate(chunks):
                data=src.read(n)
                check(len(data)==n and hashlib.sha256(data).digest()==expected,f"镜像内第 {i+1} 块错误")
                sha.update(data)
                if target:
                    check(target.write(data)==n,"写入不完整")
        finally:
            if target:
                target.close()
    print(f"IMAGE VERIFIED {len(chunks)} chunks, {SIZE} bytes, SHA256 {sha.hexdigest()}",flush=True)
    if not verify_only:
        valid(PART,chunks)
        PART.rename(FINAL)


if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument("--workers",type=int,choices=range(1,17),default=8)
    ap.add_argument("--tail",type=int,default=0,help="辅助下载最后 N 块，只有主任务会整包复核和改名")
    ap.add_argument("--skip-tail",type=int,default=0,help="辅助下载跳过其他任务已认领的尾部分块")
    source=ap.add_mutually_exclusive_group()
    source.add_argument("--verify",type=Path)
    source.add_argument("--from-image",type=Path,help="从已生成的离线镜像恢复独立的安装包")
    source.add_argument("--check-image",type=Path,help="只读检查离线镜像内的安装包")
    opt=ap.parse_args()
    if opt.verify:
        valid(opt.verify,manifest())
    elif opt.from_image or opt.check_image:
        from_image(opt.from_image or opt.check_image, bool(opt.check_image))
    else:
        download(opt.workers,opt.tail,opt.skip_tail)
