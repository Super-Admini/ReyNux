/*
 * ReyNux Kernel — 内核堆：slab（自由链表）+ 内核 vmap 大块
 *
 * kmalloc < 2KB : size-class slab（8B..2KB，9 类；对象首 8 字节做自由链）
 * kmalloc >= 2KB: vm_kmap_pages 连续虚拟 + 离散物理页
 */
#include "reynux/kernel.h"

#define SLAB_MIN_SHIFT  3
/*
 * 最大 size-class 只能到 2KB。
 *
 * 每个 slab 页开头要先放 struct slab_page（24 字节），剩下的空间才切对象；
 * 所以「一页能装几个对象」= (PAGE_SIZE - 24) / obj_size。取 4KB 时该值为
 * 4072/4096 = 0 —— 分配出来的页一个对象都放不下，freelist 恒为 NULL，
 * slab_alloc_class() 里紧接着的 kassert(obj) 就会炸。
 * 于是「kmalloc 2KB~8KB 之间的任意尺寸」都会立刻 panic（本机就是被
 * process_create() 里的 kmalloc 触发的）。对象大于半页就不该留在 slab 里，
 * 交给 kvmap 大块路径。
 */
#define SLAB_MAX_SHIFT  11
#define SLAB_CLASSES    (SLAB_MAX_SHIFT - SLAB_MIN_SHIFT + 1)

#define BIG_MAGIC 0xB16B0A10

typedef struct slab_page {
    struct slab_page *next;    /* partial 链 */
    void   *freelist;          /* 空闲对象链（嵌在对象内）*/
    u32     cache_idx;
    u32     inuse;
} slab_page;

/* 保证每个 size-class 至少能放下一个对象，否则上面那个 assert 又会被触发 */
STATIC_ASSERT((1u << SLAB_MAX_SHIFT) + sizeof(slab_page) <= PAGE_SIZE,
              "largest slab object must fit in one page together with slab_page");

static spinlock heap_lock = SPINLOCK_INIT("heap");
static slab_page *slab_partial[SLAB_CLASSES];

/* 批5 运行时统计：全部在 heap_lock 内更新，heap_stats() 取样。
 * 注意 kmalloc >= 2KB 的大块不在这里 —— 它走 vmm.c 的 kmap，
 * 由 vm_kmap_in_use_pages() 报告。 */
static u64 g_slab_used_bytes;    /* 活对象字节数（按 size-class 计） */
static u64 g_slab_objs;          /* 活对象个数 */
static u32 g_slab_pages;         /* 被 slab 占用的 4K 页数 */

typedef struct big_hdr {
    u32 magic;
    u32 npages;
    u64 va;                    /* 数据起始虚拟地址 */
} big_hdr;

static u32 size_to_class(u64 size)
{
    if (size < (1u << SLAB_MIN_SHIFT)) size = 1u << SLAB_MIN_SHIFT;
    u32 c = 0;
    while ((1u << (SLAB_MIN_SHIFT + c)) < size) c++;
    return MIN(c, SLAB_CLASSES - 1);
}

/*
 * 堆初始化。
 *
 * slab 分配器本身是"惰性"的：size-class 页在第一次分配时才向 PMM 要，
 * 所以这里没有必须建立的数据结构。但 slab_partial[] 是 .bss 数组，
 * 显式清零可以防止将来把它挪到非 .bss 段时留下脏值；同时打印一行
 * 统计，方便确认 heap_init 在 vmm_init 之后、interrupts_init 之前跑过。
 * 大块路径（>= 8KB）走 vmm.c 的 vm_kmap_pages，其游标也是静态初始化。
 */
void heap_init(void)
{
    for (u32 i = 0; i < SLAB_CLASSES; i++)
        slab_partial[i] = NULL;

    klog(7,"[heap] slab: %u classes, %uB..%uB; big: >=%uB via kvmap\n",
            (u32)SLAB_CLASSES,
            (u32)(1u << SLAB_MIN_SHIFT),
            (u32)(1u << SLAB_MAX_SHIFT),
            (u32)(1u << SLAB_MAX_SHIFT));
}

static void *slab_alloc_class(u32 c)
{
    u32 obj_size = 1u << (SLAB_MIN_SHIFT + c);

    slab_page *sp = slab_partial[c];
    if (!sp) {
        paddr_t pa = pmm_alloc_zeroed();
        if (!pa) return NULL;
        sp = PHYS_TO_VIRT(pa);
        sp->cache_idx = c;
        sp->inuse = 0;
        sp->freelist = NULL;
        /* 建立自由链：跳过页头 */
        u8 *base = (u8 *)sp + sizeof(slab_page);
        u32 n = (PAGE_SIZE - sizeof(slab_page)) / obj_size;
        if (n == 0) {
            /* 理论上被 STATIC_ASSERT 挡住了；万一绕过也绝不能把这张"零对象"
             * 的页挂到 partial 链上 —— 那会让下一次分配在 kassert(obj) 处炸，
             * 且症状离根因很远。宁可这里安静地失败。 */
            pmm_free_page(pa);
            return NULL;
        }
        for (u32 i = 0; i < n; i++) {
            void *obj = base + (u64)i * obj_size;
            *(void **)obj = sp->freelist;
            sp->freelist = obj;
        }
        sp->next = NULL;
        slab_partial[c] = sp;
        g_slab_pages++;          /* 新占一页（调用方持 heap_lock）*/
    }
    void *obj = sp->freelist;
    kassert(obj);
    sp->freelist = *(void **)obj;
    sp->inuse++;
    g_slab_objs++;
    g_slab_used_bytes += obj_size;
    if (!sp->freelist) {
        /* 页满：摘下（对象释放时若空再挂回）*/
        slab_partial[c] = sp->next;
        sp->next = NULL;
    }
    return obj;
}

static void slab_free_obj(void *p)
{
    slab_page *sp = (slab_page *)((uptr)p & PAGE_MASK);
    u32 c = sp->cache_idx;
    uptr f = spin_lock_irqsave(&heap_lock);
    int was_full = (sp->inuse > 0 && sp->freelist == NULL && sp->next == NULL
                    && slab_partial[c] != sp);
    *(void **)p = sp->freelist;
    sp->freelist = p;
    sp->inuse--;
    g_slab_objs--;
    g_slab_used_bytes -= 1u << (SLAB_MIN_SHIFT + c);
    if (sp->inuse == 0) {
        /* 全空：整页归还 PMM */
        /* 从链表摘除（若在）*/
        slab_page **pp = &slab_partial[c];
        while (*pp && *pp != sp) pp = &(*pp)->next;
        if (*pp == sp) *pp = sp->next;
        g_slab_pages--;
        spin_unlock_irqrestore(&heap_lock, f);
        pmm_free_page(VIRT_TO_PHYS(sp));
        return;
    }
    if (was_full) {
        sp->next = slab_partial[c];
        slab_partial[c] = sp;
    }
    spin_unlock_irqrestore(&heap_lock, f);
}

void *kmalloc(u64 size)
{
    if (!size) return NULL;
    if (size < (1u << SLAB_MAX_SHIFT)) {
        u32 c = size_to_class(size);
        uptr f = spin_lock_irqsave(&heap_lock);
        void *p = slab_alloc_class(c);
        spin_unlock_irqrestore(&heap_lock, f);
        return p;
    }

    /* 第一页开头放 big_hdr，数据从第二页开始 —— 所以要在 size 之外
     * **额外多要一页**给头部。少要这一页就是经典 off-by-one：
     * kmalloc(8192) 只映射 2 页，头部占掉 1 页，调用方拿到 8192 字节的
     * "承诺"却只有 4096 字节可写，写到第三个页边界就 #PF。 */
    u64 pages = ((size + PAGE_SIZE - 1) >> PAGE_SHIFT) + 1;
    u8 *va = vm_kmap_pages(pages);
    if (!va) return NULL;
    big_hdr *h = (big_hdr *)va;          /* 占用第一页开头 */
    h->magic = BIG_MAGIC;
    h->npages = pages;
    h->va = (u64)va;
    return va + PAGE_SIZE;
}

void *kzalloc(u64 size)
{
    void *p = kmalloc(size);
    if (!p) return NULL;
    /* vm_kmap_pages 走 pmm_alloc_zeroed，页本来就是干净的；
     * slab 路径复用旧对象，必须清。 */
    if (size < (1u << SLAB_MAX_SHIFT))
        memset(p, 0, size);
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    /* 大块的数据区恒在 va + PAGE_SIZE，所以头部在 p - PAGE_SIZE。
     * 用 `p & ~(PAGE_SIZE-1)` 取到的是**数据页**，那里没有 big_hdr，
     * magic 校验必然失败，于是会被当成 slab 对象处理 → 堆损坏。 */
    uptr va = (uptr)p - PAGE_SIZE;
    big_hdr *h = (big_hdr *)va;
    if (h->magic == BIG_MAGIC) {
        h->magic = 0;
        vm_kunmap((void *)va, h->npages);
        return;
    }
    slab_free_obj(p);
}

/* ------------------------------------------------------- 对象缓存 API */
struct kmem_cache {
    const char *name;
    u32 obj_size;
    u32 class_idx;
};

kmem_cache *kmem_cache_create(const char *name, u32 obj_size)
{
    /* size_to_class() 会把超大尺寸钳到 2KB class；不拒绝的话调用方
     * memset(obj, 0, sizeof(*obj)) 会越过实际分配的对象写。 */
    if (obj_size > (1u << SLAB_MAX_SHIFT)) return NULL;
    kmem_cache *c = kmalloc(sizeof(*c));
    if (!c) return NULL;
    c->name = name;
    c->obj_size = obj_size < 8 ? 8 : obj_size;
    c->class_idx = size_to_class(c->obj_size);
    return c;
}

void *kmem_cache_alloc(kmem_cache *c)
{
    if (!c) return NULL;
    uptr f = spin_lock_irqsave(&heap_lock);
    void *p = slab_alloc_class(c->class_idx);
    spin_unlock_irqrestore(&heap_lock, f);
    return p;
}

void kmem_cache_free(kmem_cache *c, void *obj)
{
    (void)c;
    kfree(obj);
}

void kmem_cache_destroy(kmem_cache *c)
{
    kfree(c);
}

/* 批5：slab 运行时统计（heap_lock 内取样，一致性快照）*/
void heap_stats(u64 *slab_used, u64 *slab_objs, u32 *slab_pages)
{
    uptr f = spin_lock_irqsave(&heap_lock);
    if (slab_used)  *slab_used  = g_slab_used_bytes;
    if (slab_objs)  *slab_objs  = g_slab_objs;
    if (slab_pages) *slab_pages = g_slab_pages;
    spin_unlock_irqrestore(&heap_lock, f);
}
