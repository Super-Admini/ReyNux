/*
 * ReyaiOS 运行库 — 堆分配器
 *
 * 底下是内核的 VMO + vm_map：向内核要一块匿名内存（惰性提交，页在首次
 * 触碰时才真正分配），在上面跑一个"地址序双向链 + 首次适配 + 分裂 +
 * 合并"的分配器。为什么不用最简单的 bump 分配器：`notepad` 反复改行、
 * `fm` 反复列目录，没有回收就会把内存吃光 —— 而这两个正是本系统要交的
 * 应用，不能靠"短命进程反正会退出"糊过去。
 *
 * 块头 32 字节（size/free/next/prev），请求大小向上取到 16 字节对齐。
 * 只有**同一块 chunk 内相邻**的块才会合并 —— 判据是地址是否真的衔接，
 * 所以跨 chunk 不会误合并。
 */
#include "rey.h"

typedef struct mblk {
    u64          size;      /* 用户可用字节（不含块头） */
    u64          free;
    struct mblk *next;      /* 按地址升序 */
    struct mblk *prev;
} mblk;

#define ALIGN16(x)  (((x) + 15u) & ~(usize)15u)
#define CHUNK_MIN   (64u * 1024u)
#define HDR         (sizeof(mblk))

static mblk *g_head;
static usize g_used;        /* 已分配出去的用户字节数（不含块头） */
static usize g_chunks;

/* 向内核要一块匿名可读写内存。失败返回 NULL（不 panic —— 调用方决定
 * 是 die 还是退化处理）。 */
static void *chunk_map(usize bytes)
{
    usize sz = (bytes + 4095u) & ~(usize)4095u;
    long h = (long)reynux_syscall1(SYS_VMO_CREATE, (u64)sz);
    if (h < 0) return NULL;
    long va = (long)reynux_syscall5(SYS_VM_MAP, (u64)h, 0, (u64)sz,
                                    (u64)(REYNUX_PROT_R | REYNUX_PROT_W), 0);
    /* 句柄用完就还：映射区间自己持有一份 VMO 引用，句柄留着只是占表位。 */
    reynux_syscall1(SYS_HANDLE_CLOSE, (u64)h);
    if (va < 0) return NULL;
    g_chunks++;
    return (void *)va;
}

static void list_insert(mblk *b)
{
    if (!g_head || b < g_head) {
        b->prev = NULL;
        b->next = g_head;
        if (g_head) g_head->prev = b;
        g_head = b;
        return;
    }
    mblk *p = g_head;
    while (p->next && p->next < b) p = p->next;
    b->next = p->next;
    b->prev = p;
    if (p->next) p->next->prev = b;
    p->next = b;
}

void heap_init(void)
{
    g_head = NULL;
    g_used = 0;
    g_chunks = 0;
}

static int grow(usize need)
{
    usize chunk = need + HDR + 64;
    if (chunk < CHUNK_MIN) chunk = CHUNK_MIN;
    void *base = chunk_map(chunk);
    if (!base) return -1;
    usize bytes = (chunk + 4095u) & ~(usize)4095u;
    mblk *b = (mblk *)base;
    b->size = bytes - HDR;
    b->free = 1;
    b->next = b->prev = NULL;
    list_insert(b);
    return 0;
}

void *malloc(usize n)
{
    if (!n) n = 1;
    n = ALIGN16(n);
    if (n < HDR) n = HDR;

    for (int pass = 0; pass < 2; pass++) {
        for (mblk *b = g_head; b; b = b->next) {
            if (!b->free || b->size < n) continue;
            /* 余量够放一个新块头 + 16 字节才分裂，否则整块给它
             * （避免产出永远无法使用的碎片块）。 */
            if (b->size >= n + HDR + 16) {
                mblk *nb = (mblk *)((u8 *)b + HDR + n);
                nb->size = b->size - n - HDR;
                nb->free = 1;
                nb->next = b->next;
                nb->prev = b;
                if (b->next) b->next->prev = nb;
                b->next = nb;
                b->size = n;
            }
            b->free = 0;
            g_used += b->size;
            return (u8 *)b + HDR;
        }
        if (pass == 0 && grow(n) < 0) return NULL;
    }
    return NULL;
}

void *calloc(usize n, usize sz)
{
    usize total = n * sz;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void free(void *p)
{
    if (!p) return;
    mblk *b = (mblk *)((u8 *)p - HDR);
    if (b->free) return;               /* 双重释放：静默忽略比踩坏堆好 */
    b->free = 1;
    if (g_used >= b->size) g_used -= b->size;

    /* 与后继合并（仅同 chunk 内地址真实衔接时） */
    if (b->next && b->next->free &&
        (u8 *)b + HDR + b->size == (u8 *)b->next) {
        mblk *nx = b->next;
        b->size += HDR + nx->size;
        b->next = nx->next;
        if (nx->next) nx->next->prev = b;
    }
    /* 与前驱合并 */
    if (b->prev && b->prev->free &&
        (u8 *)b->prev + HDR + b->prev->size == (u8 *)b) {
        mblk *pv = b->prev;
        pv->size += HDR + b->size;
        pv->next = b->next;
        if (b->next) b->next->prev = pv;
    }
}

void *realloc(void *p, usize n)
{
    if (!p) return malloc(n);
    if (!n) { free(p); return NULL; }
    mblk *b = (mblk *)((u8 *)p - HDR);
    usize want = ALIGN16(n);
    if (want < HDR) want = HDR;
    if (b->size >= want) return p;      /* 原地够用就不搬 */
    void *np = malloc(n);
    if (!np) return NULL;
    memcpy(np, p, b->size < n ? b->size : n);
    free(p);
    return np;
}

usize heap_used(void) { return g_used; }
