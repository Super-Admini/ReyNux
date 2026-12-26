/*
 * ReyNux Kernel — 核心对象与子系统接口
 *
 * ReyNux 的设计主张（v0.1 "Core"）：
 *   1. 内核资源统一为 kobject，用户态仅能通过 per-process 的
 *      capability（句柄）访问：handle = (generation << 20) | index，
 *      代数计数天然免疫 use-after-free。
 *   2. EEVDF 风格公平调度（vruntime + deadline + weight），per-CPU runqueue。
 *   3. IPC 同步 rendezvous（endpoint）+ 异步位通知（channel），capability
 *      可随消息传递（seL4/fuchsia 血统，但实现仅数百行）。
 *   4. VMO（虚拟内存对象）统一匿名/文件页后备；fork 走 COW。
 */
#pragma once
#include "reynux/types.h"
#include "reynux/bootinfo.h"
#include "reynux/x86_64.h"
#include "reynux/syscall.h"

/* ============================================================ 前向声明 */
struct thread;
struct process;
struct kobject;
struct vm_space;
struct vmo;
struct vnode;
struct file;

/* ============================================================== 常量 */
/*
 * CPU 上限。128 是"够用 + 不浪费"的折中：
 *   - xAPIC（本内核用的模式）的目标 ID 字段只有 8 位，所以能寻址的上限
 *     本来就是 256；取 128 留出一半余量给"固件把 APIC ID 排得很稀"的机器。
 *   - 每 CPU 的固定开销：cpu 结构 ~256B + 一个 idle 线程的内核栈 16KB，
 *     128 核 ≈ 2MB .bss + 2MB 内核栈，对 256GB 目标机器毫无压力。
 *   - 超过 128 而 APIC ID 仍在 255 以内时，smp_init 会明确打印
 *     "超上限，只启动前 N 个"，不会静默截断。
 * 注意 gdt[] 大小 = 5 + 2*MAX_CPUS（每 CPU 一个 16 字节 TSS 描述符），
 * cpu_table、need_resched_flags、acpi 的 cpu_apic_ids 都跟着这个宏走。
 */
#define MAX_CPUS        128
/* xAPIC 的目标 ID 只有 8 位；ID ≥ 256 的 CPU 需要 x2APIC（本内核未实现）。
 * 这个常量用于在发送 IPI 前做边界检查 —— 不做检查的后果是
 * `apic_id << 24` 悄悄溢出成 0，等于把 IPI 发给**自己**（BSP）。 */
#define MAX_APIC_ID     255
#define KSTACK_PAGES    4                    /* 内核栈 16KB */
#define USTACK_PAGES    8                    /* 用户主栈默认 32KB（可增长） */
#define HANDLE_MAX_BITS 20
#define HANDLE_MAX      (1u << HANDLE_MAX_BITS)
#define HANDLE_GEN_MASK 0xFFFu
#define HANDLE_IDX_MASK (HANDLE_MAX - 1)
#define MAX_HANDLES_PER_PROC 256             /* 起始句柄表容量，可扩 */

/* 路径长度上限（进程 cwd、syscall 路径参数都用它）*/
#define REYNUX_PATH_MAX 128

#define BASE_SLICE_NS (4 * 1000000ULL)       /* 调度基准时间片 */
#define NICE0_LOAD    1024

/* 内核对象类型 */
enum kobj_type {
    KOBJ_INVALID    = 0,
    KOBJ_THREAD     = 1,
    KOBJ_PROCESS    = 2,
    KOBJ_ENDPOINT   = 3,
    KOBJ_CHANNEL    = 4,
    KOBJ_VMO        = 5,
};

/* 句柄权限位 */
#define CAP_READ       BIT(0)
#define CAP_WRITE      BIT(1)
#define CAP_GRANT      BIT(2)    /* 允许把该句柄发给别的进程 */
#define CAP_ALL        0x7

/* 线程状态 */
enum thread_state {
    TS_READY = 0,     /* 在 runqueue 中 */
    TS_RUNNING,
    TS_WAITING,
    TS_SUSPENDED,
    TS_DEAD,
};

/* 退出原因 */
#define EXIT_STATUS_MASK 0xFF
#define EXIT_KILLED      0x100
/* 「已退出」必须是独立的一位，不能靠 exit_reason != 0 判断：
 * exit(0) 是完全合法的退出码，低 8 位全是 0，和「还没退出」的值一模一样。
 * 本机就是这么挂的 —— fork 之后父进程的 wait() 永远等不到子进程，
 * 因为子进程用 exit(0) 退出，在 process_wait 眼里它"还活着"。
 * 之前 OOBE 里那句 `if (c->exit_reason != 0 && !c->waited)` 就是踩的这里。 */
#define EXIT_EXITED      0x200

/* ============================================================ kobject
 * 必须定义在所有「按值内嵌 struct kobject hdr」的结构（vmo / endpoint /
 * channel / thread / process）之前，否则那些字段是不完整类型。
 * 原先它被放在文件末尾，导致整份头文件无法编译。
 */
struct kobject {
    u8        type;
    u8        _pad[3];
    atomic32  refs;
    u16       gen;          /* 分配世代（调试/句柄校验）*/
};

/* ============================================================== VMO */
enum vmo_type {
    VMO_ANON = 0,     /* 懒分配匿名页 */
    VMO_PHYS,         /* 直接映射物理范围（设备/帧缓冲） */
};

typedef struct vmo {
    struct kobject hdr;       /* KOBJ_VMO */
    u8       _pad[7];
    u8       type;            /* VMO_ANON / VMO_PHYS */
    u64      size;            /* 字节，页对齐 */
    paddr_t *frames;          /* VMO_ANON：页帧表（懒分配，0 = 未分配） */
    paddr_t  phys_base;       /* VMO_PHYS */
    spinlock lock;
} vmo;

vmo *vmo_create(u64 size);
vmo *vmo_create_phys(paddr_t base, u64 size);
void vmo_ref(vmo *v);
void vmo_unref(vmo *v);
paddr_t vmo_fault_page(vmo *v, u64 offset);

/* ============================================================ 地址空间 */
#define VM_PROT_R   BIT(0)
#define VM_PROT_W   BIT(1)
#define VM_PROT_X   BIT(2)
#define VM_SHARED   BIT(8)
#define VM_STACK    BIT(9)
#define VM_FIXED    BIT(10)

typedef struct vm_region {
    rb_node  rb;            /* 按 vstart 排序（红黑树） */
    u64      vstart, vend;  /* [vstart, vend) */
    u32      prot;
    u32      flags;
    vmo     *vmo;           /* 后备（NULL 不出现——匿名也用 VMO） */
    u64      offset;        /* vmo 内起始偏移 */
    list_node proc_link;    /* process->vmr_list */
} vm_region;

typedef struct vm_space {
    paddr_t  pml4;
    rb_root  regions;       /* vm_region 树 */
    u64      brk_hint;      /* mmap 分配游标 */
    u32      refcnt;        /* 共享（fork COW 前共享页表？v0.1 直接复制+标 COW） */
    u32      n_user_pages;  /* 驻留用户页数（present 用户 PTE 计数，批5 记账）。
                             * map_user_page 成功 +1、vm_unmap 清一条 PTE -1；
                             * COW 换页不改计数（PTE 还是一条）。RSS 即此值。 */
} vm_space;

vm_space *vm_space_create(void);
void      vm_space_destroy(vm_space *sp);
vm_region *vm_map(vm_space *sp, u64 hint, u64 size, u32 prot, u32 flags,
                  vmo *backing, u64 offset);
int       vm_unmap(vm_space *sp, u64 vaddr, u64 size);
vm_region *vm_find_region(vm_space *sp, u64 vaddr);
int       vm_handle_fault(vaddr_t addr, u64 err_code);
paddr_t   vm_space_pml4(vm_space *sp);
void      vm_space_switch(vm_space *sp);

/* ============================================================ 进程/线程 */
typedef struct process {
    struct kobject hdr;      /* KOBJ_PROCESS */
    u32     pid;
    vm_space *space;
    list    threads;         /* thread::proc_link */
    spinlock lock;

    /* capability 表 */
    struct hslot {
        struct kobject *obj;
        u16  gen;
        u8   rights;
    } PACKED *handles;
    u32     handle_count;
    u32     handle_cap;

    /* 文件表 */
    struct file **files;
    u32     file_count;
    u32     file_cap;

    struct process *parent;
    list     children;
    list_node child_link;
    int      exit_reason;    /* 低 8 位退出码 | EXIT_KILLED */
    int      waited;         /* 已被 wait 收割 */
    /* 工作目录（绝对路径，以 NUL 结尾）。
     * 放在进程上而不是让每个程序自己记：exec 会换掉整个用户态映像，
     * 但"我在哪个目录下"必须活下来 —— 否则 `cd /etc` 之后跑任何外部命令，
     * 它都会在根目录下找相对路径。fork 时子进程继承。 */
    char     cwd[REYNUX_PATH_MAX];

    /* 程序名（最长 15 字符 + NUL，和 Linux 的 TASK_COMM_LEN 一致）。
     * 由 process_exec 从被执行的路径取 basename 填上，父进程 fork 时继承。
     * ps 要显示"哪一行是哪个人"就得有这个东西 —— pid 是给机器看的，
     * 名字是给人看的。 */
    char     comm[16];

    /* 有效用户 ID。
     *
     * 内核原先**不记录 uid** —— 身份只存在于用户态的 /etc/passwd 与
     * lib/account.c 里，内核完全不知道"当前是谁"。这在只读系统上没问题，
     * 但写整盘这种能毁掉机器的操作必须在内核里判权限，而内核手里
     * 必须有 uid 才谈得上判。
     *
     * 值的来源：init 在做完认证后通过 SYS_SETUID 显式设置（只有 uid 0
     * 能调），fork 时子进程继承。用户态拿到的身份因此是内核认可的，
     * 不是用户态自称的。
     * 初始值 0：内核直接 exec 起来的 init 天然是 root（它就是登录管理器）。
     */
    u32      uid;
    u32      gid;

    /* ---- 信号状态 -------------------------------------------------------
     * sig_pending：位图，bit N = 信号 N 待投递。用位图而不是队列：
     *   同一信号连续来两次本来就只需要投递一次（POSIX 允许合并），
     *   而位图让"投递"变成一次原子读改写，不用锁。
     * sig_ignore：位图，被显式忽略的信号。SIGKILL 永远不查这张表。
     * sig_handler：下标即信号号；0=SIG_DFL 1=SIG_IGN，其它是用户函数地址。
     *
     * 为什么放在 process 而不是 thread 上：信号是"发给进程"的（POSIX 语义），
     * 而本内核一个进程可以有多个线程。任意一个线程在系统调用返回时都会
     * 替整个进程把信号处理掉 —— 这与"fork/exec 时信号状态如何继承"是同一
     * 套语义，放在进程上最省事也最不容易分叉。
     */
    u64      sig_pending;
    u64      sig_ignore;
    u64      sig_handler[REYNUX_NSIG];

    /* 正在执行用户处理函数（sigreturn 还没回来）。用于拦住"处理函数里再被
     * 同一个信号打断"造成的无限套娃 —— 本版不做信号屏蔽字，用这个标记
     * 把当前信号在处理期间临时挡住。 */
    u64      sig_in_handler;

    /* 全系统进程链表（thread.c 里 g_procs 的节点）。
     * SYS_PROCLIST 靠它枚举：内核只提供"看一眼"的能力，
     * 整理成表格是用户态 ps 的事。 */
    list_node all_link;
} process;

typedef struct sched_entity {
    rb_node  rb;
    u64      vruntime;
    u64      deadline;
    u64      slice;
    s32      weight;
    u32      on_rq;
} sched_entity;

typedef struct thread {
    struct kobject hdr;      /* KOBJ_THREAD   +0  */
    process *proc;           /* NULL = 内核线程  +16 */
    u32      tid;            /* +24 */
    u32      state;          /* enum thread_state  +28 */
    u64     kstack;          /* 内核栈顶（虚拟，HHDM） +32 */
    u64     kstack_base;     /* +40 */
    u64     ctx_rsp;         /* switch_to 保存点 +48 */

    sched_entity se;         /* +56 */

    list_node proc_link;     /* process->threads */
    list_node wait_link;     /* 挂在等待队列 */
    struct wait_queue *waiting_on;
    int      wait_result;
    u64     entry_arg;      /* 用户线程入口参数 / 内核线程 arg */
    u64     user_entry;     /* 用户线程入口（首次进入用） */
    u64     user_rsp;       /* 用户线程首次进入时的栈指针 */

    char     name[24];
} thread;

STATIC_ASSERT(offsetof(thread, hdr) == 0, "thread.hdr");
STATIC_ASSERT(offsetof(thread, proc) == 16, "thread.proc");
STATIC_ASSERT(offsetof(thread, kstack) == 32, "thread.kstack");
STATIC_ASSERT(offsetof(thread, ctx_rsp) == 48, "thread.ctx_rsp");
STATIC_ASSERT(offsetof(thread, se) == 56, "thread.se");

/* ============================================================ 等待队列 */
/* channel 按值内嵌 wait_queue，所以这里必须是完整定义而不是前向声明。
   waiters 挂 thread::wait_link，锁由 spinlock.c 的 wq_* 操作。 */
typedef struct wait_queue {
    spinlock lock;
    list     waiters;
} wait_queue;

void wq_init(wait_queue *wq);
void wq_wait_locked(wait_queue *wq);         /* 调用前已 wq->lock 持有，原子地放锁+睡眠 */
int  wq_wait(wait_queue *wq);
void wq_wake_one(wait_queue *wq);
void wq_wake_all(wait_queue *wq);

/* ================================================================ IPC */
#define IPC_WORDS 8

typedef struct ipc_kmsg {
    u64 words[IPC_WORDS];    /* 小消息内联 */
    u64 caps[4];             /* 转移的 capability（handle 值，0 = 无）*/
    u32 n_caps;
    u32 _pad;
} ipc_kmsg;

typedef struct endpoint {
    struct kobject hdr;      /* KOBJ_ENDPOINT */
    spinlock lock;
    list senders;            /* 阻塞的发送者（thread::wait_link）*/
    list receivers;          /* 阻塞的接收者 */
} endpoint;

#define CHANNEL_BITS 64
typedef struct channel {
    struct kobject hdr;      /* KOBJ_CHANNEL */
    spinlock lock;
    atomic64 pending;        /* 异步位掩码 */
    wait_queue wq;
} channel;

/* ================================================================ VFS */
typedef struct vnode_ops {
    int  (*read)(struct vnode *vn, void *buf, u64 off, u64 len);
    int  (*write)(struct vnode *vn, const void *buf, u64 off, u64 len);
    int  (*lookup)(struct vnode *dir, const char *name, u32 len, struct vnode **out);
    int  (*create)(struct vnode *dir, const char *name, u32 len, int type, struct vnode **out);
    int  (*unlink)(struct vnode *dir, const char *name, u32 len);
    int  (*readdir)(struct vnode *dir, u64 idx, char *name, u32 name_sz, int *type);
    /* 截断到指定长度（只支持缩短）。没有它就实现不了 O_TRUNC，而 O_TRUNC 是
     * "覆盖写一个更短的文件"的唯一正确做法：不清旧长度的话，新内容后面会
     * 拖着一截上一次的老数据 —— 记事本存盘、包管理器写数据库都会踩到。 */
    int  (*truncate)(struct vnode *vn, u64 size);
    void (*ref)(struct vnode *vn);
    void (*unref)(struct vnode *vn);
    /* ReyNux 3.0 增补（只追加不重排）。未实现的 FS 留 NULL：
     * chmod/getmode 支撑权限位与 statx；link 支撑硬链接（仅限本 FS 内）。 */
    int  (*chmod)(struct vnode *vn, u32 mode);
    int  (*getmode)(struct vnode *vn, u32 *mode, u32 *uid, u32 *nlink);
    int  (*link)(struct vnode *dir, const char *name, u32 len, struct vnode *target);
} vnode_ops;

#define VN_DIR  1
#define VN_FILE 2
#define VN_DEV  3

typedef struct vnode {
    const vnode_ops *ops;
    u32 type;
    atomic32 refs;
    u64 size;
    void *priv;              /* fs 私有数据 */
    list_node link;          /* 全局 vnode 缓存链（devfs 等用）*/
} vnode;

typedef struct file {
    vnode *vn;
    u64    offset;
    u32    flags;            /* O_RDONLY… */
    u32    fd;
} file;

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  4
#define O_TRUNC  8

int  vfs_open(process *p, const char *path, u32 flags, int *out_fd);
/* 把一个已存在的 vnode 装进进程文件表（管道、未来的 socket/设备用）。
 * vfs_open 走的是路径；管道没有路径，只能从这里进 fd 表。 */
int  vfs_alloc_file(process *p, vnode *vn, u32 flags, int *out_fd);
int  vfs_dup2(process *p, int oldfd, int newfd);
int  vfs_chdir(process *p, const char *path);
int  vfs_read(process *p, int fd, void *buf, u64 len);
int  vfs_write(process *p, int fd, const void *buf, u64 len);
int  vfs_close(process *p, int fd);
int  vfs_lseek(process *p, int fd, s64 off, int whence, u64 *out);
int  vfs_stat(process *p, const char *path, u64 *size, int *type);
/* 目录与文件管理（ReyaiOS 用户空间依赖，见 SYS_READDIR/MKDIR/UNLINK） */
int  vfs_readdir(process *p, const char *path, u64 idx,
                 char *name, u32 name_sz, int *type);
int  vfs_mkdir(process *p, const char *path);
int  vfs_unlink(process *p, const char *path, int allow_dir);

/* ------ ReyNux 3.0：挂载表 / statx / chmod / 硬链接 ------ */
/* 把 fs 根 vnode 盖在一个目录 vnode 上（目前只挂不卸）。 */
int  vfs_mount_at(vnode *where, vnode *root);
/* 扩展 stat：mode 为 POSIX 风格（类型位|权限位），FS 不支持时 mode=0。 */
int  vfs_statx(process *p, const char *path, u64 *size, int *type,
               u32 *mode, u32 *uid, u32 *nlink);
int  vfs_chmod(process *p, const char *path, u32 mode);
int  vfs_link(process *p, const char *oldpath, const char *newpath);

void reynuxfs_init(void);          /* 磁盘 FS：格式化（如需）并挂到 /disk */
vnode *ramfs_create_path(const char *path, int type);

/* 用户指针校验：逐页走当前页表，要求 present+USER；need_write 再要求
 * WRITABLE。copy_from_user/copy_to_user 的安全地基。 */
int  vm_user_range_ok(u64 addr, u64 len, int need_write);

/* 查当前地址空间用户虚拟地址的叶 PTE（不创建）——#PF 侧 SMAP 违规甄别用 */
u64 *vm_user_pte_lookup(u64 addr);

/* ============================================================== 管道
 * 内核里的字节流对象：一端写、一端读，中间一个环形缓冲。
 * 为什么要在内核里做（而不是让 shell 拿临时文件中转）：
 *   "cmd1 | cmd2" 的语义是**并发** —— cmd1 边产边给，cmd2 边收边处理。
 *   用临时文件就退化成"cmd1 全部跑完、落盘，cmd2 再从头读"，`yes | head -3`
 *   这类会直接挂死，`tail -f` 这类永远不成立。
 * 两端的引用计数决定 EOF：写端全部关闭后，读端读到 0 字节（EOF）而不是
 * 永远阻塞；读端全部关闭后，写端拿到 -EPIPE。
 */
int  pipe_create(process *p, int *out_rd_fd, int *out_wr_fd);

/* 供 ramfs/devfs 实现挂载 */
void vfs_register_root(vnode *root);
vnode *vfs_root(void);
int  vfs_resolve(const char *path, vnode **out, vnode **parent_out,
                 const char **name_out, u32 *name_len);

/* ================================================================ CPU */
typedef struct cpu {
    struct cpu *self;        /* GS:0 → 自身 */
    u64      scratch_rsp;    /* GS:8 syscall/任务切换临时存用户 rsp */
    u32      apic_id;        /* +16 */
    u32      idx;            /* +20 */
    thread *cur;             /* +24 */
    thread *idle;            /* +32 */
    rb_root  rq;             /* EEVDF runqueue */
    u64      min_vruntime;
    u64      last_tick;      /* 上次调度 tick（ns） */
    spinlock rq_lock;
    tss_entry tss;
    u64      tsc_hz;
    u64      timer_ticks;
    /* 装配中断/syscall 之后读回的 CS。Boot loader 按自己的 GDT 把 CPU 送进
     * 长模式，而内核随后会用 lgdt 换上**自己的** GDT —— 此时 CS 里那个
     * 选择子就按新表解释了。两者槽位语义不一致时，代码照跑（CPL 不变），
     * 但第一次 iretq 恢复 CS 就 #GP。这个字段让"不变量是否成立"变成一行
     * 可打印的事实，而不是靠推理。（见 kernel/interrupts.c 的说明）*/
    u16      cs;
    u16      _pad_cs;
} cpu;

STATIC_ASSERT(offsetof(cpu, self) == 0, "cpu.self");
STATIC_ASSERT(offsetof(cpu, scratch_rsp) == 8, "cpu.scratch");
STATIC_ASSERT(offsetof(cpu, cur) == 24, "cpu.cur");

extern cpu cpu_table[MAX_CPUS];
extern u32 n_cpus_online;

static inline cpu *this_cpu(void)
{
    cpu *c;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(c));
    return c;
}
static inline thread *current_thread(void) { return this_cpu()->cur; }

/* ============================================================ 调度器 */
void sched_init(void);
void sched_start(void);
/* 准备 CPU idx 的 idle 线程（幂等）。smp_init() 必须在发 INIT 之前调用它，
 * 因为 AP 的初始栈就是 idle->kstack。 */
thread *sched_ensure_idle(u32 idx);
/* CPU 空闲本体（sti+hlt）。也是 BSP/AP 引导线程的收尾去处：
 * kmain 与 smp_ap_main 把控制权交给调度器之后直接落到这里。
 * 它不返回。**空闲绝不能 cli+hlt** —— 见 kernel/sched.c 的实现说明。 */
NORETURN void idle_loop(void *arg);
void sched_enqueue(thread *t);
void sched_dequeue(thread *t);
void schedule(void);
void sched_tick(u64 now_ns);
void wakeup_thread(thread *t);
void sched_set_need_resched(void);
/* 系统调用/异常返回用户态之前的抢占点。
 * 参数是**将要 iretq 回去的那一帧**：信号投递要在返回用户态之前改写
 * rip/rsp 才能真正生效，所以这里必须拿到帧而不只是"要不要调度"。
 * 全内核只有一个调用点（idt.asm:syscall_entry）—— 这也是信号唯一的投递点。 */
void sched_resched_point(regs *r);
NORETURN void kthread_exit(void);

typedef void (*kthread_fn)(void *arg);
thread *kthread_create(const char *name, kthread_fn fn, void *arg);
int     thread_start(thread *t);

/* 时间 */
void time_init(void);
u64     time_uptime_ns(void);
u64     tsc_to_ns(u64 tsc);
u64     time_tsc_hz(void);      /* BSP 校准出的 TSC 频率，供 AP 沿用 */
void    time_delay_ms(u64 ms);
int     timer_call_after(void (*fn)(void *), void *arg, u64 ns);

/* ============================================================ 内存 */
void pmm_init(bootinfo *bi);
/* 页引用计数表。**必须在 vmm_init() 之后调用** —— 它要占用大面积普通内存，
 * 而 vmm_init 之前 HHDM 只覆盖低 1GB。详见 kernel/pmm.c 的文件头。 */
void pmm_init_refcnt(void);
paddr_t pmm_alloc_page(void);
paddr_t pmm_alloc_zeroed(void);
/* 只在 [0, limit) 内分配（不动 hint 游标）。供 vmm_init 补建 HHDM 页表：
 * 那时 HHDM 还没铺开，拿到的页必须在已映射范围内。 */
paddr_t pmm_alloc_page_below(paddr_t limit);
paddr_t pmm_alloc_zeroed_below(paddr_t limit);
void    pmm_free_page(paddr_t pa);
u64     pmm_total_bytes(void);
u64     pmm_free_bytes(void);
u64     pmm_memtop(void);
/* 连续多页（内核栈等需物理连续） */
paddr_t pmm_alloc_pages(u32 n);
void    pmm_free_pages(paddr_t pa, u32 n);
/* 页引用计数（COW / 共享映射） */
void pmm_ref_page(paddr_t pa);
int  pmm_unref_page(paddr_t pa);   /* 返回 1 = 引用归零，可释放 */
u32  pmm_page_refs(paddr_t pa);

void heap_init(void);
void *kmalloc(u64 size);
void *kzalloc(u64 size);

/* 内核内存统计（批5）。slab 三项在 heap_lock 内取样；kmap 页数在
 * kvmap_lock 内取样。诊断数据，不要求跨 CPU 精确快照。 */
void heap_stats(u64 *slab_used, u64 *slab_objs, u32 *slab_pages);
u32  vm_kmap_in_use_pages(void);
void  kfree(void *p);
void *kvalloc(u64 size);          /* 页级对齐分配 */

void vmm_init(void);              /* 完善 HHDM 映射到全部物理内存 */
int  vmm_map_mmio(paddr_t phys, u64 size);  /* 把设备 MMIO 补映射进 HHDM */
/* 预置某个用户地址所在页（分配帧 + 装进页表），返回该页的**内核直映指针**。
 * 给 exec 铺 argv 用：那一刻既不能靠 #PF 懒分配（spawn_init 是在 kmain 的
 * 上下文里调的，current_thread()->proc == NULL，故障处理会直接放弃），
 * 也不想让内核去 memcpy 一个用户虚拟地址（同样依赖缺页路径）。 */
void *vm_prefault(vm_space *sp, u64 vaddr);
void *vm_kmap_pages(u64 npages);  /* 内核 vmap：连续虚拟 + 离散物理页 */
void vm_kunmap(void *va, u64 npages);
u64 *vmm_walk(u64 *pml4, u64 vaddr, int create);   /* 暴露给 fork */
void vm_space_fork_cow(vm_space *dst, vm_space *src);  /* fork COW 拷贝 */

/* slab 对象缓存 */
typedef struct kmem_cache kmem_cache;
kmem_cache *kmem_cache_create(const char *name, u32 obj_size);
void       *kmem_cache_alloc(kmem_cache *c);
void        kmem_cache_free(kmem_cache *c, void *obj);
void        kmem_cache_destroy(kmem_cache *c);

/* ============================================================ 进程管理 */
void procs_init(void);
process *process_create(process *parent);
process *process_fork(process *parent, regs *r);
int  process_exec(process *p, const char *path, const char *const *argv);
void process_exit(process *p, int code);

/* ============================================================ 信号 */
/* 异步投递：任何上下文（含 IRQ）都能调。只置位，不做事 ——
 * 真正的投递发生在目标进程下一次"系统调用返回用户态"之前。
 * 返回 0 / -errno（-ESRCH 无此进程，-EPERM 权限不足）。 */
int  signal_send(process *p, int sig);
/* 由 pid 找进程再投递，给系统调用与 Ctrl+C 用。 */
int  signal_send_pid(u32 pid, int sig);
/* 投递点本体：在返回用户态之前处理本进程的待决信号。
 * 可能**不返回**（默认动作是终止时走 process_exit）。 */
void signal_deliver(regs *r);
/* 前台进程登记：Ctrl+C 发给它，0 = 清空。 */
void signal_set_foreground(u32 pid);
/* 键盘 IRQ 收到 Ctrl+C 时调用：有前台进程就发 SIGINT，否则返回 0 表示
 * "没人接管，照旧走行编辑器"。 */
int  signal_foreground_int(void);
/* 进程创建/替换时的信号状态初始化。 */
void signal_init_proc(process *p);
void signal_reset_on_exec(process *p);
/* 给用户进程装好 sigreturn 跳板页。失败返回 -errno。 */
int  signal_setup_trampoline(process *p);
/* 跳板页里"异常退出桩"的地址：内核改写 iretq 帧时把 rip 指到这里，
 * 让用户态自己走一条 SYS_EXIT（见 kernel/signal.c 的说明）。 */
u64  signal_fault_exit_va(void);
/* 用户态异常（#UD/#GP/用户态#PF…）→ 改写 iretq 帧让用户进程自己退出，
 * 而不是 panic 掉整个内核。返回 1 = 已接管，0 = 来自内核态（调用方照旧 panic）。 */
int  signal_user_exception(regs *r, u32 vec);
/* 本进程是否有"必定会杀死自己"的待决信号（给阻塞读用，见 kernel/console.c）。 */
int  signal_kill_pending(void);
/* 唤醒一个在等控制台输入的读者（信号置位时调，见 kernel/console.c）。 */
void console_wake_readers(void);
/* SYS_SIGRETURN 的实现：从用户栈上的信号帧恢复现场。
 * 返回值是恢复出来的 rax —— 见 kernel/signal.c 里的说明。 */
u64  signal_sigreturn(regs *r);
/* 按 pid 找进程（找不到返回 NULL）。 */
process *process_find(u32 pid);
void process_reap(process *p);
/* 全系统进程快照（thread.c: g_procs）。返回写入 out 的条数（≤ max）。 */
u32  proc_snapshot(reynux_proc *out, u32 max);
int  process_wait(process *parent, u32 *pid_out, int *status_out);
u32  process_alloc_pid(void);

thread *thread_create(process *p, u64 entry, u64 stack_top, u64 arg);
void    thread_destroy(thread *t);

int  elf_load(process *p, const void *image, u64 size, u64 *entry, u64 *phdr_vaddr);

/* capability */
u64  cap_insert(process *p, struct kobject *obj, u8 rights);
struct kobject *cap_lookup(process *p, u64 handle, u8 need_rights);
int  cap_remove(process *p, u64 handle);
int  cap_transfer(process *dst, process *src, u64 src_handle, u8 rights);
void kobject_init(struct kobject *o, int type);
void kobject_ref(struct kobject *o);
int  kobject_unref_and_test(struct kobject *o);   /* 返回 1 = 引用归零，调用者负责释放 */
void kobject_put(struct kobject *o);              /* 引用归零时真正释放对象 */
void cap_init(void);
void vfs_init(void);
void waitqueue_init(void);

/* IPC */
int ipc_send(process *p, u64 ep_handle, ipc_kmsg *msg);
int ipc_recv(process *p, u64 ep_handle, ipc_kmsg *out);
channel *channel_create(void);
int channel_notify(process *p, u64 ch_handle, u64 bits);
int channel_poll(process *p, u64 ch_handle, u64 *bits);

/* 中断 */
void interrupts_init(void);
/* 每 CPU 的中断/段/syscall MSR 装配。AP 必须调用它，否则 EFER.NXE
 * 不会被打开 —— 见 kernel/interrupts.c 里该函数的详细说明。 */
void interrupts_init_ap(u32 idx);
void irq_register(u32 irq, void (*handler)(void *), void *arg);
void irq_unregister(u32 irq);
void gdt_load_bsp(void);
void gdt_load_ap(u32 idx);
void idt_load(void);
void isr_dispatch(regs *r);
u64  syscall_dispatch(regs *r);

/* LAPIC/IOAPIC */
void lapic_init(paddr_t rsdp);
void lapic_enable(void);
void lapic_eoi(u32 vec);
u32  lapic_id(void);
void lapic_init_timer(u32 vector, u64 hz);
void lapic_send_ipi(u32 dest_apic_id, u32 vector);
void lapic_send_init(u32 dest_apic_id);
void lapic_send_startup(u32 dest_apic_id, u32 phys_vector);
u32  lapic_esr_read_clear(void);   /* 读并清 APIC 错误状态（IPI 被拒的证据）*/
void ioapic_init(void);
void ioapic_mask(u32 irq, int masked);
u64  time_calibrate_tsc(void);

/* 时间 */
void timer_fire(void);
void timer_start_periodic(void);

/* IPC */
void ipc_init(void);

/* console 键盘输入 */
void console_kbd_push(char c);
/* 串口接收轮询（headless 输入源，由定时器 tick 调用） */
void console_poll_serial(void);

/* PS/2 鼠标（IRQ12）。
 * 坐标由**内核**维护并夹在屏幕几何内，用户态只能查询当前状态（见 SYS_MOUSE）。
 * 把位移交给用户态会让"边界怎么夹"变成两份互相打架的知识，见 kernel/mouse.c。 */
void mouse_init(void);
int  mouse_ready(void);
void mouse_state(reynux_mouse *out);
void mouse_poll_drain(void);   /* sys_mouse 轮询侧的非阻塞 AUX 排水 */

/* console/串口 */
void console_init(void);
/* 引导器设了图形模式时把控制台切到线性帧缓冲后端（须在 vmm_init 之后调用，
 * 且要先 fb_init 成功）。返回 0 = 已切换。
 * 声明放这里而不是 fb.h：它是**控制台**的状态，fb.c 只是它的呈现后端。 */
int  console_attach_fb(void);
/* GUI 独占显存期间挂起/恢复内核控制台的可视输出（内容不丢，恢复时重画）。
 * 桌面程序在启动/退出时调用 —— 否则内核往控制台打的任何一行都会盖在窗口上。 */
void console_suspend_fb(void);
void console_resume_fb(void);
void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, __builtin_va_list ap);
/* 带级别的诊断输出：level <= reynux_loglevel 时才打。
 * 用途是让**用户的开机第一屏保持干净**（只有品牌横幅和登录提示），
 * 同时保留"需要时把日志全打开"的能力（不必重新编译）。
 *   0 = 关键  4 = 默认  7 = 全部（含 [pmm]/[vmm] 这类内部状态）
 * 用 klog(7, ...) 写内核内部诊断，用 kprintf 写用户**必须**看到的东西。 */
void klog(int level, const char *fmt, ...);
extern int reynux_loglevel;
void console_putc(char c);
int  console_getc(void);
int  console_trygetc(void);   /* 非阻塞版：无输入返回 -1 */
void panic(const char *fmt, ...) NORETURN;
/* 停止 CPU 并留下"谁停的"痕迹。**只允许终态路径调用**：
 * 它执行 cli+hlt，VMware 会据此判定"客户机主动关掉了 CPU"
 * （msg.monitorevent.halt / “此客户机系统已禁用 CPU”）。
 * 任何正常空闲路径都绝不能走到这里——空闲必须 sti+hlt。 */
NORETURN void halt_cpu(const char *where);
#define kassert(cond) do { if (unlikely(!(cond))) \
    panic("kassert failed: %s at %s:%d\n", #cond, __FILE__, __LINE__); } while (0)

/* ACPI */
void acpi_init(paddr_t rsdp);
u32 acpi_cpu_count(void);
int  acpi_next_cpu(u32 idx, u32 *apic_id);
u64  acpi_ioapic_addr(void);
u32  acpi_ioapic_gsi_base(void);
paddr_t acpi_rsdp_phys(void);
/* 关机 / 重启：只返回"固件没照做"这一种情况（此时已停住 CPU）。 */
void acpi_reboot(void);
void acpi_poweroff(void);

/* SMP */
void smp_init(void);
NORETURN void smp_ap_main(void);

/* 主入口 */
void kmain(bootinfo *bi);

/* ============================================================ 杂项 */
u64 rand64(void);
void rb_init_node(rb_node *n);
