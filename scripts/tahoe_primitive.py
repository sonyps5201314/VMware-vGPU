"""从锁定的 Apple 原版源码构建 Metal 程序，在系统设备上采集 VIX 画面。"""

import hashlib
import plistlib
import re
import shlex
import subprocess
import time
from contextlib import closing

from prepare_tahoe import ROOT, check, digest
from tahoe_cua import Desktop
from tahoe_driver import write
from vm_screen import screen

REV = "a445632927e036b9e10ffa577c6876028092d9af"
TARGET = "01-primitive"
ARGUMENTS = ("02-argbuffers", "03-animation")
INSTANCING = "04-instancing"
DEPTH = ("05-perspective", "06-lighting")
TITLES = {
    TARGET: "01 - Primitive",
    ARGUMENTS[0]: "02 - Argument Buffers",
    ARGUMENTS[1]: "03 - Animation",
    INSTANCING: "04 - Instancing",
    DEPTH[0]: "05 - Perspective",
    DEPTH[1]: "06 - Lighting",
}


def build(g, s, base, folder, sample=TARGET):
    check(sample in TITLES, "未注册的 Apple 示例")
    repo = ROOT / "LearnMetalCPP"
    tar = folder / "sample.tar"
    subprocess.run(
        [
            "git",
            "archive",
            "--format=tar",
            "-o",
            str(tar),
            REV,
            "Makefile",
            "LICENSE.txt",
            "learn-metal/" + sample,
            "metal-cpp",
            "metal-cpp-extensions",
            "build/readme.txt",
        ],
        cwd=repo,
        check=True,
    )
    s.put(str(tar), base + "/sample.tar")
    check(
        digest(tar) == g.read("/usr/bin/shasum", "-a", "256", base + "/sample.tar").split()[0],
        "示例归档传输不符",
    )
    g.read("/usr/bin/tar", "-xf", base + "/sample.tar", "-C", base)
    result = g.read("/usr/bin/make", "-C", base, "build/" + sample)
    (folder / "sample-build.txt").write_text(result + "\n", encoding="utf8", newline="\n")
    exe = base + "/build/" + sample
    s.get(exe, str(folder / sample))
    app = base + "/Primitive.app"
    for branch in ("", "/Contents", "/Contents/MacOS"):
        s.mkdir(app + branch, 0o700)
    info = {
        "CFBundleIdentifier": "org.learnmetal." + ("Primitive" if sample == TARGET else sample),
        "CFBundleExecutable": sample,
        "CFBundleName": sample,
        "CFBundleVersion": "1",
        "CFBundlePackageType": "APPL",
    }
    with s.open(app + "/Contents/Info.plist", "wx") as f:
        f.write(plistlib.dumps(info))
    executable = app + "/Contents/MacOS/" + sample
    g.read("/bin/cp", exe, executable)
    check(
        digest(folder / sample) == g.read("/usr/bin/shasum", "-a", "256", executable).split()[0],
        "应用内可执行文件与编译结果不同",
    )
    src = f"learn-metal/{sample}/{sample}.cpp"
    source = g.read("/usr/bin/shasum", "-a", "256", base + "/" + src).split()[0]
    check(
        source == digest(repo / src),
        "示例源码与工作目录不同",
    )
    frameworks = g.read("/usr/bin/xcrun", "otool", "-L", exe).splitlines()[1:]
    check(
        all("/System/Library/" in r or "/usr/lib/" in r for r in frameworks), "示例链接了非系统库"
    )
    return {
        "repo": REV,
        "tar": digest(tar),
        "source_sha256": source,
        "binary": digest(folder / sample),
        "frameworks": frameworks,
    }


def exercise(g, s, base, folder, renew, sample=TARGET):
    check(sample in TITLES, "未注册的 Apple 示例")
    size = 1024 if sample == DEPTH[1] else 512
    app = base + "/Primitive.app"
    log = base + "/primitive.log"
    with s.open(log, "wx"):
        pass

    def complete_copies():
        # 动画还在写日志，只读观测时已经存在的前缀，不追赶不断增长的文件。
        with s.open(log, "rb") as file:
            length = file.stat().st_size
            check(0 <= length <= 8 * 1024 * 1024, "窗口回读日志大小异常")
            text = file.read(length)
        return len(
            re.findall(
                rb"^LAYER_COPY surface=\d+ bytes=\d+ sha256=[0-9a-f]{64}\n", text, re.MULTILINE
            )
        )

    with (
        screen(g.ssh.get_transport().get_username(), g.login) as capture,
        closing(Desktop(g.ssh)) as ui,
    ):
        ui.initialize()

        def candidates():
            return [
                w
                for w in ui.call("list_windows")["windows"]
                if w["app_name"] == sample
                and w["title"] == TITLES[sample]
                and w.get("is_on_screen")
            ]

        check(not candidates(), "已有同名窗口，停止验收")
        inp, out, _err = g.ssh.exec_command(
            shlex.join(
                ["/usr/bin/open", "-n", "-W", "--stdout", log + ".stdout", "--stderr", log, app]
            ),
            timeout=38,
        )
        inp.close()

        def stable():
            nonlocal target
            before = None
            deadline = time.monotonic() + 9
            while time.monotonic() < deadline and not out.channel.exit_status_ready():
                wins = candidates()
                if len(wins) == 1:
                    w = wins[0]
                    if target is None:
                        check(
                            g.read("/bin/ps", "-p", str(w["pid"]), "-o", "comm=")
                            == app + "/Contents/MacOS/" + sample,
                            "窗口应用路径不符",
                        )
                        target = {"pid": w["pid"], "window_id": w["window_id"]}
                    if (w["bounds"]["width"], w["bounds"]["height"]) == (
                        size,
                        size + 32,
                    ) and before == (
                        w["pid"],
                        w["window_id"],
                        w["bounds"],
                    ):
                        return w
                    before = w["pid"], w["window_id"], w["bounds"]
                time.sleep(0.25)
            raise ValueError("原版窗口没有稳定到预期尺寸")

        target = None
        try:
            renew()
            stable()
            ui.call("set_window_frame", **target, width=size, height=size + 32, x=40, y=120)
            ui.call("bring_to_front", **target)
            time.sleep(0.62)
            renew()
            w = stable()
            check(all(w[k] == v for k, v in target.items()), "窗口已切换")
            x, y = int(w["bounds"]["x"]), int(w["bounds"]["y"]) + 32
            for i in range(3 if sample in ("03-animation", INSTANCING, *DEPTH) else 1):
                suffix = f"-{i}" if i else ""
                if i:
                    time.sleep(0.45)
                    check(
                        any(
                            v["bounds"] == w["bounds"]
                            and all(v[k] == val for k, val in target.items())
                            for v in candidates()
                        ),
                        "动画窗口位置变化",
                    )
                data = {"window": w}
                if sample in (*DEPTH, INSTANCING):
                    data["copies_before"] = complete_copies()
                start = time.monotonic_ns()
                with capture() as image:
                    duration = time.monotonic_ns() - start
                    if sample in (*DEPTH, INSTANCING):
                        data["vix_ns"] = duration
                        data["copies_after"] = complete_copies()
                    check(
                        x >= 0 and y >= 0 and x + size <= image.width and y + size <= image.height,
                        "窗口越过屏幕",
                    )
                    region = image.crop((x, y, x + size, y + size))
                    region.save(folder / f"frame{suffix}.png")
                    write(
                        folder / f"vix{suffix}.json",
                        data | {"rgb": hashlib.sha256(region.tobytes()).hexdigest()},
                    )
        finally:
            if target and not out.channel.exit_status_ready():
                ui.call(
                    "run_steps",
                    **target,
                    steps=[{"tool": "press_key", "args": {"key": "cmd+w"}}],
                    observe={},
                )
            deadline = time.monotonic() + 8
            while not out.channel.exit_status_ready() and time.monotonic() < deadline:
                time.sleep(0.2)
            s.get(log, str(folder / "client.txt"))
            check(
                out.channel.exit_status_ready() and out.channel.recv_exit_status() == 0,
                "原版程序尚未正常退出",
            )
            out.channel.close()
        return target["pid"]
