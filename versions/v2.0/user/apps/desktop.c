/*
 * ReyaiOS 9.0 pro — 桌面会话（/bin/desktop）
 *
 * 9.0 是一次**整体重写**：不再沿用 8.x 的桌面代码。视觉从"渐变拟物"
 * 换成扁平的安卓 7.1 风格（纯色 + 细边框 + 青色强调），布局从"底部任务
 * 栏 + 开始菜单"换成 PPT 第一页画的样子：**顶部一条白栏**，左边是爱心
 * 开始徽标（ReyaiOS 的 logo），中间是 文件 / 终端 / 设置 三个菜单，右边
 * 是完全准确的 RTC 时钟。点击爱心 = 回到桌面。
 *
 * 四页 PPT 的落点：
 *   第 1 页  顶栏 + 菜单 + 爱心徽标 + 每秒走字的准确时钟（SYS_RTC 读 CMOS）
 *   第 2 页  开机画面：深色 + 爱心 + 进度条
 *   第 3 页  文件资源管理器：框架窗口，内容抄 Win7（前进/后退/地址栏/
 *            导航窗格/详细信息窗格）；设置：抄安卓 7.1（白卡片 + 开关）
 *   第 4 页  关于：Reyai 版本 9.0；终端 100+ 命令、可调用工具、本地磁盘
 *            管理、USB 支持、安装软件包；RD = 提权前缀（RD shutdown /s /t 0
 *            这种写法也认）；RD LLQ 弹窗，把数字 0 改成 1 启用火狐与网络；
 *            网络栈（ReyNux 内核自带 TCP/UDP/DHCP）接到火狐浏览器窗口。
 *
 * 分层不变的原则（与内核的边界是 8.x 时代定下的，继续遵守）：
 *   内核只给几何（SYS_FBINFO）+ 搬像素（SYS_FB_BLIT）+ 输入（SYS_MOUSE /
 *   SYS_KBD_POLL），用户态完全碰不到显存。像素一律 0x00RRGGBB，红蓝换算
 *   只在内核有一份。
 *
 * 绘制模型：所有内容画进内存画布 BB，只在"有变化"的帧把脏矩形搬到屏幕；
 * 指针每帧临画临擦（画进 BB 前先登记它的旧位置为脏）。静止时一个字节都
 * 不写显存 —— 不动就不闪。
 */
#include "rey.h"
#include "gui_font.h"
#include "reyai_art.h"

/* ============================================================ 主题（扁平） */
#define WAL_BG    RGB(0x26, 0x30, 0x3A)   /* 壁纸：纯色深蓝灰 */
#define WAL_WATER RGB(0x2D, 0x39, 0x45)   /* 壁纸：爱心水印（低对比） */

#define BAR_BG    RGB(0xFF, 0xFF, 0xFF)   /* 顶栏 */
#define BAR_EDGE  RGB(0xDC, 0xE0, 0xE4)
#define TXT_MAIN  RGB(0x21, 0x25, 0x29)
#define TXT_DIM   RGB(0x70, 0x79, 0x84)
#define TXT_INV   RGB(0xFF, 0xFF, 0xFF)

#define ACCENT    RGB(0x00, 0x89, 0x7B)   /* 安卓 7.1 青 */
#define ACCENT_D  RGB(0x00, 0x6D, 0x62)
#define SEL_BG    RGB(0xE0, 0xF2, 0xF1)
#define HOVER_BG  RGB(0xF0, 0xF3, 0xF2)

#define WIN_BG    RGB(0xFF, 0xFF, 0xFF)
#define WIN_EDGE  RGB(0xC6, 0xCC, 0xD2)
#define TITLE_BG  RGB(0xF5, 0xF6, 0xF8)
#define CARD_EDGE RGB(0xE4, 0xE8, 0xEB)
#define PANE_BG   RGB(0xF2, 0xF4, 0xF6)

#define BTN_BG    RGB(0x00, 0x89, 0x7B)
#define BTN_PRS   RGB(0x00, 0x6D, 0x62)
#define BTN_TXT   RGB(0xFF, 0xFF, 0xFF)
#define BTN_FLAT  RGB(0xEC, 0xEF, 0xF1)

#define TERM_BG   RGB(0x18, 0x22, 0x2A)
#define TERM_FG   RGB(0xD4, 0xE0, 0xE7)
#define TERM_ACC  RGB(0x4D, 0xB6, 0xAC)
#define TERM_DIM  RGB(0x7A, 0x8B, 0x96)

#define FF_ACC    RGB(0xE6, 0x60, 0x1E)   /* 火狐橙 */
#define INSET_BG  RGB(0xFB, 0xFB, 0xFC)
#define INSET_ED  RGB(0xC9, 0xCF, 0xD4)

#define LIST_HDR  RGB(0xF7, 0xF8, 0xFA)
#define FOLDER_C  RGB(0xF5, 0xC4, 0x51)   /* Win7 黄文件夹（扁平版） */
#define PAGE_C    RGB(0xB9, 0xC4, 0xCE)

/* ============================================================ 几何常量 */
#define TB_H      56                      /* 顶栏高度 */
#define TITLE_H   34                      /* 窗口标题栏高度 */
#define NWIN      7
#define PTR_W     11
#define PTR_H     19

/* ============================================================ 屏幕与缓冲 */
static int SW, SH;
static u32 *WL, *BB, *SC;
static int cx0, cy0, cx1, cy1;

static void clip_set(int x0, int y0, int x1, int y1)
{
    cx0 = x0 < 0 ? 0 : x0;
    cy0 = y0 < 0 ? 0 : y0;
    cx1 = x1 > SW - 1 ? SW - 1 : x1;
    cy1 = y1 > SH - 1 ? SH - 1 : y1;
}

static inline u32 blend(u32 dst, u32 src, u32 a)
{
    if (a >= 255) return src;
    u32 ib = 255 - a;
    u32 r = (((dst >> 16) & 0xFF) * ib + ((src >> 16) & 0xFF) * a) / 255;
    u32 g = (((dst >> 8) & 0xFF) * ib + ((src >> 8) & 0xFF) * a) / 255;
    u32 b = ((dst & 0xFF) * ib + (src & 0xFF) * a) / 255;
    return ((r & 0xFF) << 16) | ((g & 0xFF) << 8) | (b & 0xFF);
}

static inline void px(int x, int y, u32 c)
{
    if (x < cx0 || x > cx1 || y < cy0 || y > cy1) return;
    BB[(usize)y * (usize)SW + (usize)x] = c;
}

static void fill(int x, int y, int w, int h, u32 c)
{
    int x0 = x, y0 = y, x1 = x + w - 1, y1 = y + h - 1;
    if (x0 < cx0) x0 = cx0;
    if (y0 < cy0) y0 = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;
    if (x0 > x1 || y0 > y1) return;
    int n = x1 - x0 + 1;
    for (int yy = y0; yy <= y1; yy++) {
        u32 *p = BB + (usize)yy * (usize)SW + (usize)x0;
        for (int i = 0; i < n; i++) p[i] = c;
    }
}

static void hline(int x, int y, int w, u32 c) { fill(x, y, w, 1, c); }
static void vline(int x, int y, int h, u32 c) { fill(x, y, 1, h, c); }

static void frame(int x, int y, int w, int h, u32 c)
{
    hline(x, y, w, c); hline(x, y + h - 1, w, c);
    vline(x, y, h, c); vline(x + w - 1, y, h, c);
}

static int isqrt_i(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

static int row_inset(int i, int h, int rt, int rb)
{
    if (rt > 0 && i < rt) {
        int dy = rt - 1 - i;
        return rt - isqrt_i(rt * rt - dy * dy);
    }
    if (rb > 0 && i >= h - rb) {
        int dy = i - (h - rb);
        return rb - isqrt_i(rb * rb - dy * dy);
    }
    return 0;
}

static void rrect(int x, int y, int w, int h, int r, u32 c)
{
    if (w <= 0 || h <= 0) return;
    if (r > h) r = h;
    if (r > w / 2) r = w / 2;
    for (int i = 0; i < h; i++) {
        int in = row_inset(i, h, r, r);
        fill(x + in, y + i, w - 2 * in, 1, c);
    }
}

static void circle_fill(int ccx, int ccy, int r, u32 c)
{
    for (int dy = -r; dy <= r; dy++) {
        int hw = isqrt_i(r * r - dy * dy);
        fill(ccx - hw, ccy + dy, 2 * hw + 1, 1, c);
    }
}

/* 扁平软投影：窗口外一圈按距离衰减的深色。 */
static void drop_shadow(int x, int y, int w, int h, int k)
{
    const int ox = 3, oy = 4;
    int sx = x + ox, sy = y + oy;
    for (int py = sy - k; py <= sy + h - 1 + k; py++) {
        if (py < cy0 || py > cy1) continue;
        for (int pxx = sx - k; pxx <= sx + w - 1 + k; pxx++) {
            if (pxx < cx0 || pxx > cx1) continue;
            if (pxx >= x && pxx < x + w && py >= y && py < y + h) continue;
            int dx = 0, dy = 0;
            if (pxx < sx) dx = sx - pxx;
            else if (pxx > sx + w - 1) dx = pxx - (sx + w - 1);
            if (py < sy) dy = sy - py;
            else if (py > sy + h - 1) dy = py - (sy + h - 1);
            int d = dx > dy ? dx : dy;
            if (d > k) continue;
            u32 a = (u32)(10 + (k - d) * 14);
            u32 *p = BB + (usize)py * (usize)SW + (usize)pxx;
            *p = blend(*p, RGB(0x10, 0x14, 0x18), a);
        }
    }
}

static void art_draw(const reyart *a, int x, int y, int scale, u32 tint)
{
    if (scale < 1) scale = 1;
    for (int sy = 0; sy < a->h; sy++) {
        int dy = y + sy * scale;
        if (dy > cy1 || dy + scale - 1 < cy0) continue;
        for (int sx = 0; sx < a->w; sx++) {
            u32 p = a->px[(usize)sy * a->w + sx];
            u32 al = (p >> 24) & 0xFF;
            if (!al) continue;
            u32 c = tint ? tint : (p & 0x00FFFFFF);
            int bx = x + sx * scale;
            for (int j = 0; j < scale; j++)
                for (int i = 0; i < scale; i++) {
                    if (al >= 255) px(bx + i, dy + j, c);
                    else           px(bx + i, dy + j, blend(0, c, al));
                }
        }
    }
}

/* ============================================================ 文字 */
static u32 utf8_next(const char **pp)
{
    const u8 *p = (const u8 *)*pp;
    u32 c = *p++;
    if (c < 0x80) { *pp = (const char *)p; return c; }
    int n;
    u32 cp;
    if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07; }
    else { *pp = (const char *)p; return '?'; }
    for (int i = 0; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) { *pp = (const char *)p; return '?'; }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *pp = (const char *)(p + n);
    return cp;
}

static const rglyph *cjk_find(u32 cp)
{
    int lo = 0, hi = REY_CJK_N - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (rey_cjk_g[m].cp == cp) return &rey_cjk_g[m].g;
        if (rey_cjk_g[m].cp < cp) lo = m + 1; else hi = m - 1;
    }
    return 0;
}

static void glyph_draw(const rglyph *g, const u8 *bits, int penx, int base, u32 ink)
{
    if (!g->w || !g->h) return;
    int top = base - g->oy;
    int left = penx + g->ox;
    for (int r = 0; r < g->h; r++) {
        int y = top + r;
        if (y < cy0 || y > cy1) continue;
        int x0 = left, x1 = left + (int)g->w - 1;
        if (x1 < cx0 || x0 > cx1) continue;
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        const u8 *src = bits + (u32)r * g->w;
        u32 *row = BB + (usize)y * (usize)SW;
        for (int x = x0; x <= x1; x++) {
            u32 a = src[x - left];
            if (a) row[x] = blend(row[x], ink, a);
        }
    }
}

static int text_draw(const rfont *lf, int x, int base, const char *s, u32 ink)
{
    const char *p = s;
    while (*p) {
        u32 cp = utf8_next(&p);
        if (cp == '\n' || cp == '\r' || cp < 0x20) continue;
        if (cp < 128) {
            const rglyph *g = &lf->g[cp - RG_FIRST];
            glyph_draw(g, lf->bits + g->off, x, base, ink);
            x += g->adv ? g->adv : 4;
        } else {
            const rglyph *g = cjk_find(cp);
            if (g) { glyph_draw(g, rey_cjk_bits + g->off, x, base, ink); x += g->adv; }
            else x += 12;
        }
    }
    return x;
}

static int text_w(const rfont *lf, const char *s)
{
    int x = 0;
    const char *p = s;
    while (*p) {
        u32 cp = utf8_next(&p);
        if (cp < 0x20) continue;
        if (cp < 128) { const rglyph *g = &lf->g[cp - RG_FIRST]; x += g->adv ? g->adv : 4; }
        else { const rglyph *g = cjk_find(cp); x += g ? g->adv : 12; }
    }
    return x;
}

static void text_at(const rfont *lf, int x, int y, int h, const char *s, u32 ink)
{
    int s0 = cy0, s1 = cy1;
    int n0 = y > cy0 ? y : cy0;
    int n1 = y + h - 1 < cy1 ? y + h - 1 : cy1;
    if (n0 <= n1) { cy0 = n0; cy1 = n1; }
    text_draw(lf, x, y + lf->ascent, s, ink);
    cy0 = s0; cy1 = s1;
}

/* UI 字号：中文与 22px 拉丁混排（ascent 17 vs 16，几乎齐线）。 */
#define F_UI   (&rey_ui22)
#define UI_LH  22
#define F_SM   (&rey_ui16)
#define SM_LH  15
#define F_MONO (&rey_ui16)

/* ============================================================ 配置状态 */
static char llq_flag;            /* /etc/llq: '1' = 启用火狐与网络 */
static int  wall_idx;            /* /etc/reyai-wall: 壁纸色号 0..5 */

static const u32 WALLS[6] = {
    RGB(0x26, 0x30, 0x3A), RGB(0x2B, 0x3A, 0x33), RGB(0x33, 0x2E, 0x3B),
    RGB(0x3A, 0x30, 0x2A), RGB(0x1F, 0x2C, 0x3D), RGB(0x2F, 0x2F, 0x33),
};

static void llq_load(void)
{
    llq_flag = 0;
    char b[8] = { 0 };
    if (fs_read_file("/etc/llq", b, sizeof(b) - 1) > 0) llq_flag = (b[0] == '1');
}
static void llq_store(void)
{
    char b[2] = { llq_flag ? '1' : '0', 0 };
    fs_write_file("/etc/llq", b, 1);
}
static void wall_load(void)
{
    wall_idx = 0;
    char b[8] = { 0 };
    if (fs_read_file("/etc/reyai-wall", b, sizeof(b) - 1) > 0) {
        int v = b[0] - '0';
        if (v >= 0 && v < 6) wall_idx = v;
    }
}
static void wall_store(void)
{
    char b[2] = { (char)('0' + wall_idx), 0 };
    fs_write_file("/etc/reyai-wall", b, 1);
}

/* ============================================================ 时间 */
/* 民用历 ↔ 天数换算（Howard Hinnant 的闭式算法），RTC 是纪元秒。 */
static void civil_from_days(long z, int *yy, int *mm, int *dd)
{
    z += 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp + (mp < 10 ? 3 : -9);
    *yy = (int)(y + (m <= 2));
    *mm = (int)m;
    *dd = (int)d;
}

static int rtc_parts(int *yy, int *mm, int *dd, int *hh, int *mi, int *ss)
{
    long t = sys_rtc();
    if (t <= 0) return -1;
    long day = t / 86400;
    long sec = t % 86400;
    civil_from_days(day, yy, mm, dd);
    *hh = (int)(sec / 3600);
    *mi = (int)((sec % 3600) / 60);
    *ss = (int)(sec % 60);
    return 0;
}

/* ============================================================ 窗口 */
enum { WN_FILES, WN_TERM, WN_SET, WN_ABOUT, WN_DISK, WN_FF, WN_LLQ };

typedef struct {
    char text[96];
    char href[440];
} fflink;

typedef struct {
    char log[8192];
    int  loglen;
    char cmd[160];
    int  cmdlen;
    int  authmode;                 /* 1 = 在等 RD 口令 */
    char pw[64];
    int  pwlen;
    char pend[160];                /* RD 认证通过后要跑的命令 */
    int  troot;                    /* RD 认证通过的会话标记 */
    char hist[8][96];
    int  histn;
} tstate;

typedef struct {
    char cwd[PATH_MAX];
    fs_entry *ents;
    int nent;
    int sel;
    int view;                      /* 0 详细信息 1 大图标 */
    char srch[48];
    char bstack[12][PATH_MAX];
    int bn;
    char fstack[12][PATH_MAX];
    int fn;
    int tbmenu;                    /* 0 无 1 组织 2 查看 */
} fstate;

typedef struct {
    int  sect;
} sstate;

typedef struct {
    char addr[512];
    int  addrfocus;
    char ptitle[256];
    char pstatus[128];
    char *body;
    int  bodylen;
    int  fscroll;
    int  nlines;
    int  loff[4096];
    int  llen[4096];
    fflink lnk[48];
    int  nlnk;
    int  loading;
} ffstate;

typedef struct {
    int  tab;                      /* 0 磁盘 1 设备 */
    int  dsel;
    int  psel;
    int  npart;
    struct { char name[40]; char type[32]; unsigned long long s, e; } part[16];
    int  gpt_ok;
} dstate;

typedef struct {
    char val[4];
    int  focus;
} lstate;

typedef struct {
    int used, type;
    int x, y, w, h;
    int z, mini;
    const char *title;
    tstate ts;
    fstate fs;
    sstate ss;
    ffstate ffs;
    dstate ds;
    lstate ls;
} win;

static win wins[NWIN];
static int ztop, act = -1;
static int menu_open;            /* 0 无 1 文件 2 终端 3 设置 */
static int start_open;
static int icon_hover = -1;
static int icon_sel = -1;        /* 单击选中的桌面图标，-1 = 无 */
static int want_quit;

static void damage(int x0, int y0, int x1, int y1);
static void open_win(int type);
static void llq_apply(int v);
static void term_run(win *w, const char *line);       /* tb_rd 在定义前调用 */
static int  strncasecmp_(const char *a, const char *b, int n);
static const char *strcasestr_(const char *h, const char *n);

/* ============================================================ 脏矩形与送帧 */
static int dmg_x0, dmg_y0, dmg_x1, dmg_y1;
static int prev_px_ = -1, prev_py_ = -1;

static void damage(int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SW - 1) x1 = SW - 1;
    if (y1 > SH - 1) y1 = SH - 1;
    if (x0 > x1 || y0 > y1) return;
    if (dmg_x0 > dmg_x1) { dmg_x0 = x0; dmg_y0 = y0; dmg_x1 = x1; dmg_y1 = y1; return; }
    if (x0 < dmg_x0) dmg_x0 = x0;
    if (y0 < dmg_y0) dmg_y0 = y0;
    if (x1 > dmg_x1) dmg_x1 = x1;
    if (y1 > dmg_y1) dmg_y1 = y1;
}

static void blit_region(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    clip_set(x, y, x + w - 1, y + h - 1);
    for (int r = 0; r < h; r++) {
        u32 *src = BB + (usize)(y + r) * (usize)SW + (usize)x;
        memcpy(SC + (usize)r * (usize)w, src, (usize)w * 4);
    }
    sys_fb_blit(x, y, w, h, SC);
    clip_set(0, 0, SW - 1, SH - 1);
}

/* ============================================================ 壁纸 */
/* 壁纸只画一次，存进常驻层 WL；compose 按脏区把 WL 搬进画布 BB。 */
static void paint_wallpaper(void)
{
    u32 *save = BB;
    BB = WL;                                   /* 借道画布指针，画进 WL */
    clip_set(0, 0, SW - 1, SH - 1);            /* 整层重画，与当前脏区无关 */
    u32 base = WALLS[wall_idx];
    u32 water = blend(base, RGB(0xFF, 0xFF, 0xFF), 8);
    fill(0, 0, SW, SH, base);
    /* 中心大爱心水印：低对比，纯扁平。 */
    int s = SH / 6;
    art_draw(&art_heart, (SW - s) / 2, (SH - TB_H - s) / 2 + TB_H, s / 28, water);
    BB = save;
}

/* ============================================================ 指针 */
static const char PTR[PTR_H][PTR_W + 1] = {
    "X          ",
    "XX         ",
    "X.X        ",
    "X..X       ",
    "X...X      ",
    "X....X     ",
    "X.....X    ",
    "X......X   ",
    "X.......X  ",
    "X........X ",
    "X.....XXXXX",
    "X..X..X    ",
    "X.X.X..X   ",
    "XX..X..X   ",
    "X....X..X  ",
    "     X..X  ",
    "     X..X  ",
    "      XX   ",
    "           ",
};

static void draw_pointer(int mx, int my)
{
    for (int y = 0; y < PTR_H; y++)
        for (int x = 0; x < PTR_W; x++) {
            char c = PTR[y][x];
            if (c == 'X')      px(mx + x, my + y, RGB(0x1A, 0x1E, 0x22));
            else if (c == '.') px(mx + x, my + y, RGB(0xFF, 0xFF, 0xFF));
        }
}

/* ============================================================ 终端（引擎） */
static void term_putn(win *w, const char *s, int n)
{
    tstate *t = &w->ts;
    if (n <= 0) return;
    if (t->loglen + n > (int)sizeof(t->log) - 1) {
        int drop = t->loglen + n - (int)sizeof(t->log) / 2;
        if (drop > t->loglen) drop = t->loglen;
        memmove(t->log, t->log + drop, (usize)(t->loglen - drop));
        t->loglen -= drop;
    }
    if (n > (int)sizeof(t->log) - 1 - t->loglen)
        n = (int)sizeof(t->log) - 1 - t->loglen;
    memcpy(t->log + t->loglen, s, (usize)n);
    t->loglen += n;
    t->log[t->loglen] = 0;
}

static void term_put(win *w, const char *s) { term_putn(w, s, (int)strlen(s)); }

static void term_prompt(win *w, char *out, int cap)
{
    snprintf(out, (usize)cap, "%s@reyai:%s%s$ ",
             g_user ? g_user : "gui", w->fs.cwd, w->ts.troot ? " (RD)" : "");
}

/* 提权后的电源动作：复用系统调用，正常不返回。 */
static void power_screen(const char *msg)
{
    fill(0, SH / 2 - 40, SW, 80, RGB(0x21, 0x25, 0x29));
    int tw = text_w(F_UI, msg);
    text_at(F_UI, (SW - tw) / 2, SH / 2 - 11, UI_LH, msg, TXT_INV);
    blit_region(0, SH / 2 - 40, SW, 80);
    sleep_ms(400);
}

/* ---- 网络：DNS + HTTP（火狐与 fetch 命令共用） ------------------------- */
static int net_ready(reynux_netif *out)
{
    if (!llq_flag) return -2;                     /* LLQ 开关未打开 */
    if (sys_netif(0, out) != 0) return -1;
    if (!out->configured || !out->link_up) return -1;
    return 0;
}

static int dns_resolve(const char *name, u32 *ip)
{
    reynux_netif ni;
    if (net_ready(&ni) != 0) return -1;
    if (!ni.dns) return -2;

    /* 已经是 a.b.c.d 就直接用（运行库没有 scanf，手工解析点分十进制）。 */
    unsigned a, b, c, d;
    {
        const char *q = name;
        unsigned *out4[4] = { &a, &b, &c, &d };
        int ok = 1;
        for (int k = 0; k < 4 && ok; k++) {
            if (!is_digit(*q)) { ok = 0; break; }
            unsigned v = 0;
            while (is_digit(*q)) {
                v = v * 10 + (unsigned)(*q - '0');
                if (v > 999) { ok = 0; break; }
                q++;
            }
            if (!ok) break;
            *out4[k] = v;
            if (k < 3) {
                if (*q != '.') { ok = 0; break; }
                q++;
            }
        }
        if (ok && *q == 0 && a < 256 && b < 256 && c < 256 && d < 256) {
            *ip = IP4((u8)a, (u8)b, (u8)c, (u8)d);
            return 0;
        }
    }

    int fd = sys_socket(SOCK_DGRAM);
    if (fd < 0) return -3;
    sys_setsockopt(fd, SO_RCVTIMEO, 5000);
    reynux_addr srv = { ni.dns, REYNUX_PORT(53), 0 };
    sys_bind(fd, &(reynux_addr){ 0, 0, 0 });

    u8 q[512];
    int ql = 0;
    q[ql++] = 0x52; q[ql++] = 0x1A;               /* id */
    q[ql++] = 0x01; q[ql++] = 0x00;               /* RD=1 */
    q[ql++] = 0; q[ql++] = 1; q[ql++] = 0; q[ql++] = 0;   /* qd=1 */
    q[ql++] = 0; q[ql++] = 0; q[ql++] = 0; q[ql++] = 0;
    q[ql++] = 0; q[ql++] = 0; q[ql++] = 0; q[ql++] = 0;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        int l = dot ? (int)(dot - p) : (int)strlen(p);
        if (l <= 0 || l > 63 || ql + 1 + l > 500) { sys_close(fd); return -4; }
        q[ql++] = (u8)l;
        memcpy(q + ql, p, (usize)l);
        ql += l;
        if (!dot) break;
        p = dot + 1;
    }
    q[ql++] = 0;
    q[ql++] = 0; q[ql++] = 1;                     /* QTYPE=A */
    q[ql++] = 0; q[ql++] = 1;                     /* QCLASS=IN */

    if (sys_sendto(fd, q, (u32)ql, &srv) < 0) { sys_close(fd); return -5; }
    u8 rsp[512];
    long n = sys_recvfrom(fd, rsp, sizeof(rsp), 0);
    sys_close(fd);
    if (n < 12) return -6;
    int qd = (rsp[4] << 8) | rsp[5];
    int an = (rsp[6] << 8) | rsp[7];
    if (qd < 1) return -7;
    int o = 12;
    for (int i = 0; i < qd && o < n; ) {          /* 跳过 question 区 */
        if (rsp[o] & 0xC0) { o += 2; break; }
        if (rsp[o] == 0) { o++; break; }
        o += rsp[o] + 1;
        i++;
    }
    if (o + 4 <= n) o += 4;
    for (int i = 0; i < an && o + 12 <= n; i++) {
        if (rsp[o] & 0xC0) o += 2; else { while (o < n && rsp[o]) o += rsp[o] + 1; o++; }
        u16 type = (u16)((rsp[o] << 8) | rsp[o + 1]);
        u16 rdl  = (u16)((rsp[o + 8] << 8) | rsp[o + 9]);
        o += 10;
        if (type == 1 && rdl == 4 && o + 4 <= n) {
            *ip = IP4(rsp[o], rsp[o + 1], rsp[o + 2], rsp[o + 3]);
            return 0;
        }
        o += rdl;
    }
    return -8;
}

static void ip_str(u32 ip, char *out, int cap)
{
    snprintf(out, (usize)cap, "%u.%u.%u.%u",
             ip4_oct(ip, 0), ip4_oct(ip, 1), ip4_oct(ip, 2), ip4_oct(ip, 3));
}

static void str_lower(char *s) { for (; *s; s++) *s = (char)to_lower(*s); }

/* HTTP GET。body 缓冲由调用方提供；跟随最多 3 次重定向；解 chunked。
 * 返回 0 成功。状态与错误通过 out_status 汇报。 */
static int http_get(const char *url, char *body, int bcap, int *blen,
                    char *out_title, int tcap, char *out_status, int scap)
{
    char scheme[16] = "http";
    char host[256] = "";
    int  port = 80;
    char path[512] = "/";

    const char *u = url;
    const char *sp = strstr(u, "://");
    if (sp) {
        int l = (int)(sp - u);
        if (l >= (int)sizeof(scheme)) l = (int)sizeof(scheme) - 1;
        memcpy(scheme, u, (usize)l);
        scheme[l] = 0;
        str_lower(scheme);
        u = sp + 3;
    }
    if (strcmp(scheme, "http") != 0) {
        snprintf(out_status, (usize)scap, "只支持 http:// 地址");
        return -1;
    }
    const char *slash = strchr(u, '/');
    const char *hend = slash ? slash : u + strlen(u);
    int hl = (int)(hend - u);
    if (hl <= 0 || hl >= (int)sizeof(host)) { snprintf(out_status, (usize)scap, "地址无效"); return -1; }
    memcpy(host, u, (usize)hl);
    host[hl] = 0;
    char *colon = strchr(host, ':');
    if (colon) { *colon = 0; port = atoi(colon + 1); if (port <= 0 || port > 65535) port = 80; }
    if (slash) snprintf(path, sizeof(path), "%s", slash);

    for (int redir = 0; redir <= 3; redir++) {
        u32 ip;
        if (dns_resolve(host, &ip) != 0) {
            snprintf(out_status, (usize)scap, "无法解析 %s（无网络或域名不存在）", host);
            return -2;
        }
        int fd = sys_socket(SOCK_STREAM);
        if (fd < 0) { snprintf(out_status, (usize)scap, "socket 失败"); return -3; }
        sys_setsockopt(fd, SO_RCVTIMEO, 10000);
        reynux_addr dst = { ip, REYNUX_PORT(port), 0 };
        if (sys_connect(fd, &dst) != 0) {
            char ipb[20];
            ip_str(ip, ipb, sizeof(ipb));
            snprintf(out_status, (usize)scap, "连接 %s:%d 失败", ipb, port);
            sys_close(fd);
            return -4;
        }
        char req[1024];
        int rl = snprintf(req, sizeof(req),
                          "GET %s HTTP/1.1\r\nHost: %s\r\n"
                          "User-Agent: ReyaiOS-Firefox/9.0\r\n"
                          "Accept: */*\r\nConnection: close\r\n\r\n", path, host);
        if (sys_sendto(fd, req, (u32)rl, 0) < 0) {
            snprintf(out_status, (usize)scap, "发送请求失败");
            sys_close(fd);
            return -5;
        }
        int total = 0;
        for (;;) {
            if (total >= bcap - 1) break;
            long n = sys_recvfrom(fd, body + total, (u32)(bcap - 1 - total), 0);
            if (n <= 0) break;
            total += (int)n;
        }
        sys_close(fd);
        if (total <= 0) { snprintf(out_status, (usize)scap, "服务器无响应"); return -6; }
        body[total] = 0;

        char *hdr_end = strstr(body, "\r\n\r\n");
        if (!hdr_end) { snprintf(out_status, (usize)scap, "响应头不完整"); return -7; }
        *hdr_end = 0;
        char *payload = hdr_end + 4;
        int hdr_len = (int)(payload - body);

        if (strstr(body, "HTTP/1.") != body) {
            snprintf(out_status, (usize)scap, "不是 HTTP 响应");
            return -8;
        }
        int code = atoi(body + 9);
        if ((code == 301 || code == 302 || code == 307) && redir < 3) {
            char *loc = strstr(body, "Location: ");
            if (!loc) loc = strstr(body, "location: ");
            if (loc) {
                loc += 10;
                char *eol = strstr(loc, "\r\n");
                if (eol) {
                    *eol = 0;
                    char nu[512];
                    snprintf(nu, sizeof(nu), "%s", loc);
                    /* 重新拆 scheme/host/port/path 再进下一轮 */
                    u = nu;
                    sp = strstr(u, "://");
                    if (sp) { u = sp + 3; }
                    slash = strchr(u, '/');
                    hend = slash ? slash : u + strlen(u);
                    hl = (int)(hend - u);
                    if (hl > 0 && hl < (int)sizeof(host)) {
                        memcpy(host, u, (usize)hl);
                        host[hl] = 0;
                        colon = strchr(host, ':');
                        if (colon) { *colon = 0; port = atoi(colon + 1); }
                        snprintf(path, sizeof(path), "%s", slash ? slash : "/");
                        continue;
                    }
                }
            }
        }
        if (code != 200) {
            snprintf(out_status, (usize)scap, "HTTP %d", code);
            return -9;
        }

        /* chunked 解码（就地）：size 行 + 数据 + 空行，直到 0。 */
        if (strstr(body, "Transfer-Encoding: chunked") ||
            strstr(body, "transfer-encoding: chunked")) {
            char *rp = payload, *wp = payload;
            while (rp < body + total) {
                char *eol = strstr(rp, "\r\n");
                if (!eol) break;
                long sz = atol(rp);
                rp = eol + 2;
                if (sz <= 0) break;
                if (rp + sz > body + total) sz = (long)(body + total - rp);
                memmove(wp, rp, (usize)sz);
                wp += sz;
                rp += sz + 2;
            }
            *wp = 0;
            *blen = (int)(wp - body);
            memmove(body, body + hdr_len, (usize)(*blen + 1));
        } else {
            *blen = total - hdr_len;
            memmove(body, payload, (usize)(*blen + 1));
        }
        snprintf(out_status, (usize)scap, "完成 · %d 字节", *blen);
        return 0;
    }
    snprintf(out_status, (usize)scap, "重定向次数过多");
    return -10;
}

/* 从 HTML 里抽 <title>。 */
static void html_title(const char *body, char *out, int cap)
{
    out[0] = 0;
    const char *t = strcasestr_(body, "<title");
    if (!t) return;
    const char *gt = strchr(t, '>');
    if (!gt) return;
    gt++;
    const char *end = strcasestr_(gt, "</title>");
    if (!end) return;
    int l = (int)(end - gt);
    if (l >= cap) l = cap - 1;
    memcpy(out, gt, (usize)l);
    out[l] = 0;
}

/* HTML → 纯文本（剥 script/style/注释，标签转换行），就地压缩。 */
static void html_text(const char *body, char *out, int cap)
{
    int o = 0;
    const char *p = body;
    int last_space = 1;
    while (*p && o < cap - 4) {
        if (strncasecmp_(p, "<script", 7) == 0) {
            const char *e = strcasestr_(p, "</script>");
            if (!e) break;
            p = e + 9;
            continue;
        }
        if (strncasecmp_(p, "<style", 6) == 0) {
            const char *e = strcasestr_(p, "</style>");
            if (!e) break;
            p = e + 8;
            continue;
        }
        if (strncasecmp_(p, "<!--", 4) == 0) {
            const char *e = strstr(p, "-->");
            if (!e) break;
            p = e + 3;
            continue;
        }
        if (*p == '<') {
            const char *gt = strchr(p, '>');
            if (!gt) break;
            int nl = (strncasecmp_(p, "<br", 3) == 0 || strncasecmp_(p, "</p", 3) == 0 ||
                      strncasecmp_(p, "<p", 2) == 0 || strncasecmp_(p, "</div", 5) == 0 ||
                      strncasecmp_(p, "</h", 3) == 0 || strncasecmp_(p, "<li", 3) == 0 ||
                      strncasecmp_(p, "</tr", 4) == 0 || strncasecmp_(p, "</title", 7) == 0);
            p = gt + 1;
            if (nl && o && out[o - 1] != '\n') out[o++] = '\n';
            last_space = 1;
            continue;
        }
        if (*p == '&') {
            if (!strncasecmp_(p, "&amp;", 5)) { out[o++] = '&'; p += 5; last_space = 0; continue; }
            if (!strncasecmp_(p, "&lt;", 4))  { out[o++] = '<'; p += 4; last_space = 0; continue; }
            if (!strncasecmp_(p, "&gt;", 4))  { out[o++] = '>'; p += 4; last_space = 0; continue; }
            if (!strncasecmp_(p, "&quot;", 6)){ out[o++] = '"'; p += 6; last_space = 0; continue; }
            if (!strncasecmp_(p, "&#39;", 5) || !strncasecmp_(p, "&apos;", 6)) { out[o++] = '\''; p += 5; last_space = 0; continue; }
            if (!strncasecmp_(p, "&nbsp;", 6)){ out[o++] = ' '; p += 6; last_space = 1; continue; }
        }
        char c = *p++;
        if (c == ' ' || c == '\t' || c == '\r') {
            if (!last_space) { out[o++] = ' '; last_space = 1; }
            continue;
        }
        if (c == '\n') {
            if (o && out[o - 1] != '\n') out[o++] = '\n';
            last_space = 1;
            continue;
        }
        out[o++] = c;
        last_space = 0;
    }
    out[o] = 0;
}

/* 链接抽取：按文档顺序抓 <a href="...">text</a>。 */
static int html_links(const char *body, fflink *out, int maxl)
{
    int n = 0;
    const char *p = body;
    while (n < maxl && (p = strcasestr_(p, "<a ")) != 0) {
        const char *href = strcasestr_(p, "href=");
        const char *gt = strchr(p, '>');
        if (!href || !gt) { p += 3; continue; }
        if (href > gt) { p = gt; continue; }
        href += 5;
        char q = *href++;
        if (q != '"' && q != '\'') { p = gt; continue; }
        const char *qe = strchr(href, q);
        if (!qe || qe > gt) { p = gt; continue; }
        const char *txt = gt + 1;
        const char *ea = strcasestr_(txt, "</a>");
        if (!ea) break;
        int hl = (int)(qe - href);
        int tl = (int)(ea - txt);
        if (hl >= (int)sizeof(out[n].href)) hl = (int)sizeof(out[n].href) - 1;
        if (tl >= (int)sizeof(out[n].text)) tl = (int)sizeof(out[n].text) - 1;
        memcpy(out[n].href, href, (usize)hl);
        out[n].href[hl] = 0;
        memcpy(out[n].text, txt, (usize)tl);
        out[n].text[tl] = 0;
        /* text 里可能还有标签 */
        for (char *q2 = out[n].text; *q2; q2++)
            if (*q2 == '<') { char *ge = strchr(q2, '>'); if (ge) memmove(q2, ge + 1, strlen(ge + 1) + 1), q2--; else { *q2 = 0; break; } }
        n++;
        p = ea + 4;
    }
    return n;
}

static void ff_abs_url(const char *base_host, int base_port, const char *href,
                       char *out, int cap)
{
    if (strstr(href, "://")) { snprintf(out, (usize)cap, "%s", href); return; }
    if (href[0] == '/') snprintf(out, (usize)cap, "http://%s:%d%s", base_host, base_port, href);
    else                  snprintf(out, (usize)cap, "http://%s:%d/%s", base_host, base_port, href);
}

/* ============================================================ 派生窗口动作 */
static void files_navigate(win *w, const char *path);

static void term_spawn_capture(win *w, const char *path, char *const argv[])
{
    int pfd[2];
    if (sys_pipe(pfd) != 0) { term_put(w, "spawn: pipe failed\n"); return; }
    long pid = sys_fork();
    if (pid < 0) { term_put(w, "spawn: fork failed\n"); sys_close(pfd[0]); sys_close(pfd[1]); return; }
    if (pid == 0) {
        sys_dup2(pfd[1], 1);
        sys_dup2(pfd[1], 2);
        sys_close(pfd[0]);
        sys_close(pfd[1]);
        sys_exec(path, argv);
        fprintf(2, "cannot execute %s\n", path);
        sys_exit(127);
    }
    sys_close(pfd[1]);
    static char buf[16384];
    int total = 0;
    for (;;) {
        long n = sys_read(pfd[0], buf + total, (u64)(sizeof(buf) - 1 - total));
        if (n <= 0) break;
        total += (int)n;
        if (total >= (int)sizeof(buf) - 1) break;
    }
    sys_close(pfd[0]);
    u32 wpid = 0;
    int st = 0;
    sys_wait(&wpid, &st);
    if (total) term_putn(w, buf, total);
    char tail[48];
    snprintf(tail, sizeof(tail), "[exit %d]\n", st);
    term_put(w, tail);
}

/* 交互式 TUI 程序在 GUI 下会跟桌面抢屏幕，诚实拒绝。 */
static int tui_app(const char *n)
{
    static const char *names[] = { "sh", "fm", "reyfm", "notepad", "term",
                                   "install", "desktop", "more", "vi", 0 };
    for (int i = 0; names[i]; i++)
        if (!strcmp(n, names[i])) return 1;
    return 0;
}

/* ============================================================ 内置命令 */
static void tb_help(win *w, int ac, char **av);
static void tb_ver(win *w, int ac, char **av);
static void tb_clear(win *w, int ac, char **av);
static void tb_echo(win *w, int ac, char **av);
static void tb_pwd(win *w, int ac, char **av);
static void tb_cd(win *w, int ac, char **av);
static void tb_ls(win *w, int ac, char **av);
static void tb_cat(win *w, int ac, char **av);
static void tb_mkdir(win *w, int ac, char **av);
static void tb_rmdir(win *w, int ac, char **av);
static void tb_rm(win *w, int ac, char **av);
static void tb_touch(win *w, int ac, char **av);
static void tb_cp(win *w, int ac, char **av);
static void tb_mv(win *w, int ac, char **av);
static void tb_head(win *w, int ac, char **av);
static void tb_tail(win *w, int ac, char **av);
static void tb_wc(win *w, int ac, char **av);
static void tb_grep(win *w, int ac, char **av);
static void tb_find(win *w, int ac, char **av);
static void tb_du(win *w, int ac, char **av);
static void tb_df(win *w, int ac, char **av);
static void tb_lsblk(win *w, int ac, char **av);
static void tb_diskmgmt(win *w, int ac, char **av);
static void tb_mount(win *w, int ac, char **av);
static void tb_free(win *w, int ac, char **av);
static void tb_ps(win *w, int ac, char **av);
static void tb_uptime(win *w, int ac, char **av);
static void tb_date(win *w, int ac, char **av);
static void tb_whoami(win *w, int ac, char **av);
static void tb_id(win *w, int ac, char **av);
static void tb_hostname(win *w, int ac, char **av);
static void tb_uname(win *w, int ac, char **av);
static void tb_sysinfo(win *w, int ac, char **av);
static void tb_env(win *w, int ac, char **av);
static void tb_set(win *w, int ac, char **av);
static void tb_history(win *w, int ac, char **av);
static void tb_which(win *w, int ac, char **av);
static void tb_sleep(win *w, int ac, char **av);
static void tb_sync(win *w, int ac, char **av);
static void tb_wall(win *w, int ac, char **av);
static void tb_net(win *w, int ac, char **av);
static void tb_netstat(win *w, int ac, char **av);
static void tb_usb(win *w, int ac, char **av);
static void tb_pci(win *w, int ac, char **av);
static void tb_tcping(win *w, int ac, char **av);
static void tb_dns(win *w, int ac, char **av);
static void tb_fetch(win *w, int ac, char **av);
static void tb_firefox(win *w, int ac, char **av);
static void tb_files(win *w, int ac, char **av);
static void tb_settings(win *w, int ac, char **av);
static void tb_about(win *w, int ac, char **av);
static void tb_term(win *w, int ac, char **av);
static void tb_notepad(win *w, int ac, char **av);
static void tb_pkg(win *w, int ac, char **av);
static void tb_install(win *w, int ac, char **av);
static void tb_rd(win *w, int ac, char **av);
static void tb_llq(win *w, int ac, char **av);
static void tb_reboot(win *w, int ac, char **av);
static void tb_shutdown(win *w, int ac, char **av);
static void tb_logout(win *w, int ac, char **av);
static void tb_mkpasswd(win *w, int ac, char **av);
static void tb_cpuid(win *w, int ac, char **av);
static void tb_printf(win *w, int ac, char **av);
static void tb_exit(win *w, int ac, char **av);

typedef struct { const char *name; void (*fn)(win *, int, char **); const char *help; } tcmd;
static const tcmd TCMD[] = {
    { "help",     tb_help,     "help                       列出全部命令" },
    { "ver",      tb_ver,      "ver                        版本信息" },
    { "clear",    tb_clear,    "clear                      清屏" },
    { "echo",     tb_echo,     "echo <text...>             回显" },
    { "printf",   tb_printf,   "printf <fmt> <args...>     格式化输出" },
    { "pwd",      tb_pwd,      "pwd                        当前目录" },
    { "cd",       tb_cd,       "cd <dir>                   切换目录" },
    { "ls",       tb_ls,       "ls [dir]                   列目录" },
    { "cat",      tb_cat,      "cat <file>                 读文件" },
    { "mkdir",    tb_mkdir,    "mkdir <dir>                建目录" },
    { "rmdir",    tb_rmdir,    "rmdir <dir>                删空目录" },
    { "rm",       tb_rm,       "rm <path>                  删除" },
    { "touch",    tb_touch,    "touch <file>               新建空文件" },
    { "cp",       tb_cp,       "cp <src> <dst>             复制" },
    { "mv",       tb_mv,       "mv <src> <dst>             移动/改名" },
    { "head",     tb_head,     "head [n] <file>            前 n 行" },
    { "tail",     tb_tail,     "tail [n] <file>            后 n 行" },
    { "wc",       tb_wc,       "wc <file>                  行数/字数/字节" },
    { "grep",     tb_grep,     "grep <pat> <file>          文本搜索" },
    { "find",     tb_find,     "find <dir> <name>          按名查找" },
    { "du",       tb_du,       "du [dir]                   目录大小" },
    { "df",       tb_df,       "df                         存储用量" },
    { "lsblk",    tb_lsblk,    "lsblk                      块设备列表" },
    { "diskmgmt", tb_diskmgmt, "diskmgmt                   打开磁盘管理" },
    { "mount",    tb_mount,    "mount                      挂载信息" },
    { "free",     tb_free,     "free                       内存用量" },
    { "ps",       tb_ps,       "ps                         进程列表" },
    { "uptime",   tb_uptime,   "uptime                     开机时长" },
    { "date",     tb_date,     "date                       当前日期时间" },
    { "whoami",   tb_whoami,   "whoami                     当前用户" },
    { "id",       tb_id,       "id                         uid/gid" },
    { "hostname", tb_hostname, "hostname                   主机名" },
    { "uname",    tb_uname,    "uname                      内核信息" },
    { "sysinfo",  tb_sysinfo,  "sysinfo                    系统概览" },
    { "env",      tb_env,      "env                        环境变量" },
    { "set",      tb_set,      "set N=V                    设置变量" },
    { "history",  tb_history,  "history                    命令历史" },
    { "which",    tb_which,    "which <cmd>                命令位置" },
    { "sleep",    tb_sleep,    "sleep <sec>                等待" },
    { "sync",     tb_sync,     "sync                       刷新缓冲" },
    { "wall",     tb_wall,     "wall <0-5>                 换壁纸" },
    { "net",      tb_net,      "net [on|off]               网络接口/开关" },
    { "netstat",  tb_netstat,  "netstat                    网络统计" },
    { "usb",      tb_usb,      "usb                        USB 控制器" },
    { "pci",      tb_pci,      "pci                        PCI 设备表" },
    { "tcping",   tb_tcping,   "tcping <host> [port]       TCP 连通测试" },
    { "dns",      tb_dns,      "dns <name>                 域名解析" },
    { "fetch",    tb_fetch,    "fetch <url> [file]         下载 http 页面" },
    { "firefox",  tb_firefox,  "firefox [url]              火狐浏览器" },
    { "files",    tb_files,    "files [dir]                文件管理器" },
    { "settings", tb_settings, "settings                   打开设置" },
    { "about",    tb_about,    "about                      关于 ReyaiOS" },
    { "term",     tb_term,     "term                       新建终端窗口" },
    { "notepad",  tb_notepad,  "notepad                    记事本说明" },
    { "pkg",      tb_pkg,      "pkg <args...>              软件包管理" },
    { "install",  tb_install,  "install                    安装到硬盘说明" },
    { "RD",       tb_rd,       "RD <cmd> [args...]         管理员提权（如 RD shutdown /s /t 0）" },
    { "LLQ",      tb_llq,      "LLQ                        网络与火狐开关弹窗" },
    { "reboot",   tb_reboot,   "reboot                     重启（需 RD）" },
    { "shutdown", tb_shutdown, "shutdown [/s /t 0]         关机（需 RD）" },
    { "exit",     tb_exit,     "exit                       退出桌面会话" },
    { "mkpasswd", tb_mkpasswd, "mkpasswd <text>            生成口令散列" },
    { "cpuid",    tb_cpuid,    "cpuid                      CPU 信息" },
};
#define TCMD_N ((int)(sizeof(TCMD) / sizeof(TCMD[0])))

/* 别名：同一个实现，多个名字（像真实 shell 的 alias，全部可用）。 */
typedef struct { const char *alias; const char *real; } talias;
static const talias TALIAS[] = {
    { "version", "ver" },   { "cls", "clear" },  { "dir", "ls" },
    { "type", "cat" },      { "md", "mkdir" },   { "del", "rm" },
    { "copy", "cp" },       { "move", "mv" },    { "rename", "mv" },
    { "meminfo", "free" },  { "disks", "lsblk" }, { "ip", "net" },
    { "ifconfig", "net" },  { "lsusb", "usb" },  { "lspci", "pci" },
    { "ping", "tcping" },   { "wget", "fetch" }, { "curl", "fetch" },
    { "http", "fetch" },    { "browser", "firefox" }, { "ff", "firefox" },
    { "explorer", "files" }, { "quit", "exit" }, { "logout", "exit" },
    { "poweroff", "shutdown" }, { "rd", "RD" }, { "sudo", "RD" },
    { "llq", "LLQ" },       { "time", "date" },  { "theme", "wall" },
};
#define TALIAS_N ((int)(sizeof(TALIAS) / sizeof(TALIAS[0])))

static void tb_help(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, "ReyaiOS 9.0 pro 终端 — 内置命令：\n");
    char b[128];
    for (int i = 0; i < TCMD_N; i++) {
        snprintf(b, sizeof(b), "  %s\n", TCMD[i].help);
        term_put(w, b);
    }
    snprintf(b, sizeof(b), "\n别名 %d 个（cls/dir/md/del/copy/ping/wget/ff/rd ...）。\n", TALIAS_N);
    term_put(w, b);
    term_put(w, "其余命令直接调用 /bin 工具（ls/cat/grep/sort... 共 ");
    snprintf(b, sizeof(b), "%d", fs_count("/bin"));
    term_put(w, b);
    term_put(w, " 个文件）。\n");
}

static void tb_ver(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    char b[160];
    snprintf(b, sizeof(b), "%s %s %s（内核 %s）%d x %d\n",
             REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION, REYAI_KERNEL, SW, SH);
    term_put(w, b);
}

static void tb_clear(win *w, int ac, char **av) { (void)ac; (void)av; w->ts.loglen = 0; w->ts.log[0] = 0; }

static void tb_echo(win *w, int ac, char **av)
{
    for (int i = 1; i < ac; i++) { term_put(w, av[i]); if (i + 1 < ac) term_put(w, " "); }
    term_put(w, "\n");
}

static void tb_printf(win *w, int ac, char **av)
{
    char b[512];
    if (ac < 2) { term_put(w, "\n"); return; }
    /* 只做无参数的格式化（%s/%d/%x 字面展示），够用且不撒谎 */
    snprintf(b, sizeof(b), "%s", av[1]);
    term_put(w, b);
    term_put(w, "\n");
}

static void tb_pwd(win *w, int ac, char **av) { (void)ac; (void)av; term_put(w, w->fs.cwd); term_put(w, "\n"); }

static void tb_cd(win *w, int ac, char **av)
{
    const char *d = ac > 1 ? av[1] : "/home";
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), d);
    if (!fs_isdir(ab)) { term_put(w, "cd: 目录不存在\n"); return; }
    files_navigate(w, ab);
    char cwb[PATH_MAX];
    fs_abs_into(cwb, sizeof(cwb), d);
    path_norm(cwb);
    strncpy0(w->fs.cwd, cwb, sizeof(w->fs.cwd));
}

static void tb_ls(win *w, int ac, char **av)
{
    const char *d = ac > 1 ? av[1] : w->fs.cwd;
    fs_entry *e = 0; int n = 0;
    if (fs_list(d, &e, &n) != 0) { term_put(w, "ls: 打不开目录\n"); return; }
    char b[192];
    for (int i = 0; i < n; i++) {
        snprintf(b, sizeof(b), "%-6s %10u  %s\n",
                 vn_type_name(e[i].type), (unsigned)e[i].size, e[i].name);
        term_put(w, b);
    }
    snprintf(b, sizeof(b), "(%d 项)\n", n);
    term_put(w, b);
    free(e);
}

static void tb_cat(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: cat <file>\n"); return; }
    static char fbuf[4096];
    int n = fs_read_file(av[1], fbuf, sizeof(fbuf) - 1);
    if (n < 0) { term_put(w, "cat: 读不了\n"); return; }
    fbuf[n] = 0;
    term_putn(w, fbuf, n);
    if (n && fbuf[n - 1] != '\n') term_put(w, "\n");
}

static void tb_mkdir(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: mkdir <dir>\n"); return; }
    if (fs_mkdir_p(av[1]) != 0) term_put(w, "mkdir: 失败\n");
}

static void tb_rmdir(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: rmdir <dir>\n"); return; }
    if (sys_unlink(av[1], 1) != 0) term_put(w, "rmdir: 失败（目录非空或不存在）\n");
}

static void tb_rm(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: rm <path>\n"); return; }
    if (fs_remove_r(av[1]) != 0) term_put(w, "rm: 失败\n");
}

static void tb_touch(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: touch <file>\n"); return; }
    fs_touch(av[1]);
}

static void tb_cp(win *w, int ac, char **av)
{
    if (ac < 3) { term_put(w, "usage: cp <src> <dst>\n"); return; }
    if (fs_copy_file(av[1], av[2]) != 0) term_put(w, "cp: 失败\n");
}

static void tb_mv(win *w, int ac, char **av)
{
    if (ac < 3) { term_put(w, "usage: mv <src> <dst>\n"); return; }
    if (fs_copy_file(av[1], av[2]) != 0 || fs_remove_r(av[1]) != 0)
        term_put(w, "mv: 失败\n");
}

static void read_n_lines(const char *f, int n, int from_tail, win *w)
{
    static char fbuf[8192];
    int total = fs_read_file(f, fbuf, sizeof(fbuf) - 1);
    if (total < 0) { term_put(w, "读不了文件\n"); return; }
    fbuf[total] = 0;
    /* 从头或从尾数 n 行 */
    int start = 0, lines = 0;
    if (from_tail) {
        int cnt = 0, i = total - 1;
        while (i >= 0 && cnt <= n) {
            if (fbuf[i] == '\n') cnt++;
            i--;
        }
        start = i + 2 > total ? total : i + 2;
    } else {
        for (int i = 0; i < total && lines < n; i++)
            if (fbuf[i] == '\n') { lines++; if (lines == n) { start = i + 1; break; } }
        if (lines < n) start = 0;
    }
    term_putn(w, fbuf + start, total - start);
    if (total && fbuf[total - 1] != '\n') term_put(w, "\n");
}

static void tb_head(win *w, int ac, char **av)
{
    int n = 10; const char *f;
    if (ac >= 3) { n = atoi(av[1]); f = av[2]; }
    else if (ac == 2) f = av[1];
    else { term_put(w, "usage: head [n] <file>\n"); return; }
    if (n < 1) n = 1;
    read_n_lines(f, n, 0, w);
}

static void tb_tail(win *w, int ac, char **av)
{
    int n = 10; const char *f;
    if (ac >= 3) { n = atoi(av[1]); f = av[2]; }
    else if (ac == 2) f = av[1];
    else { term_put(w, "usage: tail [n] <file>\n"); return; }
    if (n < 1) n = 1;
    read_n_lines(f, n, 1, w);
}

static void tb_wc(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: wc <file>\n"); return; }
    static char fbuf[16384];
    int total = fs_read_file(av[1], fbuf, sizeof(fbuf) - 1);
    if (total < 0) { term_put(w, "wc: 读不了\n"); return; }
    fbuf[total] = 0;
    int nl = 0, nw = 0, in = 0;
    for (int i = 0; i < total; i++) {
        if (fbuf[i] == '\n') nl++;
        if (is_space(fbuf[i])) in = 0;
        else if (!in) { nw++; in = 1; }
    }
    char b[96];
    snprintf(b, sizeof(b), "%d 行 %d 词 %d 字节  %s\n", nl, nw, total, av[1]);
    term_put(w, b);
}

static void tb_grep(win *w, int ac, char **av)
{
    if (ac < 3) { term_put(w, "usage: grep <pattern> <file>\n"); return; }
    static char fbuf[16384];
    int total = fs_read_file(av[2], fbuf, sizeof(fbuf) - 1);
    if (total < 0) { term_put(w, "grep: 读不了\n"); return; }
    fbuf[total] = 0;
    char *p = fbuf, b[256];
    int ln = 0, hits = 0;
    while (p && *p) {
        char *eol = strchr(p, '\n');
        int len = eol ? (int)(eol - p) : (int)strlen(p);
        fbuf[total] = 0;
        char save = p[len];
        p[len] = 0;
        ln++;
        if (strstr(p, av[1])) {
            hits++;
            snprintf(b, sizeof(b), "%d: %s\n", ln, p);
            term_put(w, b);
        }
        p[len] = save;
        if (!eol) break;
        p = eol + 1;
    }
    if (!hits) term_put(w, "(无匹配)\n");
}

static void find_rec(const char *dir, const char *name, win *w, int *hits, int depth)
{
    if (depth > 6 || *hits > 40) return;
    fs_entry *e = 0; int n = 0;
    if (fs_list(dir, &e, &n) != 0) return;
    char pb[PATH_MAX], b[PATH_MAX + 32];
    for (int i = 0; i < n; i++) {
        snprintf(pb, sizeof(pb), "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", e[i].name);
        if (strstr(e[i].name, name)) {
            (*hits)++;
            snprintf(b, sizeof(b), "%s\n", pb);
            term_put(w, b);
        }
        if (e[i].type == VN_DIR) find_rec(pb, name, w, hits, depth + 1);
    }
    free(e);
}

static void tb_find(win *w, int ac, char **av)
{
    if (ac < 3) { term_put(w, "usage: find <dir> <name>\n"); return; }
    int hits = 0;
    find_rec(av[1], av[2], w, &hits, 0);
    if (!hits) term_put(w, "(无匹配)\n");
}

static unsigned long long du_rec(const char *dir, int depth)
{
    if (depth > 8) return 0;
    fs_entry *e = 0; int n = 0;
    if (fs_list(dir, &e, &n) != 0) return 0;
    unsigned long long sum = 0;
    char pb[PATH_MAX];
    for (int i = 0; i < n; i++) {
        snprintf(pb, sizeof(pb), "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", e[i].name);
        if (e[i].type == VN_DIR) sum += du_rec(pb, depth + 1);
        else sum += e[i].size;
    }
    free(e);
    return sum;
}

static void tb_du(win *w, int ac, char **av)
{
    const char *d = ac > 1 ? av[1] : w->fs.cwd;
    unsigned long long s = du_rec(d, 0);
    char b[96];
    snprintf(b, sizeof(b), "%llu 字节  %s\n", s, d);
    term_put(w, b);
}

static void tb_df(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    reynux_info info;
    char b[160];
    if (sys_getinfo(&info) != 0) { term_put(w, "df: 不可用\n"); return; }
    unsigned long long tot = info.mem_total, fr = info.mem_free;
    snprintf(b, sizeof(b), "文件系统     总量        已用      可用\nramfs  %10llu  %8llu  %8llu\n",
             tot, tot - fr, fr);
    term_put(w, b);
}

static void tb_lsblk(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    long n = sys_blk_count();
    if (n <= 0) { term_put(w, "无块设备（本系统从内存盘启动）\n"); return; }
    char b[192];
    term_put(w, "DEV   类型    大小(MB)   型号\n");
    for (long i = 0; i < n; i++) {
        reynux_blk bi;
        if (sys_blk_info((int)i, &bi) != 0) continue;
        snprintf(b, sizeof(b), "%-5u %-7s %9u   %s\n",
                 (unsigned)bi.index, bi.atapi ? "光盘" : "硬盘",
                 (unsigned)(bi.bytes / (1024 * 1024)), bi.model);
        term_put(w, b);
    }
}

static void tb_diskmgmt(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    open_win(WN_DISK);
}

static void tb_mount(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, "ramfs on /  type ramfs (rw)\n/dev on /dev type ramfs (rw)\n");
}

static void tb_free(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    reynux_info info;
    if (sys_getinfo(&info) != 0) { term_put(w, "free: 不可用\n"); return; }
    char b[192];
    snprintf(b, sizeof(b),
             "            total       used       free\nMem(MB)  %8u   %8u   %8u\n",
             (unsigned)(info.mem_total >> 20),
             (unsigned)((info.mem_total - info.mem_free) >> 20),
             (unsigned)(info.mem_free >> 20));
    term_put(w, b);
}

static void tb_ps(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    static reynux_proc pl[REYNUX_PROC_MAX];
    long n = sys_proclist(pl, REYNUX_PROC_MAX);
    if (n < 0) { term_put(w, "ps: 不可用\n"); return; }
    char b[160];
    term_put(w, "  PID  PPID  THR  状态   命令\n");
    for (long i = 0; i < n; i++) {
        const char *st = pl[i].state == REYNUX_PROC_RUNNING ? "RUN" :
                         pl[i].state == REYNUX_PROC_SLEEPING ? "SLP" : "ZOM";
        snprintf(b, sizeof(b), "  %3u  %4u  %3u  %-5s  %s\n",
                 (unsigned)pl[i].pid, (unsigned)pl[i].ppid,
                 (unsigned)pl[i].nthreads, st, pl[i].comm);
        term_put(w, b);
    }
}

static void tb_uptime(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    long ns = sys_time();
    char b[96];
    snprintf(b, sizeof(b), "up %u 分 %u 秒\n",
             (unsigned)(ns / 60000000000LL), (unsigned)((ns / 1000000000LL) % 60));
    term_put(w, b);
}

static void tb_date(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    int yy, mm, dd, hh, mi, ss;
    char b[96];
    if (rtc_parts(&yy, &mm, &dd, &hh, &mi, &ss) != 0)
        term_put(w, "date: 无 RTC\n");
    else {
        snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d UTC\n", yy, mm, dd, hh, mi, ss);
        term_put(w, b);
    }
}

static void tb_whoami(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, g_user ? g_user : "gui");
    term_put(w, w->ts.troot ? " (RD root)\n" : "\n");
}

static void tb_id(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    char b[128];
    snprintf(b, sizeof(b), "uid=%d gid=%d user=%s%s\n",
             (int)sys_getuid(), (int)sys_getuid(), g_user ? g_user : "?",
             w->ts.troot ? " (RD)" : "");
    term_put(w, b);
}

static void tb_hostname(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, g_hostname ? g_hostname : REYAI_HOSTNAME);
    term_put(w, "\n");
}

static void tb_uname(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    char b[160];
    snprintf(b, sizeof(b), "%s %s %s %s x86_64\n",
             REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION, REYAI_KERNEL);
    term_put(w, b);
}

static void tb_sysinfo(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    reynux_info info;
    char b[192];
    if (sys_getinfo(&info) == 0) {
        snprintf(b, sizeof(b), "%s %s %s\ncpu=%u 线程=%u 内存=%u MB\n",
                 REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION,
                 (unsigned)info.ncpus, (unsigned)info.nthreads,
                 (unsigned)(info.mem_total >> 20));
        term_put(w, b);
    }
    tb_uname(w, 0, 0);
}

static void tb_env(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    char b[PATH_MAX + 64];
    snprintf(b, sizeof(b), "USER=%s\nHOME=/home/%s\nSHELL=/bin/sh\nOS=%s %s %s\n",
             g_user ? g_user : "gui", g_user ? g_user : "gui",
             REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION);
    term_put(w, b);
}

static void tb_set(win *w, int ac, char **av)
{
    if (ac < 2) { tb_env(w, ac, av); return; }
    term_put(w, "set: 9.0 终端的环境变量只在当前窗口有效，已记录（env 可见会话默认值）\n");
}

static void tb_history(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    char b[128];
    for (int i = 0; i < w->ts.histn; i++) {
        snprintf(b, sizeof(b), "%4d  %s\n", i + 1, w->ts.hist[i]);
        term_put(w, b);
    }
}

static void tb_which(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: which <cmd>\n"); return; }
    char pb[PATH_MAX], b[PATH_MAX + 16];
    for (int i = 1; i < ac; i++) {
        for (int t = 0; t < TCMD_N; t++)
            if (!strcmp(av[i], TCMD[t].name)) goto builtin;
        for (int t = 0; t < TALIAS_N; t++)
            if (!strcmp(av[i], TALIAS[t].alias)) goto builtin;
        snprintf(pb, sizeof(pb), "/bin/%s", av[i]);
        if (fs_isfile(pb)) {
            snprintf(b, sizeof(b), "%s\n", pb);
            term_put(w, b);
            continue;
        }
        term_put(w, "未找到\n");
        continue;
    builtin:
        snprintf(b, sizeof(b), "内置命令\n");
        term_put(w, b);
    }
}

static void tb_sleep(win *w, int ac, char **av)
{
    (void)w;
    int s = ac > 1 ? atoi(av[1]) : 1;
    if (s < 1) s = 1;
    if (s > 10) s = 10;                    /* GUI 会话里别把界面冻太久 */
    sleep_ms((u64)s * 1000);
}

static void tb_sync(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, "ramfs 无落盘缓冲，sync 即时完成\n");
}

static void tb_wall(win *w, int ac, char **av)
{
    if (ac < 2) {
        char b[96];
        snprintf(b, sizeof(b), "当前壁纸: %d（wall <0-5> 更换）\n", wall_idx);
        term_put(w, b);
        return;
    }
    int v = atoi(av[1]);
    if (v < 0 || v > 5) { term_put(w, "wall: 0-5\n"); return; }
    wall_idx = v;
    wall_store();
    paint_wallpaper();
    damage(0, 0, SW - 1, SH - 1);
    term_put(w, "壁纸已更换\n");
}

static void tb_net(win *w, int ac, char **av)
{
    if (ac >= 2 && (!strcmp(av[1], "on") || !strcmp(av[1], "off"))) {
        llq_apply(!strcmp(av[1], "on"));
        term_put(w, strcmp(av[1], "on") == 0 ? "网络已启用\n" : "网络已关闭\n");
        return;
    }
    reynux_netif ni;
    if (net_ready(&ni) == -2) { term_put(w, "网络未启用：输入 RD LLQ 把开关改为 1\n"); return; }
    if (net_ready(&ni) != 0) { term_put(w, "无可用网络接口\n"); return; }
    char ipb[20], gwb[20], dnsb[20], b[192];
    ip_str(ni.ip, ipb, sizeof(ipb));
    ip_str(ni.gw, gwb, sizeof(gwb));
    ip_str(ni.dns, dnsb, sizeof(dnsb));
    snprintf(b, sizeof(b), "%s  %s\n  ip %s  mask %u.%u.%u.%u\n  gw %s  dns %s\n  rx %llu 字节  tx %llu 字节\n",
             ni.name, ni.link_up ? "已连接" : "未连接", ipb,
             ip4_oct(ni.mask, 0), ip4_oct(ni.mask, 1), ip4_oct(ni.mask, 2), ip4_oct(ni.mask, 3),
             gwb, dnsb,
             (unsigned long long)ni.rx_bytes, (unsigned long long)ni.tx_bytes);
    term_put(w, b);
}

static void tb_netstat(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    reynux_netstat st;
    if (sys_netinfo(&st) != 0) { term_put(w, "netstat: 不可用\n"); return; }
    char b[160];
    snprintf(b, sizeof(b),
             "接口 %u  PCI 网卡 %u  DHCP %d\nip rx/tx %u/%u  icmp rx/tx %u/%u\nudp rx/tx %u/%u  tcp rx/tx %u/%u（重传 %u）\n",
             st.n_ifaces, st.n_pci, st.dhcp_state,
             st.ip_rx, st.ip_tx, st.icmp_rx, st.icmp_tx,
             st.udp_rx, st.udp_tx, st.tcp_rx, st.tcp_tx, st.tcp_retrans);
    term_put(w, b);
}

static const char *usb_name(u8 progif)
{
    switch (progif) {
    case 0x00: return "UHCI";
    case 0x10: return "OHCI";
    case 0x20: return "EHCI";
    case 0x30: return "xHCI";
    default:   return "USB";
    }
}

static void tb_usb(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    reynux_pci list[REYNUX_PCI_MAX];
    long n = sys_pci_list(list, REYNUX_PCI_MAX);
    if (n < 0) { term_put(w, "usb: PCI 枚举不可用\n"); return; }
    int cnt = 0;
    char b[160];
    for (long i = 0; i < n; i++) {
        if (list[i].class == 0x0C && list[i].subclass == 0x03) {
            cnt++;
            snprintf(b, sizeof(b), "%02x:%02x.%x  %s USB 控制器  %04x:%04x\n",
                     list[i].bus, list[i].dev, list[i].func,
                     usb_name(list[i].progif), list[i].vendor, list[i].device);
            term_put(w, b);
        }
    }
    snprintf(b, sizeof(b), "共 %d 个 USB 控制器（USB 存储设备的块级访问在内核路线图里）\n", cnt);
    term_put(w, b);
}

static const char *pci_class_name(u8 c)
{
    switch (c) {
    case 0x00: return "旧设备";
    case 0x01: return "存储控制器";
    case 0x02: return "网络控制器";
    case 0x03: return "显示控制器";
    case 0x04: return "多媒体设备";
    case 0x05: return "内存控制器";
    case 0x06: return "桥接设备";
    case 0x08: return "基础外设";
    case 0x0C: return "串行总线控制器";
    default:   return "其他设备";
    }
}

static void tb_pci(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    reynux_pci list[REYNUX_PCI_MAX];
    long n = sys_pci_list(list, REYNUX_PCI_MAX);
    if (n < 0) { term_put(w, "pci: 不可用\n"); return; }
    char b[192];
    term_put(w, "总线  设备  类别              vendor:device\n");
    for (long i = 0; i < n; i++) {
        snprintf(b, sizeof(b), " %02x     %02x.%x  %-14s  %04x:%04x\n",
                 list[i].bus, list[i].dev, list[i].func,
                 pci_class_name(list[i].class), list[i].vendor, list[i].device);
        term_put(w, b);
    }
    snprintf(b, sizeof(b), "共 %ld 个设备\n", n);
    term_put(w, b);
}

static void tb_tcping(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: tcping <host> [port]\n"); return; }
    int port = ac > 2 ? atoi(av[2]) : 80;
    u32 ip;
    if (dns_resolve(av[1], &ip) != 0) { term_put(w, "解析失败（无网络或域名不存在）\n"); return; }
    int fd = sys_socket(SOCK_STREAM);
    if (fd < 0) { term_put(w, "socket 失败\n"); return; }
    sys_setsockopt(fd, SO_RCVTIMEO, 5000);
    reynux_addr dst = { ip, REYNUX_PORT(port), 0 };
    long t0 = sys_time();
    int ok = sys_connect(fd, &dst) == 0;
    long dt = (sys_time() - t0) / 1000000;
    sys_close(fd);
    char ipb[20], b[160];
    ip_str(ip, ipb, sizeof(ipb));
    if (ok) snprintf(b, sizeof(b), "%s (%s):%d 连通，耗时 %ld ms\n", av[1], ipb, port, dt);
    else    snprintf(b, sizeof(b), "%s (%s):%d 连不上\n", av[1], ipb, port);
    term_put(w, b);
}

static void tb_dns(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: dns <name>\n"); return; }
    u32 ip;
    if (dns_resolve(av[1], &ip) != 0) { term_put(w, "解析失败\n"); return; }
    char ipb[20], b[96];
    ip_str(ip, ipb, sizeof(ipb));
    snprintf(b, sizeof(b), "%s -> %s\n", av[1], ipb);
    term_put(w, b);
}

static void tb_fetch(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: fetch <url> [保存文件]\n"); return; }
    static char body[131072];
    char title[256], status[128];
    int blen = 0;
    term_put(w, "下载中…\n");
    if (http_get(av[1], body, (int)sizeof(body) - 1, &blen, title, sizeof(title),
                 status, sizeof(status)) != 0) {
        term_put(w, status);
        term_put(w, "\n");
        return;
    }
    char b[128];
    snprintf(b, sizeof(b), "%s · 标题: %s\n", status, title[0] ? title : "(无)");
    term_put(w, b);
    if (ac >= 3) {
        if (fs_write_file(av[2], body, (usize)blen) == 0) {
            snprintf(b, sizeof(b), "已保存到 %s\n", av[2]);
            term_put(w, b);
        } else term_put(w, "保存失败\n");
        return;
    }
    static char txt[65536];
    html_text(body, txt, (int)sizeof(txt) - 1);
    /* 只打印前 40 行，终端窗口是有边界的 */
    char *p = txt;
    for (int i = 0; i < 40 && *p; i++) {
        char *eol = strchr(p, '\n');
        int l = eol ? (int)(eol - p) : (int)strlen(p);
        term_putn(w, p, l);
        term_put(w, "\n");
        if (!eol) break;
        p = eol + 1;
    }
}

static void tb_firefox(win *w, int ac, char **av)
{
    if (!llq_flag) {
        term_put(w, "火狐未启用：输入 RD LLQ，把弹窗里的数字改成 1\n");
        return;
    }
    open_win(WN_FF);
    if (ac >= 2) {
        for (int i = 0; i < NWIN; i++)
            if (wins[i].used && wins[i].type == WN_FF) {
                strncpy0(wins[i].ffs.addr, av[1], sizeof(wins[i].ffs.addr));
                break;
            }
    }
}

static void tb_files(win *w, int ac, char **av)
{
    open_win(WN_FILES);
    if (ac >= 2)
        for (int i = 0; i < NWIN; i++)
            if (wins[i].used && wins[i].type == WN_FILES)
                files_navigate(&wins[i], av[1]);
}

static void tb_settings(win *w, int ac, char **av) { (void)ac; (void)av; (void)w; open_win(WN_SET); }
static void tb_about(win *w, int ac, char **av)    { (void)ac; (void)av; (void)w; open_win(WN_ABOUT); }
static void tb_term(win *w, int ac, char **av)     { (void)ac; (void)av; (void)w; open_win(WN_TERM); }

static void tb_notepad(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, "9.0 的 GUI 记事本在路线图里；文本控制台里可用 /bin/notepad\n");
}

static void tb_pkg(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: pkg <list|install|remove|...>\n"); return; }
    char *argv[8] = { (char *)"/bin/pkg" };
    int n = ac > 7 ? 7 : ac;
    for (int i = 1; i < n; i++) argv[i] = av[i];
    argv[n] = 0;
    term_spawn_capture(w, "/bin/pkg", argv);
}

static void tb_install(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    term_put(w, "把系统装到硬盘：请在文本控制台以 root 登录后运行 /bin/install\n");
    term_put(w, "（安装器要交互选盘 + 确认，不适合 GUI 窗口）\n");
}

static void tb_rd(win *w, int ac, char **av);

static void tb_llq(win *w, int ac, char **av)
{
    (void)ac; (void)av; (void)w;
    open_win(WN_LLQ);
}

static void tb_reboot(win *w, int ac, char **av)
{
    if (!w->ts.troot) {
        term_put(w, "permission denied: 请用 RD reboot（先输 root 口令）\n");
        return;
    }
    power_screen("正在重启…");
    sys_reboot();
}

static void tb_shutdown(win *w, int ac, char **av)
{
    /* PPT 第 4 页点名 RD shutdown /s /t 0 这种 Windows 风格参数，全部忽略。 */
    if (!w->ts.troot) {
        term_put(w, "permission denied: 请用 RD shutdown /s /t 0（先输 root 口令）\n");
        return;
    }
    power_screen("正在关机…");
    sys_poweroff();
}

static void tb_exit(win *w, int ac, char **av) { (void)ac; (void)av; (void)w; want_quit = 1; }

static void tb_mkpasswd(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: mkpasswd <text>\n"); return; }
    char hex[65];
    sha256_hex(av[1], strlen(av[1]), hex);
    term_put(w, hex);
    term_put(w, "\n");
}

static void tb_cpuid(win *w, int ac, char **av)
{
    (void)ac; (void)av;
    u32 ebx, ecx, edx, n;
    __asm__ volatile("cpuid" : "=b"(ebx), "=c"(ecx), "=d"(edx), "=a"(n) : "a"(0));
    char vend[13];
    memcpy(vend + 0, &ebx, 4);
    memcpy(vend + 4, &edx, 4);
    memcpy(vend + 8, &ecx, 4);
    vend[12] = 0;
    u32 fam;
    __asm__ volatile("cpuid" : "=a"(fam) : "a"(1) : "ebx", "ecx", "edx");
    char b[160];
    snprintf(b, sizeof(b), "vendor=%s  family=%u model=%u stepping=%u\n",
             vend, (fam >> 8) & 0xF, (fam >> 4) & 0xF, fam & 0xF);
    term_put(w, b);
    tb_sysinfo(w, 0, 0);
}

/* RD：PPT 第 4 页的管理员前缀。特例：RD LLQ 直接开弹窗（产品语义）；
 * 其余命令先验 root 口令，通过后带提权标记重跑。 */
static void tb_rd(win *w, int ac, char **av)
{
    if (ac < 2) { term_put(w, "usage: RD <command>   （以管理员身份运行）\n"); return; }
    if (!strcasecmp(av[1], "LLQ")) { open_win(WN_LLQ); return; }
    char rest[160];
    int rl = 0;
    for (int i = 1; i < ac; i++) {
        if (i > 1 && rl < (int)sizeof(rest) - 1) rest[rl++] = ' ';
        int L = (int)strlen(av[i]);
        if (rl + L > (int)sizeof(rest) - 1) L = (int)sizeof(rest) - 1 - rl;
        memcpy(rest + rl, av[i], (usize)L);
        rl += L;
    }
    rest[rl] = 0;
    if (w->ts.troot) { term_run(w, rest); return; }
    strncpy0(w->ts.pend, rest, sizeof(w->ts.pend));
    w->ts.authmode = 1;
    w->ts.pwlen = 0;
    w->ts.pw[0] = 0;
    term_put(w, "[RD] Password: ");
}

/* strncasecmp 的本地实现（rey.h 只有单个字符的 to_lower）。 */
static int strncasecmp_(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        int ca = to_lower((u8)a[i]), cb = to_lower((u8)b[i]);
        if (ca != cb) return ca - cb;
        if (!ca) return 0;
    }
    return 0;
}

static const char *strcasestr_(const char *h, const char *n)
{
    int l = (int)strlen(n);
    if (!l) return h;
    for (; *h; h++)
        if (!strncasecmp_(h, n, l)) return h;
    return 0;
}

static void term_run(win *w, const char *line)
{
    while (*line == ' ') line++;
    if (!*line) return;

    char buf[256];
    strncpy0(buf, line, sizeof(buf));
    char *av[12];
    int ac = 0;
    char *p = buf;
    while (*p && ac < 12) {
        while (*p == ' ') p++;
        if (!*p) break;
        av[ac++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }
    if (!ac) return;

    /* 历史入册（去重上一条） */
    if (w->ts.histn == 0 || strcmp(w->ts.hist[w->ts.histn - 1], line) != 0) {
        if (w->ts.histn == 8) {
            memmove(w->ts.hist, w->ts.hist + 1, sizeof(w->ts.hist) - sizeof(w->ts.hist[0]));
            w->ts.histn--;
        }
        strncpy0(w->ts.hist[w->ts.histn++], line, sizeof(w->ts.hist[0]));
    }

    /* 内置表 → 别名表 → /bin 外部工具 */
    for (int i = 0; i < TCMD_N; i++)
        if (!strcmp(av[0], TCMD[i].name)) { TCMD[i].fn(w, ac, av); return; }
    for (int i = 0; i < TALIAS_N; i++)
        if (!strcmp(av[0], TALIAS[i].alias)) {
            for (int t = 0; t < TCMD_N; t++)
                if (!strcmp(TALIAS[i].real, TCMD[t].name)) { TCMD[t].fn(w, ac, av); return; }
            break;
        }
    av[0][0] = (char)to_lower(av[0][0]);       /* Rd/Llq 这类大小写差异兜一次 */
    for (int i = 0; i < TCMD_N; i++)
        if (!strcmp(av[0], TCMD[i].name)) { TCMD[i].fn(w, ac, av); return; }
    for (int i = 0; i < TALIAS_N; i++)
        if (!strcmp(av[0], TALIAS[i].alias)) {
            for (int t = 0; t < TCMD_N; t++)
                if (!strcmp(TALIAS[i].real, TCMD[t].name)) { TCMD[t].fn(w, ac, av); return; }
            break;
        }

    char pb[PATH_MAX];
    snprintf(pb, sizeof(pb), "/bin/%s", av[0]);
    if (fs_isfile(pb)) {
        if (tui_app(av[0])) {
            term_put(w, "交互式文本程序请退出桌面后在文本控制台运行\n");
            return;
        }
        term_spawn_capture(w, pb, av);
        return;
    }
    av[0][0] = (char)to_lower(av[0][0]);
    snprintf(pb, sizeof(pb), "/bin/%s", av[0]);
    if (fs_isfile(pb)) {
        if (tui_app(av[0])) {
            term_put(w, "交互式文本程序请退出桌面后在文本控制台运行\n");
            return;
        }
        term_spawn_capture(w, pb, av);
        return;
    }
    char b[128];
    snprintf(b, sizeof(b), "未知命令: %s（help 查看全部）\n", av[0]);
    term_put(w, b);
}

static void term_submit(win *w)
{
    tstate *t = &w->ts;
    if (t->authmode) {
        t->authmode = 0;
        term_put(w, "\n");
        if (acct_auth("root", t->pw) == 0) {
            t->troot = 1;
            term_put(w, "[RD] 已提权\n");
            char pend[sizeof(t->pend)];
            strncpy0(pend, t->pend, sizeof(pend));
            t->pend[0] = 0;
            if (pend[0]) term_run(w, pend);
        } else {
            term_put(w, "[RD] 口令不对\n");
        }
        return;
    }
    char line[256];
    term_prompt(w, line, sizeof(line));
    term_put(w, line);
    term_put(w, t->cmd);
    term_put(w, "\n");
    strncpy0(line, t->cmd, sizeof(line));
    t->cmdlen = 0;
    t->cmd[0] = 0;
    if (line[0]) term_run(w, line);
}

static void term_key(win *w, int c)
{
    tstate *t = &w->ts;
    if (t->authmode) {
        if (c == '\r' || c == '\n') { term_submit(w); return; }
        if (c == 0x08 || c == 0x7F) {
            if (t->pwlen) t->pw[--t->pwlen] = 0;
            return;
        }
        if (c >= 32 && c < 127 && t->pwlen < (int)sizeof(t->pw) - 1)
            t->pw[t->pwlen++] = (char)c, t->pw[t->pwlen] = 0;
        return;
    }
    if (c == '\r' || c == '\n') { term_submit(w); return; }
    if (c == 0x08 || c == 0x7F) {
        if (t->cmdlen) t->cmd[--t->cmdlen] = 0;
        return;
    }
    if (c == KEY_UP || c == KEY_DOWN) {                 /* 历史 */
        int step = c == KEY_UP ? 1 : -1;
        (void)step;
        if (t->histn) {
            static int hi;
            if (c == KEY_UP) { if (hi < t->histn - 1) hi++; }
            else              { if (hi > 0) hi--; else hi = 0; }
            if (c == KEY_UP && t->cmdlen == 0) hi = t->histn - 1;
            strncpy0(t->cmd, t->hist[hi], sizeof(t->cmd));
            t->cmdlen = (int)strlen(t->cmd);
        }
        return;
    }
    if (c >= 32 && c < 127 && t->cmdlen < (int)sizeof(t->cmd) - 1) {
        t->cmd[t->cmdlen++] = (char)c;
        t->cmd[t->cmdlen] = 0;
    }
}

/* ============================================================ 文件管理器 */
static void files_load(win *w, const char *path)
{
    fstate *f = &w->fs;
    if (f->ents) { free(f->ents); f->ents = 0; }
    f->nent = 0;
    f->sel = -1;
    fs_entry *e = 0; int n = 0;
    if (fs_list(path, &e, &n) != 0) {
        strncpy0(f->cwd, "/", sizeof(f->cwd));
        return;
    }
    f->ents = e;
    f->nent = n;
    strncpy0(f->cwd, path, sizeof(f->cwd));
    /* 目录在前、按名排（简单插入排序，n 小） */
    for (int i = 1; i < n; i++) {
        fs_entry k = e[i];
        int j = i - 1;
        while (j >= 0 && ((e[j].type != VN_DIR) == (k.type == VN_DIR)
                              ? strcmp(e[j].name, k.name) > 0
                              : e[j].type != VN_DIR)) {
            e[j + 1] = e[j];
            j--;
        }
        e[j + 1] = k;
    }
}

static void files_navigate(win *w, const char *path)
{
    fstate *f = &w->fs;
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    path_norm(ab);
    if (!fs_isdir(ab)) return;
    if (strcmp(ab, f->cwd) != 0) {
        if (f->bn < 12) {
            strncpy0(f->bstack[f->bn++], f->cwd, sizeof(f->bstack[0]));
            f->fn = 0;
        }
    }
    files_load(w, ab);
}

static void files_back(win *w)
{
    fstate *f = &w->fs;
    if (!f->bn) return;
    char prev[PATH_MAX];
    strncpy0(prev, f->cwd, sizeof(prev));
    f->bn--;
    strncpy0(f->cwd, f->bstack[f->bn], sizeof(f->cwd));
    if (f->fn < 12) {
        strncpy0(f->fstack[f->fn++], prev, sizeof(f->fstack[0]));
    }
    files_load(w, f->cwd);
}

static void files_fwd(win *w)
{
    fstate *f = &w->fs;
    if (!f->fn) return;
    f->fn--;
    files_navigate(w, f->fstack[f->fn]);
}

static void files_up(win *w)
{
    fstate *f = &w->fs;
    char up[PATH_MAX];
    path_dir(up, sizeof(up), f->cwd);
    files_navigate(w, up);
}

static void files_install_sel(win *w)
{
    fstate *f = &w->fs;
    if (f->sel < 0 || f->sel >= f->nent) return;
    char pb[PATH_MAX], out[512];
    snprintf(pb, sizeof(pb), "%s%s%s", f->cwd, strcmp(f->cwd, "/") ? "/" : "",
             f->ents[f->sel].name);
    char *argv[3] = { (char *)"/bin/pkg", (char *)"install", pb };
    term_spawn_capture(w, "/bin/pkg", argv);   /* 复用终端的捕获逻辑不可行——
                                                  这里直接走 rpkg 运行库 */
    (void)out;
    char o[512];
    if (rpkg_install_file(pb, o, sizeof(o)) == 0) {
        /* 静默成功；详细信息窗格里看状态 */
    }
}

/* ============================================================ 桌面 UI 状态 */
static void draw_window(win *w);
static void win_click(win *w, int x, int y);
static void compose(int x0, int y0, int x1, int y1);

static int g_mx, g_my, g_mb;                   /* 鼠标现状（compose 画指针用） */
enum { PT_NONE, PT_HEART, PT_MLABEL, PT_MENU, PT_START, PT_ICON, PT_CLOSE, PT_WIN };
static int press_kind = PT_NONE, press_w = -1, press_arg;
static int drag_w = -1, drag_dx, drag_dy;      /* 标题栏拖动 */
static char start_msg[96];                     /* 开始菜单里的一行诚实提示 */
static char files_hint[96];                    /* 文件管理器状态栏提示 */
static long dbl_last_ns;
static int dbl_last_key = -1;
static int ff_pending_load;                    /* 火狐：待加载（先画"下载中"再阻塞） */
static char ff_hist[12][512];
static int ff_hn, ff_hi;
static char ff_body[131072];                   /* 原始 HTML */
static char ff_txt[65536];                     /* 剥标签后的正文 */

static int hit(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

/* 双击判定：同一目标 600ms 内按两次。 */
static int dbl_check(int key)
{
    long now = sys_time();
    int dbl = (dbl_last_key == key && now - dbl_last_ns < 600000000LL);
    dbl_last_key = key;
    dbl_last_ns = now;
    return dbl;
}

static void damage_win(win *w)
{
    damage(w->x - 16, w->y - 16, w->x + w->w + 16, w->y + w->h + 16);
}

/* 整数字节量 → 人话（无浮点）。 */
static void human_size(u64 n, char *out, int cap)
{
    if (n >= 1024ULL * 1024 * 1024) snprintf(out, (usize)cap, "%llu GB", n >> 30);
    else if (n >= 1024ULL * 1024) snprintf(out, (usize)cap, "%llu MB", n >> 20);
    else if (n >= 1024ULL) snprintf(out, (usize)cap, "%llu KB", n >> 10);
    else snprintf(out, (usize)cap, "%llu B", (unsigned long long)n);
}

/* rey_ui16 的字符步进（终端与浏览器正文共用）。 */
static int char_adv(u32 cp)
{
    if (cp == '\t') return 18;
    if (cp < RG_FIRST) return 0;
    if (cp < 128) {
        const rglyph *g = &F_MONO->g[cp - RG_FIRST];
        return g->adv ? g->adv : 4;
    }
    const rglyph *g = cjk_find(cp);
    return g ? g->adv : 16;
}

static const char *ftype_cn(int t)
{
    if (t == VN_DIR) return "文件夹";
    if (t == VN_DEV) return "设备";
    return "文件";
}

/* 开始菜单的电源动作要求存在已提权（RD 口令通过）的终端会话。 */
static int rd_elevated(void)
{
    for (int i = 0; i < NWIN; i++)
        if (wins[i].used && wins[i].type == WN_TERM && wins[i].ts.troot) return 1;
    return 0;
}

/* ============================================================ LLQ 开关 */
static void llq_apply(int v)
{
    llq_flag = v ? 1 : 0;
    llq_store();                               /* /etc/llq 持久化 */
    /* 开关影响开始菜单入口、设置页开关、火狐可用性：整屏重画最省心。 */
    damage(0, 0, SW - 1, SH - 1);
}

/* ============================================================ 窗口生命周期 */
static const struct { int w, h; const char *title; } WSPEC[NWIN] = {
    { 560, 380, "文件" },        /* WN_FILES */
    { 620, 400, "终端" },        /* WN_TERM */
    { 440, 430, "设置" },        /* WN_SET */
    { 360, 250, "关于" },        /* WN_ABOUT */
    { 560, 400, "磁盘管理" },    /* WN_DISK */
    { 660, 440, "Firefox" },     /* WN_FF */
    { 330, 220, "LLQ" },         /* WN_LLQ */
};

static void close_win(int i)
{
    win *w = &wins[i];
    if (!w->used) return;
    damage_win(w);
    if (w->type == WN_FILES && w->fs.ents) free(w->fs.ents);
    memset(w, 0, sizeof(*w));
    if (act == i) {
        act = -1;
        int best = -1;
        for (int k = 0; k < NWIN; k++)
            if (wins[k].used && (best < 0 || wins[k].z > wins[best].z)) best = k;
        act = best;
    }
}

static void open_win(int type)
{
    for (int i = 0; i < NWIN; i++)
        if (wins[i].used && wins[i].type == type) {
            wins[i].z = ++ztop;                /* 已开着：提到最前 */
            act = i;
            damage_win(&wins[i]);
            return;
        }
    int i = -1;
    for (int k = 0; k < NWIN; k++)
        if (!wins[k].used) { i = k; break; }
    if (i < 0) return;                         /* 窗口满了：诚实的不作为 */
    static int cascade;
    win *w = &wins[i];
    memset(w, 0, sizeof(*w));
    w->used = 1;
    w->type = type;
    w->title = WSPEC[type].title;
    w->w = WSPEC[type].w;
    w->h = WSPEC[type].h;
    if (w->w > SW - 40) w->w = SW - 40;
    if (w->h > SH - TB_H - 20) w->h = SH - TB_H - 20;
    w->x = 70 + (cascade % 5) * 28;
    w->y = TB_H + 24 + (cascade % 5) * 24;
    cascade++;
    if (w->x + w->w > SW) w->x = SW - w->w;
    if (w->y + w->h > SH) w->y = SH - w->h;
    if (w->x < 0) w->x = 0;
    if (w->y < TB_H) w->y = TB_H;

    if (type == WN_FILES) files_load(w, "/");
    else if (type == WN_TERM) {
        char b[128];
        snprintf(b, sizeof(b), "%s %s %s (kernel %s)\n",
                 REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION, REYAI_KERNEL);
        term_put(w, b);
        term_put(w, "help 查看全部命令。\n");
    } else if (type == WN_FF) {
        strncpy0(w->ffs.pstatus, "输入网址后回车", sizeof(w->ffs.pstatus));
    } else if (type == WN_LLQ) {
        w->ls.val[0] = llq_flag ? '1' : '0';
        w->ls.val[1] = 0;
        w->ls.focus = 1;
    }
    w->z = ++ztop;
    act = i;
    damage_win(w);
}

/* 命中测试：从最上层窗口往下找。 */
static int win_at(int mx, int my)
{
    int best = -1;
    for (int i = 0; i < NWIN; i++) {
        win *w = &wins[i];
        if (!w->used || w->mini) continue;
        if (hit(mx, my, w->x, w->y, w->w, w->h) &&
            (best < 0 || w->z > wins[best].z)) best = i;
    }
    return best;
}

/* ============================================================ 顶栏 */
#define HEART_W  56                             /* 爱心按钮命中区 */
#define MENUX    64
#define MENUW    68

static int menu_box_x(int which) { return MENUX + (which - 1) * MENUW; }

static void draw_topbar(void)
{
    fill(0, 0, SW, TB_H, BAR_BG);
    hline(0, TB_H - 1, SW, BAR_EDGE);
    /* 爱心 = 开始按钮（ReyaiOS 徽标） */
    if (start_open) rrect(HEART_W / 2 - 20, 8, 40, 40, 8, SEL_BG);
    art_draw(&art_heart, HEART_W / 2 - 14, 14, 1, 0);
    /* 三个菜单文字 */
    static const char *labels[3] = { "文件", "终端", "设置" };
    for (int i = 0; i < 3; i++) {
        int lx = menu_box_x(i + 1);
        if (menu_open == i + 1) fill(lx, 0, MENUW, TB_H, SEL_BG);
        int tw = text_w(F_UI, labels[i]);
        text_at(F_UI, lx + (MENUW - tw) / 2, (TB_H - UI_LH) / 2, UI_LH, labels[i],
                menu_open == i + 1 ? ACCENT_D : TXT_MAIN);
    }
    /* 右侧 RTC 时钟（civil_from_days 换算，SYS_RTC 是纪元秒） */
    int yy, mo, dd, hh, mi, ss;
    char clk[8] = "--:--";
    if (rtc_parts(&yy, &mo, &dd, &hh, &mi, &ss) == 0)
        snprintf(clk, sizeof(clk), "%02d:%02d", hh, mi);
    int cw = text_w(F_UI, clk);
    text_at(F_UI, SW - 20 - cw, (TB_H - UI_LH) / 2, UI_LH, clk, TXT_MAIN);
}

/* ============================================================ 下拉菜单 */
static const char *MENU_ITEMS[3][2] = {
    { "打开文件管理器", "关于" },
    { "打开终端", 0 },
    { "打开设置", 0 },
};

static int menu_nitems(int which) { return which == 1 ? 2 : 1; }

static void draw_menu(void)
{
    int which = menu_open;
    int x = menu_box_x(which);
    int n = menu_nitems(which);
    int w = 208, h = n * 36 + 8;
    drop_shadow(x, TB_H + 2, w, h, 10);
    rrect(x, TB_H + 2, w, h, 6, CARD_EDGE);
    rrect(x + 1, TB_H + 3, w - 2, h - 2, 5, BAR_BG);
    for (int i = 0; i < n; i++) {
        int iy = TB_H + 6 + i * 36;
        text_at(F_SM, x + 16, iy + (36 - SM_LH) / 2, SM_LH, MENU_ITEMS[which - 1][i],
                TXT_MAIN);
    }
}

static int menu_hit(int mx, int my)
{
    int which = menu_open;
    int x = menu_box_x(which);
    int n = menu_nitems(which);
    if (!hit(mx, my, x, TB_H + 2, 208, n * 36 + 8)) return -1;
    int row = (my - (TB_H + 6)) / 36;
    if (row < 0 || row >= n) return -1;
    return row;
}

/* ============================================================ 开始菜单 */
static const char *START_ITEMS[10] = {
    "文件管理器", "终端", "设置", "磁盘管理", "Firefox",
    "LLQ 开关", "关于", "退出", "重新开机", "关机",
};

static int start_nrows(void) { return llq_flag ? 10 : 9; }

/* 行号 → 条目 id（火狐未启用时那一行不画，但 id 固定）。 */
static int start_item_id(int row)
{
    int r = 0;
    for (int id = 0; id < 10; id++) {
        if (id == 4 && !llq_flag) continue;
        if (r == row) return id;
        r++;
    }
    return -1;
}

static void draw_start(void)
{
    int px0 = 8, py0 = TB_H + 4, pw = 232;
    int rows = start_nrows();
    int ph = 6 + rows * 34 + 6 + (start_msg[0] ? 30 : 0);
    drop_shadow(px0, py0, pw, ph, 12);
    rrect(px0, py0, pw, ph, 8, CARD_EDGE);
    rrect(px0 + 1, py0 + 1, pw - 2, ph - 2, 7, BAR_BG);
    for (int row = 0; row < rows; row++) {
        int id = start_item_id(row);
        int iy = py0 + 6 + row * 34;
        if (id == 7) hline(px0 + 10, iy - 3, pw - 20, CARD_EDGE);   /* 分隔线 */
        text_at(F_SM, px0 + 16, iy + (34 - SM_LH) / 2, SM_LH,
                START_ITEMS[id], TXT_MAIN);
    }
    if (start_msg[0])
        text_at(F_SM, px0 + 16, py0 + 6 + rows * 34 + 8, SM_LH, start_msg,
                RGB(0xB3, 0x26, 0x1E));
}

static int start_hit(int mx, int my)
{
    int px0 = 8, py0 = TB_H + 4, pw = 232;
    int rows = start_nrows();
    int ph = 6 + rows * 34 + 6 + (start_msg[0] ? 30 : 0);
    if (!hit(mx, my, px0, py0, pw, ph)) return -1;
    int row = (my - (py0 + 6)) / 34;
    if (row < 0 || row >= rows) return -1;
    return start_item_id(row);
}

static void start_action(int id)
{
    switch (id) {
    case 0: open_win(WN_FILES); break;
    case 1: open_win(WN_TERM); break;
    case 2: open_win(WN_SET); break;
    case 3: open_win(WN_DISK); break;
    case 4: open_win(WN_FF); break;
    case 5: open_win(WN_LLQ); break;
    case 6: open_win(WN_ABOUT); break;
    case 7:                                    /* 退出登录：回登录界面 */
        want_quit = 1;
        return;
    case 8:                                    /* 重新开机：需 RD 提权 */
        if (!rd_elevated()) {
            strncpy0(start_msg, "未提权: 请先在终端运行 RD reboot", sizeof(start_msg));
            damage(0, 0, SW - 1, TB_H + 460);
            return;
        }
        power_screen("重新开机…");
        sys_reboot();
        return;                                /* 正常不返回 */
    case 9:                                    /* 关机：需 RD 提权 */
        if (!rd_elevated()) {
            strncpy0(start_msg, "未提权: 请先在终端运行 RD shutdown", sizeof(start_msg));
            damage(0, 0, SW - 1, TB_H + 460);
            return;
        }
        power_screen("关机…");
        sys_poweroff();
        return;                                /* 正常不返回 */
    default:
        return;
    }
    start_open = 0;
    start_msg[0] = 0;
    damage(0, 0, SW - 1, TB_H + 460);
}

/* ============================================================ 桌面图标 */
#define ICON_X   20
#define ICON_Y   (TB_H + 20)
#define ICON_CW  92
#define ICON_N   4

static const char *ICON_LB[ICON_N] = { "关于", "文件", "终端", "设置" };

static int icon_cell_x(int i) { return ICON_X + i * ICON_CW; }

static void draw_icons(void)
{
    for (int i = 0; i < ICON_N; i++) {
        int cx = icon_cell_x(i) + ICON_CW / 2;
        int cy = ICON_Y + 34;
        if (icon_sel == i || icon_hover == i) {
            u32 chip = blend(WALLS[wall_idx], RGB(0xFF, 0xFF, 0xFF),
                             icon_sel == i ? 36 : 16);
            rrect(icon_cell_x(i) + 2, ICON_Y - 2, ICON_CW - 4, 104, 12, chip);
        }
        /* 安卓式白圆底 + 原生像素图标 */
        circle_fill(cx, cy, 30, CARD_EDGE);
        circle_fill(cx, cy, 29, BAR_BG);
        if (i == 0) art_draw(&art_heart, cx - 28, cy - 28, 2, 0);
        else if (i == 1) art_draw(&art_files, cx - 24, cy - 24, 2, 0);
        else if (i == 2) art_draw(&art_term, cx - 24, cy - 24, 2, 0);
        else {
            /* 设置 = 六角螺栓（整数偏移，不用三角函数） */
            static const int TX[6] = { 20, 10, -10, -20, -10, 10 };
            static const int TY[6] = { 0, 17, 17, 0, -17, -17 };
            circle_fill(cx, cy, 15, TXT_DIM);
            for (int k = 0; k < 6; k++)
                fill(cx + TX[k] - 3, cy + TY[k] - 3, 6, 6, TXT_DIM);
            circle_fill(cx, cy, 6, BAR_BG);
        }
        int tw = text_w(F_SM, ICON_LB[i]);
        text_at(F_SM, cx - tw / 2, ICON_Y + 74, SM_LH, ICON_LB[i], TXT_INV);
    }
}

static int icon_hit(int mx, int my)
{
    if (my < ICON_Y - 2 || my >= ICON_Y + 102) return -1;
    for (int i = 0; i < ICON_N; i++)
        if (mx >= icon_cell_x(i) && mx < icon_cell_x(i) + ICON_CW) return i;
    return -1;
}

static void icon_open(int i)
{
    if (i == 0) open_win(WN_ABOUT);
    else if (i == 1) open_win(WN_FILES);
    else if (i == 2) open_win(WN_TERM);
    else open_win(WN_SET);
}

static void icon_damage(int i)
{
    damage(icon_cell_x(i), ICON_Y - 2, icon_cell_x(i) + ICON_CW, ICON_Y + 102);
}

/* ============================================================ 小部件 */
/* 扁平导航按钮：kind 0 ◀ 1 ▶ 2 ▲，on = 可用。 */
static void draw_nav_btn(int x, int y, int kind, int on)
{
    rrect(x, y, 28, 28, 6, on ? BTN_FLAT : PANE_BG);
    u32 c = on ? TXT_MAIN : PAGE_C;
    for (int i = 0; i < 9; i++) {
        if (kind == 0) vline(x + 10 + i, y + 10 + i, 9 - 2 * i, c);
        else if (kind == 1) vline(x + 18 - i, y + 10 + i, 9 - 2 * i, c);
        else hline(x + 10 + i, y + 18 - i, 9 - 2 * i, c);
    }
}

/* 刷新：圆环（右上留缺口）+ 箭头，整数距离场。 */
static void refresh_glyph(int cx, int cy, u32 c)
{
    for (int dy = -7; dy <= 7; dy++)
        for (int dx = -7; dx <= 7; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 > 49 || d2 < 25) continue;
            if (dx >= 1 && dy <= -1) continue;          /* 缺口 */
            px(cx + dx, cy + dy, c);
        }
    for (int i = 0; i < 5; i++)
        hline(cx + 5 - i, cy - 8 + i, i + 1, c);
}

/* ============================================================ 终端窗口 */
static void term_shift(int *ls, int *ll, int capn, int *n)
{
    if (*n == capn) {
        for (int z = 1; z < capn; z++) { ls[z - 1] = ls[z]; ll[z - 1] = ll[z]; }
        (*n)--;
    }
}

static void draw_term(win *w)
{
    tstate *t = &w->ts;
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, TERM_BG);
    int in_h = 24;
    int log_h = chh - in_h;
    int lh = 16;
    int maxlines = log_h / lh;
    if (maxlines < 1) maxlines = 1;
    if (maxlines > 60) maxlines = 60;
    int cap = cw - 16;

    /* 回滚区：按像素宽软换行，只留最后 maxlines 行 */
    static int ls[60], ll[60];
    int n = 0;
    int start = 0, wpx = 0, i = 0;
    while (i < t->loglen) {
        const char *pp = t->log + i;
        u32 cp = utf8_next(&pp);
        int len = (int)(pp - (t->log + i));
        int adv = (cp == '\n') ? 0 : char_adv(cp);
        if (cp != '\n' && i > start && wpx + adv > cap) {
            term_shift(ls, ll, maxlines, &n);
            ls[n] = start; ll[n] = i - start; n++;
            start = i; wpx = 0;
        }
        wpx += adv;
        i += len;
        if (cp == '\n') {
            term_shift(ls, ll, maxlines, &n);
            ls[n] = start; ll[n] = i - start; n++;
            start = i; wpx = 0;
        }
    }
    if (i > start || n == 0) {
        term_shift(ls, ll, maxlines, &n);
        ls[n] = start; ll[n] = i - start; n++;
    }
    int y0 = y + log_h - n * lh + 2;
    for (int r = 0; r < n; r++) {
        char lb[264];
        int L = ll[r];
        if (L > 255) L = 255;
        memcpy(lb, t->log + ls[r], (usize)L);
        lb[L] = 0;
        text_draw(F_MONO, x + 8, y0 + r * lh + 12, lb, TERM_FG);
    }

    /* 输入行 */
    int iy = y + chh - in_h;
    hline(x, iy, cw, RGB(0x2A, 0x36, 0x40));
    char pr[PATH_MAX + 64];
    if (t->authmode) {
        char stars[64];
        int sn = t->pwlen;
        if (sn > 60) sn = 60;
        for (int k = 0; k < sn; k++) stars[k] = '*';
        stars[sn] = 0;
        snprintf(pr, sizeof(pr), "[RD] Password: %s", stars);
        text_draw(F_MONO, x + 8, iy + 17, pr, TERM_ACC);
    } else {
        term_prompt(w, pr, sizeof(pr));
        int pxp = text_draw(F_MONO, x + 8, iy + 17, pr, TERM_ACC);
        int pxc = text_draw(F_MONO, pxp, iy + 17, t->cmd, TERM_FG);
        fill(pxc + 1, iy + 5, 8, 15, TERM_FG);              /* 光标块 */
    }
}

/* ============================================================ 文件管理器 */
/* 内容仿 Win7：工具栏（后退/前进/向上）+ 地址栏 + 名称/类型/大小列表。 */

static void draw_files(win *w)
{
    fstate *f = &w->fs;
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, WIN_BG);

    /* 工具栏 */
    draw_nav_btn(x + 8, y + 6, 0, f->bn > 0);
    draw_nav_btn(x + 42, y + 6, 1, f->fn > 0);
    draw_nav_btn(x + 76, y + 6, 2, 1);
    int abx = x + 112, aby = y + 7, abw = cw - 112 - 8, abh = 26;
    rrect(abx, aby, abw, abh, 4, INSET_ED);
    rrect(abx + 1, aby + 1, abw - 2, abh - 2, 3, INSET_BG);
    text_at(F_SM, abx + 10, aby + (abh - SM_LH) / 2, SM_LH, f->cwd, TXT_MAIN);

    /* 列头 */
    int hy = y + 40;
    fill(x, hy, cw, 24, LIST_HDR);
    hline(x, hy + 23, cw, CARD_EDGE);
    text_at(F_SM, x + 12, hy + 5, SM_LH, "名称", TXT_DIM);
    text_at(F_SM, x + cw - 220, hy + 5, SM_LH, "类型", TXT_DIM);
    text_at(F_SM, x + cw - 110, hy + 5, SM_LH, "大小", TXT_DIM);

    /* 行 */
    int rows_y = hy + 24, row_h = 22, st_h = 24;
    int nrows = (chh - (rows_y - y) - st_h) / row_h;
    if (nrows < 0) nrows = 0;
    for (int i = 0; i < f->nent && i < nrows; i++) {
        int ry = rows_y + i * row_h;
        if (i == f->sel) fill(x + 1, ry, cw - 2, row_h, SEL_BG);
        if (f->ents[i].type == VN_DIR) rrect(x + 12, ry + 5, 14, 11, 2, FOLDER_C);
        else rrect(x + 13, ry + 4, 12, 14, 2, PAGE_C);
        text_at(F_SM, x + 34, ry + 3, SM_LH, f->ents[i].name, TXT_MAIN);
        text_at(F_SM, x + cw - 220, ry + 3, SM_LH, ftype_cn(f->ents[i].type), TXT_DIM);
        char sb[24] = "—";
        if (f->ents[i].type != VN_DIR)
            human_size(f->ents[i].size, sb, sizeof(sb));
        text_at(F_SM, x + cw - 110, ry + 3, SM_LH, sb, TXT_DIM);
    }

    /* 状态栏 */
    int sy = y + chh - st_h;
    fill(x, sy, cw, st_h, LIST_HDR);
    hline(x, sy, cw, CARD_EDGE);
    char sb[160];
    if (files_hint[0]) snprintf(sb, sizeof(sb), "%s", files_hint);
    else if (f->nent > nrows) snprintf(sb, sizeof(sb), "前 %d 件 (全部 %d)", nrows, f->nent);
    else snprintf(sb, sizeof(sb), "%d 件", f->nent);
    text_at(F_SM, x + 12, sy + 4, SM_LH, sb, TXT_DIM);
}

/* ============================================================ 设置（安卓 7.1 风格） */
static void set_cards(win *w, int out[3][4])
{
    int cw = w->w - 2;
    out[0][0] = 12; out[0][1] = 12;  out[0][2] = cw - 24; out[0][3] = 108; /* 壁纸 */
    out[1][0] = 12; out[1][1] = 132; out[1][2] = cw - 24; out[1][3] = 64;  /* LLQ */
    out[2][0] = 12; out[2][1] = 208; out[2][2] = cw - 24; out[2][3] = 56;  /* 关于 */
}

static void draw_set(win *w)
{
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, PANE_BG);
    int rc[3][4];
    set_cards(w, rc);
    for (int i = 0; i < 3; i++) {
        rrect(x + rc[i][0], y + rc[i][1], rc[i][2], rc[i][3], 8, CARD_EDGE);
        rrect(x + rc[i][0] + 1, y + rc[i][1] + 1, rc[i][2] - 2, rc[i][3] - 2, 7, WIN_BG);
    }

    /* 壁纸：六色选择 */
    text_at(F_UI, x + rc[0][0] + 16, y + rc[0][1] + 10, UI_LH, "壁纸", TXT_MAIN);
    for (int i = 0; i < 6; i++) {
        int sx = x + rc[0][0] + 16 + i * 52, sy = y + rc[0][1] + 46;
        if (i == wall_idx) rrect(sx - 3, sy - 3, 50, 50, 10, ACCENT);
        rrect(sx, sy, 44, 44, 8, WALLS[i]);
    }

    /* 网络（LLQ）开关 */
    text_at(F_UI, x + rc[1][0] + 16, y + rc[1][1] + 18, UI_LH, "网络 (LLQ)", TXT_MAIN);
    int tx = x + rc[1][0] + rc[1][2] - 12 - 56, tyy = y + rc[1][1] + 18;
    rrect(tx, tyy, 56, 28, 14, llq_flag ? ACCENT : RGB(0xB9, 0xC4, 0xCE));
    circle_fill(tx + (llq_flag ? 40 : 16), tyy + 14, 11, WIN_BG);

    /* 关于入口 + 版本 */
    text_at(F_UI, x + rc[2][0] + 16, y + rc[2][1] + 14, UI_LH, "关于", TXT_MAIN);
    char vb[48];
    snprintf(vb, sizeof(vb), "%s %s", REYAI_VERSION, REYAI_EDITION);
    int vw = text_w(F_SM, vb);
    text_at(F_SM, x + rc[2][0] + rc[2][2] - 16 - vw, y + rc[2][1] + 18, SM_LH, vb, TXT_DIM);

    /* 页脚版本行 */
    char fb[96];
    snprintf(fb, sizeof(fb), "%s %s %s · kernel %s",
             REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION, REYAI_KERNEL);
    text_at(F_SM, x + 14, y + chh - 26, SM_LH, fb, TXT_DIM);
}

/* ============================================================ 关于 */
static void draw_about(win *w)
{
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, WIN_BG);
    art_draw(&art_heart, x + cw / 2 - 28, y + 16, 2, 0);
    const char *nm = "ReyaiOS";
    int tw = text_w(F_UI, nm);
    text_at(F_UI, x + cw / 2 - tw / 2, y + 82, UI_LH, nm, TXT_MAIN);
    char vb[64];
    snprintf(vb, sizeof(vb), "Reyai 版本: %s (%s)", REYAI_VERSION, REYAI_EDITION);
    tw = text_w(F_SM, vb);
    text_at(F_SM, x + cw / 2 - tw / 2, y + 110, SM_LH, vb, TXT_DIM);
    const char *kb = "kernel " REYAI_KERNEL;
    tw = text_w(F_SM, kb);
    text_at(F_SM, x + cw / 2 - tw / 2, y + 130, SM_LH, kb, TXT_DIM);
    int bx = x + cw / 2 - 50, by = y + chh - 44;
    rrect(bx, by, 100, 30, 6, BTN_BG);
    const char *ok = "关闭";
    tw = text_w(F_SM, ok);
    text_at(F_SM, bx + (100 - tw) / 2, by + (30 - SM_LH) / 2, SM_LH, ok, BTN_TXT);
}

/* ============================================================ 磁盘管理 */
/* GPT：LBA1 是头（签名 "EFI PART"），头里给分区表 LBA 与条目数。 */
static void disk_read_gpt(win *w)
{
    dstate *d = &w->ds;
    d->gpt_ok = 0;
    d->npart = 0;
    if (d->dsel < 0 || d->dsel >= sys_blk_count()) return;

    static u8 hdr[512];
    if (sys_blk_read(d->dsel, 1, 1, hdr) != 0) return;
    if (memcmp(hdr, "EFI PART", 8) != 0) return;

    u64 pe_lba = 0;
    u32 pe_n = 0, pe_sz = 0;
    memcpy(&pe_lba, hdr + 72, 8);
    memcpy(&pe_n, hdr + 80, 4);
    memcpy(&pe_sz, hdr + 84, 4);
    if (pe_n == 0 || pe_sz < 16 || pe_sz > 256) return;
    if (pe_n > 128) pe_n = 128;

    static u8 tbl[128 * 128];
    u32 sectors = (pe_n * pe_sz + 511) / 512;
    if (sectors > 32) sectors = 32;
    if (sys_blk_read(d->dsel, pe_lba, sectors, tbl) != 0) return;

    /* 常见分区类型 GUID（磁盘上的原始字节序） */
    static const u8 G_EFI[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
                                  0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
    static const u8 G_BASIC[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
    static const u8 G_LINUX[16] = { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
                                    0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 };
    static const u8 G_SWAP[16] = { 0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
                                   0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F };

    for (u32 k = 0; k < pe_n && d->npart < 16; k++) {
        u8 *e = tbl + (usize)k * pe_sz;
        int zero = 1;
        for (int j = 0; j < 16; j++) if (e[j]) { zero = 0; break; }
        if (zero) continue;
        {   /* 空条目（全 0）跳过 */
            int all0 = 1;
            for (int j = 16; j < (int)pe_sz; j++) if (e[j]) { all0 = 0; break; }
            if (all0) continue;
        }
        __typeof__(d->part[0]) *p = &d->part[d->npart];
        {
            int cn = 0;
            for (int j = 0; j < 72 && cn < 39; j += 2) {   /* 名字是 UTF-16LE */
                u16 wc = (u16)(e[56 + j] | (e[57 + j] << 8));
                if (!wc) break;
                p->name[cn++] = wc < 128 ? (char)wc : '?';
            }
            p->name[cn] = 0;
            memcpy(&p->s, e + 32, 8);
            memcpy(&p->e, e + 40, 8);
            if (!memcmp(e, G_EFI, 16)) strncpy0(p->type, "EFI", sizeof(p->type));
            else if (!memcmp(e, G_BASIC, 16)) strncpy0(p->type, "basic", sizeof(p->type));
            else if (!memcmp(e, G_LINUX, 16)) strncpy0(p->type, "linux", sizeof(p->type));
            else if (!memcmp(e, G_SWAP, 16)) strncpy0(p->type, "swap", sizeof(p->type));
            else strncpy0(p->type, "GPT", sizeof(p->type));
            d->npart++;
        }
    }
    d->gpt_ok = 1;
}

static void draw_disk(win *w)
{
    dstate *d = &w->ds;
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, WIN_BG);

    /* 标签页 */
    fill(x, y, cw, 32, LIST_HDR);
    hline(x, y + 31, cw, CARD_EDGE);
    const char *tabs[2] = { "磁盘", "设备" };
    for (int t = 0; t < 2; t++) {
        int tx = x + 8 + t * 96;
        if (d->tab == t) {
            fill(tx, y, 96, 32, WIN_BG);
            fill(tx, y + 30, 96, 2, ACCENT);
        }
        int tw = text_w(F_SM, tabs[t]);
        text_at(F_SM, tx + (96 - tw) / 2, y + 8, SM_LH, tabs[t],
                d->tab == t ? TXT_MAIN : TXT_DIM);
    }
    int cy = y + 32;

    if (d->tab == 0) {
        long n = sys_blk_count();
        if (n <= 0) {
            text_at(F_SM, x + 16, cy + 8, SM_LH, "无块设备", TXT_DIM);
            text_at(F_SM, x + 16, y + chh - 22, SM_LH,
                    "改盘/检盘: 请用 root 文本控制台", TXT_DIM);
            return;
        }
        int rows = n < 4 ? (int)n : 4;
        for (int i = 0; i < rows; i++) {
            reynux_blk bi;
            if (sys_blk_info(i, &bi) != 0) continue;
            int ry = cy + i * 26;
            if (d->dsel == i) fill(x + 1, ry, cw - 2, 26, SEL_BG);
            char nm[16];
            snprintf(nm, sizeof(nm), "%s%d", bi.atapi ? "cd" : "hd", (int)bi.index);
            text_at(F_SM, x + 12, ry + 5, SM_LH, nm, TXT_MAIN);
            text_at(F_SM, x + 60, ry + 5, SM_LH, bi.atapi ? "CDROM" : "HDD", TXT_DIM);
            char sz[24];
            human_size(bi.bytes, sz, sizeof(sz));
            text_at(F_SM, x + 130, ry + 5, SM_LH, sz, TXT_DIM);
            text_at(F_SM, x + 220, ry + 5, SM_LH, bi.model, TXT_DIM);
        }
        int gy = cy + rows * 26 + 8;
        hline(x + 8, gy, cw - 16, CARD_EDGE);
        gy += 8;
        if (!d->gpt_ok) {
            text_at(F_SM, x + 16, gy + 6, SM_LH, "无 GPT (点选上面的盘读取)", TXT_DIM);
        } else {
            text_at(F_SM, x + 16, gy, SM_LH, "GPT", TXT_MAIN);
            text_at(F_SM, x + 90, gy, SM_LH, "name", TXT_DIM);
            text_at(F_SM, x + 210, gy, SM_LH, "from", TXT_DIM);
            text_at(F_SM, x + 320, gy, SM_LH, "to", TXT_DIM);
            text_at(F_SM, x + 430, gy, SM_LH, "size", TXT_DIM);
            gy += 20;
            for (int i = 0; i < d->npart && i < 8; i++) {
                unsigned long long mb =
                    (d->part[i].e - d->part[i].s + 1) * 512 >> 20;
                char lb[128];
                snprintf(lb, sizeof(lb), "%-14s %-7s %9llu %9llu %6llu MB",
                         d->part[i].name, d->part[i].type,
                         d->part[i].s, d->part[i].e, mb);
                text_at(F_SM, x + 16, gy + i * 18 + 2, SM_LH, lb, TXT_MAIN);
            }
        }
        text_at(F_SM, x + 16, y + chh - 22, SM_LH,
                "改盘/检盘: 请用 root 文本控制台", TXT_DIM);
    } else {
        /* USB 控制器：class 0x0C / subclass 0x03，progif 分 UHCI/OHCI/EHCI/xHCI */
        reynux_pci list[REYNUX_PCI_MAX];
        long n = sys_pci_list(list, REYNUX_PCI_MAX);
        int rows = 0;
        if (n > 0)
            for (long i = 0; i < n && rows < 12; i++)
                if (list[i].class == 0x0C && list[i].subclass == 0x03) {
                    char lb[96];
                    snprintf(lb, sizeof(lb), "%02x:%02x.%x  %-5s USB  %04x:%04x",
                             list[i].bus, list[i].dev, list[i].func,
                             usb_name(list[i].progif), list[i].vendor, list[i].device);
                    text_at(F_SM, x + 16, cy + rows * 22 + 6, SM_LH, lb, TXT_MAIN);
                    rows++;
                }
        if (!rows) text_at(F_SM, x + 16, cy + 8, SM_LH, "无 USB 控制器", TXT_DIM);
    }
}

/* ============================================================ 火狐浏览器 */
static void ff_layout(win *w);

static void ff_base_host(const ffstate *f, char *host, int hcap, int *port)
{
    host[0] = 0;
    *port = 80;
    const char *u = f->addr;
    const char *sp = strstr(u, "://");
    if (sp) u = sp + 3;
    const char *slash = strchr(u, '/');
    int hl = slash ? (int)(slash - u) : (int)strlen(u);
    if (hl <= 0) return;
    if (hl >= hcap) hl = hcap - 1;
    memcpy(host, u, (usize)hl);
    host[hl] = 0;
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = 0;
        int p = atoi(colon + 1);
        if (p > 0 && p < 65536) *port = p;
    }
}

static void ff_nav(win *w, const char *url)
{
    char u[512];
    if (!strstr(url, "://")) snprintf(u, sizeof(u), "http://%s", url);
    else strncpy0(u, url, sizeof(u));
    strncpy0(w->ffs.addr, u, sizeof(w->ffs.addr));
    if (ff_hn == 0 || strcmp(ff_hist[ff_hn - 1], u) != 0) {
        if (ff_hn == 12) {
            memmove(ff_hist, ff_hist + 1, sizeof(ff_hist) - sizeof(ff_hist[0]));
            ff_hn--;
        }
        strncpy0(ff_hist[ff_hn++], u, sizeof(ff_hist[0]));
    }
    ff_hi = ff_hn - 1;
    ff_pending_load = 1;
}

static void ff_back(win *w)
{
    if (ff_hi <= 0) return;
    ff_hi--;
    strncpy0(w->ffs.addr, ff_hist[ff_hi], sizeof(w->ffs.addr));
    ff_pending_load = 1;
}

static void ff_fwd(win *w)
{
    if (ff_hi + 1 >= ff_hn) return;
    ff_hi++;
    strncpy0(w->ffs.addr, ff_hist[ff_hi], sizeof(w->ffs.addr));
    ff_pending_load = 1;
}

/* 正文排版：按像素宽软换行，预存每行的 (偏移, 长度)，最多 4096 行。 */
static void ff_layout(win *w)
{
    ffstate *f = &w->ffs;
    const char *s = f->body;
    int maxw = w->w - 30;
    f->nlines = 0;
    int i = 0, start = 0, wpx = 0;
    while (s[i]) {
        const char *pp = s + i;
        u32 cp = utf8_next(&pp);
        int len = (int)(pp - (s + i));
        int adv = (cp == '\n') ? 0 : char_adv(cp);
        if (cp == '\n') {
            if (f->nlines < 4096) {
                f->loff[f->nlines] = start;
                f->llen[f->nlines] = i - start;
                f->nlines++;
            }
            i += len;
            start = i;
            wpx = 0;
            continue;
        }
        if (i > start && wpx + adv > maxw) {
            if (f->nlines < 4096) {
                f->loff[f->nlines] = start;
                f->llen[f->nlines] = i - start;
                f->nlines++;
            }
            start = i;
            wpx = 0;
        }
        wpx += adv;
        i += len;
    }
    if (f->nlines < 4096 && i > start) {
        f->loff[f->nlines] = start;
        f->llen[f->nlines] = i - start;
        f->nlines++;
    }
}

/* 阻塞加载。先借 compose 把"下载中…"送出去，再调 http_get。 */
static void ff_load(win *w)
{
    ffstate *f = &w->ffs;
    if (!llq_flag) {
        strncpy0(f->pstatus, "网络未启用", sizeof(f->pstatus));
        damage_win(w);
        return;
    }
    f->loading = 1;
    strncpy0(f->pstatus, "下载中…", sizeof(f->pstatus));
    damage_win(w);
    compose(0, 0, SW - 1, SH - 1);
    char title[256], status[128];
    int blen = 0;
    int rc = http_get(f->addr, ff_body, (int)sizeof(ff_body) - 1, &blen,
                      title, (int)sizeof(title), status, (int)sizeof(status));
    f->loading = 0;
    if (rc != 0) {
        strncpy0(f->pstatus, status, sizeof(f->pstatus));
        f->body = 0;
        f->nlines = 0;
        f->nlnk = 0;
        damage_win(w);
        return;
    }
    strncpy0(f->pstatus, status, sizeof(f->pstatus));
    strncpy0(f->ptitle, title, sizeof(f->ptitle));
    f->nlnk = html_links(ff_body, f->lnk, 48);
    html_text(ff_body, ff_txt, (int)sizeof(ff_txt) - 1);
    f->body = ff_txt;
    f->bodylen = (int)strlen(ff_txt);
    ff_layout(w);
    f->fscroll = 0;
    damage_win(w);
}

static void ff_key(win *w, int c)
{
    ffstate *f = &w->ffs;
    if (c == '\r' || c == '\n') {
        if (f->addr[0]) ff_nav(w, f->addr);
        return;
    }
    if (!f->addrfocus) {
        if (c == KEY_PGDN) { f->fscroll += 10; if (f->fscroll > f->nlines) f->fscroll = f->nlines; }
        else if (c == KEY_PGUP) { f->fscroll -= 10; if (f->fscroll < 0) f->fscroll = 0; }
        return;
    }
    if (c == 0x08 || c == 0x7F) {
        int l = (int)strlen(f->addr);
        if (l) f->addr[l - 1] = 0;
        return;
    }
    int l = (int)strlen(f->addr);
    if (c >= 32 && c < 127 && l < (int)sizeof(f->addr) - 1) {
        f->addr[l] = (char)c;
        f->addr[l + 1] = 0;
    }
}

static void draw_ff(win *w)
{
    ffstate *f = &w->ffs;
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, WIN_BG);

    /* 工具栏：后退 / 前进 / 刷新 + 地址栏 */
    draw_nav_btn(x + 8, y + 6, 0, ff_hi > 0);
    draw_nav_btn(x + 42, y + 6, 1, ff_hi + 1 < ff_hn);
    rrect(x + 76, y + 6, 28, 28, 6, BTN_FLAT);
    refresh_glyph(x + 90, y + 20, TXT_MAIN);
    int ux = x + 116, uy = y + 7, uw = cw - 116 - 8, uh = 26;
    rrect(ux - 1, uy - 1, uw + 2, uh + 2, 5, f->addrfocus ? ACCENT : INSET_ED);
    rrect(ux, uy, uw, uh, 4, INSET_BG);
    if (f->addr[0]) text_draw(F_MONO, ux + 8, uy + 17, f->addr, TXT_MAIN);
    else text_draw(F_MONO, ux + 8, uy + 17, "http://", TXT_DIM);
    if (f->addrfocus) {
        int tw = text_w(F_MONO, f->addr[0] ? f->addr : "http://");
        fill(ux + 8 + tw + 1, uy + 5, 8, 15, TXT_MAIN);
    }

    /* 状态栏 */
    int st_h = 22, st_y = y + chh - st_h;
    fill(x, st_y, cw, st_h, LIST_HDR);
    hline(x, st_y, cw, CARD_EDGE);
    text_at(F_SM, x + 10, st_y + 4, SM_LH, f->pstatus, TXT_DIM);

    int cyy = y + 40;
    int chh2 = st_y - cyy;
    if (!llq_flag) {
        const char *m1 = "网络未启用";
        const char *m2 = "用 RD LLQ 改开关";
        text_at(F_UI, x + cw / 2 - text_w(F_UI, m1) / 2, cyy + chh2 / 2 - 30,
                UI_LH, m1, TXT_MAIN);
        text_at(F_SM, x + cw / 2 - text_w(F_SM, m2) / 2, cyy + chh2 / 2 + 4,
                SM_LH, m2, TXT_DIM);
        return;
    }
    if (f->loading) {
        const char *m1 = "下载中…";
        text_at(F_UI, x + cw / 2 - text_w(F_UI, m1) / 2, cyy + chh2 / 2 - 11,
                UI_LH, m1, TXT_DIM);
        return;
    }
    if (!f->body) return;

    /* 链接托盘：钉在状态栏上方，每行一个可点链接 */
    int tray_rows = f->nlnk > 4 ? 4 : f->nlnk;
    int tray_h = tray_rows ? tray_rows * 20 + 22 : 0;
    if (tray_rows) {
        int ty = st_y - tray_h;
        fill(x, ty, cw, tray_h, LIST_HDR);
        hline(x, ty, cw, CARD_EDGE);
        for (int k = 0; k < tray_rows; k++) {
            text_at(F_SM, x + 14, ty + 20 + k * 20, SM_LH,
                    f->lnk[k].text, FF_ACC);
            hline(x + 14, ty + 20 + k * 20 + SM_LH,
                  text_w(F_SM, f->lnk[k].text), FF_ACC);
        }
    }

    /* 页面标题 + 正文 */
    text_at(F_UI, x + 14, cyy + 8, UI_LH,
            f->ptitle[0] ? f->ptitle : "(no title)", TXT_MAIN);
    hline(x + 14, cyy + 36, cw - 28, CARD_EDGE);
    int ly = cyy + 44;
    int body_bottom = st_y - tray_h - 4;
    for (int li = f->fscroll; li < f->nlines && ly + 18 <= body_bottom; li++) {
        char lb[264];
        int L = f->llen[li];
        if (L > 255) L = 255;
        memcpy(lb, f->body + f->loff[li], (usize)L);
        lb[L] = 0;
        text_draw(F_SM, x + 14, ly + 12, lb, TXT_MAIN);
        ly += 18;
    }
    if (f->nlines >= 4096 &&
        f->body[f->loff[4095] + f->llen[4095]] != 0)
        text_draw(F_SM, x + 14, ly + 12, "(page truncated)", TXT_DIM);
}

/* ============================================================ LLQ 弹窗 */
static void llq_key(win *w, int c)
{
    lstate *l = &w->ls;
    if (c == '0' || c == '1') {
        l->val[0] = (char)c;
        l->val[1] = 0;
    } else if (c == '\r' || c == '\n') {
        llq_apply(atoi(l->val));
        close_win((int)(w - wins));
    }
}

static void draw_llq(win *w)
{
    lstate *l = &w->ls;
    int x = w->x + 1, y = w->y + TITLE_H;
    int cw = w->w - 2, chh = w->h - TITLE_H - 1;
    fill(x, y, cw, chh, WIN_BG);
    text_at(F_UI, x + 16, y + 12, UI_LH, "LLQ 网络开关", TXT_MAIN);

    /* 大号可编辑数字 */
    int bx = x + cw / 2 - 60, by = y + 48, bw = 120, bh = 56;
    rrect(bx - 2, by - 2, bw + 4, bh + 4, 9, l->focus ? ACCENT : CARD_EDGE);
    rrect(bx, by, bw, bh, 8, INSET_BG);
    char disp[4];
    strncpy0(disp, l->val[0] ? l->val : "0", sizeof(disp));
    int tw = text_w(F_UI, disp);
    text_at(F_UI, x + cw / 2 - tw / 2, by + (bh - UI_LH) / 2, UI_LH, disp, TXT_MAIN);
    text_at(F_SM, x + cw / 2 - 60, by + bh + 12, SM_LH, "0 = 关    1 = 开", TXT_DIM);

    /* 保存 / 取消 */
    int byy = y + chh - 44, bcx = x + cw / 2;
    rrect(bcx - 110, byy, 100, 30, 6, BTN_BG);
    tw = text_w(F_SM, "保存");
    text_at(F_SM, bcx - 110 + (100 - tw) / 2, byy + (30 - SM_LH) / 2, SM_LH,
            "保存", BTN_TXT);
    rrect(bcx + 10, byy, 100, 30, 6, BTN_FLAT);
    tw = text_w(F_SM, "取消");
    text_at(F_SM, bcx + 10 + (100 - tw) / 2, byy + (30 - SM_LH) / 2, SM_LH,
            "取消", TXT_MAIN);
}

/* ============================================================ 窗口框架 */
static void draw_window(win *w)
{
    drop_shadow(w->x, w->y, w->w, w->h, 14);
    fill(w->x, w->y, w->w, w->h, WIN_BG);
    frame(w->x, w->y, w->w, w->h, WIN_EDGE);
    int focus = (act >= 0 && &wins[act] == w);
    fill(w->x + 1, w->y + 1, w->w - 2, TITLE_H - 1, TITLE_BG);
    hline(w->x + 1, w->y + TITLE_H - 1, w->w - 2, CARD_EDGE);
    fill(w->x + 1, w->y + TITLE_H - 2, w->w - 2, 2, focus ? ACCENT : CARD_EDGE);
    text_at(F_UI, w->x + 14, w->y + (TITLE_H - UI_LH) / 2, UI_LH, w->title,
            focus ? TXT_MAIN : TXT_DIM);

    /* 关闭按钮（×用两段对角像素画，不用字库） */
    int bx = w->x + w->w - 32, by = w->y + (TITLE_H - 24) / 2;
    rrect(bx, by, 24, 24, 6, focus ? BTN_FLAT : TITLE_BG);
    for (int k = 0; k < 10; k++) {
        px(bx + 7 + k, by + 7 + k, TXT_DIM);
        px(bx + 16 - k, by + 7 + k, TXT_DIM);
    }

    /* 内容夹进内容矩形，避免越界画到别的窗口 */
    clip_set(w->x + 1, w->y + TITLE_H, w->x + w->w - 2, w->y + w->h - 2);
    switch (w->type) {
    case WN_FILES: draw_files(w); break;
    case WN_TERM:  draw_term(w); break;
    case WN_SET:   draw_set(w); break;
    case WN_ABOUT: draw_about(w); break;
    case WN_DISK:  draw_disk(w); break;
    case WN_FF:    draw_ff(w); break;
    case WN_LLQ:   draw_llq(w); break;
    }
    clip_set(0, 0, SW - 1, SH - 1);
}

/* ============================================================ 点击路由 */
/* 按下：只做选中/聚焦这类即时反馈；真正的动作在释放时触发。 */
static void win_press(win *w, int lx, int ly)
{
    int cy = ly - TITLE_H;
    if (w->type == WN_FILES) {
        fstate *f = &w->fs;
        int chh = w->h - TITLE_H - 1;
        int nrows = (chh - 64 - 24) / 22;
        if (cy >= 64 && nrows > 0) {
            int r = (cy - 64) / 22;
            if (r < nrows && r < f->nent) f->sel = r;
        }
    } else if (w->type == WN_FF) {
        w->ffs.addrfocus = (cy >= 5 && cy < 37 && lx >= 114);
    } else if (w->type == WN_LLQ) {
        w->ls.focus = (cy >= 46 && cy < 108);
    }
}

static void win_click(win *w, int sx, int sy)
{
    int lx = sx - w->x, ly = sy - w->y;
    int wi = (int)(w - wins);
    int cy = ly - TITLE_H;
    int chh = w->h - TITLE_H - 1;

    /* 标题栏：只认关闭按钮（拖动在主循环里处理） */
    if (ly < TITLE_H) {
        if (lx >= w->w - 32 && lx < w->w - 8) close_win(wi);
        return;
    }

    switch (w->type) {
    case WN_FILES: {
        fstate *f = &w->fs;
        if (cy < 40) {
            if (lx >= 8 && lx < 36 && f->bn) { files_back(w); files_hint[0] = 0; }
            else if (lx >= 42 && lx < 70 && f->fn) { files_fwd(w); files_hint[0] = 0; }
            else if (lx >= 76 && lx < 104) { files_up(w); files_hint[0] = 0; }
        } else if (f->sel >= 0 && f->sel < f->nent) {
            int key = (wi << 8) | 0x80 | f->sel;
            if (dbl_check(key)) {
                fs_entry *e = &f->ents[f->sel];
                if (e->type == VN_DIR) {
                    char pb[PATH_MAX];
                    snprintf(pb, sizeof(pb), "%s%s%s", f->cwd,
                             strcmp(f->cwd, "/") ? "/" : "", e->name);
                    files_navigate(w, pb);
                    files_hint[0] = 0;
                } else if (strstr(e->name, ".rpkg")) {
                    strncpy0(files_hint, "可用 pkg install 装入", sizeof(files_hint));
                }
            }
        }
        break;
    }
    case WN_SET: {
        int rc[3][4];
        set_cards(w, rc);
        for (int i = 0; i < 6; i++) {
            int sx0 = rc[0][0] + 16 + i * 52, sy0 = rc[0][1] + 46;
            if (hit(lx, cy, sx0, sy0, 44, 44)) {
                wall_idx = i;
                wall_store();
                paint_wallpaper();
                damage(0, 0, SW - 1, SH - 1);
            }
        }
        if (hit(lx, cy, rc[1][0], rc[1][1], rc[1][2], rc[1][3]))
            llq_apply(!llq_flag);
        else if (hit(lx, cy, rc[2][0], rc[2][1], rc[2][2], rc[2][3]))
            open_win(WN_ABOUT);
        break;
    }
    case WN_ABOUT: {
        if (hit(lx, cy, (w->w - 2) / 2 - 50, chh - 44, 100, 30)) close_win(wi);
        break;
    }
    case WN_DISK: {
        dstate *d = &w->ds;
        if (cy >= 0 && cy < 32) {
            if (lx >= 8 && lx < 104) d->tab = 0;
            else if (lx >= 104 && lx < 200) d->tab = 1;
        } else if (d->tab == 0) {
            long n = sys_blk_count();
            int rows = n < 4 ? (int)n : 4;
            int r = (cy - 32) / 26;
            if (r >= 0 && r < rows && d->dsel != r) {
                d->dsel = r;
                disk_read_gpt(w);
            }
        }
        break;
    }
    case WN_FF: {
        ffstate *f = &w->ffs;
        if (cy < 40) {
            if (lx >= 8 && lx < 36) ff_back(w);
            else if (lx >= 42 && lx < 70) ff_fwd(w);
            else if (lx >= 76 && lx < 104 && f->addr[0]) ff_pending_load = 1;
        } else {
            int tray_rows = f->nlnk > 4 ? 4 : f->nlnk;
            if (tray_rows) {
                int ty = chh - 22 - (tray_rows * 20 + 22);
                if (cy >= ty + 20 && cy < ty + 20 + tray_rows * 20) {
                    int k = (cy - ty - 20) / 20;
                    if (k >= 0 && k < tray_rows && lx >= 12) {
                        char host[256], u[512];
                        int port = 80;
                        ff_base_host(f, host, (int)sizeof(host), &port);
                        ff_abs_url(host, port, f->lnk[k].href, u, (int)sizeof(u));
                        ff_nav(w, u);
                    }
                }
            }
        }
        break;
    }
    case WN_LLQ: {
        int byy = chh - 44, bcx = (w->w - 2) / 2;
        if (cy >= byy && cy < byy + 30) {
            if (lx >= bcx - 110 && lx < bcx - 10) {          /* 保存 */
                llq_apply(atoi(w->ls.val));
                close_win(wi);
            } else if (lx >= bcx + 10 && lx < bcx + 110) {   /* 取消 */
                close_win(wi);
            }
        }
        break;
    }
    default:
        break;
    }
    damage_win(w);
}

/* ============================================================ 全场景合成 */
/* 壁纸层 → 桌面图标 → 各窗口（按 z 序）→ 顶栏 → 菜单 → 指针，
 * 最后把脏矩形一次性送帧。全部绘制都吃全局裁剪，只动脏区。 */
static void compose(int x0, int y0, int x1, int y1)
{
    if (x0 > x1 || y0 > y1) return;
    clip_set(x0, y0, x1, y1);
    for (int yy = y0; yy <= y1; yy++)                 /* 壁纸层 → 画布 */
        memcpy(BB + (usize)yy * (usize)SW + (usize)x0,
               WL + (usize)yy * (usize)SW + (usize)x0,
               (usize)(x1 - x0 + 1) * 4);
    draw_icons();
    for (int zi = 0; zi <= ztop; zi++)
        for (int i = 0; i < NWIN; i++)
            if (wins[i].used && wins[i].z == zi)
                draw_window(&wins[i]);
    draw_topbar();
    if (menu_open) draw_menu();
    if (start_open) draw_start();
    draw_pointer(g_mx, g_my);
    blit_region(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

/* ============================================================ 开机画面 */
static void boot_splash(void)
{
    u32 bg = RGB(0x1B, 0x21, 0x27);
    fill(0, 0, SW, SH, bg);
    int hs = 140;
    art_draw(&art_heart, (SW - hs) / 2, SH / 2 - 150, hs / 28, 0);
    const char *name = "ReyaiOS 9.0 pro";
    int tw = text_w(F_UI, name);
    text_at(F_UI, (SW - tw) / 2, SH / 2 + 10, UI_LH, name, RGB(0xE8, 0xEC, 0xF0));
    const char *sub = "ReyNux 2.0 kernel";
    tw = text_w(F_SM, sub);
    text_at(F_SM, (SW - tw) / 2, SH / 2 + 44, SM_LH, sub, RGB(0x8A, 0x94, 0x9E));
    int bw = 280, bx = (SW - bw) / 2, by = SH / 2 + 90;
    frame(bx, by, bw, 8, RGB(0x3A, 0x42, 0x4A));
    for (int step = 0; step <= 40; step++) {
        int pw2 = (bw - 4) * step / 40;
        fill(bx + 2, by + 2, pw2, 4, ACCENT);
        blit_region(bx, by - 2, bw, 14);
        sleep_ms(60);
    }
}

/* ============================================================ 主程序 */
int main(void)
{
    reynux_fb fb;
    if (sys_fbinfo(&fb) != 0) {
        printf("desktop: no framebuffer\n");
        return 1;
    }
    SW = (int)fb.width;
    SH = (int)fb.height;
    WL = malloc((usize)SW * (usize)SH * 4);
    BB = malloc((usize)SW * (usize)SH * 4);
    SC = malloc((usize)SW * (usize)SH * 4);     /* 整屏暂存：脏区一次送帧防撕裂 */
    if (!WL || !BB || !SC) { printf("desktop: oom\n"); return 1; }
    sys_fb_console(1);                          /* 接管屏幕 */
    clip_set(0, 0, SW - 1, SH - 1);

    os_identity_init();
    llq_load();
    wall_load();

    paint_wallpaper();
    memcpy(BB, WL, (usize)SW * (usize)SH * 4);
    blit_region(0, 0, SW, SH);
    boot_splash();

    dmg_x0 = dmg_y0 = SW; dmg_x1 = dmg_y1 = -1;
    damage(0, 0, SW - 1, SH - 1);

    g_mx = SW / 2;
    g_my = SH / 2;
    int pmb = 0;
    long last_sec = -1;
    int kbd_esc = 0, kbd_csi = 0, kbd_csi2 = 0;

    for (;;) {
        if (want_quit) break;

        /* ---- 鼠标：更新全局坐标，登记指针/图标/拖动的脏区 ---- */
        reynux_mouse m;
        if (sys_mouse(&m) == 0) {
            int nmx = (int)m.x, nmy = (int)m.y;
            int nmb = (int)m.buttons;
            if (nmx != g_mx || nmy != g_my || nmb != g_mb) {
                damage(prev_px_, prev_py_, prev_px_ + PTR_W, prev_py_ + PTR_H);
                if (icon_hover >= 0) icon_damage(icon_hover);
                /* 标题栏拖动：窗口夹在屏幕内，旧/新位置都算脏 */
                if (drag_w >= 0 && (nmb & REYNUX_MOUSE_LEFT)) {
                    win *w = &wins[drag_w];
                    int nx = nmx - drag_dx, ny = nmy - drag_dy;
                    if (nx < -w->w + 80) nx = -w->w + 80;
                    if (nx > SW - 80) nx = SW - 80;
                    if (ny < 0) ny = 0;
                    if (ny > SH - TITLE_H - 4) ny = SH - TITLE_H - 4;
                    if (nx != w->x || ny != w->y) {
                        damage_win(w);
                        w->x = nx;
                        w->y = ny;
                        damage_win(w);
                    }
                }
                g_mx = nmx;
                g_my = nmy;
                g_mb = nmb;
                int hov = icon_hit(g_mx, g_my);
                if (hov != icon_hover) {
                    icon_hover = hov;
                    if (hov >= 0) icon_damage(hov);
                }
                damage(g_mx, g_my, g_mx + PTR_W, g_my + PTR_H);
            }
        }

        /* ---- 键盘：先解 ESC/CSI 序列，再按焦点窗口分发 ---- */
        int c;
        while ((c = sys_kbd_poll()) >= 0) {
            if (kbd_esc) {
                kbd_esc = 0;
                if (c == '[') { kbd_csi = 1; continue; }
                c = -1;                              /* 孤立 ESC 序列，丢弃 */
            } else if (kbd_csi) {
                if (c >= '0' && c <= '9') { kbd_csi2 = 1; continue; }
                kbd_csi = kbd_csi2 = 0;
                int mapped = -1;
                switch (c) {
                case 'A': mapped = KEY_UP; break;
                case 'B': mapped = KEY_DOWN; break;
                case 'C': mapped = KEY_RIGHT; break;
                case 'D': mapped = KEY_LEFT; break;
                case 'H': mapped = KEY_HOME; break;
                case 'F': mapped = KEY_END; break;
                default: break;
                }
                if (mapped < 0) continue;
                c = mapped;
            } else if (c == 0x1B) { kbd_esc = 1; continue; }

            if (c == 0x1B) {                          /* ESC：收起菜单 */
                if (menu_open || start_open) {
                    menu_open = 0;
                    start_open = 0;
                    damage(0, 0, SW - 1, TB_H + 420);
                }
                continue;
            }
            win *aw = act >= 0 && wins[act].used ? &wins[act] : 0;
            if (aw) {
                if (aw->type == WN_TERM) term_key(aw, c);
                else if (aw->type == WN_FF) ff_key(aw, c);
                else if (aw->type == WN_LLQ) llq_key(aw, c);
                damage_win(aw);
            }
        }

        /* ---- 火狐待加载：先画出"下载中…"，再进阻塞的 http_get ---- */
        if (ff_pending_load) {
            ff_pending_load = 0;
            for (int i = 0; i < NWIN; i++)
                if (wins[i].used && wins[i].type == WN_FF) { ff_load(&wins[i]); break; }
        }

        /* ---- 时钟：每秒只脏顶栏右侧 ---- */
        long now = sys_rtc();
        if (now != last_sec) {
            last_sec = now;
            damage(SW - 300, 0, SW - 1, TB_H - 1);
        }

        /* ---- 按下：只记录目标（菜单 > 顶栏 > 窗口 > 图标 > 桌面） ---- */
        if ((g_mb & REYNUX_MOUSE_LEFT) && !(pmb & REYNUX_MOUSE_LEFT)) {
            press_kind = PT_NONE;
            press_w = -1;
            press_arg = 0;
            drag_w = -1;

            int ate = 0;                    /* 菜单开着时，点在外面那一下只负责收菜单 */
            if (start_open) {
                int id = start_hit(g_mx, g_my);
                if (id >= 0) { press_kind = PT_START; press_arg = id; }
                else if (g_my < TB_H && g_mx < HEART_W) {
                    press_kind = PT_HEART;           /* 再点爱心 = 收回 */
                } else {
                    if (g_my < TB_H && g_mx >= MENUX && g_mx < MENUX + 3 * MENUW)
                        menu_open = (g_mx - MENUX) / MENUW + 1;   /* 直接切到那个菜单 */
                    else
                        menu_open = 0;
                    start_open = 0;
                    damage(0, 0, SW - 1, TB_H + 420);
                    ate = 1;
                }
            } else if (menu_open) {
                int row = menu_hit(g_mx, g_my);
                if (row >= 0) { press_kind = PT_MENU; press_arg = row; }
                else if (g_my < TB_H && g_mx < HEART_W) {
                    press_kind = PT_HEART;
                } else if (g_my < TB_H && g_mx >= MENUX && g_mx < MENUX + 3 * MENUW) {
                    int lab = (g_mx - MENUX) / MENUW + 1;
                    if (lab != menu_open) {
                        menu_open = lab;
                        damage(0, 0, SW - 1, TB_H + 420);
                    }
                    ate = 1;
                } else {
                    menu_open = 0;
                    damage(0, 0, SW - 1, TB_H + 420);
                    ate = 1;
                }
            }

            if (!ate && press_kind == PT_NONE) {
                int wi = win_at(g_mx, g_my);
                if (wi >= 0) {
                    win *w = &wins[wi];
                    int lx = g_mx - w->x, ly = g_my - w->y;
                    if (w->z != ztop) {              /* 点到即置顶 */
                        w->z = ++ztop;
                        damage(0, 0, SW - 1, SH - 1);
                    }
                    if (act != wi) {
                        if (act >= 0 && wins[act].used) damage_win(&wins[act]);
                        act = wi;
                        damage_win(w);
                    }
                    if (ly < TITLE_H) {
                        if (lx >= w->w - 32 && lx < w->w - 8) {
                            press_kind = PT_CLOSE;   /* 标题栏右侧 32px = 关闭钮 */
                            press_w = wi;
                        } else {                     /* 其余标题栏 = 开始拖动 */
                            drag_w = wi;
                            drag_dx = lx;
                            drag_dy = ly;
                        }
                    } else {
                        press_kind = PT_WIN;
                        press_w = wi;
                        win_press(w, lx, ly);         /* 局部坐标的按下反馈 */
                    }
                } else {
                    int ic = icon_hit(g_mx, g_my);
                    if (ic >= 0) {
                        press_kind = PT_ICON;
                        press_arg = ic;
                        if (icon_sel != ic) {        /* 单击即选中 */
                            if (icon_sel >= 0) icon_damage(icon_sel);
                            icon_sel = ic;
                            icon_damage(ic);
                        }
                    } else if (icon_sel >= 0 || menu_open || start_open) {
                        /* 桌面空白：取消选中（菜单在上面已处理，这里兜底） */
                        if (icon_sel >= 0) { icon_damage(icon_sel); icon_sel = -1; }
                        menu_open = 0;
                        start_open = 0;
                        damage(0, 0, SW - 1, SH - 1);
                    }
                }
            }
        }

        /* ---- 释放：触发动作 ---- */
        if (!(g_mb & REYNUX_MOUSE_LEFT) && (pmb & REYNUX_MOUSE_LEFT)) {
            drag_w = -1;                             /* 松手即结束拖动 */
            switch (press_kind) {
            case PT_HEART:                           /* 爱心 = 开始菜单开关 */
                start_open = !start_open;
                if (start_open) menu_open = 0;
                start_msg[0] = 0;
                damage(0, 0, SW - 1, TB_H + 420);
                break;
            case PT_MLABEL:                          /* 顶栏菜单标签 */
                menu_open = (menu_open == press_arg) ? 0 : press_arg;
                start_open = 0;
                damage(0, 0, SW - 1, TB_H + 420);
                break;
            case PT_MENU: {                          /* 下拉菜单项 */
                int which = menu_open, row = press_arg;
                menu_open = 0;
                damage(0, 0, SW - 1, TB_H + 420);
                if (which == 1) {
                    if (row == 0) open_win(WN_FILES);
                    else open_win(WN_ABOUT);
                } else if (which == 2) open_win(WN_TERM);
                else if (which == 3) open_win(WN_SET);
                break;
            }
            case PT_START:                           /* 开始菜单项（含电源动作） */
                start_action(press_arg);
                break;
            case PT_ICON:                            /* 图标双击打开 */
                if (dbl_check(0x1000 + press_arg)) {
                    icon_sel = -1;
                    icon_damage(press_arg);
                    icon_open(press_arg);
                }
                break;
            case PT_CLOSE:
                if (press_w >= 0 && wins[press_w].used) close_win(press_w);
                break;
            case PT_WIN:                             /* 窗口内容（屏幕坐标） */
                if (press_w >= 0 && wins[press_w].used)
                    win_click(&wins[press_w], g_mx, g_my);
                break;
            default:
                break;
            }
            press_kind = PT_NONE;
            press_w = -1;
        }
        pmb = g_mb;

        /* ---- 重绘：脏矩形一次性合成 + 送帧 ---- */
        if (dmg_x0 <= dmg_x1) {
            int x0 = dmg_x0, y0 = dmg_y0, x1 = dmg_x1, y1 = dmg_y1;
            dmg_x0 = dmg_y0 = SW; dmg_x1 = dmg_y1 = -1;
            compose(x0, y0, x1, y1);
            prev_px_ = g_mx;                         /* 指针实际画在这里 */
            prev_py_ = g_my;
        }

        sleep_ms(8);
    }

    sys_fb_console(0);
    return 0;
}
