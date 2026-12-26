/*
 * ReyNux Kernel — 开机 splash（批10）
 *
 * 图二视觉稿：纯黑底，居中银色渐变 "ReyaiOS" 字样 + "O" 下方一条蓝色
 * 短下划线（类 macOS boot splash）。字形是现代无衬线 + 抗锯齿，内核里
 * 的 8x16 点阵字模画不出来，所以**资产**由 tools/mksplash.py（GDI）预
 * 生成 art/splash.bmp 打进 initrd；内核只做"找到 → 解码 → 拉伸上屏"。
 *
 * 时序（见 kmain）：fb_init → console_attach_fb → splash_show →
 * console_suspend_fb。挂起后内核日志只走串口，splash 一直保持到 init
 * 调 SYS_FB_CONSOLE(0) 交还屏幕（文本路径显示 /etc/issue，图形路径被
 * shell10 的锁屏接管）。找不到/解码失败时诚实返回 0，不挂起、不假装
 * —— 内核日志照常上屏，行为与没有 splash 的旧版完全一致。
 *
 * 解码支持：未压缩 24/32bpp Windows BMP（mksplash.py 产 32bpp）。
 * 拉伸：整数最近邻（freestanding 禁浮点）。像素格式差异全部封进
 * fb_rgb —— 本文件只按分量思考，不碰硬件布局。
 */
#include "reynux/fb.h"
#include "reynux/kernel.h"
#include "reynux/types.h"

#define SPLASH_PATH "art/splash.bmp"

/* 在 initrd tar 里找路径前缀匹配的文件，返回数据指针与大小。
 * tar 头：name@0(100B), size@124(12B octal), typeflag@156，512B 对齐。 */
static const u8 *tar_find(const u8 *p, const u8 *end, const char *path, u64 *out_size)
{
    while (p + 512 <= end) {
        if (p[0] == 0) break;                     /* tar 结尾的零块 */
        u32 nl = 0;
        while (nl < 100 && p[nl]) nl++;
        u64 fsize = 0;
        for (int i = 0; i < 11; i++) {
            char c = p[124 + i];
            if (c >= '0' && c <= '7') fsize = fsize * 8 + (c - '0');
            else break;
        }
        u8 typeflag = p[156];
        /* 必须先比长度：原来两个比较循环会读 path[nl] / p[nl]，条目名
         * 比 SPLASH_PATH 长时就越过了 path 的字符串尾。 */
        int match = (typeflag == '0' || typeflag == 0) && nl > 0 &&
                    nl == strlen(path) && memcmp(p, path, nl) == 0;
        u64 adv = 512 + (fsize + 511) / 512 * 512;
        if (match) {
            if (p + 512 + fsize > end) return 0;  /* 截断的条目：不可信 */
            *out_size = fsize;
            return p + 512;
        }
        p += adv;
    }
    return 0;
}

/* 解析 BMP 头，成功返回 0 并填参数（数据按 bottom-up 语义归一化）。 */
struct bmp {
    const u8 *data;
    int w, h;            /* h > 0：bottom-up（top-down 已在 bmp_parse 拒绝） */
    int bpp;
};
static int bmp_parse(const u8 *f, u64 fsize, struct bmp *b)
{
    if (fsize < 54 || f[0] != 'B' || f[1] != 'M') return -1;
    u32 dataoff = f[10] | f[11] << 8 | f[12] << 16 | (u32)f[13] << 24;
    u32 hdrsize = f[14] | f[15] << 8 | f[16] << 16 | (u32)f[17] << 24;
    if (hdrsize < 40) return -1;                  /* 至少 BITMAPINFOHEADER */
    if (dataoff < 54 || dataoff >= fsize) return -1;
    s32 w = f[18] | f[19] << 8 | f[20] << 16 | (s32)f[21] << 24;
    s32 h = f[22] | f[23] << 8 | f[24] << 16 | (s32)f[25] << 24;
    u16 bpp = f[28] | f[29] << 8;
    u32 comp = f[30] | f[31] << 8 | f[32] << 16 | (u32)f[33] << 24;
    /* 只支持 bottom-up：负高度会让 splash_show 算出负的 sy，再被
     * bmp_at 转成巨大的无符号行号 → 越界读。 */
    if (w <= 0 || h <= 0) return -1;
    if (bpp != 24 && bpp != 32) return -1;
    if (comp != 0) return -1;                     /* 只收 BI_RGB */
    /* 行步长 = 每行字节数向上对齐到 4（括号必须包住 "/4*4" —— C 乘除从左
     * 到右，少了这对括号 +3 会被乘上 h，720 行多算 2160B，合法文件被误判
     * 截断 —— 批10d 冒烟实锤）。 */
    u64 need = (u64)(h < 0 ? -h : h) * (((u64)w * (bpp / 8) + 3) / 4 * 4);
    if (dataoff + need > fsize) return -1;
    b->data = f + dataoff;
    b->w = w;
    b->h = h;
    b->bpp = bpp;
    return 0;
}

/* 取 BMP 像素（返回分量不打包，统一走 fb_rgb 出口）。 */
static void bmp_at(const struct bmp *b, int x, int y, u8 *r, u8 *g, u8 *bl)
{
    int row = (b->h > 0) ? (b->h - 1 - y) : y;    /* bottom-up 翻转 */
    const u8 *line = b->data + (usize)row * (((usize)b->w * (b->bpp / 8) + 3) / 4 * 4);
    const u8 *px = line + (usize)x * (b->bpp / 8);
    /* BMP 内存序 B,G,R(,X) */
    *bl = px[0];
    *g = px[1];
    *r = px[2];
}

/* 画 splash：黑底 + splash.bmp 整屏拉伸（最近邻）。返回 1 = 已画。 */
int splash_show(const void *tar, u64 tar_size)
{
    if (!fb_active()) return 0;
    const u8 *p = (const u8 *)tar;
    u64 fsize = 0;
    const u8 *f = tar_find(p, p + tar_size, SPLASH_PATH, &fsize);
    struct bmp b;
    if (!f || bmp_parse(f, fsize, &b) != 0) {
        kprintf("[splash] no usable " SPLASH_PATH " (%s), skip\n",
                f ? "bad header" : "not found");
        if (f) {
            /* 诊断：内核看到的 tar 头 size 字段（12 字节逐个 hex）+ 解析值。
             * 注意 kprintf 不支持 %.*s 精度 —— 用了会把参数流打乱（实测
             * %llu 弹到指针上打出乱值）。 */
            kprintf("[splash] tar size field:");
            for (int i = 0; i < 12; i++) kprintf(" %02x", f[i - 512 + 124]);
            kprintf(" parsed=%llu\n", fsize);
            kprintf("[splash] bmp head: %02x %02x %02x %02x %02x %02x %02x %02x"
                    " %02x %02x %02x %02x %02x %02x %02x %02x\n",
                    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
                    f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
            kprintf("[splash] bmp tail: %02x %02x %02x %02x %02x %02x %02x %02x"
                    " %02x %02x %02x %02x %02x %02x %02x %02x\n",
                    f[16], f[17], f[18], f[19], f[20], f[21], f[22], f[23],
                    f[24], f[25], f[26], f[27], f[28], f[29], f[30], f[31]);
        }
        return 0;
    }
    int sw = fb_width(), sh = fb_height();
    /* 成功日志必须在**画之前**打：此刻 fb 控制台还没挂起，画完再打会
     * 把这行字留在 splash 上（批10d 冒烟截图实锤）。先记进 cells[]/串口，
     * 随后整屏绘制把它盖掉，屏幕干净。 */
    kprintf("[splash] " SPLASH_PATH " %dx%d bpp=%d -> fb %dx%d\n",
            b.w, b.h, b.bpp, sw, sh);
    for (int y = 0; y < sh; y++) {
        /* 最近邻采样的乘法用 64 位：b.w/b.h 上限是 100000，与屏幕坐标
         * 相乘在 int 里可能越过 2^31（UB），除出来的源坐标随即变垃圾，
         * bmp_at 虽有行界钳位但列坐标会读到错误像素。 */
        int sy = (int)((u64)y * (u64)b.h / (u64)sh);
        for (int x = 0; x < sw; x++) {
            int sx = (int)((u64)x * (u64)b.w / (u64)sw);
            u8 r, g, bl;
            bmp_at(&b, sx, sy, &r, &g, &bl);
            fb_pixel(x, y, fb_rgb(r, g, bl));
        }
    }
    return 1;
}
