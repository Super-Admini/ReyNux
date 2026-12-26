/*
 * ReyNux Kernel — ACPI 最小解析（RSDP → XSDT → MADT/FADT）
 *
 * 仅取 CPU 拓扑（MADT LAPIC 条目）与 IOAPIC 基址；PM timer 暂用粗校准。
 */
#include "reynux/kernel.h"

#define ACPI_RSDP_SIG "RSD PTR "
#define ACPI_MADT_SIG "APIC"
#define ACPI_FADT_SIG "FACP"

typedef struct PACKED acpi_table_hdr {
    char signature[4];
    u32  length;
    u8   revision;
    u8   checksum;
    char oem_id[6];
    char oem_table_id[8];
    u32  oem_revision;
    u32  creator_id;
    u32  creator_revision;
} acpi_table_hdr;

typedef struct PACKED acpi_madt {
    acpi_table_hdr hdr;
    u32 lapic_addr;
    u32 flags;
} PACKED acpi_madt;

typedef struct PACKED madt_entry_hdr {
    u8 type;
    u8 length;
} madt_entry_hdr;

typedef struct PACKED madt_lapic {
    madt_entry_hdr hdr;
    u8 acpi_proc_id;
    u8 apic_id;
    u32 flags;          /* bit0 = enabled */
} madt_lapic;

typedef struct PACKED madt_ioapic {
    madt_entry_hdr hdr;
    u8 id;
    u8 reserved;
    u32 addr;
    u32 gsi_base;
} madt_ioapic;

/* MADT type 9（x2APIC）：32 位 APIC ID。
 * 大核数机器（>255 个逻辑处理器）的固件只会给 type 9，完全没有 type 0；
 * 只认 type 0 的实现会把这类机器当成"0 个 CPU"，然后走单核兜底 ——
 * 现象是明明插着几百个核，内核只跑一个，而且没有任何报错。
 * 本内核的 IPI 路径仍是 xAPIC（目标 ID 8 位），所以这里只做到"把拓扑读全、
 * 并把超出 xAPIC 寻址范围的 ID 明确报出来"，不静默当成 0。 */
typedef struct PACKED madt_x2apic {
    madt_entry_hdr hdr;
    u16 reserved;
    u32 x2apic_id;
    u32 flags;              /* bit0 = enabled */
    u32 acpi_proc_id;
} madt_x2apic;

static paddr_t rsdp_phys;
static u8 *rsdp;
static acpi_table_hdr *xsdt;
static acpi_madt *madt;
static acpi_table_hdr *fadt;

static u32 n_cpus_acpi;
static u32 n_cpus_dropped;      /* 因 MAX_CPUS 上限被丢弃的 CPU 数 */
static u32 max_apic_id_acpi;
static u32 cpu_apic_ids[MAX_CPUS];
static u64 ioapic_addr_acpi;
static u32 ioapic_gsi_base_acpi;

static void acpi_add_cpu(u32 apic_id)
{
    if (apic_id > max_apic_id_acpi) max_apic_id_acpi = apic_id;
    if (n_cpus_acpi >= MAX_CPUS) { n_cpus_dropped++; return; }
    cpu_apic_ids[n_cpus_acpi++] = apic_id;
}

static int valid_checksum(const void *p, u32 len)
{
    const u8 *b = p;
    u8 s = 0;
    for (u32 i = 0; i < len; i++) s += b[i];
    return s == 0;
}

static acpi_table_hdr *find_table(const char *sig)
{
    if (!xsdt) return NULL;
    /* length 由固件给出：小于头长时下面的减法会下溢成约 5 亿条目，
     * entries[i] 越界取任意 64 位当物理地址再 memcmp → 开机 #PF。 */
    if (xsdt->length < sizeof(*xsdt)) return NULL;
    u32 n = (xsdt->length - sizeof(*xsdt)) / 8;
    u64 *entries = (u64 *)((u8 *)xsdt + sizeof(*xsdt));
    for (u32 i = 0; i < n; i++) {
        acpi_table_hdr *t = (acpi_table_hdr *)PHYS_TO_VIRT(entries[i]);
        if (memcmp(t->signature, sig, 4) == 0) return t;
    }
    return NULL;
}

void acpi_init(paddr_t rsdp_p)
{
    rsdp_phys = rsdp_p;
    if (!rsdp_p) {
        /* 0xE0000-0xFFFFF 兜底扫描（loader 通常已填） */
        for (u64 a = 0xE0000; a < 0x100000; a += 16) {
            const char *p = (const char *)PHYS_TO_VIRT(a);
            if (memcmp(p, ACPI_RSDP_SIG, 8) == 0) {
                rsdp_p = a;
                break;
            }
        }
        if (!rsdp_p) {
            klog(7,"[acpi] RSDP not found\n");
            return;
        }
        rsdp_phys = rsdp_p;
    }
    rsdp = PHYS_TO_VIRT(rsdp_p);
    if (memcmp(rsdp, ACPI_RSDP_SIG, 8) != 0) {
        klog(7,"[acpi] bad RSDP signature\n");
        return;
    }

    u64 xsdt_addr = *(u64 *)(rsdp + 0x18);
    u32 rsdt_addr = *(u32 *)(rsdp + 0x10);
    if (xsdt_addr) {
        xsdt = (acpi_table_hdr *)PHYS_TO_VIRT(xsdt_addr);
    } else if (rsdt_addr) {
        /* RSDT（ACPI 1.0）暂不支持。原实现在这里按 length 分配临时数组
         * 并逐项拷贝，却从不使用也从不释放：length 畸形时 n 会下溢，
         * kmalloc 失败后 tmp[i] 直接 NULL 写。不如直接跳过。 */
        xsdt = NULL;
    }

    if (xsdt) {
        madt = (acpi_madt *)find_table(ACPI_MADT_SIG);
        fadt = find_table(ACPI_FADT_SIG);
    }

    if (madt) {
        madt_entry_hdr *e = (madt_entry_hdr *)((u8 *)madt + sizeof(*madt));
        u8 *end = (u8 *)madt + madt->hdr.length;
        if ((u8 *)e > end) end = (u8 *)e;   /* length 短于头：不解析任何条目 */
        /* 每个条目都要完整落在表内；各 type 再按自己的结构长度把关，
         * 否则畸形 e->length 会让固定结构的字段读越过表尾。 */
        while ((u8 *)e + sizeof(*e) <= end && e->length >= sizeof(*e) &&
               (u8 *)e + e->length <= end) {
            if (e->type == 0 && e->length >= sizeof(madt_lapic)) {
                madt_lapic *l = (madt_lapic *)e;
                if (l->flags & 1) acpi_add_cpu(l->apic_id);
            } else if (e->type == 9 && e->length >= sizeof(madt_x2apic)) {
                madt_x2apic *x = (madt_x2apic *)e;
                if (x->flags & 1) acpi_add_cpu(x->x2apic_id);
            } else if (e->type == 1 && e->length >= sizeof(madt_ioapic)) {
                madt_ioapic *io = (madt_ioapic *)e;
                ioapic_addr_acpi = io->addr;
                ioapic_gsi_base_acpi = io->gsi_base;
            } else if (e->type == 5 && e->length >= 12) {
                u64 a = *(u64 *)((u8 *)e + 4);
                /* 简化：暂不覆盖 */
                (void)a;
            }
            e = (madt_entry_hdr *)((u8 *)e + e->length);
        }
        klog(7,"[acpi] MADT: %u CPUs, IOAPIC @ %p\n", n_cpus_acpi, ioapic_addr_acpi);
        if (n_cpus_dropped)
            klog(7,"[acpi] %u more CPUs not registered (MAX_CPUS=%u limit)\n",
                    n_cpus_dropped, (u32)MAX_CPUS);
        if (max_apic_id_acpi > MAX_APIC_ID)
            klog(7,"[acpi] warning: max APIC ID = %u is beyond the 8-bit xAPIC range"
                    " (%u and above); those CPUs cannot be started with xAPIC and need x2APIC\n",
                    max_apic_id_acpi, (u32)MAX_APIC_ID + 1);
    }
    if (!n_cpus_acpi) {
        /* 兜底：单 CPU */
        cpu_apic_ids[0] = 0;
        n_cpus_acpi = 1;
    }
    (void)valid_checksum;
}

u32 acpi_cpu_count(void) { return n_cpus_acpi; }

int acpi_next_cpu(u32 idx, u32 *apic_id)
{
    if (idx >= n_cpus_acpi) return -1;
    *apic_id = cpu_apic_ids[idx];
    return 0;
}

u64 acpi_ioapic_addr(void)    { return ioapic_addr_acpi; }
u32 acpi_ioapic_gsi_base(void) { return ioapic_gsi_base_acpi; }
paddr_t acpi_rsdp_phys(void)  { return rsdp_phys; }

/* ============================================================ 关机 / 重启
 *
 * 为什么这两件事只能落在 ACPI 里：x86 上**没有一条"关机"指令**。唯一可
 * 移植的做法是往 ACPI 的 PM1 控制寄存器写 SLP_EN 位让固件去断电；重启
 * 则是 FADT 的 RESET_REG（ACPI 2.0+）或 8042 键盘控制器的复位命令。
 *
 * 每一步都会出现"写下去了但机器没动"的情况（固件不认、端口不对），所以
 * 它们是**依次尝试**，而不是 if/else 只走一条 —— 这是这类代码唯一能容忍
 * 的写法。全部失败才停住 CPU，至少让用户看见日志。
 */
typedef struct PACKED acpi_gas {
    u8  space;          /* 0 = 系统内存, 1 = 系统 IO */
    u8  bit_width;
    u8  bit_offset;
    u8  access;
    u64 addr;
} acpi_gas;

void acpi_reboot(void)
{
    if (fadt && fadt->length >= 129) {
        u8 *f = (u8 *)fadt;
        u32 flags = *(u32 *)(f + 112);          /* FADT.FLAGS */
        acpi_gas *rr = (acpi_gas *)(f + 116);   /* FADT.RESET_REG */
        u8 rv = f[128];                         /* FADT.RESET_VALUE */
        if ((flags & (1u << 10)) && rr->addr) { /* bit10 = RESET_REG_SUP */
            if (rr->space == 1) {
                if (rr->bit_width == 16) outw((u16)rr->addr, rv);
                else if (rr->bit_width == 32) outd((u16)rr->addr, rv);
                else outb((u16)rr->addr, rv);
            } else {
                *(volatile u8 *)PHYS_TO_VIRT(rr->addr) = rv;
            }
            for (volatile int i = 0; i < 1000000; i++) {}
            klog(7, "[acpi] reboot: RESET_REG written (firmware kept running)\n");
        }
    }
    /* 8042 键盘控制器 0xFE = 拉低 RESET#。从 8042 时代一直活到今天，
     * 在没有 ACPI 的机器上是唯一的路子。 */
    for (int i = 0; i < 100; i++) {
        while (inb(0x64) & 0x02) {}
        outb(0x64, 0xFE);
        for (volatile int j = 0; j < 100000; j++) {}
    }
    klog(7, "[acpi] reboot: 8042 reset had no effect; halting\n");
    halt_cpu("acpi_reboot");
}

void acpi_poweroff(void)
{
    if (fadt && fadt->length >= 68) {
        u32 pm1a = *(u32 *)((u8 *)fadt + 64);   /* PM1a_CNT_BLK */
        if (pm1a) {
            /* SLP_TYP 的官方来源是 DSDT 里的 \_S5 包；解析 AML 太重，
             * 而实测 QEMU / Bochs / VMware / VirtualBox 用的都是 5，其次 0。
             * 两个都试 —— 写错值只会被固件忽略，不会有副作用。 */
            const u32 slp_en = 1u << 13;        /* PM1_CNT.SLP_EN */
            const u32 types[2] = { 5, 0 };
            for (int i = 0; i < 2; i++) {
                outw((u16)pm1a, (u16)((types[i] << 10) | slp_en));
                for (volatile int j = 0; j < 1000000; j++) {}
            }
            klog(7, "[acpi] poweroff: PM1a_CNT @ %#x had no effect\n", pm1a);
        }
    }
    /* 常见虚拟机 / 固件的固定端口（ACPI 不可用时兜底）。 */
    outw(0x604,  0x2000);       /* QEMU（ACPI PM1a）*/
    outw(0xB004, 0x2000);       /* 旧 QEMU / Bochs */
    outw(0x4004, 0x2000);       /* VirtualBox */
    for (volatile int i = 0; i < 1000000; i++) {}
    klog(7, "[acpi] poweroff: firmware did not power off; halting\n");
    halt_cpu("acpi_poweroff");
}
