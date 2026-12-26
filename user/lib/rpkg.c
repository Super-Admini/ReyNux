/*
 * ReyaiOS 8.2 — 运行库：软件包（.rpkg）操作
 *
 * 这一层只做一件事：**把安装/卸载动作转发给 /bin/pkg，并把它的输出回收
 * 成一段文本交给调用者**（全屏程序要把它显示在自己的对话框里，而不是让
 * 子进程直接往屏幕上打字 —— 那会把界面撕开）。
 *
 * 为什么不在库里"顺手"实现一遍安装：
 *   安装不只是"把 files/ 里的东西写到 / 下"。它还要写 /var/lib/reyapkg/db
 *   的元数据与文件清单、追加 world、失败时回滚已写下的文件、处理 depends。
 *   这些语义只有一处实现（user/pkg/pkg.c），是**唯一事实来源**。在库里再写
 *   一遍，等于给同一个概念造了第二个实现 —— 两份迟早会不一致，而"pkg verify
 *   说装的都在，文件管理器装的却说不在"这种分歧最难查。
 *
 * 实现要点（踩过的坑都在这里）：
 *   1. 子进程的输出必须重定向到**一个文件**而不是管道。管道要处理"写端
 *      没关、读端阻塞"和 64KB 缓冲写满导致的互锁；文件没有这些问题，代价
 *      只是一次 /tmp 写入（ramfs，本来就在内存里）。pkg 的输出只有几百
 *      字节，这个取舍是明确的。
 *   2. dup2 在**子进程里**做。在父进程里重定向会把文件管理器自己的 stdout
 *      也换掉 —— 之后再想让界面回到屏幕上就晚了。
 *   3. exec 失败必须留证据。exec 返回只有两种情况：成功（不再返回）或失败。
 *      所以失败分支要往（已经重定向到日志的）stdout 写一句，父进程才能
 *      把"pkg 不存在"和"pkg 正常报错"区分开。
 *   4. 日志文件每次用前截断（O_TRUNC），不留上一次的尾巴 —— 否则一次失败
 *      的输出会永久粘在后续每一次成功上。
 */
#include "rey.h"

#define RPKG_LOG   "/tmp/.rpkg.out"
#define RPKG_BIN   "/bin/pkg"
#define RPKG_DB_DIR REYAI_PKG_DB "/db"

/* 运行 pkg 命令并回收输出。args[0] 按惯例是 "pkg"，args 以 NULL 结尾。
 * 返回子进程的退出状态（0 = 成功；fork/exec 层面的错误返回 -1）。
 * out 可以传 NULL 表示不关心输出。 */
int rpkg_run(char *const args[], char *out, usize cap)
{
    if (out && cap) out[0] = 0;

    long fd = sys_open(RPKG_LOG, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        if (out && cap) strlcpy(out, "reyfm: cannot create package log\n", cap);
        return -1;
    }

    long pid = sys_fork();
    if (pid < 0) {
        sys_close((int)fd);
        if (out && cap) strlcpy(out, "reyfm: fork failed\n", cap);
        return -1;
    }

    if (pid == 0) {
        sys_dup2((int)fd, STDOUT_FILENO);
        sys_dup2((int)fd, STDERR_FILENO);
        sys_close((int)fd);
        sys_exec(RPKG_BIN, args);
        /* 只有 exec 失败才会走到这里；此时 stdout 已经是那个日志文件 */
        out_line(STDOUT_FILENO, "reyfm: cannot execute /bin/pkg");
        sys_exit(127);
    }

    sys_close((int)fd);

    u32 w = 0; int st = 0;
    sys_wait(&w, &st);

    if (out && cap) {
        int n = fs_read_file(RPKG_LOG, out, cap - 1);
        if (n < 0) n = 0;
        out[n] = 0;
    }
    sys_unlink(RPKG_LOG, 0);
    return st;
}

/* 从 .rpkg 路径推出包名（去掉目录与 .rpkg 后缀）。返回 0 成功。 */
int rpkg_name_of(const char *path, char *out, usize cap)
{
    const char *b = path_base(path);
    usize l = strlen(b);
    if (l < 6 || strcmp(b + l - 5, ".rpkg")) return -1;
    usize n = l - 5;
    if (n >= cap) n = cap - 1;
    memcpy(out, b, n);
    out[n] = 0;
    return 0;
}

/* 这个包装过没有 —— 判据与 pkg 自己的 db_installed() 一致：
 * 存在 /var/lib/reyapkg/db/<名字> 就算装过。 */
int rpkg_installed(const char *name)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s", RPKG_DB_DIR, name);
    return fs_exists(p);
}

/* 安装一个 .rpkg（按路径）。输出写进 out。返回 pkg 的退出状态。 */
int rpkg_install_file(const char *path, char *out, usize cap)
{
    char name[NAME_MAX];
    if (rpkg_name_of(path, name, sizeof(name)) < 0) {
        if (out && cap) strlcpy(out, "reyfm: not a .rpkg file\n", cap);
        return -1;
    }
    if (!fs_exists(path)) {
        if (out && cap) snprintf(out, cap, "reyfm: %s not found\n", path);
        return -1;
    }
    char *argv[4];
    argv[0] = (char *)"pkg";
    argv[1] = (char *)"install";
    argv[2] = name;
    argv[3] = NULL;
    return rpkg_run(argv, out, cap);
}

/* 卸载一个已装的包。 */
int rpkg_remove(const char *name, char *out, usize cap)
{
    char *argv[4];
    argv[0] = (char *)"pkg";
    argv[1] = (char *)"remove";
    argv[2] = (char *)name;
    argv[3] = NULL;
    return rpkg_run(argv, out, cap);
}
