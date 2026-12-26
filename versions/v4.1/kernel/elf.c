/*
 * ReyNux Kernel — ELF64 加载器（exec 用）
 */
#include "reynux/kernel.h"

#define EI_MAG0   0
#define EI_MAG1   1
#define EI_MAG2   2
#define EI_MAG3   3
#define EI_CLASS  4
#define EI_DATA   5
#define PT_LOAD   1
#define PTinterp  3

typedef struct PACKED elf64_ehdr {
    u8  ident[16];
    u16 type;
    u16 machine;
    u32 version;
    u64 entry;
    u64 phoff;
    u64 shoff;
    u32 flags;
    u16 ehsize;
    u16 phentsize;
    u16 phnum;
    u16 shentsize;
    u16 shnum;
    u16 shstrndx;
} elf64_ehdr;

typedef struct PACKED elf64_phdr {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} elf64_phdr;

int elf_load(process *p, const void *image, u64 size, u64 *entry, u64 *phdr_vaddr)
{
    if (size < sizeof(elf64_ehdr)) return -1;
    const elf64_ehdr *eh = image;
    /* 程序头表是文件里的 u64 偏移 + u16 数量，必须整表落在映像内；
     * 否则 ph[i] 越界读（phnum=65535 时最多 3.6MB）。 */
    if (!eh->phnum || eh->phentsize != sizeof(elf64_phdr)) return -1;
    if (eh->phoff > size ||
        (u64)eh->phnum > (size - eh->phoff) / sizeof(elf64_phdr)) return -1;
    if (eh->ident[EI_MAG0] != 0x7F || eh->ident[EI_MAG1] != 'E' ||
        eh->ident[EI_MAG2] != 'L' || eh->ident[EI_MAG3] != 'F')
        return -1;
    if (eh->ident[EI_CLASS] != 2) return -1;       /* 64-bit */
    if (eh->machine != 0x3E) return -1;            /* x86_64 */

    /* 批11 隔离：入口必须在用户区。PT_LOAD 段由 vm_map(VM_FIXED) 钳制在
     * 用户区（段指到内核会被拒），但 entry 字段此前不校验 —— 一个 entry
     * 指向内核的 ELF 会让用户线程从 CPL3 执行内核页（SMEP 是兜底，
     * 这里从源头拒掉，语义也更诚实：装载失败而不是装载后崩）。 */
    if (eh->entry < REYNUX_USER_BASE || eh->entry >= REYNUX_USER_STACK_TOP)
        return -1;

    *entry = eh->entry;
    const elf64_phdr *ph = (const elf64_phdr *)((const u8 *)image + eh->phoff);

    /* ------------------------------------------------------------------
     * 第一遍：求出整张映像的页对齐区间 [lo, hi)。
     *
     * 为什么不是每个 PT_LOAD 建一个 vm_region：链接器经常把只读数据
     * 紧接着 .text 放在**同一页**里。本机 init 就是这个情况 ——
     * PI0 vaddr 0x400000 (filesz 4420)、PH1 vaddr 0x401144，两者都落在
     * 0x401000 这一页。而 vm_map() 是按页判断区间重叠的，第二个 segment
     * 一定会撞上第一个的 [0x400000,0x402000) 被判冲突返回 NULL，于是
     * exec 失败。按段映射要处理"同页多段"，代价远大于收益。
     *
     * v0.1 取最稳的做法：整张映像合成一个读/写/可执行区间，一次
     * vm_map()。代价是丢掉 W^X —— 目前用户态只有 init，正确性优先。
     * 副作用：段内 memsz > filesz 的尾部（.bss）也天然被覆盖，因为
     * vmo_fault_page() 走 pmm_alloc_zeroed()，页本来就是干净的。
     * ------------------------------------------------------------------ */
    u64 lo = ~0ULL, hi = 0;
    for (u16 i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD || ph[i].memsz == 0) continue;
        /* vaddr+memsz 回绕会让 hi 变小、vmo_create(hi-lo) 收到荒唐尺寸；
         * 顺带把段钉在用户区（本来 vm_map(VM_FIXED) 也会拒）。 */
        u64 vend = ph[i].vaddr + ph[i].memsz;
        if (vend < ph[i].vaddr || vend > REYNUX_USER_STACK_TOP) return -1;
        lo = MIN(lo, ALIGN_DOWN(ph[i].vaddr, PAGE_SIZE));
        hi = MAX(hi, ALIGN_UP(vend, PAGE_SIZE));
    }
    if (lo >= hi) return -1;

    vmo *v = vmo_create(hi - lo);
    if (!v) return -1;

    /* 第二遍：按段把文件内容铺进去。
     * 目标页 = (vaddr + o) 所在页，页内偏移 = (vaddr + o) % PAGE_SIZE，
     * 源 = image + offset + o。同一页被多个段写到时，各段算出的
     * 文件偏移是一致的（ELF 要求 p_offset ≡ p_vaddr (mod PAGE_SIZE)）。
     *
     * ------------------------------------------------------------------
     * 这里有一个曾经真实存在、且只在特定 ELF 上暴露的越界写：
     *
     *     memcpy(dst + (va & PAGE_OFF_MASK), src, MIN(PAGE_SIZE, filesz - o))
     *
     * 步长是 PAGE_SIZE，但**拷贝长度没有按"本页还剩多少"夹一下**。
     * 只要某个 PT_LOAD 的 p_vaddr 不是页对齐（链接器经常这样：把
     * .rodata 紧接在 .text 之后另起一段，vaddr = 0x405ea0），
     * 第一次迭代就会从页内偏移 0xea0 处写满 0x1000 字节 ——
     * 越过本页帧尾 0xea0 字节，把**物理上紧邻的下一页**写坏。
     * 那一页可能是别的进程的数据、也可能是内核堆的对象。
     *
     * 为什么以前没出事：旧 init 的第二个段是 vaddr=0x401241 filesz=0x31b，
     * 0x241 + 0x31b = 0x55c < 0x1000，正好没越界。换一个稍大的程序
     * （ReyaiOS 的 init 就是）立刻踩中，症状是"内核正常启动、init 被拉起来、
     * 然后整台机器一声不吭" —— 因为 init 的代码段把相邻帧改坏了。
     *
     * 修法：按"本页剩余空间"切块，块用完了继续下一页，源/目标同步推进。
     * ------------------------------------------------------------------ */
    for (u16 i = 0; i < eh->phnum; i++) {
        if (ph[i].type != PT_LOAD || ph[i].filesz == 0) continue;
        u64 off = ph[i].offset, filesz = ph[i].filesz;
        /* 用减法判越界，且 ELF 规定 filesz <= memsz（否则会按超长
         * 长度把文件内容写到 VMO 之外的页）。 */
        if (off > size || filesz > size - off ||
            filesz > ph[i].memsz) { vmo_unref(v); return -1; }

        for (u64 o = 0; o < filesz; ) {
            u64 va = ph[i].vaddr + o;
            u64 inpage = va & PAGE_OFF_MASK;
            u64 chunk = MIN(PAGE_SIZE - inpage, filesz - o);
            paddr_t pg = vmo_fault_page(v, va - lo);
            if (!pg) { vmo_unref(v); return -1; }
            /* 注意用 PAGE_OFF_MASK（页内偏移），不是 PAGE_MASK（帧基址）。
             * 写成 PAGE_MASK 会让每页都偏出 4MB —— 见 types.h 里的说明。 */
            memcpy(PHYS_TO_VIRT(pg) + inpage,
                   (const u8 *)image + off + o, chunk);
            o += chunk;
        }
    }

    /* 段必须落在链接器指定的 vaddr，因此用 VM_FIXED */
    if (!vm_map(p->space, lo, hi - lo,
                VM_PROT_R | VM_PROT_W | VM_PROT_X, VM_FIXED, v, 0)) {
        vmo_unref(v);
        return -1;
    }
    vmo_unref(v);   /* vm_map 已引用 */

    /* 自检：确认装载后第一页真的可读、并且内容对得上。
     * 用户态第一条指令就在 entry 处，装错了会让故障现场完全对不上源码
     * （本机曾出现"第一条指令就 #PF 写 0x202"这种没法解释的现象，靠这行
     * 才定位到是装载问题还是别的问题）。 */
    {
        paddr_t p0 = vmo_fault_page(v, (eh->entry - lo) & ~(u64)(PAGE_OFF_MASK));
        if (!p0) {
            /* 曾经这里直接 PHYS_TO_VIRT(0) 打字节，结果是一张"像零页"的
             * 物理 0 号页数据，把失败伪装成成功。失败必须自己说出来。 */
            klog(7,"[elf] lo=%p hi=%p entry=%p code=<vmo_fault_page failed>\n",
                    (void *)lo, (void *)hi, (void *)eh->entry);
            return -1;
        }
#ifdef REYNUX_DEBUG
        u8 *b = (u8 *)PHYS_TO_VIRT(p0);
        klog(7,"[elf] lo=%p hi=%p entry=%p pg=%p code=%02x %02x %02x %02x %02x %02x\n",
                (void *)lo, (void *)hi, (void *)eh->entry, (void *)p0,
                b[0], b[1], b[2], b[3], b[4], b[5]);
#else
        /* 发布构建只留一行概况。原来无条件打的 raw hex 读起来像崩溃转储
         * （启动日志里莫名一行 "code=55 48 89 e5 ..."），但它确实救过一次
         * 命，所以不删——挪到 -DREYNUX_DEBUG 下打全文。 */
        klog(7,"[elf] loaded %p..%p entry=%p pg=%p\n",
                (void *)lo, (void *)hi, (void *)eh->entry, (void *)p0);
#endif
    }
    (void)phdr_vaddr;
    return 0;
}
