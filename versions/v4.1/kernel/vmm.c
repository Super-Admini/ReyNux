/*
 * ReyNux Kernel — 虚拟内存管理（VMM）
 *
 * 布局：
 *   [0x0000000000400000 ..)      用户区（4KB 页，COW/懒分配）
 *   0xFFFF800000000000 + p        HHDM：全物理内存直接映射（2MB 大页）
 *   0xFFFFFFFF80100000            内核映像（stage2/loader 建立）
 *
 * 每个地址空间持有自己的 PML4 低半区；高半区（PML4[256..511]）共享
 * 内核模板——切换地址空间只影响用户区。
 */
#include "reynux/kernel.h"

/* stage2/loader 建立的初始页表（物理 0x90000） */
#define INIT_PML4_PHYS 0x90000UL

static paddr_t kernel_pml4;
static spinlock vm_lock = SPINLOCK_INIT("vmm");

static u64 *pml4_of(vm_space *sp)
{
    return (u64 *)PHYS_TO_VIRT(sp ? sp->pml4 : kernel_pml4);
}

/* 页表遍历（内部实现，见下方 walk()） */
static u64 *walk(u64 *pml4, u64 vaddr, int create, u64 flags);

/* 遍历/创建页表层级，返回 PTE 虚拟地址（4KB 粒度） */
u64 *vmm_walk(u64 *pml4, u64 vaddr, int create)
{
    return walk(pml4, vaddr, create, PTE_PRESENT | PTE_WRITABLE | PTE_USER);
}

static u64 *walk(u64 *pml4, u64 vaddr, int create, u64 flags)
{
    u64 *table = pml4;
    for (int level = 4; level > 1; level--) {
        u64 idx = (vaddr >> (12 + 9 * (level - 1))) & 0x1FF;
        u64 e = table[idx];
        if (!(e & PTE_PRESENT)) {
            if (!create) return NULL;
            paddr_t np = pmm_alloc_zeroed();
            if (!np) return NULL;
            e = np | flags | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
            table[idx] = e;
        }
        /* 该层是 1GB/2MB 大页：物理地址字段是大页基址，不是下级页表指针。
         * 继续按页表下钻会把大页基址当页表用，破坏映射（而且 PML4 共享，
         * 一坏就是全系统）。想映射大页覆盖区内的地址必须先拆分大页，
         * 这里直接失败，让调用方显式处理。 */
        if (e & PTE_HUGE) return NULL;
        table = (u64 *)PHYS_TO_VIRT(e & PTE_ADDR_MASK);
    }
    return &table[(vaddr >> 12) & 0x1FF];
}

/* ------------------------------------------------------------- 初始化 */
void vmm_init(void)
{
    /*
     * 先打开 EFER.NXE，再碰任何页表。
     *
     * 顺序是被一个真实故障逼出来的：vmm_map_mmio() 给设备页置 PTE_NOEXEC
     * （bit 63），而 NXE=0 时 **bit 63 是保留位**，一旦 CPU 访问那张页就是
     * #PF err=0b1011（P|W|RSVD）。本内核原本只在 interrupts_init_ap() 里
     * 经 setup_syscall_msrs() 打开 NXE —— 那是**在内核启动的中段**。于是
     * 任何"在 interrupts_init 之前调用 vmm_map_mmio"的路径都会当场三重故障：
     * 此时 IDT 还没装，异常直接复位，日志只表现为"打印到某一行就重启"。
     * 首个撞上这条的是帧缓冲控制台（kmain 在 vmm_init 之后立刻 fb_init，
     * 因为登录界面不能画在没人看得见的 0xB8000 上）—— 显存映射成功、写第一个
     * 像素就复位，现象与"映射失败"一模一样，极易误判。
     *
     * EFER 是 per-CPU 的，这里只管 BSP；AP 由 interrupts_init_ap() 负责。
     * 重复置位是幂等的。
     */
    wrmsr(EFER_MSR, rdmsr(EFER_MSR) | EFER_NXE);

    kernel_pml4 = INIT_PML4_PHYS;
    u64 *kp = (u64 *)PHYS_TO_VIRT(kernel_pml4);

    /* 把 HHDM 扩展到全部物理内存（loader 只建了 1GB） */
    extern u64 pmm_memtop(void);
    u64 memtop = pmm_memtop();

    if (!(kp[256] & PTE_PRESENT))
        panic("vmm: no HHDM from bootloader\n");
    u64 *hhdm_pdpt = (u64 *)PHYS_TO_VIRT(kp[256] & PTE_ADDR_MASK);

    u64 covered = 1ULL << 30;   /* PDPT[0] 一个 1GB 大页已映射 */
    u32 pdpt_idx = 1;
    while (covered < memtop) {
        if (!(hhdm_pdpt[pdpt_idx] & PTE_PRESENT)) {
            /* **必须**从低 1GB 内取页：此刻 HHDM 还只覆盖低 1GB，
             * 拿到的 pd 紧接着就要用 PHYS_TO_VIRT(pd) 去写（第 78 行），
             * 落在 1GB 以上就是 #PF —— 而且是在页表构建途中炸，
             * 症状是"启动到 [vmm] 这行之前就没了"。
             * 用普通的 pmm_alloc_zeroed() 只是**碰巧**也行（scan_hint
             * 从低往高扫，低地址还没被占满），但那是运气不是保证。 */
            paddr_t pd = pmm_alloc_zeroed_below(1ULL << 30);
            if (!pd) panic("vmm: oom for hhdm pd below 1GB\n");
            u64 *pdv = (u64 *)PHYS_TO_VIRT(pd);
            for (u32 i = 0; i < 512; i++)
                pdv[i] = (covered + ((u64)i << 21)) | 0x83;
            hhdm_pdpt[pdpt_idx] = pd | 3;
        }
        covered += 1ULL << 30;
        pdpt_idx++;
        /* 一个 PDPT 只有 512 项 → HHDM 上限 512GB。pmm 也按 512GB 夹过
         * memtop（见 PMM_MAX_MEMTOP），所以这里正常不会触发；留着是为了
         * 万一有人放宽了 pmm 的夹取，不至于写出 PDPT 之外。 */
        if (pdpt_idx >= 512) {
            klog(7,"[vmm] warning: HHDM has hit the PDPT limit of 512GB; "
                    "more physical memory cannot be mapped directly\n");
            break;
        }
    }
    klog(7,"[vmm] HHDM covers %llu MB\n", MIN(covered, memtop) >> 20);
}

/* ------------------------------------------------------- MMIO 直映射 */
/*
 * walk_split —— 同 walk()，但遇到 1GB/2MB 大页时**先拆成小页**再继续下钻。
 *
 * 为什么需要它（8GB 虚拟机实测出来的，小内存机器上永远复现不了）：
 *   HHDM 是按大页铺的 —— PDPT[0] 一个 1GB 页，之后每个 PDPT 项挂一张 512 项
 *   全是 2MB 页的 PD（见 vmm_init 的循环）。于是：
 *     · memtop ≤ 2GB：LAPIC 的 0xFEE00000 在 HHDM 覆盖范围**之外**，
 *       vmm_map_mmio 从零建 4KB 页表，一切正常 —— 所以这个缺陷藏了很久。
 *     · memtop = 8GB（"支持 256GB"必然要走到这里）：HHDM 已用 2MB 大页罩住
 *       0xFEE00000，walk() 撞上 PTE_HUGE 只能返回 NULL，症状是启动日志走到
 *         [acpi] MADT: 8 CPUs, IOAPIC @ 0xfec00000
 *       然后 panic("lapic: cannot map LAPIC MMIO") —— **内存越大越起不来**。
 *   原 walk() 的注释就写着"想映射大页覆盖区内的地址必须先拆分大页"，这里
 *   把那个"先拆分"补上。
 *
 * 拆分语义：把大页条目替换成指向新建页表的条目，新表 512 项逐个复制原大页
 * 覆盖的子页，属性位从原条目继承（只剥掉 PTE_HUGE）。层数决定子页大小：
 *   · 拆 PDPT 的 1GB 页（level==3）：子项是 2MB 页，**必须保留** PTE_HUGE；
 *   · 拆 PD   的 2MB 页（level==2）：子项是 4KB 页，**绝不能**保留 PTE_HUGE —
 *     否则内核会把 4KB 页当 2MB 页解释，紧接着踩进相邻页表里。
 * 改完必须 invlpg：CPU 很可能已经把这条大页的 TLB 项缓存住了，
 * 不刷的话后面写 MMIO 还是会走旧的 WB 映射。
 */
static u64 *walk_split(u64 *pml4, u64 vaddr)
{
    u64 *table = pml4;
    for (int level = 4; level > 1; level--) {
        u64 idx = (vaddr >> (12 + 9 * (level - 1))) & 0x1FF;
        u64 e = table[idx];

        if (!(e & PTE_PRESENT)) {
            paddr_t np = pmm_alloc_zeroed();
            if (!np) return NULL;
            table[idx] = np | PTE_PRESENT | PTE_WRITABLE;
            e = table[idx];
        } else if (e & PTE_HUGE) {
            paddr_t np = pmm_alloc_zeroed();
            if (!np) return NULL;
            u64 *nt = (u64 *)PHYS_TO_VIRT(np);
            u64 base = e & PTE_ADDR_MASK;
            u64 sub  = 1ULL << (12 + 9 * (level - 2));   /* 1GB→2MB 或 2MB→4KB */
            u64 leaf = e & (PTE_PRESENT | PTE_WRITABLE | PTE_USER |
                            PTE_WRITE_THRU | PTE_NOCACHE | PTE_GLOBAL);
            for (u32 i = 0; i < 512; i++)
                nt[i] = (base + (u64)i * sub) | leaf |
                        ((level > 2) ? PTE_HUGE : 0);

            /* 父项：保留原条目对下级访问有意义的属性（P/W/U/PWT/PCD） */
            u64 parent = np | PTE_PRESENT | PTE_WRITABLE;
            if (e & PTE_USER)       parent |= PTE_USER;
            if (e & PTE_WRITE_THRU) parent |= PTE_WRITE_THRU;
            if (e & PTE_NOCACHE)    parent |= PTE_NOCACHE;
            table[idx] = parent;
            invlpg(vaddr);
            e = table[idx];
        }
        table = (u64 *)PHYS_TO_VIRT(e & PTE_ADDR_MASK);
    }
    return &table[(vaddr >> 12) & 0x1FF];
}

/*
 * HHDM 默认只覆盖 [0, memtop)。可 LAPIC(0xFEE00000)、IOAPIC(0xFEC00000)、
 * HPET 这类设备 MMIO 位于物理内存之上很远的地方，PDPT 里根本没有条目 ——
 * 第一次读写就是 #PF。早期引导阶段这种故障最难查：如果异常处理还没装好，
 * 现场只会表现为"日志停在这里然后什么都没了"。
 *
 * 这里按 4KB 粒度把 MMIO 物理区补进 HHDM。因为挂在 PML4[256]（高半区共享
 * 模板）下，所有地址空间都能看到，不需要为每个 vm_space 重复映射。
 *
 * 两个必须点：
 *   · 用 walk_split 而不是 walk —— memtop > 4GB 时这段地址已被 HHDM 的
 *     2MB 大页罩住，必须先拆分（见 walk_split 的说明）。
 *   · 必须置 PTE_NOCACHE。设备寄存器不能走 cache：读可能拿到旧值
 *     （LAPIC 的 ICR 状态、ESR 就是这样读的），写可能被合并/延迟。
 *     memtop ≤ 2GB 时这里新建的页表项一直缺这个属性，只是 VMware 对
 *     APIC 区域做了特殊处理才没暴露；真实硬件上这是会随机丢 IPI 的。
 */
int vmm_map_mmio(paddr_t phys, u64 size)
{
    u64 *pml4 = (u64 *)PHYS_TO_VIRT(kernel_pml4);
    u64 start = ALIGN_DOWN(phys, PAGE_SIZE);
    u64 end   = ALIGN_UP(phys + size, PAGE_SIZE);

    if (!end || start >= end) return -1;

    for (u64 p = start; p < end; p += PAGE_SIZE) {
        u64 va = REYNUX_HHDM_BASE + p;
        u64 *pte = walk_split(pml4, va);
        if (!pte) return -1;          /* 只可能是 OOM 建不出页表 */
        *pte = p | PTE_PRESENT | PTE_WRITABLE | PTE_NOEXEC | PTE_GLOBAL |
               PTE_NOCACHE;
        invlpg(va);
    }
    return 0;
}

/* 复制内核高半区模板到新 PML4 */
static void copy_kernel_half(u64 *newp)
{
    u64 *kp = (u64 *)PHYS_TO_VIRT(kernel_pml4);
    for (u32 i = 256; i < 512; i++)
        newp[i] = kp[i];
}

vm_space *vm_space_create(void)
{
    paddr_t pml4 = pmm_alloc_zeroed();
    if (!pml4) return NULL;
    vm_space *sp = kmalloc(sizeof(*sp));
    if (!sp) { pmm_free_page(pml4); return NULL; }
    memset(sp, 0, sizeof(*sp));
    sp->pml4 = pml4;
    sp->regions = (rb_root){ NULL };
    sp->brk_hint = REYNUX_USER_BASE;
    copy_kernel_half((u64 *)PHYS_TO_VIRT(pml4));
    return sp;
}

void vm_space_destroy(vm_space *sp)
{
    if (!sp) return;
    /* 释放所有 vm_region + 用户页表页 + VMO 引用 */
    rb_node *n = rb_first(&sp->regions);
    while (n) {
        rb_node *next = rb_next(n);
        vm_region *r = CONTAINER_OF(n, vm_region, rb);
        rb_remove(&sp->regions, n);
        /* 释放映射的用户页表（遍历 PML4 低半区交给 unmap 处理太慢，
         * 这里直接释放区域对应的页——COW 语义由 vmo_unref 完成 */
        if (r->vmo) vmo_unref(r->vmo);
        kfree(r);
        n = next;
    }
    /* 用户页表页：遍历 PML4[0..255] 递归释放 */
    u64 *pml4 = (u64 *)PHYS_TO_VIRT(sp->pml4);
    for (u32 i = 0; i < 256; i++) {
        if (!(pml4[i] & PTE_PRESENT)) continue;
        u64 *pdpt = (u64 *)PHYS_TO_VIRT(pml4[i] & PTE_ADDR_MASK);
        for (u32 j = 0; j < 512; j++) {
            if (!(pdpt[j] & PTE_PRESENT)) continue;
            if (pdpt[j] & PTE_HUGE) continue;   /* 用户区不应有大页 */
            u64 *pd = (u64 *)PHYS_TO_VIRT(pdpt[j] & PTE_ADDR_MASK);
            for (u32 k = 0; k < 512; k++) {
                if (!(pd[k] & PTE_PRESENT)) continue;
                if (pd[k] & PTE_HUGE) continue;
                u64 *pt = (u64 *)PHYS_TO_VIRT(pd[k] & PTE_ADDR_MASK);
                for (u32 l = 0; l < 512; l++) {
                    if (pt[l] & PTE_PRESENT) {
                        paddr_t pg = pt[l] & PTE_ADDR_MASK;
                        if (pmm_unref_page(pg)) pmm_free_page(pg);
                    }
                }
                /* PT 页：处理完本 PT 的全部 512 个 PTE 再释放 */
                pmm_free_page(pd[k] & PTE_ADDR_MASK);
            }
            /* PD 页：处理完本 PD 的全部 PT 再释放 */
            pmm_free_page(pdpt[j] & PTE_ADDR_MASK);
        }
        /* PDPT 页：处理完本 PDPT 的全部 PD 再释放 */
        pmm_free_page(pml4[i] & PTE_ADDR_MASK);
    }
    pmm_free_page(sp->pml4);
    kfree(sp);
}

void vm_space_switch(vm_space *sp)
{
    if (!sp) return;
    u64 cur = read_cr3() & PTE_ADDR_MASK;
    if (cur != sp->pml4) write_cr3(sp->pml4);
}

paddr_t vm_space_pml4(vm_space *sp) { return sp ? sp->pml4 : kernel_pml4; }

/* ------------------------------------------------------------ 区间树 */
static int vmr_cmp(rb_node *a, rb_node *b)
{
    vm_region *ra = CONTAINER_OF(a, vm_region, rb);
    vm_region *rb_ = CONTAINER_OF(b, vm_region, rb);
    if (ra->vstart < rb_->vstart) return -1;
    if (ra->vstart > rb_->vstart) return 1;
    return 0;
}

vm_region *vm_find_region(vm_space *sp, u64 vaddr)
{
    rb_node *n = sp->regions.node;
    while (n) {
        vm_region *r = CONTAINER_OF(n, vm_region, rb);
        if (vaddr < r->vstart) n = n->left;
        else if (vaddr >= r->vend) n = n->right;
        else return r;
    }
    return NULL;
}

vm_region *vm_map(vm_space *sp, u64 hint, u64 size, u32 prot, u32 flags,
                  vmo *backing, u64 offset)
{
    size = ALIGN_UP(size, PAGE_SIZE);
    if (!size || size > (1ULL << 40)) return NULL;

    u64 vstart;
    if ((flags & VM_FIXED) && hint) {
        vstart = ALIGN_DOWN(hint, PAGE_SIZE);
        /* 用减法判上界：vstart + size 在 64 位上回绕会绕过检查，
         * 让 USER 映射落到内核高半区（PML4 共享模板 → 用户可写内核）。 */
        if (vstart < REYNUX_USER_BASE || vstart >= REYNUX_USER_STACK_TOP ||
            size > REYNUX_USER_STACK_TOP - vstart)
            return NULL;
        /* 不允许覆盖已有区域 */
        u64 v = vstart;
        while (v < vstart + size) {
            vm_region *r = vm_find_region(sp, v);
            if (r) return NULL;
            v = r ? 0 : v + PAGE_SIZE;
        }
    } else {
        /* 从 brk_hint 起找一段完整空洞（逐页确认，避免与既有区域重叠） */
        u64 v = MAX(hint, sp->brk_hint);
        v = MAX(v, REYNUX_USER_BASE);
        v = ALIGN_UP(v, PAGE_SIZE);
        for (;;) {
            if (v >= REYNUX_USER_STACK_TOP ||
                size > REYNUX_USER_STACK_TOP - v) return NULL;
            vm_region *hit = NULL;
            u64 scan = v;
            while (scan < v + size) {
                hit = vm_find_region(sp, scan);
                if (hit) break;
                scan += PAGE_SIZE;
            }
            if (!hit) break;
            v = ALIGN_UP(hit->vend, PAGE_SIZE);
        }
        vstart = v;
        sp->brk_hint = MIN(vstart + size + (1 << 20), REYNUX_USER_STACK_TOP);
    }

    vm_region *r = kmalloc(sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    rb_init_node(&r->rb);
    r->vstart = vstart;
    r->vend = vstart + size;
    r->prot = prot;
    r->flags = flags;
    r->offset = offset;
    r->vmo = backing;
    if (backing) vmo_ref(backing);

    uptr f = spin_lock_irqsave(&vm_lock);
    rb_insert(&sp->regions, &r->rb, vmr_cmp);
    spin_unlock_irqrestore(&vm_lock, f);
    return r;
}

int vm_unmap(vm_space *sp, u64 vaddr, u64 size)
{
    vaddr = ALIGN_DOWN(vaddr, PAGE_SIZE);
    size = ALIGN_UP(size, PAGE_SIZE);
    vm_region *r = vm_find_region(sp, vaddr);
    if (!r || r->vstart != vaddr) return REYNUX_EINVAL;

    /* 只支持整区域 unmap（v0.1） */
    if (r->vend != vaddr + size) return REYNUX_EINVAL;

    u64 *pml4 = (u64 *)PHYS_TO_VIRT(sp->pml4);
    for (u64 v = r->vstart; v < r->vend; v += PAGE_SIZE) {
        u64 *pte = walk(pml4, v, 0, 0);
        if (pte && (*pte & PTE_PRESENT)) {
            paddr_t pg = *pte & PTE_ADDR_MASK;
            *pte = 0;
            invlpg(v);
            sp->n_user_pages--;  /* 批5 记账：这条驻留 PTE 没了 */
            /* 卸下本区域这一条映射 = 释放一个持有的引用；归零才真正释放。
             * 私有页也必须走 unref：它可能还挂在某个 VMO 的 frames[] 上
             * （VMO 自己也持有一个引用），无条件 free 会让 vmo_unref()
             * 稍后对同一帧再释放一次。 */
            if (pmm_unref_page(pg)) pmm_free_page(pg);
        }
    }
    rb_remove(&sp->regions, &r->rb);
    if (r->vmo) vmo_unref(r->vmo);
    kfree(r);
    return 0;
}

/* ------------------------------------------------------ 缺页处理（COW/懒分配） */
static int map_user_page(vm_space *sp, u64 vaddr, paddr_t page, u32 prot)
{
    u64 *pml4 = (u64 *)PHYS_TO_VIRT(sp->pml4);
    u64 *pte = walk(pml4, vaddr, 1, 0);
    if (!pte) return -1;
    u64 e = page | PTE_PRESENT | PTE_USER;
    if (prot & VM_PROT_W) e |= PTE_WRITABLE;
    if (!(prot & VM_PROT_X)) e |= PTE_NOEXEC;
    *pte = e;
    /* 一条 PTE 就是一个持有者，必须计数 —— 理由同 vmo_fault_page()：
     * 不计数的话，父子两个映射共用的页 refs 只有 VMO 那一份，
     * 任意一方 vm_space_destroy() 都会把它判成"可释放"并 free 掉，
     * 另一方（甚至 init 自己）随后就踩到一张已被回收的帧。 */
    pmm_ref_page(page);
    sp->n_user_pages++;          /* 批5 记账：本空间又多一条驻留 PTE */
    return 0;
}

/*
 * vm_prefault —— 把用户地址 vaddr 所在页落实（分配帧 + 装进页表），返回该页
 * 的内核直映指针（HHDM）。返回值指向**页基址**，调用者自己加页内偏移。
 *
 * 存在的理由：process_exec() 要把 argv 铺到新用户栈上，而那一步既不能靠缺页
 * 懒分配，也不能直接 memcpy 用户虚拟地址：
 *   - spawn_init() 是在 kmain 的上下文里调 exec 的，此时 current_thread() 是
 *     BSP 的 idle 线程，proc == NULL，vm_handle_fault() 的第一道判断就会放弃；
 *   - 就算有 proc，靠"内核写用户地址触发缺页"也是拿正确性换方便。
 * 所以显式地要一页、自己写。返回 NULL 表示该地址不在任何区域 / 分配失败。
 */
void *vm_prefault(vm_space *sp, u64 vaddr)
{
    if (!sp) return NULL;
    vm_region *r = vm_find_region(sp, vaddr);
    if (!r || !r->vmo) return NULL;

    u64 page_va = ALIGN_DOWN(vaddr, PAGE_SIZE);
    u64 *pml4 = (u64 *)PHYS_TO_VIRT(sp->pml4);
    u64 *pte = walk(pml4, page_va, 1, 0);
    if (!pte) return NULL;

    paddr_t pg;
    if (*pte & PTE_PRESENT) {
        pg = *pte & PTE_ADDR_MASK;
    } else {
        u64 voff = r->offset + (page_va - r->vstart);
        pg = vmo_fault_page(r->vmo, voff);
        if (!pg) return NULL;
        /* 用区域自己的 prot；写权限由区域决定，不由请求方决定。 */
        if (map_user_page(sp, page_va, pg, r->prot) < 0) return NULL;
    }
    return (void *)PHYS_TO_VIRT(pg);
}

paddr_t vmo_fault_page(vmo *v, u64 offset)
{
    uptr f = spin_lock_irqsave(&v->lock);
    u64 idx = offset >> PAGE_SHIFT;
    paddr_t pg;
    if (idx >= (v->size >> PAGE_SHIFT)) { spin_unlock_irqrestore(&v->lock, f); return 0; }

    if (v->type == VMO_PHYS) {
        spin_unlock_irqrestore(&v->lock, f);
        /* 返回值会被直接填进 PTE，所以必须帧对齐：用 PAGE_MASK（帧基址）
         * 抹掉 offset 的页内低位是**有意**的，不要换成 PAGE_OFF_MASK。 */
        return v->phys_base + (offset & PAGE_MASK);
    }

    if (!v->frames) {
        u64 nframes = v->size >> PAGE_SHIFT;
        v->frames = kmalloc(nframes * sizeof(paddr_t));
        if (!v->frames) { spin_unlock_irqrestore(&v->lock, f); return 0; }
        memset(v->frames, 0, nframes * sizeof(paddr_t));
    }
    if (!v->frames[idx]) {
        pg = pmm_alloc_zeroed();
        if (!pg) { spin_unlock_irqrestore(&v->lock, f); return 0; }
        v->frames[idx] = pg;
        /* 引用计数：VMO 自己就是这一帧的持有者之一。
         *
         * 本机的计数约定是"refs == 持有者个数"（pmm_unref_page 递减到 0
         * 才报"可释放"）：
         *     分配时 0 → VMO 持引用 → 1 → 每被一个地址空间映射再 +1。
         * 漏掉这一笔，一个"只有 VMO + 一个映射"的页 refs 就只有 1；
         * 映射者离开时 pmm_unref_page() 递减到 0，就报"可释放"并真的
         * pmm_free_page() —— 而 VMO 的 frames[] 里还记着它，vmo_unref()
         * 稍后会对同一帧再释放一次，直接 panic："pmm: double free"。
         * 这个 off-by-one 一直没暴露，是因为在"fork 出来的子进程根本跑不
         * 到退出"的那段时间里，vm_space_destroy()/vmo_unref() 这条路径
         * 压根没被执行过。 */
        pmm_ref_page(pg);
    } else {
        pg = v->frames[idx];
    }
    spin_unlock_irqrestore(&v->lock, f);
    return pg;
}

/* 用户指针校验（ReyNux 3.0）：逐段查**当前**地址空间的 vm_region，要求整段
 * 落在用户区域里且权限足够。copy_from_user/copy_to_user 的地基。
 *
 * 为什么按 region 而不是按页表 PTE 校验：用户地址空间是**按需填充**的 ——
 * .bss/堆懒分配、fork 的 COW 栈、从未触碰过的页 PTE 就是 not-present，
 * 但真正的写入会被 vm_handle_fault 从 VMO 补页解决。按 PTE 判断会把这类
 * "合法但还没缺页过"的地址误判成 EFAULT，而故障是**静默**的（调用方大多
 * 不看返回值）：GUI 程序的 fbinfo 拿回全 0、read 进 .bss 缓冲的内容原地
 * 不动，可同进程的 printf 又一切正常（栈页早被调用帧触发过）—— 症状
 * 极其迷惑。region 才是"这个地址允不允许碰"的权威答案，与缺页处理器
 * 共用同一份判断（那边也只认 region prot + VMO）。
 *
 * 实现注意：必须整段覆盖。逐字节太慢，逐页太粗都不对 —— 直接沿区域树
 * 跳：每个区域要么覆盖到 end（收工），要么从它的 vend 继续找下一段。
 * 旧实现按 512 字节步进扫 PTE，两个暗坑：步进不是页距（大范围同页重复
 * walk 8 遍）；"先查后 break"会在范围恰好结束于页尾时多查下一页 ——
 * 栈顶页之上未映射，一次合法的 copy_to_user 就被误杀了。 */
int vm_user_range_ok(u64 addr, u64 len, int need_write)
{
    if (len == 0) return 0;
    if (addr >= 0x0000800000000000ull) return -1;           /* 非用户区 */
    if (addr + len < addr) return -1;                       /* 回绕 */
    thread *t = current_thread();
    vm_space *sp = (t && t->proc) ? t->proc->space : NULL;
    if (!sp) return -1;
    u64 end = addr + len - 1;
    u64 a = addr;
    while (a <= end) {
        vm_region *r = vm_find_region(sp, a);
        if (!r) return -1;
        if (!(r->prot & VM_PROT_R)) return -1;
        if (need_write && !(r->prot & VM_PROT_W)) return -1;
        if (r->vend > end) break;                           /* 本段覆盖到尾 */
        a = r->vend;                                        /* 跨到下一段 */
    }
    return 0;
}

/* 查当前地址空间里用户虚拟地址的叶 PTE（不创建）。返回 PTE 指针或 NULL。
 * #PF 处理器用它甄别 SMAP 违规：P 已置位却从内核态撞上来 —— PTE 权限
 * 本身放行时唯一的解释就是 SMAP（AC 没开），必须截停而不是"解决"。 */
u64 *vm_user_pte_lookup(u64 addr)
{
    thread *t = current_thread();
    vm_space *sp = (t && t->proc) ? t->proc->space : NULL;
    if (!sp) return NULL;
    return walk((u64 *)PHYS_TO_VIRT(sp->pml4), addr, 0, 0);
}

int vm_handle_fault(vaddr_t addr, u64 err_code)
{
    thread *t = current_thread();
    if (!t || !t->proc) {
        klog(7,"[pf] %p: no current proc (tid=%u)\n", (void *)addr, t ? t->tid : 0);
        return -1;
    }

    vm_space *sp = t->proc->space;
    vm_region *r = vm_find_region(sp, addr);
    if (!r) {
        klog(7,"[pf] %p: no region (err=%x, space=%p)\n",
                (void *)addr, (u32)err_code, (void *)sp);
        return -1;
    }

    int need_w = (err_code & 2) != 0;
    if (need_w && !(r->prot & VM_PROT_W)) {
        klog(7,"[pf] %p: region [%p,%p) prot=%x not writable\n",
                (void *)addr, (void *)r->vstart, (void *)r->vend, r->prot);
        return -1;
    }

    u64 *pml4 = (u64 *)PHYS_TO_VIRT(sp->pml4);
    u64 *pte = walk(pml4, addr, 0, 0);

    if (!pte || !(*pte & PTE_PRESENT)) {
        /* 懒分配：从 VMO 取页，首次映射 */
        if (!r->vmo) {
            klog(7,"[pf] %p: region has no VMO\n", (void *)addr);
            return -1;
        }
        u64 voff = r->offset + (addr - r->vstart);
        paddr_t pg = vmo_fault_page(r->vmo, voff);
        if (!pg) {
            klog(7,"[pf] %p: vmo_fault_page(%llu) failed (vsize=%llu)\n",
                    (void *)addr, voff, r->vmo->size);
            return -1;
        }
        if (map_user_page(sp, addr, pg, r->prot) < 0) {
            klog(7,"[pf] %p: map_user_page failed\n", (void *)addr);
            return -1;
        }
        return 0;
    }

    /* 写已存在页：COW？ */
    if (need_w && !(*pte & PTE_WRITABLE)) {
        if (!(r->flags & VM_SHARED)) {
            /* 私有 COW：被多个地址空间映射才需要复制。
             *
             * 判据必须是 `refs > 0`，不是 `refs > 1`。
             *
             * 本机的引用计数约定是"refs 计的是**额外**映射数"：
             *   - pmm_alloc_page() 不设 refs → 刚分配、只被一个地址空间映射的
             *     页 refs == 0（pmm.c 里写得很明确："refcnt==0 表示该页从未
             *     被共享（独占映射）"）；
             *   - vm_space_fork_cow() 对双方各 pmm_ref_page() 一次 → fork 之后
             *     父+子共两个映射，refs == 1。
             *
             * 于是 `pmm_page_refs(old) > 1` 对"正好被 fork 一次"这种最常见的
             * 情形**永远不成立**：写缺页不复制，直接给共享页重新置上 W 位，
             * 父子从此共用同一张物理页。症状极具迷惑性 —— 父进程 fork 之后
             * 只要用到自己的用户栈（`call sys_wait` 压返回地址），就会原地
             * 改掉子进程栈上"fork 返回地址"那个槽位，子进程 ret 出去直接落到
             * 父分支里，既不执行子分支、也不报错：表现为"登录成功、欢迎打印
             * 完、会话瞬间结束并注销"。
             *
             * 改成 `> 0` 才是"还有别的映射者"，与上面 refs 的语义一致：
             * refs != 0 ⇒ 至少两个映射 ⇒ 必须复制。 */
            paddr_t old = *pte & PTE_ADDR_MASK;
            if (pmm_page_refs(old) > 0) {
                paddr_t np = pmm_alloc_page();
                if (!np) return -1;
                memcpy(PHYS_TO_VIRT(np), PHYS_TO_VIRT(old), PAGE_SIZE);
                pmm_unref_page(old);          /* 放弃对旧页的映射 */
                u64 e = np | PTE_PRESENT | PTE_USER | PTE_WRITABLE;
                if (!(r->prot & VM_PROT_X)) e |= PTE_NOEXEC;
                *pte = e;
                pmm_ref_page(np);
                invlpg(addr);
                return 0;
            }
            *pte |= PTE_WRITABLE;
            invlpg(addr);
            return 0;
        }
        /* 共享区不可写（未请求 VM_PROT_W 的情况已在上面拦截） */
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------ VMO */
vmo *vmo_create(u64 size)
{
    size = ALIGN_UP(size, PAGE_SIZE);
    if (!size || size > (1ULL << 38)) return NULL;
    vmo *v = kmalloc(sizeof(*v));
    if (!v) return NULL;
    memset(v, 0, sizeof(*v));
    kobject_init(&v->hdr, KOBJ_VMO);
    v->type = VMO_ANON;
    v->size = size;
    spin_init(&v->lock, "vmo");
    return v;
}

vmo *vmo_create_phys(paddr_t base, u64 size)
{
    vmo *v = kmalloc(sizeof(*v));
    if (!v) return NULL;
    memset(v, 0, sizeof(*v));
    kobject_init(&v->hdr, KOBJ_VMO);
    v->type = VMO_PHYS;
    v->phys_base = base;
    v->size = size;
    spin_init(&v->lock, "vmo");
    return v;
}

void vmo_ref(vmo *v)
{
    if (v) kobject_ref(&v->hdr);
}

void vmo_unref(vmo *v)
{
    if (!v) return;
    if (atomic_fetch_add32(&v->hdr.refs, -1) == 1) {
        if (v->type == VMO_ANON && v->frames) {
            u64 n = v->size >> PAGE_SHIFT;
            for (u64 i = 0; i < n; i++) {
                /* 释放的是 VMO 自己那一个引用，不是"这一帧没人要了"。
                 * 帧还挂在别的地址空间上时计数不为零，不能 free —— 见
                 * vmo_fault_page() 里关于计数约定的说明。 */
                if (!v->frames[i]) continue;
                if (pmm_unref_page(v->frames[i]))
                    pmm_free_page(v->frames[i]);
            }
            kfree(v->frames);
        }
        kfree(v);
    }
}

/* fork 时把私有区域降级为 COW */
void vm_space_fork_cow(vm_space *dst, vm_space *src)
{
    u64 *sp = (u64 *)PHYS_TO_VIRT(src->pml4);
    u64 *dp = (u64 *)PHYS_TO_VIRT(dst->pml4);
    rb_node *n = rb_first(&src->regions);
    while (n) {
        vm_region *r = CONTAINER_OF(n, vm_region, rb);
        rb_node *next = rb_next(n);
        vm_region *nr = kmalloc(sizeof(*nr));
        if (!nr) panic("fork: oom region\n");
        *nr = *r;
        rb_init_node(&nr->rb);
        if (r->vmo) vmo_ref(r->vmo);
        nr->proc_link.prev = nr->proc_link.next = NULL;

        uptr f = spin_lock_irqsave(&vm_lock);
        rb_insert(&dst->regions, &nr->rb, vmr_cmp);
        spin_unlock_irqrestore(&vm_lock, f);

        /* COW：把双方 PTE 的 W 位清掉并 ref 页 */
        for (u64 v = r->vstart; v < r->vend; v += PAGE_SIZE) {
            u64 *spte = vmm_walk(sp, v, 0);
            if (!spte || !(*spte & PTE_PRESENT)) continue;
            paddr_t pa = *spte & PTE_ADDR_MASK;
            u64 prot = r->prot;
            u64 fl = PTE_PRESENT | PTE_USER;
            if (prot & VM_PROT_X) {} else fl |= PTE_NOEXEC;
            if (!(r->flags & VM_SHARED) && (prot & VM_PROT_W)) {
                /* 私有写区域：COW，清 W 并增引用 */
                *spte = (pa & PTE_ADDR_MASK) | (fl & ~PTE_WRITABLE);
                invlpg(v);
                pmm_ref_page(pa);
                u64 *dpte = vmm_walk(dp, v, 1);
                *dpte = (pa & PTE_ADDR_MASK) | (fl & ~PTE_WRITABLE);
            } else {
                /* 共享或只读：直接复制映射，共享同一物理页。
                 * 必须 pmm_ref_page —— 双方 vm_space_destroy 都会 unref 一次，
                 * 不计数的话子进程退出就会把父进程仍在映射的页释放掉，
                 * 随后父进程退出时再 free 一次 = 双重释放（或父进程代码被
                 * 分配到该帧的别人改写）。 */
                pmm_ref_page(pa);
                u64 *dpte = vmm_walk(dp, v, 1);
                *dpte = *spte;
            }
        }
        n = next;
    }
    dst->brk_hint = src->brk_hint;
}

/* ------------------------------------------------- 内核专用 vmap（大块堆） */
#define KERNEL_VMAP_BASE  0xFFFFFFFF40000000ULL
#define KERNEL_VMAP_LIMIT 0xFFFFFFFF70000000ULL   /* 768MB 内核 vmap 区 */

static u64 kvmap_cursor = KERNEL_VMAP_BASE;
static spinlock kvmap_lock = SPINLOCK_INIT("kvmap");
static u32 g_kmap_pages_in_use;     /* 批5：内核 kmap 占用页数（诊断） */

u32 vm_kmap_in_use_pages(void)
{
    uptr f = spin_lock_irqsave(&kvmap_lock);
    u32 n = g_kmap_pages_in_use;
    spin_unlock_irqrestore(&kvmap_lock, f);
    return n;
}

void *vm_kmap_pages(u64 npages)
{
    uptr f = spin_lock_irqsave(&kvmap_lock);
    if (kvmap_cursor + npages * PAGE_SIZE > KERNEL_VMAP_LIMIT) {
        spin_unlock_irqrestore(&kvmap_lock, f);
        return NULL;
    }
    u64 va = kvmap_cursor;
    kvmap_cursor += npages * PAGE_SIZE;
    spin_unlock_irqrestore(&kvmap_lock, f);

    u64 *pml4 = (u64 *)PHYS_TO_VIRT(kernel_pml4);
    for (u64 i = 0; i < npages; i++) {
        paddr_t pa = pmm_alloc_zeroed();
        if (!pa) {
            /* 回滚 */
            for (u64 j = 0; j < i; j++) {
                u64 *pte = walk(pml4, va + j * PAGE_SIZE, 0, 0);
                if (pte && (*pte & PTE_PRESENT)) {
                    pmm_free_page(*pte & PTE_ADDR_MASK);
                    *pte = 0;
                    invlpg(va + j * PAGE_SIZE);
                }
            }
            return NULL;
        }
        u64 *pte = walk(pml4, va + i * PAGE_SIZE, 1, 0);
        if (!pte) return NULL;
        *pte = pa | PTE_PRESENT | PTE_WRITABLE | PTE_NOEXEC | PTE_GLOBAL;
    }
    uptr f2 = spin_lock_irqsave(&kvmap_lock);
    g_kmap_pages_in_use += (u32)npages;
    spin_unlock_irqrestore(&kvmap_lock, f2);
    return (void *)va;
}

void vm_kunmap(void *va, u64 npages)
{
    u64 a = (u64)va;
    if (a < KERNEL_VMAP_BASE || a >= KERNEL_VMAP_LIMIT) return;
    u64 *pml4 = (u64 *)PHYS_TO_VIRT(kernel_pml4);
    u32 freed = 0;
    for (u64 i = 0; i < npages; i++) {
        u64 *pte = walk(pml4, a + i * PAGE_SIZE, 0, 0);
        if (pte && (*pte & PTE_PRESENT)) {
            pmm_free_page(*pte & PTE_ADDR_MASK);
            *pte = 0;
            invlpg(a + i * PAGE_SIZE);
            freed++;
        }
    }
    if (freed) {
        uptr f = spin_lock_irqsave(&kvmap_lock);
        g_kmap_pages_in_use -= freed;
        spin_unlock_irqrestore(&kvmap_lock, f);
    }
}
