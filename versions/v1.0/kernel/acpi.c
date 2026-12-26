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
        /* RSDT（32位）：把条目当成 32 位地址读到一个临时数组 */
        acpi_table_hdr *rsdt = (acpi_table_hdr *)PHYS_TO_VIRT(rsdt_addr);
        u32 n = (rsdt->length - sizeof(*rsdt)) / 4;
        u64 *tmp = kmalloc(n * sizeof(u64));
        u32 *entries = (u32 *)((u8 *)rsdt + sizeof(*rsdt));
        for (u32 i = 0; i < n; i++) tmp[i] = entries[i];
        /* 简化：构造一个临时 XSDT 风格头指向这些条目 */
        (void)tmp; (void)n;
        xsdt = NULL;   /* 简化：仅 ACPI 2.0+ 路径；BIOS 老机器走 RSDT 时跳过 */
    }

    if (xsdt) {
        madt = (acpi_madt *)find_table(ACPI_MADT_SIG);
        fadt = find_table(ACPI_FADT_SIG);
    }

    if (madt) {
        madt_entry_hdr *e = (madt_entry_hdr *)((u8 *)madt + sizeof(*madt));
        u8 *end = (u8 *)madt + madt->hdr.length;
        while ((u8 *)e < end) {
            if (e->length == 0) break;
            if (e->type == 0) {       /* LAPIC（8 位 APIC ID）*/
                madt_lapic *l = (madt_lapic *)e;
                if (l->flags & 1) acpi_add_cpu(l->apic_id);
            } else if (e->type == 9) { /* x2APIC（32 位 APIC ID）*/
                madt_x2apic *x = (madt_x2apic *)e;
                if (x->flags & 1) acpi_add_cpu(x->x2apic_id);
            } else if (e->type == 1) { /* IOAPIC */
                madt_ioapic *io = (madt_ioapic *)e;
                ioapic_addr_acpi = io->addr;
                ioapic_gsi_base_acpi = io->gsi_base;
            } else if (e->type == 5) { /* LAPIC addr override */
                u64 a = *(u64 *)((u8 *)e + 4);
                /* 简化：暂不覆盖 */
                (void)a;
            }
            e = (madt_entry_hdr *)((u8 *)e + e->length);
        }
        klog(7,"[acpi] MADT: %u CPUs, IOAPIC @ %p\n", n_cpus_acpi, ioapic_addr_acpi);
        if (n_cpus_dropped)
            klog(7,"[acpi] 另有 %u 个 CPU 因 MAX_CPUS=%u 上限未登记\n",
                    n_cpus_dropped, (u32)MAX_CPUS);
        if (max_apic_id_acpi > MAX_APIC_ID)
            klog(7,"[acpi] 警告：最大 APIC ID = %u 超出 xAPIC 的 8 位寻址范围"
                    "（%u 以上），这些 CPU 无法用 xAPIC 启动，需要 x2APIC\n",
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
