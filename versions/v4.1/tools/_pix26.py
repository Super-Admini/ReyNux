# -*- coding: utf-8 -*-
"""构建前壁纸体检：wallpaper.bmp 中点应为沙色 R234 G183 B118（BGR 存储），
wallpaper26.bmp 中点应为紫粉调。防遗留后台任务把壁纸写黑（批0f 教训）。"""
import struct, sys

def mid(path):
    with open(path, "rb") as f:
        d = f.read(54)
        if d[:2] != b"BM":
            return None
        off, w, h = struct.unpack_from("<I", d, 10)[0], \
            struct.unpack_from("<i", d, 18)[0], struct.unpack_from("<i", d, 22)[0]
        f.seek(off)
        rowsz = (w * 3 + 3) & ~3
        y = h // 2 if h > 0 else (-h) // 2
        f.seek(off + y * rowsz + (w // 2) * 3)
        b, g, r = f.read(3)
        return (r, g, b)

for p, want in [("art/wallpaper.bmp", (234, 183, 118)),
                ("art/wallpaper26.bmp", None)]:
    try:
        m = mid(p)
    except OSError as e:
        print(p, "READ FAIL", e); continue
    if m is None:
        print(p, "NOT BMP"); continue
    dark = sum(m) < 120
    ok = "" if want is None else ("OK" if m == want else "!! want %s" % (want,))
    print(p, "mid RGB=%s %s%s" % (m, ok, " [DARK!]" if dark else ""))
