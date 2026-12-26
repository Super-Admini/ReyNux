/*
 * ReyNux Kernel — LAPIC / IOAPIC / TSC 校准
 *
 * LAPIC：x2 简化（xAPIC MMIO 模式）。定时器周期模式 1ms tick。
 * IOAPIC：重定向 IRQ0..23 到 IRQ0_VECTOR+irq，固定投递到 BSP（v0.1）。
 * TSC：用 PIT 校准 1 秒，得 tsc_hz。
 */
#include "reynux/kernel.h"

static u8 *lapic_base;        /* HHDM 指针 */
static u64 ioapic_phys;
static volatile u8 *ioapic_base;

static inline u32 lapic_read(u32 off)
{
    return *(volatile u32 *)(lapic_base + off);
}
static inline void lapic_write(u32 off, u32 v)
{
    *(volatile u32 *)(lapic_base + off) = v;
}

u32 lapic_id(void)
{
    return lapic_read(APIC_REG_ID) >> 24;
}

void lapic_eoi(u32 vec)
{
    (void)vec;
    lapic_write(APIC_REG_EOI, 0);
}

void lapic_enable(void)
{
    /* spurious vec = 0xFF */
    lapic_write(APIC_REG_SVR, APIC_SVR_ENABLE | IRQ_SPURIOUS);
    /* TPR=0 */
    lapic_write(APIC_REG_TPR, 0);
}

void lapic_init_timer(u32 vector, u64 hz)
{
    if (!hz) hz = 1000;
    /* LAPIC 定时器计数频率与 TSC 无固定关系；本机采用经验模型
     * （TSC/4 ≈ LAPIC 计数频率），配合 16 分频后按 hz 换算初值。
     * 目标是 hz 次/秒的中断。 */
    u64 bus_hz = this_cpu()->tsc_hz;
    if (!bus_hz) bus_hz = 2000000000ULL;
    bus_hz /= 4;
    u64 initial = (bus_hz / 16) / hz;
    if (initial == 0) initial = 1;
    if (initial > 0xFFFFFFFFULL) initial = 0xFFFFFFFFULL;

    lapic_write(APIC_REG_TIMER_DIV, 0x3);              /* divide by 16 */
    lapic_write(APIC_REG_TIMER_LVT, vector | APIC_LVT_PERIODIC);
    lapic_write(APIC_REG_TIMER_INIT, (u32)initial);
}

/* ---------------------------------------------------- 目标 ID 边界检查
 *
 * xAPIC 的 ICR 目标字段只有 8 位（ICR_HI 的 bit 56..63，即写入值的 bit 24..31）。
 * 传入 256 以上的 ID 时 `dest_apic_id << 24` 会**悄悄溢出**：高位移出 32 位被
 * 丢弃，剩下的低位近似随机 —— 最坏情况算出来是 0，也就是把 INIT/SIPI 发给
 * **BSP 自己**（或发给一个完全无关的 CPU）。这类机器（>255 逻辑处理器）
 * 必须用 x2APIC，而本内核只做 xAPIC。
 * 所以这里统一拦一道：宁可明确报错并跳过这个 CPU，也不发出一个语义错误的 IPI。
 */
static int apic_id_ok(u32 dest_apic_id)
{
    if (dest_apic_id <= MAX_APIC_ID) return 1;
    klog(7,"[lapic] target APIC ID %u > %u (xAPIC limit), x2APIC required: "
            "this IPI was dropped\n", dest_apic_id, (u32)MAX_APIC_ID);
    return 0;
}

void lapic_send_ipi(u32 dest_apic_id, u32 vector)
{
    /* 固定投递 + 物理目标模式：ICR_LO 就是 "向量" 本身。
     * 这里曾经多带一个 APIC_LEVEL_ASSERT(bit14) —— 按 SDM，level 位只对
     * INIT 有意义（固定投递下是保留位），带上它只是让寄存器值变得难读，
     * 对行为没有保证。干净写法如下。 */
    if (!apic_id_ok(dest_apic_id)) return;
    lapic_write(APIC_REG_ICR_HI, dest_apic_id << 24);
    lapic_write(APIC_REG_ICR_LO, APIC_DELIV_FIXED | (vector & 0xFF));
    while (lapic_read(APIC_REG_ICR_LO) & APIC_ICR_BUSY) cpu_relax();
}

/* 读并清 APIC 错误状态寄存器。IPI 送不出去时这里会置位
 * （例如目标 APIC ID 不存在 / 非法向量 / 校验错），是"AP 起不来"
 * 最直接的证据 —— 比等 300ms 超时然后打印一行 "[smp] 1 CPUs online" 有用得多。 */
u32 lapic_esr_read_clear(void)
{
    lapic_write(APIC_REG_ESR, 0);          /* 写任意值即清 */
    return lapic_read(APIC_REG_ESR);
}

void lapic_send_init(u32 dest_apic_id)
{
    /* Intel SDM：INIT 是**电平**触发（ICR.bit15=1），并且必须成对发
     * assert + deassert。旧实现只发了 assert（trigger=0，边沿），
     * 在 VMware 上 AP 从来没有进入 wait-for-SIPI —— 现象是 MADT 报了
     * 2 个 CPU，却打印 "[smp] 1 CPUs online"，AP 静默消失、也不报错。 */
    if (!apic_id_ok(dest_apic_id)) return;
    lapic_write(APIC_REG_ICR_HI, dest_apic_id << 24);
    lapic_write(APIC_REG_ICR_LO,
                APIC_DELIV_INIT | APIC_TRIGGER_LEVEL | APIC_LEVEL_ASSERT);
    while (lapic_read(APIC_REG_ICR_LO) & APIC_ICR_BUSY) cpu_relax();

    /* deassert：同一组合，只把 level 位清掉 */
    lapic_write(APIC_REG_ICR_HI, dest_apic_id << 24);
    lapic_write(APIC_REG_ICR_LO, APIC_DELIV_INIT | APIC_TRIGGER_LEVEL);
    while (lapic_read(APIC_REG_ICR_LO) & APIC_ICR_BUSY) cpu_relax();
}

void lapic_send_startup(u32 dest_apic_id, u32 phys_vector)
{
    if (!apic_id_ok(dest_apic_id)) return;
    lapic_write(APIC_REG_ICR_HI, dest_apic_id << 24);
    lapic_write(APIC_REG_ICR_LO, APIC_DELIV_STARTUP | (phys_vector >> 12));
    while (lapic_read(APIC_REG_ICR_LO) & APIC_ICR_BUSY) cpu_relax();
}

/* --------------------------------------------------------------- IOAPIC */
static u32 ioapic_read(u32 reg)
{
    if (!ioapic_base) return 0;   /* 无 IOAPIC：别对 NULL 做 MMIO 写 */
    *(volatile u32 *)(ioapic_base + IOAPIC_REGSEL) = reg;
    return *(volatile u32 *)(ioapic_base + IOAPIO_WIN);
}
static void ioapic_write(u32 reg, u32 v)
{
    if (!ioapic_base) return;
    *(volatile u32 *)(ioapic_base + IOAPIC_REGSEL) = reg;
    *(volatile u32 *)(ioapic_base + IOAPIO_WIN) = v;
}

void ioapic_init(void)
{
    if (!ioapic_phys) return;
    ioapic_base = PHYS_TO_VIRT(ioapic_phys);
    /* 重定向 IRQ0..23 → IRQ0_VECTOR+irq，固定投递到 BSP。
     * 目标 APIC ID 位于重定向表高 32 位的 bits 56..63（即 entry_hi 的
     * bits 24..31）。低 32 位只放向量/触发方式/屏蔽位。 */
    u32 bsp = lapic_id();
    for (u32 i = 0; i < 24; i++) {
        u32 entry_lo = (IRQ0_VECTOR + i)
                     | (0 << 8)            /* fixed delivery */
                     | (0 << 11)           /* physical dest mode */
                     | IOAPIC_IRQ_LOW;
        u32 entry_hi = (bsp & 0xFF) << 24;
        ioapic_write(IOAPIC_REG_REDTBL + 2 * i,     entry_lo);
        ioapic_write(IOAPIC_REG_REDTBL + 2 * i + 1, entry_hi);
    }
}

void ioapic_mask(u32 irq, int masked)
{
    if (irq >= 24) return;        /* 重定向表只有 IRQ0..23 */
    u32 lo = ioapic_read(IOAPIC_REG_REDTBL + 2 * irq);
    if (masked) lo |= IOAPIC_IRQ_MASKED;
    else        lo &= ~IOAPIC_IRQ_MASKED;
    ioapic_write(IOAPIC_REG_REDTBL + 2 * irq, lo);
}

/* ---------------------------------------------------- 初始化入口 */
void lapic_init(paddr_t rsdp)
{
    (void)rsdp;
    /* APIC 基址从 MSR 读 */
    u64 base = rdmsr(MSR_APIC_BASE) & 0xFFFFF000UL;

    /* LAPIC 固定位于 0xFEE00000（约 4GB），远超 HHDM 覆盖的物理内存上限
     * （vmm_init 只映射到 memtop，本机是 512MB）。不先补映射的话，
     * lapic_enable() 的第一条 MMIO 写就是 #PF。 */
    if (vmm_map_mmio(base, PAGE_SIZE) < 0)
        panic("lapic: cannot map LAPIC MMIO at %p\n", base);
    lapic_base = PHYS_TO_VIRT(base);

    /* 全局使能：spurious + EOI */
    lapic_enable();
    /* APIC 软件版本 */
    u32 ver = lapic_read(APIC_REG_VER) & 0xFF;
    klog(7,"[lapic] base=%p id=%u ver=%u\n", base, lapic_id(), ver);

    ioapic_phys = acpi_ioapic_addr();
    if (ioapic_phys && vmm_map_mmio(ioapic_phys, PAGE_SIZE) < 0)
        panic("lapic: cannot map IOAPIC MMIO at %p\n", ioapic_phys);
    ioapic_init();
}

/* --------------------------------------------------------- TSC 校准 */
u64 time_calibrate_tsc(void)
{
    /* 用 PIT 通道 2 的递减计数器量出约 10ms 的 TSC 增量：
     * mode 0（计数到 0 时 OUT2 由低变高），轮询端口 0x61 的 bit5。
     * 失败则退回 CPUID 0x16 基频，再退回 2GHz 保守值。 */
    const u32 count = 11932;               /* 1193182 Hz / 100 ≈ 10ms */

    outb(0x61, (inb(0x61) & ~0x03) | 0x01);  /* gate2 使能、扬声器关闭 */
    outb(0x43, 0xB0);                        /* ch2, mode0, lobyte/hibyte */
    outb(0x42, count & 0xFF);
    outb(0x42, (count >> 8) & 0xFF);

    u64 t0 = rdtscp();
    u64 spins = 0;
    while (!(inb(0x61) & 0x20)) {            /* OUT2 高 = 计数结束 */
        cpu_relax();
        if (++spins > 500000000ULL) break;   /* 超时保护 */
    }
    u64 delta = rdtscp() - t0;

    if (delta > 1000000ULL) {
        u64 hz = delta * 100ULL;             /* 10ms 的 TSC 数 → 每秒 */
        if (hz > 100000000ULL && hz < 20000000000ULL)
            return hz;
    }

    /* 回退 1：CPUID 0x16（TSC 基频 MHz） */
    u32 a = 0, b = 0, c = 0, d = 0;
    cpuid(0x16, 0, &a, &b, &c, &d);
    if (a) return (u64)a * 1000000ULL;

    /* 回退 2：保守值 */
    return 2000000000ULL;
}

void lapic_set_base_for_ap(u32 ap_idx)
{
    (void)ap_idx;
    /* AP 复用同一 LAPIC MMIO 基址 */
}
