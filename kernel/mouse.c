/*
 * ReyNux Kernel — PS/2 鼠标驱动（8042 第二端口，IRQ12）
 *
 * 为什么必须有这一层才能让 GUI 动起来：
 *   用户态直接读 0x60/0x64 是不行的 —— 端口 I/O 在 CPL 3 是特权指令
 *   （只有 IOPL 允许时才行），而内核已经从 8.3 那一版把 IOPL 补丁去掉了。
 *   所以鼠标事件必须由内核收、内核维护状态，用户态只问"现在在哪"。
 *
 * 为什么坐标在内核算而不是把位移交给用户态：
 *   位移一旦跨过系统调用边界，"边界该怎么夹"就成了用户态的事。用户态
 *   只能按自己认识的屏幕尺寸夹，而那个尺寸来自 SYS_FBINFO —— 一旦两者
 *   不一致（比如分辨率变了、或者用户态还没取过一次 fb_info），指针就会
 *   越推越远再弹回来，或者干脆卡在边上。内核手里有权威的几何，就地在
 *   这里夹，用户态拿到的永远是"一个合法坐标"。
 *
 * 中断里的姿态：只读三个字节、只改几个标量，不做任何可能睡眠的事
 * （不分配、不打印、不加可能竞争的锁）。用户态轮询的是同一组标量，
 * 用顺序一致性读即可 —— x/y 各是一个 u32，读侧容忍撕裂（最坏是某一帧
 * 指针偏一格），比在 IRQ 里取锁划算得多。
 */
#include "reynux/kernel.h"
#include "reynux/fb.h"     /* fb_width/fb_height：指针初值与夹取都要用 */

/* ---- 8042 端口 -------------------------------------------------------- */
#define PS2_DATA    0x60
#define PS2_STATUS  0x64
#define PS2_CMD     0x64

/* 状态寄存器的位 */
#define PS2_ST_OUTFULL  0x01   /* 输出缓冲有数据可读 */
#define PS2_ST_INPFULL  0x02   /* 输入缓冲满，别写 */
#define PS2_ST_AUX      0x20   /* 输出缓冲里的数据来自 AUX 口（鼠标）*/
/* VMware 实测（Workstation 16，BIOS/EFI 同）：
 *   · 鼠标字节到达时状态字是 0x35 —— OUTFULL(bit0) 与 AUX(bit5) 都正常
 *     置位；bit4 恒为 1，是与数据无关的粘滞状态位（当数据标志用会死循环
 *     卡死引导，我们交过这笔学费）。更早"st=0x14、位不可靠"的记载是误诊
 *     —— 0x14 根本没有 bit0，那是"无数据"时的状态字。
 *   · 但 VNC 的指针事件不进 PS/2 流：F4 流式上报确认后点击依旧零字节。
 *     指针输入只走 vmmouse 绝对通道（见下节），PS/2 流在 VMware 上永远
 *     是静的。所以：ACK 消费走轮询（兜底 IRQ），指针数据走 vmmouse。 */

/* 命令字节（0x64 写） */
#define CMD_READ_CMD_BYTE  0x20   /* 读配置字节：应答送输出缓冲 */
#define CMD_WRITE_CMD_BYTE 0x60   /* 写配置字节：下一个写 0x60 的是新配置 */
#define CMD_ENABLE_AUX     0xA8
#define CMD_WRITE_AUX      0xD4

/* 鼠标命令（0x60 写，前面先发 CMD_WRITE_AUX） */
#define MOUSE_SET_DEFAULT  0xF6
#define MOUSE_ENABLE_DATA  0xF4
#define MOUSE_SET_SAMPLE   0xF3
#define MOUSE_SET_RES      0xE8

static volatile u32 mx, my;          /* 绝对坐标（内核已夹在屏幕内）*/
static volatile u32 mbtn;            /* 按键位图 */
static int mouse_ok;
static u8 cyc;                       /* 包内字节计数（0..2）*/
static u8 pkt[3];

/* AUX 字节环形缓冲：IRQ 处理器写入，初始化例程消费 ACK 用。
 * 没有它，init 的命令序列在 VMware 上会全部空等 —— 状态位不可靠，
 * ACK 的到来只有 IRQ12 知道（见文件头注释）。 */
static volatile u8  aux_rb[32];
static volatile u32 aux_w, aux_r;

/* ====================================================== VMware vmmouse
 *
 * 为什么必须实现它：VMware 的 VNC 服务器把指针事件**只**送进 vmmouse
 * 绝对通道（backdoor 0x5658），PS/2 相对流在 F4 开启流式上报后依然一个
 * 字节都不来（实测：6 条命令 ACK 全部正常、点击后输出缓冲零字节）——
 * 所以纯 PS/2 驱动在 VMware/VNC 上是死路。vmmouse 走轮询，不需要 IRQ，
 * 还顺带把"相对位移漂移"整个消掉了。
 *
 * 协议（源自 Linux drivers/input/mouse/vmmouse.c）：
 *   backdoor 调用：EAX=0x564D5868('VMXh') ECX=命令 EDX=0x5658 EBX=参数，
 *   执行 inl (%dx)；返回 EAX=状态，hypercall4 时 EBX/ECX/EDX 带数据。
 */
#define VMMOUSE_MAGIC       0x564D5868u
#define VMMOUSE_PORT        0x5658
#define VMMOUSE_CMD_DATA    39u   /* 读数据：EBX=项数，返回 EAX=状态 x=EBX y=ECX z=EDX */
#define VMMOUSE_CMD_STATUS  40u   /* 读队列状态：低 16 位 = 剩余字数 */
#define VMMOUSE_CMD_COMMAND 41u   /* 发子命令：EBX = 下列之一 */
#define VMMOUSE_ENABLE      0x45414552u
#define VMMOUSE_DISABLE     0x000000f5u
#define VMMOUSE_REQ_ABS     0x53424152u
#define VMMOUSE_VERSION_ID  0x3442554Au
#define VMMOUSE_ERR         0xffff0000u
#define VMMOUSE_REL_PACKET  0x00010000u
/* 按钮位（在 DATA 返回的状态字里，高有效）：
 *   0x20=左键  0x10=右键  0x08=中键（正好是 PS/2 标志字节的镜像序） */

static int vm_ok;                    /* vmmouse 存在且已开绝对模式 */

static u32 vm_hypercall(u32 cmd, u32 arg, u32 *bx_out, u32 *cx_out, u32 *dx_out)
{
    u32 ax, bx, cx, dx;
    __asm__ volatile("inl %%dx"
                     : "=a"(ax), "=b"(bx), "=c"(cx), "=d"(dx)
                     : "a"(VMMOUSE_MAGIC), "b"(arg), "c"(cmd), "d"(VMMOUSE_PORT)
                     : "memory");
    if (bx_out) *bx_out = bx;
    if (cx_out) *cx_out = cx;
    if (dx_out) *dx_out = dx;
    return ax;
}

/* 探测并启用绝对模式。失败（非 VMware / 被限制）返回 -1，走 PS/2。 */
static int vmmouse_probe(void)
{
    vm_hypercall(VMMOUSE_CMD_COMMAND, VMMOUSE_ENABLE, NULL, NULL, NULL);
    u32 st = vm_hypercall(VMMOUSE_CMD_STATUS, 0, NULL, NULL, NULL);
    if ((st & 0x0000ffffu) == 0) return -1;      /* 队列空：无设备 */
    u32 x, y, z;
    u32 ver = vm_hypercall(VMMOUSE_CMD_DATA, 1, &x, &y, &z);
    if (ver != VMMOUSE_VERSION_ID) return -1;
    vm_hypercall(VMMOUSE_CMD_COMMAND, VMMOUSE_REQ_ABS, NULL, NULL, NULL);
    return 0;
}

/* 非阻塞读绝对包。坐标是 0..0xFFFF 的归一化空间，按帧缓冲几何缩放；
 * 按钮位直接映射到 PS/2 同款位图（bit0 左 / bit1 右 / bit2 中）。 */
static void vmmouse_poll(void)
{
    for (int i = 0; i < 16; i++) {
        u32 st = vm_hypercall(VMMOUSE_CMD_STATUS, 0, NULL, NULL, NULL);
        if ((st & VMMOUSE_ERR) == VMMOUSE_ERR) return;
        if ((st & 0x0000ffffu) == 0) return;
        u32 x, y, z;
        u32 s = vm_hypercall(VMMOUSE_CMD_DATA, 4, &x, &y, &z);
        u32 w = fb_width(), h = fb_height();
        u32 nx = (u32)(((u64)x * (w ? w : 1)) >> 16);
        u32 ny = (u32)(((u64)y * (h ? h : 1)) >> 16);
        if (w && nx > w - 1) nx = w - 1;
        if (h && ny > h - 1) ny = h - 1;
        mx = nx;
        my = ny;
        mbtn = ((s & 0x20) ? 1u : 0u) |
               ((s & 0x10) ? 2u : 0u) |
               ((s & 0x08) ? 4u : 0u);
    }
}

/* 等待输入缓冲可写。返回 -1 表示超时（没有 8042 / 被固件挡住）。 */
static int ps2_wait_write(void)
{
    for (int i = 0; i < 100000; i++) {
        if (!(inb(PS2_STATUS) & PS2_ST_INPFULL)) return 0;
        cpu_relax();
    }
    return -1;
}

/* 等待输出缓冲有数据（带超时的读，避免把引导卡死在一条不存在的鼠标上）*/
static int ps2_wait_read(void)
{
    for (int i = 0; i < 100000; i++) {
        if (inb(PS2_STATUS) & PS2_ST_OUTFULL) return 0;
        cpu_relax();
    }
    return -1;
}

static void ps2_cmd(u8 c)
{
    if (ps2_wait_write() == 0) outb(PS2_CMD, c);
}

/* 往鼠标（AUX 口）发一个字节并等它的 0xFA(ACK)。
 *
 * 0xD4 的语义是"**下一个**写到 0x60 的字节送 AUX 口" —— 送完一个就失效，
 * 路由回到键盘。所以带参数的鼠标命令（0xE8 分辨率、0xF3 采样率）里，
 * **命令字节和它的参数字节各自都要带一次 D4 前缀**。
 *
 * ACK 为什么靠 IRQ 等：VMware 的 8042 状态位对鼠标字节不可用（见文件头），
 * 轮询 0x64 永远等不到。所以必须先挂好 IRQ12（mouse_init 里已做）再来发
 * 命令；中断把 ACK 推进环形缓冲，这里等计数变化。超时上限保证没有鼠标
 * 的真机不会把引导卡死 —— 只是没人回应，init 继续往下走。 */
static void mouse_byte(u8 c)
{
    ps2_cmd(CMD_WRITE_AUX);
    if (ps2_wait_write() == 0) outb(PS2_DATA, c);

    /* 首选轮询：VMware 鼠标字节到达时 st=0x35 —— bit0(OUTFULL) 置位，
     * 轮询可用（此前"bit0 不可靠"是误诊，0x14 是"无数据"的状态字）。
     * 兜底走 IRQ 等 ACK（真硬件若位不可靠时的后备路径）。 */
    if (ps2_wait_read() == 0) {
        (void)inb(PS2_DATA);
    } else {
        u64 flags = read_rflags();
        sti();
        u32 base = aux_w;
        for (u64 i = 0; i < 2000000 && aux_w == base; i++) cpu_relax();
        if (!(flags & 0x200)) cli();
    }
    aux_r = aux_w;                     /* 消费掉应答（和可能的积压） */
}

static void mouse_feed(u8 b)
{
    aux_rb[aux_w++ & 31] = b;          /* ACK 消费者（init）与状态机共用 */

    /* 首字节 bit3 恒为 1，是唯一的同步依据：一旦某字节不合规，说明中间
     * 丢过包，整个状态机复位等下一个真正的一号字节（不然会一直错位）。 */
    if (cyc == 0 && !(b & 0x08)) return;

    pkt[cyc++] = b;
    if (cyc < 3) return;
    cyc = 0;

    u8 f = pkt[0];
    if (f & 0xC0) return;            /* bit6/7：溢出，本包丢弃 */

    /* 符号位在**标志字节**里，不在数据字节里（数据字节是无符号的 8 位）。
     * 忘了这一步，"向左上移动"会被当成"+235 向右下"，指针瞬移到对角。 */
    int dx = (int)pkt[1] - ((f & 0x10) ? 256 : 0);
    int dy = (int)pkt[2] - ((f & 0x20) ? 256 : 0);
    /* PS/2 的 y 轴向上为正，屏幕向下为正。 */
    dy = -dy;

    u32 w = fb_width(), h = fb_height();
    int nx = (int)mx + dx;
    int ny = (int)my + dy;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    /* 夹到 w-1 / h-1（不是 w / h）：坐标是"像素下标"，取到 w 就越界了。
     * 没有帧缓冲时几何是 0，此时不夹取，坐标就只能是 0。 */
    if (w && nx > (int)w - 1) nx = (int)w - 1;
    if (h && ny > (int)h - 1) ny = (int)h - 1;
    if (!w) nx = 0;
    if (!h) ny = 0;
    mx = (u32)nx;
    my = (u32)ny;

    mbtn = (u32)(f & 0x07);
}

static void mouse_irq(void *arg)
{
    (void)arg;
    /* 读数据字节：不做状态位过滤（能进 IRQ12 就说明是 AUX 数据，
     * 合法性由首字节 bit3 同步位兜底）。 */
    mouse_feed(inb(PS2_DATA));
}

/* 非阻塞排水：sys_mouse 轮询侧顺手把 AUX 口积压的字节喂进状态机。
 * 这是真硬件上的保险路径（IRQ 丢了也不至于指针全哑）；VMware 上
 * VNC 的指针事件只进 vmmouse 绝对通道（见上节），PS/2 流本来就是静的。
 * 只吃 AUX 字节（bit5），键盘字节（IRQ1 的领地）一个都不碰。 */
void mouse_poll_drain(void)
{
    if (!mouse_ok) return;
    if (vm_ok) { vmmouse_poll(); return; }
    for (int i = 0; i < 16; i++) {
        u8 st = inb(PS2_STATUS);
        if (!(st & 0x01) || !(st & 0x20)) return;
        mouse_feed(inb(PS2_DATA));
    }
}

int mouse_ready(void) { return mouse_ok; }

void mouse_state(reynux_mouse *out)
{
    if (!out) return;
    out->x = mx;
    out->y = my;
    out->buttons = mbtn;
    out->_pad = 0;
}

void mouse_init(void)
{
    mouse_ok = 0;
    cyc = 0;
    mbtn = 0;

    /* 先探测 VMware vmmouse：VNC 的指针事件只进绝对通道（见上节注释），
     * 探测成功就把它作为主输入源；PS/2 序列照走（真机后备 + 无害）。 */
    vm_ok = (vmmouse_probe() == 0);
    kprintf("[mouse] vmmouse %s\n", vm_ok ? "active (absolute)" : "absent, PS/2 only");

    /* 指针从屏幕正中开始。放 (0,0) 的话用户第一眼会以为"鼠标没出来"
     * （左上角一个小箭头，和窗口边框糊在一起）。 */
    mx = fb_width()  ? fb_width()  / 2 : 0;
    my = fb_height() ? fb_height() / 2 : 0;

    /* 清空输出缓冲（键盘初始化时也清过，这里防的是"键盘还没起来"的时序）。
     * 只认标准 OUTFULL：VMware 的 bit4 是粘滞位，当数据标志会死循环。 */
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & PS2_ST_OUTFULL); i++)
        (void)inb(PS2_DATA);

    /* 打开 AUX 口（第二 PS/2 端口）*/
    ps2_cmd(CMD_ENABLE_AUX);

    /* 读-改-写 8042 配置字节（命令 0x20 读 / 0x60 写）。
     *
     * 各阶段的**位**（位 0/1 是"1 = 允许中断"，位 4/5 是"1 = 关掉设备时钟"，
     * 这两组的极性相反，是这张表最容易记反的地方）：
     *   bit0 = 1 → 允许键盘中断(IRQ1)          bit4 = 1 → 关掉键盘
     *   bit1 = 1 → 允许 AUX 中断(IRQ12)        bit5 = 1 → 关掉鼠标时钟
     *   bit6 = 1 → 打开 scancode set2→set1 翻译
     *
     * bit6 必须保持为 1：keyboard.c 的 scancode_to_ascii[] 是 **set 1** 表，
     * 而 on-the-wire 的 set-1 码正是 8042 翻译出来的。一旦把它清掉，键盘
     * 驱动收到的就是裸 set-2 字节，整张表全错位。
     * bit0 同理必须**置 1**（而不是清掉）—— 那是"允许中断"位，清了 IRQ1
     * 就没了，键盘在整个会话里一个键都进不来。
     */
    /* 读-改-写 8042 配置字节（命令 0x20 读 / 0x60 写）。
     *
     * 历史教训：这里原来直接发了 0x60 就开始等读 —— 0x60 的语义是
     * "下一个写 0x60 的字节是**新配置**"，它不产生任何输出，等待读
     * 必然超时，整个读-改-写被静默跳过（AUX 中断位从未写入过！）。
     * 读配置必须先发 0x20，配置字节才会出现在输出缓冲里。 */
    ps2_cmd(CMD_READ_CMD_BYTE);
    if (ps2_wait_read() == 0) {
        u8 cfg = inb(PS2_DATA);
        kprintf("[mouse] cfg byte was %02x\n", cfg);
        cfg |= 0x02;          /* 允许 AUX 中断（IRQ12）*/
        cfg |= 0x01;          /* 允许键盘中断（IRQ1）—— 别写成清零 */
        cfg &= (u8)~0x20;     /* 清 bit5：鼠标时钟不禁用 */
        cfg &= (u8)~0x10;     /* 清 bit4：键盘不禁用 */
        ps2_cmd(CMD_WRITE_CMD_BYTE);
        if (ps2_wait_write() == 0) outb(PS2_DATA, cfg);
    } else {
        kprintf("[mouse] config read timed out, aux irq may stay disabled\n");
    }

    /* 先放行 IRQ12，再发命令序列 —— mouse_byte 等 ACK 靠的就是中断
     * （VMware 的状态位读不出鼠标数据，见文件头与 PS2_ST 注释）。 */
    irq_register(12, mouse_irq, NULL);
    ioapic_mask(12, 0);

    mouse_byte(MOUSE_SET_DEFAULT);   /* 复位成默认参数 */
    mouse_byte(MOUSE_SET_RES);       /* 分辨率（参数 2 = 4 计数/毫米）*/
    mouse_byte(2);
    mouse_byte(MOUSE_SET_SAMPLE);    /* 采样率（参数 100 Hz）*/
    mouse_byte(100);
    mouse_byte(MOUSE_ENABLE_DATA);   /* 开始上报 */

    aux_r = aux_w;                     /* 丢弃 init 期间积累的应答/杂字节 */
    cyc = 0;
    mouse_ok = 1;
    kprintf("[mouse] PS/2 init done, pointer at %u,%u (irq12 unmasked)\n", mx, my);
}