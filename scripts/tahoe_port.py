"""在单独进程验证已加载的 JK 加速器端口与原版 Reims 插件的初始化结果。"""

import argparse
import json
import re
import subprocess
import time
from datetime import datetime
from pathlib import Path

from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_driver import KERNEL, Guest, staging, write
from tahoe_metal import ACCEL_HEADER, METAL_HEADER, REV, UPSTREAM
from tahoe_probe import preflight
from tahoe_ssh import guest_info, session

REFERENCE = ROOT / "evidence/2026-12-13/accelerator/metal.json"
PLUGIN = "Reims.bundle/Contents/MacOS/reims-graphics"


def iogpu_type():
    source = subprocess.check_output(
        ["git", "show", REV + ":guest/kext/src/RgfxAccelerator.hpp"], cwd=UPSTREAM
    )
    values = re.findall(
        rb"^static const UInt32 kRgfxIOGPUDeviceUserClientType = (\d+);", source, re.MULTILINE
    )
    check(len(values) == 1 and int(values[0]) == 5, "上游 IOGPU 客户端类型发生变化")
    return int(values[0])


def sources(directory):
    expected = json.loads(REFERENCE.read_bytes())
    check(expected["reims_revision"] == REV, "上游基准版本不符")
    files = {
        "Accelerator.h": ACCEL_HEADER,
        "MetalNode.h": METAL_HEADER,
        "Window.h": KERNEL / "JKVgpuBridge/Window.h",
        "RgfxUserClientABI.hpp": UPSTREAM / "guest/kext/src/RgfxUserClientABI.hpp",
        "PortCheck.m": ROOT / "guest-metal/PortCheck.m",
    }
    for name in ("Reims.bundle/Contents/Info.plist", PLUGIN):
        path = directory / name
        check(digest(path) == expected["binaries"][name], "待测插件与已核对的基准不同")
        files[name] = path
    return files


def inspect(ssh, files, out, *, metal=False):
    guest = Guest(ssh, None)
    info = {"boot": guest.boot(), "guest": guest_info(ssh), "reims": REV, "hashes": {}}
    with ssh.open_sftp() as sftp, staging(ssh, sftp) as base:
        for part in ("Reims.bundle", "Reims.bundle/Contents", "Reims.bundle/Contents/MacOS"):
            sftp.mkdir(base + "/" + part, 0o700)
        for name, path in files.items():
            remote = base + "/" + name
            sftp.put(str(path), remote)
            info["hashes"][name] = digest(path)
            check(
                guest.read("/usr/bin/shasum", "-a", "256", remote).split()[0] == digest(path),
                "上传源文件或插件摘要不符",
            )
        sftp.chmod(base + "/" + PLUGIN, 0o700)
        binary = base + "/port-check"
        guest.read(
            "/usr/bin/xcrun",
            "clang",
            "-arch",
            "x86_64",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fobjc-arc",
            f"-DJK_IOGPU_DEVICE_TYPE={iogpu_type()}",
            base + "/PortCheck.m",
            "-framework",
            "Foundation",
            "-framework",
            "IOKit",
            "-framework",
            "Metal",
            "-o",
            binary,
        )
        sftp.get(binary, str(out / "port-check"))
        info["binary"] = digest(out / "port-check")
        check(
            info["binary"] == guest.read("/usr/bin/shasum", "-a", "256", binary).split()[0],
            "检查程序摘要不符",
        )
        args = [binary, base + "/Reims.bundle"]
        if metal:
            args.append("--metal")
        code, stdout, stderr = guest.execute(args, allow_failure=True, timeout=25)
        info.update(rc=code, stderr=stderr[:600])
        write(out / "result.json", info)
        check(code == 0, f"检查程序退出 {code}，见 {out}")
        result = json.loads(stdout)
        info["result"] = result
        pid = re.search(r"PortCheck pid=(\d+)", stderr)
        check(pid and result["pid"] == int(pid[1]), "日志进程号不符")
        time.sleep(1)
        text = guest.read(
            "/usr/bin/log",
            "show",
            "--last",
            "2m",
            "--style",
            "compact",
            "--info",
            "--predicate",
            f'processIdentifier == {pid[1]} AND eventMessage CONTAINS "RGFX:"',
        )
        info["messages"] = [line for line in text.splitlines() if "RGFX:" in line][:6]
        write(out / "result.json", info)
        check(
            result["bridge_status"] == result["reopen_status"] == 0
            and result["bridge_type"] == 0x4A4B0001,
            "本项目的加速器端口未能打开或重新打开",
        )
        check(
            result["entry"] and result["parent"] and result["entry"] != result["parent"],
            "加速器父子节点不符",
        )
        check(guest.boot() == info["boot"], "测试期间发生重启")
        check(
            bool(result["compat"]) == metal and result["base_type"] == iogpu_type(),
            "目标节点或客户端不符",
        )
        if metal:
            verify_queries(result["queries"])
    return info


def verify_queries(queries):
    check(
        all(queries.get(key) == 0 for key in ("open", "device_status", "config_status", "close")),
        "设备客户端打开、查询或关闭失败",
    )
    check(
        queries.get("device_bytes") == 536
        and queries.get("config_bytes") == 64
        and queries.get("device_match")
        and queries.get("config_match"),
        "设备应答尺寸或内容不符",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    parser.add_argument(
        "--metal", action="store_true", help="在 JKVgpuMetal 节点上验证类型 5 的两次查询"
    )
    parser.add_argument(
        "--metal-build", type=Path, required=True, help="含已验证 Reims.bundle 的本地构建目录"
    )
    opts = parser.parse_args()
    files = sources(opts.metal_build)
    out = CACHE / datetime.now().strftime("port-test-%Y%m%d-%H%M%S-%f")
    out.mkdir()
    print(out, flush=True)
    cfg = preflight(require_media=False)
    with session(cfg, opts.user, opts.host_key) as ssh:
        result = inspect(ssh, files, out, metal=opts.metal)
    check(cfg == preflight(require_media=False), "虚拟机状态或磁盘链变化")
    print(result["result"], result["messages"], flush=True)


if __name__ == "__main__":
    main()
