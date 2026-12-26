/*
 * ReyNux Kernel — PCI 总线枚举实现
 *
 * 见 include/reynux/pci.h 里关于"为什么需要"和"配置空间怎么访问"的说明。
 * 这里只补充两个实现层面必须想清楚的点。
 *
 * 一、为什么 BAR 要"写全 1 再读回"才能知道大小
 *   PCI 的 BAR 是**可写**的，但只有地址位能存住值，低位（跟窗口大小相关的
 *   那些位）是硬连线的 0。往 BAR 里写全 1，能存住的部分读回来是 1、硬连线的
 *   部分是 0，于是
 *        size = ~mask + 1
 *   就是这张卡的窗口大小。这是 PCI 规范钦定的探测方法，不是土办法。
 *   探测完必须**把原值写回去** —— 否则设备的地址窗口就被我们改坏了。
 *
 * 二、为什么 0 长度的 BAR 要特殊处理
 *   读回全 0 表示这个 BAR 没实现（设备只用后几个 BAR）。此时 ~0+1 会溢出成 0，
 *   正好表达"没有窗口"，但**不能**顺手把 0 写进"基址"字段之外的地方 ——
 *   早期写法在这里多做了一次 `base = mask & ~0xF`，把未实现的 BAR 也标了个
 *   假基址，网卡驱动的"第 0 个 MMIO BAR"就选中了那个假的，MMIO 全写到内存
 *   里去（看着像死机）。现在未实现的 BAR size=0、base=0，调用方按 size 过滤。
 */
#include "reynux/kernel.h"
#include "reynux/pci.h"

#define PCI_CFG_ADDR    0xCF8
#define PCI_CFG_DATA    0xCFC

#define CFG_ENABLE      BIT(31)

static pci_dev g_devs[PCI_MAX_DEVS];
static u32     g_ndevs;

/* ------------------------------------------------------------ 配置空间 */
/* 把 (bus, dev, func, 字节偏移) 拼成 0xCF8 的地址字。
 *
 * reg 是**字节偏移**（0x00 / 0x04 / 0x08 / 0x10 / 0x3C …），不是 DWORD 编号。
 * 这一点必须和调用方、以及 pci_cfg_read16 里那套 (reg&~3)/(reg&2)*8 的
 * 处理保持一致 —— 它们都是按字节偏移写的。
 *
 * 地址字里 bit7:2 要填的是 **DWORD 编号**（= 字节偏移 >> 2），所以正确的
 * 写法是把字节偏移的 bit7:2 原样搬进去，也就是 `reg & 0xFC`。
 *
 * 这里曾经写成 `(reg & 0x3F) << 2` —— 把字节偏移当成了 DWORD 编号又左移
 * 两位，等于**多移了一次**：读 0x00 碰巧对（0 怎么移都是 0，所以 vendor/
 * device 一直是对的），读 0x08 实际读的是字节 0x20，读 0x10（BAR0）实际
 * 读的是字节 0x40 —— 已在标准头之后，恒返回 0。
 * 后果不是"报错"，而是一连串**看起来自洽的假数据**：
 *   · 每张卡的 class 都是 00:00（读的是别的寄存器，恰好为 0）
 *   · 每张卡的 BAR 都是 0 → 驱动认为"没有 MMIO 窗口" → 直接 ENOENT
 *   · 于是网卡明明在（00:10.0 8086:100f），内核却报"没找到支持的网卡"
 * 最坑的是设备数和 vendor:device 都正常，很容易让人往"驱动没写对"上查，
 * 而真因在最底层的地址计算里。 */
static u32 cfg_addr(u8 bus, u8 dev, u8 func, u8 reg)
{
    return CFG_ENABLE
         | ((u32)bus  << 16)
         | ((u32)(dev  & 0x1F) << 11)
         | ((u32)(func & 0x07) << 8)
         | ((u32)reg  & 0xFC);             /* reg 是字节偏移，bit7:2 即 DWORD 号 */
}

u32 pci_cfg_read32(u8 bus, u8 dev, u8 func, u8 reg)
{
    outd(PCI_CFG_ADDR, cfg_addr(bus, dev, func, reg));
    return ind(PCI_CFG_DATA);
}

void pci_cfg_write32(u8 bus, u8 dev, u8 func, u8 reg, u32 v)
{
    outd(PCI_CFG_ADDR, cfg_addr(bus, dev, func, reg));
    outd(PCI_CFG_DATA, v);
}

/* 16/8 位访问没有"半字端口"：硬件只认 32 位对齐访问。做法是读整个 DWORD
 * 出来改一半再写回去。**读-改-写**在这里是安全的：配置空间不会被中断
 * 之外的任何东西并发改动，而且我们从不跨越 DWORD 边界访问。 */
u16 pci_cfg_read16(u8 bus, u8 dev, u8 func, u8 reg)
{
    u32 dw = pci_cfg_read32(bus, dev, func, reg & ~3);
    return (u16)((dw >> ((reg & 2) * 8)) & 0xFFFF);
}

void pci_cfg_write16(u8 bus, u8 dev, u8 func, u8 reg, u16 v)
{
    u32 dw = pci_cfg_read32(bus, dev, func, reg & ~3);
    u32 sh = (reg & 2) * 8;
    dw = (dw & ~(0xFFFFu << sh)) | ((u32)v << sh);
    pci_cfg_write32(bus, dev, func, reg & ~3, dw);
}

/* --------------------------------------------------------------- BAR */
static void probe_bar(pci_dev *d, u8 reg_off)
{
    int i = (reg_off - 0x10) / 4;
    if (i < 0 || i > 5) return;

    u32 orig = pci_cfg_read32(d->bus, d->dev, d->func, reg_off);
    pci_bar *b = &d->bar[i];
    b->is_io = (orig & 0x1) ? 1 : 0;
    b->is_64 = 0;
    b->base  = 0;
    b->size  = 0;

    /* 全 0 = 该 BAR 未实现（设备只用了前几个槽）。见文件头"二"。 */
    if (orig == 0)
        return;

    u32 hi_orig = 0;
    if (!b->is_io && ((orig >> 1) & 0x3) == 0x2) {   /* 类型位 10b = 64 位 */
        b->is_64 = 1;
        hi_orig = pci_cfg_read32(d->bus, d->dev, d->func, reg_off + 4);
    }

    /* 写全 1 探窗口大小 */
    pci_cfg_write32(d->bus, d->dev, d->func, reg_off, 0xFFFFFFFF);
    if (b->is_64)
        pci_cfg_write32(d->bus, d->dev, d->func, reg_off + 4, 0xFFFFFFFF);
    u32 mask_lo = pci_cfg_read32(d->bus, d->dev, d->func, reg_off);
    u32 mask_hi = b->is_64
                ? pci_cfg_read32(d->bus, d->dev, d->func, reg_off + 4) : 0;

    /* 还原（必须，见文件头"一"）*/
    pci_cfg_write32(d->bus, d->dev, d->func, reg_off, orig);
    if (b->is_64)
        pci_cfg_write32(d->bus, d->dev, d->func, reg_off + 4, hi_orig);

    if (b->is_io) {
        u64 m = (u64)(mask_lo & ~0x3u);              /* I/O：低 2 位是标志 */
        b->size = m ? (~m + 1) & 0xFFFFFFFFu : 0;
        b->base = (u64)(orig & ~0x3u);
    } else {
        u64 m = ((u64)mask_hi << 32) | (u64)(mask_lo & ~0xFu);  /* 低 4 位标志 */
        /* 32 位 BAR 的 mask_hi 恒为 0，~m+1 会把高 32 位全置 1，算出
         * 接近 2^64 的窗口；vmm_map_mmio() 拿它逐页映射会挂死。非 64 位
         * BAR 必须像上面的 I/O 分支一样截断回 32 位。 */
        u64 sz = (~m + 1) & (b->is_64 ? ~0ULL : 0xFFFFFFFFu);
        b->size = m ? sz : 0;
        b->base = ((u64)hi_orig << 32) | (u64)(orig & ~0xFu);
    }

    if (b->size == 0)
        b->base = 0;      /* 0 长度的窗口没有基址可言，见文件头"二" */
}

static void scan_function(u8 bus, u8 dev, u8 func)
{
    u32 id = pci_cfg_read32(bus, dev, func, 0x00);
    u16 vendor = (u16)(id & 0xFFFF);
    if (vendor == 0xFFFF || vendor == 0)     /* 0xFFFF = 无此设备 */
        return;

    if (g_ndevs >= PCI_MAX_DEVS)
        return;

    pci_dev *d = &g_devs[g_ndevs++];
    d->bus = bus; d->dev = dev; d->func = func;
    d->vendor  = vendor;
    d->device  = (u16)(id >> 16);

    u32 classreg = pci_cfg_read32(bus, dev, func, 0x08);
    d->revision = (u8)(classreg & 0xFF);
    d->progif   = (u8)((classreg >> 8) & 0xFF);
    d->subclass = (u8)((classreg >> 16) & 0xFF);
    d->class    = (u8)((classreg >> 24) & 0xFF);

    u32 irqreg = pci_cfg_read32(bus, dev, func, 0x3C);
    d->irq     = (u8)(irqreg & 0xFF);
    d->irq_pin = (u8)((irqreg >> 8) & 0xFF);

    for (u8 off = 0x10; off <= 0x24; off += 4) {
        int i = (off - 0x10) / 4;
        probe_bar(d, off);
        if (d->bar[i].is_64)
            off += 4;              /* 高半部分已在 probe_bar 里读过，跳过一个槽 */
    }
    for (int i = 0; i < 6; i++)
        if (d->bar[i].size)
            d->nbar = i + 1;
}

static void scan_device(u8 bus, u8 dev)
{
    u32 id = pci_cfg_read32(bus, dev, 0, 0x00);
    if ((u16)(id & 0xFFFF) == 0xFFFF)
        return;

    scan_function(bus, dev, 0);

    /* 功能数看头类型的 bit7（0x0E）。bit7=1 表示多功能设备，
     * 但要逐一确认后续功能确实存在（有的设备头类型写了多功能，
     * 实际只实现了功能 0）。 */
    u32 hdr = pci_cfg_read32(bus, dev, 0, 0x0C);
    if (((hdr >> 16) & 0x80)) {
        for (u8 f = 1; f < 8; f++) {
            u16 v = (u16)(pci_cfg_read32(bus, dev, f, 0x00) & 0xFFFF);
            if (v != 0xFFFF && v != 0)
                scan_function(bus, dev, f);
        }
    }
}

void pci_init(void)
{
    g_ndevs = 0;

    /* 只扫总线 0 是**不够的** —— 但在 QEMU/VMware 这类虚拟机上，所有设备
     * 都在总线 0。真机上多级桥后面的设备才在总线 1..255。
     *
     * 本内核采取的策略：扫总线 0，然后**顺着桥**（类代码 0x06 子类 0x04）
     * 往下走一层。这是"能找到真机设备"和"枚举时间可控"的折中 ——
     * 全扫 256 条总线 × 32 设备 × 8 功能 = 65536 次配置访问，每次都是
     * 两轮端口 I/O，在真机上要几百毫秒，开机体验直接坏掉。
     * 递归一层覆盖了绝大多数"独显/网卡挂在根桥后面"的物理机布局。 */
    for (u8 dev = 0; dev < 32; dev++)
        scan_device(0, dev);

    klog(7, "[pci] %u devices on bus 0\n", g_ndevs);

    /* 桥后面那一层 */
    u32 before = g_ndevs;
    for (u32 i = 0; i < before; i++) {
        pci_dev *d = &g_devs[i];
        if (d->class == 0x06 && d->subclass == 0x04) {
            /* 桥的"副总线号"在配置空间 0x19（桥专用寄存器）*/
            u8 sec = (u8)(pci_cfg_read32(d->bus, d->dev, d->func, 0x18) >> 8);
            if (sec == 0 || sec == d->bus)
                continue;
            klog(7, "[pci] bridge %u:%u.%u -> bus %u\n",
                 d->bus, d->dev, d->func, sec);
            for (u8 dv = 0; dv < 32 && g_ndevs < PCI_MAX_DEVS; dv++)
                scan_device(sec, dv);
        }
    }

    if (g_ndevs > before)
        klog(7, "[pci] %u devices total after bridge scan\n", g_ndevs);
}

u32 pci_device_count(void) { return g_ndevs; }

const pci_dev *pci_device(u32 idx)
{
    return idx < g_ndevs ? &g_devs[idx] : 0;
}

const pci_dev *pci_find(u16 vendor, u16 device)
{
    for (u32 i = 0; i < g_ndevs; i++) {
        if (vendor != PCI_ANY_ID && g_devs[i].vendor != vendor) continue;
        if (device != PCI_ANY_ID && g_devs[i].device != device) continue;
        return &g_devs[i];
    }
    return 0;
}

const pci_dev *pci_find_class(u8 class, u8 subclass)
{
    for (u32 i = 0; i < g_ndevs; i++) {
        if (g_devs[i].class != class) continue;
        if (subclass != 0xFF && g_devs[i].subclass != subclass) continue;
        return &g_devs[i];
    }
    return 0;
}

/* ------------------------------------------------------- 命令寄存器 */
static void cmd_set(const pci_dev *d, u16 bits)
{
    u16 cmd = pci_cfg_read16(d->bus, d->dev, d->func, 0x04);
    pci_cfg_write16(d->bus, d->dev, d->func, 0x04, (u16)(cmd | bits));
}

void pci_enable_io(const pci_dev *d)         { cmd_set(d, BIT(0)); }
void pci_enable_mmio(const pci_dev *d)       { cmd_set(d, BIT(1)); }
void pci_enable_bus_master(const pci_dev *d) { cmd_set(d, BIT(2)); }
