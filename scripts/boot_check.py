"""建立一次性的离线介质试引导机，不带网卡、不含系统盘。"""
from pathlib import Path
import subprocess
import zipfile

from offline_media import (TOOL, descriptor, installer_files, partitions, recovery_files)
from prepare_tahoe import ARCHIVE_HASH, OC, VDISK, check, digest

NAME = "VMware-vGPU-Tahoe26-MediaCheck"
OUT = Path(r"F:\Virtual Machines") / NAME


def main():
    check(digest(OC) == ARCHIVE_HASH, "OC4VM 模板摘要不符")
    OUT.mkdir(exist_ok=False)
    image = OUT / "BootCheck.img"
    subprocess.run([TOOL, "--boot-test", image], check=True)
    sectors = image.stat().st_size // 512
    with image.open("rb") as src:
        hfs, fat = partitions(src, sectors)
        print(installer_files(src, *hfs, boot_test=True))
        print(recovery_files(src, *fat))
    image.with_suffix(".vmdk").write_text(descriptor(sectors, image), encoding="ascii")
    with zipfile.ZipFile(OC) as z:
        for file in ("macos.nvram", "opencore.iso", "opencore.vmdk"):
            (OUT / file).write_bytes(z.read("vmware/intel/"+file))
        lines = z.read("vmware/intel/macos.vmx").decode("utf-8-sig").splitlines()
    omit = ("sata0:", "ethernet", "sound.", "serial", "displayName ", "ulm.disableMitigations ")
    clean = [x for x in lines if not x.lstrip().startswith(omit)]
    clean.extend([f'displayName = "{NAME}"', 'ethernet0.present = "FALSE"',
                  'sound.present = "FALSE"', 'sata0:0.present = "TRUE"',
                  'sata0:0.fileName = "BootCheck.vmdk"',
                  'sata0:0.mode = "independent-nonpersistent"',
                  'sata0:0.startConnected = "TRUE"'])
    vmx = OUT / "BootCheck.vmx"
    config = "\n".join(clean)+"\n"
    check("macos.vmdk" not in config and config.count(".fileName =") == 2, "试引导机磁盘不符")
    for file in ("opencore.vmdk", "BootCheck.vmdk"):
        subprocess.run([VDISK, "-e", OUT / file], check=True)
    vmx.write_text(config, encoding="utf8")
    print(vmx)


if __name__ == "__main__":
    main()
