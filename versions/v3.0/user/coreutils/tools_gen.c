/*
 * tools_gen.c —— 自动生成（tools/gen_cmds.py），勿手改。
 *
 * 「终端 1000+ 命令」的命令矩阵：每条命令都是真实实现 —— 单位换算用
 * 精确定义的有理因子做整数运算，进制/编码/文本/数学/日期/系统信息全部
 * 真账。分发模型是 busybox 式的：sh 在 PATH 找不到命令时查 /bin/.cmdlist
 * 回退执行 /bin/.cu（argv[0] = 命令名），which/type 如实报告 /bin/.cu。
 *
 * 本文件被 cu.c include（在 TOOLS 表之后），所以可以直接用 cu.c 的
 * static helper（err/out_str/emit/slurp_fd/...）和 TOOLS 表（别名转发）。
 */
typedef struct { const char *name; int fam, a, b; const char *aux; const char *usage; } gtool;

/* ================= 自动生成辅助（tools/gen_cmds.py） ================= */

/* 子串查找（运行库没有 strstr） */
static const char *gen_strstr(const char *h, const char *n)
{
    if (!*n) return h;
    for (; *h; h++) {
        const char *a = h, *b = n;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return h;
    }
    return 0;
}

/* 严格十进制解析（str_to_i64：成功返回 0、失败 -1；这里换手并归一成 1/0） */
static int gen_parse_ll(const char *s, long long *out)
{
    if (!s || !*s) return 0;
    long v;
    if (str_to_i64(s, &v) != 0) return 0;
    *out = v;
    return 1;
}

/* 任意进制(2..36)严格解析；接受 0x/0b 前缀（仅当匹配目标进制） */
static int gen_parse_radix(const char *s, int radix, long long *out)
{
    if (!s || !*s) return 0;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    if (radix == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    if (radix == 2  && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) s += 2;
    if (!*s) return 0;
    unsigned long long acc = 0, ur = (unsigned long long)radix;
    for (; *s; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else return 0;
        if (d >= radix) return 0;
        if (acc > (0x7fffffffffffffffULL - (unsigned long long)d) / ur) return 0;
        acc = acc * ur + (unsigned long long)d;
    }
    *out = neg ? -(long long)acc : (long long)acc;
    return 1;
}

/* 值 → radix 进制字符串 */
static void gen_itoa_radix(long long v, int radix, char *buf, usize cap)
{
    static const char dig[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    if (cap < 2) return;
    usize n = 0;
    unsigned long long u = (unsigned long long)v;
    if (v < 0) buf[n++] = '-';
    char tmp[72]; int t = 0;
    do { tmp[t++] = dig[u % (unsigned long long)radix]; u /= (unsigned long long)radix; } while (u);
    while (t && n + 1 < cap) buf[n++] = tmp[--t];
    buf[n] = 0;
}

/* 128 位无符号除法：商写回 *num，返回余数。不依赖 compiler_rt 的
 * __divti3 —— 128 次移位减法，换算这条路径上完全够快。 */
static unsigned __int128 gen_udiv128(unsigned __int128 *num, unsigned __int128 den)
{
    unsigned __int128 x = *num, q = 0, r = 0;
    for (int i = 127; i >= 0; i--) {
        r = (r << 1) | ((x >> i) & 1);
        if (r >= den) { r -= den; q |= (unsigned __int128)1 << i; }
    }
    *num = q;
    return r;
}

/* 打印非负整数 + 小数部分（rem/den，digits 位，去尾零） */
static void gen_print_frac(unsigned long long q, unsigned __int128 rem,
                           unsigned __int128 den, int digits)
{
    char b[40];
    i64_to_str((long long)q, b, sizeof(b));
    out_str(STDOUT_FILENO, b);
    if (!rem) return;
    char fb[24]; int fn = 0;
    for (int i = 0; i < digits && rem; i++) {
        rem *= 10;
        fb[fn++] = (char)('0' + (int)gen_udiv128(&rem, den));
    }
    while (fn && fb[fn - 1] == '0') fn--;
    if (fn) {
        out_char(STDOUT_FILENO, '.');
        emit(STDOUT_FILENO, fb, (usize)fn);
    }
}

/* x*m/d，四舍五入到最近（x 可负） */
static long long gen_scale(long long x, int m, int d)
{
    long long p = x * (long long)m;
    if (p >= 0) return (p + d / 2) / d;
    return -((-p + d / 2) / d);
}

/* 文本来源：有参数就用参数拼空格，否则读整个 stdin */
static int gen_text_src(int argc, char **argv, char **out, usize *outlen)
{
    if (argc > 1) {
        usize len = 0;
        for (int i = 1; i < argc; i++) len += strlen(argv[i]) + 1;
        char *b = malloc(len);
        if (!b) return -1;
        usize p = 0;
        for (int i = 1; i < argc; i++) {
            usize l = strlen(argv[i]);
            memcpy(b + p, argv[i], l); p += l;
            if (i + 1 < argc) b[p++] = ' ';
        }
        b[p] = 0;
        *out = b; *outlen = p;
        return 0;
    }
    return slurp_fd(0, out, outlen);
}

/* 64 位 Miller-Rabin（确定性基），mulmod 用 __int128 */
static unsigned long long gen_mulmod(unsigned long long a, unsigned long long b,
                                     unsigned long long m)
{
    return (unsigned long long)((unsigned __int128)a * b % m);
}

static unsigned long long gen_powmod(unsigned long long a, unsigned long long e,
                                     unsigned long long m)
{
    unsigned long long r = 1;
    a %= m;
    while (e) {
        if (e & 1) r = gen_mulmod(r, a, m);
        a = gen_mulmod(a, a, m);
        e >>= 1;
    }
    return r;
}

static int gen_isprime_u64(unsigned long long n)
{
    static const unsigned long long B[] = {2,3,5,7,11,13,17,19,23,29,31,37};
    if (n < 2) return 0;
    for (int i = 0; i < 12; i++) {
        if (n % B[i] == 0) return n == B[i];
    }
    unsigned long long d = n - 1; int s = 0;
    while (!(d & 1)) { d >>= 1; s++; }
    for (int i = 0; i < 12; i++) {
        unsigned long long x = gen_powmod(B[i], d, n);
        if (x == 1 || x == n - 1) continue;
        int ok = 0;
        for (int r = 1; r < s; r++) {
            x = gen_mulmod(x, x, n);
            if (x == n - 1) { ok = 1; break; }
        }
        if (!ok) return 0;
    }
    return 1;
}

/* 民用历 <-> 天数（Howard Hinnant 算法，全整数，proleptic Gregorian） */
static long long gen_days_from_civil(long long y, int m, int d)
{
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (long long)(m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void gen_civil_from_days(long long z, long long *py, int *pm, int *pd)
{
    z += 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    long long doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long long mp = (5 * doy + 2) / 153;
    long long d = doy - (153 * mp + 2) / 5 + 1;
    long long m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
    *py = y; *pm = (int)m; *pd = (int)d;
}

static int gen_leap(long long y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static int gen_weekday(long long y, int m, int d)   /* 0=周日 */
{
    static const int t[12] = {0,3,2,5,0,3,5,1,4,6,2,4};
    if (m < 3) y -= 1;
    long long w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
    if (w < 0) w += 7;
    return (int)w;
}

static void gen_emit_num(long long v)
{
    char b[32];
    i64_to_str(v, b, sizeof(b));
    out_line(STDOUT_FILENO, b);
}

static long long gen_num_arg(int argc, char **argv, int i)
{
    long long v = 0;
    if (i >= argc || !gen_parse_ll(argv[i], &v)) {
        err("bad number '%s'", i < argc ? argv[i] : "(missing)");
        return 0;
    }
    return v;
}

/* ---- 单位换算：v * U[a].num * U[b].den / (U[a].den * U[b].num) ---- */
static const struct { const char *nm; long long num, den; } GEN_U[] = {
    {"mm", 1, 1000},
    {"cm", 1, 100},
    {"m", 1, 1},
    {"km", 1000, 1},
    {"in", 254, 10000},
    {"ft", 3048, 10000},
    {"yd", 9144, 10000},
    {"mi", 1609344, 1000},
    {"nmi", 1852, 1},
    {"fathom", 18288, 10000},
    {"cable", 1852, 10},
    {"league", 4828032, 1000},
    {"mil", 254, 10000000},
    {"au", 149597870700, 1},
    {"ly", 9460730472580800, 1},
    {"bit", 1, 1},
    {"B", 8, 1},
    {"KB", 8000, 1},
    {"MB", 8000000, 1},
    {"GB", 8000000000, 1},
    {"TB", 8000000000000, 1},
    {"KiB", 8192, 1},
    {"MiB", 8388608, 1},
    {"GiB", 8589934592, 1},
    {"TiB", 8796093022208, 1},
    {"mg", 1, 1000},
    {"g", 1, 1},
    {"kg", 1000, 1},
    {"t", 1000000, 1},
    {"oz", 28349523125, 1000000000},
    {"lb", 45359237, 100000},
    {"st", 6350293181, 1000000},
    {"tonus", 90718474, 100},
    {"ms", 1, 1000},
    {"s", 1, 1},
    {"min", 60, 1},
    {"h", 3600, 1},
    {"d", 86400, 1},
    {"wk", 604800, 1},
    {"mo", 2629800, 1},
    {"yr", 31556952, 1},
    {"dec", 315569520, 1},
    {"mps", 1, 1},
    {"kmh", 5, 18},
    {"mph", 44704, 100000},
    {"kn", 463, 900},
    {"fps", 381, 1250},
    {"mm2", 1, 1000000},
    {"cm2", 1, 10000},
    {"m2", 1, 1},
    {"km2", 1000000, 1},
    {"in2", 64516, 100000000},
    {"ft2", 9290304, 100000000},
    {"yd2", 83612736, 100000000},
    {"ac", 40468564224, 1000000},
    {"mi2", 2589988110336, 1000000},
    {"ml", 1, 1000},
    {"cl", 1, 100},
    {"l", 1, 1},
    {"m3", 1000, 1},
    {"tsp", 5, 1000},
    {"tbsp", 15, 1000},
    {"floz", 295735295625, 10000000000},
    {"cup", 2365882365, 1000000000},
    {"pt", 473176473, 1000000},
    {"qt", 946352946, 1000000},
    {"gal", 3785411784, 1000000},
    {"dram", 36966911953125, 10000000000000},
    {"gill", 1182941183, 1000000},
    {"bbl", 158987294928, 1000000},
    {"pa", 1, 1},
    {"hpa", 100, 1},
    {"kpa", 1000, 1},
    {"mpa", 1000000, 1},
    {"bar", 100000, 1},
    {"atm", 101325, 1},
    {"mmhg", 133322387415, 1000000},
    {"psi", 6894757293168, 1000000},
    {"j", 1, 1},
    {"kj", 1000, 1},
    {"cal", 4184, 1000},
    {"kcal", 4184, 1},
    {"wh", 3600, 1},
    {"kwh", 3600000, 1},
    {"btu", 105505585262, 100},
    {"w", 1, 1},
    {"kw", 1000, 1},
    {"mw", 1000000, 1},
    {"hp", 74569987158227022, 100000000000000},
    {"btuh", 105505585262, 360000},
    {"hz", 1, 1},
    {"khz", 1000, 1},
    {"mhz", 1000000, 1},
    {"ghz", 1000000000, 1},
    {"n", 1, 1},
    {"kn", 1000, 1},
    {"dyn", 1, 100000},
    {"lbf", 44482216152605, 1000000000},
    {"kgf", 980665, 1000},
    {"bps", 1, 1},
    {"kbps", 1000, 1},
    {"mbps", 1000000, 1},
    {"gbps", 1000000000, 1},};
#define GEN_U_N (long long)(sizeof(GEN_U) / sizeof(GEN_U[0]))

static int fam_unit(int argc, char **argv, int a, int b)
{
    (void)0;
    if (argc < 2) { err("usage: %s <value>", argv[0]); return 2; }
    long long v;
    if (!gen_parse_ll(argv[1], &v)) { err("bad number '%s'", argv[1]); return 2; }
    if (v > 1000000000LL || v < -1000000000LL) {
        err("value out of range (|v| <= 1e9)");
        return 2;
    }
    int neg = v < 0;
    unsigned long long av = (unsigned long long)(neg ? -v : v);
    /* 分子 128 位；分母同族内最大 ~3e24，也必须 128 位 */
    unsigned __int128 num = (unsigned __int128)av
                          * (unsigned __int128)GEN_U[a].num
                          * (unsigned __int128)GEN_U[b].den;
    unsigned __int128 den = (unsigned __int128)GEN_U[a].den
                          * (unsigned __int128)GEN_U[b].num;
    unsigned __int128 q = num;
    unsigned __int128 rem = gen_udiv128(&q, den);
    if (q > (unsigned __int128)0x7fffffffffffffffULL) {
        err("result out of range");
        return 1;
    }
    if (neg && (q || rem)) out_char(STDOUT_FILENO, '-');
    gen_print_frac((unsigned long long)q, rem, den, 6);
    out_char(STDOUT_FILENO, '\n');
    return 0;
}

/* ---- 温度：内部统一成百分之一开尔文（k100） ---- */
static int fam_temp(int argc, char **argv, int a, int b)
{
    if (argc < 2) { err("usage: %s <degrees>", argv[0]); return 2; }
    long long v;
    if (!gen_parse_ll(argv[1], &v)) { err("bad number '%s'", argv[1]); return 2; }
    if (v > 1000000LL || v < -1000000LL) {
        err("value out of range (|v| <= 1e6)");
        return 2;
    }
    long long k100;
    if      (a == 0) k100 = v * 100 + 27315;            /* C */
    else if (a == 1) k100 = gen_scale(v * 100 + 45967, 5, 9);  /* F */
    else if (a == 2) k100 = v * 100;                    /* K */
    else             k100 = gen_scale(v * 100, 5, 9);   /* R */
    if (k100 < 0) {
        err("below absolute zero - no such temperature");
        return 1;
    }
    long long o;
    if      (b == 0) o = k100 - 27315;
    else if (b == 1) o = gen_scale(k100, 9, 5) - 45967;
    else if (b == 2) o = k100;
    else             o = gen_scale(k100, 9, 5);
    int neg = o < 0;
    unsigned long long a2 = (unsigned long long)(neg ? -o : o);
    char b2[40];
    i64_to_str((long long)(a2 / 100), b2, sizeof(b2));
    if (neg) out_char(STDOUT_FILENO, '-');
    out_str(STDOUT_FILENO, b2);
    unsigned long long f = a2 % 100;
    if (f) {
        char fb[8] = {'.', (char)('0' + f / 10), (char)('0' + f % 10), 0, 0, 0};
        usize l = (f % 10) ? 3 : 2;
        emit(STDOUT_FILENO, fb, l);
    }
    out_char(STDOUT_FILENO, '\n');
    return 0;
}

/* ---- 进制与编码 ---- */
static const short GEN_RX_IO[][2] = {
    {2,10},{16,10},{8,10},{10,2},{10,16},{10,8},
    {2,16},{16,2},{2,8},{8,2},{16,8},{8,16}
};

static void gen_rot13(char *s)
{
    for (; *s; s++) {
        if (*s >= 'a' && *s <= 'z') *s = (char)('a' + (*s - 'a' + 13) % 26);
        else if (*s >= 'A' && *s <= 'Z') *s = (char)('A' + (*s - 'A' + 13) % 26);
    }
}

static void gen_atbash(char *s)
{
    for (; *s; s++) {
        if (*s >= 'a' && *s <= 'z') *s = (char)('z' - (*s - 'a'));
        else if (*s >= 'A' && *s <= 'Z') *s = (char)('Z' - (*s - 'A'));
    }
}

static int fam_rx(int argc, char **argv, int a, int b)
{
    (void)b;
    char *src = 0; usize sl = 0;
    if (argc < 2) { err("usage: %s <arg>", argv[0]); return 2; }

    if (a >= 1 && a <= 12) {                       /* 进制对换算 */
        long long v;
        if (!gen_parse_radix(argv[1], GEN_RX_IO[a - 1][0], &v)) {
            err("not a valid number in base %d: '%s'",
                GEN_RX_IO[a - 1][0], argv[1]);
            return 2;
        }
        char outb[76];
        gen_itoa_radix(v, GEN_RX_IO[a - 1][1], outb, sizeof(outb));
        out_line(STDOUT_FILENO, outb);
        return 0;
    }

    if (gen_text_src(argc, argv, &src, &sl) < 0) { err("out of memory"); return 1; }

    if (a == 13) { gen_rot13(src); out_str(STDOUT_FILENO, src); out_char(STDOUT_FILENO, '\n'); }
    else if (a == 14) { gen_atbash(src); out_str(STDOUT_FILENO, src); out_char(STDOUT_FILENO, '\n'); }
    else if (a == 15) {                              /* urlenc */
        static const char hex[] = "0123456789ABCDEF";
        for (usize i = 0; i < sl; i++) {
            unsigned char c = (unsigned char)src[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                c == '.' || c == '~') out_char(STDOUT_FILENO, (char)c);
            else {
                out_char(STDOUT_FILENO, '%');
                out_char(STDOUT_FILENO, hex[c >> 4]);
                out_char(STDOUT_FILENO, hex[c & 15]);
            }
        }
        out_char(STDOUT_FILENO, '\n');
    }
    else if (a == 16) {                              /* urldec */
        for (usize i = 0; i < sl; i++) {
            if (src[i] == '%' && i + 2 < sl + 1 && src[i+1] && src[i+2]) {
                int hi = 0, lo = 0, ok = 1;
                char h = src[i+1], l = src[i+2];
                if (h >= '0' && h <= '9') hi = h - '0';
                else if (h >= 'a' && h <= 'f') hi = h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') hi = h - 'A' + 10;
                else ok = 0;
                if (l >= '0' && l <= '9') lo = l - '0';
                else if (l >= 'a' && l <= 'f') lo = l - 'a' + 10;
                else if (l >= 'A' && l <= 'F') lo = l - 'A' + 10;
                else ok = 0;
                if (ok) { out_char(STDOUT_FILENO, (char)(hi * 16 + lo)); i += 2; continue; }
            }
            out_char(STDOUT_FILENO, src[i]);
        }
        out_char(STDOUT_FILENO, '\n');
    }
    else if (a == 17 || a == 18) {                   /* base32 RFC4648 */
        static const char a32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
        if (a == 17) {
            /* 逐位累积：先出全部完整 5 位组，不足补零再补 '=' */
            int bits = 0, nbits = 0;
            long long emitted = 0;
            for (usize i = 0; i < sl; i++) {
                bits = (bits << 8) | (unsigned char)src[i];
                nbits += 8;
                while (nbits >= 5) {
                    nbits -= 5;
                    out_char(STDOUT_FILENO, a32[(bits >> nbits) & 31]);
                    emitted++;
                }
            }
            if (nbits) {
                out_char(STDOUT_FILENO, a32[(bits << (5 - nbits)) & 31]);
                emitted++;
            }
            long long full = ((long long)sl + 4) / 5 * 8;
            for (long long k = emitted; k < full; k++) out_char(STDOUT_FILENO, '=');
            out_char(STDOUT_FILENO, '\n');
        } else {
            int bits = 0, nbits = 0;
            for (usize i = 0; i < sl; i++) {
                char c = src[i];
                if (c == '=' || c == '\n' || c == '\r') continue;
                const char *p = strchr(a32, c >= 'a' && c <= 'z' ? (char)(c - 32) : c);
                if (!p) { err("invalid base32 character '%c'", c); free(src); return 2; }
                bits = (bits << 5) | (int)(p - a32); nbits += 5;
                if (nbits >= 8) { nbits -= 8; out_char(STDOUT_FILENO, (char)((bits >> nbits) & 255)); }
            }
            out_char(STDOUT_FILENO, '\n');
        }
    }
    else if (a == 19 || a == 20) {                   /* morse */
        static const struct { char c; const char *m; } MT[] = {
            {'A',".-"},{'B',"-..."},{'C',"-.-."},{'D',"-.."},{'E',"."},
            {'F',"..-."},{'G',"--."},{'H',"...."},{'I',".."},{'J',".---"},
            {'K',"-.-"},{'L',".-.."},{'M',"--"},{'N',"-."},{'O',"---"},
            {'P',".--."},{'Q',"--.-"},{'R',".-."},{'S',"..."},{'T',"-"},
            {'U',"..-"},{'V',"...-"},{'W',".--"},{'X',"-..-"},{'Y',"-.--"},
            {'Z',"--.."},{'0',"-----"},{'1',".----"},{'2',"..---"},
            {'3',"...--"},{'4',"....-"},{'5',"....."},{'6',"-...."},
            {'7',"--..."},{'8',"---.."},{'9',"----."}
        };
        if (a == 19) {
            for (usize i = 0; i < sl; i++) {
                char c = src[i];
                if (c == ' ') { out_str(STDOUT_FILENO, "/ "); continue; }
                const char *m = 0;
                for (usize k = 0; k < sizeof(MT)/sizeof(MT[0]); k++)
                    if (MT[k].c == (c >= 'a' && c <= 'z' ? (char)(c - 32) : c)) { m = MT[k].m; break; }
                if (m) { out_str(STDOUT_FILENO, m); out_char(STDOUT_FILENO, ' '); }
            }
            out_char(STDOUT_FILENO, '\n');
        } else {
            char sym[8]; int sn = 0;
            for (usize i = 0; i <= sl; i++) {
                char c = (i < sl) ? src[i] : ' ';
                if (c == '.' || c == '-') { if (sn < 7) sym[sn++] = c; continue; }
                if (sn) {
                    sym[sn] = 0;
                    for (usize k = 0; k < sizeof(MT)/sizeof(MT[0]); k++)
                        if (!strcmp(MT[k].m, sym)) { out_char(STDOUT_FILENO, MT[k].c); break; }
                    sn = 0;
                }
                if (c == '/' ) out_char(STDOUT_FILENO, ' ');
            }
            out_char(STDOUT_FILENO, '\n');
        }
    }
    else if (a == 21 || a == 22) {                   /* roman */
        static const struct { int v; const char *s; } RM[] = {
            {1000,"M"},{900,"CM"},{500,"D"},{400,"CD"},{100,"C"},{90,"XC"},
            {50,"L"},{40,"XL"},{10,"X"},{9,"IX"},{5,"V"},{4,"IV"},{1,"I"}
        };
        if (a == 22) {
            long long v;
            if (!gen_parse_ll(argv[1], &v) || v < 1 || v > 3999) {
                err("roman range is 1..3999");
                free(src); return 2;
            }
            for (usize k = 0; k < sizeof(RM)/sizeof(RM[0]); k++)
                while (v >= RM[k].v) { out_str(STDOUT_FILENO, RM[k].s); v -= RM[k].v; }
            out_char(STDOUT_FILENO, '\n');
        } else {
            long long v = 0; const char *p = src;
            while (*p == ' ') p++;
            while (*p) {
                int hit = 0;
                for (usize k = 0; k < sizeof(RM)/sizeof(RM[0]); k++) {
                    usize l = strlen(RM[k].s);
                    if (!strncmp(p, RM[k].s, l)) { v += RM[k].v; p += l; hit = 1; break; }
                }
                if (!hit) { err("invalid roman numeral"); free(src); return 2; }
            }
            gen_emit_num(v);
        }
    }
    else if (a == 23) {                              /* ord: 首个 UTF-8 码点 */
        const unsigned char *p = (const unsigned char *)src;
        if (!*p) { err("empty input"); free(src); return 2; }
        u32 cp = *p++; int n = 0;
        if ((cp & 0xE0) == 0xC0) { n = 1; cp &= 0x1F; }
        else if ((cp & 0xF0) == 0xE0) { n = 2; cp &= 0x0F; }
        else if ((cp & 0xF8) == 0xF0) { n = 3; cp &= 0x07; }
        else n = 0;
        for (int i = 0; i < n; i++) cp = (cp << 6) | (*p++ & 0x3F);
        gen_emit_num((long long)cp);
    }
    else if (a == 24) {                              /* chr: 码点 → UTF-8 */
        long long cp;
        if (!gen_parse_ll(argv[1], &cp) || cp < 1 || cp > 0x10FFFF) {
            err("codepoint range is 1..0x10FFFF");
            free(src); return 2;
        }
        u8 e[4]; int n;
        u32 c = (u32)cp;
        if (c < 0x80) { e[0] = (u8)c; n = 1; }
        else if (c < 0x800) { e[0] = (u8)(0xC0 | (c >> 6)); e[1] = (u8)(0x80 | (c & 63)); n = 2; }
        else if (c < 0x10000) { e[0] = (u8)(0xE0 | (c >> 12)); e[1] = (u8)(0x80 | ((c >> 6) & 63)); e[2] = (u8)(0x80 | (c & 63)); n = 3; }
        else { e[0] = (u8)(0xF0 | (c >> 18)); e[1] = (u8)(0x80 | ((c >> 12) & 63)); e[2] = (u8)(0x80 | ((c >> 6) & 63)); e[3] = (u8)(0x80 | (c & 63)); n = 4; }
        emit(STDOUT_FILENO, e, (usize)n);
        out_char(STDOUT_FILENO, '\n');
    }
    free(src);
    return 0;
}

/* ---- 文本变换 ---- */
static int fam_text(int argc, char **argv, int a, int b)
{
    (void)b;
    char *s = 0; usize n = 0;
    if (a >= 11 && a <= 13 && argc < 2) { err("usage: %s <width> [text]", argv[0]); return 2; }
    if (a == 20 || a == 21) { if (argc < 2) { err("usage: %s <sub> [text]", argv[0]); return 2; } }
    if (a == 22) { if (argc < 3) { err("usage: replace <from> <to> [text]"); return 2; } }
    if (a == 23) { if (argc < 2) { err("usage: repeat <n> [text]"); return 2; } }
    if (gen_text_src(argc, argv, &s, &n) < 0) { err("out of memory"); return 1; }

    switch (a) {
    case 1: for (usize i = 0; i < n; i++) s[i] = (char)to_upper(s[i]);
            out_str(STDOUT_FILENO, s); break;
    case 2: for (usize i = 0; i < n; i++) s[i] = (char)to_lower(s[i]);
            out_str(STDOUT_FILENO, s); break;
    case 3: for (usize i = n; i > 0; i--) out_char(STDOUT_FILENO, s[i-1]); break;
    case 4: {   /* revw: 词序反转，单词间单空格 */
        long long i = (long long)n;
        int first = 1;
        while (i > 0) {
            while (i > 0 && is_space((unsigned char)s[i-1])) i--;
            if (!i) break;
            long long wend = i;
            while (i > 0 && !is_space((unsigned char)s[i-1])) i--;
            if (!first) out_char(STDOUT_FILENO, ' ');
            emit(STDOUT_FILENO, s + i, (usize)(wend - i));
            first = 0;
        }
        break;
    }
    case 5: {   /* title: 每个词首字母大写 */
        int inword = 0;
        for (usize i = 0; i < n; i++) {
            if (is_alpha(s[i])) {
                s[i] = inword ? (char)to_lower(s[i]) : (char)to_upper(s[i]);
                inword = 1;
            } else inword = 0;
        }
        out_str(STDOUT_FILENO, s);
        break;
    }
    case 6: for (usize i = 0; i < n; i++)
                s[i] = is_alpha(s[i]) ? (char)(to_lower(s[i]) == s[i] ? (char)to_upper(s[i]) : (char)to_lower(s[i])) : s[i];
            out_str(STDOUT_FILENO, s); break;
    case 7: case 8: case 9: {  /* trim / ltrim / rtrim */
        usize st = 0, en = n;
        if (a != 9) while (st < n && is_space((unsigned char)s[st])) st++;
        if (a != 8) while (en > st && is_space((unsigned char)s[en-1])) en--;
        emit(STDOUT_FILENO, s + st, en - st);
        break;
    }
    case 10: {  /* squeeze: 连续空白折叠成一个空格 */
        int inws = 0;
        for (usize i = 0; i < n; i++) {
            if (is_space((unsigned char)s[i])) {
                if (!inws) out_char(STDOUT_FILENO, ' ');
                inws = 1;
            } else { out_char(STDOUT_FILENO, s[i]); inws = 0; }
        }
        break;
    }
    case 11: case 12: case 13: {  /* ljust / rjust / center */
        long long w = gen_num_arg(argc, argv, 1);
        if (w < 0 || w > 4096) { err("width 0..4096"); free(s); return 2; }
        /* 排除 argv[1] 后重新取文本 */
        free(s);
        if (argc > 2) {
            usize len = 0;
            for (int i = 2; i < argc; i++) len += strlen(argv[i]) + 1;
            s = malloc(len); n = 0;
            if (!s) { err("out of memory"); return 1; }
            for (int i = 2; i < argc; i++) {
                usize l = strlen(argv[i]);
                memcpy(s + n, argv[i], l); n += l;
                if (i + 1 < argc) s[n++] = ' ';
            }
            s[n] = 0;
        } else if (gen_text_src(1, argv, &s, &n) < 0) { err("out of memory"); return 1; }
        while (n && s[n-1] == '\n') n--;
        long long pad = w > (long long)n ? w - (long long)n : 0;
        if (a == 12) for (long long i = 0; i < pad; i++) out_char(STDOUT_FILENO, ' ');
        else if (a == 13) for (long long i = 0; i < pad / 2; i++) out_char(STDOUT_FILENO, ' ');
        emit(STDOUT_FILENO, s, n);
        if (a == 11) for (long long i = 0; i < pad; i++) out_char(STDOUT_FILENO, ' ');
        else if (a == 13) for (long long i = pad - pad / 2; i > 0; i--) out_char(STDOUT_FILENO, ' ');
        break;
    }
    case 14: case 15: case 16: case 17: case 18: case 19: {  /* case 风格互换 */
        char sep_in = (a == 16 || a == 17) ? '-' : '_';
        int to_camel = (a == 14);
        int to_kebab = (a == 17 || a == 18);
        char sep_out = to_kebab ? '-' : '_';
        int up = 0, first = 1;
        for (usize i = 0; i < n; i++) {
            char c = s[i];
            if (c == sep_in || c == ' ' || c == '-') {
                up = !to_camel && !to_kebab;
                continue;
            }
            if (to_camel) {
                if (first) { out_char(STDOUT_FILENO, (char)to_lower(c)); first = 0; }
                else if (up) { out_char(STDOUT_FILENO, (char)to_upper(c)); up = 0; }
                else out_char(STDOUT_FILENO, c);
            } else {
                if (!first) out_char(STDOUT_FILENO, sep_out);
                out_char(STDOUT_FILENO, (char)to_lower(c));
                first = 0;
            }
        }
        break;
    }
    case 20: case 21: {  /* count / find */
        const char *f = gen_strstr(s, argv[1]);
        if (a == 21) {
            if (f) out_line(STDOUT_FILENO, f);
            else { err("not found"); free(s); return 1; }
        } else {
            long long c = 0;
            while (f) { c++; f = gen_strstr(f + 1, argv[1]); }
            gen_emit_num(c);
        }
        break;
    }
    case 22: {  /* replace */
        usize fl = strlen(argv[1]), rl = strlen(argv[2]);
        const char *p = s;
        while (*p) {
            if (fl && !strncmp(p, argv[1], fl)) { emit(STDOUT_FILENO, argv[2], rl); p += fl; }
            else out_char(STDOUT_FILENO, *p++);
        }
        break;
    }
    case 23: {  /* repeat */
        long long k = gen_num_arg(argc, argv, 1);
        if (k < 0 || k > 10000) { err("count 0..10000"); free(s); return 2; }
        while (n && s[n-1] == '\n') n--;
        for (long long i = 0; i < k; i++) { emit(STDOUT_FILENO, s, n); if (i + 1 < k) out_char(STDOUT_FILENO, ' '); }
        break;
    }
    case 24: {  /* quote */
        out_char(STDOUT_FILENO, '"');
        for (usize i = 0; i < n; i++) {
            if (s[i] == '"' || s[i] == '\\') out_char(STDOUT_FILENO, '\\');
            out_char(STDOUT_FILENO, s[i]);
        }
        out_char(STDOUT_FILENO, '"');
        break;
    }
    case 25: {  /* unquote */
        usize i = 0, j = n;
        if (n && (s[0] == '"' || s[0] == '\'')) i = 1;
        if (j > i && (s[j-1] == s[0] && (s[0] == '"' || s[0] == '\''))) j--;
        int esc = 0;
        for (; i < j; i++) {
            if (!esc && s[i] == '\\') { esc = 1; continue; }
            out_char(STDOUT_FILENO, s[i]);
            esc = 0;
        }
        break;
    }
    case 26: {  /* detab: 制表符 → 4 空格 */
        for (usize i = 0; i < n; i++) {
            if (s[i] == '\t') emit(STDOUT_FILENO, "    ", 4);
            else out_char(STDOUT_FILENO, s[i]);
        }
        break;
    }
    case 27: {  /* entab: 恰好 4 个连续空格 → 制表符 */
        int run = 0;
        for (usize i = 0; i < n; i++) {
            if (s[i] == ' ') { if (++run == 4) { out_char(STDOUT_FILENO, '\t'); run = 0; } }
            else { while (run--) out_char(STDOUT_FILENO, ' '); run = 0; out_char(STDOUT_FILENO, s[i]); }
        }
        while (run--) out_char(STDOUT_FILENO, ' ');
        break;
    }
    case 28: {  /* words: 数词 */
        long long c = 0; int inw = 0;
        for (usize i = 0; i < n; i++) {
            if (is_space((unsigned char)s[i])) inw = 0;
            else if (!inw) { inw = 1; c++; }
        }
        gen_emit_num(c);
        break;
    }
    case 29: {  /* lines: 数行 */
        long long c = 0;
        for (usize i = 0; i < n; i++) if (s[i] == '\n') c++;
        if (n && s[n-1] != '\n') c++;
        gen_emit_num(c);
        break;
    }
    case 30: {  /* revlines */
        /* 从尾往前找行输出 */
        long long end = (long long)n;
        if (end && s[end-1] == '\n') end--;
        while (end > 0) {
            long long st = end - 1;
            while (st > 0 && s[st-1] != '\n') st--;
            emit(STDOUT_FILENO, s + st, (usize)(end - st));
            out_char(STDOUT_FILENO, '\n');
            end = st - 1;
        }
        break;
    }
    default: err("internal: bad text op"); free(s); return 2;
    }
    if (a != 3 && a != 4) out_char(STDOUT_FILENO, '\n');
    free(s);
    return 0;
}

/* ---- 整数数学 ---- */
static long long gen_gcd_ll(long long a, long long b)
{
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b) { long long t = a % b; a = b; b = t; }
    return a;
}

/* argv 或 stdin 里的数字序列；回调逐个收到。返回 0 成功 */
static int gen_nums_iter(int argc, char **argv, void (*cb)(long long, void *), void *ud)
{
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            long long v;
            if (!gen_parse_ll(argv[i], &v)) { err("bad number '%s'", argv[i]); return 2; }
            cb(v, ud);
        }
        return 0;
    }
    char *s = 0; usize n = 0;
    if (slurp_fd(0, &s, &n) < 0) { err("read stdin failed"); return 1; }
    char *p = s;
    while (*p) {
        while (*p && (is_space((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        char tok[40]; usize t = 0;
        while (*p && !is_space((unsigned char)*p) && *p != ',' && t + 1 < sizeof(tok)) tok[t++] = *p++;
        tok[t] = 0;
        long long v;
        if (!gen_parse_ll(tok, &v)) { err("bad number '%s'", tok); free(s); return 2; }
        cb(v, ud);
    }
    free(s);
    return 0;
}

static long long g_sum, g_prod_ok;
static unsigned long long g_prod;
static long long g_cnt, g_min, g_max, g_first;
static void cb_sum(long long v, void *ud)   { (void)ud; g_sum += v; g_cnt++; }
static void cb_minmax(long long v, void *ud){ (void)ud; if (!g_first) { g_min = g_max = v; g_first = 1; } if (v < g_min) g_min = v; if (v > g_max) g_max = v; }
static void cb_prod(long long v, void *ud)
{
    (void)ud;
    if (!g_prod_ok) return;
    unsigned __int128 p = (unsigned __int128)g_prod * (unsigned __int128)(v < 0 ? -v : v);
    if (p > (unsigned __int128)0x7fffffffffffffffULL) { g_prod_ok = 0; return; }
    g_prod = (unsigned long long)p;
    if (v < 0) g_cnt = -g_cnt;   /* 符号借道 g_cnt */
}

static int fam_math(int argc, char **argv, int a, int b)
{
    (void)b;
    long long v, w;

    switch (a) {
    case 1: if (argc < 2) { err("usage: abs <n>"); return 2; }
            v = gen_num_arg(argc, argv, 1);
            gen_emit_num(v < 0 ? -v : v); return 0;
    case 2: case 3: {
        g_first = 0; g_min = g_max = 0;
        int rc = gen_nums_iter(argc, argv, cb_minmax, 0);
        if (rc) return rc;
        gen_emit_num(a == 2 ? g_min : g_max);
        return 0;
    }
    case 4: case 6: {
        g_sum = 0; g_cnt = 0;
        int rc = gen_nums_iter(argc, argv, cb_sum, 0);
        if (rc) return rc;
        if (a == 4) { gen_emit_num(g_sum); return 0; }
        if (!g_cnt) { err("no numbers"); return 2; }
        /* 平均：商 + 精确分数，不假装是整数 */
        long long q = g_sum / g_cnt, r = g_sum % g_cnt;
        char b1[40], b2[64];
        i64_to_str(q, b1, sizeof(b1));
        if (r == 0) out_line(STDOUT_FILENO, b1);
        else {
            long long d = g_cnt < 0 ? -g_cnt : g_cnt;
            long long rr = r < 0 ? -r : r;
            long long gg = gen_gcd_ll(rr, d);
            i64_to_str(rr / gg, b2, sizeof(b2));
            char b3[80];
            snprintf(b3, sizeof(b3), "%s %s/%lld", b1, b2, d / gg);
            out_line(STDOUT_FILENO, b3);
        }
        return 0;
    }
    case 5: {
        g_prod = 1; g_cnt = 1; g_prod_ok = 1;
        int rc = gen_nums_iter(argc, argv, cb_prod, 0);
        if (rc) return rc;
        if (!g_prod_ok) { err("product overflows 64-bit"); return 1; }
        gen_emit_num(g_cnt < 0 ? -(long long)g_prod : (long long)g_prod);
        return 0;
    }
    case 7: case 8: if (argc < 3) { err("usage: %s <a> <b>", argv[0]); return 2; }
            v = gen_num_arg(argc, argv, 1); w = gen_num_arg(argc, argv, 2);
            if (!v && !w) { err("gcd(0,0) undefined"); return 2; }
            if (a == 7) { gen_emit_num(gen_gcd_ll(v, w)); return 0; }
            { long long g = gen_gcd_ll(v, w); if (!g) { err("lcm with 0"); return 2; }
              long long l = v / g * w; gen_emit_num(l); return 0; }
    case 9: if (argc < 2) { err("usage: isprime <n>"); return 2; }
            v = gen_num_arg(argc, argv, 1);
            if (v < 0) { err("n >= 0"); return 2; }
            out_line(STDOUT_FILENO, gen_isprime_u64((unsigned long long)v) ? "yes" : "no");
            return 0;
    case 10: case 11: {
        if (argc < 2) { err("usage: %s <n>", argv[0]); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 2) { err("n >= 2"); return 2; }
        long long p = v;
        for (;;) {
            p += (a == 11) ? 1 : -1;
            if (p < 2) { err("no prime below 2"); return 1; }
            if (gen_isprime_u64((unsigned long long)p)) break;
        }
        gen_emit_num(p);
        return 0;
    }
    case 12: {  /* primes N：埃氏筛，N ≤ 200000 */
        if (argc < 2) { err("usage: primes <N>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 2 || v > 200000) { err("range 2..200000"); return 2; }
        static u8 sv[200001];
        for (long long i = 0; i <= v; i++) sv[i] = 1;
        sv[0] = sv[1] = 0;
        for (long long i = 2; i * i <= v; i++)
            if (sv[i]) for (long long j = i * i; j <= v; j += i) sv[j] = 0;
        long long c = 0;
        char b[16];
        for (long long i = 2; i <= v; i++) if (sv[i]) {
            i64_to_str(i, b, sizeof(b));
            out_str(STDOUT_FILENO, b);
            out_char(STDOUT_FILENO, ++c % 12 ? ' ' : '\n');
        }
        if (c % 12) out_char(STDOUT_FILENO, '\n');
        snprintf(b, sizeof(b), "%lld primes", c);
        out_line(STDOUT_FILENO, b);
        return 0;
    }
    case 13: {  /* factors：试除到 1e6，可完整分解 ≤ 1e12 */
        if (argc < 2) { err("usage: factors <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 2 || v > 1000000000000LL) { err("range 2..1e12"); return 2; }
        char b[64];
        i64_to_str(v, b, sizeof(b));
        out_str(STDOUT_FILENO, b); out_str(STDOUT_FILENO, " =");
        long long x = v; int first = 1;
        for (long long p = 2; p * p <= x; p++) {
            while (x % p == 0) {
                if (!first) out_str(STDOUT_FILENO, " x");
                else out_str(STDOUT_FILENO, " ");
                i64_to_str(p, b, sizeof(b));
                out_str(STDOUT_FILENO, b);
                first = 0;
                x /= p;
            }
        }
        if (x > 1) { out_str(STDOUT_FILENO, first ? " " : " x"); i64_to_str(x, b, sizeof(b)); out_str(STDOUT_FILENO, b); }
        out_char(STDOUT_FILENO, '\n');
        return 0;
    }
    case 14: {  /* sqrti: 精确整数平方根（向下取整） */
        if (argc < 2) { err("usage: sqrti <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 0) { err("n >= 0"); return 2; }
        unsigned long long x = (unsigned long long)v, r = 0, bit = 1ULL << 62;
        while (bit > x) bit >>= 2;
        while (bit) {
            if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
            else r >>= 1;
            bit >>= 2;
        }
        gen_emit_num((long long)r);
        return 0;
    }
    case 15: {  /* cbrti：二分整数立方根；(2^21)^3 = 2^63 ≥ 任何 i64，不溢出 */
        if (argc < 2) { err("usage: cbrti <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 0) { err("n >= 0 (real cube root of negatives not in range)"); return 2; }
        unsigned long long x = (unsigned long long)v;
        unsigned long long lo = 0, hi = 2097152ULL;
        while (lo < hi) {
            unsigned long long mid = lo + (hi - lo + 1) / 2;
            if (mid * mid * mid <= x) lo = mid;
            else hi = mid - 1;
        }
        gen_emit_num((long long)lo);
        return 0;
    }
    case 16: {  /* pow：快速幂，溢出诚实报错 */
        if (argc < 3) { err("usage: pow <b> <e>"); return 2; }
        long long bs = gen_num_arg(argc, argv, 1);
        long long e  = gen_num_arg(argc, argv, 2);
        if (e < 0) { err("e >= 0"); return 2; }
        if (e > 62 && (bs > 1 || bs < -1)) { err("overflow"); return 1; }
        unsigned __int128 acc = 1, base = (unsigned __int128)(bs < 0 ? -bs : bs);
        unsigned long long ee = (unsigned long long)e;
        int neg = bs < 0 && (e & 1);
        while (ee) {
            if (ee & 1) acc *= base;
            base *= base;
            if (acc > (unsigned __int128)0x7fffffffffffffffULL) { err("overflow"); return 1; }
            if (base > (unsigned __int128)0x7fffffffffffffffULL) base = 0x8000000000000000ULL; /* 只会再乘 0/1 */
            ee >>= 1;
        }
        if (acc > (unsigned __int128)0x7fffffffffffffffULL) { err("overflow"); return 1; }
        long long r = (long long)acc;
        gen_emit_num(neg ? -r : r);
        return 0;
    }
    case 17: {  /* modpow */
        if (argc < 4) { err("usage: modpow <b> <e> <m>"); return 2; }
        long long bs = gen_num_arg(argc, argv, 1);
        long long e  = gen_num_arg(argc, argv, 2);
        long long m  = gen_num_arg(argc, argv, 3);
        if (m <= 0 || e < 0) { err("need m >= 1, e >= 0"); return 2; }
        gen_emit_num((long long)gen_powmod((unsigned long long)bs, (unsigned long long)e, (unsigned long long)m));
        return 0;
    }
    case 18: {  /* fib ≤ 92 */
        if (argc < 2) { err("usage: fib <n>  (n <= 92)"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 0 || v > 92) { err("range 0..92"); return 2; }
        unsigned long long x = 0, y = 1;
        for (long long i = 0; i < v; i++) { unsigned long long t = x + y; x = y; y = t; }
        gen_emit_num((long long)x);
        return 0;
    }
    case 19: {  /* fac ≤ 20 */
        if (argc < 2) { err("usage: fac <n>  (n <= 20)"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 0 || v > 20) { err("range 0..20"); return 2; }
        unsigned long long r = 1;
        for (long long i = 2; i <= v; i++) r *= (unsigned long long)i;
        gen_emit_num((long long)r);
        return 0;
    }
    case 20: case 21: {  /* ncr / npr */
        if (argc < 3) { err("usage: %s <n> <r>", argv[0]); return 2; }
        long long n2 = gen_num_arg(argc, argv, 1);
        long long r2 = gen_num_arg(argc, argv, 2);
        if (n2 < 0 || r2 < 0 || r2 > n2) { err("need 0 <= r <= n"); return 2; }
        if (n2 > 62) { err("n <= 62"); return 2; }
        unsigned __int128 acc = 1;
        long long k = r2 < n2 - r2 ? r2 : n2 - r2;
        if (a == 20) {
            for (long long i = 1; i <= k; i++)
                acc = acc * (unsigned __int128)(n2 - k + i) / (unsigned __int128)i;
        } else {
            for (long long i = n2; i > n2 - r2; i--) acc *= (unsigned __int128)i;
        }
        if (acc > (unsigned __int128)0x7fffffffffffffffULL) { err("overflow"); return 1; }
        gen_emit_num((long long)acc);
        return 0;
    }
    case 22: {  /* digitsum */
        if (argc < 2) { err("usage: digitsum <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        unsigned long long x = (unsigned long long)(v < 0 ? -v : v);
        long long s = 0;
        while (x) { s += (long long)(x % 10); x /= 10; }
        gen_emit_num(s);
        return 0;
    }
    case 23: {  /* revnum */
        if (argc < 2) { err("usage: revnum <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        int neg = v < 0;
        unsigned long long x = (unsigned long long)(neg ? -v : v), r = 0;
        int of = 0;
        while (x) {
            if (r > (0x7fffffffffffffffULL - (x % 10)) / 10) { of = 1; break; }
            r = r * 10 + x % 10;
            x /= 10;
        }
        if (of) { err("reversed value overflows"); return 1; }
        gen_emit_num(neg ? -(long long)r : (long long)r);
        return 0;
    }
    case 24: {  /* ispalind（十进制回文） */
        if (argc < 2) { err("usage: ispalind <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        char b[32];
        i64_to_str(v, b, sizeof(b));
        usize l = strlen(b);
        int ok = 1;
        for (usize i = 0; i < l / 2; i++) if (b[i] != b[l - 1 - i]) { ok = 0; break; }
        out_line(STDOUT_FILENO, ok ? "yes" : "no");
        return 0;
    }
    case 25: {  /* log2i */
        if (argc < 2) { err("usage: log2i <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 1) { err("n >= 1"); return 2; }
        unsigned long long x = (unsigned long long)v;
        int r = 0;
        while ((x >>= 1)) r++;
        gen_emit_num(r);
        return 0;
    }
    case 26: {  /* nextpow2 */
        if (argc < 2) { err("usage: nextpow2 <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 1 || v > (1LL << 62)) { err("range 1..2^62"); return 2; }
        unsigned long long x = 1;
        while (x < (unsigned long long)v) x <<= 1;
        gen_emit_num((long long)x);
        return 0;
    }
    case 27: {  /* bitcount */
        if (argc < 2) { err("usage: bitcount <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        unsigned long long x = (unsigned long long)v;
        int c = 0;
        while (x) { x &= x - 1; c++; }
        gen_emit_num(c);
        return 0;
    }
    case 28: {  /* revbits（64 位） */
        if (argc < 2) { err("usage: revbits <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        unsigned long long x = (unsigned long long)v, r = 0;
        for (int i = 0; i < 64; i++) { r = (r << 1) | (x & 1); x >>= 1; }
        char b[32];
        gen_itoa_radix((long long)r, 16, b, sizeof(b));
        out_str(STDOUT_FILENO, "0x"); out_line(STDOUT_FILENO, b);
        return 0;
    }
    case 29: case 30: {  /* rol / ror 64 位 */
        if (argc < 3) { err("usage: %s <n> <k>", argv[0]); return 2; }
        v = gen_num_arg(argc, argv, 1);
        w = gen_num_arg(argc, argv, 2);
        unsigned long long x = (unsigned long long)v;
        int k = (int)(w & 63);
        unsigned long long r = a == 29 ? (x << k) | (x >> ((64 - k) & 63))
                                       : (x >> k) | (x << ((64 - k) & 63));
        char b[32];
        gen_itoa_radix((long long)r, 16, b, sizeof(b));
        out_str(STDOUT_FILENO, "0x"); out_line(STDOUT_FILENO, b);
        return 0;
    }
    case 31: {  /* base <num> <from> <to> */
        if (argc < 4) { err("usage: base <num> <from> <to>"); return 2; }
        long long f = gen_num_arg(argc, argv, 2), t = gen_num_arg(argc, argv, 3);
        if (f < 2 || f > 36 || t < 2 || t > 36) { err("radix 2..36"); return 2; }
        v = 0;
        if (!gen_parse_radix(argv[1], (int)f, &v)) { err("bad number for base %lld", f); return 2; }
        char b[76];
        gen_itoa_radix(v, (int)t, b, sizeof(b));
        out_line(STDOUT_FILENO, b);
        return 0;
    }
    case 32: gen_emit_num(gen_num_arg(argc, argv, 1) ^ (gen_num_arg(argc, argv, 1) >> 1)); return 0;
    case 33: {  /* ungray */
        if (argc < 2) { err("usage: ungray <n>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        unsigned long long g = (unsigned long long)v, r = 0;
        for (; g; g >>= 1) r ^= g;
        gen_emit_num((long long)r);
        return 0;
    }
    case 34: {  /* median（偶数个取偏小中位 + 说明） */
        static long long vals[4096];
        long long nn = 0;
        if (argc > 1) {
            for (int i = 1; i < argc && nn < 4096; i++) {
                if (!gen_parse_ll(argv[i], &v)) { err("bad number '%s'", argv[i]); return 2; }
                vals[nn++] = v;
            }
        } else {
            char *s = 0; usize sl2 = 0;
            if (slurp_fd(0, &s, &sl2) < 0) { err("read stdin failed"); return 1; }
            char *p = s;
            while (*p && nn < 4096) {
                while (*p && (is_space((unsigned char)*p) || *p == ',')) p++;
                if (!*p) break;
                char tok[40]; usize t = 0;
                while (*p && !is_space((unsigned char)*p) && *p != ',' && t + 1 < sizeof(tok)) tok[t++] = *p++;
                tok[t] = 0;
                if (!gen_parse_ll(tok, &v)) { err("bad number '%s'", tok); free(s); return 2; }
                vals[nn++] = v;
            }
            free(s);
        }
        if (!nn) { err("no numbers"); return 2; }
        for (long long i = 1; i < nn; i++) {   /* 插入排序 */
            long long k2 = vals[i], j = i - 1;
            while (j >= 0 && vals[j] > k2) { vals[j + 1] = vals[j]; j--; }
            vals[j + 1] = k2;
        }
        gen_emit_num(vals[(nn - 1) / 2]);
        if (nn % 2 == 0) out_line(STDOUT_FILENO, "(lower of the two middle values)");
        return 0;
    }
    case 35: {  /* xor 折叠 */
        if (argc < 2) { err("usage: xor <n...>"); return 2; }
        unsigned long long acc = 0;
        for (int i = 1; i < argc; i++) acc ^= (unsigned long long)gen_num_arg(argc, argv, i);
        char b[32];
        gen_itoa_radix((long long)acc, 16, b, sizeof(b));
        out_str(STDOUT_FILENO, "0x"); out_line(STDOUT_FILENO, b);
        return 0;
    }
    case 36: {  /* divmod */
        if (argc < 3) { err("usage: divmod <a> <b>"); return 2; }
        v = gen_num_arg(argc, argv, 1); w = gen_num_arg(argc, argv, 2);
        if (!w) { err("divide by zero"); return 2; }
        char b[96];
        snprintf(b, sizeof(b), "%lld %lld", v / w, v % w);
        out_line(STDOUT_FILENO, b);
        return 0;
    }
    default: err("internal: bad math op"); return 2;
    }
}

/* ---- 日期（全部 UTC，RTC 不可用就诚实报错） ---- */
static int fam_date(int argc, char **argv, int a, int b)
{
    (void)b;
    long long v;

    if (a == 1) {   /* today */
        u64 t = (u64)sys_rtc();
        if (!t) { err("cannot read the hardware clock (RTC unavailable)"); return 1; }
        long long y; int m, d;
        gen_civil_from_days((long long)(t / 86400), &y, &m, &d);
        char out[64];
        snprintf(out, sizeof(out), "%04lld-%02d-%02d UTC", y, m, d);
        out_line(STDOUT_FILENO, out);
        return 0;
    }
    if (a == 2) {   /* epoch */
        long long t = sys_time();
        if (t <= 0) { err("system clock unavailable"); return 1; }
        gen_emit_num(t);
        return 0;
    }
    if (a == 3) {   /* epoch2date */
        if (argc < 2) { err("usage: epoch2date <unix-seconds>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        if (v < 0) { err("seconds >= 0"); return 2; }
        long long y; int m, d;
        long long sec = v % 86400;
        gen_civil_from_days(v / 86400, &y, &m, &d);
        char out[80];
        snprintf(out, sizeof(out),
                 "%04lld-%02d-%02d %02lld:%02lld:%02lld UTC", y, m, d,
                 sec / 3600, (sec % 3600) / 60, sec % 60);
        out_line(STDOUT_FILENO, out);
        return 0;
    }
    if (a == 4) {   /* date2epoch Y M D [H M S] */
        if (argc < 4) { err("usage: date2epoch <Y> <M> <D> [H M S]"); return 2; }
        long long Y = gen_num_arg(argc, argv, 1);
        long long M = gen_num_arg(argc, argv, 2);
        long long D = gen_num_arg(argc, argv, 3);
        long long H = argc > 4 ? gen_num_arg(argc, argv, 4) : 0;
        long long MI = argc > 5 ? gen_num_arg(argc, argv, 5) : 0;
        long long S = argc > 6 ? gen_num_arg(argc, argv, 6) : 0;
        if (M < 1 || M > 12 || D < 1 || D > 31 || H < 0 || H > 23 ||
            MI < 0 || MI > 59 || S < 0 || S > 59) { err("bad date/time"); return 2; }
        gen_emit_num(gen_days_from_civil(Y, (int)M, (int)D) * 86400 + H * 3600 + MI * 60 + S);
        return 0;
    }
    if (a == 5) {   /* leap */
        if (argc < 2) { err("usage: leap <year>"); return 2; }
        v = gen_num_arg(argc, argv, 1);
        out_line(STDOUT_FILENO, gen_leap(v) ? "yes" : "no");
        return 0;
    }
    if (a == 6) {   /* daysin */
        if (argc < 3) { err("usage: daysin <month> <year>"); return 2; }
        long long M = gen_num_arg(argc, argv, 1), Y = gen_num_arg(argc, argv, 2);
        if (M < 1 || M > 12) { err("month 1..12"); return 2; }
        static const int md[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
        gen_emit_num(M == 2 && gen_leap(Y) ? 29 : md[M - 1]);
        return 0;
    }
    if (a == 7) {   /* weekday */
        if (argc < 4) { err("usage: weekday <Y> <M> <D>"); return 2; }
        long long Y = gen_num_arg(argc, argv, 1);
        long long M = gen_num_arg(argc, argv, 2);
        long long D = gen_num_arg(argc, argv, 3);
        if (M < 1 || M > 12 || D < 1 || D > 31) { err("bad date"); return 2; }
        static const char *wd[7] = {"Sunday","Monday","Tuesday","Wednesday",
                                    "Thursday","Friday","Saturday"};
        out_line(STDOUT_FILENO, wd[gen_weekday(Y, (int)M, (int)D)]);
        return 0;
    }
    if (a == 8) {   /* jday */
        if (argc < 4) { err("usage: jday <Y> <M> <D>"); return 2; }
        long long Y = gen_num_arg(argc, argv, 1);
        long long M = gen_num_arg(argc, argv, 2);
        long long D = gen_num_arg(argc, argv, 3);
        if (M < 1 || M > 12 || D < 1 || D > 31) { err("bad date"); return 2; }
        gen_emit_num(gen_days_from_civil(Y, (int)M, (int)D) -
                     gen_days_from_civil(Y, 1, 1) + 1);
        return 0;
    }
    err("internal: bad date op");
    return 2;
}

/* ---- 系统信息（每个值都来自真实 syscall，没有编造） ---- */
static int fam_sys(int argc, char **argv, int a, int b)
{
    (void)argc; (void)argv; (void)b;
    switch (a) {
    case 1: gen_emit_num(g_uid); return 0;
    case 2: out_line(STDOUT_FILENO, g_user ? g_user : "root"); return 0;
    case 3: gen_emit_num(sys_getpid()); return 0;
    case 4: {
        static reynux_proc ps[REYNUX_PROC_MAX];
        long n = sys_proclist(ps, REYNUX_PROC_MAX);
        if (n < 0) { err("cannot get the process list"); return 1; }
        int me = (int)sys_getpid();
        for (long i = 0; i < n; i++)
            if ((int)ps[i].pid == me) { gen_emit_num(ps[i].ppid); return 0; }
        err("self not in process list");
        return 1;
    }
    case 5: out_line(STDOUT_FILENO, g_hostname ? g_hostname : REYAI_HOSTNAME); return 0;
    case 6: out_line(STDOUT_FILENO, "x86_64"); return 0;
    case 7: out_line(STDOUT_FILENO, REYAI_KERNEL); return 0;
    case 8: out_line(STDOUT_FILENO, "/bin/sh"); return 0;
    case 9: out_line(STDOUT_FILENO, g_home ? g_home : "/root"); return 0;
    case 10: out_line(STDOUT_FILENO, fs_getcwd()); return 0;
    case 11: case 12: {
        reynux_info info;
        memset(&info, 0, sizeof(info));
        sys_getinfo(&info);
        gen_emit_num((long long)(a == 11 ? info.mem_total : info.mem_free));
        return 0;
    }
    case 13: {
        reynux_info info;
        memset(&info, 0, sizeof(info));
        sys_getinfo(&info);
        gen_emit_num((long long)(info.uptime_ns / 1000000000ULL));
        return 0;
    }
    case 14: {
        static reynux_proc ps[REYNUX_PROC_MAX];
        long n = sys_proclist(ps, REYNUX_PROC_MAX);
        if (n < 0) { err("cannot get the process list"); return 1; }
        gen_emit_num(n);
        return 0;
    }
    case 15: {
        reynux_info info;
        memset(&info, 0, sizeof(info));
        sys_getinfo(&info);
        gen_emit_num(info.ncpus);
        return 0;
    }
    case 16: {
        char b[80];
        snprintf(b, sizeof(b), "%s %s%s", REYAI_OS_NAME, REYAI_VERSION, REYAI_EDITION);
        out_line(STDOUT_FILENO, b);
        return 0;
    }
    case 17: {
        reynux_pci pci[32];
        long n = sys_pci_list(pci, 32);
        if (n < 0) { err("pci list unavailable"); return 1; }
        gen_emit_num(n);
        return 0;
    }
    case 18: {
        reynux_netif ni;
        int c = 0;
        for (int i = 0; i < 16; i++) {
            memset(&ni, 0, sizeof(ni));
            if (sys_netif(i, &ni) < 0) break;
            c++;
        }
        gen_emit_num(c);
        return 0;
    }
    default: err("internal: bad sys op"); return 2;
    }
}

/* ---- 文件查询/谓词（退出码同样诚实：0 = 是，1 = 否） ---- */
static int fam_file(int argc, char **argv, int a, int b)
{
    (void)b;
    if (argc < 2) { err("usage: %s <path>", argv[0]); return 2; }
    const char *p = argv[1];
    const char *base = path_base(p);

    switch (a) {
    case 1: case 2: {
        int ok = (a == 1) ? fs_isfile(p) : fs_isdir(p);
        out_line(STDOUT_FILENO, ok ? "yes" : "no");
        return ok ? 0 : 1;
    }
    case 3: {
        if (!fs_isfile(p)) { err("'%s': not a file", p); return 2; }
        long long sz = fs_size(p);
        out_line(STDOUT_FILENO, sz == 0 ? "yes" : "no");
        return sz == 0 ? 0 : 1;
    }
    case 4: {
        long long sz = fs_size(p);
        if (sz < 0) { err("'%s': not found", p); return 2; }
        gen_emit_num(sz);
        return 0;
    }
    case 5: {   /* fext */
        const char *dot = 0;
        for (const char *q = base; *q; q++) if (*q == '.') dot = q;
        out_line(STDOUT_FILENO, dot && dot != base ? dot + 1 : "");
        return 0;
    }
    case 6: {   /* fbase: 去掉扩展名的基名 */
        char nb[PATH_MAX];
        strlcpy(nb, base, sizeof(nb));
        char *dot = 0;
        for (char *q = nb; *q; q++) if (*q == '.') dot = q;
        if (dot && dot != nb) *dot = 0;
        out_line(STDOUT_FILENO, nb);
        return 0;
    }
    case 7: {
        char d[PATH_MAX];
        path_dir(d, sizeof(d), p);
        out_line(STDOUT_FILENO, d);
        return 0;
    }
    case 8: {
        char ab[PATH_MAX];
        fs_abs_into(ab, sizeof(ab), p);
        out_line(STDOUT_FILENO, ab);
        return 0;
    }
    case 9: case 10: case 11: {
        u64 size = 0; int type = 0; u32 mode = 0; u64 nl = 0;
        if (a == 9) {
            if (sys_fstat(p, &size, &type) < 0) { err("'%s': not found", p); return 2; }
            out_line(STDOUT_FILENO, vn_type_name(type));
            return 0;
        }
        if (sys_statx(p, &size, &type, &mode, &nl) < 0) { err("'%s': not found", p); return 2; }
        if (a == 10) {
            char b2[16];
            gen_itoa_radix((long long)(mode & 07777), 8, b2, sizeof(b2));
            out_line(STDOUT_FILENO, b2);
        } else {
            gen_emit_num((long long)nl);
        }
        return 0;
    }
    case 12: {
        if (!fs_isdir(p)) { err("'%s': not a directory", p); return 2; }
        gen_emit_num(fs_count(p));
        return 0;
    }
    default: err("internal: bad file op"); return 2;
    }
}
static const gtool GEN_TOOLS[] = {
    {"mm2cm", 0, 0, 1, "", "mm2cm <v>"},
    {"mm2m", 0, 0, 2, "", "mm2m <v>"},
    {"mm2km", 0, 0, 3, "", "mm2km <v>"},
    {"mm2in", 0, 0, 4, "", "mm2in <v>"},
    {"mm2ft", 0, 0, 5, "", "mm2ft <v>"},
    {"mm2yd", 0, 0, 6, "", "mm2yd <v>"},
    {"mm2mi", 0, 0, 7, "", "mm2mi <v>"},
    {"mm2nmi", 0, 0, 8, "", "mm2nmi <v>"},
    {"mm2fathom", 0, 0, 9, "", "mm2fathom <v>"},
    {"mm2cable", 0, 0, 10, "", "mm2cable <v>"},
    {"mm2league", 0, 0, 11, "", "mm2league <v>"},
    {"mm2mil", 0, 0, 12, "", "mm2mil <v>"},
    {"mm2au", 0, 0, 13, "", "mm2au <v>"},
    {"mm2ly", 0, 0, 14, "", "mm2ly <v>"},
    {"cm2mm", 0, 1, 0, "", "cm2mm <v>"},
    {"cm2m", 0, 1, 2, "", "cm2m <v>"},
    {"cm2km", 0, 1, 3, "", "cm2km <v>"},
    {"cm2in", 0, 1, 4, "", "cm2in <v>"},
    {"cm2ft", 0, 1, 5, "", "cm2ft <v>"},
    {"cm2yd", 0, 1, 6, "", "cm2yd <v>"},
    {"cm2mi", 0, 1, 7, "", "cm2mi <v>"},
    {"cm2nmi", 0, 1, 8, "", "cm2nmi <v>"},
    {"cm2fathom", 0, 1, 9, "", "cm2fathom <v>"},
    {"cm2cable", 0, 1, 10, "", "cm2cable <v>"},
    {"cm2league", 0, 1, 11, "", "cm2league <v>"},
    {"cm2mil", 0, 1, 12, "", "cm2mil <v>"},
    {"cm2au", 0, 1, 13, "", "cm2au <v>"},
    {"cm2ly", 0, 1, 14, "", "cm2ly <v>"},
    {"m2mm", 0, 2, 0, "", "m2mm <v>"},
    {"m2cm", 0, 2, 1, "", "m2cm <v>"},
    {"m2km", 0, 2, 3, "", "m2km <v>"},
    {"m2in", 0, 2, 4, "", "m2in <v>"},
    {"m2ft", 0, 2, 5, "", "m2ft <v>"},
    {"m2yd", 0, 2, 6, "", "m2yd <v>"},
    {"m2mi", 0, 2, 7, "", "m2mi <v>"},
    {"m2nmi", 0, 2, 8, "", "m2nmi <v>"},
    {"m2fathom", 0, 2, 9, "", "m2fathom <v>"},
    {"m2cable", 0, 2, 10, "", "m2cable <v>"},
    {"m2league", 0, 2, 11, "", "m2league <v>"},
    {"m2mil", 0, 2, 12, "", "m2mil <v>"},
    {"m2au", 0, 2, 13, "", "m2au <v>"},
    {"m2ly", 0, 2, 14, "", "m2ly <v>"},
    {"km2mm", 0, 3, 0, "", "km2mm <v>"},
    {"km2cm", 0, 3, 1, "", "km2cm <v>"},
    {"km2m", 0, 3, 2, "", "km2m <v>"},
    {"km2in", 0, 3, 4, "", "km2in <v>"},
    {"km2ft", 0, 3, 5, "", "km2ft <v>"},
    {"km2yd", 0, 3, 6, "", "km2yd <v>"},
    {"km2mi", 0, 3, 7, "", "km2mi <v>"},
    {"km2nmi", 0, 3, 8, "", "km2nmi <v>"},
    {"km2fathom", 0, 3, 9, "", "km2fathom <v>"},
    {"km2cable", 0, 3, 10, "", "km2cable <v>"},
    {"km2league", 0, 3, 11, "", "km2league <v>"},
    {"km2mil", 0, 3, 12, "", "km2mil <v>"},
    {"km2au", 0, 3, 13, "", "km2au <v>"},
    {"km2ly", 0, 3, 14, "", "km2ly <v>"},
    {"in2mm", 0, 4, 0, "", "in2mm <v>"},
    {"in2cm", 0, 4, 1, "", "in2cm <v>"},
    {"in2m", 0, 4, 2, "", "in2m <v>"},
    {"in2km", 0, 4, 3, "", "in2km <v>"},
    {"in2ft", 0, 4, 5, "", "in2ft <v>"},
    {"in2yd", 0, 4, 6, "", "in2yd <v>"},
    {"in2mi", 0, 4, 7, "", "in2mi <v>"},
    {"in2nmi", 0, 4, 8, "", "in2nmi <v>"},
    {"in2fathom", 0, 4, 9, "", "in2fathom <v>"},
    {"in2cable", 0, 4, 10, "", "in2cable <v>"},
    {"in2league", 0, 4, 11, "", "in2league <v>"},
    {"in2mil", 0, 4, 12, "", "in2mil <v>"},
    {"in2au", 0, 4, 13, "", "in2au <v>"},
    {"in2ly", 0, 4, 14, "", "in2ly <v>"},
    {"ft2mm", 0, 5, 0, "", "ft2mm <v>"},
    {"ft2cm", 0, 5, 1, "", "ft2cm <v>"},
    {"ft2m", 0, 5, 2, "", "ft2m <v>"},
    {"ft2km", 0, 5, 3, "", "ft2km <v>"},
    {"ft2in", 0, 5, 4, "", "ft2in <v>"},
    {"ft2yd", 0, 5, 6, "", "ft2yd <v>"},
    {"ft2mi", 0, 5, 7, "", "ft2mi <v>"},
    {"ft2nmi", 0, 5, 8, "", "ft2nmi <v>"},
    {"ft2fathom", 0, 5, 9, "", "ft2fathom <v>"},
    {"ft2cable", 0, 5, 10, "", "ft2cable <v>"},
    {"ft2league", 0, 5, 11, "", "ft2league <v>"},
    {"ft2mil", 0, 5, 12, "", "ft2mil <v>"},
    {"ft2au", 0, 5, 13, "", "ft2au <v>"},
    {"ft2ly", 0, 5, 14, "", "ft2ly <v>"},
    {"yd2mm", 0, 6, 0, "", "yd2mm <v>"},
    {"yd2cm", 0, 6, 1, "", "yd2cm <v>"},
    {"yd2m", 0, 6, 2, "", "yd2m <v>"},
    {"yd2km", 0, 6, 3, "", "yd2km <v>"},
    {"yd2in", 0, 6, 4, "", "yd2in <v>"},
    {"yd2ft", 0, 6, 5, "", "yd2ft <v>"},
    {"yd2mi", 0, 6, 7, "", "yd2mi <v>"},
    {"yd2nmi", 0, 6, 8, "", "yd2nmi <v>"},
    {"yd2fathom", 0, 6, 9, "", "yd2fathom <v>"},
    {"yd2cable", 0, 6, 10, "", "yd2cable <v>"},
    {"yd2league", 0, 6, 11, "", "yd2league <v>"},
    {"yd2mil", 0, 6, 12, "", "yd2mil <v>"},
    {"yd2au", 0, 6, 13, "", "yd2au <v>"},
    {"yd2ly", 0, 6, 14, "", "yd2ly <v>"},
    {"mi2mm", 0, 7, 0, "", "mi2mm <v>"},
    {"mi2cm", 0, 7, 1, "", "mi2cm <v>"},
    {"mi2m", 0, 7, 2, "", "mi2m <v>"},
    {"mi2km", 0, 7, 3, "", "mi2km <v>"},
    {"mi2in", 0, 7, 4, "", "mi2in <v>"},
    {"mi2ft", 0, 7, 5, "", "mi2ft <v>"},
    {"mi2yd", 0, 7, 6, "", "mi2yd <v>"},
    {"mi2nmi", 0, 7, 8, "", "mi2nmi <v>"},
    {"mi2fathom", 0, 7, 9, "", "mi2fathom <v>"},
    {"mi2cable", 0, 7, 10, "", "mi2cable <v>"},
    {"mi2league", 0, 7, 11, "", "mi2league <v>"},
    {"mi2mil", 0, 7, 12, "", "mi2mil <v>"},
    {"mi2au", 0, 7, 13, "", "mi2au <v>"},
    {"mi2ly", 0, 7, 14, "", "mi2ly <v>"},
    {"nmi2mm", 0, 8, 0, "", "nmi2mm <v>"},
    {"nmi2cm", 0, 8, 1, "", "nmi2cm <v>"},
    {"nmi2m", 0, 8, 2, "", "nmi2m <v>"},
    {"nmi2km", 0, 8, 3, "", "nmi2km <v>"},
    {"nmi2in", 0, 8, 4, "", "nmi2in <v>"},
    {"nmi2ft", 0, 8, 5, "", "nmi2ft <v>"},
    {"nmi2yd", 0, 8, 6, "", "nmi2yd <v>"},
    {"nmi2mi", 0, 8, 7, "", "nmi2mi <v>"},
    {"nmi2fathom", 0, 8, 9, "", "nmi2fathom <v>"},
    {"nmi2cable", 0, 8, 10, "", "nmi2cable <v>"},
    {"nmi2league", 0, 8, 11, "", "nmi2league <v>"},
    {"nmi2mil", 0, 8, 12, "", "nmi2mil <v>"},
    {"nmi2au", 0, 8, 13, "", "nmi2au <v>"},
    {"nmi2ly", 0, 8, 14, "", "nmi2ly <v>"},
    {"fathom2mm", 0, 9, 0, "", "fathom2mm <v>"},
    {"fathom2cm", 0, 9, 1, "", "fathom2cm <v>"},
    {"fathom2m", 0, 9, 2, "", "fathom2m <v>"},
    {"fathom2km", 0, 9, 3, "", "fathom2km <v>"},
    {"fathom2in", 0, 9, 4, "", "fathom2in <v>"},
    {"fathom2ft", 0, 9, 5, "", "fathom2ft <v>"},
    {"fathom2yd", 0, 9, 6, "", "fathom2yd <v>"},
    {"fathom2mi", 0, 9, 7, "", "fathom2mi <v>"},
    {"fathom2nmi", 0, 9, 8, "", "fathom2nmi <v>"},
    {"fathom2cable", 0, 9, 10, "", "fathom2cable <v>"},
    {"fathom2league", 0, 9, 11, "", "fathom2league <v>"},
    {"fathom2mil", 0, 9, 12, "", "fathom2mil <v>"},
    {"fathom2au", 0, 9, 13, "", "fathom2au <v>"},
    {"fathom2ly", 0, 9, 14, "", "fathom2ly <v>"},
    {"cable2mm", 0, 10, 0, "", "cable2mm <v>"},
    {"cable2cm", 0, 10, 1, "", "cable2cm <v>"},
    {"cable2m", 0, 10, 2, "", "cable2m <v>"},
    {"cable2km", 0, 10, 3, "", "cable2km <v>"},
    {"cable2in", 0, 10, 4, "", "cable2in <v>"},
    {"cable2ft", 0, 10, 5, "", "cable2ft <v>"},
    {"cable2yd", 0, 10, 6, "", "cable2yd <v>"},
    {"cable2mi", 0, 10, 7, "", "cable2mi <v>"},
    {"cable2nmi", 0, 10, 8, "", "cable2nmi <v>"},
    {"cable2fathom", 0, 10, 9, "", "cable2fathom <v>"},
    {"cable2league", 0, 10, 11, "", "cable2league <v>"},
    {"cable2mil", 0, 10, 12, "", "cable2mil <v>"},
    {"cable2au", 0, 10, 13, "", "cable2au <v>"},
    {"cable2ly", 0, 10, 14, "", "cable2ly <v>"},
    {"league2mm", 0, 11, 0, "", "league2mm <v>"},
    {"league2cm", 0, 11, 1, "", "league2cm <v>"},
    {"league2m", 0, 11, 2, "", "league2m <v>"},
    {"league2km", 0, 11, 3, "", "league2km <v>"},
    {"league2in", 0, 11, 4, "", "league2in <v>"},
    {"league2ft", 0, 11, 5, "", "league2ft <v>"},
    {"league2yd", 0, 11, 6, "", "league2yd <v>"},
    {"league2mi", 0, 11, 7, "", "league2mi <v>"},
    {"league2nmi", 0, 11, 8, "", "league2nmi <v>"},
    {"league2fathom", 0, 11, 9, "", "league2fathom <v>"},
    {"league2cable", 0, 11, 10, "", "league2cable <v>"},
    {"league2mil", 0, 11, 12, "", "league2mil <v>"},
    {"league2au", 0, 11, 13, "", "league2au <v>"},
    {"league2ly", 0, 11, 14, "", "league2ly <v>"},
    {"mil2mm", 0, 12, 0, "", "mil2mm <v>"},
    {"mil2cm", 0, 12, 1, "", "mil2cm <v>"},
    {"mil2m", 0, 12, 2, "", "mil2m <v>"},
    {"mil2km", 0, 12, 3, "", "mil2km <v>"},
    {"mil2in", 0, 12, 4, "", "mil2in <v>"},
    {"mil2ft", 0, 12, 5, "", "mil2ft <v>"},
    {"mil2yd", 0, 12, 6, "", "mil2yd <v>"},
    {"mil2mi", 0, 12, 7, "", "mil2mi <v>"},
    {"mil2nmi", 0, 12, 8, "", "mil2nmi <v>"},
    {"mil2fathom", 0, 12, 9, "", "mil2fathom <v>"},
    {"mil2cable", 0, 12, 10, "", "mil2cable <v>"},
    {"mil2league", 0, 12, 11, "", "mil2league <v>"},
    {"mil2au", 0, 12, 13, "", "mil2au <v>"},
    {"mil2ly", 0, 12, 14, "", "mil2ly <v>"},
    {"au2mm", 0, 13, 0, "", "au2mm <v>"},
    {"au2cm", 0, 13, 1, "", "au2cm <v>"},
    {"au2m", 0, 13, 2, "", "au2m <v>"},
    {"au2km", 0, 13, 3, "", "au2km <v>"},
    {"au2in", 0, 13, 4, "", "au2in <v>"},
    {"au2ft", 0, 13, 5, "", "au2ft <v>"},
    {"au2yd", 0, 13, 6, "", "au2yd <v>"},
    {"au2mi", 0, 13, 7, "", "au2mi <v>"},
    {"au2nmi", 0, 13, 8, "", "au2nmi <v>"},
    {"au2fathom", 0, 13, 9, "", "au2fathom <v>"},
    {"au2cable", 0, 13, 10, "", "au2cable <v>"},
    {"au2league", 0, 13, 11, "", "au2league <v>"},
    {"au2mil", 0, 13, 12, "", "au2mil <v>"},
    {"au2ly", 0, 13, 14, "", "au2ly <v>"},
    {"ly2mm", 0, 14, 0, "", "ly2mm <v>"},
    {"ly2cm", 0, 14, 1, "", "ly2cm <v>"},
    {"ly2m", 0, 14, 2, "", "ly2m <v>"},
    {"ly2km", 0, 14, 3, "", "ly2km <v>"},
    {"ly2in", 0, 14, 4, "", "ly2in <v>"},
    {"ly2ft", 0, 14, 5, "", "ly2ft <v>"},
    {"ly2yd", 0, 14, 6, "", "ly2yd <v>"},
    {"ly2mi", 0, 14, 7, "", "ly2mi <v>"},
    {"ly2nmi", 0, 14, 8, "", "ly2nmi <v>"},
    {"ly2fathom", 0, 14, 9, "", "ly2fathom <v>"},
    {"ly2cable", 0, 14, 10, "", "ly2cable <v>"},
    {"ly2league", 0, 14, 11, "", "ly2league <v>"},
    {"ly2mil", 0, 14, 12, "", "ly2mil <v>"},
    {"ly2au", 0, 14, 13, "", "ly2au <v>"},
    {"bit2B", 0, 15, 16, "", "bit2B <v>"},
    {"bit2KB", 0, 15, 17, "", "bit2KB <v>"},
    {"bit2MB", 0, 15, 18, "", "bit2MB <v>"},
    {"bit2GB", 0, 15, 19, "", "bit2GB <v>"},
    {"bit2TB", 0, 15, 20, "", "bit2TB <v>"},
    {"bit2KiB", 0, 15, 21, "", "bit2KiB <v>"},
    {"bit2MiB", 0, 15, 22, "", "bit2MiB <v>"},
    {"bit2GiB", 0, 15, 23, "", "bit2GiB <v>"},
    {"bit2TiB", 0, 15, 24, "", "bit2TiB <v>"},
    {"B2bit", 0, 16, 15, "", "B2bit <v>"},
    {"B2KB", 0, 16, 17, "", "B2KB <v>"},
    {"B2MB", 0, 16, 18, "", "B2MB <v>"},
    {"B2GB", 0, 16, 19, "", "B2GB <v>"},
    {"B2TB", 0, 16, 20, "", "B2TB <v>"},
    {"B2KiB", 0, 16, 21, "", "B2KiB <v>"},
    {"B2MiB", 0, 16, 22, "", "B2MiB <v>"},
    {"B2GiB", 0, 16, 23, "", "B2GiB <v>"},
    {"B2TiB", 0, 16, 24, "", "B2TiB <v>"},
    {"KB2bit", 0, 17, 15, "", "KB2bit <v>"},
    {"KB2B", 0, 17, 16, "", "KB2B <v>"},
    {"KB2MB", 0, 17, 18, "", "KB2MB <v>"},
    {"KB2GB", 0, 17, 19, "", "KB2GB <v>"},
    {"KB2TB", 0, 17, 20, "", "KB2TB <v>"},
    {"KB2KiB", 0, 17, 21, "", "KB2KiB <v>"},
    {"KB2MiB", 0, 17, 22, "", "KB2MiB <v>"},
    {"KB2GiB", 0, 17, 23, "", "KB2GiB <v>"},
    {"KB2TiB", 0, 17, 24, "", "KB2TiB <v>"},
    {"MB2bit", 0, 18, 15, "", "MB2bit <v>"},
    {"MB2B", 0, 18, 16, "", "MB2B <v>"},
    {"MB2KB", 0, 18, 17, "", "MB2KB <v>"},
    {"MB2GB", 0, 18, 19, "", "MB2GB <v>"},
    {"MB2TB", 0, 18, 20, "", "MB2TB <v>"},
    {"MB2KiB", 0, 18, 21, "", "MB2KiB <v>"},
    {"MB2MiB", 0, 18, 22, "", "MB2MiB <v>"},
    {"MB2GiB", 0, 18, 23, "", "MB2GiB <v>"},
    {"MB2TiB", 0, 18, 24, "", "MB2TiB <v>"},
    {"GB2bit", 0, 19, 15, "", "GB2bit <v>"},
    {"GB2B", 0, 19, 16, "", "GB2B <v>"},
    {"GB2KB", 0, 19, 17, "", "GB2KB <v>"},
    {"GB2MB", 0, 19, 18, "", "GB2MB <v>"},
    {"GB2TB", 0, 19, 20, "", "GB2TB <v>"},
    {"GB2KiB", 0, 19, 21, "", "GB2KiB <v>"},
    {"GB2MiB", 0, 19, 22, "", "GB2MiB <v>"},
    {"GB2GiB", 0, 19, 23, "", "GB2GiB <v>"},
    {"GB2TiB", 0, 19, 24, "", "GB2TiB <v>"},
    {"TB2bit", 0, 20, 15, "", "TB2bit <v>"},
    {"TB2B", 0, 20, 16, "", "TB2B <v>"},
    {"TB2KB", 0, 20, 17, "", "TB2KB <v>"},
    {"TB2MB", 0, 20, 18, "", "TB2MB <v>"},
    {"TB2GB", 0, 20, 19, "", "TB2GB <v>"},
    {"TB2KiB", 0, 20, 21, "", "TB2KiB <v>"},
    {"TB2MiB", 0, 20, 22, "", "TB2MiB <v>"},
    {"TB2GiB", 0, 20, 23, "", "TB2GiB <v>"},
    {"TB2TiB", 0, 20, 24, "", "TB2TiB <v>"},
    {"KiB2bit", 0, 21, 15, "", "KiB2bit <v>"},
    {"KiB2B", 0, 21, 16, "", "KiB2B <v>"},
    {"KiB2KB", 0, 21, 17, "", "KiB2KB <v>"},
    {"KiB2MB", 0, 21, 18, "", "KiB2MB <v>"},
    {"KiB2GB", 0, 21, 19, "", "KiB2GB <v>"},
    {"KiB2TB", 0, 21, 20, "", "KiB2TB <v>"},
    {"KiB2MiB", 0, 21, 22, "", "KiB2MiB <v>"},
    {"KiB2GiB", 0, 21, 23, "", "KiB2GiB <v>"},
    {"KiB2TiB", 0, 21, 24, "", "KiB2TiB <v>"},
    {"MiB2bit", 0, 22, 15, "", "MiB2bit <v>"},
    {"MiB2B", 0, 22, 16, "", "MiB2B <v>"},
    {"MiB2KB", 0, 22, 17, "", "MiB2KB <v>"},
    {"MiB2MB", 0, 22, 18, "", "MiB2MB <v>"},
    {"MiB2GB", 0, 22, 19, "", "MiB2GB <v>"},
    {"MiB2TB", 0, 22, 20, "", "MiB2TB <v>"},
    {"MiB2KiB", 0, 22, 21, "", "MiB2KiB <v>"},
    {"MiB2GiB", 0, 22, 23, "", "MiB2GiB <v>"},
    {"MiB2TiB", 0, 22, 24, "", "MiB2TiB <v>"},
    {"GiB2bit", 0, 23, 15, "", "GiB2bit <v>"},
    {"GiB2B", 0, 23, 16, "", "GiB2B <v>"},
    {"GiB2KB", 0, 23, 17, "", "GiB2KB <v>"},
    {"GiB2MB", 0, 23, 18, "", "GiB2MB <v>"},
    {"GiB2GB", 0, 23, 19, "", "GiB2GB <v>"},
    {"GiB2TB", 0, 23, 20, "", "GiB2TB <v>"},
    {"GiB2KiB", 0, 23, 21, "", "GiB2KiB <v>"},
    {"GiB2MiB", 0, 23, 22, "", "GiB2MiB <v>"},
    {"GiB2TiB", 0, 23, 24, "", "GiB2TiB <v>"},
    {"TiB2bit", 0, 24, 15, "", "TiB2bit <v>"},
    {"TiB2B", 0, 24, 16, "", "TiB2B <v>"},
    {"TiB2KB", 0, 24, 17, "", "TiB2KB <v>"},
    {"TiB2MB", 0, 24, 18, "", "TiB2MB <v>"},
    {"TiB2GB", 0, 24, 19, "", "TiB2GB <v>"},
    {"TiB2TB", 0, 24, 20, "", "TiB2TB <v>"},
    {"TiB2KiB", 0, 24, 21, "", "TiB2KiB <v>"},
    {"TiB2MiB", 0, 24, 22, "", "TiB2MiB <v>"},
    {"TiB2GiB", 0, 24, 23, "", "TiB2GiB <v>"},
    {"mg2g", 0, 25, 26, "", "mg2g <v>"},
    {"mg2kg", 0, 25, 27, "", "mg2kg <v>"},
    {"mg2t", 0, 25, 28, "", "mg2t <v>"},
    {"mg2oz", 0, 25, 29, "", "mg2oz <v>"},
    {"mg2lb", 0, 25, 30, "", "mg2lb <v>"},
    {"mg2st", 0, 25, 31, "", "mg2st <v>"},
    {"mg2tonus", 0, 25, 32, "", "mg2tonus <v>"},
    {"g2mg", 0, 26, 25, "", "g2mg <v>"},
    {"g2kg", 0, 26, 27, "", "g2kg <v>"},
    {"g2t", 0, 26, 28, "", "g2t <v>"},
    {"g2oz", 0, 26, 29, "", "g2oz <v>"},
    {"g2lb", 0, 26, 30, "", "g2lb <v>"},
    {"g2st", 0, 26, 31, "", "g2st <v>"},
    {"g2tonus", 0, 26, 32, "", "g2tonus <v>"},
    {"kg2mg", 0, 27, 25, "", "kg2mg <v>"},
    {"kg2g", 0, 27, 26, "", "kg2g <v>"},
    {"kg2t", 0, 27, 28, "", "kg2t <v>"},
    {"kg2oz", 0, 27, 29, "", "kg2oz <v>"},
    {"kg2lb", 0, 27, 30, "", "kg2lb <v>"},
    {"kg2st", 0, 27, 31, "", "kg2st <v>"},
    {"kg2tonus", 0, 27, 32, "", "kg2tonus <v>"},
    {"t2mg", 0, 28, 25, "", "t2mg <v>"},
    {"t2g", 0, 28, 26, "", "t2g <v>"},
    {"t2kg", 0, 28, 27, "", "t2kg <v>"},
    {"t2oz", 0, 28, 29, "", "t2oz <v>"},
    {"t2lb", 0, 28, 30, "", "t2lb <v>"},
    {"t2st", 0, 28, 31, "", "t2st <v>"},
    {"t2tonus", 0, 28, 32, "", "t2tonus <v>"},
    {"oz2mg", 0, 29, 25, "", "oz2mg <v>"},
    {"oz2g", 0, 29, 26, "", "oz2g <v>"},
    {"oz2kg", 0, 29, 27, "", "oz2kg <v>"},
    {"oz2t", 0, 29, 28, "", "oz2t <v>"},
    {"oz2lb", 0, 29, 30, "", "oz2lb <v>"},
    {"oz2st", 0, 29, 31, "", "oz2st <v>"},
    {"oz2tonus", 0, 29, 32, "", "oz2tonus <v>"},
    {"lb2mg", 0, 30, 25, "", "lb2mg <v>"},
    {"lb2g", 0, 30, 26, "", "lb2g <v>"},
    {"lb2kg", 0, 30, 27, "", "lb2kg <v>"},
    {"lb2t", 0, 30, 28, "", "lb2t <v>"},
    {"lb2oz", 0, 30, 29, "", "lb2oz <v>"},
    {"lb2st", 0, 30, 31, "", "lb2st <v>"},
    {"lb2tonus", 0, 30, 32, "", "lb2tonus <v>"},
    {"st2mg", 0, 31, 25, "", "st2mg <v>"},
    {"st2g", 0, 31, 26, "", "st2g <v>"},
    {"st2kg", 0, 31, 27, "", "st2kg <v>"},
    {"st2t", 0, 31, 28, "", "st2t <v>"},
    {"st2oz", 0, 31, 29, "", "st2oz <v>"},
    {"st2lb", 0, 31, 30, "", "st2lb <v>"},
    {"st2tonus", 0, 31, 32, "", "st2tonus <v>"},
    {"tonus2mg", 0, 32, 25, "", "tonus2mg <v>"},
    {"tonus2g", 0, 32, 26, "", "tonus2g <v>"},
    {"tonus2kg", 0, 32, 27, "", "tonus2kg <v>"},
    {"tonus2t", 0, 32, 28, "", "tonus2t <v>"},
    {"tonus2oz", 0, 32, 29, "", "tonus2oz <v>"},
    {"tonus2lb", 0, 32, 30, "", "tonus2lb <v>"},
    {"tonus2st", 0, 32, 31, "", "tonus2st <v>"},
    {"ms2s", 0, 33, 34, "", "ms2s <v>"},
    {"ms2min", 0, 33, 35, "", "ms2min <v>"},
    {"ms2h", 0, 33, 36, "", "ms2h <v>"},
    {"ms2d", 0, 33, 37, "", "ms2d <v>"},
    {"ms2wk", 0, 33, 38, "", "ms2wk <v>"},
    {"ms2mo", 0, 33, 39, "", "ms2mo <v>"},
    {"ms2yr", 0, 33, 40, "", "ms2yr <v>"},
    {"ms2dec", 0, 33, 41, "", "ms2dec <v>"},
    {"s2ms", 0, 34, 33, "", "s2ms <v>"},
    {"s2min", 0, 34, 35, "", "s2min <v>"},
    {"s2h", 0, 34, 36, "", "s2h <v>"},
    {"s2d", 0, 34, 37, "", "s2d <v>"},
    {"s2wk", 0, 34, 38, "", "s2wk <v>"},
    {"s2mo", 0, 34, 39, "", "s2mo <v>"},
    {"s2yr", 0, 34, 40, "", "s2yr <v>"},
    {"s2dec", 0, 34, 41, "", "s2dec <v>"},
    {"min2ms", 0, 35, 33, "", "min2ms <v>"},
    {"min2s", 0, 35, 34, "", "min2s <v>"},
    {"min2h", 0, 35, 36, "", "min2h <v>"},
    {"min2d", 0, 35, 37, "", "min2d <v>"},
    {"min2wk", 0, 35, 38, "", "min2wk <v>"},
    {"min2mo", 0, 35, 39, "", "min2mo <v>"},
    {"min2yr", 0, 35, 40, "", "min2yr <v>"},
    {"min2dec", 0, 35, 41, "", "min2dec <v>"},
    {"h2ms", 0, 36, 33, "", "h2ms <v>"},
    {"h2s", 0, 36, 34, "", "h2s <v>"},
    {"h2min", 0, 36, 35, "", "h2min <v>"},
    {"h2d", 0, 36, 37, "", "h2d <v>"},
    {"h2wk", 0, 36, 38, "", "h2wk <v>"},
    {"h2mo", 0, 36, 39, "", "h2mo <v>"},
    {"h2yr", 0, 36, 40, "", "h2yr <v>"},
    {"h2dec", 0, 36, 41, "", "h2dec <v>"},
    {"d2ms", 0, 37, 33, "", "d2ms <v>"},
    {"d2s", 0, 37, 34, "", "d2s <v>"},
    {"d2min", 0, 37, 35, "", "d2min <v>"},
    {"d2h", 0, 37, 36, "", "d2h <v>"},
    {"d2wk", 0, 37, 38, "", "d2wk <v>"},
    {"d2mo", 0, 37, 39, "", "d2mo <v>"},
    {"d2yr", 0, 37, 40, "", "d2yr <v>"},
    {"d2dec", 0, 37, 41, "", "d2dec <v>"},
    {"wk2ms", 0, 38, 33, "", "wk2ms <v>"},
    {"wk2s", 0, 38, 34, "", "wk2s <v>"},
    {"wk2min", 0, 38, 35, "", "wk2min <v>"},
    {"wk2h", 0, 38, 36, "", "wk2h <v>"},
    {"wk2d", 0, 38, 37, "", "wk2d <v>"},
    {"wk2mo", 0, 38, 39, "", "wk2mo <v>"},
    {"wk2yr", 0, 38, 40, "", "wk2yr <v>"},
    {"wk2dec", 0, 38, 41, "", "wk2dec <v>"},
    {"mo2ms", 0, 39, 33, "", "mo2ms <v>"},
    {"mo2s", 0, 39, 34, "", "mo2s <v>"},
    {"mo2min", 0, 39, 35, "", "mo2min <v>"},
    {"mo2h", 0, 39, 36, "", "mo2h <v>"},
    {"mo2d", 0, 39, 37, "", "mo2d <v>"},
    {"mo2wk", 0, 39, 38, "", "mo2wk <v>"},
    {"mo2yr", 0, 39, 40, "", "mo2yr <v>"},
    {"mo2dec", 0, 39, 41, "", "mo2dec <v>"},
    {"yr2ms", 0, 40, 33, "", "yr2ms <v>"},
    {"yr2s", 0, 40, 34, "", "yr2s <v>"},
    {"yr2min", 0, 40, 35, "", "yr2min <v>"},
    {"yr2h", 0, 40, 36, "", "yr2h <v>"},
    {"yr2d", 0, 40, 37, "", "yr2d <v>"},
    {"yr2wk", 0, 40, 38, "", "yr2wk <v>"},
    {"yr2mo", 0, 40, 39, "", "yr2mo <v>"},
    {"yr2dec", 0, 40, 41, "", "yr2dec <v>"},
    {"dec2ms", 0, 41, 33, "", "dec2ms <v>"},
    {"dec2s", 0, 41, 34, "", "dec2s <v>"},
    {"dec2min", 0, 41, 35, "", "dec2min <v>"},
    {"dec2h", 0, 41, 36, "", "dec2h <v>"},
    {"dec2d", 0, 41, 37, "", "dec2d <v>"},
    {"dec2wk", 0, 41, 38, "", "dec2wk <v>"},
    {"dec2mo", 0, 41, 39, "", "dec2mo <v>"},
    {"dec2yr", 0, 41, 40, "", "dec2yr <v>"},
    {"mps2kmh", 0, 42, 43, "", "mps2kmh <v>"},
    {"mps2mph", 0, 42, 44, "", "mps2mph <v>"},
    {"mps2kn", 0, 42, 45, "", "mps2kn <v>"},
    {"mps2fps", 0, 42, 46, "", "mps2fps <v>"},
    {"kmh2mps", 0, 43, 42, "", "kmh2mps <v>"},
    {"kmh2mph", 0, 43, 44, "", "kmh2mph <v>"},
    {"kmh2kn", 0, 43, 45, "", "kmh2kn <v>"},
    {"kmh2fps", 0, 43, 46, "", "kmh2fps <v>"},
    {"mph2mps", 0, 44, 42, "", "mph2mps <v>"},
    {"mph2kmh", 0, 44, 43, "", "mph2kmh <v>"},
    {"mph2kn", 0, 44, 45, "", "mph2kn <v>"},
    {"mph2fps", 0, 44, 46, "", "mph2fps <v>"},
    {"kn2mps", 0, 45, 42, "", "kn2mps <v>"},
    {"kn2kmh", 0, 45, 43, "", "kn2kmh <v>"},
    {"kn2mph", 0, 45, 44, "", "kn2mph <v>"},
    {"kn2fps", 0, 45, 46, "", "kn2fps <v>"},
    {"fps2mps", 0, 46, 42, "", "fps2mps <v>"},
    {"fps2kmh", 0, 46, 43, "", "fps2kmh <v>"},
    {"fps2mph", 0, 46, 44, "", "fps2mph <v>"},
    {"fps2kn", 0, 46, 45, "", "fps2kn <v>"},
    {"mm22cm2", 0, 47, 48, "", "mm22cm2 <v>"},
    {"mm22m2", 0, 47, 49, "", "mm22m2 <v>"},
    {"mm22km2", 0, 47, 50, "", "mm22km2 <v>"},
    {"mm22in2", 0, 47, 51, "", "mm22in2 <v>"},
    {"mm22ft2", 0, 47, 52, "", "mm22ft2 <v>"},
    {"mm22yd2", 0, 47, 53, "", "mm22yd2 <v>"},
    {"mm22ac", 0, 47, 54, "", "mm22ac <v>"},
    {"mm22mi2", 0, 47, 55, "", "mm22mi2 <v>"},
    {"cm22mm2", 0, 48, 47, "", "cm22mm2 <v>"},
    {"cm22m2", 0, 48, 49, "", "cm22m2 <v>"},
    {"cm22km2", 0, 48, 50, "", "cm22km2 <v>"},
    {"cm22in2", 0, 48, 51, "", "cm22in2 <v>"},
    {"cm22ft2", 0, 48, 52, "", "cm22ft2 <v>"},
    {"cm22yd2", 0, 48, 53, "", "cm22yd2 <v>"},
    {"cm22ac", 0, 48, 54, "", "cm22ac <v>"},
    {"cm22mi2", 0, 48, 55, "", "cm22mi2 <v>"},
    {"m22mm2", 0, 49, 47, "", "m22mm2 <v>"},
    {"m22cm2", 0, 49, 48, "", "m22cm2 <v>"},
    {"m22km2", 0, 49, 50, "", "m22km2 <v>"},
    {"m22in2", 0, 49, 51, "", "m22in2 <v>"},
    {"m22ft2", 0, 49, 52, "", "m22ft2 <v>"},
    {"m22yd2", 0, 49, 53, "", "m22yd2 <v>"},
    {"m22ac", 0, 49, 54, "", "m22ac <v>"},
    {"m22mi2", 0, 49, 55, "", "m22mi2 <v>"},
    {"km22mm2", 0, 50, 47, "", "km22mm2 <v>"},
    {"km22cm2", 0, 50, 48, "", "km22cm2 <v>"},
    {"km22m2", 0, 50, 49, "", "km22m2 <v>"},
    {"km22in2", 0, 50, 51, "", "km22in2 <v>"},
    {"km22ft2", 0, 50, 52, "", "km22ft2 <v>"},
    {"km22yd2", 0, 50, 53, "", "km22yd2 <v>"},
    {"km22ac", 0, 50, 54, "", "km22ac <v>"},
    {"km22mi2", 0, 50, 55, "", "km22mi2 <v>"},
    {"in22mm2", 0, 51, 47, "", "in22mm2 <v>"},
    {"in22cm2", 0, 51, 48, "", "in22cm2 <v>"},
    {"in22m2", 0, 51, 49, "", "in22m2 <v>"},
    {"in22km2", 0, 51, 50, "", "in22km2 <v>"},
    {"in22ft2", 0, 51, 52, "", "in22ft2 <v>"},
    {"in22yd2", 0, 51, 53, "", "in22yd2 <v>"},
    {"in22ac", 0, 51, 54, "", "in22ac <v>"},
    {"in22mi2", 0, 51, 55, "", "in22mi2 <v>"},
    {"ft22mm2", 0, 52, 47, "", "ft22mm2 <v>"},
    {"ft22cm2", 0, 52, 48, "", "ft22cm2 <v>"},
    {"ft22m2", 0, 52, 49, "", "ft22m2 <v>"},
    {"ft22km2", 0, 52, 50, "", "ft22km2 <v>"},
    {"ft22in2", 0, 52, 51, "", "ft22in2 <v>"},
    {"ft22yd2", 0, 52, 53, "", "ft22yd2 <v>"},
    {"ft22ac", 0, 52, 54, "", "ft22ac <v>"},
    {"ft22mi2", 0, 52, 55, "", "ft22mi2 <v>"},
    {"yd22mm2", 0, 53, 47, "", "yd22mm2 <v>"},
    {"yd22cm2", 0, 53, 48, "", "yd22cm2 <v>"},
    {"yd22m2", 0, 53, 49, "", "yd22m2 <v>"},
    {"yd22km2", 0, 53, 50, "", "yd22km2 <v>"},
    {"yd22in2", 0, 53, 51, "", "yd22in2 <v>"},
    {"yd22ft2", 0, 53, 52, "", "yd22ft2 <v>"},
    {"yd22ac", 0, 53, 54, "", "yd22ac <v>"},
    {"yd22mi2", 0, 53, 55, "", "yd22mi2 <v>"},
    {"ac2mm2", 0, 54, 47, "", "ac2mm2 <v>"},
    {"ac2cm2", 0, 54, 48, "", "ac2cm2 <v>"},
    {"ac2m2", 0, 54, 49, "", "ac2m2 <v>"},
    {"ac2km2", 0, 54, 50, "", "ac2km2 <v>"},
    {"ac2in2", 0, 54, 51, "", "ac2in2 <v>"},
    {"ac2ft2", 0, 54, 52, "", "ac2ft2 <v>"},
    {"ac2yd2", 0, 54, 53, "", "ac2yd2 <v>"},
    {"ac2mi2", 0, 54, 55, "", "ac2mi2 <v>"},
    {"mi22mm2", 0, 55, 47, "", "mi22mm2 <v>"},
    {"mi22cm2", 0, 55, 48, "", "mi22cm2 <v>"},
    {"mi22m2", 0, 55, 49, "", "mi22m2 <v>"},
    {"mi22km2", 0, 55, 50, "", "mi22km2 <v>"},
    {"mi22in2", 0, 55, 51, "", "mi22in2 <v>"},
    {"mi22ft2", 0, 55, 52, "", "mi22ft2 <v>"},
    {"mi22yd2", 0, 55, 53, "", "mi22yd2 <v>"},
    {"mi22ac", 0, 55, 54, "", "mi22ac <v>"},
    {"ml2cl", 0, 56, 57, "", "ml2cl <v>"},
    {"ml2l", 0, 56, 58, "", "ml2l <v>"},
    {"ml2m3", 0, 56, 59, "", "ml2m3 <v>"},
    {"ml2tsp", 0, 56, 60, "", "ml2tsp <v>"},
    {"ml2tbsp", 0, 56, 61, "", "ml2tbsp <v>"},
    {"ml2floz", 0, 56, 62, "", "ml2floz <v>"},
    {"ml2cup", 0, 56, 63, "", "ml2cup <v>"},
    {"ml2pt", 0, 56, 64, "", "ml2pt <v>"},
    {"ml2qt", 0, 56, 65, "", "ml2qt <v>"},
    {"ml2gal", 0, 56, 66, "", "ml2gal <v>"},
    {"ml2dram", 0, 56, 67, "", "ml2dram <v>"},
    {"ml2gill", 0, 56, 68, "", "ml2gill <v>"},
    {"ml2bbl", 0, 56, 69, "", "ml2bbl <v>"},
    {"cl2ml", 0, 57, 56, "", "cl2ml <v>"},
    {"cl2l", 0, 57, 58, "", "cl2l <v>"},
    {"cl2m3", 0, 57, 59, "", "cl2m3 <v>"},
    {"cl2tsp", 0, 57, 60, "", "cl2tsp <v>"},
    {"cl2tbsp", 0, 57, 61, "", "cl2tbsp <v>"},
    {"cl2floz", 0, 57, 62, "", "cl2floz <v>"},
    {"cl2cup", 0, 57, 63, "", "cl2cup <v>"},
    {"cl2pt", 0, 57, 64, "", "cl2pt <v>"},
    {"cl2qt", 0, 57, 65, "", "cl2qt <v>"},
    {"cl2gal", 0, 57, 66, "", "cl2gal <v>"},
    {"cl2dram", 0, 57, 67, "", "cl2dram <v>"},
    {"cl2gill", 0, 57, 68, "", "cl2gill <v>"},
    {"cl2bbl", 0, 57, 69, "", "cl2bbl <v>"},
    {"l2ml", 0, 58, 56, "", "l2ml <v>"},
    {"l2cl", 0, 58, 57, "", "l2cl <v>"},
    {"l2m3", 0, 58, 59, "", "l2m3 <v>"},
    {"l2tsp", 0, 58, 60, "", "l2tsp <v>"},
    {"l2tbsp", 0, 58, 61, "", "l2tbsp <v>"},
    {"l2floz", 0, 58, 62, "", "l2floz <v>"},
    {"l2cup", 0, 58, 63, "", "l2cup <v>"},
    {"l2pt", 0, 58, 64, "", "l2pt <v>"},
    {"l2qt", 0, 58, 65, "", "l2qt <v>"},
    {"l2gal", 0, 58, 66, "", "l2gal <v>"},
    {"l2dram", 0, 58, 67, "", "l2dram <v>"},
    {"l2gill", 0, 58, 68, "", "l2gill <v>"},
    {"l2bbl", 0, 58, 69, "", "l2bbl <v>"},
    {"m32ml", 0, 59, 56, "", "m32ml <v>"},
    {"m32cl", 0, 59, 57, "", "m32cl <v>"},
    {"m32l", 0, 59, 58, "", "m32l <v>"},
    {"m32tsp", 0, 59, 60, "", "m32tsp <v>"},
    {"m32tbsp", 0, 59, 61, "", "m32tbsp <v>"},
    {"m32floz", 0, 59, 62, "", "m32floz <v>"},
    {"m32cup", 0, 59, 63, "", "m32cup <v>"},
    {"m32pt", 0, 59, 64, "", "m32pt <v>"},
    {"m32qt", 0, 59, 65, "", "m32qt <v>"},
    {"m32gal", 0, 59, 66, "", "m32gal <v>"},
    {"m32dram", 0, 59, 67, "", "m32dram <v>"},
    {"m32gill", 0, 59, 68, "", "m32gill <v>"},
    {"m32bbl", 0, 59, 69, "", "m32bbl <v>"},
    {"tsp2ml", 0, 60, 56, "", "tsp2ml <v>"},
    {"tsp2cl", 0, 60, 57, "", "tsp2cl <v>"},
    {"tsp2l", 0, 60, 58, "", "tsp2l <v>"},
    {"tsp2m3", 0, 60, 59, "", "tsp2m3 <v>"},
    {"tsp2tbsp", 0, 60, 61, "", "tsp2tbsp <v>"},
    {"tsp2floz", 0, 60, 62, "", "tsp2floz <v>"},
    {"tsp2cup", 0, 60, 63, "", "tsp2cup <v>"},
    {"tsp2pt", 0, 60, 64, "", "tsp2pt <v>"},
    {"tsp2qt", 0, 60, 65, "", "tsp2qt <v>"},
    {"tsp2gal", 0, 60, 66, "", "tsp2gal <v>"},
    {"tsp2dram", 0, 60, 67, "", "tsp2dram <v>"},
    {"tsp2gill", 0, 60, 68, "", "tsp2gill <v>"},
    {"tsp2bbl", 0, 60, 69, "", "tsp2bbl <v>"},
    {"tbsp2ml", 0, 61, 56, "", "tbsp2ml <v>"},
    {"tbsp2cl", 0, 61, 57, "", "tbsp2cl <v>"},
    {"tbsp2l", 0, 61, 58, "", "tbsp2l <v>"},
    {"tbsp2m3", 0, 61, 59, "", "tbsp2m3 <v>"},
    {"tbsp2tsp", 0, 61, 60, "", "tbsp2tsp <v>"},
    {"tbsp2floz", 0, 61, 62, "", "tbsp2floz <v>"},
    {"tbsp2cup", 0, 61, 63, "", "tbsp2cup <v>"},
    {"tbsp2pt", 0, 61, 64, "", "tbsp2pt <v>"},
    {"tbsp2qt", 0, 61, 65, "", "tbsp2qt <v>"},
    {"tbsp2gal", 0, 61, 66, "", "tbsp2gal <v>"},
    {"tbsp2dram", 0, 61, 67, "", "tbsp2dram <v>"},
    {"tbsp2gill", 0, 61, 68, "", "tbsp2gill <v>"},
    {"tbsp2bbl", 0, 61, 69, "", "tbsp2bbl <v>"},
    {"floz2ml", 0, 62, 56, "", "floz2ml <v>"},
    {"floz2cl", 0, 62, 57, "", "floz2cl <v>"},
    {"floz2l", 0, 62, 58, "", "floz2l <v>"},
    {"floz2m3", 0, 62, 59, "", "floz2m3 <v>"},
    {"floz2tsp", 0, 62, 60, "", "floz2tsp <v>"},
    {"floz2tbsp", 0, 62, 61, "", "floz2tbsp <v>"},
    {"floz2cup", 0, 62, 63, "", "floz2cup <v>"},
    {"floz2pt", 0, 62, 64, "", "floz2pt <v>"},
    {"floz2qt", 0, 62, 65, "", "floz2qt <v>"},
    {"floz2gal", 0, 62, 66, "", "floz2gal <v>"},
    {"floz2dram", 0, 62, 67, "", "floz2dram <v>"},
    {"floz2gill", 0, 62, 68, "", "floz2gill <v>"},
    {"floz2bbl", 0, 62, 69, "", "floz2bbl <v>"},
    {"cup2ml", 0, 63, 56, "", "cup2ml <v>"},
    {"cup2cl", 0, 63, 57, "", "cup2cl <v>"},
    {"cup2l", 0, 63, 58, "", "cup2l <v>"},
    {"cup2m3", 0, 63, 59, "", "cup2m3 <v>"},
    {"cup2tsp", 0, 63, 60, "", "cup2tsp <v>"},
    {"cup2tbsp", 0, 63, 61, "", "cup2tbsp <v>"},
    {"cup2floz", 0, 63, 62, "", "cup2floz <v>"},
    {"cup2pt", 0, 63, 64, "", "cup2pt <v>"},
    {"cup2qt", 0, 63, 65, "", "cup2qt <v>"},
    {"cup2gal", 0, 63, 66, "", "cup2gal <v>"},
    {"cup2dram", 0, 63, 67, "", "cup2dram <v>"},
    {"cup2gill", 0, 63, 68, "", "cup2gill <v>"},
    {"cup2bbl", 0, 63, 69, "", "cup2bbl <v>"},
    {"pt2ml", 0, 64, 56, "", "pt2ml <v>"},
    {"pt2cl", 0, 64, 57, "", "pt2cl <v>"},
    {"pt2l", 0, 64, 58, "", "pt2l <v>"},
    {"pt2m3", 0, 64, 59, "", "pt2m3 <v>"},
    {"pt2tsp", 0, 64, 60, "", "pt2tsp <v>"},
    {"pt2tbsp", 0, 64, 61, "", "pt2tbsp <v>"},
    {"pt2floz", 0, 64, 62, "", "pt2floz <v>"},
    {"pt2cup", 0, 64, 63, "", "pt2cup <v>"},
    {"pt2qt", 0, 64, 65, "", "pt2qt <v>"},
    {"pt2gal", 0, 64, 66, "", "pt2gal <v>"},
    {"pt2dram", 0, 64, 67, "", "pt2dram <v>"},
    {"pt2gill", 0, 64, 68, "", "pt2gill <v>"},
    {"pt2bbl", 0, 64, 69, "", "pt2bbl <v>"},
    {"qt2ml", 0, 65, 56, "", "qt2ml <v>"},
    {"qt2cl", 0, 65, 57, "", "qt2cl <v>"},
    {"qt2l", 0, 65, 58, "", "qt2l <v>"},
    {"qt2m3", 0, 65, 59, "", "qt2m3 <v>"},
    {"qt2tsp", 0, 65, 60, "", "qt2tsp <v>"},
    {"qt2tbsp", 0, 65, 61, "", "qt2tbsp <v>"},
    {"qt2floz", 0, 65, 62, "", "qt2floz <v>"},
    {"qt2cup", 0, 65, 63, "", "qt2cup <v>"},
    {"qt2pt", 0, 65, 64, "", "qt2pt <v>"},
    {"qt2gal", 0, 65, 66, "", "qt2gal <v>"},
    {"qt2dram", 0, 65, 67, "", "qt2dram <v>"},
    {"qt2gill", 0, 65, 68, "", "qt2gill <v>"},
    {"qt2bbl", 0, 65, 69, "", "qt2bbl <v>"},
    {"gal2ml", 0, 66, 56, "", "gal2ml <v>"},
    {"gal2cl", 0, 66, 57, "", "gal2cl <v>"},
    {"gal2l", 0, 66, 58, "", "gal2l <v>"},
    {"gal2m3", 0, 66, 59, "", "gal2m3 <v>"},
    {"gal2tsp", 0, 66, 60, "", "gal2tsp <v>"},
    {"gal2tbsp", 0, 66, 61, "", "gal2tbsp <v>"},
    {"gal2floz", 0, 66, 62, "", "gal2floz <v>"},
    {"gal2cup", 0, 66, 63, "", "gal2cup <v>"},
    {"gal2pt", 0, 66, 64, "", "gal2pt <v>"},
    {"gal2qt", 0, 66, 65, "", "gal2qt <v>"},
    {"gal2dram", 0, 66, 67, "", "gal2dram <v>"},
    {"gal2gill", 0, 66, 68, "", "gal2gill <v>"},
    {"gal2bbl", 0, 66, 69, "", "gal2bbl <v>"},
    {"dram2ml", 0, 67, 56, "", "dram2ml <v>"},
    {"dram2cl", 0, 67, 57, "", "dram2cl <v>"},
    {"dram2l", 0, 67, 58, "", "dram2l <v>"},
    {"dram2m3", 0, 67, 59, "", "dram2m3 <v>"},
    {"dram2tsp", 0, 67, 60, "", "dram2tsp <v>"},
    {"dram2tbsp", 0, 67, 61, "", "dram2tbsp <v>"},
    {"dram2floz", 0, 67, 62, "", "dram2floz <v>"},
    {"dram2cup", 0, 67, 63, "", "dram2cup <v>"},
    {"dram2pt", 0, 67, 64, "", "dram2pt <v>"},
    {"dram2qt", 0, 67, 65, "", "dram2qt <v>"},
    {"dram2gal", 0, 67, 66, "", "dram2gal <v>"},
    {"dram2gill", 0, 67, 68, "", "dram2gill <v>"},
    {"dram2bbl", 0, 67, 69, "", "dram2bbl <v>"},
    {"gill2ml", 0, 68, 56, "", "gill2ml <v>"},
    {"gill2cl", 0, 68, 57, "", "gill2cl <v>"},
    {"gill2l", 0, 68, 58, "", "gill2l <v>"},
    {"gill2m3", 0, 68, 59, "", "gill2m3 <v>"},
    {"gill2tsp", 0, 68, 60, "", "gill2tsp <v>"},
    {"gill2tbsp", 0, 68, 61, "", "gill2tbsp <v>"},
    {"gill2floz", 0, 68, 62, "", "gill2floz <v>"},
    {"gill2cup", 0, 68, 63, "", "gill2cup <v>"},
    {"gill2pt", 0, 68, 64, "", "gill2pt <v>"},
    {"gill2qt", 0, 68, 65, "", "gill2qt <v>"},
    {"gill2gal", 0, 68, 66, "", "gill2gal <v>"},
    {"gill2dram", 0, 68, 67, "", "gill2dram <v>"},
    {"gill2bbl", 0, 68, 69, "", "gill2bbl <v>"},
    {"bbl2ml", 0, 69, 56, "", "bbl2ml <v>"},
    {"bbl2cl", 0, 69, 57, "", "bbl2cl <v>"},
    {"bbl2l", 0, 69, 58, "", "bbl2l <v>"},
    {"bbl2m3", 0, 69, 59, "", "bbl2m3 <v>"},
    {"bbl2tsp", 0, 69, 60, "", "bbl2tsp <v>"},
    {"bbl2tbsp", 0, 69, 61, "", "bbl2tbsp <v>"},
    {"bbl2floz", 0, 69, 62, "", "bbl2floz <v>"},
    {"bbl2cup", 0, 69, 63, "", "bbl2cup <v>"},
    {"bbl2pt", 0, 69, 64, "", "bbl2pt <v>"},
    {"bbl2qt", 0, 69, 65, "", "bbl2qt <v>"},
    {"bbl2gal", 0, 69, 66, "", "bbl2gal <v>"},
    {"bbl2dram", 0, 69, 67, "", "bbl2dram <v>"},
    {"bbl2gill", 0, 69, 68, "", "bbl2gill <v>"},
    {"pa2hpa", 0, 70, 71, "", "pa2hpa <v>"},
    {"pa2kpa", 0, 70, 72, "", "pa2kpa <v>"},
    {"pa2mpa", 0, 70, 73, "", "pa2mpa <v>"},
    {"pa2bar", 0, 70, 74, "", "pa2bar <v>"},
    {"pa2atm", 0, 70, 75, "", "pa2atm <v>"},
    {"pa2mmhg", 0, 70, 76, "", "pa2mmhg <v>"},
    {"pa2psi", 0, 70, 77, "", "pa2psi <v>"},
    {"hpa2pa", 0, 71, 70, "", "hpa2pa <v>"},
    {"hpa2kpa", 0, 71, 72, "", "hpa2kpa <v>"},
    {"hpa2mpa", 0, 71, 73, "", "hpa2mpa <v>"},
    {"hpa2bar", 0, 71, 74, "", "hpa2bar <v>"},
    {"hpa2atm", 0, 71, 75, "", "hpa2atm <v>"},
    {"hpa2mmhg", 0, 71, 76, "", "hpa2mmhg <v>"},
    {"hpa2psi", 0, 71, 77, "", "hpa2psi <v>"},
    {"kpa2pa", 0, 72, 70, "", "kpa2pa <v>"},
    {"kpa2hpa", 0, 72, 71, "", "kpa2hpa <v>"},
    {"kpa2mpa", 0, 72, 73, "", "kpa2mpa <v>"},
    {"kpa2bar", 0, 72, 74, "", "kpa2bar <v>"},
    {"kpa2atm", 0, 72, 75, "", "kpa2atm <v>"},
    {"kpa2mmhg", 0, 72, 76, "", "kpa2mmhg <v>"},
    {"kpa2psi", 0, 72, 77, "", "kpa2psi <v>"},
    {"mpa2pa", 0, 73, 70, "", "mpa2pa <v>"},
    {"mpa2hpa", 0, 73, 71, "", "mpa2hpa <v>"},
    {"mpa2kpa", 0, 73, 72, "", "mpa2kpa <v>"},
    {"mpa2bar", 0, 73, 74, "", "mpa2bar <v>"},
    {"mpa2atm", 0, 73, 75, "", "mpa2atm <v>"},
    {"mpa2mmhg", 0, 73, 76, "", "mpa2mmhg <v>"},
    {"mpa2psi", 0, 73, 77, "", "mpa2psi <v>"},
    {"bar2pa", 0, 74, 70, "", "bar2pa <v>"},
    {"bar2hpa", 0, 74, 71, "", "bar2hpa <v>"},
    {"bar2kpa", 0, 74, 72, "", "bar2kpa <v>"},
    {"bar2mpa", 0, 74, 73, "", "bar2mpa <v>"},
    {"bar2atm", 0, 74, 75, "", "bar2atm <v>"},
    {"bar2mmhg", 0, 74, 76, "", "bar2mmhg <v>"},
    {"bar2psi", 0, 74, 77, "", "bar2psi <v>"},
    {"atm2pa", 0, 75, 70, "", "atm2pa <v>"},
    {"atm2hpa", 0, 75, 71, "", "atm2hpa <v>"},
    {"atm2kpa", 0, 75, 72, "", "atm2kpa <v>"},
    {"atm2mpa", 0, 75, 73, "", "atm2mpa <v>"},
    {"atm2bar", 0, 75, 74, "", "atm2bar <v>"},
    {"atm2mmhg", 0, 75, 76, "", "atm2mmhg <v>"},
    {"atm2psi", 0, 75, 77, "", "atm2psi <v>"},
    {"mmhg2pa", 0, 76, 70, "", "mmhg2pa <v>"},
    {"mmhg2hpa", 0, 76, 71, "", "mmhg2hpa <v>"},
    {"mmhg2kpa", 0, 76, 72, "", "mmhg2kpa <v>"},
    {"mmhg2mpa", 0, 76, 73, "", "mmhg2mpa <v>"},
    {"mmhg2bar", 0, 76, 74, "", "mmhg2bar <v>"},
    {"mmhg2atm", 0, 76, 75, "", "mmhg2atm <v>"},
    {"mmhg2psi", 0, 76, 77, "", "mmhg2psi <v>"},
    {"psi2pa", 0, 77, 70, "", "psi2pa <v>"},
    {"psi2hpa", 0, 77, 71, "", "psi2hpa <v>"},
    {"psi2kpa", 0, 77, 72, "", "psi2kpa <v>"},
    {"psi2mpa", 0, 77, 73, "", "psi2mpa <v>"},
    {"psi2bar", 0, 77, 74, "", "psi2bar <v>"},
    {"psi2atm", 0, 77, 75, "", "psi2atm <v>"},
    {"psi2mmhg", 0, 77, 76, "", "psi2mmhg <v>"},
    {"j2kj", 0, 78, 79, "", "j2kj <v>"},
    {"j2cal", 0, 78, 80, "", "j2cal <v>"},
    {"j2kcal", 0, 78, 81, "", "j2kcal <v>"},
    {"j2wh", 0, 78, 82, "", "j2wh <v>"},
    {"j2kwh", 0, 78, 83, "", "j2kwh <v>"},
    {"j2btu", 0, 78, 84, "", "j2btu <v>"},
    {"kj2j", 0, 79, 78, "", "kj2j <v>"},
    {"kj2cal", 0, 79, 80, "", "kj2cal <v>"},
    {"kj2kcal", 0, 79, 81, "", "kj2kcal <v>"},
    {"kj2wh", 0, 79, 82, "", "kj2wh <v>"},
    {"kj2kwh", 0, 79, 83, "", "kj2kwh <v>"},
    {"kj2btu", 0, 79, 84, "", "kj2btu <v>"},
    {"cal2j", 0, 80, 78, "", "cal2j <v>"},
    {"cal2kj", 0, 80, 79, "", "cal2kj <v>"},
    {"cal2kcal", 0, 80, 81, "", "cal2kcal <v>"},
    {"cal2wh", 0, 80, 82, "", "cal2wh <v>"},
    {"cal2kwh", 0, 80, 83, "", "cal2kwh <v>"},
    {"cal2btu", 0, 80, 84, "", "cal2btu <v>"},
    {"kcal2j", 0, 81, 78, "", "kcal2j <v>"},
    {"kcal2kj", 0, 81, 79, "", "kcal2kj <v>"},
    {"kcal2cal", 0, 81, 80, "", "kcal2cal <v>"},
    {"kcal2wh", 0, 81, 82, "", "kcal2wh <v>"},
    {"kcal2kwh", 0, 81, 83, "", "kcal2kwh <v>"},
    {"kcal2btu", 0, 81, 84, "", "kcal2btu <v>"},
    {"wh2j", 0, 82, 78, "", "wh2j <v>"},
    {"wh2kj", 0, 82, 79, "", "wh2kj <v>"},
    {"wh2cal", 0, 82, 80, "", "wh2cal <v>"},
    {"wh2kcal", 0, 82, 81, "", "wh2kcal <v>"},
    {"wh2kwh", 0, 82, 83, "", "wh2kwh <v>"},
    {"wh2btu", 0, 82, 84, "", "wh2btu <v>"},
    {"kwh2j", 0, 83, 78, "", "kwh2j <v>"},
    {"kwh2kj", 0, 83, 79, "", "kwh2kj <v>"},
    {"kwh2cal", 0, 83, 80, "", "kwh2cal <v>"},
    {"kwh2kcal", 0, 83, 81, "", "kwh2kcal <v>"},
    {"kwh2wh", 0, 83, 82, "", "kwh2wh <v>"},
    {"kwh2btu", 0, 83, 84, "", "kwh2btu <v>"},
    {"btu2j", 0, 84, 78, "", "btu2j <v>"},
    {"btu2kj", 0, 84, 79, "", "btu2kj <v>"},
    {"btu2cal", 0, 84, 80, "", "btu2cal <v>"},
    {"btu2kcal", 0, 84, 81, "", "btu2kcal <v>"},
    {"btu2wh", 0, 84, 82, "", "btu2wh <v>"},
    {"btu2kwh", 0, 84, 83, "", "btu2kwh <v>"},
    {"w2kw", 0, 85, 86, "", "w2kw <v>"},
    {"w2mw", 0, 85, 87, "", "w2mw <v>"},
    {"w2hp", 0, 85, 88, "", "w2hp <v>"},
    {"w2btuh", 0, 85, 89, "", "w2btuh <v>"},
    {"kw2w", 0, 86, 85, "", "kw2w <v>"},
    {"kw2mw", 0, 86, 87, "", "kw2mw <v>"},
    {"kw2hp", 0, 86, 88, "", "kw2hp <v>"},
    {"kw2btuh", 0, 86, 89, "", "kw2btuh <v>"},
    {"mw2w", 0, 87, 85, "", "mw2w <v>"},
    {"mw2kw", 0, 87, 86, "", "mw2kw <v>"},
    {"mw2hp", 0, 87, 88, "", "mw2hp <v>"},
    {"mw2btuh", 0, 87, 89, "", "mw2btuh <v>"},
    {"hp2w", 0, 88, 85, "", "hp2w <v>"},
    {"hp2kw", 0, 88, 86, "", "hp2kw <v>"},
    {"hp2mw", 0, 88, 87, "", "hp2mw <v>"},
    {"hp2btuh", 0, 88, 89, "", "hp2btuh <v>"},
    {"btuh2w", 0, 89, 85, "", "btuh2w <v>"},
    {"btuh2kw", 0, 89, 86, "", "btuh2kw <v>"},
    {"btuh2mw", 0, 89, 87, "", "btuh2mw <v>"},
    {"btuh2hp", 0, 89, 88, "", "btuh2hp <v>"},
    {"hz2khz", 0, 90, 91, "", "hz2khz <v>"},
    {"hz2mhz", 0, 90, 92, "", "hz2mhz <v>"},
    {"hz2ghz", 0, 90, 93, "", "hz2ghz <v>"},
    {"khz2hz", 0, 91, 90, "", "khz2hz <v>"},
    {"khz2mhz", 0, 91, 92, "", "khz2mhz <v>"},
    {"khz2ghz", 0, 91, 93, "", "khz2ghz <v>"},
    {"mhz2hz", 0, 92, 90, "", "mhz2hz <v>"},
    {"mhz2khz", 0, 92, 91, "", "mhz2khz <v>"},
    {"mhz2ghz", 0, 92, 93, "", "mhz2ghz <v>"},
    {"ghz2hz", 0, 93, 90, "", "ghz2hz <v>"},
    {"ghz2khz", 0, 93, 91, "", "ghz2khz <v>"},
    {"ghz2mhz", 0, 93, 92, "", "ghz2mhz <v>"},
    {"n2kn", 0, 94, 95, "", "n2kn <v>"},
    {"n2dyn", 0, 94, 96, "", "n2dyn <v>"},
    {"n2lbf", 0, 94, 97, "", "n2lbf <v>"},
    {"n2kgf", 0, 94, 98, "", "n2kgf <v>"},
    {"kn2n", 0, 95, 94, "", "kn2n <v>"},
    {"kn2dyn", 0, 95, 96, "", "kn2dyn <v>"},
    {"kn2lbf", 0, 95, 97, "", "kn2lbf <v>"},
    {"kn2kgf", 0, 95, 98, "", "kn2kgf <v>"},
    {"dyn2n", 0, 96, 94, "", "dyn2n <v>"},
    {"dyn2kn", 0, 96, 95, "", "dyn2kn <v>"},
    {"dyn2lbf", 0, 96, 97, "", "dyn2lbf <v>"},
    {"dyn2kgf", 0, 96, 98, "", "dyn2kgf <v>"},
    {"lbf2n", 0, 97, 94, "", "lbf2n <v>"},
    {"lbf2kn", 0, 97, 95, "", "lbf2kn <v>"},
    {"lbf2dyn", 0, 97, 96, "", "lbf2dyn <v>"},
    {"lbf2kgf", 0, 97, 98, "", "lbf2kgf <v>"},
    {"kgf2n", 0, 98, 94, "", "kgf2n <v>"},
    {"kgf2kn", 0, 98, 95, "", "kgf2kn <v>"},
    {"kgf2dyn", 0, 98, 96, "", "kgf2dyn <v>"},
    {"kgf2lbf", 0, 98, 97, "", "kgf2lbf <v>"},
    {"bps2kbps", 0, 99, 100, "", "bps2kbps <v>"},
    {"bps2mbps", 0, 99, 101, "", "bps2mbps <v>"},
    {"bps2gbps", 0, 99, 102, "", "bps2gbps <v>"},
    {"kbps2bps", 0, 100, 99, "", "kbps2bps <v>"},
    {"kbps2mbps", 0, 100, 101, "", "kbps2mbps <v>"},
    {"kbps2gbps", 0, 100, 102, "", "kbps2gbps <v>"},
    {"mbps2bps", 0, 101, 99, "", "mbps2bps <v>"},
    {"mbps2kbps", 0, 101, 100, "", "mbps2kbps <v>"},
    {"mbps2gbps", 0, 101, 102, "", "mbps2gbps <v>"},
    {"gbps2bps", 0, 102, 99, "", "gbps2bps <v>"},
    {"gbps2kbps", 0, 102, 100, "", "gbps2kbps <v>"},
    {"gbps2mbps", 0, 102, 101, "", "gbps2mbps <v>"},
    {"c2f", 1, 0, 1, "", "c2f <degrees>"},
    {"c2k", 1, 0, 2, "", "c2k <degrees>"},
    {"c2r", 1, 0, 3, "", "c2r <degrees>"},
    {"f2c", 1, 1, 0, "", "f2c <degrees>"},
    {"f2k", 1, 1, 2, "", "f2k <degrees>"},
    {"f2r", 1, 1, 3, "", "f2r <degrees>"},
    {"k2c", 1, 2, 0, "", "k2c <degrees>"},
    {"k2f", 1, 2, 1, "", "k2f <degrees>"},
    {"k2r", 1, 2, 3, "", "k2r <degrees>"},
    {"r2c", 1, 3, 0, "", "r2c <degrees>"},
    {"r2f", 1, 3, 1, "", "r2f <degrees>"},
    {"r2k", 1, 3, 2, "", "r2k <degrees>"},
    {"bin2dec", 2, 1, 0, "", "bin2dec <arg>"},
    {"hex2dec", 2, 2, 0, "", "hex2dec <arg>"},
    {"oct2dec", 2, 3, 0, "", "oct2dec <arg>"},
    {"dec2bin", 2, 4, 0, "", "dec2bin <arg>"},
    {"dec2hex", 2, 5, 0, "", "dec2hex <arg>"},
    {"dec2oct", 2, 6, 0, "", "dec2oct <arg>"},
    {"bin2hex", 2, 7, 0, "", "bin2hex <arg>"},
    {"hex2bin", 2, 8, 0, "", "hex2bin <arg>"},
    {"bin2oct", 2, 9, 0, "", "bin2oct <arg>"},
    {"oct2bin", 2, 10, 0, "", "oct2bin <arg>"},
    {"hex2oct", 2, 11, 0, "", "hex2oct <arg>"},
    {"oct2hex", 2, 12, 0, "", "oct2hex <arg>"},
    {"rot13", 2, 13, 0, "", "rot13 <arg>"},
    {"atbash", 2, 14, 0, "", "atbash <arg>"},
    {"urlenc", 2, 15, 0, "", "urlenc <arg>"},
    {"urldec", 2, 16, 0, "", "urldec <arg>"},
    {"b32enc", 2, 17, 0, "", "b32enc <arg>"},
    {"b32dec", 2, 18, 0, "", "b32dec <arg>"},
    {"m2t", 2, 19, 0, "", "m2t <arg>"},
    {"t2m", 2, 20, 0, "", "t2m <arg>"},
    {"roman2dec", 2, 21, 0, "", "roman2dec <arg>"},
    {"dec2roman", 2, 22, 0, "", "dec2roman <arg>"},
    {"ord", 2, 23, 0, "", "ord <arg>"},
    {"chr", 2, 24, 0, "", "chr <arg>"},
    {"upper", 3, 1, 0, "", "upper [args]"},
    {"lower", 3, 2, 0, "", "lower [args]"},
    {"rev", 3, 3, 0, "", "rev [args]"},
    {"revw", 3, 4, 0, "", "revw [args]"},
    {"title", 3, 5, 0, "", "title [args]"},
    {"swapcase", 3, 6, 0, "", "swapcase [args]"},
    {"trim", 3, 7, 0, "", "trim [args]"},
    {"ltrim", 3, 8, 0, "", "ltrim [args]"},
    {"rtrim", 3, 9, 0, "", "rtrim [args]"},
    {"squeeze", 3, 10, 0, "", "squeeze [args]"},
    {"ljust", 3, 11, 0, "", "ljust [args]"},
    {"rjust", 3, 12, 0, "", "rjust [args]"},
    {"center", 3, 13, 0, "", "center [args]"},
    {"snake2camel", 3, 14, 0, "", "snake2camel [args]"},
    {"camel2snake", 3, 15, 0, "", "camel2snake [args]"},
    {"kebab2snake", 3, 16, 0, "", "kebab2snake [args]"},
    {"snake2kebab", 3, 17, 0, "", "snake2kebab [args]"},
    {"camel2kebab", 3, 18, 0, "", "camel2kebab [args]"},
    {"kebab2camel", 3, 19, 0, "", "kebab2camel [args]"},
    {"count", 3, 20, 0, "", "count [args]"},
    {"find", 3, 21, 0, "", "find [args]"},
    {"replace", 3, 22, 0, "", "replace [args]"},
    {"repeat", 3, 23, 0, "", "repeat [args]"},
    {"quote", 3, 24, 0, "", "quote [args]"},
    {"unquote", 3, 25, 0, "", "unquote [args]"},
    {"detab", 3, 26, 0, "", "detab [args]"},
    {"entab", 3, 27, 0, "", "entab [args]"},
    {"words", 3, 28, 0, "", "words [args]"},
    {"lines", 3, 29, 0, "", "lines [args]"},
    {"revlines", 3, 30, 0, "", "revlines [args]"},
    {"abs", 4, 1, 0, "", "abs [args]"},
    {"min", 4, 2, 0, "", "min [args]"},
    {"max", 4, 3, 0, "", "max [args]"},
    {"sum", 4, 4, 0, "", "sum [args]"},
    {"prod", 4, 5, 0, "", "prod [args]"},
    {"avg", 4, 6, 0, "", "avg [args]"},
    {"gcd", 4, 7, 0, "", "gcd [args]"},
    {"lcm", 4, 8, 0, "", "lcm [args]"},
    {"isprime", 4, 9, 0, "", "isprime [args]"},
    {"prevprime", 4, 10, 0, "", "prevprime [args]"},
    {"nextprime", 4, 11, 0, "", "nextprime [args]"},
    {"primes", 4, 12, 0, "", "primes [args]"},
    {"factors", 4, 13, 0, "", "factors [args]"},
    {"sqrti", 4, 14, 0, "", "sqrti [args]"},
    {"cbrti", 4, 15, 0, "", "cbrti [args]"},
    {"pow", 4, 16, 0, "", "pow [args]"},
    {"modpow", 4, 17, 0, "", "modpow [args]"},
    {"fib", 4, 18, 0, "", "fib [args]"},
    {"fac", 4, 19, 0, "", "fac [args]"},
    {"ncr", 4, 20, 0, "", "ncr [args]"},
    {"npr", 4, 21, 0, "", "npr [args]"},
    {"digitsum", 4, 22, 0, "", "digitsum [args]"},
    {"revnum", 4, 23, 0, "", "revnum [args]"},
    {"ispalind", 4, 24, 0, "", "ispalind [args]"},
    {"log2i", 4, 25, 0, "", "log2i [args]"},
    {"nextpow2", 4, 26, 0, "", "nextpow2 [args]"},
    {"bitcount", 4, 27, 0, "", "bitcount [args]"},
    {"revbits", 4, 28, 0, "", "revbits [args]"},
    {"rol", 4, 29, 0, "", "rol [args]"},
    {"ror", 4, 30, 0, "", "ror [args]"},
    {"base", 4, 31, 0, "", "base [args]"},
    {"gray", 4, 32, 0, "", "gray [args]"},
    {"ungray", 4, 33, 0, "", "ungray [args]"},
    {"median", 4, 34, 0, "", "median [args]"},
    {"xor", 4, 35, 0, "", "xor [args]"},
    {"divmod", 4, 36, 0, "", "divmod [args]"},
    {"today", 5, 1, 0, "", "today [args]"},
    {"epoch", 5, 2, 0, "", "epoch [args]"},
    {"epoch2date", 5, 3, 0, "", "epoch2date [args]"},
    {"date2epoch", 5, 4, 0, "", "date2epoch [args]"},
    {"leap", 5, 5, 0, "", "leap [args]"},
    {"daysin", 5, 6, 0, "", "daysin [args]"},
    {"weekday", 5, 7, 0, "", "weekday [args]"},
    {"jday", 5, 8, 0, "", "jday [args]"},
    {"uid", 6, 1, 0, "", "uid"},
    {"user", 6, 2, 0, "", "user"},
    {"pid", 6, 3, 0, "", "pid"},
    {"ppid", 6, 4, 0, "", "ppid"},
    {"host", 6, 5, 0, "", "host"},
    {"arch", 6, 6, 0, "", "arch"},
    {"kernel", 6, 7, 0, "", "kernel"},
    {"shell", 6, 8, 0, "", "shell"},
    {"home", 6, 9, 0, "", "home"},
    {"cwd", 6, 10, 0, "", "cwd"},
    {"memtotal", 6, 11, 0, "", "memtotal"},
    {"memfree", 6, 12, 0, "", "memfree"},
    {"upsecs", 6, 13, 0, "", "upsecs"},
    {"procs", 6, 14, 0, "", "procs"},
    {"cpus", 6, 15, 0, "", "cpus"},
    {"os", 6, 16, 0, "", "os"},
    {"pcin", 6, 17, 0, "", "pcin"},
    {"netifn", 6, 18, 0, "", "netifn"},
    {"isfile", 7, 1, 0, "", "isfile <path>"},
    {"isdir", 7, 2, 0, "", "isdir <path>"},
    {"isempty", 7, 3, 0, "", "isempty <path>"},
    {"fsize", 7, 4, 0, "", "fsize <path>"},
    {"fext", 7, 5, 0, "", "fext <path>"},
    {"fbase", 7, 6, 0, "", "fbase <path>"},
    {"fdir", 7, 7, 0, "", "fdir <path>"},
    {"fabs", 7, 8, 0, "", "fabs <path>"},
    {"ftype", 7, 9, 0, "", "ftype <path>"},
    {"fmode", 7, 10, 0, "", "fmode <path>"},
    {"fnlink", 7, 11, 0, "", "fnlink <path>"},
    {"fcount", 7, 12, 0, "", "fcount <path>"},
    {"ll", -1, 0, 0, "ls -l", "ll [args...]  (ls -l)"},
    {"la", -1, 0, 0, "ls -a", "la [args...]  (ls -a)"},
    {"l", -1, 0, 0, "ls", "l [args...]  (ls)"},
    {"dir", -1, 0, 0, "ls", "dir [args...]  (ls)"},
    {"md", -1, 0, 0, "mkdir", "md [args...]  (mkdir)"},
    {"rd", -1, 0, 0, "rmdir", "rd [args...]  (rmdir)"},
    {"del", -1, 0, 0, "rm", "del [args...]  (rm)"},
    {"erase", -1, 0, 0, "rm", "erase [args...]  (rm)"},
    {"cls", -1, 0, 0, "clear", "cls [args...]  (clear)"},
    {"copy", -1, 0, 0, "cp", "copy [args...]  (cp)"},
    {"move", -1, 0, 0, "mv", "move [args...]  (mv)"},
    {"ren", -1, 0, 0, "mv", "ren [args...]  (mv)"},
    {"type", -1, 0, 0, "cat", "type [args...]  (cat)"},
    {"where", -1, 0, 0, "which", "where [args...]  (which)"},
    {"findstr", -1, 0, 0, "grep", "findstr [args...]  (grep)"},
    {"ver", -1, 0, 0, "uname", "ver [args...]  (uname)"},
};

/* ---- 别名：aux = "目标 [固定参数]"，转发给手写 TOOLS ---- */
static int fam_alias(const gtool *self, int argc, char **argv)
{
    char buf[64];
    strlcpy(buf, self->aux, sizeof(buf));
    char *sp = buf;
    char *tool = sp;
    while (*sp && *sp != ' ') sp++;
    if (*sp) *sp++ = 0;
    char *fx[2]; int nf = 0;
    while (*sp && nf < 2) {
        fx[nf++] = sp;
        while (*sp && *sp != ' ') sp++;
        if (*sp) { *sp++ = 0; while (*sp == ' ') sp++; }
    }
    char *nav[24];
    int na = 0;
    nav[na++] = tool;
    for (int i = 0; i < nf; i++) nav[na++] = fx[i];
    for (int i = 1; i < argc && na < 23; i++) nav[na++] = argv[i];
    nav[na] = 0;
    return cu_call(tool, na, nav);
}

/* ---- 表与统一入口 ---- */
#define GEN_N (long long)(sizeof(GEN_TOOLS) / sizeof(GEN_TOOLS[0]))

static int (*const GEN_FAMS[])(int, char **, int, int) = {
    fam_unit, fam_temp, fam_rx, fam_text, fam_math, fam_date, fam_sys, fam_file
};

static int gen_run(const gtool *t, int argc, char **argv)
{
    if (t->fam < 0) return fam_alias(t, argc, argv);
    return GEN_FAMS[t->fam](argc, argv, t->a, t->b);
}
