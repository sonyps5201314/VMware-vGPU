"""把两份 JKLoadProbe 作为数据封装进 OC4VM 副本，独立回读。保持 EFI 不变，不安装或加载驱动。"""

import argparse
import hashlib
import json
import plistlib
import re
import struct
import subprocess
import tempfile
import time
import uuid
import zipfile
from contextlib import contextmanager, suppress
from datetime import datetime
from pathlib import Path

from prepare_tahoe import ARCHIVE_HASH, CACHE, OC, RELEASE, ROOT, check, digest
from tahoe_probe import preflight
from tahoe_ssh import command, guest_info, session

SEVEN = Path(r"C:\Program Files\7-Zip\7z.exe")
RECORD = ROOT / "evidence/2026-12-13/kext-probe/variant-builds.json"
DATA = "OC4VM/DriverTests"
BUNDLE = "JKLoadProbe.kext"
SAMPLES = {"code-only": "1.0.0", "version-only": "1.0.1"}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def payload(folder, label):
    ref = json.loads(RECORD.read_bytes())[label]
    files = {
        f"{BUNDLE}/{name}": (folder / label / BUNDLE / name).read_bytes() for name in ref["sha256"]
    }
    for name, h in ref["sha256"].items():
        check(sha(files[f"{BUNDLE}/{name}"]) == h, "驱动与实验记录不匹配")
    info = plistlib.loads(files[f"{BUNDLE}/Contents/Info.plist"])
    check(
        info["CFBundleIdentifier"] == "local.jk.JKLoadProbe"
        and info["CFBundleVersion"] == SAMPLES[label],
        "驱动版本不符",
    )
    raw = files[f"{BUNDLE}/Contents/MacOS/JKLoadProbe"]
    magic, cpu, _, kind, n, size = struct.unpack_from("<6I", raw)
    check((magic, cpu, kind) == (0xFEEDFACF, 0x1000007, 0xB), "扩展架构不符")
    at = 32
    ids = []
    for _ in range(n):
        tag, length = struct.unpack_from("<II", raw, at)
        check(8 <= length <= len(raw) - at, "载入命令越界")
        if tag == 27:
            ids.append(str(uuid.UUID(bytes=raw[at + 8 : at + 24])).upper())
        at += length
    check(at == 32 + size and ids == [ref["uuid"]], "UUID 不符")
    meta = {"sample": label, "version": SAMPLES[label], "boot_enabled": False, **ref}
    files["manifest.json"] = (json.dumps(meta, indent=2) + "\n").encode()
    return {f"{DATA}/{name}": blob for name, blob in files.items()}


def inventory(image):
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        subprocess.run(
            [SEVEN, "x", "-y", "-o" + tmp, image, r"OPENCORE\EFI", r"OPENCORE\OC4VM"],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            check=True,
            timeout=100,
        )
        root = Path(tmp) / "OPENCORE"
        files = {p.relative_to(root).as_posix(): digest(p) for p in root.rglob("*") if p.is_file()}
        check("EFI/OC/config.plist" in files and "EFI/BOOT/BOOTx64.efi" in files, "缺少引导文件")
        return files


def originals():
    check(RELEASE == "3.0.1" and digest(OC) == ARCHIVE_HASH, "OC4VM 发布包摘要不符")
    with zipfile.ZipFile(OC) as z:
        raw = z.read("vmware/intel/opencore.iso")
        desc = z.read("vmware/intel/opencore.vmdk")
        config = z.read("config/intel/config.plist")
    check(
        len(raw) == 102474 * 512 and raw[64 * 512 + 1024 : 64 * 512 + 1026] == b"H+", "镜像布局有变"
    )
    check(b'RW 102474 FLAT "opencore.iso" 0' in desc, "磁盘描述不符")
    check(
        sha(raw) == digest(CACHE / "tahoe-first-boot/initial/opencore.iso"),
        "与首次启动前的备份不符",
    )
    return raw, desc, sha(config)


def repack(ssh, sftp, base, label, files, dest):
    image = f"{base}/{label}.iso"
    mount = f"{base}/{label}-volume"
    started = time.monotonic()
    command(ssh, ["/bin/cp", base + "/original.iso", image])
    sftp.mkdir(mount, 0o700)
    reply = command(
        ssh,
        [
            "/usr/bin/hdiutil",
            "attach",
            "-plist",
            "-nobrowse",
            "-noautoopen",
            "-mountpoint",
            mount,
            image,
        ],
        timeout=90,
    )
    try:
        parts = plistlib.loads(reply)["system-entities"]
        check(
            [x["mount-point"] for x in parts if "mount-point" in x] == [mount],
            "未挂载到指定的临时目录",
        )
        check(
            sftp.normalize(mount) == mount and sftp.normalize(mount + "/OC4VM") == mount + "/OC4VM",
            "挂载路径不符",
        )
        for name in (
            DATA,
            f"{DATA}/{BUNDLE}",
            f"{DATA}/{BUNDLE}/Contents",
            f"{DATA}/{BUNDLE}/Contents/MacOS",
        ):
            sftp.mkdir(mount + "/" + name, 0o755)
        for name, data in files.items():
            path = mount + "/" + name
            with sftp.open(path, "wx") as handle:
                handle.write(data)
            sftp.chmod(path, 0o755 if "/MacOS/" in name else 0o644)
    finally:
        command(ssh, ["/usr/bin/hdiutil", "detach", mount], timeout=90)
    elapsed = time.monotonic() - started
    remote = command(ssh, ["/usr/bin/shasum", "-a", "256", image]).decode().split()[0]
    sftp.get(image, str(dest))
    check(digest(dest) == remote, "传回镜像的校验失败")
    return round(elapsed, 3)


@contextmanager
def staging(ssh, sftp):
    base = (
        command(ssh, ["/usr/bin/mktemp", "-d", "/private/tmp/oc-media-XXXXXXXX"]).decode().strip()
    )
    check(re.fullmatch(r"/private/tmp/oc-media-[A-Za-z0-9]{8}", base), "临时目录异常")
    print(base, flush=True)
    try:
        yield base
    finally:
        for name in SAMPLES:
            with suppress(FileNotFoundError):
                sftp.rmdir(f"{base}/{name}-volume")
        for name in ("original", *SAMPLES):
            with suppress(FileNotFoundError):
                sftp.remove(f"{base}/{name}.iso")
        sftp.rmdir(base)


def run(ssh, samples):
    started = time.monotonic()
    folder = CACHE / datetime.now().strftime("oc4vm-check-%Y%m%d-%H%M%S-%f")
    folder.mkdir()
    print(folder, flush=True)
    raw, desc, config_hash = originals()
    source = folder / "original.iso"
    source.write_bytes(raw)
    original = inventory(source)
    check(original["EFI/OC/config.plist"] == config_hash, "基准配置和发布包不一致")
    check(not any(k.startswith(DATA + "/") for k in original), "基准镜像已有同名测试目录")
    report = {
        "guest": guest_info(ssh),
        "revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True
        ).strip(),
        "release": RELEASE,
        "original": sha(raw),
        "config_sha256": config_hash,
        "reference_file_count": len(original),
        "efi_file_count": sum(name.startswith("EFI/") for name in original),
        "boot_enabled": False,
        "variants": {},
    }
    groups = {label: payload(samples, label) for label in SAMPLES}
    with ssh.open_sftp() as sftp, staging(ssh, sftp) as base:
        sftp.put(str(source), base + "/original.iso")
        check(
            command(ssh, ["/usr/bin/shasum", "-a", "256", base + "/original.iso"])
            .decode()
            .split()[0]
            == sha(raw),
            "镜像传输失败",
        )
        for label, files in groups.items():
            t = time.monotonic()
            dest = folder / label
            dest.mkdir()
            image = dest / "opencore.iso"
            elapsed = repack(ssh, sftp, base, label, files, image)
            check(image.stat().st_size == len(raw), "镜像大小变化")
            expected = original | {name: sha(blob) for name, blob in files.items()}
            check(inventory(image) == expected, "原文件或测试包变更，拒绝输出 VMDK")
            (dest / "opencore.vmdk").write_bytes(desc)
            item = {
                "version": SAMPLES[label],
                "image_sha256": digest(image),
                "descriptor_sha256": sha(desc),
                "payload_sha256": {name: sha(blob) for name, blob in files.items()},
                "repack_sec": elapsed,
                "with_transfer_and_verify_sec": round(time.monotonic() - t, 3),
            }
            report["variants"][label] = item
            print(label, elapsed, item["with_transfer_and_verify_sec"], flush=True)
    report["elapsed_sec"] = round(time.monotonic() - started, 3)
    return folder, report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--samples", type=Path, required=True)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    args = parser.parse_args()
    config = preflight(require_media=False)
    with session(config, args.user, args.host_key) as client:
        out, results = run(client, args.samples)
    check(config == preflight(require_media=False), "测试机的引导或磁盘链发生变化")
    (out / "passed.json").write_text(
        json.dumps(results, indent=2) + "\n", encoding="utf8", newline="\n"
    )
    print("离线封包及回读通过", out)
