"""只读核对首次启动后的 Tahoe 虚拟机。安装成功必须另取客体内版本证据。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
from prepare_tahoe import CACHE, NAME, TEMPLATE, check, digest, VDISK

VM = Path(r"F:\Virtual Machines") / NAME
VMRUN = VDISK.with_name("vmrun.exe")
INITIAL = CACHE / "tahoe-first-boot" / "initial"
MEDIA = ("Tahoe-Recovery.vmdk", "Tahoe-Recovery-flat.vmdk", "Tahoe-Client.iso")
DISKS = {"sata0:0.filename":"macos.vmdk", "sata0:1.filename":"Tahoe-Recovery.vmdk",
         "sata0:2.filename":"Tahoe-Client.iso", "usb_xhci:0.filename":"opencore.vmdk"}
OFFLINE = {**DISKS, "sata0:1.filename":"Tahoe-26.7.3-25G342.vmdk", "sata0:2.filename":"Tahoe-Probe.iso"}
INSTALLED = {k:v for k,v in OFFLINE.items() if k != "sata0:1.filename"}
DISPLAY_ISO = "Tahoe-Display.iso"
TOOLS_ISO = VMRUN.with_name("darwin.iso")
TOOLS_SHA256 = "e0c96286f376b30e2c2362bd991709f0f6bc6ebd911be4056a58da8698c49236"
DIAG_DIR = "diagnostic-intel-301"
DIAG_DISK = DIAG_DIR + "/opencore.vmdk"
DIAG_PLIST = "c36d89ff5ade6ff39d01484c653634426655a21bcedc545d2f4146702566746a"


def diagnostic_boot(config):
    if config.get("usb_xhci:0.filename", "").replace("\\", "/") != DIAG_DISK:
        return False
    check(config.get("nvram", "").replace("\\", "/") == DIAG_DIR + "/macos.nvram",
          "诊断机应使用独立的 NVRAM")
    base = VM / DIAG_DIR
    check(base.resolve() == VM.resolve() / DIAG_DIR, "诊断目录指向其他位置")
    for name in ("opencore.vmdk", "opencore.iso", "macos.nvram"):
        p = base / name
        check(p.is_file() and p.resolve() == base.resolve() / name, "诊断文件异常")
    descriptor = (base / "opencore.vmdk").read_text(encoding="utf8")
    extents = re.findall(r'^(?:RW|RDONLY|NOACCESS)\s+[^\n]+', descriptor, re.M)
    check(extents == ['RW 102474 FLAT "opencore.iso" 0']
          and 'parentCID=ffffffff' in descriptor and 'parentFileNameHint' not in descriptor
          and (base / "opencore.iso").stat().st_size == 102474 * 512, "诊断盘描述不符")
    return True


def optical_media(name):
    if Path(name)==TOOLS_ISO:
        return "tools"
    for filename,kind in [(DISPLAY_ISO,"display"),(INSTALLED["sata0:2.filename"],"probe")]:
        if name==filename or Path(name) in (VM/filename,CACHE/filename):
            return kind
    return None


def drives_for(config):
    return {k:v for k,v in config.items() if re.fullmatch(
        r"(?:(?:sata|scsi|ide|nvme)\d+|usb_xhci\d*):\d+\.filename",k)}


def installed(drives):
    return (set(drives) == set(INSTALLED)
            and optical_media(drives["sata0:2.filename"]) is not None
            and re.fullmatch(r"macos(?:-[0-9]{6})?\.vmdk",drives["sata0:0.filename"]) is not None
            and (re.fullmatch(r"opencore(?:-[0-9]{6})?\.vmdk",drives["usb_xhci:0.filename"]) is not None
                 or drives["usb_xhci:0.filename"].replace("\\", "/") == DIAG_DISK))


def settings(vmx):
    config = {}
    for match in re.finditer(r'^\s*([^\s=]+)\s*=\s*(?:"([^"\n]*)"|(\w+))', vmx, re.M):
        key = match[1].lower()
        check(key not in config, f"重复配置 {key}")
        config[key] = match[2] if match[2] is not None else match[3]
    check(config.get("displayname") == NAME and config.get("firmware") == "efi", "测试机身份不符")
    drives = drives_for(config)
    if installed(drives):
        check(config.get("sata0:1.present","FALSE").upper() == "FALSE", "未完整卸下安装盘")
    else:
        check(drives in (DISKS, OFFLINE), "出现未登记的磁盘组合，停止自动操作")
        check(config.get("sata0:1.mode") == "independent-nonpersistent", "安装盘必须使用非持久模式")
    check(config.get("sata0:2.devicetype") == "cdrom-image", "客户端必须是光盘")
    return config


def vm_list():
    r = subprocess.run([VMRUN, "-T","ws","list"], capture_output=True, timeout=15,check=True)
    return [Path(x.decode("utf-8", errors="replace").strip()) for x in r.stdout.splitlines()
            if x.lower().strip().endswith(b".vmx")]


def vmx_pids():
    # 这台宿主机上曾观察到 vmrun list 漏报，另查匹配完整 VMX 路径的进程。
    cmd = ('Get-CimInstance Win32_Process -Filter "Name=\'vmware-vmx.exe\'" -ErrorAction Stop | '
           'Where-Object { $_.CommandLine -and $_.CommandLine.IndexOf($env:VGPU_CHECK_VMX,'
           '[StringComparison]::OrdinalIgnoreCase) -ge 0 } | Select-Object -ExpandProperty ProcessId')
    out = subprocess.check_output(["powershell.exe","-NoProfile","-NonInteractive","-Command",cmd],
                                  env={**os.environ,"VGPU_CHECK_VMX":str(VM/"VMware-vGPU-Tahoe26.vmx")},timeout=20)
    return [int(v) for v in out.splitlines() if v.strip()]


def chain(leaf, base):
    names = []
    expected = None
    while True:
        check(leaf not in names and len(names) < 128, "增量磁盘链存在循环或层数异常")
        check(re.fullmatch(re.escape(Path(base).stem)+r"(?:-[0-9]{6})?\.vmdk", leaf),
              "快照父盘名不属于测试机")
        file = VM / leaf
        check(file.is_file() and file.resolve().parent == VM.resolve(), "增量盘指向其他目录")
        names.append(leaf)
        with file.open("rb") as f:
            head = f.read(512)
            if head[:4] == b"KDMV":
                pos, count = struct.unpack_from("<QQ", head, 28)
                check(0 < pos <= 2048 and 0 < count <= 128, "VMDK 描述区异常")
                f.seek(pos*512)
                data = f.read(count*512).split(b"\0",1)[0]
            else:
                check(leaf == "opencore.vmdk" and head.startswith(b"# Disk DescriptorFile"),
                      "未识别的磁盘布局")
                data = head
        fields = dict(re.findall(r'^(CID|parentCID|parentFileNameHint)\s*=\s*"?([^"\r\n]+)',
                                 data.decode("utf8"), re.M))
        check(re.fullmatch(r"[0-9a-fA-F]{8}",fields.get("CID","")), "磁盘缺少 CID")
        check(expected is None or fields["CID"] == expected, "快照与父盘 CID 不一致")
        expected = fields.get("parentCID")
        if leaf == base:
            check(expected == "ffffffff" and "parentFileNameHint" not in fields, "基础磁盘异常")
            return names
        check(expected and expected != "ffffffff", "增量盘缺失父盘信息")
        leaf = fields.get("parentFileNameHint","")


def status():
    vmx = VM / "VMware-vGPU-Tahoe26.vmx"
    cfg = settings(vmx.read_text(encoding="utf-8-sig"))
    profile = drives_for(cfg)
    verbose = diagnostic_boot(cfg)
    if profile == OFFLINE:
        descriptor = VM / profile["sata0:1.filename"]
        image = descriptor.with_suffix(".img")
        report = json.loads(descriptor.with_suffix(".json").read_bytes())
        check(digest(descriptor) == report["descriptor_sha256"], "离线盘描述已变化")
        check(image.stat().st_size == report["image_bytes"], "离线镜像长度不符")
    cd = profile["sata0:2.filename"]
    kind = optical_media(cd)
    if kind == "tools":
        check(TOOLS_ISO.resolve()==TOOLS_ISO and digest(TOOLS_ISO)==TOOLS_SHA256,
              "VMware Tools 光盘版本或路径发生变化")
    elif kind in ("display","probe"):
        media = VM / cd
        check(media.resolve().parent in (VM.resolve(), CACHE.resolve()) and
              digest(media) == digest(CACHE/media.name), "测试光盘与本次构建不同")
    local_disks = [v for k,v in profile.items() if k!="sata0:2.filename"
                   and not (verbose and k=="usb_xhci:0.filename")]
    for name in (*TEMPLATE, *MEDIA, *local_disks):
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
    pids = vmx_pids()
    check(len(pids) <= 1, "新测试机活动进程数不符")
    running = vmx in paths or bool(pids and (VM/"VMware-vGPU-Tahoe26.vmx.lck").exists())
    chains = {port:([DIAG_DISK] if verbose and port=="usb_xhci:0.filename" else chain(profile[port],DISKS[port]))
              for port in ("sata0:0.filename","usb_xhci:0.filename")}
    log = (VM / "vmware.log").read_text(encoding="utf-8",errors="replace")
    efi = [x.split("Guest: ",1)[1] for x in log.splitlines() if "Guest: About to do EFI boot:" in x]
    check(efi, "未找到固件引导记录")
    return dict(vm=NAME, running=running, diagnostic_efi=DIAG_PLIST if verbose else None,
                total_running=len(set(paths)|({vmx} if running else set())),
                vmrun_listed=vmx in paths, vmx_pids=pids, disks=profile, optical_media=kind,
                boot=efi, chains=chains, disk_bytes=(VM/profile["sata0:0.filename"]).stat().st_size,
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
