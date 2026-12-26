/*
 * ReyaiOS 8.2 — pkg：软件包管理器
 *
 * 包格式（.rpkg）：**一个 POSIX ustar 归档**，里面有两样东西：
 *     reyai-pkg        元数据（name/version/summary/depends/author 的纯文本行）
 *     files/<路径>      要装到 / 下的每个文件（bin/base64、share/doc/...）
 *
 * 为什么用 tar 而不是自己造一个二进制容器：包必须**可检查**。用 tar 的话
 * `tar tf x.rpkg` 就能看内容，用户不必相信我的话。造一个私有格式的收益是
 * 省几十行解析代码，代价是这个包从此只能由本程序解读 —— 一旦解析有 bug，
 * 连"里面到底是什么"都查不了。initrd 那边吃过一次同样的教训（手写 tar 头
 * 校验和算错，产物谁都读不了），不再犯第二次。
 *
 * ---------------------------------------------------------------
 * 一件必须先说清楚的事：**装上的软件活不过重启**。
 *   ReyaiOS 的内核只有一个内存文件系统（ramfs），没有块设备层、
 *   没有可写的磁盘文件系统。pkg install 写进去的东西在内存里，
 *   关机即消失。
 *   这不是 pkg 的实现缺陷，是存储模型的直接结果。所以：
 *     - pkg install 每次装完都会把这句告示打在屏幕上（不是藏在文档里）；
 *     - 想要"开箱即带"某个软件，用构建脚本的 --preinstall 把它打进镜像：
 *         python build_reyai.py --preinstall base64,calc,hangman
 *       这条路是真正持久的，因为它发生在制作镜像的时候。
 *   把限制说清楚、并给出唯一真正可行的替代路径，比假装它能持久化好。
 * ---------------------------------------------------------------
 *
 * 仓库：/var/cache/rpkg 下的 .rpkg 文件（由构建脚本从 user/pkgsrc/ 编译并打包）
 * 数据库：/var/lib/reyapkg/world      已装包名，每行一个
 *         /var/lib/reyapkg/db/<名字>  元数据 + "----" + 该包安装的文件清单
 */
#include "rey.h"

#define PKG_META_NAME "reyai-pkg"
#define MAX_FILES     64

/* ============================================================ tar 读取 */

typedef struct {
    char name[128];
    u64  size;
    u8   type;                 /* '0' 普通文件, '5' 目录 */
    const u8 *data;            /* 指向归档内的数据区 */
} tentry;

/* 解析 buf[off] 处的 tar 头到 e；返回下一块头的偏移，0 = 结束 */
static usize tar_next(const u8 *buf, usize len, usize off, tentry *e)
{
    if (off + 512 > len) return 0;
    const u8 *h = buf + off;
    if (h[0] == 0) return 0;

    usize nl = 0;
    while (nl < 100 && h[nl]) { e->name[nl] = (char)h[nl]; nl++; }
    e->name[nl] = 0;

    u64 sz = 0;
    for (int i = 0; i < 11; i++) {
        u8 c = h[124 + i];
        if (c >= '0' && c <= '7') sz = sz * 8 + (u64)(c - '0');
        else break;
    }
    e->size = sz;
    e->type = h[156] ? h[156] : '0';

    usize data_off = off + 512;
    if (data_off + sz > len) return 0;      /* 截断的归档：停止而不是读越界 */
    e->data = buf + data_off;
    return data_off + (usize)((sz + 511) / 512) * 512;
}

/* ============================================================ 小工具 */

/* 在 buf 里找 "key: value" 形式的字段，返回值（去掉前导空格）。静态缓冲。 */
static const char *meta_get(const char *meta, const char *key)
{
    static char val[256];
    usize kl = strlen(key);
    const char *p = meta;
    while (*p) {
        const char *nl = strchr(p, '\n');
        usize ll = nl ? (usize)(nl - p) : strlen(p);
        if (ll > kl + 1 && !strncmp(p, key, kl) && p[kl] == ':') {
            const char *v = p + kl + 1;
            while (*v == ' ' || *v == '\t') v++;
            usize vl = (usize)((p + ll) - v);
            if (vl >= sizeof(val)) vl = sizeof(val) - 1;
            memcpy(val, v, vl);
            val[vl] = 0;
            /* 去掉尾部 \r（某些工具写的归档行尾是 CRLF） */
            while (vl && (val[vl - 1] == '\r' || val[vl - 1] == ' ')) val[--vl] = 0;
            return val;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return NULL;
}

/* 递归建目录（含中间层）。返回 0 成功。 */
static int mkdir_p(const char *path)
{
    char buf[PATH_MAX];
    strlcpy(buf, path, sizeof(buf));
    /* 去掉尾部斜杠 */
    usize l = strlen(buf);
    while (l > 1 && buf[l - 1] == '/') buf[--l] = 0;
    for (usize i = 1; i < l; i++) {
        if (buf[i] == '/') {
            buf[i] = 0;
            if (!fs_exists(buf)) sys_mkdir(buf);
            buf[i] = '/';
        }
    }
    if (!fs_exists(buf)) sys_mkdir(buf);
    return fs_isdir(buf) ? 0 : -1;
}

/* 确保 path 的所有父目录存在 */
static void ensure_parents(const char *path)
{
    char d[PATH_MAX];
    path_dir(d, sizeof(d), path);
    if (d[0] && strcmp(d, "/") && strcmp(d, ".")) mkdir_p(d);
}

/* 列出仓库里所有 .rpkg，返回 malloc 的字符串数组（包名，不含路径/后缀） */
static int repo_list(char ***out)
{
    fs_entry *ents = NULL;
    int n = 0;
    if (fs_list(REYAI_PKG_REPO, &ents, &n) < 0) return 0;
    char **v = malloc(sizeof(char *) * (usize)(n + 1));
    int cnt = 0;
    for (int i = 0; i < n && v; i++) {
        const char *nm = ents[i].name;
        usize l = strlen(nm);
        if (l < 6) continue;
        if (strcmp(nm + l - 5, ".rpkg")) continue;
        char *base = strdup(nm);
        base[l - 5] = 0;
        v[cnt++] = base;
    }
    free(ents);
    if (v) v[cnt] = NULL;
    *out = v;
    return cnt;
}

static void repo_free(char **v, int n)
{
    if (!v) return;
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}

/* 把一个 .rpkg 整个读进内存。返回 0 成功。 */
static int pkg_load(const char *name, u8 **out, usize *outlen)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s.rpkg", REYAI_PKG_REPO, name);
    long fd = fs_open(path, O_RDONLY);
    if (fd < 0) return -1;
    usize cap = 65536, len = 0;
    u8 *buf = malloc(cap);
    if (!buf) { fs_close((int)fd); return -1; }
    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            u8 *nb = realloc(buf, cap);
            if (!nb) { free(buf); fs_close((int)fd); return -1; }
            buf = nb;
            if (cap > (16u << 20)) { free(buf); fs_close((int)fd); return -1; }
        }
        long r = fs_read((int)fd, buf + len, 4096);
        if (r < 0) { free(buf); fs_close((int)fd); return -1; }
        if (r == 0) break;
        len += (usize)r;
    }
    fs_close((int)fd);
    *out = buf; *outlen = len;
    return 0;
}

/* 从归档里取出元数据文本（malloc，NUL 结尾） */
static char *pkg_meta(const u8 *buf, usize len)
{
    tentry e;
    usize off = 0;
    while ((off = tar_next(buf, len, off, &e))) {
        if (e.type == '0' && !strcmp(e.name, PKG_META_NAME)) {
            char *m = malloc((usize)e.size + 1);
            if (!m) return NULL;
            memcpy(m, e.data, (usize)e.size);
            m[e.size] = 0;
            return m;
        }
    }
    return NULL;
}

/* ============================================================ 数据库 */

static int db_installed(const char *name)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/db/%s", REYAI_PKG_DB, name);
    return fs_exists(p);
}

static int world_add(const char *name)
{
    if (db_installed(name)) return 0;
    char line[256];
    snprintf(line, sizeof(line), "%s\n", name);
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/world", REYAI_PKG_DB);
    return fs_append_file(p, line, strlen(line)) < 0 ? -1 : 0;
}

static int world_del(const char *name)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/world", REYAI_PKG_DB);
    char *buf = malloc(16384);
    if (!buf) return -1;
    int n = fs_read_file(p, buf, 16384);
    if (n < 0) { free(buf); return -1; }
    buf[n] = 0;
    char out[16384];
    usize o = 0;
    const char *q = buf;
    while (*q) {
        const char *nl = strchr(q, '\n');
        usize ll = nl ? (usize)(nl - q) : strlen(q);
        if (!(ll == strlen(name) && !strncmp(q, name, ll))) {
            if (o + ll + 1 < sizeof(out)) {
                memcpy(out + o, q, ll); o += ll;
                out[o++] = '\n';
            }
        }
        if (!nl) break;
        q = nl + 1;
    }
    out[o] = 0;
    int rc = fs_write_file(p, out, o);
    free(buf);
    return rc < 0 ? -1 : 0;
}

/* ============================================================ 命令 */

static void usage(void)
{
    out_line(STDOUT_FILENO,
        "pkg - ReyaiOS package manager\n"
        "\n"
        "Usage:\n"
        "  pkg list              list installed packages\n"
        "  pkg repo              list packages available in the repository\n"
        "  pkg search <keyword>  search the repository\n"
        "  pkg info <name>       show package details\n"
        "  pkg install <name>... install (dependencies pulled in automatically)\n"
        "  pkg remove <name>...  uninstall\n"
        "  pkg verify [name]     check that installed files still exist\n"
        "  pkg files <name>      list the files a package installed\n"
        "  pkg help              show this help\n"
        "\n"
        "Note: this system uses an in-memory filesystem; installed packages are lost on reboot.\n"
        "      To have a package present at boot, use build_reyai.py\n"
        "      with --preinstall (see /usr/share/doc/reyaios/README).\n");
}

static int cmd_list(void)
{
    char **v = NULL;
    int n = repo_list(&v);      /* 复用仓库列表函数只是为了拿到 malloc 数组 */
    repo_free(v, n);
    (void)n;

    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/world", REYAI_PKG_DB);
    char *buf = malloc(16384);
    if (!buf) return 1;
    int r = fs_read_file(p, buf, 16384);
    if (r <= 0) {
        out_line(STDOUT_FILENO, "(no packages installed yet)");
        free(buf);
        return 0;
    }
    buf[r] = 0;
    out_line(STDOUT_FILENO, "Installed packages:");
    int cnt = 0;
    const char *q = buf;
    while (*q) {
        const char *nl = strchr(q, '\n');
        usize ll = nl ? (usize)(nl - q) : strlen(q);
        if (ll && q[0] != '#') {
            char nm[128];
            if (ll >= sizeof(nm)) ll = sizeof(nm) - 1;
            memcpy(nm, q, ll); nm[ll] = 0;

            char mp[PATH_MAX];
            snprintf(mp, sizeof(mp), "%s/db/%s", REYAI_PKG_DB, nm);
            char *mb = malloc(2048);
            /* meta_get 返回的是**同一个静态缓冲**，两次调用会互相覆盖。
             * 所以必须先取 version、拷走、再取 summary —— 直接把两个返回值
             * 分别存进两个指针，第二个会把第一个的内容改掉，打印出来是
             * version 和 summary 都等于 summary。 */
            static char verbuf[64], sumbuf[256];
            strlcpy(verbuf, "?", sizeof(verbuf));
            sumbuf[0] = 0;
            if (mb && fs_read_file(mp, mb, 2048) > 0) {
                mb[2047] = 0;
                const char *v2 = meta_get(mb, "version");
                if (v2) strlcpy(verbuf, v2, sizeof(verbuf));
                const char *s2 = meta_get(mb, "summary");
                if (s2) strlcpy(sumbuf, s2, sizeof(sumbuf));
            }
            printf("  %-14s %-8s %s\n", nm, verbuf, sumbuf);
            free(mb);
            cnt++;
        }
        if (!nl) break;
        q = nl + 1;
    }
    printf("%d total.\n", cnt);
    free(buf);
    return 0;
}

static int cmd_repo(void)
{
    char **v = NULL;
    int n = repo_list(&v);
    if (n == 0) {
        out_line(STDOUT_FILENO, "Repository is empty (no .rpkg under /var/cache/rpkg)");
        return 0;
    }
    out_line(STDOUT_FILENO, "Packages in the repository:");
    for (int i = 0; i < n; i++) {
        u8 *buf = NULL; usize len = 0;
        const char *ver = "?", *sum = "";
        if (pkg_load(v[i], &buf, &len) == 0) {
            char *m = pkg_meta(buf, len);
            if (m) {
                const char *a = meta_get(m, "version");
                const char *b = meta_get(m, "summary");
                static char vb[64], sb[256];
                if (a) strlcpy(vb, a, sizeof(vb));
                if (b) strlcpy(sb, b, sizeof(sb));
                ver = a ? vb : "?";
                sum = b ? sb : "";
                printf("  %-14s %-8s %s%s\n", v[i], ver, sum,
                       db_installed(v[i]) ? "  [installed]" : "");
                free(m);
            } else {
                printf("  %-14s (metadata missing)\n", v[i]);
            }
            free(buf);
        } else {
            printf("  %-14s (unreadable)\n", v[i]);
        }
    }
    printf("%d total. Use 'pkg install <name>' to install.\n", n);
    repo_free(v, n);
    return 0;
}

static int cmd_search(const char *kw)
{
    char **v = NULL;
    int n = repo_list(&v);
    int hits = 0;
    for (int i = 0; i < n; i++) {
        u8 *buf = NULL; usize len = 0;
        if (pkg_load(v[i], &buf, &len) != 0) continue;
        char *m = pkg_meta(buf, len);
        if (m) {
            /* 同上：meta_get 的静态缓冲，取一个拷一个 */
            static char sumbuf[256], descbuf[512];
            sumbuf[0] = 0; descbuf[0] = 0;
            const char *s2 = meta_get(m, "summary");
            if (s2) strlcpy(sumbuf, s2, sizeof(sumbuf));
            const char *d2 = meta_get(m, "description");
            if (d2) strlcpy(descbuf, d2, sizeof(descbuf));

            const char *sum = sumbuf, *desc = descbuf;
            if (strstr(v[i], kw) || (sum[0] && strstr(sum, kw)) ||
                (desc[0] && strstr(desc, kw))) {
                printf("  %-14s %s\n", v[i], sum);
                hits++;
            }
            free(m);
        }
        free(buf);
    }
    repo_free(v, n);
    if (!hits) printf("No package matches '%s'.\n", kw);
    return hits ? 0 : 1;
}

static int cmd_info(const char *name)
{
    u8 *buf = NULL; usize len = 0;
    if (pkg_load(name, &buf, &len) != 0) {
        fprintf(STDERR_FILENO, "pkg: '%s' is not in the repository\n", name);
        return 1;
    }
    char *m = pkg_meta(buf, len);
    printf("Package: %s\n", name);
    if (m) {
        const char *k;
        if ((k = meta_get(m, "version")))     printf("Version: %s\n", k);
        if ((k = meta_get(m, "summary")))     printf("Summary: %s\n", k);
        if ((k = meta_get(m, "description"))) printf("Details: %s\n", k);
        if ((k = meta_get(m, "author")))      printf("Author:  %s\n", k);
        if ((k = meta_get(m, "depends"))) {
            if (k[0]) printf("Deps:    %s\n", k);
        }
    } else {
        out_line(STDOUT_FILENO, "(this package has no metadata)");
    }
    printf("Status:  %s\n", db_installed(name) ? "installed" : "not installed");

    /* 列出包内文件 */
    out_line(STDOUT_FILENO, "Files:");
    tentry e; usize off = 0;
    while ((off = tar_next(buf, len, off, &e))) {
        if (e.type == '0' && str_has_prefix(e.name, "files/"))
            printf("  /%s  (%llu bytes)\n", e.name + 6, (unsigned long long)e.size);
    }
    free(m);
    free(buf);
    return 0;
}

/* 记录安装清单：db/<name> = 元数据 + "----\n" + 每个安装路径 */
static void db_write(const char *name, const char *meta, char paths[][PATH_MAX],
                     int np)
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/db", REYAI_PKG_DB);
    mkdir_p(dir);

    usize cap = 8192 + (usize)np * (PATH_MAX + 2);
    char *out = malloc(cap);
    if (!out) return;
    usize o = 0;
    if (meta) {
        usize ml = strlen(meta);
        if (ml > 4096) ml = 4096;
        memcpy(out, meta, ml); o = ml;
        if (!ml || out[ml - 1] != '\n') out[o++] = '\n';
    }
    memcpy(out + o, "----\n", 5); o += 5;
    for (int i = 0; i < np; i++) {
        usize l = strlen(paths[i]);
        if (o + l + 1 >= cap) break;
        memcpy(out + o, paths[i], l); o += l;
        out[o++] = '\n';
    }
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/db/%s", REYAI_PKG_DB, name);
    fs_write_file(p, out, o);
    free(out);
}

/* 安装一个包（不处理依赖）。返回 0 成功。 */
static int install_one(const char *name)
{
    if (db_installed(name)) {
        printf("%s is already installed.\n", name);
        return 0;
    }
    u8 *buf = NULL; usize len = 0;
    if (pkg_load(name, &buf, &len) != 0) {
        fprintf(STDERR_FILENO, "pkg: '%s' is not in the repository\n", name);
        return 1;
    }
    char *meta = pkg_meta(buf, len);

    static char paths[MAX_FILES][PATH_MAX];
    int np = 0;
    u64 total = 0;
    int failed = 0;

    tentry e; usize off = 0;
    while ((off = tar_next(buf, len, off, &e))) {
        if (e.type != '0') continue;
        if (!str_has_prefix(e.name, "files/")) continue;
        if (np >= MAX_FILES) { failed = 1; break; }

        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "/%s", e.name + 6);
        ensure_parents(dst);
        if (fs_write_file(dst, e.data, (usize)e.size) < 0) {
            fprintf(STDERR_FILENO, "pkg: failed to write %s\n", dst);
            failed = 1;
            continue;
        }
        strlcpy(paths[np], dst, PATH_MAX);
        np++;
        total += e.size;
    }

    if (failed) {
        /* 部分失败：把已经写下去的撤掉，别留一个半成品安装记录 */
        for (int i = 0; i < np; i++) sys_unlink(paths[i], 0);
        free(meta); free(buf);
        fprintf(STDERR_FILENO, "pkg: %s install failed (rolled back)\n", name);
        return 1;
    }

    db_write(name, meta, paths, np);
    world_add(name);
    printf("Installed %s: %d files, %llu bytes.\n", name, np,
           (unsigned long long)total);
    free(meta); free(buf);
    return 0;
}

static int cmd_install(int argc, char **argv, int i0)
{
    int rc = 0;
    for (int i = i0; i < argc; i++) {
        /* 依赖：先装依赖的依赖（单层递归足够 —— 这个仓库里不会出现深链） */
        u8 *buf = NULL; usize len = 0;
        if (pkg_load(argv[i], &buf, &len) == 0) {
            char *m = pkg_meta(buf, len);
            if (m) {
                const char *dep = meta_get(m, "depends");
                if (dep && dep[0]) {
                    char dbuf[256];
                    strlcpy(dbuf, dep, sizeof(dbuf));
                    char *tok = dbuf;
                    while (*tok) {
                        char *comma = strchr(tok, ',');
                        if (comma) *comma = 0;
                        while (*tok == ' ') tok++;
                        if (*tok && !db_installed(tok)) {
                            printf("(dependency) installing %s first\n", tok);
                            if (install_one(tok)) rc = 1;
                        }
                        if (!comma) break;
                        tok = comma + 1;
                    }
                }
                free(m);
            }
            free(buf);
        }
        if (install_one(argv[i])) rc = 1;
    }
    if (rc == 0) {
        out_line(STDOUT_FILENO,
            "Note: this system uses an in-memory filesystem; the packages above are lost on reboot.\n"
            "      To have them present at boot, use --preinstall when building the image.");
    }
    return rc;
}

static int cmd_remove(int argc, char **argv, int i0)
{
    int rc = 0;
    for (int i = i0; i < argc; i++) {
        const char *name = argv[i];
        if (!db_installed(name)) {
            fprintf(STDERR_FILENO, "pkg: %s is not installed\n", name);
            rc = 1;
            continue;
        }
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/db/%s", REYAI_PKG_DB, name);
        char *buf = malloc(65536);
        if (!buf) { rc = 1; continue; }
        int n = fs_read_file(p, buf, 65536);
        if (n < 0) { free(buf); rc = 1; continue; }
        buf[n] = 0;

        /* 清单在 "----" 之后 */
        char *mark = strstr(buf, "\n----\n");
        if (!mark) mark = strstr(buf, "----\n");
        int removed = 0;
        if (mark) {
            char *q = mark + (mark[0] == '\n' ? 6 : 5);
            while (*q) {
                char *nl = strchr(q, '\n');
                usize ll = nl ? (usize)(nl - q) : strlen(q);
                if (ll) {
                    char fp[PATH_MAX];
                    if (ll >= sizeof(fp)) ll = sizeof(fp) - 1;
                    memcpy(fp, q, ll); fp[ll] = 0;
                    if (sys_unlink(fp, 0) == 0) removed++;
                }
                if (!nl) break;
                q = nl + 1;
            }
        }
        sys_unlink(p, 0);
        world_del(name);
        printf("Removed %s (%d files deleted).\n", name, removed);
        free(buf);
    }
    return rc;
}

static int cmd_verify(const char *name)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/db/%s", REYAI_PKG_DB, name);
    char *buf = malloc(65536);
    if (!buf) return 1;
    int n = fs_read_file(p, buf, 65536);
    if (n < 0) {
        fprintf(STDERR_FILENO, "pkg: %s is not installed\n", name);
        free(buf);
        return 1;
    }
    buf[n] = 0;
    char *mark = strstr(buf, "----\n");
    int missing = 0, total = 0;
    if (mark) {
        char *q = mark + 5;
        while (*q) {
            char *nl = strchr(q, '\n');
            usize ll = nl ? (usize)(nl - q) : strlen(q);
            if (ll) {
                char fp[PATH_MAX];
                if (ll >= sizeof(fp)) ll = sizeof(fp) - 1;
                memcpy(fp, q, ll); fp[ll] = 0;
                total++;
                if (!fs_exists(fp)) {
                    printf("  missing: %s\n", fp);
                    missing++;
                }
            }
            if (!nl) break;
            q = nl + 1;
        }
    }
    printf("%s: %d files, %d missing%s\n", name, total, missing,
           missing ? "  <-- reinstall with: pkg install " : "  OK");
    if (missing) printf("    pkg install %s\n", name);
    free(buf);
    return missing ? 1 : 0;
}

static int cmd_files(const char *name)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/db/%s", REYAI_PKG_DB, name);
    char *buf = malloc(65536);
    if (!buf) return 1;
    int n = fs_read_file(p, buf, 65536);
    if (n < 0) {
        fprintf(STDERR_FILENO, "pkg: %s is not installed\n", name);
        free(buf);
        return 1;
    }
    buf[n] = 0;
    char *mark = strstr(buf, "----\n");
    if (mark) {
        char *q = mark + 5;
        while (*q) {
            char *nl = strchr(q, '\n');
            usize ll = nl ? (usize)(nl - q) : strlen(q);
            if (ll) { out_n(STDOUT_FILENO, q, ll); out_char(STDOUT_FILENO, '\n'); }
            if (!nl) break;
            q = nl + 1;
        }
    }
    free(buf);
    return 0;
}

/* 检查全部已装包的完整性 */
static int verify_all(void)
{
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/world", REYAI_PKG_DB);
    char *buf = malloc(16384);
    if (!buf) return 1;
    int n = fs_read_file(p, buf, 16384);
    int rc = 0;
    if (n > 0) {
        buf[n] = 0;
        char *q = buf;
        while (*q) {
            char *nl = strchr(q, '\n');
            usize ll = nl ? (usize)(nl - q) : strlen(q);
            if (ll) {
                char nm[128];
                if (ll >= sizeof(nm)) ll = sizeof(nm) - 1;
                memcpy(nm, q, ll); nm[ll] = 0;
                if (nm[0] != '#' && cmd_verify(nm)) rc = 1;
            }
            if (!nl) break;
            q = nl + 1;
        }
    }
    free(buf);
    return rc;
}

int main(int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : "help";

    /* 数据库目录必须在任何操作前就位 —— 首次启动时 initrd 里只有 world 文件 */
    {
        char d[PATH_MAX];
        snprintf(d, sizeof(d), "%s/db", REYAI_PKG_DB);
        if (!fs_exists(d)) mkdir_p(d);
    }

    if (!strcmp(sub, "help") || !strcmp(sub, "--help") || !strcmp(sub, "-h")) {
        usage();
        return 0;
    }
    if (!strcmp(sub, "list"))   return cmd_list();
    if (!strcmp(sub, "repo"))   return cmd_repo();
    if (!strcmp(sub, "verify")) {
        if (argc > 2) return cmd_verify(argv[2]);
        return verify_all();
    }
    if (!strcmp(sub, "search")) {
        if (argc < 3) { fprintf(STDERR_FILENO, "pkg: search needs a keyword\n"); return 2; }
        return cmd_search(argv[2]);
    }
    if (!strcmp(sub, "info") || !strcmp(sub, "files")) {
        if (argc < 3) { fprintf(STDERR_FILENO, "pkg: %s needs a package name\n", sub); return 2; }
        return !strcmp(sub, "info") ? cmd_info(argv[2]) : cmd_files(argv[2]);
    }
    if (!strcmp(sub, "install")) {
        if (argc < 3) { fprintf(STDERR_FILENO, "pkg: install needs a package name\n"); return 2; }
        return cmd_install(argc, argv, 2);
    }
    if (!strcmp(sub, "remove") || !strcmp(sub, "uninstall")) {
        if (argc < 3) { fprintf(STDERR_FILENO, "pkg: remove needs a package name\n"); return 2; }
        return cmd_remove(argc, argv, 2);
    }

    fprintf(STDERR_FILENO, "pkg: unknown subcommand '%s'\n", sub);
    usage();
    return 2;
}
