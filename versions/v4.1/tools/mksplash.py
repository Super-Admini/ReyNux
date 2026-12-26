#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
批10 图二：开机 splash 资产生成（art/splash.bmp）。

视觉稿：纯黑底，居中银色渐变 "ReyaiOS"（现代无衬线 + 抗锯齿 —— 内核
8x16 点阵字模画不出来，所以用 GDI 预渲染成位图，内核 splash.c 只做
解码+拉伸），"OS" 的 O 下方一条蓝色短下划线（类 macOS boot splash）。

实现：
  * 1280x720 32bpp top-down DIBSection，黑底；GDI 画白色抗锯齿字
    （ANTIALIASED_QUALITY —— 不用 ClearType，避免彩色边缘混进单色渐变）。
  * 银色渐变 = 按文字包围盒逐行把白色字素的亮度当 alpha，向银灰底色
    lerp（顶亮白 → 底银灰）。
  * 下划线定位：GDI 量 "Reyai" 与 "ReyaiO" 的宽度差 → O 的横向区间；
    蓝色圆角矩形画在 baseline 下方。
  * BMP 输出 32bpp bottom-up（BGRX，标准 Windows 排布 —— 批7 教训：
    BMP 是 BGR，写出前必须摆对字节序）。

用法：python tools/mksplash.py [out=art/splash.bmp]
"""
import ctypes
import ctypes.wintypes as wt
import os
import struct
import sys

W, H = 1280, 720
TEXT = "ReyaiOS"
FONT_H = 132                      # GDI 字符高度（em）
UNDER_H = 10                      # 下划线厚
UNDER_GAP = 26                    # 下划线与文字底的距离
BLUE = (0x1E, 0x6F, 0xE0)         # 下划线蓝（图二）
TOP_C = (0xF7, 0xF8, 0xFA)        # 银色渐变：顶部近白
BOT_C = (0x8C, 0x97, 0xA5)        # 底部银灰

# GDI 绑定（样板照抄 genfont.py —— 64 位 Python 下句柄函数**必须**声明
# restype，否则 HBITMAP/HDC 被截成 32 位 int，回传 GDI 时直接 access violation，
# 实测退出码 0xC0000005 且无任何输出）。
GDI32 = ctypes.WinDLL("gdi32")
USER32 = ctypes.WinDLL("user32")

USER32.GetDC.argtypes = [wt.HWND]
USER32.GetDC.restype = wt.HDC
USER32.ReleaseDC.argtypes = [wt.HWND, wt.HDC]

GDI32.CreateCompatibleDC.argtypes = [wt.HDC]
GDI32.CreateCompatibleDC.restype = wt.HDC
GDI32.DeleteDC.argtypes = [wt.HDC]
GDI32.DeleteObject.argtypes = [wt.HGDIOBJ]
GDI32.SelectObject.argtypes = [wt.HDC, wt.HGDIOBJ]
GDI32.SelectObject.restype = wt.HGDIOBJ
GDI32.CreateFontW.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int,
                              ctypes.c_int, ctypes.c_int, wt.DWORD,
                              wt.DWORD, wt.DWORD, wt.DWORD,
                              wt.DWORD, wt.DWORD, wt.DWORD,
                              wt.DWORD, wt.LPCWSTR]
GDI32.CreateFontW.restype = wt.HGDIOBJ
GDI32.CreateDIBSection.argtypes = [wt.HDC, ctypes.c_void_p,
                                   wt.UINT,
                                   ctypes.POINTER(ctypes.c_void_p),
                                   wt.HANDLE, wt.DWORD]
GDI32.CreateDIBSection.restype = wt.HBITMAP
GDI32.PatBlt.argtypes = [wt.HDC, ctypes.c_int, ctypes.c_int,
                         ctypes.c_int, ctypes.c_int, wt.DWORD]
GDI32.SetBkMode.argtypes = [wt.HDC, ctypes.c_int]
GDI32.SetTextColor.argtypes = [wt.HDC, wt.COLORREF]
GDI32.SetTextAlign.argtypes = [wt.HDC, wt.UINT]
GDI32.TextOutW.argtypes = [wt.HDC, ctypes.c_int, ctypes.c_int,
                           wt.LPCWSTR, ctypes.c_int]
GDI32.GetTextExtentPoint32W.argtypes = [wt.HDC, wt.LPCWSTR,
                                        ctypes.c_int,
                                        ctypes.POINTER(wt.SIZE)]

DIB_RGB_COLORS = 0
BI_RGB = 0
DIB_TOPDOWN = -1                  # 负高 = top-down
DEFAULT_PITCH = 0
ANTIALIASED_QUALITY = 4
CLEARTYPE_QUALITY = 5
FW_SEMIBOLD = 600
OUT_TT_PRECIS = 4
TA_BASELINE = 24

BI_FIELDS = [("biSize", ctypes.c_uint32), ("biWidth", ctypes.c_int32),
             ("biHeight", ctypes.c_int32), ("biPlanes", ctypes.c_uint16),
             ("biBitCount", ctypes.c_uint16), ("biCompression", ctypes.c_uint32),
             ("biSizeImage", ctypes.c_uint32), ("biXPelsPerMeter", ctypes.c_int32),
             ("biYPelsPerMeter", ctypes.c_int32),
             ("biClrUsed", ctypes.c_uint32), ("biClrImportant", ctypes.c_uint32)]


class BMIH(ctypes.Structure):
    _fields_ = BI_FIELDS


def make_font():
    return GDI32.CreateFontW(
        -FONT_H, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0,
        DEFAULT_PITCH, OUT_TT_PRECIS, 0, ANTIALIASED_QUALITY, 0, "Segoe UI")


def text_w(dc, s):
    sz = wt.SIZE(0, 0)
    GDI32.GetTextExtentPoint32W(dc, s, len(s), ctypes.byref(sz))
    return sz.cx


def main():
    out = "art/splash.bmp"
    for a in sys.argv[1:]:
        if a.startswith("out="):
            out = a.split("=", 1)[1]
    out = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), out)

    hdc = USER32.GetDC(None)
    bmi = BMIH()
    bmi.biSize = ctypes.sizeof(BMIH)
    bmi.biWidth = W
    bmi.biHeight = -H                     # 负高 = top-down（幅值才是高度！）
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    bmi.biCompression = BI_RGB
    bits = ctypes.c_void_p()
    mem = GDI32.CreateDIBSection(hdc, ctypes.byref(bmi), DIB_RGB_COLORS,
                                 ctypes.byref(bits), None, 0)
    if not mem or not bits.value:
        raise SystemExit("CreateDIBSection failed")
    mdc = GDI32.CreateCompatibleDC(hdc)
    old = GDI32.SelectObject(mdc, mem)

    # 黑底（ PatBlt BLACKNESS ）
    GDI32.PatBlt(mdc, 0, 0, W, H, 0x00000042)

    hf = make_font()
    hold = GDI32.SelectObject(mdc, hf)
    GDI32.SetBkMode(mdc, 1)                   # TRANSPARENT
    GDI32.SetTextColor(mdc, 0x00FFFFFF)       # 白字（BGR）；渐变后处理着色

    w_reyai = text_w(mdc, "Reyai")
    w_reyaio = text_w(mdc, "ReyaiO")
    total_w = text_w(mdc, TEXT)
    x0 = (W - total_w) // 2
    baseline = H // 2 - 20

    GDI32.SetTextAlign(mdc, TA_BASELINE)
    GDI32.TextOutW(mdc, x0, baseline, TEXT, len(TEXT))

    # 逐像素后处理：黑底上把白色字素染成银色渐变（亮度当 alpha），
    # 并收集文字包围盒。
    buf = (ctypes.c_ubyte * (W * H * 4)).from_address(bits.value)
    minx, maxx, miny, maxy = W, 0, H, 0
    for y in range(H):
        row = y * W * 4
        for x in range(W):
            o = row + x * 4
            r, g, b = buf[o + 2], buf[o + 1], buf[o]
            lum = max(r, g, b)
            if lum == 0:
                continue
            if x < minx:
                minx = x
            if x > maxx:
                maxx = x
            if y < miny:
                miny = y
            if y > maxy:
                maxy = y
    if maxx < minx:
        raise SystemExit("no text pixels rendered")
    span = maxy - miny
    for y in range(miny, maxy + 1):
        t = (y - miny) * 255 // max(span, 1)
        tr = TOP_C[0] + (BOT_C[0] - TOP_C[0]) * t // 255
        tg = TOP_C[1] + (BOT_C[1] - TOP_C[1]) * t // 255
        tb = TOP_C[2] + (BOT_C[2] - TOP_C[2]) * t // 255
        row = y * W * 4
        for x in range(minx, maxx + 1):
            o = row + x * 4
            lum = buf[o + 2]                  # 白字：r=g=b=lum
            if lum == 0:
                continue
            buf[o + 0] = tb * lum // 255      # B
            buf[o + 1] = tg * lum // 255      # G
            buf[o + 2] = tr * lum // 255      # R
            buf[o + 3] = 0

    # 蓝色下划线：O 的横向区间（"Reyai" 与 "ReyaiO" 的宽度差），baseline 下方
    ox0 = x0 + w_reyai
    ox1 = x0 + w_reyaio
    uy = baseline + UNDER_GAP
    for yy in range(uy, min(uy + UNDER_H, H)):
        for xx in range(max(ox0, 0), min(ox1, W)):
            o = yy * W * 4 + xx * 4
            buf[o + 0] = BLUE[2]              # B
            buf[o + 1] = BLUE[1]              # G
            buf[o + 2] = BLUE[0]              # R

    # 写 BMP：bottom-up 32bpp（内存 top-down → 行序倒置）。BGRX 直出内存序。
    row_bytes = W * 4
    data = bytearray(row_bytes * H)
    src = ctypes.string_at(bits, row_bytes * H)
    for y in range(H):
        data[(H - 1 - y) * row_bytes:(H - y) * row_bytes] = \
            src[y * row_bytes:(y + 1) * row_bytes]
    filesize = 54 + len(data)
    hdr = b"BM" + struct.pack("<IHHI", filesize, 0, 0, 54)
    bih = struct.pack("<IiiHHIIiiII", 40, W, H, 1, 32, BI_RGB,
                      len(data), 0, 0, 0, 0)
    with open(out, "wb") as f:
        f.write(hdr + bih + bytes(data))
    print(f"[mksplash] {out}: {filesize} bytes, text x=[{minx},{maxx}] "
          f"y=[{miny},{maxy}], O=[{ox0},{ox1}], underline y={uy}")

    GDI32.SelectObject(mdc, hold)
    GDI32.SelectObject(mdc, old)
    GDI32.DeleteObject(hf)
    GDI32.DeleteObject(mem)
    GDI32.DeleteDC(mdc)
    USER32.ReleaseDC(None, hdc)


if __name__ == "__main__":
    main()
