/*
 * ReyNux Kernel — 线性帧缓冲设备层
 *
 * 背景：引导器（BIOS 走 VBE、UEFI 走 GOP）在内核之前就把显示切到了图形
 * 模式。一旦切过去，**0xB8000 的 VGA 文本模式就不再被扫描到屏幕**，所以
 * 内核控制台必须自己把字画到线性帧缓冲上，否则登录界面是全黑的。
 *
 * 这一层只做"机制"：把引导器给的物理地址映射进 HHDM、记住几何与像素格式、
 * 提供点/矩形/直线图元。字模与排版在 console.c。
 *
 * 关键约束：
 *   · 帧缓冲**不在** E820/UEFI 内存图里（它是设备 MMIO），所以不能假设
 *     HHDM 已经覆盖它 —— 必须显式调用 vmm_map_mmio()。而且决不能把它按
 *     "普通页"登记引用计数，否则 vm_space_destroy 会去"释放"设备内存。
 *   · 映射用 NOCACHE：framebuffer 是设备内存，缓存行在 CPU 与显示引擎之间
 *     不一致会看到撕裂的残像。
 */
#include "reynux/kernel.h"
#include "reynux/fb.h"

static volatile u32 *fbp;      /* 帧缓冲虚拟基址（HHDM 映射），按 32 位像素访问 */
static u32 f_w, f_h, f_pitch, f_fmt;
static int f_ok;

int fb_active(void) { return f_ok; }
u32 fb_width(void)  { return f_w; }
u32 fb_height(void) { return f_h; }
u32 fb_pitch(void)  { return f_pitch; }
u32 fb_stride(void) { return f_pitch >> 2; }
u32 fb_format(void) { return f_fmt; }

u32 fb_rgb(u8 r, u8 g, u8 b)
{
    /* REYNUX_FB_BGRX：内存字节 B,G,R,X → 32 位值 0x00RRGGBB（低字节蓝）
     * REYNUX_FB_RGBX：内存字节 R,G,B,X → 32 位值 0x00BBGGRR（低字节红）
     * 默认按 BGRX 处理：它是 VBE/GOP 实际交付的绝大多数情况，选它做兜底
     * 意味着"格式字段异常时颜色仍然是对的"。 */
    if (f_fmt == REYNUX_FB_RGBX)
        return ((u32)b << 16) | ((u32)g << 8) | r;
    return ((u32)r << 16) | ((u32)g << 8) | b;
}

int fb_init(bootinfo *bi)
{
    if (!bi) return -1;
    if (!bi->fb_phys || !bi->fb_width || !bi->fb_height || !bi->fb_pitch)
        return -1;                          /* 引导器没设成图形模式 */
    if (bi->fb_format != REYNUX_FB_RGBX && bi->fb_format != REYNUX_FB_BGRX)
        return -1;                          /* BitMask 格式：内核画不了 */

    /* 每像素 4 字节是本层的硬假设（fb_pixel/fb_blit 都按 u32 写）。
     * pitch < width*4 意味着行与行重叠：按 stride 走到最后一行末列时
     * 会越过 pitch*height 的映射边界（24bpp 模式就是这个形态）。
     * 用 u64 乘防 width*4 自身的 u32 溢出绕过检查。 */
    if ((u64)bi->fb_width * 4 > bi->fb_pitch)
        return -1;

    u64 size = (u64)bi->fb_pitch * bi->fb_height;
    if (bi->fb_size && size > bi->fb_size) {
        /* 自报的显存大小比"跨度×高度"还小 —— 两者必有一个是错的。
         * 宁可判定不可用，也不要按错误的几何去写越界的显存。 */
        return -1;
    }
    if (vmm_map_mmio((paddr_t)bi->fb_phys, size) != 0)
        return -1;

    fbp    = (volatile u32 *)PHYS_TO_VIRT(bi->fb_phys);
    f_w    = bi->fb_width;
    f_h    = bi->fb_height;
    f_pitch = bi->fb_pitch;
    f_fmt  = bi->fb_format;
    f_ok   = 1;
    return 0;
}

void fb_pixel(int x, int y, u32 color)
{
    if (!f_ok) return;
    if (x < 0 || y < 0 || (u32)x >= f_w || (u32)y >= f_h) return;
    fbp[(u32)y * (f_pitch >> 2) + (u32)x] = color;
}

void fb_hline(int x, int y, int w, u32 color)
{
    if (!f_ok || w <= 0) return;
    if (y < 0 || (u32)y >= f_h) return;
    if (x < 0) { w += x; x = 0; }
    if ((u32)x >= f_w) return;
    if (x + w > (int)f_w) w = (int)f_w - x;
    if (w <= 0) return;
    volatile u32 *p = fbp + (u32)y * (f_pitch >> 2) + (u32)x;
    for (int i = 0; i < w; i++) p[i] = color;
}

void fb_vline(int x, int y, int h, u32 color)
{
    if (!f_ok || h <= 0) return;
    if (x < 0 || (u32)x >= f_w) return;
    if (y < 0) { h += y; y = 0; }
    if ((u32)y >= f_h) return;
    if (y + h > (int)f_h) h = (int)f_h - y;
    if (h <= 0) return;
    u32 stride = f_pitch >> 2;
    volatile u32 *p = fbp + (u32)y * stride + (u32)x;
    for (int i = 0; i < h; i++) p[(u32)i * stride] = color;
}

void fb_fill(int x, int y, int w, int h, u32 color)
{
    if (!f_ok || w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) fb_hline(x, y + j, w, color);
}

void fb_blit(int x, int y, const u32 *px, int n)
{
    if (!f_ok || n <= 0) return;
    if (y < 0 || (u32)y >= f_h) return;
    if (x < 0) { px -= x; n += x; x = 0; }
    if ((u32)x >= f_w) return;
    if (x + n > (int)f_w) n = (int)f_w - x;
    if (n <= 0) return;
    volatile u32 *p = fbp + (u32)y * (f_pitch >> 2) + (u32)x;
    for (int i = 0; i < n; i++) p[i] = px[i];
}

/*
 * fb_blit_rgb —— 用户态 ABI 的送帧入口。
 *
 * 源像素一律是 **0x00RRGGBB**（格式无关），这里按硬件实际格式换算。
 * 用户态因此不需要知道引导器给的是 BGRX 还是 RGBX —— 那份知识只留在
 * fb_rgb()/这里两处，不会散进每一个画窗口的调用点。
 *
 * 换算只做一次判断：BGRX（绝大多数情况）时源值已经等于目标值，直通；
 * RGBX 才真的需要换字节。把判断提到循环外，热路径就是一次 memcpy 级的拷贝。
 */
void fb_blit_rgb(int x, int y, const u32 *px, int n)
{
    if (!f_ok || n <= 0) return;
    if (y < 0 || (u32)y >= f_h) return;
    if (x < 0) { px -= x; n += x; x = 0; }
    if ((u32)x >= f_w) return;
    if (x + n > (int)f_w) n = (int)f_w - x;
    if (n <= 0) return;
    volatile u32 *p = fbp + (u32)y * (f_pitch >> 2) + (u32)x;

    if (f_fmt == REYNUX_FB_RGBX) {
        for (int i = 0; i < n; i++) {
            u32 c = px[i];
            p[i] = ((c & 0xFF0000u) >> 16) | (c & 0x00FF00u) |
                   ((c & 0x0000FFu) << 16);
        }
    } else {
        for (int i = 0; i < n; i++) p[i] = px[i];
    }
}

void fb_clear(u32 color) { fb_fill(0, 0, (int)f_w, (int)f_h, color); }

/*
 * 把整个映射区清成黑 —— 连屏幕以外的部分一起扫。
 *
 * 为什么需要"屏幕以外"：pitch 通常大于 width*4（硬件给的行尾留白），而
 * 引导器/固件可能在那条留白里留下过内容；更实际的原因是 VBE 模式下显存
 * 常常比"pitch×height"更大，切换分辨率或模式时残留的旧画面会在边缘露出来。
 * GUI 独占屏幕时必须把整块映射区抹掉，而不是只抹可见区域。
 *
 * 只按 pitch 铺满 height 行（不越出 isize），保证不写出映射范围。
 */
void fb_clear_all(void)
{
    if (!f_ok) return;
    u64 bytes = (u64)f_pitch * f_h;
    memset((void *)fbp, 0, bytes);
}

void *fb_virt(void) { return (void *)fbp; }
