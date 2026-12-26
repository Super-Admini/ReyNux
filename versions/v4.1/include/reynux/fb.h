/*
 * ReyNux Kernel — 线性帧缓冲设备层
 *
 * 职责边界（机制与策略分离）：
 *   fb.c      **机制**：显存映射、像素格式、基本图元（点/矩形/直线）。
 *   console.c **策略**：字模、格子排版、ANSI 转义。
 *   desktop   **策略**：窗口、控件、鼠标指针（在用户态，经 SYS_FBINFO 直写）。
 *
 * 为什么需要一个独立的设备层：像素格式（RGBX / BGRX）与行跨度是**硬件
 * 事实**，而"该画什么颜色"是**策略**。把前者封在这里，上层就永远不会
 * 因为引导器换了像素格式而把红蓝画反。
 */
#pragma once
#include "reynux/types.h"
#include "reynux/bootinfo.h"

/* 初始化：把引导器报告的线性帧缓冲映射进 HHDM，并记录几何参数。
 * 返回 0 = 可用；非 0 = 引导器没设图形模式（此时控制台回落 VGA 文本）。 */
int  fb_init(bootinfo *bi);

int  fb_active(void);          /* 1 = 帧缓冲可用 */
u32  fb_width(void);           /* 像素宽 */
u32  fb_height(void);          /* 像素高 */
u32  fb_pitch(void);           /* 行跨度（字节） */
u32  fb_stride(void);          /* 行跨度（像素 = pitch/4） */
u32  fb_format(void);          /* REYNUX_FB_* */

/* 颜色打包：按当前像素格式把 8 位分量拼成一个 32 位像素值。
 * 上层只用分量思考（fb_rgb(0x1E,0x5F,0xC8)），格式差异封在这里。 */
u32  fb_rgb(u8 r, u8 g, u8 b);

void  fb_pixel(int x, int y, u32 color);
void  fb_fill(int x, int y, int w, int h, u32 color);
void  fb_hline(int x, int y, int w, u32 color);
void  fb_vline(int x, int y, int h, u32 color);
/* 横向写 n 个连续像素（一个字模行）。比 n 次 fb_pixel 少 n 次边界检查 ——
 * 控制台每个字符要画 16 行，这是热路径。 */
void  fb_blit(int x, int y, const u32 *px, int n);
/* 同 fb_blit，但源像素是**格式无关的 0x00RRGGBB**（用户态 ABI 的约定），
 * 由本函数按当前硬件像素格式换算。GUI 送帧走这条 —— 用户态因此不需要知道
 * 引导器给的是 BGRX 还是 RGBX。 */
void  fb_blit_rgb(int x, int y, const u32 *px, int n);
void  fb_clear(u32 color);
/* 把整块映射区（含 pitch 行尾留白）清黑。GUI 接管屏幕前用它抹掉固件残留。 */
void  fb_clear_all(void);

/* 帧缓冲的虚拟基址（字节指针）。给需要整块搬移的调用方（控制台滚动）
 * 用 —— 逐像素滚屏太慢，整块 memmove 快一个数量级。 */
void *fb_virt(void);
