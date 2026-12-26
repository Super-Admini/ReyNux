/*
 * ReyaiOS 8.2 — fm：文件管理器（全屏命令行界面）
 *
 * 一个纯命令行的文件资源管理器。渲染靠 ANSI 转义序列，由内核的
 * console.c 翻译成 VGA 文本模式的显存操作（那里有一个小的 CSI 解析器，
 * 因为 VGA 文本模式本身不认识 ANSI）。
 *
 * 关于屏幕尺寸：**写死 80x25**。内核没有提供"查询终端大小"的接口，
 * 而 console.c 驱动的就是 80 列 × 25 行的 VGA 文本模式。去"探测"一个
 * 根本查不到的尺寸，只会得到猜测值；写死等于事实。
 *
 * 关于高亮：内核的 SGR 解析支持前景/背景色（30-37/40-47/90-107）
 * 和亮度（1），**不支持反显（7）**。所以选中行用"蓝底亮白字"
 * 而不是常见的反白 —— 后者会静默失效，表现为"选中了但看不出来"。
 *
 * 键位（h 随时可看）：
 *   ↑↓ 移动   PgUp/PgDn 翻页   Home/End 首尾   Enter 进入/查看
 *   Backspace 上级目录   . 显示/隐藏点文件
 *   v 查看   e 用记事本编辑   n 新建文件   k 新建目录
 *   d 删除（需确认）   r 重命名   c 复制   m 移动
 *   i 属性   R 刷新   g 跳转路径   q 退出
 *   I 安装选中的 .rpkg（软件仓库在 /var/cache/rpkg）—— 见 action_install()
 */
#include "rey.h"

#define SCR_ROWS 25
#define SCR_COLS 80
#define HDR_ROWS 2
#define FTR_ROWS 2
#define LIST_ROWS (SCR_ROWS - HDR_ROWS - FTR_ROWS)   /* 21 行 */

typedef struct {
    fs_entry *ents;
    int n;
} dlist;

static char  g_cwd[PATH_MAX] = "/";
static dlist g_dir;
static int   g_sel = 0;
static int   g_top = 0;
static int   g_show_hidden = 0;
static char  g_msg[SCR_COLS + 1];
static int   g_msg_is_err = 0;

/* ------------------------------------------------------------ 终端原语 */

static void scr_clear(void) { out_str(STDOUT_FILENO, "\x1b[2J\x1b[H"); }
static void goto_rc(int r, int c) { printf("\x1b[%d;%dH", r, c); }
static void clear_row(void) { out_str(STDOUT_FILENO, "\x1b[2K"); }
static void attr_reset(void) { out_str(STDOUT_FILENO, "\x1b[0m"); }
static void attr_sel(void)   { out_str(STDOUT_FILENO, "\x1b[44;97m"); }  /* 蓝底亮白 */
static void attr_dir(void)   { out_str(STDOUT_FILENO, "\x1b[96m"); }     /* 亮青 */
static void attr_exec(void)  { out_str(STDOUT_FILENO, "\x1b[92m"); }     /* 亮绿 */
static void attr_hint(void)  { out_str(STDOUT_FILENO, "\x1b[90m"); }     /* 暗灰 */

/* 写一行内容并用空格补齐到整行宽，避免上一次的残留字符 */
static void row_text(const char *s, int width)
{
    int n = (int)strlen(s);
    if (n > width) n = width;
    out_n(STDOUT_FILENO, s, (usize)n);
    for (int i = n; i < width; i++) out_char(STDOUT_FILENO, ' ');
}

static void set_msg(const char *m, int err)
{
    strlcpy(g_msg, m, sizeof(g_msg));
    g_msg_is_err = err;
}

/* ------------------------------------------------------------ 界面绘制 */

static void draw_header(void)
{
    char line[SCR_COLS * 2];
    goto_rc(1, 1);
    attr_reset();
    snprintf(line, sizeof(line), " ReyaiOS File Manager   %s", g_cwd);
    row_text(line, SCR_COLS);
    goto_rc(2, 1);
    attr_hint();
    snprintf(line, sizeof(line),
             " %d items  total %d   [%s]",
             g_dir.n, g_dir.n,
             g_show_hidden ? "dotfiles shown" : "dotfiles hidden");
    row_text(line, SCR_COLS);
    attr_reset();
}

static int visible_count(void)
{
    int c = 0;
    for (int i = 0; i < g_dir.n; i++)
        if (g_show_hidden || g_dir.ents[i].name[0] != '.') c++;
    return c;
}

/* 把"可见列表中的第 vi 个"映射回 g_dir.ents 的下标 */
static int vis_to_idx(int vi)
{
    int c = 0;
    for (int i = 0; i < g_dir.n; i++) {
        if (!g_show_hidden && g_dir.ents[i].name[0] == '.') continue;
        if (c == vi) return i;
        c++;
    }
    return -1;
}

static void clamp_sel(void)
{
    int vn = visible_count();
    if (vn == 0) { g_sel = 0; g_top = 0; return; }
    if (g_sel < 0) g_sel = 0;
    if (g_sel >= vn) g_sel = vn - 1;
    if (g_sel < g_top) g_top = g_sel;
    if (g_sel >= g_top + LIST_ROWS) g_top = g_sel - LIST_ROWS + 1;
    if (g_top < 0) g_top = 0;
}

static void draw_list(void)
{
    int vn = visible_count();
    for (int row = 0; row < LIST_ROWS; row++) {
        int vi = g_top + row;
        goto_rc(HDR_ROWS + 1 + row, 1);
        if (vi >= vn) { attr_reset(); clear_row(); continue; }
        int i = vis_to_idx(vi);
        if (i < 0) { attr_reset(); clear_row(); continue; }
        fs_entry *e = &g_dir.ents[i];

        int selected = (vi == g_sel);
        if (selected) attr_sel();
        else if (e->type == VN_DIR) attr_dir();
        else attr_reset();

        char sz[24];
        long s = fs_size(e->name);
        if (e->type == VN_DIR)  strlcpy(sz, "<dir>", sizeof(sz));
        else if (s >= 0)        snprintf(sz, sizeof(sz), "%d bytes", (int)s);
        else                    strlcpy(sz, "?", sizeof(sz));

        /* 名字（目录带尾斜杠）+ 右对齐的大小，整体恰好占满一行 */
        char nm[SCR_COLS];
        snprintf(nm, sizeof(nm), "%s%s", e->name, e->type == VN_DIR ? "/" : "");
        int used = 3 + (int)strlen(nm);
        int pad = SCR_COLS - used - (int)strlen(sz) - 2;
        if (pad < 0) pad = 0;

        char final[SCR_COLS + 8];
        usize o = 0;
        final[o++] = ' ';
        final[o++] = (e->name[0] == '.') ? '.' : ' ';
        final[o++] = ' ';
        memcpy(final + o, nm, strlen(nm)); o += strlen(nm);
        for (int k = 0; k < pad; k++) final[o++] = ' ';
        memcpy(final + o, sz, strlen(sz)); o += strlen(sz);
        final[o++] = ' ';
        final[o] = 0;
        row_text(final, SCR_COLS);
        attr_reset();
    }
}

static void draw_footer(void)
{
    goto_rc(SCR_ROWS - 1, 1);
    attr_reset();
    if (g_msg[0]) {
        if (g_msg_is_err) out_str(STDOUT_FILENO, "\x1b[91m");
        else              out_str(STDOUT_FILENO, "\x1b[93m");
        row_text(g_msg, SCR_COLS);
        attr_reset();
    } else {
        attr_hint();
        row_text(" Up/Dn select  Enter open  Backspace up  v view  e edit  d delete  h help",
                 SCR_COLS);
        attr_reset();
    }
    goto_rc(SCR_ROWS, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[90m");
    row_text(" n new  k mkdir  r rename  c copy  m move  i info  . dotfiles  g goto  q quit",
             SCR_COLS);
    attr_reset();
}

static void draw_all(void)
{
    draw_header();
    draw_list();
    draw_footer();
    goto_rc(SCR_ROWS, SCR_COLS);
}

/* ------------------------------------------------------------ 目录操作 */

static int load_dir(const char *path)
{
    /* 用绝对路径重建，避免依赖库里的 cwd 缓存 */
    char abs[PATH_MAX];
    if (path_abs_into(abs, sizeof(abs), path, fs_getcwd()) < 0) return -1;
    if (!fs_isdir(abs)) return -1;

    fs_entry *ents = NULL;
    int n = 0;
    if (fs_list(abs, &ents, &n) < 0) return -1;

    if (g_dir.ents) free(g_dir.ents);
    g_dir.ents = ents;
    g_dir.n = n;
    strlcpy(g_cwd, abs, sizeof(g_cwd));

    /* 让库的 cwd 跟上：这样用 notepad 打开相对路径的文件才找得到 */
    fs_chdir(abs);
    g_sel = 0; g_top = 0; g_msg[0] = 0;
    return 0;
}

static int refresh(void)
{
    char keep[PATH_MAX];
    strlcpy(keep, g_cwd, sizeof(keep));
    if (load_dir(keep) < 0) {
        set_msg("cannot read directory", 1);
        return -1;
    }
    return 0;
}

/* 当前选中项；没有则返回 NULL */
static fs_entry *cur(void)
{
    int i = vis_to_idx(g_sel);
    return (i < 0) ? NULL : &g_dir.ents[i];
}

/* 选中项的完整路径 */
static int cur_path(char *out, usize cap)
{
    fs_entry *e = cur();
    if (!e) { out[0] = 0; return -1; }
    if (!strcmp(g_cwd, "/")) snprintf(out, cap, "/%s", e->name);
    else snprintf(out, cap, "%s/%s", g_cwd, e->name);
    return 0;
}

/* ------------------------------------------------------------ 提示输入 */

/* 在最后一行读一行输入。返回长度，-1 = 取消(Esc)。
 * 自己读键而不是调 line_read_plain：fm 全程处于原始模式，
 * 而且这里必须能"取消"——line_read_plain 没有取消语义。 */
static int prompt_line(const char *label, char *buf, usize cap)
{
    char shown[SCR_COLS * 2];
    snprintf(shown, sizeof(shown), " %s", label);
    goto_rc(SCR_ROWS, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[93m");
    row_text(shown, SCR_COLS);
    attr_reset();

    /* 光标停在标签之后 */
    int col = (int)strlen(shown) + 1;
    if (col > SCR_COLS - 1) col = SCR_COLS - 1;
    goto_rc(SCR_ROWS, col);

    usize n = 0;
    buf[0] = 0;
    for (;;) {
        int k = tty_key();
        if (k == '\r' || k == '\n') { out_char(STDOUT_FILENO, '\n'); buf[n] = 0; return (int)n; }
        if (k == 27) { buf[0] = 0; return -1; }
        if (k == 127 || k == 8) {
            if (n) {
                n--; buf[n] = 0;
                out_str(STDOUT_FILENO, "\b \b");
            }
            continue;
        }
        if (k < 32 || k > 126) continue;
        if (n + 1 >= cap) continue;
        /* 不要写满最后一行末尾，否则光标换行会把界面顶上去 */
        if (col + (int)n >= SCR_COLS - 1) continue;
        buf[n++] = (char)k;
        out_char(STDOUT_FILENO, (char)k);
    }
}

static int confirm(const char *q)
{
    char shown[SCR_COLS * 2];
    snprintf(shown, sizeof(shown), " %s (y/N) ", q);
    goto_rc(SCR_ROWS, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[91m");
    row_text(shown, SCR_COLS);
    attr_reset();
    int k = tty_key();
    return (k == 'y' || k == 'Y');
}

/* ------------------------------------------------------------ 子界面 */

static void modal_help(void)
{
    scr_clear();
    attr_reset();
    goto_rc(1, 1);
    out_line(STDOUT_FILENO, " ReyaiOS File Manager - Help");
    out_line(STDOUT_FILENO, "");
    const char *lines[] = {
        "  Up / Dn        move selection      PgUp / PgDn   page up / down",
        "  Home / End     first / last        Enter         enter dir / view file",
        "  Backspace      go to parent dir    .             show or hide dotfiles",
        "  v              view file           e             open in notepad",
        "  n              new empty file      k             new directory",
        "  d              delete (confirm)    r             rename",
        "  c              copy                m             move / rename",
        "  i              show info           R             re-read directory",
        "  I              install selected .rpkg (repo /var/cache/rpkg)",
        "  g              go to a path        q             quit",
        "",
        "  Every action takes effect immediately on the in-memory filesystem.",
        "  It is a ramfs: after a reboot everything returns to the image state.",
        "",
        "  Press any key to return.",
        NULL,
    };
    for (int i = 0; lines[i]; i++) out_line(STDOUT_FILENO, lines[i]);
    tty_key();
    scr_clear();
}

static void modal_view(const char *path)
{
    long fd = fs_open(path, O_RDONLY);
    if (fd < 0) { set_msg("cannot open file", 1); return; }

    /* 整个读进来：内存文件系统里的文件不会大到放不下 */
    usize cap = 32768, len = 0;
    char *data = malloc(cap);
    if (!data) { fs_close((int)fd); set_msg("out of memory", 1); return; }
    for (;;) {
        if (len + 1024 > cap) {
            cap *= 2;
            char *nb = realloc(data, cap);
            if (!nb) break;
            data = nb;
            if (cap > (8u << 20)) break;
        }
        long n = fs_read((int)fd, data + len, 1024);
        if (n <= 0) break;
        len += (usize)n;
    }
    fs_close((int)fd);
    data[len] = 0;

    /* 切成行，便于翻页 */
    int nlines = 1;
    for (usize i = 0; i < len; i++) if (data[i] == '\n') nlines++;
    char **lines = malloc(sizeof(char *) * (usize)nlines);
    int li = 0;
    if (lines) {
        char *p = data;
        while (li < nlines) {
            lines[li++] = p;
            char *nl = strchr(p, '\n');
            if (!nl) break;
            *nl = 0;
            p = nl + 1;
        }
    }

    int top = 0;
    int body = SCR_ROWS - 2;
    for (;;) {
        scr_clear();
        attr_reset();
        goto_rc(1, 1);
        printf(" view: %s  (%d lines, %d bytes)  -  q back, Up/Dn/space scroll", path, li, (int)len);
        for (int r = 0; r < body; r++) {
            int idx = top + r;
            goto_rc(2 + r, 1);
            clear_row();
            if (lines && idx < li) {
                char tmp[SCR_COLS + 1];
                strlcpy(tmp, lines[idx], sizeof(tmp));
                out_str(STDOUT_FILENO, tmp);
            }
        }
        goto_rc(SCR_ROWS, 1);
        attr_hint();
        printf("[%d/%d]", top + 1, li);
        attr_reset();

        int k = tty_key();
        if (k == 'q' || k == 27) break;
        else if (k == KEY_DOWN) { if (top + body < li) top++; }
        else if (k == KEY_UP) { if (top > 0) top--; }
        else if (k == KEY_PGDN || k == ' ') { top += body; if (top > li - 1) top = li > body ? li - body : 0; }
        else if (k == KEY_PGUP) { top -= body; if (top < 0) top = 0; }
        else if (k == KEY_HOME) top = 0;
        else if (k == KEY_END) top = (li > body) ? li - body : 0;
    }
    free(lines);
    free(data);
    scr_clear();
}

/* 启动外部程序（notepad）并把控制台还回来。没有 PTY，所以是
 * "把整个屏幕交给子进程、等它退出、再重画" —— 这也是为什么 fm 里
 * e 编辑之后界面会被完整重绘一次。 */
static void launch(const char *argv0, const char *arg)
{
    scr_clear();
    long pid = sys_fork();
    if (pid == 0) {
        char *av[3];
        av[0] = (char *)argv0;
        av[1] = (char *)arg;
        av[2] = NULL;
        sys_exec(argv0, av);
        fprintf(STDERR_FILENO, "cannot launch %s\n", argv0);
        sys_exit(127);
    }
    u32 w = 0; int st = 0;
    sys_wait(&w, &st);
    scr_clear();
}

/* ------------------------------------------------------------ 动作 */

static void action_open(void)
{
    fs_entry *e = cur();
    if (!e) return;
    char p[PATH_MAX];
    cur_path(p, sizeof(p));

    if (e->type == VN_DIR) {
        if (load_dir(p) < 0) set_msg("cannot enter that directory", 1);
    } else if (e->type == VN_DEV) {
        set_msg("device files cannot be viewed as regular files", 1);
    } else {
        modal_view(p);
    }
}

static void action_parent(void)
{
    char up[PATH_MAX];
    if (!strcmp(g_cwd, "/")) { set_msg("already at the root", 0); return; }
    strlcpy(up, g_cwd, sizeof(up));
    char *slash = strrchr(up, '/');
    if (slash == up) up[1] = 0;
    else if (slash) *slash = 0;
    if (load_dir(up) < 0) set_msg("cannot go to the parent directory", 1);
}

static void action_new(int isdir)
{
    char name[NAME_MAX];
    int n = prompt_line(isdir ? "New directory name: " : "New file name: ", name, sizeof(name));
    if (n <= 0) { set_msg("cancelled", 0); return; }
    char p[PATH_MAX];
    if (!strcmp(g_cwd, "/")) snprintf(p, sizeof(p), "/%s", name);
    else snprintf(p, sizeof(p), "%s/%s", g_cwd, name);

    if (fs_exists(p)) { set_msg("an entry with that name already exists", 1); return; }
    if (isdir) {
        if (sys_mkdir(p) < 0) { set_msg("failed to create directory", 1); return; }
        set_msg("directory created", 0);
    } else {
        if (fs_touch(p) < 0) { set_msg("failed to create file", 1); return; }
        set_msg("file created", 0);
    }
    refresh();
}

static void action_delete(void)
{
    fs_entry *e = cur();
    if (!e) return;
    char p[PATH_MAX], q[PATH_MAX + 32];
    cur_path(p, sizeof(p));
    snprintf(q, sizeof(q), "Delete %s%s ?", e->name, e->type == VN_DIR ? " (and all of its contents)" : "");
    if (!confirm(q)) { set_msg("cancelled", 0); return; }

    int ok;
    if (e->type == VN_DIR) ok = (fs_remove_r(p) >= 0);
    else                   ok = (sys_unlink(p, 0) >= 0);
    if (!ok) set_msg("delete failed", 1);
    else     set_msg("deleted", 0);
    refresh();
}

static void action_rename(void)
{
    fs_entry *e = cur();
    if (!e) return;
    char newname[NAME_MAX];
    char label[NAME_MAX + 32];
    snprintf(label, sizeof(label), "rename %s -> ", e->name);
    int n = prompt_line(label, newname, sizeof(newname));
    if (n <= 0) { set_msg("cancelled", 0); return; }

    char src[PATH_MAX], dst[PATH_MAX];
    cur_path(src, sizeof(src));
    if (!strcmp(g_cwd, "/")) snprintf(dst, sizeof(dst), "/%s", newname);
    else snprintf(dst, sizeof(dst), "%s/%s", g_cwd, newname);
    if (fs_exists(dst)) { set_msg("target already exists", 1); return; }

    if (e->type == VN_DIR) { set_msg("renaming directories is not supported yet (needs a move primitive)", 1); return; }
    if (fs_copy_file(src, dst) < 0) { set_msg("rename failed", 1); return; }
    if (sys_unlink(src, 0) < 0) { set_msg("failed to delete the old file", 1); return; }
    set_msg("renamed", 0);
    refresh();
}

static void action_copy_move(int ismove)
{
    fs_entry *e = cur();
    if (!e) return;
    char dest[PATH_MAX];
    char label[64];
    snprintf(label, sizeof(label), "%s to: ", ismove ? "Move to" : "Copy to");
    int n = prompt_line(label, dest, sizeof(dest));
    if (n <= 0) { set_msg("cancelled", 0); return; }

    char src[PATH_MAX];
    cur_path(src, sizeof(src));
    char realdst[PATH_MAX];
    if (path_abs_into(realdst, sizeof(realdst), dest, g_cwd) < 0) {
        set_msg("invalid target path", 1);
        return;
    }
    if (fs_isdir(realdst)) {
        const char *b = path_base(src);
        char t[PATH_MAX];
        snprintf(t, sizeof(t), "%s%s%s", realdst, !strcmp(realdst, "/") ? "" : "/", b);
        strlcpy(realdst, t, sizeof(realdst));
    }
    if (e->type == VN_DIR) { set_msg("copying/moving directories is not supported yet", 1); return; }
    if (fs_copy_file(src, realdst) < 0) { set_msg("copy failed", 1); return; }
    if (ismove) {
        if (sys_unlink(src, 0) < 0) { set_msg("failed to delete the source file", 1); return; }
        set_msg("moved", 0);
    } else {
        set_msg("copied", 0);
    }
    refresh();
}

static void action_info(void)
{
    fs_entry *e = cur();
    if (!e) return;
    char p[PATH_MAX];
    cur_path(p, sizeof(p));
    u64 size = 0; int type = 0;
    char m[SCR_COLS + 64];
    if (sys_fstat(p, &size, &type) < 0) { set_msg("cannot read file info", 1); return; }
    snprintf(m, sizeof(m), "%s: %s, %d bytes", e->name,
             e->type == VN_DIR ? "directory" : (e->type == VN_DEV ? "device" : "regular file"),
             (int)size);
    set_msg(m, 0);
    (void)type;
}

static void action_goto(void)
{
    char p[PATH_MAX];
    int n = prompt_line("Go to path: ", p, sizeof(p));
    if (n <= 0) { set_msg("cancelled", 0); return; }
    if (load_dir(p) < 0) set_msg("path does not exist or is not a directory", 1);
}

/* ------------------------------------------------------------ 安装软件包 */

/* 选中一个 .rpkg 按 I 安装。
 *
 * 这里**刻意不重新实现安装**：把动作原样转给 /bin/pkg（元数据、db、world、
 * 依赖、失败回滚都只有 user/pkg/pkg.c 那一处实现），只把它的输出收回来。
 * 在用户态再写一遍安装逻辑，等于给"装上了"这件事造第二个判据 —— 迟早
 * 会出现"pkg list 说装了、文件管理器说没装"这种最难受的分歧。
 *
 * 消息栏只有一行，所以只显示 pkg 输出的最后一行（结果行）。要看完整输出
 * 就用命令行的 pkg install —— 那个入口本来就是为完整输出准备的。
 *
 * 报文用 ASCII：VGA 文本模式是 CP437 字库，中文在屏幕上只能得到 '?'
 * （见 kernel/console.c 顶部）。这个文件里早期那些中文提示在 VGA 上
 * 本来就显示不出来，新加的这几条不再重复那个问题。 */
static void action_install(void)
{
    fs_entry *e = cur();
    usize l = e ? strlen(e->name) : 0;
    if (!e || e->type != VN_FILE || l < 6 || strcmp(e->name + l - 5, ".rpkg")) {
        set_msg("select a .rpkg file (repo: " REYAI_PKG_REPO ")", 1);
        return;
    }
    char p[PATH_MAX];
    cur_path(p, sizeof(p));

    char out[2048];
    int rc = rpkg_install_file(p, out, sizeof(out));

    /* 取最后一行非空输出当结果 */
    char last[SCR_COLS];
    last[0] = 0;
    char *q = out;
    while (*q) {
        char *nl = strchr(q, '\n');
        usize ln = nl ? (usize)(nl - q) : strlen(q);
        if (ln && ln < sizeof(last)) { memcpy(last, q, ln); last[ln] = 0; }
        if (!nl) break;
        q = nl + 1;
    }
    refresh();                       /* 注意：refresh() 会清空消息，必须在它之后 set_msg */
    if (last[0]) set_msg(last, rc != 0);
    else         set_msg(rc == 0 ? "package installed" : "install failed", rc != 0);
}

/* ------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    tty_init();
    if (!tty_raw_ok()) {
        out_line(STDERR_FILENO, "fm: cannot enter raw mode (cannot open /dev/kbd)");
        return 1;
    }

    const char *start = (argc > 1) ? argv[1] : "/";
    if (load_dir(start) < 0) load_dir("/");

    scr_clear();
    for (;;) {
        clamp_sel();
        draw_all();
        int k = tty_key();

        switch (k) {
        case 'q': case 'Q': goto done;
        case KEY_UP:   if (g_sel > 0) g_sel--; break;
        case KEY_DOWN: if (g_sel < visible_count() - 1) g_sel++; break;
        case KEY_PGUP: g_sel -= LIST_ROWS; if (g_sel < 0) g_sel = 0; break;
        case KEY_PGDN: g_sel += LIST_ROWS;
                       if (g_sel > visible_count() - 1) g_sel = visible_count() - 1;
                       break;
        case KEY_HOME: g_sel = 0; break;
        case KEY_END:  g_sel = visible_count() - 1; break;
        case '\r': case '\n': action_open(); break;
        case 127: case 8: action_parent(); break;
        case '.': g_show_hidden = !g_show_hidden;
                  set_msg(g_show_hidden ? "showing dotfiles" : "hiding dotfiles", 0);
                  break;
        case 'v': { fs_entry *e = cur();
                    if (e && e->type == VN_FILE) { char p[PATH_MAX]; cur_path(p, sizeof(p)); modal_view(p); }
                    else set_msg("select a regular file", 1);
                  } break;
        case 'e': { fs_entry *e = cur();
                    if (e && e->type == VN_FILE) {
                        char p[PATH_MAX]; cur_path(p, sizeof(p));
                        launch("/bin/notepad", p);
                    } else set_msg("select a regular file", 1);
                  } break;
        case 'n': action_new(0); break;
        case 'k': action_new(1); break;
        case 'd': case 'D': action_delete(); break;
        case 'r': action_rename(); break;
        case 'c': action_copy_move(0); break;
        case 'm': action_copy_move(1); break;
        case 'i': action_info(); break;
        case 'I': action_install(); break;
        case 'R': refresh(); set_msg("reloaded", 0); break;
        case 'g': action_goto(); break;
        case 'h': case '?': modal_help(); break;
        default: break;
        }
    }
done:
    scr_clear();
    out_line(STDOUT_FILENO, "File manager exited.");
    if (g_dir.ents) free(g_dir.ents);
    return 0;
}
