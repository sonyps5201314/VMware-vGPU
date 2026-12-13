"""比对宿主 GPU 读回、客户程序重建的像素和 Finder 使用的预览字节。"""
from pathlib import Path
import hashlib
import json
import os
import re
import secrets
import struct
import subprocess
import sys
import tempfile
from prepare_tahoe import digest, check
from stream_test import CLIENT, FRAME, HOST, ROOT, TOTAL, write_test
from verify_draw import verify_pixels


def validate_preview(data, frames):
    check(len(data) == 54+6*FRAME and data.startswith(b"BM"), "预览长度错误")
    check(struct.unpack_from("<IIHH",data,18) == (384,256,1,32), "预览布局错误")
    for i, frame in enumerate(frames):
        for row in range(128):
            y = 255-(i//3*128+row)
            offset = 54+(y*384+i%3*128)*4
            check(data[offset:offset+512] == frame[512*row:512*row+512], "预览方向或颜色错误")


def check_session(folder, generated):
    folder.mkdir()
    received = folder/"received"
    seed = secrets.randbelow(127)+1
    source = folder/"source.bgra"
    ranges = write_test(source) if generated else [(0,0,128,128),(39,51,37,23),(0,0,0,0)]
    with (folder/"host.log").open("xb") as f, subprocess.Popen(
            [HOST,str(seed),"--listen","127.0.0.1:0","--peer","127.0.0.1"],
            stdout=subprocess.PIPE,stderr=f,env={**os.environ,"VGPU_CAPTURE_DIR":str(folder)}) as p:
        try:
            first=p.stdout.readline().decode().strip()
            check(first.startswith('LISTEN 127.0.0.1:'),"宿主没有就绪")
            args=[CLIENT,first.split()[1],"--capture",received]
            if generated:
                args.append(source)
            result=subprocess.run(args,timeout=65,capture_output=True)
            (folder/"client.log").write_bytes(result.stdout+result.stderr)
            check(result.returncode==0 and b"RGFXPASS" in result.stdout and p.wait(timeout=15)==0,
                  "客户端或宿主报告错误")
        finally:
            if p.poll() is None:
                p.kill()
    return validate_capture(folder,seed,ranges,generated)


def validate_capture(folder,seed,ranges,generated=False):
    received=folder/"received"
    source=folder/"source.bgra"
    expected = [(0,0,128,128)]*3 + ranges
    log=(folder/"host.log").read_text(encoding="utf8",errors="replace")
    check(f"RGFX06 连接成功，种子 {seed}" in log and "RGFXPASS" in log.splitlines(),"协议或客体确认不符")
    replies=re.findall(r"^RETURN (\d+) 矩形 \[([\d, ]+)\] 像素 (\d+)$",log,re.M)
    presents=re.findall(r"^PRESENT (\d+) ([a-f0-9]{16})$",log,re.M)
    check(len(replies)==len(presents)==len(expected),"回传或确认次数不符")
    received_hash=hashlib.sha256()
    gpu_hash=hashlib.sha256()
    source_hash=hashlib.sha256()
    preview=[]
    sizes=[]
    for seq,rect in enumerate(expected,2):
        idx=seq-2
        seq_txt, bounds, n = replies[idx]
        check(int(seq_txt)==seq and tuple(map(int,bounds.split(",")))==rect and
              int(n)==rect[2]*rect[3]*4,"GPU 输出的变化范围不符")
        check(int(presents[idx][0])==seq and
              re.search(fr"^(DRAW|TEXTURE) {seq} .*摘要 {presents[idx][1]}$",log,re.M),
              "客体确认摘要与 GPU 读回不符")
        orig=(folder/f'frame-{seq}.bgra').read_bytes()
        pixels=(received/f'frame-{seq}.bgra').read_bytes()
        check(len(orig)==FRAME and orig==pixels,f"第 {seq} 帧回传不同")
        if seq<=7:
            preview.append(pixels)
        if seq>=5:
            source_hash.update(pixels)
        received_hash.update(pixels)
        gpu_hash.update(orig)
        sizes.append(int(n))
    bmp=(received/"display.bmp").read_bytes()
    validate_preview(bmp,preview)
    if generated:
        check(len(ranges)==TOTAL and source_hash.hexdigest()==digest(source), "原始输入与客体结果不一致")
    else:
        verify_pixels(folder,log,True)
    return dict(seed=seed,frames=len(expected),pixel_bytes=sum(sizes),rect_bytes=len(expected)*8,
                full_bytes=FRAME*len(expected),zero_updates=sizes.count(0),texture_bytes=sum(sizes[3:]),
                original_texture_sha256=digest(source) if generated else None,
                returned_texture_sha256=source_hash.hexdigest(),gpu_sha256=gpu_hash.hexdigest(),
                received_sha256=received_hash.hexdigest(),preview_sha256=hashlib.sha256(bmp).hexdigest())


def run(folder):
    folder.mkdir(exist_ok=True,parents=True)
    short=check_session(folder/"display",False)
    with tempfile.TemporaryDirectory(dir=folder) as temp:
        stream=check_session(Path(temp)/"stream",True)
    result=dict(mode="Windows loopback",protocol="RGFX06",client_sha256=digest(CLIENT),
                host_sha256=digest(HOST), six_frames=short,stream=stream)
    (folder/"display.json").write_text(json.dumps(result,indent=2)+"\n",encoding="utf8",newline="\n")
    print(f"两组共 {short['frames']+stream['frames']} 帧像素逐字节一致，长序列返回 {stream['pixel_bytes']} 字节像素")
    print(folder)


if __name__=='__main__':
    run(Path(sys.argv[1]) if len(sys.argv)>1 else ROOT/"artifacts"/("pixel-return-"+secrets.token_hex(5)))
