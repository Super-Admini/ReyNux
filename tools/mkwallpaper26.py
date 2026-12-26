#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""批7：生成 26H1 粉蓝渐变壁纸 art/wallpaper26.bmp（1024x512 24bpp bottom-up）。

来源：ReyaiOS10 26H1.pptx 里抠出的壁纸缩略 image1.png（RGBA）。直接对它做
双线性放大到 1024x512 —— 渐变场放大不会糊，还能完整保留原稿的网格渐变
（中心比四角双线性更饱和的紫，是拟不出模型的数据，别试图用四角色重拟合）。
最后叠一层确定性颗粒噪点（原稿有可见 grain，同时压住 8bit 渐变条带）。
"""
import os, struct, zlib

SRC = os.path.join(os.path.dirname(__file__), "..", "build", "ppt10", "image1.png")
DST = os.path.join(os.path.dirname(__file__), "..", "art", "wallpaper26.bmp")
W, H = 1024, 512

def read_png_rgba(path):
    """最小 PNG 解码：8bit、非交错、colortype 2/6（RGB/RGBA），输出 RGBA。"""
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', 'not a png'
    pos, idat, w, h, bd, ct = 8, b'', 0, 0, 0, 0
    while pos < len(d):
        ln = struct.unpack('>I', d[pos:pos+4])[0]
        typ = d[pos+4:pos+8]
        data = d[pos+8:pos+8+ln]
        if typ == b'IHDR':
            w, h, bd, ct = struct.unpack('>IIBB', data[:10])
        elif typ == b'IDAT':
            idat += data
        elif typ == b'IEND':
            break
        pos += 12 + ln
    assert bd == 8 and ct in (2, 6) and w > 0 and h > 0, (bd, ct)
    nch = 3 if ct == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * nch
    out = bytearray(w * h * 4)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]; p += 1
        line = bytearray(raw[p:p+stride]); p += stride
        if f == 1:
            for i in range(nch, stride):
                line[i] = (line[i] + line[i-nch]) & 0xFF
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif f == 3:
            for i in range(stride):
                a = line[i-nch] if i >= nch else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif f == 4:
            for i in range(stride):
                a = line[i-nch] if i >= nch else 0
                b = prev[i]
                c = prev[i-nch] if i >= nch else 0
                pp = a + b - c
                pa, pb, pc = abs(pp-a), abs(pp-b), abs(pp-c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        prev = line
        o = y * w * 4
        for x in range(w):
            s = x * nch
            out[o:o+3] = line[s:s+3]
            out[o+3] = line[s+3] if nch == 4 else 255
            o += 4
    return w, h, out

def main():
    sw, sh, src = read_png_rgba(os.path.abspath(SRC))
    # 预乘 alpha 后的双线性放大（渐变图基本全不透明，预乘只为边角羽化不出白边）
    rows = []
    for y in range(H):
        fy = y * (sh - 1) / (H - 1)
        y0 = int(fy); y1 = min(y0 + 1, sh - 1); ty = fy - y0
        row = bytearray(W * 3)
        for x in range(W):
            fx = x * (sw - 1) / (W - 1)
            x0 = int(fx); x1 = min(x0 + 1, sw - 1); tx = fx - x0
            acc = [0, 0, 0, 0]
            for (yy, wy) in ((y0, 1 - ty), (y1, ty)):
                for (xx, wx) in ((x0, 1 - tx), (x1, tx)):
                    o = (yy * sw + xx) * 4
                    a = src[o+3]
                    acc[0] += src[o]   * a * wx * wy
                    acc[1] += src[o+1] * a * wx * wy
                    acc[2] += src[o+2] * a * wx * wy
                    acc[3] += a * wx * wy
            o = x * 3
            if acc[3] <= 0:
                row[o:o+3] = b'\x80\x80\x80'
            else:
                row[o]   = int(min(255, acc[0] / acc[3]))
                row[o+1] = int(min(255, acc[1] / acc[3]))
                row[o+2] = int(min(255, acc[2] / acc[3]))
        rows.append(row)
    # 颗粒：确定性哈希 ±3（三通道同值 = 亮度颗粒），压条带
    for y in range(H):
        row = rows[y]
        for x in range(W):
            n = ((x * 73856093) ^ (y * 19349663)) % 7 - 3
            o = x * 3
            for k in range(3):
                v = row[o+k] + n
                row[o+k] = 0 if v < 0 else (255 if v > 255 else v)
    # BMP bottom-up 24bpp（文件字节序 BGR —— 行内逐像素翻转）
    stride = W * 3
    pad = b'\0' * 0            # 1024*3 已是 4 的倍数，无填充
    hdr = b'BM' + struct.pack('<IHHI', 54 + stride * H, 0, 0, 54)
    hdr += struct.pack('<IiiHHIIiiII', 40, W, H, 1, 24, 0, stride * H, 2835, 2835, 0, 0)
    bgr = bytearray(stride)
    with open(os.path.abspath(DST), 'wb') as f:
        f.write(hdr)
        for y in range(H - 1, -1, -1):
            row = rows[y]
            for x in range(W):
                o = x * 3
                bgr[o] = row[o+2]; bgr[o+1] = row[o+1]; bgr[o+2] = row[o]
            f.write(bytes(bgr))
            f.write(pad)
    print(f'[wallpaper26] {sw}x{sh} -> {W}x{H}, {os.path.getsize(os.path.abspath(DST))} bytes')

if __name__ == '__main__':
    main()
