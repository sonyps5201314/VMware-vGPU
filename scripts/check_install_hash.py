"""独立复核 Apple 更新目录、XAR 签名、分块和最终 VMware 安装介质。"""
import argparse
import base64
import gzip
import hashlib
import json
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile
import urllib.request
import xml.etree.ElementTree as ET
import zlib

from fetch_full import BASE, FINAL, LIST, PIN, SIZE, TOC, URL
from offline_media import IMAGE, REPORT, installer_files, partitions, recovery_files
from prepare_tahoe import CHUNKS, DMG, DMG_HASH, LIST_HASH, check, digest

APPLE_CA = "https://www.apple.com/appleca/AppleIncRootCertificate.cer"
ROOT_HASH = "b0b1730ecbc7ff4505142c49f1295e6eda6bcaed7e2c68c5be91b5a11001f024"
LEAF_HASH = "e074d204ac2498e9dc904a7bc7ced8464119b79d05668028920583b1e896ebb4"
PKG_HASH = "3d9551b7a18c1fa2f86e7002a132ec3db34d7915fa842cb1e890480b51be4ef3"
OPENSSL = Path(r"C:\Program Files\Git\usr\bin\openssl.exe")


def verify_signature(toc, compressed, sig):
    root = BASE / "signature/apple.cer"
    if not root.exists():
        root.parent.mkdir(exist_ok=True)
        with urllib.request.urlopen(APPLE_CA, timeout=30) as reply:
            cert = reply.read(32768)
        check(hashlib.sha256(cert).hexdigest() == ROOT_HASH, "Apple 根证书不符")
        root.write_bytes(cert)
    check(digest(root) == ROOT_HASH, "Apple 根证书已变化")
    certs = [base64.b64decode(c.text) for c in
             toc.findall("signature/{*}KeyInfo/{*}X509Data/{*}X509Certificate")]
    check(len(certs) == 3 and certs[-1] == root.read_bytes(), "证书链与 Apple 根证书不符")
    check(hashlib.sha256(certs[0]).hexdigest() == LEAF_HASH, "Software Update 叶证书不符")
    with tempfile.TemporaryDirectory(dir=BASE) as tmp:
        def ssl(*args, data=b""):
            return subprocess.check_output([OPENSSL, *args], input=data, cwd=tmp)
        for i, cert in enumerate(certs):
            Path(tmp, f"cert{i}").write_bytes(ssl("x509", "-inform", "DER", data=cert))
        ssl("verify", "-trusted", "cert2", "-untrusted", "cert1", "cert0")
        Path(tmp, "pub").write_bytes(ssl("x509", "-in", "cert0", "-noout", "-pubkey"))
        Path(tmp, "sig").write_bytes(sig)
        ssl("dgst", "-sha1", "-verify", "pub", "-signature", "sig", data=compressed)
    print("Apple Software Update 证书链及 XAR 目录 RSA 签名通过", flush=True)


def verify_xar(pkg):
    catalog = BASE / "catalog.gz"
    if catalog.is_file():
        data = plistlib.loads(gzip.decompress(catalog.read_bytes()))
        packages = data["Products"]["142-54128"]["Packages"]
        entry, = [p for p in packages if p["URL"] == URL]
        check((int(entry["Size"]), entry["Digest"], entry["IntegrityDataURL"], int(entry["IntegrityDataSize"]))
              == (SIZE, TOC, URL+".integrityDataV1", LIST.stat().st_size), "软件更新目录不符")
    magic, header, ver, clen, rawlen, algo = struct.unpack(">4sHHQQI", pkg.read(28))
    check((magic, header, ver, algo) == (b"xar!", 28, 1, 1) and clen < 1024**2, "XAR 头错误")
    compressed = pkg.read(clen)
    check(hashlib.sha1(compressed).hexdigest() == TOC and pkg.read(20).hex() == TOC, "目录摘要不符")
    raw = zlib.decompress(compressed)
    check(len(raw) == rawlen, "目录解压长度错误")
    toc = ET.fromstring(raw).find("toc")
    check(toc.find("signature").get("style") == "RSA" and
          (toc.findtext("signature/offset"),toc.findtext("signature/size")) == ("20","256"),
          "XAR 签名布局有误")
    verify_signature(toc, compressed, pkg.read(256))
    files = {}
    for item in toc.findall("file"):
        name = item.findtext("name")
        data = item.find("data")
        offset, length = int(data.findtext("offset")), int(data.findtext("length"))
        check(0 <= offset and 0 < length <= SIZE-header-clen-offset, "文件越界")
        check(data.find("archived-checksum").get("style") == "sha1", "条目摘要算法错误")
        files[name] = (header+clen+offset, length, data.findtext("archived-checksum"))
    check(set(files) == {"Bom", "PackageInfo", "Scripts", "Payload", "SharedSupport.dmg"},
          "XAR 条目不符")
    return files


def compare(image, location, path, chunklist, list_hash, expected, blocks, entries=None):
    offset, length = location
    check(length == path.stat().st_size and digest(chunklist) == list_hash, "长度或清单摘要不符")
    raw = chunklist.read_bytes()
    marker, head, total, first, stop = struct.unpack_from("<4sI4xQQQ",raw)
    check((marker,head,total,first,stop) == (b"CNKL",36,blocks,36,36+blocks*36), "分块布局不符")
    image.seek(offset)
    whole = hashlib.sha256()
    members = {k:hashlib.sha1() for k in entries or {}}
    with path.open("rb") as orig:
        for i, (n, want) in enumerate(struct.iter_unpack("<I32s",raw[first:stop])):
            pos = orig.tell()
            data = orig.read(n)
            check(len(data) == n and hashlib.sha256(data).digest() == want, f"{path.name} 第 {i+1} 块错误")
            check(data == image.read(n), f"镜像与原件第 {i+1} 块不同")
            whole.update(data)
            for key, (at, size, _) in (entries or {}).items():
                lo, hi = max(pos,at), min(pos+n,at+size)
                if lo < hi:
                    members[key].update(memoryview(data)[lo-pos:hi-pos])
        check(orig.tell() == length and whole.hexdigest() == expected, "全文件摘要不符")
    for key, sha in members.items():
        check(sha.hexdigest() == entries[key][2], f"XAR 内部文件摘要不符 {key}")
    print(f"{path.name} 原件及镜像内全部 {blocks} 块一致，SHA256 {expected}", flush=True)
    return dict(blocks=blocks, sha256=expected, bytes=length)


def main(directory=IMAGE.parent):
    image = directory / IMAGE.name
    facts = json.loads((directory / REPORT.name).read_bytes())
    with FINAL.open("rb") as pkg:
        entries = verify_xar(pkg)
    with image.open("rb") as src:
        hfs, fat = partitions(src, image.stat().st_size//512)
        a = installer_files(src,*hfs)
        b = recovery_files(src,*fat)
        package = compare(src, a[FINAL.name], FINAL, LIST, PIN, PKG_HASH, 1754, entries)
        recovery = compare(src, b["BaseSystem.dmg"], DMG, CHUNKS, LIST_HASH, DMG_HASH, 92)
    sha = digest(image)
    check(sha == facts["image_sha256"], "整盘 SHA-256 不符")
    result = dict(version="26.7.3", build="25G342", package=package, recovery=recovery,
                  product_id="142-54128", catalog_compared=(BASE/"catalog.gz").is_file(),
                  xar_toc_sha1=TOC, xar_rsa_verified=True, apple_root_sha256=ROOT_HASH,
                  signer_sha256=LEAF_HASH, archived_sha1={k:v[2] for k,v in entries.items()},
                  image_sha256=sha, image_bytes=image.stat().st_size)
    (BASE / "hash-check.json").write_text(json.dumps(result, indent=2)+"\n", encoding="utf8")
    print("5 项 XAR 归档内容摘要全部通过，整盘 SHA256",sha)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--directory", type=Path, default=IMAGE.parent)
    main(parser.parse_args().directory)
