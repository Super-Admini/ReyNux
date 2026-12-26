/*
 * ReyaiOS 运行库 — 文件、目录、路径
 *
 * 内核的 VFS 只认**绝对路径**（ramfs 从根开始逐段解析），所以所有相对路径
 * 都在这一层拼成绝对路径并做规范化解算。这也是"进程 cwd"必须放在内核侧
 * 的原因：exec 会换掉整个用户态映像，只有内核里的那个字符串能活下来，
 * 让被启动的程序知道自己站在哪个目录。
 *
 * 路径缓冲区一律给 PATH_MAX(512)。内核读路径参数是逐字节拷到 NUL 为止，
 * 不会越过字符串本身，所以不需要额外的余量。
 */
#include "rey.h"

static char g_cwd[PATH_MAX] = "/";

/* ---------------------------------------------------------------- 基础 */
long fs_open(const char *path, int flags) { return sys_open(path, flags); }

long fs_read(int fd, void *buf, usize n)
{
    return sys_read(fd, buf, n);
}

long fs_write(int fd, const void *buf, usize n)
{
    return sys_write(fd, buf, n);
}

long fs_close(int fd) { return sys_close(fd); }

int fs_exists(const char *path)
{
    u64 sz; int ty;
    return sys_fstat(path, &sz, &ty) == 0;
}

int fs_isdir(const char *path)
{
    u64 sz; int ty;
    if (sys_fstat(path, &sz, &ty) != 0) return 0;
    return ty == VN_DIR;
}

int fs_isfile(const char *path)
{
    u64 sz; int ty;
    if (sys_fstat(path, &sz, &ty) != 0) return 0;
    return ty == VN_FILE;
}

long fs_size(const char *path)
{
    u64 sz; int ty;
    if (sys_fstat(path, &sz, &ty) != 0) return -1;
    return (long)sz;
}

const char *vn_type_name(int t)
{
    switch (t) {
    case VN_DIR:  return "dir";
    case VN_FILE: return "file";
    case VN_DEV:  return "dev";
    default:      return "?";
    }
}

/* ---------------------------------------------------------------- 路径 */
/* 就地规范化：必须在**绝对路径**上调用。处理 //、.、..、结尾斜杠。 */
void path_norm(char *p)
{
    char out[PATH_MAX];
    int n = 0;
    usize len = strlen(p);
    usize i = 0;
    out[0] = 0;

    while (i < len) {
        while (i < len && p[i] == '/') i++;
        usize s = i;
        while (i < len && p[i] != '/') i++;
        usize cl = i - s;
        if (cl == 0) break;
        if (cl == 1 && p[s] == '.') continue;                 /* "." 丢掉 */
        if (cl == 2 && p[s] == '.' && p[s + 1] == '.') {      /* ".." 弹一层 */
            while (n > 0 && out[n - 1] != '/') n--;
            if (n > 0) n--;
            continue;
        }
        if ((usize)n + 1 + cl + 1 >= sizeof(out)) break;
        out[n++] = '/';
        memcpy(out + n, p + s, cl);
        n += (int)cl;
    }
    if (n == 0) out[n++] = '/';
    out[n] = 0;
    memcpy(p, out, (usize)n + 1);
}

int path_abs_into(char *out, usize cap, const char *path, const char *cwd)
{
    if (!path || !*path) return -1;
    if (path[0] == '/') {
        strlcpy(out, path, cap);
    } else {
        strlcpy(out, cwd && *cwd ? cwd : "/", cap);
        if (strcmp(out, "/") != 0) strcat0(out, "/", cap);
        strcat0(out, path, cap);
    }
    path_norm(out);
    return 0;
}

static char g_absbuf[PATH_MAX];
const char *fs_abs(const char *path)
{
    path_abs_into(g_absbuf, sizeof(g_absbuf), path, g_cwd);
    return g_absbuf;
}

int fs_abs_into(char *out, usize cap, const char *path)
{
    return path_abs_into(out, cap, path, g_cwd);
}

const char *path_base(const char *p)
{
    const char *b = strrchr(p, '/');
    return b ? b + 1 : p;
}

void path_dir(char *out, usize cap, const char *p)
{
    const char *b = strrchr(p, '/');
    if (!b) { strlcpy(out, ".", cap); return; }
    if (b == p) { strlcpy(out, "/", cap); return; }
    usize n = (usize)(b - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
}

const char *path_ext(const char *p)
{
    const char *b = path_base(p);
    const char *d = strrchr(b, '.');
    return (d && d != b) ? d : "";
}

/* ------------------------------------------------------------- 工作目录 */
int fs_refresh_cwd(void)
{
    if (sys_getcwd(g_cwd, sizeof(g_cwd)) < 0) return -1;
    return 0;
}

int fs_chdir(const char *path)
{
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    if (sys_chdir(ab) < 0) return -1;
    strlcpy(g_cwd, ab, sizeof(g_cwd));
    return 0;
}

const char *fs_getcwd(void)
{
    /* 以内核为准：fork 出来的子进程可能已经被 exec 换过映像。 */
    fs_refresh_cwd();
    return g_cwd;
}

/* ---------------------------------------------------------------- 目录 */
int fs_mkdir_p(const char *path)
{
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    if (strcmp(ab, "/") == 0) return 0;

    usize len = strlen(ab);
    for (usize i = 1; i <= len; i++) {
        if (ab[i] != '/' && ab[i] != 0) continue;
        char save = ab[i];
        ab[i] = 0;
        if (!fs_isdir(ab) && sys_mkdir(ab) < 0) {
            ab[i] = save;
            if (!fs_isdir(ab)) return -1;
        }
        ab[i] = save;
    }
    return 0;
}

int fs_ensure_dir(const char *path) { return fs_mkdir_p(path); }

int fs_touch(const char *path)
{
    long fd = fs_open(path, O_WRONLY | O_CREAT);
    if (fd < 0) return -1;
    fs_close(fd);
    return 0;
}

/* 列目录。返回 0 成功（out 是 malloc 的数组，调用方 free），-1 失败。
 * 按名字排序（大小写不敏感）—— 目录顺序取决于插入顺序，不排的话每次
 * 看起来都不一样，`ls` 和文件管理器都会显得随机。 */
static int entry_cmp(const fs_entry *a, const fs_entry *b)
{
    int r = strcasecmp(a->name, b->name);
    if (r) return r;
    return strcmp(a->name, b->name);
}

int fs_list(const char *dir, fs_entry **out, int *count)
{
    int cap = 32, n = 0;
    fs_entry *arr = malloc((usize)cap * sizeof(fs_entry));
    if (!arr) return -1;

    char base[PATH_MAX];
    fs_abs_into(base, sizeof(base), dir);

    for (u64 i = 0;; i++) {
        char name[NAME_MAX];
        int type = 0;
        long r = sys_readdir(base, i, name, sizeof(name), &type);
        if (r <= 0) break;
        if (n == cap) {
            cap *= 2;
            fs_entry *na = realloc(arr, (usize)cap * sizeof(fs_entry));
            if (!na) { free(arr); return -1; }
            arr = na;
        }
        strlcpy(arr[n].name, name, NAME_MAX);
        arr[n].type = type;
        arr[n].size = 0;
        if (type == VN_FILE) {
            char full[PATH_MAX];
            strlcpy(full, base, sizeof(full));
            if (strcmp(full, "/") != 0) strcat0(full, "/", sizeof(full));
            strcat0(full, name, sizeof(full));
            u64 sz = 0; int t2 = 0;
            if (sys_fstat(full, &sz, &t2) == 0) arr[n].size = sz;
        }
        n++;
    }

    for (int i = 1; i < n; i++) {           /* 插入排序，目录不大 */
        fs_entry key = arr[i];
        int j = i - 1;
        while (j >= 0 && entry_cmp(&arr[j], &key) > 0) { arr[j + 1] = arr[j]; j--; }
        arr[j + 1] = key;
    }
    *out = arr;
    *count = n;
    return 0;
}

int fs_count(const char *dir)
{
    int cap = 32, n = 0;
    fs_entry *arr = malloc((usize)cap * sizeof(fs_entry));
    if (!arr) return -1;
    for (u64 i = 0;; i++) {
        char name[NAME_MAX]; int type = 0;
        if (sys_readdir(dir, i, name, sizeof(name), &type) <= 0) break;
        n++;
    }
    free(arr);
    return n;
}

/* 拼一个子路径（用于遍历） */
static void join_into(char *out, usize cap, const char *dir, const char *name)
{
    strlcpy(out, dir, cap);
    if (strcmp(out, "/") != 0) strcat0(out, "/", cap);
    strcat0(out, name, cap);
}

/* ------------------------------------------------------------ 读写文件 */
int fs_read_file(const char *path, char *buf, usize cap)
{
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    long fd = fs_open(ab, O_RDONLY);
    if (fd < 0) return -1;
    long total = 0;
    while ((usize)total + 1 < cap) {
        long r = fs_read(fd, buf + total, cap - 1 - (usize)total);
        if (r <= 0) break;
        total += r;
    }
    fs_close(fd);
    buf[total] = 0;
    return (int)total;
}

/* 整文件覆盖写。O_TRUNC 很关键 —— 少了它，新内容比旧内容短时会把上一次
 * 的尾巴留在后面（内核侧已把这个 flag 实现出来，见 vfs_open）。 */
int fs_write_file(const char *path, const void *data, usize n)
{
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    long fd = fs_open(ab, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) return -1;
    long wrote = 0;
    if (n) wrote = fs_write(fd, data, n);
    fs_close(fd);
    return (wrote == (long)n) ? 0 : -1;
}

int fs_append_file(const char *path, const void *data, usize n)
{
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    long fd = fs_open(ab, O_WRONLY | O_CREAT);
    if (fd < 0) return -1;
    sys_lseek(fd, 0, 2);                 /* 移到末尾 */
    long wrote = 0;
    if (n) wrote = fs_write(fd, data, n);
    fs_close(fd);
    return (wrote == (long)n) ? 0 : -1;
}

int fs_copy_file(const char *src, const char *dst)
{
    char s[PATH_MAX], d[PATH_MAX];
    fs_abs_into(s, sizeof(s), src);
    fs_abs_into(d, sizeof(d), dst);
    long in = fs_open(s, O_RDONLY);
    if (in < 0) return -1;
    long out = fs_open(d, O_WRONLY | O_CREAT | O_TRUNC);
    if (out < 0) { fs_close(in); return -1; }

    char buf[1024];
    int rc = 0;
    for (;;) {
        long r = fs_read(in, buf, sizeof(buf));
        if (r < 0) { rc = -1; break; }
        if (r == 0) break;
        long w = fs_write(out, buf, (usize)r);
        if (w != r) { rc = -1; break; }
    }
    fs_close(in);
    fs_close(out);
    return rc;
}

/* 递归删除（rm -r）。深度上限防住环状/超深目录把栈打穿。 */
static int remove_r(const char *abs, int depth)
{
    if (depth > 24) return -1;
    if (fs_isdir(abs)) {
        fs_entry *arr = NULL;
        int n = 0;
        if (fs_list(abs, &arr, &n) < 0) return -1;
        for (int i = 0; i < n; i++) {
            char sub[PATH_MAX];
            join_into(sub, sizeof(sub), abs, arr[i].name);
            if (remove_r(sub, depth + 1) < 0) { free(arr); return -1; }
        }
        free(arr);
        if (strcmp(abs, "/") == 0) return -1;     /* 绝不动根 */
        return sys_unlink(abs, 1);
    }
    return sys_unlink(abs, 0);
}

int fs_remove_r(const char *path)
{
    char ab[PATH_MAX];
    fs_abs_into(ab, sizeof(ab), path);
    if (strcmp(ab, "/") == 0) return -1;
    return remove_r(ab, 0);
}
