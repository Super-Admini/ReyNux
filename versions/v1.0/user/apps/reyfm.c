/*
 * ReyaiOS 8.2 — reyfm：图形化文件资源管理器
 *
 * -------------------------------------------------------------------------
 * 「GUI」是怎么在没有图形子系统的机器上做出来的
 * -------------------------------------------------------------------------
 * 内核只提供三样东西：VGA 文本模式显存（80x25 个"字符+属性"格）、一个
 * ANSI 转义解析器、以及 PS/2 键盘 / 串口合流的字节流。没有窗口、没有
 * 鼠标、没有双缓冲。所以这里的做法是**自己在用户态搭一层最小 GUI**：
 *
 *   1. 一块 25x80 的**单元格帧缓冲**（fcell = 码点 + 前景 + 背景），
 *      所有绘制都写进这块缓冲区，不直接写终端。
 *   2. 一个**增量合成器**（sc_flush）：把帧缓冲和"上一次已经真正写到屏幕
 *      上的画面"逐格比较，只把变化的连续区间重新画一遍。这样局部高亮
 *      移动时不会整屏重画（串口下整屏重画要 3000 多个格子，键盘响应的
 *      手感全在这一点上），也不会闪。
 *   3. 画框、阴影、滚动条、图标全部由**码点**拼出来 —— 线条用制表符号
 *      （─│┌┐└┘╔╗╚╝），点阵用块元素与阴影（█▀▄░▒▓）。这些字形本来就在
 *      VGA ROM 的 CP437 字库里（内核 console.c 的 cp437_glyphs 表把它们
 *      从 UTF-8 直通下来）；串口那一侧发的是原生 UTF-8，真终端照样能显示。
 *      两条输出路径同一份代码，不需要分支。
 *   4. **模拟指针**：这台机器上没有鼠标驱动（内核只驱动 PS/2 键盘），
 *      于是指针是一个可以用方向键移动的"光标"（g_ptr_*），停在哪个格子
 *      就高亮哪个格子，Enter = 点击。菜单、按钮、列表项、滚动条都响应它
 *      —— 指针不是装饰，真的能点。
 *
 * -------------------------------------------------------------------------
 * 几个必须写下来的坑
 * -------------------------------------------------------------------------
 * * **第 80 列不许写。** VGA 控制台在写到第 80 列的瞬间就换行（vga_putc
 *   里 `if (vga_col >= VGA_COLS) { vga_col = 0; vga_row++; }`，紧接着
 *   `while (vga_row >= VGA_ROWS) vga_scroll()`）。在第 25 行第 80 列写一格
 *   就会把整屏向上卷一行 —— 表现为"界面自己往上爬"。真正的终端会把换行
 *   推迟到下一个字符，VGA 这一侧不会。所以整个界面只用 1..79 列，第 80 列
 *   永远留白（UI_COLS = 79 这个常量就是干这个的）。
 * * **屏幕文案必须是 ASCII。** VGA 文本模式是 CP437 字库，汉字在屏幕上
 *   只会得到 '?'（见 kernel/console.c 顶部那段说明）。所以本程序的所有
 *   可见文字都是英文；制表符/点阵另走码点通路，不受这条限制。
 * * **尺寸写死 80x25。** 内核没有"查询终端大小"的接口，而它驱动的就是
 *   80x25 的 VGA 文本模式。去探测一个查不到的值只能得到猜测。
 *
 * 键位（程序内 h 键随时可看）：
 *   ↑↓←→ 移动   PgUp/PgDn 翻页   Home/End 首尾   Tab 切换窗格
 *   Enter 打开/进入   Backspace 上级   . 显示隐藏   s 切换排序
 *   v 查看   e 编辑   n 新建文件   k 新建目录   d 删除   r 改名
 *   c 复制   m 移动   Space 标记   A 全选/全消   z 目录大小
 *   f 过滤   S 递归搜索   g 跳转   i 属性   R 刷新
 *   I 安装 .rpkg（找到 /var/cache/rpkg，选中按 I 即可装）  U 卸载
 *   p 指针模式（方向键移动，Enter 点击）   q 退出   h 帮助
 */
#include "rey.h"

/* ============================================================== 基本常量 */

#define SCR_ROWS 25
#define SCR_COLS 80
#define UI_COLS  79               /* 见文件头的"第 80 列不许写" */
#define UI_ROWS  25

/* 窗口骨格 */
#define WIN_X0   1
#define WIN_X1   UI_COLS          /* 79 */
#define WIN_Y0   1
#define WIN_Y1   UI_ROWS          /* 25 */

#define Y_TITLE  1
#define Y_MENU   2
#define Y_SPLIT  3                /* ╠══╤══╣ */
#define Y_HEAD   4                /* 两个窗格的标题行 */
#define Y_BODY0  5
#define Y_BODY1  20               /* 内容区 16 行 */
#define Y_MID    21               /* ╟──┴──╢ */
#define Y_INFO   22
#define Y_MSG    23
#define Y_HINT   24
#define Y_BOTTOM 25

#define TREE_X0  2
#define TREE_X1  23               /* 22 列 */
#define SPLIT_X  24
#define LIST_X0  25
#define LIST_X1  78               /* 54 列；最右一列(78)给滚动条 */
#define LIST_W   (LIST_X1 - LIST_X0 + 1)     /* 54 */
#define LIST_TEXT_W (LIST_W - 1)             /* 53，扣掉滚动条那列 */

/* ============================================================== 码点字形 */
/* 全部是 CP437 里真实存在的字形（内核 cp437_glyphs 表负责直通到显存）。 */
enum {
    G_SP   = ' ',
    /* 单线框 */
    G_HL   = 0x2500, G_VL = 0x2502,
    G_TL   = 0x250C, G_TR = 0x2510, G_BL = 0x2514, G_BR = 0x2518,
    G_TL_T = 0x251C, G_TR_T = 0x2524, G_TD = 0x252C, G_TU = 0x2534,
    G_X    = 0x253C,
    /* 双线框 */
    G_DHL  = 0x2550, G_DVL = 0x2551,
    G_DTL  = 0x2554, G_DTR = 0x2557, G_DBL = 0x255A, G_DBR = 0x255D,
    G_DTL_T = 0x2560, G_DTR_T = 0x2563, G_DTD = 0x2566, G_DTU = 0x2569,
    /* 块元素 / 阴影（点阵就是这些） */
    G_FULL = 0x2588, G_UPH = 0x2580, G_DNH = 0x2584,
    G_LH   = 0x258C, G_RH = 0x2590,
    G_SH1  = 0x2591, G_SH2 = 0x2592, G_SH3 = 0x2593,
    /* 箭头 / 三角 */
    G_AUP  = 0x25B2, G_ADN = 0x25BC, G_AR = 0x25BA, G_AL = 0x25C4,
    G_RARR = 0x2192, G_DARR = 0x2193,
    /* 小符号 */
    G_DOT  = 0x2022, G_MDOT = 0x2219, G_SQ = 0x25A0, G_MUS = 0x266B,
    G_CLUB = 0x2663, G_SPADE = 0x2660, G_HEART = 0x2665, G_DIAM = 0x2666,
    G_PARA = 0x00B6, G_SECT = 0x00A7, G_DEG = 0x00B0, G_PM = 0x00B1,
    G_IDENT = 0x2261, G_DIV = 0x00F7, G_SUN = 0x263C, G_SMILE = 0x263A,
};

/* 调色板（30-37/90-97 前景，40-47/100-107 背景）—— 与内核 SGR 支持的一模一样。
 * 注意内核**不支持反显（SGR 7）**，所以"选中"只能用"换底色"表达。 */
enum {
    C_BLACK, C_BLUE, C_GREEN, C_CYAN, C_RED, C_MAGENTA, C_BROWN, C_LGRAY,
    C_DGRAY, C_LBLUE, C_LGREEN, C_LCYAN, C_LRED, C_LMAGENTA, C_YELLOW, C_WHITE,
};

/* 界面配色 */
#define A_DESK_FG C_BLACK
#define A_DESK_BG C_BLACK
#define A_WIN_FG  C_LGRAY
#define A_WIN_BG  C_BLUE
#define A_TITLE_FG C_BLACK
#define A_TITLE_BG C_CYAN
#define A_MENU_FG  C_BLACK
#define A_MENU_BG  C_LGRAY
#define A_MENU_SEL_FG C_WHITE
#define A_MENU_SEL_BG C_BLACK
#define A_FRAME_FG C_LCYAN
#define A_FRAME_BG C_BLUE
#define A_DIR_FG   C_LCYAN
#define A_EXEC_FG  C_LGREEN
#define A_DEV_FG   C_LMAGENTA
#define A_PKG_FG   C_YELLOW
#define A_HID_FG   C_DGRAY
#define A_SEL_FG   C_BLACK      /* 选中行：青底黑字（不用反显） */
#define A_SEL_BG   C_CYAN
#define A_BAR_FG   C_BLACK
#define A_BAR_BG   C_LGRAY
#define A_MSG_FG   C_YELLOW
#define A_ERR_FG   C_LRED
#define A_DLG_FG   C_BLACK
#define A_DLG_BG   C_LGRAY
#define A_DLG_SEL_FG C_WHITE
#define A_DLG_SEL_BG C_BLUE
#define A_SHADOW_FG C_DGRAY
#define A_SHADOW_BG C_BLACK
#define A_PTR_FG   C_BLACK
#define A_PTR_BG   C_YELLOW

/* ============================================================== 帧缓冲 */

typedef struct { u16 cp; u8 fg; u8 bg; } fcell;

static fcell fb[SCR_ROWS][SCR_COLS];    /* 想画成什么样 */
static fcell onscr[SCR_ROWS][SCR_COLS]; /* 屏幕上实际是什么样（上次 flush 后） */
static int   g_first_flush = 1;
static int   g_park_r = -1, g_park_c = -1;   /* 硬件光标停在哪儿 */

static void fb_clear(u16 cp, u8 fg, u8 bg)
{
    for (int r = 0; r < SCR_ROWS; r++)
        for (int c = 0; c < SCR_COLS; c++) {
            fb[r][c].cp = cp; fb[r][c].fg = fg; fb[r][c].bg = bg;
        }
}

static void fb_g(int r, int c, u16 cp, u8 fg, u8 bg)
{
    if (r < 0 || r >= SCR_ROWS || c < 0 || c >= UI_COLS) return;
    fb[r][c].cp = cp; fb[r][c].fg = fg; fb[r][c].bg = bg;
}

/* 只改属性（保留字形）：高亮整块区域时用，能保住框线不变形 */
static void fb_attr(int r, int c, u8 fg, u8 bg)
{
    if (r < 0 || r >= SCR_ROWS || c < 0 || c >= UI_COLS) return;
    fb[r][c].fg = fg; fb[r][c].bg = bg;
}

/* ASCII 文本。非 ASCII 字节一律以 '?' 落地 —— 屏幕上显示不了汉字，
 * 与其把三字节 UTF-8 当三个格子写进去（排版会整块错位），不如一个 '?'。 */
static void fb_txt(int r, int c, const char *s, u8 fg, u8 bg)
{
    if (!s) return;
    for (int i = 0; s[i] && c + i < UI_COLS; i++) {
        unsigned char ch = (unsigned char)s[i];
        fb_g(r, c + i, ch < 0x80 ? ch : '?', fg, bg);
    }
}

static void fb_h(int r, int c0, int c1, u16 cp, u8 fg, u8 bg)
{
    if (c1 > UI_COLS - 1) c1 = UI_COLS - 1;
    for (int c = c0; c <= c1; c++) fb_g(r, c, cp, fg, bg);
}

static void fb_v(int c, int r0, int r1, u16 cp, u8 fg, u8 bg)
{
    for (int r = r0; r <= r1; r++) fb_g(r, c, cp, fg, bg);
}

/* dbl=1 画双线框，否则单线框。只在四条边上写线，不动内部。 */
static void fb_box(int r0, int c0, int r1, int c1, int dbl, u8 fg, u8 bg)
{
    u16 h  = dbl ? G_DHL : G_HL,  v = dbl ? G_DVL : G_VL;
    u16 tl = dbl ? G_DTL : G_TL,  tr = dbl ? G_DTR : G_TR;
    u16 bl = dbl ? G_DBL : G_BL,  br = dbl ? G_DBR : G_BR;
    fb_h(r0, c0, c1, h, fg, bg);
    fb_h(r1, c0, c1, h, fg, bg);
    fb_v(c0, r0, r1, v, fg, bg);
    fb_v(c1, r0, r1, v, fg, bg);
    fb_g(r0, c0, tl, fg, bg);
    fb_g(r0, c1, tr, fg, bg);
    fb_g(r1, c0, bl, fg, bg);
    fb_g(r1, c1, br, fg, bg);
}

/* 对话框的投影：右下各留一格，用 ░ 画出"浮在上面"的感觉 */
static void fb_shadow(int r0, int c0, int r1, int c1)
{
    for (int r = r0 + 1; r <= r1 + 1; r++)
        if (r >= 0 && r < SCR_ROWS && c1 + 1 < UI_COLS)
            fb_g(r, c1 + 1, G_SH1, A_SHADOW_FG, A_SHADOW_BG);
    for (int c = c0 + 2; c <= c1 + 1; c++)
        if (r1 + 1 < SCR_ROWS && c >= 0 && c < UI_COLS)
            fb_g(r1 + 1, c, G_SH1, A_SHADOW_FG, A_SHADOW_BG);
}

/* ---------------------------------------------------------------- 输出 */

static int cp_utf8(u16 cp, char *out)
{
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    out[0] = (char)(0xE0 | (cp >> 12));
    out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

/* 参数之间**必须**有 ';'。内核的 CSI 解析是按 ';' 切参数的，缺了分隔符
 * "0"+"30"+"43" 会黏成一个数 3043，落到 SGR 的 switch 里谁都不匹配 →
 * 整个界面变成"无颜色"的灰底黑字。这行 bug 在串口转录里一眼可见：
 * 满屏 \x1b[03043m 而不是 \x1b[0;30;43m。 */
static void emit_num(char *b, int *n, int v)
{
    if (v >= 100) b[(*n)++] = (char)('0' + (v / 100) % 10);
    if (v >= 10)  b[(*n)++] = (char)('0' + (v / 10) % 10);
    b[(*n)++] = (char)('0' + v % 10);
}

static void emit_attr(u8 fg, u8 bg)
{
    char b[24];
    int n = 0;
    b[n++] = '\x1b'; b[n++] = '['; b[n++] = '0';
    if (fg != C_LGRAY && fg != 7) {
        b[n++] = ';';
        emit_num(b, &n, (fg < 8) ? (30 + fg) : (90 + (fg - 8)));
    }
    if (bg != C_BLACK) {
        b[n++] = ';';
        emit_num(b, &n, (bg < 8) ? (40 + bg) : (100 + (bg - 8)));
    }
    b[n++] = 'm';
    out_n(STDOUT_FILENO, b, (usize)n);
}

/* 把帧缓冲的**变化部分**刷到终端上。 */
static void sc_flush(void)
{
    for (int r = 0; r < SCR_ROWS; r++) {
        int c = 0;
        while (c < UI_COLS) {
            fcell *a = &fb[r][c], *b = &onscr[r][c];
            if (a->cp == b->cp && a->fg == b->fg && a->bg == b->bg) { c++; continue; }

            /* 找这一段连续变化区间的右端：空隙很短就顺手一起重写（省一次定位） */
            int end = c;
            while (end < UI_COLS) {
                fcell *x = &fb[r][end], *y = &onscr[r][end];
                if (x->cp == y->cp && x->fg == y->fg && x->bg == y->bg) {
                    int k = end;
                    while (k < UI_COLS) {
                        fcell *z = &fb[r][k], *w = &onscr[r][k];
                        if (z->cp != w->cp || z->fg != w->fg || z->bg != w->bg) break;
                        k++;
                    }
                    if (k - end > 2) break;
                    end = k;
                    continue;
                }
                end++;
            }
            if (end == c) { c++; continue; }

            printf("\x1b[%d;%dH", r + 1, c + 1);
            int fg = -1, bg = -1;
            for (int i = c; i < end; i++) {
                fcell *x = &fb[r][i];
                if (x->fg != fg || x->bg != bg) { emit_attr(x->fg, x->bg); fg = x->fg; bg = x->bg; }
                char u[4];
                int n = cp_utf8(x->cp, u);
                out_n(STDOUT_FILENO, u, (usize)n);
            }
            /* 终端上的光标现在跑到这里了；下次定位我们自己发，不依赖它 */
            for (int i = c; i < end; i++) onscr[r][i] = fb[r][i];
            c = end;
        }
    }
    if (g_park_r >= 0)
        printf("\x1b[%d;%dH", g_park_r + 1, g_park_c + 1);
    else
        printf("\x1b[%d;%dH", Y_BOTTOM, UI_COLS);
    g_first_flush = 0;
}

/* ============================================================== 小工具 */

#define TICKS_MAX 400             /* 树节点上限 */
#define MAX_ENT   512             /* 单目录条目上限 */
#define TRY_MAX   64

static char g_msg[LIST_TEXT_W + 1];
static int  g_msg_err;

static void msg(const char *s, int err)
{
    strlcpy(g_msg, s, sizeof(g_msg));
    g_msg_err = err;
}

static void msgf(int err, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_msg, sizeof(g_msg), fmt, ap);
    va_end(ap);
    g_msg_err = err;
}

/* 字节数 → 人看的（全是整数运算：用户态是 -mno-sse 的，浮点不值得碰） */
static void fmt_size(u64 v, char *out, usize cap)
{
    if (v < 1024) { snprintf(out, cap, "%u B", (unsigned)v); return; }
    if (v < 1024 * 1024) {
        unsigned k = (unsigned)(v / 1024), f = (unsigned)((v % 1024) * 10 / 1024);
        snprintf(out, cap, "%u.%u KiB", k, f);
        return;
    }
    unsigned m = (unsigned)(v / (1024 * 1024)), f = (unsigned)((v % (1024 * 1024)) * 10 / (1024 * 1024));
    snprintf(out, cap, "%u.%u MiB", m, f);
}

static void fmt_clock(char *out, usize cap)
{
    long t = sys_rtc();
    if (t <= 0) { strlcpy(out, "--:--:--", cap); return; }
    long rem = t % 86400;
    snprintf(out, cap, "%02d:%02d:%02d", (int)(rem / 3600),
             (int)((rem % 3600) / 60), (int)(rem % 60));
}

/* 拼一个绝对路径 */
static void join(char *out, usize cap, const char *dir, const char *name)
{
    if (!strcmp(dir, "/")) snprintf(out, cap, "/%s", name);
    else snprintf(out, cap, "%s/%s", dir, name);
}

/* 拼一个绝对路径（返回静态缓冲，方便临时用一下；同时只允许一个在用） */
static char g_joinbuf[PATH_MAX];
static const char *join_buf(const char *dir, const char *name)
{
    join(g_joinbuf, sizeof(g_joinbuf), dir, name);
    return g_joinbuf;
}

static int ends_with(const char *s, const char *suf)
{
    usize l = strlen(s), k = strlen(suf);
    return l >= k && !strcmp(s + l - k, suf);
}

static int is_hidden(const char *n) { return n[0] == '.'; }

static int ent_is_dir(const fs_entry *e) { return e->type == VN_DIR; }
static int ent_is_pkg(const fs_entry *e) { return ends_with(e->name, ".rpkg") && !ent_is_dir(e); }
static int ent_is_exec(const fs_entry *e)
{
    return !ent_is_dir(e) && !ent_is_pkg(e) && (strchr(e->name, '.') == NULL);
}

/* 递归求目录总大小（z 键用；ramfs 不大，直接递归是可行的） */
static u64 path_du(const char *path, int depth)
{
    if (depth > 12) return 0;
    if (!fs_isdir(path)) {
        long s = fs_size(path);
        return s > 0 ? (u64)s : 0;
    }
    fs_entry *ents = NULL; int n = 0;
    if (fs_list(path, &ents, &n) < 0) return 0;
    u64 total = 0;
    for (int i = 0; i < n; i++) {
        if (is_hidden(ents[i].name)) continue;
        char p[PATH_MAX];
        join(p, sizeof(p), path, ents[i].name);
        if (ents[i].type == VN_DIR) total += path_du(p, depth + 1);
        else {
            long s = fs_size(p);
            if (s > 0) total += (u64)s;
        }
    }
    free(ents);
    return total;
}

/* 递归搜索：把含关键词的路径收集起来（S 键用） */
static int sfind(const char *dir, const char *kw, char out[][PATH_MAX], int max, int *cnt, int depth)
{
    if (depth > 12 || *cnt >= max) return 0;
    fs_entry *ents = NULL; int n = 0;
    if (fs_list(dir, &ents, &n) < 0) return -1;
    for (int i = 0; i < n && *cnt < max; i++) {
        if (is_hidden(ents[i].name)) continue;
        char p[PATH_MAX];
        join(p, sizeof(p), dir, ents[i].name);
        if (strstr(ents[i].name, kw)) { strlcpy(out[*cnt], p, PATH_MAX); (*cnt)++; }
        if (ents[i].type == VN_DIR) sfind(p, kw, out, max, cnt, depth + 1);
    }
    free(ents);
    return 0;
}

/* ============================================================== 状态 */

enum { FOCUS_TREE, FOCUS_LIST };
enum { VIEW_DETAIL, VIEW_ICON, VIEW_BRIEF, VIEW_N };
enum { SORT_NAME, SORT_SIZE, SORT_TYPE, SORT_N };

static const char *VIEW_NAME[VIEW_N] = { "detail", "icons", "brief" };
static const char *SORT_NAME_T[SORT_N] = { "name", "size", "type" };

static char      g_cwd[PATH_MAX] = "/";
static fs_entry *g_ent;                 /* 当前目录条目（原始顺序） */
static int       g_n;
static int      *g_idx;                 /* 过滤 + 排序后的可见下标 */
static int       g_nv;
static u8       *g_mark;                /* 与 g_ent 平行：是否被标记 */
static int       g_sel, g_top;
static int       g_focus = FOCUS_LIST;
static int       g_view  = VIEW_DETAIL;
static int       g_sort  = SORT_NAME;
static int       g_show_hidden;
static char      g_filter[64];
static int       g_need_tree_rebuild = 1;

/* 目录树：展开状态存在**扁平数组之外**（g_exp[]），因为树每次重建，
 * 把"哪些目录是展开的"放在会被重建的结构里等于每次刷新都全部收起。 */
typedef struct {
    char path[PATH_MAX];
    char name[NAME_MAX];
    int  depth;
    u32  flags;          /* bit k = 第 k+1 级祖先不是最后一个孩子（要画竖线） */
    int  is_last;
    int  sub;            /* 还有子目录吗（决定画不画展开箭头） */
} tnode;

#define EXP_MAX 64
static char  g_exp[EXP_MAX][PATH_MAX];
static int   g_expn;

static tnode g_tr[TICKS_MAX];
static int   g_trn;
static int   g_tsel, g_ttop;

/* 模拟指针 */
static int g_ptr_on, g_ptr_r, g_ptr_c;

/* "退出"这件事既要能被键盘触发（q），也要能被指针点出来（标题栏的 [X] 和
 * 菜单里的 Quit）。用标志位而不是 goto —— 动作函数分散在几百行之外，
 * 从一个深层调用里 goto 到 main 的标签是不该出现的写法。 */
static int g_quit;

static int exp_find(const char *path)
{
    for (int i = 0; i < g_expn; i++) if (!strcmp(g_exp[i], path)) return i;
    return -1;
}

static void exp_add(const char *path)
{
    if (exp_find(path) >= 0 || g_expn >= EXP_MAX) return;
    strlcpy(g_exp[g_expn++], path, PATH_MAX);
}

static void exp_del(const char *path)
{
    usize l = strlen(path);
    for (int i = 0; i < g_expn; ) {
        if (!strcmp(g_exp[i], path) ||
            (!strncmp(g_exp[i], path, l) && g_exp[i][l] == '/')) {
            for (int j = i; j + 1 < g_expn; j++) strlcpy(g_exp[j], g_exp[j + 1], PATH_MAX);
            g_expn--;
        } else i++;
    }
}

/* ============================================================== 目录模型 */

static void clamp_sel(void);          /* 定义在下面（视图几何那一段之后） */

/* 列子目录（排序好）。返回个数。 */
static int list_subdirs(const char *path, char names[][NAME_MAX], int max)
{
    fs_entry *e = NULL; int n = 0;
    if (fs_list(path, &e, &n) < 0) return 0;
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (e[i].type != VN_DIR) continue;
        if (!g_show_hidden && is_hidden(e[i].name)) continue;
        strlcpy(names[k++], e[i].name, NAME_MAX);
    }
    free(e);
    for (int i = 0; i < k; i++)
        for (int j = i + 1; j < k; j++)
            if (strcasecmp(names[i], names[j]) > 0) {
                char t[NAME_MAX];
                strlcpy(t, names[i], NAME_MAX);
                strlcpy(names[i], names[j], NAME_MAX);
                strlcpy(names[j], t, NAME_MAX);
            }
    return k;
}

static void tree_walk(const char *dir, int depth, u32 flags)
{
    /* 深度上限 12：这一支是递归的，而用户栈只有 32KB（见下面对 static 缓冲
     * 的说明）。12 层目录嵌套对这台机器上的 ramfs 已经远超实际需要。 */
    if (g_trn >= TICKS_MAX || depth > 12) return;

    /* 子目录名单放**静态**缓冲，不放栈上。
     * 用户栈是硬上限 32KB（include/reynux/kernel.h: USTACK_PAGES=8，内核没有
     * 按需增长），而这个函数是递归的。第一版把它写成栈上的
     * `char names[64][NAME_MAX]`（8KB/帧），深度 4 层就把栈打穿，
     * 现象是启动瞬间用户态 #PF —— 串口上只有一行
     *     [reynux] pid 5: 用户态异常 int=14(sig 11) rip=...
     * 从这一行完全看不出跟"列个目录"有关。
     * 递归会覆写静态缓冲，所以每一轮先把当前项拷进 cur 再用。 */
    static char names[64][NAME_MAX];

    int k = list_subdirs(dir, names, 64);
    for (int i = 0; i < k && g_trn < TICKS_MAX; i++) {
        char cur[NAME_MAX];
        strlcpy(cur, names[i], sizeof(cur));      /* 递归会覆写 names，先拷走 */

        char p[PATH_MAX];
        join(p, sizeof(p), dir, cur);
        int last = (i == k - 1);
        char probe[2][NAME_MAX];
        int sub = (list_subdirs(p, probe, 2) > 0);

        tnode *t = &g_tr[g_trn++];
        strlcpy(t->path, p, PATH_MAX);
        strlcpy(t->name, cur, NAME_MAX);
        t->depth = depth;
        t->flags = flags;
        t->is_last = last;
        t->sub = sub;

        if (exp_find(p) >= 0)
            tree_walk(p, depth + 1, flags | (last ? 0u : (1u << (depth - 1))));
    }
}

static void tree_build(void)
{
    g_trn = 0;
    char probe[2][NAME_MAX];
    tnode *r = &g_tr[g_trn++];
    strlcpy(r->path, "/", PATH_MAX);
    strlcpy(r->name, "/", NAME_MAX);
    r->depth = 0; r->flags = 0; r->is_last = 1;
    r->sub = (list_subdirs("/", probe, 2) > 0);
    tree_walk("/", 1, 0);
    if (g_tsel >= g_trn) g_tsel = g_trn ? g_trn - 1 : 0;
    if (g_tsel < 0) g_tsel = 0;
    g_need_tree_rebuild = 0;
}

static int tree_find(const char *path)
{
    for (int i = 0; i < g_trn; i++) if (!strcmp(g_tr[i].path, path)) return i;
    return -1;
}

/* 把 cwd 的每一级祖先都展开，然后选中它 —— 这样"在右窗格进了一个
 * 很深的目录"之后，左树的当前位置不会和它脱节。 */
static void tree_reveal(const char *path)
{
    char buf[PATH_MAX];
    strlcpy(buf, path, sizeof(buf));
    /* 逐段展开：/a → /a/b → /a/b/c */
    for (usize i = 1; buf[i]; i++) {
        if (buf[i] == '/') {
            buf[i] = 0;
            exp_add(buf);
            buf[i] = '/';
        }
    }
    exp_add(buf);                 /* 自己也展开（进入目录时子目录可见） */
    tree_build();
    int idx = tree_find(path);
    if (idx >= 0) {
        g_tsel = idx;
        if (g_tsel < g_ttop) g_ttop = g_tsel;
        int rows = Y_BODY1 - Y_BODY0 + 1;
        if (g_tsel >= g_ttop + rows) g_ttop = g_tsel - rows + 1;
        if (g_ttop < 0) g_ttop = 0;
    }
}

/* ---------------------------------------------------------------- 列表 */

static int cmp_entry(const void *a, const void *b, int mode)
{
    const fs_entry *x = a, *y = b;
    int dx = ent_is_dir(x), dy = ent_is_dir(y);
    if (dx != dy) return dy - dx;                 /* 目录在前 */

    if (mode == SORT_SIZE) {
        long sx = fs_size(x->name), sy = fs_size(y->name);
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        if (sx != sy) return (sx < sy) ? 1 : -1;  /* 大的在前 */
    } else if (mode == SORT_TYPE) {
        const char *ex = path_ext(x->name), *ey = path_ext(y->name);
        int c = strcasecmp(ex, ey);
        if (c) return c;
    }
    return strcasecmp(x->name, y->name);
}

static void list_sort(void)
{
    /* 插入排序：目录条目最多几百个，而且顺序基本已经是对的 */
    for (int i = 1; i < g_nv; i++) {
        int v = g_idx[i], j = i - 1;
        while (j >= 0 && cmp_entry(&g_ent[g_idx[j]], &g_ent[v], g_sort) > 0) {
            g_idx[j + 1] = g_idx[j];
            j--;
        }
        g_idx[j + 1] = v;
    }
}

static void list_apply(void)
{
    g_nv = 0;
    for (int i = 0; i < g_n; i++) {
        if (!g_show_hidden && is_hidden(g_ent[i].name)) continue;
        if (g_filter[0]) {
            /* 大小写不敏感的子串匹配 —— 用一份小写副本比现场写一个
             * strcasestr 更容易看懂 */
            char a[NAME_MAX], b[64];
            strlcpy(a, g_ent[i].name, sizeof(a));
            strlcpy(b, g_filter, sizeof(b));
            for (int k = 0; a[k]; k++) a[k] = (char)to_lower((u8)a[k]);
            for (int k = 0; b[k]; k++) b[k] = (char)to_lower((u8)b[k]);
            if (!strstr(a, b)) continue;
        }
        g_idx[g_nv++] = i;
    }
    list_sort();
    if (g_sel >= g_nv) g_sel = g_nv ? g_nv - 1 : 0;
    if (g_sel < 0) g_sel = 0;
}

/* 重新读目录；尽量把选择停在同一个名字上（刷新/操作之后不该跳走） */
static void list_load(const char *keep_name)
{
    fs_entry *ents = NULL; int n = 0;
    if (fs_list(g_cwd, &ents, &n) < 0) {
        msgf(1, "Cannot read %s", g_cwd);
        return;
    }
    if (n > MAX_ENT) n = MAX_ENT;

    if (g_ent) free(g_ent);
    if (g_mark) free(g_mark);
    if (g_idx) free(g_idx);
    g_ent = ents; g_n = n;
    g_mark = calloc((usize)(n ? n : 1), 1);
    g_idx  = malloc(sizeof(int) * (usize)(n ? n : 1));
    if (!g_mark || !g_idx) oom();

    list_apply();

    if (keep_name && keep_name[0]) {
        for (int v = 0; v < g_nv; v++)
            if (!strcmp(g_ent[g_idx[v]].name, keep_name)) { g_sel = v; break; }
    }
    clamp_sel();
}

static const fs_entry *cur_ent(void)
{
    if (g_nv == 0 || g_sel < 0 || g_sel >= g_nv) return NULL;
    return &g_ent[g_idx[g_sel]];
}

static int cur_path(char *out, usize cap)
{
    const fs_entry *e = cur_ent();
    if (!e) { out[0] = 0; return -1; }
    join(out, cap, g_cwd, e->name);
    return 0;
}

/* 标记了哪些（按可见序号） */
static int mark_count(void)
{
    int c = 0;
    for (int i = 0; i < g_n; i++) if (g_mark[i]) c++;
    return c;
}

/* ------------------------------------------------------- 视图几何 */

/* 每种视图每屏能放几项、以及"第几行"这个概念（滚动条要用行数算） */
typedef struct { int cols, rows_per_item; } vgeom;

static vgeom view_geom(void)
{
    vgeom g;
    int rows = Y_BODY1 - Y_BODY0 + 1;      /* 16 */
    if (g_view == VIEW_ICON) {
        g.cols = 5;
        g.rows_per_item = 3;               /* 两行图标 + 一行名字 */
        g.cols = 5;
    } else if (g_view == VIEW_BRIEF) {
        g.cols = 3;
        g.rows_per_item = 1;
    } else {
        g.cols = 1;
        g.rows_per_item = 1;
    }
    (void)rows;
    return g;
}

static int vis_rows(void) { return Y_BODY1 - Y_BODY0 + 1; }

static int per_screen(void)
{
    vgeom g = view_geom();
    if (g_view == VIEW_ICON) return g.cols * (vis_rows() / g.rows_per_item);
    if (g_view == VIEW_BRIEF) return g.cols * vis_rows();
    return vis_rows();
}

static int total_rows_for(int nv)
{
    if (g_view == VIEW_ICON) return (nv + 4) / 5;
    if (g_view == VIEW_BRIEF) return (nv + 2) / 3;
    return nv;
}

static inline int item_row(int vi)
{
    if (g_view == VIEW_ICON) return vi / 5;
    if (g_view == VIEW_BRIEF) return vi / 3;
    return vi;
}

static inline int item_col(int vi)
{
    if (g_view == VIEW_ICON) return vi % 5;
    if (g_view == VIEW_BRIEF) return vi % 3;
    return 0;
}

static void clamp_sel(void)
{
    int ps = per_screen();
    int cols = view_geom().cols;
    if (g_nv == 0) { g_sel = 0; g_top = 0; return; }
    if (g_sel < 0) g_sel = 0;
    if (g_sel >= g_nv) g_sel = g_nv - 1;

    /* 图标/简要视图按"整列"滚动：g_top 必须对齐到列宽的整数倍，
     * 否则每滚一格整片图标都会横着挪一下 —— 那不是滚动的感觉。 */
    g_top = (g_top / cols) * cols;
    if (g_sel < g_top) g_top = (g_sel / cols) * cols;
    while (g_sel >= g_top + ps) g_top += cols;

    int max_top = g_nv - ps;
    if (max_top < 0) max_top = 0;
    max_top = (max_top / cols) * cols;
    if (g_top > max_top) g_top = max_top;
    if (g_top < 0) g_top = 0;
}

/* ============================================================== 绘制 */

static void item_colors(const fs_entry *e, int selected, u8 *fg, u8 *bg)
{
    if (selected) { *fg = A_SEL_FG; *bg = A_SEL_BG; return; }
    *bg = A_WIN_BG;
    if (ent_is_dir(e))         *fg = A_DIR_FG;
    else if (ent_is_pkg(e))    *fg = A_PKG_FG;
    else if (e->type == VN_DEV) *fg = A_DEV_FG;
    else if (ent_is_exec(e))   *fg = A_EXEC_FG;
    else                       *fg = A_WIN_FG;
    if (is_hidden(e->name))    *fg = A_HID_FG;
}

static const char *type_name(const fs_entry *e)
{
    if (ent_is_dir(e)) return "dir";
    if (e->type == VN_DEV) return "dev";
    if (ent_is_pkg(e)) return "package";
    if (ent_is_exec(e)) return "exec";
    return "text";
}

/* 图标：两行 5 列的"点阵"图案。形状 + 颜色一起承担类型区分的工作 ——
 * 只有 2x5 个格子时，光靠形状是不够的（file 和 exec 的轮廓本来就接近）。 */
static const u16 ICON_DIR[2][5] = {
    { G_DNH, G_DNH, G_DNH, G_DNH, G_DNH },
    { G_FULL, G_FULL, G_FULL, G_FULL, G_FULL },
};
static const u16 ICON_FILE[2][5] = {
    { G_FULL, G_UPH, G_UPH, G_UPH, G_FULL },
    { G_FULL, G_DNH, G_DNH, G_DNH, G_FULL },
};
static const u16 ICON_EXEC[2][5] = {
    { G_FULL, G_UPH, G_UPH, G_UPH, G_FULL },
    { G_FULL, G_FULL, G_FULL, G_FULL, G_FULL },
};
static const u16 ICON_PKG[2][5] = {
    { G_SH1, G_SH2, G_SH2, G_SH2, G_SH1 },
    { G_SH2, G_SH3, G_SH3, G_SH3, G_SH2 },
};
static const u16 ICON_DEV[2][5] = {
    { G_FULL, G_FULL, G_FULL, G_FULL, G_FULL },
    { G_LH, G_LH, G_LH, G_LH, G_LH },
};

static const u16 (*icon_for(const fs_entry *e))[5]
{
    if (ent_is_dir(e)) return ICON_DIR;
    if (e->type == VN_DEV) return ICON_DEV;
    if (ent_is_pkg(e)) return ICON_PKG;
    if (ent_is_exec(e)) return ICON_EXEC;
    return ICON_FILE;
}

/* ------------------------------------------------------------ 窗口骨格 */

#define MENU_N 6
static const char *MENU_NAME[MENU_N] = { "File", "Edit", "View", "Go", "Tools", "Help" };
static int MENU_X[MENU_N];
static int MENU_HIT[MENU_N];      /* 命中用右边界 */

static void menu_layout(void)
{
    int x = 3;
    for (int i = 0; i < MENU_N; i++) {
        MENU_X[i] = x;
        x += (int)strlen(MENU_NAME[i]);
        MENU_HIT[i] = x;          /* [MENU_X, MENU_HIT) 命中 */
        x += 3;
    }
}

static void draw_titlebar(void)
{
    fb_h(Y_TITLE, WIN_X0, WIN_X1, ' ', A_TITLE_FG, A_TITLE_BG);
    fb_g(Y_TITLE, WIN_X0, G_DTL, A_FRAME_FG, A_TITLE_BG);
    fb_g(Y_TITLE, WIN_X1, G_DTR, A_FRAME_FG, A_TITLE_BG);

    char t[96];
    snprintf(t, sizeof(t), "  ReyaiOS File Manager %s   %s", REYAI_VERSION, g_cwd);
    /* 标题栏里塞一个点阵小方块当"程序图标" —— 反正这个字形是现成的 */
    fb_g(Y_TITLE, 3, G_FULL, A_TITLE_FG, A_TITLE_BG);
    fb_g(Y_TITLE, 4, G_SH3, A_TITLE_FG, A_TITLE_BG);
    fb_txt(Y_TITLE, 6, t, A_TITLE_FG, A_TITLE_BG);

    /* 右上角三个按钮：最小化/最大化/关闭。用指针点得到。 */
    static const char *BTN[3] = { "[_]", "[O]", "[X]" };
    int x = 68;
    for (int i = 0; i < 3; i++) {
        fb_txt(Y_TITLE, x, BTN[i], A_TITLE_FG, A_TITLE_BG);
        x += 4;
    }
}

static void draw_menubar(void)
{
    fb_h(Y_MENU, WIN_X0, WIN_X1, ' ', A_MENU_FG, A_MENU_BG);
    fb_g(Y_MENU, WIN_X0, G_DVL, A_FRAME_FG, A_MENU_BG);
    fb_g(Y_MENU, WIN_X1, G_DVL, A_FRAME_FG, A_MENU_BG);
    for (int i = 0; i < MENU_N; i++)
        fb_txt(Y_MENU, MENU_X[i], MENU_NAME[i], A_MENU_FG, A_MENU_BG);
    char v[32];
    snprintf(v, sizeof(v), "%s view", VIEW_NAME[g_view]);
    fb_txt(Y_MENU, 70, v, A_MENU_FG, A_MENU_BG);
}

static void draw_frame(void)
{
    /* 窗口背景先铺满 */
    for (int r = WIN_Y0; r <= WIN_Y1; r++)
        fb_h(r, WIN_X0, WIN_X1, ' ', A_WIN_FG, A_WIN_BG);

    draw_titlebar();
    draw_menubar();

    /* 第 3 行：菜单栏与内容区之间的分隔（双线，带一个下接竖隔板） */
    fb_g(Y_SPLIT, WIN_X0, G_DTL_T, A_FRAME_FG, A_FRAME_BG);
    fb_h(Y_SPLIT, WIN_X0 + 1, SPLIT_X - 1, G_DHL, A_FRAME_FG, A_FRAME_BG);
    fb_g(Y_SPLIT, SPLIT_X, G_DTD, A_FRAME_FG, A_FRAME_BG);
    fb_h(Y_SPLIT, SPLIT_X + 1, WIN_X1 - 1, G_DHL, A_FRAME_FG, A_FRAME_BG);
    fb_g(Y_SPLIT, WIN_X1, G_DTR_T, A_FRAME_FG, A_FRAME_BG);

    /* 内容区两侧的竖边 + 中间隔板 */
    for (int r = Y_HEAD; r <= Y_BODY1; r++) {
        fb_g(r, WIN_X0, G_DVL, A_FRAME_FG, A_FRAME_BG);
        fb_g(r, WIN_X1, G_DVL, A_FRAME_FG, A_FRAME_BG);
        fb_g(r, SPLIT_X, G_VL, A_FRAME_FG, A_FRAME_BG);
    }

    /* 第 21 行：内容区下沿 */
    fb_g(Y_MID, WIN_X0, G_DTL_T, A_FRAME_FG, A_FRAME_BG);
    fb_h(Y_MID, WIN_X0 + 1, SPLIT_X - 1, G_HL, A_FRAME_FG, A_FRAME_BG);
    fb_g(Y_MID, SPLIT_X, G_TU, A_FRAME_FG, A_FRAME_BG);
    fb_h(Y_MID, SPLIT_X + 1, WIN_X1 - 1, G_HL, A_FRAME_FG, A_FRAME_BG);
    fb_g(Y_MID, WIN_X1, G_DTR_T, A_FRAME_FG, A_FRAME_BG);

    /* 下三行的左右边 */
    for (int r = Y_INFO; r <= Y_HINT; r++) {
        fb_g(r, WIN_X0, G_DVL, A_FRAME_FG, A_FRAME_BG);
        fb_g(r, WIN_X1, G_DVL, A_FRAME_FG, A_FRAME_BG);
    }

    /* 底边 */
    fb_g(Y_BOTTOM, WIN_X0, G_DBL, A_FRAME_FG, A_FRAME_BG);
    fb_h(Y_BOTTOM, WIN_X0 + 1, WIN_X1 - 1, G_DHL, A_FRAME_FG, A_FRAME_BG);
    fb_g(Y_BOTTOM, WIN_X1, G_DBR, A_FRAME_FG, A_FRAME_BG);
}

/* ------------------------------------------------------------ 目录树 */

static void draw_tree(void)
{
    int rows = vis_rows();
    for (int r = Y_BODY0; r <= Y_BODY1; r++)
        fb_h(r, TREE_X0, TREE_X1, ' ', A_WIN_FG, A_WIN_BG);

    /* 窗格标题 */
    fb_h(Y_HEAD, TREE_X0, TREE_X1, G_HL, A_FRAME_FG, A_WIN_BG);
    fb_txt(Y_HEAD, TREE_X0 + 1, " Directories ", A_FRAME_FG, A_WIN_BG);

    for (int i = 0; i < rows; i++) {
        int ti = g_ttop + i;
        if (ti >= g_trn) break;
        tnode *t = &g_tr[ti];
        int r = Y_BODY0 + i;
        int sel = (ti == g_tsel && g_focus == FOCUS_TREE);

        u8 fg = A_DIR_FG, bg = A_WIN_BG;
        if (sel) { fg = A_SEL_FG; bg = A_SEL_BG; }
        /* 选中行要整行铺底色（不能只给字符上色，那样只有字在亮） */
        fb_h(r, TREE_X0, TREE_X1, ' ', fg, bg);

        int x = TREE_X0;
        for (int d = 1; d <= t->depth - 1; d++) {
            fb_g(r, x, (t->flags >> (d - 1)) & 1 ? G_VL : ' ', fg, bg);
            fb_g(r, x + 1, ' ', fg, bg);
            x += 2;
        }
        if (t->depth >= 1) {
            fb_g(r, x, t->is_last ? G_BL : G_TL_T, fg, bg);
            fb_g(r, x + 1, G_HL, fg, bg);
            x += 2;
        }
        int expanded = (t->depth == 0) || (exp_find(t->path) >= 0);
        fb_g(r, x, t->sub ? (expanded ? G_ADN : G_AR) : G_MDOT, fg, bg);
        x += 2;
        fb_txt(r, x, t->name, fg, bg);
    }
}

/* ------------------------------------------------------------ 列表 */

static void draw_detail_row(int row, int vi)
{
    const fs_entry *e = &g_ent[g_idx[vi]];
    int sel = (vi == g_sel && g_focus == FOCUS_LIST);
    u8 fg, bg;
    item_colors(e, sel, &fg, &bg);
    fb_h(row, LIST_X0, LIST_X1 - 1, ' ', fg, bg);

    char line[LIST_TEXT_W + 1];
    memset(line, ' ', LIST_TEXT_W);
    line[LIST_TEXT_W] = 0;

    line[0] = g_mark[g_idx[vi]] ? '*' : ' ';

    char nm[NAME_MAX + 4];
    const char *suf = ent_is_dir(e) ? "/" : (ent_is_exec(e) ? "*" :
                      (e->type == VN_DEV ? "@" : ""));
    snprintf(nm, sizeof(nm), "%s%s", e->name, suf);
    usize nl = strlen(nm);
    if (nl > 23) { nl = 23; nm[22] = '~'; nm[23] = 0; }
    memcpy(line + 2, nm, nl);

    char sz[24];
    if (ent_is_dir(e)) {
        /* 目录的大小要递归算，而这一行是每个条目都要画的 —— 绝不能在这里
         * 算目录总大小（那会让画一次列表变成几百次遍历）。详情视图只标
         * "<dir>"，真正的递归大小交给 z 键和属性对话框按需算。 */
        strlcpy(sz, "<dir>", sizeof(sz));
    } else {
        char b[24];
        fmt_size((u64)(e->size), b, sizeof(b));
        strlcpy(sz, b, sizeof(sz));
    }
    usize sl = strlen(sz);
    if (sl > 8) { sl = 8; sz[8] = 0; }
    memcpy(line + 26 + (8 - sl), sz, sl);

    const char *tn = type_name(e);
    usize tl = strlen(tn);
    if (tl > 7) tl = 7;
    memcpy(line + 35, tn, tl);

    const char *st = "";
    if (ent_is_pkg(e)) {
        char p[PATH_MAX], pn[NAME_MAX];
        join(p, sizeof(p), g_cwd, e->name);
        if (rpkg_name_of(e->name, pn, sizeof(pn)) == 0)
            st = rpkg_installed(pn) ? "installed" : "available";
    } else if (is_hidden(e->name)) st = "hidden";
    usize stl = strlen(st);
    if (stl > 10) stl = 10;
    memcpy(line + 43, st, stl);

    fb_txt(row, LIST_X0, line, fg, bg);
}

static void draw_icon_cell(int row, int vi)
{
    const fs_entry *e = &g_ent[g_idx[vi]];
    int sel = (vi == g_sel && g_focus == FOCUS_LIST);
    u8 fg, bg;
    item_colors(e, sel, &fg, &bg);
    if (is_hidden(e->name) && !sel) fg = A_HID_FG;

    int cellw = 10;
    int x0 = LIST_X0 + (vi % 5) * cellw;
    for (int k = 0; k < 3; k++) fb_h(row + k, x0, x0 + cellw - 1, ' ', fg, bg);

    const u16 (*ic)[5] = icon_for(e);
    for (int k = 0; k < 2; k++)
        for (int c = 0; c < 5; c++)
            fb_g(row + k, x0 + 1 + c, ic[k][c], fg, bg);

    char nm[12];
    strlcpy(nm, e->name, sizeof(nm));
    if (strlen(e->name) > 9) { strlcpy(nm, e->name, 10); nm[9] = '~'; nm[10] = 0; }
    fb_txt(row + 2, x0, " ", fg, bg);
    fb_txt(row + 2, x0 + 1, nm, fg, bg);
}

static void draw_brief_cell(int row, int vi)
{
    const fs_entry *e = &g_ent[g_idx[vi]];
    int sel = (vi == g_sel && g_focus == FOCUS_LIST);
    u8 fg, bg;
    item_colors(e, sel, &fg, &bg);
    int x0 = LIST_X0 + (vi % 3) * 17;
    fb_h(row, x0, x0 + 16, ' ', fg, bg);
    char nm[20];
    const char *suf = ent_is_dir(e) ? "/" : (ent_is_exec(e) ? "*" : "");
    snprintf(nm, sizeof(nm), "%s%s", e->name, suf);
    if (strlen(nm) > 16) { nm[15] = '~'; nm[16] = 0; }
    fb_txt(row, x0, nm, fg, bg);
}

static void draw_scrollbar(void)
{
    int c = LIST_X1;
    int r0 = Y_BODY0, r1 = Y_BODY1;
    int span = r1 - r0 - 1;                 /* 去掉首尾箭头 */
    int total = total_rows_for(g_nv);
    int visible = (g_view == VIEW_DETAIL) ? vis_rows()
                : (g_view == VIEW_ICON) ? (vis_rows() / 3) : vis_rows();
    int top = item_row(g_top);

    fb_g(r0, c, G_AUP, A_FRAME_FG, A_WIN_BG);
    fb_g(r1, c, G_ADN, A_FRAME_FG, A_WIN_BG);
    if (span <= 0) return;

    int th = (total <= visible || total <= 0) ? span : (visible * span) / total;
    if (th < 1) th = 1;
    if (th > span) th = span;
    int pos = 0;
    int room = total - visible;
    if (room > 0 && span - th > 0) pos = (top * (span - th)) / room;
    if (pos < 0) pos = 0;
    if (pos > span - th) pos = span - th;

    for (int i = 0; i < span; i++) {
        int on = (i >= pos && i < pos + th);
        fb_g(r0 + 1 + i, c, on ? G_SH3 : G_SH1, A_FRAME_FG, A_WIN_BG);
    }
}

static void draw_list(void)
{
    /* 表头 */
    fb_h(Y_HEAD, LIST_X0, LIST_X1, ' ', A_WIN_FG, A_WIN_BG);
    if (g_view == VIEW_DETAIL) {
        fb_txt(Y_HEAD, LIST_X0, " Name                   Size     Type     Status",
               A_FRAME_FG, A_WIN_BG);
        /* 排序指示：▲/▼ 画在正在排序的列上（就是点阵三角形） */
        uintptr_t dummy = 0; (void)dummy;
        int col = (g_sort == SORT_NAME) ? LIST_X0 + 2
                : (g_sort == SORT_SIZE) ? LIST_X0 + 27 : LIST_X0 + 36;
        fb_g(Y_HEAD, col, (g_sort == SORT_SIZE) ? G_ADN : G_AUP,
             A_FRAME_FG, A_WIN_BG);
    } else {
        char t[80];
        const char *base = path_base(g_cwd);
        snprintf(t, sizeof(t), " %s   (%d items, %s view)",
                 g_cwd[1] ? base : "/", g_nv, VIEW_NAME[g_view]);
        fb_txt(Y_HEAD, LIST_X0, t, A_FRAME_FG, A_WIN_BG);
    }

    for (int r = Y_BODY0; r <= Y_BODY1; r++)
        fb_h(r, LIST_X0, LIST_X1 - 1, ' ', A_WIN_FG, A_WIN_BG);

    if (g_nv == 0) {
        const char *m = g_filter[0] ? "  (no match for filter)" : "  (empty)";
        fb_txt(Y_BODY0, LIST_X0, m, A_HID_FG, A_WIN_BG);
    } else if (g_view == VIEW_DETAIL) {
        int rows = vis_rows();
        for (int i = 0; i < rows; i++) {
            int vi = g_top + i;
            if (vi >= g_nv) break;
            draw_detail_row(Y_BODY0 + i, vi);
        }
    } else if (g_view == VIEW_ICON) {
        int rows = vis_rows() / 3, cols = 5;
        for (int rr = 0; rr < rows; rr++)
            for (int cc = 0; cc < cols; cc++) {
                int vi = g_top + rr * cols + cc;
                if (vi >= g_nv) break;
                draw_icon_cell(Y_BODY0 + rr * 3, vi);
            }
    } else {
        int rows = vis_rows(), cols = 3;
        for (int rr = 0; rr < rows; rr++)
            for (int cc = 0; cc < cols; cc++) {
                int vi = g_top + rr * cols + cc;
                if (vi >= g_nv) break;
                draw_brief_cell(Y_BODY0 + rr, vi);
            }
    }
    draw_scrollbar();
}

/* ------------------------------------------------------------ 下三行 */

static void draw_info(void)
{
    fb_h(Y_INFO, WIN_X0 + 1, WIN_X1 - 1, ' ', A_WIN_FG, A_WIN_BG);
    const fs_entry *e = cur_ent();
    char left[LIST_TEXT_W + 8];
    if (e) {
        char sz[24];
        if (ent_is_dir(e)) {
            u64 d = path_du(join_buf(g_cwd, e->name), 0);
            fmt_size(d, sz, sizeof(sz));
            char t[28];
            snprintf(t, sizeof(t), "%s (dir)", sz);
            strlcpy(sz, t, sizeof(sz));
        } else {
            fmt_size((u64)e->size, sz, sizeof(sz));
        }
        snprintf(left, sizeof(left), " %-24.24s %-10.10s %s",
                 e->name, type_name(e), sz);
    } else {
        strlcpy(left, " (nothing selected)", sizeof(left));
    }
    fb_txt(Y_INFO, WIN_X0 + 1, left, A_WIN_FG, A_WIN_BG);

    char right[64];
    fmt_clock(right, sizeof(right));
    char tail[80];
    snprintf(tail, sizeof(tail), "%d/%d  %d marked  %s",
             g_nv ? g_sel + 1 : 0, g_nv, mark_count(), right);
    fb_txt(Y_INFO, WIN_X1 - 1 - (int)strlen(tail), tail, A_WIN_FG, A_WIN_BG);
}

static void draw_msg(void)
{
    fb_h(Y_MSG, WIN_X0 + 1, WIN_X1 - 1, ' ', A_WIN_FG, A_WIN_BG);
    if (!g_msg[0]) return;
    fb_txt(Y_MSG, WIN_X0 + 1, g_msg, g_msg_err ? A_ERR_FG : A_MSG_FG, A_WIN_BG);
}

static void draw_hint(void)
{
    fb_h(Y_HINT, WIN_X0 + 1, WIN_X1 - 1, ' ', A_WIN_FG, A_WIN_BG);
    if (g_ptr_on) {
        fb_txt(Y_HINT, WIN_X0 + 1,
               " MOUSE: arrows move  Enter click  p/Esc leave   "
               "row/col shown in status", A_FRAME_FG, A_WIN_BG);
        return;
    }
    const char *h = " Enter Open  v View  e Edit  n New  d Del  c Copy  "
                    "I Install  Tab Pane  h Help  q Quit";
    fb_txt(Y_HINT, WIN_X0 + 1, h, A_FRAME_FG, A_WIN_BG);
}

static void draw_pointer(void)
{
    if (!g_ptr_on) return;
    int r = g_ptr_r, c = g_ptr_c;
    u16 cp = fb[r][c].cp;
    if (cp == ' ') cp = G_AR;
    fb_g(r, c, cp, A_PTR_FG, A_PTR_BG);
    g_park_r = r; g_park_c = c;
}

/* 屏幕左上角的"桌面"底色（窗口只占 1..79 列，第 80 列永远是墙外的空） */
static void draw_desktop(void)
{
    for (int r = 0; r < SCR_ROWS; r++)
        for (int c = UI_COLS; c < SCR_COLS; c++)
            fb[r][c].cp = ' ', fb[r][c].fg = A_DESK_FG, fb[r][c].bg = A_DESK_BG;
}

static void draw_all(void)
{
    if (g_need_tree_rebuild) tree_build();
    g_park_r = -1; g_park_c = -1;
    draw_desktop();
    draw_frame();
    draw_tree();
    draw_list();
    draw_info();
    draw_msg();
    draw_hint();
    draw_pointer();
    if (g_park_r < 0) { g_park_r = Y_BOTTOM; g_park_c = UI_COLS; }
}

/* ============================================================== 命中测试 */

enum { HIT_NONE, HIT_BTN, HIT_MENU, HIT_TREE, HIT_LIST, HIT_SCROLL };

/* 指针在哪儿、点到了什么。*arg 的含义随返回值而定。 */
static int hit_test(int r, int c, int *arg)
{
    *arg = -1;
    if (r == Y_TITLE) {
        if (c >= 68 && c <= 70) { *arg = 0; return HIT_BTN; }
        if (c >= 72 && c <= 74) { *arg = 1; return HIT_BTN; }
        if (c >= 76 && c <= 78) { *arg = 2; return HIT_BTN; }
        return HIT_NONE;
    }
    if (r == Y_MENU) {
        for (int i = 0; i < MENU_N; i++)
            if (c >= MENU_X[i] && c < MENU_HIT[i]) { *arg = i; return HIT_MENU; }
        return HIT_NONE;
    }
    if (r >= Y_BODY0 && r <= Y_BODY1) {
        if (c >= TREE_X0 && c <= TREE_X1) {
            int ti = g_ttop + (r - Y_BODY0);
            if (ti < g_trn) { *arg = ti; return HIT_TREE; }
            return HIT_NONE;
        }
        if (c == LIST_X1) { *arg = r - Y_BODY0; return HIT_SCROLL; }
        if (c >= LIST_X0 && c < LIST_X1) {
            int row = r - Y_BODY0;
            int vi;
            if (g_view == VIEW_DETAIL)      vi = g_top + row;
            else if (g_view == VIEW_ICON)   vi = g_top + (row / 3) * 5 + (c - LIST_X0) / 10;
            else                            vi = g_top + row * 3 + (c - LIST_X0) / 17;
            if (vi >= 0 && vi < g_nv) { *arg = vi; return HIT_LIST; }
            return HIT_NONE;
        }
    }
    return HIT_NONE;
}

/* ============================================================== 对话框 */
/*
 * 对话框走**阻塞**模型：画一次底图 → 叠上对话框 → 自己读键直到关闭。
 * 每个对话框的按键处理就写在它自己的函数里，不需要一个跨帧的状态机，
 * 也不需要"当前模态是谁"这类全局判断。代价是对话框里没法跑动画
 * （这里也不需要）。
 */

typedef struct {
    int  x0, y0, x1, y1;
    const char *title;
    /* 按钮 */
    int  nbtn;
    const char *blabel[2];
    int  bx[2], bw[2], focus;
    /* 输入框 */
    int  ienable;
    char *buf;
    usize cap;
    int  pos, len;
    const char *ilabel;
    /* 文本 */
    char **lines;
    int  nlines, top;
    int  result;               /* 0/1 = 按了第几个按钮，-1 = 取消 */
} dlg;

static void dlg_geom(dlg *d, int w, int h)
{
    d->x0 = (UI_COLS - w) / 2;
    d->y0 = (SCR_ROWS - h) / 2;
    if (d->y0 < 2) d->y0 = 2;
    d->x1 = d->x0 + w - 1;
    d->y1 = d->y0 + h - 1;
}

static void dlg_draw(dlg *d)
{
    /* 底图已经画好（含指针），这里只叠对话框：投影 → 框 → 标题 → 内容 */
    fb_shadow(d->y0, d->x0, d->y1, d->x1);
    fb_box(d->y0, d->x0, d->y1, d->x1, 1, C_BLACK, A_DLG_BG);
    for (int r = d->y0 + 1; r <= d->y1 - 1; r++)
        fb_h(r, d->x0 + 1, d->x1 - 1, ' ', A_DLG_FG, A_DLG_BG);

    char t[96];
    snprintf(t, sizeof(t), " %s ", d->title);
    fb_txt(d->y0, d->x0 + 3, t, C_BLUE, A_DLG_BG);

    int by = d->y1 - 1;
    int content_bottom = by - 1;

    if (d->nbtn > 0) {
        int x = d->x1 - 2;
        for (int i = d->nbtn - 1; i >= 0; i--) {
            char b[24];
            snprintf(b, sizeof(b), "[ %s ]", d->blabel[i]);
            int w = (int)strlen(b);
            x -= w;
            d->bx[i] = x; d->bw[i] = w;
            int foc = (i == d->focus);
            for (int k = 0; k < w; k++)
                fb_g(by, x + k, k == 0 ? G_LH : (k == w - 1 ? G_RH : ' '),
                     foc ? A_DLG_SEL_FG : A_DLG_FG,
                     foc ? A_DLG_SEL_BG : A_DLG_BG);
            fb_txt(by, x + 1, b + 1, foc ? A_DLG_SEL_FG : A_DLG_FG,
                   foc ? A_DLG_SEL_BG : A_DLG_BG);
            x -= 2;
        }
    }

    if (d->lines) {
        int rows = content_bottom - (d->y0 + 1) + 1;
        for (int i = 0; i < rows; i++) {
            int li = d->top + i;
            if (li >= d->nlines) break;
            fb_txt(d->y0 + 1 + i, d->x0 + 2, d->lines[li], A_DLG_FG, A_DLG_BG);
        }
        /* 右侧滚动指示：内容比窗口长时用点阵条表示位置 */
        if (d->nlines > rows && rows > 0) {
            int c = d->x1 - 1;
            int th = (rows * rows) / d->nlines;
            if (th < 1) th = 1;
            int room = d->nlines - rows;
            int pos = room > 0 ? (d->top * (rows - th)) / room : 0;
            for (int i = 0; i < rows; i++)
                fb_g(d->y0 + 1 + i, c, (i >= pos && i < pos + th) ? G_SH3 : G_SH1,
                     A_FRAME_FG, A_DLG_BG);
        }
    } else {
        /* 消息/输入：单块文字 */
        int r = d->y0 + 1;
        if (d->ilabel) {
            fb_txt(r, d->x0 + 3, d->ilabel, A_DLG_FG, A_DLG_BG);
            r += 2;
        }
        if (d->buf) {
            int fx = d->x0 + 3, fy = r;
            int fw = d->x1 - d->x0 - 5;
            for (int k = 0; k < fw; k++) fb_g(fy, fx + k, ' ', A_DLG_FG, C_WHITE);
            fb_h(fy, fx - 1, fx + fw, ' ', A_DLG_FG, C_BLACK);
            fb_g(fy, fx - 1, G_VL, A_DLG_FG, C_BLACK);
            fb_g(fy, fx + fw, G_VL, A_DLG_FG, C_BLACK);
            /* 文本（滚动显示，保证光标可见） */
            int show = d->pos > fw - 2 ? d->pos - (fw - 2) : 0;
            for (int k = 0; k < fw && show + k < d->len; k++)
                fb_g(fy, fx + k, (u8)d->buf[show + k] < 0x80 ? d->buf[show + k] : '?',
                     A_DLG_FG, C_WHITE);
            /* 块状光标：屏幕上就是一个白底黑字的方块（VGA 不支持反显，
             * 所以"反显"要用交换前景背景来实现） */
            int cxp = fx + (d->pos - show);
            if (cxp < fx + fw) {
                u16 ch = (d->pos < d->len) ? (u8)d->buf[d->pos] : ' ';
                if (ch >= 0x80) ch = '?';
                fb_g(fy, cxp, ch, C_WHITE, C_BLACK);
            }
            g_park_r = fy; g_park_c = cxp < fx + fw ? cxp : fx + fw - 1;
        }
        if (d->ilabel == NULL && d->buf == NULL) { /* 纯消息：内容由调用方写 */ }
    }
}

/* 按钮命中（指针） */
static int dlg_btn_at(dlg *d, int r, int c)
{
    if (r != d->y1 - 1) return -1;
    for (int i = 0; i < d->nbtn; i++)
        if (c >= d->bx[i] && c < d->bx[i] + d->bw[i]) return i;
    return -1;
}

static void ptr_clamp_box(dlg *d, int dr, int dc)
{
    g_ptr_r += dr;
    g_ptr_c += dc;
    int lo_r = d ? d->y0 : 1, hi_r = d ? d->y1 : SCR_ROWS - 1;
    int lo_c = d ? d->x0 : 1, hi_c = d ? d->x1 : UI_COLS;
    if (g_ptr_r < lo_r) g_ptr_r = lo_r;
    if (g_ptr_r > hi_r) g_ptr_r = hi_r;
    if (g_ptr_c < lo_c) g_ptr_c = lo_c;
    if (g_ptr_c > hi_c) g_ptr_c = hi_c;
}

/* 对话框统一取键：
 *   >=0      键盘键值
 *   -1       指针点了"取消"（调用方自行处理）
 *   -2       指针只是移动了 / 开关了指针模式 —— 重画即可
 *   -3       输入源断了
 *   -10-i    指针点了第 i 个按钮
 */
static int dlg_key(dlg *d)
{
    for (;;) {
        if (g_ptr_on) {
            int k = tty_key();
            if (k == KEY_UP)    { ptr_clamp_box(d, -1, 0); return -2; }
            if (k == KEY_DOWN)  { ptr_clamp_box(d, 1, 0);  return -2; }
            if (k == KEY_LEFT)  { ptr_clamp_box(d, 0, -1); return -2; }
            if (k == KEY_RIGHT) { ptr_clamp_box(d, 0, 1);  return -2; }
            if (k == 27 || k == 'p') { g_ptr_on = 0; return -2; }
            if (k == '\r' || k == '\n' || k == ' ') {
                int b = dlg_btn_at(d, g_ptr_r, g_ptr_c);
                if (b >= 0) return -10 - b;
                continue;                 /* 点在空白处：不做事 */
            }
            if (k == -1000) return -3;
            if (k < 0) continue;
            /* 指针开着时的其它键：照常按键盘语义处理（好让用户不必先关指针） */
            return k;
        }
        int k = tty_key();
        if (k == -1000) return -3;
        return k;
    }
}

/* 消息框（一个 OK） */
static void dlg_info(const char *title, const char *text, int is_err)
{
    dlg d; memset(&d, 0, sizeof(d));
    d.title = title;
    d.nbtn = 1; d.blabel[0] = "OK";
    /* 按行拆（最多 6 行），每行 ≥ 8 个空格缩进 */
    static char lb[6][80];
    static char *lp[6];
    int n = 0;
    const char *p = text;
    while (*p && n < 6) {
        const char *nl = strchr(p, '\n');
        usize l = nl ? (usize)(nl - p) : strlen(p);
        if (l > 74) l = 74;
        memcpy(lb[n], p, l); lb[n][l] = 0; lp[n] = lb[n]; n++;
        if (!nl) break;
        p = nl + 1;
    }
    d.lines = lp; d.nlines = n;
    int w = 40;
    for (int i = 0; i < n; i++) { int l = (int)strlen(lp[i]) + 6; if (l > w) w = l; }
    if (w > 74) w = 74;
    dlg_geom(&d, w, n + 4);
    for (;;) {
        draw_all();
        dlg_draw(&d);
        if (is_err) fb_txt(d.y1 - 2, d.x0 + 3, "(error)", C_RED, A_DLG_BG);
        sc_flush();
        int k = dlg_key(&d);
        if (k == -3) return;
        if (k == -2) continue;
        if (k <= -10) return;
        if (k == 27 || k == '\r' || k == '\n' || k == ' ' || k == 'q') return;
    }
}

/* 确认框：返回 1 = 是 */
static int dlg_confirm(const char *title, const char *text)
{
    dlg d; memset(&d, 0, sizeof(d));
    d.title = title;
    d.nbtn = 2; d.blabel[0] = "Yes"; d.blabel[1] = "No"; d.focus = 0;
    static char lb[6][80];
    static char *lp[6];
    int n = 0;
    const char *p = text;
    while (*p && n < 6) {
        const char *nl = strchr(p, '\n');
        usize l = nl ? (usize)(nl - p) : strlen(p);
        if (l > 74) l = 74;
        memcpy(lb[n], p, l); lb[n][l] = 0; lp[n] = lb[n]; n++;
        if (!nl) break;
        p = nl + 1;
    }
    d.lines = lp; d.nlines = n;
    int w = 40;
    for (int i = 0; i < n; i++) { int l = (int)strlen(lp[i]) + 6; if (l > w) w = l; }
    if (w > 74) w = 74;
    dlg_geom(&d, w, n + 4);

    for (;;) {
        draw_all();
        dlg_draw(&d);
        sc_flush();
        int k = dlg_key(&d);
        if (k == -3) return 0;
        if (k == -2) continue;
        if (k <= -10) return (-10 - k) == 0;
        if (k == 27 || k == 'n' || k == 'N') return 0;
        if (k == '\r' || k == '\n' || k == 'y' || k == 'Y') return 1;
        if (k == '\t' || k == KEY_LEFT || k == KEY_RIGHT) {
            d.focus = !d.focus;
            continue;
        }
    }
}

/* 文本浏览（查看文件、帮助、安装输出都用它）。返回时 *topp 保留滚动位置。 */
static void dlg_text(const char *title, char **lines, int n, int *topp)
{
    dlg d; memset(&d, 0, sizeof(d));
    d.title = title;
    d.nbtn = 1; d.blabel[0] = "Close";
    d.lines = lines; d.nlines = n;
    d.top = topp ? *topp : 0;
    dlg_geom(&d, 74, 20);
    int rows = (d.y1 - 1) - (d.y0 + 1) + 1;

    for (;;) {
        draw_all();
        dlg_draw(&d);
        char hint[64];
        snprintf(hint, sizeof(hint), "line %d/%d", d.top + 1, n);
        fb_txt(d.y1 - 2, d.x0 + 3, hint, A_DLG_FG, A_DLG_BG);
        sc_flush();

        int k = dlg_key(&d);
        if (k == -3) break;
        if (k == -2) continue;
        if (k <= -10) break;
        if (k == 27 || k == 'q' || k == '\r' || k == '\n') break;
        else if (k == KEY_DOWN) { if (d.top + rows < n) d.top++; }
        else if (k == KEY_UP)   { if (d.top > 0) d.top--; }
        else if (k == KEY_PGDN || k == ' ') { d.top += rows; if (d.top > n - rows) d.top = n > rows ? n - rows : 0; }
        else if (k == KEY_PGUP) { d.top -= rows; if (d.top < 0) d.top = 0; }
        else if (k == KEY_HOME) d.top = 0;
        else if (k == KEY_END)  d.top = n > rows ? n - rows : 0;
        else if (k == 'g') { d.top = 0; }
    }
    if (topp) *topp = d.top;
}

/* 输入框：返回 1 = 确定（buf 里是结果），0 = 取消 */
static int dlg_input(const char *title, const char *label, char *buf, usize cap,
                     const char *preset)
{
    dlg d; memset(&d, 0, sizeof(d));
    d.title = title;
    d.nbtn = 2; d.blabel[0] = "OK"; d.blabel[1] = "Cancel"; d.focus = 0;
    d.ienable = 1;
    d.buf = buf; d.cap = cap;
    d.ilabel = label;
    strlcpy(buf, preset ? preset : "", cap);
    d.len = (int)strlen(buf);
    d.pos = d.len;
    dlg_geom(&d, 60, 7);

    for (;;) {
        draw_all();
        dlg_draw(&d);
        sc_flush();
        int k = dlg_key(&d);
        if (k == -3) return 0;
        if (k == -2) continue;
        if (k <= -10) return (-10 - k) == 0;
        if (k == 27) return 0;
        if (k == '\r' || k == '\n' || k == '\t') return 1;
        if (k == KEY_LEFT)  { if (d.pos > 0) d.pos--; continue; }
        if (k == KEY_RIGHT) { if (d.pos < d.len) d.pos++; continue; }
        if (k == KEY_HOME)  { d.pos = 0; continue; }
        if (k == KEY_END)   { d.pos = d.len; continue; }
        if (k == KEY_DEL) {
            if (d.pos < d.len) {
                for (int i = d.pos; i < d.len - 1; i++) buf[i] = buf[i + 1];
                d.len--;
            }
            continue;
        }
        if (k == 8 || k == 127) {
            if (d.pos > 0) {
                for (int i = d.pos - 1; i < d.len - 1; i++) buf[i] = buf[i + 1];
                d.pos--; d.len--;
            }
            continue;
        }
        if (k == 21) { buf[0] = 0; d.len = 0; d.pos = 0; continue; }
        if (k < 32 || k > 126) continue;
        if ((usize)d.len + 1 >= cap) continue;
        for (int i = d.len; i > d.pos; i--) buf[i] = buf[i - 1];
        buf[d.pos] = (char)k;
        d.pos++; d.len++;
        buf[d.len] = 0;
    }
}

/* ============================================================== 动作 */

enum {
    ACT_NONE, ACT_OPEN, ACT_NEWFILE, ACT_NEWDIR, ACT_RENAME, ACT_DELETE, ACT_QUIT,
    ACT_COPY, ACT_MOVE, ACT_MARK, ACT_ALL, ACT_PROPS,
    ACT_VDETAIL, ACT_VICON, ACT_VBRIEF, ACT_SORT, ACT_HIDDEN,
    ACT_UP, ACT_ROOT, ACT_GOTO, ACT_REFRESH,
    ACT_INSTALL, ACT_REMOVE, ACT_DUSIZE, ACT_SEARCH, ACT_FILTER, ACT_EDIT,
    ACT_VIEW, ACT_KEYS, ACT_ABOUT, ACT_POINTER, ACT_TREEOPEN,
};

static void force_repaint(void)
{
    /* 屏幕被别人写过（notepad/安装程序）之后，我们的"上一次画面"就是错的。
     * 把整个参照帧标成不可能相等的值，下一帧就全量重画。 */
    for (int r = 0; r < SCR_ROWS; r++)
        for (int c = 0; c < SCR_COLS; c++) {
            onscr[r][c].cp = 0xFFFF;
            onscr[r][c].fg = 0xFF;
            onscr[r][c].bg = 0xFF;
        }
}

static void back_to_list(const char *keep)
{
    list_load(keep);
    msg("", 0);
}

/* 交给外部程序跑（notepad），回来之后整屏重画 */
static int launch_tool(const char *argv0, const char *arg)
{
    force_repaint();
    printf("\x1b[2J\x1b[H");
    long pid = sys_fork();
    if (pid == 0) {
        char *av[3];
        av[0] = (char *)argv0;
        av[1] = (char *)arg;
        av[2] = NULL;
        if (arg) sys_exec(argv0, av);
        else     sys_exec(argv0, av);
        fprintf(STDERR_FILENO, "reyfm: cannot run %s\n", argv0);
        sys_exit(127);
    }
    u32 w = 0; int st = 0;
    sys_wait(&w, &st);
    force_repaint();
    return st;
}

static void act_open(void)
{
    const fs_entry *e = cur_ent();
    if (!e) return;
    if (ent_is_dir(e)) {
        char p[PATH_MAX];
        cur_path(p, sizeof(p));
        strlcpy(g_cwd, p, sizeof(g_cwd));
        fs_chdir(g_cwd);
        g_filter[0] = 0;
        tree_reveal(g_cwd);
        back_to_list(NULL);
        msgf(0, "Entered %s", g_cwd);
        return;
    }
    if (e->type == VN_DEV) { msg("This is a device node, not a file", 1); return; }

    /* .rpkg 用回车打开 = 问一句要不要装（和资源管理器的"双击安装包"一个意思） */
    if (ent_is_pkg(e)) {
        char p[PATH_MAX];
        cur_path(p, sizeof(p));
        if (dlg_confirm("Package", "Install this package now?")) {
            char out[2048];
            msg("Installing...", 0);
            rpkg_install_file(p, out, sizeof(out));
            back_to_list(e->name);
            dlg_info("Install output", out, 0);
            return;
        }
        return;
    }
    dlg_info("? ", "", 0);
}

static void act_view(void)
{
    const fs_entry *e = cur_ent();
    if (!e || ent_is_dir(e)) { msg("Select a file to view", 1); return; }
    char p[PATH_MAX];
    cur_path(p, sizeof(p));

    long fd = fs_open(p, O_RDONLY);
    if (fd < 0) { msg("Cannot open file", 1); return; }
    usize cap = 65536, len = 0;
    char *data = malloc(cap);
    if (!data) { fs_close((int)fd); msg("Out of memory", 1); return; }
    for (;;) {
        if (len + 1024 > cap) {
            cap *= 2;
            char *nb = realloc(data, cap);
            if (!nb) break;
            data = nb;
            if (cap > (2u << 20)) break;
        }
        long n = fs_read((int)fd, data + len, 1024);
        if (n <= 0) break;
        len += (usize)n;
        if (len + 1024 > cap) break;
    }
    fs_close((int)fd);
    data[len] = 0;

    /* 拆行（顺便把非可打印字节换成 '.'：屏幕上印控制字符只会毁掉界面） */
    int est = 1;
    for (usize i = 0; i < len; i++) if (data[i] == '\n') est++;
    char **lines = malloc(sizeof(char *) * (usize)est);
    if (!lines) { free(data); msg("Out of memory", 1); return; }
    int li = 0;
    char *q = data;
    while (li < est) {
        lines[li++] = q;
        char *nl = strchr(q, '\n');
        if (!nl) break;
        *nl = 0;
        for (char *t = q; t < nl; t++)
            if ((u8)*t < 0x20 || (u8)*t == 0x7F) *t = '.';
        q = nl + 1;
    }
    char title[PATH_MAX + 16];
    snprintf(title, sizeof(title), "View: %s", path_base(p));
    dlg_text(title, lines, li, NULL);
    free(lines);
    free(data);
    force_repaint();
}

static void act_new(int isdir)
{
    char name[NAME_MAX];
    if (!dlg_input(isdir ? "New directory" : "New file",
                   isdir ? "Directory name:" : "File name:", name, sizeof(name), ""))
        return;
    if (!name[0]) { msg("Empty name", 1); return; }
    char p[PATH_MAX];
    join(p, sizeof(p), g_cwd, name);
    if (fs_exists(p)) { msgf(1, "%s already exists", name); return; }
    int rc = isdir ? (int)sys_mkdir(p) : (int)fs_touch(p);
    back_to_list(NULL);
    tree_reveal(g_cwd);
    if (rc < 0) msgf(1, "Create failed: %s", name);
    else        msgf(0, "Created %s", name);
}

static void act_delete_one(const char *name)
{
    char p[PATH_MAX];
    join(p, sizeof(p), g_cwd, name);
    if (fs_isdir(p)) fs_remove_r(p);
    else             sys_unlink(p, 0);
}

static void act_delete(void)
{
    /* 有标记就批量删（每个都要过一遍确认）；否则删当前项 */
    int marked = mark_count();
    if (marked > 0) {
        char q[96];
        snprintf(q, sizeof(q), "Delete %d marked item(s)?", marked);
        if (!dlg_confirm("Delete", q)) { msg("Cancelled", 0); return; }
        int ok = 0;
        for (int i = 0; i < g_n; i++)
            if (g_mark[i]) { act_delete_one(g_ent[i].name); ok++; }
        back_to_list(NULL);
        tree_reveal(g_cwd);
        msgf(0, "Deleted %d item(s)", ok);
        return;
    }
    const fs_entry *e = cur_ent();
    if (!e) return;
    char q[NAME_MAX + 48];
    snprintf(q, sizeof(q), "Delete %s%s ?", e->name,
             ent_is_dir(e) ? " and everything inside it" : "");
    if (!dlg_confirm("Delete", q)) { msg("Cancelled", 0); return; }
    char keep[NAME_MAX];
    strlcpy(keep, e->name, sizeof(keep));
    act_delete_one(e->name);
    back_to_list(keep);
    tree_reveal(g_cwd);
    msgf(0, "Deleted %s", keep);
}

static void act_rename(void)
{
    const fs_entry *e = cur_ent();
    if (!e) return;
    if (ent_is_dir(e)) {
        /* 诚实地说清楚为什么不做：ramfs 没有 rename 原语，而"复制整棵树再删"
         * 在内存文件系统上是能做的 —— 但那不是改名，是搬家，失败在中间会
         * 留下半棵树。宁可不做，也不做一个会吃掉用户数据的改名。 */
        msg("Renaming a directory is not supported (ramfs has no rename)", 1);
        return;
    }
    char nn[NAME_MAX];
    if (!dlg_input("Rename", "New name:", nn, sizeof(nn), e->name)) return;
    if (!nn[0] || !strcmp(nn, e->name)) { msg("Cancelled", 0); return; }
    char src[PATH_MAX], dst[PATH_MAX];
    cur_path(src, sizeof(src));
    join(dst, sizeof(dst), g_cwd, nn);
    if (fs_exists(dst)) { msgf(1, "%s already exists", nn); return; }
    if (fs_copy_file(src, dst) < 0) { msg("Rename failed", 1); return; }
    if (sys_unlink(src, 0) < 0)     { msg("Renamed but old file stayed", 1); return; }
    back_to_list(nn);
    msgf(0, "Renamed to %s", nn);
}

static void act_copy_move(int ismove)
{
    int marked = mark_count();
    if (marked == 0) {
        const fs_entry *e = cur_ent();
        if (!e) return;
        if (ent_is_dir(e)) { msg("Copying directories is not supported yet", 1); return; }
    }
    char dst[PATH_MAX];
    if (!dlg_input(ismove ? "Move" : "Copy",
                   ismove ? "Move to (path or directory):" : "Copy to (path or directory):",
                   dst, sizeof(dst), g_cwd))
        return;
    if (!dst[0]) { msg("Cancelled", 0); return; }

    char real[PATH_MAX];
    if (path_abs_into(real, sizeof(real), dst, g_cwd) < 0) { msg("Bad path", 1); return; }

    int done = 0, fail = 0;
    if (marked > 0) {
        for (int i = 0; i < g_n; i++) {
            if (!g_mark[i]) continue;
            char src[PATH_MAX], tgt[PATH_MAX];
            join(src, sizeof(src), g_cwd, g_ent[i].name);
            if (fs_isdir(real)) join(tgt, sizeof(tgt), real, g_ent[i].name);
            else                strlcpy(tgt, real, sizeof(tgt));
            if (fs_copy_file(src, tgt) < 0) { fail++; continue; }
            if (ismove && sys_unlink(src, 0) < 0) { fail++; continue; }
            done++;
        }
        back_to_list(NULL);
    } else {
        const fs_entry *e = cur_ent();
        char keep[NAME_MAX];
        strlcpy(keep, e->name, sizeof(keep));
        char src[PATH_MAX], tgt[PATH_MAX];
        cur_path(src, sizeof(src));
        if (fs_isdir(real)) join(tgt, sizeof(tgt), real, keep);
        else                strlcpy(tgt, real, sizeof(tgt));
        if (fs_copy_file(src, tgt) < 0) { msg("Copy failed", 1); return; }
        if (ismove && sys_unlink(src, 0) < 0) { msg("Copied but source stayed", 1); return; }
        done = 1;
        back_to_list(keep);
    }
    msgf(fail ? 1 : 0, "%s %d item(s)%s", ismove ? "Moved" : "Copied", done,
         fail ? " (some failed)" : "");
}

static void act_props(void)
{
    const fs_entry *e = cur_ent();
    if (!e) return;
    char p[PATH_MAX];
    cur_path(p, sizeof(p));
    u64 size = 0; int type = 0;
    if (sys_fstat(p, &size, &type) < 0) { msg("Cannot stat", 1); return; }

    char sz[32], line[128], txt[512];
    int n = 0;
    n += snprintf(txt + n, sizeof(txt) - (usize)n, "Name:  %s\n", e->name);
    n += snprintf(txt + n, sizeof(txt) - (usize)n, "Path:  %s\n", p);
    n += snprintf(txt + n, sizeof(txt) - (usize)n, "Type:  %s\n", type_name(e));
    fmt_size(size, sz, sizeof(sz));
    n += snprintf(txt + n, sizeof(txt) - (usize)n, "Size:  %s\n", sz);
    if (ent_is_dir(e)) {
        u64 d = path_du(p, 0);
        fmt_size(d, sz, sizeof(sz));
        n += snprintf(txt + n, sizeof(txt) - (usize)n, "Total: %s (recursive)\n", sz);
    }
    if (ent_is_pkg(e)) {
        char pn[NAME_MAX], mo[1024];
        if (rpkg_name_of(e->name, pn, sizeof(pn)) == 0) {
            int inst = rpkg_installed(pn);
            n += snprintf(txt + n, sizeof(txt) - (usize)n, "Package: %s (%s)\n", pn,
                          inst ? "installed" : "not installed");
            if (!inst) {
                char *av[4];
                av[0] = (char *)"pkg"; av[1] = (char *)"info"; av[2] = pn; av[3] = NULL;
                if (rpkg_run(av, mo, sizeof(mo)) == 0) {
                    /* 元数据里那几行直接贴进来 —— 它就是人可读的纯文本 */
                    char *q = mo;
                    while (*q && n < (int)sizeof(txt) - 80) {
                        char *nl = strchr(q, '\n');
                        usize l = nl ? (usize)(nl - q) : strlen(q);
                        if (l > 60) l = 60;
                        memcpy(txt + n, q, l); n += (int)l; txt[n++] = '\n';
                        if (!nl) break;
                        q = nl + 1;
                    }
                }
            }
        }
    }
    txt[n] = 0;
    (void)line;
    dlg_info("Properties", txt, 0);
}

static void act_goto(void)
{
    char p[PATH_MAX];
    if (!dlg_input("Go to", "Path:", p, sizeof(p), g_cwd)) return;
    if (!fs_isdir(p)) { msgf(1, "Not a directory: %s", p); return; }
    char abs[PATH_MAX];
    if (path_abs_into(abs, sizeof(abs), p, g_cwd) < 0) { msg("Bad path", 1); return; }
    strlcpy(g_cwd, abs, sizeof(g_cwd));
    fs_chdir(g_cwd);
    g_filter[0] = 0;
    tree_reveal(g_cwd);
    back_to_list(NULL);
    msgf(0, "%s", g_cwd);
}

static void act_install(void)
{
    const fs_entry *e = cur_ent();
    if (!e || !ent_is_pkg(e)) {
        msg("Select a .rpkg file first (repo: " REYAI_PKG_REPO ")", 1);
        return;
    }
    char p[PATH_MAX], pn[NAME_MAX];
    cur_path(p, sizeof(p));
    rpkg_name_of(e->name, pn, sizeof(pn));

    msg("Installing (running /bin/pkg)...", 0);
    char out[2048];
    int rc = rpkg_install_file(p, out, sizeof(out));
    back_to_list(e->name);
    char title[64];
    snprintf(title, sizeof(title), "Install %s %s", pn, rc == 0 ? "- done" : "- FAILED");
    dlg_info(title, out[0] ? out : "(no output)", rc != 0);
}

static void act_uninstall(void)
{
    const fs_entry *e = cur_ent();
    if (!e || !ent_is_pkg(e)) { msg("Select a .rpkg file first", 1); return; }
    char pn[NAME_MAX];
    if (rpkg_name_of(e->name, pn, sizeof(pn)) < 0) { msg("Not a package", 1); return; }
    if (!rpkg_installed(pn)) { msgf(1, "%s is not installed", pn); return; }
    char q[96];
    snprintf(q, sizeof(q), "Remove installed package %s ?", pn);
    if (!dlg_confirm("Remove package", q)) { msg("Cancelled", 0); return; }
    char out[2048];
    msg("Removing...", 0);
    int rc = rpkg_remove(pn, out, sizeof(out));
    back_to_list(e->name);
    dlg_info(rc == 0 ? "Remove - done" : "Remove - FAILED",
             out[0] ? out : "(no output)", rc != 0);
}

static void act_dusize(void)
{
    const fs_entry *e = cur_ent();
    if (!e) return;
    char p[PATH_MAX];
    cur_path(p, sizeof(p));
    u64 d = path_du(p, 0);
    char sz[32];
    fmt_size(d, sz, sizeof(sz));
    msgf(0, "%s: %s in total (recursive)", e->name, sz);
}

static void act_search(void)
{
    char kw[64];
    if (!dlg_input("Find (recursive)", "Name contains:", kw, sizeof(kw), "")) return;
    if (!kw[0]) { msg("Cancelled", 0); return; }
    static char res[128][PATH_MAX];
    int n = 0;
    sfind(g_cwd, kw, res, 128, &n, 0);
    if (n == 0) { msgf(0, "No match for '%s' under %s", kw, g_cwd); return; }

    static char *lp[128];
    for (int i = 0; i < n; i++) lp[i] = res[i];
    char title[80];
    snprintf(title, sizeof(title), "Find '%s' - %d match(es)", kw, n);
    dlg_text(title, lp, n, NULL);
    force_repaint();
}

static void act_filter(void)
{
    char kw[64];
    if (!dlg_input("Filter", "Show only names containing:", kw, sizeof(kw), g_filter)) return;
    strlcpy(g_filter, kw, sizeof(g_filter));
    list_apply();
    clamp_sel();
    msgf(0, g_filter[0] ? "Filter: %s" : "Filter cleared", g_filter);
}

static void act_edit(void)
{
    const fs_entry *e = cur_ent();
    if (!e || ent_is_dir(e)) { msg("Select a file to edit", 1); return; }
    char p[PATH_MAX];
    cur_path(p, sizeof(p));
    launch_tool("/bin/notepad", p);
    back_to_list(e->name);
    msgf(0, "Back from editor: %s", e->name);
}

static void act_up(void)
{
    if (!strcmp(g_cwd, "/")) { msg("Already at /", 0); return; }
    char up[PATH_MAX];
    strlcpy(up, g_cwd, sizeof(up));
    char *sl = strrchr(up, '/');
    if (sl == up) up[1] = 0;
    else if (sl) *sl = 0;
    strlcpy(g_cwd, up, sizeof(g_cwd));
    fs_chdir(g_cwd);
    g_filter[0] = 0;
    tree_reveal(g_cwd);
    back_to_list(NULL);
}

static void act_root(void)
{
    strlcpy(g_cwd, "/", sizeof(g_cwd));
    fs_chdir(g_cwd);
    g_filter[0] = 0;
    tree_reveal(g_cwd);
    back_to_list(NULL);
    msg("At /", 0);
}

/* ------------------------------------------------------------ 帮助/关于 */

static const char *HELP_LINES[] = {
    " ReyaiOS File Manager - keys",
    "",
    "   arrows        move selection            PgUp/PgDn   page",
    "   Home / End    first / last              Tab         switch pane",
    "   Enter         open dir / open pkg       Backspace   parent dir",
    "   v             view file contents        e           edit (notepad)",
    "   n / k         new file / new dir        d           delete",
    "   r             rename                    c / m       copy / move",
    "   Space         mark / unmark             A           mark all / none",
    "   z             directory size            i           properties",
    "   V             cycle view (detail/icons/brief)",
    "   s             sort by name/size/type    .           show hidden",
    "   f             filter names              S           find recursively",
    "   g             go to path                R           reload",
    "   I             INSTALL the selected .rpkg",
    "   U             uninstall that package",
    "   p             mouse pointer mode        q           quit",
    "",
    " Installing software: go to /var/cache/rpkg, pick a .rpkg file",
    " and press I. The install is done by /bin/pkg (same code path as",
    " the command line), so `pkg list` shows exactly the same result.",
    " Packages live in RAM: they are gone after a reboot. To have a",
    " package on every boot, build the image with --preinstall.",
    "",
    " The pointer: press p, move it with the arrow keys, press Enter to",
    " click. It can hit the menu bar, list items, the scroll bar and the",
    " buttons of a dialog - this machine has no mouse driver, so the",
    " pointer is a keyboard-driven cursor drawn as a cell.",
    NULL,
};

static const char *ABOUT_LINES[] = {
    " ReyaiOS File Manager (reyfm) 1.0",
    "",
    " A file manager with a self-drawn GUI: an 80x25 cell frame buffer,",
    " incremental compositor, box-drawing and block-element glyphs for",
    " lines and dot-matrix icons, plus a simulated pointer.",
    "",
    " No GUI system is involved. The screen is the VGA text mode memory",
    " (CP437 font); every 'graphic' here is a character.",
    "",
    " Software installs are delegated to /bin/pkg - the package manager",
    " is the only place that knows what 'installing' means.",
    NULL,
};

static void show_lines(const char *title, const char **lines)
{
    int n = 0;
    while (lines[n]) n++;
    static char *lp[64];
    static char buf[64][96];
    for (int i = 0; i < n && i < 64; i++) {
        strlcpy(buf[i], lines[i], sizeof(buf[i]));
        lp[i] = buf[i];
    }
    dlg_text(title, lp, n, NULL);
    force_repaint();
}

/* ------------------------------------------------------------ 下拉菜单 */

typedef struct { const char *text; const char *key; int act; } mitem;

static const mitem M_FILE[] = {
    { "New file",             "n", ACT_NEWFILE },
    { "New directory",        "k", ACT_NEWDIR },
    { "Rename",               "r", ACT_RENAME },
    { "Delete",               "d", ACT_DELETE },
    { "",                     "",  ACT_NONE },
    { "Quit",                 "q", ACT_QUIT },
};
static const mitem M_EDIT[] = {
    { "Copy",                 "c", ACT_COPY },
    { "Move",                 "m", ACT_MOVE },
    { "Mark / unmark",        "Space", ACT_MARK },
    { "Mark all / none",      "A", ACT_ALL },
    { "Properties",           "i", ACT_PROPS },
    { "Edit in notepad",      "e", ACT_EDIT },
};
static const mitem M_VIEW[] = {
    { "Detail view",          "V", ACT_VDETAIL },
    { "Icon view",            "V", ACT_VICON },
    { "Brief view",           "V", ACT_VBRIEF },
    { "",                     "",  ACT_NONE },
    { "Sort by name",         "s", ACT_SORT },
    { "Show hidden files",    ".", ACT_HIDDEN },
};
static const mitem M_GO[] = {
    { "Up one level",         "Backsp", ACT_UP },
    { "Root directory",       "-", ACT_ROOT },
    { "Go to path...",        "g", ACT_GOTO },
    { "Reload",               "R", ACT_REFRESH },
    { "Open in tree",         "Enter", ACT_TREEOPEN },
};
static const mitem M_TOOLS[] = {
    { "Install package",      "I", ACT_INSTALL },
    { "Uninstall package",    "U", ACT_REMOVE },
    { "Folder size",          "z", ACT_DUSIZE },
    { "Find files...",        "S", ACT_SEARCH },
    { "Filter list...",       "f", ACT_FILTER },
    { "",                     "",  ACT_NONE },
    { "Pointer mode",         "p", ACT_POINTER },
};
static const mitem M_HELP[] = {
    { "Keys and hints",       "h", ACT_KEYS },
    { "About reyfm",          "-", ACT_ABOUT },
};

static const mitem *MENU_ITEMS[MENU_N] = { M_FILE, M_EDIT, M_VIEW, M_GO, M_TOOLS, M_HELP };
static int MENU_LEN[MENU_N] = { 6, 6, 6, 5, 7, 2 };

static void do_action(int act);

/* 下拉菜单：和对话框同一套"阻塞式"写法 */
static void menu_open(int mi)
{
    const mitem *it = MENU_ITEMS[mi];
    int n = MENU_LEN[mi];
    int w = 26;
    int x0 = MENU_X[mi];
    if (x0 + w > UI_COLS - 1) x0 = UI_COLS - 1 - w;
    int y0 = Y_MENU + 1;
    int y1 = y0 + n - 1;
    int sel = 0;

    for (;;) {
        draw_all();
        /* 菜单栏上被打开的那一项要显得"按下去"了 */
        fb_h(Y_MENU, MENU_X[mi], MENU_HIT[mi] - 1, ' ', A_MENU_SEL_FG, A_MENU_SEL_BG);
        fb_txt(Y_MENU, MENU_X[mi], MENU_NAME[mi], A_MENU_SEL_FG, A_MENU_SEL_BG);

        fb_shadow(y0, x0, y1, x0 + w - 1);
        fb_box(y0, x0, y1, x0 + w - 1, 0, C_BLACK, A_DLG_BG);
        for (int i = 0; i < n; i++) {
            int r = y0 + i;
            int s = (i == sel) && it[i].act;
            u8 fg = s ? A_MENU_SEL_FG : A_DLG_FG;
            u8 bg = s ? A_DLG_SEL_BG : A_DLG_BG;
            fb_h(r, x0 + 1, x0 + w - 2, ' ', fg, bg);
            if (!it[i].act) {
                fb_h(r, x0 + 1, x0 + w - 2, G_HL, A_DLG_FG, A_DLG_BG);
                continue;
            }
            fb_txt(r, x0 + 2, it[i].text, fg, bg);
            int kx = x0 + w - 3 - (int)strlen(it[i].key);
            fb_txt(r, kx, it[i].key, fg, bg);
        }
        /* 菜单是"浮"在界面上的：指针在这里当然也能用 */
        draw_pointer();
        sc_flush();

        int k = tty_key();
        if (k == -1000) return;
        if (k == 27 || k == 'q') return;
        if (g_ptr_on) {
            if (k == KEY_UP)    { ptr_clamp_box(NULL, -1, 0); sel = g_ptr_r - y0; }
            else if (k == KEY_DOWN) { ptr_clamp_box(NULL, 1, 0); sel = g_ptr_r - y0; }
            else if (k == KEY_LEFT)  ptr_clamp_box(NULL, 0, -1);
            else if (k == KEY_RIGHT) ptr_clamp_box(NULL, 0, 1);
            else if (k == 'p') { g_ptr_on = 0; continue; }
            else if (k == 27) return;          /* Esc 关菜单（指针留着） */
            else if (k == '\r' || k == '\n' || k == ' ') {
                int r = g_ptr_r, c = g_ptr_c;
                if (r >= y0 && r <= y1 && c > x0 && c < x0 + w - 1) sel = r - y0;
                else continue;
            } else continue;
        } else {
            if (k == KEY_UP)   { sel = (sel + n - 1) % n; continue; }
            if (k == KEY_DOWN) { sel = (sel + 1) % n; continue; }
            if (k != '\r' && k != '\n') continue;
        }
        if (sel < 0) sel = 0;
        if (sel >= n) sel = n - 1;
        if (!it[sel].act) continue;                 /* 分隔行 */
        int act = it[sel].act;
        force_repaint();
        do_action(act);
        return;
    }
}

/* ------------------------------------------------------------ 动作派发 */

static void do_action(int act)
{
    switch (act) {
    case ACT_OPEN:     act_open(); break;
    case ACT_QUIT:     g_quit = 1; break;
    case ACT_NEWFILE:  act_new(0); break;
    case ACT_NEWDIR:   act_new(1); break;
    case ACT_RENAME:   act_rename(); break;
    case ACT_DELETE:   act_delete(); break;
    case ACT_COPY:     act_copy_move(0); break;
    case ACT_MOVE:     act_copy_move(1); break;
    case ACT_MARK: {
        const fs_entry *e = cur_ent();
        if (e) {
            int i = g_idx[g_sel];
            g_mark[i] = !g_mark[i];
            msgf(0, "%s %s", g_mark[i] ? "Marked" : "Unmarked", e->name);
            if (g_sel < g_nv - 1) g_sel++;
        }
        break;
    }
    case ACT_ALL: {
        int all = (mark_count() == g_n);   /* 已全选 → 全清 */
        int c = 0;
        for (int i = 0; i < g_n; i++) {
            if (!g_show_hidden && is_hidden(g_ent[i].name)) { g_mark[i] = 0; continue; }
            g_mark[i] = (u8)(all ? 0 : 1);
            if (g_mark[i]) c++;
        }
        msgf(0, all ? "Marks cleared" : "Marked %d item(s)", c);
        break;
    }
    case ACT_PROPS:    act_props(); break;
    case ACT_VDETAIL:  g_view = VIEW_DETAIL; g_top = 0; clamp_sel(); msg("View: detail", 0); break;
    case ACT_VICON:    g_view = VIEW_ICON;   g_top = 0; clamp_sel(); msg("View: icons", 0); break;
    case ACT_VBRIEF:   g_view = VIEW_BRIEF;  g_top = 0; clamp_sel(); msg("View: brief", 0); break;
    case ACT_SORT:
        g_sort = (g_sort + 1) % SORT_N;
        list_apply(); clamp_sel();
        msgf(0, "Sort by %s", SORT_NAME_T[g_sort]);
        break;
    case ACT_HIDDEN:
        g_show_hidden = !g_show_hidden;
        g_need_tree_rebuild = 1;
        list_apply(); clamp_sel();
        msgf(0, g_show_hidden ? "Showing hidden files" : "Hiding dot files", 0);
        break;
    case ACT_UP:       act_up(); break;
    case ACT_ROOT:     act_root(); break;
    case ACT_GOTO:     act_goto(); break;
    case ACT_REFRESH: {
        const fs_entry *e = cur_ent();
        char keep[NAME_MAX];
        strlcpy(keep, e ? e->name : "", sizeof(keep));
        tree_reveal(g_cwd);
        back_to_list(keep);
        msg("Reloaded", 0);
        break;
    }
    case ACT_INSTALL:  act_install(); break;
    case ACT_REMOVE:   act_uninstall(); break;
    case ACT_DUSIZE:   act_dusize(); break;
    case ACT_SEARCH:   act_search(); break;
    case ACT_FILTER:   act_filter(); break;
    case ACT_EDIT:     act_edit(); break;
    case ACT_VIEW:     act_view(); break;
    case ACT_KEYS:     show_lines("Keys", HELP_LINES); break;
    case ACT_ABOUT:    show_lines("About", ABOUT_LINES); break;
    case ACT_POINTER:
        g_ptr_on = !g_ptr_on;
        if (g_ptr_on) {
            /* 指针从列表框里"长出来"：否则用户一按 p 根本不知道它在哪 */
            g_ptr_r = Y_BODY0; g_ptr_c = LIST_X0 + 2;
            msg("Pointer on: arrows move, Enter clicks", 0);
        } else {
            msg("Pointer off", 0);
        }
        break;
    case ACT_TREEOPEN: {
        if (g_tsel >= 0 && g_tsel < g_trn) {
            strlcpy(g_cwd, g_tr[g_tsel].path, sizeof(g_cwd));
            fs_chdir(g_cwd);
            g_filter[0] = 0;
            back_to_list(NULL);
            msgf(0, "%s", g_cwd);
        }
        break;
    }
    default: break;
    }
}

/* ============================================================== 导航/主循环 */

static void tree_scroll_fix(void)
{
    int rows = vis_rows();
    if (g_tsel < g_ttop) g_ttop = g_tsel;
    if (g_tsel >= g_ttop + rows) g_ttop = g_tsel - rows + 1;
    if (g_ttop < 0) g_ttop = 0;
}

static void tree_toggle(int idx, int want)
{
    if (idx < 0 || idx >= g_trn) return;
    char keep[PATH_MAX];
    strlcpy(keep, g_tr[idx].path, sizeof(keep));
    if (want) exp_add(keep);
    else      exp_del(keep);
    tree_build();
    int ni = tree_find(keep);
    if (ni >= 0) g_tsel = ni;
    tree_scroll_fix();
}

static void nav_key(int k)
{
    if (g_focus == FOCUS_TREE) {
        int rows = vis_rows();
        if (k == KEY_UP)        { if (g_tsel > 0) g_tsel--; }
        else if (k == KEY_DOWN) { if (g_tsel < g_trn - 1) g_tsel++; }
        else if (k == KEY_PGUP) { g_tsel -= rows; if (g_tsel < 0) g_tsel = 0; }
        else if (k == KEY_PGDN) { g_tsel += rows; if (g_tsel > g_trn - 1) g_tsel = g_trn - 1; }
        else if (k == KEY_HOME) g_tsel = 0;
        else if (k == KEY_END)  g_tsel = g_trn ? g_trn - 1 : 0;
        tree_scroll_fix();
        return;
    }

    int ps = per_screen();
    int step = (g_view == VIEW_ICON) ? 5 : (g_view == VIEW_BRIEF) ? 3 : 1;
    if (g_nv == 0) { clamp_sel(); return; }
    if (k == KEY_UP)        g_sel -= step;
    else if (k == KEY_DOWN) g_sel += step;
    else if (k == KEY_PGUP) g_sel -= ps;
    else if (k == KEY_PGDN) g_sel += ps;
    else if (k == KEY_HOME) g_sel = 0;
    else if (k == KEY_END)  g_sel = g_nv - 1;
    else if (k == KEY_LEFT)  { if (g_view == VIEW_ICON || g_view == VIEW_BRIEF) g_sel--; }
    else if (k == KEY_RIGHT) { if (g_view == VIEW_ICON || g_view == VIEW_BRIEF) g_sel++; }
    clamp_sel();
}

static void pointer_click(void)
{
    int arg = -1;
    int h = hit_test(g_ptr_r, g_ptr_c, &arg);
    switch (h) {
    case HIT_BTN:
        if (arg == 2) {
            if (dlg_confirm("Close", "Close the file manager?")) do_action(ACT_QUIT);
        } else if (arg == 1) {
            msg("Maximize: the window already fills the screen", 0);
        } else {
            msg("Minimize: there is no window manager to minimize to", 0);
        }
        break;
    case HIT_MENU:
        menu_open(arg);
        break;
    case HIT_TREE:
        if (g_focus == FOCUS_TREE && arg == g_tsel) do_action(ACT_TREEOPEN);
        else { g_focus = FOCUS_TREE; g_tsel = arg; tree_scroll_fix(); }
        break;
    case HIT_LIST:
        /* 点一下选中，再点一下打开 —— 这就是"双击" */
        if (g_focus == FOCUS_LIST && arg == g_sel) do_action(ACT_OPEN);
        else { g_focus = FOCUS_LIST; g_sel = arg; clamp_sel(); }
        break;
    case HIT_SCROLL: {
        int ps = per_screen();
        int half = (Y_BODY1 - Y_BODY0) / 2;
        if (arg < half) { g_top -= ps / 2; if (g_top < 0) g_top = 0; g_sel = g_top; }
        else            { g_top += ps / 2; g_sel = g_top; }
        clamp_sel();
        break;
    }
    default:
        msg("Nothing clickable here", 0);
        break;
    }
}

/* 指针模式下方向键喂给指针。返回 1 = 这个键被指针吃掉了。 */
static int pointer_key(int k)
{
    if (k == 'p' || k == 27) { g_ptr_on = 0; msg("Pointer off", 0); return 1; }
    if (k == KEY_UP)    { ptr_clamp_box(NULL, -1, 0); return 1; }
    if (k == KEY_DOWN)  { ptr_clamp_box(NULL, 1, 0);  return 1; }
    if (k == KEY_LEFT)  { ptr_clamp_box(NULL, 0, -1); return 1; }
    if (k == KEY_RIGHT) { ptr_clamp_box(NULL, 0, 1);  return 1; }
    if (k == '\r' || k == '\n' || k == ' ') { pointer_click(); return 1; }
    return 0;
}

int main(int argc, char **argv)
{
    menu_layout();
    tty_init();
    if (!tty_raw_ok()) {
        out_line(STDERR_FILENO, "reyfm: cannot enter raw mode (no /dev/kbd)");
        return 1;
    }

    exp_add("/");
    tree_build();

    const char *start = (argc > 1) ? argv[1] : "/";
    char abs[PATH_MAX];
    if (path_abs_into(abs, sizeof(abs), start, "/") == 0 && fs_isdir(abs))
        strlcpy(g_cwd, abs, sizeof(g_cwd));
    fs_chdir(g_cwd);
    tree_reveal(g_cwd);
    list_load(NULL);
    msg("reyfm ready - h for keys, I installs the selected .rpkg", 0);

    printf("\x1b[2J\x1b[H");
    force_repaint();

    for (;;) {
        draw_all();
        sc_flush();

        int k = tty_key();
        if (k == -1000) break;                       /* 输入源断了 */
        if (g_ptr_on && pointer_key(k)) continue;

        switch (k) {
        case 'q': case 'Q': goto done;
        case 'h': case '?': do_action(ACT_KEYS); break;

        case KEY_UP: case KEY_DOWN: case KEY_PGUP: case KEY_PGDN:
        case KEY_HOME: case KEY_END: case KEY_LEFT: case KEY_RIGHT:
            nav_key(k);
            break;

        case '\t':
            g_focus = (g_focus == FOCUS_TREE) ? FOCUS_LIST : FOCUS_TREE;
            msgf(0, "Focus: %s pane", g_focus == FOCUS_TREE ? "tree" : "list");
            break;

        case '\r': case '\n':
            if (g_focus == FOCUS_TREE) {
                /* 在树上回车 = 展开 + 把右窗格切过去（和资源管理器一样） */
                if (g_tsel >= 0 && g_tsel < g_trn) {
                    if (g_tr[g_tsel].sub) tree_toggle(g_tsel, 1);
                    do_action(ACT_TREEOPEN);
                }
            } else {
                do_action(ACT_OPEN);
            }
            break;

        case 127: case 8:                    /* Backspace */
            if (g_focus == FOCUS_TREE) {
                if (g_tsel > 0 && g_tr[g_tsel].depth > 0) {
                    /* 回到父节点：在扁平表里往上找到深度更小的那个 */
                    int i = g_tsel - 1;
                    while (i > 0 && g_tr[i].depth >= g_tr[g_tsel].depth) i--;
                    g_tsel = i;
                    tree_scroll_fix();
                }
            } else {
                act_up();
            }
            break;

        case 'v': do_action(ACT_VIEW); break;
        case 'e': do_action(ACT_EDIT); break;
        case 'n': do_action(ACT_NEWFILE); break;
        case 'k': do_action(ACT_NEWDIR); break;
        case 'd': case 'D': do_action(ACT_DELETE); break;
        case 'r': do_action(ACT_RENAME); break;
        case 'c': do_action(ACT_COPY); break;
        case 'm': do_action(ACT_MOVE); break;
        case ' ': do_action(ACT_MARK); break;
        case 'A': do_action(ACT_ALL); break;
        case 'i': do_action(ACT_PROPS); break;
        case 'z': do_action(ACT_DUSIZE); break;
        case 'f': do_action(ACT_FILTER); break;
        case 'S': do_action(ACT_SEARCH); break;
        case 'g': do_action(ACT_GOTO); break;
        case 'R': do_action(ACT_REFRESH); break;
        case '.': do_action(ACT_HIDDEN); break;
        case 's': do_action(ACT_SORT); break;
        case 'V':
            g_view = (g_view + 1) % VIEW_N;
            g_top = 0; clamp_sel();
            msgf(0, "View: %s", VIEW_NAME[g_view]);
            break;
        case 'I': do_action(ACT_INSTALL); break;
        case 'U': do_action(ACT_REMOVE); break;
        case 'p': do_action(ACT_POINTER); break;
        case 'o': do_action(ACT_OPEN); break;
        default: break;
        }
    }

done:
    printf("\x1b[0m\x1b[2J\x1b[H");
    out_line(STDOUT_FILENO, "reyfm: exited.");
    if (g_ent)  free(g_ent);
    if (g_idx)  free(g_idx);
    if (g_mark) free(g_mark);
    return 0;
}




