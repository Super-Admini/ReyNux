/*
 * ReyNux Kernel — 进程/线程生命周期：fork / exec / exit / wait
 */
#include "reynux/kernel.h"

static kmem_cache *process_cache;
static atomic32 next_pid = {1};
static spinlock pid_lock = SPINLOCK_INIT("pid");

/* ---------------------------------------------------------------------------
 * 全系统进程表
 *
 * 原先内核里没有任何地方记录"现在有哪些进程"—— process 之间只有 parent/
 * children 的父子链，要枚举全系统就只能从某个进程出发顺着树爬，而且拿不到
 * 别的进程树。ps 因此无从实现。
 *
 * 这把锁只保护链表结构，**不保护进程内部状态**：快照时逐个字段读，
 * 读到的可能是"某一瞬间的模糊值"（pid 已经写好了但 comm 还没写）。
 * 这是刻意的取舍 —— 为了一个诊断用途的 ps 去拿 N 把进程锁、还有死锁风险，
 * 不值得。ps 的输出本来就不要求原子性，内核里真正需要精确的地方
 * （exit/wait 的唤醒配对）用的是各自进程自己的锁。
 * ------------------------------------------------------------------------- */
static list     g_procs = { NULL, NULL };
static spinlock g_procs_lock = SPINLOCK_INIT("procs");

/* 按 pid 找进程。找不到返回 NULL。
 *
 * 为什么把查找放在这里暴露出去，而不是让信号模块自己遍历：g_procs 与
 * g_procs_lock 都是本文件私有的。信号只该关心"往谁的 pending 位图里置一位"，
 * 不该知道进程表怎么组织。
 *
 * 注意返回值是**裸指针**，调用方拿到之后进程可能立刻退出（pid 被复用、
 * process 被回收）。signal_send 只对它做一次原子位或 —— 在 g_procs_lock
 * 之外做的 —— 所以调用方应当只在"立刻用一下"的语义下使用它。 */
process *process_find(u32 pid)
{
    process *found = NULL;
    uptr f = spin_lock_irqsave(&g_procs_lock);
    list_node *it;
    LIST_FOR_EACH(it, &g_procs) {
        process *p = CONTAINER_OF(it, process, all_link);
        if (p->pid == pid) { found = p; break; }
    }
    spin_unlock_irqrestore(&g_procs_lock, f);
    return found;
}

u32 proc_snapshot(reynux_proc *out, u32 max)
{
    u32 n = 0;
    uptr f = spin_lock_irqsave(&g_procs_lock);
    list_node *it;
    LIST_FOR_EACH(it, &g_procs) {
        if (n >= max) break;
        process *p = CONTAINER_OF(it, process, all_link);

        reynux_proc *e = &out[n];
        memset(e, 0, sizeof(*e));
        e->pid = p->pid;
        e->ppid = p->parent ? p->parent->pid : 0;
        strncpy_safe(e->comm, sizeof(e->comm), p->comm);

        /* 线程数与状态：取"最活跃"的那个线程的状态代表进程。
         * 有 RUNNING/READY 就是 R，全是 WAITING 就是 S，全是 DEAD 就是 Z。
         * 僵尸进程（线程全死但还没被 wait 收割）正是 ps 里最该看清的。 */
        u32 live = 0, running = 0, waiting = 0, dead = 0;
        list_node *tn;
        LIST_FOR_EACH(tn, &p->threads) {
            thread *t = CONTAINER_OF(tn, thread, proc_link);
            live++;
            if (t->state == TS_RUNNING || t->state == TS_READY) running++;
            else if (t->state == TS_WAITING || t->state == TS_SUSPENDED) waiting++;
            else if (t->state == TS_DEAD) dead++;
        }
        e->nthreads = live;
        if (live == 0 || dead == live)      e->state = REYNUX_PROC_ZOMBIE;
        else if (running)                   e->state = REYNUX_PROC_RUNNING;
        else if (waiting)                   e->state = REYNUX_PROC_SLEEPING;
        else                                e->state = REYNUX_PROC_RUNNING;

        /* 批5 记账：驻留用户页数。地址空间属本进程私有（v0.1 不共享），
         * 在进程锁外读这个 u32 是可接受的诊断值（最多差一次缺页）。 */
        e->rss_pages = p->space ? p->space->n_user_pages : 0;
        n++;
    }
    spin_unlock_irqrestore(&g_procs_lock, f);
    return n;
}

extern u64 *vmm_walk(u64 *pml4, u64 vaddr, int create);
extern void arch_enter_user(u64 entry, u64 arg, u64 user_rsp);
extern void new_thread_entry(void);      /* sched.c：线程首次被调度时的内核态入口 */
extern void return_to_userframe(void);   /* userret.asm：从伪造陷入帧返回用户态 */

u32 process_alloc_pid(void)
{
    return atomic_fetch_add32(&next_pid, 1);
}

void procs_init(void)
{
    process_cache = kmem_cache_create("process", sizeof(process));
}

process *process_create(process *parent)
{
    process *p = kmem_cache_alloc(process_cache);
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->hdr.type = KOBJ_PROCESS;
    p->hdr.refs = (atomic32){1};
    p->pid = process_alloc_pid();
    p->space = vm_space_create();
    if (!p->space) { kmem_cache_free(process_cache, p); return NULL; }
    list_init(&p->threads);
    spin_init(&p->lock, "proc");
    p->handles = NULL;
    p->handle_count = 0;
    p->handle_cap = 0;
    p->files = NULL;
    p->file_count = 0;
    p->file_cap = 0;
    p->parent = parent;
    list_init(&p->children);
    p->exit_reason = 0;
    p->waited = 0;
    signal_init_proc(p);
    strcpy(p->cwd, "/");       /* 新进程从根目录开始 */
    /* 程序名：fork 时继承父进程的（子进程在 exec 成功前跑的还是同一份映像，
     * 报成父进程的名字才是准确的）。process_exec 会在装载成功后改写。 */
    strncpy_safe(p->comm, sizeof(p->comm), parent ? parent->comm : "kernel");
    if (parent) {
        uptr f = spin_lock_irqsave(&parent->lock);
        list_push_back(&parent->children, &p->child_link);
        spin_unlock_irqrestore(&parent->lock, f);
    }
    /* 登记进全系统进程表（ps 靠它枚举） */
    {
        uptr f = spin_lock_irqsave(&g_procs_lock);
        list_push_back(&g_procs, &p->all_link);
        spin_unlock_irqrestore(&g_procs_lock, f);
    }
    return p;
}

process *process_fork(process *parent, regs *r)
{
    process *child = process_create(parent);
    if (!child) return NULL;

    /* 信号状态继承（POSIX 语义，逐条都有理由）：
     *   - 待决信号**不继承**：那些是发给父进程的，子进程没理由收到；
     *   - 被忽略的信号**继承**：忽略表达的是"这个进程不想要它"，
     *     "这个进程"指的是同一个程序家族；
     *   - 处理函数**继承**：fork 之后子进程跑的还是同一份映像，
     *     函数地址依然有效，所以可以继承（exec 才会让它们失效）。 */
    child->sig_ignore  = parent->sig_ignore;
    child->sig_pending = 0;
    child->sig_in_handler = 0;
    for (int i = 0; i < REYNUX_NSIG; i++)
        child->sig_handler[i] = parent->sig_handler[i];

    /* 复制地址空间（COW） */
    vm_space_fork_cow(child->space, parent->space);

    /* 复制 capability 表：每个对象引用 +1 */
    uptr f = spin_lock_irqsave(&parent->lock);
    child->handle_cap = parent->handle_cap;
    child->handle_count = parent->handle_count;
    if (child->handle_cap) {
        child->handles = kmalloc(child->handle_cap * sizeof(*child->handles));
        memcpy(child->handles, parent->handles,
               child->handle_count * sizeof(*child->handles));
        for (u32 i = 0; i < child->handle_count; i++)
            if (child->handles[i].obj)
                kobject_ref(child->handles[i].obj);
    }
    /* 复制文件表。
     *
     * **每个槽新建一个 file 结构**，而不是像原来那样 memcpy 指针数组。
     * 共享指针有两个后果，第二个是硬伤：
     *   1. 父子共享偏移（POSIX 也如此，可接受）；
     *   2. 任何一方 close() → vfs_close 里 kfree(fl)，另一方的 p->files[i]
     *      立刻变成悬垂指针。shell 在子进程里关掉重定向用的 fd 是完全正常的
     *      操作，这个 use-after-free 一定会被触发。
     * 顺带地，管道两端的"还开着几个 fd"也正好由这次 ref/unref 配平。
     */
    child->file_cap = parent->file_cap;
    child->file_count = parent->file_count;
    if (child->file_cap) {
        child->files = kmalloc(child->file_cap * sizeof(*child->files));
        for (u32 i = 0; i < child->file_count; i++) {
            file *pf = parent->files[i];
            if (!pf) { child->files[i] = NULL; continue; }
            file *cf = kmalloc(sizeof(*cf));
            if (!cf) { child->files[i] = NULL; continue; }
            *cf = *pf;
            pf->vn->ops->ref(pf->vn);
            child->files[i] = cf;
        }
    }
    strncpy_safe(child->cwd, sizeof(child->cwd), parent->cwd);
    spin_unlock_irqrestore(&parent->lock, f);

    /* 子线程：内核栈顶伪造完整陷入帧（rax=0），由 return_to_userframe 还原 */
    thread *ct = thread_create(child, 0, 0, 0);
    if (!ct) { process_reap(child); return NULL; }

    /* 寄存器在 regs 结构中的索引（按 8 字节算）*/
    u64 *pr = (u64 *)r;
    u64 *sp = (u64 *)ct->kstack;
    sp -= 23;
    sp[0]  = pr[0];   /* r15 */
    sp[1]  = pr[1];   /* r14 */
    sp[2]  = pr[2];   /* r13 */
    sp[3]  = pr[3];   /* r12 */
    sp[4]  = pr[13];  /* rbx */
    sp[5]  = pr[8];   /* rbp */
    sp[6]  = (u64)return_to_userframe;
    sp[7]  = pr[4];   /* r11 */
    sp[8]  = pr[5];   /* r10 */
    sp[9]  = pr[6];   /* r9  */
    sp[10] = pr[7];   /* r8  */
    sp[11] = pr[9];   /* rdi */
    sp[12] = pr[10];  /* rsi */
    sp[13] = pr[11];  /* rdx */
    sp[14] = pr[12];  /* rcx */
    sp[15] = 0;       /* rax = 0（fork 子返回值）*/
    sp[16] = 0x1FF;   /* int_no */
    sp[17] = 0;       /* err */
    sp[18] = pr[17];  /* rip */
    sp[19] = pr[18];  /* cs */
    sp[20] = pr[19];  /* rflags */
    sp[21] = pr[20];  /* rsp */
    sp[22] = pr[21];  /* ss */
    ct->ctx_rsp = (u64)sp;
    ct->state = TS_SUSPENDED;
    cpu *c = this_cpu();
    ct->se.vruntime = c->min_vruntime;
    sched_enqueue(ct);
    return child;
}

void process_exit(process *p, int code)
{

    /* 先把本进程所有线程标记 DEAD，再动 exit_reason —— 顺序保证父进程
     * 收割时看到的是完整状态。 */
    LIST_FOR_EACH(n, &p->threads) {
        thread *t = CONTAINER_OF(n, thread, proc_link);
        t->state = TS_DEAD;
    }

    if (p->parent) {
        /* ------------------------------------------------------------------
         * 设 exit_reason 与「唤醒父进程」必须在**同一把 parent->lock 临界区**
         * 里完成，否则会丢唤醒：
         *   父进程在 parent->lock 内扫子进程 → 没发现已退出的 → 置 WAITING
         *   → 放锁 → schedule() 睡着。
         * 如果子进程在上面的「放锁之后、睡着之前」这段时间里设置 exit_reason
         * 并唤醒，父进程此时还是 TS_RUNNING，唤醒找不到等待者，于是父进程
         * 一睡不醒、子进程僵尸永远不会被收割。
         * 两者共用 parent->lock，父进程的「检查 + 睡觉」就成了原子操作。
         * ------------------------------------------------------------------ */
        uptr f = spin_lock_irqsave(&p->parent->lock);
        p->exit_reason = EXIT_EXITED | (code & EXIT_STATUS_MASK);
        LIST_FOR_EACH(m, &p->parent->threads) {
            thread *pt = CONTAINER_OF(m, thread, proc_link);
            if (pt->state == TS_WAITING)
                sched_enqueue(pt);   /* 状态由 sched_enqueue 置 READY 并入队 */
        }
        spin_unlock_irqrestore(&p->parent->lock, f);
    } else {
        p->exit_reason = EXIT_EXITED | (code & EXIT_STATUS_MASK);
    }

    /* 切换走 */
    schedule();
}

void process_reap(process *p)
{
    /* 释放线程、capability、文件、地址空间 */
    list_node *n;
    while ((n = list_pop_front(&p->threads))) {
        thread *t = CONTAINER_OF(n, thread, proc_link);
        /* 栈是 pmm_alloc_pages(KSTACK_PAGES) 要来的，必须整段还回去；
         * 只 free 一页会让另外 3 页永久泄漏。 */
        if (t->kstack_base)
            pmm_free_pages(VIRT_TO_PHYS((void *)t->kstack_base), KSTACK_PAGES);
        /* thread 在 slab，简化不释放 */
    }
    if (p->handles) {
        for (u32 i = 0; i < p->handle_count; i++)
            if (p->handles[i].obj) kobject_unref_and_test(p->handles[i].obj);
        kfree(p->handles);
    }
    if (p->files) {
        for (u32 i = 0; i < p->file_count; i++)
            if (p->files[i] && p->files[i]->vn)
                p->files[i]->vn->ops->unref(p->files[i]->vn);
        kfree(p->files);
    }
    vm_space_destroy(p->space);
    {
        uptr f = spin_lock_irqsave(&g_procs_lock);
        list_remove(&g_procs, &p->all_link);
        spin_unlock_irqrestore(&g_procs_lock, f);
    }
    if (p->parent) {
        uptr f = spin_lock_irqsave(&p->parent->lock);
        list_remove(&p->parent->children, &p->child_link);
        spin_unlock_irqrestore(&p->parent->lock, f);
    }
    kmem_cache_free(process_cache, p);
}

int process_wait(process *parent, u32 *pid_out, int *status_out)
{
    if (!parent) return REYNUX_EINVAL;
    for (;;) {
        /* 扫描与「登记睡觉」同在 parent->lock 内，配合 process_exit 的
         * 设值+唤醒，缺口被彻底关掉（见 process_exit 的注释）。 */
        uptr f = spin_lock_irqsave(&parent->lock);
        LIST_FOR_EACH(n, &parent->children) {
            process *c = CONTAINER_OF(n, process, child_link);
            if ((c->exit_reason & EXIT_EXITED) && !c->waited) {
                c->waited = 1;
                if (pid_out) *pid_out = c->pid;
                if (status_out) *status_out = c->exit_reason & EXIT_STATUS_MASK;
                spin_unlock_irqrestore(&parent->lock, f);
                process_reap(c);
                return 0;
            }
        }
        thread *self = current_thread();
        self->state = TS_WAITING;
        spin_unlock_irqrestore(&parent->lock, f);
        schedule();
    }
}

thread *thread_create(process *p, u64 entry, u64 stack_top, u64 arg)
{
    extern kmem_cache *thread_cache;
    thread *t = kmem_cache_alloc(thread_cache);
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->proc = p;
    t->tid = process_alloc_pid();
    t->state = TS_SUSPENDED;
    t->se.weight = 1024;
    t->se.slice = BASE_SLICE_NS;
    t->user_entry = entry;
    t->entry_arg = arg;
    strncpy(t->name, p ? "uthr" : "kth", sizeof(t->name) - 1);

    paddr_t pa = pmm_alloc_pages(KSTACK_PAGES);
    if (!pa) return NULL;
    t->kstack_base = (u64)PHYS_TO_VIRT(pa);
    t->kstack = t->kstack_base + KSTACK_PAGES * PAGE_SIZE;
    t->user_rsp = stack_top ? stack_top : (REYNUX_USER_STACK_TOP - 8);

    u64 *sp = (u64 *)t->kstack;
    sp -= 7;
    sp[6] = (u64)new_thread_entry;
    sp[5] = sp[4] = sp[3] = sp[2] = sp[1] = sp[0] = 0;
    t->ctx_rsp = (u64)sp;

    if (p) {
        uptr f = spin_lock_irqsave(&p->lock);
        list_push_back(&p->threads, &t->proc_link);
        spin_unlock_irqrestore(&p->lock, f);
    }
    return t;
}

void thread_destroy(thread *t)
{
    if (t->kstack_base)
        pmm_free_pages(VIRT_TO_PHYS((void *)t->kstack_base), KSTACK_PAGES);
    /* slab 释放略 */
}

/* --------------------------------------------------------------------------
 * exec 的 argv 传递
 *
 * v0.1 里 SYS_EXEC 把 argv 写死成 NULL，exec_arg 恒为 0 —— 于是任何被 exec
 * 起来的程序都拿不到参数。"shell 能把参数交给它启动的程序"是操作系统的底线
 * 能力（没有它连 `cat 文件` 都做不到），所以这里把它补齐。
 *
 * 两个必须小心的地方：
 *   1. argv 指向的是**旧地址空间**里的用户字符串。process_exec 第一步就
 *      换页表并销毁旧空间，所以字符串必须由调用方（syscall.c）事先拷进
 *      内核缓冲。这里拿到的 ptr 数组是内核内存。
 *   2. 写新用户栈不能走 memcpy(用户虚拟地址) —— 那要靠缺页懒分配，而
 *      spawn_init() 是在 kmain 上下文里调的（current_thread()->proc 为 NULL），
 *      缺页处理会直接放弃。改用 vm_prefault 显式落实页面，通过内核直映写。
 * ------------------------------------------------------------------------ */

/* 往用户地址写 n 字节（跨页安全，页面自己落实）。返回 0 / -1。 */
static int upoke(vm_space *sp, u64 va, const void *src, u64 n)
{
    const u8 *s = src;
    while (n) {
        void *pg = vm_prefault(sp, va);
        if (!pg) return -1;
        u64 off = va & PAGE_OFF_MASK;
        u64 chunk = MIN(n, PAGE_SIZE - off);
        memcpy((u8 *)pg + off, s, chunk);
        va += chunk; s += chunk; n -= chunk;
    }
    return 0;
}

#define EXEC_MAX_ARGS (REYNUX_EXEC_MAX_ARGV + 8)

/* 新栈布局（从栈顶向下长）：
 *     高地址  [ "argv[n-1]" ... "argv[0]" ]        字符串本体
 *             [ &argv[0] ... &argv[n-1], NULL ]    指针数组
 *             [ 16 字节空隙 ]                       <- 入口 RSP
 * 入口处 RDI = 指针数组首地址，用户态写 `_start(char **argv)` 即可。
 * 返回 0 表示布局失败（调用方退回"无参数"）。 */
static u64 exec_build_argv(vm_space *sp, const char *path,
                           const char *const *argv)
{
    const char *av[EXEC_MAX_ARGS];
    int argc = 0;
    if (argv) {
        while (argv[argc] && argc < EXEC_MAX_ARGS - 1) { av[argc] = argv[argc]; argc++; }
    }
    if (argc == 0) { av[0] = path; argc = 1; }   /* 无参数时合成 argv[0] */

    const u64 lo = REYNUX_USER_STACK_TOP - USTACK_PAGES * PAGE_SIZE;
    u64 top = REYNUX_USER_STACK_TOP;
    u64 ptrs[EXEC_MAX_ARGS];

    for (int i = argc - 1; i >= 0; i--) {
        u64 len = strlen(av[i]) + 1;
        top -= len;
        if (top < lo + 512) return 0;
        if (upoke(sp, top, av[i], len) < 0) return 0;
        ptrs[i] = top;
    }

    u64 arr = ALIGN_DOWN(top - (u64)(argc + 1) * 8, 16);
    if (arr < lo + 256) return 0;
    for (int i = 0; i < argc; i++)
        if (upoke(sp, arr + (u64)i * 8, &ptrs[i], 8) < 0) return 0;
    u64 zero = 0;
    if (upoke(sp, arr + (u64)argc * 8, &zero, 8) < 0) return 0;
    return arr;
}

/* process_exec：从 VFS 加载 ELF 替换当前进程映像 */
int process_exec(process *p, const char *path, const char *const *argv)
{
    /* 打开文件，读入内存（v0.1：整文件读入内核缓冲）*/
    int fd;
    if (vfs_open(p, path, O_RDONLY, &fd) < 0) {
        klog(7,"[exec] open '%s' failed\n", path);
        return -1;
    }
    u64 fsize = 0;
    int ty;
    vfs_stat(p, path, &fsize, &ty);
    if (fsize == 0 || fsize > (8 << 20)) {
        klog(7,"[exec] '%s': bad size=%llu type=%d\n", path, fsize, ty);
        return -1;
    }
    void *img = kmalloc(fsize);
    if (!img) { klog(7,"[exec] oom for %llu bytes\n", fsize); return -1; }
    u64 off = 0;
    while (off < fsize) {
        int n = vfs_read(p, fd, (char *)img + off, MIN(4096, fsize - off));
        if (n <= 0) break;
        off += n;
    }
    vfs_close(p, fd);
    if (off != fsize)
        klog(7,"[exec] short read: got %llu/%llu\n", off, fsize);

    /* 销毁旧地址空间，建立新的（先切到新 PML4 再销毁旧的）*/
    vm_space *old = p->space;
    p->space = vm_space_create();
    vm_space_switch(p->space);
    vm_space_destroy(old);

    u64 entry;
    if (elf_load(p, img, fsize, &entry, NULL) < 0) {
        klog(7,"[exec] elf_load failed (size=%llu)\n", fsize);
        kfree(img);
        return -1;
    }
    kfree(img);

    /* 用户栈：映射一页（v0.1）*/
    vmo *stk = vmo_create(USTACK_PAGES * PAGE_SIZE);
    vm_region *sr = vm_map(p->space, REYNUX_USER_STACK_TOP - USTACK_PAGES * PAGE_SIZE,
                           USTACK_PAGES * PAGE_SIZE,
                           VM_PROT_R | VM_PROT_W, VM_STACK | VM_FIXED, stk, 0);
    vmo_unref(stk);
    (void)sr;

    /* 程序名（ps 显示用）：取被执行路径的 basename。
     * 放在装载成功之后才写 —— 装载失败时进程还在跑旧映像，comm 也该保持旧值。 */
    {
        const char *b = path;
        for (const char *q = path; *q; q++)
            if (*q == '/') b = q + 1;
        strncpy_safe(p->comm, sizeof(p->comm), b);
    }

    /* 设置 exec 暂存：syscall 路径会据此修改陷入帧 */
    extern u64 exec_entry, exec_rsp, exec_arg;
    exec_entry = entry;
    u64 argp = exec_build_argv(p->space, path, argv);
    exec_arg = argp;
    /* 16 字节对齐的栈指针；argp 为 0（布局失败）时退回原来的行为。 */
    exec_rsp = argp ? (argp - 16) : (REYNUX_USER_STACK_TOP - 8);

    /* 信号状态：上面刚把整个用户态映像换掉，旧的处理函数地址全部失效，
     * 必须复位（POSIX 语义）。被忽略的信号保留。
     *
     * **跳板页必须重新映射**：exec 在函数开头就换了一张新页表
     * （vm_space_create + vm_space_switch），旧的那张连同跳板一起被销毁了。 */
    signal_reset_on_exec(p);
    int trc = signal_setup_trampoline(p);
    if (trc < 0) {
        klog(5, "[exec] sigtrampoline map failed (%d)\n", trc);
        return trc;
    }
    return 0;
}

/* fork_setup_child_frame 已合并进 process_fork */
