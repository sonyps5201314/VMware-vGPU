"""从 Apple Software Update 缓存并复核 Xcode 26.6 命令行工具，不安装。"""

import argparse
import hashlib
import json
import struct
import tempfile
import time
import urllib.request
import xml.etree.ElementTree as ET
import zlib
from concurrent import futures
from http.client import HTTPException
from pathlib import Path

from check_install_hash import verify_signature
from fetch_full import check

BASE = Path(__file__).resolve().parents[1] / "artifacts/apple-clt"
REMOTE = "/content/downloads/33/19/140-17812-A_21ZLMMLY4E/zu3xwktttpoe71qiawhzgzvqss6rovawsa/"
DIST = "https://swdist.apple.com" + REMOTE + "140-17812.English.dist"
DIST_SHA256 = "a94ca0c60e6939938bf1e03b813a9b9a9d2d570c38614cfca3715c9c350ca724"
PACKAGES = (
    ("CLTools_macOS_DevSDK_Remove_macOS14.pkg", 39986, "7dde59834fd55884a9616cf21f733da5d7d799d6"),
    ("CLTools_Executables_Universal.pkg", 775796124, "7014962b2a8f82f7bd795a42c9213e57cbc7280d"),
    ("CLTools_SwiftBackDeploy.pkg", 49100608, "da1fae8d55c0029e7e0649c36bb0bef3dfd662cf"),
    ("CLTools_macOS_SDK.pkg", 39967, "56e17ffe65deeb3efecfb7cef1daaa1ec37f4f61"),
    ("CLTools_macOSLMOS_SDK.pkg", 55803148, "87b7c0da1fcf0e7f1f9de75f5f8e87e91e02a8d3"),
    ("CLTools_macOS_DevSDK_Remove_macOS110.pkg", 39986, "76c09129c26a6bd93fb7c6450fe7ad0d71dbcc00"),
    ("CLTools_macOSNMOS_SDK.pkg", 61622368, "3994b1aa793317dac60a9170063edf737204e3fc"),
    ("CLTools_macOS_DevSDK_Remove_macOS13.pkg", 39986, "ee53f1f9429e6ad8a6a84e0f43ac630829381bef"),
    ("CLTools_macOS_DevSDK_Remove_macOS12.pkg", 39985, "83a25f91271bf21edfe69018c4ca7e32e2b4feb6"),
)
CHUNK = 4 * 1024 * 1024


def fetch_range(url, pos, size):
    end = min(pos + CHUNK, size) - 1
    req = urllib.request.Request(
        url, headers={"Range": f"bytes={pos}-{end}", "Accept-Encoding": "identity"}
    )
    for attempt in range(5):
        try:
            with urllib.request.urlopen(req, timeout=40) as stream:
                check(
                    stream.status == 206
                    and stream.headers.get("Content-Range") == f"bytes {pos}-{end}/{size}",
                    "分段返回范围错误",
                )
                data = stream.read(end - pos + 2)
                check(len(data) == end - pos + 1, "分段长度错误")
                return data
        except (HTTPException, OSError, ValueError):
            if attempt == 4:
                raise
            time.sleep(2**attempt)


def verify(pkg, size, toc_hash):
    check(pkg.stat().st_size == size, "软件包长度错误")
    with pkg.open("rb") as f:
        magic, header, ver, clen, rawlen, algo = struct.unpack(">4sHHQQI", f.read(28))
        check((magic, header, ver, algo) == (b"xar!", 28, 1, 1) and clen < 1024**2, "XAR 头错误")
        compressed = f.read(clen)
        check(
            hashlib.sha1(compressed).hexdigest() == toc_hash and f.read(20).hex() == toc_hash,
            "XAR 目录不符",
        )
        raw = zlib.decompress(compressed)
        check(len(raw) == rawlen, "XAR 解压长度错误")
        toc = ET.fromstring(raw).find("toc")
        check(
            (
                toc.find("signature").get("style"),
                toc.findtext("signature/offset"),
                toc.findtext("signature/size"),
            )
            == ("RSA", "20", "256"),
            "未知签名布局",
        )
        verify_signature(toc, compressed, f.read(256))
        entries = {}
        for item in toc.findall("file"):
            name = item.findtext("name")
            data = item.find("data")
            check(
                name in {"Bom", "PackageInfo", "Payload", "Scripts"}
                and name not in entries
                and data is not None,
                "意外条目",
            )
            start = header + clen + int(data.findtext("offset"))
            length = int(data.findtext("length"))
            check(header + clen + 276 <= start < size and 0 < length <= size - start, "文件越界")
            checksum = data.find("archived-checksum")
            check(checksum.get("style") == "sha1", "未知条目摘要算法")
            f.seek(start)
            h = hashlib.sha1()
            while length:
                block = f.read(min(length, CHUNK))
                check(block, "条目截断")
                h.update(block)
                length -= len(block)
            check(h.hexdigest() == checksum.text, f"{name} 摘要不符")
            entries[name] = h.hexdigest()
        check({"Bom", "PackageInfo", "Payload"} <= entries.keys(), "缺失条目")
        f.seek(0)
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    return {"bytes": size, "sha256": digest, "toc_sha1": toc_hash, "archived_sha1": entries}


def cache(workers, offline):
    BASE.mkdir(exist_ok=True, parents=True)
    (BASE.parent / "offline").mkdir(exist_ok=True)
    dist = BASE / "140-17812.dist"
    if not offline and not dist.exists():
        with urllib.request.urlopen(DIST, timeout=30) as site:
            data = site.read(65536)
        check(hashlib.sha256(data).hexdigest() == DIST_SHA256, "分发描述不符")
        dist.write_bytes(data)
    check(hashlib.sha256(dist.read_bytes()).hexdigest() == DIST_SHA256, "分发描述不符")
    verified = {}
    with tempfile.TemporaryDirectory(dir=BASE) as temp, futures.ThreadPoolExecutor(workers) as pool:
        for name, size, toc_hash in sorted(PACKAGES, key=lambda p: -p[1]):
            dest = BASE / name
            if offline or dest.exists():
                verified[name] = verify(dest, size, toc_hash)
            else:
                path = Path(temp) / name
                url = "https://swcdn.apple.com" + REMOTE + name

                def save(pos, path=path, url=url, size=size):
                    data = fetch_range(url, pos, size)
                    with path.open("r+b", buffering=0) as f:
                        f.seek(pos)
                        check(f.write(data) == len(data), "磁盘写入失败")

                with path.open("xb") as out:
                    out.truncate(size)
                for index, _ in enumerate(pool.map(save, range(0, size, CHUNK)), 1):
                    if index % 32 == 0:
                        print(name, index * CHUNK, size, flush=True)
                verified[name] = verify(path, size, toc_hash)
                path.rename(dest)
            print(name, verified[name]["sha256"], flush=True)
    report = {"distribution": DIST, "dist_sha256": DIST_SHA256, "packages": verified}
    (BASE / "verified.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8", newline="\n"
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--workers", type=int, choices=range(1, 33), default=16)
    parser.add_argument("--verify", action="store_true", help="只读复核已有软件包，重写结果清单")
    args = parser.parse_args()
    cache(args.workers, args.verify)
