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
#define REYNUX_BOOTINFO_VERSION 1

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
    bi_memmap_entry memmap[];   /* 变长，紧随其后 */
} PACKED bootinfo;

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
