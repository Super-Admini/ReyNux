/*
 * ReyNux Kernel — PMM 大内存布局宿主侧验证
 *
 * 为什么需要这个文件：
 *   开发机是 4 核 15GB，开不出 256GB/100 核的虚拟机。而 kernel/pmm.c 的
 *   容量类缺陷（4GB 硬上限、引用计数表覆盖不到 4GB 以上、逐页原子计数
 *   在 6700 万页上要跑好几秒、位图放不进 bootloader 映射的低 1GB）
 *   **只有在几百 GB 量级才暴露**。所以这里把 pmm.c 原封不动编译到宿主上，
 *   喂它合成的内存图，直接量它的行为。
 *
 * 这个测试真正验证的东西：
 *   1. 位图大小与落点：始终 < 1GB（bootloader 只映射了低 1GB）
 *   2. 引用计数表覆盖全部页，且能在 vmm_init 之后正确分配
 *   3. 可用内存没有被"4GB 硬切"丢掉
 *   4. 引用计数语义：共享两次 → 一次 unref 不归零、两次才归零
 *   5. 4GB 以上的页同样被引用计数覆盖（旧实现的静默失效点）
 *   6. 边界：越界页号、超出 HHDM 上限时的夹取与告警
 *
 * 它**不能**验证的：真实 MMIO 映射、TLB、多核并发（宿主仿真单线程）。
 * 那部分靠 VMware 实测（tools/vmtest.py）。
 *
 * 用法：python tests/host/run_pmm_layout.py
 */
#include "reynux/kernel.h"
#include <stdarg.h>

/* ============================================================ 宿主仿真层 */
/*
 * 物理地址 → 宿主指针。
 *
 * 内核里 PHYS_TO_VIRT 是 HHDM 加法；宿主上没有 512GB 可以真的映射，
 * 所以这里预留一整块 1GB 线性 arena，arena + phys 就是宿主指针。
 *
 * 为什么是「整块提交」而不是按 2MB 惰性提交：
 *   第一版按 2MB 块惰性提交（第一次看到某个物理地址时，只提交它所在的那一块）。
 *   结果 pmm.c 里这种访问就把它打穿了：
 *       memset(refcnt, 0, bytes);      // bytes 可能是 3MB / 256MB
 *   地址翻译只发生一次（拿到基址 `refcnt`），紧接着一口气写穿好几个 2MB 块 ——
 *   后面那些块没被提交，在宿主上是 PAGE_NOACCESS，于是**测试进程自己**
 *   访问违例（0xC0000005）。512MB 场景碰巧通过（refcnt 只有 512KB，落在同一个
 *   2MB 块内），一换到 3GB 场景（refcnt 3MB）立刻崩。
 *
 *   教训不是"把块调大"，而是：**看门狗不能自己先崩**。
 *   仿真层只要会因为内核的合法访问而崩，它产出的就不是证据而是噪音 ——
 *   真正的失败（位图或计数表落到 1GB 以上）会被淹没在仿真器自己的访问违例里，
 *   完全无法归因（本次就是这样：日志停在 "[pmm] memtop=3072MB"，
 *   看起来像内核崩在 refcnt 分配上，实际是仿真器崩在 refcnt 清零上）。
 *   现在整块 arena 一次提交，仿真层唯一会失败的判断只剩一条明确的边界检查。
 *
 *   代价：Windows 上 MEM_COMMIT 1GB 只是记 1GB 提交量（commit charge），
 *   物理页仍按第一次触碰分配，256GB 场景实际驻留约 270MB。
 *
 * 为什么 arena 是 1GB：
 *   pmm.c 只会碰两个大区间 ——
 *     - 位图：紧贴低 1GB 顶端往下放，最大 16MB（512GB 内存时）
 *     - 引用计数表：从低地址起连续分配，最大 512MB（512GB 内存时）
 *   两者都**必须**落在 [0, 1GB) —— 这正是被测的不变量本身：bootloader 在引导期
 *   只把 HHDM 铺到低 1GB，位图放不进去就是 vmm_init 之前的 #PF。
 *   所以下面那条 `phys >= SIM_ARENA_SIZE` 检查不是仿真器的实现细节，
 *   而是测试的一部分：一旦越过 1GB，说明内核把元数据放到了它不能放的地方。
 */
#define SIM_ARENA_SIZE  (1ULL << 30)

static u8  *sim_arena;
static u64  sim_max_phys;                        /* 触及过的最高物理地址 */
static u64  sim_touch_count;                     /* 地址翻译次数 */
static int  sim_trace;                           /* SIM_TRACE=1 追踪每次翻译 */

#ifdef _WIN32
#include <windows.h>
static void sim_arena_alloc(void)
{
    sim_arena = (u8 *)VirtualAlloc(NULL, (SIZE_T)SIM_ARENA_SIZE,
                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!sim_arena) { fprintf(stderr, "sim: 预留 1GB 地址空间失败\n"); abort(); }
}
#else
#include <sys/mman.h>
static void sim_arena_alloc(void)
{
    sim_arena = (u8 *)mmap(NULL, SIM_ARENA_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sim_arena == MAP_FAILED) { fprintf(stderr, "sim: mmap 1GB 失败\n"); abort(); }
}
#endif

void *sim_phys_to_virt(u64 phys)
{
    if (phys >= SIM_ARENA_SIZE) {
        fprintf(stderr, "\nsim: 物理地址 %llx 越过仿真 arena 的 %lluMB 上限。\n"
                        "     这不是仿真器的限制，而是被测行为本身越界：\n"
                        "     位图/引用计数表被放到了低 1GB 之外，而 bootloader\n"
                        "     只映射了低 1GB —— vmm_init 之前必然 #PF。\n",
                (unsigned long long)phys,
                (unsigned long long)(SIM_ARENA_SIZE >> 20));
        abort();
    }
    if (sim_trace)
        fprintf(stderr, "  [sim] phys=%llx\n", (unsigned long long)phys);
    sim_touch_count++;
    if (phys > sim_max_phys) sim_max_phys = phys;
    return sim_arena + phys;
}

static void sim_reset(void)
{
    if (!sim_arena) sim_arena_alloc();
    sim_max_phys = 0;
    sim_touch_count = 0;
}

/* ======================================================== 合成内存图 */

#define SIM_MM_MAX 24
static bi_memmap_entry mm[SIM_MM_MAX];
static bootinfo *bi;

/*
 * 构造一张"像真的"E820/UEFI 内存图：
 *   0x000000000 - 0x000009FC00   可用
 *   0x000009FC00- 0x0000100000   保留（EBDA + 低 1MB 尾部）
 *   0x000100000 - 0x000C000000   可用（1MB..3GB）
 *   0x000C000000- 0x00100000000   保留（PCI/MMIO 空洞：x86 传统的 3GB-4GB 洞）
 *   0x00100000000- memtop        可用（4GB 以上整块）
 *   memtop        - memtop+64MB   保留（ACPI NVS 之类）
 * 这张图里埋了两个"陷阱"，正是内核必须处理好的：
 *   - 低 1MB 尾部与 3-4GB 的洞不能当成可用内存；
 *   - 可用区在 4GB 处断开 → 任何"按 4GB 硬切"的实现都会丢掉上面全部内存。
 */
static u32 build_memmap(u64 memtop)
{
    u32 n = 0;
    const u64 LOW_HOLE_END  = 0x100000ULL;      /* 低 1MB：EBDA/BIOS */
    const u64 PCI_HOLE_BASE = 0xC0000000ULL;    /* 3GB：传统 PCI/MMIO 洞 */
    const u64 PCI_HOLE_END  = 0x100000000ULL;   /* 4GB */

    mm[n].base = 0;                     mm[n].len = 0x9FC00;  mm[n].type = BIMEM_USABLE;   n++;
    mm[n].base = 0x9FC00;               mm[n].len = 0x60400;  mm[n].type = BIMEM_RESERVED; n++;

    /* 低段可用区：1MB 一直到 min(memtop, 3GB)。
     * **上界必须跟着 memtop 走** —— 写死就是"图里根本没有那么多内存"，
     * 于是 memtop 会被算成一个与我们想测的容量无关的值，
     * 整个场景就失去意义（本文件第一版就踩了这个）。 */
    u64 low_end = (memtop < PCI_HOLE_BASE) ? memtop : PCI_HOLE_BASE;
    if (low_end > LOW_HOLE_END) {
        mm[n].base = LOW_HOLE_END;
        mm[n].len  = low_end - LOW_HOLE_END;
        mm[n].type = BIMEM_USABLE;
        n++;
    }

    if (memtop > PCI_HOLE_END) {
        mm[n].base = PCI_HOLE_BASE;
        mm[n].len  = PCI_HOLE_END - PCI_HOLE_BASE;
        mm[n].type = BIMEM_RESERVED;
        n++;

        /* 4GB 以上整块可用：这一块是"4GB 硬上限"会整块丢掉的部分 */
        mm[n].base = PCI_HOLE_END;
        mm[n].len  = memtop - PCI_HOLE_END;
        mm[n].type = BIMEM_USABLE;
        n++;
    }

    mm[n].base = memtop;                mm[n].len = 0x4000000; mm[n].type = BIMEM_ACPI_NVS; n++;
    return n;
}

static void setup(u64 memtop)
{
    sim_reset();
    memset(mm, 0, sizeof(mm));
    u32 n = build_memmap(memtop);

    bi = (bootinfo *)calloc(1, sizeof(bootinfo) + SIM_MM_MAX * sizeof(bi_memmap_entry));
    bi->magic = 0x5245594E49584230ULL;
    bi->version = 1;
    bi->flags = 1;
    bi->kernel_phys_base = 0x100000;
    bi->kernel_size = 0x40000;        /* 256KB */
    bi->initrd_phys = 0x800000;
    bi->initrd_size = 0x10000;
    bi->memmap_count = n;
    memcpy(bi->memmap, mm, n * sizeof(bi_memmap_entry));
}

/* ============================================================ 断言 */

static int g_fail;
/* CHECKF：成功也打印，让"验过什么"留在日志里（一次跑完 6 个场景，
 * 只有失败才有输出的测试是没法审计的）。 */
#define CHECKF(cond, fmt, ...) do { \
    if (!(cond)) { printf("    [FAIL] " fmt "\n", ##__VA_ARGS__); g_fail++; } \
    else         { printf("    [ok]   " fmt "\n", ##__VA_ARGS__); } \
} while (0)

/*
 * 对齐原语自检 —— 放在所有场景之前。
 *
 * 为什么值得单列一条：ALIGN_UP/ALIGN_DOWN 曾经写成 `& ~((a) - 1)`，
 * 取反以 a 的原生宽度发生。`ALIGN_UP(x, PAGE_SIZE)` 展开成 `4096UL`，
 * 在 LLP64（Windows x64）上 unsigned long 只有 32 位，掩码高位被抹掉，
 * 于是 4GB 以上的地址"对齐"到 0。这个缺陷在宿主上表现为
 * "64GB 机器只认出 3GB 可用"，看起来完全像 PMM 的锅 ——
 * 真正的原因在 types.h。修了以后要有**直接**的回归保护，
 * 不能只靠"大内存场景碰巧会间接失败"。
 *
 * 这条断言只在宿主侧有意义（内核侧 long 是 64 位），但它保护的
 * 是那份头文件的语义，所以放在这里正合适。
 */
static void check_primitives(void)
{
    printf("\n=== 对齐原语自检（LLP64 陷阱）===\n");
    g_fail = 0;

    /* 必须跨 4GB：这是 LLP64 下唯一会暴露的区间 */
    CHECKF(ALIGN_UP(0x100000000ULL, PAGE_SIZE) == 0x100000000ULL,
           "ALIGN_UP(4GB, PAGE_SIZE) 保持 4GB（不是 0）");
    CHECKF(ALIGN_DOWN(0x100000000ULL, PAGE_SIZE) == 0x100000000ULL,
           "ALIGN_DOWN(4GB, PAGE_SIZE) 保持 4GB（不是 0）");
    CHECKF(ALIGN_UP(0x100000001ULL, PAGE_SIZE) == 0x100001000ULL,
           "ALIGN_UP(4GB+1, PAGE_SIZE) = 4GB+4KB");
    CHECKF(ALIGN_DOWN(0x100000FFFULL, PAGE_SIZE) == 0x100000000ULL,
           "ALIGN_DOWN(4GB+4KB-1, PAGE_SIZE) = 4GB");
    /* 256GB 级：位图终点、引用计数表大小时都会算到这些量级 */
    CHECKF(ALIGN_UP(0x4000000000ULL, PAGE_SIZE) == 0x4000000000ULL,
           "ALIGN_UP(256GB, PAGE_SIZE) 保持 256GB");
    CHECKF(IS_ALIGNED(0x4000000000ULL, PAGE_SIZE),
           "IS_ALIGNED(256GB, PAGE_SIZE) 为真");
    CHECKF(!IS_ALIGNED(0x400000001ULL, PAGE_SIZE),
           "IS_ALIGNED(256GB+1, PAGE_SIZE) 为假");
    /* PAGE_MASK 同一个写法、同一个坑：帧基址必须保住高位 */
    CHECKF((0x100000123ULL & PAGE_MASK) == 0x100000000ULL,
           "0x100000123 & PAGE_MASK = 4GB（帧基址没被抹成 0）");
    CHECKF((0x100000123ULL & PAGE_OFF_MASK) == 0x123ULL,
           "0x100000123 & PAGE_OFF_MASK = 0x123（页内偏移）");
    if (g_fail) {
        printf("  >>> 对齐原语有 %d 项失败 —— "
               "先看 include/reynux/types.h 的掩码宽度，"
               "不要把症状当成 PMM 的 bug 去查\n", g_fail);
        exit(1);
    }
}

/* ============================================================ 场景 */

static u64 usable_bytes_in_map(u64 clamped)
{
    u64 t = 0;
    for (u32 i = 0; i < bi->memmap_count; i++) {
        if (bi->memmap[i].type != BIMEM_USABLE) continue;
        u64 s = bi->memmap[i].base;
        u64 e = bi->memmap[i].base + bi->memmap[i].len;
        if (s > clamped) continue;
        if (e > clamped) e = clamped;
        t += e - s;
    }
    return t;
}

static void scenario(const char *name, u64 installed, u64 expect_memtop)
{
    printf("\n=== %s（安装 %lluMB → 期望有效 memtop %lluMB）===\n", name,
           (unsigned long long)(installed >> 20),
           (unsigned long long)(expect_memtop >> 20));
    setup(installed);
    g_fail = 0;

    if (sim_trace) {
        printf("    [map] memmap_count=%u\n", bi->memmap_count);
        for (u32 i = 0; i < bi->memmap_count; i++)
            printf("    [map]   [%u] base=%#llx len=%#llx type=%u\n", i,
                   (unsigned long long)bi->memmap[i].base,
                   (unsigned long long)bi->memmap[i].len,
                   bi->memmap[i].type);
    }

    pmm_init(bi);
    pmm_init_refcnt();

    u64 clamped = expect_memtop;

    CHECKF(pmm_memtop() == clamped,
           "memtop 生效值 = %lluMB（期望 %lluMB）",
           (unsigned long long)(pmm_memtop() >> 20),
           (unsigned long long)(clamped >> 20));

    u64 total = pmm_total_bytes();
    u64 freeb = pmm_free_bytes();
    CHECKF(freeb > 0 && freeb <= total,
           "空闲 %lluMB ≤ 可用 %lluMB",
           (unsigned long long)(freeb >> 20),
           (unsigned long long)(total >> 20));

    /* 关键回归项：4GB 以上的内存必须真的认出来。
     * 旧实现 `if (memtop > 4GB) memtop = 4GB;` 在这里会丢掉
     * 256GB-4GB ≈ 252GB 内存，而日志上看不出任何异常。
     *
     * 但"可用内存"和"空闲内存"之间**本来就**有元数据开销，必须把它扣掉，
     * 否则大内存场景会误报（本文件第一版就是这么误报的）：
     *     - 引用计数表 = 4 字节/页 = 内存总量的 1/1024（512GB → 512MB！）
     *     - 位图       = 1 位/页   = 内存总量的 1/32768
     *     - 低 1MB + 内核 + initrd + 对齐余量
     * 三者相加就是允许的差额。旧版写死 16MB，在 64GB 以上必然失败。 */
    u64 expect_usable = usable_bytes_in_map(clamped);
    u64 meta_allow = (clamped >> 10)      /* 引用计数表 */
                   + (clamped >> 15)      /* 位图 */
                   + (8ULL << 20);        /* 低 1MB + 内核 + initrd + 余量 */
    u64 lost = expect_usable > freeb ? expect_usable - freeb : 0;
    CHECKF(lost < meta_allow,
           "可用内存损失 %lluMB < 允许的元数据开销 %lluMB"
           "（不含 4GB 硬切导致的整块丢失）",
           (unsigned long long)(lost >> 20),
           (unsigned long long)(meta_allow >> 20));

    /* ---- 分配/释放 ---- */
    paddr_t p_lo = pmm_alloc_page();
    CHECKF(p_lo != 0 && p_lo < (1ULL << 30), "低段单页分配 %p", (void *)p_lo);
    if (p_lo) pmm_free_page(p_lo);

    u64 free_before = pmm_free_bytes();
    paddr_t run = pmm_alloc_pages(512);
    CHECKF(run != 0, "连续 512 页分配 %p（引用计数表就是这么要的）", (void *)run);
    if (run) {
        u64 free_after_alloc = pmm_free_bytes();
        CHECKF(free_before - free_after_alloc == 512ULL * PAGE_SIZE,
               "连续分配扣减页数正确（%llu 页）",
               (unsigned long long)((free_before - free_after_alloc) >> PAGE_SHIFT));
        pmm_free_pages(run, 512);
        CHECKF(pmm_free_bytes() == free_before, "连续释放后空闲页数复原");
    }

    /* ---- 引用计数语义 ---- */
    paddr_t t = pmm_alloc_page();
    CHECKF(t != 0, "取一张页做引用计数测试 %p", (void *)t);
    if (t) {
        CHECKF(pmm_page_refs(t) == 0, "新页引用计数 = 0（独占映射）");
        pmm_ref_page(t);
        pmm_ref_page(t);
        CHECKF(pmm_page_refs(t) == 2, "共享两次后 = 2");
        CHECKF(pmm_unref_page(t) == 0, "第一次 unref 不归零（仍被映射）");
        CHECKF(pmm_unref_page(t) == 1, "第二次 unref 归零（可以释放）");
        pmm_free_page(t);
    }

    /* ---- 越界页号：安全返回，不能越界访问 refcnt 数组 ---- */
    paddr_t past_end = clamped + (64ULL << 20);
    CHECKF(pmm_unref_page(past_end) == 1, "越界页 unref 安全返回 1");
    CHECKF(pmm_page_refs(past_end) == 0, "越界页 refs 安全返回 0");

    /* ---- 4GB 以上的页必须被引用计数覆盖 ----
     * 旧实现 PMM_REF_TABLE_MAX = 1M 页 = 4GB，4GB 以上的页 unref 直接
     * 返回"可释放" —— fork 出来的父子进程会双双释放同一张页，
     * 是静默的数据破坏。 */
    if (clamped > (8ULL << 30)) {
        paddr_t above4g = 6ULL << 30;
        pmm_ref_page(above4g);
        CHECKF(pmm_page_refs(above4g) == 1, "4GB 以上的页被引用计数覆盖（6GB 处）");
        pmm_unref_page(above4g);
        CHECKF(pmm_page_refs(above4g) == 0, "6GB 处 unref 归零");
    }

    /* 元数据落点的"高水位"：位图与计数表都必须在这一行以下（< 1GB）。
     * 它比"宿主占用多少内存"更有信息量 —— 后者依赖仿真器自己的提交策略，
     * 而这里量的是内核真实碰过的物理地址上界。 */
    CHECKF(sim_max_phys < (1ULL << 30),
           "元数据最高触及物理地址 %#llx < 1GB（地址翻译 %llu 次）",
           (unsigned long long)sim_max_phys,
           (unsigned long long)sim_touch_count);
    if (g_fail) printf("  >>> 本场景 %d 项失败\n", g_fail);
    free(bi);
    bi = NULL;
}

/*
 * 场景表 + **一个场景一个进程**。
 *
 * 为什么必须分进程：pmm.c 里的 `scan_hint` 是**进程级静态变量**，
 * 分配器靠它保持局部性、不回头重扫已经用满的低地址。六个场景跑在同一个
 * 进程里，上一个场景把 scan_hint 推到高位之后，下一个场景虽然重新
 * pmm_init 建了全新位图，游标却还停在那里 ——
 * 于是 640GB 场景的引用计数表（512MB 连续）没有落在低地址，而是被放到了
 * 位图之后 1GB 处（0x40000000）。真实启动时 scan_hint 从 0 开始，
 * 这件事不会发生；这不是内核缺陷，是测试自己污染了自己。
 *
 * 分进程同时解决第二个问题：**隔离崩溃**。原来六个场景共用一个进程，
 * 任何一个崩掉（如本文件第一版的仿真器访问违例），后面的场景全部不执行、
 * 日志也只停在崩溃点 —— 一次失败抹掉五份证据。现在每场景独立退出，
 * 谁崩谁负责，其余场景照常给出结论。
 */
typedef struct {
    const char *name;
    u64 installed;                   /* 喂给合成内存图的"已安装容量" */
    u64 expect_memtop;               /* 期望 pmm_memtop() 返回的**有效** memtop */
} scenario_desc;

/*
 * 注意 second 列与第三列**故意不同**：
 * 合成内存图在超过 4GB 时会保留 x86 传统的 3GB-4GB PCI/MMIO 空洞，
 * 所以"插了 4GB"的机器可用顶端只到 3GB —— 这与真机一致。
 * 期望值必须显式写出来，不能拿"输入容量"冒充：第一版就是这么写的，
 * 于是 4GB 场景报 "memtop 实为 3072MB（期望 4096MB）" 这条假失败。
 */
static const scenario_desc SCENARIOS[] = {
    { "512MB：小内存回归",                     512ULL << 20,   512ULL << 20 },
    { "4GB：3-4GB PCI 空洞 / 旧 4GB 上限边界", 4096ULL << 20,  3072ULL << 20 },
    { "64GB",                                  64ULL << 30,    64ULL << 30 },
    { "256GB：目标配置",                      256ULL << 30,   256ULL << 30 },
    { "512GB：HHDM/PDPT 上限",                512ULL << 30,   512ULL << 30 },
    { "640GB：超出上限，应夹取并告警",        640ULL << 30,   512ULL << 30 },
};
#define NSCEN ((int)(sizeof(SCENARIOS) / sizeof(SCENARIOS[0])))

int main(int argc, char **argv)
{
    /* 关掉 stdout 缓冲：崩溃时缓冲区里的 [ok]/[FAIL] 会整段丢掉，
     * 只看得到"最后一条已刷出的日志 + 一个退出码"，等于自断现场。 */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    sim_trace = getenv("SIM_TRACE") != NULL;

    /* 带参数 = 只跑第 N 个场景（run_pmm_layout.py 就是这么调的）；
     * "prims" = 只跑对齐原语自检。
     * 不带参数 = 在本进程里先自检原语、再顺序跑完全部（人工调试用；
     * 注意上述 scan_hint 跨场景污染，容量类结论以分进程运行为准）。 */
    int only = -1;
    if (argc > 1) {
        if (strcmp(argv[1], "prims") == 0) {
            check_primitives();
            printf("\n全部通过\n");
            return 0;
        }
        only = atoi(argv[1]);
        if (only < 0 || only >= NSCEN) {
            fprintf(stderr, "用法：%s [场景编号 0..%d | prims]\n",
                    argv[0], NSCEN - 1);
            return 2;
        }
    } else {
        printf("ReyNux PMM 布局宿主侧验证\n");
        printf("（下面 [pmm]/[vmm] 开头的行是 pmm.c 自己打印的；"
               "run_pmm_layout.py 会解析它们核对位图落点与容量）\n");
        check_primitives();
    }

    for (int i = 0; i < NSCEN; i++) {
        if (only >= 0 && i != only) continue;
        scenario(SCENARIOS[i].name, SCENARIOS[i].installed,
                 SCENARIOS[i].expect_memtop);
    }

    printf("\n%s\n", g_fail ? "*** 有失败项 ***" : "全部通过");
    return g_fail ? 1 : 0;
}
