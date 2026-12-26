#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""批7：把 26H1 Dock 的位图素材（image2 狐狸=浏览器、image3 齿轮=设置）
降采样成 48x48 RGBA，生成 user/apps/dock_art.h。

降采样用预乘 alpha 的盒滤波：透明像素大多是 (0,0,0,0)，直接平均 RGB 会
把边缘染黑（光晕），先乘 alpha 再除回去就没这个问题。
shell10 侧逐像素 blend(dyn, RGB, a)，抗锯齿边缘直接进混合，不需要色键。
"""
import os, struct, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = {
    'dock_fox':  os.path.join(HERE, '..', 'build', 'ppt10', 'image2.png'),
    'dock_gear': os.path.join(HERE, '..', 'build', 'ppt10', 'image3.png'),
}
DST = os.path.join(HERE, '..', 'user', 'apps', 'dock_art.h')
N = 48

def read_png_rgba(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', path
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
    assert bd == 8 and ct in (2, 6), (path, bd, ct)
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

def downscale(w, h, buf, n):
    """预乘盒滤波降采样到 n x n。"""
    out = bytearray(n * n * 4)
    for dy in range(n):
        sy0 = dy * h // n
        sy1 = max(sy0 + 1, (dy + 1) * h // n)
        for dx in range(n):
            sx0 = dx * w // n
            sx1 = max(sx0 + 1, (dx + 1) * w // n)
            ar = ag = ab = aa = cnt = 0
            for sy in range(sy0, sy1):
                for sx in range(sx0, sx1):
                    o = (sy * w + sx) * 4
                    a = buf[o+3]
                    ar += buf[o]   * a
                    ag += buf[o+1] * a
                    ab += buf[o+2] * a
                    aa += a
                    cnt += 1
            o = (dy * n + dx) * 4
            if aa == 0:
                out[o:o+4] = b'\0\0\0\0'
            else:
                out[o]   = min(255, ar // aa)
                out[o+1] = min(255, ag // aa)
                out[o+2] = min(255, ab // aa)
                out[o+3] = aa // cnt
    return out

def emit(names):
    parts = [
        '/* 自动生成：tools/png2c.py —— 26H1 Dock 位图素材（RGBA 每通道 1 字节，',
        ' * 48x48）。来源：ReyaiOS10 26H1.pptx 抠图。不要手改，重跑生成器。 */',
        '#ifndef DOCK_ART_H',
        '#define DOCK_ART_H',
    ]
    for name, path in names:
        w, h, buf = read_png_rgba(os.path.abspath(path))
        small = downscale(w, h, buf, N)
        parts.append(f'#define {name.upper()}_W {N}')
        parts.append(f'#define {name.upper()}_H {N}')
        parts.append(f'static const unsigned char {name}[{N} * {N} * 4] = {{')
        for i in range(0, len(small), 12):
            parts.append('    ' + ','.join(str(b) for b in small[i:i+12]) + ',')
        parts.append('};')
    parts.append('#endif')
    return '\n'.join(parts) + '\n'

def main():
    text = emit(sorted(SRC.items()))
    with open(os.path.abspath(DST), 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)
    print(f'[png2c] {DST} ({len(text)} bytes)')

if __name__ == '__main__':
    main()
