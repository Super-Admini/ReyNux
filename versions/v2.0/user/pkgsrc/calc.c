/*
 * ReyaiOS 软件包 — calc
 *
 * 用法:
 *     calc "1 + 2 * 3"      算一行
 *     calc                  进入交互式（EOF 或 quit 退出）
 *
 * 手写递归下降，文法：
 *     expr   := term (('+' | '-') term)*
 *     term   := unary (('*' | '/' | '%') unary)*
 *     unary  := ('-' | '+') unary | power
 *     power  := atom ('^' unary)?            // 右结合：2^3^2 = 2^9
 *     atom   := 数字 | '(' expr ')' | 变量
 *
 * 全程整数运算。不是"懒得写浮点"—— 整个用户态是 -mno-sse 编译的，
 * 内核也不做 FPU 上下文切换（见 build_reyai.py 的编译开关注释），
 * 这个系统里**没有**浮点这条路可走。所以除法是整除，这是要写在帮助里
 * 的事实，而不是一个待修的 bug。
 *
 * 变量：`x = 表达式` 赋值，之后可以引用。存在一个 16 个槽的小表里。
 */
#include "rey.h"

typedef struct {
    const char *p;
    int err;
    char errmsg[96];
    /* 变量表 */
    char names[16][32];
    long vals[16];
    int nvars;
} ctx;

static void skip_ws(ctx *c)
{
    while (*c->p == ' ' || *c->p == '\t') c->p++;
}

static void fail(ctx *c, const char *msg)
{
    if (!c->err) {
        c->err = 1;
        strlcpy(c->errmsg, msg, sizeof(c->errmsg));
    }
}

static int find_var(ctx *c, const char *name)
{
    for (int i = 0; i < c->nvars; i++)
        if (!strcmp(c->names[i], name)) return i;
    return -1;
}

static long parse_expr(ctx *c);

static long parse_atom(ctx *c)
{
    skip_ws(c);
    if (*c->p == '(') {
        c->p++;
        long v = parse_expr(c);
        skip_ws(c);
        if (*c->p != ')') { fail(c, "missing closing ')'"); return 0; }
        c->p++;
        return v;
    }
    if (is_digit(*c->p)) {
        long v = 0;
        const char *start = c->p;
        while (is_digit(*c->p)) { v = v * 10 + (*c->p - '0'); c->p++; }
        if (*c->p == '.') {
            /* 整数运算系统的必然结果：直接拒绝，而不是悄悄截掉小数部分 */
            (void)start;
            fail(c, "this calculator only handles integers (no decimal point)");
        }
        return v;
    }
    if (is_alpha(*c->p) || *c->p == '_') {
        char name[32];
        usize n = 0;
        while ((is_alpha(*c->p) || is_digit(*c->p) || *c->p == '_') && n + 1 < sizeof(name))
            name[n++] = *c->p++;
        name[n] = 0;
        int i = find_var(c, name);
        if (i < 0) {
            char m[96];
            snprintf(m, sizeof(m), "undefined variable '%s'", name);
            fail(c, m);
            return 0;
        }
        return c->vals[i];
    }
    char m[96];
    snprintf(m, sizeof(m), "syntax error (at: \"%.16s\")", c->p);
    fail(c, m);
    return 0;
}

static long ipow(long base, long e)
{
    if (e < 0) { return 0; }          /* 整数世界里 x^-1 不是整数 */
    long r = 1;
    while (e > 0) {
        if (e & 1) r *= base;
        base *= base;
        e >>= 1;
    }
    return r;
}

static long parse_power(ctx *c)
{
    long base = parse_atom(c);
    if (c->err) return 0;
    skip_ws(c);
    if (*c->p == '^') {
        c->p++;
        long e = parse_power(c);      /* 右结合 */
        return ipow(base, e);
    }
    return base;
}

static long parse_unary(ctx *c)
{
    skip_ws(c);
    if (*c->p == '-') { c->p++; return -parse_unary(c); }
    if (*c->p == '+') { c->p++; return parse_unary(c); }
    return parse_power(c);
}

static long parse_term(ctx *c)
{
    long v = parse_unary(c);
    for (;;) {
        if (c->err) return 0;
        skip_ws(c);
        char op = *c->p;
        if (op != '*' && op != '/' && op != '%') return v;
        c->p++;
        long r = parse_unary(c);
        if (c->err) return 0;
        if (op == '*') v *= r;
        else if (op == '/') {
            if (r == 0) { fail(c, "division by zero"); return 0; }
            v /= r;
        } else {
            if (r == 0) { fail(c, "modulo by zero"); return 0; }
            v %= r;
        }
    }
}

static long parse_expr(ctx *c)
{
    long v = parse_term(c);
    for (;;) {
        if (c->err) return 0;
        skip_ws(c);
        char op = *c->p;
        if (op != '+' && op != '-') return v;
        c->p++;
        long r = parse_term(c);
        if (c->err) return 0;
        v = (op == '+') ? v + r : v - r;
    }
}

/* 求值一行。成功返回 0 并把结果放进 *out；失败时打印原因。 */
static int eval_line(ctx *c, const char *line, long *out, int *assigned,
                     char *asgname, usize asgncap)
{
    c->p = line;
    c->err = 0;
    c->errmsg[0] = 0;
    *assigned = 0;

    skip_ws(c);
    if (!*c->p) return -2;                  /* 空行 */

    /* 赋值：`名字 = 表达式`（先探测，因为名字后面不一定是 '='）*/
    const char *save = c->p;
    if (is_alpha(*c->p) || *c->p == '_') {
        char name[32];
        usize n = 0;
        while ((is_alpha(*c->p) || is_digit(*c->p) || *c->p == '_') && n + 1 < sizeof(name))
            name[n++] = *c->p++;
        name[n] = 0;
        skip_ws(c);
        if (*c->p == '=') {
            c->p++;
            long v = parse_expr(c);
            if (c->err) { fprintf(STDERR_FILENO, "calc: %s\n", c->errmsg); return -1; }
            skip_ws(c);
            if (*c->p) { fprintf(STDERR_FILENO, "calc: trailing content after assignment\n"); return -1; }
            int i = find_var(c, name);
            if (i < 0) {
                if (c->nvars >= 16) {
                    fprintf(STDERR_FILENO, "calc: variable table is full (16 max)\n");
                    return -1;
                }
                i = c->nvars++;
                strlcpy(c->names[i], name, sizeof(c->names[i]));
            }
            c->vals[i] = v;
            *out = v;
            *assigned = 1;
            strlcpy(asgname, name, asgncap);
            return 0;
        }
        c->p = save;                         /* 不是赋值，当表达式重新解析 */
    }

    long v = parse_expr(c);
    if (c->err) { fprintf(STDERR_FILENO, "calc: %s\n", c->errmsg); return -1; }
    skip_ws(c);
    if (*c->p) {
        fprintf(STDERR_FILENO, "calc: trailing content after expression: \"%s\"\n", c->p);
        return -1;
    }
    *out = v;
    return 0;
}

int main(int argc, char **argv)
{
    ctx c;
    memset(&c, 0, sizeof(c));

    if (argc >= 2) {
        char line[LINE_MAX];
        usize o = 0;
        for (int i = 1; i < argc && o + 2 < sizeof(line); i++) {
            if (i > 1) line[o++] = ' ';
            const char *s = argv[i];
            while (*s && o + 1 < sizeof(line)) line[o++] = *s++;
        }
        line[o] = 0;

        long v; int asg; char nm[32];
        int rc = eval_line(&c, line, &v, &asg, nm, sizeof(nm));
        if (rc == 0) {
            if (asg) printf("%s = %d\n", nm, (int)v);
            else     printf("%d\n", (int)v);
            return 0;
        }
        return rc == -2 ? 0 : 1;
    }

    out_line(STDOUT_FILENO, "ReyaiOS calc -- integer calculator");
    out_line(STDOUT_FILENO, "Supports + - * / % ^ and parentheses; 'x = expr' assigns; quit exits.");
    out_line(STDOUT_FILENO, "Note: integers only; division truncates.");

    for (;;) {
        char line[LINE_MAX];
        int n = line_read_plain(STDIN_FILENO, line, sizeof(line));
        if (n < 0) break;
        if (n == 0) continue;
        if (!strcmp(line, "quit") || !strcmp(line, "exit")) break;

        char t[LINE_MAX];
        strlcpy(t, line, sizeof(t));
        usize tl = strlen(t);
        while (tl && is_space((unsigned char)t[tl - 1])) t[--tl] = 0;

        long v; int asg; char nm[32];
        int rc = eval_line(&c, t, &v, &asg, nm, sizeof(nm));
        if (rc == 0) {
            if (asg) printf("%s = %d\n", nm, (int)v);
            else     printf("= %d\n", (int)v);
        }
    }
    return 0;
}
