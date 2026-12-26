/*
 * ReyNux Kernel — VFS：路径解析 + 文件表
 *
 * 单一挂载点（root），ramfs 提供实现。devfs 文件由 ramfs 的"设备节点"承载。
 */
#include "reynux/kernel.h"

static vnode *vfs_root_node;

void vfs_register_root(vnode *root) { vfs_root_node = root; }
vnode *vfs_root(void) { return vfs_root_node; }

/* ---------------- 挂载表（ReyNux 3.0） ----------------
 * 把一个 fs 的根 vnode 盖在一个目录 vnode 上。路径解析每走完一段就查
 * 这张表：命中就把"被盖住的目录"换成"盖上去的根"—— /disk 就这样从
 * ramfs 的一个空目录变成 ReyNuxFS 的根。只挂不卸（unmount 以后再说），
 * 表里持有双方引用，生命周期 = 内核。 */
#define VFS_MOUNT_MAX 8
static struct { vnode *where; vnode *root; } mounts[VFS_MOUNT_MAX];

int vfs_mount_at(vnode *where, vnode *root)
{
    for (int i = 0; i < VFS_MOUNT_MAX; i++) {
        if (!mounts[i].where) {
            mounts[i].where = where; mounts[i].root = root;
            where->ops->ref(where); root->ops->ref(root);
            return 0;
        }
    }
    return REYNUX_ENOMEM;
}
static vnode *mounted_over(vnode *vn)
{
    for (int i = 0; i < VFS_MOUNT_MAX; i++)
        if (mounts[i].where == vn) return mounts[i].root;
    return NULL;
}
/* 末段查找统一走这里：lookup 命中后再过一遍挂载表。
 * 五个路径型调用（open/statx/chmod/link 目标、readdir/mkdir/unlink 的
 * 父下查找）都从它拿 vnode，挂载点对上层完全透明。 */
static vnode *lookup_m(vnode *parent, const char *name, u32 len)
{
    vnode *vn = NULL;
    if (parent->ops->lookup(parent, name, len, &vn) < 0) return NULL;
    vnode *ov = mounted_over(vn);
    if (ov) { vn->ops->unref(vn); vn = ov; ov->ops->ref(ov); }
    return vn;
}

/* 路径拆分：返回末段名 + 父目录 */
int vfs_resolve(const char *path, vnode **out, vnode **parent_out,
                const char **name_out, u32 *name_len)
{
    if (!path || path[0] != '/') return REYNUX_EINVAL;
    vnode *cur = vfs_root_node;
    cur->ops->ref(cur);
    const char *p = path + 1;
    char comp[128];
    vnode *prev = NULL;
    while (*p) {
        u32 i = 0;
        while (*p && *p != '/' && i < 127) comp[i++] = *p++;
        comp[i] = 0;
        while (*p == '/') p++;
        if (!*p) {
            /* 末段 */
            if (parent_out) *parent_out = cur;   /* cur 是父 */
            else cur->ops->unref(cur);
            *name_out = path + (p - path) - i;     /* 指向原 path 末段 */
            *name_len = i;
            return 0;
        }
        /* 中间段：lookup */
        vnode *next = NULL;
        if (cur->ops->lookup(cur, comp, i, &next) < 0) {
            cur->ops->unref(cur);
            klog(7, "[vfs] resolve: segment '%s' not found\n", comp);
            return REYNUX_ENOENT;
        }
        cur->ops->unref(cur);
        vnode *ov = mounted_over(next);                     /* 挂载点换根 */
        if (ov) { next->ops->unref(next); next = ov; ov->ops->ref(ov); }
        cur = next;
        prev = next;
    }
    /* path 以 / 结尾或就是 "/" */
    *out = cur;
    if (parent_out) *parent_out = NULL;
    *name_out = NULL; *name_len = 0;
    return 0;
}

/*
 * 找一个可用的 fd 槽：优先复用**最小**的空洞（POSIX 语义），没有空洞才追加。
 *
 * 这里曾经是 `fd = p->file_count++;` 的纯追加写法，配上 vfs_close 只把槽
 * 置 NULL、不回缩 file_count，就留下了一个很隐蔽的坑：
 *   exec 时内核自己 open("/bin/init") 拿到 fd 0，读完 close → files[0]=NULL
 *   但 file_count 还是 1；用户态 _start 再连续 open("/dev/console") 三次，
 *   拿到的是 1/2/3 —— 于是 **fd 0 是空的**，write(1) 正常、read(0) 直接
 *   EBADF。shell 的表现是"能打印提示符，但读不到输入，疯狂刷 reynux#"，
 *   完全不报错，很容易怀疑到键盘/中断上去。
 */
static int fd_alloc_locked(process *p)
{
    for (u32 i = 0; i < p->file_count; i++)
        if (!p->files[i]) return (int)i;

    if (p->file_count >= p->file_cap) {
        u32 nc = p->file_cap ? p->file_cap * 2 : 16;
        file **nf = kmalloc(nc * sizeof(*nf));
        if (!nf) return -1;
        if (p->files) { memcpy(nf, p->files, p->file_count * sizeof(*nf)); kfree(p->files); }
        p->files = nf; p->file_cap = nc;
    }
    return (int)p->file_count++;
}

int vfs_open(process *p, const char *path, u32 flags, int *out_fd)
{
    vnode *vn = NULL;
    vnode *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc == 0 && vn == NULL) {
        /* 末段：在 parent 里 lookup/create */
        vn = lookup_m(parent, nm, nlen);
        if (!vn) {
            if (flags & O_CREAT) {
                if (parent->ops->create(parent, nm, nlen, VN_FILE, &vn) < 0) {
                    parent->ops->unref(parent); return REYNUX_EIO;
                }
            } else {
                parent->ops->unref(parent); return REYNUX_ENOENT;
            }
        }
        parent->ops->unref(parent);
    } else if (rc != 0) {
        return rc;
    }
    if (!vn) return REYNUX_ENOENT;

    /* O_TRUNC：打开即清空。
     * 这是"覆盖写一个更短的文件"的唯一正确做法 —— ramfs 的 size 只在写入
     * 变长时才前进，不截断就会把上一次的尾巴留在新内容后面。 */
    if ((flags & O_TRUNC) && vn->type != VN_DIR && vn->ops->truncate)
        vn->ops->truncate(vn, 0);

    /* vfs_alloc_file 内部会 ref 一次，所以这里把 resolve/lookup 交出来的
     * 那份引用还掉 —— fd 表持有的是它自己的那一份。 */
    int rc2 = vfs_alloc_file(p, vn, flags, out_fd);
    vn->ops->unref(vn);
    return rc2;
}

/* 把一个**已经存在**的 vnode 装进进程文件表。返回 fd 或 -errno。
 *
 * 路径型对象走 vfs_open；管道、设备这类"没有路径"的对象只能从这条口子进
 * fd 表 —— 装进 fd 表之后它们和普通文件在用户态就是同一种东西。 */
int vfs_alloc_file(process *p, vnode *vn, u32 flags, int *out_fd)
{
    if (!p || !vn || !out_fd) return REYNUX_EINVAL;
    file *fl = kmalloc(sizeof(*fl));
    if (!fl) return REYNUX_ENOMEM;

    uptr f = spin_lock_irqsave(&p->lock);
    int fd = fd_alloc_locked(p);
    if (fd < 0) {
        spin_unlock_irqrestore(&p->lock, f);
        kfree(fl);
        return REYNUX_ENOMEM;
    }
    vn->ops->ref(vn);
    fl->vn = vn;
    fl->offset = 0;
    fl->flags = flags;
    fl->fd = (u32)fd;
    p->files[fd] = fl;
    spin_unlock_irqrestore(&p->lock, f);
    *out_fd = fd;
    return 0;
}

static file *vfs_get_file(process *p, int fd)
{
    uptr f = spin_lock_irqsave(&p->lock);
    file *fl = (fd >= 0 && (u32)fd < p->file_count) ? p->files[fd] : NULL;
    spin_unlock_irqrestore(&p->lock, f);
    return fl;
}

/* dup2：把 newfd 接到 oldfd 所指的同一个 vnode 上 —— shell 的 "|"、">"、"<"
 * 全靠它把子进程的 0/1 换成管道端或文件。
 *
 * 为什么给 newfd 新建一个 file 结构而不是直接共享指针：共享指针意味着
 * 两个进程各自 close 时会 kfree 同一个对象（use-after-free），这是内核里
 * 早就存在的隐患。每槽一个 file、各自持有一份 vnode 引用，语义更清楚：
 * 偏移独立，但管道这种无偏移对象完全不受影响，而引用计数正好可以当作
 * "这一端还开着几个 fd" 来用。
 */
int vfs_dup2(process *p, int oldfd, int newfd)
{
    if (!p || oldfd < 0 || newfd < 0) return REYNUX_EBADF;

    uptr f = spin_lock_irqsave(&p->lock);
    file *src = ((u32)oldfd < p->file_count) ? p->files[oldfd] : NULL;
    if (!src) { spin_unlock_irqrestore(&p->lock, f); return REYNUX_EBADF; }
    if (oldfd == newfd) { spin_unlock_irqrestore(&p->lock, f); return newfd; }

    if ((u32)newfd >= p->file_cap) {
        u32 nc = p->file_cap ? p->file_cap : 16;
        while (nc <= (u32)newfd) nc *= 2;
        file **nf = kmalloc(nc * sizeof(*nf));
        if (!nf) { spin_unlock_irqrestore(&p->lock, f); return REYNUX_ENOMEM; }
        if (p->files) { memcpy(nf, p->files, p->file_count * sizeof(*nf)); kfree(p->files); }
        p->files = nf; p->file_cap = nc;
    }
    if ((u32)newfd >= p->file_count) {
        for (u32 i = p->file_count; i <= (u32)newfd; i++) p->files[i] = NULL;
        p->file_count = (u32)newfd + 1;
    }

    file *dup = kmalloc(sizeof(*dup));
    if (!dup) { spin_unlock_irqrestore(&p->lock, f); return REYNUX_ENOMEM; }
    *dup = *src;
    dup->fd = (u32)newfd;
    src->vn->ops->ref(src->vn);
    file *old = p->files[newfd];
    p->files[newfd] = dup;
    spin_unlock_irqrestore(&p->lock, f);

    if (old) { old->vn->ops->unref(old->vn); kfree(old); }
    return newfd;
}

/* 工作目录：只在**进程**上记一个绝对路径。
 * 用户态负责把相对路径拼成绝对路径（它本来就要做规范化），内核只保证
 * "这个字符串跟着进程走、并且能穿过 exec" —— 这正是 `cd` 之后跑外部命令
 * 还能找对目录的原因。 */
int vfs_chdir(process *p, const char *path)
{
    if (!p || !path || path[0] != '/') return REYNUX_EINVAL;
    u64 sz; int ty;
    int rc = vfs_stat(p, path, &sz, &ty);
    if (rc < 0) return rc;
    if (ty != VN_DIR) return REYNUX_EINVAL;
    strncpy_safe(p->cwd, sizeof(p->cwd), path);
    return 0;
}

int vfs_read(process *p, int fd, void *buf, u64 len)
{
    file *fl = vfs_get_file(p, fd);
    if (!fl) return REYNUX_EBADF;
    if ((fl->flags & 3) == O_WRONLY) return REYNUX_EBADF;
    int n = fl->vn->ops->read(fl->vn, buf, fl->offset, len);
    if (n > 0) fl->offset += n;
    return n;
}

int vfs_write(process *p, int fd, const void *buf, u64 len)
{
    file *fl = vfs_get_file(p, fd);
    if (!fl) return REYNUX_EBADF;
    if ((fl->flags & 3) == O_RDONLY) return REYNUX_EBADF;
    int n = fl->vn->ops->write(fl->vn, buf, fl->offset, len);
    if (n > 0) fl->offset += n;
    return n;
}

int vfs_close(process *p, int fd)
{
    uptr f = spin_lock_irqsave(&p->lock);
    if (fd < 0 || (u32)fd >= p->file_count || !p->files[fd]) {
        spin_unlock_irqrestore(&p->lock, f); return REYNUX_EBADF;
    }
    file *fl = p->files[fd];
    p->files[fd] = NULL;
    /* 回收尾部空洞，避免 file_count 只涨不落（配合 fd_alloc_locked 的
     * 优先复用空洞，两端一起才算把 fd 表做对）。 */
    while (p->file_count && !p->files[p->file_count - 1])
        p->file_count--;
    spin_unlock_irqrestore(&p->lock, f);
    fl->vn->ops->unref(fl->vn);
    kfree(fl);
    return 0;
}

int vfs_lseek(process *p, int fd, s64 off, int whence, u64 *out)
{
    file *fl = vfs_get_file(p, fd);
    if (!fl) return REYNUX_EBADF;
    u64 base = (whence == 0) ? 0 : (whence == 1) ? fl->offset : fl->vn->size;
    if (whence == 2) base = fl->vn->size;
    fl->offset = (s64)base + off;
    if (out) *out = fl->offset;
    return 0;
}

int vfs_stat(process *p, const char *path, u64 *size, int *type)
{
    vnode *vn = NULL, *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc == 0 && vn == NULL) {
        vn = lookup_m(parent, nm, nlen);
        if (!vn) { parent->ops->unref(parent); return REYNUX_ENOENT; }
        parent->ops->unref(parent);
    } else if (rc != 0) return rc;
    if (size) *size = vn->size;
    if (type) *type = vn->type;
    vn->ops->unref(vn);
    return 0;
}

/* -------------------------------------------------------------------------
 * 目录与文件管理原语（SYS_READDIR / SYS_MKDIR / SYS_UNLINK 的实现）
 *
 * 三个函数共用同一个「先 vfs_resolve 拿到父目录 + 末段名，再 lookup」套路。
 * 注意 vfs_resolve 的约定：非根路径时它**不设置** *out，而是把父目录的引用
 * 交给调用者（*parent_out），末段名指向传进来的 path 缓冲 —— 所以 path 必须
 * 在调用期间有效。syscall 侧把路径拷进栈上的局部数组，正好满足。
 * ------------------------------------------------------------------------- */

int vfs_readdir(process *p, const char *path, u64 idx,
                char *name, u32 name_sz, int *type)
{
    vnode *vn = NULL, *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc != 0) return rc;

    if (vn == NULL) {
        vn = lookup_m(parent, nm, nlen);
        if (!vn) {
            parent->ops->unref(parent);
            return REYNUX_ENOENT;
        }
        parent->ops->unref(parent);
    }
    if (vn->type != VN_DIR) { vn->ops->unref(vn); return REYNUX_EINVAL; }

    int n = vn->ops->readdir(vn, idx, name, name_sz, type);
    vn->ops->unref(vn);
    return n;
}

int vfs_mkdir(process *p, const char *path)
{
    vnode *vn = NULL, *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc != 0) return rc;
    if (vn != NULL) { vn->ops->unref(vn); return REYNUX_EEXIST; }   /* 只有 "/" */

    vnode *exist = lookup_m(parent, nm, nlen);
    if (exist) {
        exist->ops->unref(exist);
        parent->ops->unref(parent);
        return REYNUX_EEXIST;
    }
    vnode *nv = NULL;
    int r = parent->ops->create(parent, nm, nlen, VN_DIR, &nv);
    parent->ops->unref(parent);
    if (nv) nv->ops->unref(nv);
    return r < 0 ? REYNUX_EIO : 0;
}

int vfs_unlink(process *p, const char *path, int allow_dir)
{
    vnode *vn = NULL, *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc != 0) return rc;
    /* 根目录：vn 非空（且 parent == NULL），不允许删 */
    if (vn != NULL) { vn->ops->unref(vn); return REYNUX_EPERM; }

    vnode *exist = lookup_m(parent, nm, nlen);
    if (!exist) {
        parent->ops->unref(parent);
        return REYNUX_ENOENT;
    }
    int ty = exist->type;

    /* rmdir 只允许删**空**目录。ramfs 的 unlink 会把节点从父链上摘掉，
     * 但挂在它下面的子节点不会被释放 —— 不判空的话，rmdir /a 会让 /a/*
     * 变成谁也访问不到、也永远不释放的孤儿。 */
    if (ty == VN_DIR) {
        if (!allow_dir) { exist->ops->unref(exist); parent->ops->unref(parent); return REYNUX_EINVAL; }
        if (exist->ops->readdir) {
            char tmp[8]; int t2;
            if (exist->ops->readdir(exist, 0, tmp, sizeof(tmp), &t2) == 1) {
                exist->ops->unref(exist); parent->ops->unref(parent);
                return REYNUX_EINVAL;      /* 目录非空 */
            }
        }
    }
    exist->ops->unref(exist);

    int r = parent->ops->unlink(parent, nm, nlen);
    parent->ops->unref(parent);
    return r < 0 ? REYNUX_ENOENT : 0;
}

/* ---------------- ReyNux 3.0：statx / chmod / 硬链接 ---------------- */

int vfs_statx(process *p, const char *path, u64 *size, int *type,
              u32 *mode, u32 *uid, u32 *nlink)
{
    (void)p;
    vnode *vn = NULL, *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc == 0 && vn == NULL) {
        vn = lookup_m(parent, nm, nlen);
        parent->ops->unref(parent);
        if (!vn) return REYNUX_ENOENT;
    } else if (rc != 0) return rc;
    if (size) *size = vn->size;
    if (type) *type = vn->type;
    if (vn->ops->getmode) vn->ops->getmode(vn, mode, uid, nlink);
    else if (mode) *mode = 0;               /* FS 不支持：诚实置 0 */
    vn->ops->unref(vn);
    return 0;
}

int vfs_chmod(process *p, const char *path, u32 mode)
{
    (void)p;
    vnode *vn = NULL, *parent = NULL;
    const char *nm; u32 nlen;
    int rc = vfs_resolve(path, &vn, &parent, &nm, &nlen);
    if (rc == 0 && vn == NULL) {
        vn = lookup_m(parent, nm, nlen);
        parent->ops->unref(parent);
        if (!vn) return REYNUX_ENOENT;
    } else if (rc != 0) return rc;
    /* 所有权：root 或文件属主才能 chmod（uid 从 FS 的 getmode 拿） */
    u32 m = 0, owner = 0, nl = 0;
    if (vn->ops->getmode) vn->ops->getmode(vn, &m, &owner, &nl);
    thread *t = current_thread();
    u32 caller = (t && t->proc) ? t->proc->uid : 0;
    if (caller != 0 && caller != owner) {
        vn->ops->unref(vn);
        return REYNUX_EPERM;
    }
    int r = vn->ops->chmod ? vn->ops->chmod(vn, mode) : REYNUX_EPERM;
    vn->ops->unref(vn);
    return r;
}

int vfs_link(process *p, const char *oldpath, const char *newpath)
{
    (void)p;
    vnode *tvn = NULL, *tp = NULL;
    const char *tn; u32 tnl;
    int rc = vfs_resolve(oldpath, &tvn, &tp, &tn, &tnl);
    if (rc == 0 && tvn == NULL) {
        tvn = lookup_m(tp, tn, tnl);
        tp->ops->unref(tp);
        if (!tvn) return REYNUX_ENOENT;
    } else if (rc != 0) return rc;

    vnode *parent = NULL;
    const char *nm; u32 nlen;
    rc = vfs_resolve(newpath, NULL, &parent, &nm, &nlen);
    if (rc != 0) { tvn->ops->unref(tvn); return rc; }
    vnode *exist = lookup_m(parent, nm, nlen);
    if (exist) { exist->ops->unref(exist); parent->ops->unref(parent);
                 tvn->ops->unref(tvn); return REYNUX_EEXIST; }
    /* 硬链接只能落在本 FS 内：跨 FS 需要拷贝语义，那是 cp 的活。
     * 用 ops 指针判"同一种文件系统"，ramfs 没实现 link 自然被拒。 */
    int r = (parent->ops == tvn->ops && parent->ops->link)
            ? parent->ops->link(parent, nm, nlen, tvn) : REYNUX_EPERM;
    parent->ops->unref(parent);
    tvn->ops->unref(tvn);
    return r;
}
