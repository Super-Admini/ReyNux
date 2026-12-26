/*
 * ReyNux Kernel — 主入口（kmain）
 *
 * 启动序列：console → pmm → vmm → heap → interrupts → acpi → lapic → time
 *          → sched → procs → fs → keyboard → initrd → spawn init → 调度启动
 */
#include "reynux/kernel.h"
#include "reynux/ata.h"

extern void ramfs_init(void);
extern void ramfs_unpack_initrd(void *, u64);
extern void ramfs_mount_dev(const char *, int (*)(void*,u64,u64), int (*)(const void*,u64,u64));
extern void keyboard_init(void);
extern void ipc_init(void);
extern int console_dev_read(void *, u64, u64);
extern int console_dev_write(const void *, u64, u64);
extern int console_dev_read_raw(void *, u64, u64);
extern u64 exec_entry, exec_rsp, exec_arg;
/* entry.asm：引导早期（IDT/控制台之前）直接写 COM1 的单字符输出 */
extern void reynux_early_putc(char c);

static bootinfo *g_bootinfo;

static void banner(void)
{
    /* 内核横幅 —— 保持**极简**，只占 3 行。
     *
     * 为什么不做成一大块 ASCII-art：用户看到的启动序列是
     *     内核横幅 → init 的 issue 横幅 → 登录提示
     * 三段连着出。两段都用大 art 会让屏幕上出现两块几乎一样的方框
     * （实测过，看起来像系统重启了一遍），而且把登录提示挤出可视区。
     * 所以分工是：
     *   内核横幅 = "谁在跑 + 什么内核"（短，一行）
     *   issue   = 完整品牌 + 硬件规格 + 命令清单（这才是用户要读的）
     *
     * 仍然保证 ReyaiOS 是**第一眼可见的标识**（用户反馈的原问题），
     * 但不再重复第二遍。全部 ASCII（VGA 是 CP437）。
     */
    kprintf("\n");
    kprintf("  ReyaiOS 8.2  (kernel: ReyNux core v0.1)  x86_64\n");
    kprintf("  ------------------------------------------------------------\n");
    kprintf("\n");
}

static void spawn_init(bootinfo *bi)
{
    UNUSED(bi);
    /* 创建第一个用户进程：initrd 已由 ramfs 解包，exec /bin/init */
    process *init = process_create(NULL);
    if (!init) panic("kmain: cannot create init process\n");

    if (process_exec(init, "/bin/init", NULL) < 0)
        panic("kmain: exec /bin/init failed (initrd unpacked?)\n");
    if (!exec_entry)
        panic("kmain: exec returned null entry\n");

    /* 创建主线程：入口/栈取自 exec 结果 */
    thread *t = thread_create(init, exec_entry, exec_rsp, exec_arg);
    if (!t) panic("kmain: cannot create init thread\n");
    cpu *c = this_cpu();
    t->se.vruntime = c->min_vruntime;
    sched_enqueue(t);
    klog(7,"[kmain] spawned init (pid=%u) entry=%p rsp=%p\n",
            init->pid, (void *)exec_entry, (void *)exec_rsp);
}

void kmain(bootinfo *bi)
{
    g_bootinfo = bi;

    /* 引导面包屑：kentry 已打 'K'，这里 'm' 表示已进入 kmain。
     * 之后 kprintf 就能用了，'c' 表示 console_init 返回。 */
    reynux_early_putc('m');

    console_init();

    reynux_early_putc('c');
    banner();
    klog(7,"[kmain] bi=%p magic=%p version=%u flags=%x kphys=%p ksize=%u\n",
            (void *)bi, (void *)bi->magic, (u32)bi->version, (u32)bi->flags,
            (void *)bi->kernel_phys_base, (u32)bi->kernel_size);
    klog(7,"[kmain] bootinfo: flags=%x mmap=%u cpus_flag=%c lapic=%u\n",
            (u32)bi->flags, bi->memmap_count, bi->lapic_id_bsp ? 'Y' : 'N',
            (u32)bi->lapic_id_bsp);
    if (bi->memmap_count)
        klog(7,"[kmain] mmap[0]: base=%p len=%p type=%u\n",
                (void *)bi->memmap[0].base, (void *)bi->memmap[0].len,
                bi->memmap[0].type);

    pmm_init(bi);
    vmm_init();
    /* **顺序不能反**：vmm_init 把 HHDM 铺到全部物理内存之后，
     * pmm_init_refcnt 才能把 256GB 规模下要占 256MB 的引用计数表
     * 放到普通内存里（放在 vmm_init 之前就只能挤低 1GB）。 */
    pmm_init_refcnt();
    heap_init();
    interrupts_init();
    acpi_init(bi->acpi_rsdp);
    lapic_init(bi->acpi_rsdp);
    time_init();
    timer_start_periodic();

    sched_init();
    procs_init();
    ipc_init();
    cap_init();
    waitqueue_init();
    vfs_init();
    ramfs_init();

    /* initrd 解包 */
    if (bi->initrd_phys) {
        void *initrd = PHYS_TO_VIRT(bi->initrd_phys);
        ramfs_unpack_initrd(initrd, bi->initrd_size);
    }

    /* /dev/console（熟模式：行缓冲）与 /dev/kbd（原始模式：按键级）。
     * ReyaiOS 的 fm / notepad 靠后者拿方向键。 */
    ramfs_mount_dev("/dev/console", console_dev_read, console_dev_write);
    ramfs_mount_dev("/dev/kbd", console_dev_read_raw, 0);
    keyboard_init();

    /* 块设备：安装在 ramfs 之后，因为安装器要落在 /dev 下（/dev/hda 等
     * 节点由 ata_init 自己挂）。放在这里也保证了安装器一定能看到设备，
     * 而安装器本身是用户态程序，要等 init 起来才跑。 */
    ata_init();

    /* SMP（AP 上线）*/
    smp_init();

    /* 启动调度 + 用户态 */
    sched_start();
    spawn_init(bi);

    klog(7,"[kmain] entering scheduler (BSP)\n");
    /*
     * 交出控制权：schedule() 会切到 init 线程（用户态），正常不返回。
     *
     * 为什么这里**不能**写 `for (;;) { cli(); hlt(); }`：
     *   sched_start() 只是把 cpu_table[0].cur 指到 idle 线程，并**没有**真的
     *   切到 idle 自己的栈上（BSP 此刻还跑在 kentry_stack 上）。于是这一次
     *   schedule() 会把 kmain 的现场存进 idle->ctx —— 也就是说 idle 线程的
     *   "上下文"其实就是 kmain 的尾巴。
     *   等系统第一次真正空闲（shell 阻塞在读键盘上，rq 为空），调度器把
     *   idle 选进来，恢复出来的就是这里的下一行。若那一行是 cli+hlt，
     *   VMware 会把它解释成"客户机操作系统主动禁用了 CPU"并弹窗
     *   （vmware.log 里只有一行 VMAutomation_HandleCLIHLTEvent，看不出是谁）。
     *
     * 正确做法：让 BSP 的引导线程直接**变成** idle 本体。
     * 顺序不能反：schedule() 在前（先把 init 跑起来），idle_loop() 在后
     * 兜住"rq 为空 / 以后再次被切回来"的情形。
     */
    schedule();
    idle_loop(NULL);        /* sti + hlt；不返回 */
}

u64 reynux_builtin_init_entry;   /* 预留：内建 shell 入口（0=用文件系统中的 init） */
bootinfo *reynux_bootinfo(void) { return g_bootinfo; }
