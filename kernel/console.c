/*
 * ReyNux Kernel — 控制台
 *
 *   串口 COM1      调试输出 / VMware 无头采集（永远启用，原样输出 UTF-8）
 *   VGA 文本       没有帧缓冲时的可视输出（0xB8000，CP437）
 *   线性帧缓冲     引导器设了图形模式时的可视输出（内核自绘，见下）
 *
 * 两个可视后端共用同一份屏幕内容（cells[]）与同一套排版/ANSI 逻辑，
 * 只在"呈现"这一层分流。详见下面的说明。
 *
 * 批8（终端应用全屏化）：fb 后端的呈现单元不再固定 8x16 像素，而是
 * 按帧缓冲分辨率算出（宽恰好 80 列、高恰好 25 行），字模最近邻放大画进
 * 格子。这样 80x25 网格（所有全屏 TUI 的书写基准）在任何分辨率下都铺满
 * 整屏，fm10/notepad/term 不用改一行就全屏化；排版与 ANSI 语义不变。
 * 格子缩放映射预编译成查找表，呈现热路径无除法。
 *
 * kprintf 格式化 + panic 也在这里 —— 它们必须能在最早期（堆都还没建好时）
 * 工作，所以整条输出链路不能依赖动态内存。
 */
#include "reynux/kernel.h"
#include "reynux/fb.h"
#include "reynux/font8x16.h"

#define VGA_TEXT_PHYS  0xB8000

/*
 * 控制台有两个后端，内容与呈现分离：
 *
 *   cells[]  屏幕内容的**唯一真相**（u16 格子：低字节字符、高字节属性）。
 *   VGA 文本 没有帧缓冲时：cells 直接镜像到 0xB8000。
 *   线性帧缓冲 引导器设了图形模式时：cells 由内核自己用字模画到显存。
 *
 * 为什么必须这样：引导器一旦设了 VBE/GOP 图形模式，**0xB8000 就不再被
 * 扫描到屏幕**（VGA 硬件已经不在文本模式了）。所以内核控制台必须自己画
 * 到帧缓冲上，否则登录界面是全黑的。但 VGA 文本这条路径不能删 —— 有些
 * 引导配置拿不到图形模式，那时它是唯一的输出。
 *
 * 有了 cells 这一层，滚动/清屏/ANSI 定位都只改一次数组，再由后端去呈现；
 * 否则每加一个后端就要把整套排版逻辑抄一遍。
 */
#define SCR_MAX_COLS 240        /* 1920/8 */
#define SCR_MAX_ROWS 72         /* 1152/16，够 1920x1080（67 行）*/

static u32 scr_rows = 25, scr_cols = 80;
static u16 cells[SCR_MAX_ROWS * SCR_MAX_COLS];

static volatile u16 *vga;       /* 仅 VGA 文本后端使用 */
static int fb_console;          /* 1 = 呈现到线性帧缓冲 */
/* 1 = 帧缓冲被用户态 GUI 占用，控制台停止写显存（内容仍记在 cells[]）。
 * 见 console_suspend_fb 的说明。 */
static int fb_suspended;
static int scr_ready;
static u32 vga_row, vga_col;
static u8  vga_attr = 0x07;
/* 上一次画了光标的格子（帧缓冲后端用它擦掉旧光标）；-1 = 当前没画。 */
static int cur_row = -1, cur_col = -1;
/* 批8：延迟换行（VT100 语义）。写满一行的最后一格时**不**立即换行，光标
 * 停在末列、置起本标志；下一个可打印字符到来时才真正换行。全屏 TUI 都会
 * 把状态栏精确填满 80 列 —— 若急切换行，末行填满即触发滚动，notepad 的
 * 标题条因此滚出屏顶（批8 冒烟实锤）。真终端（含 VGA 硬件光标行为）都
 * 是延迟换行。任何光标移动（转义序列/\n/\r/\b）都清掉本标志。 */
static int wrap_pending;

/* ---- 批8：fb 后端的呈现单元（终端应用全屏化）----
 * cell_w/cell_h 由 console_attach_fb 按帧缓冲分辨率算出：宽恰好 80 列、
 * 高恰好 25 行（1920x1080 → 24x43，1280x720 → 16x28）。屏幕小于最小格子
 * （8x16）时回落原尺寸并裁掉列/行（老行为）。字模 8x16 经最近邻采样画进
 * 格子，映射关系预编译成两张查找表，呈现热路径零除法。
 * VGA 文本后端不用这些（显存格子是硬件固定的）。 */
#define CELL_MAX 128            /* 格子尺寸上限（4K 屏也远够不到） */
static u32 cell_w = REY_TERM_W, cell_h = REY_TERM_H;
static u8 gcol_map[CELL_MAX];   /* 格子内目标列 → 字模列（0..7） */
static u8 grow_map[CELL_MAX];   /* 格子内目标行 → 字模行（0..15） */

/* VGA 16 色调色板（帧缓冲后端把 CP437 属性字节翻译成 RGB）。
 * 7 号色刻意没取原版的 0xAA —— 在现代显示器上"浅灰"太暗，正文会显得发灰；
 * 8 号色相应压暗一点，保持两者可区分。 */
static const u8 vga_pal[16][3] = {
    { 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0xAA }, { 0x00, 0xAA, 0x00 }, { 0x00, 0xAA, 0xAA },
    { 0xAA, 0x00, 0x00 }, { 0xAA, 0x00, 0xAA }, { 0xAA, 0x55, 0x00 }, { 0xC8, 0xC8, 0xC8 },
    { 0x60, 0x60, 0x60 }, { 0x55, 0x55, 0xFF }, { 0x55, 0xFF, 0x55 }, { 0x55, 0xFF, 0xFF },
    { 0xFF, 0x55, 0x55 }, { 0xFF, 0x55, 0xFF }, { 0xFF, 0xFF, 0x55 }, { 0xFF, 0xFF, 0xFF },
};

/* 取一个字节对应的 8x16 字形；没有的返回 NULL（呈现时回落成 '?'）。
 * ASCII 走主表，CP437 的高半区走框线表与符号表 —— 见 font8x16.h 的说明：
 * 图形模式下 VGA ROM 的 CP437 字库读不到了，必须自带。 */
static const u8 *term_glyph(u8 ch)
{
    if (ch >= REY_TERM_FIRST && ch <= REY_TERM_LAST)
        return rey_term_font[ch - REY_TERM_FIRST];
    if (ch >= REY_TERM_SYM_FIRST && ch <= REY_TERM_SYM_LAST)
        return rey_term_sym[ch - REY_TERM_SYM_FIRST];
    if (ch >= REY_TERM_BOX_FIRST && ch <= REY_TERM_BOX_LAST)
        return rey_term_box[ch - REY_TERM_BOX_FIRST];
    return 0;
}

/* 把一个格子呈现到屏幕（含光标绘制）。 */
static void scr_present_cell(u32 row, u32 col)
{
    if (row >= scr_rows || col >= scr_cols) return;
    u32 idx = row * scr_cols + col;
    u16 cell = cells[idx];

    if (!fb_console) { vga[idx] = cell; return; }
    /* 显存被 GUI 占用期间不写 —— 内容已经在 cells[] 里，恢复时整屏重画。 */
    if (fb_suspended) return;

    u8 ch = (u8)(cell & 0xFF), at = (u8)(cell >> 8);
    const u8 *g = term_glyph(ch);
    if (!g) g = term_glyph('?');
    u32 fg = fb_rgb(vga_pal[at & 0x0F][0], vga_pal[at & 0x0F][1], vga_pal[at & 0x0F][2]);
    u32 bg = fb_rgb(vga_pal[(at >> 4) & 0x0F][0], vga_pal[(at >> 4) & 0x0F][1],
                    vga_pal[(at >> 4) & 0x0F][2]);
    /* 批8：字模按查找表最近邻放大到整个格子（cell_w x cell_h）。
     * line 是单行缓冲（CELL_MAX*4B = 512B 上限），随行复用。 */
    int x = (int)col * (int)cell_w, y = (int)row * (int)cell_h;
    for (u32 dy = 0; dy < cell_h; dy++) {
        u8 bits = g[grow_map[dy]];
        u32 line[CELL_MAX];
        for (u32 dx = 0; dx < cell_w; dx++)
            line[dx] = (bits & (0x80 >> gcol_map[dx])) ? fg : bg;
        fb_blit(x, y + (int)dy, line, (int)cell_w);
    }
    /* 当前光标格：底部一条实心横条 —— 与 VGA 文本模式的光标形状一致。 */
    if ((int)row == cur_row && (int)col == cur_col)
        fb_fill(x, y + (int)cell_h - 2, cell_w, 2, fg);
}

static void scr_present_all(void)
{
    if (!fb_console) {
        for (u32 i = 0; i < scr_rows * scr_cols; i++) vga[i] = cells[i];
        return;
    }
    if (fb_suspended) return;
    for (u32 r = 0; r < scr_rows; r++)
        for (u32 c = 0; c < scr_cols; c++) scr_present_cell(r, c);
}

/* 把光标移到 (row,col) 并同步显示。 */
static void scr_cursor_sync(u32 row, u32 col)
{
    if (fb_console) {
        if (cur_row >= 0) scr_present_cell((u32)cur_row, (u32)cur_col);  /* 擦旧 */
        cur_row = (int)row;
        cur_col = (int)col;
        scr_present_cell(row, col);                                      /* 画新 */
        return;
    }
    u16 pos = (u16)(row * scr_cols + col);
    outb(0x3D4, 0x0F); outb(0x3D5, (u8)(pos & 0xFF));
    outb(0x3D4, 0x0E); outb(0x3D5, (u8)(pos >> 8));
}

/* 调试日志级别开关。
 *
 * 语义：klog(level, ...) 只在 level <= reynux_loglevel 时输出。
 *   7 = 全部输出（开发）；0 = 只留最关键的。
 * 默认值取 4：内核的 [xxx] 前缀诊断属于 level 7 的范畴，默认不打，
 * 这样**用户的开机第一屏是干净的**（品牌横幅 + 登录提示），
 * 而不是被几十行 [pmm]/[vmm]/[heap] 淹没 —— 用户的原话是
 * "只有一个光标在闪烁"，而刷屏同样会让提示符滚出可视区。
 * 排查时把它调到 7（或加 --verbose）就能拿回全部信息。
 *
 * 为什么不用一个编译开关直接删掉：那样排查问题时得重新编译，
 * 而"能不能随时打开日志"是定位现场问题（尤其是用户机器上）的前提。 */
int reynux_loglevel =
#ifdef REYNUX_LOGLEVEL
    REYNUX_LOGLEVEL
#else
    4
#endif
    ;

void klog(int level, const char *fmt, ...)
{
    if (level > reynux_loglevel) return;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvprintf(fmt, ap);
    __builtin_va_end(ap);
}

static void serial_init_port(u16 base)
{
    outb(base + 1, 0x00);    /* 关中断 */
    outb(base + 3, 0x80);    /* DLAB */
    outb(base + 0, 0x01);    /* 115200 */
    outb(base + 1, 0x00);
    outb(base + 3, 0x03);    /* 8N1 */
    outb(base + 2, 0xC7);
    outb(base + 4, 0x0B);
}

void serial_putc(char c)
{
    u16 base = COM1_BASE;
    if (c == '\n') {
        while (!(inb(base + 5) & 0x20)) cpu_relax();
        outb(base, '\r');
    }
    while (!(inb(base + 5) & 0x20)) cpu_relax();
    outb(base, c);
}

/*
 * 上滚一行。
 *
 * 帧缓冲后端**不能**靠"重画全部格子"来实现滚动：满屏 2000 个格子、每格
 * 几十次 blit，一屏滚一次就是几万次调用，开机刷几十行日志能卡出
 * 肉眼可见的停顿。改成像素层整块 memmove（内容区一次搬完）再补画最后一行
 * —— 代价降一个数量级。
 */
static void scr_scroll(void)
{
    for (u32 i = 0; i < (scr_rows - 1) * scr_cols; i++)
        cells[i] = cells[i + scr_cols];
    for (u32 i = (scr_rows - 1) * scr_cols; i < scr_rows * scr_cols; i++)
        cells[i] = (u16)vga_attr << 8 | ' ';

    if (fb_console) {
        /* 挂起期间只搬 cells：像素层的整块 memmove 会直接改写桌面画面。 */
        if (fb_suspended) { if (vga_row > 0) vga_row--; return; }
        u8 *base = (u8 *)fb_virt();
        /* 批8：只搬 25 行内容区（fb_height 可能比 cell_h*25 多出几个像素的
         * 底边留白，整块搬会把留白外的旧像素卷进来）。随后补画底行与留白。 */
        memmove(base, base + (u64)cell_h * fb_pitch(),
                (u64)(scr_rows - 1) * cell_h * fb_pitch());
        for (u32 c = 0; c < scr_cols; c++) scr_present_cell(scr_rows - 1, c);
        u32 band = fb_height() - scr_rows * cell_h;
        if (band)
            fb_fill(0, (int)(scr_rows * cell_h), (int)fb_width(), (int)band,
                    fb_rgb(vga_pal[0][0], vga_pal[0][1], vga_pal[0][2]));
        /* 光标位随之失效：它的像素已经被搬走了一行，缓存的坐标不再对应。 */
        cur_row = -1;
    } else {
        for (u32 i = 0; i < scr_rows * scr_cols; i++) vga[i] = cells[i];
    }
    if (vga_row > 0) vga_row--;
}

static void scr_putc(char c)
{
    if (c == '\n') { wrap_pending = 0; vga_col = 0; vga_row++; }
    else if (c == '\r') { wrap_pending = 0; vga_col = 0; }
    else if (c == '\t') {
        wrap_pending = 0;
        vga_col = (vga_col + 8) & ~7u;
        if (vga_col >= scr_cols) vga_col = scr_cols - 1;   /* 制表不换行，止于末列 */
    }
    else if (c == '\b') {
        wrap_pending = 0;
        if (vga_col) {
            vga_col--;
            u32 i = vga_row * scr_cols + vga_col;
            cells[i] = (u16)vga_attr << 8 | ' ';
            scr_present_cell(vga_row, vga_col);
        }
    }
    else if (c == '\a') { /* 响铃：静默忽略 */ }
    else {
        /* 延迟换行：上一次写满末列，本字符才是真正触发换行的那个。 */
        if (wrap_pending) { wrap_pending = 0; vga_col = 0; vga_row++; }
        /* 延迟换行可能把 vga_row 推到 scr_rows：必须先滚动再写，否则
         * cells[vga_row*scr_cols + vga_col] 越过数组尾（末行写满整行
         * 后再来一个可打印字符时必现）。末尾那次滚动仍覆盖 '\n' 分支。 */
        while (vga_row >= scr_rows) scr_scroll();
        u32 i = vga_row * scr_cols + vga_col;
        cells[i] = ((u16)vga_attr << 8) | (u8)c;
        scr_present_cell(vga_row, vga_col);
        if (++vga_col >= scr_cols) { vga_col = scr_cols - 1; wrap_pending = 1; }
    }
    while (vga_row >= scr_rows) scr_scroll();
    scr_cursor_sync(vga_row, vga_col);
}

/*
 * UTF-8 → CP437 转码层。
 *
 * 背景（用户实测反馈："你没有标识这个是 ReyaiOS 8.1"）：
 *   VGA 文本模式是 **CP437** 字符集，一个字节 = 一个字形。而系统里所有
 *   面向屏幕的文案是 UTF-8：一个中文占 3 字节，每个字节都 ≥ 0x80。
 *   原实现把这些字节**逐个**写进显存，于是
 *       "(c) ReyaiOS Project — 保留所有权利"
 *   在屏幕上变成
 *       "(c) ReyaiOS Project ... .................."
 *   —— 品牌标识被自己打成了噪声。这不是"字体缺失"那么轻的问题：
 *   屏幕上出现的字形和想表达的内容之间没有任何对应关系。
 *
 * 处理策略（按优先级）：
 *   1. ASCII(<0x80) 直通 —— 绝大多数输出走这一条，零开销。
 *   2. 多字节序列整体识别出来，做一个**有意义的转换**而非逐字节直写：
 *      - 破折号/引号/省略号这类标点 → 对应的 ASCII 近似
 *      - 其它非 ASCII（主要是中文）→ '?'，并且**一个字符只消耗一个位**，
 *        这样"字符数"与"占位宽度"保持 1:1，排版不会因中英文混排而错乱。
 *   3. 不完整/非法序列不吞字节：退化成 '?'，避免把后续 ASCII 也一起吃掉。
 *
 * 为什么不做真正的汉字点阵：内核要为此内嵌至少几 MB 字库，而这是个
 * **命令行**系统，屏幕文案应该是 ASCII。真正的修法是让 /etc/issue 之类的
 * 内容本身用 ASCII（用户态已经这么改了）—— 这一层只是兜底，保证
 * 万一有中文漏出来时，屏幕上是干净的 '?' 而不是一串乱码图元。
 */
static u32 utf8_pending;      /* 已累积的续字节数 */
static u32 utf8_cp;           /* 累积中的码点 */

/*
 * 码点 → CP437 字节（字形直通表）。
 *
 * 上面那条"非 ASCII 一律降级成 '?'"的兜底规则，对**汉字**是对的（字库
 * 里根本没有），但对**制表符和点阵块**是错的：VGA ROM 的 CP437 字库里
 * 0xB0–0xDF 这一片本来就是框线（─│┌┐…╔╗║）、块元素（█▀▄▌▐）和阴影
 * （░▒▓），glyph 一直在，只是它们是"非 ASCII 的字节"，写 UTF-8 时会被
 * 上面那层吃掉 —— 结果一个用线条画出来的全屏界面在屏幕上只剩一片 '?'。
 *
 * 所以这里补一张直通表：**字形存在就发那个字节**，不存在的继续 '?'。
 * 判定依据只有一条 —— "这个码点在 CP437 里有对应字形吗"，与语义无关。
 *
 * 有意**不收**的几个 CP437 位置（0x07 •、0x08 ◘、0x09 ○、0x0A ◙、
 * 0x0D ♪）：它们在 vga_putc 里被当成响铃/退格/制表/换行/回车处理，
 * 映过去会变成一个控制动作而不是字形。同理 0x1B(←) 在 console_putc
 * 里是转义前缀，也不能用 —— 用户态要箭头就用 ▲ ▼ ► ◄ ↑ ↓ →。
 *
 * 命中率靠线性扫描：这个函数只在遇到非 ASCII 字节时被调用，而屏幕文案
 * 主体是 ASCII，几十项的表扫描开销可以忽略。
 */
static const struct { u16 cp; u8 b; } cp437_glyphs[] = {
    /* --- 制表符号：单线 --- */
    { 0x2500, 0xC4 }, { 0x2502, 0xB3 }, { 0x250C, 0xDA }, { 0x2510, 0xBF },
    { 0x2514, 0xC0 }, { 0x2518, 0xD9 }, { 0x251C, 0xC3 }, { 0x2524, 0xB4 },
    { 0x252C, 0xC2 }, { 0x2534, 0xC1 }, { 0x253C, 0xC5 },
    /* --- 制表符号：双线 --- */
    { 0x2550, 0xCD }, { 0x2551, 0xBA }, { 0x2554, 0xC9 }, { 0x2557, 0xBB },
    { 0x255A, 0xC8 }, { 0x255D, 0xBC }, { 0x2560, 0xCC }, { 0x2563, 0xB9 },
    { 0x2566, 0xCB }, { 0x2569, 0xCA }, { 0x256C, 0xCE },
    { 0x255E, 0xC6 }, { 0x2561, 0xB5 }, { 0x256A, 0xC5 }, { 0x2564, 0xD1 },
    { 0x2567, 0xCF }, { 0x2552, 0xD3 }, { 0x2553, 0xD4 }, { 0x2558, 0xD5 },
    { 0x2559, 0xD6 }, { 0x255B, 0xBD }, { 0x255C, 0xBE },
    /* --- 块元素与阴影（"点阵"就是靠这几个） --- */
    { 0x2588, 0xDB }, { 0x2580, 0xDF }, { 0x2584, 0xDC }, { 0x258C, 0xDD },
    { 0x2590, 0xDE }, { 0x2591, 0xB0 }, { 0x2592, 0xB1 }, { 0x2593, 0xB2 },
    /* --- 箭头 / 几何 --- */
    { 0x25B2, 0x1E }, { 0x25BC, 0x1F }, { 0x25BA, 0x10 }, { 0x25C4, 0x11 },
    { 0x2191, 0x18 }, { 0x2193, 0x19 }, { 0x2192, 0x1A }, { 0x2190, 0x1B },
    { 0x2195, 0x12 }, { 0x221F, 0x1C }, { 0x2194, 0x1D }, { 0x25AC, 0x16 },
    { 0x25A0, 0xFE }, { 0x25CF, 0xFE },
    /* --- 常用符号 --- */
    { 0x2660, 0x06 }, { 0x2663, 0x05 }, { 0x2666, 0x04 }, { 0x2665, 0x03 },
    { 0x263A, 0x01 }, { 0x263B, 0x02 }, { 0x2642, 0x0B }, { 0x2640, 0x0C },
    { 0x266B, 0x0E }, { 0x263C, 0x0F }, { 0x2013, 0x16 }, { 0x203C, 0x13 },
    { 0x00B6, 0x14 }, { 0x00A7, 0x15 }, { 0x21A8, 0x17 }, { 0x2022, 0xF9 },
    { 0x2219, 0xFA }, { 0x00B0, 0xF8 }, { 0x00B1, 0xF1 }, { 0x00F7, 0xF6 },
    { 0x2248, 0xF7 }, { 0x221A, 0xFB }, { 0x2261, 0xF0 }, { 0x2265, 0xF2 },
    { 0x2264, 0xF3 }, { 0x221E, 0xEC }, { 0x00F8, 0xED }, { 0x2208, 0xEE },
    { 0x2229, 0xEF }, { 0x03C0, 0xE3 }, { 0x03A3, 0xE4 }, { 0x03C3, 0xE5 },
    { 0x00B5, 0xE6 }, { 0x03C4, 0xE7 }, { 0x03A6, 0xE8 }, { 0x0398, 0xE9 },
    { 0x03A9, 0xEA }, { 0x03B4, 0xEB }, { 0x03B1, 0xE0 }, { 0x00DF, 0xE1 },
    { 0x0393, 0xE2 }, { 0x00B2, 0xFD }, { 0x207F, 0xFC }, { 0x2310, 0xA9 },
    { 0x00AC, 0xAA }, { 0x00BD, 0xAB }, { 0x00BC, 0xAC }, { 0x00BF, 0xA8 },
    { 0x00AA, 0xA6 }, { 0x00BA, 0xA7 }, { 0x00F1, 0xA4 }, { 0x00D1, 0xA5 },
    { 0x00A1, 0xAD }, { 0x00AB, 0xAE }, { 0x00BB, 0xAF }, { 0x2320, 0xF4 },
    { 0x2321, 0xF5 },
};

static u8 cp437_glyph(u32 cp)
{
    for (u32 i = 0; i < sizeof(cp437_glyphs) / sizeof(cp437_glyphs[0]); i++)
        if (cp437_glyphs[i].cp == cp) return cp437_glyphs[i].b;
    return 0;
}

/* 返回要写进显存的 ASCII 字符；0 表示这个字节被转码层消费掉了。 */
static char utf8_to_cp437(u8 b)
{
    if (utf8_pending) {
        if ((b & 0xC0) == 0x80) {              /* 合法续字节 */
            utf8_cp = (utf8_cp << 6) | (b & 0x3F);
            utf8_pending--;
            if (utf8_pending) return 0;        /* 还没收完 */
            /* 收完了：按码点挑一个 ASCII 近似 */
            switch (utf8_cp) {
            case 0x2014: case 0x2013: return '-';   /* — – em/en dash */
            case 0x2018: case 0x2019: return '\'';  /* ' ' */
            case 0x201C: case 0x201D: return '"';   /* " " */
            case 0x2026: return '.';                /* … */
            case 0x00B7: return '*';                /* · */
            case 0x3001: case 0xFF0C: return ',';   /* 、 ， */
            case 0x3002: case 0xFF0E: return '.';   /* 。 ． */
            case 0xFF1A: return ':';                /* ： */
            case 0xFF1B: return ';';                /* ； */
            case 0xFF08: return '(';                /* （ */
            case 0xFF09: return ')';                /* ） */
            case 0xFF01: return '!';                /* ！ */
            case 0xFF1F: return '?';                /* ？ */
            case 0x00A0: return ' ';                /* 不换行空格 */
            default: {
                /* 先问字形表：制表符/点阵块在 CP437 里有真字形，不该被降级。
                 * 表里没有的（汉字等）才走 '?'。 */
                u8 g = cp437_glyph(utf8_cp);
                return g ? (char)g : '?';
            }
            }
        }
        /* 非法续字节：把累积状态丢掉，让这个字节**重新按普通字节处理**，
         * 否则后面那个 ASCII 会被永久吞掉（典型的"少字符"bug）。 */
        utf8_pending = 0;
    }

    if (b < 0x80) return (char)b;

    /* 起始字节：判断这个序列有几字节。非法起始字节直接 '?'。 */
    if ((b & 0xE0) == 0xC0) utf8_pending = 1;
    else if ((b & 0xF0) == 0xE0) utf8_pending = 2;
    else if ((b & 0xF8) == 0xF0) utf8_pending = 3;
    else return '?';                            /* 0x80-0xBF 孤立续字节等 */

    utf8_cp = b & (0x3F >> utf8_pending);
    if (utf8_pending == 0) return (char)utf8_cp;
    return 0;                                    /* 等后续字节 */
}

/* ------------------------------------------------------------------------
 * 小型 ANSI 转义解析器（只作用于 VGA 文本层）
 *
 * 为什么内核里要有这个：用户态的全屏程序（文件管理器、记事本）靠
 * "定位光标 + 局部重画"工作，而这些能力用 ANSI 序列表达。串口那一侧由
 * 真正的终端解释；VGA 这一侧如果原样把 ESC 写进显存，屏幕上就是一串
 * "^[[2J" 垃圾字符，所谓"文本界面"根本立不住。
 *
 * 支持的子集（够全屏程序用，多的不猜）：
 *   CSI n;mH / f   定位        CSI nA/B/C/D  上/下/右/左
 *   CSI nJ         清屏(n=0/1/2) CSI nK      清行(n=0/1/2)
 *   CSI n m        SGR：0 复位 1 加亮 30-37/40-47 前景背景 90-97/100-107 亮色
 *   CSI s / u      保存/恢复光标
 * 其余序列一律吞掉 —— 宁可"没效果"，也绝不能把转义字符漏到屏幕上。
 * ---------------------------------------------------------------------- */
static u8  esc_state;            /* 0 普通 1 收到 ESC 2 收到 ESC[ 3 收参数 */
static int esc_p[8], esc_np, esc_cur;
static int vga_fg = 7, vga_bg = 0;
static int vga_sr, vga_sc;

static void vga_attr_sync(void)
{
    vga_attr = (u8)(((vga_bg & 7) << 4) | (vga_fg & 0x0F));
}

static void vga_fill(int row, int col0, int col1, char ch)
{
    if (row < 0 || row >= (int)scr_rows) return;
    if (col0 < 0) col0 = 0;
    if (col1 > (int)scr_cols) col1 = (int)scr_cols;
    for (int c = col0; c < col1; c++) {
        cells[(u32)row * scr_cols + (u32)c] = ((u16)vga_attr << 8) | (u8)ch;
        scr_present_cell((u32)row, (u32)c);
    }
}

static void esc_reset(void)
{
    esc_state = 0; esc_np = 0; esc_cur = 0;
    for (int i = 0; i < 8; i++) esc_p[i] = 0;
}

static int esc_arg(int i) { return (i < esc_np && esc_p[i]) ? esc_p[i] : 0; }

static void esc_execute(char final)
{
    /* 转义序列完成：本序列可能移动了光标（H/A/B/C/D/u…），延迟换行的
     * 挂起态就此作废 —— 应用画完满宽状态栏后紧跟的定位序列必须从干净
     * 状态出发，否则挂起的换行会在下一次打印时凭空滚屏。 */
    wrap_pending = 0;
    /* 收尾：把最后累积的那个参数入表。**必须夹到 8 个以内** ——
     * 后面的 'm' 会按 esc_np 遍历参数，越界写 esc_np 就会连带越界读
     * esc_p[]。参数多于 8 个的序列（SGR 常见）只认前 8 个，够用。 */
    if ((esc_cur || esc_np) && esc_np < 8) { esc_p[esc_np] = esc_cur; esc_np++; }

    switch (final) {
    case 'H': case 'f': {
        int r = esc_arg(0) ? esc_arg(0) - 1 : 0;
        int c = esc_arg(1) ? esc_arg(1) - 1 : 0;
        vga_row = (u32)CLAMP(r, 0, (int)scr_rows - 1);
        vga_col = (u32)CLAMP(c, 0, (int)scr_cols - 1);
        break;
    }
    case 'A': vga_row -= (u32)(esc_arg(0) ? esc_arg(0) : 1); if ((int)vga_row < 0) vga_row = 0; break;
    case 'B': vga_row += (u32)(esc_arg(0) ? esc_arg(0) : 1); if (vga_row >= scr_rows) vga_row = scr_rows - 1; break;
    case 'C': vga_col += (u32)(esc_arg(0) ? esc_arg(0) : 1); if (vga_col >= scr_cols) vga_col = scr_cols - 1; break;
    case 'D': vga_col -= (u32)(esc_arg(0) ? esc_arg(0) : 1); if ((int)vga_col < 0) vga_col = 0; break;
    case 'J': {
        int m = esc_arg(0);
        if (m == 2) {
            for (u32 i = 0; i < scr_rows * scr_cols; i++)
                cells[i] = (u16)vga_attr << 8 | ' ';
            vga_row = vga_col = 0;
            cur_row = -1;                 /* 整屏重画：旧光标位置已无意义 */
            scr_present_all();
        } else if (m == 1) {
            for (u32 r = 0; r < vga_row; r++) vga_fill((int)r, 0, (int)scr_cols, ' ');
            vga_fill((int)vga_row, 0, (int)vga_col + 1, ' ');
        } else {
            vga_fill((int)vga_row, (int)vga_col, (int)scr_cols, ' ');
            for (u32 r = vga_row + 1; r < scr_rows; r++) vga_fill((int)r, 0, (int)scr_cols, ' ');
        }
        break;
    }
    case 'K': {
        int m = esc_arg(0);
        if (m == 2) vga_fill((int)vga_row, 0, (int)scr_cols, ' ');
        else if (m == 1) vga_fill((int)vga_row, 0, (int)vga_col + 1, ' ');
        else vga_fill((int)vga_row, (int)vga_col, (int)scr_cols, ' ');
        break;
    }
    case 'm': {
        if (esc_np == 0) { vga_fg = 7; vga_bg = 0; vga_attr_sync(); break; }
        for (int i = 0; i < esc_np; i++) {
            int v = esc_p[i];
            if (v == 0) { vga_fg = 7; vga_bg = 0; }
            else if (v == 1) { vga_fg |= 8; }
            else if (v == 22) { vga_fg &= 7; }
            else if (v >= 30 && v <= 37) { vga_fg = (vga_fg & 8) | (v - 30); }
            else if (v == 39) { vga_fg = 7; }
            else if (v >= 40 && v <= 47) { vga_bg = v - 40; }
            else if (v == 49) { vga_bg = 0; }
            else if (v >= 90 && v <= 97) { vga_fg = 8 | (v - 90); }
            else if (v >= 100 && v <= 107) { vga_bg = v - 100; }
        }
        vga_attr_sync();
        break;
    }
    case 's': vga_sr = (int)vga_row; vga_sc = (int)vga_col; break;
    case 'u': vga_row = (u32)CLAMP(vga_sr, 0, (int)scr_rows - 1);
              vga_col = (u32)CLAMP(vga_sc, 0, (int)scr_cols - 1); break;
    default: break;
    }
    scr_cursor_sync(vga_row, vga_col);
}

/* 吃掉转义序列的后续字节。返回 1 表示"这个字节被序列消费了"。 */
static int vga_esc_byte(char c)
{
    if (esc_state == 1) {
        if (c == '[') { esc_reset(); esc_state = 2; }
        else if (c == 'c') { esc_reset(); }          /* RIS：全清 */
        else esc_reset();
        return 1;
    }
    if (esc_state == 2) {
        /* 参数累乘必须封顶：不设限时 esc_cur 会随位数无限增长，几十个
         * '9' 就能把它推成 int 溢出（未定义行为），随后 esc_p[] 里存进
         * 负参数传给光标移动/清屏。钳到 99999 —— 超大参数与钳位值在
         * 语义上等价（下游一律按屏幕尺寸再裁），序列其余部分不受影响。 */
        if (c >= '0' && c <= '9') {
            if (esc_cur < 99999)
                esc_cur = esc_cur * 10 + (c - '0');
            return 1;
        }
        if (c == ';') {
            if (esc_np < 8) { esc_p[esc_np] = esc_cur; esc_np++; }
            esc_cur = 0;
            return 1;
        }
        if (c >= 0x40 && c <= 0x7E) { esc_execute(c); esc_reset(); return 1; }
        return 1;                                     /* 中间字节：忽略 */
    }
    esc_reset();
    return 1;
}

void console_putc(char c)
{
    /* 串口侧原样出去：它由真正的终端解释，能显示 UTF-8 中文，
     * 日志里保留原文有利于排查（不要在串口这一路做任何转换）。 */
    serial_putc(c);

    if (!scr_ready) return;
    /* 转义序列优先于 UTF-8 解码：ESC(0x1B) < 0x80，两者不会混淆，
     * 但顺序上必须先判 ESC，否则 "\x1b[2J" 里的 '[' 会被当成普通字符。 */
    if (esc_state) { vga_esc_byte(c); return; }
    if (c == 0x1B) { esc_state = 1; esc_cur = 0; esc_np = 0; return; }

    /* 屏幕侧走 UTF-8 → CP437 转码（见 utf8_to_cp437 的说明）。
     * 返回 0 = 这个字节只是多字节序列的一部分，还没产出可显示字符。 */
    char out = utf8_to_cp437((u8)c);
    if (out) scr_putc(out);
}

/* ---- 输入环形缓冲 ------------------------------------------------------
 * 键盘（IRQ1）和串口（轮询）都往同一条 kbuf 里塞字节，因此共享同一个等待
 * 队列与同一套行模式逻辑，不需要第二份 read 实现。
 *
 * 这里有一个极容易踩的**丢唤醒**陷阱，原来的写法就中了：
 *
 *     for (;;) {
 *         if (kbuf_tail != kbuf_head) { ...; return c; }   // 锁外判断
 *         wq_wait(&kbd_wq);                                // 锁内入队
 *     }
 *
 * 判断与入队不在同一个临界区里：如果按键中断正好落在「判断完、还没登记到
 * 等待队列」之间，字节进了缓冲、wq_wake_one() 却看到空队列什么也不做，
 * 于是线程一直睡到**下一次按键**才醒 —— 表现为"偶尔要按两下键盘"，
 * 或者首字丢失。正确顺序是「持锁判断 → 持锁入队 → 放锁 → 睡」。
 * --------------------------------------------------------------------- */
#define KBUF_SZ 1024
static char kbuf[KBUF_SZ];
static u32 kbuf_head, kbuf_tail;
static wait_queue kbd_wq = { SPINLOCK_INIT("kbd_wq"), { NULL, NULL } };
static int kbd_wq_ready;

void console_kbd_push(char c)
{
    /* Ctrl+C 的特殊处理：它是"中断"而不是"一个字符"。
     *
     * 拦截点选在这里（而不是 keyboard.c 的 IRQ 处理里），因为这是**两条
     * 输入源唯一的汇合处** —— 键盘 IRQ1 和串口轮询都往这里塞字节。
     * 只拦键盘的话，通过串口终端（PuTTY / PC 终端 / 本项目的无头测试）
     * 敲 Ctrl+C 就完全无效，而串口恰恰是这台机器上唯一能自动化注入输入
     * 的通道。
     *
     * 语义与真实终端一致：
     *   有前台进程 → 它收到 SIGINT，字节**不进输入流**（交给内核处理）；
     *   没有前台进程（shell 自己在读）→ 照旧把 0x03 塞进输入流，
     *   由行编辑器"丢弃本行"。
     */
    if (c == 0x03 && signal_foreground_int()) return;

    /* 可能从 IRQ 上下文调用：用 irqsave 保证临界区不被同类中断打断 */
    uptr f = spin_lock_irqsave(&kbd_wq.lock);
    u32 nh = (kbuf_head + 1) % KBUF_SZ;
    int wake = 0;
    if (nh != kbuf_tail) {          /* 满则丢弃 */
        kbuf[kbuf_head] = c;
        kbuf_head = nh;
        wake = 1;
    }
    spin_unlock_irqrestore(&kbd_wq.lock, f);
    /* 放锁之后再唤醒：等待者在锁内重查条件，必然能看到刚写的字节 */
    if (wake && kbd_wq_ready) wq_wake_one(&kbd_wq);
}

/* 串口接收轮询：把 COM1 收到的字节并进 kbuf。
 * 轮询点挂在 1kHz 定时器 tick 上（见 isr_dispatch），不用 IRQ4 —— 本机
 * （VMware headless）没有键鼠注入通道，串口是唯一可用的输入源。
 *
 * **必须串行化，且临界区要同时包住「查 LSR」与「读 RBR」。**
 *
 * 为什么：tick 在**每个 CPU** 上都会触发，所以这段「查 LSR → 读 RBR」会被
 * 多个 CPU 同时执行：
 *
 *     CPU0: LSR 说有数据
 *     CPU1: LSR 说有数据        <- 看到的是同一个字节
 *     CPU0: 读 RBR → 拿到 '\n'
 *     CPU1: 读 RBR → 接收 FIFO 已空；16550 的 RBR 是**保持寄存器**，
 *                   于是又把上一次收到的那个字节返回一遍 → 凭空多一个 '\n'
 *
 * 后果不是"偶尔丢输入"，而是**确定性的重复注入**：一行输入后面会多出 1~2 个
 * 幽灵换行（4 个 CPU 里能有 2~3 个同时挤进循环，个数随 tick 相位变化）。
 * 表现在登录上就是：用户名那一行完全正常（读到 "root" 后正常结束），而
 * "Password: " 之后的第一个键正好是幽灵 '\n' —— 口令读成空串，随即
 * "Login incorrect"，剩下的输入被当成下一轮用户名。整条链路看起来像
 * "认证失败"或"键盘输入不进去"，实际是输入流被内核自己污染了。
 *
 * 只包住其中一个寄存器访问都还留着窗口 —— 竞争发生在两者之间。
 */
static spinlock serial_rx_lock = SPINLOCK_INIT("serial_rx");

static void serial_rx_poll(void)
{
    uptr f = spin_lock_irqsave(&serial_rx_lock);
    /* LSR(0x3FD) bit0 = Data Ready */
    while ((inb(COM1_BASE + 5) & 0x01) != 0)
        console_kbd_push((char)inb(COM1_BASE));
    spin_unlock_irqrestore(&serial_rx_lock, f);
}

void console_poll_serial(void) { serial_rx_poll(); }

#ifdef REYNUX_VGA_DUMP
/*
 * console_dump_vga —— 把 VGA 文本帧缓冲原样吐到串口（取证用）。
 *
 * 输出格式故意选成"机器可解析 + 人能直接看"：
 *     <<<VGA-DUMP>>>
 *      0|<第 0 行 80 列的可见字符>
 *      ...
 *     24|<第 24 行>
 *     <<<END-VGA>>>
 * 每行带行号、固定 80 列、行尾不做 rstrip（把尾随空格一起带出来，
 * 这样"右侧是否残留旧字符"这种 VGA 特有症状才看得见 —— 属性字节
 * 不擦除时，屏幕上会留着上一次的残字，而纯文本 parse 会把它吃掉）。
 *
 * 控制字符一律替换成 '.'：0xB8000 里存的是**原始字符码**，直接写进串口
 * 会让 CR/LF/ESC 把终端搅乱，反而看不出屏幕上的实际排布。
 *
 * **必须只用 serial_putc，绝不能用 kprintf/console_putc。**
 * 第一版就是图省事用 kprintf 打的，结果取证动作本身把屏幕写花了：
 * console_putc 会同时喂 VGA，于是 dump 的每一行都被画到它正在读取的那块
 * 显存上 —— 读第 8 行时屏幕已经变成 dump 自己的前 8 行，dump 出来的
 * 就是"自我覆盖后"的垃圾（实测输出里出现 `12|6|`、整行 `24|` 这类残迹）。
 * 这是一个**观测行为改变被观测对象**的经典错误：取证通道必须与被取证
 * 的通道物理隔离。
 */
void console_dump_vga(void)
{
    serial_putc('\n');
    const char *b = "<<<VGA-DUMP>>>\n";
    while (*b) serial_putc(*b++);
    for (u32 r = 0; r < scr_rows; r++) {
        /* 行号，手工十进制（这里不能用 kprintf，理由见上） */
        char num[8];
        u32 n = 0, v = r;
        if (!v) num[n++] = '0';
        while (v) { num[n++] = (char)('0' + v % 10); v /= 10; }
        while (n) serial_putc(num[--n]);
        serial_putc('|');
        for (u32 c = 0; c < scr_cols; c++) {
            /* 读 cells 而不是显存：帧缓冲模式下 0xB8000 里没有任何内容。 */
            u16 cell = cells[r * scr_cols + c];
            u8 ch = (u8)(cell & 0xFF);
            if (ch < 0x20 || ch == 0x7F || ch >= 0x80) ch = '.';
            serial_putc((char)ch);
        }
        serial_putc('\n');
    }
    const char *e = "<<<END-VGA>>>\n";
    while (*e) serial_putc(*e++);
    /* 光标现在的位置也报一下：用户说"只有一个光标在闪"时，这个坐标
     * 就是最直接的证据 —— 光标停在 (0,0) 且屏幕上没有任何提示文本，
     * 才能坐实"引导器之后什么都没跑"。 */
    const char *g = "<<<VGA-CURSOR>>> row=";
    while (*g) serial_putc(*g++);
    {
        char num[8];
        u32 n = 0, v = vga_row;
        if (!v) num[n++] = '0';
        while (v) { num[n++] = (char)('0' + v % 10); v /= 10; }
        while (n) serial_putc(num[--n]);
    }
    const char *h = " col=";
    while (*h) serial_putc(*h++);
    {
        char num[8];
        u32 n = 0, v = vga_col;
        if (!v) num[n++] = '0';
        while (v) { num[n++] = (char)('0' + v % 10); v /= 10; }
        while (n) serial_putc(num[--n]);
    }
    serial_putc('\n');
}
#endif

int console_getc(void)
{
    /* 一次性关中断取锁，之后循环里都用普通 spin_lock —— 中断在临界区外
     * 不会再打开，所以 ISR 侧的 console_kbd_push 不可能抢到同一把锁，
     * 也就没有"持锁时被中断打断 → 自己等自己"的死锁。
     * 注意 syscall 入口 FMASK 已清 IF，走到这里 IF 本来就是关的。 */
    uptr f = spin_lock_irqsave(&kbd_wq.lock);
    for (;;) {
        /* 串口输入只在中断里被搬进 kbuf，等待期间也要让 tick 有机会跑，
         * 所以这里不能忙等 —— 下面的 wq_wait_locked → schedule() 会让出
         * CPU，idle 线程打开中断后 tick 与 IRQ1 才能继续推进。 */
        if (kbuf_tail != kbuf_head) {
            char c = kbuf[kbuf_tail];
            kbuf_tail = (kbuf_tail + 1) % KBUF_SZ;
            spin_unlock_irqrestore(&kbd_wq.lock, f);
            return (u8)c;
        }
        /* 有一个"必定会杀死本进程"的信号在等 → 不睡了，立刻返回 -1。
         *
         * 为什么需要这一条：投递点只在系统调用返回用户态之前，而阻塞在
         * 读上的进程根本走不到那里 —— `cat`（没有输入时）会一直睡，Ctrl+C
         * 永远送不到它手里。这里让它醒过来，等它一路返回到 syscall 返回点时
         * 再被正常投递。
         *
         * 只认"会杀进程"的信号（默认动作 / SIGKILL），不认有用户处理函数的：
         * 本 ABI 的 read 用 0 表示 EOF、没有 EINTR 返回值，让带处理函数的
         * 程序莫名收到一次 0（EOF）比"晚一点再被打断"危险得多。 */
        if (signal_kill_pending()) {
            spin_unlock_irqrestore(&kbd_wq.lock, f);
            return -1;
        }
        wq_wait_locked(&kbd_wq);   /* 置 WAITING + 入队 + 放锁 + schedule() */
        spin_lock(&kbd_wq.lock);   /* 醒来重新取锁（IF 仍概念上为关） */
    }
}

/* 唤醒一个在等控制台输入的读者。
 * 信号（尤其 Ctrl+C）在另一个上下文里被置位时调用：读者必须有机会从
 * wq_wait 里出来，才能走到投递点。 */
void console_wake_readers(void)
{
    if (kbd_wq_ready) wq_wake_one(&kbd_wq);
}

/* 非阻塞取一字节：没有就返回 -1。
 * 给 /dev/kbd 的原始模式用 —— 方向键之类的转义序列是一次按键产生好几个
 * 字节，读取方希望"有多少拿多少"，不能每读一个字节都睡一次。 */
int console_trygetc(void)
{
    uptr f = spin_lock_irqsave(&kbd_wq.lock);
    int r = -1;
    if (kbuf_tail != kbuf_head) {
        r = (u8)kbuf[kbuf_tail];
        kbuf_tail = (kbuf_tail + 1) % KBUF_SZ;
    }
    spin_unlock_irqrestore(&kbd_wq.lock, f);
    return r;
}

void console_init(void)
{
    serial_init_port(COM1_BASE);
    vga = (volatile u16 *)PHYS_TO_VIRT(VGA_TEXT_PHYS);
    scr_cols = 80;
    scr_rows = 25;
    fb_console = 0;
    for (u32 i = 0; i < scr_rows * scr_cols; i++) {
        cells[i] = ((u16)vga_attr << 8) | ' ';
        vga[i] = cells[i];
    }
    vga_row = vga_col = 0;
    cur_row = cur_col = -1;
    wrap_pending = 0;
    scr_ready = 1;
    kbuf_head = kbuf_tail = 0;
    wq_init(&kbd_wq);
    kbd_wq_ready = 1;
}

/*
 * console_attach_fb —— 引导器设了图形模式时，把控制台切到帧缓冲后端。
 *
 * 调用时机很讲究：必须在 vmm_init() **之后**（fb_init 要 vmm_map_mmio 才能
 * 把显存映射进 HHDM，而 UEFI 的显存在 3.75GB 处、引导器的 HHDM 只铺了低
 * 1GB），又在用户态起来之前（否则登录提示会画在没人看得到的 0xB8000 上）。
 *
 * 格子尺寸（批8）：宽 = fb宽/80、高 = fb高/25 —— 80x25 网格在任何分辨率
 * 下恰好铺满整屏，全屏 TUI（fm10/notepad/term 都是按 80x25 写的）因此
 * 全屏化。屏幕小于最小格子 8x16 时回落原尺寸、裁掉列/行。
 *
 * 为什么要"重排"已有内容：切过来之前已经打了几行引导日志。裁边场景下列数
 * 会变（80 → fb宽/8），行主序数组的步长变了，整块搬运会把内容错位。
 * 逐行搬到临时缓冲再逐行放回即可；内容只有几十行，代价可忽略。
 * 常规分辨率下网格恰好还是 80x25，重排是恒等变换 —— 保留它只为裁边兜底。
 */
#define REFLOW_COLS 80
#define REFLOW_ROWS 25
static u16 reflow_tmp[REFLOW_ROWS * REFLOW_COLS];

int console_attach_fb(void)
{
    if (!scr_ready || !fb_active()) return -1;

    u32 cw = fb_width() / REFLOW_COLS;
    u32 chh = fb_height() / REFLOW_ROWS;
    if (cw > CELL_MAX) cw = CELL_MAX;
    if (chh > CELL_MAX) chh = CELL_MAX;
    if (cw < REY_TERM_W) cw = REY_TERM_W;
    if (chh < REY_TERM_H) chh = REY_TERM_H;
    cell_w = cw;
    cell_h = chh;
    for (u32 dx = 0; dx < cell_w; dx++)
        gcol_map[dx] = (u8)(dx * REY_TERM_W / cell_w);
    for (u32 dy = 0; dy < cell_h; dy++)
        grow_map[dy] = (u8)(dy * REY_TERM_H / cell_h);

    u32 ncols = fb_width() / cell_w;
    u32 nrows = fb_height() / cell_h;
    if (ncols > SCR_MAX_COLS) ncols = SCR_MAX_COLS;
    if (nrows > SCR_MAX_ROWS) nrows = SCR_MAX_ROWS;
    if (!ncols || !nrows) return -1;

    u32 oc = scr_cols, orw = scr_rows;
    if (oc > REFLOW_COLS) oc = REFLOW_COLS;
    if (orw > REFLOW_ROWS) orw = REFLOW_ROWS;
    for (u32 r = 0; r < orw; r++)
        for (u32 c = 0; c < oc; c++)
            reflow_tmp[r * oc + c] = cells[r * scr_cols + c];

    fb_console = 1;
    scr_cols = ncols;
    scr_rows = nrows;
    for (u32 i = 0; i < scr_rows * scr_cols; i++)
        cells[i] = ((u16)vga_attr << 8) | ' ';
    for (u32 r = 0; r < orw && r < scr_rows; r++)
        for (u32 c = 0; c < oc && c < scr_cols; c++)
            cells[r * scr_cols + c] = reflow_tmp[r * oc + c];

    cur_row = cur_col = -1;
    fb_clear(fb_rgb(vga_pal[0][0], vga_pal[0][1], vga_pal[0][2]));
    scr_present_all();
    if (vga_row >= scr_rows) vga_row = scr_rows - 1;
    if (vga_col >= scr_cols) vga_col = scr_cols - 1;
    wrap_pending = 0;
    scr_cursor_sync(vga_row, vga_col);
    return 0;
}

/*
 * 控制台与用户态 GUI 共用同一块显存 —— 这是本版必须显式处理的冲突。
 *
 * 引导器进入图形模式之后，内核控制台**也是**画在这块线性帧缓冲上的
 * （见 console_attach_fb）。于是当用户态的桌面程序往上贴窗口时，只要内核
 * 往控制台打一行字（登录信息、驱动日志……），那行字就会直接盖在窗口上；
 * 反过来，桌面的整屏刷新又会把那行字擦掉。两边各自都没错，合起来就是
 * "文字莫名其妙地在窗口上闪"。
 *
 * 处理方式是让控制台在桌面运行期间**挂起可视输出**：cells[] 照旧更新
 * （内容不丢，恢复时原样重画），只是不再往显存写。串口侧完全不受影响 ——
 * 诊断日志一条都不会少。
 *
 * 为什么不做成"共享显存的多路复用"（比如让桌面只占一部分屏幕）：
 * 桌子占满整个屏幕是桌面程序的语义（它就是会话本身），给它留出一块
 * "内核保留区"既没人愿意看，也让桌面布局多一个说不清的约束。
 * 「谁在用屏幕」这个开关放在控制台自己手里最简单，也最好解释。
 */
void console_suspend_fb(void)
{
    if (fb_console) fb_suspended = 1;
}

void console_resume_fb(void)
{
    if (!fb_console || !fb_suspended) return;
    fb_suspended = 0;
    fb_clear(fb_rgb(vga_pal[0][0], vga_pal[0][1], vga_pal[0][2]));
    scr_present_all();
    cur_row = -1;                       /* 旧光标像素已被整屏重画覆盖 */
    wrap_pending = 0;                   /* 挂起期间状态可能已过时，从干净态恢复 */
    scr_cursor_sync(vga_row, vga_col);
}

/* --------------------------------------------------------------- kprintf */
static void puts_n(const char *s, usize n)
{
    for (usize i = 0; i < n; i++) console_putc(s[i]);
}

static void print_unsigned(u64 v, u32 base, int upper, int minw)
{
    char buf[32];
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int i = 0;
    if (!v) buf[i++] = '0';
    while (v) { buf[i++] = dig[v % base]; v /= base; }
    while (i < minw && i < 32) buf[i++] = '0';
    while (i--) console_putc(buf[i]);
}

static void print_signed(s64 v, u32 base)
{
    if (v < 0) { console_putc('-'); print_unsigned((u64)(-v), base, 0, 0); }
    else print_unsigned((u64)v, base, 0, 0);
}

void kvprintf(const char *fmt, __builtin_va_list ap)
{
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { console_putc(*p); continue; }
        p++;
        int minw = 0, lcount = 0;
        while (*p >= '0' && *p <= '9') { minw = minw * 10 + (*p - '0'); p++; }
        while (*p == 'l') { lcount++; p++; }
        switch (*p) {
        case '%': console_putc('%'); break;
        case 'c': console_putc((char)__builtin_va_arg(ap, int)); break;
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            puts_n(s, strlen(s));
            break;
        }
        case 'd': case 'i': {
            if (lcount >= 2) print_signed(__builtin_va_arg(ap, s64), 10);
            else print_signed(__builtin_va_arg(ap, int), 10);
            break;
        }
        case 'u': {
            if (lcount >= 2) print_unsigned(__builtin_va_arg(ap, u64), 10, 0, 0);
            else print_unsigned(__builtin_va_arg(ap, u32), 10, 0, 0);
            break;
        }
        case 'x': {
            if (lcount >= 2) print_unsigned(__builtin_va_arg(ap, u64), 16, 0, minw);
            else print_unsigned(__builtin_va_arg(ap, u32), 16, 0, minw);
            break;
        }
        case 'X': {
            if (lcount >= 2) print_unsigned(__builtin_va_arg(ap, u64), 16, 1, minw);
            else print_unsigned(__builtin_va_arg(ap, u32), 16, 1, minw);
            break;
        }
        case 'p': {
            console_putc('0'); console_putc('x');
            print_unsigned((u64)__builtin_va_arg(ap, void *), 16, 0, 12);
            break;
        }
        case 'z': {
            p++;
            if (*p == 'u') print_unsigned(__builtin_va_arg(ap, u64), 10, 0, 0);
            break;
        }
        case 0: return;
        default: console_putc('%'); console_putc(*p); break;
        }
    }
}

void kprintf(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvprintf(fmt, ap);
    __builtin_va_end(ap);
}

/* ------------------------------------------------------------------ panic */
static spinlock panic_lock = SPINLOCK_INIT("panic");

void NOINLINE test_marker(void) {}

/*
 * halt_cpu —— 终止当前 CPU，并打印"谁停的"。
 *
 * 为什么要有这个函数：内核里曾经散落着多处裸的
 *     for (;;) { cli(); hlt(); }
 * 它们看起来"只是停住"，但在 VMware 里 cli+hlt 是一个被专门识别的信号：
 * 监视器会抛出 msg.monitorevent.halt，GUI 弹
 *     “此客户机系统已禁用 CPU。请关闭或重置虚拟机。”
 * 而且 vmware.log 里只有 VMAutomation_HandleCLIHLTEvent 一行，不带任何
 * 内核现场信息 —— 排查时完全看不出是哪条路径停的。所以统一走这里，
 * 至少把来源打出来。
 */
NORETURN void halt_cpu(const char *where)
{
    kprintf("\n*** CPU HALT: %s ***\n", where);
    for (;;) { __asm__ volatile("cli; hlt"); }
}

void panic(const char *fmt, ...)
{
    uptr flags = spin_lock_irqsave(&panic_lock);
    vga_attr = 0x4F;   /* 红底白字 */
    kprintf("\n\n*** REYNUX KERNEL PANIC ***\n");
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvprintf(fmt, ap);
    __builtin_va_end(ap);
    kprintf("\ncpu=%u tid=%u\n", this_cpu()->idx, current_thread() ? current_thread()->tid : 0);
    vga_attr = 0x4F;
#ifdef REYNUX_DEBUG
    __asm__ volatile("int3");
#endif
    spin_unlock_irqrestore(&panic_lock, flags);
    /* 终态：停住 CPU。
     * 这会触发 VMware 的 "此客户机系统已禁用 CPU"（monitorevent.halt）——
     * 对 panic 来说语义是对的（客户机确实挂了），但要知道它来自这里：
     * vmware.log 里只留一行 VMAutomation_HandleCLIHLTEvent，看不出是谁停的。 */
    halt_cpu("panic");
}
