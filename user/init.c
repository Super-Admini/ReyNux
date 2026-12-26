/*
 * ReyNux 用户态库 + init/shell
 *
 * 提供 syscall 内联桩（reynux/syscall.h）、printf、字符串、read/write 行封装。
 * 这是用户态第一个进程：读 /dev/console，执行内建命令。
 */
#include "reynux/syscall.h"

/* ---- freestanding 字符串 ---- */
static usize ustrlen(const char *s) { const char *p=s; while(*p)p++; return p-s; }
static int ustrcmp(const char *a, const char *b){ while(*a&&*a==*b){a++;b++;} return (u8)*a-(u8)*b; }
static void ustrcpy(char *d, const char *s){ while((*d++=*s++)); }
static char *ustrchr(const char *s, int c){ for(;*s;s++) if(*s==(char)c) return (char*)s; return 0; }
static int ustrncmp(const char *a, const char *b, usize n){
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? (int)(u8)*a - (int)(u8)*b : 0;
}

/* ---- write/read 封装 ---- */
static int uwrite(int fd, const void *buf, u64 n) { return (int)reynux_syscall3(SYS_WRITE, fd, (u64)buf, n); }
static int uread(int fd, void *buf, u64 n) { return (int)reynux_syscall3(SYS_READ, fd, (u64)buf, n); }

static void uprint(const char *s) { uwrite(1, s, ustrlen(s)); }

static void uprintf_u(u64 v, u32 base) {
    char buf[32]; const char *d = "0123456789abcdef";
    int i=0;
    if(!v){ uwrite(1,"0",1); return; }
    while(v){ buf[i++]=d[v%base]; v/=base; }
    char out[32]; for(int j=0;j<i;j++) out[j]=buf[i-1-j];
    uwrite(1,out,i);
}
static void uprint_dec(u64 v){ uprintf_u(v,10); }
static void uprint_hex(u64 v){ uprintf_u(v,16); }

static int readline(char *buf, int max) {
    int n = 0;
    while (n < max - 1) {
        char c;
        int r = uread(0, &c, 1);   /* /dev/console 行模式：读到 \n */
        if (r <= 0) break;
        if (c == '\n') { uwrite(1, "\n", 1); break; }
        if (c == 0x08 && n > 0) { n--; uwrite(1, "\b \b", 3); continue; }
        buf[n++] = c;
        uwrite(1, &c, 1);
    }
    buf[n] = 0;
    return n;
}

/* ---- 命令 ---- */
static void cmd_info(void) {
    reynux_info info;
    reynux_syscall1(SYS_GETINFO, (u64)&info);
    /* info.banner 已经是完整的 "ReyNux v0.1 (EEVDF+COW+IPC)"，这里不要再加前缀。
     * 原来写的是 uprint("ReyNux "); uprint(info.banner); —— 前缀和 banner 里的
     * 名字撞在一起，`info` 命令会打出 "ReyNux ReyNux v0.1 (...)"。
     * （改名之前就是 "Rey Rey v0.1"，只是没人盯着看。） */
    uprint(info.banner); uprint("\n");
    uprint("cpus: "); uprint_dec(info.ncpus); uprint("\n");
    uprint("mem: "); uprint_dec(info.mem_total >> 20); uprint("MB total, ");
    uprint_dec(info.mem_free >> 20); uprint("MB free\n");
    uprint("uptime: "); uprint_dec(info.uptime_ns / 1000000); uprint(" ms\n");
    uprint("pid: "); uprint_dec(reynux_syscall0(SYS_GETPID)); uprint("\n");
}

static void cmd_fork_test(void) {
    u64 r = reynux_syscall0(SYS_FORK);
    if (r == 0) {
        /* 子进程 */
        uprint("[child] I am the child, pid="); uprint_dec(reynux_syscall0(SYS_GETPID)); uprint("\n");
        reynux_syscall2(SYS_LOG, (u64)"child says hi\n", 14);
        reynux_syscall1(SYS_EXIT, 0);
    } else {
        uprint("[parent] forked child pid="); uprint_dec(r); uprint("\n");
        u32 pid; int status;
        reynux_syscall2(SYS_WAIT, (u64)&pid, (u64)&status);
        uprint("[parent] child "); uprint_dec(pid); uprint(" exited\n");
    }
}

static void cmd_ipc_test(void) {
    /* 创建 endpoint，fork，父子 send/recv */
    u64 ep = reynux_syscall0(SYS_SEND);  /* 占位：实际需 endpoint_create */
    (void)ep;
    uprint("(ipc test needs SYS_CHANNEL_CREATE + send/recv)\n");
}

static void cmd_help(void) {
    uprint("ReyNux shell commands:\n");
    uprint("  info     - kernel status\n");
    uprint("  fork     - fork test (child prints & exits)\n");
    uprint("  ipc      - ipc test\n");
    uprint("  ls /path - list ramfs (via stat)\n");
    uprint("  cat path - print file\n");
    uprint("  yield    - yield cpu\n");
    uprint("  exit     - exit\n");
}

static void cmd_cat(char *path) {
    int fd = (int)reynux_syscall2(SYS_OPEN, (u64)path, 0);
    if (fd < 0) { uprint("cat: cannot open "); uprint(path); uprint("\n"); return; }
    char buf[256];
    int n;
    while ((n = uread(fd, buf, sizeof(buf))) > 0) uwrite(1, buf, n);
    reynux_syscall1(SYS_CLOSE, fd);
}

/* 执行一行命令（交互输入与 /etc/rc 共用同一条分发路径，
 * 这样启动脚本和手敲命令的行为不会分叉）。返回 0 表示请求退出。 */
static int run_line(char *line)
{
    if (!line[0]) return 1;
    if (!ustrcmp(line, "help")) cmd_help();
    else if (!ustrcmp(line, "info")) cmd_info();
    else if (!ustrcmp(line, "fork")) cmd_fork_test();
    else if (!ustrcmp(line, "ipc")) cmd_ipc_test();
    else if (!ustrcmp(line, "yield")) reynux_syscall0(SYS_YIELD);
    else if (!ustrcmp(line, "exit")) return 0;
    else if (!ustrncmp(line, "cat ", 4)) cmd_cat(line + 4);
    else { uprint("unknown: "); uprint(line); uprint("\n"); }
    return 1;
}

/* 启动脚本：/etc/rc 每行一条命令（'#' 开头为注释）。
 * 没有这个文件就跳过 —— 交互 shell 照常。initrd 里放一份就能无人值守
 * 跑一遍命令集，headless 环境（没有键鼠注入通道）下这是唯一能验证
 * 命令分发的方式。 */
static void run_rc(void)
{
    int fd = (int)reynux_syscall2(SYS_OPEN, (u64)"/etc/rc", 0 /* O_RDONLY */);
    if (fd < 0) return;

    uprint("[rc] /etc/rc\n");
    char buf[512];
    int n = uread(fd, buf, sizeof(buf) - 1);
    reynux_syscall1(SYS_CLOSE, fd);
    if (n <= 0) return;
    buf[n] = 0;

    char line[128];
    int li = 0;
    for (int i = 0; i <= n; i++) {
        char c = (i == n) ? '\n' : buf[i];
        if (c == '\r') continue;
        if (c == '\n') {
            line[li] = 0;
            if (li > 0 && line[0] != '#') {
                uprint("reynux# "); uprint(line); uprint("\n");
                run_line(line);
            }
            li = 0;
            continue;
        }
        if (li < (int)sizeof(line) - 1) line[li++] = c;
    }
    uprint("[rc] done\n");
}

void _start(void) {
    /* 把 /dev/console 打开为 fd 0/1/2（stdin/stdout/stderr）。
     * 进程初始无文件描述符，read/write 必须依赖这一步。 */
    for (int i = 0; i < 3; i++)
        reynux_syscall2(SYS_OPEN, (u64)"/dev/console", 2 /* O_RDWR */);

    uprint("\nReyNux userland init v4.2A (pid="); uprint_dec(reynux_syscall0(SYS_GETPID)); uprint(")\n");

    run_rc();

    uprint("Type 'help' for commands.\n");
    for (;;) {
        uprint("reynux# ");
        char line[128];
        int n = readline(line, sizeof(line));
        if (n <= 0) { reynux_syscall0(SYS_YIELD); continue; }
        if (!run_line(line)) reynux_syscall1(SYS_EXIT, 0);
    }
}
