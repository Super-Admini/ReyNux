/*
 * ReyNux Kernel — 管道（pipe）
 *
 * 一个环形缓冲 + 两个 vnode（读端 / 写端），走的是和 ramfs 完全同一套
 * vnode_ops 接口 —— 所以 pipe 的 fd 和普通文件 fd 在 shell 眼里没有区别，
 * `cmd > f` / `cmd | cmd` / `cmd < f` 三条路径可以共用一份 dup2 代码。
 *
 * 阻塞与 EOF（这是 pipe 唯一真正需要想清楚的地方）：
 *   - 读端：缓冲空且**还有写端**在 → 睡眠等数据；缓冲空且写端全关 → 返回 0（EOF）。
 *   - 写端：缓冲满且**还有读端**在 → 睡眠等空间；读端全关 → 返回 -EPIPE。
 *   两端都用同一把锁保护"条件判断 + 登记睡眠"，否则会丢唤醒：判断完还没入队
 *   时对方写完了，wake 找不到等待者，于是自己一睡不醒。这里有个实现细节 ——
 *   两个方向的条件不同，而 wq_wait_locked() 放的是**自己那个队列的锁**，
 *   所以必须让两个 wait_queue 共用同一把 spinlock。做法是各自 wq_init 之后
 *   把锁结构整体拷过去（此刻两把锁都未持有，拷贝是安全的）。
 *
 * 引用计数（踩过一次，记下来）：
 *   readers/writers 数的是"还有几个 fd 持有这一端"，**在 vn->refs 的
 *   ref/unref 回调里同步增减**，而不是在创建时预置 1。
 *   一开始写成"创建时 readers=writers=1"，然后 fork/close 只动 refs：
 *   结果 refs 降不到 0（创建时那一个引用没有任何人释放），unref 里的
 *   `if (refs != 0) return` 直接早退 —— 引用计数再也不更新，
 *   读端永远等不到 EOF，`ls | wc -l` 就会永久挂住。
 *   现在两个计数从 0 起，vfs_alloc_file 装进 fd 表时 ref → 变 1，close 时
 *   unref → 变 0；两端都归零即整条管道回收。
 */
#include "reynux/kernel.h"

#define PIPE_BUF_SZ 16384

typedef struct pipe {
    u8   buf[PIPE_BUF_SZ];
    u32  r;                  /* 读游标 */
    u32  w;                  /* 写游标 */
    u32  count;              /* 缓冲内字节数 */
    int  readers;            /* 读端引用数 */
    int  writers;            /* 写端引用数 */
    wait_queue rd_wq;        /* 缓冲非空 */
    wait_queue wr_wq;        /* 缓冲非满 */
    vnode rd_vn, wr_vn;
} pipe;

static pipe *pipe_of(vnode *vn) { return (pipe *)vn->priv; }

/* ---------------------------------------------------------------- 读端 */
static int pipe_rd_read(vnode *vn, void *buf, u64 off, u64 len)
{
    (void)off;
    pipe *p = pipe_of(vn);
    if (!len) return 0;
    u8 *b = buf;

    spin_lock(&p->rd_wq.lock);
    for (;;) {
        if (p->count > 0) break;
        if (p->writers == 0) {          /* 写端全关 → EOF */
            spin_unlock(&p->rd_wq.lock);
            return 0;
        }
        wq_wait_locked(&p->rd_wq);      /* 放锁 + 睡眠；醒来时锁已不在手里 */
        spin_lock(&p->rd_wq.lock);
    }

    u64 n = MIN(len, (u64)p->count);
    for (u64 i = 0; i < n; i++) {
        b[i] = p->buf[p->r];
        p->r = (p->r + 1) % PIPE_BUF_SZ;
    }
    p->count -= (u32)n;
    spin_unlock(&p->rd_wq.lock);

    wq_wake_all(&p->wr_wq);             /* 腾出空间了，叫醒写端 */
    return (int)n;
}

static int pipe_rd_write(vnode *vn, const void *buf, u64 off, u64 len)
{
    (void)vn; (void)buf; (void)off; (void)len;
    return REYNUX_EBADF;                /* 读端不可写 */
}

/* ---------------------------------------------------------------- 写端 */
static int pipe_wr_write(vnode *vn, const void *buf, u64 off, u64 len)
{
    (void)off;
    pipe *p = pipe_of(vn);
    if (!len) return 0;
    const u8 *b = buf;
    u64 done = 0;

    spin_lock(&p->rd_wq.lock);
    while (done < len) {
        /* 读端全关：没有读者了，报 EPIPE 而不是挂死。
         * 已经写进去的部分照常返回 —— 部分写入是合法结果，调用者会再调一次。 */
        if (p->readers == 0) {
            spin_unlock(&p->rd_wq.lock);
            return done ? (int)done : REYNUX_EPIPE;
        }
        if (p->count == PIPE_BUF_SZ) {
            wq_wait_locked(&p->wr_wq);
            spin_lock(&p->rd_wq.lock);
            continue;
        }
        p->buf[p->w] = b[done];
        p->w = (p->w + 1) % PIPE_BUF_SZ;
        p->count++;
        done++;
    }
    spin_unlock(&p->rd_wq.lock);

    wq_wake_all(&p->rd_wq);             /* 有数据了，叫醒读端 */
    return (int)done;
}

static int pipe_wr_read(vnode *vn, void *buf, u64 off, u64 len)
{
    (void)vn; (void)buf; (void)off; (void)len;
    return REYNUX_EBADF;                /* 写端不可读 */
}

/* ------------------------------------------------------------ ref/unref */
static void pipe_vn_ref(vnode *vn)
{
    pipe *p = pipe_of(vn);
    atomic_inc32(&vn->refs);
    spin_lock(&p->rd_wq.lock);
    if (vn == &p->rd_vn) p->readers++;
    else                 p->writers++;
    spin_unlock(&p->rd_wq.lock);
}

static void pipe_vn_unref(vnode *vn)
{
    pipe *p = pipe_of(vn);
    int rd = (vn == &p->rd_vn);
    atomic_dec32(&vn->refs);

    spin_lock(&p->rd_wq.lock);
    if (rd) p->readers--;
    else    p->writers--;
    int no_rd = (p->readers <= 0);
    int no_wr = (p->writers <= 0);
    spin_unlock(&p->rd_wq.lock);

    /* 两个方向都要叫醒：读者等的是"还有没有写端"，写者等的是"还有没有读端"。
     * 少叫一个方向，另一端就会永久睡死。 */
    if (no_wr) wq_wake_all(&p->rd_wq);
    if (no_rd) wq_wake_all(&p->wr_wq);

    if (no_rd && no_wr) kfree(p);       /* 两端都没了，整条管道回收 */
}

static const vnode_ops pipe_rd_ops = {
    .read = pipe_rd_read,  .write = pipe_rd_write,
    .ref = pipe_vn_ref,    .unref = pipe_vn_unref,
};
static const vnode_ops pipe_wr_ops = {
    .read = pipe_wr_read,  .write = pipe_wr_write,
    .ref = pipe_vn_ref,    .unref = pipe_vn_unref,
};

/* ------------------------------------------------------------------ 创建 */
int pipe_create(process *p, int *out_rd_fd, int *out_wr_fd)
{
    pipe *pl = kzalloc(sizeof(*pl));
    if (!pl) return REYNUX_ENOMEM;

    wq_init(&pl->rd_wq);
    wq_init(&pl->wr_wq);
    /* **关键一步**：两个方向共用同一把锁（见文件头）。此刻两把锁都未持有。 */
    pl->wr_wq.lock = pl->rd_wq.lock;
    /* readers/writers 由 ref 回调从 0 涨到 1（每个 fd 一份）。 */

    pl->rd_vn.ops = &pipe_rd_ops;
    pl->rd_vn.type = VN_DEV;            /* 字符设备语义：无 size、可阻塞 */
    pl->rd_vn.priv = pl;

    pl->wr_vn.ops = &pipe_wr_ops;
    pl->wr_vn.type = VN_DEV;
    pl->wr_vn.priv = pl;

    int rd = -1, wr = -1;
    if (vfs_alloc_file(p, &pl->rd_vn, O_RDONLY, &rd) < 0) {
        kfree(pl);
        return REYNUX_ENOMEM;
    }
    if (vfs_alloc_file(p, &pl->wr_vn, O_WRONLY, &wr) < 0) {
        vfs_close(p, rd);               /* 读端归零即回收 pl */
        return REYNUX_ENOMEM;
    }
    *out_rd_fd = rd;
    *out_wr_fd = wr;
    return 0;
}
