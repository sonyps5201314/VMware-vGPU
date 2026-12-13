"""通过 Workstation VIX 读取指定测试机的屏幕，帧只在内存中核对。"""

import ctypes as c
import hashlib
import io
import re
import time
from contextlib import contextmanager

from metal_readback import DRAW_START, FRAME, paint
from prepare_tahoe import check
from tahoe_runtime import VM, VMRUN


def api():
    dll = c.CDLL(str(VMRUN.with_name("vix.dll")))
    number, string, ptr = c.c_int, c.c_char_p, c.c_void_p

    def bind(name, result, *args):
        fun = getattr(dll, name)
        fun.restype = result
        fun.argtypes = args

    bind(
        "VixHost_Connect",
        number,
        number,
        number,
        string,
        number,
        string,
        string,
        number,
        number,
        ptr,
        ptr,
    )
    bind("VixHost_OpenVM", number, number, string, number, number, ptr, ptr)
    bind("VixVM_LoginInGuest", number, number, string, string, number, ptr, ptr)
    bind("VixVM_LogoutFromGuest", number, number, ptr, ptr)
    bind("VixVM_CaptureScreenImage", number, number, number, number, ptr, ptr)
    bind("VixJob_Wait", c.c_uint64, number, number)
    bind("Vix_ReleaseHandle", None, number)
    bind("VixHost_Disconnect", None, number)
    bind("Vix_FreeBuffer", None, ptr)
    return dll


@contextmanager
def screen(user, login):
    from PIL import Image

    lib = api()

    def wait(label, job, *props):
        check(job != 0, f"VIX 未创建任务 {label}")
        try:
            code = lib.VixJob_Wait(job, *props, 0)
            check(code == 0, f"VIX {label} 失败，错误码 {code}")
        finally:
            lib.Vix_ReleaseHandle(job)

    def handle(label, job):
        result = c.c_int()
        wait(label, job, 3010, c.byref(result))
        check(result.value != 0, f"VIX {label} 无句柄")
        return result.value

    def capture():
        size = c.c_int()
        data = c.c_void_p()
        job = lib.VixVM_CaptureScreenImage(vm, 1, 0, None, None)
        try:
            wait("读取屏幕", job, 3059, c.byref(size), c.byref(data))
            check(data.value and 0 < size.value <= 64 << 20, "截图数据长度错误")
            with Image.open(io.BytesIO(c.string_at(data, size.value)), formats=["PNG"]) as image:
                return image.convert("RGB")
        finally:
            if data.value:
                lib.Vix_FreeBuffer(data)

    host = handle("连接本机", lib.VixHost_Connect(-1, 3, None, 0, None, None, 0, 0, None, None))
    try:
        path = str(VM / "macos.vmx").encode()
        vm = handle("打开测试机", lib.VixHost_OpenVM(host, path, 0, 0, None, None))
        try:
            wait(
                "测试机登录",
                lib.VixVM_LoginInGuest(vm, user.encode(), login.encode(), 0, None, None),
            )
            try:
                yield capture
            finally:
                wait("注销 VIX 连接", lib.VixVM_LogoutFromGuest(vm, None, None))
        finally:
            lib.Vix_ReleaseHandle(vm)
    finally:
        lib.VixHost_Disconnect(host)


def expected_rgb(seed, index, size):
    check(size in (256, 512), "测试窗口缩放比例错误")
    scale = size // 128
    bgra = bytearray(FRAME)
    paint(bgra, seed, index)
    rgb = bytearray()
    for row in range(128):
        line = bytearray()
        for pos in range(row * 512, row * 512 + 512, 4):
            line.extend(bgra[pos : pos + 3][::-1] * scale)
        rgb.extend(line * scale)
    return bytes(rgb)


class WindowCheck:
    def __init__(self, capture, seed):
        self.capture = capture
        self.seed = seed
        self.frames = []

    def observe(self, line):
        if not line.startswith(b"METAL_PRESENT "):
            return
        match = re.fullmatch(
            rb"METAL_PRESENT frame=(\d+) x=(\d+) y=(\d+) size=(\d+) surface=(\d+)", line
        )
        check(match, "显示帧标记无效")
        i, x, y, size, sid = map(int, match.groups())
        check(i == DRAW_START + len(self.frames) * 21 and i <= 159, "显示帧编号错误")
        check(
            sid > 0 and (not self.frames or sid == self.frames[0]["surface"]),
            "显示表面已更换",
        )
        expected = expected_rgb(self.seed, i, size)
        deadline = time.monotonic() + 0.8
        attempts = 0
        while True:
            attempts += 1
            with self.capture() as image:
                check(
                    x + size <= image.width and y + size <= image.height and image.mode == "RGB",
                    "屏幕边界或格式有误",
                )
                dimensions = list(image.size)
                pixels = image.crop((x, y, x + size, y + size)).tobytes()
            if pixels == expected:
                break
            if time.monotonic() >= deadline:
                diff = sum(a != b for a, b in zip(pixels, expected))
                raise ValueError(f"桌面显示第 {i} 帧存在 {diff} 个不同的通道值")
            time.sleep(0.04)
        self.frames.append(
            {
                "frame": i,
                "surface": sid,
                "screen": dimensions,
                "rect": [x, y, size, size],
                "attempts": attempts,
                "pixels": size * size,
                "rgb_sha256": hashlib.sha256(pixels).hexdigest(),
            }
        )
        print(f"桌面显示第 {i} 帧 {size}×{size} 全部像素相符", flush=True)

    def result(self):
        check(
            len({item["rgb_sha256"] for item in self.frames}) == len(self.frames) == 4,
            "四帧显示未完成或出现旧帧",
        )
        return self.frames
