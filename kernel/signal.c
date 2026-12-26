/*
 * ReyNux Kernel — 信号
 *
 * 设计要点（为什么长这样，而不是照抄 Linux）：
 *
 * 1) **只有一个投递点**：系统调用返回用户态之前（idt.asm:syscall_entry →
 *    sched_resched_point）。中断返回路径不做内核栈切换（isr_common 直接
 *    iretq，没有重新取栈那一套），在那里终止一个进程会把中断帧永久丢在
 *    栈上，所以不做。代价很明确：一个**完全不调系统调用**的纯计算循环
 *    收不到信号（它同时也收不到抢占 —— 本内核的用户态抢占本来就只发生在
 *    系统调用边界上，这是同一个事实的两面，不是新引入的限制）。
 *
 * 2) **异步只置位，不做动作**。IRQ 里调 signal_send 只是把 pending 的
 *    某一位置 1。真正的动作（杀进程 / 改 rip）全部发生在投递点，那时
 *    当前进程确定在跑、确定在内核态、确定马上要 iretq 回用户态。
 *
 * 3) **SIGKILL 不查表**。它不读 sig_ignore，也不读 sig_handler，直接终止。
 *    这是"不可捕获"这句话的实现方式 —— 不是靠用户态自觉。
 *
 * 4) 用户处理函数走**标准跳板**：把"返回地址"指向一页只读可执行的
 *    sigreturn 跳板（见 bootinfo.h:REYNUX_SIGTRAMP_VA），跳板里是一条
 *    `syscall(SYS_SIGRETURN)`。处理函数 `ret` 之后落进跳板，内核从用户栈上
 *    的信号帧恢复现场。跳板页用 VMO_PHYS 映射，用户只能执行不能改写。
 */
#include "reynux/kernel.h"
#include "reynux/syscall.h"
#include "reynux/bootinfo.h"

/* 前台进程：Ctrl+C 的接收者。0 = 没人接管（照旧交给行编辑器丢弃本行）。
 *
 * 为什么是 pid 而不是 process*：进程可能在 shell 登记之后、Ctrl+C 之前退出，
 * 那个指针会变成野指针。存 pid、用的时候再查一次，查不到就当"没人接管"。 */
static volatile u32 g_fg_pid;

void signal_set_foreground(u32 pid) { g_fg_pid = pid; }

int signal_foreground_int(void)
{
    u32 pid = g_fg_pid;
    if (!pid) return 0;
    return signal_send_pid(pid, REYNUX_SIGINT) == 0;
}

void signal_init_proc(process *p)
{
    p->sig_pending = 0;
    p->sig_ignore = 0;
    p->sig_in_handler = 0;
    for (int i = 0; i < REYNUX_NSIG; i++) p->sig_handler[i] = REYNUX_SIG_DFL;
    /* SIGCHLD 默认忽略：本内核的 wait 是显式阻塞等待，"子进程退出时
     * 打扰父进程"没有任何用处，默认置上反而会干扰 shell 的读循环。 */
    p->sig_ignore |= 1ULL << REYNUX_SIGCHLD;
}

void signal_reset_on_exec(process *p)
{
    /* exec 换掉整个用户态映像 —— 旧的函数地址立刻失效，所以**处理函数必须
     * 复位成默认**（POSIX 也是这个语义）。被忽略的信号则保留：忽略是
     * "我不想要这个信号"，与"我旧代码里那个函数在哪"无关。 */
    p->sig_pending = 0;
    p->sig_in_handler = 0;
    for (int i = 0; i < REYNUX_NSIG; i++) p->sig_handler[i] = REYNUX_SIG_DFL;
    p->sig_ignore |= 1ULL << REYNUX_SIGCHLD;
}

/* ------------------------------------------------------------ 投递入口 */
int signal_send(process *p, int sig)
{
    if (!p || sig <= 0 || sig >= REYNUX_NSIG) return REYNUX_EINVAL;
    /* 位图一次原子读改写。"同一信号连来两次只投一次"是 POSIX 允许的合并，
     * 不是丢信号 —— 这里不打算用队列去区分它。 */
    __atomic_fetch_or(&p->sig_pending, 1ULL << sig, __ATOMIC_SEQ_CST);
    /* 把可能正睡在控制台读上的目标叫醒：投递点只在"系统调用返回用户态
     * 之前"，而睡在 wq_wait 里的进程根本走不到那里（`cat` 等不到输入就
     * 永远收不到 Ctrl+C）。无条件唤醒一个读者是有意的：这里拿不到目标的
     * 等待队列，而"多叫醒一次"的代价只是对方重查一遍条件。 */
    console_wake_readers();
    return 0;
}

/* 本进程是否有"必定会杀死自己"的待决信号。
 * 给 console_getc 用：只有这种信号才值得让一次 read 提前返回。 */
int signal_kill_pending(void)
{
    thread *t = current_thread();
    if (!t || !t->proc) return 0;
    process *p = t->proc;
    u64 pend = p->sig_pending;
    if (!pend) return 0;
    for (int sig = 1; sig < REYNUX_NSIG; sig++) {
        u64 bit = 1ULL << sig;
        if (!(pend & bit)) continue;
        if (sig == REYNUX_SIGKILL || sig == REYNUX_SIGSEGV) return 1;
        if (p->sig_ignore & bit) continue;
        u64 act = p->sig_handler[sig];
        if (act == REYNUX_SIG_DFL) return 1;
    }
    return 0;
}

int signal_send_pid(u32 pid, int sig)
{
    process *p = process_find(pid);
    if (!p) return REYNUX_ESRCH;
    return signal_send(p, sig);
}

/* -------------------------------------------------- 返回用户态前的投递点 */
/* 用户栈上这一帧的布局（低地址在前）：
 *      [ 返回地址 = 跳板 VA ][ u64 信号号 ][ 保存的现场 5+15 个 u64 ]
 * 处理函数用 `ret` 返回时恰好弹出返回地址、rsp 落在信号号上；
 * 跳板里的 SYS_SIGRETURN 需要的就是这个 rsp。 */
#define SIGFRAME_MAGIC 0x53494746524D3031ULL   /* "SIGFRM01" */

typedef struct PACKED sigframe {
    u64 magic;
    u64 sig;
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 rip, rflags, rsp;
} sigframe;

/* 跳板页里放两个小桩：
 *   偏移 0  sigreturn：`mov rax,SYS_SIGRETURN; syscall; ud2`
 *   偏移 16 异常退出：`mov rax,SYS_EXIT;      syscall; ud2`
 *
 * 为什么第二个桩存在：**用户态异常不能让内核 panic**。
 * 但 ISR 里又不能直接 process_exit —— isr_common 的返回路径不做内核栈切换
 * （pop 完寄存器直接 iretq），从异常处理函数里调 schedule() 会把中断帧
 * 永久留在栈上。所以做法是**改写 iretq 帧**：让 CPU 先回到用户态的这一小段
 * 代码，由它自己走一条普通系统调用退出。退出码由内核填进 rdi（=128+signo）。
 *
 * 另一个坑（第一版实测踩到）：imm32 的**指令偏移是 3**，而写成
 * `((u32*)kva)[3] = imm` 是在页偏移 12 处写 —— 于是指令带着 rax=0 去
 * syscall，内核回 ENOSYS，顺序执行到 ud2，用户态 #UD。字节序列看起来
 * 完全正确。所以这里改成**按顺序拼字节**，imm32 跟在哪儿就在哪儿写，
 * 不再有"偏移常量"这个可以写错的东西。
 */
#define SIGTRAMP_LEN      11
#define SIGTRAMP_EXIT_OFF 16
#define SIGTRAMP_PAGE_LEN 32

u64 signal_fault_exit_va(void) { return REYNUX_SIGTRAMP_VA + SIGTRAMP_EXIT_OFF; }

/* x86 异常向量 → POSIX 信号号。
 *
 * 为什么不直接用向量号当退出码：退出码的约定是 `128+signo`，shell 的 `$?`
 * 和 `WIFSIGNALED` 都按这个读。若把向量号塞进去，#PF(14) 会变成
 * "142"，而真实 Unix 上段错误是 139（SIGSEGV=11）。差一位数字就足以让
 * 用户以为是内核自己挂了。这张表让 `$?` 跟真正的 Unix 对齐。 */
static int vec_to_signo(u32 vec)
{
    switch (vec) {
    case 0:  return 8;   /* #DE  → SIGFPE  */
    case 6:  return 4;   /* #UD  → SIGILL  */
    case 13: return 11;  /* #GP  → SIGSEGV */
    case 14: return 11;  /* #PF  → SIGSEGV */
    case 16: return 8;   /* #MF  → SIGFPE  */
    case 17: return 7;   /* #AC  → SIGBUS  */
    case 19: return 8;   /* #XM  → SIGFPE  */
    default: return 11;  /* 其余按段错误处理，宁可归类粗也不能漏 */
    }
}

/* 用户态异常 → 优雅退出，而不是把整台机器 panic 掉。
 *
 * 设计说明见文件头第 4 条与跳板页注释。这里只做帧改写，不碰调度器：
 *   rip    ← 跳板页的"退出桩"（一条 syscall(SYS_EXIT)）
 *   rdi    ← 退出码 128+signo（退出桩的 syscall 按 ABI 从 rdi 取第一个参数）
 *   cs/ss  ← 不动，本来就是用户 RPL3，iretq 直接回用户态
 * 退出桩不需要用户栈（syscall 只把 rip/rflags 存进 rcx/r11），所以就算
 * 用户是"栈指针也坏了"才崩的，这条路照样走得通。
 *
 * 内核态异常（cs&3==0）返回 0，调用方照旧 panic —— 那份现场信息必须留下。 */
int signal_user_exception(regs *r, u32 vec)
{
    if (!(r->cs & 3)) return 0;

    /* 防活锁：如果崩的**就是跳板页自己**，再改写一次帧只会让 CPU 回到
     * 同一个地址、再崩一次 —— 无输出的死循环，比 panic 还难查。
     * 跳板页是进程创建时用 VM_FIXED 映射的只读可执行页，它执行不了
     * 只可能是地址空间已经坏了（内核不变式被破坏），这种情况必须留下现场。 */
    if (r->rip >= REYNUX_SIGTRAMP_VA &&
        r->rip <  REYNUX_SIGTRAMP_VA + PAGE_SIZE) return 0;

    int sig = vec_to_signo(vec);
    u64 bad = r->rip;                    /* 先留证据，再改帧 */

    r->rdi  = (u64)(128 + sig);
    r->rip  = signal_fault_exit_va();

    /* 留一行面包屑。没有它，用户程序跑飞只会"莫名回到提示符"，
     * 看起来跟什么也没发生一样 —— 调试时最恨这种沉默。 */
    thread *t = current_thread();
    kprintf("[reynux] pid %u: user exception int=%u(sig %d) rip=%016p -> killed\n",
            (t && t->proc) ? t->proc->pid : 0u, vec, sig, bad);
    return 1;
}

int signal_setup_trampoline(process *p)
{
    paddr_t pa = pmm_alloc_pages(1);
    if (!pa) return REYNUX_ENOMEM;

    /* 先把代码写进物理页（走 HHDM 的核内视角），再用 VMO_PHYS 把它映射成
     * **只读可执行** —— 顺序反过来的话，用户态就能改写自己的返回路径了。 */
    u8 *kva = (u8 *)PHYS_TO_VIRT(pa);
    memset(kva, 0, PAGE_SIZE);
    u8 *w = kva;
    *w++ = 0x48; *w++ = 0xC7; *w++ = 0xC0;          /* mov rax, imm32 */
    u32 nr = (u32)SYS_SIGRETURN;
    memcpy(w, &nr, 4); w += 4;
    *w++ = 0x0F; *w++ = 0x05;                       /* syscall */
    *w++ = 0x0F; *w++ = 0x0B;                       /* ud2 */
    if ((usize)(w - kva) != SIGTRAMP_LEN) {
        pmm_free_pages(pa, 1);
        return REYNUX_EINVAL;                       /* 拼错了就别映射出去 */
    }

    w = kva + SIGTRAMP_EXIT_OFF;
    *w++ = 0x48; *w++ = 0xC7; *w++ = 0xC0;          /* mov rax, imm32 */
    u32 ne = (u32)SYS_EXIT;
    memcpy(w, &ne, 4); w += 4;
    *w++ = 0x0F; *w++ = 0x05;                       /* syscall */
    *w++ = 0x0F; *w++ = 0x0B;                       /* ud2 */
    if ((usize)(w - kva) != SIGTRAMP_EXIT_OFF + SIGTRAMP_LEN) {
        pmm_free_pages(pa, 1);
        return REYNUX_EINVAL;
    }

    vmo *v = vmo_create_phys(pa, PAGE_SIZE);
    if (!v) { pmm_free_pages(pa, 1); return REYNUX_ENOMEM; }
    vm_region *r = vm_map(p->space, REYNUX_SIGTRAMP_VA, PAGE_SIZE,
                          VM_PROT_R | VM_PROT_X, VM_FIXED, v, 0);
    vmo_unref(v);
    if (!r) { pmm_free_pages(pa, 1); return REYNUX_ENOMEM; }
    return 0;
}

/* 把一帧信号上下文铺到用户栈上，并把 rip/rsp 改成"去跑处理函数"。
 * 返回 0 成功，<0 表示栈上放不下（此时调用方要按终止处理）。 */
static int push_sigframe(process *p, regs *r, int sig, u64 handler)
{
    u64 sp = r->rsp;

    /* 16 字节对齐：System V ABI 要求进入函数体时 (rsp+8) % 16 == 0，
     * 也就是"call 之前 rsp 必须 16 对齐"。这里手动对齐，免得处理函数
     * 里一旦用到 SSE 就 #GP。 */
    sp &= ~0xFULL;
    sp -= sizeof(sigframe);
    sp &= ~0xFULL;

    /* 用户栈是按需增长的：先确认这一帧落在已映射的**可写**区域里。
     * 不做这个检查的话，深递归 + 信号会把帧写到未映射页上，
     * 而写入发生在内核态 —— 那就是内核 #PF，比"信号投递失败"难查得多。
     * 批11 补两道：区域必须可写（r->rsp 用户可控，指进只读区域不能写）；
     * 写入包在 stac/clac 里（SMAP 下内核触碰用户页必须 AC=1）。 */
    vm_region *reg = vm_find_region(p->space, sp);
    if (!reg || !(reg->prot & VM_PROT_W) || sp + sizeof(sigframe) > reg->vend)
        return REYNUX_EFAULT;

    sigframe f;
    memset(&f, 0, sizeof(f));
    f.magic = SIGFRAME_MAGIC;
    f.sig = (u64)sig;
    f.r15 = r->r15; f.r14 = r->r14; f.r13 = r->r13; f.r12 = r->r12;
    f.r11 = r->r11; f.r10 = r->r10; f.r9 = r->r9;   f.r8 = r->r8;
    f.rbp = r->rbp; f.rdi = r->rdi; f.rsi = r->rsi; f.rdx = r->rdx;
    f.rcx = r->rcx; f.rbx = r->rbx; f.rax = r->rax;
    f.rip = r->rip; f.rflags = r->rflags; f.rsp = r->rsp;

    /* 返回地址：跳板。处理函数 ret 之后落进它，由它 syscall 回内核。 */
    stac();
    u64 *ret_slot = (u64 *)sp;
    *ret_slot = REYNUX_SIGTRAMP_VA;

    memcpy((void *)(sp + 8), &f, sizeof(f));
    clac();

    r->rip = handler;
    r->rsp = sp;
    r->rdi = (u64)sig;          /* 处理函数按 void f(int) 接收 */
    return 0;
}

void signal_deliver(regs *r)
{
    thread *t = current_thread();
    if (!t || !t->proc) return;          /* 内核线程不收信号 */
    process *p = t->proc;
    if (!p->sig_pending) return;

    for (int sig = 1; sig < REYNUX_NSIG; sig++) {
        u64 bit = 1ULL << sig;
        if (!(p->sig_pending & bit)) continue;
        /* 正在跑处理函数时把同一个信号挡住：没有信号屏蔽字的前提下，
         * 这是防止"处理函数里再来一次同信号 → 无限套娃把栈吃光"的唯一闸门。 */
        if (p->sig_in_handler & bit) continue;

        __atomic_fetch_and(&p->sig_pending, ~bit, __ATOMIC_SEQ_CST);

        /* SIGKILL / SIGSEGV：不可捕获、不可忽略。直接终止，不看任何表。 */
        if (sig == REYNUX_SIGKILL || sig == REYNUX_SIGSEGV) {
            klog(5, "[sig] pid %u killed by signal %d\n", p->pid, sig);
            process_exit(p, (sig == REYNUX_SIGKILL) ? 0 : 139);
            /* process_exit 不返回 */
        }

        if (p->sig_ignore & bit) continue;            /* 显式忽略 */
        u64 act = p->sig_handler[sig];

        if (act == REYNUX_SIG_IGN) continue;
        if (act == REYNUX_SIG_DFL) {
            /* 默认动作 = 终止。shell 约定的"被信号杀死"退出码是 128+sig。 */
            klog(5, "[sig] pid %u terminated by signal %d (default)\n", p->pid, sig);
            process_exit(p, 128 + sig);
            /* process_exit 不返回 */
        }

        /* 用户处理函数 */
        int rc = push_sigframe(p, r, sig, act);
        if (rc < 0) {
            klog(5, "[sig] pid %u sig %d: cannot push frame (%d), terminating\n",
                 p->pid, sig, rc);
            process_exit(p, 128 + sig);
        }
        p->sig_in_handler |= bit;
        return;                                        /* 一次只投一个 */
    }
}

/* SYS_SIGRETURN：从处理函数回到被打断的地方。
 * 用户 rsp 指向信号帧的 magic 字段（跳板 ret 之后 rsp 已越过返回地址）。
 *
 * 返回值是**恢复出来的 rax**，这一条很关键：idt.asm 在 syscall_dispatch
 * 返回之后会 `mov [rsp+REG_RAX], rax`。如果这里返回 0（"成功"），
 * 就会把刚恢复好的 rax 又踩成 0 —— 用户程序回到被打断处时会发现 rax 变了，
 * 而且没有任何报错。返回 rax 本身，写回动作恰好变成无操作。 */
u64 signal_sigreturn(regs *r)
{
    thread *t = current_thread();
    if (!t || !t->proc) return 0;
    process *p = t->proc;

    vm_region *reg = vm_find_region(p->space, r->rsp);
    if (!reg) return 0;

    sigframe f;
    stac();                     /* SMAP：读用户栈上的信号帧（批11 隔离） */
    memcpy(&f, (const void *)r->rsp, sizeof(f));
    clac();
    if (f.magic != SIGFRAME_MAGIC || f.sig == 0 || f.sig >= REYNUX_NSIG)
        return 0;

    r->r15 = f.r15; r->r14 = f.r14; r->r13 = f.r13; r->r12 = f.r12;
    r->r11 = f.r11; r->r10 = f.r10; r->r9 = f.r9;   r->r8 = f.r8;
    r->rbp = f.rbp; r->rdi = f.rdi; r->rsi = f.rsi; r->rdx = f.rdx;
    r->rcx = f.rcx; r->rbx = f.rbx; r->rax = f.rax;
    r->rip = f.rip; r->rflags = f.rflags; r->rsp = f.rsp;

    p->sig_in_handler &= ~(1ULL << f.sig);
    return r->rax;
}
