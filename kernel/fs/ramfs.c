/*
 * ReyNux Kernel — ramfs：内存文件系统
 *
 * 节点 = 目录/文件/设备。文件数据为可增长的字节缓冲；设备文件由
 * read/write 回调承载（devfs 复用此机制挂 /dev/console）。
 *
 * 启动时把 initrd（tar）解包到根目录。
 */
#include "reynux/kernel.h"

typedef struct ramfs_node {
    char name[128];
    int  type;             /* VN_DIR / VN_FILE / VN_DEV */
    u8  *data;             /* 文件数据 */
    u64  size;
    u64  cap;
    list children;         /* 目录子节点 */
    list_node link;        /* 父的 children */
    struct ramfs_node *parent;
    /* ReyNux 3.0：权限位/属主/链接计数（chmod/statx 的地基）。
     * mode 为 POSIX 风格：类型位 | 权限位。硬链接不做 —— 节点单父，
     * 真正的 nlink>1 只有磁盘 FS（ReyNuxFS）才诚实支撑。 */
    u32 mode;
    u32 uid;
    u32 gid;
    u32 nlink;
    vnode vn;
    /* 设备回调 */
    int (*dev_read)(void *buf, u64 off, u64 len);
    int (*dev_write)(const void *buf, u64 off, u64 len);
} ramfs_node;

static ramfs_node *ramfs_root_node;

static void ramfs_vn_ref(vnode *vn) { atomic_inc32(&vn->refs); }
static void ramfs_vn_unref(vnode *vn)
{
    if (atomic_dec32(&vn->refs) == 0) {
        ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
        /* 根节点不释放 */
        (void)n;
    }
}
static int ramfs_vn_read(vnode *vn, void *buf, u64 off, u64 len)
{
    ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
    if (n->type == VN_DEV) return n->dev_read(buf, off, len);
    if (off >= n->size) return 0;
    u64 n2 = MIN(len, n->size - off);
    memcpy(buf, n->data + off, n2);
    return (int)n2;
}
static int ramfs_vn_write(vnode *vn, const void *buf, u64 off, u64 len)
{
    ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
    if (n->type == VN_DEV) return n->dev_write(buf, off, len);
    /* off 可由 lseek 设成极大值：off+len 回绕会绕过扩容检查，随后
     * n->data + off 变成任意地址写。也别让 ALIGN_UP 再溢出。 */
    if (off > ~0ULL - len) return REYNUX_EINVAL;
    u64 need = off + len;
    if (need > ~0ULL - 4095) return REYNUX_EINVAL;
    if (need > n->cap) {
        u64 nc = ALIGN_UP(need, 4096);
        u8 *nd = kmalloc(nc);
        if (!nd) return REYNUX_ENOMEM;
        if (n->data) { memcpy(nd, n->data, n->size); kfree(n->data); }
        n->data = nd; n->cap = nc;
    }
    memcpy(n->data + off, buf, len);
    if (need > n->size) n->size = need;
    vn->size = n->size;
    return (int)len;
}
static int ramfs_vn_lookup(vnode *dir, const char *name, u32 len, vnode **out)
{
    ramfs_node *d = CONTAINER_OF(dir, ramfs_node, vn);
    list_node *n;
    LIST_FOR_EACH(n, &d->children) {
        ramfs_node *c = CONTAINER_OF(n, ramfs_node, link);
        if (strlen(c->name) == len && strncmp(c->name, name, len) == 0) {
            c->vn.ops->ref(&c->vn);
            *out = &c->vn;
            return 0;
        }
    }
    return -1;
}
static int ramfs_vn_create(vnode *dir, const char *name, u32 len, int type, vnode **out)
{
    ramfs_node *d = CONTAINER_OF(dir, ramfs_node, vn);
    ramfs_node *c = kmalloc(sizeof(*c));
    if (!c) return -1;
    memset(c, 0, sizeof(*c));
    u32 l = MIN(len, sizeof(c->name) - 1);
    memcpy(c->name, name, l); c->name[l] = 0;
    c->type = type;
    c->parent = d;
    c->mode = (type == VN_DIR ? 0x4000u : type == VN_DEV ? 0x2000u : 0x8000u) | 0755;
    c->nlink = 1;
    thread *t = current_thread();
    if (t && t->proc) { c->uid = t->proc->uid; c->gid = t->proc->gid; }
    list_init(&c->children);
    c->vn.ops = dir->ops;
    c->vn.type = type;
    atomic_store32(&c->vn.refs, 1);
    list_push_back(&d->children, &c->link);
    c->vn.ops->ref(&c->vn);
    *out = &c->vn;
    return 0;
}
static int ramfs_vn_unlink(vnode *dir, const char *name, u32 len)
{
    ramfs_node *d = CONTAINER_OF(dir, ramfs_node, vn);
    list_node *n;
    LIST_FOR_EACH(n, &d->children) {
        ramfs_node *c = CONTAINER_OF(n, ramfs_node, link);
        if (strlen(c->name) == len && strncmp(c->name, name, len) == 0) {
            list_remove(&d->children, n);
            if (c->data) kfree(c->data);
            kfree(c);
            return 0;
        }
    }
    return -1;
}
static int ramfs_vn_readdir(vnode *dir, u64 idx, char *name, u32 nsz, int *type)
{
    ramfs_node *d = CONTAINER_OF(dir, ramfs_node, vn);
    u64 i = 0;
    list_node *n;
    LIST_FOR_EACH(n, &d->children) {
        if (i == idx) {
            ramfs_node *c = CONTAINER_OF(n, ramfs_node, link);
            strncpy_safe(name, nsz, c->name);
            *type = c->type;
            return 1;
        }
        i++;
    }
    return 0;
}

/* 截断到 size 字节。只支持缩短（放宽也只会多留一截脏数据，没有意义）。 */
static int ramfs_vn_truncate(vnode *vn, u64 size)
{
    ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
    if (n->type == VN_DEV) return -1;
    if (size > n->size) return -1;
    /* 只动长度，不释放 n->data：cap 留着，接下来的写不再重复分配。
     * 被截掉的那段字节就此"看不见"了（read 以 size 为界）。 */
    n->size = size;
    vn->size = size;
    return 0;
}

/* ReyNux 3.0：chmod（只动权限位）与 getmode（statx 用） */
static int ramfs_vn_chmod(vnode *vn, u32 mode)
{
    ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
    n->mode = (n->mode & ~0777u) | (mode & 0777u);
    return 0;
}
static int ramfs_vn_getmode(vnode *vn, u32 *mode, u32 *uid, u32 *nlink)
{
    ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
    if (mode) *mode = n->mode;
    if (uid) *uid = n->uid;
    if (nlink) *nlink = n->nlink;
    return 0;
}

static vnode_ops ramfs_ops = {
    .read = ramfs_vn_read,
    .write = ramfs_vn_write,
    .lookup = ramfs_vn_lookup,
    .create = ramfs_vn_create,
    .unlink = ramfs_vn_unlink,
    .readdir = ramfs_vn_readdir,
    .truncate = ramfs_vn_truncate,
    .ref = ramfs_vn_ref,
    .unref = ramfs_vn_unref,
    .chmod = ramfs_vn_chmod,
    .getmode = ramfs_vn_getmode,
};

void ramfs_init(void)
{
    ramfs_root_node = kmalloc(sizeof(*ramfs_root_node));
    memset(ramfs_root_node, 0, sizeof(*ramfs_root_node));
    strcpy(ramfs_root_node->name, "/");
    ramfs_root_node->type = VN_DIR;
    list_init(&ramfs_root_node->children);
    ramfs_root_node->vn.ops = &ramfs_ops;
    ramfs_root_node->vn.type = VN_DIR;
    atomic_store32(&ramfs_root_node->vn.refs, 1);
    vfs_register_root(&ramfs_root_node->vn);
    klog(7,"[ramfs] root mounted\n");
}

/* 在根下创建路径（用于挂 /dev/console 与解包 initrd） */
vnode *ramfs_create_path(const char *path, int type)
{
    char buf[128];
    strncpy_safe(buf, sizeof(buf), path);
    ramfs_node *cur = ramfs_root_node;
    char *p = buf;
    if (*p == '/') p++;
    while (*p) {
        char *slash = p;
        while (*slash && *slash != '/') slash++;
        int is_last = (*slash == 0);
        u32 len = slash - p;
        if (!is_last) *slash = 0;
        vnode *next = NULL;
        if (cur->vn.ops->lookup(&cur->vn, p, len, &next) < 0) {
            int ty = is_last ? type : VN_DIR;
            if (cur->vn.ops->create(&cur->vn, p, len, ty, &next) < 0) return NULL;
        }
        cur = CONTAINER_OF(next, ramfs_node, vn);
        if (!is_last) p = slash + 1; else break;
    }
    return &cur->vn;
}

/* 挂载设备文件 */
void ramfs_mount_dev(const char *path,
                     int (*rd)(void *, u64, u64),
                     int (*wr)(const void *, u64, u64))
{
    vnode *vn = ramfs_create_path(path, VN_DEV);
    if (!vn) return;
    ramfs_node *n = CONTAINER_OF(vn, ramfs_node, vn);
    n->type = VN_DEV;
    n->vn.type = VN_DEV;
    n->dev_read = rd;
    n->dev_write = wr;
}

/* 从 tar 解包 initrd 到根目录 */
void ramfs_unpack_initrd(void *initrd, u64 size)
{
    u8 *p = initrd;
    u8 *end = p + size;
    while (p + 512 <= end) {
        /* tar 头：name@0(100B), size@124(12 octal), typeflag@156 */
        if (p[0] == 0) break;
        char name[128];
        u32 nl = 0;
        while (nl < 100 && p[nl]) { name[nl] = p[nl]; nl++; }
        name[nl] = 0;
        u64 fsize = 0;
        for (int i = 0; i < 11; i++) {
            char c = p[124 + i];
            if (c >= '0' && c <= '7') fsize = fsize * 8 + (c - '0');
            else break;
        }
        u8 typeflag = p[156];
        /* '5' = 目录；'0' 或 0 = 普通文件；'x'/'g' 等扩展条目跳过 */
        if (typeflag == 'x' || typeflag == 'g' || typeflag == 'L') {
            u64 blocks = (fsize + 511) / 512;
            p += 512 + blocks * 512;
            continue;
        }
        int ty = (typeflag == '5') ? VN_DIR : VN_FILE;
        vnode *vn = ramfs_create_path(name, ty);
        if (vn && (typeflag == '0' || typeflag == 0) && fsize) {
            u8 *data = p + 512;
            vn->ops->write(vn, data, 0, fsize);
        }
        u64 blocks = (fsize + 511) / 512;
        p += 512 + blocks * 512;
    }
    klog(7,"[ramfs] initrd unpacked\n");
}
