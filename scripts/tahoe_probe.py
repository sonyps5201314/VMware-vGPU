"""核对新测试机地址和光盘，记录一次来自该地址的 Reims GPU 回读。"""
import argparse
from datetime import datetime, timezone
import io
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import socket
import subprocess

from client_test import HOST, CLIENT
from prepare_tahoe import CACHE, check, digest
from tahoe_runtime import VM, settings, status, OFFLINE, installed
from verify_draw import verify_pixels

LEASES = Path(r"C:\ProgramData\VMware\vmnetdhcp.leases")


def active_lease(records, mac, net, now):
    def timestamp(block, name):
        match = re.search(rf"\b{name}\s+\d\s+([0-9/]+ [0-9:]+);", block)
        check(match, "租约时间字段缺失")
        return datetime.strptime(match[1], "%Y/%m/%d %H:%M:%S").replace(tzinfo=timezone.utc)

    leases = {}
    for ip, body in re.findall(r"\blease\s+([\d.]+)\s*\{([^}]+)\}", records):
        address = ipaddress.IPv4Address(ip)
        if address in net:
            leases[address] = body
    candidates = []
    for ip, body in leases.items():
        hardware = re.search(r"\bhardware\s+ethernet\s+([a-fA-F0-9:]+);", body)
        if not hardware or hardware[1].lower() != mac.lower():
            continue
        if timestamp(body, "starts") <= now < timestamp(body, "ends"):
            candidates.append(ip)
    check(len(candidates) == 1, "没有唯一有效的测试机 DHCP 租约")
    return str(candidates[0])


def preflight(require_media=True):
    import pycdlib
    from finder_iso import APP, DISPLAY_ISO, ISO

    info = status()
    check(info["running"] and (info["disks"] == OFFLINE or installed(info["disks"])),
          "目标机或 Finder 测试光盘未就绪")
    cfg = settings((VM/"macos.vmx").read_text(encoding="utf-8-sig"))
    check(cfg.get("ethernet0.connectiontype") == "nat" and
          cfg.get("ethernet0.present","").upper() == "TRUE", "测试机的 NAT 网卡未启用")
    mac = cfg["ethernet0.generatedaddress"]
    adapter = subprocess.check_output([
        "powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
        "Get-NetIPAddress -InterfaceAlias 'VMware Network Adapter VMnet8' -AddressFamily IPv4 "
        "| ForEach-Object { $_.IPAddress + '/' + $_.PrefixLength }"
    ], timeout=20, text=True).strip()
    host = ipaddress.IPv4Interface(adapter)
    check(host.ip.is_private and not host.ip.is_loopback, "VMnet8 本机地址不符")
    peer = active_lease(LEASES.read_text(encoding="ascii", errors="replace"),
                        mac, host.network, datetime.now(timezone.utc))
    check(peer != str(host.ip), "不能将宿主地址当作客体")
    if not require_media:
        return dict(host_ip=str(host.ip),peer=peer,boot=info["boot"],vmx_pids=info["vmx_pids"],chains=info["chains"],
                    diagnostic_efi=info["diagnostic_efi"])
    check(info["optical_media"] in ("display","probe"),"当前不是图形测试光盘，未开启监听")
    media = DISPLAY_ISO if info["optical_media"] == "display" else ISO
    iso = pycdlib.PyCdlib()
    iso.open(str(media))
    try:
        buf = io.BytesIO()
        iso.get_file_from_iso_fp(buf, rr_path=f"/{APP}/Contents/Resources/endpoint.txt")
    finally:
        iso.close()
    endpoint = buf.getvalue().decode("ascii").strip()
    check(endpoint == f"{host.ip}:43726","VMnet8 地址与光盘不同")
    return dict(endpoint=endpoint, peer=peer, iso_sha256=digest(media),
                protocol="RGFX06" if media == DISPLAY_ISO else "RGFX03",
                vmx_hash=info["vmx_hash"], boot=info["boot"])


def check_rejected_source():
    # 在回环地址测试，确保来源不符的客户端没有拿到种子，宿主仍在等目标客体。
    with subprocess.Popen([HOST,"1","--listen","127.0.0.1:0","--peer","127.0.0.2"],
                          stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as p:
        try:
            line = p.stdout.readline().decode().strip()
            check(line.startswith("LISTEN 127.0.0.1:"), "本机监听失败")
            endpoint = ("127.0.0.1", int(line.rsplit(":", 1)[1]))
            for _ in range(2):
                with socket.create_connection(endpoint, timeout=3) as s:
                    check(s.getsockname()[0] == "127.0.0.1", "意外的回环来源")
                    try:
                        s.sendall(b"RGFX03\n")
                        check(not s.recv(1), "错误来源取得了测试种子")
                    except (ConnectionResetError, ConnectionAbortedError):
                        pass
                check(p.poll() is None, "错误来源消耗了监听机会")
        finally:
            if p.poll() is None:
                p.terminate()


def run(loopback=False, start_guest=None):
    if loopback:
        check_rejected_source()
    cfg = dict(endpoint="127.0.0.1:0",peer="127.0.0.1") if loopback else preflight()
    mode = "loopback" if loopback else "vmnet8"
    folder = CACHE / datetime.now().strftime(mode+"-%Y%m%d-%H%M%S-%f")
    folder.mkdir(exist_ok=False)
    seed = secrets.randbelow(127)+1
    print(folder, flush=True)
    with (folder/"host.log").open("xb") as log, subprocess.Popen(
            [HOST,str(seed),"--listen",cfg["endpoint"],"--peer",cfg["peer"]],
            stdout=subprocess.PIPE, stderr=log,
            env={**os.environ,"VGPU_CAPTURE_DIR":str(folder)}) as p:
        try:
            line = p.stdout.readline().decode().strip()
            check(line.startswith("LISTEN "), "宿主未进入监听状态")
            address = line.split()[1]
            if loopback:
                client = subprocess.run([CLIENT,address],capture_output=True,check=True,timeout=35)
                check(b"RGFXPASS" in client.stdout, "本机对照程序未完成")
            else:
                check(address == cfg["endpoint"], "宿主监听地址不符")
                if start_guest is None:
                    label="VGPUDISPLAY" if cfg["protocol"]=="RGFX06" else "VGPUPROBE"
                    print(f"90 秒内从新测试机的 {label} 光盘打开 VMware vGPU.app",flush=True)
                else:
                    start_guest(cfg,folder)
            check(p.wait(timeout=130) == 0, "宿主没有完成本次测试")
        finally:
            if p.poll() is None:
                p.kill()
    if not loopback:
        check(preflight() == cfg, "测试期间虚拟机引导、租约或介质变化")
    text = (folder/"host.log").read_text(encoding="utf8", errors="replace")
    check(re.findall(r"^接入 ([0-9.]+):\d+$",text,re.M) == [cfg["peer"]], "实际连接来源不符")
    protocol=cfg.get("protocol","RGFX03")
    check("RGFXPASS" in text.splitlines() and f"{protocol} 连接成功，种子 {seed}" in text,
          "缺少本轮协议确认")
    records = re.findall(r"^序列 (\d+) 对象 (\d+) 值 (\d+) GPU (\d+)\.\.(\d+) 已校验 65536 字节，客体确认$",
                         text,re.M)
    check(len(records) == 7, "未完整接收七次确认")
    for i, values in enumerate(records,1):
        seq, obj, value, start, end = map(int, values)
        check((seq,obj,value) == (i,i+200,(seed+29*i)%256) and end >= start,
              "提交顺序、数据或时间戳不符")
    reported, frames = verify_pixels(folder, text, True)
    check(reported == seed and len(frames) == 6, "帧数或测试种子不同")
    if protocol=="RGFX06":
        confirms=re.findall(r"^PRESENT (\d+) ([0-9a-f]{16})$",text,re.M)
        check(confirms==[(str(r["sequence"]),r["fnv64"]) for r in frames],
              "未收到客体全部画面重建确认")
    result = dict(mode=mode, connection=cfg, host_sha256=digest(HOST), seed=seed,
                  host_log_sha256=digest(folder/"host.log"), confirmations=7, frames=frames)
    (folder/"probe.json").write_text(json.dumps(result,indent=2)+"\n",encoding="utf8",newline="\n")
    print(mode, "七次确认及六帧独立回读通过", flush=True)
    return folder


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    mode = cli.add_mutually_exclusive_group()
    mode.add_argument("--loopback",action="store_true")
    mode.add_argument("--listen",action="store_true")
    args = cli.parse_args()
    if args.listen or args.loopback:
        run(args.loopback)
    else:
        print(json.dumps(preflight(),indent=2))
