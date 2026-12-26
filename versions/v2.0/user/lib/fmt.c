/*
 * ReyaiOS 运行库 — printf 系列
 *
 * 支持：%% %c %s %d %i %u %x %X %o %p %ld %lu %lx %lld %llu %llx %zu
 *      以及宽度 / 左对齐(-) / 补零(0) / 字符串精度(.N)
 * 不支持浮点（内核不切 FPU 上下文，整条链路上都刻意回避 XMM）。
 */
#include "rey.h"

typedef struct {
    char *buf;
    usize cap;      /* 含结尾 NUL 的容量 */
    usize len;      /* 已"写出"的字符数（可超过 cap，用于 snprintf 返回值） */
} sink;

static void sink_ch(sink *s, char c)
{
    if (s->cap && s->len + 1 < s->cap) s->buf[s->len] = c;
    s->len++;
}

static void sink_pad(sink *s, char c, int n)
{
    for (int i = 0; i < n; i++) sink_ch(s, c);
}

static void sink_str_n(sink *s, const char *p, int n)
{
    for (int i = 0; i < n; i++) sink_ch(s, p[i]);
}

static int u_to_base(unsigned long long v, int base, int upper, char *out)
{
    static const char *lo = "0123456789abcdef";
    static const char *up = "0123456789ABCDEF";
    const char *d = upper ? up : lo;
    char tmp[70];
    int i = 0;
    if (!v) tmp[i++] = '0';
    while (v) { tmp[i++] = d[v % (unsigned)base]; v /= (unsigned)base; }
    int n = i;
    for (int j = 0; j < n; j++) out[j] = tmp[i - 1 - j];
    return n;
}

int vsnprintf(char *out, usize cap, const char *fmt, va_list ap)
{
    sink s = { out, cap, 0 };
    if (cap) out[0] = 0;

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { sink_ch(&s, *p); continue; }
        p++;
        if (*p == '%') { sink_ch(&s, '%'); continue; }

        int left = 0, zero = 0, minw = 0, prec = -1;
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else break;
        }
        while (is_digit((u8)*p)) { minw = minw * 10 + (*p - '0'); p++; }
        if (*p == '.') {
            p++;
            prec = 0;
            while (is_digit((u8)*p)) { prec = prec * 10 + (*p - '0'); p++; }
        }
        int lcount = 0;
        while (*p == 'l' || *p == 'z') { lcount++; p++; }

        char tmp[80];
        int n = 0;
        switch (*p) {
        case 'c':
            tmp[n++] = (char)va_arg(ap, int);
            break;
        case 's': {
            const char *sv = va_arg(ap, const char *);
            if (!sv) sv = "(null)";
            int sl = (int)strlen(sv);
            if (prec >= 0 && prec < sl) sl = prec;
            if (!left) sink_pad(&s, ' ', minw - sl);
            sink_str_n(&s, sv, sl);
            if (left) sink_pad(&s, ' ', minw - sl);
            continue;
        }
        case 'd': case 'i': {
            long long v = (lcount >= 2) ? va_arg(ap, long long)
                                        : (long long)va_arg(ap, int);
            unsigned long long uv = (v < 0) ? (unsigned long long)(-v) : (unsigned long long)v;
            if (v < 0) tmp[n++] = '-';
            n += u_to_base(uv, 10, 0, tmp + n);
            break;
        }
        case 'u': {
            unsigned long long v = (lcount >= 2) ? va_arg(ap, unsigned long long)
                                                 : (unsigned long long)va_arg(ap, unsigned int);
            n += u_to_base(v, 10, 0, tmp);
            break;
        }
        case 'x': case 'X': {
            unsigned long long v = (lcount >= 2) ? va_arg(ap, unsigned long long)
                                                 : (unsigned long long)va_arg(ap, unsigned int);
            n += u_to_base(v, 16, (*p == 'X'), tmp);
            break;
        }
        case 'o': {
            unsigned long long v = (lcount >= 2) ? va_arg(ap, unsigned long long)
                                                 : (unsigned long long)va_arg(ap, unsigned int);
            n += u_to_base(v, 8, 0, tmp);
            break;
        }
        case 'p': {
            void *pv = va_arg(ap, void *);
            tmp[n++] = '0'; tmp[n++] = 'x';
            n += u_to_base((unsigned long long)(uptr)pv, 16, 0, tmp + n);
            zero = 1; minw = 14;
            break;
        }
        default:
            sink_ch(&s, '%');
            if (*p) sink_ch(&s, *p);
            continue;
        }

        if (minw > n && !left) {
            char pad = zero ? '0' : ' ';
            /* 补零时符号位必须在最前 */
            if (pad == '0' && tmp[0] == '-') {
                sink_ch(&s, '-');
                sink_pad(&s, '0', minw - n);
                sink_str_n(&s, tmp + 1, n - 1);
                continue;
            }
            sink_pad(&s, pad, minw - n);
        }
        sink_str_n(&s, tmp, n);
        if (left) sink_pad(&s, ' ', minw - n);
    }

    if (s.cap) {
        usize end = (s.len < s.cap) ? s.len : s.cap - 1;
        s.buf[end] = 0;
    }
    return (int)s.len;
}

int snprintf(char *out, usize cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return r;
}

int fdprintf(int fd, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) out_n(fd, buf, (n < (int)sizeof(buf)) ? (usize)n : sizeof(buf) - 1);
    return n;
}

int fprintf(int fd, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) out_n(fd, buf, (n < (int)sizeof(buf)) ? (usize)n : sizeof(buf) - 1);
    return n;
}

int printf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) out_n(STDOUT_FILENO, buf, (n < (int)sizeof(buf)) ? (usize)n : sizeof(buf) - 1);
    return n;
}

void oom(void)
{
    out_str(STDERR_FILENO, "reyai: out of memory\n");
    sys_exit(137);
}

void *xmalloc(usize n)
{
    void *p = malloc(n);
    if (!p) oom();
    return p;
}

void die(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out_str(STDERR_FILENO, prog_name());
    out_str(STDERR_FILENO, ": ");
    out_line(STDERR_FILENO, buf);
    sys_exit(1);
}
