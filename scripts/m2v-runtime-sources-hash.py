"""Recompute metal2vulkan-validation's runtime-sources hash at a git revision, as build.rs does
on Linux (forward-slash relative paths, LF bytes).

Usage: python -I scripts/m2v-runtime-sources-hash.py <metal2vulkan checkout> <rev>
"""

import hashlib
import re
import subprocess
import sys

repo, rev = sys.argv[1], sys.argv[2]


def git(*args: str) -> bytes:
    return subprocess.run(["git", "-C", repo, *args], check=True, capture_output=True).stdout


build = git("show", f"{rev}:crates/metal2vulkan-validation/build.rs").decode()
listed_block = build.split("let listed = [", 1)[1].split("];", 1)[0]
listed = re.findall(r'"([^"]+)"', listed_block)

names = git("ls-tree", "-r", "--name-only", rev, "crates/metal2vulkan/src/bind").decode().split()
bind = []
for n in names:
    rel = n[len("crates/"):]
    parts = rel.split("/")
    base = parts[-1]
    dirs = parts[3:-1]  # below metal2vulkan/src/bind
    if any(d == "tests" or d.startswith(".") for d in dirs) or base.startswith("."):
        continue
    if base == "tests.rs" or base.endswith("_tests.rs") or not base.endswith(".rs"):
        continue
    bind.append(rel)

inputs = sorted(listed + bind)
h = hashlib.sha256()
for rel in inputs:
    data = git("show", f"{rev}:crates/{rel}")
    h.update(rel.encode())
    h.update(b"\0")
    h.update(len(data).to_bytes(8, "little"))
    h.update(data)
print(rev, len(inputs), h.hexdigest())
