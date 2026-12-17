#!/usr/bin/env python3
"""Build the Satin splash tables. Requires Pillow and NumPy only to regenerate.
Run python3 tools/mklogo.py [LogoData.h] [optional-still.png].
"""

# SPDX-License-Identifier: BSD-2-Clause-Patent
import math
import sys
from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw, ImageChops

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "4edk2/tools"))
from mkicon import shapes
from mkbanner import field

SIZE = 306  # 85% of the 360-pixel master at 1080p
FPS = 60
LAST_MARK = 99
S = 4
W = 1200


def blank():
    return Image.new("L", (W, W))


def rect(im, x, y, r, b, k=255):
    if r > x and b > y:
        ImageDraw.Draw(im).rectangle(tuple(round(u * S) for u in (x, y, r, b)), fill=k)


def ramp(t, a, b):
    return min(1, max(0, (t - a) / (b - a)))


def ease(t, a, b):
    u = ramp(t, a, b)
    return u**3 * (10 + u * (-15 + 6 * u))


def out(t, a, b):
    return 1 - (1 - ramp(t, a, b)) ** 4


def line(im, pts, w):
    if len(pts) > 1:
        ImageDraw.Draw(im).line(
            [(round(x * S), round(y * S)) for x, y in pts],
            fill=255,
            width=round(w * S),
            joint="curve",
        )


body, _ = shapes(W)
frame = blank()
ImageDraw.Draw(frame).rounded_rectangle(
    (72, 72, 1128, 1128), 252, outline=255, width=18
)
# Paired paths start on opposite sides and meet along the verticals.
path = []
for i in range(258):
    path.append((282, i / 4 + 150))
for i in range(400):
    a = i / 399 * math.pi / 2
    path.append((219 + 63 * math.cos(a), 219 + 63 * math.sin(a)))
for i in range(552):
    path.append((219 - i / 4, 282))
for i in range(400):
    a = math.pi / 2 + i / 399 * math.pi / 2
    path.append((81 + 63 * math.cos(a), 219 + 63 * math.sin(a)))
for i in range(277):
    path.append((18, 219 - i / 4))


def draw(t):
    m = blank()
    # Trace both strokes from the crown. Feather the leading edge so the
    # first frame stays black and the crossbar emerges with the diagonal.
    edge = 63 + 90 * ease(t, 0, 0.5)
    for y in range(63 * S, 145 * S):
        coverage = round(255 * ease(edge - y / S, 0, 9))
        if not coverage:
            break
        m.paste(coverage, (60 * S, y, 145 * S, y + 1))
    # Reveal the arrow down to the elbow, then along its tangent
    rect(m, 100, 154, 135, 158 + 54 * ease(t, 0.5, 0.79))
    a = ease(t, 0.66, 0.94)
    if a:
        ImageDraw.Draw(m).pieslice((428, 735, 652, 959), 180 - 90 * a, 180, fill=255)
    rect(m, 135, 201, 135 + 28 * out(t, 0.82, 1.03), 244)
    for j in range(2):
        x = 164 + j * 45.25
        d = j * 0.085
        p = out(t, 0.89 + d, 1.26 + d)
        if p:
            rect(m, x, 238 - 176 * p, x + 29, 238)
    ink = ImageChops.multiply(body, m)
    # twin frame strokes
    n = int(len(path) * ease(t, 0.96, 1.65))
    if n:
        f = blank()
        line(f, path[:n], 19)
        line(f, [(300 - x, 300 - y) for x, y in path[:n]], 19)
        ink = ImageChops.lighter(ink, ImageChops.multiply(f, frame))
    # Complete the mark before the static handoff
    if t >= 1.64:
        ink = ImageChops.lighter(body, frame)
    base = ink.resize((300, 300), Image.Resampling.LANCZOS)

    shade = Image.new("L", (300, 300))
    if t < 1.48:
        band = blank()
        for y0 in range(300):
            c = 68 + 184 * ramp(t, 0.0, 0.92)
            z = max(0, min(1, 1 + (y0 - c) / 75))
            rect(band, 0, y0, 163, y0 + 1, round(255 * z * (1 - ease(t, 0.83, 0.99))))
            for j in range(2):
                c = 253 - 260 * out(t, 0.89 + 0.085 * j, 1.37 + 0.085 * j)
                z = max(0, min(1, 1 + (c - y0) / 85))
                rect(
                    band,
                    164 + 45 * j,
                    y0,
                    195 + 45 * j,
                    y0 + 1,
                    round(255 * z * (1 - ease(t, 1.14, 1.4))),
                )

        shade = ImageChops.multiply(base, band.resize((300, 300)))

    def resize(im):
        return np.array(im.resize((SIZE, SIZE), Image.Resampling.LANCZOS))

    alpha = resize(base)
    return np.stack((alpha, np.minimum(alpha, resize(shade))), axis=-1)


def background():
    # Sample the banner and the Satin fade at the corners of 32x30 cells.
    grid = field(1280, 320)
    grid = np.clip(grid + 0.32 * (grid - grid.mean(axis=2, keepdims=True)), 0, 255)
    y, x = np.mgrid[-1:1:37j, -1:1:61j]
    r = np.sqrt(x * x + 0.79 * y * y)

    def smooth(v):
        a = np.clip(v, 0, 1)
        return a * a * (3 - 2 * a)

    for f in range(44, 79):
        age = f / 30 - 1.452
        scale = 0.33 + 0.67 * out(age, 0, 0.355) + 0.20 * ease(age, 0.24, 1.14)
        u = np.clip(639.5 + x * 637 / scale, 0, 1279).astype(int)
        v = np.clip(159.5 + y * 158 / scale, 0, 319).astype(int)
        opacity = smooth((age - 0.117 * r) / 0.112) * (
            1 - smooth((age - 0.375 - 0.065 * r) / 0.62)
        )
        opacity *= smooth((1.17 - age) / 0.14) * smooth(age / 0.05)
        yield np.rint(grid[v, u, ::-1] * opacity[..., None] ** 0.88).astype(np.uint8)


def encode():
    # Delta runs in the centre layer. Each run has a 24-bit pixel index,
    # byte count in pixels, then (coverage, shade coverage) pairs.
    prev = np.zeros((SIZE * SIZE, 2), np.uint8)
    data = bytearray()
    offsets = [0]
    for f in range(LAST_MARK + 1):
        pixels = draw(f / FPS).reshape(-1, 2)
        changed = np.flatnonzero(np.any(pixels != prev, axis=1))
        for region in np.split(changed, np.flatnonzero(np.diff(changed) > 3) + 1):
            if region.size == 0:
                continue
            for start in range(region[0], region[-1] + 1, 255):
                run = pixels[start : min(start + 255, region[-1] + 1)]
                data.extend(int(start).to_bytes(3, "little"))
                data.append(len(run))
                data.extend(run.tobytes())
        offsets.append(len(data))
        prev = pixels
    return offsets, data, prev[:, 0].reshape(SIZE, SIZE)


def emit(dst, name, values, ctype="UINT8"):
    dst.write(f"STATIC CONST {ctype} {name}[] = {{\n")
    for i in range(0, len(values), 32):
        dst.write("  " + ",".join(map(str, values[i : i + 32])) + ",\n")
    dst.write("};\n")


if __name__ == "__main__":
    target = (
        Path(sys.argv[1])
        if len(sys.argv) > 1
        else ROOT / "Ps4Pkg/Drivers/Ps4LogoDxe/LogoData.h"
    )
    offsets, data, alpha = encode()
    # Only nonblack pixels belong in the BGRT. Preserve the antialiased rim.
    still = Image.fromarray(
        ((alpha.astype(np.uint16) * 250 + 127) // 255).astype(np.uint8)
    )
    crop = still.crop(still.getbbox())
    assert crop.width % 2 == crop.height % 2 == 0
    assert crop.getbbox() == (0, 0, crop.width, crop.height)
    print(len(data), "delta bytes,", crop.size, "BGRT")
    with target.open("w") as dst:
        dst.write(
            "// Generated by tools/mklogo.py. SPDX-License-Identifier: BSD-2-Clause-Patent\n"
        )
        dst.write(f"#define MARK_SIZE {SIZE}\n#define LAST_MARK {LAST_MARK}\n")
        emit(dst, "mOffsets", offsets, "UINT32")
        emit(dst, "mChanges", data)
        emit(dst, "mFields", b"".join(a.tobytes() for a in background()))
    with target.with_name("StillData.h").open("w") as dst:
        dst.write(
            "// Generated by tools/mklogo.py. SPDX-License-Identifier: BSD-2-Clause-Patent\n"
        )
        dst.write(
            f"#define STILL_WIDTH {crop.width}\n#define STILL_HEIGHT {crop.height}\n"
        )
        emit(dst, "mStill", crop.tobytes())
    if len(sys.argv) > 2:
        crop.save(sys.argv[2])
