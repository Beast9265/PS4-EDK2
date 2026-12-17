#!/usr/bin/env python3
"""The 42EDK II mark, black and white.

A rounded square drawn as a frame (not filled). Inside, solid: a "4" top left and, as a
separate shape from under it, an arrow that runs down, bends and points right into the
"II" that fills the right half.

Used for the app icon (sce_sys/icon0.png, black lines on white) and, through
tools/mklogo.py, for the UEFI boot screen (white lines on black).

usage: mkicon.py <out.png> [size]
"""
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFilter

S = 4                                        # supersampling


def shapes(W):
    """Filled shapes of the letters and the arrow, as an L mask W x W (the frame excluded)."""
    mask = Image.new('L', (W, W), 0)
    d = ImageDraw.Draw(mask)
    on = 255

    c0, c1 = round(W * 0.21), round(W * 0.79)   # content box
    C = c1 - c0
    t = round(C * 0.095)                     # stroke weight of the solid shapes

    # "II": two stems with slab serifs, full content height, right side
    sw, gap = round(C * 0.16), round(C * 0.10)
    ix = c1 - (2 * sw + gap)
    for k in range(2):
        x = ix + k * (sw + gap)
        sx = x + (sw - t) // 2
        d.rectangle((x, c0, x + sw, c0 + t), fill=on)
        d.rectangle((x, c1 - t, x + sw, c1), fill=on)
        d.rectangle((sx, c0, sx + t, c1), fill=on)

    # "4": diagonal, crossbar, stem
    L0, L1 = c0, ix - round(C * 0.10)
    sx = L0 + round((L1 - L0) * 0.55)
    h4 = round(C * 0.46)
    bar = c0 + round(h4 * 0.66)
    d.rectangle((sx, c0, sx + t, c0 + h4), fill=on)
    d.rectangle((L0, bar, min(L1, sx + t + round(C * 0.08)), bar + t), fill=on)
    d.polygon([(sx, c0), (sx + t, c0), (L0 + t * 1.25, bar), (L0, bar)], fill=on)
    d.rectangle((L0, bar, round(L0 + t * 1.25), bar + t), fill=on)

    # the arrow: under the 4's stem, down, a quarter bend, right towards the II
    top = c0 + h4 + round(C * 0.09)
    R = round(C * 0.15)
    yb = c1
    d.rectangle((sx, top, sx + t, yb - R), fill=on)
    ring = (sx, yb - 2 * R, sx + 2 * R, yb)
    d.pieslice(ring, 90, 180, fill=on)
    d.pieslice((ring[0] + t, ring[1] + t, ring[2] - t, ring[3] - t), 90, 180, fill=0)
    tip = ix - round(C * 0.05)
    hl, hh = round(C * 0.11), round(C * 0.10)
    d.rectangle((sx + R, yb - t, tip - hl + 1, yb), fill=on)
    cy = yb - t / 2
    d.polygon([(tip - hl, cy - hh), (tip, cy), (tip - hl, cy + hh)], fill=on)
    return mask, C


def outline(mask, width):
    """The inner outline of a filled mask: the mask minus its erosion by `width` pixels."""
    eroded, done = mask, 0
    while done < width:                      # erode in small steps (MinFilter cost grows with size)
        n = min(9, 2 * (width - done) + 1)
        eroded = eroded.filter(ImageFilter.MinFilter(n))
        done += n // 2
    return ImageChops.subtract(mask, eroded)


def mark_mask(size):
    """The whole mark (frame + outlined letters + outlined arrow) as an L mask size x size."""
    W = size * S
    fill, C = shapes(W)
    line = max(S, round(C * 0.026))          # line width of the frame
    lines = fill                             # the letters and the arrow stay solid
    frame = Image.new('L', (W, W), 0)
    m = round(W * 0.06)
    ImageDraw.Draw(frame).rounded_rectangle((m, m, W - m, W - m), radius=round(W * 0.21),
                                            outline=255, width=line)
    return ImageChops.lighter(lines, frame).resize((size, size), Image.LANCZOS)


def render(size, ink=(0, 0, 0), bg=(255, 255, 255)):
    """RGB picture: `ink` lines on `bg`."""
    a = mark_mask(size)
    img = Image.new('RGB', (size, size), bg)
    img.paste(Image.new('RGB', (size, size), ink), (0, 0), a)
    return img


if __name__ == '__main__':
    out = sys.argv[1]
    size = int(sys.argv[2]) if len(sys.argv) > 2 else 512
    render(size).save(out)
    print(out, size)
