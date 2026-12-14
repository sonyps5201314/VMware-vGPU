"""只在前台运行期间向 Tahoe 的系统域注册 GPU 服务，套接字由 launchd 管理。"""

import hashlib
import plistlib
import re
import secrets
import stat
import time
from contextlib import contextmanager

from prepare_tahoe import check

LABEL = "local.jk.JKVgpuService"
PARENT = "/Library/Application Support"
ROOT = PARENT + "/" + LABEL
CTL = "/bin/launchctl"
TARGET = "system/" + LABEL
PLIST = ROOT + "/service.plist"
EXE = ROOT + "/gpu-provider"
CONTROL = ROOT + "/control.sock"


def sockets(entry):
    check(isinstance(entry, int) and 0 < entry < (1 << 64), "无效的设备编号")
    return {"Graphics": ROOT + f"/gpu-{entry:x}.sock", "Control": CONTROL}


def manifest(user, entry, cfg, slots):
    check(
        re.fullmatch(r"[a-zA-Z][a-zA-Z0-9._-]{0,30}", user) and user != "root",
        "服务需要普通桌面用户",
    )
    check(1 <= slots <= 4, "设备并发数无效")
    return {
        "Label": LABEL,
        "ProgramArguments": [EXE, cfg["peer"], cfg["host_ip"], str(slots), "--launchd"],
        "UserName": user,
        "Umask": 0o077,
        "ProcessType": "Interactive",
        "Sockets": {
            k: {"SockPathName": path, "SockType": "stream", "SockPathMode": 0o600}
            for k, path in sockets(entry).items()
        },
    }


def loaded(g):
    rc, _, err = g.execute([CTL, "print", TARGET], admin=True, allow_failure=True, timeout=12)
    check(rc in (0, 113), f"无法读取 GPU 服务状态 {rc} {err[:120]}")
    return rc == 0


def owned(s, path, kind, mask=0o022):
    item = s.lstat(path)
    check(
        kind(item.st_mode) and item.st_uid == 0 and not item.st_mode & mask,
        f"系统服务路径所有者、类型或权限不符 {path}",
    )
    return item


def check_acl(role, user, rows):
    expected = {f"user:{user} allow read,write"}
    if role == "Graphics":
        expected.add("user:_windowserver allow read,write")
    entries = [re.sub(r"^\s*\d+:\s+", "", row) for row in rows]
    check(len(entries) == len(expected) and set(entries) == expected, "本地接入权限与预期不符")


def wait_removed(g):
    end = time.monotonic() + 10
    while loaded(g):
        check(time.monotonic() < end, "系统服务仍未撤销")
        time.sleep(0.1)


def verify_process(g, state):
    job = state["launchd"]
    pid = job["process"]["pid"]
    row = g.read("/bin/ps", "-p", str(pid), "-o", "pid=,ppid=,uid=,comm=").split(None, 3)
    check(row == [str(pid), "1", str(job["owner"]), EXE], "系统服务进程的父进程、用户或程序有误")
    job["verified"] = {"pid": pid, "parent": 1, "uid": job["owner"], "executable": EXE}


@contextmanager
def activation(g, s, base, cfg, node, state, slots):
    user = g.ssh.get_transport().get_username()
    uid = int(g.read("/usr/bin/id", "-u", user))
    display = int(g.read("/usr/bin/id", "-u", "_windowserver"))
    check(uid > 0 and display > 0 and display != uid, "图形账号与控制台账号未分离")
    if "prelogin" in state:
        from tahoe_prelogin import authorize

        authorize(g, state, user, uid, display)
    else:
        check(g.read("/usr/bin/stat", "-f", "%Su", "/dev/console") == user, "当前控制台用户不一致")
    spec = manifest(user, node["entry"], cfg, slots)
    if state.get("display_output"):
        spec["ProgramArguments"][4] = "--display-launchd"
    if "prelogin" in state:
        spec["ProgramArguments"].append(str(state["node"]["IORegistryEntryID"]))
    payload = plistlib.dumps(spec)
    tmp = base + "/service-" + secrets.token_hex(6) + ".plist"
    with s.open(tmp, "wx") as f:
        f.write(payload)
    owned(s, PARENT, stat.S_ISDIR)
    check(LABEL not in s.listdir(PARENT) and not loaded(g), "已有 GPU 服务或同名目录，未修改")
    job = {"label": LABEL, "owner": uid, "display_uid": display, "sockets": {}, "spec": spec}
    state["launchd"] = job
    paths = sockets(node["entry"])
    files = {}
    started = False
    g.read("/bin/mkdir", "-m", "755", ROOT, admin=True)
    try:
        owned(s, ROOT, stat.S_ISDIR)
        for src, dst, mode, h in [
            (base + "/gpu-provider", EXE, "755", state["binaries"]["gpu-provider"]),
            (tmp, PLIST, "644", hashlib.sha256(payload).hexdigest()),
        ]:
            g.read(
                "/usr/bin/install", "-o", "root", "-g", "wheel", "-m", mode, src, dst, admin=True
            )
            files[dst] = h
            owned(s, dst, stat.S_ISREG)
            check(
                g.read("/usr/bin/shasum", "-a", "256", dst).split()[0] == h, "系统服务安装摘要不同"
            )
        g.read("/usr/bin/plutil", "-lint", PLIST)
        started = True
        g.read(CTL, "bootstrap", "system", PLIST, admin=True)
        check(loaded(g), "launchd 未注册新服务")
        for role, path in paths.items():
            owned(s, path, stat.S_ISSOCK, 0o077)
            allow = [user] if role == "Control" else [user, "_windowserver"]
            for account in allow:
                g.read("/bin/chmod", "+a", f"user:{account} allow read,write", path, admin=True)
            item = owned(s, path, stat.S_ISSOCK, 0o077)
            acl = g.read("/bin/ls", "-le", path).splitlines()[1:]
            check_acl(role, user, acl)
            job["sockets"][role] = {
                "path": path,
                "mode": stat.S_IMODE(item.st_mode),
                "acl": acl,
            }
        yield CONTROL
    finally:
        if started and loaded(g):
            status = g.read(CTL, "print", TARGET, admin=True)
            lines = {line.strip() for line in status.splitlines()}
            check(
                f"path = {PLIST}" in lines and f"program = {EXE}" in lines, "同名任务已变化，未撤销"
            )
            g.read(CTL, "bootout", TARGET, admin=True)
            wait_removed(g)
        owned(s, ROOT, stat.S_ISDIR)
        for path in paths.values():
            try:
                owned(s, path, stat.S_ISSOCK)
            except FileNotFoundError:
                continue
            g.read("/bin/unlink", path, admin=True)
        for path, h in files.items():
            owned(s, path, stat.S_ISREG)
            check(
                g.read("/usr/bin/shasum", "-a", "256", path).split()[0] == h,
                "系统服务文件变更，已保留",
            )
            g.read("/bin/unlink", path, admin=True)
        g.read("/bin/rmdir", ROOT, admin=True)
        job["removed"] = LABEL not in s.listdir(PARENT) and not loaded(g)
        check(job["removed"], "系统服务或目录残留")
