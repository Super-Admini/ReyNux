/*
 * ReyNux Kernel — 引导信息（bootloader → kernel 的 ABI）
 *
 * BIOS stage2 与 UEFI loader 在进入内核前构造该结构，
 * 并将其“高半区虚拟地址”放入 RDI。结构布局必须与
 * boot/stage2.asm、boot/uefi.asm 中的偏移保持同步。
 */
#pragma once
#include "reynux/types.h"

#define REYNUX_BOOTINFO_MAGIC   0x5245594E49584230ULL  /* "REYNUXB0" */
/* 2 = 追加线性帧缓冲字段（fb_phys/size/width/height/pitch/format）。
 * 版本号是**给引导器与内核对暗号**用的：结构体尾部加了字段却不改版本，
 * 老引导器 + 新内核的组合会读到未初始化的垃圾尺寸，症状是"屏幕一片噪声"
 * 或直接 #PF，而现场看不出是 ABI 不匹配。 */
#define REYNUX_BOOTINFO_VERSION 2

/* 内存区域类型（E820 / UEFI 统一后的语义） */
#define BIMEM_USABLE          1   /* 可用 RAM */
#define BIMEM_RESERVED        2   /* 保留 */
#define BIMEM_ACPI_RECLAIM    3
#define BIMEM_ACPI_NVS        4
#define BIMEM_BAD             5
#define BIMEM_BOOTLOADER      6   /* 被 bootloader/内核映像占用 */

#define REYNUX_BOOT_FROM_BIOS    (1u << 0)
#define REYNUX_BOOT_FROM_UEFI    (1u << 1)

typedef struct bi_memmap_entry {
    u64 base;
    u64 len;
    u32 type;
    u32 _pad;
} PACKED bi_memmap_entry;

typedef struct bootinfo {
    u64 magic;
    u64 version;
    u64 flags;             /* REYNUX_BOOT_FROM_* */
    u64 kernel_phys_base;  /* 内核加载的物理基址 */
    u64 kernel_size;
    u64 initrd_phys;       /* initrd（tar）物理地址，0 = 无 */
    u64 initrd_size;
    u64 acpi_rsdp;         /* RSDP 物理地址，0 = 未知 */
    u64 lapic_id_bsp;      /* 启动 CPU 的 APIC ID */
    u32 memmap_count;
    u32 _pad0;

    /* ---- 线性帧缓冲（引导器设置视频模式后填写）--------------------------
     * 零 = 没有帧缓冲（引导器没设成图形模式），此时内核回落到 VGA 文本模式。
     * 为什么由引导器负责：VBE(INT 0x10) 需要实模式、GOP 需要 UEFI 协议，
     * 两者都只在引导阶段可用；一旦进了长模式就再也拿不到这两样东西。 */
    u64 fb_phys;           /* 帧缓冲物理基址 */
    u64 fb_size;           /* 映射的字节数（= pitch * height 对齐后） */
    u32 fb_width;          /* 像素宽 */
    u32 fb_height;         /* 像素高 */
    u32 fb_pitch;          /* 行跨度（字节） */
    u32 fb_format;         /* REYNUX_FB_* */
    bi_memmap_entry memmap[];   /* 变长，紧随其后 */
} PACKED bootinfo;

/* 像素格式（GOP PixelFormat 与 VBE Mask 归一后的语义）。
 * 只区分"内存里字节从低到高是什么顺序"这一件事 —— 名字就是内存字节序：
 *   RGBX：字节 R,G,B,X → 按 32 位小端读出的值 = 0x00BBGGRR（低字节红）
 *   BGRX：字节 B,G,R,X → 按 32 位小端读出的值 = 0x00RRGGBB（低字节蓝）
 * 两条引导路径都必须**按硬件实际掩码/格式字段**填写，绝不能写死：
 * 红蓝通道对调在灰度界面上看不出，只有蓝色标题栏变成橙色时才会被发现。 */
#define REYNUX_FB_RGBX  0   /* 内存字节 R,G,B,X → 32 位值 0x00BBGGRR */
#define REYNUX_FB_BGRX  1   /* 内存字节 B,G,R,X → 32 位值 0x00RRGGBB */
#define REYNUX_FB_BITMASK 2

/* 帧缓冲在用户进程地址空间里的固定映射基址（SYS_FBINFO 时建立）。
 * 选 1.5GB：brk 从 0x400000 向上长、用户栈顶在 2GB，这个位置离两者都远，
 * 不会被普通程序的内存分配撞上。 */
#define REYNUX_FB_VA    0x0000000060000000ULL

/* bootloader 约定的物理布局（与 stage2/uefi loader 共同维护） */
#define REYNUX_BOOTINFO_PHYS    0x60000UL   /* bootinfo 结构 */
#define REYNUX_TRAMPOLINE_PHYS  0x8000UL    /* SMP AP 蹦床 */
#define REYNUX_KERNEL_PHYS      0x100000UL  /* 内核 1MB 处 */
#define REYNUX_INITRD_PHYS      0x800000UL  /* initrd 8MB 处 */
#define REYNUX_HEAP_PHYS        0x1000000UL /* 早期页表/引导分配 16MB 起 */

/* 磁盘镜像布局（mkimage.py 与两个 loader 共同维护） */
#define REYNUX_IMG_HDR_LBA      2048UL      /* 镜像头（1 扇区） */
#define REYNUX_STAGE2_LBA       2049UL      /* BIOS stage2（≤16KB） */
#define REYNUX_KERNEL_LBA       2128UL      /* 内核 flat binary（≤3MB） */
#define REYNUX_INITRD_LBA       8192UL      /* initrd（≤2MB） */
#define REYNUX_DISK_SECTOR      512UL

/* 高半区虚拟布局 */
#define REYNUX_HHDM_BASE        0xFFFF800000000000ULL  /* 直接映射全部物理内存 */
#define REYNUX_KERNEL_VMA       0xFFFFFFFF80100000ULL  /* 内核基址（phys 1MB） */
#define REYNUX_USER_BASE        0x0000000000400000ULL
#define REYNUX_USER_STACK_TOP   0x0000000800000000ULL  /* 用户栈顶 2GB 处 */
/* 信号返回跳板（sigreturn trampoline）的固定用户虚拟地址。
 *
 * 为什么必须有一页这样的东西：用户装的处理函数是用 `ret` 返回的，"返回之后"
 * 必须回到内核去恢复现场。改用户函数自己的返回地址没用 —— 处理函数返回时
 * 那个栈位置早就不在原处了。标准做法是把返回地址指向一小段**用户态可执行的
 * 代码**，它执行 `syscall(SYS_SIGRETURN)` 把控制权交回内核。
 *
 * 位置：用户主栈是 [STACK_TOP - USTACK_PAGES*4096, STACK_TOP)，取它正下方一页。
 * 用 VM_FIXED 精确占位、不参与 brk 分配游标 —— 放在 0x400000 附近会和 ELF
 * 映像撞上，交给 brk 分配又会被 malloc 分走。 */
#define REYNUX_SIGTRAMP_VA      (REYNUX_USER_STACK_TOP - (8ULL + 1ULL) * 4096ULL)

typedef struct reynux_img_hdr {
    char magic[8];         /* "REYNUX\0\0" */
    u32 version;
    u32 kernel_lba;
    u32 kernel_sectors;
    u32 initrd_lba;
    u32 initrd_sectors;
    u64 entry;             /* 内核入口虚拟地址 */
    u64 load_phys;
    u32 flags;
    u32 crc;
} PACKED reynux_img_hdr;
