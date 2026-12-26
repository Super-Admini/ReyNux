"""从 PPT 素材 PNG 生成 ReyaiOS 的像素画头文件 user/apps/reyai_art.h。

为什么要有这一步：PPT 里的爱心/文件夹是 2048×2048 的高分辨率原图（带抗锯齿），
直接塞进内核/用户态既太大又"不够像素"。这里做的是**降采样到原生像素网格**
（box 滤波，按 alpha 预乘，避免边缘发黑），再以 0xAARRGGBB 输出，由 GUI 用
最近邻放大 —— 得到的是硬边像素画，不是糊的缩放图。

不依赖 Pillow：手写 PNG 解码（zlib + 反滤波）。

用法：
    python tools/mkart.py            # 预览（ASCII）
    python tools/mkart.py --emit     # 写 user/apps/reyai_art.h
"""
import os, sys, zlib, struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PP = os.path.join(ROOT, "_pptx", "ppt", "media")
OUT = os.path.join(ROOT, "user", "apps", "reyai_art.h")

# (源文件, 目标宽, 目标高, C 变量名, 量化色数；0 = 不量化)
# 爱心本身就是"平涂红 + 细微明暗变化"，量化反而会塌成一色，所以保留原色阶；
# 两个图标是渐变更杂的 AI 图，量化到 16 色才有干净的像素画观感。
SPECS = [
    ("image1.png", 28, 28, "art_heart", 0),
    ("image3.png", 24, 24, "art_files", 16),
    ("image4.png", 24, 24, "art_term",  16),
]


def decode_png(path):
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n", path
    off, idat = 8, b""
    W = H = bd = ct = inter = None
    while off < len(d):
        ln = struct.unpack(">I", d[off:off + 4])[0]
        typ = d[off + 4:off + 8]
        data = d[off + 8:off + 8 + ln]
        off += 12 + ln
        if typ == b"IHDR":
            W, H, bd, ct, _c, _f, inter = struct.unpack(">IIBBBBB", data)
        elif typ == b"IDAT":
            idat += data
        elif typ == b"IEND":
            break
    assert not inter and bd == 8, path
    chan = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ct]
    raw = zlib.decompress(idat)
    stride = W * chan
    out = bytearray(W * H * chan)
    prev = bytearray(stride)
    pos = 0
    for y in range(H):
        f = raw[pos]; pos += 1
        line = bytearray(raw[pos:pos + stride]); pos += stride
        if f == 1:
            for i in range(chan, stride):
                line[i] = (line[i] + line[i - chan]) & 0xFF
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif f == 3:
            for i in range(stride):
                a = line[i - chan] if i >= chan else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif f == 4:
            for i in range(stride):
                a = line[i - chan] if i >= chan else 0
                b = prev[i]
                c = prev[i - chan] if i >= chan else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return W, H, chan, out


def alpha_bbox(W, H, chan, px, thresh=40):
    """内容的外接框（只看 alpha）。素材四周有大片空白，不裁的话图标只占一小块。"""
    x0, y0, x1, y1 = W, H, -1, -1
    step = max(1, W // 512)
    for y in range(0, H, step):
        for x in range(0, W, step):
            if px[(y * W + x) * chan + chan - 1] >= thresh:
                if x < x0: x0 = x
                if x > x1: x1 = x
                if y < y0: y0 = y
                if y > y1: y1 = y
    if x1 < x0:
        return 0, 0, W, H
    return x0, y0, x1 + 1, y1 + 1


def crop_slice(W, H, chan, px, box):
    """把 (x0,y0,x1,y1) 裁出来，返回新的 (W,H,chan,px)（仍是紧凑行）。"""
    x0, y0, x1, y1 = box
    nw, nh = x1 - x0, y1 - y0
    out = bytearray(nw * nh * chan)
    for y in range(nh):
        s = ((y0 + y) * W + x0) * chan
        out[y * nw * chan:(y + 1) * nw * chan] = px[s:s + nw * chan]
    return nw, nh, chan, out


def box_down(W, H, chan, px, tw, th, crop=None):
    """按 alpha 预乘做 box 降采样，返回 tw*th 个 0xAARRGGBB。"""
    if crop:
        W, H, chan, px = crop_slice(W, H, chan, px, crop)
    res = []
    for ty in range(th):
        y0, y1 = ty * H // th, max(ty * H // th + 1, (ty + 1) * H // th)
        for tx in range(tw):
            x0, x1 = tx * W // tw, max(tx * W // tw + 1, (tx + 1) * W // tw)
            sr = sg = sb = sa = 0
            n = 0
            for y in range(y0, y1):
                base = y * W
                for x in range(x0, x1):
                    i = (base + x) * chan
                    r, g, b = px[i], px[i + 1], px[i + 2]
                    a = px[i + 3] if chan == 4 else 255
                    sr += r * a; sg += g * a; sb += b * a; sa += a
                    n += 1
            if not n:
                n = 1
            A = sa // n
            if sa == 0:
                res.append(0)
                continue
            r = sr // sa; g = sg // sa; b = sb // sa
            # 硬边：像素画不需要半透明边，阈值化即可（保住"像素"观感）
            res.append((0xFF << 24) | (r << 16) | (g << 8) | b if A >= 110 else 0)
    return res


def quantize(res, ncol):
    """把不透明像素的颜色量化到 ncol 个（4bit/通道分桶后取高频桶的平均色）。
    素材本身是 AI 图，直接降采样会留下几百种抖动色 —— 量化后才是"8bit"的样子。"""
    from collections import defaultdict
    buckets = defaultdict(lambda: [0, 0, 0, 0])
    for c in res:
        if not c:
            continue
        r, g, b = (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF
        k = (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4)
        e = buckets[k]
        e[0] += r; e[1] += g; e[2] += b; e[3] += 1
    top = sorted(buckets.items(), key=lambda kv: -kv[1][3])[:ncol]
    pal = [(e[1] // e[3], e[2] // e[3], e[3] // e[3]) for _k, e in top]
    out = []
    for c in res:
        if not c:
            out.append(0)
            continue
        r, g, b = (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF
        best, bd = pal[0], 1 << 30
        for p in pal:
            d = (p[0] - r) ** 2 + (p[1] - g) ** 2 + (p[2] - b) ** 2
            if d < bd:
                bd, best = d, p
        out.append((0xFF << 24) | (best[0] << 16) | (best[1] << 8) | best[2])
    return out


def preview(res, w, h):
    """按颜色分配字符，便于肉眼判断形状（同色同字符）。"""
    chars = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
    seen = {}
    for y in range(h):
        line = ""
        for x in range(w):
            c = res[y * w + x]
            if c == 0:
                line += "."
                continue
            rgb = c & 0xFFFFFF
            if rgb not in seen:
                seen[rgb] = chars[len(seen) % len(chars)]
            line += seen[rgb]
        print("   " + line)
    print("   色数=%d" % len(seen))


def emit(allres):
    L = []
    L.append("/* 自动生成，勿手改 —— 由 tools/mkart.py 从 ReyaiOS8.8GUI.pptx 的素材降采样而来。\n")
    L.append(" *\n")
    L.append(" * 每个图标是**原生像素网格**（不是缩放图）：爱心 32x32、文件夹 24x24。\n")
    L.append(" * 像素格式 0xAARRGGBB；alpha 只有 0x00(透明) 与 0xFF(不透明) 两档，\n")
    L.append(" * 因为像素画要的就是硬边。GUI 用最近邻放大到任意尺寸。 */\n")
    L.append("#pragma once\n")
    L.append("#include \"../lib/rey.h\"\n\n")
    L.append("typedef struct { int w, h; const u32 *px; } reyart;\n\n")
    for name, w, h, res, alpha in allres:
        L.append("/* %s  %dx%d */\n" % (name, w, h))
        L.append("static const u32 %s_px[%d] = {\n" % (name, w * h))
        for y in range(h):
            row = res[y * w:(y + 1) * w]
            L.append("    " + "".join("0x%08X," % c for c in row) + "\n")
        L.append("};\n")
        L.append("static const reyart %s = { %d, %d, %s_px };\n\n" % (name, w, h, name))
    open(OUT, "w", encoding="utf-8", newline="\n").write("".join(L))
    print("[ok] 写入 %s" % OUT)


def main():
    do_emit = "--emit" in sys.argv
    allres = []
    for fn, tw, th, name, ncol in SPECS:
        p = os.path.join(PP, fn)
        W, H, chan, px = decode_png(p)
        bb = alpha_bbox(W, H, chan, px)
        print("== %s  源 %dx%d  外接框 %s" % (fn, W, H, bb))
        res = box_down(W, H, chan, px, tw, th, crop=bb)
        if ncol:
            res = quantize(res, ncol)
        preview(res, tw, th)
        allres.append((name, tw, th, res, True))
    if do_emit:
        emit(allres)


if __name__ == "__main__":
    main()
