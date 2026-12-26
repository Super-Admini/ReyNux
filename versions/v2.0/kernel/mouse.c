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

/* 命令字节（0x64 写） */
#define CMD_WRITE_CMD_BYTE 0x60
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

/* 往鼠标（AUX 口）发一个字节；吃掉它回的 0xFA(ACK)。
 *
 * 0xD4 的语义是"**下一个**写到 0x60 的字节送 AUX 口" —— 送完一个就失效，
 * 路由回到键盘。所以带参数的鼠标命令（0xE8 分辨率、0xF3 采样率）里，
 * **命令字节和它的参数字节各自都要带一次 D4 前缀**。
 * 只在命令字节前发一次的现象非常隐蔽：初始化每一句都"成功"（ACK 都收到
 * 了），参数却从键盘那条路跑了，鼠标一直卡在"等参数"状态不回报任何移动包
 * —— 屏幕上就是"指针完全不动"，而此时内核日志一片正常。
 */
static void mouse_byte(u8 c)
{
    ps2_cmd(CMD_WRITE_AUX);
    if (ps2_wait_write() == 0) outb(PS2_DATA, c);
    if (ps2_wait_read() == 0) (void)inb(PS2_DATA);   /* ACK */
}

static void mouse_irq(void *arg)
{
    (void)arg;
    u8 st = inb(PS2_STATUS);
    /* 输出缓冲里的字节未必是鼠标的：键盘和鼠标共用 0x60，键盘是先来的。
     * 不判 AUX 位就会把键盘的 scancode 当成鼠标包的第一个字节，指针从此
     * 按"键盘按键"乱跳 —— 这类故障看起来像"鼠标时不时抽一下"。 */
    if (!(st & PS2_ST_OUTFULL) || !(st & PS2_ST_AUX)) return;

    u8 b = inb(PS2_DATA);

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

    /* 指针从屏幕正中开始。放 (0,0) 的话用户第一眼会以为"鼠标没出来"
     * （左上角一个小箭头，和窗口边框糊在一起）。 */
    mx = fb_width()  ? fb_width()  / 2 : 0;
    my = fb_height() ? fb_height() / 2 : 0;

    /* 清空输出缓冲（键盘初始化时也清过，这里防的是"键盘还没起来"的时序）*/
    while (inb(PS2_STATUS) & PS2_ST_OUTFULL) (void)inb(PS2_DATA);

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
    ps2_cmd(CMD_WRITE_CMD_BYTE);
    if (ps2_wait_read() == 0) {
        u8 cfg = inb(PS2_DATA);
        cfg |= 0x02;          /* 允许 AUX 中断（IRQ12）*/
        cfg |= 0x01;          /* 允许键盘中断（IRQ1）—— 别写成清零 */
        cfg &= (u8)~0x20;     /* 清 bit5：鼠标时钟不禁用 */
        cfg &= (u8)~0x10;     /* 清 bit4：键盘不禁用 */
        ps2_cmd(CMD_WRITE_CMD_BYTE);
        if (ps2_wait_write() == 0) outb(PS2_DATA, cfg);
    }

    mouse_byte(MOUSE_SET_DEFAULT);   /* 复位成默认参数 */
    mouse_byte(MOUSE_SET_RES);       /* 分辨率（参数 2 = 4 计数/毫米）*/
    mouse_byte(2);
    mouse_byte(MOUSE_SET_SAMPLE);    /* 采样率（参数 100 Hz）*/
    mouse_byte(100);
    mouse_byte(MOUSE_ENABLE_DATA);   /* 开始上报 */

    /* 清掉刚才可能积在缓冲里的应答字节，再放行 IRQ12。
     * 顺序不能反：先登记中断，最后解屏蔽 —— 中间产生的字节由上面的
     * while 清掉，不然第一包会被残留的 0xFA 顶错位。 */
    while (inb(PS2_STATUS) & PS2_ST_OUTFULL) (void)inb(PS2_DATA);
    cyc = 0;

    irq_register(12, mouse_irq, NULL);
    ioapic_mask(12, 0);
    mouse_ok = 1;
    klog(7,"[mouse] PS/2 mouse on IRQ12, pointer at %u,%u\n", mx, my);
}