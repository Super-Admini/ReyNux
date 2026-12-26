/*
 * ReyNux Kernel — 主入口（kmain）
 *
 * 启动序列：console → pmm → vmm → heap → interrupts → acpi → lapic → time
 *          → sched → procs → fs → keyboard → initrd → spawn init → 调度启动
 */
#include "reynux/kernel.h"
#include "reynux/ata.h"
#include "reynux/net.h"
#include "reynux/fb.h"

extern void ramfs_init(void);
extern void reynuxfs_init(void);
extern void ramfs_unpack_initrd(void *, u64);
extern int  splash_show(const void *, u64);   /* 批10：开机 splash（kernel/splash.c） */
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
    /* 内核横幅 —— 只说**内核**，保持极简，3 行。
     *
     * 为什么不再写发行版名：这个内核有**两种**构建，横幅必须对两种都成立。
     *   · 发行版构建（带 initrd）：内核之后紧跟着 init 打印的 /etc/issue，
     *     那才是品牌主体。内核再报一遍发行版名就是重复 —— 屏幕上会出现两块
     *     几乎一样的方框（实测过，看起来像系统重启了一遍）。
     *   · 纯内核构建（不带 initrd）：根本没有 init，这条横幅就是屏幕上唯一
     *     的标识，它必须自己说清楚"这是什么"。见下面的 kernel_idle()。
     * 所以分工是：内核横幅 = "什么内核 + 什么架构"；品牌由发行版自己打。
     * 全部 ASCII —— VGA 文本模式是 CP437 字库，非 ASCII 会变成 '?'。
     */
    kprintf("\n");
    kprintf("  ReyNux core v4.2A   x86_64\n");
    kprintf("  ------------------------------------------------------------\n");
    kprintf("\n");
}

/*
 * kernel_idle —— 纯内核构建的收尾：没有用户态可跑时，报告结果后停机。
 *
 * 为什么不能一律 panic：panic 会打寄存器 dump 并**关中断**停机，屏幕上看起来
 * 就是"内核崩了"。但"找不到 /bin/init"分两种情况，必须区别对待：
 *   · 带了 initrd 却 exec 不到 /bin/init → 构建或解包出了问题，是真错误
 *   · 压根没带 initrd（纯内核构建）      → 预期之内，不是错误
 * 前者仍然 panic，后者走这里。
 *
 * 为什么不自己写 for(;;){sti;hlt;}：idle_loop() 是内核里唯一被**真机验证过**
 * 的空闲路径，它带一个"IF=0 时 hlt"的守卫并会喊出来。自己再抄一遍迟早抄漏，
 * 而漏掉 sti 的后果是 VMware 判定"客户机已禁用 CPU"直接掉电（KB 2000542），
 * 现场只有 vmware.log 里一行 VMAutomation_HandleCLIHLTEvent，看不出是内核
 * 哪条路径停的 CPU。详见 kernel/sched.c 的 idle_loop 说明。
 */
static void kernel_idle(const char *why)
{
    kprintf("\n");
    kprintf("  == kernel self-check ==\n");

    /* 网络自检。**放在停机之前、而且是同步阻塞的**，原因见
     * net_kernel_selftest 的说明：它要在最不可靠的时刻（没有用户态、
     * 没有可靠的可睡眠上下文）跑通，所以全程自己轮询硬件、不依赖中断、
     * 不依赖调度器。它自己会打印每一项的结果。 */
    int nr = net_kernel_selftest();
    if (nr == 0)
        kprintf("  [net] result: all checks passed\n");
    else
        kprintf("  [net] result: %d check(s) degraded -- see above\n", nr);

    kprintf("\n");
    kprintf("  == kernel self-check complete ==\n");
    kprintf("  no userland to run: %s\n", why);
    kprintf("  this is a kernel-only image, so there is no /bin/init.\n");
    kprintf("  CPU going idle; reset the machine to reboot.\n");
    kprintf("\n");
    idle_loop(NULL);            /* NORETURN：sti + hlt，直到机器被重置 */
}

static void spawn_init(bootinfo *bi)
{
    /* 创建第一个用户进程：initrd 已由 ramfs 解包，exec /bin/init */
    process *init = process_create(NULL);
    if (!init) panic("kmain: cannot create init process\n");

    if (process_exec(init, "/bin/init", NULL) < 0) {
        /* 判据用 bootinfo 里的 initrd_phys —— 那是内核自己掌握的事实，
         * 比"目录里有没有 /bin/init"可靠（ramfs 为空和 initrd 为空是两回事）。 */
        if (bi && bi->initrd_phys)
            panic("kmain: initrd present but /bin/init could not be exec'd\n");
        kernel_idle("no initrd was provided");
    }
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
    /* 帧缓冲自检：引导器（UEFI GOP / BIOS VBE）是否真的拿到图形模式。
     * 这一行**故意用 kprintf 而不是 klog**：它决定后面走帧缓冲控制台还是
     * VGA 文本，是"屏幕为什么是黑的"这类问题的第一手证据，必须默认可见。 */
    kprintf("[kmain] fb: phys=%p size=%u %ux%u pitch=%u fmt=%u\n",
            (void *)bi->fb_phys, (u32)bi->fb_size, (u32)bi->fb_width,
            (u32)bi->fb_height, (u32)bi->fb_pitch, (u32)bi->fb_format);

    pmm_init(bi);
    vmm_init();

    /* 帧缓冲：引导器可能已经把显示切到了图形模式（UEFI GOP / BIOS VBE）。
     * 那种情况下 0xB8000 的 VGA 文本**不再被扫描到屏幕**，控制台必须切到
     * 帧缓冲后端，否则从这里往后的所有输出（含登录界面）都是不可见的。
     * 位置必须在 vmm_init 之后：映射显存要 vmm_map_mmio，而 UEFI 的显存在
     * 3.75GB 处，引导器的 HHDM 只铺了低 1GB。
     * 失败（引导器没设图形模式）就什么都不做，控制台继续用 VGA 文本。 */
    if (fb_init(bi) == 0) {
        if (console_attach_fb() == 0) {
            /* 批10：开机 splash（图二）。画完立刻挂起 fb 控制台 —— 内核
             * 日志只走串口，黑底 logo 一直保持到 init 交还屏幕（文本路径
             * 显示 issue，图形路径被锁屏接管）。失败则不挂起，日志照常
             * 上屏（与旧版行为一致）。顺序：先画再打这条 kprintf，否则
             * 这行字会盖在 splash 上。 */
            int splashed = 0;
            if (bi->initrd_phys)
                splashed = splash_show(PHYS_TO_VIRT(bi->initrd_phys),
                                       bi->initrd_size);
            if (splashed)
                console_suspend_fb();
            kprintf("[kmain] console on framebuffer %ux%u%s\n",
                    (u32)fb_width(), (u32)fb_height(),
                    splashed ? " (splash held)" : "");
        }
    }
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

    /* PS/2 鼠标。位置必须在 fb_init 之后：指针的初始坐标取屏幕正中，
     * 而屏幕几何来自帧缓冲；在 fb_init 之前调会让指针停在 (0,0)。 */
    mouse_init();

    /* 块设备：安装在 ramfs 之后，因为安装器要落在 /dev 下（/dev/hda 等
     * 节点由 ata_init 自己挂）。放在这里也保证了安装器一定能看到设备，
     * 而安装器本身是用户态程序，要等 init 起来才跑。 */
    ata_init();

    /* ReyNuxFS（ReyNux 3.0）：格式化（如需）并挂到 /disk。
     * 放在 ata_init 之后 —— 它要站在第一块盘上；在 init 起来之前完成，
     * 用户态一睁眼 /disk 就是可写的。 */
    reynuxfs_init();

    /* 网络栈。放在这里的原因：
     *   · 需要 vmm_init（MMIO 要映射进 HHDM）—— 已在前面
     *   · 需要 interrupts/ioapic 就绪（网卡要用 IRQ）—— 已在前面
     *   · 需要 time_init（ARP/TCP 的超时用单调时钟）—— 已在前面
     *   · 必须在 smp_init 之前：收包被刻意钉在 CPU 0 上，而 AP 上线之后
     *     定时器会在多核上跑，越晚初始化、越难保证"第一包由 BSP 收"。
     * net_init 自己会处理"一张网卡都没找到"的情况（回环接口照常注册）。 */
    net_init();

    /* 网络引导：有实网就 DHCP 拿地址（限时 6 秒，拿不到不拖开机）。
     * 放 smp_init 之前与 net_init 的注释同理 —— 此时收包只在 CPU 0。 */
    net_bootstrap();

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
