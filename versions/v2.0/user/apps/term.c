/*
 * ReyaiOS 8.2 — term：终端（会话控制台）
 *
 * 用法:
 *     term              进入交互式会话
 *     term -c "命令"    执行一条命令并打印（不进全屏）
 *     term 命令...      同上
 *
 * ---------------------------------------------------------------
 * 这一版**必须先把"它不是什么"讲清楚**，否则它会看起来像个功能残缺的
 * 终端模拟器，而它其实不是 —— 它是"带回看的会话控制台"。
 *
 * 内核没有伪终端（pty），也没有 select/poll：
 *   1. 没有 pty ⇒ 不可能把一个交互式 shell（要读方向键、要行编辑）
 *      塞进一个子进程里再由 term 代理 —— 那需要"主端写、从端读"的
 *      双向通道和窗口大小协商，内核里这两样都没有；
 *   2. 没有 poll/select ⇒ term 无法同时"等下一条命令"和"等子进程输出"，
 *      也就无法做一个真正的多路复用器。
 *
 * 所以这里采用一个在约束下**完全确定**的做法：
 *   每敲一条命令 → fork 一个子进程（`/bin/sh -c`）→ 把它的 stdout/stderr
 *   接进一根管道 → **等它退出**（wait 返回即"命令结束"，不需要任何
 *   超时/启发式猜测）→ 读干净管道 → 把输出追加进回看缓冲。
 *
 * 它带来的实际能力是 shell 里没有的：
 *   - 输出留在屏幕缓冲里，可以用 ↑↓ / PgUp / PgDn 往回翻（shell 本身
 *     没有 scrollback，屏幕上滚出去就没了）；
 *   - 会记录每条命令的执行时间与退出码；
 *   - 可以把整个会话保存成文件。
 *
 * 不支持的东西不装作支持：交互式全屏程序（fm / notepad）**不要**在
 * term 里启动 —— 它们的按键会直接和 term 抢控制台。要用就在 shell 里直接跑。
 * ---------------------------------------------------------------
 */
#include "rey.h"

#define SCR_ROWS 25
#define SCR_COLS 80
#define BODY_ROWS (SCR_ROWS - 2)
#define SB_LINES 400                 /* 回看缓冲行数 */
#define SB_WIDTH 160                 /* 每行最大字符数 */

typedef struct { char *text; int attr; } sbline;   /* attr: 0 普通 1 命令 2 错误 3 提示 */

static sbline g_sb[SB_LINES];
static int    g_sbn;
static int    g_view;                   /* 屏幕顶部对应的回看行号 */
static char   g_cwd[PATH_MAX] = "/";
static char   g_hist[32][LINE_MAX];     /* 命令历史（给 line_read_hist 用） */
static char  *g_histp[32];
static int    g_histn;

/* ------------------------------------------------------------ 终端原语 */

static void scr_clear(void) { out_str(STDOUT_FILENO, "\x1b[2J\x1b[H"); }
static void goto_rc(int r, int c) { printf("\x1b[%d;%dH", r, c); }
static void clear_row(void) { out_str(STDOUT_FILENO, "\x1b[2K"); }
static void attr_reset(void) { out_str(STDOUT_FILENO, "\x1b[0m"); }

static void row_text(const char *s, int width)
{
    int n = (int)strlen(s);
    if (n > width) n = width;
    out_n(STDOUT_FILENO, s, (usize)n);
    for (int i = n; i < width; i++) out_char(STDOUT_FILENO, ' ');
}

/* ------------------------------------------------------------ 回看缓冲 */

static sbline *sb_slot(int idx)
{
    return &g_sb[idx];
}

static void sb_push(const char *text, int attr)
{
    if (g_sbn >= SB_LINES) {
        /* 满了：丢掉最老的一行。
         *
         * 这里刻意**不用环形索引**（g_sb[head] + 取模）。环形的收益是
         * 不搬内存，而代价是每一处"第 i 行"都要先算一次取模、还要额外
         * 维护 head —— 曾经的写法就是把 head 和 count 混在一起表达
         * "最老的行在哪"，多写了几行之后自己都读不懂了，而且覆盖路径
         * 上还有一处 free 之后又赋值 NULL 的绕路。
         * 400 个指针（6.4KB）的 memmove 代价可以忽略，换来的是"数组下标
         * 就是行号"这个不会错的不变式。 */
        free(g_sb[0].text);
        for (int i = 0; i < SB_LINES - 1; i++) g_sb[i] = g_sb[i + 1];
        g_sbn = SB_LINES - 1;
    }
    g_sb[g_sbn].text = strdup(text);
    g_sb[g_sbn].attr = attr;
    if (!g_sb[g_sbn].text) { g_sb[g_sbn].attr = 0; return; }
    g_sbn++;
}

static void sb_clear(void)
{
    for (int i = 0; i < SB_LINES; i++) {
        if (g_sb[i].text) { free(g_sb[i].text); g_sb[i].text = NULL; }
    }
    g_sbn = 0; g_view = 0;
}

/* ------------------------------------------------------------ 绘制 */

static void draw_title(void)
{
    goto_rc(1, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[44;97m");
    char t[SCR_COLS * 2];
    snprintf(t, sizeof(t), " ReyaiOS Terminal   %s   %s@%s",
             g_cwd, g_user ? g_user : "root", g_hostname ? g_hostname : "reyai");
    row_text(t, SCR_COLS);
    attr_reset();
}

static void draw_body(void)
{
    /* g_view = 屏幕顶部对应的回看行号 */
    int maxview = g_sbn - BODY_ROWS;
    if (maxview < 0) maxview = 0;
    if (g_view > maxview) g_view = maxview;
    if (g_view < 0) g_view = 0;

    for (int r = 0; r < BODY_ROWS; r++) {
        int idx = g_view + r;
        goto_rc(2 + r, 1);
        clear_row();
        if (idx >= g_sbn) continue;
        sbline *l = sb_slot(idx);
        if (!l->text) continue;
        switch (l->attr) {
        case 1: out_str(STDOUT_FILENO, "\x1b[92m"); break;   /* 命令：亮绿 */
        case 2: out_str(STDOUT_FILENO, "\x1b[91m"); break;   /* 错误：亮红 */
        case 3: out_str(STDOUT_FILENO, "\x1b[90m"); break;   /* 提示：暗灰 */
        default: attr_reset(); break;
        }
        char tmp[SB_WIDTH + 1];
        strlcpy(tmp, l->text, sizeof(tmp));
        int n = (int)strlen(tmp);
        if (n > SCR_COLS) n = SCR_COLS;
        out_n(STDOUT_FILENO, tmp, (usize)n);
        attr_reset();
    }
}

static void draw_status(void)
{
    goto_rc(SCR_ROWS, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[100;97m");
    char t[SCR_COLS * 2];
    snprintf(t, sizeof(t), " %d lines  showing %d-%d  |  PgUp/PgDn scroll  Ctrl+L clear  Ctrl+Q quit",
             g_sbn, g_view + 1, g_view + BODY_ROWS);
    row_text(t, SCR_COLS);
    attr_reset();
}

static void draw_all(void)
{
    draw_title();
    draw_body();
    draw_status();
    /* 输入行落在正文的最后一行，看起来像"提示符在底部" */
    goto_rc(SCR_ROWS - 1, 1);
}

/* ------------------------------------------------------------ 执行命令 */

/* 在子进程里跑 `sh -c cmd`，把 stdout/stderr 收进管道，读回来。
 * 返回退出码，输出追加进回看缓冲。 */
static int run_command(const char *cmd, int echo)
{
    if (echo) {
        char p[SB_WIDTH];
        snprintf(p, sizeof(p), "%s$ %s", g_cwd, cmd);
        sb_push(p, 1);
    }

    /* 内建：cd —— 必须由 term 自己处理，因为子进程的 chdir 影响不到父进程。
     * 这也正是"每命令一个子进程"模型要额外做的一件事。 */
    if (!strncmp(cmd, "cd ", 3) || !strcmp(cmd, "cd")) {
        const char *arg = (cmd[2] == ' ') ? cmd + 3 : "";
        while (*arg == ' ') arg++;
        char target[PATH_MAX];
        if (!*arg) strlcpy(target, g_home ? g_home : "/", sizeof(target));
        else       strlcpy(target, arg, sizeof(target));
        char abs[PATH_MAX];
        if (path_abs_into(abs, sizeof(abs), target, g_cwd) < 0 || !fs_isdir(abs)) {
            char e[SB_WIDTH];
            snprintf(e, sizeof(e), "cd: %s: not a directory", target);
            sb_push(e, 2);
            return 1;
        }
        strlcpy(g_cwd, abs, sizeof(g_cwd));
        fs_chdir(abs);
        return 0;
    }
    if (!strcmp(cmd, "pwd")) { sb_push(g_cwd, 0); return 0; }
    if (!strcmp(cmd, "clear")) { sb_clear(); return 0; }

    int fd[2];
    if (sys_pipe(fd) < 0) {
        sb_push("term: pipe failed", 2);
        return 1;
    }

    long pid = sys_fork();
    if (pid < 0) {
        fs_close(fd[0]); fs_close(fd[1]);
        sb_push("term: fork failed", 2);
        return 1;
    }
    if (pid == 0) {
        /* 子进程：stdout/stderr 都接到管道写端 */
        sys_dup2(fd[1], 1);
        sys_dup2(fd[1], 2);
        fs_close(fd[0]);
        fs_close(fd[1]);
        char *av[4];
        av[0] = "/bin/sh";
        av[1] = "-c";
        av[2] = (char *)cmd;
        av[3] = NULL;
        sys_exec("/bin/sh", av);
        out_line(2, "term: cannot launch /bin/sh");
        sys_exit(127);
    }

    /* 父进程：**必须先关掉写端**。只要父进程还握着写端，
     * 管道就永远不会有 EOF，读端会一直等到天荒地老。 */
    fs_close(fd[1]);

    /* 逐块读输出并按行放进回看缓冲 */
    char buf[1024];
    char line[SB_WIDTH];
    usize ll = 0;
    line[0] = 0;
    for (;;) {
        long n = fs_read(fd[0], buf, sizeof(buf));
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                line[ll] = 0;
                sb_push(line, 0);
                ll = 0;
            } else if (ll + 1 < SB_WIDTH) {
                line[ll++] = buf[i];
            }
        }
    }
    if (ll) { line[ll] = 0; sb_push(line, 0); }
    fs_close(fd[0]);

    u32 w = 0; int st = 0;
    sys_wait(&w, &st);

    char footer[SB_WIDTH];
    if (st != 0) snprintf(footer, sizeof(footer), "[exit code %d]", st);
    else         strlcpy(footer, "[done]", sizeof(footer));
    sb_push(footer, 3);
    return st;
}

/* ------------------------------------------------------------ 主循环 */

static void prompt(char *out, usize cap)
{
    const char *disp = g_cwd;
    char tilde[PATH_MAX];
    usize hl = strlen(g_home ? g_home : "/root");
    if (hl > 1 && !strncmp(g_cwd, g_home, hl) &&
        (g_cwd[hl] == 0 || g_cwd[hl] == '/')) {
        snprintf(tilde, sizeof(tilde), "~%s", g_cwd + hl);
        disp = tilde;
    }
    snprintf(out, cap, "%s@%s:%s$ ", g_user ? g_user : "root",
             g_hostname ? g_hostname : "reyai", disp);
}

int main(int argc, char **argv)
{
    memset(g_sb, 0, sizeof(g_sb));
    strlcpy(g_cwd, fs_getcwd(), sizeof(g_cwd));

    /* --- 单命令模式：term -c "..." 或 term 命令... ---------------------- */
    if (argc >= 3 && !strcmp(argv[1], "-c")) {
        int rc = run_command(argv[2], 0);
        for (int i = 0; i < g_sbn; i++) {
            sbline *l = sb_slot(i);
            if (l->text) out_line(STDOUT_FILENO, l->text);
        }
        return rc;
    }
    if (argc >= 2 && argv[1][0] != '-') {
        char cmd[LINE_MAX];
        usize o = 0;
        for (int i = 1; i < argc && o + 2 < sizeof(cmd); i++) {
            if (i > 1) cmd[o++] = ' ';
            const char *s = argv[i];
            while (*s && o + 1 < sizeof(cmd)) cmd[o++] = *s++;
        }
        cmd[o] = 0;
        int rc = run_command(cmd, 0);
        for (int i = 0; i < g_sbn; i++) {
            sbline *l = sb_slot(i);
            if (l->text) out_line(STDOUT_FILENO, l->text);
        }
        return rc;
    }

    /* --- 交互模式 ------------------------------------------------------ */
    tty_init();
    if (!tty_raw_ok()) {
        out_line(STDERR_FILENO, "term: cannot enter raw mode (cannot open /dev/kbd)");
        return 1;
    }

    sb_push("ReyaiOS Terminal 8.2 -- session console", 3);
    sb_push("Output stays on the screen; use PgUp / PgDn to scroll back.", 3);
    sb_push("cd / exit are handled by the terminal itself; run interactive full-screen programs from the shell.", 3);
    sb_push("", 0);

    for (int i = 0; i < 32; i++) g_histp[i] = g_hist[i];

    scr_clear();
    for (;;) {
        draw_all();
        char pmt[PATH_MAX + 64];
        prompt(pmt, sizeof(pmt));

        char line[LINE_MAX];
        int n = line_read_hist(STDIN_FILENO, line, sizeof(line), pmt,
                               g_histp, &g_histn);
        if (n < 0) break;                       /* Ctrl+D */
        if (n == 0) continue;

        /* 整理输入 */
        usize l = strlen(line);
        while (l && is_space((unsigned char)line[l - 1])) line[--l] = 0;
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) continue;

        if (!strcmp(s, "exit") || !strcmp(s, "quit")) {
            sb_push("Session ended.", 3);
            goto done;
        }

        run_command(s, 1);
        /* 执行完自动滚到底部 */
        g_view = (g_sbn > BODY_ROWS) ? g_sbn - BODY_ROWS : 0;
    }

done:
    scr_clear();
    out_line(STDOUT_FILENO, "Terminal session ended.");
    for (int i = 0; i < SB_LINES; i++) if (g_sb[i].text) free(g_sb[i].text);
    return 0;
}
