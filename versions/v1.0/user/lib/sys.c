/*
 * ReyaiOS 运行库 — syscall 封装
 *
 * 用户态唯一"进内核"的地方。所有函数把内核的 -errno 返回值翻译成 -1 并
 * 把错误码留在 errno 里（POSIX 风格），方便调用方写 `if (x < 0)`。
 *
 * 两个内核细节会直接影响这里的写法，写错就是"偶尔少读几个字节"这类难查的
 * 毛病，所以显式记下来：
 *   1. SYS_READ / SYS_WRITE 在内核侧各有 1024 字节的弹跳缓冲，**单次调用
 *      最多搬 1024 字节**（多给会被悄悄截断）。所以 fs_read / fs_write
 *      必须循环，不能假设"给多少就传多少"。
 *   2. 路径参数由内核逐字节拷到 NUL 为止，因此传一个正常以 NUL 结尾的
 *      字符串就安全，不需要额外的缓冲余量。
 */
#include "rey.h"

int errno;

/* -------------------------------------------------------------- 输出原语 */
int out_n(int fd, const void *p, usize n)
{
    const u8 *b = p;
    usize done = 0;
    while (done < n) {
        long r = sys_write(fd, b + done, n - done);
        if (r <= 0) return done ? (int)done : -1;
        done += (usize)r;
    }
    return (int)done;
}

int out_str(int fd, const char *s) { return out_n(fd, s, strlen(s)); }

int out_char(int fd, char c) { return out_n(fd, &c, 1); }

int out_line(int fd, const char *s)
{
    out_str(fd, s);
    return out_char(fd, '\n');
}

/* -------------------------------------------------------------- syscall */
long sys_write(int fd, const void *buf, u64 n)
{
    /* 内核单次上限 1024：这里切开循环，调用方不必关心。 */
    const u8 *b = buf;
    u64 done = 0;
    while (done < n) {
        u64 chunk = n - done;
        if (chunk > 1024) chunk = 1024;
        long r = (long)reynux_syscall3(SYS_WRITE, (u64)fd, (u64)(b + done), chunk);
        if (r < 0) { errno = (int)r; return done ? (long)done : r; }
        if (r == 0) break;
        done += (u64)r;
    }
    return (long)done;
}

long sys_read(int fd, void *buf, u64 n)
{
    u8 *b = buf;
    u64 done = 0;
    while (done < n) {
        u64 chunk = n - done;
        if (chunk > 1024) chunk = 1024;
        long r = (long)reynux_syscall3(SYS_READ, (u64)fd, (u64)(b + done), chunk);
        if (r < 0) { errno = (int)r; return done ? (long)done : r; }
        if (r == 0) break;
        done += (u64)r;
        /* 一次只搬一块就返回：短读是合法结果，调用方按需再要。
         * 关键是**不能**在这里"补齐到 n 字节"—— 对 /dev/kbd 这种原始模式
         * 输入源，多读一次就会把用户还没打算消费的按键吞掉。 */
        if (n > 1) break;
    }
    return (long)done;
}

long sys_open(const char *path, int flags)
{
    long r = (long)reynux_syscall2(SYS_OPEN, (u64)path, (u64)flags);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_close(int fd)
{
    long r = (long)reynux_syscall1(SYS_CLOSE, (u64)fd);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_lseek(int fd, long off, int whence)
{
    u64 out = 0;
    long r = (long)reynux_syscall4(SYS_LSEEK, (u64)fd, (u64)off, (u64)whence, (u64)&out);
    if (r < 0) { errno = (int)r; return r; }
    return (long)out;
}

long sys_fstat(const char *path, u64 *size, int *type)
{
    long r = (long)reynux_syscall3(SYS_FSTAT, (u64)path, (u64)size, (u64)type);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_mkdir(const char *path)
{
    long r = (long)reynux_syscall1(SYS_MKDIR, (u64)path);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_unlink(const char *path, int allow_dir)
{
    long r = (long)reynux_syscall2(SYS_UNLINK, (u64)path, (u64)allow_dir);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_readdir(const char *path, u64 idx, char *name, int nsz, int *type)
{
    long r = (long)reynux_syscall5(SYS_READDIR, (u64)path, idx,
                                   (u64)name, (u64)nsz, (u64)type);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_pipe(int fd[2])
{
    long r = (long)reynux_syscall1(SYS_PIPE, (u64)fd);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_dup2(int oldfd, int newfd)
{
    long r = (long)reynux_syscall2(SYS_DUP2, (u64)oldfd, (u64)newfd);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_chdir(const char *path)
{
    long r = (long)reynux_syscall1(SYS_CHDIR, (u64)path);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_getcwd(char *buf, usize cap)
{
    long r = (long)reynux_syscall2(SYS_GETCWD, (u64)buf, (u64)cap);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_fork(void)
{
    long r = (long)reynux_syscall0(SYS_FORK);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_exec(const char *path, char *const argv[])
{
    long r = (long)reynux_syscall2(SYS_EXEC, (u64)path, (u64)argv);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_wait(u32 *pid, int *status)
{
    long r = (long)reynux_syscall2(SYS_WAIT, (u64)pid, (u64)status);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_getpid(void) { return (long)reynux_syscall0(SYS_GETPID); }

long sys_exit(int code)
{
    reynux_syscall1(SYS_EXIT, (u64)code);
    for (;;) { }                       /* 不返回 */
}

long sys_time(void) { return (long)reynux_syscall0(SYS_TIME); }

/* 硬件实时钟。内核在 RTC 不可用（CMOS 读到非法值）时返回 0，这里原样透传 ——
 * 调用方必须把 0 当作"拿不到时间"处理，而不是当 1970-01-01 处理。 */
long sys_rtc(void) { return (long)reynux_syscall0(SYS_RTC); }

/* 全系统进程快照。第三个参数（返回的实际条数）内核用返回值给，不占参数。 */
long sys_proclist(reynux_proc *buf, u32 max)
{
    long r = (long)reynux_syscall2(SYS_PROCLIST, (u64)buf, max);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_sleep_ns(u64 ns) { return (long)reynux_syscall1(SYS_SLEEP, ns); }
long sys_yield(void) { return (long)reynux_syscall0(SYS_YIELD); }

long sys_getinfo(reynux_info *info)
{
    long r = (long)reynux_syscall1(SYS_GETINFO, (u64)info);
    if (r < 0) errno = (int)r;
    return r;
}

void sleep_ms(u64 ms) { sys_sleep_ns(ms * 1000000ULL); }

/* ------------------------------------------------------------ 块设备
 * 安装器（/bin/install）靠这几个调用读写整盘。
 * 它们与文件接口的关系：文件接口操作的是**内存文件系统（ramfs）**，
 * 块设备接口操作的是**物理扇区** —— 后者是安装器唯一能"把系统写到盘上"
 * 的手段，因为还没有可写的磁盘文件系统。
 *
 * 权限：内核侧 SYS_BLK_WRITE / SYS_BLK_SELFTEST 要求 uid==0。
 * 这些封装不做权限判断（判断在内核里，而且必须是 —— 用户态的限制
 * 只能约束守规矩的程序）。这里只是把 errno 翻出来。
 */
long sys_blk_count(void)
{
    long r = (long)reynux_syscall0(SYS_BLK_COUNT);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_blk_info(int idx, reynux_blk *out)
{
    long r = (long)reynux_syscall2(SYS_BLK_INFO, (u64)idx, (u64)out);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_blk_read(int idx, u64 lba, u32 count, void *buf)
{
    long r = (long)reynux_syscall4(SYS_BLK_READ, (u64)idx, lba, (u64)count,
                                   (u64)buf);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_blk_write(int idx, u64 lba, u32 count, const void *buf)
{
    long r = (long)reynux_syscall4(SYS_BLK_WRITE, (u64)idx, lba, (u64)count,
                                   (u64)buf);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_blk_selftest(int idx, int *passed)
{
    long r = (long)reynux_syscall2(SYS_BLK_SELFTEST, (u64)idx, (u64)passed);
    if (r < 0) errno = (int)r;
    return r;
}

long sys_getuid(void) { return (long)reynux_syscall0(SYS_GETUID); }

long sys_setuid(u32 uid, u32 gid)
{
    long r = (long)reynux_syscall2(SYS_SETUID, (u64)uid, (u64)gid);
    if (r < 0) errno = (int)r;
    return r;
}

int sys_fd_valid(int fd)
{
    u64 out = 0;
    long r = (long)reynux_syscall4(SYS_LSEEK, (u64)fd, 0, 1, (u64)&out);
    return r >= 0;
}

/* ---------------------------------------------------------------- 信号 */
long sys_kill(u32 pid, int sig)
{
    long r = (long)reynux_syscall2(SYS_KILL, (u64)pid, (u64)sig);
    if (r < 0) errno = (int)r;
    return r;
}

/* 装信号动作。返回旧动作（SIG_DFL / SIG_IGN / 旧处理函数地址），
 * 参数非法返回 -1。 */
long sys_signal(int sig, void (*handler)(int))
{
    long r = (long)reynux_syscall2(SYS_SIGNAL, (u64)sig, (u64)(uptr)handler);
    if (r < 0) errno = (int)r;
    return r;
}

/* 登记前台进程：Ctrl+C 打给它。传 0 表示交还给行编辑器。 */
long sys_foreground(u32 pid)
{
    long r = (long)reynux_syscall1(SYS_FOREGROUND, (u64)pid);
    if (r < 0) errno = (int)r;
    return r;
}
