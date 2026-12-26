/*
 * ReyaiOS 10.0S — Shell（/bin/shell10）
 *
 * 10.0S 的锁屏 + 桌面一体 shell，按用户视觉稿重写（4 张 1024x512 截图是
 * 布局/位置/配色的唯一权威来源）：
 *   图① 锁屏：壁纸 + 大时钟 + 日期 + 头像框 + "输入密码"胶囊 + 底部提示
 *   图② 桌面：壁纸 + 深蓝渐变顶栏 + 左上徽标 + 6 个彩色圆图标 + 右上"返回桌面"
 *   图③ 控制中心：点徽标弹出白色圆角面板（Wi-Fi/蓝牙/关机重启、
 *        亮度/音量/注销、深色模式）
 *   图④ 标注：图标从左到右 = 记事本、设置、办公三件套、时钟/计时/日历；
 *        右上 = 返回桌面。第 5、6 个图标视觉稿未标注，按 10.0S 需求推断为
 *        文件资源管理器与浏览器（用户可在后续批次要求改）。
 *
 *   批7（ReyaiOS10 26H1.pptx 视觉稿，布局/配色唯一权威）：桌面壁纸换
 *   粉蓝渐变（/art/wallpaper26.bmp，tools/mkwallpaper26.py 生成），取消
 *   全宽顶栏，6 圆图标区换成顶部悬浮霜条 Dock（齿轮=设置 / 双折角文档=
 *   文件 / 渐变缩略=壁纸 / L 窗=记事本 / 狐狸=浏览器），徽标与"返回桌面"
 *   悬浮在壁纸上；新增设置面板（系统信息/壁纸/关于）。锁屏仍是图①基调。
 *
 * 与 9.0 desktop 的关系：交互结构（三层缓冲/脏矩形/输入轮询）沿用验证过的
 * 模型，视觉全部推倒 —— 不沿用任何 8.8/9.0 的渐变拟物风格。
 *
 * 壁纸：两张 1024x512 24bpp bottom-up BMP —— /art/wallpaper.bmp（沙色，
 * 10.0S 图①②的底，tools/mkwallpaper.ps1 生成；源图顶部约 48px 是截图自带
 * 的深蓝顶栏残留，锁屏态绘制时跳过）与 /art/wallpaper26.bmp（26H1 粉蓝
 * 渐变，tools/mkwallpaper26.py 从视觉稿缩略双线性放大 + 颗粒抖动生成）。
 * 锁屏固定用沙色（图①基调）；桌面默认渐变，可在设置面板切换（会话内有效）。
 *
 * 全整数运算：用户态禁用 XMM（内核不做 FPU 上下文切换），坐标缩放一律
 * 整数乘除，不出现任何浮点。
 */
#include "rey.h"
#include "gui_font.h"
#include "dock_art.h"      /* 批7：Dock 位图图标（tools/png2c.py 生成） */

/* ============================================================ 视觉稿基准 */
#define REF_W    1024          /* 视觉稿设计坐标：全部按 REF 比例缩放 */
#define REF_H    512
#define REF_TB   40            /* 顶栏高度 */

/* 视觉稿取色（吸自截图） */
#define CC_BG    RGB(0xF2, 0xF2, 0xF4)   /* 控制中心面板底 */
#define CC_CARD  RGB(0xFF, 0xFF, 0xFF)   /* 浅色卡片 */
#define TXT_DK   RGB(0x26, 0x2A, 0x2E)   /* 深色文字 */
#define TXT_GY   RGB(0x8A, 0x90, 0x96)   /* 次要文字 */
#define GRN_ON   RGB(0x30, 0xC8, 0x42)   /* Wi-Fi/徽标绿 */
#define CC_BG_D  RGB(0x2A, 0x2C, 0x30)   /* 深色模式面板 */
#define CC_CARD_D RGB(0x3C, 0x3F, 0x45)  /* 深色模式卡片 */
#define TXT_LT   RGB(0xE8, 0xEA, 0xEE)

/* 图标本体色 */
#define ICO_WHT  RGB(0xFF, 0xFF, 0xFF)
#define RET_BG   RGB(0xB9, 0xBE, 0xC4)   /* 右上返回桌面按钮灰 */

/* ============================================================ 屏幕与缓冲 */
static int SW, SH;
static u32 *WL, *BB, *SC;              /* 壁纸常驻层 / 画布 / 送帧暂存 */
static int cx0, cy0, cx1, cy1;

static void clip_set(int x0, int y0, int x1, int y1)
{
    cx0 = x0 < 0 ? 0 : x0;
    cy0 = y0 < 0 ? 0 : y0;
    cx1 = x1 > SW - 1 ? SW - 1 : x1;
    cy1 = y1 > SH - 1 ? SH - 1 : y1;
}

/* 视觉稿坐标 → 屏幕坐标（全整数） */
static inline int SX(int v) { return v * SW / REF_W; }
static inline int SY(int v) { return v * SH / REF_H; }

static inline u32 blend(u32 dst, u32 src, u32 a)
{
    if (a >= 255) return src;
    u32 ib = 255 - a;
    u32 r = (((dst >> 16) & 0xFF) * ib + ((src >> 16) & 0xFF) * a) / 255;
    u32 g = (((dst >> 8) & 0xFF) * ib + ((src >> 8) & 0xFF) * a) / 255;
    u32 b = ((dst & 0xFF) * ib + (src & 0xFF) * a) / 255;
    return ((r & 0xFF) << 16) | ((g & 0xFF) << 8) | (b & 0xFF);
}

/* px 读回（半透明放大字形需要）——clip 内有效 */
static inline u32 px_get(int x, int y)
{
    if (x < 0 || x >= SW || y < 0 || y >= SH) return 0;
    return BB[(usize)y * (usize)SW + (usize)x];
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

/* 圆环（线宽 k）：图标里的地球经纬线用 */
static void circle_ring(int ccx, int ccy, int r, int k, u32 c)
{
    if (r - k < 0) return;
    for (int dy = -r; dy <= r; dy++) {
        int hw = isqrt_i(r * r - dy * dy);
        int hi = ((r - k) * (r - k) >= dy * dy) ? isqrt_i((r - k) * (r - k) - dy * dy) : -1;
        if (hi >= hw) { fill(ccx - hw, ccy + dy, 2 * hw + 1, 1, c); continue; }
        fill(ccx - hw, ccy + dy, hw - hi, 1, c);
        fill(ccx + hi + 1, ccy + dy, hw - hi, 1, c);
    }
}

/* 软投影：面板外一圈按距离衰减 */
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

/* 放大字形（锁屏大时钟）：每个源像素画 s×s 实心块 */
static void glyph_draw_scale(const rglyph *g, const u8 *bits, int penx, int base, u32 ink, int s)
{
    if (!g->w || !g->h || s < 1) return;
    int top = base - g->oy * s;
    int left = penx + g->ox * s;
    for (int r = 0; r < g->h; r++) {
        for (int c = 0; c < g->w; c++) {
            u32 a = bits[(u32)r * g->w + c];
            if (!a) continue;
            int x0 = left + c * s, y0 = top + r * s;
            if (a >= 255) fill(x0, y0, s, s, ink);
            else {
                for (int j = 0; j < s; j++)
                    for (int i = 0; i < s; i++)
                        px(x0 + i, y0 + j, blend(px_get(x0 + i, y0 + j), ink, a));
            }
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

/* 放大文字（锁屏时钟），scale = 每源像素边长 */
static void text_at_scale(const rfont *lf, int x, int y, const char *s, u32 ink, int sc)
{
    const char *p = s;
    int pen = x;
    while (*p) {
        u32 cp = utf8_next(&p);
        if (cp < 0x20) continue;
        const rglyph *g = (cp < 128) ? &lf->g[cp - RG_FIRST] : cjk_find(cp);
        if (g) {
            glyph_draw_scale(g, (cp < 128) ? lf->bits + g->off : rey_cjk_bits + g->off,
                             pen, y + lf->ascent * sc, ink, sc);
            pen += g->adv * sc;
        } else pen += 12 * sc;
    }
}

#define F_UI   (&rey_ui22)
#define UI_LH  22
#define F_SM   (&rey_ui16)
#define SM_LH  16

/* ============================================================ BMP 壁纸 */
/* 两张壁纸（批7 起）：/art/wallpaper.bmp 沙色 + /art/wallpaper26.bmp 26H1
 * 粉蓝渐变。都是 1024x512 24bpp bottom-up，54 字节头。解析按规范字段走
 * （数据偏移在头内 10 处），兼容 24/32bpp 与行对齐。 */
static u32 *wall_px;                   /* 沙色壁纸（锁屏固定用它，图①基调） */
static u32 *wall26_px;                 /* 26H1 粉蓝渐变（桌面默认） */
static int  wall_sel;                  /* 桌面当前壁纸 0=渐变 1=沙色（会话内） */
static int  wall_missing;              /* 渐变素材缺失 → 设置面板诚实降级 */

static int bmp_load(const char *path, u32 **out)
{
    static char buf[1600 * 1024];            /* 1.5MB BMP 静态缓冲，免 malloc 大块 */
    int n = fs_read_file(path, buf, (int)sizeof(buf));
    if (n < 54 || buf[0] != 'B' || buf[1] != 'M') return -1;
    u32 off = *(u32 *)(buf + 10);
    int w = *(int *)(buf + 18), h = *(int *)(buf + 22);
    u16 bpp = *(u16 *)(buf + 28);
    u32 comp = *(u32 *)(buf + 30);
    if (w != 1024 || h != 512 || (bpp != 24 && bpp != 32) || comp != 0) return -1;
    if (h < 0) return -1;                    /* top-down 不支持（构建工具保证 bottom-up） */
    u32 *px = malloc((usize)1024 * 512 * 4);
    if (!px) return -1;
    usize row = (usize)w * (bpp / 8);
    usize pad = (4 - row % 4) % 4;
    const u8 *base = (const u8 *)buf + off;
    for (int y = 0; y < 512; y++) {
        const u8 *src = base + (usize)(511 - y) * (row + pad);   /* bottom-up */
        u32 *dst = px + (usize)y * 1024;
        for (int x = 0; x < 1024; x++) {
            const u8 *p = src + (usize)x * (bpp / 8);
            dst[x] = RGB(p[2], p[1], p[0]);  /* 文件序 BGR → 0x00RRGGBB */
        }
    }
    *out = px;
    return 0;
}

/* 桌面壁纸 → WL 层：最近邻整数采样拉满屏幕（调用方已选好源） */
static void paint_wall_src(const u32 *src)
{
    if (!src) return;
    for (int y = 0; y < SH; y++) {
        int sy = 512 * y / SH;
        if (sy > 511) sy = 511;
        const u32 *s = src + (usize)sy * 1024;
        u32 *dst = WL + (usize)y * (usize)SW;
        for (int x = 0; x < SW; x++)
            dst[x] = s[x * 1024 / SW];
    }
}

static void desk_damage(void);         /* 前置声明：壁纸切换在绘制段之前 */
static void draw_drawer(void);         /* 批10e 抽屉：compose_desk 在定义段之前引用 */

/* 壁纸切换（设置面板/Dock 缩略图）：换源重铺 WL，走脏矩形整屏重绘 */
static void wall_apply(void)
{
    paint_wall_src(wall_sel ? wall_px : wall26_px);
    desk_damage();
}

/* 锁屏壁纸：固定沙色（图①基调）；沙色缺失时退用渐变，绝不黑屏 */
static const u32 *lock_wall(void)
{
    return wall_px ? wall_px : wall26_px;
}

/* 锁屏态壁纸 → BB：源图跳过顶部 48px（沙色截图自带的顶栏残留）再拉伸 */
static void lock_wall_blit(u32 *dst)
{
    const u32 *src = lock_wall();
    if (!src) {
        memcpy(dst, WL, (usize)SW * (usize)SH * 4);
        return;
    }
    for (int y = 0; y < SH; y++) {
        int sy = 48 + (512 - 48) * y / SH;
        if (sy > 511) sy = 511;
        const u32 *s = src + (usize)sy * 1024;
        u32 *d = dst + (usize)y * (usize)SW;
        for (int x = 0; x < SW; x++)
            d[x] = s[x * 1024 / SW];
    }
}

/* ============================================================ 时间换算 */
/* Unix 纪元秒 → 年月日时分 + 星期（0=周一..6=周日）。全整数（civil 算法）。 */
static void civil_from_days(u64 z, int *yy, int *mm, int *dd)
{
    z += 719468;
    u64 era = z / 146097;
    u64 doe = z - era * 146097;
    u64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    u64 y = yoe + era * 400;
    u64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    u64 mp = (5 * doy + 2) / 153;
    u64 d = doy - (153 * mp + 2) / 5 + 1;
    u64 m = mp < 10 ? mp + 3 : mp - 9;
    *yy = (int)(y + (m <= 2));
    *mm = (int)m;
    *dd = (int)d;
}

static void rtc_parts(long t, int *hh, int *mi, int *wd, int *mo, int *da)
{
    u64 days = (u64)t / 86400;
    u64 rem = (u64)t % 86400;
    *hh = (int)(rem / 3600);
    *mi = (int)(rem % 3600 / 60);
    *wd = (int)((days + 3) % 7);             /* 1970-01-01 是周四 */
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    *mo = m; *da = d;
    (void)y;
}

/* ============================================================ 状态 */
enum { ST_LOCK = 0, ST_DESK = 1 };
static int st = ST_LOCK;
static int cc_open;                        /* 控制中心开 */
static int set_open;                       /* 设置面板开（批7，与 CC 互斥） */
static int dr_open;                        /* Dock 下拉抽屉开（批10e，定义段在后面） */
static int wifi_on = 1;
static int dark_on;
static int bri_val = 210;                  /* 亮度 0..255 */
static int vol_val = 160;                  /* 音量 0..255（无音频设备，诚实提示） */
static int slider;                         /* 0=无 1=亮度 2=音量（拖动中） */
static int notice_ttl;                     /* 提示条剩余 tick */
static int g_net_up;                       /* 真实网络状态（sys_netif 探测） */
static char notice[96];                    /* 图标点击的诚实提示 */

/* ---- 批1 登录机制：锁屏 PIN 验证 + 失败锁定 ----
 * 口令验证直接用运行库的 acct_auth（/etc/shadow，sha256(salt:pass) 常时
 * 比较）—— 锁屏不是新认证体系，就是 gui 会话自己的口令锁。
 * 锁定状态只在锁屏内存里，重启即清（没有持久化的封禁表，诚实说明）。 */
#define LOCK_USER       "gui"             /* 会话账号（passwd 里 shell=/bin/shell10） */
#define PIN_MAX         16
#define LOCK_MAX_FAILS  3
#define LOCK_SECS       30
static char pin_buf[PIN_MAX + 1];        /* 已输入的口令（明文，仅锁屏期间存活） */
static int  pin_len;
static int  pin_fails;                   /* 连续失败次数（成功即清零） */
static long lock_until;                  /* 锁定截止（sys_rtc 秒）；0 = 未锁定 */
static char lock_msg[64];                /* 错误/状态提示（胶囊下方红字） */
static long lock_msg_until;              /* 提示显示截止时刻 */
static int  lock_redraw;                 /* 输入变化 → 下一帧整屏重绘锁屏 */

/* 控制中心几何（视觉稿坐标） */
#define CC_X    8
#define CC_Y    48
#define CC_W    285
#define CC_H    352
#define CARD_W  96
#define CARD_H  88
#define GAP     6

/* ---- 批7 26H1 悬浮 Dock 几何（视觉稿 EMU → REF：EMU ÷ 914400 × 76.8，
 * 13.333in 画布 → 1024 REF；纵向 ×68.27）---- */
#define DOCK_X    313            /* 霜条左缘（4.085in） */
#define DOCK_W    379            /* 4.932in */
#define DOCK_Y    7              /* 0.098in（×68.27 → 6.7） */
#define DOCK_H    25             /* 0.362in */
#define DOCK_CY   19             /* 图标中心线（≈霜条垂直居中） */
static const int dock_icx[3] = { 440, 504, 599 };
/* 批10：Dock 从 5 图标减到 3 —— fm10/notepad 两个 TUI 应用已删，
 * 剩 齿轮(设置)/渐变缩略(壁纸)/狐狸(浏览器)，坐标沿用原稿位置。 */

/* ============================================================ 绘制 */
/* 锁屏整屏：壁纸（跳源顶 48px）+ 时钟 + 日期 + 头像框 + 密码胶囊 + 提示 */
static void draw_lock(void)
{
    int hh, mi, wd, mo, da;
    rtc_parts(sys_rtc(), &hh, &mi, &wd, &mo, &da);

    /* 时钟 H:MM（图① 大字白色） */
    char tbuf[8];
    int h12 = hh % 12; if (h12 == 0) h12 = 12;
    tbuf[0] = (char)('0' + h12 / 10);
    tbuf[1] = (char)('0' + h12 % 10);
    tbuf[2] = ':';
    tbuf[3] = (char)('0' + mi / 10);
    tbuf[4] = (char)('0' + mi % 10);
    tbuf[5] = 0;
    int sc = SH / 128; if (sc < 2) sc = 2;           /* 512 高 → 4x：22px 字模 ≈ 88px */
    int cx = SX(512);
    int tw = text_w(F_UI, tbuf) * sc;
    text_at_scale(F_UI, cx - tw / 2, SY(140), tbuf, RGB(0xFF, 0xFF, 0xFF), sc);

    /* 日期："10月6日 星期二" */
    static const char *wk[7] = { "一", "二", "三", "四", "五", "六", "日" };
    char dbuf[48];
    snprintf(dbuf, sizeof(dbuf), "%d月%d日 星期%s", mo, da, wk[wd]);
    tw = text_w(F_UI, dbuf);
    text_at(F_UI, cx - tw / 2, SY(232), UI_LH, dbuf, RGB(0xFF, 0xFF, 0xFF));

    /* 头像框：半透明白圆角方形（blend 到壁纸上）+ 白色人形（头圆 + 肩弧） */
    int as = SX(80);
    int ax = cx - as / 2, ay = SY(300);
    int rr = as / 4;
    for (int yy = 0; yy < as; yy++) {
        int in = row_inset(yy, as, rr, rr);
        for (int xx = in; xx < as - in; xx++) {
            u32 bg = BB[(usize)(ay + yy) * (usize)SW + (usize)(ax + xx)];
            px(ax + xx, ay + yy, blend(bg, RGB(0xFF, 0xFF, 0xFF), 70));
        }
    }
    int hr = as / 7;                              /* 头 */
    circle_fill(cx, ay + as * 34 / 100, hr, RGB(0xFF, 0xFF, 0xFF));
    for (int dy = 0; dy <= as * 22 / 100; dy++) { /* 肩弧：下半圆环 */
        int hw = isqrt_i((as * 30 / 100) * (as * 30 / 100) - dy * dy) / 2;
        if (hw < 1) continue;
        hline(cx - hw, ay + as * 52 / 100 + dy, hw * 2, RGB(0xFF, 0xFF, 0xFF));
    }

    /* 会话用户名（头像正下方）：明示这把锁验证的是谁的口令 */
    tw = text_w(F_SM, LOCK_USER);
    text_at(F_SM, cx - tw / 2, SY(386), SM_LH, LOCK_USER, RGB(0xFF, 0xFF, 0xFF));

    /* "输入密码"胶囊：半透明白圆角横条。内容 = 有输入显示遮蔽星号；
     * 锁定中显示倒计时（红字）；空闲显示占位文案。 */
    int pw = SX(180), ph = SY(36);
    int pxx = cx - pw / 2, pyy = SY(398);
    for (int yy = 0; yy < ph; yy++) {
        int in = row_inset(yy, ph, ph / 2, ph / 2);
        for (int xx = in; xx < pw - in; xx++) {
            u32 bg = BB[(usize)(pyy + yy) * (usize)SW + (usize)(pxx + xx)];
            px(pxx + xx, pyy + yy, blend(bg, RGB(0xFF, 0xFF, 0xFF), 60));
        }
    }
    char pbuf[PIN_MAX + 2];
    const char *pl;
    u32 ptxt = RGB(0xFF, 0xFF, 0xFF);
    long now = sys_rtc();
    if (lock_until > now) {
        snprintf(pbuf, sizeof(pbuf), "已锁定 %ds", (int)(lock_until - now));
        pl = pbuf;
        ptxt = RGB(0xFF, 0x5A, 0x47);
    } else if (pin_len > 0) {
        for (int i = 0; i < pin_len; i++) pbuf[i] = '*';
        pbuf[pin_len] = 0;
        pl = pbuf;
    } else {
        pl = "输入密码";
    }
    tw = text_w(F_UI, pl);
    text_at(F_UI, cx - tw / 2, pyy + (ph - UI_LH) / 2, UI_LH, pl, ptxt);

    /* 胶囊下方状态行：锁定原因 / 剩余尝试次数（红字，限时显示） */
    if (lock_until > now) {
        const char *em = "连续错误次数过多，输入已暂时禁用";
        tw = text_w(F_SM, em);
        text_at(F_SM, cx - tw / 2, SY(446), SM_LH, em, RGB(0xFF, 0x5A, 0x47));
    } else if (lock_msg[0] && now < lock_msg_until) {
        tw = text_w(F_SM, lock_msg);
        text_at(F_SM, cx - tw / 2, SY(446), SM_LH, lock_msg, RGB(0xFF, 0x5A, 0x47));
    }

    /* 底部提示 */
    const char *hint = "输入密码后按回车键解锁";
    tw = text_w(F_SM, hint);
    text_at(F_SM, cx - tw / 2, SH - SY(28), SM_LH, hint, blend(RGB(0xFF, 0xFF, 0xFF), 0, 0));
}

/* ============================================================ 送帧（脏矩形） */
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
    /* 亮度调光只作用于桌面送帧（滑块拖动即刻生效，纯软件调光） */
    if (st == ST_DESK && bri_val < 255) {
        int n = w * h;
        for (int i = 0; i < n; i++) {
            u32 c = SC[i];
            u32 r = ((c >> 16) & 0xFF) * (u32)bri_val / 255;
            u32 gg = ((c >> 8) & 0xFF) * (u32)bri_val / 255;
            u32 b = (c & 0xFF) * (u32)bri_val / 255;
            SC[i] = (r << 16) | (gg << 8) | b;
        }
    }
    sys_fb_blit(x, y, w, h, SC);
    clip_set(0, 0, SW - 1, SH - 1);
}

static void blit_full(void)
{
    damage(0, 0, SW - 1, SH - 1);
    blit_region(0, 0, SW, SH);
    dmg_x0 = dmg_y0 = SW; dmg_x1 = dmg_y1 = -1;
}

/* ============================================================ 指针 */
#define PTR_W 11
#define PTR_H 19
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

static int g_mx, g_my, g_mb;

static void draw_pointer(int mx, int my)
{
    for (int y = 0; y < PTR_H; y++)
        for (int x = 0; x < PTR_W; x++) {
            char c = PTR[y][x];
            if (c == 'X')      px(mx + x, my + y, RGB(0x1A, 0x1E, 0x22));
            else if (c == '.') px(mx + x, my + y, RGB(0xFF, 0xFF, 0xFF));
        }
}

/* ============================================================ 桌面绘制 */
/* 26H1 取消了全宽顶栏：徽标 / Dock / 返回钮直接悬浮在壁纸上（dock 几何
 * 见 DOCK_*；徽标与返回钮沿用图②的 REF_TB 中线，只是不再有底色衬托）。 */

/* 徽标：白圆 + 右半绿（图②左上"开关"圆） */
static void draw_logo(int cx, int cy, int r)
{
    circle_fill(cx, cy, r, RGB(0xFF, 0xFF, 0xFF));
    int s1 = cx1;
    if (cx < s1) cx1 = cx;                        /* 只画右半 */
    circle_fill(cx, cy, r, GRN_ON);
    cx1 = s1;
}

/* 位图图标（dock_art.h，48x48 RGBA）：最近邻缩放 + 逐像素 alpha 混合。
 * 抗锯齿边缘直接进混合，不需要色键 —— 素材生成器已做预乘降采样。 */
static void dock_blit(int cx, int cy, int bw, int bh, const u8 *src, int sw)
{
    int x0 = cx - bw / 2, y0 = cy - bh / 2;
    for (int yy = 0; yy < bh; yy++)
        for (int xx = 0; xx < bw; xx++) {
            const u8 *p = src + ((usize)(yy * sw / bh) * sw + (xx * sw / bw)) * 4;
            if (p[3] < 8) continue;
            px(x0 + xx, y0 + yy,
               blend(px_get(x0 + xx, y0 + yy), RGB(p[0], p[1], p[2]), p[3]));
        }
}

/* 26H1 悬浮 Dock：圆角霜条（bg1 85% 亮度、36% 不透明度）+ 渐变描边
 * + 3 个图标（齿轮=设置 / 渐变缩略=壁纸 / 狐狸=浏览器）。霜条逐行 blend
 * 到壁纸上 —— 半透明效果来自壁纸透出。 */
static void draw_dock(void)
{
    int x = SX(DOCK_X), y = SY(DOCK_Y), w = SX(DOCK_W), h = SY(DOCK_H);
    int r = h / 2;
    u32 frost = RGB(0xD9, 0xD9, 0xD9);       /* bg1 lumMod 85% */
    for (int yy = 0; yy < h; yy++) {
        int in = row_inset(yy, h, r, r);
        u32 *row = BB + (usize)(y + yy) * (usize)SW;
        for (int xx = x + in; xx < x + w - in; xx++)
            row[xx] = blend(row[xx], frost, 92);          /* alpha 36% */
    }
    for (int yy = 0; yy < h; yy++) {         /* 描边：左近白 → 右浅灰 */
        int in = row_inset(yy, h, r, r);
        int xl = x + in, xr = x + w - 1 - in;
        u32 t = (u32)((xl - x) * 255 / (w > 1 ? w - 1 : 1));
        u32 g = 0xFA - (0xFA - 0xA6) * t / 255;           /* 98% → 65% 亮度 */
        px(xl, y + yy, RGB(g, g, g));
        px(xr, y + yy, RGB(g, g, g));
    }
    int ih = SY(20);                          /* 图标基准 0.30in */
    for (int i = 0; i < 3; i++) {
        int cx = SX(dock_icx[i]), cy = SY(DOCK_CY);
        switch (i) {
        case 0:                               /* 设置：深盘银齿轮（位图） */
            dock_blit(cx, cy, ih, ih, dock_gear, DOCK_GEAR_W);
            break;
        case 1: {                             /* 壁纸：渐变缩略（四角色双线性） */
            static const int gc[4][3] = {
                { 0x50, 0x5C, 0xA4 }, { 0xFE, 0x8D, 0xB4 },
                { 0x51, 0x5A, 0xA1 }, { 0xE6, 0x60, 0x99 },
            };
            int s = SY(19), x0 = cx - s / 2, y0 = cy - s / 2;
            for (int yy = 0; yy < s; yy++) {
                int in = row_inset(yy, s, s / 3, s / 3);
                int v = (s > 1) ? yy * 255 / (s - 1) : 0;
                for (int xx = in; xx < s - in; xx++) {
                    int u = (s > 1) ? xx * 255 / (s - 1) : 0;
                    int tc[3], bc[3], c3[3];
                    for (int k = 0; k < 3; k++) {
                        tc[k] = gc[0][k] + (gc[1][k] - gc[0][k]) * u / 255;
                        bc[k] = gc[2][k] + (gc[3][k] - gc[2][k]) * u / 255;
                        c3[k] = tc[k] + (bc[k] - tc[k]) * v / 255;
                    }
                    px(x0 + xx, y0 + yy, RGB(c3[0], c3[1], c3[2]));
                }
            }
            break;
        }
        case 2:                               /* 浏览器：蓝狐环抱地球（位图） */
            dock_blit(cx, cy, SY(26), SY(26), dock_fox, DOCK_FOX_W);
            break;
        }
    }
}

/* 右上"返回桌面"：灰圆角方块 + 白色向上箭头 */
static void draw_retbtn(int tb)
{
    int s = SX(28);
    int bx = SW - s - SX(12), by = (tb - s) / 2;
    rrect(bx, by, s, s, s / 5, RET_BG);
    int cx = bx + s / 2, cy = by + s / 2 + s / 10;
    for (int k = 0; k < s * 30 / 100; k++) {      /* ^ 形 */
        px(cx - k, cy - k + s * 20 / 100, ICO_WHT);
        px(cx + k, cy - k + s * 20 / 100, ICO_WHT);
    }
    vline(cx, cy - s * 10 / 100, s * 40 / 100, ICO_WHT);
}

/* 滑块（亮度/音量卡内） */
static void draw_slider(int x, int y, int w, int val)
{
    int hy = y;
    hline(x, hy, w, RGB(0xD8, 0xDC, 0xE0));
    int kx = x + (w - 2) * val / 255;
    hline(x, hy, kx - x + 1, RGB(0x50, 0x55, 0x5A));
    circle_fill(kx + 1, hy, SX(6), RGB(0x2A, 0x2E, 0x33));
}

/* 控制中心面板（视觉稿③） */
static void draw_cc(void)
{
    int x = SX(CC_X), y = SY(CC_Y), w = SX(CC_W), h = SY(CC_H);
    drop_shadow(x, y, w, h, 6);
    u32 bg = dark_on ? CC_BG_D : CC_BG;
    u32 card = dark_on ? CC_CARD_D : CC_CARD;
    u32 t1 = dark_on ? TXT_LT : TXT_DK;
    u32 t2 = dark_on ? RGB(0x9A, 0xA0, 0xA8) : TXT_GY;
    rrect(x, y, w, h, SX(16), bg);
    int cw = SX(CARD_W), ch = SY(CARD_H), gap = SX(GAP);
    int c1 = x + gap, c2 = c1 + cw + gap, c3 = c2 + cw + gap;
    int r1 = y + gap, r2 = r1 + ch + gap, r3 = r2 + ch + gap;

    /* 行1：Wi-Fi（真实状态）| 蓝牙 | 关机/重启 */
    rrect(c1, r1, cw, ch, SX(12), card);
    text_at(F_UI, c1 + SX(10), r1 + SX(14), UI_LH, "Wi-Fi", t1);
    int tgx = c1 + cw - SX(34), tgy = r1 + SX(16);
    rrect(tgx, tgy, SX(26), SX(15), SX(7), wifi_on ? GRN_ON : RGB(0xC5, 0xC9, 0xCE));
    circle_fill(wifi_on ? tgx + SX(19) : tgx + SX(7), tgy + SX(7), SX(6), ICO_WHT);
    text_at(F_SM, c1 + SX(10), r1 + SX(48), SM_LH,
            wifi_on ? (g_net_up ? "已连接" : "未连接") : "已关闭", t2);

    rrect(c2, r1, cw, ch, SX(12), card);
    text_at(F_UI, c2 + SX(10), r1 + SX(14), UI_LH, "蓝牙", t1);
    text_at(F_SM, c2 + SX(10), r1 + SX(48), SM_LH, "已连接 0 台设备", t2);

    rrect(c3, r1, cw, ch, SX(12), card);
    text_at(F_UI, c3 + SX(10), r1 + SX(14), UI_LH, "关机", t1);
    text_at(F_UI, c3 + SX(10), r1 + SX(48), UI_LH, "重启", t1);

    /* 行2：亮度 | 音量 | 注销 */
    rrect(c1, r2, cw, ch, SX(12), card);
    text_at(F_UI, c1 + SX(10), r2 + SX(14), UI_LH, "亮度", t1);
    draw_slider(c1 + SX(8), r2 + SX(58), cw - SX(16), bri_val);

    rrect(c2, r2, cw, ch, SX(12), card);
    text_at(F_UI, c2 + SX(10), r2 + SX(14), UI_LH, "音量", t1);
    draw_slider(c2 + SX(8), r2 + SX(58), cw - SX(16), vol_val);

    rrect(c3, r2, cw, ch, SX(12), card);
    text_at(F_UI, c3 + SX(10), r2 + SX(14), UI_LH, "注销", t1);

    /* 行3：深色模式宽卡 */
    rrect(c1, r3, cw * 2 + gap, ch, SX(12), card);
    text_at(F_UI, c1 + SX(10), r3 + SX(14), UI_LH, "深色模式", t1);
    text_at(F_SM, c1 + SX(10), r3 + SX(48), SM_LH,
            dark_on ? "已开启 · 再点恢复浅色" : "自动 · 日落时切换 · 明天日出时关闭", t2);
}

/* ---- 设置面板（批7）：系统信息（sys_getinfo 真数据）+ 壁纸 + 关于 ----
 * 面板居中（352 + 320/2 = 512 = REF 中线）。与 CC 同一套卡片视觉。 */
#define SET_X    352
#define SET_Y    56
#define SET_W    320
#define SET_H    356
enum { SET_NONE = 0, SET_W26, SET_WSAND };

static void draw_settings(void)
{
    int x = SX(SET_X), y = SY(SET_Y), w = SX(SET_W), h = SY(SET_H);
    drop_shadow(x, y, w, h, 6);
    u32 bg = dark_on ? CC_BG_D : CC_BG;
    u32 card = dark_on ? CC_CARD_D : CC_CARD;
    u32 t1 = dark_on ? TXT_LT : TXT_DK;
    u32 t2 = dark_on ? RGB(0x9A, 0xA0, 0xA8) : TXT_GY;
    rrect(x, y, w, h, SX(16), bg);
    text_at(F_UI, x + SX(14), y + SX(10), UI_LH, "设置", t1);

    /* 卡1：系统信息 —— 全部来自 sys_getinfo，拿不到就明说 */
    int c1y = y + SY(34);
    rrect(x + SX(10), c1y, w - SX(20), SY(122), SX(12), card);
    text_at(F_UI, x + SX(22), c1y + SX(8), UI_LH, "系统信息", t1);
    reynux_info info;
    char lbuf[96];
    if (sys_getinfo(&info) == 0) {
        info.banner[sizeof(info.banner) - 1] = 0;
        text_at(F_SM, x + SX(22), c1y + SY(38), SM_LH, info.banner, t1);
        u32 mt = (u32)(info.mem_total >> 20);
        u32 mu = (u32)((info.mem_total - info.mem_free) >> 20);
        snprintf(lbuf, sizeof(lbuf), "处理器 %d 核 · 内存 %u / %u MiB",
                 (int)info.ncpus, mu, mt);
        text_at(F_SM, x + SX(22), c1y + SY(62), SM_LH, lbuf, t2);
        u32 up = (u32)(info.uptime_ns / 1000000000ull);
        snprintf(lbuf, sizeof(lbuf), "已运行 %u 分 %u 秒", up / 60, up % 60);
        text_at(F_SM, x + SX(22), c1y + SY(86), SM_LH, lbuf, t2);
    } else {
        text_at(F_SM, x + SX(22), c1y + SY(38), SM_LH, "系统信息不可用", t2);
    }

    /* 卡2：壁纸 —— 切换只改本会话内存里的 WL 层，注销即回默认（诚实标注） */
    int c2y = y + SY(164);
    rrect(x + SX(10), c2y, w - SX(20), SY(104), SX(12), card);
    text_at(F_UI, x + SX(22), c2y + SX(8), UI_LH, "壁纸", t1);
    if (!wall_px || !wall26_px) {
        text_at(F_SM, x + SX(22), c2y + SY(40), SM_LH,
                wall_missing ? "渐变素材缺失，仅沙色可用" : "沙色素材缺失，仅渐变可用",
                t2);
    } else {
        int pw = SX(136), ph = SY(30), py = c2y + SY(38);
        for (int i = 0; i < 2; i++) {
            int pxx = i ? x + SX(166) : x + SX(20);
            int on = wall_sel == i;            /* i=0 渐变(0) i=1 沙色(1) */
            rrect(pxx, py, pw, ph, ph / 2,
                  on ? RGB(0xE2, 0xF0, 0xE4) : RGB(0xE8, 0xEA, 0xEE));
            circle_fill(pxx + SX(16), py + ph / 2, SX(4),
                        on ? GRN_ON : RGB(0xB4, 0xBA, 0xC0));
            text_at(F_SM, pxx + SX(28), py + (ph - SM_LH) / 2, SM_LH,
                    i ? "沙色" : "粉蓝渐变", on ? t1 : t2);
        }
    }
    text_at(F_SM, x + SX(22), c2y + SY(78), SM_LH,
            "仅本会话内有效 · 注销后恢复默认", t2);

    /* 卡3：关于 */
    int c3y = y + SY(276);
    rrect(x + SX(10), c3y, w - SX(20), SY(70), SX(12), card);
    text_at(F_UI, x + SX(22), c3y + SX(8), UI_LH, "关于", t1);
    text_at(F_SM, x + SX(22), c3y + SY(34), SM_LH,
            "ReyaiOS 10plus · 26H1 视觉稿", t2);
    text_at(F_SM, x + SX(22), c3y + SY(52), SM_LH, "悬浮 Dock 与设置面板", t2);
}

/* 底部诚实提示条（无对应应用/无设备时） */
static void draw_notice(void)
{
    if (!notice[0]) return;
    int tw = text_w(F_UI, notice);
    int w = tw + SX(36), h = SY(40);
    int x = (SW - w) / 2, y = SH - h - SY(24);
    rrect(x, y, w, h, h / 2, blend(RGB(0x1A, 0x1E, 0x24), RGB(0x30, 0x36, 0x40), 0));
    text_at(F_UI, x + SX(18), y + (h - UI_LH) / 2, UI_LH, notice, RGB(0xFF, 0xFF, 0xFF));
}

/* 桌面全帧合成 */
static void compose_desk(void)
{
    clip_set(0, 0, SW - 1, SH - 1);
    memcpy(BB, WL, (usize)SW * (usize)SH * 4);
    int tb = SY(REF_TB);
    draw_logo(SX(24), tb / 2, SX(14));     /* 徽标悬浮（26H1 无全宽顶栏） */
    draw_dock();
    draw_retbtn(tb);
    if (cc_open) draw_cc();
    if (set_open) draw_settings();
    if (dr_open) draw_drawer();
    draw_notice();
}

/* ============================================================ 交互 */
static void desk_damage(void)
{
    damage(0, 0, SW - 1, SH - 1);
}

/* hit：视觉稿坐标系的判定全部换算到屏幕坐标 */
static int hit_logo(int mx, int my)
{
    int tb = SY(REF_TB);
    int cx = SX(24), cy = tb / 2, r = SX(20);
    int dx = mx - cx, dy = my - cy;
    return dx * dx + dy * dy <= r * r;
}

static int hit_dock(int mx, int my)
{
    int y = SY(DOCK_Y), h = SY(DOCK_H);
    if (my < y - 3 || my >= y + h + 3) return -1;
    for (int i = 0; i < 3; i++) {
        int dx = mx - SX(dock_icx[i]);
        int hw = SX(i == 2 ? 16 : 13);     /* 狐狸图标大，命中区宽一点 */
        if (dx >= -hw && dx < hw) return i;
    }
    return -1;
}

/* 整条霜条带（含图标间隙）：批10e 下拉抽屉的手势区 */
static int hit_dock_band(int mx, int my)
{
    int x = SX(DOCK_X), y = SY(DOCK_Y), w = SX(DOCK_W), h = SY(DOCK_H);
    return mx >= x && mx < x + w && my >= y - 3 && my < y + h + 3;
}

static int hit_retbtn(int mx, int my)
{
    int tb = SY(REF_TB);
    int s = SX(28);
    int bx = SW - s - SX(12);
    return mx >= bx - 4 && mx < SW && my >= 0 && my < tb;
}

static int hit_cc(int mx, int my)
{
    int x = SX(CC_X), y = SY(CC_Y), w = SX(CC_W), h = SY(CC_H);
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

/* CC 内部命中：返回动作码 */
enum { CC_NONE = 0, CC_WIFI, CC_BT, CC_SHUT, CC_REBOOT, CC_BRI, CC_VOL, CC_LOGOUT, CC_DARK };
static int cc_hit(int mx, int my, int *sx, int *sw)
{
    int x = SX(CC_X), y = SY(CC_Y);
    int cw = SX(CARD_W), ch = SY(CARD_H), gap = SX(GAP);
    int c1 = x + gap, c2 = c1 + cw + gap, c3 = c2 + cw + gap;
    int r1 = y + gap, r2 = r1 + ch + gap, r3 = r2 + ch + gap;
    *sx = 0; *sw = 0;
    if (my >= r1 && my < r1 + ch) {
        if (mx >= c1 && mx < c1 + cw) {
            /* Wi-Fi 卡：右上开关区才算 toggle，其余也算（整卡可点） */
            return CC_WIFI;
        }
        if (mx >= c2 && mx < c2 + cw) return CC_BT;
        if (mx >= c3 && mx < c3 + cw) return (my - r1) < ch / 2 ? CC_SHUT : CC_REBOOT;
    } else if (my >= r2 && my < r2 + ch) {
        if (mx >= c1 && mx < c1 + cw) { *sx = c1 + SX(8); *sw = cw - SX(16); return CC_BRI; }
        if (mx >= c2 && mx < c2 + cw) { *sx = c2 + SX(8); *sw = cw - SX(16); return CC_VOL; }
        if (mx >= c3 && mx < c3 + cw) return CC_LOGOUT;
    } else if (my >= r3 && my < r3 + ch) {
        if (mx >= c1 && mx < c1 + cw * 2 + gap) return CC_DARK;
    }
    return CC_NONE;
}

/* 设置面板命中：面板内 → 1；动作码按壁纸胶囊行 */
static int hit_set(int mx, int my)
{
    int x = SX(SET_X), y = SY(SET_Y), w = SX(SET_W), h = SY(SET_H);
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static int set_hit_action(int mx, int my)
{
    int pw = SX(136), ph = SY(30);
    int p1x = SX(SET_X) + SX(20), p2x = SX(SET_X) + SX(166);
    int py = SY(SET_Y) + SY(164) + SY(38);          /* 与 draw_settings 同式 */
    if (my >= py && my < py + ph) {
        if (mx >= p1x && mx < p1x + pw) return SET_W26;
        if (mx >= p2x && mx < p2x + pw) return SET_WSAND;
    }
    return SET_NONE;
}

static void do_notice(const char *s);

static void do_notice(const char *s)
{
    snprintf(notice, sizeof(notice), "%s", s);
    notice_ttl = 3 * 60;                   /* 约 3 秒（60fps tick 估） */
    desk_damage();
}

/* ============================================================ 批10e Dock 下拉抽屉
 * 图一视觉稿：任务栏可下拉出抽屉，列出全部已安装软件 + 用户新建的文件/
 * 文件夹；图标可拖动调换位置，但排列必须整齐有序（固定 8 列网格，不自由摆放）。
 *
 * 交互全部走"指针"模型（与桌面键盘光标一致）：方向键移动指针、回车=点击。
 *   开：指针在 Dock 霜条带内按 ↓，或点击霜条空白处
 *   关：指针在面板上缘以上按 ↑ / q / 点击面板外
 *   翻页：应用区首格按 ←（上一页）/ 末格按 →（下一页）
 *   调换：M 拿起（橙框）→ 移动 → 回车与目标格对换 → 顺序落盘
 *         /disk/.drawer.conf（点名字，不进文件列表；磁盘不可用时诚实提示
 *         "排列仅本会话内有效"） */
#define DR_X     162
#define DR_Y     40
#define DR_W     700
#define DR_H     344
#define DR_COLS  8
#define DR_ROWS  4
#define DR_CELLH 44
#define DR_MAX_APPS  64
#define DR_MAX_FILES 8
#define DR_CONF  "/disk/.drawer.conf"

static char dr_apps[DR_MAX_APPS][NAME_MAX];
static int  dr_order[DR_MAX_APPS];     /* 显示位 → dr_apps 下标（调换改它） */
static int  dr_napps;
static char dr_files[DR_MAX_FILES][NAME_MAX];
static int  dr_ftype[DR_MAX_FILES];    /* VN_DIR / VN_FILE */
static int  dr_nfiles;
static int  dr_files_ok;               /* /disk 可枚举？不可用要明说 */
static int  dr_page;
static int  dr_drag;                   /* 拿起的应用（dr_apps 下标），-1=无 */

/* 抽屉几何 —— 画与命中必须同一套公式，这里收敛成函数防两处漂移 */
static int dr_grid_y(void)  { return SY(DR_Y) + SY(30); }
static int dr_cell_w(void)  { return SX(DR_W) / DR_COLS; }
static int dr_cell_h(void)  { return SY(DR_CELLH); }
static int dr_files_y(void) { return dr_grid_y() + DR_ROWS * dr_cell_h() + SY(6); }

static int dr_pages(void)
{
    int p = (dr_napps + DR_COLS * DR_ROWS - 1) / (DR_COLS * DR_ROWS);
    return p < 1 ? 1 : p;
}

static u32 dr_name_color(const char *s)
{
    static const u32 pal[8] = {
        RGB(0x5B, 0x8D, 0xE8), RGB(0x50, 0xC4, 0x8A), RGB(0xF2, 0xA5, 0x4C),
        RGB(0xE8, 0x6A, 0x6A), RGB(0x9A, 0x7B, 0xD4), RGB(0x4C, 0xB8, 0xC4),
        RGB(0xD4, 0x6C, 0x9E), RGB(0x7A, 0x8A, 0x99),
    };
    u32 h = 0;
    for (const u8 *p = (const u8 *)s; *p; p++) h = h * 31 + *p;
    return pal[h % 8];
}

/* 应用列表：/bin 全部用户可执行，字母序。系统进程（init/desktop/shell10/
 * install）与点名字（.cu 多调用体、.cmdlist）不进抽屉 —— 桌面 shell 不该
 * 从这里再启动一个自己。生成命令（mm2cm 等）走 /bin/.cu 多调用，本就不占
 * dirent，不在列表是事实而非缺陷。 */
static void drawer_reload_apps(void)
{
    static const char *hidden[] = { "init", "desktop", "shell10", "install", 0 };
    int n = 0;
    for (u64 i = 0; i < 512 && n < DR_MAX_APPS; i++) {
        char nm[NAME_MAX]; int ty = 0;
        if (sys_readdir("/bin", i, nm, sizeof(nm), &ty) <= 0) break;
        if (nm[0] == '.' || ty != VN_FILE) continue;
        int skip = 0;
        for (int k = 0; hidden[k]; k++)
            if (strcmp(nm, hidden[k]) == 0) { skip = 1; break; }
        if (skip) continue;
        int j = n - 1;                     /* 字母序插入（大小写不敏感） */
        while (j >= 0 && strcasecmp(dr_apps[j], nm) > 0) {
            memcpy(dr_apps[j + 1], dr_apps[j], NAME_MAX);
            j--;
        }
        strlcpy(dr_apps[j + 1], nm, NAME_MAX);
        n++;
    }
    dr_napps = n;
    for (int i = 0; i < n; i++) dr_order[i] = i;
}

/* 恢复上次保存的排列：conf 每行一个名字；未知名跳过，缺的按字母序补尾 */
static void drawer_load_order(void)
{
    static char buf[2048];
    if (fs_read_file(DR_CONF, buf, sizeof(buf)) <= 0) return;
    int placed = 0;
    char *p = buf;
    while (*p && placed < dr_napps) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *s = p;
        usize l = strlen(s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\r' || s[l - 1] == '\t')) s[--l] = 0;
        if (*s) {
            for (int i = 0; i < dr_napps; i++) {
                if (strcmp(dr_apps[i], s) != 0) continue;
                int seen = 0;
                for (int k = 0; k < placed; k++) if (dr_order[k] == i) { seen = 1; break; }
                if (!seen) dr_order[placed++] = i;
                break;
            }
        }
        if (nl) p = nl + 1; else break;
    }
    for (int i = 0; i < dr_napps && placed < dr_napps; i++) {
        int seen = 0;
        for (int k = 0; k < placed; k++) if (dr_order[k] == i) { seen = 1; break; }
        if (!seen) dr_order[placed++] = i;
    }
}

/* /disk 用户新建的文件与文件夹：文件夹优先、各自名称序、最多 8 格。
 * 点名字是配置（.drawer.conf），不进列表。每次开抽屉重扫 —— 新建的
 * 文件立刻可见。 */
static void drawer_reload_files(void)
{
    dr_nfiles = 0;
    dr_files_ok = fs_isdir("/disk");
    if (!dr_files_ok) return;
    for (int pass = 0; pass < 2; pass++) {          /* pass0 文件夹 pass1 文件 */
        for (u64 i = 0; i < 256 && dr_nfiles < DR_MAX_FILES; i++) {
            char nm[NAME_MAX]; int ty = 0;
            if (sys_readdir("/disk", i, nm, sizeof(nm), &ty) <= 0) break;
            if (nm[0] == '.') continue;
            if ((pass == 0) != (ty == VN_DIR)) continue;
            int j = dr_nfiles - 1;
            while (j >= 0 && strcasecmp(dr_files[j], nm) > 0) {
                memcpy(dr_files[j + 1], dr_files[j], NAME_MAX);
                dr_ftype[j + 1] = dr_ftype[j];
                j--;
            }
            strlcpy(dr_files[j + 1], nm, NAME_MAX);
            dr_ftype[j + 1] = ty;
            dr_nfiles++;
        }
    }
}

static void drawer_save_order(void)
{
    if (!dr_files_ok) {
        do_notice("磁盘不可用，排列仅本会话内有效");
        return;
    }
    static char buf[DR_MAX_APPS * (NAME_MAX + 1)];
    int n = 0;
    for (int i = 0; i < dr_napps; i++) {
        const char *nm = dr_apps[dr_order[i]];
        usize l = strlen(nm);
        if (n + (int)l + 2 > (int)sizeof(buf)) break;
        memcpy(buf + n, nm, l); n += (int)l;
        buf[n++] = '\n';
    }
    if (fs_write_file(DR_CONF, buf, (usize)n) == 0) do_notice("排列已保存");
    else do_notice("排列保存失败");
}

/* 启动一个 /bin 应用：把屏幕交还给文本 console → fork/exec → 前台 →
 * 等退出 → 收回屏幕。takeover 期间子进程的输出才能真实到达文本终端
 * （console_suspend_fb 只丢 fb 渲染，文本 cells 与串口正常）—— 不交还
 * 屏幕 = "点了没反应"的假装成功。 */
static void launch_app(const char *name)
{
    char path[NAME_MAX + 8];
    snprintf(path, sizeof(path), "/bin/%s", name);
    dr_open = 0;
    sys_fb_console(0);
    long pid = sys_fork();
    if (pid == 0) {
        char *argv[2];
        argv[0] = (char *)name;
        argv[1] = 0;
        sys_exec(path, argv);
        sys_exit(127);                     /* exec 失败也要死得明白 */
    }
    if (pid > 0) {
        sys_foreground((u32)pid);
        u32 w = 0; int stc = 0;
        sys_wait(&w, &stc);
        sys_foreground(0);
    }
    sys_fb_console(1);
    desk_damage();                         /* 全屏重绘（旧内容已被应用写过） */
}

static void dr_cell(int cx, int cyy, int cw, int ch,
                    const char *nm, int kind, u32 tcol, u32 card)
{   /* kind: -1=应用（按名字染色） 0=文件 1=文件夹 */
    int hovered = g_mx >= cx && g_mx < cx + cw && g_my >= cyy && g_my < cyy + ch;
    if (hovered) rrect(cx + SX(3), cyy + SY(2), cw - SX(6), ch - SY(4), SX(8), card);
    int isz = SY(26);
    int ix = cx + (cw - isz) / 2, iy = cyy + SY(3);
    u32 col = kind < 0 ? dr_name_color(nm)
                       : (kind == 1 ? RGB(0xF0, 0xB4, 0x3C) : RGB(0x9A, 0xA2, 0xAA));
    rrect(ix, iy, isz, isz, SX(6), col);
    char ltr[2];
    ltr[0] = (nm[0] >= 'a' && nm[0] <= 'z') ? (char)(nm[0] - 32) : nm[0];
    if (!ltr[0]) ltr[0] = '?';
    ltr[1] = 0;
    int lw = text_w(F_SM, ltr);
    text_at(F_SM, ix + (isz - lw) / 2, iy + (isz - SM_LH) / 2, SM_LH, ltr, ICO_WHT);
    /* 名字裁进格子（名字超宽不糊到邻格），离开时精确恢复外层 clip */
    int kx0 = cx0, kx1 = cx1, ky0 = cy0, ky1 = cy1;
    clip_set(cx + 2, cyy + SY(31), cx + cw - 3, cyy + ch - 2);
    int nw = text_w(F_SM, nm);
    text_at(F_SM, cx + (nw < cw - 4 ? (cw - nw) / 2 : 2), cyy + SY(31), SM_LH, nm, tcol);
    cx0 = kx0; cx1 = kx1; cy0 = ky0; cy1 = ky1;
}

static void draw_drawer(void)
{
    int x = SX(DR_X), y = SY(DR_Y), w = SX(DR_W), h = SY(DR_H);
    drop_shadow(x, y, w, h, 6);
    u32 bg = dark_on ? CC_BG_D : CC_BG;
    u32 card = dark_on ? CC_CARD_D : CC_CARD;
    u32 t1 = dark_on ? TXT_LT : TXT_DK;
    u32 t2 = dark_on ? RGB(0x9A, 0xA0, 0xA8) : TXT_GY;
    rrect(x, y, w, h, SX(16), bg);

    if (dr_page >= dr_pages()) dr_page = dr_pages() - 1;
    int cw = dr_cell_w(), ch = dr_cell_h();
    int gy = dr_grid_y();

    char pg[16];
    snprintf(pg, sizeof(pg), "%d/%d", dr_page + 1, dr_pages());
    text_at(F_UI, x + SX(16), y + SY(8), UI_LH, "应用程序", t1);
    text_at(F_SM, x + w - SX(16) - text_w(F_SM, pg), y + SY(12), SM_LH, pg, t2);

    int base = dr_page * DR_COLS * DR_ROWS;
    for (int r = 0; r < DR_ROWS; r++)
        for (int c = 0; c < DR_COLS; c++) {
            int pos = base + r * DR_COLS + c;
            if (pos >= dr_napps) break;
            int cx = x + c * cw, cyy = gy + r * ch;
            int idx = dr_order[pos];
            dr_cell(cx, cyy, cw, ch, dr_apps[idx], -1, t1, card);
            if (dr_drag == idx)          /* 拿起：橙框 */
                frame(cx + SX(3), cyy + SY(2), cw - SX(6), ch - SY(4),
                      RGB(0xE8, 0x8A, 0x2E));
        }

    int fy = dr_files_y();
    hline(x + SX(16), fy, w - SX(32),
          dark_on ? RGB(0x4A, 0x4E, 0x54) : RGB(0xD8, 0xDC, 0xE0));
    text_at(F_UI, x + SX(16), fy + SY(6), UI_LH, "我的文件", t1);
    if (!dr_files_ok)
        text_at(F_SM, x + SX(100), fy + SY(9), SM_LH, "磁盘不可用", t2);
    else if (dr_nfiles == 0)
        text_at(F_SM, x + SX(100), fy + SY(9), SM_LH, "（空）", t2);
    int fgy = fy + SY(30);
    for (int c = 0; c < dr_nfiles; c++)
        dr_cell(x + c * cw, fgy, cw, ch, dr_files[c], dr_ftype[c] == VN_DIR, t1, card);

    text_at(F_SM, x + SX(16), y + h - SY(24), SM_LH,
            "方向键选 · 回车打开 · M 拖动调换 · Q 关闭", t2);
}

static int hit_drawer(int mx, int my)
{
    int x = SX(DR_X), y = SY(DR_Y), w = SX(DR_W), h = SY(DR_H);
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static int dr_app_at(int mx, int my)
{   /* 返回指针下的应用显示位，不在应用区返回 -1 */
    int c = (mx - SX(DR_X)) / dr_cell_w();
    int r = (my - dr_grid_y()) / dr_cell_h();
    if (c < 0 || c >= DR_COLS || r < 0 || r >= DR_ROWS) return -1;
    int pos = dr_page * DR_COLS * DR_ROWS + r * DR_COLS + c;
    return pos < dr_napps ? pos : -1;
}

static int dr_file_at(int mx, int my)
{
    int c = (mx - SX(DR_X)) / dr_cell_w();
    if (c < 0 || c >= dr_nfiles) return -1;
    int fgy = dr_files_y() + SY(30);
    if (my < fgy || my >= fgy + dr_cell_h()) return -1;
    return c;
}

static void drawer_click(void)
{
    int ap = dr_app_at(g_mx, g_my);
    if (dr_drag >= 0) {                    /* 拖动中：落在应用格 = 对换，别处 = 放回 */
        if (ap >= 0 && dr_order[ap] != dr_drag) {
            int tp = -1;
            for (int i = 0; i < dr_napps; i++)
                if (dr_order[i] == dr_drag) { tp = i; break; }
            dr_order[tp] = dr_order[ap];
            dr_order[ap] = dr_drag;
            drawer_save_order();
        }
        dr_drag = -1;
        return;
    }
    if (ap >= 0) { launch_app(dr_apps[dr_order[ap]]); return; }
    int fi = dr_file_at(g_mx, g_my);
    if (fi >= 0)
        do_notice(dr_ftype[fi] == VN_DIR ? "目录请用 ls 查看"
                                         : "文本编辑已移除，用 cat 查看");
}

static void icon_open(int i)
{
    switch (i) {
    case 0:                                    /* 齿轮：设置面板（批7 交付） */
        cc_open = 0;
        set_open = 1;
        desk_damage();
        break;
    case 1:                                    /* 渐变缩略：壁纸快捷切换 */
        if (wall_px && wall26_px) {
            wall_sel = !wall_sel;
            wall_apply();
            do_notice(wall_sel ? "壁纸已切换：沙色（仅本会话内有效）"
                               : "壁纸已切换：粉蓝渐变（仅本会话内有效）");
        } else {
            do_notice("另一张壁纸素材缺失，无法切换");
        }
        break;
    case 2: do_notice("Reyai 浏览器自研中（HTTP → TLS 1.3 → HTML5）"); break;
    }
}

/* ============================================================ 锁屏认证 */
static void unlock_to_desk(void)
{
    st = ST_DESK;
    memcpy(BB, WL, (usize)SW * (usize)SH * 4);
    compose_desk();
    draw_pointer(g_mx, g_my);
    blit_full();
    prev_px_ = g_mx; prev_py_ = g_my;
}

/* 锁屏键盘输入：字符进 PIN（遮蔽显示）、退格删除、回车提交 acct_auth。
 * 方向键等 ANSI 转义序列在这里被吞掉（锁屏没有键盘光标）。
 * 认证失败 N 次锁 M 秒：锁定期间所有输入（含回车）一律忽略。 */
static void lock_key(int c)
{
    static int lk_esc;                     /* 转义序列状态（独立于桌面光标机） */
    long now = sys_rtc();
    if (lock_until > now) return;

    if (lk_esc == 1) { lk_esc = (c == '[') ? 2 : 0; return; }
    if (lk_esc == 2) { lk_esc = 0; return; }
    if (c == 0x1B) { lk_esc = 1; return; }

    if (c == '\r' || c == '\n') {
        if (!pin_len) return;
        if (acct_auth(LOCK_USER, pin_buf) == 0) {
            pin_len = 0; pin_buf[0] = 0;
            pin_fails = 0; lock_msg[0] = 0;
            unlock_to_desk();
            return;
        }
        pin_len = 0; pin_buf[0] = 0;
        pin_fails++;
        if (pin_fails >= LOCK_MAX_FAILS) {
            lock_until = now + LOCK_SECS;
            snprintf(lock_msg, sizeof(lock_msg), "连续 %d 次密码错误", pin_fails);
        } else {
            snprintf(lock_msg, sizeof(lock_msg), "密码错误，还可尝试 %d 次",
                     LOCK_MAX_FAILS - pin_fails);
        }
        lock_msg_until = now + 6;
        lock_redraw = 1;
        return;
    }
    if (c == 0x08 || c == 0x7F) {
        if (pin_len) { pin_len--; pin_buf[pin_len] = 0; lock_redraw = 1; }
        return;
    }
    if (c >= 0x20 && c <= 0x7E && pin_len < PIN_MAX) {
        pin_buf[pin_len++] = (char)c;
        pin_buf[pin_len] = 0;
        lock_redraw = 1;
    }
}

/* ============================================================ 主程序 */

int main(void)
{
    reynux_fb fb;
    if (sys_fbinfo(&fb) != 0) { printf("shell10: no framebuffer\n"); return 1; }
    printf("[shell10] fb %ldx%ld pitch=%ld\n", (long)fb.width, (long)fb.height, (long)fb.pitch);
    SW = (int)fb.width;
    SH = (int)fb.height;
    WL = malloc((usize)SW * (usize)SH * 4);
    BB = malloc((usize)SW * (usize)SH * 4);
    SC = malloc((usize)SW * (usize)SH * 4);
    if (!WL || !BB || !SC) { printf("shell10: oom\n"); return 1; }
    sys_fb_console(1);
    printf("[shell10] fb console taken over\n");
    clip_set(0, 0, SW - 1, SH - 1);
    dmg_x0 = dmg_y0 = SW; dmg_x1 = dmg_y1 = -1;

    /* 批7：双壁纸 —— 沙色（图①，锁屏固定用）+ 26H1 粉蓝渐变（桌面默认）。
     * 素材缺失诚实降级：缺渐变用沙色，全缺用蓝灰兜底。 */
    {
        int sand_ok = bmp_load("/art/wallpaper.bmp", &wall_px) == 0;
        int g26_ok = bmp_load("/art/wallpaper26.bmp", &wall26_px) == 0;
        wall_sel = g26_ok ? 0 : 1;
        wall_missing = !g26_ok;
        printf("[shell10] wallpaper sand=%d grad26=%d sel=%d\n",
               sand_ok, g26_ok, wall_sel);
        if (sand_ok || g26_ok) {
            paint_wall_src(wall_sel ? wall_px : wall26_px);   /* WL = 桌面壁纸 */
        } else {
            printf("[shell10] wallpapers missing, fallback gradient\n");
            for (int y = 0; y < SH; y++)
                for (int x = 0; x < SW; x++)
                    WL[(usize)y * (usize)SW + (usize)x] =
                        blend(RGB(0x8A, 0x9C, 0xB2), RGB(0x6E, 0x82, 0x9A), y * 255 / (SH > 1 ? SH - 1 : 1));
        }
    }
    /* 批10e：抽屉数据预载 —— /bin 应用列表（字母序）、上次保存的排列
     * （/disk/.drawer.conf）、/disk 用户新建文件。列表只在会话开始扫一次
     * （/bin 运行期不变），文件区每次开抽屉重扫。 */
    drawer_reload_apps();
    drawer_load_order();
    drawer_reload_files();
    printf("[shell10] drawer apps=%d files=%d disk_ok=%d\n",
           dr_napps, dr_nfiles, dr_files_ok);

    g_mx = SW / 2; g_my = SH / 2;

    /* 真实网络状态（诚实原则：Wi-Fi 卡片副标题显示探测结果，不装样子） */
    {
        reynux_netif ni;
        g_net_up = (sys_netif(0, &ni) == 0 && ni.configured && ni.link_up);
    }

    /* 锁屏首帧（壁纸跳过源图顶部顶栏残留） */
    clip_set(0, 0, SW - 1, SH - 1);
    lock_wall_blit(BB);
    draw_lock();
    blit_region(0, 0, SW, SH);
    printf("[shell10] lock frame drawn\n");

    int pmb = 0, last_min = -1, last_sec = -1;
    int kb_esc = 0, kb_click = 0;      /* 键盘光标：转义序列状态 / 回车=左键 */
    int klast_x = -1, klast_y = -1;    /* 内核上次上报坐标：区分"真移动"与"恒定回读" */
    for (;;) {
        /* 输入 */
        reynux_mouse m;
        if (sys_mouse(&m) == 0) {
            int nmx = (int)m.x, nmy = (int)m.y, nmb = (int)m.buttons;
            /* 内核坐标相对上次上报没变 = 没有新指针事件。不能拿它覆盖 g_mx/g_my，
             * 否则键盘光标每移一步都会被恒定的内核坐标弹回去。 */
            int pos_changed = (nmx != klast_x || nmy != klast_y);
            klast_x = nmx; klast_y = nmy;
            if ((pos_changed || nmb != g_mb) && (nmx != g_mx || nmy != g_my || nmb != g_mb)) {
                damage(prev_px_, prev_py_, prev_px_ + PTR_W, prev_py_ + PTR_H);
                if (slider && (nmb & REYNUX_MOUSE_LEFT)) {
                    int sx = 0, sw2 = 0;
                    /* 拖动中：按 x 直接换算滑块值 */
                    if (slider == 1) {
                        int c1 = SX(CC_X + GAP), cw = SX(CARD_W);
                        int v = (nmx - c1 - SX(8)) * 255 / (cw - SX(16));
                        bri_val = v < 40 ? 40 : (v > 255 ? 255 : v);
                    } else {
                        int c1 = SX(CC_X + GAP) + SX(CARD_W) + SX(GAP);
                        int cw = SX(CARD_W);
                        int v = (nmx - c1 - SX(8)) * 255 / (cw - SX(16));
                        vol_val = v < 0 ? 0 : (v > 255 ? 255 : v);
                    }
                    (void)sx; (void)sw2;
                    desk_damage();
                }
                g_mx = nmx; g_my = nmy; g_mb = nmb;
                damage(g_mx, g_my, g_mx + PTR_W, g_my + PTR_H);
            }
        }
        int c;
        while ((c = sys_kbd_poll()) >= 0) {
            if (st == ST_LOCK) { lock_key(c); continue; }   /* 锁屏：键盘只喂 PIN */

            /* 键盘光标（无鼠标回退）：方向键移动指针、回车=左键单击。
             * 方向键从键盘驱动来的是 ANSI 序列 \x1b[A/B/C/D，最小解析。
             * 与鼠标走同一组命中测试/重绘路径，行为完全一致。 */
            if (c == 0x1B) { kb_esc = 1; continue; }
            if (kb_esc == 1) { kb_esc = (c == '[') ? 2 : 0; continue; }
            if (kb_esc == 2) {
                int dx = 0, dy = 0;
                kb_esc = 0;
                if      (c == 'A') dy = -32;
                else if (c == 'B') dy =  32;
                else if (c == 'C') dx =  32;
                else if (c == 'D') dx = -32;
                else continue;
                /* 抽屉手势（批10e）：Dock 带内 ↓ 下拉开、面板上缘以上 ↑ 收起、
                 * 应用区首/末格 ←/→ 翻页；其余照常移动指针。 */
                if (!dr_open && c == 'B' && hit_dock_band(g_mx, g_my)) {
                    dr_open = 1; dr_drag = -1; dr_page = 0;
                    cc_open = 0; set_open = 0;
                    drawer_reload_files();
                    desk_damage();
                    continue;
                }
                if (dr_open && c == 'A' && g_my < SY(DR_Y)) {
                    dr_open = 0; dr_drag = -1;
                    desk_damage();
                    continue;
                }
                if (dr_open && dr_app_at(g_mx, g_my) >= 0) {
                    int col = (g_mx - SX(DR_X)) / dr_cell_w();
                    if (c == 'C' && col == DR_COLS - 1 &&
                        (dr_page + 1) * DR_COLS * DR_ROWS < dr_napps) {
                        dr_page++;
                        g_mx = SX(DR_X) + SX(4);
                        desk_damage();
                        continue;
                    }
                    if (c == 'D' && col == 0 && dr_page > 0) {
                        dr_page--;
                        g_mx = SX(DR_X) + (DR_COLS - 1) * dr_cell_w() + SX(4);
                        desk_damage();
                        continue;
                    }
                }
                damage(prev_px_, prev_py_, prev_px_ + PTR_W, prev_py_ + PTR_H);
                int nx = g_mx + dx, ny = g_my + dy;
                if (nx < 0) nx = 0;
                if (ny < 0) ny = 0;
                if (nx > SW - 1) nx = SW - 1;
                if (ny > SH - 1) ny = SH - 1;
                g_mx = nx; g_my = ny;
                damage(g_mx, g_my, g_mx + PTR_W, g_my + PTR_H);
                continue;
            }
            /* 抽屉字符键：q 关闭（顺带放下拖动）；M 拿起/放下（橙框标记） */
            if (dr_open) {
                if (c == 'q' || c == 'Q') {
                    dr_open = 0; dr_drag = -1;
                    desk_damage();
                    continue;
                }
                if ((c == 'm' || c == 'M') && dr_app_at(g_mx, g_my) >= 0) {
                    int idx = dr_order[dr_app_at(g_mx, g_my)];
                    dr_drag = (dr_drag == idx) ? -1 : idx;
                    desk_damage();
                    continue;
                }
            }
            if (c == '\r' || c == '\n') kb_click = 1;
        }

        if (st == ST_LOCK) {
            /* 锁屏：时钟按分钟刷；有错误提示/锁定倒计时时按秒刷；
             * PIN 输入变化立即刷。鼠标不解锁 —— 解锁只认口令。 */
            long now = sys_rtc();
            int mi = (int)(now % 3600 / 60);
            int need = (mi != last_min) || lock_redraw;
            lock_redraw = 0;
            if (!need && (lock_until > now || (lock_msg[0] && now < lock_msg_until))) {
                if ((int)(now % 60) != last_sec) need = 1;
            }
            if (need) {
                last_min = mi;
                last_sec = (int)(now % 60);
                clip_set(0, 0, SW - 1, SH - 1);
                lock_wall_blit(BB);
                draw_lock();
                blit_region(0, 0, SW, SH);
            }
            pmb = g_mb;                /* 按键沿被丢弃：锁屏对鼠标无反应 */
            sleep_ms(16);
            continue;
        }

        /* 桌面：按下（真实左键按下沿，或键盘回车的合成点击） */
        if (((g_mb & REYNUX_MOUSE_LEFT) && !(pmb & REYNUX_MOUSE_LEFT)) || kb_click) {
            kb_click = 0;
            if (dr_open) {                 /* 抽屉最优先：面板外点击 = 收起 */
                if (hit_drawer(g_mx, g_my)) {
                    drawer_click();
                    desk_damage();
                } else {
                    dr_open = 0; dr_drag = -1;
                    desk_damage();
                }
            } else if (set_open) {
                if (hit_set(g_mx, g_my)) {
                    int a = set_hit_action(g_mx, g_my);
                    if (a == SET_W26 && wall_sel != 0 && wall_px && wall26_px) {
                        wall_sel = 0;
                        wall_apply();
                        do_notice("壁纸已切换：粉蓝渐变（仅本会话内有效）");
                    } else if (a == SET_WSAND && wall_sel != 1 && wall_px && wall26_px) {
                        wall_sel = 1;
                        wall_apply();
                        do_notice("壁纸已切换：沙色（仅本会话内有效）");
                    }
                    desk_damage();
                } else {
                    set_open = 0;          /* 点面板外：关闭（与 CC 一致） */
                    desk_damage();
                }
            } else if (cc_open) {
                if (hit_cc(g_mx, g_my)) {
                    int sx = 0, sw2 = 0;
                    int a = cc_hit(g_mx, g_my, &sx, &sw2);
                    switch (a) {
                    case CC_WIFI: wifi_on = !wifi_on; break;
                    case CC_BT: do_notice("蓝牙设备管理在批 4 交付"); break;
                    case CC_SHUT: sys_poweroff(); break;
                    case CC_REBOOT: sys_reboot(); break;
                    case CC_LOGOUT:
                        /* 真注销（批1）：交还屏幕、退出会话，init 回到登录
                         * 提示符 —— 这是多用户的真实入口：root/user/gui 都
                         * 在那里做真实认证、进各自的会话。锁屏 PIN 只验证
                         * 本会话账号（gui），不假装能切换身份。 */
                        sys_fb_console(0);
                        sys_exit(0);
                        break;
                    case CC_DARK: dark_on = !dark_on; break;
                    case CC_BRI: case CC_VOL: slider = a == CC_BRI ? 1 : 2; break;
                    default: break;
                    }
                    if (a != CC_SHUT && a != CC_REBOOT) desk_damage();
                } else {
                    cc_open = 0;
                    desk_damage();
                }
            } else if (hit_logo(g_mx, g_my)) {
                cc_open = 1;
                desk_damage();
            } else if (hit_retbtn(g_mx, g_my)) {
                notice[0] = 0;             /* 返回桌面：收提示 + 全屏重绘 */
                desk_damage();
            } else {
                int ic = hit_dock(g_mx, g_my);
                if (ic >= 0) icon_open(ic);
                else if (hit_dock_band(g_mx, g_my)) {
                    /* 点霜条空白 = 下拉抽屉（与 ↓ 手势同一入口） */
                    dr_open = 1; dr_drag = -1; dr_page = 0;
                    cc_open = 0; set_open = 0;
                    drawer_reload_files();
                    desk_damage();
                }
            }
        }
        /* 松手结束拖动 */
        if (!(g_mb & REYNUX_MOUSE_LEFT) && (pmb & REYNUX_MOUSE_LEFT)) slider = 0;
        pmb = g_mb;

        /* 提示条倒计时 */
        if (notice[0] && notice_ttl > 0 && --notice_ttl == 0) { notice[0] = 0; desk_damage(); }

        /* 重绘 */
        if (dmg_x0 <= dmg_x1) {
            int x0 = dmg_x0, y0 = dmg_y0, x1 = dmg_x1, y1 = dmg_y1;
            dmg_x0 = dmg_y0 = SW; dmg_x1 = dmg_y1 = -1;
            clip_set(x0, y0, x1, y1);
            /* 桌面元素全部重画，靠 clip 限制写入范围 */
            compose_desk();
            draw_pointer(g_mx, g_my);
            blit_region(x0, y0, x1 - x0 + 1, y1 - y0 + 1);
            prev_px_ = g_mx; prev_py_ = g_my;
        }
        sleep_ms(8);
    }
    sys_fb_console(0);
    return 0;
}
