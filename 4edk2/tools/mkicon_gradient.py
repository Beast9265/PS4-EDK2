#!/usr/bin/env python3
"""The 42EDK II app icon: the mark (tools/mkicon.py, letters and arrow, no frame) in white over a gradient in which the
colours of the Windows, Tux and Apple logos (tools/os_colors.txt) blend into each other.
Only the colours are taken; no logo shape is drawn.

usage: mkicon_gradient.py <out.png> [size]      (sce_sys/icon0.png is 512x512 RGB)
"""
import os
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mkicon import S, shapes  # noqa: E402

FILL = 0.80                                  # share of the icon the letters span (no frame)

HERE = os.path.dirname(os.path.abspath(__file__))


def colors():
    out = []
    for ln in open(os.path.join(HERE, 'os_colors.txt')):
        ln = ln.strip()
        if ln and not ln.startswith('#'):
            h = ln.split()[0]
            out.append(tuple(int(h[i:i + 2], 16) for i in (0, 2, 4)))
    return out


def to_lin(c):
    c = np.asarray(c, float) / 255
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def to_srgb(c):
    c = np.clip(c, 0, 1)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * c ** (1 / 2.4) - 0.055) * 255


def mark(size):
    """The letters and the arrow of the mark, without its frame, grown to FILL of the icon."""
    W = round(size * S * FILL / 0.58)        # shapes() puts its content in 0.21..0.79 of W
    m, _ = shapes(W)
    o = (W - size * S) // 2
    return m.crop((o, o, o + size * S, o + size * S)).resize((size, size), Image.LANCZOS)


def render(size):
    """Large colour fields that melt into each other: each logo colour is a soft blob, placed
    so related colours sit side by side, blended in linear light; the Apple greys and Tux's
    black give the depth in the lower corners."""
    cols = colors()
    seeds = [  # (hex, x, y, weight, radius)
        ('00A4EF', 0.10, 0.10, 1.0, 0.30), ('0078D6', 0.45, 0.02, 1.0, 0.28),
        ('0067C0', 0.95, 0.05, 1.0, 0.26), ('7FBA00', 0.05, 0.60, 1.0, 0.26),
        ('FFB900', 0.45, 0.70, 1.0, 0.24), ('FFCC00', 0.20, 0.95, 0.9, 0.22),
        ('F4A400', 0.75, 0.55, 1.0, 0.22), ('F25022', 1.00, 0.85, 1.0, 0.24),
        ('A2AAAD', 0.75, 0.25, 0.6, 0.20), ('555555', 0.55, 1.05, 0.5, 0.18),
        ('000000', 1.05, 1.10, 0.6, 0.18), ('FFFFFF', 0.40, 0.35, 0.25, 0.14),
    ]
    known = {'%02X%02X%02X' % c for c in cols}
    seeds = [s for s in seeds if s[0] in known]
    y, x = np.mgrid[0:size, 0:size] / (size - 1)
    # a gentle warp so the boundaries curve instead of forming circles
    xw = x + 0.06 * np.sin(3.0 * y + 0.5)
    yw = y + 0.06 * np.sin(2.6 * x + 1.7)
    acc = np.zeros((size, size, 3))
    tot = np.full((size, size), 1e-9)
    for h, px, py, w, r in seeds:
        c = to_lin(tuple(int(h[i:i + 2], 16) for i in (0, 2, 4)))
        k = w * np.exp(-((xw - px) ** 2 + (yw - py) ** 2) / (2 * r ** 2)) ** 1.6
        acc += k[..., None] * c
        tot += k
    rgb = to_srgb(acc / tot[..., None])

    a = np.asarray(mark(size), float)[..., None] / 255
    rgb = rgb * (1 - a) + 255 * a                                             # Tux white mark
    return Image.fromarray(rgb.round().astype(np.uint8), 'RGB')


if __name__ == '__main__':
    out = sys.argv[1]
    size = int(sys.argv[2]) if len(sys.argv) > 2 else 512
    render(size).save(out)
    print(out, size)
