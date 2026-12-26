/*
 * ReyaiOS 运行库 — 终端
 *
 * 输入有两条路，行为差别很大，必须分清楚：
 *   /dev/console  **熟模式**：内核攒到换行才给一整个行，不回显。
 *                 给 login/shell 这类"按行读"的程序用。
 *   /dev/kbd      **原始模式**：来一个字节给一个字节，不回显。
 *                 方向键由内核 PS/2 驱动翻成 ANSI 转义序列（\x1b[A …），
 *                 串口那一侧的输入本来就是这种形式，两条输入源在这里汇合。
 *
 * 所以凡是要用方向键的程序（fm / notepad / shell 的行编辑）都必须走
 * /dev/kbd —— 熟模式下方向键只会变成一串 ESC [ A 字符，而且拿不到。
 * 拿不到原始模式时统一退化成"按行输入 + 回显"，功能少但不会卡死。
 *
 * 输出侧只发标准 ANSI 转义序列；谁来解释它们由显示端决定：串口终端本来
 * 就懂，VGA 文本控制台由内核 console.c 里的一个小型转义解析器负责。
 */
#include "rey.h"

static int g_raw_fd = -1;
static u8  kb[512];
static int kb_len, kb_pos;

#ifdef TTY_TRACE
/* 诊断构建专用（REYNUX_TTY_TRACE=1 才编进来，交付镜像不含）。
 * 目的：把"某次读拿到了什么"变成可核对的字节，而不是靠屏幕上的换行数去猜。 */
static void ttrace(const char *tag, long a, const u8 *p, int n)
{
    static const char *D = "0123456789abcdef";
    char hx[3 * 24 + 1];
    int j = 0;
    if (p) {
        for (int i = 0; i < n && i < 24; i++) {
            hx[j++] = D[p[i] >> 4]; hx[j++] = D[p[i] & 15]; hx[j++] = ' ';
        }
    }
    hx[j] = 0;
    printf("[T %s a=%d %s]\n", tag, (int)a, hx);
}
#define TT(t, a, p, n) ttrace((t), (long)(a), (p), (n))
#else
#define TT(t, a, p, n) do { } while (0)
#endif

int tty_init(void)
{
    if (g_raw_fd >= 0) return 0;
    long fd = fs_open("/dev/kbd", O_RDONLY);
    g_raw_fd = (fd >= 0) ? (int)fd : -1;
    TT("init", fd, 0, 0);
    return g_raw_fd >= 0 ? 0 : -1;
}

int tty_raw_ok(void) { return g_raw_fd >= 0; }

/* 保证 kb 里还有未消费的字节；没有就阻塞读一批。
 * 返回 0 成功，-1 表示输入源断了。 */
static int kb_fill(void)
{
    if (kb_pos < kb_len) return 0;
    if (g_raw_fd < 0) return -1;
    long r = sys_read(g_raw_fd, kb, sizeof(kb));
    TT("fill", r, r > 0 ? kb : 0, (int)r);
    if (r <= 0) return -1;
    kb_len = (int)r;
    kb_pos = 0;
    return 0;
}

int tty_key(void)
{
    if (kb_fill() < 0) { TT("keyfail", 0, 0, 0); return -1000; }
    u8 c = kb[kb_pos++];
    if (c != 0x1B) { TT("key", c, 0, 0); return (int)c; }

    /* ESC 序列：ESC [ X  或  ESC O X */
    if (kb_fill() < 0) return 0x1B;
    u8 a = kb[kb_pos++];
    if (a != '[' && a != 'O') return 0x1B;
    if (kb_fill() < 0) return 0x1B;
    u8 b = kb[kb_pos++];
    switch (b) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case '3':                              /* Del = ESC [ 3 ~ */
        if (kb_fill() == 0) kb_pos++;
        return KEY_DEL;
    case '5':                              /* PgUp */
        if (kb_fill() == 0) kb_pos++;
        return KEY_PGUP;
    case '6':                              /* PgDn */
        if (kb_fill() == 0) kb_pos++;
        return KEY_PGDN;
    case '1':                              /* Home = ESC [ 1 ~ */
        if (kb_fill() == 0) kb_pos++;
        if (kb_fill() == 0) kb_pos++;
        return KEY_HOME;
    case '4':                              /* End = ESC [ 4 ~ */
        if (kb_fill() == 0) kb_pos++;
        if (kb_fill() == 0) kb_pos++;
        return KEY_END;
    default:
        return 0;                          /* 不认识的序列：丢掉 */
    }
}

/* ------------------------------------------------------------ 输出原语 */
void tty_put_str(const char *s) { out_str(STDOUT_FILENO, s); }

void tty_put_int(long v)
{
    char b[32];
    i64_to_str(v, b, sizeof(b));
    out_str(STDOUT_FILENO, b);
}

void tty_clear(void)            { tty_put_str("\x1b[2J\x1b[H"); }
void tty_goto(int row, int col) { printf("\x1b[%d;%dH", row, col); }
void tty_erase_line(void)       { tty_put_str("\x1b[2K"); }
void tty_erase_screen(void)     { tty_put_str("\x1b[2J"); }

/* --------------------------------------------------------------- 行编辑 */
#define HIST_MAX 32

static void hist_add(char **hist, int *histn, const char *line)
{
    if (!hist || !*line) return;
    if (*histn > 0 && strcmp(hist[*histn - 1], line) == 0) return;
    if (*histn == HIST_MAX) {
        free(hist[0]);
        for (int i = 1; i < HIST_MAX; i++) hist[i - 1] = hist[i];
        (*histn)--;
    }
    hist[*histn] = strdup(line);
    if (hist[*histn]) (*histn)++;
}

/* 重画当前编辑行（光标回到行首，覆盖写，再定位回光标处） */
static void redraw(const char *prompt, const char *buf, int len, int pos)
{
    out_str(STDOUT_FILENO, "\r");
    tty_put_str(prompt);
    out_n(STDOUT_FILENO, buf, (usize)len);
    tty_put_str("\x1b[K");
    if (len > pos) printf("\x1b[%dD", len - pos);
}

int line_read_hist(int fd, char *buf, usize cap, const char *prompt,
                   char **hist, int *histn)
{
    TT("LR-start", tty_raw_ok(), 0, 0);
    if (prompt) tty_put_str(prompt);

    if (tty_raw_ok()) {
        int len = 0, pos = 0;
        int hcur = histn ? *histn : 0;
        char pending[LINE_MAX];
        int have_pending = 0;

        for (;;) {
            int k = tty_key();
            if (k == -1000) { out_char(STDOUT_FILENO, '\n'); TT("LR-end", -1, 0, 0); return -1; }

            if (k == '\n' || k == '\r') {
                out_char(STDOUT_FILENO, '\n');
                buf[len] = 0;
                hist_add(hist, histn, buf);
                TT("LR-end", len, 0, 0);
                return len;
            }
            if (k == '\b' || k == 127) {
                if (pos > 0) {
                    for (int i = pos - 1; i < len - 1; i++) buf[i] = buf[i + 1];
                    len--; pos--;
                    redraw(prompt, buf, len, pos);
                }
                continue;
            }
            if (k == 3) {                     /* Ctrl+C：丢掉本行 */
                tty_put_str("^C\n");
                len = 0; pos = 0;
                if (prompt) tty_put_str(prompt);
                continue;
            }
            if (k == 4) {                     /* Ctrl+D：空行 = EOF */
                if (len == 0) { out_char(STDOUT_FILENO, '\n'); return -1; }
                continue;
            }
            if (k == 21) {                    /* Ctrl+U：清空本行 */
                len = 0; pos = 0;
                redraw(prompt, buf, len, pos);
                continue;
            }
            if (k == 12) {                    /* Ctrl+L：清屏重画 */
                tty_clear();
                redraw(prompt, buf, len, pos);
                continue;
            }
            if (k == KEY_LEFT)  { if (pos > 0) { pos--; tty_put_str("\x1b[D"); } continue; }
            if (k == KEY_RIGHT) { if (pos < len) { pos++; tty_put_str("\x1b[C"); } continue; }
            if (k == KEY_HOME)  { while (pos > 0) { pos--; tty_put_str("\x1b[D"); } continue; }
            if (k == KEY_END)   { while (pos < len) { pos++; tty_put_str("\x1b[C"); } continue; }
            if (k == KEY_DEL) {
                if (pos < len) {
                    for (int i = pos; i < len - 1; i++) buf[i] = buf[i + 1];
                    len--;
                    redraw(prompt, buf, len, pos);
                }
                continue;
            }
            if (k == KEY_UP || k == KEY_DOWN) {
                if (!hist || !histn || *histn == 0) continue;
                if (k == KEY_UP && hcur > 0) {
                    if (hcur == *histn) { strlcpy(pending, buf, sizeof(pending)); have_pending = 1; }
                    hcur--;
                    strlcpy(buf, hist[hcur], cap);
                    len = (int)strlen(buf); pos = len;
                    redraw(prompt, buf, len, pos);
                } else if (k == KEY_DOWN && hcur < *histn) {
                    hcur++;
                    if (hcur == *histn && have_pending) strlcpy(buf, pending, cap);
                    else if (hcur < *histn) strlcpy(buf, hist[hcur], cap);
                    else buf[0] = 0;
                    len = (int)strlen(buf); pos = len;
                    redraw(prompt, buf, len, pos);
                }
                continue;
            }
            if (k < 0) continue;

            /* 可打印字符：插到光标处 */
            if ((usize)len + 1 < cap) {
                for (int i = len; i > pos; i--) buf[i] = buf[i - 1];
                buf[pos] = (char)k;
                len++; pos++;
                if (pos == len) {
                    out_char(STDOUT_FILENO, (char)k);
                } else {
                    redraw(prompt, buf, len, pos);
                }
            }
        }
    }

    /* 熟模式退化：内核已经攒到换行，这里只负责回显与退格。 */
    int len = 0;
    while ((usize)len + 1 < cap) {
        char c;
        long r = sys_read(fd, &c, 1);
        if (r <= 0) { if (len == 0) { TT("LR-end-cooked", r, 0, 0); return -1; } break; }
        if (c == '\n') { out_char(STDOUT_FILENO, '\n'); break; }
        if (c == 0x04) { if (len == 0) return -1; break; }
        if (c == 0x08 || c == 127) {
            if (len > 0) { len--; tty_put_str("\b \b"); }
            continue;
        }
        if (c == 0x15) { while (len > 0) { len--; tty_put_str("\b \b"); } continue; }
        buf[len++] = c;
        out_char(STDOUT_FILENO, c);
    }
    buf[len] = 0;
    hist_add(hist, histn, buf);
    TT("LR-end-cooked", len, 0, 0);
    return len;
}

int line_read(int fd, char *buf, usize cap, const char *prompt)
{
    return line_read_hist(fd, buf, cap, prompt, NULL, NULL);
}

/* 口令输入：不回显。原始模式下自己吞掉按键；熟模式下也不回显
 * （内核本来就不回显，这里只需要别去 echo）。 */
int line_read_hidden(int fd, char *buf, usize cap, const char *prompt)
{
    TT("LH-start", tty_raw_ok(), 0, 0);
    if (prompt) tty_put_str(prompt);

    if (tty_raw_ok()) {
        int len = 0;
        for (;;) {
            int k = tty_key();
            if (k == -1000) { out_char(STDOUT_FILENO, '\n'); TT("LH-end", -1, 0, 0); return -1; }
            if (k == '\n' || k == '\r') { out_char(STDOUT_FILENO, '\n'); break; }
            if (k == 3 || k == 4) { out_str(STDOUT_FILENO, "^\n"); buf[0] = 0; TT("LH-end-cc", -1, 0, 0); return -1; }
            if (k == '\b' || k == 127) { if (len > 0) len--; continue; }
            if (k < 0) continue;
            if ((usize)len + 1 < cap) buf[len++] = (char)k;
        }
        buf[len] = 0;
        TT("LH-end", len, 0, 0);
        return len;
    }

    int len = 0;
    while ((usize)len + 1 < cap) {
        char c;
        long r = sys_read(fd, &c, 1);
        TT("LH-read1", r, (const u8 *)&c, r > 0 ? 1 : 0);
        if (r <= 0) break;
        if (c == '\n') { out_char(STDOUT_FILENO, '\n'); break; }
        buf[len++] = c;
    }
    buf[len] = 0;
    TT("LH-end-cooked", len, 0, 0);
    return len;
}

/* 纯读一行（熟模式），不编辑、不回显、不提示。给脚本/管道输入用。 */
int line_read_plain(int fd, char *buf, usize cap)
{
    int len = 0;
    while ((usize)len + 1 < cap) {
        char c;
        long r = sys_read(fd, &c, 1);
        if (r <= 0) break;
        if (c == '\n') break;
        if (c == '\r') continue;
        buf[len++] = c;
    }
    buf[len] = 0;
    return len;
}
