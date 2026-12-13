"""只读核对首次启动后的 Tahoe 虚拟机。安装成功必须另取客体内版本证据。"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
from prepare_tahoe import CACHE, NAME, TEMPLATE, check, digest, VDISK

VM = Path(r"F:\Virtual Machines") / NAME
VMRUN = VDISK.with_name("vmrun.exe")
INITIAL = CACHE / "tahoe-first-boot" / "initial"
MEDIA = ("Tahoe-Recovery.vmdk", "Tahoe-Recovery-flat.vmdk", "Tahoe-Client.iso")
DISKS = {"sata0:0.filename":"macos.vmdk", "sata0:1.filename":"Tahoe-Recovery.vmdk",
         "sata0:2.filename":"Tahoe-Client.iso", "usb_xhci:0.filename":"opencore.vmdk"}
OFFLINE = {**DISKS, "sata0:1.filename":"Tahoe-26.7.3-25G342.vmdk", "sata0:2.filename":"Tahoe-Probe.iso"}


def settings(vmx):
    config = {}
    for match in re.finditer(r'^\s*([^\s=]+)\s*=\s*(?:"([^"\n]*)"|(\w+))', vmx, re.M):
        key = match[1].lower()
        check(key not in config, f"重复配置 {key}")
        config[key] = match[2] if match[2] is not None else match[3]
    check(config.get("displayname") == NAME and config.get("firmware") == "efi", "测试机身份不符")
    drives = {k:v for k,v in config.items() if re.fullmatch(
        r"(?:(?:sata|scsi|ide|nvme)\d+|usb_xhci\d*):\d+\.filename",k)}
    check(drives in (DISKS, OFFLINE), "出现未登记的磁盘组合，停止自动操作")
    check(config.get("sata0:1.mode") == "independent-nonpersistent", "安装盘必须使用非持久模式")
    check(config.get("sata0:2.devicetype") == "cdrom-image", "客户端必须是光盘")
    return config


def vm_list():
    r = subprocess.run([VMRUN, "-T","ws","list"], capture_output=True, timeout=15,check=True)
    return [Path(x.decode("utf-8", errors="replace").strip()) for x in r.stdout.splitlines()
            if x.lower().strip().endswith(b".vmx")]


def status():
    vmx = VM / "macos.vmx"
    cfg = settings(vmx.read_text(encoding="utf-8-sig"))
    profile = OFFLINE if cfg["sata0:1.filename"] == OFFLINE["sata0:1.filename"] else DISKS
    if profile == OFFLINE:
        descriptor = VM / profile["sata0:1.filename"]
        image = descriptor.with_suffix(".img")
        report = json.loads(descriptor.with_suffix(".json").read_bytes())
        check(digest(descriptor) == report["descriptor_sha256"], "离线盘描述已变化")
        check(image.stat().st_size == report["image_bytes"], "离线镜像长度不符")
        check(digest(VM/profile["sata0:2.filename"]) == digest(CACHE/"Tahoe-Probe.iso"),
              "离线测试光盘与本次构建不同")
    for name in (*TEMPLATE, *MEDIA):
        file = VM / name
        check(file.is_file() and file.resolve().parent == VM.resolve(),f"不是本机独立文件 {name}")
    for name, backing in (("opencore.vmdk","opencore.iso"),
                          ("Tahoe-Recovery.vmdk","Tahoe-Recovery-flat.vmdk")):
        descriptor = (VM / name).read_text(encoding="utf8")
        extents = re.findall(r'^(?:RW|RDONLY|NOACCESS)\s+(\d+)\s+FLAT\s+"([^"]+)"\s+0\s*$',descriptor,re.M)
        check(extents == [(str((VM/backing).stat().st_size//512),backing)], f"磁盘描述不符 {name}")
    baseline = json.loads((VM / "initial-sha256.json").read_bytes())
    for name in MEDIA:
        check(digest(VM/name) == baseline[name], f"初始介质已变化 {name}")
    if INITIAL.exists():
        for name in (*TEMPLATE, "Tahoe-Recovery.vmdk"):
            check(digest(INITIAL/name) == baseline[name], f"备份与初始摘要不一致 {name}")
    paths = vm_list()
    log = (VM / "vmware.log").read_text(encoding="utf-8",errors="replace")
    efi = [x.split("Guest: ",1)[1] for x in log.splitlines() if "Guest: About to do EFI boot:" in x]
    check(efi, "未找到固件引导记录")
    return dict(vm=NAME, running=vmx in paths, total_running=len(paths), disks=profile,
                boot=efi, disk_bytes=(VM/"macos.vmdk").stat().st_size,
                host_free_bytes=shutil.disk_usage(VM).free,
                vmx_hash=hashlib.sha256(vmx.read_bytes()).hexdigest(),
                recovery_disk_mode=cfg.get("sata0:1.mode"), initial_media_match=True,
                initial_backup_match=INITIAL.exists())


if __name__ == "__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--require-running",action="store_true")
    args=parser.parse_args()
    info = status()
    if args.require_running:
        check(info["running"],"测试机没有运行")
    print(json.dumps(info, ensure_ascii=False, indent=2))
