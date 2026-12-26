/*
 * ReyNux Kernel — 中断子系统：GDT/IDT/TSS 装配 + 异常/IRQ 分发
 */
#include "reynux/kernel.h"
/* 只为了 net_tick()。网络栈不能通过 kernel.h 暴露（net.h 依赖的类型
 * 比 kernel.h 更"上层"，反向包含会形成环），所以单独包含。 */
#include "reynux/net.h"

/* per-CPU 数据（GS 基址指向 cpu_table[idx]） */
cpu cpu_table[MAX_CPUS] __attribute__((aligned(64)));
u32 n_cpus_online = 1;

/* GDT：null + kcode64 + kdata + ucode64 + udata + 每 CPU TSS 槽 */
static u64 gdt[3 + 2 + 2 * MAX_CPUS] __attribute__((aligned(16)));

/* 选择子必须和下面 gdt[] 的下标一一对应。load_gdt_for_cpu 里 ltr 用
 * 0x28 + idx*0x10 寻址 TSS 槽（= 下标 5），也依赖这个顺序。
 * 一旦有人重排 gdt[] 而忘了改 SEL_*，iretq 装 CS 时会拿错描述符 ——
 * 症状是用户态首次进入就 #GP，错误码是选择子索引，很难反推。 */
STATIC_ASSERT((SEL_KCODE >> 3) == 1, "kcode must be gdt[1]");
STATIC_ASSERT((SEL_KDATA >> 3) == 2, "kdata must be gdt[2]");
STATIC_ASSERT((SEL_UCODE >> 3) == 3, "ucode must be gdt[3]");
STATIC_ASSERT((SEL_UDATA >> 3) == 4, "udata must be gdt[4]");

static u64 idt[256 * 2] __attribute__((aligned(16)));   /* 每项 16 字节 = 2×u64 */
extern u64 isr_table[256];

/* ---------------------------------------------------- SMEP/SMAP（批11 隔离）
 * 用户态在 CPL3 是既定事实（GDT ucode/udata + iretq 返回），但此前 CPU 级
 * 的两道护栏一直没开：
 *   SMEP —— CPL3 执行内核页（比如 SYS_THREAD_CREATE 传内核地址当入口）
 *           直接 #PF，不再依赖页表 U 位"碰巧"设对。
 *   SMAP —— 内核代码直接解引用用户指针直接 #PF。逼所有内核访问用户内存
 *           都走 stac/clac 包裹的 copy_*_user，堵住"忘了校验的裸指针"。
 * 两者都必须按 CPUID 逐位探测：在不支持的 CPU 上直接写 CR4 会 #GP，
 * stac/clac 指令本身也会 #UD（x86_64.h 的运行时分支以 g_cpu_smap_active 为准）。
 * EFER 是 per-CPU 的，CR4 同样是 —— 所以放在 interrupts_init_ap 里，
 * BSP/AP 各自装配一遍，重复置位幂等。 */
u8 g_cpu_smap_active;

static void cpu_isolation_enable(void)
{
    u32 max_leaf, a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(max_leaf), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
    if (max_leaf < 7) return;                 /* 连结构化扩展叶子都没有 */
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));

    /* CR4 读写必须用 64 位寄存器（long mode 下 CR 访问指令要求 REX.W，
     * zig 的集成汇编器对 32 位形式的编码直接拒绝）。 */
    u64 cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    u8 smep = (u8)((b >> 7)  & 1);            /* CPUID.7.EBX.SMEP */
    u8 smap = (u8)((b >> 20) & 1);            /* CPUID.7.EBX.SMAP */
    if (smep) cr4 |= CR4_SMEP;
    if (smap) { cr4 |= CR4_SMAP; g_cpu_smap_active = 1; }
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");

    kprintf("[cpu] isolation: smep=%u smap=%u\n", smep, smap);
}
/* idt.asm 里的 syscall 入口：make_syscall_gate 与 setup_syscall_msrs 都要用，
   必须在文件作用域声明（放在单个函数里另一个函数看不到）。 */
extern void syscall_entry(void);

/* IRQ 处理器表 */
#define IRQ_MAX 64
typedef struct irq_handler {
    void (*fn)(void *);
    void *arg;
} irq_handler;
static irq_handler irq_handlers[IRQ_MAX];

void irq_register(u32 irq, void (*fn)(void *), void *arg)
{
    if (irq >= IRQ_MAX) return;
    irq_handlers[irq].fn = fn;
    irq_handlers[irq].arg = arg;
}

void irq_unregister(u32 irq)
{
    if (irq >= IRQ_MAX) return;
    irq_handlers[irq].fn = NULL;
}

/* --------------------------------------------------------------- GDT/IDT */
static void make_gate(u64 *e, u64 addr, u16 sel, u8 ist, u8 flags)
{
    e[0] = (addr & 0xFFFF)
         | ((u64)sel << 16)
         | ((u64)(ist & 7) << 32)
         | ((u64)flags << 40)
         | ((addr & 0xFFFF0000) << 32);
    e[1] = (addr >> 32) & 0xFFFFFFFF;
}

static void gdt_set_tss(u8 *desc, u64 base, u64 limit)
{
    desc[0]  = limit & 0xFF;
    desc[1]  = (limit >> 8) & 0xFF;
    desc[2]  = base & 0xFF;
    desc[3]  = (base >> 8) & 0xFF;
    desc[4]  = (base >> 16) & 0xFF;
    desc[5]  = 0x89;            /* present | 64-bit TSS available */
    desc[6]  = ((limit >> 16) & 0x0F) | 0x40;
    desc[7]  = (base >> 24) & 0xFF;
    desc[8]  = (base >> 32) & 0xFF;
    desc[9]  = (base >> 40) & 0xFF;
    desc[10] = (base >> 48) & 0xFF;
    desc[11] = (base >> 56) & 0xFF;
    desc[12] = 0;
    desc[13] = 0;
    desc[14] = 0;
    desc[15] = 0;
}

static void load_gdt_for_cpu(u32 idx)
{
    /* TSS 描述符：槽位 5 + idx（每槽 2 个 u64 = 16B）*/
    u8 *tss_desc = (u8 *)&gdt[5 + 2 * idx];
    u64 base = (u64)&cpu_table[idx].tss;
    gdt_set_tss(tss_desc, base, sizeof(tss_entry) - 1);

    struct __attribute__((packed)) { u16 lim; u64 base; } gdtr;
    gdtr.lim = sizeof(gdt) - 1;
    gdtr.base = (u64)gdt;
    __asm__ volatile("lgdt %0" :: "m"(gdtr));

    __asm__ volatile("ltr %0" :: "r"((u16)(0x28 + idx * 0x10)));

    /* ------------------------------------------------------------------
     * 重建 GS。
     *
     * 整个内核的 this_cpu() 都是 `movq %gs:0`，也就是完全依赖 GS.base。
     * 这里有两个坑，顺序反了就废：
     *
     *  1) **不要**用空选择子给 GS「只是装载一下」：64 位模式下给 FS/GS 装
     *     空选择子会把 hidden base 清 0（不像 32 位保护模式那样"不加载"）。
     *     一旦清 0，this_cpu() 就去读 0 号地址，而 spin_lock() 里有一句
     *     `l->owner_cpu = this_cpu()->idx`——于是内核会在**第一次拿到自旋锁
     *     时**无声挂死（无异常、无输出，因为 panic() 自己也要拿锁）。
     *     本机就是这么挂的。
     *  2) 装非空选择子同样会把 base 覆盖成描述符里的值（长模式下是 0）。
     *     所以必须先装选择子，**再**写 MSR_GS_BASE，顺序不能颠倒。
     * ------------------------------------------------------------------ */
    __asm__ volatile("mov $0x10, %%ax; mov %%ax, %%gs" ::: "rax");
    write_gs_base((u64)&cpu_table[idx]);

    /* 记下换 GDT 之后 CS 的实际值。判据见 kernel.h 的 cpu.cs 与 smp.asm 的
     * 文件头：boot loader 用自己 GDT 的哪个选择子进长模式，必须与内核 GDT
     * 中同槽位的语义一致，否则 AP 会在第一次 iretq 时 #GP err=0x18。
     * 这里只取事实，不做修正 —— 修正在 loader 侧（stage2/smp.asm），
     * 那才是选择子的来源。 */
    u16 cs;
    __asm__ volatile("mov %%cs, %0" : "=r"(cs));
    cpu_table[idx].cs = cs;
}

void gdt_load_bsp(void) { load_gdt_for_cpu(0); }
void gdt_load_ap(u32 idx) { load_gdt_for_cpu(idx); }

void idt_load(void)
{
    for (u32 i = 0; i < 256; i++)
        make_gate(&idt[i * 2], isr_table[i], SEL_KCODE, 0, 0x8E);
    struct __attribute__((packed)) { u16 lim; u64 base; } idtr;
    idtr.lim = sizeof(idt) - 1;
    idtr.base = (u64)idt;
    __asm__ volatile("lidt %0" :: "m"(idtr));
}

static void make_syscall_gate(void)
{
    /* syscall 向量 0x80：用专门入口（不走 IDT），但仍登记一个备用 */
    extern void syscall_entry(void);
    make_gate(&idt[0x80 * 2], (u64)syscall_entry, SEL_KCODE, 0, 0x8E);
}

/* ------------------------------------------------------ MSR/寄存器配置 */
static void setup_syscall_msrs(void)
{
    /* STAR 的两个半区**不能写反**：
     *   SYSCALL 取 [47:32] 当内核 CS（进入后 CS = STAR[47:32]，
     *           SS = STAR[47:32]+8）；
     *   SYSRET  取 [63:48] 当用户 CS 基址（CS = base+16，SS = base+8）。
     * 本机原来写成 ((SEL_UCODE<<32) | (SEL_KCODE<<48))，正好对调：syscall
     * 一进去 CS 就变成 0x18（用户代码段），随后任何异常取到的"当前 CS"都是
     * 用户选择子，ring 判定与 swapgs 全部跟着错。
     *
     * 本内核**不用 SYSRET**（返回统一走 iretq，见 idt.asm:syscall_entry），
     * 原因是我们 GDT 的顺序是 kcode/kdata/ucode/udata，SYSRET 要求的
     * 「user_data = base+8、user_code = base+16」在这个排布下无解。
     * 所以 [63:48] 只填一个形式上合理的值，不影响行为。 */
    u64 star = ((u64)SEL_UCODE << 48) | ((u64)SEL_KCODE << 32);
    wrmsr(MSR_STAR, star);
    wrmsr(MSR_LSTAR, (u64)syscall_entry);
    /* FMASK：屏蔽 IF（bit 9）使 syscall 进入后中断关闭，TF（bit 8）同理。
     * 必须屏蔽 IF：syscall 入口在切到内核栈、建好完整帧之前有一小段窗口，
     * 这时被打断会让异常帧压在一个还没有 frame 的栈上。 */
    wrmsr(MSR_FMASK, (1u << 9) | (1u << 8));   /* IF | TF */
    /* EFER：SCE | LME | NXE */
    u64 efer = rdmsr(EFER_MSR);
    wrmsr(EFER_MSR, efer | EFER_SCE | EFER_NXE);
}

/* ------------------------------------------------------- 传统 8259 PIC */
/*
 * 这个内核完全走 LAPIC + IOAPIC，任何地方都不用 8259。但 8259 在复位后是
 * **活着的**：IMR=0（全部放行），而且 IRQ0..7 默认映射到**向量 0x08..0x0F**
 * —— 正好压在 CPU 异常 #DF/#TS/#NP/#SS/#GP/#PF/#SPX/#MF 上面。
 *
 * 致命之处在于外部中断**不带 error code**，而 0x08 的桩是按"带 error code"
 * 生成的（ISR_ERR 不再补压 0）。于是整个中断帧错位一格：读出来的 rip 是
 * 选择子、err_code 是 rip，看起来像一堆乱码崩溃：
 *
 *     #DF rip=0x00000000001b err=400000 int=8 cs=202 ss=895
 *
 * 本机就是这个现象：arch_enter_user 的 iretq 刚把用户态 RFLAGS.IF 置 1，
 * 从开机就一直挂着的 PIT(IRQ0) 立刻以向量 8 投递，于是首次进用户态就"报
 * 双重故障"。排查时极易被 rip=0x1b 误导成选择子/iretq 的问题。
 *
 * 结论：必须在**任何 sti 之前**把 PIC 整个关掉。顺手重映射到 0x20/0x28，
 * 免得将来有人只解屏蔽某一个 IRQ 时又撞上异常向量。
 */
#define PIC1_CMD   0x20
#define PIC1_DATA  0x21
#define PIC2_CMD   0xA0
#define PIC2_DATA  0xA1

static void pic_disable(void)
{
    outb(PIC1_CMD, 0x11); io_wait();      /* ICW1: 初始化 + 需要 ICW4 */
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, 0x20); io_wait();     /* ICW2: 主片向量基址 0x20 */
    outb(PIC2_DATA, 0x28); io_wait();     /* ICW2: 从片向量基址 0x28 */
    outb(PIC1_DATA, 0x04); io_wait();     /* ICW3: 从片挂在主片 IRQ2 */
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait();     /* ICW4: 8086/88 模式 */
    outb(PIC2_DATA, 0x01); io_wait();
    outb(PIC1_DATA, 0xFF);                /* 全部屏蔽：只用 IOAPIC */
    outb(PIC2_DATA, 0xFF);
}

void interrupts_init(void)
{
    pic_disable();

    /* GDT 内容（静态部分）*/
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFF;   /* 0x08 kcode64 */
    gdt[2] = 0x00CF92000000FFFF;   /* 0x10 kdata   */
    gdt[3] = 0x00AFFA000000FFFF;   /* 0x18 ucode64 DPL3 */
    gdt[4] = 0x00CFF2000000FFFF;   /* 0x20 udata   DPL3 */
    /* TSS 槽在 load_gdt_for_cpu 时填充 */

    interrupts_init_ap(0);

    klog(7,"[intr] GDT/IDT ready, syscall enabled\n");
}

/*
 * interrupts_init_ap —— **每 CPU** 的中断/段/系统调用寄存器装配。
 *
 * 为什么必须独立成一个函数并由每个 AP 调用：
 *
 *   下面这几件事**全部是 per-CPU 的硬件状态**，BSP 做过不等于 AP 做过：
 *     - GDT/TSS：每个 CPU 要 ltr 自己的 TSS（rsp0 只在被调度时才更新，
 *       但 TSS 描述符基址必须指向 cpu_table[idx].tss）
 *     - IDTR：IDT 表本身是全局共享的，但 IDTR 是每个 CPU 各自装入
 *     - MSR STAR/LSTAR/FMASK：syscall 指令的入口地址与屏蔽位
 *     - **EFER.NXE(bit 11)**：这一条是隐藏最深、后果最直接的
 *
 *   EFER 是 per-CPU 寄存器，而 **INIT 会把它清成复位值**。BSP 由
 *   bootloader/kentry 保留、再由本文件的 setup_syscall_msrs() 打开 NXE；
 *   AP 只走蹦床（smp.asm）那条路，那里只置了 LME。
 *   于是 AP 的 EFER.NXE == 0，而在 NXE=0 时 **页表项 bit 63（XD/NX）是保留位**：
 *   只要访问任何一张带 PTE_NOEXEC 的页，就得到
 *       #PF err=0b1011（P|W|RSVD）
 *   本机现象：MADT 报 2 个 CPU、AP 也真的起来了（0xCAFEBABE 已置位），
 *   然后在 lapic_enable() 写 APIC_REG_SVR 时挂掉 —— 因为
 *       vmm_map_mmio() 给 LAPIC 页设了 PTE_NOEXEC，
 *   而那是 AP 撞上的第一张 NX 页。故障地址 0xffff8000fee000f0、
 *   rip=lapic_enable+0xb、err=b，三个线索合起来才能定位。
 *
 *   少了 STAR/LSTAR/FMASK 的后果更晚才爆：用户线程一旦被调度到 AP 上，
 *   syscall 要么跳进空的 LSTAR（0）要么读到脏 STAR，当场 #GP/#UD，
 *   而现象是"某种负载下偶发崩溃"，极难查。
 */
void interrupts_init_ap(u32 idx)
{
    load_gdt_for_cpu(idx);
    /* 内核段。注意 x86 没有「立即数 → 段寄存器」的编码，必须经通用寄存器中转。
     * 这里**故意不动 GS**：GS 的选择子与 base 由 load_gdt_for_cpu() 负责
     * （先装选择子、再写 MSR_GS_BASE），见那里的注释。 */
    __asm__ volatile("mov $0x10, %%ax; mov %%ax, %%ds; mov %%ax, %%es; "
                     "mov %%ax, %%ss; mov %%ax, %%fs" ::: "rax");

    idt_load();
    /* idt_load() 会把 256 个门全部重写成 isr_table[i]，**包括 0x80** ——
     * 所以 make_syscall_gate() 必须在它之后调用，否则 int 0x80 的备用入口
     * 会被普通的 isr_table[0x80] 覆盖掉。BSP 原来的顺序恰好是对的，
     * 改成每 CPU 装配后要保住这个顺序。 */
    make_syscall_gate();
    setup_syscall_msrs();
    cpu_isolation_enable();     /* per-CPU CR4：SMEP/SMAP（批11 隔离） */

    /* x87 复位到默认状态。kentry 给 BSP 做过（fninit），AP 也要做一遍，
     * 否则编译出的 x87 指令在 AP 上遇到的是复位后的未初始化状态。 */
    __asm__ volatile("fninit");
}

/* ------------------------------------------------------------- 异常名 */
static const char *exc_name(u32 n)
{
    switch (n) {
    case 0:  return "DE"; case 1:  return "DB"; case 2:  return "NMI"; case 3:  return "BP";
    case 4:  return "OF"; case 5:  return "BR"; case 6:  return "UD"; case 7:  return "NM";
    case 8:  return "DF"; case 9:  return "TSO"; case 10: return "TS"; case 11: return "NP";
    case 12: return "SS"; case 13: return "GP"; case 14: return "PF"; case 15: return "SPX";
    case 16: return "MF"; case 17: return "AC"; case 18: return "MC"; case 19: return "XM";
    default: return "??";
    }
}

/* --------------------------------------------------------- isr_dispatch */
extern void lapic_eoi(u32 vec);
extern u32 lapic_id(void);
extern void sched_tick(u64 now_ns);

/* 异常现场：整帧 + 原始栈。
 * 只报 rip/err 时"帧被错位一格"和"真的以错误地址执行"看起来一模一样，
 * 极易误判（PIC 未屏蔽那个 bug 就伪装成了 #DF）。原始 dump 能直接看出
 * CPU 到底压了几个槽、来自 ring0 还是 ring3。 */
static void dump_frame(const char *tag, u32 v, regs *r)
{
    kprintf("\n[frame:%s] int=%u err=%x rip=%016p cs=%x ss=%x rflags=%016p rsp=%016p cr2=%016p\n",
            tag, v, r->err_code, r->rip, r->cs, r->ss, r->rflags, r->rsp,
            read_cr2());
    u64 *q = (u64 *)r;
    for (int i = 14; i < 22; i++)
        kprintf("  r+%3u = %016p%s\n", (u32)(i * 8), (void *)q[i],
                i == 15 ? "  <- int_no" : i == 16 ? "  <- err_code"
              : i == 17 ? "  <- rip" : i == 18 ? "  <- cs"
              : i == 19 ? "  <- rflags" : i == 20 ? "  <- rsp"
              : i == 21 ? "  <- ss" : "");
}

void NOINLINE isr_dispatch(regs *r)
{
    u64 v = r->int_no;

    if (v == 0x1FF) {
        /* syscall 哨兵——不应到达此处 */
        return;
    }
    if (v == 14) {
        /* 缺页 */
        u64 cr2 = read_cr2();

        /* SMAP 违规甄别（批11 隔离）：内核态（err 的 U 位=0 = CPL<3 的访问）
         * 撞上一张**已映射且权限放行**的用户页。所有合法的内核访问用户内存
         * 都在 stac/clac（AC=1）之下，AC 置位就不会有这条 fault —— 走到这里
         * 只剩"某处忘了 stac/校验的裸解引用"。若放行给 vm_handle_fault，
         * 它会答"页已在、无需处理"，iretq 重跑同一条指令 → 无限重试。
         * 按本文件既定约定：内核态缺页 = 内核 bug = 保留现场 panic。
         * 甄别只针对 P=1：P=0 是懒分配/COW 的正常入口，照常走 vm_handle_fault。
         * 写访问还要求 PTE 本身 W=1：P=1 且 W=0 的写是 COW，是合法路径。 */
        if (g_cpu_smap_active && !(r->err_code & 4)      /* 非保留位 violation */
            && cr2 < 0x0000800000000000ull) {            /* 用户区地址 */
            u64 *pte = vm_user_pte_lookup(cr2);
            if (pte && (*pte & PTE_PRESENT) && (*pte & PTE_USER)
                && (!(r->err_code & 2) || (*pte & PTE_WRITABLE))) {
                dump_frame("PF-SMAP", (u32)v, r);
                panic("SMAP violation: kernel touched user page cr2=%016p\n", cr2);
            }
        }

        int rc = vm_handle_fault(cr2, r->err_code);
        if (rc < 0) {
            /* 用户态缺页（越界/NULL 解引用）**不能 panic 整个内核** ——
             * 一个跑飞的用户程序不该带走整台机器。交给信号层改写 iretq 帧，
             * 让该进程自己走退出路径，退出码 128+SIGSEGV(=139)。
             * 只有内核态缺页才保留现场并 panic：那才是内核 bug。 */
            if (signal_user_exception(r, (u32)v)) return;
            dump_frame("PF", (u32)v, r);
            panic("page fault at %016p rip=%016p err=%x\n",
                  cr2, r->rip, r->err_code);
        }
        return;
    }
    if (v < 32) {
        /* 同上：用户态异常 → 该进程终止、退出码 128+signo，内核继续跑。
         * 保留 dump_frame/panic 只留给 ring0 异常 —— 那意味着内核自己有 bug，
         * 静默继续只会让问题在更远的地方以更难看的方式爆出来。 */
        if (signal_user_exception(r, (u32)v)) return;
        dump_frame("EXC", (u32)v, r);
        panic("#%s rip=%016p err=%x int=%u cs=%x ss=%x rflags=%016p rsp=%016p\n",
              exc_name(v), r->rip, r->err_code, v,
              r->cs, r->ss, r->rflags, r->rsp);
    }

    /* LAPIC 定时器（周期 tick）：驱动调度与定时器轮 */
    if (v == LVT_TIMER_VEC) {
        lapic_eoi(v);
        /* 串口接收轮询挂在这里：headless 下（没有键鼠注入通道）它是唯一
         * 的输入来源。放在 EOI 之后、调度之前，保证每 tick 都过一遍。 */
        console_poll_serial();
        /* 网络收包 + 协议定时（ARP 重试/TCP 重传/DHCP 超时）。
         * 放在这里而不是起一个内核线程，理由见 kernel/net/net.c 的 net_tick。
         * 位置在 sched_tick **之前**：sched_tick 会在 CPU 空闲时提前返回，
         * 而那正是纯内核镜像自检等待 DHCP/ARP 回包的时刻 ——
         * 放到它后面等于"一空闲网络就停摆"。 */
        net_tick();
        sched_tick(time_uptime_ns());
        return;
    }

    /* IRQ */
    if (v >= IRQ0_VECTOR && v < IRQ0_VECTOR + IRQ_MAX) {
        u32 irq = v - IRQ0_VECTOR;
        if (irq_handlers[irq].fn)
            irq_handlers[irq].fn(irq_handlers[irq].arg);
        lapic_eoi(v);
        /* 抢占检查（用户态 tick）*/
        if (irq == 0)
            sched_tick(time_uptime_ns());
        return;
    }

    /* IPI */
    if (v == IPI_RESCHED || v == IPI_CALL || v == IPI_TLB_SHOOT) {
        lapic_eoi(v);
        if (v == IPI_RESCHED) {
            /* 简化：标记需要重调度，返回时检查 */
            this_cpu()->timer_ticks++;   /* 唤醒后触发 */
        }
        return;
    }
    if (v == IRQ_SPURIOUS) return;

    lapic_eoi(v);
}
