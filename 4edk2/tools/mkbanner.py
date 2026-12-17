#!/usr/bin/env python3
"""README banner: the 42EDK II icon's colour field (mkicon_gradient.py), stretched to a wide
strip, with the white mark on the left and the project name next to it.

usage: mkbanner.py <out.png> [width]          (docs/banner.png is 1600 wide, 4:1)
"""
import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mkicon_gradient import colors, mark, to_lin, to_srgb  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = os.path.join(HERE, '..', 'assets', 'fonts', 'NotoSansJP-Medium.otf')


def field(w, h):
    """The icon's soft colour blobs, laid out along a wide strip."""
    seeds = [  # (hex, x, y, weight, radius)  x in 0..1 of the width, y of the height
        ('00A4EF', 0.02, 0.10, 1.0, 0.30), ('0078D6', 0.22, 0.00, 1.0, 0.30),
        ('7FBA00', 0.00, 0.90, 1.0, 0.30), ('FFB900', 0.25, 0.85, 1.0, 0.28),
        ('FFCC00', 0.45, 1.05, 0.9, 0.26), ('A2AAAD', 0.45, 0.20, 0.6, 0.22),
        ('0067C0', 0.62, 0.05, 1.0, 0.30), ('F4A400', 0.70, 0.80, 1.0, 0.26),
        ('F25022', 0.95, 0.85, 1.0, 0.30), ('555555', 0.88, 0.15, 0.5, 0.24),
        ('000000', 1.05, 0.40, 0.5, 0.20), ('FFFFFF', 0.35, 0.45, 0.20, 0.16),
    ]
    known = {'%02X%02X%02X' % c for c in colors()}
    seeds = [s for s in seeds if s[0] in known]
    y, x = np.mgrid[0:h, 0:w].astype(float)
    x /= (w - 1); y /= (h - 1)
    asp = w / h
    xw = x + 0.03 * np.sin(3.0 * y + 0.5)
    yw = y + 0.10 * np.sin(6.0 * x + 1.7)
    acc = np.zeros((h, w, 3)); tot = np.full((h, w), 1e-9)
    for hx, px, py, wt, r in seeds:
        c = to_lin(tuple(int(hx[i:i + 2], 16) for i in (0, 2, 4)))
        d2 = ((xw - px) * asp / 2.2) ** 2 + (yw - py) ** 2
        k = wt * np.exp(-d2 / (2 * r ** 2)) ** 1.6
        acc += k[..., None] * c; tot += k
    return to_srgb(acc / tot[..., None])


def render(w):
    h = w // 4
    rgb = field(w, h)
    # darken a little under the text so white stays readable
    rgb = rgb * 0.88
    img = Image.fromarray(rgb.round().astype(np.uint8), 'RGB')
    ms = int(h * 0.78)
    m = mark(ms)
    pad = (h - ms) // 2
    img.paste((255, 255, 255), (pad, pad), m)
    d = ImageDraw.Draw(img)
    tx = pad + ms + h // 6
    big = ImageFont.truetype(FONT, int(h * 0.30))
    small = ImageFont.truetype(FONT, int(h * 0.095))
    d.text((tx, int(h * 0.16)), 'PS4-EDK2', font=big, fill='white')
    d.text((tx, int(h * 0.60)), 'UEFI firmware and Windows drivers for PlayStation 4', font=small, fill='white')
    return img


if __name__ == '__main__':
    out = sys.argv[1]
    w = int(sys.argv[2]) if len(sys.argv) > 2 else 1600
    render(w).save(out, optimize=True)
    print(out, w)
