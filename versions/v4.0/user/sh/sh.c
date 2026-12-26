/*
 * ReyaiOS 8.2 — sh
 *
 * 一个真的 shell，不是"读一行、查表、调函数"的命令分发器。支持：
 *     顺序 ;        与/或 && ||       管道 |        重定向 > >> <
 *     单引号 / 双引号 / 反斜杠转义      $VAR 与 $? 展开   ~ 展开
 *     未加引号路径的 * ? [..] 通配     行编辑（方向键 / 历史 / Ctrl+C U L）
 *     内建：cd pwd exit export unset env set alias unalias history
 *           echo test source . true false type help
 *     sh 脚本文件 / sh -c "..."（两条都走同一套解析，不另开分支）
 *
 * 一个容易做错、这里刻意做对的地方：**内建命令在父进程还是子进程执行**。
 *   - cd / exit / export / unset / alias / source 必须改到 shell 自己的状态，
 *     只能在父进程跑；
 *   - 但一旦它们出现在管道里、或带重定向，就只能在子进程跑
 *     （否则 `cd /tmp > out` 会把 shell 自己的 stdout 换掉）。
 * 判定规则就是这两句，写错了症状很隐蔽：`export X=1 | cat` 之后
 * 变量没生效，或者重定向把交互终端卷走。
 */
#include "rey.h"

#define MAX_ARGS  64
#define MAX_HIST  32
#define MAX_ALIAS 24
#define MAX_VAR   64

/* ============================================================ 全局状态 */
static char *g_env[MAX_VAR];          /* "NAME=VALUE" */
static int   g_envn;
static int   g_last_status;
static int   g_interactive;
static int   g_exit_requested;
static int   g_exit_code;

static char *g_hist[MAX_HIST];
static int   g_histn;

/* 用户名/家目录/主机名不在这里另存一份：运行库（account.c）已经有
 * g_user / g_home / g_hostname 三个全局，_start 里的 os_identity_init()
 * 已经读过 /etc/passwd 与 /etc/hostname 了。再定义一套同名 static 数组，
 * 第一层后果是类型冲突、编都编不过；第二层后果更坏——两套状态会各自漂移，
 * 一旦别处改了运行库那套，shell 提示符还读着自己这套旧值。 */
static char g_shell[PATH_MAX] = "/bin/sh";

/* ============================================================ 环境变量 */
static char *env_get(const char *name)
{
    usize l = strlen(name);
    for (int i = 0; i < g_envn; i++) {
        if (strncmp(g_env[i], name, l) == 0 && g_env[i][l] == '=')
            return g_env[i] + l + 1;
    }
    return NULL;
}

static void env_set(const char *name, const char *value)
{
    usize l = strlen(name);
    char tmp[PATH_MAX + 128];
    snprintf(tmp, sizeof(tmp), "%s=%s", name, value);
    for (int i = 0; i < g_envn; i++) {
        if (strncmp(g_env[i], name, l) == 0 && g_env[i][l] == '=') {
            free(g_env[i]);
            g_env[i] = strdup(tmp);
            return;
        }
    }
    if (g_envn < MAX_VAR) g_env[g_envn++] = strdup(tmp);
}

static void env_import_passwd(void)
{
    acct a;
    if (!acct_by_uid(g_uid, &a)) return;
    if (a.shell[0]) strlcpy(g_shell, a.shell, sizeof(g_shell));

    env_set("USER", g_user);
    env_set("LOGNAME", g_user);
    env_set("HOME", g_home);
    env_set("SHELL", g_shell);
    env_set("HOSTNAME", g_hostname);
    env_set("PATH", "/bin:/usr/bin");
    env_set("PWD", fs_getcwd());
    char uid[16];
    i64_to_str(g_uid, uid, sizeof(uid));
    env_set("UID", uid);
}

static void env_load_file(const char *path)
{
    char *buf = malloc(4096);
    if (!buf) return;
    int n = fs_read_file(path, buf, 4096);
    if (n <= 0) { free(buf); return; }
    buf[n] = 0;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *s = p;
        while (*s == ' ' || *s == '\t') s++;
        if (*s && *s != '#') {
            char *eq = strchr(s, '=');
            if (eq) {
                *eq = 0;
                char *nm = s;
                char *vl = eq + 1;
                usize l = strlen(nm);
                while (l && (nm[l-1] == ' ' || nm[l-1] == '\t')) nm[--l] = 0;
                while (*vl == ' ' || *vl == '\t') vl++;
                env_set(nm, vl);
            }
        }
        if (nl) p = nl + 1; else break;
    }
    free(buf);
}

/* ============================================================ 别名 */
static char *g_alias_name[MAX_ALIAS];
static char *g_alias_val[MAX_ALIAS];
static int   g_aliasn;

static char *alias_get(const char *n)
{
    for (int i = 0; i < g_aliasn; i++)
        if (strcmp(g_alias_name[i], n) == 0) return g_alias_val[i];
    return NULL;
}

static void alias_set(const char *n, const char *v)
{
    for (int i = 0; i < g_aliasn; i++) {
        if (strcmp(g_alias_name[i], n) == 0) {
            free(g_alias_val[i]);
            g_alias_val[i] = strdup(v);
            return;
        }
    }
    if (g_aliasn < MAX_ALIAS) {
        g_alias_name[g_aliasn] = strdup(n);
        g_alias_val[g_aliasn] = strdup(v);
        g_aliasn++;
    }
}

/* ============================================================ 词法分析 */
typedef struct {
    char *v[MAX_ARGS + 1];
    int   quoted[MAX_ARGS];
    int   n;
} tokens;

/* 把 s 切成 token。
 *   '...'  原样保留，不展开、不 glob
 *   "..."  $VAR 展开、不 glob
 *   \x     转义下一个字符
 *   未加引号时 < > >> 各自成为独立 token（ls>f 也能识别）
 * 返回 0 成功。 */
static int tokenize(const char *s, tokens *t)
{
    t->n = 0;
    const char *p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (t->n >= MAX_ARGS) return -1;

        /* 重定向符号独立成 token */
        if (*p == '>' || *p == '<') {
            if (p[1] == '>' && *p == '>') {
                t->v[t->n] = strdup(">>");
                p += 2;
            } else {
                char o[2] = { *p, 0 };
                t->v[t->n] = strdup(o);
                p += 1;
            }
            t->quoted[t->n] = 1;
            t->n++;
            continue;
        }

        char buf[LINE_MAX * 2];
        usize bl = 0;
        int quoted = 0;

        while (*p && *p != ' ' && *p != '\t' && *p != '>' && *p != '<') {
            if (*p == '\'') {
                quoted = 1;
                p++;
                while (*p && *p != '\'') {
                    if (bl + 1 < sizeof(buf)) buf[bl++] = *p;
                    p++;
                }
                if (*p == '\'') p++;
                continue;
            }
            if (*p == '"') {
                quoted = 1;
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\' || p[1] == '$')) {
                        if (bl + 1 < sizeof(buf)) buf[bl++] = p[1];
                        p += 2;
                        continue;
                    }
                    if (*p == '$') {
                        p++;
                        char nm[64];
                        usize nl = 0;
                        if (*p == '?') { nm[nl++] = '?'; p++; }
                        else if (*p == '{') {
                            p++;
                            while (*p && *p != '}' && nl + 1 < sizeof(nm)) nm[nl++] = *p++;
                            if (*p == '}') p++;
                        } else {
                            while ((is_alpha((u8)*p) || is_digit((u8)*p) || *p == '_') &&
                                   nl + 1 < sizeof(nm)) nm[nl++] = *p++;
                        }
                        nm[nl] = 0;
                        const char *val = NULL;
                        char sbuf[16];
                        if (nm[0] == '?') { i64_to_str(g_last_status, sbuf, sizeof(sbuf)); val = sbuf; }
                        else val = env_get(nm);
                        if (val) {
                            while (*val && bl + 1 < sizeof(buf)) buf[bl++] = *val++;
                        }
                        continue;
                    }
                    if (bl + 1 < sizeof(buf)) buf[bl++] = *p;
                    p++;
                }
                if (*p == '"') p++;
                continue;
            }
            if (*p == '\\' && p[1]) {
                if (bl + 1 < sizeof(buf)) buf[bl++] = p[1];
                p += 2;
                quoted = 1;
                continue;
            }
            if (*p == '$') {
                p++;
                char nm[64];
                usize nl = 0;
                if (*p == '?') { nm[nl++] = '?'; p++; }
                else if (*p == '$') { nm[nl++] = '$'; p++; }
                else if (*p == '{') {
                    p++;
                    while (*p && *p != '}' && nl + 1 < sizeof(nm)) nm[nl++] = *p++;
                    if (*p == '}') p++;
                } else {
                    while ((is_alpha((u8)*p) || is_digit((u8)*p) || *p == '_') &&
                           nl + 1 < sizeof(nm)) nm[nl++] = *p++;
                }
                nm[nl] = 0;
                const char *val = NULL;
                char sbuf[16];
                if (nm[0] == '?') { i64_to_str(g_last_status, sbuf, sizeof(sbuf)); val = sbuf; }
                else if (nm[0] == '$') { i64_to_str(sys_getpid(), sbuf, sizeof(sbuf)); val = sbuf; }
                else val = env_get(nm);
                if (val) while (*val && bl + 1 < sizeof(buf)) buf[bl++] = *val++;
                continue;
            }
            /* ~ 只在词首展开 */
            if (*p == '~' && bl == 0) {
                p++;
                const char *h = g_home;
                while (*h && bl + 1 < sizeof(buf)) buf[bl++] = *h++;
                continue;
            }
            if (bl + 1 < sizeof(buf)) buf[bl++] = *p;
            p++;
        }
        buf[bl] = 0;
        /* 空 token（例如 "" 或 $UNSET）不产生参数 */
        if (bl == 0 && !quoted) continue;
        t->v[t->n] = strdup(buf);
        t->quoted[t->n] = quoted;
        t->n++;
    }
    t->v[t->n] = NULL;
    return 0;
}

static void tokens_free(tokens *t)
{
    for (int i = 0; i < t->n; i++) free(t->v[i]);
    t->n = 0;
}

/* ============================================================ 通配 */
/* 支持 * ? [abc] [a-z]；不做 {a,b}。 */
static int glob_match(const char *pat, const char *s)
{
    while (*pat) {
        if (*pat == '*') {
            pat++;
            if (!*pat) return 1;
            for (const char *q = s; ; q++) {
                if (glob_match(pat, q)) return 1;
                if (!*q) break;
            }
            return 0;
        }
        if (*pat == '?') {
            if (!*s) return 0;
            pat++; s++;
            continue;
        }
        if (*pat == '[') {
            const char *e = strchr(pat + 1, ']');
            if (!e) { if (*s != *pat) return 0; pat++; s++; continue; }
            int neg = 0;
            const char *q = pat + 1;
            if (*q == '!' || *q == '^') { neg = 1; q++; }
            int hit = 0;
            char c = *s;
            while (q < e) {
                if (q[1] == '-' && q + 2 < e) {
                    if (c >= q[0] && c <= q[2]) hit = 1;
                    q += 3;
                } else {
                    if (c == *q) hit = 1;
                    q++;
                }
            }
            if (hit == neg) return 0;
            if (!*s) return 0;
            pat = e + 1; s++;
            continue;
        }
        if (*pat != *s) return 0;
        pat++; s++;
    }
    return *s == 0;
}

static int has_glob(const char *s)
{
    for (; *s; s++) if (*s == '*' || *s == '?' || *s == '[') return 1;
    return 0;
}

/* 把一个含通配符的 token 展开成若干实参。返回新增的个数（可能为 0，
 * 此时保留原样 —— 和 shell 的习惯一致：没匹配就没匹配，原样传下去）。 */
static int glob_expand(const char *tok, char **out, int max, int used)
{
    char dir[PATH_MAX], pat[NAME_MAX];
    path_dir(dir, sizeof(dir), tok);
    strlcpy(pat, path_base(tok), sizeof(pat));

    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), dir);

    fs_entry *arr = NULL;
    int n = 0;
    if (fs_list(ab, &arr, &n) < 0) return 0;

    int added = 0;
    for (int i = 0; i < n && used + added < max; i++) {
        if (!glob_match(pat, arr[i].name)) continue;
        char full[PATH_MAX];
        if (strcmp(dir, ".") == 0) snprintf(full, sizeof(full), "%s", arr[i].name);
        else if (strcmp(dir, "/") == 0) snprintf(full, sizeof(full), "/%s", arr[i].name);
        else snprintf(full, sizeof(full), "%s/%s", dir, arr[i].name);
        out[used + added] = strdup(full);
        added++;
    }
    free(arr);
    return added;
}

/* ============================================================ 命令结构 */
typedef struct {
    char *argv[MAX_ARGS + 1];
    int   argc;
    char *redir_in;
    char *redir_out;
    int   append;
} scmd;

static void scmd_free(scmd *c)
{
    for (int i = 0; i < c->argc; i++) free(c->argv[i]);
    free(c->redir_in);
    free(c->redir_out);
    memset(c, 0, sizeof(*c));
}

/* ============================================================ 路径查找 */
/* ---- 生成命令（/bin/.cmdlist 清单）回退到 /bin/.cu ----
 * 批3 的 1000+ 命令不占 /bin dirent（1000 份 ELF 复制会撑爆 initrd），
 * PATH 找不到时查清单，命中则真实执行体是 /bin/.cu（按 argv[0] 分发）。
 * 清单由构建期 tools/gen_cmds.py 生成，进 initrd 的 /bin/.cmdlist。 */
static char *g_cmdlist;          /* 整份清单的缓存 */
static int   g_cmdlist_tried;

static int in_cmdlist(const char *name)
{
    if (!g_cmdlist_tried) {
        g_cmdlist_tried = 1;
        long fd = fs_open("/bin/.cmdlist", O_RDONLY);
        if (fd >= 0) {
            usize cap = 16384, n = 0;
            char *buf = malloc(cap);
            if (buf) {
                for (;;) {
                    if (n + 1025 > cap) {
                        char *nb = realloc(buf, cap * 2);
                        if (!nb) { free(buf); buf = 0; break; }
                        buf = nb; cap *= 2;
                    }
                    long r = fs_read((int)fd, buf + n, 1024);
                    if (r <= 0) break;
                    n += (usize)r;
                }
                if (buf) buf[n] = 0;
            }
            fs_close((int)fd);
            g_cmdlist = buf;
        }
    }
    if (!g_cmdlist) return 0;
    const char *p = g_cmdlist;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        if ((usize)(e - p) == strlen(name) && !strncmp(p, name, (usize)(e - p)))
            return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}

static char *resolve_cmd(const char *name)
{
    if (strchr(name, '/')) {
        char ab[PATH_MAX];
        fs_abs_into(ab, sizeof(ab), name);
        return fs_isfile(ab) ? strdup(ab) : NULL;
    }
    const char *path = env_get("PATH");
    if (!path) path = "/bin:/usr/bin";
    const char *p = path;
    while (*p) {
        const char *e = strchr(p, ':');
        usize l = e ? (usize)(e - p) : strlen(p);
        char cand[PATH_MAX];
        if (l == 0) snprintf(cand, sizeof(cand), "/%s", name);
        else {
            if (l >= sizeof(cand) - 2) l = sizeof(cand) - 2;
            memcpy(cand, p, l);
            cand[l] = 0;
            strcat0(cand, "/", sizeof(cand));
            strcat0(cand, name, sizeof(cand));
        }
        if (fs_isfile(cand)) return strdup(cand);
        if (!e) break;
        p = e + 1;
    }
    /* 生成命令回退：清单命中 → /bin/.cu（argv[0] 保持原命令名，
     * .cu 的分发表按它派发）。which/type 如实报告这条路径。 */
    if (in_cmdlist(name)) return strdup("/bin/.cu");
    return NULL;
}

/* ============================================================ 重定向 */
/* 在子进程里把 0/1 接到文件上。返回 0 成功。 */
static int apply_redirs(const scmd *c)
{
    if (c->redir_in) {
        char ab[PATH_MAX];
        fs_abs_into(ab, sizeof(ab), c->redir_in);
        long fd = fs_open(ab, O_RDONLY);
        if (fd < 0) {
            fprintf(STDERR_FILENO, "sh: cannot open %s\n", c->redir_in);
            return -1;
        }
        sys_dup2((int)fd, 0);
        fs_close((int)fd);
    }
    if (c->redir_out) {
        char ab[PATH_MAX];
        fs_abs_into(ab, sizeof(ab), c->redir_out);
        int flags = O_WRONLY | O_CREAT | (c->append ? 0 : O_TRUNC);
        long fd = fs_open(ab, flags);
        if (fd < 0) {
            fprintf(STDERR_FILENO, "sh: cannot write %s (error %ld)\n", c->redir_out, fd);
            return -1;
        }
        if (c->append) sys_lseek((int)fd, 0, 2);
        sys_dup2((int)fd, 1);
        fs_close((int)fd);
    }
    return 0;
}

/* 在**父进程**里临时改向：dup 到一个空闲高位 fd，跑完再还原。
 * 只有必须留在父进程的内建（cd/export/…）带重定向时才会用到。 */
#define SAVED_FD 20
static int redir_save_in;
static int redir_save_out;

static int redirs_save_and_apply(const scmd *c)
{
    redir_save_in = redir_save_out = -1;
    if (c->redir_in) {
        char ab[PATH_MAX];
        fs_abs_into(ab, sizeof(ab), c->redir_in);
        long fd = fs_open(ab, O_RDONLY);
        if (fd < 0) { fprintf(STDERR_FILENO, "sh: cannot open %s\n", c->redir_in); return -1; }
        sys_dup2(0, SAVED_FD);
        redir_save_in = SAVED_FD;
        sys_dup2((int)fd, 0);
        fs_close((int)fd);
    }
    if (c->redir_out) {
        char ab[PATH_MAX];
        fs_abs_into(ab, sizeof(ab), c->redir_out);
        int flags = O_WRONLY | O_CREAT | (c->append ? 0 : O_TRUNC);
        long fd = fs_open(ab, flags);
        if (fd < 0) { fprintf(STDERR_FILENO, "sh: cannot write %s (error %ld)\n", c->redir_out, fd); return -1; }
        if (c->append) sys_lseek((int)fd, 0, 2);
        sys_dup2(1, SAVED_FD + 1);
        redir_save_out = SAVED_FD + 1;
        sys_dup2((int)fd, 1);
        fs_close((int)fd);
    }
    return 0;
}

static void redirs_restore(void)
{
    if (redir_save_in >= 0)  { sys_dup2(redir_save_in, 0);  fs_close(redir_save_in); }
    if (redir_save_out >= 0) { sys_dup2(redir_save_out, 1); fs_close(redir_save_out); }
    redir_save_in = redir_save_out = -1;
}

/* ============================================================ 内建命令 */
static int builtin_run_script_file(const char *path);

static int is_parent_builtin(const char *n)
{
    return !strcmp(n, "cd") || !strcmp(n, "exit") || !strcmp(n, "export") ||
           !strcmp(n, "unset") || !strcmp(n, "alias") || !strcmp(n, "unalias") ||
           !strcmp(n, "source") || !strcmp(n, ".") || !strcmp(n, "set") ||
           !strcmp(n, "history");
}

static int is_any_builtin(const char *n)
{
    static const char *names[] = {
        "cd","pwd","exit","export","unset","env","set","alias","unalias",
        "history","echo","test","[","true","false","source",".","type","help", NULL
    };
    for (int i = 0; names[i]; i++) if (!strcmp(n, names[i])) return 1;
    return 0;
}

static const char *HELP_TEXT =
    "ReyaiOS 8.2 shell - built-in commands\n"
    "  cd [dir]           change directory (default: $HOME)\n"
    "  pwd                print working directory\n"
    "  exit [code]        exit the shell\n"
    "  export N=V         set/export a variable    unset N   remove it\n"
    "  env / set          print the environment\n"
    "  alias [N=V]        aliases    unalias N    history   command history\n"
    "  echo ARG...        echo (supports $VAR, -n)    test expr\n"
    "  source FILE        run a script in the current shell\n"
    "  type CMD           show where a command comes from    help   this help\n"
    "\n"
    "Syntax: cmd1 ; cmd2    a && b    a || c    a | b\n"
    "      cmd > file      cmd >> file          cmd < file\n"
    "      quoting '...' \"...\"  escape \\   variables $VAR $?\n"
    "      globs * ? [...] (expanded when unquoted)\n"
    "\n"
    "Common external commands live in /bin and /usr/bin. The graphical file\n"
    "manager reyfm and the package manager pkg are ordinary programs: call\n"
    "them the same way.\n";

static int bt_echo(scmd *c)
{
    int i = 1, nl = 1;
    if (c->argc > 1 && !strcmp(c->argv[1], "-n")) { nl = 0; i = 2; }
    for (; i < c->argc; i++) {
        out_str(STDOUT_FILENO, c->argv[i]);
        if (i + 1 < c->argc) out_char(STDOUT_FILENO, ' ');
    }
    if (nl) out_char(STDOUT_FILENO, '\n');
    return 0;
}

/* test / [：够脚本用的最小集合。 */
static int bt_test(scmd *c)
{
    int n = c->argc;
    int base = 1;                       /* 跳过 argv[0]（test 或 [） */
    int end = n;
    if (!strcmp(c->argv[0], "[")) {
        if (n < 2 || strcmp(c->argv[n - 1], "]") != 0) {
            out_line(STDERR_FILENO, "sh: [: missing ]");
            return 2;
        }
        end = n - 1;
    }
    int m = end - base;
    if (m == 0) return 1;

    if (m == 1) return c->argv[base][0] ? 0 : 1;

    if (m == 2) {
        const char *op = c->argv[base], *a = c->argv[base + 1];
        if (!strcmp(op, "-z")) return a[0] ? 1 : 0;
        if (!strcmp(op, "-n")) return a[0] ? 0 : 1;
        if (!strcmp(op, "-d")) return fs_isdir(a) ? 0 : 1;
        if (!strcmp(op, "-f")) return fs_isfile(a) ? 0 : 1;
        if (!strcmp(op, "-e")) return fs_exists(a) ? 0 : 1;
        if (!strcmp(op, "-s")) { long s = fs_size(a); return (s > 0) ? 0 : 1; }
        if (!strcmp(op, "!")) return a[0] ? 1 : 0;
        return 1;
    }
    if (m == 3) {
        const char *a = c->argv[base], *op = c->argv[base + 1], *b = c->argv[base + 2];
        if (!strcmp(op, "=") || !strcmp(op, "==")) return strcmp(a, b) ? 1 : 0;
        if (!strcmp(op, "!=")) return strcmp(a, b) ? 0 : 1;
        long x = atol(a), y = atol(b);
        if (!strcmp(op, "-eq")) return x == y ? 0 : 1;
        if (!strcmp(op, "-ne")) return x != y ? 0 : 1;
        if (!strcmp(op, "-lt")) return x <  y ? 0 : 1;
        if (!strcmp(op, "-le")) return x <= y ? 0 : 1;
        if (!strcmp(op, "-gt")) return x >  y ? 0 : 1;
        if (!strcmp(op, "-ge")) return x >= y ? 0 : 1;
        return 1;
    }
    return 1;
}

static int bt_export(scmd *c)
{
    if (c->argc == 1) {
        for (int i = 0; i < g_envn; i++) out_line(STDOUT_FILENO, g_env[i]);
        return 0;
    }
    for (int i = 1; i < c->argc; i++) {
        char *eq = strchr(c->argv[i], '=');
        if (eq) {
            *eq = 0;
            env_set(c->argv[i], eq + 1);
            *eq = '=';
        } else {
            /* export NAME：把一个 shell 变量标成环境变量（这里没有
             * 局部变量的概念，所以只需保证它存在） */
            if (!env_get(c->argv[i])) env_set(c->argv[i], "");
        }
    }
    return 0;
}

static int bt_cd(scmd *c)
{
    const char *target = (c->argc > 1) ? c->argv[1] : env_get("HOME");
    if (!target || !*target) target = "/";
    if (fs_chdir(target) < 0) {
        fprintf(STDERR_FILENO, "sh: cd: %s: not a directory\n", target);
        return 1;
    }
    env_set("PWD", fs_getcwd());
    return 0;
}

static int bt_type(scmd *c)
{
    if (c->argc < 2) return 1;
    for (int i = 1; i < c->argc; i++) {
        const char *n = c->argv[i];
        char *al = alias_get(n);
        if (al) { printf("%s: alias -> %s\n", n, al); continue; }
        if (is_any_builtin(n)) { printf("%s: shell built-in\n", n); continue; }
        char *p = resolve_cmd(n);
        if (p) printf("%s: %s\n", n, p);
        else printf("%s: not found\n", n);
        free(p);
    }
    return 0;
}

/* 返回退出码；-999 表示"这不是内建命令"。 */
/* ---- ReyNux 3.0：stat / chmod / ln（ReyNuxFS 权限位与硬链接） ---- */
static void fmt_mode(u32 m, char *out)
{
    out[0] = (m & 0x4000) ? 'd' : (m & 0x2000) ? 'c' : '-';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++)
        out[1 + i] = (m & (0400u >> i)) ? rwx[i] : '-';
    out[10] = 0;
}
static int bt_stat(scmd *c)
{
    if (c->argc < 2) { printf("usage: stat path\n"); return 1; }
    u64 sz = 0, nl = 0; int ty = 0; u32 mode = 0;
    long r = sys_statx(c->argv[1], &sz, &ty, &mode, &nl);
    if (r < 0) { printf("stat: %s: error %ld\n", c->argv[1], r); return 1; }
    char mb[11]; fmt_mode(mode, mb);
    printf("%s %llu %s nlink=%llu %s\n", mb, (unsigned long long)sz,
           ty == 1 ? "dir" : "file", (unsigned long long)nl, c->argv[1]);
    return 0;
}
static int bt_chmod(scmd *c)
{
    if (c->argc < 3) { printf("usage: chmod octal path\n"); return 1; }
    u32 m = 0;
    for (const char *s = c->argv[1]; *s >= '0' && *s <= '7'; s++)
        m = m * 8 + (u32)(*s - '0');
    long r = sys_chmod(c->argv[2], m);
    if (r < 0) { printf("chmod: %s: error %ld\n", c->argv[2], r); return 1; }
    return 0;
}
static int bt_ln(scmd *c)
{
    if (c->argc < 3) { printf("usage: ln old new\n"); return 1; }
    long r = sys_link(c->argv[1], c->argv[2]);
    if (r < 0) { printf("ln: %s: error %ld\n", c->argv[2], r); return 1; }
    return 0;
}

static int builtin_try(scmd *c)
{
    const char *n = c->argv[0];
    if (!strcmp(n, "help"))    { out_str(STDOUT_FILENO, HELP_TEXT); return 0; }
    if (!strcmp(n, "echo"))    return bt_echo(c);
    if (!strcmp(n, "cd"))      return bt_cd(c);
    if (!strcmp(n, "pwd"))     { printf("%s\n", fs_getcwd()); return 0; }
    if (!strcmp(n, "export"))  return bt_export(c);
    if (!strcmp(n, "env") || !strcmp(n, "set")) {
        for (int i = 0; i < g_envn; i++) out_line(STDOUT_FILENO, g_env[i]);
        return 0;
    }
    if (!strcmp(n, "unset")) {
        for (int i = 1; i < c->argc; i++) {
            usize l = strlen(c->argv[i]);
            for (int j = 0; j < g_envn; j++) {
                if (strncmp(g_env[j], c->argv[i], l) == 0 && g_env[j][l] == '=') {
                    free(g_env[j]);
                    for (int k = j; k + 1 < g_envn; k++) g_env[k] = g_env[k + 1];
                    g_envn--;
                    j--;
                }
            }
        }
        return 0;
    }
    if (!strcmp(n, "alias")) {
        if (c->argc == 1) {
            for (int i = 0; i < g_aliasn; i++)
                printf("alias %s='%s'\n", g_alias_name[i], g_alias_val[i]);
            return 0;
        }
        for (int i = 1; i < c->argc; i++) {
            char *eq = strchr(c->argv[i], '=');
            if (!eq) {
                char *v = alias_get(c->argv[i]);
                if (v) printf("alias %s='%s'\n", c->argv[i], v);
                else { printf("sh: alias: %s: not defined\n", c->argv[i]); }
                continue;
            }
            *eq = 0;
            char val[LINE_MAX];
            strlcpy(val, eq + 1, sizeof(val));
            /* 允许 alias ll='ls -l' 这种带引号的写法：去掉包裹的引号 */
            usize vl = strlen(val);
            if (vl >= 2 && ((val[0] == '\'' && val[vl-1] == '\'') ||
                            (val[0] == '"' && val[vl-1] == '"'))) {
                val[vl-1] = 0;
                memmove(val, val + 1, strlen(val + 1) + 1);
            }
            alias_set(c->argv[i], val);
            *eq = '=';
        }
        return 0;
    }
    if (!strcmp(n, "unalias")) {
        for (int i = 1; i < c->argc; i++) {
            for (int j = 0; j < g_aliasn; j++) {
                if (!strcmp(g_alias_name[j], c->argv[i])) {
                    free(g_alias_name[j]); free(g_alias_val[j]);
                    for (int k = j; k + 1 < g_aliasn; k++) {
                        g_alias_name[k] = g_alias_name[k + 1];
                        g_alias_val[k] = g_alias_val[k + 1];
                    }
                    g_aliasn--; j--;
                }
            }
        }
        return 0;
    }
    if (!strcmp(n, "history")) {
        for (int i = 0; i < g_histn; i++) printf("%4d  %s\n", i + 1, g_hist[i]);
        return 0;
    }
    if (!strcmp(n, "true"))  return 0;
    if (!strcmp(n, "false")) return 1;
    if (!strcmp(n, "test") || !strcmp(n, "[")) return bt_test(c);
    if (!strcmp(n, "type")) return bt_type(c);
    if (!strcmp(n, "stat"))  return bt_stat(c);
    if (!strcmp(n, "chmod")) return bt_chmod(c);
    if (!strcmp(n, "ln"))    return bt_ln(c);
    if (!strcmp(n, "source") || !strcmp(n, ".")) {
        if (c->argc < 2) return 1;
        return builtin_run_script_file(c->argv[1]);
    }
    if (!strcmp(n, "exit")) {
        g_exit_requested = 1;
        g_exit_code = (c->argc > 1) ? atoi(c->argv[1]) : g_last_status;
        return g_exit_code;
    }
    return -999;
}

/* ============================================================ 执行 */
static int exec_external(const scmd *c, const char *path)
{
    long pid = sys_fork();
    if (pid < 0) { out_line(STDERR_FILENO, "sh: fork failed"); return 1; }
    if (pid == 0) {
        apply_redirs(c);
        sys_exec(path, c->argv);
        fprintf(STDERR_FILENO, "sh: cannot execute %s\n", path);
        sys_exit(127);
    }
    u32 w = 0; int st = 0;
    /* 前台登记：Ctrl+C 要打给**正在跑的那个子进程**，而不是 shell 自己。
     * shell 自己是不知道有 Ctrl+C 这件事的 —— 内核在键盘/串口输入汇合处
     * 直接看这个登记。等待结束必须清回 0，否则"上一条命令已经退出、
     * 下一条还没起来"的窗口里 Ctrl+C 会被送给一个已经不存在的 pid，
     * 而当 pid 被复用时会误伤新进程。 */
    sys_foreground((u32)pid);
    sys_wait(&w, &st);
    sys_foreground(0);
    return st;
}

/* 内建命令在子进程里跑（管道中段 / 带重定向时） */
static void builtin_in_child(scmd *c)
{
    long pid = sys_fork();
    if (pid < 0) sys_exit(1);
    if (pid == 0) {
        apply_redirs(c);
        int rc = builtin_try(c);
        sys_exit(rc == -999 ? 127 : rc);
    }
    u32 w = 0; int st = 0;
    sys_foreground((u32)pid);
    sys_wait(&w, &st);
    sys_foreground(0);
    g_last_status = st;
}

/* 单条命令（无管道）。in_pipe=1 表示它处在管道的中间段。 */
static void run_one(scmd *c, int in_pipe)
{
    if (c->argc == 0) { g_last_status = 0; return; }

    char *al = alias_get(c->argv[0]);
    if (al) {
        /* 别名展开：把首 token 换成别名内容再重新分词一次 */
        char joined[LINE_MAX * 2];
        joined[0] = 0;
        strcat0(joined, al, sizeof(joined));
        for (int i = 1; i < c->argc; i++) {
            strcat0(joined, " ", sizeof(joined));
            strcat0(joined, c->argv[i], sizeof(joined));
        }
        scmd nc;
        memset(&nc, 0, sizeof(nc));
        tokens t;
        if (tokenize(joined, &t) == 0 && t.n > 0) {
            for (int i = 0; i < t.n && nc.argc < MAX_ARGS; i++) {
                if (!strcmp(t.v[i], ">") && i + 1 < t.n) { nc.redir_out = strdup(t.v[++i]); continue; }
                if (!strcmp(t.v[i], ">>") && i + 1 < t.n) { nc.redir_out = strdup(t.v[++i]); nc.append = 1; continue; }
                if (!strcmp(t.v[i], "<") && i + 1 < t.n) { nc.redir_in = strdup(t.v[++i]); continue; }
                nc.argv[nc.argc++] = strdup(t.v[i]);
            }
            nc.argv[nc.argc] = NULL;
            if (nc.argc) { run_one(&nc, in_pipe); scmd_free(&nc); tokens_free(&t); return; }
        }
        tokens_free(&t);
    }

    int bt = builtin_try(c);
    if (bt != -999) {
        g_last_status = bt;
        return;
    }
    /* 不是内建：找可执行文件 */
    char *path = resolve_cmd(c->argv[0]);
    if (!path) {
        fprintf(STDERR_FILENO, "sh: %s: command not found\n", c->argv[0]);
        g_last_status = 127;
        return;
    }
    g_last_status = exec_external(c, path);
    free(path);
}

/* 内建在父进程执行、但需要重定向时：先看它是不是"必须留在父进程"的那批 */
static void run_simple_builtin_parent(scmd *c)
{
    int save_ok = 1;
    if (c->redir_in || c->redir_out) save_ok = (redirs_save_and_apply(c) == 0);
    if (!save_ok) { g_last_status = 1; return; }
    int rc = builtin_try(c);
    if (c->redir_in || c->redir_out) redirs_restore();
    g_last_status = rc;
}

/* 一条管道 */
static int run_pipeline(scmd *cmds, int ncmd)
{
    if (ncmd == 1) {
        scmd *c = &cmds[0];
        if (c->argc == 0) return 1;

        /* 别名先展开（复用 run_one 的逻辑），这里只处理内建/外部的分流 */
        if (is_any_builtin(c->argv[0])) {
            if (is_parent_builtin(c->argv[0])) {
                run_simple_builtin_parent(c);
                return g_last_status;
            }
            /* 其余内建：无重定向时留在父进程（省一次 fork，也让输出顺序自然） */
            if (!c->redir_in && !c->redir_out) {
                int rc = builtin_try(c);
                g_last_status = (rc == -999) ? 1 : rc;
                return g_last_status;
            }
            builtin_in_child(c);
            return g_last_status;
        }
        run_one(c, 0);
        return g_last_status;
    }

    /* 多个命令：建 n-1 条管道，逐个 fork */
    int prev_rd = -1;
    u32 last_pid = 0;
    for (int i = 0; i < ncmd; i++) {
        int fd[2] = { -1, -1 };
        if (i < ncmd - 1) {
            if (sys_pipe(fd) < 0) { out_line(STDERR_FILENO, "sh: pipe failed"); return 1; }
        }
        long pid = sys_fork();
        if (pid < 0) { out_line(STDERR_FILENO, "sh: fork failed"); return 1; }
        if (pid == 0) {
            if (prev_rd >= 0) { sys_dup2(prev_rd, 0); fs_close(prev_rd); }
            if (i < ncmd - 1) { sys_dup2(fd[1], 1); fs_close(fd[0]); fs_close(fd[1]); }

            scmd *c = &cmds[i];
            if (c->argc == 0) sys_exit(0);
            if (apply_redirs(c) < 0) sys_exit(1);

            if (is_any_builtin(c->argv[0])) {
                int rc = builtin_try(c);
                sys_exit(rc == -999 ? 127 : rc);
            }
            char *path = resolve_cmd(c->argv[0]);
            if (!path) {
                fprintf(STDERR_FILENO, "sh: %s: command not found\n", c->argv[0]);
                sys_exit(127);
            }
            sys_exec(path, c->argv);
            fprintf(STDERR_FILENO, "sh: cannot execute %s\n", path);
            sys_exit(127);
        }
        if (prev_rd >= 0) fs_close(prev_rd);
        /* 父进程必须立刻关掉写端：只要还有一个写端开着，
         * 下游的读端就永远等不到 EOF，`a | b` 会挂死。 */
        if (i < ncmd - 1) { fs_close(fd[1]); prev_rd = fd[0]; }
        if (i == ncmd - 1) last_pid = (u32)pid;
        else last_pid = (u32)pid;
    }
    if (prev_rd >= 0) fs_close(prev_rd);

    /* 收全部子进程；状态取**最后一条**命令的（和 POSIX 一致） */
    int last_status = 0;
    for (int i = 0; i < ncmd; i++) {
        u32 w = 0; int st = 0;
        if (sys_wait(&w, &st) < 0) break;
        if (w == last_pid) last_status = st;
    }
    return last_status;
}

/* ============================================================ 解析 */
/* 在顶层（引号外）找分隔符。返回位置；*seplen 为长度，0 表示没找到。
 *
 * 必须三种引号状态都跟踪：`echo "a;b"` 里的分号不是分隔符，
 * `echo 'a|b'` 里的竖线也不是。少处理一种，症状就是"引号里的内容被
 * 拆成了两条命令"，而且只在特定输入下出现，非常难查。 */
static const char *find_sep(const char *s, const char *sep, int *seplen)
{
    int inq = 0;                 /* 0 无 / 1 单引号 / 2 双引号 */
    int sepl = (int)strlen(sep);
    *seplen = 0;
    for (const char *p = s; *p; p++) {
        if (inq == 1) { if (*p == '\'') inq = 0; continue; }
        if (inq == 2) {
            if (*p == '\\' && p[1]) { p++; continue; }
            if (*p == '"') inq = 0;
            continue;
        }
        if (*p == '\\' && p[1]) { p++; continue; }
        if (*p == '\'') { inq = 1; continue; }
        if (*p == '"')  { inq = 2; continue; }
        if (strncmp(p, sep, (usize)sepl) == 0) { *seplen = sepl; return p; }
    }
    return NULL;
}

/* 把一条 pipeline 文本切成 scmd 数组 */
static int parse_pipeline(const char *text, scmd *out, int maxc)
{
    int n = 0;
    const char *p = text;
    while (*p && n < maxc) {
        int sl = 0;
        const char *bar = find_sep(p, "|", &sl);
        char seg[LINE_MAX];
        usize l = bar ? (usize)(bar - p) : strlen(p);
        if (l >= sizeof(seg)) l = sizeof(seg) - 1;
        memcpy(seg, p, l);
        seg[l] = 0;

        tokens t;
        if (tokenize(seg, &t) < 0) return -1;
        scmd *c = &out[n];
        memset(c, 0, sizeof(*c));
        for (int i = 0; i < t.n; i++) {
            if (!strcmp(t.v[i], ">") || !strcmp(t.v[i], ">>")) {
                int app = (t.v[i][1] == '>');
                if (i + 1 < t.n) {
                    i++;
                    /* 文件名本身也要展开（$VAR 已展开；再 glob 没必要） */
                    free(c->redir_out);
                    c->redir_out = strdup(t.v[i]);
                    c->append = app;
                }
                continue;
            }
            if (!strcmp(t.v[i], "<")) {
                if (i + 1 < t.n) {
                    i++;
                    free(c->redir_in);
                    c->redir_in = strdup(t.v[i]);
                }
                continue;
            }
            /* 普通参数：未加引号且含通配符时展开 */
            if (!t.quoted[i] && has_glob(t.v[i])) {
                char *ex[MAX_ARGS + 1];
                int add = glob_expand(t.v[i], ex, MAX_ARGS - c->argc, 0);
                if (add > 0) {
                    for (int k = 0; k < add && c->argc < MAX_ARGS; k++)
                        c->argv[c->argc++] = ex[k];
                    continue;
                }
            }
            if (c->argc < MAX_ARGS) c->argv[c->argc++] = strdup(t.v[i]);
        }
        c->argv[c->argc] = NULL;
        tokens_free(&t);
        n++;
        if (!bar) break;
        p = bar + 1;
    }
    return n;
}

/* 执行一整行（含 ; && || 与管道） */
static void run_line(char *line)
{
    char *p = line;
    int run_next = 1;              /* 逻辑与/或的短路状态 */

    while (*p) {
        /* 找下一个分隔符 */
        int sl = 0;
        const char *semi = find_sep(p, ";", &sl);
        int sl2 = 0;
        const char *andand = find_sep(p, "&&", &sl2);
        int sl3 = 0;
        const char *oror = find_sep(p, "||", &sl3);

        const char *cut = semi ? semi : NULL;
        int cutlen = 1;
        if (andand && (!cut || andand < cut)) { cut = andand; cutlen = 2; }
        if (oror && (!cut || oror < cut)) { cut = oror; cutlen = 2; }

        usize l = cut ? (usize)(cut - p) : strlen(p);
        char seg[LINE_MAX * 2];
        if (l >= sizeof(seg)) l = sizeof(seg) - 1;
        memcpy(seg, p, l);
        seg[l] = 0;

        /* 去空白 */
        char *s = seg;
        while (*s == ' ' || *s == '\t') s++;

        if (*s && run_next) {
            scmd cmds[MAX_ARGS / 4 + 2];
            int n = parse_pipeline(s, cmds, 8);
            if (n > 0) {
                int st = run_pipeline(cmds, n);
                g_last_status = st;
            }
            for (int i = 0; i < n; i++) scmd_free(&cmds[i]);
        }

        if (!cut) break;
        if (cutlen == 2) {
            if (cut[0] == '&') run_next = (g_last_status == 0);
            else               run_next = (g_last_status != 0);
        } else {
            run_next = 1;
        }
        p = (char *)cut + cutlen;
    }
}

/* ============================================================ 脚本 */
static int builtin_run_script_file(const char *path)
{
    char *buf = malloc(64 * 1024);
    if (!buf) return 1;
    int n = fs_read_file(path, buf, 64 * 1024);
    if (n < 0) {
        fprintf(STDERR_FILENO, "sh: cannot read script %s\n", path);
        free(buf);
        return 1;
    }
    buf[n] = 0;

    char line[LINE_MAX];
    char *p = buf;
    while (*p && !g_exit_requested) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        strlcpy(line, p, sizeof(line));
        if (nl) p = nl + 1; else p += strlen(p);

        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        usize ll = strlen(s);
        while (ll && (s[ll-1] == ' ' || s[ll-1] == '\t' || s[ll-1] == '\r')) s[--ll] = 0;
        if (!*s || *s == '#') continue;

        if (g_interactive) printf("+ %s\n", s);   /* 脚本回显，像 sh -x */
        run_line(s);
    }
    free(buf);
    return g_last_status;
}

/* ============================================================ 提示符 */
static void make_prompt(char *out, usize cap)
{
    char cwd[PATH_MAX];
    strlcpy(cwd, fs_getcwd(), sizeof(cwd));
    /* 家目录缩成 ~ */
    const char *disp = cwd;
    usize hl = strlen(g_home);
    if (hl > 1 && strncmp(cwd, g_home, hl) == 0 &&
        (cwd[hl] == 0 || cwd[hl] == '/')) {
        static char tilde[PATH_MAX];
        snprintf(tilde, sizeof(tilde), "~%s", cwd + hl);
        disp = tilde;
    }
    snprintf(out, cap, "%s@%s:%s# ", g_user, g_hostname, disp);
}

/* ============================================================ main */
int main(int argc, char **argv)
{
    tty_init();

    /* 身份：内核没有 uid 概念，g_user/g_uid/g_home 由运行库的
     * os_identity_init() 在 _start 里按 /etc/passwd 的 uid=0 记录填好，
     * 这里只负责把它导成 USER/HOME/SHELL 等环境变量；shell 自身那份
     * g_shell 也由 env_import_passwd() 一并同步，不必重复解析一遍 passwd。 */
    env_load_file("/etc/environment");
    env_import_passwd();
    env_set("PWD", fs_getcwd());

    /* 脚本模式：sh FILE  或  sh -c "cmd" */
    const char *script = NULL;
    if (argc >= 3 && !strcmp(argv[1], "-c")) {
        g_interactive = 0;
        run_line(argv[2]);
        return g_last_status;
    }
    if (argc >= 2 && argv[1] && argv[1][0]) script = argv[1];

    if (script) {
        g_interactive = 0;
        int rc = builtin_run_script_file(script);
        return rc;
    }

    /* 交互模式 */
    g_interactive = 1;
    tty_raw_ok();      /* 已由 tty_init 打开 */

    char *motd = malloc(2048);
    if (motd) {
        if (fs_read_file(REYAI_MOTD, motd, 2048) > 0) out_str(STDOUT_FILENO, motd);
        free(motd);
    }
    printf("ReyaiOS %s%s - type 'help' for usage, 'exit' to log out\n",
           REYAI_VERSION, REYAI_EDITION);

    if (fs_isfile("/etc/profile")) builtin_run_script_file("/etc/profile");

    for (;;) {
        char prompt[PATH_MAX + 64];
        make_prompt(prompt, sizeof(prompt));
        char line[LINE_MAX];
        int n = line_read_hist(STDIN_FILENO, line, sizeof(line), prompt,
                               g_hist, &g_histn);
        if (n < 0) {                       /* Ctrl+D：注销 */
            out_line(STDOUT_FILENO, "logout");
            break;
        }
        if (n == 0) continue;
        run_line(line);
        if (g_exit_requested) break;
    }
    return g_exit_requested ? g_exit_code : g_last_status;
}
