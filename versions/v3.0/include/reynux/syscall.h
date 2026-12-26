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
/* 网络 syscall 要用 reynux_addr / reynux_netif / reynux_netstat 三个 ABI
 * 结构体，而它们的定义在 net.h 里（内核与用户态共用同一份，避免"两边各写
 * 一遍结构体、字段顺序悄悄跑偏"）。net.h 只依赖 types.h、全是声明和几个
 * static inline 小工具，对用户态也是安全的 —— 所以这里直接引它，而不是把
 * 那三个结构体在 syscall.h 里再抄一份。 */
#include "reynux/net.h"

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

    /* ---- 网络 -----------------------------------------------------------
     * 为什么现在才有这一组：内核里其实早就有一整条网络栈（PCI 枚举、
     * e1000/RTL8139 驱动、ARP/IPv4/ICMP/UDP/TCP、DHCP），但**只有内核
     * 自己能用** —— 开机自检里跑一遍回环与 DHCP 就结束了；用户态的
     * ping / telnet 之类根本没有入口。这一组调用就是把那条栈接到用户态。
     *
     * 风格刻意贴近 BSD socket（socket/bind/connect/sendto/recvfrom/
     * listen/accept/getsockname/setsockopt），但只做"能用"的那部分：
     *   没有 select/epoll，没有 MSG_* 标志，没有 O_NONBLOCK。
     *   接收超时走 SYS_SETSOCKOPT 的 SO_RCVTIMEO（毫秒，0 = 无限阻塞）。
     *
     * fd 复用**同一条 VFS fd 表**（socket 本身就是个 vnode），所以对已连接
     * 的 socket，SYS_READ / SYS_WRITE 一样能用；用户态不必为 socket 记
     * 一套额外规则。
     *
     * 地址一律走 reynux_addr*（见下），不把 ip/port 拆成裸整数参数：
     * ip4_t / port_t 都是**网线字节序**，把它塞进通用寄存器之后，
     * "这到底是主机序还是网络序"就只能在注释里找了 —— 而这类字节序错误
     * 在实测里的症状是"连接被拒"，和真因隔了十万八千里（本工程踩过一次，
     * 见 kernel/net/tcp.c 的 port_get 注释）。结构体让它在类型上就看得见。
     *
     * 阻塞语义：RECVFROM / ACCEPT 会阻塞当前线程（和 SYS_RECV 一样），
     * 在中断上下文里调用是非法的 —— 但 syscall 本来就只从用户线程进入。 */
    SYS_SOCKET,             /* (type) -> fd                                  */
    SYS_BIND,               /* (fd, reynux_addr* local) -> 0/-errno          */
    SYS_CONNECT,            /* (fd, reynux_addr* peer) -> 0/-errno           */
    SYS_SENDTO,             /* (fd, buf, len, reynux_addr* dst|NULL) -> n    */
    SYS_RECVFROM,           /* (fd, buf, len, reynux_addr* from|NULL) -> n   */
    SYS_LISTEN,             /* (fd, backlog) -> 0/-errno                     */
    SYS_ACCEPT,             /* (fd, reynux_addr* from|NULL) -> newfd         */
    SYS_SOCKNAME,           /* (fd, reynux_addr* out, u32 peer) -> 0/-errno  */
    SYS_SETSOCKOPT,         /* (fd, opt, val) -> 0/-errno                    */
    SYS_NETIF,              /* (idx, reynux_netif* out) -> 0/-errno          */
    SYS_NETINFO,            /* (reynux_netstat* out) -> 0/-errno             */

    /* ---- 图形界面（ReyaiOS GUI）----------------------------------------
     * 为什么是"内核只送像素"而不是"把显存映射给用户态直写"：
     *   · 显存是**设备物理内存**，不在 E820 里。把它按普通页装进用户页表，
     *     进程退出时 vm_space_destroy() 会走进"每个 PTE 都 unref 一次、
     *     归零就 free"的那条通用路径 —— 对显存来说这是在释放设备内存。
     *     要正确，就得给页表项打上"设备页"标记并让整条回收路径认得它。
     *   · 而 GUI 真正需要的只是"把一屏像素摆上去"。合成放在用户态
     *     （自己的内存双缓冲 + 脏矩形），内核只负责**搬运**，边界干净：
     *     用户态永远碰不到显存，也就没有上面那类回收问题。
     * 代价是每帧一次数据拷贝。分辨率 1280x720 的全屏一帧 3.6MB，
     * 而桌面只在有变化时才提交脏矩形，实际每帧通常只有几十 KB。
     *
     * 颜色约定：用户态的像素一律是 **0x00RRGGBB**（与格式无关）。硬件到底
     * 是 BGRX 还是 RGBX 由内核在搬的时候换算 —— 这样用户态代码里不会出现
     * "这个平台要把红蓝对调"的知识，也就不会在某台机器上出现橙色标题栏。 */
    SYS_FBINFO,             /* (reynux_fb* out) -> 0 / -ENODEV               */
    SYS_FB_BLIT,            /* (x, y, w, h, const u32* px) -> 0 / -errno
                             *   px 是 w*h 个 0x00RRGGBB，逐行紧凑排列 */
    SYS_MOUSE,              /* (reynux_mouse* out) -> 0 / -ENODEV
                             *   非阻塞；内核维护绝对坐标并已夹在屏幕内 */
    SYS_KBD_POLL,           /* () -> 按键字节(0..255) / -1 无输入
                             *   非阻塞。GUI 主循环必须同时轮询鼠标与键盘，
                             *   而 SYS_READ 是阻塞的 —— 用它就不再需要线程。 */
    SYS_FB_CONSOLE,         /* (on) 1 = 桌面接管屏幕（挂起内核控制台输出）
                             *      0 = 恢复控制台
                             *   内核控制台和桌面画的是**同一块显存**，不挂起
                             *   的话内核往控制台打的每一行都会盖在窗口上
                             *   （见 kernel/console.c: console_suspend_fb）。 */

    /* ---- 电源（ReyaiOS 开始菜单的关机 / 重启）--------------------------
     * 为什么需要内核出手：用户态没有任何途径让机器断电或复位 —— 那要写
     * ACPI 的 PM1 控制寄存器 / FADT 的 RESET_REG，都是特权 IO。把这两个
     * 动作做成 syscall，用户态就只需要"表达意图"。
     *
     * 权限：**不要求 uid 0**。关机键在物理上就是任何能碰到机器的人都能
     * 按的，桌面会话（可能是普通用户）点"关机"却失败会更像 bug 而不是
     * 安全策略。这与 SYS_BLK_WRITE（能毁数据）刻意不同。 */
    SYS_REBOOT,             /* () 立即重启（FADT RESET_REG → 8042 → 停机）   */
    SYS_POWEROFF,           /* () 立即关机（FADT PM1a_CNT → 常见 VM 端口 → 停机）*/

    /* ---- PCI 设备清单（ReyaiOS 9.0 设备管理器 / USB 枚举）---------------
     * 9.0 的磁盘管理与"已连接的设备"要显示真实的硬件：存储控制器、网卡、
     * 显卡、USB 控制器（class 0x0C/0x03）。这些信息内核 PCI 枚举时早就扫
     * 出来了（kernel/pci.c 的 g_devs[]），只是没有任何调用暴露给用户态。
     * 只读、无副作用，所以不设权限门槛 —— 与 SYS_NETINFO 同一立场。 */
    SYS_PCI_LIST,           /* (reynux_pci* out, u32 max) -> 实际条数        */

    /* ---- ReyNux 3.0 追加（ABI 铁律：新调用号只能追加在末尾） ---- */
    SYS_STATX,              /* (path, &size, &type, &mode, &nlink) -> 0/-errno */
    SYS_CHMOD,              /* (path, mode) -> 0/-errno                      */
    SYS_LINK,               /* (oldpath, newpath) -> 0/-errno 硬链接          */
    SYS_PING,               /* (reynux_addr* dst, seq, timeout_ns) -> rtt_ns/-errno
                             *   发一个 ICMP echo 并阻塞等回复。IP 走 reynux_addr*
                             *   是本文件的字节序铁律：ip4_t 是网线字节序，塞裸
                             *   整数参数后"主机序还是网线序"就只剩注释可考了。 */

    SYS_SYSCALL_MAX,
};

/* PCI 设备摘要（SYS_PCI_LIST）—— 内核与用户态共用布局。
 * 只给"身份"：总线位置 + vendor/device + 类代码 + IRQ 线。BAR/IRQ pin 这些
 * 驱动内部要用的细节不进 ABI —— 用户态设备管理器只负责**显示**，不负责
 * 配置设备；给它可写窗口只会诱发"用户态直接摸硬件"这种越界。 */
#define REYNUX_PCI_MAX 32
typedef struct reynux_pci {
    u8  bus, dev, func;
    u16 vendor, device;
    u8  revision, progif, subclass, class;
    u8  irq;                /* 固件分配的 IRQ 线（0 = 未接） */
    u8  _pad[3];            /* 补齐到 12 字节 */
} reynux_pci;

/* 网络地址（SYS_* 网络调用共用）—— 内核与用户态同一份布局。
 *
 * 为什么是结构体而不是两个裸整数参数：
 *   ip / port 都是**网线字节序**。一旦把它们拆成两个通用寄存器参数，
 *   调用点和实现点就没有任何东西提示"这里要的是网络序"，于是主机序的
 *   80 被当成 0x5000 传进去 —— 实测症状是"连接被拒"，和真因隔着十万八千里。
 *   捆成一个结构体，至少在类型上看得见。
 *
 * 构造宏见 net.h：REYNUX_IP4(a,b,c,d) / REYNUX_PORT(h)。
 * peer=0 时 ip=0.0.0.0 表示"任意"，SYS_BIND 会拿接口主地址顶上。 */
typedef struct reynux_addr {
    u32 ip;                 /* 网线字节序，IP4(a,b,c,d) 展开的 u32 */
    u16 port;               /* 网线字节序，htons(主机序端口) */
    u16 _pad;               /* 显式补齐到 8 字节，别让编译器随手排布 */
} reynux_addr;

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
    u32  rss_pages;         /* 批5：驻留用户页数（present PTE 计数） */
    u32  _pad0;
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
    REYNUX_ENODEV   = -19,     /* 该设备不存在（没有帧缓冲 / 没有鼠标）*/
    REYNUX_EEXIST   = -17,
    REYNUX_EINVAL   = -22,
    REYNUX_EPIPE    = -32,
    REYNUX_ENOSYS   = -38,
    REYNUX_ENOBUFS  = -105,
    REYNUX_ETIMEDOUT = -110,
    /* ---- 网络相关（数值沿用 Linux，方便用户态程序直接对照手册）----
     * 新增在这里而不是插进上面：errno 是用户态可见的 ABI 常量，
     * 插值会让已经编好的程序突然收到别的含义。 */
    REYNUX_ECONNRESET   = -104,
    REYNUX_ECONNABORTED = -103,
    REYNUX_ENOTCONN     = -107,
    REYNUX_ECONNREFUSED = -111,
    REYNUX_ENETUNREACH  = -101,
    REYNUX_EHOSTUNREACH = -113, /* ARP 没解出目标 MAC，echo 根本没发出去 */
    REYNUX_EADDRINUSE   = -98,
    REYNUX_EINPROGRESS  = -115,
    REYNUX_EAGAIN       = -11,
    REYNUX_EBUSY        = -16,   /* 资源暂时不可用，重试即可（发送环满）*/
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
    /* 批5 内存记账（尾部追加；旧程序只看前半，新字段读零即未提供）*/
    u64 heap_used;          /* slab 活对象字节数 */
    u64 slab_objs;          /* slab 活对象个数 */
    u64 kmap_used;          /* 内核 kmap 占用字节（页数 × 4096） */
    u32 slab_pages;         /* slab 占用 4K 页数 */
    u32 proc_rss_pages;     /* 调用者进程驻留用户页数（present PTE） */
} reynux_info;

/* 帧缓冲几何（SYS_FBINFO）—— 内核与用户态共用布局。
 * pitch/format 只是**信息**：用户态合成时按"宽 × 高 × 4 字节紧凑"组织自己的
 * 缓冲即可，行跨度由内核在 SYS_FB_BLIT 里按硬件实际值铺开。 */
typedef struct reynux_fb {
    u32 width;
    u32 height;
    u32 pitch;              /* 字节 */
    u32 format;             /* REYNUX_FB_*（仅展示用，像素值一律 0x00RRGGBB）*/
} reynux_fb;

/* 鼠标状态（SYS_MOUSE）—— 内核与用户态共用布局。
 * 坐标是**绝对屏幕坐标**且已夹在 [0,width) × [0,height) 内：相对位移一旦
 * 交给用户态，指针就会在它自己维护的边界上"越推越远再弹回来"。 */
typedef struct reynux_mouse {
    u32 x;
    u32 y;
    u32 buttons;            /* bit0 左键 bit1 右键 bit2 中键 */
    u32 _pad;
} reynux_mouse;

#define REYNUX_MOUSE_LEFT   1u
#define REYNUX_MOUSE_RIGHT  2u
#define REYNUX_MOUSE_MIDDLE 4u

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
