"""为同一扩展生成两个独立的源码目录，不安装或加载任何文件。"""

import argparse
import plistlib
from pathlib import Path

SOURCE = Path(__file__).resolve().parent


def variants():
    code = (SOURCE / "JKLoadProbe.c").read_bytes()
    info = (SOURCE / "Info.plist").read_bytes()
    makefile = (SOURCE / "Makefile").read_bytes()
    if code.count(b"1.0.0") != 3 or info.count(b"<string>1.0.0</string>") != 2:
        raise ValueError("基准源码或版本已经改变")
    source = code.replace(
        b'printf("JKLoadProbe 1.0.0 start\\n");',
        b'printf("JKLoadProbe revision 2 start\\n");\n    printf("JKLoadProbe revision 2 ready\\n");',
    ).replace(b"JKLoadProbe 1.0.0 stop", b"JKLoadProbe revision 2 stop")
    if source.count(b"1.0.0") != 1 or source.count(b"revision 2") != 3:
        raise ValueError("代码标记不符")
    for name, version in (("code-only", b"1.0.0"), ("version-only", b"1.0.1")):
        metadata = info.replace(b"1.0.0", version)
        parsed = plistlib.loads(metadata)
        if parsed["CFBundleIdentifier"] != "local.jk.JKLoadProbe":
            raise ValueError("标识符不符")
        yield name, {
            "Makefile": makefile,
            "JKLoadProbe.c": source.replace(b"1.0.0", version),
            "Info.plist": metadata,
        }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=False)
    for label, files in variants():
        folder = args.directory / label
        folder.mkdir()
        for filename, data in files.items():
            (folder / filename).write_bytes(data)
