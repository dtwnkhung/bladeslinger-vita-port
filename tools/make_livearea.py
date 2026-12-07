#!/usr/bin/env python3
"""Procedurally generate 100% original 8-bit indexed PS Vita LiveArea PNGs for BSLG00001.

Zero copyrighted game artwork is read or embedded. All graphics are rendered
from geometric primitives and a built-in bitmap font.
"""
import argparse
import math
import os
from PIL import Image, ImageDraw

TEMPLATE_XML = """<?xml version="1.0" encoding="utf-8"?>
<livearea style="a1" format-ver="01.00" content-rev="1">
  <livearea-background>
    <image>bg.png</image>
  </livearea-background>
  <gate>
    <startup-image>startup.png</startup-image>
  </gate>
</livearea>
"""

FONT_5X7 = {
    "A": ["01110", "10001", "10001", "11111", "10001", "10001", "10001"],
    "B": ["11110", "10001", "10001", "11110", "10001", "10001", "11110"],
    "C": ["01110", "10001", "10000", "10000", "10000", "10001", "01110"],
    "D": ["11110", "10001", "10001", "10001", "10001", "10001", "11110"],
    "E": ["11111", "10000", "10000", "11110", "10000", "10000", "11111"],
    "F": ["11111", "10000", "10000", "11110", "10000", "10000", "10000"],
    "G": ["01110", "10001", "10000", "10111", "10001", "10001", "01110"],
    "H": ["10001", "10001", "10001", "11111", "10001", "10001", "10001"],
    "I": ["11111", "00100", "00100", "00100", "00100", "00100", "11111"],
    "L": ["10000", "10000", "10000", "10000", "10000", "10000", "11111"],
    "M": ["10001", "11011", "10101", "10101", "10001", "10001", "10001"],
    "N": ["10001", "11001", "10101", "10011", "10001", "10001", "10001"],
    "O": ["01110", "10001", "10001", "10001", "10001", "10001", "01110"],
    "P": ["11110", "10001", "10001", "11110", "10000", "10000", "10000"],
    "R": ["11110", "10001", "10001", "11110", "10100", "10010", "10001"],
    "S": ["01111", "10000", "10000", "01110", "00001", "00001", "11110"],
    "T": ["11111", "00100", "00100", "00100", "00100", "00100", "00100"],
    "U": ["10001", "10001", "10001", "10001", "10001", "10001", "01110"],
    "V": ["10001", "10001", "10001", "10001", "10001", "01010", "00100"],
    "W": ["10001", "10001", "10001", "10101", "10101", "11011", "10001"],
    ":": ["00000", "00100", "00100", "00000", "00100", "00100", "00000"],
    " ": ["00000", "00000", "00000", "00000", "00000", "00000", "00000"],
}


def make_radial_bg(w: int, h: int, c_inner=(62, 26, 16), c_outer=(14, 8, 9)) -> Image.Image:
    im = Image.new("RGB", (w, h))
    px = im.load()
    cx, cy = w * 0.5, h * 0.45
    max_r = math.hypot(w * 0.58, h * 0.62)
    for y in range(h):
        dy = y - cy
        for x in range(w):
            t = min(1.0, math.hypot(x - cx, dy) / max_r)
            t2 = t * t
            r = int(c_inner[0] * (1 - t2) + c_outer[0] * t2)
            g = int(c_inner[1] * (1 - t2) + c_outer[1] * t2)
            b = int(c_inner[2] * (1 - t2) + c_outer[2] * t2)
            px[x, y] = (r, g, b)
    return im


def draw_pixel_text(draw: ImageDraw.ImageDraw, text: str, cx: int, cy: int, scale: int, fill, shadow=(10, 5, 5), spacing: int = 1):
    text = text.upper()
    glyph_w = 5 * scale
    gap = spacing * scale
    total_w = len(text) * glyph_w + max(0, len(text) - 1) * gap
    total_h = 7 * scale
    x0 = cx - total_w // 2
    y0 = cy - total_h // 2
    off = max(1, scale // 2)
    for idx, ch in enumerate(text):
        rows = FONT_5X7.get(ch, FONT_5X7[" "])
        gx = x0 + idx * (glyph_w + gap)
        for ry, row in enumerate(rows):
            for rx, bit in enumerate(row):
                if bit == "1":
                    px0 = gx + rx * scale
                    py0 = y0 + ry * scale
                    if shadow:
                        draw.rectangle([px0 + off, py0 + off, px0 + scale - 1 + off, py0 + scale - 1 + off], fill=shadow)
                    draw.rectangle([px0, py0, px0 + scale - 1, py0 + scale - 1], fill=fill)


def draw_emblem(draw: ImageDraw.ImageDraw, cx: int, cy: int, radius: int):
    # Outer mystic amber ring & inner bronze ring
    w_out = max(2, radius // 22)
    draw.ellipse([cx - radius, cy - radius, cx + radius, cy + radius], outline=(232, 138, 42), width=w_out)
    r2 = int(radius * 0.82)
    draw.ellipse([cx - r2, cy - r2, cx + r2, cy + r2], outline=(188, 136, 62), width=max(1, w_out - 1))

    # Stylized mystic 6-point star sigil inside the ring
    r_star = int(radius * 0.78)
    tri1 = []
    tri2 = []
    for k in range(3):
        a1 = math.radians(-90 + k * 120)
        a2 = math.radians(90 + k * 120)
        tri1.append((cx + int(math.cos(a1) * r_star), cy + int(math.sin(a1) * r_star)))
        tri2.append((cx + int(math.cos(a2) * r_star), cy + int(math.sin(a2) * r_star)))
    draw.polygon(tri1, outline=(245, 166, 58), width=max(2, radius // 26))
    draw.polygon(tri2, outline=(214, 96, 36), width=max(2, radius // 26))

    # Vertical stylized gunblade silhouette (silver blade + bronze crossguard + leather grip)
    bw = max(4, int(radius * 0.14))
    blade_top = cy - int(radius * 0.16)
    blade_bot = cy + int(radius * 0.86)
    blade_tip = cy + int(radius * 1.02)
    # Left bright steel half, right shaded steel half
    draw.polygon([(cx, blade_top), (cx - bw, blade_top), (cx - bw + max(1, bw // 4), blade_bot), (cx, blade_tip)], fill=(230, 236, 242))
    draw.polygon([(cx, blade_top), (cx + bw, blade_top), (cx + bw - max(1, bw // 4), blade_bot), (cx, blade_tip)], fill=(154, 166, 178))
    # Crossguard (warm antique gold)
    gw = int(radius * 0.48)
    gh = max(4, int(radius * 0.13))
    draw.polygon([
        (cx - gw, blade_top - gh // 2),
        (cx + gw, blade_top - gh // 2),
        (cx + int(gw * 0.78), blade_top + gh // 2),
        (cx - int(gw * 0.78), blade_top + gh // 2),
    ], fill=(220, 168, 78))
    # Center glowing spirit gem on guard
    gem = max(3, int(radius * 0.09))
    draw.polygon([(cx, blade_top - gem), (cx + gem, blade_top), (cx, blade_top + gem), (cx - gem, blade_top)], fill=(255, 120, 44))
    # Grip + Pommel
    hw = max(3, int(radius * 0.10))
    hilt_top = cy - int(radius * 0.56)
    draw.rectangle([cx - hw, hilt_top, cx + hw, blade_top - gh // 2], fill=(92, 50, 30))
    pm = max(4, int(radius * 0.13))
    draw.polygon([(cx, hilt_top - pm), (cx + pm, hilt_top), (cx, hilt_top + pm), (cx - pm, hilt_top)], fill=(235, 184, 88))


def draw_frame(draw: ImageDraw.ImageDraw, w: int, h: int, pad: int, rounded: bool = False):
    gold = (218, 164, 78)
    bronze = (138, 86, 38)
    if rounded:
        draw.rounded_rectangle([pad, pad, w - 1 - pad, h - 1 - pad], radius=16, outline=gold, width=3)
    else:
        draw.rectangle([pad, pad, w - 1 - pad, h - 1 - pad], outline=gold, width=2)
        p2 = pad + 5
        draw.rectangle([p2, p2, w - 1 - p2, h - 1 - p2], outline=bronze, width=1)


def save_indexed_png(im: Image.Image, out_path: str) -> None:
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    q = im.convert("RGB").quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG)
    q.save(out_path, format="PNG", optimize=True)


def make_icon0() -> Image.Image:
    im = make_radial_bg(128, 128, (76, 30, 18), (16, 8, 9))
    d = ImageDraw.Draw(im)
    draw_frame(d, 128, 128, 4)
    draw_emblem(d, 64, 46, 32)
    draw_pixel_text(d, "BLADE", 64, 96, scale=2, fill=(242, 198, 108), spacing=1)
    draw_pixel_text(d, "SLINGER", 64, 110, scale=1, fill=(224, 152, 74), spacing=2)
    return im


def make_pic0() -> Image.Image:
    im = make_radial_bg(960, 544, (74, 30, 18), (14, 7, 8))
    d = ImageDraw.Draw(im)
    draw_frame(d, 960, 544, 16)
    draw_emblem(d, 480, 198, 108)
    draw_pixel_text(d, "BLADESLINGER", 480, 376, scale=8, fill=(244, 196, 102), spacing=2)
    draw_pixel_text(d, "PS VITA HOMEBREW LOADER", 480, 450, scale=3, fill=(224, 148, 76), spacing=2)
    return im


def make_bg() -> Image.Image:
    im = make_radial_bg(840, 500, (70, 28, 16), (14, 7, 8))
    d = ImageDraw.Draw(im)
    draw_frame(d, 840, 500, 14)
    draw_emblem(d, 420, 165, 92)
    draw_pixel_text(d, "BLADESLINGER", 420, 318, scale=7, fill=(244, 196, 102), spacing=2)
    return im


def make_startup() -> Image.Image:
    im = make_radial_bg(280, 158, (72, 30, 18), (16, 8, 10))
    d = ImageDraw.Draw(im)
    draw_frame(d, 280, 158, 5, rounded=True)
    draw_emblem(d, 140, 56, 34)
    draw_pixel_text(d, "BLADESLINGER", 140, 112, scale=3, fill=(244, 196, 102), spacing=1)
    draw_pixel_text(d, "TAP TO LAUNCH", 140, 138, scale=2, fill=(228, 152, 76), spacing=1)
    return im


def main() -> int:
    ap = argparse.ArgumentParser(description="Procedurally generate 8-bit indexed LiveArea assets for BSLG00001")
    ap.add_argument("--out-dir", default="sce_sys")
    args = ap.parse_args()

    out_icon0 = os.path.join(args.out_dir, "icon0.png")
    out_pic0 = os.path.join(args.out_dir, "pic0.png")
    out_bg = os.path.join(args.out_dir, "livearea", "contents", "bg.png")
    out_startup = os.path.join(args.out_dir, "livearea", "contents", "startup.png")
    out_xml = os.path.join(args.out_dir, "livearea", "contents", "template.xml")

    save_indexed_png(make_icon0(), out_icon0)
    save_indexed_png(make_pic0(), out_pic0)
    save_indexed_png(make_bg(), out_bg)
    save_indexed_png(make_startup(), out_startup)

    os.makedirs(os.path.dirname(out_xml), exist_ok=True)
    with open(out_xml, "w", encoding="utf-8", newline="\n") as f:
        f.write(TEMPLATE_XML)

    for p, sz in ((out_icon0, (128, 128)), (out_pic0, (960, 544)), (out_bg, (840, 500)), (out_startup, (280, 158))):
        with Image.open(p) as chk:
            assert chk.size == sz and chk.mode == "P", f"Invalid LiveArea PNG {p}: {chk.size} {chk.mode}"
            print(f"[make_livearea] OK {p} ({chk.size[0]}x{chk.size[1]}, mode={chk.mode}, {os.path.getsize(p)} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
