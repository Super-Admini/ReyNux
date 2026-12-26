/*
 * ReyNux Kernel — 系统调用分发
 *
 * 入口在 idt.asm:syscall_entry，构建 regs 帧后 call syscall_dispatch(regs*)。
 * 返回值放 r->rax。用户指针需 copy_from_user / copy_to_user 校验。
 */
#include "reynux/kernel.h"
#include "reynux/syscall.h"
#include "reynux/ata.h"
#include "reynux/net.h"
#include "reynux/fb.h"
#include "reynux/pci.h"

#define EXEC_MAX_ARGV   REYNUX_EXEC_MAX_ARGV
#define EXEC_ARG_MAXLEN REYNUX_EXEC_ARG_MAXLEN

extern process *process_fork(process *parent, regs *r);
extern void wakeup_thread_current_after_sleep(void *arg);

static int copy_from_user(void *dst, const void *usrc, u64 n)
{
    /* v0.1：信任用户地址（同一地址空间已映射）。生产内核应校验范围。 */
    memcpy(dst, usrc, n);
    return 0;
}
static int copy_to_user(void *udst, const void *src, u64 n)
{
    memcpy(udst, src, n);
    return 0;
}

/* 逐字节拷用户字符串，遇 NUL 停。
 *
 * 为什么不直接 copy_from_user(dst, usrc, 128)：那是一次 128 字节的盲 memcpy，
 * 而用户串完全可能紧贴在自己那片映射的末尾 —— 越界读会踩到未映射页，把
 * "参数略长"变成内核 #PF。逐字节 + 显式补 NUL 只读到字符串真正占用的部分。
 * 返回值是拷贝长度（不含 NUL）；-1 表示超长。 */
static int copy_user_str(char *dst, const char *usrc, u64 max)
{
    if (!usrc) { dst[0] = 0; return 0; }
    u64 i = 0;
    for (; i < max - 1; i++) {
        char c;
        memcpy(&c, usrc + i, 1);
        dst[i] = c;
        if (!c) return (int)i;
    }
    dst[max - 1] = 0;
    return -1;
}

/* 在当前进程分配/查找文件描述符
 *
 * 这里原本还有一份 static fd_alloc() 的手写副本，从未被调用，却和 vfs.c 的
 * fd 分配逻辑各写一套 —— 那种"两份实现各自演化"正是 fd 0 黑洞那类 bug 的
 * 温床。fd 槽的分配/回收统一由 vfs.c（fd_alloc_locked / vfs_close）负责。 */

u64 syscall_dispatch(regs *r)
{
    u64 nr = r->rax;
    u64 a0 = r->rdi, a1 = r->rsi, a2 = r->rdx, a3 = r->r10, a4 = r->r8;
    process *p = current_thread()->proc;

    switch (nr) {
    case SYS_LOG: {
        const char *buf = (const char *)a0;
        u64 len = a1;
        char tmp[256];
        if (len > 255) len = 255;
        copy_from_user(tmp, buf, len);
        tmp[len] = 0;
        kprintf("%s", tmp);
        return 0;
    }
    case SYS_YIELD:
        schedule();
        return 0;
    case SYS_TIME:
        return time_uptime_ns();
    case SYS_SLEEP: {
        timer_call_after((void(*)(void *))wakeup_thread_current_after_sleep,
                         current_thread(), a0);
        current_thread()->state = TS_WAITING;
        schedule();
        return 0;
    }
    case SYS_EXIT:
        if (p) process_exit(p, (int)a0);
        kthread_exit();
        return 0;
    case SYS_FORK: {
        if (!p) return REYNUX_EINVAL;
        process *child = process_fork(p, r);
        if (!child) return REYNUX_ENOMEM;
        return child->pid;   /* 父进程返回子 pid；子进程返回 0（帧中预设）*/
    }
    case SYS_EXEC: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));

        /* argv 必须在**销毁旧地址空间之前**从用户态捞出来 —— process_exec
         * 里第一步就换页表，之后再解引用用户指针就是读别人的内存了。 */
        static char argv_buf[EXEC_MAX_ARGV][EXEC_ARG_MAXLEN];
        static const char *kargv[EXEC_MAX_ARGV + 1];
        int argc = 0;
        if (a1) {
            for (int i = 0; i < EXEC_MAX_ARGV; i++) {
                u64 up = 0;
                copy_from_user(&up, (const char *)a1 + (u64)i * 8, 8);
                if (!up) break;
                copy_user_str(argv_buf[i], (const char *)up, EXEC_ARG_MAXLEN);
                kargv[i] = argv_buf[i];
                argc = i + 1;
            }
        }
        kargv[argc] = NULL;

        int rc = process_exec(p, path, argc ? kargv : NULL);
        if (rc < 0) return REYNUX_ENOENT;
        /* exec 成功：替换映像后，把当前线程的入口改为新 ELF entry，
         * 通过修改 r->rip/r->rsp 重置用户态。 */
        extern u64 exec_entry, exec_rsp, exec_arg;
        r->rip = exec_entry;
        r->rsp = exec_rsp;
        r->rdi = exec_arg;
        return 0;
    }
    case SYS_WAIT: {
        u32 wpid = 0;
        int st = 0;
        int wrc = process_wait(p, &wpid, &st);
        /* 结果必须显式拷回用户空间 —— a0/a1 就是 sys_wait(&pid,&status) 传进来的
         * 两个用户指针（rdi/rsi）。少了这一步，sys_wait() 的表现是"返回 0 表示
         * 成功，但调用者手里的 pid/status 还是它自己初始化的 0"：init 的
         * `printf("[init] wait -> rc=%ld pid=%u status=%d")` 因此永远打成
         * "rc=0 pid=0 status=0"，看起来像"wait 没找到任何子进程"，
         * 而真正的原因是内核只是没把找到的那个子进程写回去。 */
        if (wrc == 0) {
            if (a0) copy_to_user((void *)a0, &wpid, sizeof(wpid));
            if (a1) copy_to_user((void *)a1, &st, sizeof(st));
        }
        return wrc;
    }
    case SYS_GETPID:
        return p ? p->pid : 0;
    case SYS_VMO_CREATE: {
        vmo *v = vmo_create(a0);
        if (!v) return REYNUX_ENOMEM;
        return cap_insert(p, &v->hdr, CAP_READ | CAP_WRITE);
    }
    case SYS_VM_MAP: {
        u64 handle = a0, hint = a1, len = a2, prot = a3, flags = a4;
        vmo *v = (vmo *)cap_lookup(p, handle, CAP_WRITE);
        if (!v) return REYNUX_EBADF;
        vm_region *reg = vm_map(p->space, hint, len, (u32)prot, (u32)flags, v, 0);
        if (!reg) return REYNUX_ENOMEM;
        return reg->vstart;
    }
    case SYS_VM_UNMAP:
        return vm_unmap(p->space, a0, a1);
    case SYS_SEND: {
        ipc_kmsg km;
        copy_from_user(&km, (const void *)a1, sizeof(km));
        return ipc_send(p, a0, &km);
    }
    case SYS_RECV: {
        ipc_kmsg km;
        int rc = ipc_recv(p, a0, &km);
        if (rc == 0) copy_to_user((void *)a1, &km, sizeof(km));
        return rc;
    }
    case SYS_CHANNEL_CREATE: {
        channel *c = channel_create();
        if (!c) return REYNUX_ENOMEM;
        return cap_insert(p, &c->hdr, CAP_READ | CAP_WRITE | CAP_GRANT);
    }
    case SYS_NOTIFY:
        return channel_notify(p, a0, a1);
    case SYS_POLL:
        return channel_poll(p, a0, (u64 *)a1);
    case SYS_HANDLE_CLOSE:
        return cap_remove(p, a0);
    case SYS_OPEN: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));
        int fd;
        int rc = vfs_open(p, path, (u32)a1, &fd);
        if (rc < 0) return rc;
        return fd;
    }
    case SYS_READ: {
        char buf[1024];
        u64 want = a2;
        if (want > 1024) want = 1024;
        int n = vfs_read(p, (int)a0, buf, want);
        if (n > 0) copy_to_user((void *)a1, buf, n);
        return n;
    }
    case SYS_WRITE: {
        char buf[1024];
        u64 want = a2;
        if (want > 1024) want = 1024;
        copy_from_user(buf, (const void *)a1, want);
        return vfs_write(p, (int)a0, buf, want);
    }
    case SYS_CLOSE:
        return vfs_close(p, (int)a0);
    case SYS_LSEEK:
        return vfs_lseek(p, (int)a0, (s64)a1, (int)a2, (u64 *)(u64)a3);
    case SYS_FSTAT: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));
        u64 sz; int ty;
        int rc = vfs_stat(p, path, &sz, &ty);
        if (rc < 0) return rc;
        if (a1) copy_to_user((void *)a1, &sz, 8);
        if (a2) copy_to_user((void *)a2, &ty, 4);
        return 0;
    }
    /* ---- 目录 / 文件管理（ReyaiOS 用户空间）--------------------------- */
    case SYS_READDIR: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));
        char name[128];
        int type = 0;
        u64 nsz = a3;
        if (nsz == 0 || nsz > sizeof(name)) nsz = sizeof(name);
        int n = vfs_readdir(p, path, a1, name, (u32)nsz, &type);
        if (n <= 0) return n;                     /* 0 = 末尾，<0 = 错误 */
        copy_to_user((void *)a2, name, strlen(name) + 1);
        if (a4) copy_to_user((void *)a4, &type, 4);
        return 1;
    }
    case SYS_MKDIR: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));
        return vfs_mkdir(p, path);
    }
    case SYS_UNLINK: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));
        return vfs_unlink(p, path, (int)a1);
    }
    case SYS_PIPE: {
        if (!p) return REYNUX_EINVAL;
        int rd = -1, wr = -1;
        int rc = pipe_create(p, &rd, &wr);
        if (rc < 0) return rc;
        int pair[2] = { rd, wr };
        if (a0) copy_to_user((void *)a0, pair, sizeof(pair));
        return 0;
    }
    case SYS_DUP2:
        return vfs_dup2(p, (int)a0, (int)a1);
    case SYS_CHDIR: {
        char path[128];
        copy_user_str(path, (const char *)a0, sizeof(path));
        return vfs_chdir(p, path);
    }
    case SYS_GETCWD: {
        u64 len = a1;
        if (!a0) return REYNUX_EINVAL;
        u64 n = strlen(p->cwd) + 1;
        if (len < n) return REYNUX_ENOBUFS;
        copy_to_user((void *)a0, p->cwd, n);
        return (u64)n;
    }
    case SYS_PROCLIST: {
        /* 进程快照。先在**内核栈上**攒好再一次性拷出去：
         * 边遍历进程表边往用户页写，等于握着 g_procs_lock 做一次可能缺页的
         * 用户内存访问 —— 缺页处理里如果碰到任何和进程表相关的路径就是死锁。
         * 快照最多 64 条 × 32 字节 = 2KB，内核栈放得下。 */
        u32 max = (u32)a1;
        if (!a0) return REYNUX_EINVAL;
        if (max == 0 || max > REYNUX_PROC_MAX) max = REYNUX_PROC_MAX;
        reynux_proc snap[REYNUX_PROC_MAX];
        u32 n = proc_snapshot(snap, max);
        if (n) copy_to_user((void *)a0, snap, n * sizeof(reynux_proc));
        return n;
    }
    case SYS_RTC: {
        extern u64 rtc_unix_time(void);
        return rtc_unix_time();
    }
    /* ------------------------------------------------ 块设备（安装器依赖） */
    case SYS_BLK_COUNT: {
        extern u32 ata_device_count(void);
        return ata_device_count();
    }
    case SYS_BLK_INFO: {
        reynux_blk *out = (reynux_blk *)a1;
        if (!out) return REYNUX_EINVAL;
        ata_device *dev = ata_get((int)a0);
        if (!dev) return REYNUX_ENOENT;
        /* 从内核结构体翻译到 ABI 结构体。**不能直接把 ata_device 拷给用户**：
         * 那是把内核内存布局暴露成 ABI，以后加个字段就悄悄改变了
         * 用户态看到的布局。显式逐字段翻译是有意的摩擦。
         *
         * 注意这里用的是 include/reynux/ata.h 里的**同一个** ata_device。
         * 以前这里手抄过一份"字段顺序一样"的影子结构体，加字段后两边
         * 静默错位 —— 安装器的设备列表因此显示 "0.0 MB 0 扇区" 加乱码型号。
         * 不要退回那个做法。 */
        reynux_blk info;
        memset(&info, 0, sizeof(info));
        info.index = (u32)a0;
        info.present = (u32)dev->present;
        info.lba48 = (u32)dev->lba48;
        /* ATAPI 光盘的物理扇区是 2048 字节，但**块设备 ABI 一律按 512 记账**
         * （镜像头、安装器的 LBA 换算都以此为基准）。所以这里报 512，
         * 并把容量换算成 512B 扇区数，用户态不必知道介质差别。 */
        info.sector_size = 512;
        info.sectors = dev->atapi ? dev->sectors * 4 : dev->sectors;
        info.bytes = info.sectors * 512;
        /* 让用户态能区分只读光盘与可写硬盘 —— 安装器靠它决定谁是源、
         * 谁是目标，不必去猜"哪个设备有镜像头"。 */
        info.atapi = (u32)dev->atapi;
        for (int i = 0; i < REYNUX_BLK_MODEL_MAX - 1; i++) {
            info.model[i] = dev->model[i];
            if (!dev->model[i]) break;
        }
        copy_to_user(out, &info, sizeof(info));
        return 0;
    }
    case SYS_BLK_READ:
    case SYS_BLK_WRITE:
    case SYS_BLK_SELFTEST: {
        /* 写整盘能毁掉机器 —— **必须**是 root。
         * 这条检查是加 uid 字段的全部理由；没有它，
         * "安装器只能由管理员运行"就只是一句话。 */
        if (!p || p->uid != 0) return REYNUX_EPERM;
        ata_device *dev = ata_get((int)a0);
        if (!dev) return REYNUX_ENOENT;

        if (nr == SYS_BLK_SELFTEST) {
            int passed = 0;
            if (ata_selftest((int)a0, &passed) < 0) return REYNUX_EIO;
            if (a1) copy_to_user((void *)a1, &passed, sizeof(passed));
            return 0;
        }

        u64 lba = a1;
        u32 count = (u32)a2;
        void *ubuf = (void *)a3;
        if (!ubuf || count == 0) return REYNUX_EINVAL;
        if (count > 1024) return REYNUX_EINVAL;   /* 单次上限 512KB */

        /* 内核必须过自己的缓冲：ATA 是 PIO 搬运，地址要落在内核能直接
         * 访问的物理连续区。用户缓冲区是虚拟地址（可能跨页、可能是 COW
         * 共享页），直接让 insw 往那儿写会在缺页时把 PIO 时序打断。 */
        u8 *kb = kmalloc((u64)count * 512);
        if (!kb) return REYNUX_ENOMEM;
        int rc;
        if (nr == SYS_BLK_READ) {
            rc = ata_read(dev, lba, count, kb);
            if (rc != 0)
                /* 读失败时把"哪台设备、哪个 LBA、多少扇区"打出来。
                 * 这个失败有太多种（对齐、介质错、驱动器忙），
                 * 不打参数就只能靠猜，用户态只拿到一个 EIO。 */
                klog(7, "[blk] read failed: dev=%d lba=%llu count=%u atapi=%d\n",
                     (int)a0, (unsigned long long)lba, count, dev->atapi);
            else
                copy_to_user(ubuf, kb, (u64)count * 512);
        } else {
            copy_from_user(kb, ubuf, (u64)count * 512);
            rc = ata_write(dev, lba, count, kb);
        }
        kfree(kb);
        return rc == 0 ? 0 : REYNUX_EIO;
    }
    case SYS_SETUID: {
        /* 只有 root 能改身份。少了这一条，任何进程都能把自己变成 root，
         * 上面的 uid==0 检查就变成自欺欺人。 */
        if (!p) return REYNUX_EINVAL;
        if (p->uid != 0) return REYNUX_EPERM;
        p->uid = (u32)a0;
        p->gid = (u32)a1;
        return 0;
    }
    case SYS_GETUID:
        return p ? (u64)p->uid : 0;

    /* ---- 信号 --------------------------------------------------------- */
    case SYS_KILL: {
        if (!p) return REYNUX_EINVAL;
        u32 pid = (u32)a0;
        int sig = (int)a1;
        if (sig <= 0 || sig >= REYNUX_NSIG) return REYNUX_EINVAL;
        process *tgt = process_find(pid);
        if (!tgt) return REYNUX_ESRCH;
        /* 权限：发信号给别的用户要 root。同 UID 之间允许（自己杀自己、
         * shell 杀自己的子进程都靠这条）。内核直接 exec 起来的 init 是
         * uid 0，所以登录后 shell 的 uid 是认证结果，这条检查是真的。 */
        if (tgt->uid != p->uid && p->uid != 0) return REYNUX_EPERM;
        return signal_send(tgt, sig);
    }
    case SYS_SIGNAL: {
        if (!p) return REYNUX_EINVAL;
        int sig = (int)a0;
        u64 act = a1;
        if (sig <= 0 || sig >= REYNUX_NSIG) return REYNUX_EINVAL;
        /* SIGKILL / SIGSEGV 不可捕获、不可忽略 —— 但**不要返回错误**：
         * POSIX 里 sigaction(SIGKILL,...) 报 EINVAL 是对的，而这里返回
         * 旧动作更省事也更好用（调用方拿到 DFL 就知道"我拦不住它"）。
         * 真正的强制点不在这张表上，而在 signal_deliver 里硬判。 */
        if (sig == REYNUX_SIGKILL || sig == REYNUX_SIGSEGV)
            return REYNUX_SIG_DFL;
        u64 old = p->sig_handler[sig];
        p->sig_handler[sig] = act;
        if (act == REYNUX_SIG_IGN) p->sig_ignore |= (1ULL << sig);
        else                       p->sig_ignore &= ~(1ULL << sig);
        return (u64)old;
    }
    case SYS_SIGRETURN:
        return signal_sigreturn(r);
    case SYS_FOREGROUND:
        if (!p) return REYNUX_EINVAL;
        signal_set_foreground((u32)a0);
        return 0;

    case SYS_GETINFO: {
        reynux_info info = {0};
        info.magic = REYNUX_SYS_MAGIC;
        info.version = 1;
        info.ncpus = n_cpus_online;
        info.mem_total = pmm_total_bytes();
        info.mem_free = pmm_free_bytes();
        info.uptime_ns = time_uptime_ns();
        strncpy_safe(info.banner, sizeof(info.banner), "ReyNux v2.0 (EEVDF+COW+IPC)");
        copy_to_user((void *)a0, &info, sizeof(info));
        return 0;
    }
    case SYS_CAP_INSERT: {
        struct kobject *obj = (struct kobject *)a0;
        u8 rights = (u8)a1;
        return cap_insert(p, obj, rights);
    }
    case SYS_CAP_LOOKUP: {
        u64 handle = a0;
        u8 need_rights = (u8)a1;
        struct kobject *obj = cap_lookup(p, handle, need_rights);
        return obj ? 0 : -1;
    }
    case SYS_CAP_REMOVE: {
        u64 handle = a0;
        return cap_remove(p, handle);
    }
    case SYS_CAP_TRANSFER: {
        process *dst = p;
        process *src = (process *)a1;
        u64 src_handle = a2;
        u8 rights = (u8)a3;
        return cap_transfer(dst, src, src_handle, rights);
    }
    case SYS_THREAD_CREATE: {
        u64 entry = a0, stack = a1, arg = a2;
        thread *t = thread_create(p, entry, stack, arg);
        if (!t) return REYNUX_ENOMEM;
        cpu *c = this_cpu();
        t->se.vruntime = c->min_vruntime;
        sched_enqueue(t);
        return cap_insert(p, &t->hdr, CAP_ALL);
    }
    case SYS_THREAD_EXIT:
        kthread_exit();
        return 0;

    /* ==================================================================
     * 网络 syscall —— 把 kernel/net 那条协议栈接到用户态。
     *
     * 这一层刻意做得**只做参数搬运**：真正的事全在 net_socket_* 里
     * （kernel/net/socket.c）。原因和块设备那一组一样 —— socket 的 fd
     * 走的是同一条 VFS fd 表，而"fd → socket"的查找必须有进程上下文，
     * 这些都只有 socket.c 知道；syscall.c 只需要把 reynux_addr 摊平、
     * 把返回值符号扩展回去。
     *
     * 参数搬运统一走 copy_*_user：v0.1 里它就是一次 memcpy（用户态与
     * 内核同一个地址空间），但仍然不直接解引用用户指针 —— 将来真要加
     * 范围校验时，只改那两个函数就够，不必回来翻每一个 syscall。
     *
     * 阻塞点：SYS_RECVFROM / SYS_ACCEPT 会阻塞当前线程（语义同 SYS_RECV）。
     * 这是合法的 —— syscall 只可能从用户线程进入，不会在中断上下文里跑。
     * ================================================================== */
    case SYS_SOCKET: {
        if (!p) return REYNUX_EINVAL;
        int newfd = -1;
        int rc = net_socket_create(p, (int)a0, &newfd);
        return rc < 0 ? (u64)(long)rc : (u64)(u32)newfd;
    }
    case SYS_BIND: {
        if (!p) return REYNUX_EINVAL;
        /* 地址可省（a1==NULL）：等价于 bind(0.0.0.0:0)，即"随便给我个
         * 本地地址 + 临时端口"。UDP 客户端最常用这一种。 */
        reynux_addr a = { IP4_ANY, 0, 0 };
        if (a1 && copy_from_user(&a, (const void *)a1, sizeof(a)) < 0)
            return REYNUX_EFAULT;
        return (u64)(long)net_socket_bind(p, (int)a0, (ip4_t)a.ip, (port_t)a.port);
    }
    case SYS_CONNECT: {
        if (!p) return REYNUX_EINVAL;
        reynux_addr a;
        if (!a1) return REYNUX_EFAULT;      /* 没有对端可连 */
        if (copy_from_user(&a, (const void *)a1, sizeof(a)) < 0)
            return REYNUX_EFAULT;
        return (u64)(long)net_socket_connect(p, (int)a0, (ip4_t)a.ip, (port_t)a.port);
    }
    case SYS_SENDTO: {
        if (!p) return REYNUX_EINVAL;
        /* a3==NULL → 用 connect() 记下的默认对端（UDP 的常见用法）。
         * ip=0 且 port=0 走同一条路，所以两种写法都收。 */
        reynux_addr a = { IP4_NONE, 0, 0 };
        if (a3 && copy_from_user(&a, (const void *)a3, sizeof(a)) < 0)
            return REYNUX_EFAULT;
        return (u64)(long)net_socket_sendto(p, (int)a0, (const void *)a1,
                                            (u32)a2, (ip4_t)a.ip, (port_t)a.port);
    }
    case SYS_RECVFROM: {
        if (!p) return REYNUX_EINVAL;
        ip4_t  sip = IP4_NONE;
        port_t spr = 0;
        int rc = net_socket_recvfrom(p, (int)a0, (void *)a1, (u32)a2, &sip, &spr);
        /* 只在**真的收到了数据**时回填来源地址。失败时写 0 会让调用方
         * 把"对端是 0.0.0.0:0"和"这次没收到"混为一谈。 */
        if (rc >= 0 && a3) {
            reynux_addr a = { sip, spr, 0 };
            copy_to_user((void *)a3, &a, sizeof(a));
        }
        return (u64)(long)rc;
    }
    case SYS_LISTEN:
        if (!p) return REYNUX_EINVAL;
        return (u64)(long)net_socket_listen(p, (int)a0, (int)a1);
    case SYS_ACCEPT: {
        if (!p) return REYNUX_EINVAL;
        ip4_t  sip = IP4_NONE;
        port_t spr = 0;
        int newfd = -1;
        int rc = net_socket_accept(p, (int)a0, &sip, &spr, &newfd);
        if (rc < 0) return (u64)(long)rc;
        if (a1) {
            reynux_addr a = { sip, spr, 0 };
            copy_to_user((void *)a1, &a, sizeof(a));
        }
        return (u64)(u32)newfd;
    }
    case SYS_SOCKNAME: {
        if (!p) return REYNUX_EINVAL;
        ip4_t  sip = IP4_NONE;
        port_t spr = 0;
        int rc = a2 ? net_socket_peer(p, (int)a0, &sip, &spr)
                    : net_socket_local(p, (int)a0, &sip, &spr);
        if (rc < 0) return (u64)(long)rc;
        if (a1) {
            reynux_addr a = { sip, spr, 0 };
            copy_to_user((void *)a1, &a, sizeof(a));
        }
        return 0;
    }
    case SYS_SETSOCKOPT:
        if (!p) return REYNUX_EINVAL;
        return (u64)(long)net_socket_setopt(p, (int)a0, (int)a1, a2);
    case SYS_NETIF: {
        if (!a1) return REYNUX_EFAULT;
        reynux_netif tmp;
        if (net_fill_iface_idx(&tmp, (u32)a0) < 0) return REYNUX_ENOENT;
        copy_to_user((void *)a1, &tmp, sizeof(tmp));
        return 0;
    }
    case SYS_NETINFO: {
        if (!a0) return REYNUX_EFAULT;
        reynux_netstat tmp;
        net_fill_stat(&tmp);
        copy_to_user((void *)a0, &tmp, sizeof(tmp));
        return 0;
    }

    /* ---- 图形界面 ---------------------------------------------------- */
    case SYS_FBINFO: {
        if (!a0) return REYNUX_EFAULT;
        if (!fb_active()) return REYNUX_ENODEV;
        reynux_fb f;
        f.width  = fb_width();
        f.height = fb_height();
        f.pitch  = fb_pitch();
        f.format = fb_format();
        copy_to_user((void *)a0, &f, sizeof(f));
        return 0;
    }
    case SYS_FB_BLIT: {
        if (!fb_active()) return REYNUX_ENODEV;
        const u32 *px = (const u32 *)a4;
        int uw = (int)(s32)a2, uh = (int)(s32)a3;   /* 用户缓冲的行宽/行数 */
        int x = (int)(s32)a0, y = (int)(s32)a1;
        if (!px || uw <= 0 || uh <= 0) return REYNUX_EINVAL;
        /* 上限只是防止"用户态传了个天文数字导致内核算溢出"。
         * 真正越界的读不会发生：下面按屏幕裁剪后才逐行取源像素。 */
        if (uw > 4096 || uh > 4096) return REYNUX_EINVAL;

        /* 裁剪：只提交屏幕内的部分。注意源缓冲的**行宽仍是原始的 uw**
         * （用户态按 w×h 紧凑排列），所以裁剪要在两个坐标里同时做偏移 ——
         * 只裁目标不裁源，窗口贴边时画面整体错位。 */
        int sx = 0, sy = 0;
        int w = uw, h = uh;
        if (x < 0) { sx = -x; w += x; x = 0; }
        if (y < 0) { sy = -y; h += y; y = 0; }
        if (x >= (int)fb_width() || y >= (int)fb_height()) return 0;
        if (x + w > (int)fb_width())  w = (int)fb_width() - x;
        if (y + h > (int)fb_height()) h = (int)fb_height() - y;
        if (w <= 0 || h <= 0) return 0;

        for (int r = 0; r < h; r++) {
            const u32 *src = px + (u64)(sy + r) * (u32)uw + (u32)sx;
            fb_blit_rgb(x, y + r, src, w);
        }
        return 0;
    }
    case SYS_MOUSE: {
        if (!a0) return REYNUX_EFAULT;
        if (!mouse_ready()) return REYNUX_ENODEV;
        reynux_mouse m;
        mouse_state(&m);
        copy_to_user((void *)a0, &m, sizeof(m));
        return 0;
    }
    case SYS_KBD_POLL: {
        /* 非阻塞：没有输入返回 -1（用户态按 <0 判断）。走的是与行编辑器
         * 同一只输入缓冲，所以 GUI 和别的程序不会各读一半。 */
        int c = console_trygetc();
        return c < 0 ? (u64)-1 : (u64)(u32)c;
    }
    case SYS_FB_CONSOLE: {
        /* on=1：桌面接管屏幕，内核控制台停止写显存并把显存清黑（固件可能
         * 在 pitch 行尾留白里留过东西）。on=0：控制台把 cells[] 原样重画回去。 */
        if (!fb_active()) return REYNUX_ENODEV;
        if (a0) { console_suspend_fb(); fb_clear_all(); }
        else    { console_resume_fb(); }
        return 0;
    }

    /* ---- 电源 ----------------------------------------------------------
     * 这两个调用**正常情况下不会返回**（机器断电/复位）。真返回了，说明
     * 固件不认所有已知的关机路径，此时 acpi_* 已把 CPU 停住并打过日志；
     * 兜底再回一个 -ENOSYS，让任何走到这里的用户态代码至少能报错。 */
    case SYS_REBOOT:
        klog(7, "[sys] reboot requested by pid %u\n", p ? p->pid : 0);
        acpi_reboot();
        return (u64)-REYNUX_ENOSYS;
    case SYS_POWEROFF:
        klog(7, "[sys] poweroff requested by pid %u\n", p ? p->pid : 0);
        acpi_poweroff();
        return (u64)-REYNUX_ENOSYS;
    case SYS_PCI_LIST: {
        /* 把 PCI 枚举结果抄给用户态（ReyaiOS 设备管理器 / USB 枚举）。
         * 只读快照：枚举在 kmain 里早已完成，这里不碰硬件。 */
        if (!a0) return REYNUX_EFAULT;
        u32 n = pci_device_count(), max = (u32)a1;
        if (max > REYNUX_PCI_MAX) max = REYNUX_PCI_MAX;
        if (max > n) max = n;
        reynux_pci *out = (reynux_pci *)a0;
        for (u32 i = 0; i < max; i++) {
            const pci_dev *d = pci_device(i);
            reynux_pci t;
            t.bus = d->bus; t.dev = d->dev; t.func = d->func;
            t.vendor = d->vendor; t.device = d->device;
            t.revision = d->revision; t.progif = d->progif;
            t.subclass = d->subclass; t.class = d->class;
            t.irq = d->irq;
            memset(t._pad, 0, sizeof(t._pad));
            copy_to_user(&out[i], &t, sizeof(t));
        }
        return max;
    }

    default:
        return REYNUX_ENOSYS;
    }
}

/* SYS_SLEEP 辅助：定时器唤醒当前线程 */
void wakeup_thread_current_after_sleep(void *arg)
{
    thread *t = (thread *)arg;
    wakeup_thread(t);
}

/* exec 暂存区（process_exec 写入，syscall 读取） */
u64 exec_entry, exec_rsp, exec_arg;
