/*
 * ReyNux Kernel — ReyNuxFS：磁盘文件系统（ReyNux 3.0）
 *
 * 设计取舍（"麻雀虽小五脏俱全"，但每一条都是诚实的）：
 *   · 写穿（write-through）：每次修改直接落盘，无页缓存 —— 慢一点，
 *     但断电/重启语义清晰，也省掉一整套缓存失效逻辑。
 *   · 全局大锁：一个 spinlock 罩住整棵树。ATA 驱动本身是轮询同步的，
 *     并行收益为零，大锁换来的是位图/inode 不会竞争损坏。
 *   · 布局：超级块@LBA32 → inode 位图 → 数据位图 → inode 表 → 数据区。
 *     位图按需占多扇区（每扇区 4096 块），大盘也不受 4K 块硬限。
 *   · inode 128B：24 个直接块 + 1 个单重间接块（128 项）≈ 最大 76KB/文件，
 *     对一个"能用、正确"的教学级 FS 足够；目录项 64B 定长，增删都是
 *     槽位操作，不用碎片整理。
 *   · 权限位 uid/gid/mode、硬链接 nlink 是一等公民：chmod/ln 直接可用。
 */
#include "reynux/kernel.h"
#include "reynux/ata.h"

/* ---------------- 磁盘格式 ---------------- */
#define RFS_MAGIC        0x53464E52u      /* "RNFS" 小端 */
/* SB 不能放 LBA 32：GPT 分区表（LBA 2-33）就在那儿。挪到 40，仍处在
 * GPT 的"保留区"（34-2047）里，不碰任何引导结构。 */
#define RFS_SB_LBA       40
#define RFS_INODE_SIZE   128
#define RFS_IPS          (512/RFS_INODE_SIZE)   /* 每扇区 inode 数 = 4 */
#define RFS_DIRECT       24
#define RFS_INDENT       128               /* 单重间接块项数 = 512/4 */
#define RFS_DIRENT_SIZE  64
#define RFS_NAME_MAX     55
#define RFS_INO_ROOT     1

#define RFS_TYPE_DIR     0x4000
#define RFS_TYPE_REG     0x8000

typedef struct {
    u32 magic;
    u32 _pad0;
    u64 n_inodes;
    u64 n_data;
    u64 free_inodes;
    u64 free_data;
    u64 inode_bm;        /* inode 位图起始 LBA */
    u64 data_bm;         /* 数据位图起始 LBA */
    u64 inode_tbl;       /* inode 表起始 LBA */
    u64 data_area;       /* 数据区起始 LBA */
} rfs_super;             /* 64B，装进一扇区绰绰有余 */

typedef struct {
    u32 mode;            /* 类型 | 权限 */
    u32 uid;
    u32 gid;
    u64 size;
    u32 nlink;
    u32 _pad;
    u32 direct[RFS_DIRECT];
    u32 indirect;
} rfs_inode;             /* 128B 整 */

typedef struct {
    u32 ino;             /* 0 = 空槽 */
    u8  type;            /* 0=文件 1=目录 */
    char name[RFS_NAME_MAX + 1];
} rfs_dirent;            /* 64B 整 */

/* ---------------- 全局状态 ---------------- */
typedef struct {
    u32 ino;
    int is_root;
    vnode vn;
} rfs_node;

static rfs_super  SB;
static ata_device *rfs_dev;
static spinlock   rfs_lk;
static int        rfs_ready;

/* ---------------- 扇区 I/O ---------------- */
static int rsec(u64 lba, void *buf)  { return ata_read(rfs_dev, lba, 1, buf); }
/* 写单扇区。**不 flush**（ata_write 现在只搬数据）—— 持久性由每个可变
 * 操作结束前的 ata_flush() 统一保证：一次 mkdir 4~6 笔写只刷一次盘，
 * 而不是每笔写都吃一次 VMware 上秒级的 CACHE FLUSH。 */
static int wsec(u64 lba, const void *buf) { return ata_write(rfs_dev, lba, 1, buf); }
static int sb_sync(void);

/* ---------------- 位图（盘上，逐位） ---------------- */
static int bm_test(u64 base, u64 bit)
{
    u8 sec[512];
    if (rsec(base + bit / 4096, sec) < 0) return -1;
    return (sec[(bit % 4096) / 8] >> (bit % 8)) & 1;
}
static int bm_mark(u64 base, u64 bit, int on)
{
    u8 sec[512];
    if (rsec(base + bit / 4096, sec) < 0) return -1;
    u32 m = 1u << (bit % 8);
    if (on) sec[(bit % 4096) / 8] |= m; else sec[(bit % 4096) / 8] &= ~m;
    return wsec(base + bit / 4096, sec);
}
static s64 bm_alloc(u64 base, u64 n)
{
    for (u64 b = 0; b < n; b++) {
        int used = bm_test(base, b);
        if (used < 0) return -1;
        if (!used) { if (bm_mark(base, b, 1) < 0) return -1; return (s64)b; }
    }
    return -1;
}
static void bm_free(u64 base, u64 bit) { bm_mark(base, bit, 0); }

/* ---------------- inode / 数据块 ---------------- */
static int inode_read(u32 ino, rfs_inode *out)
{
    u8 sec[512];
    if (rsec(SB.inode_tbl + ino / RFS_IPS, sec) < 0) return -1;
    memcpy(out, sec + (ino % RFS_IPS) * RFS_INODE_SIZE, sizeof(*out));
    return 0;
}
static int inode_write(u32 ino, const rfs_inode *in)
{
    u8 sec[512];
    if (rsec(SB.inode_tbl + ino / RFS_IPS, sec) < 0) return -1;
    memcpy(sec + (ino % RFS_IPS) * RFS_INODE_SIZE, in, sizeof(*in));
    return wsec(SB.inode_tbl + ino / RFS_IPS, sec);
}
static s64 data_alloc(void)
{
    s64 b = bm_alloc(SB.data_bm, SB.n_data);
    if (b >= 0) { SB.free_data--; sb_sync(); }
    return b;
}
static void data_free(u32 blk)
{
    bm_free(SB.data_bm, blk);
    SB.free_data++;
    sb_sync();
}

/* bmap：文件第 idx 块 → 数据区块号。alloc=1 时缺块就分配。 */
static int rfs_bmap(rfs_inode *in, u64 idx, int alloc, u32 *out_blk)
{
    if (idx < RFS_DIRECT) {
        if (!in->direct[idx]) {
            if (!alloc) { *out_blk = 0; return 0; }        /* 稀疏洞 */
            s64 b = data_alloc();
            if (b < 0) return -1;
            in->direct[idx] = (u32)b;
        }
        *out_blk = in->direct[idx];
        return 0;
    }
    idx -= RFS_DIRECT;
    if (idx >= RFS_INDENT) return -1;                       /* 超出单重间接 */
    if (!in->indirect) {
        if (!alloc) { *out_blk = 0; return 0; }
        s64 b = data_alloc();
        if (b < 0) return -1;
        u8 z[512]; memset(z, 0, 512);
        if (wsec(SB.data_area + b, z) < 0) return -1;       /* 间接表清零 */
        in->indirect = (u32)b;
    }
    u32 tbl[RFS_INDENT];
    if (rsec(SB.data_area + in->indirect, tbl) < 0) return -1;
    if (!tbl[idx]) {
        if (!alloc) { *out_blk = 0; return 0; }
        s64 b = data_alloc();
        if (b < 0) return -1;
        tbl[idx] = (u32)b;
        if (wsec(SB.data_area + in->indirect, tbl) < 0) return -1;
    }
    *out_blk = tbl[idx];
    return 0;
}

/* 释放文件全部数据块（inode 保留）。 */
static void rfs_drop_blocks(rfs_inode *in)
{
    for (int i = 0; i < RFS_DIRECT; i++)
        if (in->direct[i]) { data_free(in->direct[i]); in->direct[i] = 0; }
    if (in->indirect) {
        u32 tbl[RFS_INDENT];
        if (rsec(SB.data_area + in->indirect, tbl) == 0)
            for (int i = 0; i < RFS_INDENT; i++)
                if (tbl[i]) data_free(tbl[i]);
        data_free(in->indirect);
        in->indirect = 0;
    }
}

/* ---------------- vnode 操作 ---------------- */
static void rfs_vn_ref(vnode *vn)   { atomic_inc32(&vn->refs); }
static void rfs_vn_unref(vnode *vn)
{
    if (atomic_dec32(&vn->refs) == 0) {
        rfs_node *n = CONTAINER_OF(vn, rfs_node, vn);
        if (!n->is_root) kfree(n);
    }
}

static int rfs_vn_read(vnode *vn, void *buf, u64 off, u64 len)
{
    rfs_node *n = CONTAINER_OF(vn, rfs_node, vn);
    rfs_inode in;
    u8 *dst = buf;
    u64 done = 0;
    uptr f = spin_lock_irqsave(&rfs_lk);
    if (inode_read(n->ino, &in) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    if (off >= in.size) { spin_unlock_irqrestore(&rfs_lk, f); return 0; }
    if (len > in.size - off) len = in.size - off;
    while (done < len) {
        u64 blk = off / 512, boff = off % 512;
        u64 chunk = MIN(len - done, 512 - boff);
        u32 b;
        u8 sec[512];
        if (rfs_bmap(&in, blk, 0, &b) < 0) break;
        if (!b) { memset(dst + done, 0, chunk); }          /* 洞 = 0 */
        else {
            if (rsec(SB.data_area + b, sec) < 0) break;
            memcpy(dst + done, sec + boff, chunk);
        }
        done += chunk; off += chunk;
    }
    spin_unlock_irqrestore(&rfs_lk, f);
    return (int)done;
}

static int rfs_vn_write(vnode *vn, const void *buf, u64 off, u64 len)
{
    rfs_node *n = CONTAINER_OF(vn, rfs_node, vn);
    const u8 *src = buf;
    u64 done = 0;
    int inode_dirty = 0;
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode in;
    if (inode_read(n->ino, &in) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    while (done < len) {
        u64 blk = off / 512, boff = off % 512;
        u64 chunk = MIN(len - done, 512 - boff);
        u32 b;
        if (rfs_bmap(&in, blk, 1, &b) < 0) break;
        u8 sec[512];
        if (chunk < 512) {                                  /* 部分块：读-改-写 */
            if (b) { if (rsec(SB.data_area + b, sec) < 0) break; }
            else memset(sec, 0, 512);
        }
        memcpy(sec + boff, src + done, chunk);
        if (wsec(SB.data_area + b, sec) < 0) break;
        done += chunk; off += chunk;
    }
    if (done && off > in.size) { in.size = off; inode_dirty = 1; }
    if (inode_dirty) inode_write(n->ino, &in);
    vn->size = in.size;
    if (done) ata_flush(rfs_dev);   /* 写过的数据落盘（部分写也算写穿） */
    spin_unlock_irqrestore(&rfs_lk, f);
    return (int)done;
}

/* 目录项扫描：第 slot 个**有效**项。返回 0 找到 / 1 越界。
 *
 * 这个函数的计数已经烧过两次，教训刻在这里：
 *   9.0：for 后置 seen++ + 循环体 seen++ = 每项跳两格；
 *   3.0：把 seen++ 放在 for 后置语句里指望它统一自增 —— 但 C 的 `continue`
 *        **会执行后置语句**，于是 `if (!de.ino) continue` 让每个空槽也消耗
 *        一个 seen 名额。删除目录首项后，后面的项永远扫不到（列表"凭空变空"），
 *        vfs 的 rmdir 判空也会把非空目录误判成空。空槽要跳过就必须
 *        **只跳过 i，不跳过 seen** —— 自增必须手写在循环体末尾。 */
static int dir_scan(rfs_inode *din, u64 slot, rfs_dirent *out, u64 *slot_lba, u32 *slot_off)
{
    u64 total = din->size / RFS_DIRENT_SIZE, seen = 0;
    for (u64 s = 0; s * 512 < din->size; s++) {
        u32 b;
        u8 sec[512];
        if (rfs_bmap(din, s, 0, &b) < 0 || !b) continue;
        if (rsec(SB.data_area + b, sec) < 0) return -1;
        u32 cnt = din->size - s * 512 < 512 ? (u32)((din->size - s * 512) / RFS_DIRENT_SIZE) : (512 / RFS_DIRENT_SIZE);
        for (u32 i = 0; i < cnt && seen < total; i++) {
            rfs_dirent de;
            memcpy(&de, sec + i * RFS_DIRENT_SIZE, sizeof(de));
            if (!de.ino) continue;                          /* 空槽跳过：**不**计入有效项 */
            if (seen == slot) {
                *out = de;
                if (slot_lba) *slot_lba = SB.data_area + b;
                if (slot_off) *slot_off = i * RFS_DIRENT_SIZE;
                return 0;
            }
            seen++;
        }
    }
    return 1;
}

static int rfs_vn_lookup(vnode *dir, const char *name, u32 len, vnode **out)
{
    rfs_node *d = CONTAINER_OF(dir, rfs_node, vn);
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode din;
    if (inode_read(d->ino, &din) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    rfs_dirent de;
    for (u64 s = 0; dir_scan(&din, s, &de, NULL, NULL) == 0; s++) {
        if (strlen(de.name) == len && strncmp(de.name, name, len) == 0) {
            spin_unlock_irqrestore(&rfs_lk, f);
            rfs_node *c = kmalloc(sizeof(*c));
            if (!c) return -1;
            memset(c, 0, sizeof(*c));
            c->ino = de.ino;
            c->vn.ops = dir->ops;
            c->vn.type = de.type ? VN_DIR : VN_FILE;
            atomic_store32(&c->vn.refs, 1);
            rfs_inode cin;
            if (inode_read(c->ino, &cin) == 0) c->vn.size = cin.size;
            *out = &c->vn;
            return 0;
        }
    }
    spin_unlock_irqrestore(&rfs_lk, f);
    return -1;
}

/* 追加/复用一个目录项。ino=0 仅用于 unlink 清槽。 */
static int dir_put(rfs_inode *din, const char *name, u32 ino, u8 type)
{
    u64 total = din->size / RFS_DIRENT_SIZE;
    /* 先找空槽复用 */
    for (u64 s = 0; s * 512 < din->size; s++) {
        u32 b;
        u8 sec[512];
        if (rfs_bmap(din, s, 0, &b) < 0 || !b) continue;
        if (rsec(SB.data_area + b, sec) < 0) return -1;
        u32 cnt = (din->size - s * 512) / RFS_DIRENT_SIZE; if (cnt > 8) cnt = 8;
        for (u32 i = 0; i < cnt; i++) {
            u32 o = i * RFS_DIRENT_SIZE;
            if (*(u32 *)(sec + o) == 0) {                   /* 空槽 */
                rfs_dirent de; memset(&de, 0, sizeof(de));
                de.ino = ino; de.type = type;
                strncpy_safe(de.name, sizeof(de.name), name);
                memcpy(sec + o, &de, sizeof(de));
                return wsec(SB.data_area + b, sec);
            }
        }
    }
    /* 无空槽：追加。空目录（还没有任何数据块）或末块没有整槽空位时
     * 分配新块 —— 注意 nblocks==0 时"末块"不存在，不能算 nblocks-1。 */
    u64 nblocks = (din->size + 511) / 512;
    u32 b;
    u8 sec[512];
    u32 tail;
    if (nblocks == 0 || (u32)(din->size % 512) + RFS_DIRENT_SIZE > 512) {
        if (rfs_bmap(din, nblocks, 1, &b) < 0 || !b) return -1;
        memset(sec, 0, 512);
        tail = 0;
        din->size = nblocks * 512;                          /* 补齐到块界 */
    } else {
        if (rfs_bmap(din, nblocks - 1, 0, &b) < 0 || !b) return -1;
        if (rsec(SB.data_area + b, sec) < 0) return -1;
        tail = (u32)(din->size - (nblocks - 1) * 512);
    }
    rfs_dirent de; memset(&de, 0, sizeof(de));
    de.ino = ino; de.type = type;
    strncpy_safe(de.name, sizeof(de.name), name);
    memcpy(sec + tail, &de, sizeof(de));
    if (wsec(SB.data_area + b, sec) < 0) return -1;
    din->size += RFS_DIRENT_SIZE;
    return 0;
}

static int rfs_vn_create(vnode *dir, const char *name, u32 len, int type, vnode **out)
{
    rfs_node *d = CONTAINER_OF(dir, rfs_node, vn);
    char nm[RFS_NAME_MAX + 1];
    u32 l = MIN(len, RFS_NAME_MAX);
    memcpy(nm, name, l); nm[l] = 0;

    uptr f = spin_lock_irqsave(&rfs_lk);
    s64 ino = bm_alloc(SB.inode_bm, SB.n_inodes);
    if (ino < 0) { klog(7,"[rfs] create %s: no inode\n", nm); spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    SB.free_inodes--; sb_sync();
    rfs_inode in; memset(&in, 0, sizeof(in));
    in.mode = (type == VN_DIR ? RFS_TYPE_DIR : RFS_TYPE_REG) | 0755;
    in.nlink = 1;
    thread *t = current_thread();
    if (t && t->proc) { in.uid = t->proc->uid; in.gid = t->proc->gid; }
    if (inode_write((u32)ino, &in) < 0) { klog(7,"[rfs] create %s: inode_write\n", nm); spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    rfs_inode din;
    if (inode_read(d->ino, &din) < 0) { klog(7,"[rfs] create %s: inode_read parent\n", nm); spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    if (dir_put(&din, nm, (u32)ino, type == VN_DIR) < 0) { klog(7,"[rfs] create %s: dir_put\n", nm); spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    if (inode_write(d->ino, &din) < 0) { klog(7,"[rfs] create %s: inode_write parent\n", nm); spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    dir->size = din.size;

    rfs_node *c = kmalloc(sizeof(*c));
    if (!c) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    memset(c, 0, sizeof(*c));
    c->ino = (u32)ino;
    c->vn.ops = dir->ops;
    c->vn.type = type;
    c->vn.size = 0;
    atomic_store32(&c->vn.refs, 1);
    *out = &c->vn;
    ata_flush(rfs_dev);             /* 位图/inode/目录项一次落盘 */
    spin_unlock_irqrestore(&rfs_lk, f);
    return 0;
}

static int rfs_vn_unlink(vnode *dir, const char *name, u32 len)
{
    rfs_node *d = CONTAINER_OF(dir, rfs_node, vn);
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode din;
    if (inode_read(d->ino, &din) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    rfs_dirent de;
    u64 lba; u32 off;
    for (u64 s = 0; dir_scan(&din, s, &de, &lba, &off) == 0; s++) {
        if (strlen(de.name) == len && strncmp(de.name, name, len) == 0) {
            rfs_inode in;
            if (inode_read(de.ino, &in) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
            if (--in.nlink == 0) {
                rfs_drop_blocks(&in);
                bm_free(SB.inode_bm, de.ino);
                SB.free_inodes++; sb_sync();
            } else {
                inode_write(de.ino, &in);
            }
            /* 清槽：只把 ino 置 0 */
            u8 sec[512];
            if (rsec(lba, sec) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
            *(u32 *)(sec + off) = 0;
            wsec(lba, sec);
            ata_flush(rfs_dev);     /* 释放的块/inode 状态落盘 */
            spin_unlock_irqrestore(&rfs_lk, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&rfs_lk, f);
    return -1;
}

static int rfs_vn_readdir(vnode *dir, u64 idx, char *name, u32 nsz, int *type)
{
    rfs_node *d = CONTAINER_OF(dir, rfs_node, vn);
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode din;
    if (inode_read(d->ino, &din) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    rfs_dirent de;
    int rc = dir_scan(&din, idx, &de, NULL, NULL);
    spin_unlock_irqrestore(&rfs_lk, f);
    if (rc != 0) return 0;
    strncpy_safe(name, nsz, de.name);
    if (type) *type = de.type ? VN_DIR : VN_FILE;
    return 1;
}

/* 只支持缩短（与 ramfs 同约定）：释放越界块，不 realloc。 */
static int rfs_vn_truncate(vnode *vn, u64 size)
{
    rfs_node *n = CONTAINER_OF(vn, rfs_node, vn);
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode in;
    if (inode_read(n->ino, &in) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    if (size > in.size) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    u64 keep = (size + 511) / 512;
    for (u64 i = keep; i < RFS_DIRECT; i++)
        if (in.direct[i]) { data_free(in.direct[i]); in.direct[i] = 0; }
    if (in.indirect) {
        /* 间接块项 keep-24 起全释放；keep<=24 时全部释放 */
        u32 tbl[RFS_INDENT];
        if (rsec(SB.data_area + in.indirect, tbl) == 0) {
            u64 from = keep > RFS_DIRECT ? keep - RFS_DIRECT : 0;
            for (u64 i = from; i < RFS_INDENT; i++)
                if (tbl[i]) { data_free(tbl[i]); tbl[i] = 0; }
            wsec(SB.data_area + in.indirect, tbl);
        }
    }
    in.size = size;
    inode_write(n->ino, &in);
    vn->size = size;
    ata_flush(rfs_dev);             /* 释放的块与 inode 尺寸落盘 */
    spin_unlock_irqrestore(&rfs_lk, f);
    return 0;
}

/* chmod：只动权限位，类型位原样保留。 */
static int rfs_vn_chmod(vnode *vn, u32 mode)
{
    rfs_node *n = CONTAINER_OF(vn, rfs_node, vn);
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode in;
    if (inode_read(n->ino, &in) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    in.mode = (in.mode & ~0777u) | (mode & 0777u);
    int r = inode_write(n->ino, &in);
    if (r == 0) ata_flush(rfs_dev);
    spin_unlock_irqrestore(&rfs_lk, f);
    return r;
}

static int rfs_vn_getmode(vnode *vn, u32 *mode, u32 *uid, u32 *nlink)
{
    rfs_node *n = CONTAINER_OF(vn, rfs_node, vn);
    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode in;
    int r = inode_read(n->ino, &in);
    spin_unlock_irqrestore(&rfs_lk, f);
    if (r < 0) return r;
    if (mode) *mode = in.mode;
    if (uid) *uid = in.uid;
    if (nlink) *nlink = in.nlink;
    return 0;
}

/* 硬链接：目标必须同在本 FS（vfs 层已保证 ops 相同）。
 * 目录不允许硬链（会造环，POSIX 同样禁止）。 */
static int rfs_vn_link(vnode *dir, const char *name, u32 len, vnode *target)
{
    rfs_node *d = CONTAINER_OF(dir, rfs_node, vn);
    rfs_node *t = CONTAINER_OF(target, rfs_node, vn);
    if (target->type == VN_DIR) return -1;
    char nm[RFS_NAME_MAX + 1];
    u32 l = MIN(len, RFS_NAME_MAX);
    memcpy(nm, name, l); nm[l] = 0;

    uptr f = spin_lock_irqsave(&rfs_lk);
    rfs_inode tin;
    if (inode_read(t->ino, &tin) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    rfs_inode din;
    if (inode_read(d->ino, &din) < 0) { spin_unlock_irqrestore(&rfs_lk, f); return -1; }
    if (dir_put(&din, nm, t->ino, 0) < 0 || inode_write(d->ino, &din) < 0) {
        spin_unlock_irqrestore(&rfs_lk, f); return -1;
    }
    dir->size = din.size;
    tin.nlink++;
    inode_write(t->ino, &tin);
    ata_flush(rfs_dev);             /* 新目录项与 nlink 落盘 */
    spin_unlock_irqrestore(&rfs_lk, f);
    return 0;
}

static vnode_ops rfs_ops = {
    .read = rfs_vn_read,
    .write = rfs_vn_write,
    .lookup = rfs_vn_lookup,
    .create = rfs_vn_create,
    .unlink = rfs_vn_unlink,
    .readdir = rfs_vn_readdir,
    .truncate = rfs_vn_truncate,
    .ref = rfs_vn_ref,
    .unref = rfs_vn_unref,
    .chmod = rfs_vn_chmod,
    .getmode = rfs_vn_getmode,
    .link = rfs_vn_link,
};

/* ---------------- 格式化与挂载 ---------------- */
static int sb_sync(void)
{
    u8 sec[512];
    memset(sec, 0, 512);
    memcpy(sec, &SB, sizeof(SB));
    return wsec(RFS_SB_LBA, sec);
}

static int rfs_format(void)
{
    memset(&SB, 0, sizeof(SB));
    u64 disk = rfs_dev->sectors;
    u64 dbm = 1;
    for (;;) {                                              /* 数据位图扇区数自洽 */
        u64 inode_tbl = 33 + 1 + dbm;
        u64 data_area = inode_tbl + (1024 * RFS_INODE_SIZE + 511) / 512;
        u64 n_data = disk > data_area ? disk - data_area : 0;
        u64 need = (n_data + 4095) / 4096;
        if (need <= dbm || dbm > 512) break;
        dbm = need;
    }
    u64 inode_tbl = 33 + 1 + dbm;
    u64 data_area = inode_tbl + (1024 * RFS_INODE_SIZE + 511) / 512;
    SB.magic = RFS_MAGIC;
    SB.n_inodes = 1024;
    SB.n_data = disk > data_area ? disk - data_area : 0;
    SB.free_inodes = SB.n_inodes - 1;                       /* ino 0 恒空 */
    SB.free_data = SB.n_data - 1;                           /* 数据块 0 = 哨兵 */
    SB.inode_bm = 33;
    SB.data_bm = 34;
    SB.inode_tbl = inode_tbl;
    SB.data_area = data_area;
    /* 位图清零 + 根 inode 占位（ino 0 恒空、ino 1 = 根 —— 两个位都必须
     * 标。漏标根的位，第一次 create 的 bm_alloc 就会返回 1，把根 inode
     * 当新文件覆盖掉 —— 整棵树从此就是坏的。） */
    u8 z[512]; memset(z, 0, 512);
    for (u64 s = 0; s < dbm; s++) wsec(SB.data_bm + s, z);
    wsec(SB.inode_bm, z);
    bm_mark(SB.inode_bm, 0, 1);
    bm_mark(SB.inode_bm, RFS_INO_ROOT, 1);
    /* 数据块同理：块号 0 在 inode 里当"洞"哨兵，所以位图 bit 0 也占掉，
     * 否则第一个分配到的数据块 = 0 = 洞，写入凭空消失。 */
    bm_mark(SB.data_bm, 0, 1);
    SB.free_data = SB.n_data - 1;
    rfs_inode root; memset(&root, 0, sizeof(root));
    root.mode = RFS_TYPE_DIR | 0755; root.nlink = 1; root.uid = 0; root.gid = 0;
    inode_write(RFS_INO_ROOT, &root);
    int rc = sb_sync();
    ata_flush(rfs_dev);             /* 格式化是一次性大批量写，收尾统一落盘 */
    return rc;
}

static rfs_node rfs_root;

void reynuxfs_init(void)
{
    spin_init(&rfs_lk, "reynuxfs");
    /* 挂第二块盘（专用数据盘）：引导盘上有 GPT/内核/ESP，往它身上
     * 格式化等于自毁。没有数据盘就诚实说不挂，绝不碰引导盘。 */
    rfs_dev = ata_get(1);
    if (!rfs_dev || !rfs_dev->present || rfs_dev->atapi) {
        klog(7, "[reynuxfs] no data disk (attach as 2nd drive), not mounted\n");
        return;
    }
    u8 sec[512];
    if (rsec(RFS_SB_LBA, sec) < 0) { klog(7, "[reynuxfs] read sb failed\n"); return; }
    memcpy(&SB, sec, sizeof(SB));
    if (SB.magic != RFS_MAGIC) {
        klog(7, "[reynuxfs] no superblock, formatting %u sectors\n", (u32)rfs_dev->sectors);
        if (rfs_format() < 0) { klog(7, "[reynuxfs] format failed\n"); return; }
    }
    memset(&rfs_root, 0, sizeof(rfs_root));
    rfs_root.ino = RFS_INO_ROOT;
    rfs_root.is_root = 1;
    rfs_root.vn.ops = &rfs_ops;
    rfs_root.vn.type = VN_DIR;
    atomic_store32(&rfs_root.vn.refs, 2);                   /* 表 + 挂载点各一份 */

    vnode *where = ramfs_create_path("/disk", VN_DIR);
    if (!where || vfs_mount_at(where, &rfs_root.vn) < 0) {
        klog(7, "[reynuxfs] mount at /disk failed\n");
        return;
    }
    rfs_ready = 1;
    klog(7, "[reynuxfs] mounted at /disk (%u inodes, %u data blocks)\n",
         (u32)SB.n_inodes, (u32)SB.n_data);
}
