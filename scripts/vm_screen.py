"""通过 Workstation VIX 读取指定测试机的屏幕，帧只在内存中核对。"""

import ctypes as c
import hashlib
import io
import re
import time
from contextlib import contextmanager

import metal_resident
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


def expected_tiles(seed, frame, width, height):
    check((width, height) in ((256, 192), (512, 384)), "图层组合窗口尺寸错误")
    scale = width // 128
    tiles = [metal_resident.image(seed, frame, i) for i in range(4)]
    data = bytearray()
    for y in range(96):
        line = bytearray()
        start = y % 48 * 256
        for x in range(2):
            tile = tiles[(y // 48) * 2 + x]
            for p in range(start, start + 256, 4):
                line.extend(tile[p : p + 3][::-1] * scale)
        data.extend(line * scale)
    return bytes(data)


class WindowCheck:
    def __init__(self, capture, seed):
        self.capture = capture
        self.seed = seed
        self.frames = []
        self.tiles = None

    def observe(self, line):
        if line.startswith(b"METAL_TILES "):
            match = re.fullmatch(
                rb"METAL_TILES frame=(\d+) x=(\d+) y=(\d+) width=(\d+) height=(\d+) surfaces=(\d+),(\d+),(\d+),(\d+)",
                line,
            )
            check(match and self.tiles is None and len(self.frames) == 4, "图层显示标记错误")
            i, x, y, width, height, *surfaces = map(int, match.groups())
            check(
                i == metal_resident.ROUNDS - 1 and min(surfaces) > 0 and len(set(surfaces)) == 4,
                "图层编号或表面身份不符",
            )
            expected = expected_tiles(self.seed, i, width, height)
            self.tiles = self.sample(i, x, y, width, height, expected)
            self.tiles["surfaces"] = surfaces
            return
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
        entry = self.sample(i, x, y, size, size, expected)
        entry["surface"] = sid
        self.frames.append(entry)

    def sample(self, i, x, y, width, height, expected):
        deadline = time.monotonic() + 0.8
        attempts = 0
        while True:
            attempts += 1
            with self.capture() as image:
                check(
                    x + width <= image.width and y + height <= image.height and image.mode == "RGB",
                    "屏幕边界或格式有误",
                )
                dimensions = list(image.size)
                pixels = image.crop((x, y, x + width, y + height)).tobytes()
            if pixels == expected:
                break
            if time.monotonic() >= deadline:
                diff = sum(a != b for a, b in zip(pixels, expected))
                raise ValueError(f"桌面显示第 {i} 帧存在 {diff} 个不同的通道值")
            time.sleep(0.04)
        print(f"桌面显示第 {i} 帧 {width}×{height} 全部像素相符", flush=True)
        return {
            "frame": i,
            "screen": dimensions,
            "rect": [x, y, width, height],
            "attempts": attempts,
            "pixels": width * height,
            "rgb_sha256": hashlib.sha256(pixels).hexdigest(),
        }

    def result(self):
        check(self.tiles is not None, "缺少四张独立表面的屏幕核对")
        check(
            len({item["rgb_sha256"] for item in self.frames}) == len(self.frames) == 4,
            "四帧显示未完成或出现旧帧",
        )
        return self.frames
