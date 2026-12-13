"""只在新 Tahoe 测试机完全关机后替换安装介质。保留初始盘和更改前的 VMX。"""
import argparse
import json
import re
import shutil
import subprocess

from check_install_hash import PKG_HASH, ROOT_HASH
from offline_media import DESCRIPTOR, REPORT, main as verify_media
from prepare_tahoe import CACHE, VDISK, check, digest
from tahoe_runtime import VM, OFFLINE, DISKS, vm_list, settings

VMX = VM / "macos.vmx"
PROBE = CACHE / "Tahoe-Probe.iso"


def cold():
    check(VMX not in vm_list() and not any(VM.glob("*.lck")) and
          not any(VM.glob("*.vmss")) and not any(VM.glob("*.vmsn")) and
          not any(VM.glob("*.REDO_*")), "仅可对没有挂起状态、快照或活动锁的关机测试机换盘")


def update(text):
    cfg = settings(text)
    check(all(cfg[k] == v for k,v in DISKS.items()), "只支持从初始配置切换")
    check(not cfg.get("sata0:1.redo"), "旧安装盘的临时文件仍在使用")
    for key in ("sata0:1.filename", "sata0:2.filename"):
        text, n = re.subn(r'(?im)^(\s*'+re.escape(key)+r'\s*=\s*")'+
                          re.escape(DISKS[key])+r'"', r'\g<1>'+OFFLINE[key]+'"', text)
        check(n == 1, f"无法唯一替换 {key}")
    new = settings(text)
    check(new == {**cfg, **OFFLINE}, "存在超出范围的配置改动")
    return text


def main(apply):
    cold()
    before = VMX.read_bytes()
    after = update(before.decode("utf-8")).encode("utf-8")
    check(DESCRIPTOR.name == OFFLINE["sata0:1.filename"] and PROBE.name == OFFLINE["sata0:2.filename"],
          "离线文件名变化")
    for file in ("macos.vmdk", "opencore.vmdk", "Tahoe-Recovery.vmdk"):
        subprocess.run([VDISK, "-e", VM/file], check=True)
    results = json.loads((CACHE / "offline/hash-check.json").read_bytes())
    media = json.loads(REPORT.read_bytes())
    check(results["image_sha256"] == media["image_sha256"] and
          results["package"]["sha256"] == media["package_sha256"] == PKG_HASH and
          results["xar_rsa_verified"] and results["apple_root_sha256"] == ROOT_HASH,
          "离线镜像没有通过 Apple 签名和分块复核")
    verify_media(True)
    probe = VM / PROBE.name
    check(PROBE.is_file() and not probe.exists(), "源光盘缺失或目标光盘已经存在")
    if not apply:
        print("关机、介质和配置检查通过，尚未更改 VMX")
        return
    cold()
    saved = CACHE / "tahoe-first-boot" / "before-offline"
    saved.mkdir(exist_ok=False)
    for name in (VMX.name, "macos.nvram", "vmware.log", "initial-sha256.json"):
        shutil.copy2(VM / name, saved / name)
        check(digest(VM/name) == digest(saved/name), "备份核对失败")
    with probe.open("xb") as dst:
        dst.write(PROBE.read_bytes())
    check(digest(probe) == digest(PROBE), "测试光盘摘要不符")
    tmp = VMX.with_suffix(".vmx.new")
    with tmp.open("xb") as out:
        out.write(after)
    cold()
    check(VMX.read_bytes() == before and tmp.read_bytes() == after, "配置并发更改，保留原件")
    tmp.replace(VMX)
    check(VMX.read_bytes() == after, "VMX 回读失败")
    print("已切换新测试机的安装盘和光盘，未更改系统盘", VMX)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--apply", action="store_true")
    main(ap.parse_args().apply)
