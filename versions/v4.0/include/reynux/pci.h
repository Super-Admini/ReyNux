/*
 * ReyNux Kernel — PCI 总线枚举（配置空间访问、BAR 解码）
 *
 * 为什么内核需要这个：在 PCI 出现之前，设备是"固定在某个 I/O 端口上"的
 * （ATA 0x1F0/0x170、键盘 0x60、串口 0x3F8 都是硬编码）。网卡不是 ——
 * 它的寄存器基址由固件在开机时分配，只能从 PCI 配置空间里读出来。
 * 所以任何 PCI 设备驱动的前提都是先把总线扫一遍。
 *
 * 配置空间怎么访问（x86 的两种机制，本内核用老的 I/O 端口那套）：
 *   · 0xCF8（32 位地址口）+ 0xCFC（32 位数据口）—— 所有 x86 都有
 *   · 0xE0000000 起的 MMIO 映射（ECAM）—— PCIe 才有，需要 ACPI MCFG
 * 端口那套在 PCIe 机器上依然可用（硬件向下兼容），而 ECAM 在老机器上
 * 根本没有。只实现前者，两种机器都能跑。
 *
 * 地址寄存器的格式（必须逐位对上，错一位就读到别的设备去了）：
 *   bit31    = 使能位，必须为 1，否则整个写进去的值被当成"无操作"
 *   bit30:24 = 保留，必须为 0
 *   bit23:16 = 总线号
 *   bit15:11 = 设备号
 *   bit10:8  = 功能号
 *   bit7:2   = 寄存器号（DWORD 编号，所以字节偏移要 >>2）
 *   bit1:0   = 恒 0（DWORD 对齐）
 */
#pragma once
#include "reynux/types.h"

/* 常见厂商 / 设备号 */
#define PCI_VENDOR_INTEL    0x8086
#define PCI_VENDOR_REALTEK  0x10EC
#define PCI_VENDOR_VMWARE   0x15AD
#define PCI_ANY_ID          0xFFFF

/* 类代码（配置空间 0x08 的高字节）*/
#define PCI_CLASS_NET       0x02
#define PCI_SUBCLASS_ETHER  0x00

/* 最长枚举结果。本内核只需要在真机上找到那几张网卡，32 条足够；
 * 每条 ~120 字节，静态放 .bss 不进映像。 */
#define PCI_MAX_DEVS        32

/* 一个基址寄存器（BAR）。
 *
 * is_64 很关键：64 位 BAR 会**占用两个连续的 BAR 槽**，高 32 位在下一个
 * 槽里。数错了就会把"高半部分"当成"另一个 32 位 BAR"，于是后面所有 BAR
 * 的下标全部错位 —— 现象是网卡 MMIO 基址读出来是个荒唐的小数字
 * （比如 0x00000004），然后驱动往那儿写寄存器直接什么都没发生。
 */
typedef struct pci_bar {
    u64 base;       /* 解码后的物理基址（I/O 口地址或 MMIO 物理地址）*/
    u64 size;       /* 探测出的窗口大小（字节）；0 = 该 BAR 未实现 */
    int is_io;      /* 1 = I/O 空间（用 in/out 访问），0 = MMIO */
    int is_64;      /* 1 = 64 位 BAR（吃掉两个槽）*/
} pci_bar;

typedef struct pci_dev {
    u8  bus, dev, func;
    u16 vendor, device;
    u8  revision, progif, subclass, class;
    u8  irq;                    /* 配置空间 0x3C：固件分配的 IRQ 线（0 = 未接）*/
    u8  irq_pin;                /* 0x3D：INTx# 引脚（1=A … 4=D，0 = 无）*/
    pci_bar bar[6];
    int  nbar;
} pci_dev;

/* 扫描全部总线。幂等；kmain 里在设备驱动之前调用一次。 */
void pci_init(void);
u32  pci_device_count(void);
const pci_dev *pci_device(u32 idx);          /* 按下标取（idx 越界返回 NULL）*/

/* 按 ID / 类代码查找。vendor/device/class/sub 传 PCI_ANY_ID 表示通配。 */
const pci_dev *pci_find(u16 vendor, u16 device);
const pci_dev *pci_find_class(u8 class, u8 subclass);

/* 配置空间访问。reg 是**字节偏移**（0x00 vendor/device、0x04 command、
 * 0x08 class、0x10 BAR0、0x3C IRQ…），16/8 位版本内部按 DWORD 读-改-写。
 *
 * 为什么明写"字节偏移"：内核里另一套 SPI/MMIO 代码习惯用 DWORD 下标，
 * 两种约定混进同一个函数签名就是"读 0x08 实际读到 0x20"这类错误的温床
 * —— 它不会报错，只会返回一串自洽的假数据（见 kernel/pci.c:cfg_addr）。 */
u32  pci_cfg_read32(u8 bus, u8 dev, u8 func, u8 reg);
void pci_cfg_write32(u8 bus, u8 dev, u8 func, u8 reg, u32 v);
u16  pci_cfg_read16(u8 bus, u8 dev, u8 func, u8 reg);
void pci_cfg_write16(u8 bus, u8 dev, u8 func, u8 reg, u16 v);

/* 打开命令寄存器里相应的位。DMA 之前**必须**开 bus-master —— 没开的话
 * 网卡收包时不会去写内存（DMA 请求被 PCI 桥丢掉），表现为"中断照来、
 * 描述符状态位不更新、收到的长度永远是 0"，极难往"忘了开命令位"上想。 */
void pci_enable_mmio(const pci_dev *d);
void pci_enable_io(const pci_dev *d);
void pci_enable_bus_master(const pci_dev *d);
