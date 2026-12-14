"""在 CPU 上独立计算透视投影、D16 遮挡和漫反射，复核原版程序的桌面采样。"""

import math
import struct
from collections import Counter

from prepare_tahoe import check


def half(x):
    return struct.unpack("<e", struct.pack("<e", x))[0]


def srgb(x):
    x = half(x)
    return round(255 * (12.92 * x if x <= 0.0031308 else 1.055 * x ** (1 / 2.4) - 0.055))


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


VERTICES = (
    (-1, -1, 1),
    (1, -1, 1),
    (1, 1, 1),
    (-1, 1, 1),
    (-1, -1, -1),
    (-1, 1, -1),
    (1, 1, -1),
    (1, -1, -1),
)
FACES = (
    ((0, 1, 2, 3), (0, 0, 1)),
    ((1, 7, 6, 2), (1, 0, 0)),
    ((7, 4, 5, 6), (0, 0, -1)),
    ((4, 0, 3, 5), (-1, 0, 0)),
    ((3, 2, 6, 5), (0, 1, 0)),
    ((4, 7, 1, 0), (0, -1, 0)),
)


def faces(width, step, lighting):
    angle = 0
    for _ in range(step):
        angle = f32(angle + f32(0.002 if lighting else 0.01))
    distance, count, radius = (10, 1000, 0.1) if lighting else (5, 32, 0.05)
    lens = width / 2 / math.tan(math.pi / 8)
    cx, sx = math.cos(angle / 2), math.sin(angle / 2)
    ca, sa = math.cos(-angle), math.sin(-angle)

    def rotate(x, y, z):
        if lighting:
            y, z = cx * y + sx * z, -sx * y + cx * z
        return ca * x + sa * z, y, -sa * x + ca * z

    for i in range(count):
        r = f32(i / count)
        if lighting:
            ix, iy, iz = i % 10, i // 10 % 10, i // 100
            center = rotate((ix - 4.5) * 0.4, (iy - 4.5) * 0.4, (iz - 5) * 0.4)
            ay, az = angle * math.cos(iy), angle * math.sin(ix)
        else:
            center = rotate(2 * r - 1 + 1 / 32, math.sin(f32(r + angle) * math.tau), 0)
            ay = az = angle
        cy, sy = math.cos(ay), math.sin(ay)
        cz, sz = math.cos(az), math.sin(az)

        def local(v, cy=cy, sy=sy, cz=cz, sz=sz):
            x, y, z = v
            x, y = cz * x + sz * y, -sz * x + cz * y
            return rotate(cy * x + sy * z, y, -sy * x + cy * z)

        color = tuple(half(q) for q in (r, 1 - r, math.sin(f32(r * math.tau))))
        points = []
        for v in VERTICES:
            x, y, z = local(v)
            d = distance - center[2] - z * radius
            points.append(
                (
                    width / 2 + (center[0] + x * radius) * lens / d,
                    width / 2 - (center[1] + y * radius) * lens / d,
                    65535 * 500 / (500 - 0.03) * (1 - 0.03 / d),
                )
            )
        for corners, normal in FACES:
            a, b, c, e = [points[k] for k in corners]
            if (b[0] - a[0]) * (c[1] - a[1]) >= (c[0] - a[0]) * (b[1] - a[1]):
                continue
            factor = 1
            if lighting:
                x, y, z = local(normal)
                factor = 0.1 + max(0, (x + y + 0.8 * z) / math.sqrt(2.64))
            rgb = tuple(srgb(min(1, max(0, col * factor))) for col in color)
            yield (a, b, c, e), rgb


def depth_reference(image, step, lighting):
    width = image.width
    stride = 3 if lighting else 2
    depth = {}
    edges = set()
    overlaps = 0
    # 以投影后的面平面计算每个像素中心的深度。投影坐标贴近轮廓时，单独记录舍入敏感的采样点。
    for quad, color in faces(width, step, lighting):
        a, b, c, _ = quad
        dx, dy, dz = (b[i] - a[i] for i in range(3))
        ex, ey, ez = (c[i] - a[i] for i in range(3))
        det = dx * ey - dy * ex
        slope_x, slope_y = (dz * ey - dy * ez) / det, (dx * ez - dz * ex) / det
        sides = []
        for p, q in zip(quad, quad[1:] + quad[:1], strict=True):
            u, v = q[1] - p[1], p[0] - q[0]
            sides.append((u, v, u * (0.5 - p[0]) + v * (0.5 - p[1]), 0.01 * math.hypot(u, v)))
        xs, ys, _ = zip(*quad, strict=True)
        first_x = max(20, 20 + int((min(xs) - 21) // stride) * stride)
        first_y = max(20, 20 + int((min(ys) - 21) // stride) * stride)
        for y in range(first_y, min(width - 20, int(max(ys)) + 1), stride):
            for x in range(first_x, min(width - 20, int(max(xs)) + 1), stride):
                edge = False
                for u, v, w, epsilon in sides:
                    side = u * x + v * y + w
                    if side < -epsilon:
                        break
                    edge |= side < epsilon
                else:
                    pos = x, y
                    if edge:
                        edges.add(pos)
                        continue
                    z = a[2] + (x + 0.5 - a[0]) * slope_x + (y + 0.5 - a[1]) * slope_y
                    old = depth.get(pos)
                    if old:
                        overlaps += 1
                        if round(z) >= round(old[0]):
                            continue
                    depth[pos] = (z, color)
    pixels = image.load()
    bg = Counter()
    fg = Counter()
    for y in range(20, width - 20, stride):
        for x in range(20, width - 20, stride):
            pos = x, y
            if pos in edges:
                continue
            expected = depth[pos][1] if pos in depth else (89, 89, 89)
            delta = max(abs(u - v) for u, v in zip(pixels[pos], expected, strict=True))
            (fg if pos in depth else bg)[delta] += 1
    check(
        fg
        and bg
        and max(fg) <= 1
        and max(bg) == 0
        and sum(fg.values()) >= (15000 if lighting else 500)
        and len(edges) * 100 < len(range(20, width - 20, stride)) ** 2
        and (not lighting or overlaps > 20000),
        "透视投影、遮挡或光照与 CPU 参考不符",
    )
    return {
        "stride": stride,
        "edge_samples": len(edges),
        "overlaps": overlaps,
        "foreground": dict(fg),
        "background": dict(bg),
    }
