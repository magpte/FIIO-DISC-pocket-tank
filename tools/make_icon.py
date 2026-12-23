#!/usr/bin/env python3
"""Generate icon.png for the DISC launcher (144x144 RGBA PNG, pure stdlib)."""
import math
import struct
import sys
import zlib

W = H = 144
SS = 4  # supersampling


def lerp(a, b, t):
    return a + (b - a) * t


def in_rrect(x, y, x0, y0, x1, y1, r):
    if x < x0 or x > x1 or y < y0 or y > y1:
        return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


def in_ellipse(x, y, cx, cy, rx, ry):
    return ((x - cx) / rx) ** 2 + ((y - cy) / ry) ** 2 <= 1.0


def in_tri(x, y, p1, p2, p3):
    def s(a, b, c):
        return (a[0] - c[0]) * (b[1] - c[1]) - (b[0] - c[0]) * (a[1] - c[1])
    pt = (x, y)
    d1 = s(pt, p1, p2)
    d2 = s(pt, p2, p3)
    d3 = s(pt, p3, p1)
    neg = (d1 < 0) or (d2 < 0) or (d3 < 0)
    pos = (d1 > 0) or (d2 > 0) or (d3 > 0)
    return not (neg and pos)


def rgb(hexstr):
    hexstr = hexstr.lstrip("#")
    return tuple(int(hexstr[i:i + 2], 16) for i in (0, 2, 4))


BG0 = rgb("#0a2f3f")
BG1 = rgb("#12556a")
FISH = rgb("#ff9b3d")
FISH_D = rgb("#e5761f")
FIN = rgb("#ffb466")
BELLY = rgb("#ffd0a0")
EYE_W = rgb("#ffffff")
EYE_B = rgb("#10232b")
BUBBLE = rgb("#bfe9f2")
GLASS = rgb("#9fd8e6")
PLANT = rgb("#2e9e6b")


def shade(x, y, r, g, b):
    """rounded-square glass + tank scene; returns premultiplied RGBA at (x,y) in 0..W."""
    # background rounded square
    if not in_rrect(x, y, 2, 2, W - 2, H - 2, 30):
        return (0.0, 0.0, 0.0, 0.0)
    t = (x + y) / (W + H)
    col = [lerp(BG0[i], BG1[i], t) for i in range(3)]
    # water hint: lighter band near the top
    if y < 44:
        w = 0.18 * (1.0 - y / 44.0)
        col = [lerp(col[i], 255.0, w) for i in range(3)]
    # light spot
    d = math.hypot(x - 42, y - 34)
    if d < 46:
        w = 0.16 * (1.0 - d / 46.0)
        col = [lerp(col[i], 210.0, w) for i in range(3)]

    def put(c, a=1.0, alpha=1.0):
        a *= alpha
        for i in range(3):
            col[i] = lerp(col[i], c[i], a)

    # glass ring (outer bowl outline)
    rr = math.hypot(x - 72, y - 76)
    if 61.0 <= rr <= 64.5:
        put(GLASS, 0.38)
    elif 55.0 <= rr < 61.0:
        put(GLASS, 0.08)

    # gravel at the bottom
    if y > 116 and ((x * 0.7 + y * 0.3) % 9.0) < 6.0 and abs(x - 72) < 48:
        put(rgb("#3a6a78"), 0.55)

    # little plant (left, behind fish)
    for sx, sy, tx, ty, sw in ((38, 120, 26, 86, 3.4), (42, 120, 44, 78, 3.0), (34, 120, 18, 98, 2.6)):
        # distance to segment
        vx, vy = tx - sx, ty - sy
        px, py = x - sx, y - sy
        L2 = vx * vx + vy * vy
        u = max(0.0, min(1.0, (px * vx + py * vy) / L2))
        dx, dy = px - u * vx, py - u * vy
        if dx * dx + dy * dy <= sw * sw:
            put(PLANT, 0.9)
            if dx * dx + dy * dy <= (sw * 0.4) ** 2:
                put(rgb("#1d7350"), 0.7)

    # tail (behind body)
    if in_tri(x, y, (30, 76), (66, 52), (60, 100)):
        put(FISH_D)
    # dorsal fin
    if in_tri(x, y, (62, 54), (92, 52), (84, 40)) or in_tri(x, y, (60, 54), (84, 40), (80, 56)):
        put(FIN)
    # pelvic fin
    if in_tri(x, y, (70, 96), (90, 98), (80, 108)):
        put(FIN)
    # body
    if in_ellipse(x, y, 82, 76, 27, 19):
        put(FISH)
        # belly shading
        if in_ellipse(x, y, 84, 84, 24, 11):
            put(BELLY, 0.75)
        # back shading
        if in_ellipse(x, y, 80, 62, 24, 7):
            put(FIN, 0.8)
    # gill line
    if abs((x - 76) + 0.35 * (y - 76)) < 0.9 and 58 < y < 94 and 72 < x < 82:
        put(FISH_D, 0.8)
    # eye
    if in_ellipse(x, y, 98, 70, 5.2, 5.2):
        put(EYE_W)
        if in_ellipse(x, y, 99, 70, 2.7, 2.7):
            put(EYE_B)
        if in_ellipse(x, y, 97.8, 68.8, 1.0, 1.0):
            put(EYE_W)
    # mouth
    if abs((x - 108) - 0.4 * (y - 82)) < 0.9 and 96 < x < 108:
        put(FISH_D, 0.8)
    # bubbles
    for bx, by, br in ((116, 54, 5.0), (124, 38, 3.6), (110, 34, 2.6)):
        d = math.hypot(x - bx, y - by)
        if d <= br:
            put(BUBBLE, 0.30)
            if d >= br - 1.2:
                put(BUBBLE, 0.85)
            if math.hypot(x - (bx - br * 0.35), y - (by - br * 0.35)) <= br * 0.28:
                put(EYE_W, 0.9)

    return (min(255.0, max(0.0, col[0])), min(255.0, max(0.0, col[1])), min(255.0, max(0.0, col[2])), 255.0)


def render():
    rows = []
    inv = 1.0 / (SS * SS)
    for py in range(H):
        row = bytearray()
        for px in range(W):
            r = g = b = a = 0.0
            for sy in range(SS):
                for sx in range(SS):
                    x = px + (sx + 0.5) / SS
                    y = py + (sy + 0.5) / SS
                    c = shade(x, y, 0, 0, 0)
                    r += c[0] * c[3]
                    g += c[1] * c[3]
                    b += c[2] * c[3]
                    a += c[3]
            if a > 0:
                r = r / a
                g = g / a
                b = b / a
                aa = a * inv
            else:
                r = g = b = aa = 0.0
            row += bytes((int(r + 0.5), int(g + 0.5), int(b + 0.5), int(aa + 0.5)))
        rows.append(bytes(row))
    return rows


def write_png(path, rows):
    raw = b"".join(b"\x00" + r for r in rows)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "icon.png"
    write_png(out, render())
    print("wrote", out, f"{W}x{H}")
