#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyaiOS — 字库生成器（GDI 光栅化 → C 头文件）

为什么要有这个脚本、为什么走 GDI：
  · 内核控制台与 GUI 都需要点阵字模，而"屏幕上字清不清楚"完全取决于
    字模本身。凭手工描点做出来的字，在 1280x720 上就是一团糊。
  · 环境里 **没有 Pillow**（实测 ModuleNotFoundError），但 **ctypes + gdi32
    可用** —— Windows 自带 TrueType 字库与抗锯齿光栅器，直接拿来用。
  · GDI 的 GetGlyphOutline(GGO_GRAY8_BITMAP) 一次调用同时给出：
    8bpp 覆盖率位图 + 全套度量（黑框宽高、原点偏移、步进）。
    度量是免费的，所以**比例字体**和**抗锯齿**都不需要额外的算法代价。

产出两份头文件（分开而不是合并，因为内核只该看见它用的那份）：
  include/reynux/font8x16.h   8x16 1bpp 等宽点阵，ASCII 32..126
                              —— 内核帧缓冲控制台 + GUI 里的终端窗
  user/lib/gui_font.h         antialiased 8bpp 比例字体（ASCII 两档字号）
                              + 16x16 CJK 子集（GUI 上的中文标签）

设计取舍（写下来免得后人反复）：
  · 控制台字体必须是**等宽 + 1bpp**：控制台的排版是"格子"，字符宽不等就没法
    算光标位置；而 1bpp 让内核只需要一次"置/清像素"，不涉及混合。
  · GUI 字体是**比例 + 8bpp 覆盖率**：标题栏里 "ReyaiOS" 与 "i" 不该同宽，
    而覆盖率让字号小的时候笔画不糊成一坨。
  · CJK 只收**用得到的字**（一张显式清单），不做整表。整表 2 万多字、每个
    16x16 就是 8MB，而一个只有 ramfs 的发行版根本用不着 —— 需要什么字，
    往下面的 CJK_CHARS 里加一个即可。

用法：
    python tools/genfont.py            # 重新生成两份头文件
    python tools/genfont.py --check    # 只报告当前字体清单与体积，不写文件
"""
import ctypes
import os
import sys
from ctypes import wintypes

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---------------------------------------------------------------------------
# GDI 绑定
# ---------------------------------------------------------------------------
GGO_GRAY8_BITMAP = 6
GGO_BITMAP = 1
ANTIALIASED_QUALITY = 4

# 字体族：(CreateFontW 里请求的名字, 可能被回显的名字…)。
#
# 为什么要有第二个字段：GDI 的 GetTextFaceW 返回的是**本地化**字体名 ——
# 在中文 Windows 上请求 "Microsoft YaHei" 会回显 "微软雅黑"。按英文字面
# 比对会把"字体明明装着"误判成"没装"。所以探活时英文名与本地化名都认。
#
# 为什么全部换成开源字体（重要，开源前别改回去）：
#   Consolas / 微软雅黑 / 宋体都是 Windows 随机字体，EULA 只授权"在
#   Windows 上使用"，**不授权把光栅化出来的字形数据嵌进可再分发的 OS**。
#   字模是字形数据的派生物，随 GPL-3.0 镜像分发属于合规硬伤。
#   下面的字体各自的许可证都明确允许随项目分发与嵌入：
#     · DejaVu Sans Mono / DejaVu Sans —— Bitstream Vera 许可 + DejaVu 附加条款
#     · WenQuanYi Micro Hei（文泉驿微米黑）—— Apache-2.0 / GPLv3+字体例外
#     · Noto Sans SC（思源黑体）—— SIL OFL 1.1（本机已装则优先用）
#   字体文件缓存在 tools/fonts/（不进 git，首次运行自动下载，见下方
#   load_open_fonts）；许可证文本也在同目录，随源码包一起分发。
MONO_FACES = [("DejaVu Sans Mono", ("DejaVu Sans Mono",))]
UI_FACES = [("DejaVu Sans", ("DejaVu Sans",))]
CJK_FACES = [("Noto Sans SC", ("Noto Sans SC", "Noto Sans CJK SC")),
             ("WenQuanYi Micro Hei", ("WenQuanYi Micro Hei", "文泉驿微米黑"))]


class POINT(ctypes.Structure):
    _fields_ = [("x", wintypes.LONG), ("y", wintypes.LONG)]


class GLYPHMETRICS(ctypes.Structure):
    _fields_ = [
        ("gmBlackBoxX", wintypes.UINT),
        ("gmBlackBoxY", wintypes.UINT),
        ("gmptGlyphOrigin", POINT),
        ("gmCellIncX", ctypes.c_short),
        ("gmCellIncY", ctypes.c_short),
    ]


class FIXED(ctypes.Structure):
    _fields_ = [("fract", wintypes.WORD), ("value", ctypes.c_short)]


class MAT2(ctypes.Structure):
    _fields_ = [("eM11", FIXED), ("eM12", FIXED),
                ("eM21", FIXED), ("eM22", FIXED)]


gdi32 = ctypes.WinDLL("gdi32")
user32 = ctypes.WinDLL("user32")

gdi32.CreateCompatibleDC.argtypes = [wintypes.HDC]
gdi32.CreateCompatibleDC.restype = wintypes.HDC
gdi32.DeleteDC.argtypes = [wintypes.HDC]
gdi32.CreateFontW.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int,
                              ctypes.c_int, ctypes.c_int, wintypes.DWORD,
                              wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
                              wintypes.DWORD, wintypes.DWORD, wintypes.DWORD,
                              wintypes.DWORD, wintypes.LPCWSTR]
gdi32.CreateFontW.restype = wintypes.HGDIOBJ
gdi32.SelectObject.argtypes = [wintypes.HDC, wintypes.HGDIOBJ]
gdi32.SelectObject.restype = wintypes.HGDIOBJ
gdi32.DeleteObject.argtypes = [wintypes.HGDIOBJ]
gdi32.GetGlyphOutlineW.argtypes = [wintypes.HDC, wintypes.UINT, wintypes.UINT,
                                   ctypes.POINTER(GLYPHMETRICS),
                                   wintypes.DWORD, ctypes.c_void_p,
                                   ctypes.POINTER(MAT2)]
gdi32.GetGlyphOutlineW.restype = wintypes.DWORD
gdi32.GetTextFaceW.argtypes = [wintypes.HDC, ctypes.c_int, wintypes.LPWSTR]
gdi32.GetTextFaceW.restype = ctypes.c_int
FR_PRIVATE = 0x10    # AddFontResourceExW: 只对本进程可见，不污染系统字体表
gdi32.AddFontResourceExW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD,
                                     wintypes.LPVOID]
gdi32.AddFontResourceExW.restype = wintypes.INT


def _identity_mat2():
    m = MAT2()
    for f in (m.eM11, m.eM12, m.eM21, m.eM22):
        f.value = 1
        f.fract = 0
    return m


# ---------------------------------------------------------------------------
# 开源字体：缓存目录 + 下载 + 私有加载
#
# 为什么走 FR_PRIVATE 而不是装进系统：脚本只在这一个进程里光栅化，装到
# 系统字体表既污染环境又需要管理员权限。AddFontResourceExW(FR_PRIVATE)
# 把字体文件挂到本进程的 GDI 里，CreateFontW 直接按族名就能选中。
# ---------------------------------------------------------------------------
import tarfile
import urllib.request

FONT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fonts")
DEJAVU_URL = ("https://registry.npmmirror.com/dejavu-fonts-ttf/-/"
              "dejavu-fonts-ttf-2.37.3.tgz")
WQY_URL = ("https://cdn.jsdelivr.net/gh/anthonyfok/"
           "fonts-wqy-microhei@master/wqy-microhei.ttc")


def _download(url, dest):
    print("[font] 下载 %s -> %s" % (url, dest))
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with urllib.request.urlopen(url, timeout=120) as resp, \
            open(dest, "wb") as f:
        while True:
            chunk = resp.read(1 << 16)
            if not chunk:
                break
            f.write(chunk)


def _ensure_dejavu():
    """DejaVu 的 npmmirror tgz 包里 ttf/DejaVuSans{,Mono}.ttf，解出即用。"""
    mono = os.path.join(FONT_DIR, "DejaVuSansMono.ttf")
    sans = os.path.join(FONT_DIR, "DejaVuSans.ttf")
    if os.path.isfile(mono) and os.path.isfile(sans):
        return
    tgz = os.path.join(FONT_DIR, "dejavu.tgz")
    if not os.path.isfile(tgz):
        _download(DEJAVU_URL, tgz)
    with tarfile.open(tgz, "r:gz") as t:
        for member in t.getmembers():
            name = member.name.replace("\\", "/")
            if name.endswith("DejaVuSansMono.ttf"):
                dest = mono
            elif name.endswith("DejaVuSans.ttf"):
                dest = sans
            else:
                continue
            with t.extractfile(member) as src, open(dest, "wb") as f:
                f.write(src.read())
    if not (os.path.isfile(mono) and os.path.isfile(sans)):
        raise RuntimeError("DejaVu 压缩包结构变了，请检查 %s" % DEJAVU_URL)


def load_open_fonts():
    """确保字体文件在位并私有加载。WQY 只在没装 Noto Sans SC 时才下载。"""
    installed = []
    try:
        import winreg
        k = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                           r"SOFTWARE\Microsoft\Windows NT\CurrentVersion"
                           r"\Fonts")
        i = 0
        while True:
            try:
                installed.append(winreg.EnumValue(k, i)[0])
                i += 1
            except OSError:
                break
    except OSError:
        pass
    need_wqy = not any("Noto Sans SC" in n for n in installed)

    paths = []
    _ensure_dejavu()
    paths += [os.path.join(FONT_DIR, "DejaVuSansMono.ttf"),
              os.path.join(FONT_DIR, "DejaVuSans.ttf")]
    if need_wqy:
        wqy = os.path.join(FONT_DIR, "wqy-microhei.ttc")
        if not os.path.isfile(wqy):
            _download(WQY_URL, wqy)
        paths.append(wqy)
    for p in paths:
        if not gdi32.AddFontResourceExW(p, FR_PRIVATE, None):
            raise RuntimeError("AddFontResourceExW 失败：%s" % p)


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG),
        ("biHeight", wintypes.LONG), ("biPlanes", wintypes.WORD),
        ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
        ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG),
        ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD),
        ("biClrImportant", wintypes.DWORD),
    ]


gdi32.CreateDIBSection.argtypes = [wintypes.HDC, ctypes.c_void_p,
                                   wintypes.UINT,
                                   ctypes.POINTER(ctypes.c_void_p),
                                   wintypes.HANDLE, wintypes.DWORD]
gdi32.CreateDIBSection.restype = wintypes.HBITMAP
gdi32.PatBlt.argtypes = [wintypes.HDC, ctypes.c_int, ctypes.c_int,
                         ctypes.c_int, ctypes.c_int, wintypes.DWORD]
gdi32.SetBkMode.argtypes = [wintypes.HDC, ctypes.c_int]
gdi32.SetTextColor.argtypes = [wintypes.HDC, wintypes.COLORREF]
gdi32.TextOutW.argtypes = [wintypes.HDC, ctypes.c_int, ctypes.c_int,
                           wintypes.LPCWSTR, ctypes.c_int]
gdi32.GetTextExtentPoint32W.argtypes = [wintypes.HDC, wintypes.LPCWSTR,
                                        ctypes.c_int,
                                        ctypes.POINTER(wintypes.SIZE)]


class TEXTMETRICW(ctypes.Structure):
    """只需要前几个字段（高度/基线以上/基线以下）。

    为什么非要它：GDI 的"单元顶"（TextOut 的 y）与"基线"之间差一个
    tmAscent，而这个值只有 GetTextMetrics 能给出。缺了它，"把字放进 8x16
    的格子"就只能靠猜，结果是所有文字整体偏高或偏低一两个像素。
    后面的字段全部按 LONG 声明，SIZE 精度足够容纳它们，用不到的就不列了。
    """
    _fields_ = [("tmHeight", wintypes.LONG), ("tmAscent", wintypes.LONG),
                ("tmDescent", wintypes.LONG),
                ("tmInternalLeading", wintypes.LONG),
                ("tmExternalLeading", wintypes.LONG),
                ("tmAveCharWidth", wintypes.LONG),
                ("tmMaxCharWidth", wintypes.LONG),
                ("tmWeight", wintypes.LONG),
                ("tmOverhang", wintypes.LONG),
                ("tmDigitizedAspectX", wintypes.LONG),
                ("tmDigitizedAspectY", wintypes.LONG),
                ("tmFirstChar", wintypes.WCHAR),
                ("tmLastChar", wintypes.WCHAR),
                ("tmDefaultChar", wintypes.WCHAR),
                ("tmBreakChar", wintypes.WCHAR),
                ("tmItalic", ctypes.c_ubyte),
                ("tmUnderlined", ctypes.c_ubyte),
                ("tmStruckOut", ctypes.c_ubyte),
                ("tmPitchAndFamily", ctypes.c_ubyte),
                ("tmCharSet", ctypes.c_ubyte),
                ("_pad", ctypes.c_ubyte * 3)]


gdi32.GetTextMetricsW.argtypes = [wintypes.HDC, ctypes.POINTER(TEXTMETRICW)]
gdi32.GetTextMetricsW.restype = wintypes.BOOL

BLACKNESS = 0x00000042
TRANSPARENT_BK = 1

# 画布尺寸与笔位。为什么用"画布 + 扫描黑框"而不是 GetGlyphOutline：
# 实测在 CreateCompatibleDC(NULL)（默认 1x1 单色位图）上，GGO_GRAY8_BITMAP
# 返回的覆盖率位图是**残缺**的 —— 一个 'A' 只有十来个像素有值，其余全 0，
# 屏幕上就是"字消失"。单色 DC 根本不具备抗锯齿能力，返回什么是未定义的。
# 换成 32bpp DIB 直接 TextOut，让 GDI 把灰度抗锯齿真画出来，再扫像素求黑框，
# 得到的度量和覆盖率都是实际渲染结果 —— 不依赖任何未定义行为。
CANVAS = 96
PEN = 24          # 笔位（= 该字体的"参考线"，同字体所有字形一致）


class Rasterizer:
    """一个把字形画到 32bpp DIB 上再读回像素的光栅器。

    glyph() 返回 (cov, w, h, ox, oy, adv)：
      cov  w*h 的 8bpp 覆盖率（0..255）
      ox/oy  黑框左上角相对**笔位**的偏移（oy 向上为正）
      adv    步进（下一个笔位 = 本笔位 + adv）
    """

    def __init__(self, faces, height, weight=400, italic=0, charset=1):
        self.dc = gdi32.CreateCompatibleDC(None)
        if not self.dc:
            raise RuntimeError("CreateCompatibleDC failed")
        bih = BITMAPINFOHEADER()
        bih.biSize = ctypes.sizeof(BITMAPINFOHEADER)
        bih.biWidth = CANVAS
        bih.biHeight = -CANVAS      # 负数 = 自上而下，行序与扫描一致
        bih.biPlanes = 1
        bih.biBitCount = 32
        bih.biCompression = 0       # BI_RGB
        self.pix = ctypes.c_void_p()
        self.dib = gdi32.CreateDIBSection(self.dc, ctypes.byref(bih), 0,
                                          ctypes.byref(self.pix), None, 0)
        if not self.dib:
            raise RuntimeError("CreateDIBSection failed")
        gdi32.SelectObject(self.dc, self.dib)
        gdi32.SetBkMode(self.dc, TRANSPARENT_BK)
        gdi32.SetTextColor(self.dc, 0x00FFFFFF)
        self._canvas = (ctypes.c_ubyte * (CANVAS * CANVAS * 4)).from_address(
            self.pix.value)

        self.font = None
        self.face = ""
        got = ctypes.create_unicode_buffer(64)
        for req, aliases in faces:
            f = gdi32.CreateFontW(height, 0, 0, 0, weight, italic, 0, 0,
                                  charset, 0, 0, ANTIALIASED_QUALITY,
                                  0, req)
            gdi32.SelectObject(self.dc, f)
            # CreateFontW 从不失败 —— 字体缺失时它只是**静默回落**到默认字体。
            # 必须回读 DC 里真正生效的字体名，否则"请求雅黑、拿到宋体"这类
            # 静默替换会一路传到屏幕上的字模里，而生成脚本一声不吭。
            gdi32.GetTextFaceW(self.dc, 64, got)
            if any(a.lower() in got.value.lower() for a in aliases):
                self.face = got.value
                self.font = f
                break
            gdi32.DeleteObject(f)
        if not self.font:
            raise RuntimeError(
                f"none of {[r for r, _ in faces]} is installed "
                f"(last probe got {got.value!r})")
        tm = TEXTMETRICW()
        gdi32.GetTextMetricsW(self.dc, ctypes.byref(tm))
        self.ascent = tm.tmAscent
        self.cell_h = tm.tmHeight

    def glyph(self, ch):
        # 清成黑底。直接写 DIB 内存比 PatBlt(BLACKNESS) 更直接也更可控。
        ctypes.memset(self._canvas, 0, CANVAS * CANVAS * 4)
        gdi32.TextOutW(self.dc, PEN, PEN, ch, 1)

        sz = wintypes.SIZE()
        gdi32.GetTextExtentPoint32W(self.dc, ch, 1, ctypes.byref(sz))
        adv = sz.cx

        px = self._canvas
        minx, miny, maxx, maxy = CANVAS, CANVAS, -1, -1
        for y in range(CANVAS):
            row = y * CANVAS * 4
            for x in range(CANVAS):
                # 32bpp BI_RGB 的内存序是 B,G,R,X；白字三通道相同，取 B 即可。
                if px[row + x * 4]:
                    if x < minx: minx = x
                    if x > maxx: maxx = x
                    if y < miny: miny = y
                    if y > maxy: maxy = y
        if maxx < 0:
            return (b"", 0, 0, 0, 0, adv)

        w = maxx - minx + 1
        h = maxy - miny + 1
        cov = bytearray(w * h)
        for y in range(h):
            src = (miny + y) * CANVAS * 4 + minx * 4
            for x in range(w):
                cov[y * w + x] = px[src + x * 4]
        # ox 相对笔位；oy 定义为"黑框顶边到基线之上多少像素" —— 这样渲染侧
        # 只需要拿到基线 y，所有字形就自然对齐（见 gui_font.h 的 rglyph）。
        return (bytes(cov), w, h, minx - PEN, PEN + self.ascent - miny, adv)

    def close(self):
        if self.font:
            gdi32.DeleteObject(self.font)
        if self.dib:
            gdi32.DeleteObject(self.dib)
        if self.dc:
            gdi32.DeleteDC(self.dc)


# ---------------------------------------------------------------------------
# 控制台字体：8x16 等宽 1bpp
# ---------------------------------------------------------------------------
TERM_W, TERM_H = 8, 16
TERM_BASELINE = 12          # 与经典 VGA 8x16 字库一致：基线在第 12 行


def build_term_font():
    r = Rasterizer(MONO_FACES, TERM_H, weight=400, charset=0)
    glyphs = [_render_1bpp(r, chr(code), "ASCII %d" % code)
              for code in range(32, 127)]
    r.close()
    return glyphs


# ---------------------------------------------------------------------------
# CP437 高半区字形
#
# 为什么内核控制台需要自带这些：引导器一旦设成 VBE/GOP 图形模式，0xB8000
# 的 VGA **文本模式就失效了**（VGA 硬件不再扫描那块内存），内核必须自己把
# 字画到线性帧缓冲上。而 VGA ROM 里那套 8x16 CP437 字库在 UEFI 下通常
# 根本读不到（GOP 会关掉 legacy VGA ROM 访问），所以只能自产。
#
# 不产这套字形的后果很具体：ReyaiOS 的全屏程序（fm、notepad）用框线和块
# 元素画界面，全部映射到 CP437 的 0xB0..0xDF，没有字形就整屏 '?'。
#
# 取值来源必须与 kernel/console.c 的 cp437_glyphs[] 一致（那张表是
# Unicode → CP437 字节，这里是反方向的同一组对应关系）。
# ---------------------------------------------------------------------------

# 0x01..0x1F：符号与箭头（用 GDI 画；字体里缺字形的留空，屏幕上显示为空白
# 而不是乱码 —— 这些是装饰性字符，缺了不影响可读性）。
CP437_SYM = {
    0x01: 0x263A, 0x02: 0x263B, 0x03: 0x2665, 0x04: 0x2666, 0x05: 0x2663,
    0x06: 0x2660, 0x07: 0x2022, 0x08: 0x25D8, 0x09: 0x25CB, 0x0A: 0x25D9,
    0x0B: 0x2642, 0x0C: 0x2640, 0x0D: 0x266A, 0x0E: 0x266B, 0x0F: 0x263C,
    0x10: 0x25BA, 0x11: 0x25C4, 0x12: 0x2195, 0x13: 0x203C, 0x14: 0x00B6,
    0x15: 0x00A7, 0x16: 0x25AC, 0x17: 0x21A8, 0x18: 0x2191, 0x19: 0x2193,
    0x1A: 0x2192, 0x1B: 0x2190, 0x1C: 0x221F, 0x1D: 0x2194, 0x1E: 0x25B2,
    0x1F: 0x25BC,
}

# 0xB3..0xDA：框线（GDI 画 U+2500 区段的制表符）。
CP437_BOX = {
    0xB3: 0x2502, 0xB4: 0x2524, 0xB5: 0x2561, 0xB6: 0x2562, 0xB7: 0x2556,
    0xB8: 0x2555, 0xB9: 0x2563, 0xBA: 0x2551, 0xBB: 0x2557, 0xBC: 0x255D,
    0xBD: 0x255C, 0xBE: 0x255B, 0xBF: 0x2510, 0xC0: 0x2514, 0xC1: 0x2534,
    0xC2: 0x252C, 0xC3: 0x251C, 0xC4: 0x2500, 0xC5: 0x253C, 0xC6: 0x255E,
    0xC7: 0x255F, 0xC8: 0x255A, 0xC9: 0x2554, 0xCA: 0x2569, 0xCB: 0x2566,
    0xCC: 0x2560, 0xCD: 0x2550, 0xCE: 0x256C, 0xCF: 0x2567, 0xD0: 0x2568,
    0xD1: 0x2564, 0xD2: 0x2565, 0xD3: 0x2559, 0xD4: 0x2558, 0xD5: 0x2552,
    0xD6: 0x2553, 0xD7: 0x256B, 0xD8: 0x256A, 0xD9: 0x2518, 0xDA: 0x250C,
}

# 纯块与阴影：**手写死图案，不走 GDI**。
# 原因：TrueType 里 U+2591/2592/2593（░▒▓）多数是**实心灰块**，二值化后
# 会全部变成实心 —— ▒ 长得和 █ 一样，界面层次全没了。CP437 的原始定义
# 是抖动图案，只有手写才能还原。
CP437_EXACT = {
    0xB0: [0x88, 0x00, 0x22, 0x00] * 4,                  # ░ 25% 抖动
    0xB1: [0xAA, 0x55] * 8,                              # ▒ 50% 抖动
    0xB2: [0x77, 0xFF, 0xDD, 0xFF] * 4,                  # ▓ 75% 抖动
    0xDB: [0xFF] * 16,                                   # █ 全块
    0xDC: [0x00] * 8 + [0xFF] * 8,                       # ▄ 下半块
    0xDD: [0xF0] * 16,                                   # ▌ 左半块
    0xDE: [0x0F] * 16,                                   # ▐ 右半块
    0xDF: [0xFF] * 8 + [0x00] * 8,                       # ▀ 上半块
}


def _render_1bpp(r, ch, label):
    """把一个字符画进 8x16 格子（居中 + 基线对齐 + 二值化）。"""
    cov, w, h, ox, oy, adv = r.glyph(ch)
    rows = [0] * TERM_H
    if w and h:
        x0 = (TERM_W - w) // 2
        y0 = TERM_BASELINE - oy
        for y in range(h):
            dy = y0 + y
            if dy < 0 or dy >= TERM_H:
                continue
            bits = 0
            for x in range(w):
                dx = x0 + x
                if dx < 0 or dx >= TERM_W:
                    continue
                if cov[y * w + x] >= 96:
                    bits |= 1 << (7 - dx)
            rows[dy] = bits
    return rows


def build_term_ext():
    """返回 (sym[31][16], box[48][16])，索引分别是 byte-0x01 / byte-0xB0。"""
    r = Rasterizer(MONO_FACES, TERM_H, weight=400, charset=0)
    sym = []
    for b in range(0x01, 0x20):
        cp = CP437_SYM.get(b)
        rows = _render_1bpp(r, chr(cp), "0x%02X" % b) if cp else [0] * TERM_H
        sym.append(rows)
    box = []
    for b in range(0xB0, 0xE0):
        if b in CP437_EXACT:
            rows = list(CP437_EXACT[b])
        elif b in CP437_BOX:
            rows = _render_1bpp(r, chr(CP437_BOX[b]), "0x%02X" % b)
        else:
            rows = [0] * TERM_H
        box.append(rows)
    r.close()
    return sym, box


def emit_term_header(glyphs, sym, box, path):
    out = []
    out.append("/*\n"
               " * ReyNux Kernel — 控制台点阵字库（自动生成，请勿手工编辑）\n"
               " *\n"
               " * 由 tools/genfont.py 用 GDI 光栅化 %s %dpx 生成，\n"
               " * 二值化后居中放进 8x16 等宽格子。\n"
               " *   rey_term_font  ASCII 32..126（95 个字形）\n"
               " *   rey_term_sym   CP437 0x01..0x1F（符号/箭头，31 个）\n"
               " *   rey_term_box   CP437 0xB0..0xDF（阴影/框线/块，48 个）\n"
               " *\n"
               " * 为什么是 1bpp 等宽：控制台按**格子**排版（光标位置 = 行*列），\n"
               " * 字符宽不等就算不出光标在哪；1bpp 则让内核画一个像素只需要\n"
               " * 一次置位，不涉及任何混合运算。\n"
               " *\n"
               " * 为什么还要 CP437 高半区：VGA 文本模式的 ROM 字库在图形模式下\n"
               " * 不可用（UEFI 会关掉 legacy VGA ROM），而全屏程序用框线画界面。\n"
               " */\n"
               "#pragma once\n"
               "#include \"reynux/types.h\"\n\n"
               "#define REY_TERM_W 8\n"
               "#define REY_TERM_H 16\n"
               "#define REY_TERM_FIRST 32\n"
               "#define REY_TERM_LAST  126\n"
               "#define REY_TERM_SYM_FIRST 0x01\n"
               "#define REY_TERM_SYM_LAST  0x1F\n"
               "#define REY_TERM_BOX_FIRST 0xB0\n"
               "#define REY_TERM_BOX_LAST  0xDF\n\n"
               "/* 每个字形 16 字节，每字节是**一行**的 8 个像素，bit7 = 最左。 */\n"
               "static const u8 rey_term_font[95][16] = {\n" % (
                   MONO_FACES[0][0], TERM_H))
    for i, rows in enumerate(glyphs):
        ch = 32 + i
        label = chr(ch) if 32 < ch < 127 else "space"
        out.append("    { %s },  /* %3d '%s' */\n" %
                   (", ".join("0x%02X" % b for b in rows), ch, label))
    out.append("};\n\n")

    def emit(name, rows_list, first, cmt):
        out.append("/* %s */\nstatic const u8 %s[%d][16] = {\n"
                   % (cmt, name, len(rows_list)))
        for i, rows in enumerate(rows_list):
            out.append("    { %s },  /* 0x%02X */\n"
                       % (", ".join("0x%02X" % b for b in rows), first + i))
        out.append("};\n\n")

    emit("rey_term_sym", sym, 0x01,
         "CP437 0x01..0x1F：符号与箭头（索引 = 字节 - 0x01）")
    emit("rey_term_box", box, 0xB0,
         "CP437 0xB0..0xDF：阴影、框线、块（索引 = 字节 - 0xB0）")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(out))
    return os.path.getsize(path)


# ---------------------------------------------------------------------------
# GUI 字体：8bpp 覆盖率，比例
# ---------------------------------------------------------------------------
UI_SIZES = [16, 22]

# CJK 子集。**只收 GUI 上真的会显示的字**（见文件头说明）。
# 按"词语"分组写，方便加字时一眼看出缺什么。
CJK_CHARS = (
    "文件终端磁盘属性系统可移动工具无本地"
    "网络开始关机于运行电脑回收站设置帮助"
    "退出闭最小化大桌面时间我用管理户名称"
    "类型修改日期视图编辑查看计算器记事本"
    "音乐图片视频下载文档命令提示符显示器"
    "主页前后上下左右确定取消删除重命名刷新"
    "新建文件夹夹打开保存另存为拷贝粘贴剪切"
    "全部收选择复制全选查找替换转到行字号"
    "粗体斜体下划线对齐插入表格符号段落"
    "分辨率颜色主题背景墙纸声音设备打印机"
    "关于版本版权作者许可协议更新检查"
    # --- ReyaiOS 9.0 pro 桌面 UI 新增字（从 user/apps/desktop.c 字符串提取） ---
    "不与个中串举了互交从他以份会传位余信值储先光共其内冲列别务包匹卡即历"
    "发变口只台史合向启员响在址块域基境壁外多失头如媒安完屏已序应式弹当录"
    "待态总息成或把拟持挂按接控搜支效散数整旧明是有服未析枚标核桥概次正求"
    "法测浏清渐火点物状狐环生登的目直知础硬秒程空窗等索级缓耗节装要见览解"
    "认访词试话说请读调败路身车软输过进连送适通配里量长问需非项默"
    "（），：；·…。"    # --- ReyaiOS 10.0S shell10 新增字 ---
    "一三乘也二五亮人付任估伸住何例倒偏做像元免公六兼再写准减几击判刻"
    "剩办区半原吸周唯囊四围圆圈坐处天套好威子它实容宽密局层居崩布带帧"
    "常幕年并底度张弧形彩影律微徽心恢截手才批投拉拖拼指据探推放敬断方"
    "星暂月束条来松板构栏样框模横橙残每比没沿注浅浮深溃源滑满灰牙独现"
    "球画留白盒盖真矩码研禁离稿立第箭素红约纪纬纯经结绘续绿缩肩胶脏自"
    "范蓝藏衰规觉角证诚询资走距跳轮轻边近返透邻采针钟钮销锁键阶限青静"
    "靠顶风首驻验高黄齿"
    # --- ReyaiOS 10.0S 批1 登录机制（shell10 锁屏提示文案）---
    "错误还尝"
    # --- ReyaiOS 10.0S 批2 图形文件管理器（fm10.c 文案，cjkcheck.py 提取）---
    "义仅但侧假停创力加叠同和屑归径必快意技折报拽捷排描操普暗术果"
    "树根款止步溢滚焦界略相竖缺能致舞获裁触言该语象超跨递链防阵隐集须驱"
    # --- ReyaiOS 10.0S 批7 26H1 视觉稿（shell10 设置面板/Dock 文案）---
    "存粉沙悬"

)


def build_gui_font(size):
    r = Rasterizer(UI_FACES, size, charset=0)
    glyphs = []
    for code in range(32, 127):
        g = r.glyph(chr(code))
        if g[0] == b"":
            # 空白字符（空格）：GDI 不给黑框，只有步进。步进为 0 的话排版会
            # 把后面所有字叠在一起，所以给一个兜底宽度。
            glyphs.append((b"", 0, 0, 0, 0, g[5] or max(4, size // 3)))
        else:
            glyphs.append(g)
    out = (glyphs, r.ascent, r.cell_h)
    r.close()
    return out


def build_cjk_font(size=20):
    # 为什么 CJK 用 20 而不是和拉丁文一样的 16：
    #   对角线字（文/终/端）在 16px 的 em 下黑框只有 10x10，笔画会糊成一块；
    #   20px 时黑框 14x12、步进 14 —— 这才是"汉字占满全角格"的正常比例。
    #   中文字面本来就比拉丁字母大，20 对 16 的搭配在桌面 UI 上观感是对的。
    # charset 用 DEFAULT_CHARSET 而不是 GB2312_CHARSET：私有加载的开源字体
    # 不一定声明 GB2312 字符集，指定 134 会让 GDI 静默替换成别的字体。
    # 反正每个 CJK 字都按码位显式光栅化，缺字形会当场报错（见下），
    # 不依赖字符集这一层隐式过滤。
    r = Rasterizer(CJK_FACES, size, charset=1)   # DEFAULT_CHARSET
    seen = {}
    for ch in CJK_CHARS:
        if ch in seen:
            continue
        cov, w, h, ox, oy, adv = r.glyph(ch)
        if cov == b"":
            # 字体里没有这个字形 —— 必须当场报出来，否则生成的字库里
            # 会静默缺字，屏幕上表现为"某个标签少一个字"。
            raise RuntimeError(f"字形缺失：{ch!r} (U+{ord(ch):04X})")
        seen[ch] = (cov, w, h, ox, oy, adv)
    meta = (r.ascent, r.cell_h)
    r.close()
    return seen, meta


def _fmt_cov(cov):
    lines = []
    for i in range(0, len(cov), 16):
        lines.append("    " + ", ".join("%d" % b for b in cov[i:i + 16]) + ",")
    return "\n".join(lines) if lines else "    0,"


def emit_gui_header(fonts, cjk, cjk_meta, path):
    """fonts: {名字: (字形列表, ascent, cell_h)}；cjk: {字符: 字形元组}。"""
    out = []
    out.append(
        "/*\n"
        " * ReyaiOS — GUI 字库（自动生成，请勿手工编辑）\n"
        " *\n"
        " * 由 tools/genfont.py 用 GDI 的 GetGlyphOutline(GGO_GRAY8_BITMAP) 生成：\n"
        " *   · 每个字形的位图是 **8bpp 覆盖率**（0=全透 255=全不透）；\n"
        " *   · 度量（黑框宽高 / 原点偏移 / 步进）由 GDI 直接给出，\n"
        " *     所以比例排版不需要任何猜测。\n"
        " *\n"
        " * 画一个像素：dst = blend(dst, ink, cov/255)。见 desktop.c 的 blit_glyph。\n"
        " * 覆盖率是**灰度**，与颜色无关 —— 同一份字模可以画任何颜色的字。\n"
        " */\n"
        "#pragma once\n"
        "#include \"reynux/types.h\"\n\n"
        "#define RG_FIRST 32\n"
        "#define RG_LAST  126\n\n"
        "typedef struct rglyph {\n"
        "    u16 w, h;      /* 黑框尺寸 */\n"
        "    s16 ox, oy;    /* 黑框左上角相对笔位（oy 向上为正） */\n"
        "    u8  adv;       /* 步进（下一个笔位 = 本次笔位 + adv） */\n"
        "    u16 _pad;\n"
        "    u32 off;       /* 位图在 bits 数组里的起始下标 */\n"
        "} rglyph;\n\n"
        "typedef struct rfont {\n"
        "    u8  cell_h;    /* 行高（用于行距） */\n"
        "    u8  ascent;    /* 基线以上高度（用于 y=基线 的换算） */\n"
        "    u16 _pad;\n"
        "    const rglyph *g;    /* 下标 = ch - RG_FIRST */\n"
        "    const u8     *bits;\n"
        "} rfont;\n\n")

    blobs = {}      # 字体名 -> 覆盖率位图的连续字节流
    for name, (glyphs, _asc, _ch) in fonts.items():
        buf = bytearray()
        for g in glyphs:
            buf.extend(g[0])
        blobs[name] = bytes(buf)

    # ---- 位图数组 ----
    for name in fonts:
        data = blobs[name]
        out.append("/* %s：%d 字节覆盖率位图 */\n" % (name, len(data)))
        out.append("static const u8 %s_bits[%d] = {\n" % (name, max(1, len(data))))
        if data:
            out.append(_fmt_cov(data) + "\n")
        else:
            out.append("    0,\n")
        out.append("};\n\n")

    # ---- 字形度量表 ----
    for name, (glyphs, _asc, _ch) in fonts.items():
        off = 0
        rows = []
        for (cov, w, h, ox, oy, adv) in glyphs:
            rows.append("    { %d, %d, %d, %d, %d, 0, %d }," %
                        (w, h, ox, oy, adv, off))
            off += len(cov)
        out.append("static const rglyph %s_g[95] = {\n" % name)
        out.append("\n".join(rows) + "\n};\n\n")

    # ---- CJK ----
    cjk_items = sorted(cjk.items(), key=lambda kv: ord(kv[0]))
    cjk_buf = bytearray()
    cjk_rows = []
    for ch, (cov, w, h, ox, oy, adv) in cjk_items:
        cjk_rows.append("    { 0x%04X, { %d, %d, %d, %d, %d, 0, %d } },"
                        % (ord(ch), w, h, ox, oy, adv, len(cjk_buf)))
        cjk_buf.extend(cov)
    out.append("/* CJK 子集：%d 个字，%d 字节 */\n" % (len(cjk_items), len(cjk_buf)))
    out.append("static const u8 rey_cjk_bits[%d] = {\n" % max(1, len(cjk_buf)))
    if cjk_buf:
        out.append(_fmt_cov(cjk_buf) + "\n")
    else:
        out.append("    0,\n")
    out.append("};\n\n")
    out.append("typedef struct rcjk { u32 cp; rglyph g; } rcjk;\n")
    out.append("static const rcjk rey_cjk_g[%d] = {\n" % max(1, len(cjk_rows)))
    out.append("\n".join(cjk_rows) + "\n};\n")
    out.append("#define REY_CJK_N %d\n\n" % len(cjk_items))
    out.append("static const rfont rey_cjk = { %d, %d, 0, 0, rey_cjk_bits };\n\n"
               % (cjk_meta[1], cjk_meta[0]))

    # ---- 字体对象 ----
    # cell_h / ascent 取自 GDI 的 TEXTMETRIC，不是从字形统计出来的：
    # 一行里最高的那个字若是个带重音符号的字母，统计值会把行距整体撑大，
    # 而 TEXTMETRIC 给的是字体设计本身的行高（与文本内容无关）。
    for name, (_glyphs, ascent, cell_h) in fonts.items():
        out.append("static const rfont %s = { %d, %d, 0, %s_g, %s_bits };\n"
                   % (name, cell_h, ascent, name, name))
    out.append("\n")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("".join(out))
    return os.path.getsize(path)


def main():
    check = "--check" in sys.argv
    load_open_fonts()
    term_path = os.path.join(ROOT, "include", "reynux", "font8x16.h")
    gui_path = os.path.join(ROOT, "user", "lib", "gui_font.h")

    print("[font] 光栅化控制台等宽字体 %dx%d ..." % (TERM_W, TERM_H))
    term = build_term_font()
    print("[font] 光栅化 GUI 比例字体 %s ..." % UI_SIZES)
    fonts = {"rey_ui%d" % s: build_gui_font(s) for s in UI_SIZES}
    print("[font] 光栅化 CJK 子集（%d 字）..." % len(set(CJK_CHARS)))
    cjk, cjk_meta = build_cjk_font(20)

    if check:
        print("[font] --check：不写文件")
        return 0

    print("[font] 光栅化 CP437 高半区（符号 31 + 框线块 48）...")
    sym, box = build_term_ext()
    n1 = emit_term_header(term, sym, box, term_path)
    n2 = emit_gui_header(fonts, cjk, cjk_meta, gui_path)
    print("[font] %s  (%d 字节)" % (term_path, n1))
    print("[font] %s  (%d 字节)" % (gui_path, n2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
