"""通过确认过的主机公钥对 Tahoe 客户端做实际跨机核对，不保存登录密码。"""

import argparse
import base64
import hashlib
import hmac
import json
import shlex
import sys
from contextlib import contextmanager
from getpass import getpass

import paramiko
from prepare_tahoe import ROOT, check, digest
from tahoe_probe import preflight, run


@contextmanager
def session(cfg, user, fingerprint, *, login=None):
    class CheckedHost(paramiko.MissingHostKeyPolicy):
        def missing_host_key(self, client, hostname, key):
            actual = "SHA256:" + base64.b64encode(
                hashlib.sha256(key.asbytes()).digest()
            ).decode().rstrip("=")
            check(
                hostname == cfg["peer"]
                and key.get_name() == "ssh-ed25519"
                and hmac.compare_digest(fingerprint, actual),
                "测试机公钥不符，停止连接",
            )

    check(sys.stdin.isatty(), "请在终端中输入本地测试机密码")
    with paramiko.SSHClient() as ssh:
        ssh.set_missing_host_key_policy(CheckedHost())
        ssh.connect(
            cfg["peer"],
            username=user,
            password=getpass("Tahoe local account: ") if login is None else login,
            look_for_keys=False,
            allow_agent=False,
            timeout=9,
            auth_timeout=10,
            banner_timeout=10,
        )
        check(ssh.get_transport().getpeername()[0] == cfg["peer"], "连接目标地址变化")
        if cfg.get("diagnostic_efi"):
            info = command(
                ssh, ["/usr/bin/shasum", "-a", "256", "/Volumes/OPENCORE/EFI/OC/config.plist"]
            )
            check(info.decode().split()[0] == cfg["diagnostic_efi"], "运行的诊断介质配置不匹配")
        yield ssh


def command(ssh, args, timeout=40):
    stdin, stdout, stderr = ssh.exec_command(shlex.join([str(x) for x in args]), timeout=timeout)
    stdin.close()
    data = stdout.read()
    error = stderr.read().decode("utf8", errors="replace")
    code = stdout.channel.recv_exit_status()
    if code:
        raise RuntimeError(f"{args[0]} 返回 {code}，{error[:380]}")
    return data


def guest_info(ssh):
    fields = command(ssh, ["/usr/bin/sw_vers"]).decode().splitlines()
    facts = dict(x.strip().split(":", 1) for x in fields if ":" in x)
    facts = {
        k: v.strip()
        for k, v in facts.items()
        if k in ("ProductName", "ProductVersion", "BuildVersion")
    }
    facts["arch"] = command(ssh, ["/usr/bin/uname", "-m"]).decode().strip()
    check(
        facts.get("ProductVersion", "").startswith("26.") and facts["arch"] == "x86_64",
        "系统版本或架构不符",
    )
    print(facts, flush=True)
    return facts


def on_disc(ssh, cfg, folder):
    check(cfg["protocol"] == "RGFX03", "本次光盘验收需要 VGPUPROBE")
    exe = "/Volumes/VGPUPROBE/VMware vGPU.app/Contents/MacOS/vgpu-guest"
    binary = ROOT / "target/guest/x86_64-apple-darwin/release/vgpu-guest"
    expected = digest(binary)
    with ssh.open_sftp() as sftp, sftp.open(exe, "rb") as f:
        got = hashlib.sha256(f.read(binary.stat().st_size + 1)).hexdigest()
    check(got == expected, "客体光盘内可执行文件不同")
    out = command(ssh, [exe, cfg["endpoint"]])
    (folder / "macos-client.log").write_bytes(out)
    check(b"RGFXPASS" in out.splitlines(), "缺少 macOS 客体确认")
    print(out.decode(), flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host-key", required=True)
    ap.add_argument("--user", required=True)
    ap.add_argument("--direct", action="store_true", help="从旧光盘运行 VMnet8 直连对照")
    opts = ap.parse_args()
    cfg = preflight(require_media=opts.direct)
    with session(cfg, opts.user, opts.host_key) as ssh:
        facts = guest_info(ssh)
        if not opts.direct:
            from ssh_graphics import exercise

            exercise(ssh, cfg, facts)
            return

        def start(current, folder):
            check(current == cfg, "客体连接信息发生变化")
            on_disc(ssh, current, folder)

        folder = run(start_guest=start)
        facts["client_sha256"] = digest(
            ROOT / "target/guest/x86_64-apple-darwin/release/vgpu-guest"
        )
        facts["client_log_sha256"] = digest(folder / "macos-client.log")
        (folder / "macos.json").write_text(
            json.dumps(facts, indent=2) + "\n", encoding="utf8", newline="\n"
        )


if __name__ == "__main__":
    main()
