/*
 * ReyNux Kernel — x86_64 硬件层定义（MSR、页表项、段选择子、CPUID…）
 */
#pragma once
#include "reynux/types.h"

/* ------------------------------------------------------------- 段选择子 */
#define SEL_NULL       0x00
#define SEL_KCODE      0x08
#define SEL_KDATA      0x10
#define SEL_UCODE      0x18     /* 用户 64 位代码（RPL=0）*/
#define SEL_UDATA      0x20     /* 用户数据（RPL=0）*/
/* RPL=3 的版本一律由基值推导，不要手写常量。
 * 这里曾经写成 SEL_UCODE_LO 0x23 / SEL_UDATA_LO 0x2B —— 各差了一个描述符：
 * 0x23 其实是 udata|3，0x2B 是 GDT 槽 5（TSS）。后果是 iretq 拿**数据段**
 * 当 CS 装载，直接 #GP（错误码是选择子索引 0x20），用户态永远进不去。 */
#define SEL_UCODE_LO   (SEL_UCODE | 3)   /* 0x1B */
#define SEL_UDATA_LO   (SEL_UDATA | 3)   /* 0x23 */

/* --------------------------------------------------------------- 页表项 */
#define PTE_PRESENT    BIT(0)
#define PTE_WRITABLE   BIT(1)
#define PTE_USER       BIT(2)
#define PTE_WRITE_THRU BIT(3)
#define PTE_NOCACHE    BIT(4)
#define PTE_ACCESSED   BIT(5)
#define PTE_DIRTY      BIT(6)
#define PTE_HUGE       BIT(7)
#define PTE_GLOBAL     BIT(8)
#define PTE_NOEXEC     BIT(63)
#define PTE_ADDR_MASK  0x000FFFFFFFFFF000ULL

/* CR0 */
#define CR0_PE         BIT(0)
#define CR0_PG         BIT(31)
/* CR4 */
#define CR4_PSE        BIT(4)
#define CR4_PAE        BIT(5)
#define CR4_PGE        BIT(7)
#define CR4_OSFXSR     BIT(9)
#define CR4_OSXMMEXCPT BIT(10)
#define CR4_FSGSBASE   BIT(16)
#define CR4_PCIDE      BIT(17)
#define CR4_SMAP       BIT(21)
#define CR4_SMEP       BIT(20)

/* SMAP 运行时开关：interrupts.c 按 CPUID(CPUID.7.EBX[20]) 实际置位后才为 1。
 * stac/clac 指令只保证存在于支持 SMAP 的机器上 —— 在不支持的 CPU 上执行
 * 会 #UD，所以必须用这个标志做运行时分支，编译期不做任何假设。 */
extern u8 g_cpu_smap_active;
static inline void stac(void)
{
    if (g_cpu_smap_active) __asm__ volatile("stac" ::: "memory");
}
static inline void clac(void)
{
    if (g_cpu_smap_active) __asm__ volatile("clac" ::: "memory");
}
/* EFER */
#define EFER_MSR       0xC0000080
#define EFER_SCE       BIT(0)
#define EFER_LME       BIT(8)
#define EFER_NXE       BIT(11)
#define EFER_SVME      BIT(12)
#define EFER_FFXSR     BIT(14)

/* ---------------------------------------------------------------- MSR */
#define MSR_APIC_BASE      0x0000001B
#define MSR_EFER           0xC0000080
#define MSR_STAR           0xC0000081
#define MSR_LSTAR          0xC0000082
#define MSR_CSTAR          0xC0000083
#define MSR_FMASK          0xC0000084
#define MSR_FS_BASE        0xC0000100
#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

/* ---------------------------------------------------------------- APIC */
#define APIC_DEFAULT_PHYS   0xFEE00000UL
#define APIC_REG_ID         0x020
#define APIC_REG_VER        0x030
#define APIC_REG_TPR        0x080
#define APIC_REG_EOI        0x0B0
#define APIC_REG_SVR        0x0F0
#define APIC_REG_ESR        0x280
#define APIC_REG_ICR_LO     0x300
#define APIC_REG_ICR_HI     0x310
#define APIC_REG_TIMER_LVT  0x320
#define APIC_REG_TIMER_INIT 0x380
#define APIC_REG_TIMER_CURR 0x390
#define APIC_REG_TIMER_DIV  0x3E0
#define APIC_SVR_ENABLE     0x100
#define APIC_LVT_MASKED     0x10000
#define APIC_LVT_PERIODIC   0x20000
/* ICR 低 32 位的投递模式在 **bit 8..10**（Intel SDM Vol.3 10.6.1，
 * 表 10-12：000 Fixed / 010 SMI / 100 NMI / 101 INIT / 111 Start-Up）。
 *
 * 这里曾经写成 0x20000/0x40000/0x50000/0x60000 —— 整整左移了 8 位，
 * 也就是把 **LVT 的位号**（bit 16=mask、bit 17=periodic）套到了 ICR 上。
 * 后果极隐蔽：ICR 的 bit 16/17 在 xAPIC 下是保留位、必须为 0，于是写进去
 * 的 0x5C000 落到硬件眼里就是「投递模式=Fixed、向量=0」的**普通 IPI**。
 * BSP 自以为发了 INIT-SIPI-SIPI，实际发的是两个向量 0/8 的普通中断，
 * AP 从头到尾停在复位后的 HLT 上 —— 不报错、不 panic，
 * MADT 说 2 个 CPU，最后打印 "[smp] 1 CPUs online"。 */
#define APIC_DELIV_FIXED    (0 << 8)
#define APIC_DELIV_SMI      (2 << 8)     /* 0x200 */
#define APIC_DELIV_NMI      (4 << 8)     /* 0x400 */
#define APIC_DELIV_INIT     (5 << 8)     /* 0x500 */
#define APIC_DELIV_STARTUP  (6 << 8)     /* 0x600 */
#define APIC_ICR_BUSY       BIT(12)
#define APIC_LEVEL_ASSERT   BIT(14)
#define APIC_LEVEL_DEASSERT (0 << 14)
/* ICR.bit15 = trigger mode（0=边沿, 1=电平）。
 * Intel SDM：**INIT 必须按电平触发**，而且必须成对发 assert + deassert；
 * 只发一次 assert（旧实现）不保证 AP 进入 wait-for-SIPI 状态。 */
#define APIC_TRIGGER_LEVEL  BIT(15)
#define APIC_DEST_SELF      BIT(18)
#define APIC_DEST_ALL       BIT(19)
#define APIC_DEST_ALL_BUT   BIT(19)   /* shorthand: 0b10 = all but self */

/* IOAPIC */
#define IOAPIC_REGSEL   0x00
#define IOAPIO_WIN      0x10
#define IOAPIC_REG_ID   0x00
#define IOAPIC_REG_VER  0x01
#define IOAPIC_REG_ARB  0x02
#define IOAPIC_REG_REDTBL 0x10
#define IOAPIC_IRQ_MASKED BIT(16)
#define IOAPIC_IRQ_LEVEL  BIT(15)
#define IOAPIC_IRQ_LOW    BIT(13)

/* ------------------------------------------------------------- 中断向量 */
#define IRQ0_VECTOR    0x20
#define IRQ_SPURIOUS   0xFF
#define IPI_RESCHED    0xF0
#define IPI_CALL       0xF1
#define IPI_TLB_SHOOT  0xF2
#define LVT_TIMER_VEC  0xE0

/* --------------------------------------------------------------- 串口 */
#define COM1_BASE      0x3F8
#define COM2_BASE      0x2F8

/* ----------------------------------------------------------------- TSS */
typedef struct PACKED tss_entry {
    u32 _res0;
    u64 rsp0;
    u64 rsp1;
    u64 rsp2;
    u64 _res1;
    u64 ist[7];
    u32 _res2;
    u32 _res3;
    u16 iopb_offset;
} tss_entry;

typedef struct PACKED tss_descriptor {
    u16 limit_lo;
    u16 base_lo;
    u8  base_mid;
    u8  type;        /* 0x89 = 64-bit TSS available */
    u8  granularity;
    u8  base_hi;
    u32 base_upper;
    u32 _res;
} tss_descriptor;

/* ------------------------------------------------------------ 通用寄存器上下文 */
typedef struct regs {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 int_no, err_code;
    u64 rip, cs, rflags, rsp, ss;
} PACKED regs;

/* ---------------------------------------------------------------- CPU 内联 */
static inline void outb(u16 port, u8 v)   { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(port)); }
static inline void outw(u16 port, u16 v)  { __asm__ volatile("outw %0, %1" :: "a"(v), "Nd"(port)); }
static inline void outd(u16 port, u32 v)  { __asm__ volatile("outl %0, %1" :: "a"(v), "Nd"(port)); }
static inline u8   inb(u16 port)          { u8 v;  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u16  inw(u16 port)          { u16 v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u32  ind(u16 port)          { u32 v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline void io_wait(void)          { outb(0x80, 0); }

static inline void cli(void) { __asm__ volatile("cli"); }
static inline void sti(void) { __asm__ volatile("sti"); }
static inline void hlt(void) { __asm__ volatile("hlt"); }
static inline u64  read_rflags(void) { u64 f; __asm__ volatile("pushfq; popq %0" : "=r"(f)); return f; }
static inline u64  read_cr3(void)    { u64 v; __asm__ volatile("movq %%cr3, %0" : "=r"(v)); return v; }
static inline void write_cr3(u64 v)  { __asm__ volatile("movq %0, %%cr3" :: "r"(v) : "memory"); }
static inline u64  read_cr2(void)    { u64 v; __asm__ volatile("movq %%cr2, %0" : "=r"(v)); return v; }
static inline void invlpg(vaddr_t a) { __asm__ volatile("invlpg (%0)" :: "r"(a) : "memory"); }

static inline void wrmsr(u32 msr, u64 v)
{
    __asm__ volatile("wrmsr" :: "a"((u32)v), "d"((u32)(v >> 32)), "c"(msr));
}
static inline u64 rdmsr(u32 msr)
{
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}
static inline u64 rdtsc(void)
{
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}
static inline u64 rdtscp(void)
{
    u32 lo, hi;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi) :: "ecx");
    return ((u64)hi << 32) | lo;
}

static inline void cpuid(u32 leaf, u32 sub, u32 *a, u32 *b, u32 *c, u32 *d)
{
    __asm__ volatile("cpuid"
                     : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(sub));
}
static inline u32 cpu_id(void)
{
    u32 a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    return (b >> 24) & 0xFF;
}
static inline u64 read_gs_base(void) { return rdmsr(MSR_GS_BASE); }
static inline void write_gs_base(u64 v) { wrmsr(MSR_GS_BASE, v); }

/* HHDM 换算 */
#define PHYS_TO_VIRT(p) ((void *)(REYNUX_HHDM_BASE + (u64)(p)))
#define VIRT_TO_PHYS(v) ((paddr_t)((u64)(v) - REYNUX_HHDM_BASE))
