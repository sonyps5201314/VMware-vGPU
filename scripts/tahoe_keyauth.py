"""给专用 Tahoe 测试机装一把本机专用 SSH 公钥，之后自动化无需密码。

私钥在 Git 忽略的 artifacts/tahoe-ssh/（先用 ssh-keygen 生成）。主机公钥按
artifacts/cua-guest/connection.json 的指纹校验。首次安装用 TAHOE_PASSWORD 或交互输入的密码，不落盘。
撤销：删除测试机 ~/.ssh/authorized_keys 中注释为 vmware-vgpu-automation 的那一行。

  python scripts/tahoe_keyauth.py 192.168.31.131          # 安装公钥并报告 sudo 是否免密
  python scripts/tahoe_keyauth.py 192.168.31.131 --check  # 只用密钥登录核对
"""

import argparse
import base64
import hashlib
import hmac
import json
from pathlib import Path

import paramiko
from prepare_tahoe import tahoe_password

ROOT = Path(__file__).resolve().parent.parent
KEY = ROOT / "artifacts/tahoe-ssh/id_ed25519"
CONN = ROOT / "artifacts/cua-guest/connection.json"
TAG = "vmware-vgpu-automation"


class Pinned(paramiko.MissingHostKeyPolicy):
    def __init__(self, fingerprint):
        self.fingerprint = fingerprint

    def missing_host_key(self, client, hostname, key):
        actual = "SHA256:" + base64.b64encode(hashlib.sha256(key.asbytes()).digest()).decode().rstrip("=")
        if key.get_name() != "ssh-ed25519" or not hmac.compare_digest(self.fingerprint, actual):
            raise SystemExit(f"测试机公钥不符：{actual}")


def connect(host, cfg, **auth):
    ssh = paramiko.SSHClient()
    ssh.set_missing_host_key_policy(Pinned(cfg["host_key"]))
    ssh.connect(host, username=cfg["user"], look_for_keys=False, allow_agent=False,
                timeout=9, auth_timeout=10, banner_timeout=10, **auth)
    return ssh


def run(ssh, cmd):
    _, out, err = ssh.exec_command(cmd, timeout=40)
    code = out.channel.recv_exit_status()
    return code, out.read().decode(errors="replace").strip(), err.read().decode(errors="replace").strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("host")
    ap.add_argument("--check", action="store_true")
    opts = ap.parse_args()
    cfg = json.loads(CONN.read_text(encoding="utf-8"))
    if not KEY.exists():
        raise SystemExit(f"缺少私钥：ssh-keygen -t ed25519 -N '' -C {TAG} -f {KEY}")
    key = paramiko.Ed25519Key.from_private_key_file(str(KEY))
    line = f"{key.get_name()} {key.get_base64()} {TAG}"
    if not opts.check:
        with connect(opts.host, cfg, password=tahoe_password()) as ssh:
            code, _, err = run(ssh, "umask 077; mkdir -p ~/.ssh; touch ~/.ssh/authorized_keys; "
                                    f"grep -qxF '{line}' ~/.ssh/authorized_keys || echo '{line}' >> ~/.ssh/authorized_keys")
            if code:
                raise SystemExit(f"安装公钥失败：{err}")
    with connect(opts.host, cfg, pkey=key) as ssh:
        print("密钥登录:", run(ssh, "whoami")[1])
        print("sudo 免密:", "是" if run(ssh, "sudo -n true")[0] == 0 else "否")


if __name__ == "__main__":
    main()
