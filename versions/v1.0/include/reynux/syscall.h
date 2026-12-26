/*
 * ReyNux Kernel — 系统调用 ABI（用户态 ↔ 内核态）
 *
 * 调用约定：
 *   用户态执行 `syscall`；RAX = 调用号；参数依次 RDI RSI RDX R10 R8 R9。
 *   返回 RAX：0 = 成功，< 0 = -errno。RCX/R11 被破坏（硬件语义）。
 *   STAR：SYSCALL 用 [47:32] 作内核 CS（= 0x08），[63:48] 是 SYSRET 用的
 *   用户 CS 基址。返回**不用 SYSRET**，统一走 iretq（GDT 段序决定的，
 *   见 kernel/interrupts.c:setup_syscall_msrs 与 idt.asm:syscall_entry）。
 */
#pragma once
#include "reynux/types.h"

#define REYNUX_SYS_MAGIC 0x524E4958ULL   /* "RNIX" */

enum reynux_syscall {
    SYS_LOG = 1,            /* (buf, len)                 写内核日志/控制台 */
    SYS_YIELD,              /* ()                         让出 CPU */
    SYS_TIME,               /* () -> ns                   单调时钟 */
    SYS_SLEEP,              /* (ns)                       睡眠 */
    SYS_EXIT,               /* (code)                     退出当前线程/进程(主线程) */
    SYS_FORK,               /* () -> pid(0=子)            复制当前进程(COW) */
    SYS_EXEC,               /* (path, argv)               从 VFS 加载 ELF 替换映像 */
    SYS_WAIT,               /* (u32* pid, u32* status)    等待子进程 */
    SYS_GETPID,             /* () -> pid */
    SYS_VMO_CREATE,         /* (size) -> handle           匿名内存对象 */
    SYS_VM_MAP,             /* (handle, hint, len, prot, flags) -> vaddr */
    SYS_VM_UNMAP,           /* (vaddr, len) */
    SYS_SEND,               /* (ep_handle, ipc_msg*)      同步发送（阻塞） */
    SYS_RECV,               /* (ep_handle, ipc_msg*)      同步接收（阻塞） */
    SYS_CHANNEL_CREATE,     /* () -> handle               异步通知通道 */
    SYS_NOTIFY,             /* (ch_handle, bits)          发异步通知 */
    SYS_POLL,               /* (ch_handle, u64* bits)     取走 pending 位 */
    SYS_HANDLE_CLOSE,       /* (handle) */
    SYS_OPEN,               /* (path, flags) -> fd */
    SYS_READ,               /* (fd, buf, len) -> n */
    SYS_WRITE,              /* (fd, buf, len) -> n */
    SYS_CLOSE,              /* (fd) */
    SYS_LSEEK,              /* (fd, off, whence) -> newoff */
    SYS_FSTAT,              /* (path, u64* size, u32* type) */
    SYS_GETINFO,            /* (info*)                    内核统计 */
    SYS_THREAD_CREATE,      /* (entry, stack_top, arg) -> handle */
    SYS_THREAD_EXIT,        /* ()                         退出当前线程 */
    SYS_CAP_INSERT,         /* (kobject*, rights) -> handle   调试/自举用 */
    SYS_CAP_LOOKUP,         /* (handle, need_rights) -> 0/-1 */
    SYS_CAP_REMOVE,         /* (handle) */
    SYS_CAP_TRANSFER,       /* (src_proc, src_handle, rights) */

    /* ---- ReyaiOS 用户空间需要的目录/文件管理原语 ----------------------
     * 内核 ramfs 早就实现了 create/unlink/readdir 三个 vnode_ops，但 v0.1
     * 没有任何 syscall 把它们暴露给用户态 —— 于是用户态既列不了目录、也
     * 建不了目录、更删不掉文件，只能读 initrd 里预置的那几个路径。
     * 对"内核只是个跑 shell 的玩具"来说够用，对"操作系统"不够用。
     *
     * 追加在末尾而不是插在中间：调用号是 ABI，插值会让已经编好的二进制
     * 突然改语义。 */
    SYS_READDIR,            /* (path, idx, char* name, u32 nsz, u32* type)
                             *   -> 1 = 取到一条，0 = 到末尾，<0 = -errno */
    SYS_MKDIR,              /* (path) -> 0 / -errno */
    SYS_UNLINK,             /* (path, flags) flags&1 允许删空目录 -> 0 / -errno */
    /* ---- ReyaiOS 用户空间必需的原语 ----------------------------------
     * 少了这三个，一个 shell 就是假的：没有 pipe 与 dup2，"|"、">" 只能在
     * 父进程里靠临时文件中转（顺序执行、不能并发）；没有 chdir，被 exec 起来
     * 的程序根本不知道自己该在哪个目录下解析相对路径。
     * 都追加在枚举末尾，老调用号一律不动。 */
    SYS_PIPE,               /* (int fd[2]) -> 0        fd[0]=读端 fd[1]=写端 */
    SYS_DUP2,               /* (oldfd, newfd) -> newfd 子进程重定向用 */
    SYS_CHDIR,              /* (path) -> 0            设置本进程工作目录 */
    SYS_GETCWD,             /* (buf, len) -> len      取本进程工作目录 */
    /* ---- 诊断与时钟 ---------------------------------------------------
     * SYS_PROCLIST：把全系统进程快照铺到用户缓冲，返回条数。
     *   内核里本来**没有**任何全系统进程表（只有父子链），ps 无从实现；
     *   见 kernel/thread.c 的 g_procs 注释。
     * SYS_RTC：读 CMOS 实时钟，返回 Unix 纪元秒；没有 RTC（或读失败）
     *   返回 0。内核之前只有单调时钟（SYS_TIME），于是 date 只能显示
     *   "开机多久"—— 那不是日期。
     * 仍然追加在枚举末尾，老调用号一律不动。 */
    SYS_PROCLIST,           /* (reynux_proc* buf, u32 max) -> 条数 */
    SYS_RTC,                /* () -> unix 秒 / 0 */
    /* ---- 块设备（安装器依赖）-------------------------------------------
     * 用户要求"至少要让它可以安装到虚拟机磁盘，要有安装程序，不是一个
     * 体验系统"。安装器的核心动作是**运行期写盘**，而在这之前内核
     * 完全没有块设备接口（磁盘上的东西全是引导器读进内存的）。
     *
     * 为什么走系统调用而不是 /dev/hda 设备节点：
     *   安装器要写的是**整盘**（MBR、GPT、分区内容），不是"文件"。
     *   挂在 VFS 下就得假装成文件、还要处理 offset/权限/部分写，
     *   而底层 ATA 本来就是"整扇区读写"。直接把扇区 API 暴露出来，
     *   语义最小也最不容易出错。
     *
     * 权限：**只允许 uid 0**。写整盘是能毁掉机器的操作，
     *   普通用户绝不能做。这是刻意不做成"谁都能调"的。
     * 仍然追加在枚举末尾，老调用号一律不动。 */
    SYS_BLK_COUNT,          /* () -> 块设备个数 */
    SYS_BLK_INFO,           /* (int idx, reynux_blk* out) -> 0 / -errno */
    SYS_BLK_READ,           /* (int idx, u64 lba, u32 count, void* buf) -> 0/-errno */
    SYS_BLK_WRITE,          /* (int idx, u64 lba, u32 count, const void* buf) */
    SYS_BLK_SELFTEST,       /* (int idx, int* passed) -> 0 / -errno */
    /* SYS_SETUID：设置当前进程的有效 uid/gid。
     *   登录成功后由 init 调用，把认证结果**告知内核** —— 在这之前
     *   内核并不知道正在跑的是 root 还是普通用户。
     *   只有当前 uid==0 的进程能调用（否则任何人都能给自己提权，
     *   整盘写权限的检查就形同虚设）。 */
    SYS_SETUID,             /* (u32 uid, u32 gid) -> 0 / -errno */
    SYS_GETUID,             /* () -> uid */

    /* ---- 信号 -----------------------------------------------------------
     * 为什么现在才有：`kill` / `chmod` / `ln` 三个标准工具在 build_reyai.py
     * 里被明确列为"有意不提供"，原因写得很直白 —— 内核没有信号机制，
     * 写出来的 kill 只能假装成功。一个会撒谎的工具比没有这个工具更糟。
     * 这一组调用就是补上那个前提。
     *
     * 语义刻意贴近 POSIX，但**只做这一版真需要的那部分**：
     *   - 信号编号沿用 POSIX 的数值（SIGINT=2 / SIGKILL=9 / SIGTERM=15 ...），
     *     这样用户态代码里的 `SIGINT` 就是同一个数字，不需要对照表；
     *   - 动作只有三态：默认（终止）、忽略、用户处理函数；
     *   - SIGKILL 不可被忽略、不可被捕获（内核里硬判，不查表）。
     *
     * 投递时机：**只在"系统调用返回用户态之前"**。这是本内核唯一一个
     * "当前进程在跑、但还没回到用户态"的确定点（见 sched_resched_point
     * 的唯一调用点 idt.asm:syscall_entry）。中断返回路径不做栈切换，
     * 在那里杀进程会把中断帧丢在半路，所以不做。 */
    SYS_KILL,               /* (pid, sig) -> 0 / -errno */
    SYS_SIGNAL,             /* (sig, action) -> 旧动作 / -errno
                                action: 0=SIG_DFL 1=SIG_IGN 其它=用户函数地址 */
    SYS_SIGRETURN,          /* () 从用户处理函数返回。只应由跳板调用 */
    SYS_FOREGROUND,         /* (pid) -> 0  登记前台进程；Ctrl+C 打给它，0 清空 */
    SYS_SYSCALL_MAX,
};

/* ---- 信号编号（数值与 POSIX 一致，便于用户态直接写 SIGINT 这类常量）---- */
#define REYNUX_SIGHUP    1
#define REYNUX_SIGINT    2
#define REYNUX_SIGQUIT   3
#define REYNUX_SIGKILL   9
#define REYNUX_SIGUSR1   10
#define REYNUX_SIGSEGV   11
#define REYNUX_SIGUSR2   12
#define REYNUX_SIGPIPE   13
#define REYNUX_SIGALRM   14
#define REYNUX_SIGTERM   15
#define REYNUX_SIGCHLD   17
#define REYNUX_NSIG      32

/* 两个特殊"动作"，取值不能与任何合法用户函数地址混淆：
 * 用户区从 0x400000 起、栈顶到 2GB，所以 0 和 1 都不可能是真实函数地址。 */
#define REYNUX_SIG_DFL   0
#define REYNUX_SIG_IGN   1

/* 块设备信息（SYS_BLK_INFO）—— 内核与用户态共用布局。
 * 字段顺序刻意与 ATA IDENTIFY 的语义对齐，方便对照日志排查。 */
#define REYNUX_BLK_MODEL_MAX  44
typedef struct reynux_blk {
    u32  index;
    u32  present;
    u32  lba48;             /* 1 = 支持 48 位寻址（>128GB 必需） */
    u32  sector_size;       /* 恒为 512 */
    u64  sectors;           /* 总扇区数（48 位有效） */
    u64  bytes;             /* = sectors * sector_size，给用户直接读 */
    /* 1 = 只读光盘（ATAPI），0 = 可写硬盘。
     *
     * 为什么用户态需要知道这个：安装器要在"源"和"目标"之间做选择。
     * 光驱只能当源（只读），硬盘只能当目标。少了这个字段，安装器只能靠
     * "哪个设备有合法镜像头"来猜源 —— 而一块**已经装过 ReyaiOS 的硬盘**
     * 同样有合法头，于是它会被误选成源，接着安装器就拒绝让你把系统装到
     * 这块盘上（"目标不能等于源"），用户看到的是一句莫名其妙的话。
     * 有了这个字段，选择规则变成确定性的：源 = 光盘，目标 = 硬盘。 */
    u32  atapi;
    u32  _pad;
    char model[REYNUX_BLK_MODEL_MAX];
} reynux_blk;

/* 进程快照（SYS_PROCLIST）—— 内核与用户态共用布局 */
#define REYNUX_PROC_MAX     64
#define REYNUX_PROC_RUNNING  1
#define REYNUX_PROC_SLEEPING 2
#define REYNUX_PROC_ZOMBIE   3

typedef struct reynux_proc {
    u32  pid;
    u32  ppid;
    u32  nthreads;
    u32  state;             /* REYNUX_PROC_* */
    char comm[16];          /* 程序名，来自被 exec 的路径的 basename */
} reynux_proc;

/* vm_map prot（与内核 VM_PROT 一致的小子集） */
#define REYNUX_PROT_R 1
#define REYNUX_PROT_W 2
#define REYNUX_PROT_X 4
#define REYNUX_MAP_SHARED   0x100
#define REYNUX_MAP_PRIVATE  0x200
#define REYNUX_MAP_FIXED    0x400

/* 错误码 */
enum {
    REYNUX_ESUCCESS = 0,
    REYNUX_EPERM    = -1,
    REYNUX_ENOENT   = -2,
    REYNUX_ESRCH    = -3,      /* 无此进程（kill 找不到目标） */
    REYNUX_EIO      = -5,
    REYNUX_EBADF    = -9,
    REYNUX_ENOMEM   = -12,
    REYNUX_EACCES   = -13,
    REYNUX_EFAULT   = -14,
    REYNUX_EEXIST   = -17,
    REYNUX_EINVAL   = -22,
    REYNUX_EPIPE    = -32,
    REYNUX_ENOSYS   = -38,
    REYNUX_ENOBUFS  = -105,
    REYNUX_ETIMEDOUT = -110,
};

/* ---- exec 参数上限（内核与用户态共用）--------------------------------
 * argv 由内核从用户态拷进内核缓冲、再铺到新的用户栈上，所以必须有上限。
 * 24 个参数 / 每个 160 字节对 shell 和工具来说绰绰有余。 */
#define REYNUX_EXEC_MAX_ARGV   24
#define REYNUX_EXEC_ARG_MAXLEN 160

/* IPC 消息（用户态视角） */
#define REYNUX_IPC_WORDS 8
typedef struct reynux_msg {
    u64 words[REYNUX_IPC_WORDS];
    u64 caps[4];
    u32 n_caps;
    u32 _pad;
} reynux_msg;

/* 内核信息（SYS_GETINFO） */
typedef struct reynux_info {
    u32 magic;              /* REYNUX_SYS_MAGIC */
    u32 version;
    u32 ncpus;
    u32 nthreads;
    u64 mem_total;
    u64 mem_free;
    u64 uptime_ns;
    char banner[64];
} reynux_info;

/* ------------------------------------------------------- 用户态内联桩 */
static inline u64 reynux_syscall0(u64 n)
{
    u64 r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n) : "rcx", "r11", "memory");
    return r;
}
static inline u64 reynux_syscall1(u64 n, u64 a0)
{
    u64 r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0) : "rcx", "r11", "memory");
    return r;
}
static inline u64 reynux_syscall2(u64 n, u64 a0, u64 a1)
{
    u64 r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1) : "rcx", "r11", "memory");
    return r;
}
static inline u64 reynux_syscall3(u64 n, u64 a0, u64 a1, u64 a2)
{
    u64 r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1), "d"(a2)
                     : "rcx", "r11", "memory");
    return r;
}
static inline u64 reynux_syscall4(u64 n, u64 a0, u64 a1, u64 a2, u64 a3)
{
    u64 r;
    register u64 r10 __asm__("r10") = a3;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1), "d"(a2), "r"(r10)
                     : "rcx", "r11", "memory");
    return r;
}
static inline u64 reynux_syscall5(u64 n, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4)
{
    u64 r;
    register u64 r10 __asm__("r10") = a3;
    register u64 r8  __asm__("r8")  = a4;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return r;
}
