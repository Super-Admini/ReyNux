/*
 * ReyNux Kernel — 物理内存管理（PMM）
 *
 * 位图分配器：4KB 页粒度，覆盖 [0, memtop)。
 * + hint 游标顺序扫描（分配局部性好、代码极小）
 * + 引用计数页表（供 COW / 共享映射递增递减物理页寿命）
 *
 * ---------------------------------------------------------------- 容量
 * 面向 256GB 级机器，两份元数据的大小：
 *     位图     = npages / 8   字节   （256GB →   8MB）
 *     引用计数 = npages * 4   字节   （256GB → 256MB）
 *
 * 它们**不能同时**在 pmm_init() 里就位，原因在时序：
 *
 *   * 位图必须 pmm_init() 就建好 —— 分配器本身就是靠它工作的。而
 *     pmm_init() 早于 vmm_init()，此时 bootloader 建立的 HHDM 只覆盖
 *     **低 1GB**（见 boot/stage2.asm 的 PD_HHDM：512 个 2MB 页）。
 *     所以位图只能落在低 1GB 之内，pmm_init 里有一条显式检查。
 *
 *   * 引用计数表只被 pmm_ref_page/pmm_unref_page 使用，而这两个函数
 *     的调用者（vm_space_fork_cow / vm_space_destroy / COW 缺页）全都
 *     发生在 vmm_init() **之后**。于是它被推迟到 vmm_init() 之后由
 *     pmm_init_refcnt() 分配，走普通分配路径 —— HHDM 那时已经铺到 memtop，
 *     想放哪就放哪。256GB 机器上 256MB 的计数表因此不必去挤低 1GB
 *     （旧实现就是挤在那儿，还把上限硬夹在 1M 页 = 4GB，见下）。
 *
 * 旧实现的三个硬伤（都随本次改动去掉）：
 *   1) `if (memtop > 4GB) memtop = 4GB;` —— 256GB 机器只认 4GB。
 *   2) `PMM_REF_TABLE_MAX = 1M 页` —— 引用计数只覆盖前 4GB，
 *      4GB 以上的页共享时 unref 直接返回"可释放"，COW 会双重释放。
 *   3) 逐页 `atomic_inc64` 统计空闲页 —— 256GB 要 6700 万次带 lock 前缀的
 *      原子操作，量级是秒级。现在改成按 64 位字批量清 + popcount。
 */
#include "reynux/kernel.h"

/*
 * 硬上限。HHDM 由 PML4[256] 下的**一个 PDPT** 覆盖，512 项 × 1GB = 512GB；
 * 再往上就没有直接映射了，PHYS_TO_VIRT 会 #PF。所以这里夹到 512GB。
 * （要支持更大内存：在 vmm_init 里给 HHDM 再要一个 PML4 项即可，本文件
 *  和位图大小都不用改 —— 位图到时候仍然放得下低 1GB，因为 512GB 只需要 16MB。）
 */
#define PMM_MAX_MEMTOP  (512ULL << 30)

/* bootloader 在引导期映射进 HHDM 的低内存范围（位图只能放这里） */
#define PMM_LOW_ZONE    (1ULL << 30)

static u64 *bitmap;
static u64  npages;
static u64  memtop_bytes;
static u64  total_usable;
static atomic64 free_pages_cnt = {0};
static spinlock pmm_lock = SPINLOCK_INIT("pmm");
static u64  scan_hint;              /* u64：npages 在 256GB 上已到 6700 万，
                                     * 4TB 级内存会超过 u32 */
static int  pmm_ready;

/* 页引用计数表（仅对已映射用户页有效；由 pmm_init_refcnt() 延迟分配）*/
static atomic32 *refcnt;
static u64 refcnt_entries;

/* ------------------------------------------------------------------ 位图 */

static void mark_range(u64 start, u64 end, int used)
{
    u64 s = ALIGN_DOWN(start, PAGE_SIZE) >> PAGE_SHIFT;
    u64 e = ALIGN_UP(end, PAGE_SIZE) >> PAGE_SHIFT;
    for (u64 i = s; i < e && i < npages; i++) {
        if (used) { if (!bitmap_test(bitmap, i)) { bitmap_set(bitmap, i); atomic_dec64(&free_pages_cnt); } }
        else      { if (bitmap_test(bitmap, i)) { bitmap_clear(bitmap, i); atomic_inc64(&free_pages_cnt); } }
    }
}

/*
 * 把 [s, e) 位清零，返回**原本为 1** 的位数。
 *
 * 为什么不逐位来：256GB 有 6700 万页，逐位循环 + 每页一次
 * atomic_inc64（lock 前缀）实测是秒级开销，全落在启动路径上。
 * 按 64 位字批量置 0 再用 popcount 统计，8MB 位图只需约 100 万次字操作。
 *
 * 返回"原本为 1 的位数"这一点很关键：位图初始化时整片填 0xFF，
 * 所以对互不重叠的 usable 区间，返回值之和就是空闲页数 ——
 * 不需要在建表阶段维护任何原子计数器。
 */
static u64 bitmap_clear_range(u64 *bm, u64 s, u64 e)
{
    u64 cleared = 0;
    while (s < e && (s & 63)) {
        if (bitmap_test(bm, s)) { bitmap_clear(bm, s); cleared++; }
        s++;
    }
    while (s + 64 <= e) {
        u64 w = bm[s >> 6];
        if (w) { cleared += (u64)__builtin_popcountll(w); bm[s >> 6] = 0; }
        s += 64;
    }
    while (s < e) {
        if (bitmap_test(bm, s)) { bitmap_clear(bm, s); cleared++; }
        s++;
    }
    return cleared;
}

/* ------------------------------------------------------------- 初始化 */

void pmm_init(bootinfo *bi)
{
    /* 第一遍**只求 memtop**。usable 的统计必须等 memtop 夹取之后再算：
     * 否则"装了 640GB、但 HHDM 只覆盖 512GB"的机器上，
     * usable 会累计进 memtop 之外那 128GB，pmm_total_bytes() 于是报出
     * 654GB —— 比它实际管理的物理内存还多，内存压力/统计全部失真。
     * （"装了但用不到"这件事由下面那条 kprintf 明确告知，不靠数字虚高表达。） */
    u64 memtop = 0;
    for (u32 i = 0; i < bi->memmap_count; i++) {
        bi_memmap_entry *e = &bi->memmap[i];
        if (e->type == BIMEM_USABLE)
            memtop = MAX(memtop, e->base + e->len);
    }
    if (memtop == 0) panic("pmm: no usable memory\n");

    if (memtop > PMM_MAX_MEMTOP) {
        /* 不静默截断：这属于"装了内存但内核用不到"，必须让人看见。 */
        klog(7,"[pmm] warning: physical memory %lluMB exceeds the HHDM coverage limit %lluMB; "
                "only the first %lluMB will be used\n",
                memtop >> 20, PMM_MAX_MEMTOP >> 20, PMM_MAX_MEMTOP >> 20);
        memtop = PMM_MAX_MEMTOP;
    }

    /* 第二遍：在 [0, memtop) 内累计可用量（区间可能跨 memtop，要截断）。 */
    u64 usable = 0;
    for (u32 i = 0; i < bi->memmap_count; i++) {
        bi_memmap_entry *e = &bi->memmap[i];
        if (e->type != BIMEM_USABLE) continue;
        u64 end = MIN(e->base + e->len, memtop);
        if (end > e->base) usable += end - e->base;
    }

    npages = memtop >> PAGE_SHIFT;
    memtop_bytes = memtop;
    u64 bm_bytes = ALIGN_UP(npages / 8, PAGE_SIZE);
    u64 bm_pages = bm_bytes >> PAGE_SHIFT;

    /* 位图放在"低 1GB 内最高的一段 usable 区"的尾部。
     * +16 页余量只是留点余裕，不再是为了塞引用计数表（那张表已经挪到
     * vmm_init 之后分配了）。 */
    u64 bm_zone_limit = MIN(memtop, PMM_LOW_ZONE);
    u64 bitmap_phys = 0;
    for (u32 i = 0; i < bi->memmap_count; i++) {
        bi_memmap_entry *e = &bi->memmap[i];
        if (e->type != BIMEM_USABLE) continue;
        u64 end = e->base + e->len;
        if (end > bm_zone_limit) end = bm_zone_limit;
        if (end >= e->base + (bm_pages + 16) * PAGE_SIZE)
            bitmap_phys = end - bm_pages * PAGE_SIZE;
    }
    if (!bitmap_phys) {
        /* 256GB 需要 8MB 位图；装配 8TB 以上内存时这里会真的失败。
         * 修法不是把阈值调大，而是让 bootloader 在引导期把 HHDM 铺得更远
         * （2MB 大页一路铺完 memtop 即可），或者给位图做两级稀疏结构。 */
        panic("pmm: a %lluMB bitmap does not fit below 1GB (the bootloader must extend "
              "HHDM coverage at boot, or use a sparse bitmap)\n", bm_bytes >> 20);
    }

    bitmap = (u64 *)PHYS_TO_VIRT(bitmap_phys);

    /* 初始化：全 used，然后把 usable 区间放开，并顺带数出空闲页数。
     * 这里**不做**逐页原子加（见 bitmap_clear_range 的说明）。 */
    memset(bitmap, 0xFF, bm_bytes);
    u64 fcnt = 0;
    for (u32 i = 0; i < bi->memmap_count; i++) {
        bi_memmap_entry *e = &bi->memmap[i];
        if (e->type != BIMEM_USABLE) continue;
        u64 s = e->base;
        u64 end = MIN(e->base + e->len, memtop);
        if (end <= s) continue;
        u64 si = ALIGN_UP(s, PAGE_SIZE) >> PAGE_SHIFT;
        u64 ei = ALIGN_DOWN(end, PAGE_SIZE) >> PAGE_SHIFT;
        if (ei > si) fcnt += bitmap_clear_range(bitmap, si, ei);
    }
    atomic_store64(&free_pages_cnt, fcnt);

    /* 重新占用元数据与映像 */
    mark_range(0, 0x100000, 1);                       /* 低 1MB（bootinfo/蹦床/BIOS）*/
    mark_range(bitmap_phys, bitmap_phys + bm_bytes, 1);
    mark_range(bi->kernel_phys_base,
               bi->kernel_phys_base + bi->kernel_size, 1);
    if (bi->initrd_phys)
        mark_range(bi->initrd_phys, bi->initrd_phys + bi->initrd_size, 1);

    total_usable = usable;
    u64 fp = atomic_load64(&free_pages_cnt);
    klog(7,"[pmm] memtop=%lluMB usable=%lluMB free=%llu pages (%lluMB) "
            "bitmap=%lluKB@%p\n",
            memtop >> 20, usable >> 20, fp, (fp << PAGE_SHIFT) >> 20,
            bm_bytes >> 10, (void *)bitmap_phys);
    pmm_ready = 1;
    (void)pmm_ready;
}

/*
 * pmm_init_refcnt —— 分配页引用计数表。**必须在 vmm_init() 之后调用。**
 *
 * 为什么能推迟：引用计数只在"页被共享"时才有意义，而所有共享路径
 * （fork COW、vm_space_destroy、COW 缺页）都发生在 vmm_init 之后。
 * 推迟的好处是它可以走普通分配路径，从而落在 HHDM 已经铺好的任意位置 ——
 * 256GB 机器需要 256MB 的表，让它去挤低 1GB 是没必要的自找麻烦。
 *
 * 为什么分配失败要 panic 而不是降级：没有引用计数的话
 * pmm_unref_page() 会把任何页都判成"引用归零、可以释放"，
 * 于是 fork 出来的父子进程会双双释放同一张物理页 —— 静默的数据破坏，
 * 而且往往在很久之后、在一个完全无关的地方炸。启动期明确失败远好得多。
 */
void pmm_init_refcnt(void)
{
    refcnt = NULL;
    refcnt_entries = 0;
    if (!npages) return;

    u64 bytes = ALIGN_UP(npages * sizeof(atomic32), PAGE_SIZE);
    u64 pages = bytes >> PAGE_SHIFT;
    if (pages > 0xFFFFFFFFULL) panic("pmm: refcnt table too large\n");

    paddr_t pa = pmm_alloc_pages((u32)pages);
    if (!pa)
        panic("pmm: cannot allocate refcount table for %llu pages (needs %lluMB of contiguous physical memory)\n",
              npages, bytes >> 20);

    refcnt = (atomic32 *)PHYS_TO_VIRT(pa);
    memset(refcnt, 0, bytes);
    refcnt_entries = npages;
    klog(7,"[pmm] refcnt: %llu entries (%lluMB) @ %p\n",
            refcnt_entries, bytes >> 20, (void *)pa);
}

/* --------------------------------------------------------------- 分配 */

paddr_t pmm_alloc_page(void)
{
    uptr f = spin_lock_irqsave(&pmm_lock);
    for (u32 tries = 0; tries < 2; tries++) {
        for (u64 i = scan_hint; i < npages; i++) {
            if (!bitmap_test(bitmap, i)) {
                bitmap_set(bitmap, i);
                scan_hint = i + 1;
                atomic_dec64(&free_pages_cnt);
                spin_unlock_irqrestore(&pmm_lock, f);
                return i << PAGE_SHIFT;
            }
        }
        scan_hint = 0;    /* 回绕重扫 */
    }
    spin_unlock_irqrestore(&pmm_lock, f);
    return 0;             /* OOM */
}

/*
 * pmm_alloc_page_below —— 只在 [0, limit) 内分配一页（不动 scan_hint）。
 *
 * 专供 vmm_init() 补建 HHDM 页目录用。那一步执行时 HHDM 还只覆盖低 1GB，
 * 所以它申请到的页**必须**在 1GB 以内，否则紧接着的 PHYS_TO_VIRT(pd)
 * 就是一次 #PF（而且是在页表还没建好时炸，现象是"启动到 vmm 就没了"）。
 * 普通 pmm_alloc_page() 因为 scan_hint 从低往高扫，事实上也满足 ——
 * 但那是运气，不是保证：低地址一被占满，分配器就会翻到 1GB 以上。
 * 显式给一个"只能从这里拿"的入口，把运气变成约束。
 */
paddr_t pmm_alloc_page_below(paddr_t limit)
{
    u64 n = limit >> PAGE_SHIFT;
    if (n > npages) n = npages;
    uptr f = spin_lock_irqsave(&pmm_lock);
    for (u64 i = 0; i < n; i++) {
        if (!bitmap_test(bitmap, i)) {
            bitmap_set(bitmap, i);
            atomic_dec64(&free_pages_cnt);
            spin_unlock_irqrestore(&pmm_lock, f);
            return i << PAGE_SHIFT;
        }
    }
    spin_unlock_irqrestore(&pmm_lock, f);
    return 0;
}

paddr_t pmm_alloc_zeroed(void)
{
    paddr_t pa = pmm_alloc_page();
    if (!pa) return 0;
    memset(PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
    return pa;
}

paddr_t pmm_alloc_zeroed_below(paddr_t limit)
{
    paddr_t pa = pmm_alloc_page_below(limit);
    if (!pa) return 0;
    memset(PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
    return pa;
}

void pmm_free_page(paddr_t pa)
{
    kassert(IS_ALIGNED(pa, PAGE_SIZE));
    uptr f = spin_lock_irqsave(&pmm_lock);
    u64 i = pa >> PAGE_SHIFT;
    if (i >= npages || !bitmap_test(bitmap, i))
        panic("pmm: double free or bad page %llx\n", pa);
    bitmap_clear(bitmap, i);
    if (i < scan_hint) scan_hint = i;
    atomic_inc64(&free_pages_cnt);
    spin_unlock_irqrestore(&pmm_lock, f);
}

u64 pmm_total_bytes(void)  { return total_usable; }
u64 pmm_free_bytes(void)   { return atomic_load64(&free_pages_cnt) << PAGE_SHIFT; }
u64 pmm_memtop(void)       { return memtop_bytes; }

/* ------------------------------------------------- 连续多页分配
 * 内核栈/页表缓冲/引用计数表需要物理连续页（HHDM 下虚拟连续 ≡ 物理连续）。
 * 从 scan_hint 顺序找一段连续空闲页；失败则从头再找一次。 */
paddr_t pmm_alloc_pages(u32 n)
{
    if (!n) return 0;
    uptr f = spin_lock_irqsave(&pmm_lock);
    for (int pass = 0; pass < 2; pass++) {
        u64 run = 0, start = 0;
        for (u64 i = (pass == 0 ? scan_hint : 0); i + n <= npages; i++) {
            if (!bitmap_test(bitmap, i)) {
                if (run == 0) start = i;
                if (++run == n) {
                    for (u64 j = start; j < start + n; j++) bitmap_set(bitmap, j);
                    scan_hint = start + n;
                    atomic_fetch_sub64(&free_pages_cnt, n);
                    spin_unlock_irqrestore(&pmm_lock, f);
                    return start << PAGE_SHIFT;
                }
            } else {
                run = 0;
            }
        }
    }
    spin_unlock_irqrestore(&pmm_lock, f);
    return 0;
}

void pmm_free_pages(paddr_t pa, u32 n)
{
    for (u32 i = 0; i < n; i++)
        pmm_free_page(pa + (u64)i * PAGE_SIZE);
}

/* ------------------------------------------------------------ 页引用计数
 *
 * refcnt == NULL 表示"引用计数表还没建好"。此时：
 *   - pmm_ref_page 什么也不做
 *   - pmm_unref_page 一律返回 1（"可释放"），与"该页从未被共享"同义
 * 这正是旧实现里 `i >= refcnt_entries → return 1` 的语义。
 * 因为 pmm_init_refcnt() 在 vmm_init() 之后、任何共享路径之前就执行完，
 * 这个窗口实际不存在；保留这段语义只是为了让"没初始化"不至于变成
 * 随机解引用（崩溃点离根因太远）。
 */
void pmm_ref_page(paddr_t pa)
{
    if (!refcnt) return;
    u64 i = pa >> PAGE_SHIFT;
    if (i < refcnt_entries) atomic_inc32(&refcnt[i]);
}

/* 返回 true 表示引用归零，调用者应释放该页 */
int pmm_unref_page(paddr_t pa)
{
    if (!refcnt) return 1;
    u64 i = pa >> PAGE_SHIFT;
    if (i >= refcnt_entries) return 1;
    /* refcnt==0 表示该页从未被共享（独占映射），可直接释放 */
    if (atomic_load32(&refcnt[i]) == 0) return 1;
    /* ！判据是 "递减**之前**的值 == 1"，不是 "返回值 == 0"。
     *
     * atomic_dec32() 直接包的是 __atomic_fetch_sub，返回**旧值**。
     * 这里原来写的是 `return atomic_dec32(&refcnt[i]) == 0;` ——
     * 那个条件**永远不成立**：返回值 0 的情形（旧值为 0）已经被上面那句
     * 早退掉了。后果是"引用降到 0"这件事永远不会被报告，
     * 于是每张被 COW 共享过的页，连最后一个持有者也不会释放它：
     * 不崩溃、不报错、没有任何日志，只是内存一页一页地漏掉。
     * 宿主侧布局测试（tests/host/run_pmm_layout.py）里
     * "共享两次 → unref 两次必须归零" 这条断言把它抓了出来。 */
    return atomic_dec32(&refcnt[i]) == 1;
}

u32 pmm_page_refs(paddr_t pa)
{
    if (!refcnt) return 0;
    u64 i = pa >> PAGE_SHIFT;
    return i < refcnt_entries ? atomic_load32(&refcnt[i]) : 0;
}
