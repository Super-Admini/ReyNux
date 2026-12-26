/*
 * ReyaiOS 8.2 — init（PID 1）
 *
 * 职责：开机横幅 → 无人值守脚本（可选）→ 登录 → 拉起会话。
 *
 * 为什么登录要做成"独立的一层"而不是塞进 shell：登录是一次**认证**，
 * 它必须发生在任何用户代码运行之前 —— 否则 shell 一启动就已经能跑任意
 * 命令了，密码只是个装饰。所以这里的顺序是硬约束：
 *     读用户名 → 读口令 → 校验 /etc/shadow → (通过) fork+exec shell
 * 校验没过就只打印失败信息，绝不 exec 任何东西。
 *
 * 会话本身是一个子进程：init 留在外面 wait()，所以 shell 退出（或崩溃）
 * 之后控制权一定会回到登录提示 —— 这正是 PID 1 当登录管理器的意义。
 *
 * 无人值守脚本 /etc/rc（headless 下唯一的驱动方式）：
 *     每行： <用户名> <口令> [脚本路径]
 * 它会**真的走一遍认证**，然后以该用户身份跑 /bin/sh <脚本>。
 * 不这么做（比如"直接以 root 跑脚本"）的话，headless 测试就绕过了登录，
 * 而登录恰好是本系统最需要被验证的一环。
 */
#include "rey.h"

static int log_fd = -1;

static void authlog(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (log_fd >= 0) {
        out_str(log_fd, line);
        out_char(log_fd, '\n');
    }
}

/*
 * 内建兜底横幅（/etc/issue 读不到时才用）。
 *
 * **纯 ASCII，且以 ReyaiOS 8.7 为主体**。两条都是硬要求：
 *   * VGA 文本模式是 CP437，非 ASCII 会在屏幕上变噪声（内核 console.c 的
 *     utf8_to_cp437 会把它降级成 '?'，但降级后信息就没了 —— 从源头用 ASCII
 *     才是对的）。
 *   * 用户的原始反馈是"你没有标识这个是 ReyaiOS 8.1"。原来这里只有一行
 *     "ReyaiOS 8.7 (ReyNux core)"，淹没在内核日志里。
 * 与 tools/banner.py 的 /etc/issue 内容保持一致（那份是正常路径）。
 * 注：这里之所以没直接用 REYAI_VERSION，是因为 ASCII-art 的字符间距是
 * 手工排的，"8.7" 换掉 "8.2" 宽度不变，换别的版本就得重排 —— 属于已知取舍。
 */
static const char *DEF_ISSUE =
    "\n"
    "  ##########################################################\n"
    "  ##                                                      ##\n"
    "  ##     R E Y A I O S     1 0 p l u s                    ##\n"
    "  ##     64-bit command-line operating system             ##\n"
    "  ##                                                      ##\n"
    "  ##########################################################\n"
    "\n"
    "  ReyaiOS 10plus  (kernel: ReyNux core v4.2A)\n"
    "  Architecture : x86_64 (64-bit only)\n"
    "  Memory       : up to 512 GB\n"
    "  Storage      : no size limit\n"
    "  CPU cores    : up to 128 (SMART SMP)\n"
    "  Clock        : UTC\n"
    "\n"
    "  ----------------------------------------------------------\n"
    "   LOGIN:   root / reyai        (administrator)\n"
    "            user / user         (normal user)\n"
    "  ----------------------------------------------------------\n"
    "\n"
    "   Type these commands after login:\n"
    "\n"
    "     help              list all shell built-in commands\n"
    "     ls /bin           list every available tool (~60)\n"
    "     pkg list          list installed software packages\n"
    "     pkg install calc  install a package from the repository\n"
    "     date              show current UTC date and time\n"
    "     free              show memory usage\n"
    "     ps                show running processes\n"
    "     reyfm             graphical file manager (full screen)\n"
    "     clear             clear the screen\n"
    "     exit              log out\n"
    "\n"
    "  ----------------------------------------------------------\n"
    "\n"
    "\n"
    ;

static void print_issue(void)
{
    char buf[2048];
    if (fs_read_file(REYAI_ISSUE_FILE, buf, sizeof(buf)) > 0) {
        out_str(STDOUT_FILENO, buf);
        if (buf[0] && buf[strlen(buf) - 1] != '\n') out_char(STDOUT_FILENO, '\n');
        return;
    }
    out_str(STDOUT_FILENO, DEF_ISSUE);
}

static void prepare_fs(void)
{
    /* 内核把 initrd 解包成初始目录树；这里只补那些"运行期才需要存在"的
     * 目录（日志、临时、包数据库）。已经存在就当没事，不报错。 */
    const char *dirs[] = {
        REYAI_TMP_DIR, REYAI_VAR_DIR, REYAI_LOG_DIR,
        "/var/lib", "/var/lib/reyapkg", REYAI_PKG_REPO,
        "/usr", "/usr/bin", "/usr/share",
        "/root", "/home", "/home/guest", "/proc", "/dev",
    };
    for (usize i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        fs_ensure_dir(dirs[i]);
}

/* 以 acct 的身份跑一个 shell 会话。脚本非空时走脚本模式（不交互）。 */
static int run_session(const acct *a, const char *script)
{
    long pid = sys_fork();
    if (pid < 0) {
        out_line(STDERR_FILENO, "init: fork failed");
        return -1;
    }
    if (pid == 0) {
        /* --- 子进程：会话本体 --- */
        if (fs_isdir(a->home)) sys_chdir(a->home);
        else sys_chdir("/");

        /* 批1 多用户：会话必须真的落到该账号的 uid/gid 上。init 是 root，
         * 这里不切的话 whoami 显示 root、文件都写在 root 名下 —— 多用户
         * 就是假的。setuid 只能降权（内核仅允许 uid==0 调用），失败即退，
         * 绝不把会话留在 root 权限下假装登录成功。 */
        if (sys_setuid((u32)a->uid, (u32)a->gid) != 0) {
            out_str(STDERR_FILENO, "init: setuid failed for ");
            out_line(STDERR_FILENO, a->name);
            sys_exit(126);
        }

        const char *shell = fs_isfile(a->shell) ? a->shell : "/bin/sh";
        char *argv[3];
        argv[0] = (char *)shell;
        argv[1] = (char *)script;   /* NULL 即交互模式 */
        argv[2] = NULL;

        sys_exec(shell, argv);

        /* exec 失败才会走到这里 */
        out_str(STDERR_FILENO, "init: cannot exec ");
        out_line(STDERR_FILENO, shell);
        sys_exit(127);
    }
    u32 wpid = 0;
    int status = 0;
    sys_wait(&wpid, &status);
    return status;
}

/* 读 /etc/rc 并逐条执行（每条 = 一次真实登录 + 一个脚本会话）。 */
static void run_rc(void)
{
    char *buf = malloc(8192);
    if (!buf) return;
    int n = fs_read_file("/etc/rc", buf, 8192);
    if (n <= 0) { free(buf); return; }
    buf[n] = 0;

    out_line(STDOUT_FILENO, "[init] /etc/rc: unattended session script");
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char line[512];
        strlcpy(line, p, sizeof(line));
        if (nl) p = nl + 1; else p += strlen(p);

        /* 去掉首尾空白 */
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        usize l = strlen(s);
        while (l && (s[l-1] == ' ' || s[l-1] == '\t' || s[l-1] == '\r')) s[--l] = 0;
        if (!*s || *s == '#') continue;

        char user[64], pass[128], script[PATH_MAX];
        user[0] = pass[0] = 0;
        strlcpy(script, "/etc/rc.session", sizeof(script));
        int got = 0;
        {
            /* 手工切三段：用户名 口令 [脚本] */
            char *tok = s;
            char *sp = strchr(tok, ' ');
            if (sp) *sp++ = 0;
            strlcpy(user, tok, sizeof(user));
            if (sp) {
                char *sp2 = strchr(sp, ' ');
                if (sp2) *sp2++ = 0;
                strlcpy(pass, sp, sizeof(pass));
                if (sp2 && *sp2) strlcpy(script, sp2, sizeof(script));
                got = 1;
            }
        }
        if (!got) continue;

        printf("[init] rc: logging in as %s and running %s\n", user, script);
        acct a;
        if (!acct_lookup(user, &a)) {
            printf("[init] rc: no such user %s\n", user);
            authlog("rc-login FAILED (no such user) user=%s", user);
            continue;
        }
        if (acct_auth(user, pass) != 0) {
            printf("[init] rc: authentication failed for %s\n", user);
            authlog("rc-login FAILED user=%s", user);
            continue;
        }
        authlog("rc-login OK user=%s uid=%d", user, a.uid);
        run_session(&a, script);
        authlog("rc-session ended user=%s", user);
    }
    free(buf);
    out_line(STDOUT_FILENO, "[init] /etc/rc: done");
}

static void login_loop(void)
{
    int fails = 0;
    for (;;) {
        out_char(STDOUT_FILENO, '\n');
        char user[64];
        int n = line_read(STDIN_FILENO, user, sizeof(user), "reyai login: ");
        if (n < 0) {                       /* Ctrl+D：重新画提示 */
            out_line(STDOUT_FILENO, "");
            continue;
        }
        if (n == 0) continue;

        char pass[128];
        int m = line_read_hidden(STDIN_FILENO, pass, sizeof(pass), "Password: ");
        if (m < 0) { out_line(STDOUT_FILENO, "Login incorrect"); fails++; continue; }

        acct a;
        int ok = acct_lookup(user, &a) && acct_auth(user, pass) == 0;
        if (!ok) {
            fails++;
            out_line(STDOUT_FILENO, "Login incorrect");
            authlog("login FAILED user=%s (attempt %d)", user, fails);
            if (fails >= 3) {
                out_line(STDOUT_FILENO, "(too many failures, waiting 3 seconds)");
                sleep_ms(3000);
                fails = 0;
            }
            continue;
        }

        fails = 0;
        char ip[64];
        snprintf(ip, sizeof(ip), "console");
        authlog("login OK user=%s uid=%d tty=%s pid=%ld", a.name, a.uid, ip, sys_getpid());
        /* 登录成功语也保持 ASCII：一行中文在 VGA 上会变成一串 '?'，
         * 用户看到的是"登录后屏幕上多了一行问号"。 */
        printf("\nWelcome, %s. (UTC clock active; type 'help' for commands)\n", a.name);

        run_session(&a, NULL);

        authlog("session ended user=%s", a.name);
        out_char(STDOUT_FILENO, '\n');
        out_line(STDOUT_FILENO, "[logged out]");
    }
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    /* init 是内核直接 exec 起来的，此时进程文件表是空的 —— 控制台必须由
     * 我们自己打开，之后所有后代（shell 及其子进程）都继承这三个描述符。
     * fd 分配取最小空洞，所以连续三次 open 恰好拿到 0/1/2。 */
    for (int i = 0; i < 3; i++) sys_open("/dev/console", O_RDWR);
    tty_init();

    prepare_fs();

    log_fd = (int)fs_open("/var/log/auth.log", O_WRONLY | O_CREAT);
    if (log_fd >= 0) sys_lseek(log_fd, 0, 2);

    /* 批10：内核在 splash 上屏后挂起了 fb 控制台（日志只走串口）。这里
     * 交还屏幕：splash 被文本横幅替代（图形路径随后由 shell10 锁屏接管）。
     * 无 splash 启动（VGA 文本模式）时这是 no-op。 */
    sys_fb_console(0);
    tty_clear();
    print_issue();
    authlog("--- ReyaiOS %s%s boot (pid=%ld) ---", REYAI_VERSION, REYAI_EDITION,
            sys_getpid());

    run_rc();                  /* 无人值守脚本（通常只在测试镜像里存在） */

    out_line(STDOUT_FILENO, "");
    printf("ReyaiOS %s%s -- graphical + command-line operating system (ReyNux kernel)\n",
           REYAI_VERSION, REYAI_EDITION);
    login_loop();              /* 不返回 */
    return 0;
}
