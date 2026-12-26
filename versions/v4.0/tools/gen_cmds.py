#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 user/coreutils/tools_gen.c —— 批3「终端 1000+ 命令」的命令矩阵。

设计铁律（诚实优先）：
  * 每一条生成的命令都是**真实实现**——单位换算用精确定义的有理因子
    （num/den 整数对，__int128 中间量），进制/编码/数学/日期/系统信息
    全部整数运算。没有任何一条是"打印 ok 然后什么都不做"的假命令。
  * 分发走 /bin/.cu（busybox 模式）：sh 的 resolve_cmd 在 PATH 找不到时
    查 /bin/.cmdlist 回退到 /bin/.cu，argv[0] = 命令名。which/type 诚实
    报告 /bin/.cu。不在 /bin 里复制 1000 份 ELF（tar 无去重，ramfs 单父）。
  * 总数 < 1000 时这里直接 assert 失败——"1000+ 命令"是可自证的数字，
    构建期就校验，运行期 `cmds | wc -l` 再证一遍。

C 侧接口（cu.c 消费，本文件只生成、不解释）：
  typedef struct { name, fam, a, b, usage } gtool;
  GEN_U[]            单位因子表（num/den 相对族基准）
  fam_unit/temp/rx/text/math/date/sys/file   各族求值函数
  GEN_TOOLS[]        全部命令（fam<0 = 别名，aux = "目标 工具 固定参数"）
  GEN_FAMS[]         fam id → 求值函数
  gen_run(t,argc,argv)  统一入口

被 include 进 cu.c（TOOLS 表之后），所以生成代码里可以直接用 cu.c 的
static helper（err/out_str/slurp_file/...）和 TOOLS 表（别名转发）。
"""
import os

# ============================================================ 单位族
# 每族给出相对基准单位的有理因子 (num, den)：value_base = v * num / den。
# 因子全部来自国际精确定义（国际码/美国习惯单位的确切小数都能写成有限
# 分数），因此换算在整数域内**精确**（显示截断到 6 位小数）。
UNITS = {
    # 基准 m。mil = 千分之一英寸 = 2.54e-5 m
    "length": [("mm",1,1000),("cm",1,100),("m",1,1),("km",1000,1),
               ("in",254,10000),("ft",3048,10000),("yd",9144,10000),
               ("mi",1609344,1000),("nmi",1852,1),("fathom",18288,10000),
               ("cable",1852,10),("league",4828032,1000),("mil",254,10000000),
               ("au",149597870700,1),("ly",9460730472580800,1)],
    # 基准 bit（KB 十进制 / KiB 二进制，名字就是语义）
    "data":   [("bit",1,1),("B",8,1),("KB",8000,1),("MB",8000000,1),
               ("GB",8000000000,1),("TB",8000000000000,1),
               ("KiB",8192,1),("MiB",8388608,1),("GiB",8589934592,1),
               ("TiB",8796093022208,1)],
    # 基准 g
    "mass":   [("mg",1,1000),("g",1,1),("kg",1000,1),("t",1000000,1),
               ("oz",28349523125,1000000000),("lb",45359237,100000),
               ("st",6350293181,1000000),("tonus",90718474,100)],
    # 基准 s（mo/yr/dec 用格里高利平均：30.436875d / 365.2425d，精确）
    "time":   [("ms",1,1000),("s",1,1),("min",60,1),("h",3600,1),
               ("d",86400,1),("wk",604800,1),("mo",2629800,1),
               ("yr",31556952,1),("dec",315569520,1)],
    # 基准 m/s
    "speed":  [("mps",1,1),("kmh",5,18),("mph",44704,100000),
               ("kn",463,900),("fps",381,1250)],
    # 基准 m^2
    "area":   [("mm2",1,1000000),("cm2",1,10000),("m2",1,1),
               ("km2",1000000,1),("in2",64516,100000000),
               ("ft2",9290304,100000000),("yd2",83612736,100000000),
               ("ac",40468564224,1000000),("mi2",2589988110336,1000000)],
    # 基准 L（US 液量单位用 NIST 精确定义；tsp/tbsp 用公制 5/15 ml）
    "volume": [("ml",1,1000),("cl",1,100),("l",1,1),("m3",1000,1),
               ("tsp",5,1000),("tbsp",15,1000),
               ("floz",295735295625,10000000000),
               ("cup",2365882365,1000000000),("pt",473176473,1000000),
               ("qt",946352946,1000000),("gal",3785411784,1000000),
               ("dram",36966911953125,10000000000000),
               ("gill",1182941183,1000000),("bbl",158987294928,1000000)],
    # 基准 Pa
    "press":  [("pa",1,1),("hpa",100,1),("kpa",1000,1),("mpa",1000000,1),
               ("bar",100000,1),("atm",101325,1),
               ("mmhg",133322387415,1000000),("psi",6894757293168,1000000)],
    # 基准 J（cal 用热化学卡 4.184 J；btu 用 ISO 1055.05585262 J）
    "energy": [("j",1,1),("kj",1000,1),("cal",4184,1000),("kcal",4184,1),
               ("wh",3600,1),("kwh",3600000,1),("btu",105505585262,100)],
    # 基准 W（hp 机械马力精确定义）
    "power":  [("w",1,1),("kw",1000,1),("mw",1000000,1),
               ("hp",74569987158227022,100000000000000),
               ("btuh",105505585262,360000)],
    # 基准 Hz
    "freq":   [("hz",1,1),("khz",1000,1),("mhz",1000000,1),
               ("ghz",1000000000,1)],
    # 基准 N（kgf 用标准重力 9.80665 精确定义）
    "force":  [("n",1,1),("kn",1000,1),("dyn",1,100000),
               ("lbf",44482216152605,1000000000),("kgf",980665,1000)],
    # 基准 bit/s
    "rate":   [("bps",1,1),("kbps",1000,1),("mbps",1000000,1),
               ("gbps",1000000000,1)],
}

# 温度单独一族：内部统一成"百分之一开尔文"（k100），四舍五入到 0.01°。
TEMP = ["c", "f", "k", "r"]   # celsius fahrenheit kelvin rankine

F_UNIT, F_TEMP, F_RX, F_TEXT, F_MATH, F_DATE, F_SYS, F_FILE = range(8)
F_ALIAS = -1

# cu.c 手写 TOOLS 名单（防重名断言用）
HAND = {"ls","cat","cp","mv","rm","mkdir","rmdir","touch","head","tail","wc",
        "grep","echo","yes","kill","seq","tee","more","pwd","uname","whoami",
        "id","hostname","date","sleep","clear","df","free","ps","uptime","env",
        "which","basename","dirname","stat","tree","hexdump","true","false",
        "sort","uniq","cut","tr","cmds"}

# ============================================================ 文本/编码/数学 ops
TEXT_OPS = ["upper","lower","rev","revw","title","swapcase","trim","ltrim",
            "rtrim","squeeze","ljust","rjust","center","snake2camel",
            "camel2snake","kebab2snake","snake2kebab","camel2kebab",
            "kebab2camel","count","find","replace","repeat","quote","unquote",
            "detab","entab","words","lines","revlines"]

RADIX_OPS = [("bin2dec",2,10),("hex2dec",16,10),("oct2dec",8,10),
             ("dec2bin",10,2),("dec2hex",10,16),("dec2oct",10,8),
             ("bin2hex",2,16),("hex2bin",16,2),("bin2oct",2,8),
             ("oct2bin",8,2),("hex2oct",16,8),("oct2hex",8,16),
             ("rot13",0,0),("atbash",0,0),("urlenc",0,0),("urldec",0,0),
             ("b32enc",0,0),("b32dec",0,0),("m2t",0,0),("t2m",0,0),
             ("roman2dec",0,0),("dec2roman",0,0),("ord",0,0),("chr",0,0)]

MATH_OPS = ["abs","min","max","sum","prod","avg","gcd","lcm","isprime",
            "prevprime","nextprime","primes","factors","sqrti","cbrti","pow",
            "modpow","fib","fac","ncr","npr","digitsum","revnum","ispalind",
            "log2i","nextpow2","bitcount","revbits","rol","ror","base","gray",
            "ungray","median","xor","divmod"]

DATE_OPS = ["today","epoch","epoch2date","date2epoch","leap","daysin",
            "weekday","jday"]

SYS_OPS = ["uid","user","pid","ppid","host","arch","kernel","shell","home",
           "cwd","memtotal","memfree","upsecs","procs","cpus","os","pcin",
           "netifn"]

FILE_OPS = ["isfile","isdir","isempty","fsize","fext","fbase","fdir","fabs",
            "ftype","fmode","fnlink","fcount"]

ALIASES = [("ll","ls -l"),("la","ls -a"),("l","ls"),("dir","ls"),
           ("md","mkdir"),("rd","rmdir"),("del","rm"),("erase","rm"),
           ("cls","clear"),("copy","cp"),("move","mv"),("ren","mv"),
           ("type","cat"),("where","which"),("findstr","grep"),("ver","uname")]

# ============================================================ C 代码段
C_HELPERS = r'''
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
'''

# 每个族的 C 实现。占位符 {U_MAX} = 单位表长度。
C_UNIT = r'''
/* ---- 单位换算：v * U[a].num * U[b].den / (U[a].den * U[b].num) ---- */
static const struct { const char *nm; long long num, den; } GEN_U[] = {
{U_ROWS}};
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
'''

C_TEMP = r'''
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
'''

C_RX = r'''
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
'''

# 注意：上面 MT 表里 'L' 与 'R' 我会由 Python 校正（避免手写出错）。
C_TEXT = r'''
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
'''

C_MATH = r'''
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
'''

C_DATE = r'''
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
'''

C_SYS = r'''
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
'''

C_FILE = r'''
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
'''

C_ALIAS = r'''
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
'''

C_TAIL = r'''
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
'''

C_HEAD = '''\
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
'''


def build_gen():
    """生成 C 源码与命令名单。返回 (c_source, names)。"""
    names = []
    entries = []          # (name, fam, a, b, aux, usage)

    def add(name, fam, a=0, b=0, aux="", usage=None):
        assert name not in HAND, f"重名: {name} 与手写工具冲突"
        assert all(name != e[0] for e in entries), f"重名: {name}"
        assert 1 <= len(name) <= 15 and all(c.isalnum() or c in "2_" for c in name), name
        if usage is None:
            usage = f"{name} <v>"
        names.append(name)
        entries.append((name, fam, a, b, aux, usage))

    # ---- 单位换算 X2Y ----
    urows = []
    uid = 0
    for fam, units in UNITS.items():
        for i, (n1, _, _) in enumerate(units):
            for j, (n2, _, _) in enumerate(units):
                if i == j:
                    continue
                add(f"{n1}2{n2}", F_UNIT, uid + i, uid + j)
        for nm, num, den in units:
            urows.append(f'    {{"{nm}", {num}, {den}}},')
        uid += len(units)
    c_unit = C_UNIT.replace("{U_ROWS}", "\n".join(urows))

    # ---- 温度 ----
    for i, n1 in enumerate(TEMP):
        for j, n2 in enumerate(TEMP):
            if i != j:
                add(f"{n1}2{n2}", F_TEMP, i, j, usage=f"{n1}2{n2} <degrees>")

    # ---- 进制/编码 ----
    for idx, (nm, _, _) in enumerate(RADIX_OPS):
        add(nm, F_RX, idx + 1, usage=f"{nm} <arg>")

    # ---- 文本 ----
    for idx, nm in enumerate(TEXT_OPS):
        add(nm, F_TEXT, idx + 1, usage=f"{nm} [args]")

    # ---- 数学 ----
    for idx, nm in enumerate(MATH_OPS):
        add(nm, F_MATH, idx + 1, usage=f"{nm} [args]")

    # ---- 日期 ----
    for idx, nm in enumerate(DATE_OPS):
        add(nm, F_DATE, idx + 1, usage=f"{nm} [args]")

    # ---- 系统 ----
    for idx, nm in enumerate(SYS_OPS):
        add(nm, F_SYS, idx + 1, usage=nm)

    # ---- 文件 ----
    for idx, nm in enumerate(FILE_OPS):
        add(nm, F_FILE, idx + 1, usage=f"{nm} <path>")

    # ---- 别名 ----
    for nm, aux in ALIASES:
        assert aux.split()[0] in HAND, f"别名目标不存在: {aux}"
        add(nm, F_ALIAS, aux=aux, usage=f"{nm} [args...]  ({aux})")

    total = len(names)
    assert total >= 1000, f"命令总数 {total} < 1000，'1000+ 命令'的承诺不成立"

    # ---- 拼 C ----
    tbl = []
    for name, fam, a, b, aux, usage in entries:
        aux_s = f'"{aux}"' if aux else '""'
        tbl.append(f'    {{"{name}", {fam}, {a}, {b}, {aux_s}, "{usage}"}},')
    gen_tools = ("static const gtool GEN_TOOLS[] = {\n" + "\n".join(tbl) + "\n};\n")

    c = C_HEAD + C_HELPERS + c_unit + C_TEMP + C_RX + C_TEXT + C_MATH \
        + C_DATE + C_SYS + C_FILE + gen_tools + C_ALIAS + C_TAIL
    return c, names


if __name__ == "__main__":
    src, ns = build_gen()
    out = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                       "user", "coreutils", "tools_gen.c")
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write(src)
    print(f"generated {out}: {len(ns)} commands")
