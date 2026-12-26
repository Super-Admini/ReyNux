/*
 * ReyNux Kernel — 调度器：EEVDF 风格公平调度（per-CPU 红黑树 runqueue）
 *
 * 简化模型：
 *   vruntime += delta_ns * NICE0 / weight       （虚拟运行时间）
 *   slice = BASE_SLICE * weight / NICE0          （时间片）
 *   deadline = vruntime + slice                   （插入键）
 *   min_vruntime = max(leftmost->vruntime, current->vruntime - lag)
 *   抢占：当前用尽 slice，或存在 deadline 更早的就绪线程
 *
 * 新线程以 min_vruntime 起步，保证不饿死也不瞬间占满 CPU。
 */
#include "reynux/kernel.h"

#define NICE0_LOAD    1024
#define BASE_SLICE_NS (4 * 1000000ULL)    /* 4ms 基准时间片 */
#define MIN_GRAN_NS   (1 * 1000000ULL)    /* 最小抢占粒度 */

static const u32 nice_weight[40] = {
    /* nice -20 .. +19 → weight（Linux 调度权重表，便于公平对比）*/
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
    9548, 7620, 6107, 4904, 3906, 3121, 2501, 1991, 1586, 1277,
    1024, 820, 655, 526, 423, 335, 272, 215, 172, 137,
    110, 87, 70, 56, 45, 36, 29, 23, 18, 15,
};

kmem_cache *thread_cache;   /* 非 static：thread.c 复用 */
static spinlock sched_init_lock = SPINLOCK_INIT("sched");
static int sched_initialized;
static atomic32 need_resched_flags[MAX_CPUS];
extern void switch_to(thread *prev, thread *next);
extern void arch_enter_user(u64 entry, u64 arg, u64 user_rsp);
extern void new_thread_entry(void);

u32 sched_weight_for_nice(int nice)
{
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    return nice_weight[nice + 20];
}

void sched_set_need_resched(void)
{
    cpu *c = this_cpu();
    atomic_store32(&need_resched_flags[c->idx], 1);
}

static int se_cmp(rb_node *a, rb_node *b)
{
    sched_entity *sa = CONTAINER_OF(a, sched_entity, rb);
    sched_entity *sb = CONTAINER_OF(b, sched_entity, rb);
    if (sa->deadline < sb->deadline) return -1;
    if (sa->deadline > sb->deadline) return 1;
    return 0;
}

static u64 min_vruntime_of(cpu *c)
{
    rb_node *n = rb_first(&c->rq);
    if (!n) return c->min_vruntime;
    sched_entity *se = CONTAINER_OF(n, sched_entity, rb);
    u64 v = se->vruntime;
    return MAX(v, c->min_vruntime);
}

void sched_init(void)
{
    thread_cache = kmem_cache_create("thread", sizeof(thread));
    for (u32 i = 0; i < MAX_CPUS; i++) {
        atomic_store32(&need_resched_flags[i], 0);
        rb_init_root(&cpu_table[i].rq);
        spin_init(&cpu_table[i].rq_lock, "cpu_rq");
        cpu_table[i].min_vruntime = 0;
        cpu_table[i].cur = NULL;
    }
}

void sched_enqueue(thread *t)
{
    /* ------------------------------------------------------------------
     * 幂等判断必须看 **t->se.on_rq**，不能看 t->state。
     *
     * 原来这里是 `if (t->state == TS_READY) return;`，看起来等价，实际上
     * 是个致命的陷阱：唤醒方（wq_wake_one / process_exit）习惯先写
     * `t->state = TS_READY` 再调用 sched_enqueue()，于是这里的早退直接命中
     * ——线程被标成 READY，却从来没有插进 runqueue。表现是"唤醒了一个
     * 永远醒不过来的线程"，而且完全不报错：
     *   - fork 的父进程卡在 wait()（子进程 exit 时"唤醒"了它却没入队）
     *   - 读键盘的 shell 卡死（console_kbd_push → wq_wake_one 同样中招）
     * on_rq 是严格跟 rb_insert/rb_remove 成对维护的，用它做判据，
     * 状态字段怎么被提前改都不会漏入队。
     * ------------------------------------------------------------------ */
    cpu *c = this_cpu();
    uptr f = spin_lock_irqsave(&c->rq_lock);
    if (t->se.on_rq) {
        spin_unlock_irqrestore(&c->rq_lock, f);
        return;
    }
    t->se.on_rq = 1;
    t->state = TS_READY;
    if (t->se.vruntime < c->min_vruntime)
        t->se.vruntime = c->min_vruntime;
    t->se.deadline = t->se.vruntime + t->se.slice;
    rb_insert(&c->rq, &t->se.rb, se_cmp);
    spin_unlock_irqrestore(&c->rq_lock, f);
}

void sched_dequeue(thread *t)
{
    cpu *c = this_cpu();
    if (!t->se.on_rq) return;
    uptr f = spin_lock_irqsave(&c->rq_lock);
    rb_remove(&c->rq, &t->se.rb);
    spin_unlock_irqrestore(&c->rq_lock, f);
    t->se.on_rq = 0;
}

void sched_tick(u64 now_ns)
{
    thread *cur = current_thread();
    if (!cur) return;
    cpu *c = this_cpu();
    c->timer_ticks++;
    /* 定时器轮必须跑在 idle 早退**之前**。
     * 原实现放在函数末尾 + 上面这个 idle 早退，等于"只要 CPU 一空闲，
     * 所有定时回调就永久停摆"——SYS_SLEEP / timer_call_after 全都醒不过来
     * （而控制台读键盘时 CPU 恰好总是空闲的，所以这条几乎必然踩中）。 */
    timer_fire();
    if (cur == c->idle) {
        atomic_store32(&need_resched_flags[c->idx], 1);
        return;
    }
    u64 delta = now_ns - c->last_tick;
    c->last_tick = now_ns;
    u64 w = cur->se.weight ? cur->se.weight : NICE0_LOAD;
    cur->se.vruntime += (delta * NICE0_LOAD) / w;
    if (cur->se.vruntime > c->min_vruntime)
        c->min_vruntime = cur->se.vruntime;

    /* 抢占检查 */
    rb_node *n = rb_first(&c->rq);
    if (n) {
        sched_entity *se = CONTAINER_OF(n, sched_entity, rb);
        if (se->deadline < cur->se.deadline ||
            (cur->se.vruntime - c->min_vruntime) > BASE_SLICE_NS)
            atomic_store32(&need_resched_flags[c->idx], 1);
    }
}

static thread *pick_next(cpu *c)
{
    rb_node *n = rb_first(&c->rq);
    if (!n) return NULL;
    sched_entity *se = CONTAINER_OF(n, sched_entity, rb);
    return CONTAINER_OF(se, thread, se);
}

static void context_switch(thread *prev, thread *next)
{
    cpu *c = this_cpu();
    c->cur = next;
    if (next->se.vruntime > c->min_vruntime)
        c->min_vruntime = next->se.vruntime;

    /* 切换地址空间 */
    if (prev->proc != next->proc && next->proc)
        vm_space_switch(next->proc->space);

    /* TSS rsp0 = next 内核栈顶（用户态进入内核用）*/
    c->tss.rsp0 = next->kstack;

    switch_to(prev, next);
}

void schedule(void)
{
    cpu *c = this_cpu();
    atomic_store32(&need_resched_flags[c->idx], 0);
    thread *cur = c->cur;
    thread *next = pick_next(c);
    if (!next) {
        if (cur && cur->state == TS_RUNNING) {
            /* 当前可继续运行 */
            c->last_tick = time_uptime_ns();
            return;
        }
        next = c->idle;
    }
    if (next == cur) {
        c->last_tick = time_uptime_ns();
        return;
    }
    if (cur && cur->state == TS_RUNNING && cur != c->idle) {
        /* idle 线程**永远不进 runqueue**，所以这里必须排除它。
         *
         * idle 不是普通任务：它没有 "被抢占后排队等下一次" 的语义，它就是
         * "rq 空的时候兜底"。一旦让它进了 rq，它就会以（被 clamp 到
         * min_vruntime 的）最早 deadline 霸占 pick_next 的队首，而下面
         * `if (next != c->idle) sched_dequeue(next)` 又特意不给它出队 ——
         * 于是每个可运行线程都被"饿死"在 idle 后面。
         *
         * 这个 bug 被旧版 sched_enqueue 的早退掩盖了很久：
         *   `cur->state = TS_READY;` 之后 sched_enqueue 直接 return，
         *   被抢占的线程其实根本没入队 —— 恰好也把 idle 挡在了 rq 之外。
         * 修好 sched_enqueue（改用 on_rq 判据）之后这个隐患立刻现形：
         * fork 后父进程一睡，调度器就把 idle 选成 next，子进程再也跑不到。
         */
        cur->state = TS_READY;
        sched_enqueue(cur);
    }
    if (next->state != TS_READY && next != c->idle)
        sched_enqueue(next);   /* 安全：保证 idle/已就绪态 */
    if (next != c->idle)
        sched_dequeue(next);
    next->state = TS_RUNNING;
    c->last_tick = time_uptime_ns();
    context_switch(cur, next);
}

void wakeup_thread(thread *t)
{
    if (!t || t->state == TS_READY || t->state == TS_RUNNING) return;
    sched_enqueue(t);
    /* 简化：仅本 CPU 抢占 */
    sched_set_need_resched();
}

/* 抢占点：系统调用返回用户态前由汇编桩调用（idt.asm:syscall_entry）。
 * 只有被标记 need_resched 时才真正切换，否则零开销返回。
 *
 * 参数 r 是**将要 iretq 回去的那一帧**。信号投递必须在这里做，而且必须在
 * need_resched 早退**之前**：
 *   - 这是全内核唯一一个"当前进程确定在跑、且还没回到用户态"的点；
 *   - 放在早退之后的话，一个从不触发抢占的进程（比如一直在跑短系统调用的
 *     `yes`）会永远收不到信号 —— 而它恰恰是最需要被 Ctrl+C 打断的那类进程。
 * 投递可能**不返回**（默认动作是终止 → process_exit → schedule() 切走）。 */
void sched_resched_point(regs *r)
{
    cpu *c = this_cpu();
    if (!c || !c->cur) return;
    if (r) signal_deliver(r);
    if (!atomic_load32(&need_resched_flags[c->idx])) return;
    schedule();
}

void NORETURN kthread_exit(void)
{
    thread *t = current_thread();
    t->state = TS_DEAD;
    /* 线程退出后，CPU 必须回到 idle 本体。
     * schedule() 在 rq 为空时会把控制权交给 idle 线程并且不再返回；
     * 万一它返回了（当前上下文"就地"充当 idle 的场合），也绝不能 cli+hlt。 */
    cpu *c = this_cpu();
    schedule();
    c->cur = c->idle;
    idle_loop(NULL);        /* 不返回 */
}

/*
 * idle_loop —— CPU 空闲时的"本体"。**不返回。**
 *
 * 硬性约束：空闲时绝不允许 cli+hlt。
 *   VMware 把"IF=0 时执行 HLT"解释成"客户机操作系统主动禁用了 CPU"：
 *   抛 msg.monitorevent.halt，GUI 弹
 *       “此客户机系统已禁用 CPU。请关闭或重置虚拟机。”
 *   配合 vmx 里的 gui.exitOnCLIHLT=TRUE 甚至直接把虚拟机掉电。
 *   而 IF=1 时的 HLT 是教科书式的 idle（任何可屏蔽中断都能唤醒），
 *   监视器不会做任何特殊处理。
 *
 * 这个函数同时是 BSP/AP"引导线程"的收尾去处：
 *   sched_start() 只把 cpu_table[0].cur 指到 idle 线程，并**没有**真的切到
 *   idle 自己的栈上。于是 kmain 里那一次 schedule() 会把 kmain 的现场
 *   （跑在 kentry_stack 上）存进 idle->ctx。等系统第一次真正空闲、调度器
 *   又切回 idle 时，恢复出来的就是 kmain 的尾巴——所以 kmain 的尾巴**必须**
 *   落到这里，而不是 cli+hlt。详见 kernel/kmain.c 的说明。
 */
#ifdef REYNUX_VGA_DUMP
/* VGA 文本缓冲取证（仅在 -dREYNUX_VGA_DUMP=1 时编入）。
 *
 * 存在的理由：串口和 VGA 是两条**独立**输出通道，串口正常完全不能推出屏幕
 * 正常。实测过：同一份内核在用户屏幕上只有一片空白，而串口把登录提示打得
 * 一字不差 —— 因为两条路走的代码不同（VGA 要过 ANSI 解析器 + 属性状态机）。
 * 所以"用户到底看到了什么"必须直接读 0xB8000，不能反推。
 *
 * 为什么放在 idle 里而不是定时器回调：需要的是"空闲 N 秒后恰好拍一张"的
 * 一次性快照。idle 在系统空闲时以任意频率被唤醒，用 tick 计数天然满足
 * "等系统静下来再拍"，也不需要独占一个定时器槽。
 */
static void vga_dump_once(void)
{
    static int done;
    if (done) return;
    done = 1;
    extern void console_dump_vga(void);
    console_dump_vga();
}
#endif

NORETURN void idle_loop(void *arg)
{
    (void)arg;
    for (;;) {
        sti();
        while (!atomic_load32(&need_resched_flags[this_cpu()->idx])) {
            /* 守卫：万一将来有人挪走上面的 sti()，或从 IF=0 的路径摸进来，
             * 这里立刻喊出来。否则现象只是"虚拟机莫名其妙掉电"，而
             * vmware.log 里只有一行 VMAutomation_HandleCLIHLTEvent，
             * 根本看不出是内核哪条路径停的 CPU。 */
            static int warned;
            if (!(read_rflags() & 0x200) && warned < 4) {
                warned++;
                klog(7,"[idle] BUG: hlt with IF=0 -- "
                        "VMware treats this as the guest having disabled the CPU\n");
            }
#ifdef REYNUX_VGA_DUMP
            /* 开机约 6 秒后拍一张屏。用 uptime 而不是 tick 计数：
             * 1kHz tick 在 idle+sleep 交替下频率不稳，用它计时会漂。 */
            if (time_uptime_ns() > 6000000000ULL) vga_dump_once();
#endif
            __asm__ volatile("hlt");
        }
        cli();
        if (this_cpu()->rq.node)
            schedule();
        else
            atomic_store32(&need_resched_flags[this_cpu()->idx], 0);
    }
}

thread *kthread_create(const char *name, kthread_fn fn, void *arg)
{
    thread *t = kmem_cache_alloc(thread_cache);
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->proc = NULL;
    t->state = TS_SUSPENDED;
    t->se.weight = NICE0_LOAD;
    t->se.slice = BASE_SLICE_NS;
    t->user_entry = (u64)fn;
    t->entry_arg = (u64)arg;
    strncpy(t->name, name ? name : "kth", sizeof(t->name) - 1);

    /* 分配内核栈。
     *
     * 这里曾经是 pmm_alloc_zeroed()（**一页**），却把 kstack 设成
     * base + KSTACK_PAGES*PAGE_SIZE（**四页之后**）。HHDM 是物理连续的直接
     * 映射，所以"越过一页"不会立刻 fault —— 它只是安静地把中断帧、函数调用
     * 写进紧邻的物理页里。踩的是谁完全随机，症状可以出现在任何子系统，
     * 而且只在压栈较深时才出现（例如内核线程第一次被中断打断）。
     * 内核栈一律用 pmm_alloc_pages()，和 process_reap/thread_destroy 的
     * pmm_free_pages(..., KSTACK_PAGES) 配对。 */
    paddr_t pa = pmm_alloc_pages(KSTACK_PAGES);
    if (!pa) { kmem_cache_free(thread_cache, t); return NULL; }
    t->kstack_base = (u64)PHYS_TO_VIRT(pa);
    t->kstack = t->kstack_base + KSTACK_PAGES * PAGE_SIZE;

    /* 初始上下文：使 switch_to 返回到 new_thread_entry */
    u64 *sp = (u64 *)t->kstack;
    sp -= 7;
    sp[6] = (u64)new_thread_entry;   /* ret 地址 */
    sp[5] = 0;   /* rbp */
    sp[4] = 0;   /* rbx */
    sp[3] = 0;   /* r12 */
    sp[2] = 0;   /* r13 */
    sp[1] = 0;   /* r14 */
    sp[0] = 0;   /* r15 */
    t->ctx_rsp = (u64)sp;
    return t;
}

int thread_start(thread *t)
{
    cpu *c = this_cpu();
    t->se.vruntime = c->min_vruntime;
    t->state = TS_SUSPENDED;
    sched_enqueue(t);
    return 0;
}

/*
 * sched_ensure_idle —— 为 CPU idx 准备 idle 线程。**幂等**。
 *
 * 为什么不能只在 sched_start() 里一次性建好：
 *   smp_init() 必须在发 INIT IPI **之前**就拿到目标 AP 的 idle 线程，
 *   因为它要把 idle->kstack 写进蹦床参数块，让 AP 一进内核就跑在自己的
 *   内核栈上（见 kernel/smp.c）。
 *
 * 为什么 AP 一开始就该待在自己的内核栈上（而不是低地址临时栈）：
 *   低地址临时栈是"蹦床刚进长模式那几步"用的，一旦 AP 开始跑完整的 C 代码、
 *   收中断、被调度，它就必须有一块正常的内核栈：
 *     - 低内存那点空间是给 bootinfo(0x60000)/蹦床(0x8000)/MPB 用的，
 *       按 i*0x2000 往下排，CPU 一多就会互相压 —— 100 核要 800KB，
 *       必然盖掉 bootinfo；
 *     - 中断帧 + kprintf + 调度栈深几十字节起步，8KB 余量也不够宽裕。
 *   直接把 idle->kstack 交给蹦床，两边共用一块栈，"AP 引导线程"和
 *   "AP 的 idle 线程"天然是同一个上下文，也就不存在切换时的错位。
 */
thread *sched_ensure_idle(u32 idx)
{
    if (idx >= MAX_CPUS) return NULL;
    if (cpu_table[idx].idle) return cpu_table[idx].idle;
    thread *idle = kthread_create("idle", idle_loop, NULL);
    if (!idle) return NULL;
    cpu_table[idx].idle = idle;
    idle->state = TS_RUNNING;
    return idle;
}

void sched_start(void)
{
    /* 每 CPU 的 idle 线程。AP 的那几份在 smp_init() 里已经建好了
     * （sched_ensure_idle 幂等），这里负责 BSP 以及任何遗漏的 CPU。 */
    for (u32 i = 0; i < n_cpus_online; i++)
        sched_ensure_idle(i);
    cpu_table[0].cur = cpu_table[0].idle;
    cpu_table[0].last_tick = time_uptime_ns();
    klog(7,"[sched] started on BSP, %u CPU(s) online\n", n_cpus_online);
}

/* 用户线程首次进入用户态的跳板（new_thread_entry 内部分流） */
void new_thread_entry(void)
{
    thread *t = current_thread();
    if (!t->proc) {
        kthread_fn fn = (kthread_fn)t->user_entry;
        fn((void *)t->entry_arg);
        kthread_exit();
    }
    arch_enter_user(t->user_entry, t->entry_arg,
                    t->user_rsp ? t->user_rsp : (REYNUX_USER_STACK_TOP - 8));
    /* 不返回 */
    for (;;) {}
}
