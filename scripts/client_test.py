"""验证客户机用户程序和独立宿主程序的传输协议。"""
import secrets
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / "target/release/guest-host.exe"
CLIENT = ROOT / "target/guest/release/vgpu-guest.exe"


def main():
    log = ROOT / "artifacts/client-test.log"
    log.parent.mkdir(exist_ok=True)
    with log.open("wb") as err, subprocess.Popen(
            [HOST, str(secrets.randbelow(127) + 1), "--listen", "127.0.0.1:0"],
            stdout=subprocess.PIPE, stderr=err) as p:
        try:
            endpoint = p.stdout.readline().decode().strip()
            if not endpoint.startswith("LISTEN 127.0.0.1:"):
                raise RuntimeError(f"宿主启动失败，详见 {log}")
            result = subprocess.run([CLIENT, endpoint.split()[1]], capture_output=True,
                                    check=True, timeout=30)
            if b"RGFXPASS" not in result.stdout or p.wait(timeout=15) != 0:
                raise RuntimeError("双向验证失败")
            print(result.stdout.decode())
        finally:
            if p.poll() is None:
                p.kill()
    text = log.read_text(encoding="utf8", errors="replace")
    if (text.count("客体确认") != 7 or "RGFXPASS" not in text or text.count("DRAW ")!=3
            or "RGFX03" not in text or text.count("TEXTURE ")!=3):
        raise RuntimeError("宿主未收到全部确认")


if __name__ == "__main__":
    main()
