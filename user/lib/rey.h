/*
 * ReyaiOS 8.2 — 用户空间运行库
 *
 * 这是 ReyaiOS 上所有程序共用的运行库（freestanding，不依赖任何外部 libc）。
 * 分层：
 *     sys.c    syscall 封装（唯一的"进内核"入口）
 *     str.c    字符串/内存
 *     fmt.c    printf 系列
 *     heap.c   malloc/free（底下是 VMO + vm_map）
 *     fs.c     文件、目录、路径
 *     tty.c    终端控制 + 按键/行编辑
 *     sha256.c 口令散列
 *     account.c /etc/passwd /etc/shadow
 *     crt0.c   _start → main
 */
#pragma once

#include "reynux/syscall.h"   /* u8/u32/u64/usize + syscall 内联桩 + 错误码 */

/* ============================================================== 系统身份 */
#define REYAI_OS_NAME     "ReyaiOS"
#define REYAI_VERSION     "10"
#define REYAI_EDITION     "plus"
/* 版本显示名 = REYAI_VERSION REYAI_EDITION **无缝拼接**（"10plus"）：
 * 所有 printf/snprintf 拼版本处一律 "%s%s" 不加空格 —— 用户指定的版本名
 * 是 "ReyaiOS 10plus"（批10）。文件名连写 reyaios-10plus.*（build_reyai.py）。 */
#define REYAI_HOSTNAME    "reyai"
#define REYAI_KERNEL      "ReyNux 4.2A"
#define REYAI_ISSUE_FILE  "/etc/issue"
#define REYAI_PASSWD      "/etc/passwd"
#define REYAI_SHADOW      "/etc/shadow"
#define REYAI_MOTD        "/etc/motd"
#define REYAI_VERSIONFILE "/etc/reyai-release"

#define REYAI_ROOT_DIR    "/"
#define REYAI_TMP_DIR     "/tmp"
#define REYAI_VAR_DIR     "/var"
#define REYAI_LOG_DIR     "/var/log"
#define REYAI_PKG_DB      "/var/lib/reyapkg/db"
#define REYAI_PKG_REPO    "/var/cache/rpkg"

/* ============================================================== 基本常量 */
#ifndef NULL
#define NULL ((void *)0)
#endif
#define PATH_MAX  512
#define NAME_MAX  128
#define LINE_MAX  1024

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* open flags —— 与内核 kernel.h 的 O_* 保持一致 */
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  4
#define O_TRUNC  8

/* VFS 节点类型（与内核 VN_* 一致） */
#define VN_DIR  1
#define VN_FILE 2
#define VN_DEV  3

/* ============================================================== 字符串 */
usize  strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, usize n);
int    strcasecmp(const char *a, const char *b);
char  *strcpy(char *d, const char *s);
char  *strncpy0(char *d, const char *s, usize cap);   /* 一定补 NUL，返回 d */
usize  strlcpy(char *d, const char *s, usize cap);
char  *strcat0(char *d, const char *s, usize cap);    /* 带上限的拼接 */
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *h, const char *n);
int    str_has_prefix(const char *s, const char *p);
char  *strdup(const char *s);

void  *memcpy(void *d, const void *s, usize n);
void  *memset(void *d, int c, usize n);
void  *memmove(void *d, const void *s, usize n);
int    memcmp(const void *a, const void *b, usize n);

int    atoi(const char *s);
long   atol(const char *s);
int    str_to_i64(const char *s, long *out);          /* 严格解析，返回 0/-1 */
void   i64_to_str(long v, char *buf, usize cap);
int    is_space(int c);
int    is_digit(int c);
int    is_alpha(int c);
int    to_lower(int c);
int    to_upper(int c);

/* ============================================================== 格式化 */
typedef __builtin_va_list va_list;
#define va_start __builtin_va_start
#define va_end   __builtin_va_end
#define va_arg   __builtin_va_arg

int vsnprintf(char *out, usize cap, const char *fmt, va_list ap);
int snprintf(char *out, usize cap, const char *fmt, ...);
int printf(const char *fmt, ...);
int fprintf(int fd, const char *fmt, ...);
int fdprintf(int fd, const char *fmt, ...);            /* 同 fprintf，明确语义 */

/* ============================================================== 输出 */
int  out_str(int fd, const char *s);
int  out_n(int fd, const void *p, usize n);
int  out_char(int fd, char c);
int  out_line(int fd, const char *s);                  /* 自动换行 */
void oom(void) __attribute__((noreturn));

/* ============================================================== 内存 */
void  heap_init(void);
void *malloc(usize n);
void *calloc(usize n, usize sz);
void *realloc(void *p, usize n);
void  free(void *p);
usize heap_used(void);

/* ============================================================== 系统调用 */
long  sys_write(int fd, const void *buf, u64 n);
long  sys_read(int fd, void *buf, u64 n);
long  sys_open(const char *path, int flags);
long  sys_close(int fd);
long  sys_lseek(int fd, long off, int whence);
long  sys_fstat(const char *path, u64 *size, int *type);
/* ReyNux 3.0：扩展 stat / chmod / 硬链接 */
long  sys_statx(const char *path, u64 *size, int *type, u32 *mode, u64 *nlink);
long  sys_chmod(const char *path, u32 mode);
long  sys_link(const char *oldpath, const char *newpath);
long  sys_mkdir(const char *path);
long  sys_unlink(const char *path, int allow_dir);
long  sys_readdir(const char *path, u64 idx, char *name, int nsz, int *type);
long  sys_pipe(int fd[2]);
long  sys_dup2(int oldfd, int newfd);
long  sys_chdir(const char *path);
long  sys_getcwd(char *buf, usize cap);
long  sys_fork(void);
long  sys_exec(const char *path, char *const argv[]);
long  sys_wait(u32 *pid, int *status);
long  sys_getpid(void);
long  sys_exit(int code) __attribute__((noreturn));
long  sys_time(void);
long  sys_rtc(void);                                   /* Unix 纪元秒；0 = 无 RTC */
long  sys_proclist(reynux_proc *buf, u32 max);         /* 返回条数，<0 = 失败 */
long  sys_sleep_ns(u64 ns);
long  sys_yield(void);
long  sys_getinfo(reynux_info *info);
void  sleep_ms(u64 ms);
int   sys_fd_valid(int fd);                            /* lseek 探活 */

/* 块设备（安装器用）。内核侧写操作要求 uid==0。 */
long  sys_blk_count(void);                             /* 块设备个数，<0 = 失败 */
long  sys_blk_info(int idx, reynux_blk *out);
long  sys_blk_read(int idx, u64 lba, u32 count, void *buf);
long  sys_blk_write(int idx, u64 lba, u32 count, const void *buf);
long  sys_blk_selftest(int idx, int *passed);          /* 写→读回→比对→恢复 */
long  sys_getuid(void);
long  sys_setuid(u32 uid, u32 gid);                    /* 仅 uid==0 可调 */

/* ============================================================== 信号 */
/* 编号与 POSIX 一致（见内核 include/reynux/syscall.h），所以这里直接给
 * 用户态一份同名常量。动作只有三态：默认（终止）/ 忽略 / 用户函数。 */
#define SIG_DFL  ((void (*)(int))0)
#define SIG_IGN  ((void (*)(int))1)

#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGKILL  9
#define SIGUSR1  10
#define SIGSEGV  11
#define SIGUSR2  12
#define SIGPIPE  13
#define SIGALRM  14
#define SIGTERM  15
#define SIGCHLD  17
#define NSIG     32

long  sys_kill(u32 pid, int sig);
long  sys_signal(int sig, void (*handler)(int));
long  sys_foreground(u32 pid);

/* ============================================================== 图形界面 */
/* 像素一律是 0x00RRGGBB —— 与硬件格式无关，红蓝通道由内核换算。
 * 这样"这台机器是 BGRX 还是 RGBX"的知识只在内核里有一份。 */
#define RGB(r, g, b) ((u32)(((u32)(r) << 16) | ((u32)(g) << 8) | (u32)(b)))

/* 取屏幕几何。没有帧缓冲（引导器没设图形模式）返回 <0。 */
long  sys_fbinfo(reynux_fb *out);
/* 把一块 w×h 的像素（逐行紧凑，共 w*h 个 u32）贴到屏幕 (x,y)。
 * 超出屏幕的部分由内核裁掉。 */
long  sys_fb_blit(int x, int y, int w, int h, const u32 *px);
/* 非阻塞读鼠标状态（坐标是绝对屏幕坐标，内核已夹好）。<0 = 没有鼠标。 */
long  sys_mouse(reynux_mouse *out);
/* 非阻塞取一个按键字节：-1 = 当前无输入。GUI 主循环用它轮询键盘。 */
int   sys_kbd_poll(void);
/* 接管/交还屏幕：on=1 时内核控制台停止写显存（GUI 独占），on=0 恢复。
 * 内核控制台与桌面画的是同一块显存，不接管的话内核输出会盖在窗口上。 */
long  sys_fb_console(int on);

/* 立即重启 / 关机。正常情况下不返回（机器复位或断电）；返回 <0 = 固件
 * 不认任何已知路径（内核已停住 CPU）。开始菜单的"重启/关机"用它。 */
long  sys_reboot(void);
long  sys_poweroff(void);

/* ============================================================== 网络 */
/* BSD socket 风格，但只包内核实现的那部分。SOCK_STREAM/SOCK_DGRAM、
 * SO_RCVTIMEO 常量来自 reynux/syscall.h → reynux/net.h。 */
long  sys_socket(int type);
long  sys_bind(int fd, reynux_addr *local);
long  sys_connect(int fd, reynux_addr *peer);
long  sys_sendto(int fd, const void *buf, u32 len, reynux_addr *dst);
long  sys_recvfrom(int fd, void *buf, u32 len, reynux_addr *from);
long  sys_setsockopt(int fd, int opt, u64 val);
long  sys_netif(int idx, reynux_netif *out);
long  sys_netinfo(reynux_netstat *out);
long  sys_ping(reynux_addr *dst, u16 seq, u64 timeout_ns);  /* rtt ns / -1 */
long  sys_pci_list(reynux_pci *out, u32 max);   /* PCI 设备摘要，返回条数 */

/* ============================================================== 文件/目录 */
long fs_open(const char *path, int flags);
long fs_read(int fd, void *buf, usize n);              /* 内部按 1024 分块 */
long fs_write(int fd, const void *buf, usize n);
long fs_close(int fd);
int  fs_exists(const char *path);
int  fs_isdir(const char *path);
int  fs_isfile(const char *path);
long fs_size(const char *path);
int  fs_mkdir_p(const char *path);                     /* 递归建目录 */
int  fs_ensure_dir(const char *path);
int  fs_read_file(const char *path, char *buf, usize cap);  /* 返回字节数，-1 失败 */
int  fs_write_file(const char *path, const void *data, usize n);  /* 截断写 */
int  fs_append_file(const char *path, const void *data, usize n);
int  fs_copy_file(const char *src, const char *dst);
int  fs_remove_r(const char *path);                    /* 递归删除 */
int  fs_touch(const char *path);
int  fs_chdir(const char *path);
const char *fs_getcwd(void);                           /* 库内缓存的 cwd */
int  fs_refresh_cwd(void);
const char *fs_abs(const char *path);                  /* 相对→绝对（静态缓冲）*/
int  fs_abs_into(char *out, usize cap, const char *path);
void path_norm(char *p);                               /* 就地规范化 */
const char *path_base(const char *p);
void path_dir(char *out, usize cap, const char *p);
const char *path_ext(const char *p);
int  path_abs_into(char *out, usize cap, const char *path, const char *cwd);

/* 目录项 */
typedef struct { char name[NAME_MAX]; int type; u64 size; } fs_entry;
int  fs_list(const char *dir, fs_entry **out, int *count);  /* malloc 数组 */
int  fs_count(const char *dir);
const char *vn_type_name(int t);

/* ============================================================== 终端 */
#define KEY_UP    (-1)
#define KEY_DOWN  (-2)
#define KEY_LEFT  (-3)
#define KEY_RIGHT (-4)
#define KEY_HOME  (-5)
#define KEY_END   (-6)
#define KEY_DEL   (-7)
#define KEY_PGUP  (-8)
#define KEY_PGDN  (-9)

int  tty_raw_ok(void);
int  tty_init(void);                                   /* 0 = 拿到原始模式 */
int  tty_key(void);                                    /* 阻塞取一个逻辑键 */
void tty_put_str(const char *s);
void tty_put_int(long v);
void tty_clear(void);
void tty_goto(int row, int col);
void tty_erase_line(void);
void tty_erase_screen(void);

/* 行编辑（自动选择原始/熟模式）。返回行长；-1 = EOF(Ctrl+D) */
int  line_read(int fd, char *buf, usize cap, const char *prompt);
/* 带历史的行编辑：hist 是 histn 条历史（hist 可为 NULL）。 */
int  line_read_hist(int fd, char *buf, usize cap, const char *prompt,
                    char **hist, int *histn);
/* 不回显的输入（口令） */
int  line_read_hidden(int fd, char *buf, usize cap, const char *prompt);
/* 简单读一行（熟模式，无编辑） */
int  line_read_plain(int fd, char *buf, usize cap);

/* ============================================================== 散列/账号 */
void sha256(const void *data, usize n, u8 out[32]);
void sha256_hex(const void *data, usize n, char out[65]);

typedef struct {
    char name[64];
    int  uid, gid;
    char gecos[64];
    char home[PATH_MAX];
    char shell[PATH_MAX];
} acct;

int  acct_lookup(const char *name, acct *out);
int  acct_by_uid(int uid, acct *out);
int  acct_auth(const char *name, const char *password);   /* 0 = 通过 */
int  acct_count(void);
int  acct_at(int idx, acct *out);

/* ============================================================== 软件包 */
/* 把安装/卸载转发给 /bin/pkg 并回收它的输出（.rpkg 的语义只有 pkg 一处实现）。
 * 详见 user/lib/rpkg.c 顶部。out 可传 NULL。返回值 = pkg 的退出状态。 */
int  rpkg_run(char *const args[], char *out, usize cap);
int  rpkg_name_of(const char *path, char *out, usize cap);   /* x/y.rpkg → y */
int  rpkg_installed(const char *name);
int  rpkg_install_file(const char *path, char *out, usize cap);
int  rpkg_remove(const char *name, char *out, usize cap);

/* ============================================================== 杂项 */
extern const char *g_argv0;
extern const char *g_hostname;
extern const char *g_user;
extern int         g_uid;
extern const char *g_home;

void  os_identity_init(void);                          /* 读 /etc 填上面的全局 */
const char *prog_name(void);
void  die(const char *fmt, ...) __attribute__((noreturn));
void *xmalloc(usize n);
