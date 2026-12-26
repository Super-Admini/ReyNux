/*
 * ReyaiOS 8.2 — 核心工具集（多调用二进制）
 *
 * 一份二进制，按 argv[0] 分派到各自的 main。这就是 busybox 的做法，也是
 * 这套工具集唯一合理的做法：40 个工具里有 30 个的"程序骨架"完全相同
 * （取参数、读文件/标准输入、输出），把它们各自写成一个独立 ELF 只会
 * 得到 30 份要各自维护的参数解析代码，而收益是零 —— 内核 exec 一个
 * /bin/ls 和一个 /bin/cat 走的是同一条代码路径，用户看到的也完全是
 * 两个不同的命令。
 *
 * 不做的事（明确写在这里，免得被当成遗漏）：
 *   kill  —— 内核没有信号机制
 *   chmod —— ramfs 节点不存权限位
 *   ln    —— ramfs 没有硬链接/符号链接
 * 这三条都不是用户态补得出来的，见 build_reyai.py 的注释。
 *
 * 关于 I/O 尺寸：内核的 SYS_READ / SYS_WRITE 内部各有一个 1024 字节的
 *  bounce buffer，单次调用最多搬 1024 字节。运行库的 fs_read/fs_write 已经
 * 按这个边界分块循环了，所以这里照常用大缓冲区即可 —— 但**不要**绕过
 * 运行库直接调 sys_write 传大长度，那样只会写出去 1024 字节。
 */
#include "rey.h"

/* ============================================================ 通用工具 */

static const char *g_prog;

/* 把一条错误信息打到 stderr，程序名前置 */
static void err(const char *fmt, ...)
{
    fprintf(STDERR_FILENO, "%s: ", g_prog);
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out_line(STDERR_FILENO, buf);
}

/* 读入整个文件（或 fd）到 malloc 缓冲。返回长度，失败 -1。
 * 上限 4MB —— 这是内存文件系统，超过这个量级说明用法不对了。 */
static int slurp_fd(int fd, char **out, usize *outlen)
{
    usize cap = 16384, len = 0;
    char *buf = malloc(cap);
    if (!buf) return -1;
    for (;;) {
        if (len + 4096 + 1 > cap) {
            usize nc = cap * 2;
            char *nb = realloc(buf, nc);
            if (!nb) { free(buf); return -1; }
            buf = nb; cap = nc;
            if (cap > (4u << 20)) { free(buf); return -1; }
        }
        long n = fs_read(fd, buf + len, 4096);
        if (n < 0) { free(buf); return -1; }
        if (n == 0) break;
        len += (usize)n;
    }
    buf[len] = 0;
    *out = buf; *outlen = len;
    return 0;
}

static int slurp_file(const char *path, char **out, usize *outlen)
{
    long fd = fs_open(path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = slurp_fd((int)fd, out, outlen);
    fs_close((int)fd);
    return rc;
}

/* 输出一整个缓冲：全部走 fs_write，让它去处理 1024 的分块 */
static void emit(int fd, const void *p, usize n)
{
    fs_write(fd, p, n);
}

/* 打印一个数字，宽度至少 w，左对齐/零填充由 flags 决定 */
static void pad_num(int fd, long v, int width, int zero)
{
    char tmp[32];
    i64_to_str(v, tmp, sizeof(tmp));
    usize l = strlen(tmp);
    for (usize i = l; i < (usize)width; i++) out_char(fd, zero ? '0' : ' ');
    emit(fd, tmp, l);
}

static void pad_str(int fd, const char *s, int width)
{
    usize l = strlen(s);
    emit(fd, s, l);
    for (usize i = l; i < (usize)width; i++) out_char(fd, ' ');
}

/* 人类可读的字节数：1.5K / 2.3M
 *
 * 用整数算，不用 %f —— 运行库的 vsnprintf 刻意不实现浮点（见 lib/fmt.c 的
 * 说明符列表，只有 c s d i u x X o p）。而且整个用户态是
 * -mno-sse 编的，任何浮点运算都会落到 x87，而内核不做 FPU 上下文切换。 */
static void human(u64 v, char *out, usize cap)
{
    if (v < 1024)
        snprintf(out, cap, "%lluB", (unsigned long long)v);
    else if (v < 1024 * 1024)
        snprintf(out, cap, "%llu.%lluK", (unsigned long long)(v / 1024),
                 (unsigned long long)((v % 1024) * 10 / 1024));
    else
        snprintf(out, cap, "%llu.%lluM", (unsigned long long)(v / (1024 * 1024)),
                 (unsigned long long)((v % (1024 * 1024)) * 10 / (1024 * 1024)));
}

/* 拼一个路径并取大小；-1 = 不存在 */
static long join_size(const char *dir, const char *name)
{
    char p[PATH_MAX];
    if (!strcmp(dir, "/")) snprintf(p, sizeof(p), "/%s", name);
    else                   snprintf(p, sizeof(p), "%s/%s", dir, name);
    return fs_exists(p) ? fs_size(p) : -1;
}

/* cut 的字段集合：支持 "1"、"1,3"、"1-3"、"1,3-5,7" */
static int in_ranges(const char *spec, int field)
{
    const char *p = spec;
    while (*p) {
        int lo = 0, hi = 0;
        while (is_digit(*p)) lo = lo * 10 + (*p++ - '0');
        hi = lo;
        if (*p == '-') {
            p++;
            if (is_digit(*p)) { hi = 0; while (is_digit(*p)) hi = hi * 10 + (*p++ - '0'); }
            else hi = 1 << 20;            /* "3-" 表示到末尾 */
        }
        if (field >= lo && field <= hi) return 1;
        if (*p == ',') p++;
        else if (*p) p++;
    }
    return 0;
}

/* ============================================================ ls */

static void ls_one(const char *path, int longfmt, int all, int humanfmt)
{
    fs_entry *ents = NULL;
    int n = 0;
    if (fs_list(path, &ents, &n) < 0) {
        err("cannot read directory %s", path);
        return;
    }
    if (!longfmt) {
        /* 多列：按当前每行 80 列粗排。终端宽度这里不做探测 —— 内核的
         * console 是 80x25 的 VGA 文本模式（见 console.c），写死 80 就是
         * 事实，探测反而是在编造一个不存在的 ioctl。 */
        int maxw = 0;
        for (int i = 0; i < n; i++) {
            const char *nm = ents[i].name;
            if (!all && nm[0] == '.') continue;
            int w = (int)strlen(nm);
            if (ents[i].type == VN_DIR) w++;
            if (w > maxw) maxw = w;
        }
        int cols = 80 / (maxw + 2);
        if (cols < 1) cols = 1;
        int col = 0;
        for (int i = 0; i < n; i++) {
            fs_entry *e = &ents[i];
            if (!all && e->name[0] == '.') continue;
            char nm[NAME_MAX + 2];
            strlcpy(nm, e->name, sizeof(nm));
            if (e->type == VN_DIR) strcat0(nm, "/", sizeof(nm));
            pad_str(STDOUT_FILENO, nm, maxw + 2);
            if (++col == cols) { out_char(STDOUT_FILENO, '\n'); col = 0; }
        }
        if (col) out_char(STDOUT_FILENO, '\n');
    } else {
        u64 total = 0;
        for (int i = 0; i < n; i++) {
            fs_entry *e = &ents[i];
            if (!all && e->name[0] == '.') continue;
            long sz = join_size(path, e->name);
            total += (sz > 0) ? (u64)sz : 0;
            const char *tn = vn_type_name(e->type);
            char d = (e->type == VN_DIR) ? 'd' : (e->type == VN_DEV ? 'c' : '-');
            /* 权限列：ramfs 没有权限位，显示成和 Unix 里"rwxr-xr-x"等价的
             * 固定值会让用户以为它是真的。这里用 '-' 占位并在 stat 里说明。 */
            out_char(STDOUT_FILENO, d);
            emit(STDOUT_FILENO, "--------- ", 10);
            if (sz >= 0) pad_num(STDOUT_FILENO, sz, 8, 0);
            else         pad_str(STDOUT_FILENO, "?", 8);
            out_char(STDOUT_FILENO, ' ');
            (void)tn; (void)humanfmt;
            const char *nm = e->name;
            emit(STDOUT_FILENO, nm, strlen(nm));
            if (e->type == VN_DIR) out_char(STDOUT_FILENO, '/');
            out_char(STDOUT_FILENO, '\n');
        }
        char tb[32];
        human(total, tb, sizeof(tb));
        fprintf(STDOUT_FILENO, "Total %s (%d items)\n", tb, n);
    }
    free(ents);
}

static int cmd_ls(int argc, char **argv)
{
    int longfmt = 0, all = 0, humanfmt = 0;
    const char *paths[64];
    int np = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'l') longfmt = 1;
                else if (*p == 'a') all = 1;
                else if (*p == 'h') humanfmt = 1;
                else if (*p == '1') { }
                else { err("unknown option -%c", *p); return 1; }
            }
        } else if (np < 64) paths[np++] = argv[i];
    }
    if (np == 0) { ls_one(".", longfmt, all, humanfmt); return 0; }
    int rc = 0;
    for (int i = 0; i < np; i++) {
        if (fs_isdir(paths[i])) {
            if (np > 1) printf("%s:\n", paths[i]);
            ls_one(paths[i], longfmt, all, humanfmt);
            if (np > 1 && i + 1 < np) out_char(STDOUT_FILENO, '\n');
        } else if (fs_exists(paths[i])) {
            if (longfmt) {
                long sz = fs_size(paths[i]);
                char d = fs_isdir(paths[i]) ? 'd' : '-';
                out_char(STDOUT_FILENO, d);
                emit(STDOUT_FILENO, "--------- ", 10);
                if (sz >= 0) pad_num(STDOUT_FILENO, sz, 8, 0);
                fprintf(STDOUT_FILENO, " %s\n", paths[i]);
            } else {
                out_line(STDOUT_FILENO, paths[i]);
            }
        } else {
            err("cannot access '%s': not found", paths[i]);
            rc = 1;
        }
    }
    return rc;
}

/* ============================================================ cat / more / tee */

static int cat_stream(int fd, const char *srcname)
{
    char buf[1024];
    for (;;) {
        long n = fs_read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (srcname) err("failed to read '%s'", srcname);
            return 1;
        }
        if (n == 0) return 0;
        emit(STDOUT_FILENO, buf, (usize)n);
    }
}

static int cat_any(const char *path)
{
    if (!strcmp(path, "-")) return cat_stream(STDIN_FILENO, NULL);
    long fd = fs_open(path, O_RDONLY);
    if (fd < 0) { err("'%s': not found or cannot open", path); return 1; }
    int rc = cat_stream((int)fd, path);
    fs_close((int)fd);
    return rc;
}

static int cmd_cat(int argc, char **argv)
{
    int rc = 0;
    int any = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == 'n') { any = 1; continue; }
    }
    (void)any;
    int had = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == 'n') continue;
        had = 1;
        if (cat_any(argv[i])) rc = 1;
    }
    if (!had) rc = cat_stream(STDIN_FILENO, NULL);
    return rc;
}

/* more：分页显示。终端是 80x25，留一行给提示。 */
static int cmd_more(int argc, char **argv)
{
    int pagelines = 23;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-' && is_digit(argv[i][1]))
            pagelines = atoi(argv[i] + 1);

    long fd = STDIN_FILENO;
    int opened = 0;
    if (argc > 1 && argv[1][0] != '-') {
        fd = fs_open(argv[1], O_RDONLY);
        if (fd < 0) { err("'%s': not found", argv[1]); return 1; }
        opened = 1;
    }

    char buf[1024];
    int line = 0;
    int stop = 0;
    while (!stop) {
        long n = fs_read((int)fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (long i = 0; i < n && !stop; i++) {
            out_char(STDOUT_FILENO, buf[i]);
            if (buf[i] == '\n') {
                if (++line >= pagelines) {
                    line = 0;
                    emit(STDOUT_FILENO, "-- more (space=next q=quit) --", 30);
                    int c = tty_raw_ok() ? tty_key() : ' ';
                    out_char(STDOUT_FILENO, '\r');
                    emit(STDOUT_FILENO, "                                    ", 36);
                    out_char(STDOUT_FILENO, '\r');
                    if (c == 'q' || c == 'Q') { stop = 1; }
                }
            }
        }
    }
    if (opened) fs_close((int)fd);
    return 0;
}

static int cmd_tee(int argc, char **argv)
{
    int append = 0;
    const char *files[16];
    int nf = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-a")) { append = 1; continue; }
        if (nf < 16) files[nf++] = argv[i];
    }
    char buf[1024];
    for (;;) {
        long n = fs_read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) break;
        emit(STDOUT_FILENO, buf, (usize)n);
        for (int i = 0; i < nf; i++) {
            if (append) fs_append_file(files[i], buf, (usize)n);
            else {
                /* 非追加模式：第一次写要截断，后续追加 */
                static char done[16];
                if (!done[i]) {
                    fs_write_file(files[i], buf, (usize)n);
                    done[i] = 1;
                } else {
                    fs_append_file(files[i], buf, (usize)n);
                }
            }
        }
    }
    return 0;
}

/* ============================================================ 文本处理 */

static int cmd_echo(int argc, char **argv)
{
    int nl = 1, esc = 0;
    int i = 1;
    if (i < argc && argv[i][0] == '-') {
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'n') nl = 0;
            else if (*p == 'e') esc = 1;
            else if (*p == 'E') esc = 0;
        }
        i++;
    }
    int firstout = 1;
    for (; i < argc; i++) {
        if (!firstout) out_char(STDOUT_FILENO, ' ');
        firstout = 0;
        const char *s = argv[i];
        if (!esc) { emit(STDOUT_FILENO, s, strlen(s)); continue; }
        for (; *s; s++) {
            if (*s != '\\') { out_char(STDOUT_FILENO, *s); continue; }
            s++;
            switch (*s) {
            case 'n': out_char(STDOUT_FILENO, '\n'); break;
            case 't': out_char(STDOUT_FILENO, '\t'); break;
            case 'r': out_char(STDOUT_FILENO, '\r'); break;
            case 'b': out_char(STDOUT_FILENO, '\b'); break;
            case '0': out_char(STDOUT_FILENO, '\0'); break;
            case '\\': out_char(STDOUT_FILENO, '\\'); break;
            case 0: s--; break;
            default: out_char(STDOUT_FILENO, '\\'); out_char(STDOUT_FILENO, *s); break;
            }
        }
    }
    if (nl) out_char(STDOUT_FILENO, '\n');
    return 0;
}

/* head/tail/wc/grep/sort/uniq/cut/tr 都按"行"工作，共用一个行迭代器 */
typedef void (*line_fn)(const char *line, usize len, void *ctx);

static int for_each_line(int fd, line_fn fn, void *ctx)
{
    usize cap = 16384, len = 0;
    char *buf = malloc(cap);
    if (!buf) return -1;
    char *line = malloc(cap);
    if (!line) { free(buf); return -1; }
    usize ll = 0;
    for (;;) {
        long n = fs_read(fd, buf, 4096);
        if (n < 0) break;
        if (n == 0) break;
        for (long i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                line[ll] = 0;
                fn(line, ll, ctx);
                ll = 0;
            } else if (ll + 1 < cap) {
                line[ll++] = buf[i];
            }
        }
        len += (usize)n;
        (void)len;
    }
    if (ll) { line[ll] = 0; fn(line, ll, ctx); }
    free(line);
    free(buf);
    return 0;
}

/* --- head / tail（tail 用环形缓冲，只需要记住最后 N 行）--- */
typedef struct { int limit, count; } head_ctx;
static void head_line(const char *l, usize n, void *c)
{
    head_ctx *h = c;
    if (h->count >= h->limit) return;
    emit(STDOUT_FILENO, l, n);
    out_char(STDOUT_FILENO, '\n');
    h->count++;
}

typedef struct { char **lines; int cap, n, idx; } tail_ctx;
static void tail_line(const char *l, usize n, void *c)
{
    tail_ctx *t = c;
    if (t->n < t->cap) {
        t->lines[t->n] = strdup(l);
        t->n++;
    } else {
        free(t->lines[t->idx]);
        t->lines[t->idx] = strdup(l);
        t->idx = (t->idx + 1) % t->cap;
    }
}

static int head_tail(int argc, char **argv, int is_tail)
{
    int n = 10;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == 'n') {
                if (argv[i][2]) n = atoi(argv[i] + 2);
                else if (i + 1 < argc) n = atoi(argv[++i]);
            } else if (is_digit(argv[i][1])) {
                n = atoi(argv[i] + 1);
            } else { err("unknown option %s", argv[i]); return 1; }
        } else path = argv[i];
    }
    if (n < 0) n = 0;
    long fd = STDIN_FILENO;
    int opened = 0;
    if (path && strcmp(path, "-")) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { err("'%s': not found", path); return 1; }
        opened = 1;
    }
    if (!is_tail) {
        head_ctx h = { n, 0 };
        for_each_line((int)fd, head_line, &h);
    } else {
        tail_ctx t;
        t.cap = n < 1 ? 1 : n;
        t.n = 0; t.idx = 0;
        t.lines = malloc(sizeof(char *) * (usize)t.cap);
        if (t.lines) {
            for_each_line((int)fd, tail_line, &t);
            int start = (t.n < t.cap) ? 0 : t.idx;
            for (int i = 0; i < t.n; i++) {
                const char *l = t.lines[(start + i) % t.cap];
                out_line(STDOUT_FILENO, l ? l : "");
            }
            for (int i = 0; i < t.n; i++) free(t.lines[i]);
            free(t.lines);
        }
    }
    if (opened) fs_close((int)fd);
    return 0;
}

static int cmd_head(int argc, char **argv) { return head_tail(argc, argv, 0); }
static int cmd_tail(int argc, char **argv) { return head_tail(argc, argv, 1); }

/* --- wc --- */
typedef struct { u64 lines, words, bytes; int in_word; } wc_ctx;
static void wc_line(const char *l, usize n, void *c)
{
    wc_ctx *w = c;
    w->lines++;
    w->bytes += n + 1;
    for (usize i = 0; i < n; i++) {
        if (is_space((unsigned char)l[i])) w->in_word = 0;
        else if (!w->in_word) { w->in_word = 1; w->words++; }
    }
    w->in_word = 0;
}

static int cmd_wc(int argc, char **argv)
{
    int want_l = 0, want_w = 0, want_c = 0;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'l') want_l = 1;
                else if (*p == 'w') want_w = 1;
                else if (*p == 'c') want_c = 1;
                else { err("unknown option -%c", *p); return 1; }
            }
        } else path = argv[i];
    }
    if (!want_l && !want_w && !want_c) { want_l = want_w = want_c = 1; }

    long fd = STDIN_FILENO;
    int opened = 0;
    if (path && strcmp(path, "-")) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { err("'%s': not found", path); return 1; }
        opened = 1;
    }
    wc_ctx w = {0, 0, 0, 0};
    for_each_line((int)fd, wc_line, &w);
    if (opened) fs_close((int)fd);

    int first = 1;
    if (want_l) { pad_num(STDOUT_FILENO, (long)w.lines, 1, 0); first = 0; }
    if (want_w) { if (!first) out_char(STDOUT_FILENO, ' '); pad_num(STDOUT_FILENO, (long)w.words, 1, 0); first = 0; }
    if (want_c) { if (!first) out_char(STDOUT_FILENO, ' '); pad_num(STDOUT_FILENO, (long)w.bytes, 1, 0); }
    if (path) printf(" %s", path);
    out_char(STDOUT_FILENO, '\n');
    return 0;
}

/* --- grep --- */
typedef struct {
    const char *pat;
    int icase, invert, number, count_only;
    u64 lineno, matches;
} grep_ctx;

static void grep_line(const char *l, usize n, void *c)
{
    grep_ctx *g = c;
    g->lineno++;
    int hit;
    if (g->icase) {
        /* 不分大小写：把两边都小写化后比较。这里用的是子串查找，
         * 不是正则 —— 内核和用户态都没有正则引擎，假装支持会更糟。 */
        char *hay = malloc(n + 1);
        char *needle = malloc(strlen(g->pat) + 1);
        if (!hay || !needle) { free(hay); free(needle); return; }
        for (usize i = 0; i <= n; i++) hay[i] = (char)to_lower((unsigned char)l[i]);
        for (usize i = 0; ; i++) {
            needle[i] = (char)to_lower((unsigned char)g->pat[i]);
            if (!g->pat[i]) break;
        }
        hit = strstr(hay, needle) != NULL;
        free(hay); free(needle);
    } else {
        hit = strstr(l, g->pat) != NULL;
    }
    if (g->invert) hit = !hit;
    if (!hit) return;
    g->matches++;
    if (g->count_only) return;
    if (g->number) { pad_num(STDOUT_FILENO, (long)g->lineno, 1, 0); out_char(STDOUT_FILENO, ':'); }
    emit(STDOUT_FILENO, l, n);
    out_char(STDOUT_FILENO, '\n');
}

static int cmd_grep(int argc, char **argv)
{
    grep_ctx g = {0};
    const char *path = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'i') g.icase = 1;
                else if (*p == 'v') g.invert = 1;
                else if (*p == 'n') g.number = 1;
                else if (*p == 'c') g.count_only = 1;
                else { err("unknown option -%c", *p); return 2; }
            }
        } else break;
    }
    if (i >= argc) { err("missing mode"); return 2; }
    g.pat = argv[i++];
    if (i < argc) path = argv[i];

    long fd = STDIN_FILENO;
    int opened = 0;
    if (path && strcmp(path, "-")) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { err("'%s': not found", path); return 2; }
        opened = 1;
    }
    g.lineno = 0; g.matches = 0;
    for_each_line((int)fd, grep_line, &g);
    if (opened) fs_close((int)fd);
    if (g.count_only) { pad_num(STDOUT_FILENO, (long)g.matches, 1, 0); out_char(STDOUT_FILENO, '\n'); }
    return g.matches ? 0 : 1;      /* 和 grep 一致：无匹配 = 退出码 1 */
}

/* --- sort --- */
typedef struct { char **v; int n, cap; } sort_ctx;
static void sort_line(const char *l, usize n, void *c)
{
    sort_ctx *s = c;
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 64;
        char **nv = realloc(s->v, sizeof(char *) * (usize)nc);
        if (!nv) return;
        s->v = nv; s->cap = nc;
    }
    s->v[s->n++] = strdup(l);
    (void)n;
}

static int sort_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int cmd_sort(int argc, char **argv)
{
    int rev = 0, uniq = 0, numeric = 0;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'r') rev = 1;
                else if (*p == 'u') uniq = 1;
                else if (*p == 'n') numeric = 1;
                else { err("unknown option -%c", *p); return 2; }
            }
        } else path = argv[i];
    }
    long fd = STDIN_FILENO;
    int opened = 0;
    if (path && strcmp(path, "-")) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { err("'%s': not found", path); return 2; }
        opened = 1;
    }
    sort_ctx s = {0};
    for_each_line((int)fd, sort_line, &s);
    if (opened) fs_close((int)fd);

    /* 冒泡/插入排序即可：内存文件系统里的行数不会大到需要快排。
     * 但既然 stdlib 没有 qsort，这里就是唯一的选择 —— 用户态运行库
     * 刻意只提供最小集合，加 qsort 意味着加一整套泛型比较样板。 */
    (void)sort_cmp;
    for (int i = 1; i < s.n; i++) {
        char *key = s.v[i];
        int j = i - 1;
        int c;
        while (j >= 0) {
            if (numeric) {
                long a = atol(key), b = atol(s.v[j]);
                c = (a < b);
            } else {
                c = (strcmp(key, s.v[j]) < 0);
            }
            if (rev) c = !c;
            if (!c) break;
            s.v[j + 1] = s.v[j];
            j--;
        }
        s.v[j + 1] = key;
    }
    for (int i = 0; i < s.n; i++) {
        if (uniq && i > 0 && !strcmp(s.v[i], s.v[i - 1])) continue;
        out_line(STDOUT_FILENO, s.v[i]);
    }
    for (int i = 0; i < s.n; i++) free(s.v[i]);
    free(s.v);
    return 0;
}

/* --- uniq --- */
static int cmd_uniq(int argc, char **argv)
{
    int count = 0, only_dup = 0, only_uniq = 0;
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'c') count = 1;
                else if (*p == 'd') only_dup = 1;
                else if (*p == 'u') only_uniq = 1;
                else { err("unknown option -%c", *p); return 2; }
            }
        } else path = argv[i];
    }
    long fd = STDIN_FILENO;
    int opened = 0;
    if (path && strcmp(path, "-")) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { err("'%s': not found", path); return 2; }
        opened = 1;
    }
    /* uniq 只需要"上一个"——不必把整个输入读进内存 */
    char prev[LINE_MAX]; prev[0] = 0;
    int have_prev = 0;
    int run = 0;
    char buf[1024];
    char line[LINE_MAX]; usize ll = 0;
    int done = 0;
    while (!done) {
        long n = fs_read((int)fd, buf, sizeof(buf));
        if (n <= 0) done = 1;
        for (long i = 0; i < (done ? 0 : n); i++) {
            if (buf[i] == '\n') {
                line[ll] = 0;
                if (have_prev && !strcmp(prev, line)) run++;
                else {
                    if (have_prev) {
                        int show = 1;
                        if (only_dup && run < 2) show = 0;
                        if (only_uniq && run > 1) show = 0;
                        if (show) {
                            if (count) { pad_num(STDOUT_FILENO, run, 7, 0); out_char(STDOUT_FILENO, ' '); }
                            out_line(STDOUT_FILENO, prev);
                        }
                    }
                    strlcpy(prev, line, sizeof(prev));
                    have_prev = 1;
                    run = 1;
                }
                ll = 0;
            } else if (ll + 1 < sizeof(line)) line[ll++] = buf[i];
        }
    }
    if (have_prev) {
        int show = 1;
        if (only_dup && run < 2) show = 0;
        if (only_uniq && run > 1) show = 0;
        if (show) {
            if (count) { pad_num(STDOUT_FILENO, run, 7, 0); out_char(STDOUT_FILENO, ' '); }
            out_line(STDOUT_FILENO, prev);
        }
    }
    if (opened) fs_close((int)fd);
    return 0;
}

/* --- cut --- */
static int cmd_cut(int argc, char **argv)
{
    char delim = '\t';
    char ranges[128] = {0};     /* 形如 "1,3-5" */
    const char *path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) { delim = argv[++i][0]; }
        else if (argv[i][0] == '-' && argv[i][1] == 'd' && argv[i][2]) { delim = argv[i][2]; }
        else if (!strcmp(argv[i], "-f") && i + 1 < argc) { strlcpy(ranges, argv[++i], sizeof(ranges)); }
        else if (argv[i][0] == '-' && argv[i][1] == 'f') { strlcpy(ranges, argv[i] + 2, sizeof(ranges)); }
        else path = argv[i];
    }
    if (!ranges[0]) { err("Usage: cut -d<delim> -f<fields> [file]"); return 2; }

    long fd = STDIN_FILENO;
    int opened = 0;
    if (path && strcmp(path, "-")) {
        fd = fs_open(path, O_RDONLY);
        if (fd < 0) { err("'%s': not found", path); return 2; }
        opened = 1;
    }
    char buf[1024];
    char line[LINE_MAX]; usize ll = 0;
    int done = 0;
    while (!done) {
        long n = fs_read((int)fd, buf, sizeof(buf));
        if (n <= 0) done = 1;
        for (long i = 0; i < (done ? 0 : n); i++) {
            if (buf[i] == '\n') {
                line[ll] = 0;
                /* 逐字段判断是否在 ranges 里 —— 直接把字段拼成输出，
                 * 保留原始顺序而不是按 ranges 顺序，和 cut 一致 */
                int f = 1, first = 1;
                const char *p = line;
                char fld[LINE_MAX];
                for (;;) {
                    const char *e = strchr(p, delim);
                    usize fl = e ? (usize)(e - p) : strlen(p);
                    if (fl >= sizeof(fld)) fl = sizeof(fld) - 1;
                    memcpy(fld, p, fl); fld[fl] = 0;
                    if (in_ranges(ranges, f)) {
                        if (!first) out_char(STDOUT_FILENO, delim);
                        emit(STDOUT_FILENO, fld, fl);
                        first = 0;
                    }
                    f++;
                    if (!e) break;
                    p = e + 1;
                }
                out_char(STDOUT_FILENO, '\n');
                ll = 0;
            } else if (ll + 1 < sizeof(line)) line[ll++] = buf[i];
        }
    }
    if (opened) fs_close((int)fd);
    return 0;
}

/* --- tr --- */
static int cmd_tr(int argc, char **argv)
{
    if (argc < 3) { err("Usage: tr <set1> <set2>"); return 2; }
    const char *a = argv[argc - 2], *b = argv[argc - 1];
    int del = (argc > 3 && !strcmp(argv[1], "-d"));
    usize bl = strlen(b);
    char buf[1024];
    for (;;) {
        long n = fs_read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            const char *pos = strchr(a, buf[i]);
            if (pos) {
                if (del) continue;
                usize idx = (usize)(pos - a);
                /* 集合2 比集合1 短时，用集合2 最后一个字符补足（POSIX 行为） */
                out_char(STDOUT_FILENO, bl ? b[idx < bl ? idx : bl - 1] : buf[i]);
            } else {
                out_char(STDOUT_FILENO, buf[i]);
            }
        }
    }
    return 0;
}

static int cmd_yes(int argc, char **argv)
{
    const char *s = (argc > 1) ? argv[1] : "y";
    usize l = strlen(s);
    for (;;) {
        emit(STDOUT_FILENO, s, l);
        out_char(STDOUT_FILENO, '\n');
    }
}

/* ---------------------------------------------------------------- kill
 * 这个工具的存在本身说明内核里已经有信号了 —— build_reyai.py 里原先
 * 明确写着"kill / chmod / ln 有意不提供"，理由是"写出来只能靠假装成功"。
 * 现在前提变了，它才名正言顺。
 *
 * 用法刻意贴近 POSIX 的两种常见写法：
 *     kill 1234            -> SIGTERM
 *     kill -9 1234         -> SIGKILL
 *     kill -s KILL 1234    -> 同上
 *     kill -l              -> 列信号名
 */
static const struct { const char *name; int num; } SIGTBL[] = {
    {"HUP", 1}, {"INT", 2}, {"QUIT", 3}, {"KILL", 9}, {"USR1", 10},
    {"SEGV", 11}, {"USR2", 12}, {"PIPE", 13}, {"ALRM", 14}, {"TERM", 15},
    {"CHLD", 17}, {NULL, 0},
};

static int sig_by_name(const char *s)
{
    /* 允许 "SIGINT" 和 "INT" 两种写法 */
    if (strncmp(s, "SIG", 3) == 0) s += 3;
    for (int i = 0; SIGTBL[i].name; i++)
        if (strcmp(SIGTBL[i].name, s) == 0) return SIGTBL[i].num;
    return -1;
}

static int parse_sig(const char *s)
{
    if (is_digit((u8)s[0])) return atol(s);
    return sig_by_name(s);
}

static int cmd_kill(int argc, char **argv)
{
    int sig = SIGTERM;
    int i = 1;

    if (i < argc && strcmp(argv[i], "-l") == 0) {
        for (int k = 0; SIGTBL[k].name; k++) {
            printf("%2d) SIG%-6s", SIGTBL[k].num, SIGTBL[k].name);
            if ((k % 4) == 3) out_char(STDOUT_FILENO, '\n');
        }
        out_char(STDOUT_FILENO, '\n');
        return 0;
    }
    if (i < argc && strcmp(argv[i], "-s") == 0) {
        if (i + 1 >= argc) { err("-s needs a signal argument"); return 2; }
        sig = parse_sig(argv[i + 1]);
        i += 2;
    } else if (i < argc && argv[i][0] == '-' && argv[i][1]) {
        sig = parse_sig(argv[i] + 1);
        i++;
    }
    if (sig < 0) { err("unrecognized signal"); return 2; }
    if (i >= argc) { err("Usage: kill [-s signal|-signal] <pid>..."); return 2; }

    int rc = 0;
    for (; i < argc; i++) {
        long pid = atol(argv[i]);
        if (pid <= 0) { err("invalid pid %s", argv[i]); rc = 1; continue; }
        long r = sys_kill((u32)pid, sig);
        if (r < 0) {
            /* 把内核的 errno 翻译成人能看懂的话 —— "No such process" 是
             * kill 最常见也最容易被误认为"信号没生效"的失败。 */
            err("%ld: %s", pid,
                r == -3 ? "no such process"
                        : r == -1 ? "operation not permitted" : "failed");
            rc = 1;
        }
    }
    return rc;
}

static int cmd_seq(int argc, char **argv)
{
    if (argc < 2) { err("Usage: seq [first] last [step]"); return 2; }
    long first = 1, last = 0, step = 1;
    if (argc == 2)      last = atol(argv[1]);
    else if (argc == 3) { first = atol(argv[1]); last = atol(argv[2]); }
    else                { first = atol(argv[1]); step = atol(argv[2]); last = atol(argv[3]); }
    if (step == 0) { err("step cannot be 0"); return 2; }
    if (step > 0) for (long i = first; i <= last; i += step) printf("%d\n", (int)i);
    else          for (long i = first; i >= last; i += step) printf("%d\n", (int)i);
    return 0;
}

/* ============================================================ 文件操作 */

static int cmd_cp(int argc, char **argv)
{
    if (argc < 3) { err("Usage: cp <src> <dst>"); return 2; }
    const char *src = argv[argc - 2], *dst = argv[argc - 1];
    if (fs_isdir(src)) { err("copying directories is not supported yet (%s)", src); return 2; }
    if (!fs_exists(src)) { err("'%s': not found", src); return 2; }
    char realdst[PATH_MAX];
    if (fs_isdir(dst)) {
        const char *b = path_base(src);
        snprintf(realdst, sizeof(realdst), "%s/%s", dst, b);
    } else strlcpy(realdst, dst, sizeof(realdst));
    if (fs_copy_file(src, realdst) < 0) { err("failed to copy to '%s'", realdst); return 2; }
    return 0;
}

static int cmd_mv(int argc, char **argv)
{
    if (argc < 3) { err("Usage: mv <src> <dst>"); return 2; }
    const char *src = argv[argc - 2], *dst = argv[argc - 1];
    if (!fs_exists(src)) { err("'%s': not found", src); return 2; }
    char realdst[PATH_MAX];
    if (fs_isdir(dst)) {
        const char *b = path_base(src);
        snprintf(realdst, sizeof(realdst), "%s/%s", dst, b);
    } else strlcpy(realdst, dst, sizeof(realdst));
    if (fs_copy_file(src, realdst) < 0) { err("failed to copy to '%s'", realdst); return 2; }
    if (fs_remove_r(src) < 0) { err("failed to remove source '%s'", src); return 2; }
    return 0;
}

static int cmd_rm(int argc, char **argv)
{
    int recursive = 0, force = 0;
    const char *paths[64];
    int np = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'r' || *p == 'R') recursive = 1;
                else if (*p == 'f') force = 1;
                else { err("unknown option -%c", *p); return 2; }
            }
        } else if (np < 64) paths[np++] = argv[i];
    }
    if (!np) { err("missing operand"); return 2; }
    int rc = 0;
    for (int i = 0; i < np; i++) {
        if (!fs_exists(paths[i])) {
            if (!force) { err("'%s': not found", paths[i]); rc = 1; }
            continue;
        }
        if (fs_isdir(paths[i])) {
            if (!recursive) { err("'%s' is a directory, -r is required", paths[i]); rc = 1; continue; }
            if (fs_remove_r(paths[i]) < 0) { err("failed to remove directory '%s'", paths[i]); rc = 1; }
        } else {
            if (sys_unlink(paths[i], 0) < 0) { err("failed to remove '%s'", paths[i]); rc = 1; }
        }
    }
    return rc;
}

static int cmd_mkdir(int argc, char **argv)
{
    int parents = 0;
    int i = 1;
    if (i < argc && argv[i][0] == '-') {
        for (const char *p = argv[i] + 1; *p; p++)
            if (*p == 'p') parents = 1;
        i++;
    }
    if (i >= argc) { err("Usage: mkdir [-p] <dir>..."); return 2; }
    int rc = 0;
    for (; i < argc; i++) {
        if (parents) { if (fs_mkdir_p(argv[i]) < 0) { err("cannot create %s", argv[i]); rc = 1; } }
        else if (sys_mkdir(argv[i]) < 0) { err("cannot create %s", argv[i]); rc = 1; }
    }
    return rc;
}

static int cmd_rmdir(int argc, char **argv)
{
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (!fs_isdir(argv[i])) { err("'%s': not a directory", argv[i]); rc = 1; continue; }
        if (sys_unlink(argv[i], 1) < 0) { err("directory '%s' is not empty or cannot be removed", argv[i]); rc = 1; }
    }
    return rc;
}

static int cmd_touch(int argc, char **argv)
{
    int rc = 0;
    for (int i = 1; i < argc; i++)
        if (fs_touch(argv[i]) < 0) { err("cannot create %s", argv[i]); rc = 1; }
    return rc;
}

/* ============================================================ 信息类 */

static int cmd_pwd(int argc, char **argv)
{
    (void)argc; (void)argv;
    out_line(STDOUT_FILENO, fs_getcwd());
    return 0;
}

static int cmd_hostname(int argc, char **argv)
{
    if (argc > 1) {
        /* 没有 sethostname 系统调用，也没有可持久化的 /etc —— 改了活不过
         * 一个进程。所以这里明确拒绝，而不是假装改成功。 */
        err("this system cannot change the hostname (no persistent storage)");
        return 1;
    }
    out_line(STDOUT_FILENO, g_hostname ? g_hostname : REYAI_HOSTNAME);
    return 0;
}

static int cmd_uname(int argc, char **argv)
{
    int all = 0;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '-' && strchr(argv[i], 'a')) all = 1;
    reynux_info info;
    memset(&info, 0, sizeof(info));
    sys_getinfo(&info);
    if (all) {
        printf("%s %s%s %s x86_64\n", REYAI_OS_NAME, REYAI_VERSION,
               REYAI_EDITION, (g_hostname ? g_hostname : REYAI_HOSTNAME));
        printf("kernel %s / %d CPUs / %llu MiB memory\n", REYAI_KERNEL,
               (int)info.ncpus, (unsigned long long)(info.mem_total >> 20));
    } else {
        printf("%s %s%s\n", REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION);
    }
    return 0;
}

static int cmd_whoami(int argc, char **argv)
{
    (void)argc; (void)argv;
    out_line(STDOUT_FILENO, g_user ? g_user : "root");
    return 0;
}

static int cmd_id(int argc, char **argv)
{
    (void)argc; (void)argv;
    acct a;
    int uid = g_uid, gid = g_uid;
    if (acct_by_uid(g_uid, &a)) gid = a.gid;
    printf("uid=%d(%s) gid=%d(%s) groups=%d(%s)\n", uid,
           g_user ? g_user : "?", gid, g_user ? g_user : "?", gid,
           g_user ? g_user : "?");
    return 0;
}

static int cmd_date(int argc, char **argv)
{
    u64 t = (u64)sys_rtc();
    if (t == 0) {
        /* RTC 读不出来时**不编造一个日期**。报"不可用"比报一个假时间好，
         * 后者会让 `date` 的输出被写进日志、被当成真的。 */
        err("cannot read the hardware clock (RTC unavailable)");
        return 1;
    }
    /* 纪元秒 → 民用历（days_from_civil 的逆运算，Howard Hinnant 的
     * civil_from_days），全程整数，无闰年特判。 */
    long days = (long)(t / 86400);
    long rem  = (long)(t % 86400);
    long z = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = yoe + era * 400;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    long d = doy - (153 * mp + 2) / 5 + 1;
    long m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);

    int hh = (int)(rem / 3600), mm = (int)((rem % 3600) / 60), ss = (int)(rem % 60);
    static const char *wd[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    long wday = ((days % 7) + 11) % 7;   /* 1970-01-01 是星期四 */
    printf("%04d-%02d-%02d %02d:%02d:%02d UTC %s\n",
           (int)y, (int)m, (int)d, hh, mm, ss, wd[wday]);
    return 0;
}

static int cmd_sleep(int argc, char **argv)
{
    if (argc < 2) { err("Usage: sleep <seconds>"); return 2; }
    long s = atol(argv[1]);
    if (s > 0) sleep_ms((u64)s * 1000);
    return 0;
}

static int cmd_clear(int argc, char **argv)
{
    (void)argc; (void)argv;
    /* VGA 文本控制台本身不认 ANSI，但内核 console.c 里有一个小的 CSI 解析器
     * （见那里的注释）—— 用户态照 Unix 惯例发转义序列，由内核翻译。 */
    emit(STDOUT_FILENO, "\x1b[2J\x1b[H", 7);
    return 0;
}

static int cmd_free(int argc, char **argv)
{
    (void)argc; (void)argv;
    reynux_info info;
    memset(&info, 0, sizeof(info));
    sys_getinfo(&info);
    u64 total = info.mem_total, freeb = info.mem_free, used = total - freeb;
    printf("                total         used         free\n");
    printf("memory:  %12llu %12llu %12llu  (bytes)\n",
           (unsigned long long)total, (unsigned long long)used,
           (unsigned long long)freeb);
    printf("       %10llu MiB %10llu MiB %10llu MiB\n",
           (unsigned long long)(total >> 20), (unsigned long long)(used >> 20),
           (unsigned long long)(freeb >> 20));
    /* 批5：内核堆明细（slab 活对象 / kmap 大块）。零值 = 内核未提供该字段。 */
    printf("kernel:  slab %llu KiB (%llu objs, %u pages)   kmap %llu KiB\n",
           (unsigned long long)(info.heap_used >> 10),
           (unsigned long long)info.slab_objs, info.slab_pages,
           (unsigned long long)(info.kmap_used >> 10));
    printf("processors: %d\n", (int)info.ncpus);
    return 0;
}

/* 批5：内存记账总览。数值口径全部诚实标注 ——
 * MemUsed = total-free（含内核一切占用）；ProcRSS 只计本进程 present PTE。 */
static int cmd_meminfo(int argc, char **argv)
{
    (void)argc; (void)argv;
    reynux_info info;
    memset(&info, 0, sizeof(info));
    sys_getinfo(&info);
    printf("MemTotal:   %10llu kB\n", (unsigned long long)(info.mem_total >> 10));
    printf("MemFree:    %10llu kB\n", (unsigned long long)(info.mem_free >> 10));
    printf("MemUsed:    %10llu kB\n",
           (unsigned long long)((info.mem_total - info.mem_free) >> 10));
    printf("SlabUsed:   %10llu kB   (%llu objs, %u pages)\n",
           (unsigned long long)(info.heap_used >> 10),
           (unsigned long long)info.slab_objs, info.slab_pages);
    printf("KmapUsed:   %10llu kB   (%llu pages)\n",
           (unsigned long long)(info.kmap_used >> 10),
           (unsigned long long)(info.kmap_used >> 12));
    printf("ProcRSS:    %10llu kB   (%u pages, this process)\n",
           (unsigned long long)((u64)info.proc_rss_pages * 4),
           info.proc_rss_pages);
    return 0;
}

/* 批11：内核/用户态隔离自检。把内核地址、近 NULL 地址当用户指针喂给
 * 一批 syscall，期望每一个都**在拷贝前被拒绝**（EFAULT = -14），而不是
 * 内核替我们解引用（老内核会读内核内存甚至 #PF panic）。
 * 这是"用户指针全面校验"的实证：跑通过 = 拒绝路径真实可达。 */
static int cmd_sectest(int argc, char **argv)
{
    (void)argc; (void)argv;
    /* 内核映像区的高半区地址（用户态绝不该有自己的映射） */
    char  *kva    = (char *)0xFFFFFFFF80000000ULL;
    void  *kvap   = (void *)0xFFFFFFFF80000000ULL;
    char  *near0  = (char *)4;          /* 非零但无映射 */
    const long EFAULT = -14;            /* REYNUX_EFAULT（reynux/syscall.h） */
    int pass = 0, total = 0;
    struct { const char *name; long rc; int want; } t[8];

    t[total].name = "open(kva)";    t[total].rc = sys_open(kva, 0);
    t[total++].want = (int)EFAULT;
    t[total].name = "open(near0)";  t[total].rc = sys_open(near0, 0);
    t[total++].want = (int)EFAULT;
    t[total].name = "write(kva)";   t[total].rc = sys_write(1, kvap, 16);
    t[total++].want = (int)EFAULT;
    t[total].name = "getcwd(kva)";  t[total].rc = sys_getcwd(kva, 100);
    t[total++].want = (int)EFAULT;
    t[total].name = "mkdir(kva)";   t[total].rc = sys_mkdir(kva);
    t[total++].want = (int)EFAULT;
    t[total].name = "chdir(kva)";   t[total].rc = sys_chdir(kva);
    t[total++].want = (int)EFAULT;
    t[total].name = "statx(kva)";   t[total].rc = sys_statx(kva, 0, 0, 0, 0);
    t[total++].want = (int)EFAULT;
    /* fb_blit：fb 未激活时内核先返回 ENODEV，校验轮不到 —— 诚实记 SKIP */
    long fbrc = sys_fb_blit(0, 0, 4, 4, (const u32 *)kvap);
    if (fbrc == -19) {              /* ENODEV：文本模式无 fb */
        printf("sectest: fb_blit(kva) SKIP (no fb)\n");
    } else {
        t[total].name = "fb_blit(kva)"; t[total].rc = fbrc;
        t[total++].want = (int)EFAULT;
    }

    for (int i = 0; i < total; i++) {
        int ok = (t[i].rc == t[i].want);
        printf("sectest: %-13s rc=%ld  %s\n", t[i].name, t[i].rc,
               ok ? "ok (EFAULT)" : "FAIL (expected EFAULT)");
        if (ok) pass++;
    }
    printf("sectest: %d/%d pass%s\n", pass, total,
           pass == total ? "" : "  <- ISOLATION HOLE");
    return pass == total ? 0 : 1;
}

static int cmd_df(int argc, char **argv)
{
    (void)argc; (void)argv;
    reynux_info info;
    memset(&info, 0, sizeof(info));
    sys_getinfo(&info);
    /* 这里必须把话说清楚：ReyaiOS 的文件系统是 ramfs（内存），
     * / 的"容量"就是物理内存。把它显示得像一块磁盘是撒谎，所以表头
     * 直接写明"基于内存"。 */
    printf("Filesystem      total      used      free  Mount point  Notes\n");
    printf("ramfs      %10llu %9llu %9llu  /        memory-backed, rebuilt on reboot\n",
           (unsigned long long)(info.mem_total >> 10),
           (unsigned long long)((info.mem_total - info.mem_free) >> 10),
           (unsigned long long)(info.mem_free >> 10));
    printf("(units: KiB)\n");
    return 0;
}

static int cmd_ps(int argc, char **argv)
{
    (void)argc; (void)argv;
    static reynux_proc procs[REYNUX_PROC_MAX];
    long n = sys_proclist(procs, REYNUX_PROC_MAX);
    if (n < 0) { err("cannot get the process list"); return 1; }
    printf("  PID  PPID  THR  RSS(K)  STATE   COMMAND\n");
    for (long i = 0; i < n; i++) {
        const char *st = "?";
        switch (procs[i].state) {
        case REYNUX_PROC_RUNNING:  st = "run"; break;
        case REYNUX_PROC_SLEEPING: st = "wait"; break;
        case REYNUX_PROC_ZOMBIE:   st = "zombie"; break;
        default: break;
        }
        printf("%5d %5d %5d %6u %s  %s\n", (int)procs[i].pid, (int)procs[i].ppid,
               (int)procs[i].nthreads, procs[i].rss_pages * 4, st, procs[i].comm);
    }
    printf("%d processes\n", (int)n);
    return 0;
}

static int cmd_uptime(int argc, char **argv)
{
    (void)argc; (void)argv;
    reynux_info info;
    memset(&info, 0, sizeof(info));
    sys_getinfo(&info);
    u64 sec = info.uptime_ns / 1000000000ULL;
    printf("up %llu days %02llu:%02llu:%02llu, %d CPUs\n",
           (unsigned long long)(sec / 86400),
           (unsigned long long)((sec % 86400) / 3600),
           (unsigned long long)((sec % 3600) / 60),
           (unsigned long long)(sec % 60), (int)info.ncpus);
    return 0;
}

static int cmd_env(int argc, char **argv)
{
    /* 内核不给程序传环境（exec 只传 argv），所以这里列出的是"从 /etc 读出来
     * 的"环境，而不是继承来的。这点必须诚实：它不是 Unix 语义的 env。 */
    (void)argc; (void)argv;
    printf("PATH=/bin:/usr/bin\n");
    printf("HOME=%s\n", g_home ? g_home : "/root");
    printf("USER=%s\n", g_user ? g_user : "root");
    printf("SHELL=/bin/sh\n");
    printf("HOSTNAME=%s\n", g_hostname ? g_hostname : REYAI_HOSTNAME);
    printf("OS=%s\n", REYAI_OS_NAME);
    printf("OS_VERSION=%s%s\n", REYAI_VERSION, REYAI_EDITION);
    return 0;
}

/* /bin/.cmdlist：生成命令的名单（它们不占 /bin dirent —— 1000 份 ELF
 * 复制会撑爆 initrd —— 而是由 sh 回退执行 /bin/.cu）。缓存一次。
 * cmd_which 在前面就要用，这里前向声明。 */
static int which_in_cmdlist(const char *name);

static int cmd_which(int argc, char **argv)
{
    if (argc < 2) { err("Usage: which <command>"); return 2; }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "/bin/%s", argv[i]);
        if (fs_isfile(full)) { out_line(STDOUT_FILENO, full); continue; }
        snprintf(full, sizeof(full), "/usr/bin/%s", argv[i]);
        if (fs_isfile(full)) { out_line(STDOUT_FILENO, full); continue; }
        if (which_in_cmdlist(argv[i])) {
            /* 生成命令没有独立 /bin dirent，真实执行体就是 /bin/.cu */
            out_line(STDOUT_FILENO, "/bin/.cu");
            continue;
        }
        err("%s not found", argv[i]);
        rc = 1;
    }
    return rc;
}

static int cmd_basename(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        out_line(STDOUT_FILENO, path_base(argv[i]));
    return 0;
}

static int cmd_dirname(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        char d[PATH_MAX];
        path_dir(d, sizeof(d), argv[i]);
        out_line(STDOUT_FILENO, d);
    }
    return 0;
}

static int cmd_stat(int argc, char **argv)
{
    if (argc < 2) { err("Usage: stat <file>..."); return 2; }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        const char *p = argv[i];
        u64 size = 0; int type = 0;
        if (sys_fstat(p, &size, &type) < 0) { err("'%s': not found", p); rc = 1; continue; }
        printf("  file: %s\n", p);
        printf("  type: %s\n", vn_type_name(type));
        printf("  size: %llu bytes\n", (unsigned long long)size);
        printf("  mode: (ramfs does not store permission bits)\n");
        if (type == VN_DIR) {
            fs_entry *e = NULL; int n = 0;
            if (fs_list(p, &e, &n) == 0) { printf("  entries: %d\n", n); free(e); }
        }
    }
    return rc;
}

/* --- tree --- */
static void tree_walk(const char *path, const char *prefix, int depth,
                      int *ndirs, int *nfiles)
{
    if (depth > 12) return;
    fs_entry *ents = NULL; int n = 0;
    if (fs_list(path, &ents, &n) < 0) return;
    int shown = 0;
    for (int i = 0; i < n; i++) if (ents[i].name[0] != '.') shown++;
    int seen = 0;
    for (int i = 0; i < n; i++) {
        fs_entry *e = &ents[i];
        if (e->name[0] == '.') continue;
        int last = (++seen == shown);
        emit(STDOUT_FILENO, prefix, strlen(prefix));
        emit(STDOUT_FILENO, last ? "`-- " : "|-- ", 4);
        emit(STDOUT_FILENO, e->name, strlen(e->name));
        out_char(STDOUT_FILENO, '\n');
        if (e->type == VN_DIR) {
            (*ndirs)++;
            char sub[PATH_MAX];
            char np[PATH_MAX];
            snprintf(sub, sizeof(sub), "%s%s", path, !strcmp(path, "/") ? "" : "/");
            strcat0(sub, e->name, sizeof(sub));
            snprintf(np, sizeof(np), "%s%s", prefix, last ? "    " : "|   ");
            tree_walk(sub, np, depth + 1, ndirs, nfiles);
        } else (*nfiles)++;
    }
    free(ents);
}

static int cmd_tree(int argc, char **argv)
{
    const char *root = ".";
    for (int i = 1; i < argc; i++) if (argv[i][0] != '-') { root = argv[i]; break; }
    if (!fs_isdir(root)) { err("'%s': not a directory", root); return 1; }
    out_line(STDOUT_FILENO, root);
    int nd = 0, nf = 0;
    tree_walk(root, "", 0, &nd, &nf);
    printf("\n%d directories, %d files\n", nd, nf);
    return 0;
}

/* --- hexdump --- */
static int cmd_hexdump(int argc, char **argv)
{
    int path_i = 1;
    if (argc > 1 && !strcmp(argv[1], "-C")) path_i = 2;
    long fd = STDIN_FILENO;
    int opened = 0;
    if (path_i < argc) {
        fd = fs_open(argv[path_i], O_RDONLY);
        if (fd < 0) { err("'%s': not found", argv[path_i]); return 1; }
        opened = 1;
    }
    u8 buf[16];
    u64 off = 0;
    for (;;) {
        long n = fs_read((int)fd, buf, 16);
        if (n <= 0) break;
        printf("%08x  ", (unsigned)off);
        for (long i = 0; i < 16; i++) {
            if (i < n) printf("%02x ", buf[i]);
            else emit(STDOUT_FILENO, "   ", 3);
            if (i == 7) out_char(STDOUT_FILENO, ' ');
        }
        out_char(STDOUT_FILENO, ' ');
        for (long i = 0; i < n; i++)
            out_char(STDOUT_FILENO, (buf[i] >= 32 && buf[i] < 127) ? (char)buf[i] : '.');
        out_char(STDOUT_FILENO, '\n');
        off += (u64)n;
    }
    if (opened) fs_close((int)fd);
    return 0;
}

static int cmd_true(int argc, char **argv)  { (void)argc; (void)argv; return 0; }
static int cmd_false(int argc, char **argv) { (void)argc; (void)argv; return 1; }

/* ============================================================ 网络命令
 * 内核里一整条网络栈（e1000/rtl8139、ARP/IPv4/ICMP/UDP/TCP、DHCP）早就
 * 有了，开机自检也会自己跑 DHCP —— 这里把结果暴露给用户：netinfo 看接口
 * 与统计，ping 发真 ICMP echo（走 SYS_PING，不是 UDP 假 ping）。
 * 全整数：rtt 纳秒 → ms 打印时手动摆出一位小数，不碰 x87。 */

/* ip4_t 是网线字节序，内存表示恰好是 a.b.c.d 四个字节（net.h 文件头
 * 注释的原话），所以直接按字节取就是可读形式 —— 不要 bswap，一 swap 就
 * 是"ping 不通但抓包看着正常"那类字节序事故。 */
static void ip_show(u32 ip, char *out)
{
    const u8 *b = (const u8 *)&ip;
    snprintf(out, 16, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static const char *dhcp_name(int s)
{
    switch (s) {
    case 3:  return "bound";
    case 2:  return "requesting";
    case 1:  return "discovering";
    default: return "off";
    }
}

static int cmd_netinfo(int argc, char **argv)
{
    (void)argc; (void)argv;
    reynux_netstat st;
    if (sys_netinfo(&st) < 0) { err("netinfo: unavailable"); return 1; }

    int shown = 0;
    for (u32 i = 0; ; i++) {
        reynux_netif n;
        if (sys_netif((int)i, &n) < 0) break;
        shown++;
        printf("%s  %s\n", n.name,
               n.link_up ? "link-up" : "link-down");
        char ip[16], gw[16], dns[16];
        ip_show(n.ip, ip); ip_show(n.gw, gw); ip_show(n.dns, dns);
        printf("  ip %s  mask %u.%u.%u.%u\n", ip,
               (n.mask >> 0) & 0xff, (n.mask >> 8) & 0xff,
               (n.mask >> 16) & 0xff, (n.mask >> 24) & 0xff);
        /* ip/mask 都是网线字节序的 ip4_t，最低字节就是第一段（IP4 宏把 a
         * 放最低位，x86 小端下内存表示恰好也是 a.b.c.d）—— 两条路都通。 */
        printf("  gw %s  dns %s\n", gw, dns);
        printf("  mac %02x:%02x:%02x:%02x:%02x:%02x\n",
               n.mac[0], n.mac[1], n.mac[2], n.mac[3], n.mac[4], n.mac[5]);
        printf("  rx %llu pkt / %llu B   tx %llu pkt / %llu B\n",
               (unsigned long long)n.rx_packets, (unsigned long long)n.rx_bytes,
               (unsigned long long)n.tx_packets, (unsigned long long)n.tx_bytes);
        printf("  drop %llu   txerr %llu\n",
               (unsigned long long)n.rx_dropped, (unsigned long long)n.tx_errors);
    }
    if (!shown) { out_line(STDOUT_FILENO, "no network interface\n"); return 1; }
    printf("arp %u hit / %u miss   ip %u rx / %u tx (bad %u)   icmp %u rx / %u tx\n",
           st.arp_hits, st.arp_misses, st.ip_rx, st.ip_tx, st.ip_bad,
           st.icmp_rx, st.icmp_tx);
    printf("tcp %u rx / %u tx (%u retrans)   udp %u rx / %u tx   dhcp=%s\n",
           st.tcp_rx, st.tcp_tx, st.tcp_retrans, st.udp_rx, st.udp_tx,
           dhcp_name(st.dhcp_state));
    return 0;
}

static int cmd_ping(int argc, char **argv)
{
    if (argc < 2) { err("usage: ping <a.b.c.d> [count]"); return 2; }
    /* 只收点分四段 IP。主机名解析需要 DNS 查询，那得另起一组 syscall，
     * 这里不装懂 —— 输入不是 IP 就诚实拒绝，不做"假装解析成功"。 */
    u32 ip = 0;
    const char *s = argv[1];
    int oct = 0;
    for (int part = 0; part < 4; part++) {
        if (!is_digit(s[oct])) { err("'%s' is not an IPv4 address", argv[1]); return 2; }
        u32 v = 0;
        while (is_digit(s[oct])) {
            v = v * 10 + (u32)(s[oct] - '0');
            if (v > 255) { err("'%s' is not an IPv4 address", argv[1]); return 2; }
            oct++;
        }
        ip |= v << (8 * part);
        if (part < 3) {
            if (s[oct] != '.') { err("'%s' is not an IPv4 address", argv[1]); return 2; }
            oct++;
        }
    }
    if (s[oct]) { err("'%s' is not an IPv4 address", argv[1]); return 2; }

    int count = 4;
    if (argc > 2) {
        /* str_to_i64 成功返回 0（批3 的教训已长进这个判断里）；
         * gen_parse_ll 在文件尾 include 的 tools_gen.c 里，这里看不见。 */
        long v;
        if (str_to_i64(argv[2], &v) != 0 || v < 1 || v > 100) {
            err("count must be 1..100"); return 2;
        }
        count = (int)v;
    }

    char ipbuf[16];
    ip_show(ip, ipbuf);
    printf("PING %s: %d packets, 2000 ms timeout each\n", ipbuf, count);
    reynux_addr dst = { ip, 0, 0 };
    int ok = 0;
    for (int i = 0; i < count; i++) {
        long rtt = sys_ping(&dst, (u16)i, 2000000000ULL);
        if (rtt == REYNUX_EHOSTUNREACH)
            printf("seq=%d no ARP (host unreachable)\n", i);
        else if (rtt < 0)
            printf("seq=%d timeout\n", i);
        else {
            ok++;
            printf("seq=%d reply rtt=%llu.%llu ms\n", i,
                   (unsigned long long)(rtt / 1000000ULL),
                   (unsigned long long)((rtt % 1000000ULL) / 100000ULL));
        }
    }
    printf("%d/%d replies from %s\n", ok, count, ipbuf);
    return ok ? 0 : 1;
}

/* ============================================================ 分派表 */

typedef int (*cmd_fn)(int argc, char **argv);
typedef struct { const char *name; cmd_fn fn; const char *usage; } tool;

/* cmd_cmds 要列 tools_gen.c 里的 GEN_TOOLS，定义在 include 之后 */
static int cmd_cmds(int argc, char **argv);

static const tool TOOLS[] = {
    {"cmds",     cmd_cmds,     "cmds [pattern]  list every command"},
    {"ls",       cmd_ls,       "ls [-l] [-a] [path...]"},
    {"cat",      cmd_cat,      "cat [file...]"},
    {"cp",       cmd_cp,       "cp <src> <dst>"},
    {"mv",       cmd_mv,       "mv <src> <dst>"},
    {"rm",       cmd_rm,       "rm [-r] [-f] <path...>"},
    {"mkdir",    cmd_mkdir,    "mkdir [-p] <dir...>"},
    {"rmdir",    cmd_rmdir,    "rmdir <dir...>"},
    {"touch",    cmd_touch,    "touch <file...>"},
    {"head",     cmd_head,     "head [-n N] [file]"},
    {"tail",     cmd_tail,     "tail [-n N] [file]"},
    {"wc",       cmd_wc,       "wc [-l] [-w] [-c] [file]"},
    {"grep",     cmd_grep,     "grep [-i] [-v] [-n] [-c] <pattern> [file]"},
    {"sort",     cmd_sort,     "sort [-r] [-u] [-n] [file]"},
    {"uniq",     cmd_uniq,     "uniq [-c] [-d] [-u] [file]"},
    {"cut",      cmd_cut,      "cut -d<delim> -f<fields> [file]"},
    {"tr",       cmd_tr,       "tr <set1> <set2>"},
    {"echo",     cmd_echo,     "echo [-n] [-e] <text...>"},
    {"yes",      cmd_yes,      "yes [text]"},
    {"kill",     cmd_kill,     "kill [-s signal|-signal] <pid>...  /  kill -l"},
    {"seq",      cmd_seq,      "seq [first] last [step]"},
    {"tee",      cmd_tee,      "tee [-a] <file...>"},
    {"more",     cmd_more,     "more [file]"},
    {"pwd",      cmd_pwd,      "pwd"},
    {"cd",       NULL,         "(shell built-in)"},
    {"uname",    cmd_uname,    "uname [-a]"},
    {"whoami",   cmd_whoami,   "whoami"},
    {"id",       cmd_id,       "id"},
    {"hostname", cmd_hostname, "hostname"},
    {"date",     cmd_date,     "date"},
    {"sleep",    cmd_sleep,    "sleep <seconds>"},
    {"clear",    cmd_clear,    "clear"},
    {"df",       cmd_df,       "df"},
    {"free",     cmd_free,     "free"},
    {"meminfo",  cmd_meminfo,  "meminfo  kernel & process memory accounting"},
    {"sectest",  cmd_sectest,  "sectest  kernel/user isolation self-test (batch11)"},
    {"ps",       cmd_ps,       "ps"},
    {"uptime",   cmd_uptime,   "uptime"},
    {"env",      cmd_env,      "env"},
    {"which",    cmd_which,    "which <command...>"},
    {"basename", cmd_basename, "basename <path...>"},
    {"dirname",  cmd_dirname,  "dirname <path...>"},
    {"stat",     cmd_stat,     "stat <path...>"},
    {"tree",     cmd_tree,     "[path]"},
    {"hexdump",  cmd_hexdump,  "hexdump [-C] [file]"},
    {"true",     cmd_true,     "true"},
    {"false",    cmd_false,    "false"},
    {"netinfo",  cmd_netinfo,  "netinfo  interfaces, addresses, counters"},
    {"ping",     cmd_ping,     "ping <a.b.c.d> [count]  real ICMP echo"},
};

/* 按名调用手写工具（tools_gen.c 的别名转发要用） */
static int cu_call(const char *name, int argc, char **argv)
{
    for (usize i = 0; i < sizeof(TOOLS) / sizeof(TOOLS[0]); i++)
        if (!strcmp(TOOLS[i].name, name) && TOOLS[i].fn)
            return TOOLS[i].fn(argc, argv);
    return 127;
}

/* 生成的命令矩阵（约 1020 条真实实现），含 GEN_TOOLS/GEN_FAMS/gen_run */
#include "tools_gen.c"

/* ---- cmds：列全部命令（手写 + 生成）。「1000+ 命令」可自我验证 ---- */
static void cmds_pad(const char *s, int *col)
{
    out_str(STDOUT_FILENO, s);
    usize l = strlen(s);
    for (usize i = l; i < 16; i++) out_char(STDOUT_FILENO, ' ');
    if (++*col % 5 == 0) out_char(STDOUT_FILENO, '\n');
}

static int cmd_cmds(int argc, char **argv)
{
    const char *pat = argc > 1 ? argv[1] : 0;
    int col = 0;
    long long shown = 0;
    for (usize i = 0; i < sizeof(TOOLS) / sizeof(TOOLS[0]); i++) {
        if (pat && !gen_strstr(TOOLS[i].name, pat)) continue;
        cmds_pad(TOOLS[i].name, &col);
        shown++;
    }
    for (long long i = 0; i < GEN_N; i++) {
        if (pat && !gen_strstr(GEN_TOOLS[i].name, pat)) continue;
        cmds_pad(GEN_TOOLS[i].name, &col);
        shown++;
    }
    if (col % 5) out_char(STDOUT_FILENO, '\n');
    char b[96];
    snprintf(b, sizeof(b), "%lld commands", shown);
    out_line(STDOUT_FILENO, b);
    return 0;
}

/* /bin/.cmdlist：生成命令的名单（它们不占 /bin dirent —— 1000 份 ELF
 * 复制会撑爆 initrd —— 而是由 sh 回退执行 /bin/.cu）。缓存一次。 */
static int which_in_cmdlist(const char *name)
{
    static char *list;
    static int tried;
    if (!tried) {
        tried = 1;
        char *buf = 0; usize n = 0;
        if (slurp_file("/bin/.cmdlist", &buf, &n) == 0) list = buf;
    }
    if (!list) return 0;
    const char *p = list;
    while (*p) {
        const char *e = p;
        while (*e && *e != '\n') e++;
        if ((usize)(e - p) == strlen(name) && !strncmp(p, name, (usize)(e - p)))
            return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}

int main(int argc, char **argv)
{
    g_prog = prog_name();

    for (usize i = 0; i < sizeof(TOOLS) / sizeof(TOOLS[0]); i++) {
        if (!strcmp(TOOLS[i].name, g_prog)) {
            if (!TOOLS[i].fn) {
                err("'%s' must be run directly by the shell (built-in command)", g_prog);
                return 2;
            }
            return TOOLS[i].fn(argc, argv);
        }
    }
    for (long long i = 0; i < GEN_N; i++)
        if (!strcmp(GEN_TOOLS[i].name, g_prog))
            return gen_run(&GEN_TOOLS[i], argc, argv);

    /* 被当成 `cu <工具> ...` 调用（或从没有 argv[0] 的环境里调起来）：
     * 允许显式指名工具，这样调试时不依赖文件名的符号链接。 */
    if (argc >= 2) {
        for (usize i = 0; i < sizeof(TOOLS) / sizeof(TOOLS[0]); i++)
            if (!strcmp(TOOLS[i].name, argv[1]) && TOOLS[i].fn)
                return TOOLS[i].fn(argc - 1, argv + 1);
        for (long long i = 0; i < GEN_N; i++)
            if (!strcmp(GEN_TOOLS[i].name, argv[1]))
                return gen_run(&GEN_TOOLS[i], argc - 1, argv + 1);
    }
    err("unknown tool '%s'", g_prog);
    err("run 'cmds' for the full command list");
    return 127;
}
