/*
 * ReyaiOS 运行库 — 字符串与内存
 *
 * 全部为目标平台手写（构建时带 -fno-builtin，编译器不会替我们生成任何
 * 库调用）。这里刻意不做"聪明的向量化"：ReyNux 内核里踩过的教训是
 * 16 字节结构体清零会被编译成 XMM 指令，而内核不做 FPU 上下文切换 ——
 * 用户态虽然允许用 SSE，但保持"朴素逐字节"能让反汇编和源码一一对应。
 */
#include "rey.h"

usize strlen(const char *s)
{
    const char *p = s;
    while (*p) p++;
    return (usize)(p - s);
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(u8)*a - (int)(u8)*b;
}

int strncmp(const char *a, const char *b, usize n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(u8)*a - (int)(u8)*b;
}

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int strcasecmp(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b)) { a++; b++; }
    return lower((u8)*a) - lower((u8)*b);
}

char *strcpy(char *d, const char *s)
{
    char *r = d;
    while ((*d++ = *s++)) { }
    return r;
}

usize strlcpy(char *d, const char *s, usize cap)
{
    usize i = 0;
    if (!cap) return 0;
    for (; i + 1 < cap && s[i]; i++) d[i] = s[i];
    d[i] = 0;
    while (s[i]) i++;                  /* 返回源串真实长度 */
    return i;
}

char *strncpy0(char *d, const char *s, usize cap) { strlcpy(d, s, cap); return d; }

char *strcat0(char *d, const char *s, usize cap)
{
    usize l = strlen(d);
    if (l < cap) strlcpy(d + l, s, cap - l);
    return d;
}

char *strchr(const char *s, int c)
{
    for (; *s; s++) if (*s == (char)c) return (char *)s;
    return (c == 0) ? (char *)s : NULL;
}

char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    for (; *s; s++) if (*s == (char)c) last = s;
    if (c == 0) return (char *)s;
    return (char *)last;
}

char *strstr(const char *h, const char *n)
{
    if (!*n) return (char *)h;
    for (; *h; h++) {
        const char *a = h, *b = n;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return (char *)h;
    }
    return NULL;
}

int str_has_prefix(const char *s, const char *p)
{
    while (*p) { if (*s++ != *p++) return 0; }
    return 1;
}

char *strdup(const char *s)
{
    usize n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p) return NULL;
    memcpy(p, s, n);
    return p;
}

/* ---------------------------------------------------------------- 内存 */
void *memcpy(void *d, const void *s, usize n)
{
    u8 *dd = d; const u8 *ss = s;
    for (usize i = 0; i < n; i++) dd[i] = ss[i];
    return d;
}

void *memset(void *d, int c, usize n)
{
    u8 *dd = d;
    for (usize i = 0; i < n; i++) dd[i] = (u8)c;
    return d;
}

void *memmove(void *d, const void *s, usize n)
{
    u8 *dd = d; const u8 *ss = s;
    if (dd == ss) return d;
    if (dd < ss || dd >= ss + n) {
        for (usize i = 0; i < n; i++) dd[i] = ss[i];
    } else {
        for (usize i = n; i-- > 0; ) dd[i] = ss[i];
    }
    return d;
}

int memcmp(const void *a, const void *b, usize n)
{
    const u8 *x = a, *y = b;
    for (usize i = 0; i < n; i++) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

/* ------------------------------------------------------------- 数字转换 */
int is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
int is_digit(int c) { return c >= '0' && c <= '9'; }
int is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int to_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int to_upper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

/* 严格解析：整串必须是合法十进制（可带前导 +/- 与空白），否则返回 -1。
 * 用作数字参数时"垃圾输入当 0"是 bug 的温床，所以这里不给宽容。 */
int str_to_i64(const char *s, long *out)
{
    while (is_space((u8)*s)) s++;
    int neg = 0;
    if (*s == '-' || *s == '+') { neg = (*s == '-'); s++; }
    if (!is_digit((u8)*s)) return -1;
    long v = 0;
    while (is_digit((u8)*s)) {
        v = v * 10 + (*s - '0');
        s++;
    }
    while (is_space((u8)*s)) s++;
    if (*s) return -1;
    *out = neg ? -v : v;
    return 0;
}

int atoi(const char *s)
{
    long v = 0;
    str_to_i64(s, &v);
    return (int)v;
}

long atol(const char *s)
{
    long v = 0;
    if (str_to_i64(s, &v) < 0) return 0;
    return v;
}

void i64_to_str(long v, char *buf, usize cap)
{
    char tmp[32];
    int i = 0;
    unsigned long u;
    int neg = (v < 0);
    u = neg ? (unsigned long)(-v) : (unsigned long)v;
    if (!u) tmp[i++] = '0';
    while (u) { tmp[i++] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) tmp[i++] = '-';
    usize n = 0;
    while (i > 0 && n + 1 < cap) buf[n++] = tmp[--i];
    buf[n] = 0;
}
