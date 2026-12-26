/*
 * ReyaiOS 运行库 — 账号与身份
 *
 * 账号库就是两个文本文件（Unix 一直如此）：
 *   /etc/passwd   name:uid:gid:gecos:home:shell
 *   /etc/shadow   name:salt:hex(sha256)
 *
 * 散列方式：sha256("<salt>" + ":" + "<password>")，盐明文存在 shadow 里。
 * 定成"三段冒号分隔"是有意的：盐和散列都是纯十六进制，字段里不可能出现
 * 冒号，所以解析不需要任何转义规则（早先写过 name:$rey1$salt$hash 的形式，
 * 结果 '$' 和字段分隔符混在一起，解析要多一层状态机，纯属自找麻烦）。
 * 这**不是**生产级的口令方案 —— 没有迭代拉伸（不像 crypt(3) 的 5000 轮），
 * 也没有 constant-time 比较。它挡的是"明文存口令"这种低级问题，挡住的是
 * 顺手一读就能拿到别人口令的场景；挡住的是**离线暴破**吗？挡不住。
 * 为什么还这么做：内核没有可信时钟、没有熵源，任何"增强"都只是自我安慰。
 * 与其编一个看起来很安全的东西，不如把边界写清楚。
 * 比对本身用了 constant-time 写法（不提前 return），这一点是能真正做到
 * 且成本为零的，所以做了。
 */
#include "rey.h"

/* 全局身份（os_identity_init 填充；子程序在 exec 后自己再填一次） */
const char *g_user = "root";
int         g_uid = 0;
const char *g_home = "/root";
const char *g_hostname = REYAI_HOSTNAME;
const char *g_argv0 = "?";

const char *prog_name(void)
{
    const char *b = path_base(g_argv0);
    return (b && *b) ? b : "?";
}

void os_identity_init(void)
{
    /* 真实身份来自内核（SYS_GETUID）—— init 的会话子进程在 exec 前
     * setuid 过了，这里若再拿 0 硬当 uid 用，所有用户都会显示成 root。 */
    g_uid = (int)sys_getuid();
    /* 环境是通过"内核里继承的 cwd + /etc 文件"表达的，没有 envp。
     * 所以身份靠 /etc/passwd 里的 uid 反查，以及 /etc/hostname。 */
    char buf[256];
    if (fs_read_file("/etc/hostname", buf, sizeof(buf)) > 0) {
        char *nl = strchr(buf, '\n');
        if (nl) *nl = 0;
        if (buf[0]) g_hostname = strdup(buf);
    }
    acct a;
    if (acct_by_uid(g_uid, &a)) {
        g_user = strdup(a.name);
        g_home = strdup(a.home);
    }
}

/* ------------------------------------------------------------- 解析工具 */
/* 按分隔符切出第 idx 个字段（跳过前 skip 个分隔符）。返回字段长度，-1 越界。 */
static int field(const char *line, int idx, char *out, usize cap)
{
    int cur = 0;
    const char *p = line;
    while (cur < idx && *p) {
        if (*p == ':') cur++;
        p++;
    }
    if (cur != idx) return -1;
    usize n = 0;
    while (*p && *p != ':' && n + 1 < cap) out[n++] = *p++;
    out[n] = 0;
    return (int)n;
}

static int parse_passwd(const char *line, acct *out)
{
    if (!line[0] || line[0] == '#') return -1;
    char uid[32], gid[32];
    if (field(line, 0, out->name, sizeof(out->name)) < 0) return -1;
    if (field(line, 1, uid, sizeof(uid)) < 0) return -1;
    if (field(line, 2, gid, sizeof(gid)) < 0) return -1;
    if (field(line, 3, out->gecos, sizeof(out->gecos)) < 0) return -1;
    if (field(line, 4, out->home, sizeof(out->home)) < 0) return -1;
    if (field(line, 5, out->shell, sizeof(out->shell)) < 0) return -1;
    out->uid = atoi(uid);
    out->gid = atoi(gid);
    return 0;
}

/* 遍历 /etc/passwd 的每一行 */
static int passwd_each(int idx_want, acct *out, int match_uid, const char *match_name)
{
    char *buf = malloc(8192);
    if (!buf) return 0;
    int n = fs_read_file(REYAI_PASSWD, buf, 8192);
    if (n <= 0) { free(buf); return 0; }
    buf[n] = 0;

    int idx = 0, found = 0;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        acct a;
        if (parse_passwd(p, &a) == 0) {
            int hit = 0;
            if (idx_want >= 0 && idx == idx_want) hit = 1;
            if (match_uid >= 0 && a.uid == match_uid) hit = 1;
            if (match_name && strcmp(a.name, match_name) == 0) hit = 1;
            if (hit) { *out = a; found = 1; break; }
            idx++;
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    return found;
}

int acct_lookup(const char *name, acct *out)
{
    return passwd_each(-1, out, -1, name);
}

int acct_by_uid(int uid, acct *out)
{
    return passwd_each(-1, out, uid, NULL);
}

int acct_at(int idx, acct *out)
{
    return passwd_each(idx, out, -1, NULL);
}

int acct_count(void)
{
    acct a;
    int n = 0;
    while (acct_at(n, &a)) n++;
    return n;
}

/* --------------------------------------------------------------- 校验 */
/* constant-time 的十六进制串比较：长度不等直接失败，否则整串都过一遍，
 * 不因为"前面已经错了"提前返回（避免用耗时泄露前缀匹配长度）。 */
static int hex_eq_ct(const char *a, const char *b)
{
    usize la = strlen(a), lb = strlen(b);
    if (la != lb || la == 0) return 0;
    u8 diff = 0;
    for (usize i = 0; i < la; i++) diff |= (u8)(to_lower(a[i]) ^ to_lower(b[i]));
    return diff == 0;
}

int acct_auth(const char *name, const char *password)
{
    char *buf = malloc(8192);
    if (!buf) return -1;
    int n = fs_read_file(REYAI_SHADOW, buf, 8192);
    if (n <= 0) { free(buf); return -1; }
    buf[n] = 0;

    int rc = -1;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (p[0] && p[0] != '#') {
            char uname[64], salt[64], hash[128];
            if (field(p, 0, uname, sizeof(uname)) >= 0 &&
                field(p, 1, salt, sizeof(salt)) >= 0 &&
                field(p, 2, hash, sizeof(hash)) >= 0) {
                if (strcmp(uname, name) == 0) {
                    char material[256];
                    snprintf(material, sizeof(material), "%s:%s", salt, password);
                    char got[65];
                    sha256_hex(material, strlen(material), got);
                    rc = hex_eq_ct(got, hash) ? 0 : -1;
                    break;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(buf);
    return rc;
}
