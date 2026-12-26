/*
 * ReyaiOS 8.2 — notepad：记事本（全屏命令行编辑器）
 *
 * 用法:
 *     notepad [文件名]
 *     notepad -r 文件     （只读打开）
 *
 * 行存储是**每行一个动态缓冲**，不是"一整块内存 + 行索引"。理由是编辑
 * 操作（回车拆行、退格并行、插入字符）在按行组织的数据结构上都是局部的，
 * 换成整块缓冲后每次插入都要 memmove 全部后续内容 —— 在一个 O2 能跑的
 * 系统上还能用，但它把"编辑"做成了平方复杂度，属于没必要付出的代价。
 *
 * 按键：
 *   ← → ↑ ↓           移动光标          Home / End     行首 / 行尾
 *   PgUp / PgDn       整页翻动          Enter          换行（拆行）
 *   Backspace         删除左侧          Delete         删除右侧
 *   Ctrl+S            保存              Ctrl+Q         退出（未保存会问）
 *   Ctrl+L            跳到指定行        Ctrl+G         帮助
 *   Ctrl+Y            删除整行          Ctrl+K         行尾截断
 *
 * 关于屏幕：和 fm 一样写死 80x25（内核驱动的是 VGA 文本模式，
 * 且没有查询终端尺寸的接口）。文件内容不折行，超长行靠水平滚动 ——
 * 折行会让"光标在第几个字符"和"屏幕第几列"的映射变得复杂，而收益
 * 只是省一次左右滚动。
 */
#include "rey.h"

#define SCR_ROWS 25
#define SCR_COLS 80
#define BODY_ROWS (SCR_ROWS - 2)     /* 顶部标题 + 底部状态 */

#define CTL_S 19
#define CTL_Q 17
#define CTL_G 7
#define CTL_L 12
#define CTL_Y 25
#define CTL_K 11

typedef struct { char *s; int len; int cap; } line_t;

static line_t *g_lines;
static int     g_nlines;
static int     g_linecap;

static char  g_path[PATH_MAX];
static int   g_modified;
static int   g_readonly;
static int   g_cy;          /* 光标行 */
static int   g_cx;          /* 光标列（字符下标，不是屏幕列） */
static int   g_top;         /* 屏幕第一行显示的内容行号 */
static int   g_left;        /* 水平滚动偏移 */
static char  g_msg[SCR_COLS + 1];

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

/* ------------------------------------------------------------ 行缓冲 */

static void line_init(line_t *l)
{
    l->cap = 64;
    l->s = malloc((usize)l->cap);
    l->len = 0;
    if (l->s) l->s[0] = 0;
}

static void line_reserve(line_t *l, int need)
{
    if (need <= l->cap || !l->s) return;
    int nc = l->cap;
    while (nc < need) nc *= 2;
    char *ns = realloc(l->s, (usize)nc);
    if (!ns) return;
    l->s = ns;
    l->cap = nc;
}

static void lines_reserve(int need)
{
    if (need <= g_linecap) return;
    int nc = g_linecap ? g_linecap : 64;
    while (nc < need) nc *= 2;
    line_t *nl = realloc(g_lines, sizeof(line_t) * (usize)nc);
    if (!nl) return;
    g_lines = nl;
    g_linecap = nc;
}

static void insert_line_at(int idx)
{
    lines_reserve(g_nlines + 1);
    for (int i = g_nlines; i > idx; i--) g_lines[i] = g_lines[i - 1];
    line_init(&g_lines[idx]);
    g_nlines++;
}

static void remove_line_at(int idx)
{
    if (g_lines[idx].s) free(g_lines[idx].s);
    for (int i = idx; i < g_nlines - 1; i++) g_lines[i] = g_lines[i + 1];
    g_nlines--;
}

static void line_insert(line_t *l, int at, char c)
{
    if (at < 0) at = 0;
    if (at > l->len) at = l->len;
    line_reserve(l, l->len + 2);
    if (!l->s) return;
    for (int i = l->len; i > at; i--) l->s[i] = l->s[i - 1];
    l->s[at] = c;
    l->len++;
    l->s[l->len] = 0;
}

static void line_delete(line_t *l, int at)
{
    if (at < 0 || at >= l->len) return;
    for (int i = at; i < l->len - 1; i++) l->s[i] = l->s[i + 1];
    l->len--;
    l->s[l->len] = 0;
}

/* ------------------------------------------------------------ 文档 */

static void doc_new(void)
{
    g_nlines = 0;
    lines_reserve(8);
    insert_line_at(0);
    g_cy = g_cx = 0;
    g_top = g_left = 0;
    g_modified = 0;
}

static int doc_load(const char *path)
{
    long fd = fs_open(path, O_RDONLY);
    if (fd < 0) return -1;
    usize cap = 65536, len = 0;
    char *data = malloc(cap);
    if (!data) { fs_close((int)fd); return -1; }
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

    g_nlines = 0;
    g_linecap = 0;
    g_lines = NULL;
    insert_line_at(0);
    line_t *cur = &g_lines[0];
    for (usize i = 0; i < len; i++) {
        if (data[i] == '\n') {
            insert_line_at(g_nlines);
            cur = &g_lines[g_nlines - 1];
        } else if (data[i] != '\r') {
            line_insert(cur, cur->len, data[i]);
        }
    }
    /* 文件以换行结尾时上面的循环会多出一个空行 —— 那是真实存在的空行，保留 */
    free(data);
    g_cy = g_cx = 0;
    g_top = g_left = 0;
    g_modified = 0;
    return 0;
}

static int doc_save(void)
{
    if (g_readonly) { strlcpy(g_msg, "read-only, not saved", sizeof(g_msg)); return -1; }
    if (!g_path[0]) { strlcpy(g_msg, "no file name (use a save flow other than Ctrl+L)", sizeof(g_msg)); return -1; }

    /* 先算总长，一次写完：分块 append 也能用，但那样文件在写一半时
     * 就已经被截断了，中途失败会留下半截文件。 */
    usize total = 0;
    for (int i = 0; i < g_nlines; i++) total += (usize)g_lines[i].len + 1;
    char *out = malloc(total + 1);
    if (!out) { strlcpy(g_msg, "out of memory, save failed", sizeof(g_msg)); return -1; }
    usize o = 0;
    for (int i = 0; i < g_nlines; i++) {
        memcpy(out + o, g_lines[i].s ? g_lines[i].s : "", (usize)g_lines[i].len);
        o += (usize)g_lines[i].len;
        out[o++] = '\n';
    }
    int rc = fs_write_file(g_path, out, o);
    free(out);
    if (rc < 0) { strlcpy(g_msg, "write failed", sizeof(g_msg)); return -1; }
    g_modified = 0;
    snprintf(g_msg, sizeof(g_msg), "saved %d bytes", (int)o);
    return 0;
}

/* ------------------------------------------------------------ 绘制 */

static void draw_title(void)
{
    goto_rc(1, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[44;97m");
    char t[SCR_COLS * 2];
    snprintf(t, sizeof(t), " ReyaiOS Notepad  %s%s",
             g_path[0] ? g_path : "(unnamed)",
             g_modified ? "  [modified]" : "");
    row_text(t, SCR_COLS);
    attr_reset();
}

static void draw_body(void)
{
    for (int r = 0; r < BODY_ROWS; r++) {
        int idx = g_top + r;
        goto_rc(2 + r, 1);
        if (idx >= g_nlines) { attr_reset(); clear_row(); continue; }
        line_t *l = &g_lines[idx];

        char buf[SCR_COLS + 1];
        int n = 0;
        const char *src = l->s ? l->s : "";
        for (int i = g_left; i < l->len && n < SCR_COLS; i++)
            buf[n++] = src[i];
        buf[n] = 0;
        attr_reset();
        row_text(buf, SCR_COLS);
    }
}

static void draw_status(void)
{
    goto_rc(SCR_ROWS, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[100;97m");
    char t[SCR_COLS * 2];
    if (g_msg[0]) {
        snprintf(t, sizeof(t), " %s", g_msg);
        row_text(t, SCR_COLS);
        g_msg[0] = 0;
    } else {
        snprintf(t, sizeof(t), " line %d/%d  col %d  |  Ctrl+S save  Ctrl+Q quit  Ctrl+G help%s",
                 g_cy + 1, g_nlines, g_cx + 1, g_readonly ? "  [read-only]" : "");
        row_text(t, SCR_COLS);
    }
    attr_reset();
}

static void draw_cursor(void)
{
    int row = g_cy - g_top;
    int col = g_cx - g_left;
    if (row < 0) row = 0;
    if (row >= BODY_ROWS) row = BODY_ROWS - 1;
    if (col < 0) col = 0;
    if (col > SCR_COLS - 1) col = SCR_COLS - 1;
    goto_rc(2 + row, col + 1);
}

static void scroll_into_view(void)
{
    if (g_cy < g_top) g_top = g_cy;
    if (g_cy >= g_top + BODY_ROWS) g_top = g_cy - BODY_ROWS + 1;
    if (g_cy > g_nlines - 1) g_cy = g_nlines - 1;
    if (g_cx < g_left) g_left = g_cx;
    if (g_cx > g_left + SCR_COLS - 1) g_left = g_cx - SCR_COLS + 1;
    if (g_left < 0) g_left = 0;
    if (g_cx < 0) g_cx = 0;
}

static void draw_all(void)
{
    scroll_into_view();
    draw_title();
    draw_body();
    draw_status();
    draw_cursor();
}

/* ------------------------------------------------------------ 编辑动作 */

static void do_enter(void)
{
    if (g_readonly) return;
    line_t *l = &g_lines[g_cy];
    insert_line_at(g_cy + 1);
    line_t *nl = &g_lines[g_cy + 1];
    /* 光标右侧的内容移到新行 */
    for (int i = g_cx; i < l->len; i++) line_insert(nl, nl->len, l->s[i]);
    l->len = g_cx;
    if (l->s) l->s[l->len] = 0;
    g_cy++;
    g_cx = 0;
    g_modified = 1;
}

static void do_backspace(void)
{
    if (g_readonly) return;
    if (g_cx > 0) {
        line_t *l = &g_lines[g_cy];
        line_delete(l, g_cx - 1);
        g_cx--;
        g_modified = 1;
    } else if (g_cy > 0) {
        /* 并到上一行 */
        line_t *prev = &g_lines[g_cy - 1];
        line_t *cur = &g_lines[g_cy];
        int at = prev->len;
        for (int i = 0; i < cur->len; i++) line_insert(prev, prev->len, cur->s[i]);
        remove_line_at(g_cy);
        g_cy--;
        g_cx = at;
        g_modified = 1;
    }
}

static void do_delete(void)
{
    if (g_readonly) return;
    line_t *l = &g_lines[g_cy];
    if (g_cx < l->len) {
        line_delete(l, g_cx);
        g_modified = 1;
    } else if (g_cy + 1 < g_nlines) {
        line_t *next = &g_lines[g_cy + 1];
        for (int i = 0; i < next->len; i++) line_insert(l, l->len, next->s[i]);
        remove_line_at(g_cy + 1);
        g_modified = 1;
    }
}

static void do_kill_line(void)
{
    if (g_readonly) return;
    line_t *l = &g_lines[g_cy];
    l->len = g_cx;
    if (l->s) l->s[l->len] = 0;
    g_modified = 1;
}

static void do_delete_line(void)
{
    if (g_readonly) return;
    if (g_nlines <= 1) { g_lines[0].len = 0; if (g_lines[0].s) g_lines[0].s[0] = 0; }
    else remove_line_at(g_cy);
    if (g_cy >= g_nlines) g_cy = g_nlines - 1;
    g_cx = 0;
    g_modified = 1;
}

/* ------------------------------------------------------------ 子界面 */

static int prompt_line(const char *label, char *buf, usize cap)
{
    char shown[SCR_COLS * 2];
    snprintf(shown, sizeof(shown), " %s", label);
    goto_rc(SCR_ROWS, 1);
    attr_reset();
    out_str(STDOUT_FILENO, "\x1b[103;30m");
    row_text(shown, SCR_COLS);
    attr_reset();
    int col = (int)strlen(shown) + 1;
    goto_rc(SCR_ROWS, col);
    usize n = 0; buf[0] = 0;
    for (;;) {
        int k = tty_key();
        if (k == '\r' || k == '\n') { buf[n] = 0; return (int)n; }
        if (k == 27) { buf[0] = 0; return -1; }
        if (k == 127 || k == 8) { if (n) { n--; buf[n] = 0; out_str(STDOUT_FILENO, "\b \b"); } continue; }
        if (k < 32 || k > 126) continue;
        if (n + 1 >= cap || col + (int)n >= SCR_COLS - 1) continue;
        buf[n++] = (char)k;
        out_char(STDOUT_FILENO, (char)k);
    }
}

static void modal_help(void)
{
    scr_clear();
    attr_reset();
    goto_rc(1, 1);
    out_line(STDOUT_FILENO, " ReyaiOS Notepad - Help");
    out_line(STDOUT_FILENO, "");
    const char *ls[] = {
        "  Arrow keys      move cursor       Home / End    line start / end",
        "  PgUp / PgDn     page up / down    Enter         newline",
        "  Backspace       delete char left  Delete        delete char right",
        "  Ctrl+S          save file         Ctrl+Q        quit",
        "  Ctrl+L          go to line        Ctrl+Y        delete whole line",
        "  Ctrl+K          truncate at cursor (delete everything to the right)",
        "  Ctrl+G          show this help",
        "",
        "  Quitting with unsaved changes asks for confirmation. Files live on the",
        "  in-memory filesystem and vanish on reboot -- copy them out to keep them.",
        "",
        "  Press any key to return.",
        NULL,
    };
    for (int i = 0; ls[i]; i++) out_line(STDOUT_FILENO, ls[i]);
    tty_key();
    scr_clear();
}

/* ------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    tty_init();
    if (!tty_raw_ok()) {
        out_line(STDERR_FILENO, "notepad: cannot enter raw mode (cannot open /dev/kbd)");
        return 1;
    }

    g_path[0] = 0;
    const char *openpath = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-r")) g_readonly = 1;
        else openpath = argv[i];
    }

    if (openpath) {
        strlcpy(g_path, openpath, sizeof(g_path));
        if (fs_exists(openpath)) {
            if (doc_load(openpath) < 0) {
                out_line(STDERR_FILENO, "notepad: cannot read file");
                return 1;
            }
        } else {
            doc_new();
            strlcpy(g_msg, "new file, Ctrl+S to save", sizeof(g_msg));
        }
    } else {
        doc_new();
    }

    if (!g_linecap) doc_new();

    scr_clear();
    for (;;) {
        draw_all();
        int k = tty_key();

        if (k == CTL_Q) {
            if (g_modified && !g_readonly) {
                goto_rc(SCR_ROWS, 1);
                attr_reset();
                out_str(STDOUT_FILENO, "\x1b[101;97m");
                row_text(" Unsaved changes, quit anyway? (y/N) ", SCR_COLS);
                attr_reset();
                int a = tty_key();
                if (a != 'y' && a != 'Y') { g_msg[0] = 0; continue; }
            }
            break;
        }
        if (k == CTL_S) { doc_save(); continue; }
        if (k == CTL_G) { modal_help(); continue; }
        if (k == CTL_L) {
            char b[16];
            if (prompt_line("Go to line: ", b, sizeof(b)) > 0) {
                long v = atol(b);
                if (v >= 1 && v <= g_nlines) { g_cy = (int)v - 1; g_cx = 0; }
                else strlcpy(g_msg, "line number out of range", sizeof(g_msg));
            }
            continue;
        }
        if (k == CTL_Y) { do_delete_line(); continue; }
        if (k == CTL_K) { do_kill_line(); continue; }

        switch (k) {
        case KEY_UP:    if (g_cy > 0) { g_cy--; if (g_cx > g_lines[g_cy].len) g_cx = g_lines[g_cy].len; } break;
        case KEY_DOWN:  if (g_cy + 1 < g_nlines) { g_cy++; if (g_cx > g_lines[g_cy].len) g_cx = g_lines[g_cy].len; } break;
        case KEY_LEFT:  if (g_cx > 0) g_cx--;
                        else if (g_cy > 0) { g_cy--; g_cx = g_lines[g_cy].len; }
                        break;
        case KEY_RIGHT: if (g_cx < g_lines[g_cy].len) g_cx++;
                        else if (g_cy + 1 < g_nlines) { g_cy++; g_cx = 0; }
                        break;
        case KEY_HOME:  g_cx = 0; break;
        case KEY_END:   g_cx = g_lines[g_cy].len; break;
        case KEY_PGUP:  g_cy -= BODY_ROWS; if (g_cy < 0) g_cy = 0;
                        if (g_cx > g_lines[g_cy].len) g_cx = g_lines[g_cy].len; break;
        case KEY_PGDN:  g_cy += BODY_ROWS;
                        if (g_cy > g_nlines - 1) g_cy = g_nlines - 1;
                        if (g_cx > g_lines[g_cy].len) g_cx = g_lines[g_cy].len; break;
        case '\r': case '\n': do_enter(); break;
        case 127: case 8: do_backspace(); break;
        case KEY_DEL: do_delete(); break;
        case '\t': {
            if (g_readonly) break;
            int spaces = 4 - (g_cx % 4);
            for (int i = 0; i < spaces; i++) line_insert(&g_lines[g_cy], g_cx++, ' ');
            g_modified = 1;
            break;
        }
        default:
            if (k >= 32 && k <= 126 && !g_readonly) {
                line_insert(&g_lines[g_cy], g_cx, (char)k);
                g_cx++;
                g_modified = 1;
            }
            break;
        }
    }

    scr_clear();
    printf("Notepad exited.%s\n", g_modified ? " (unsaved changes were discarded)" : "");
    for (int i = 0; i < g_nlines; i++) if (g_lines[i].s) free(g_lines[i].s);
    free(g_lines);
    return 0;
}
