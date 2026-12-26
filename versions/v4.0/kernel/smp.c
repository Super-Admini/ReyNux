/*
 * ReyNux Kernel — SMP：AP 启动
 *
 * 流程：BSP 解析 ACPI MADT → 复制蹦床到 0x8000，参数写到 0x7000
 *      → INIT-SIPI-SIPI → AP 进入 ap_entry64 → smp_ap_main。
 *
 * 规模：MADT 报多少就启多少，上限 MAX_CPUS（见 kernel.h）。
 * 串行启动（一次一个 AP，等它置上线标志再发下一个）。
 * 100 核的代价是 ~12ms/AP（INIT 后 10ms 规范等待 + 两次 SIPI），
 * 合计约 1.2s，可以接受；换来的是"一个参数块 + 一个蹦床副本"这种
 * 极简结构 —— 并行启动需要 per-AP 参数块和 APIC ID 轮转，复杂度不划算。
 */
#include "reynux/kernel.h"

extern u8 ap_trampoline[];
extern void ap_entry64(void);
extern void reynux_early_putc(char c);     /* entry.asm：无锁 COM1 单字符输出 */

/* 蹦床固定物理位置（见 include/reynux/bootinfo.h 与 kernel/arch/x86_64/smp.asm）*/
#define AP_TRAMP_PHYS   0x8000UL
#define AP_PARAM_PHYS   0x7000UL
/* 参数块字段偏移（与 smp.asm 的读法一一对应）*/
#define AP_P_PML4       0x00
#define AP_P_CPU_IDX    0x08
#define AP_P_GS_BASE    0x10
#define AP_P_ENTRY      0x18
#define AP_P_STACK_TOP  0x20

static volatile u32 ap_online_count;

/* 上线标志复用 cpu.scratch_rsp 的低 32 位（cpu+8）。
 * 这里用 volatile 直读直写而不是 atomic32：那个类型是 struct { volatile u32 v; }，
 * 和 u64 字段的类型对不上，硬转会踩别名规则；volatile 已经能保证
 * "不被缓进寄存器、每次真访存"，正是跨 CPU 握手需要的语义。 */
static inline u32  ap_online_flag(u32 i)
{
    return *(volatile u32 *)&cpu_table[i].scratch_rsp;
}
static inline void ap_online_flag_set(u32 i, u32 v)
{
    *(volatile u32 *)&cpu_table[i].scratch_rsp = v;
}

static void ap_param_write(u32 off, u64 v)
{
    *(volatile u64 *)PHYS_TO_VIRT(AP_PARAM_PHYS + off) = v;
}

void smp_init(void)
{
    u32 total = acpi_cpu_count();

    /* 先摆好 BSP 的描述（后面的失败分支也要用，不能放到循环之后）*/
    cpu_table[0].idx     = 0;
    cpu_table[0].apic_id = lapic_id();
    cpu_table[0].self    = &cpu_table[0];

    /* acpi_add_cpu() 已经按 MAX_CPUS 截断过并报过数，这里只是防御性再夹一次：
     * 万一将来有人让 acpi 返回未截断的总数，也不会越界写 cpu_table。 */
    if (total > MAX_CPUS) {
        klog(7,"[smp] CPU count %u exceeds MAX_CPUS=%u, starting only the first %u\n",
                total, (u32)MAX_CPUS, (u32)MAX_CPUS);
        total = MAX_CPUS;
    }

    if (total <= 1) {
        n_cpus_online = 1;
        klog(7,"[smp] single CPU\n");
        return;
    }

    /* 蹦床只有一份，被复用到 0x8000。串行启动保证了参数块不会打架。 */
    memcpy(PHYS_TO_VIRT(AP_TRAMP_PHYS), ap_trampoline, 4096);

    ap_online_count = 1;
    u32 started = 0, failed = 0;

    for (u32 i = 1; i < total; i++) {
        u32 apic_id;
        if (acpi_next_cpu(i, &apic_id) < 0) break;

        cpu_table[i].apic_id = apic_id;
        cpu_table[i].idx     = i;
        cpu_table[i].self    = &cpu_table[i];
        /* 上线标志必须**先清 0 再发 INIT**，否则会读到上一轮/垃圾值。 */
        ap_online_flag_set(i, 0);

        /* ------------------------------------------------------------------
         * idle 线程必须在发 INIT **之前**建好 —— 它的内核栈就是 AP 的初始栈。
         *
         * 原来这里给每个 AP 发的是 `0x80000 - i*0x2000` 这种低地址临时栈。
         * 两个问题：
         *   1) 地址会撞车。0x60000 是 bootinfo、0x8000 是蹦床、0x7000 是参数块，
         *      而 0x80000 - 16*0x2000 = 0x60000 —— 从第 17 个 AP 起就开始
         *      盖 bootinfo，100 核要一路盖到 0x4E000（连 stage2 的残留一起压）。
         *   2) AP 从此**永远**待在那个 8KB 的临时栈上：smp_ap_main 之后
         *      c->cur 就是 idle，schedule() 里 next==cur 会提前返回，
         *      根本不会有 switch_to 把它换到 idle 的正式内核栈上去。
         *      于是中断帧、kprintf、调度都在低内存的小栈上跑。
         * 直接给 idle->kstack 就没这两个问题：AP 引导线程和 AP 的 idle
         * 上下文天然是同一个栈，也不存在"错位"。
         *
         * 注意这里写的是 **HHDM 虚拟地址**：蹦床在 `mov cr3, eax` **之后**
         * 才执行 `mov rsp, [0x7020]`，此时内核页表已生效，可以直接用高半区地址。
         * ------------------------------------------------------------------ */
        thread *idle = sched_ensure_idle(i);
        if (!idle) {
            klog(7,"[smp] cpu%u: cannot create idle thread (out of memory), stopping further AP startup\n", i);
            break;
        }

        ap_param_write(AP_P_PML4, 0x90000);             /* 引导期 PML4 物理地址 */
        ap_param_write(AP_P_CPU_IDX, i);
        ap_param_write(AP_P_GS_BASE, (u64)&cpu_table[i]);
        /* 蹦床在低内存里跑，拿不到内核高半区符号，跳转目标只能运行期填 */
        ap_param_write(AP_P_ENTRY, (u64)&ap_entry64);
        ap_param_write(AP_P_STACK_TOP, idle->kstack);

        u32 esr0 = lapic_esr_read_clear();

        lapic_send_init(apic_id);
        time_delay_ms(10);                              /* Intel SDM 要求的 10ms */
        lapic_send_startup(apic_id, AP_TRAMP_PHYS);
        time_delay_ms(1);
        lapic_send_startup(apic_id, AP_TRAMP_PHYS);

        /* 100ms 足够 AP 跑完蹦床 + interrupts_init_ap；超时说明它死在了
         * 蹦床或装配阶段。300ms 在 100 核上全失败就是 30s 的白等，
         * 而诊断价值并不更高。 */
        u64 timeout = time_uptime_ns() + 100 * 1000000ULL;
        while (ap_online_flag(i) != 0xCAFEBABE && time_uptime_ns() < timeout)
            cpu_relax();

        if (ap_online_flag(i) == 0xCAFEBABE) {
            ap_online_count++;
            started++;
        } else {
            failed++;
            /* APIC 错误状态寄存器非 0 = IPI 被硬件拒了（目标不存在/非法向量），
             * 这是"AP 根本没被唤醒"最直接的证据。为 0 则说明 IPI 送达了，
             * 问题在 AP 侧（蹦床/段/页表）。 */
            u32 esr = lapic_esr_read_clear();
            klog(7,"[smp] cpu%u (apic %u) did not come online: %s (ESR %x->%x)\n",
                    i, apic_id,
                    esr ? "IPI rejected" : "IPI delivered, but the AP never reported online",
                    esr0, esr);
        }
    }

    n_cpus_online = ap_online_count;
    klog(7,"[smp] %u CPUs online", n_cpus_online);
    if (failed) kprintf(" (%u AP(s) offline, %u attempted in total)", failed, started + failed);
    kprintf("\n");
    if (failed)
        klog(7,"[smp] hint: the three most common reasons an AP will not start --\n"
                "       1) ICR delivery-mode bits in the wrong place (must be bit 8..10)\n"
                "       2) the AP's EFER.NXE was never enabled (interrupts_init_ap not called)\n"
                "       3) the trampoline's long-mode selector is a DPL3 user segment in the kernel GDT\n");
}

NORETURN void smp_ap_main(void)
{
    cpu *c = this_cpu();

    /* 通知 BSP 已上线。GS base 由蹦床 wrmsr 设好（= &cpu_table[idx]），
     * 所以 this_cpu() 在这里已经可用。 */
    *(volatile u32 *)&c->scratch_rsp = 0xCAFEBABE;

    /* ------------------------------------------------------------------
     * 每 CPU 的段/IDT/syscall-MSR 装配。**这一行不能省**。
     *
     * 原来这里是 gdt_load_ap(c->idx) + idt_load()，少了 setup_syscall_msrs()，
     * 于是 AP 的 **EFER.NXE(bit 11) 一直是 0**（INIT 把 EFER 清成复位值，
     * 蹦床只置了 LME）。NXE=0 时页表项 bit 63（XD/NX）是**保留位**：
     * AP 碰到第一张带 NX 的页就 #PF err=0b1011（P|W|RSVD）。
     * 它撞上的第一张恰好是 LAPIC MMIO（vmm_map_mmio 设了 PTE_NOEXEC），
     * 所以 RIP 停在 lapic_enable()、故障地址是 APIC_REG_SVR。
     * 详见 kernel/interrupts.c:interrupts_init_ap()。
     * ------------------------------------------------------------------ */
    interrupts_init_ap(c->idx);
    lapic_enable();
    /* tsc_hz 是 per-CPU 的，AP 没自己校准过 —— 不补上的话 AP 的
     * time_uptime_ns() 会退回 1GHz 猜测值，sched_tick 算出的 vruntime
     * 增量就整体失真（见 kernel/time.c:tsc_to_ns 的说明）。 */
    c->tsc_hz = time_tsc_hz();
    lapic_init_timer(LVT_TIMER_VEC, 1000);

    /* idle 线程由 BSP 在发 INIT 之前就建好了（BSP 还把它拿来当本 AP 的
     * 初始栈，见 smp_init），这里只做绑定。 */
    thread *idle = c->idle;
    if (!idle) {
        /* 理论上不可达：没有 idle 线程 BSP 就不会启动这个 AP。
         * 真发生了也**绝不能 cli+hlt** —— VMware 会判定"客户机操作系统
         * 已禁用 CPU"并弹窗/掉电（见 kernel/sched.c 的说明）。 */
        reynux_early_putc('!');
        for (;;) { sti(); hlt(); }
    }
    c->cur = idle;
    idle->state = TS_RUNNING;
    c->last_tick = time_uptime_ns();

    sti();
    schedule();
    /* AP 的 rq 一开始是空的，schedule() 会立即返回 —— 这是正常归宿。
     * 落到 idle 本体上，绝不能 cli+hlt。 */
    idle_loop(NULL);        /* 不返回 */
}
