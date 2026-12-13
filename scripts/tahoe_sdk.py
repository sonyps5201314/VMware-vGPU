"""在 Intel Tahoe 的 Apple 工具链上检查内核接口并运行上游队列测试，不装载任何扩展。"""

import argparse
import json
import re
import subprocess
from datetime import datetime

from prepare_tahoe import CACHE, ROOT, check, digest
from tahoe_probe import preflight
from tahoe_ssh import command, guest_info, session

UPSTREAM = ROOT / "reims-vgpu"
KEXT = UPSTREAM / "guest/kext"
WIRE = UPSTREAM / "crates/reims-vgpu-graphics/include"
TESTS = ("control_ring_test", "queue_publish_test")
SOURCES = [
    ROOT / "guest-macos/kernel/QueueABI.cpp",
    WIRE / "reims_graphics_wire.h",
    WIRE / "reims_graphics_wire_sizes.h",
    KEXT / "src/RgfxControlRing.hpp",
    KEXT / "src/RgfxUserClientABI.hpp",
    KEXT / "src/RgfxRegionMapping.hpp",
    KEXT / "src/RgfxQueuePublish.hpp",
    KEXT / "tests/ring_wakeups.hpp",
    *(KEXT / "tests" / (name + ".cpp") for name in TESTS),
]


def verify(ssh):
    def run(*args):
        return command(ssh, list(args), timeout=90).decode().strip()

    info = {
        "guest": guest_info(ssh),
        "sdk": run("/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-version"),
        "compiler": run("/usr/bin/xcrun", "clang++", "--version").splitlines()[0],
        "reims_revision": subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=UPSTREAM, text=True
        ).strip(),
        "source_sha256": {src.name: digest(src) for src in SOURCES},
    }
    base = run("/usr/bin/mktemp", "-d", "/private/tmp/vgpu-sdk-XXXXXXXX")
    check(re.fullmatch(r"/private/tmp/vgpu-sdk-[a-zA-Z0-9]{8}", base), "临时目录错误")
    sdk = run("/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-path")
    compiler = [
        "/usr/bin/xcrun",
        "clang++",
        "-arch",
        "x86_64",
        "-isysroot",
        sdk,
        "-I",
        base,
        "-std=c++17",
        "-O2",
        "-Werror",
    ]
    flags = [
        "-mkernel",
        "-fapple-kext",
        "-fno-exceptions",
        "-fno-rtti",
        "-DKERNEL",
        "-nostdinc",
        "-isystem",
        sdk + "/System/Library/Frameworks/Kernel.framework/Headers",
        "-Wno-deprecated-declarations",
    ]
    with ssh.open_sftp() as sftp:
        try:
            for src in SOURCES:
                dest = base + "/" + src.name
                sftp.put(str(src), dest)
                check(
                    run("/usr/bin/shasum", "-a", "256", dest).split()[0]
                    == info["source_sha256"][src.name],
                    "源文件传输不符",
                )
            obj = base + "/QueueABI.o"
            run(*compiler, *flags, "-c", base + "/QueueABI.cpp", "-o", obj)
            info["kernel_object"] = run("/usr/bin/file", "-b", obj)
            check("x86_64" in info["kernel_object"], "目标架构错误")
            sizes = (WIRE / "reims_graphics_wire_sizes.h").read_text(encoding="utf8")
            for key, macro in [("records", "SIZE"), ("registers", "REGISTER")]:
                info[key] = len(re.findall(rf"^RGFX_WIRE_{macro}\(", sizes, re.MULTILINE))
                check(info[key] > 0, "未找到协议断言")
            print(info["kernel_object"], info["records"], info["registers"], flush=True)
            for name in TESTS:
                exe = base + "/" + name
                run(*compiler, exe + ".cpp", "-o", exe)
                text = run(exe)
                print(text, flush=True)
                check("checks passed" in text and " 0 wakes lost" in text, "队列发布测试失败")
                info[name] = text.splitlines()
        finally:
            for name in [p.name for p in SOURCES] + ["QueueABI.o", *TESTS]:
                try:
                    sftp.remove(base + "/" + name)
                except FileNotFoundError:
                    pass
            sftp.rmdir(base)
    output = CACHE / datetime.now().strftime("tahoe-sdk-%Y%m%d-%H%M%S-%f.json")
    output.write_text(
        json.dumps(info, indent=2, ensure_ascii=False) + "\n", encoding="utf8", newline="\n"
    )
    print(output, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--user", required=True)
    parser.add_argument("--host-key", required=True)
    options = parser.parse_args()
    config = preflight(require_media=False)
    with session(config, options.user, options.host_key) as client:
        verify(client)
