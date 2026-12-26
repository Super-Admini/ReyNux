/*
 * ReyNux Kernel — Realtek RTL8139 网卡驱动
 *
 * 为什么在有了 e1000 之后还要写这个：
 *   它覆盖的是另一半虚拟化环境 —— QEMU 的默认网卡（`-net nic` 不带 model
 *   参数时就是 rtl8139）、VirtualBox 的 "PCnet/RTL" 选项、以及很多真机上的
 *   老网卡。有了它，"换一台虚拟机就跑不起来"的概率显著下降。
 *
 * 它在结构上和 e1000 差别很大，主要三点（这也是它更简单的原因）：
 *   1) **寄存器在 I/O 端口空间**（用 in/out 访问），不是 MMIO。
 *      所以不需要 vmm_map_mmio，也不需要担心 BAR 高地址没被映射。
 *   2) **收包是一块环形缓冲**，不是描述符环。硬件自己往里填，
 *      软件靠 CAPR（读指针）和 CBR（硬件写指针）的差来判断有多少可取。
 *      这省掉了描述符管理，代价是缓冲必须**物理连续**（见下）。
 *   3) **发包只有 4 个固定槽位**（TSAD/TSADDR 寄存器对），没有环。
 *      软件填地址+长度，硬件发完置 TOK。所以这里的做法是
 *      "选一个空闲槽 → 填 → 等 TOK"，槽位不够就报 EBUSY。
 *
 * ------------------------------------------------------------------ 两个坑
 * 1) **收包缓冲必须物理连续，跨度是 8KB + 16 + 1500**
 *    8KB 是主缓冲（RCR 里的 RBLEN 决定，本驱动用 8KB），
 *    16 是"环回写到开头"时能覆盖的头部长度，
 *    1500 是一个包的最大长度。
 *    所以需要 ~9.7KB → 分配 3 个物理连续页（12KB）。
 *    用 kmalloc 会拿到不连续的页，现象是"包收到一半变成垃圾"。
 *
 * 2) **CAPR 的低两位必须清零，而且要和"当前缓冲偏移"差 16（模 8KB）**
 *    这是 8139 最著名的怪异之处：CAPR 应该写成 `(读偏移 - 16) & ~3`，
 *    而不是"读偏移"。写成读偏移本身，硬件会认为后面 16 字节还没写完，
 *    于是某个时刻开始所有包都读不到 —— 而且是在跑了几个包**之后**才发生，
 *    极难定位。
 */
#include "net_internal.h"
#include "reynux/pci.h"

/* 寄存器（I/O 端口偏移）*/
#define R_IDR0      0x00
#define R_TSD0      0x10       /* 4 个发送状态，间隔 4 字节 */
#define R_TSAD0     0x20       /* 4 个发送地址，间隔 4 字节 */
#define R_RBSTART   0x30
#define R_CMD       0x37
#define R_CAPR      0x38
#define R_CBR       0x3A
#define R_IMR       0x3C
#define R_ISR       0x3E
#define R_RCR       0x44
#define R_TCR       0x40
#define R_CFG9346   0x50

/* CMD 位 */
#define CMD_RST     BIT(4)     /* 软复位（自清）*/
#define CMD_RX_EN   BIT(3)
#define CMD_TX_EN   BIT(2)

/* ISR / IMR 位 */
#define ISR_ROK     BIT(0)     /* 收包 OK */
#define ISR_RER     BIT(1)
#define ISR_TOK     BIT(2)     /* 发包 OK */
#define ISR_TER     BIT(3)
#define ISR_RXOVW   BIT(4)
#define ISR_FOVW    BIT(6)

/* TSD 位 */
#define TSD_SIZE_MASK 0x1FFF
#define TSD_TOK       BIT(15)
#define TSD_TUN       BIT(14)

#define RX_RING_SZ   8192
/* 一个包最大 1518（含 CRC），要占的上界；再留 16 字节的环回覆盖区 */
#define RX_BUF_TOTAL (RX_RING_SZ + 16 + 2048)
#define RX_PAGES     3

typedef struct rtl8139_priv {
    netif *netif;
    u16   io;                 /* I/O 端口基址 */
    u8   *rx_buf;             /* 物理连续缓冲的虚拟地址 */
    paddr_t rx_phys;
    u32   rx_off;             /* 当前读偏移（在 8KB 环内）*/
    int   tx_slot;
    spinlock lock;
} rtl8139_priv;

static rtl8139_priv g_rtl;

/* 寄存器访问宏。**参数里显式带上 p** 而不是靠"p 在作用域里"：
 * 后者在宏展开进别的函数（比如把某段逻辑抽成辅助函数）时会静默
 * 引用到错误的 p —— 编译期不报错，运行期读写的是别人的网卡。 */
#define RIN(p, off)      inb((u16)((p)->io + (off)))
#define ROUT(p, off, v)  outb((u16)((p)->io + (off)), (v))
#define RINW(p, off)     inw((u16)((p)->io + (off)))
#define ROUTW(p, off, v) outw((u16)((p)->io + (off)), (v))
#define RINL(p, off)     ind((u16)((p)->io + (off)))
#define ROUTL(p, off, v) outd((u16)((p)->io + (off)), (v))

/* ============================================================ 收包 */
static void rtl_rx_drain(rtl8139_priv *p)
{
    if (!spin_trylock(&p->lock))
        return;

    u32 drained = 0;
    for (int guard = 0; guard < 64; guard++) {
        /* CBR 是硬件写指针。它等于读偏移说明没有新数据。 */
        /* CBR 是 16 位寄存器，用 inb 只读到低 8 位：读偏移一旦 >= 256，
         * 判空条件永远不成立，旧包会被反复投递。 */
        u32 cbr = (u32)RINW(p, R_CBR) & 0x1FFF;
        if (cbr == p->rx_off)
            break;

        u8 *hdr = p->rx_buf + p->rx_off;
        u16 status = (u16)(hdr[0] | (hdr[1] << 8));
        u16 length = (u16)(hdr[2] | (hdr[3] << 8));

        if (!(status & 1)) break;               /* ROK 位没置：还没写完 */
        if (length < 4 || length > 1600) {
            /* 长度荒唐 → 硬件状态错乱，复位读指针重新同步。 */
            p->rx_off = 0;
            ROUT(p, R_CAPR, 0);
            break;
        }

        u32 pkt = length - 4;                   /* 去掉 4 字节 CRC */
        if (pkt >= ETH_HDR_LEN && pkt <= ETH_MAX_FRAME)
            netif_rx(p->netif, hdr + 4, pkt);
        else
            p->netif->rx_dropped++;
        drained++;

        /* 前进到下一个包（4 字节对齐），然后回绕。
         * 回绕时要考虑"包跨越 8KB 边界"的情况：8139 会把超出部分
         * 从缓冲开头继续写，所以读到末尾要拼开头那一截 ——
         * 上面 +16 的额外空间就是为这个准备的，READ 的时候自动连续。 */
        p->rx_off = (p->rx_off + length + 4 + 3) & ~3u;
        p->rx_off %= RX_RING_SZ;

        /* CAPR 写入的是 (读偏移 - 16)，低 2 位清零。见文件头坑 2。 */
        u32 capr = (p->rx_off + RX_RING_SZ - 16) % RX_RING_SZ;
        ROUT(p, R_CAPR, (u8)(capr & 0xFF));
        ROUT(p, R_CAPR + 1, (u8)((capr >> 8) & 0xFF));
    }
    spin_unlock(&p->lock);

    if (drained) net_note_irq_rx(drained);
}

static void rtl_poll(netif *n)
{
    rtl8139_priv *p = (rtl8139_priv *)n->priv;
    if (!p) return;
    (void)RIN(p, R_ISR);        /* 读 ISR 清状态 */
    rtl_rx_drain(p);
}

static void rtl_irq(void *arg)
{
    netif *n = arg;
    rtl8139_priv *p = (rtl8139_priv *)n->priv;
    if (!p) return;

    u16 isr = RIN(p, R_ISR);
    (void)RIN(p, R_ISR);        /* 再读一次确保清干净 */

    if (isr & (ISR_ROK | ISR_RXOVW | ISR_FOVW)) {
        n->rx_in_irq = 1;
        rtl_rx_drain(p);
        n->rx_in_irq = 0;
    }
}

/* ============================================================ 发包 */
static int rtl_transmit(netif *n, const void *frame, u32 len)
{
    rtl8139_priv *p = (rtl8139_priv *)n->priv;
    if (!p || len > ETH_MAX_FRAME) return REYNUX_EINVAL;

    /* 找一个已经发完的槽位（TOK 置位）*/
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        u32 tsd = RINL(p, R_TSD0 + i * 4);
        if (tsd & TSD_TOK) { slot = i; break; }
    }
    if (slot < 0) {
        /* 四个槽都在发：直接重试一次再放弃。
         * 8139 没有发送完成中断之外的等待手段，而我们的 transmit 是在
         * 持 tx_lock 的上下文里调用的，不能在这里睡。返回 EBUSY 让
         * 上层（ARP/TCP）走它自己的重试逻辑。 */
        for (int i = 0; i < 4; i++) {
            if (RINL(p, R_TSD0 + i * 4) & TSD_TOK) { slot = i; break; }
        }
        if (slot < 0) return REYNUX_EBUSY;
    }

    /* 8139 的发送缓冲同样是"硬件 DMA 读"的，所以**不能用栈上的 frame**
     * —— 那个地址是内核栈的虚拟地址，物理上对硬件来说没有意义。
     * 必须先把数据拷进一块物理连续的缓冲，再把它的**物理地址**写给硬件。
     * 这里复用收包缓冲的尾部空间（RX_BUF_TOTAL - RX_RING_SZ >= 2064 字节
     * 是留给包回绕的，不能占）。所以单独分配一块发送缓冲。 */
    static u8 *tx_buf;                  /* 延迟分配（只在第一次发送时用）*/
    static paddr_t tx_phys;
    if (!tx_buf) {
        paddr_t pg = pmm_alloc_zeroed();
        if (!pg) return REYNUX_ENOMEM;
        tx_phys = pg;
        tx_buf = (u8 *)PHYS_TO_VIRT(pg);
    }
    if (len > PAGE_SIZE) return REYNUX_EINVAL;
    memcpy(tx_buf, frame, len);

    ROUTL(p, R_TSAD0 + slot * 4, (u32)tx_phys);
    /* 写长度**必须最后做**：这一写就是"开始发送"的触发。
     * 先写长度再写地址的话，硬件会用上一次的地址发这一帧。 */
    ROUTL(p, R_TSD0 + slot * 4, len & TSD_SIZE_MASK);
    return 0;
}

/* ============================================================ 探测 */
int rtl8139_probe(void)
{
    const pci_dev *d = pci_find(PCI_VENDOR_REALTEK, 0x8139);
    if (!d) d = pci_find(PCI_VENDOR_REALTEK, 0x8136);   /* 8136 兼容 8139 寄存器 */
    if (!d) return REYNUX_ENOENT;

    paddr_t base_io = 0;
    for (int i = 0; i < 6; i++) {
        if (d->bar[i].is_io && d->bar[i].size) { base_io = d->bar[i].base; break; }
    }
    if (!base_io) return REYNUX_ENOENT;
    if (base_io + 0x100 > 0x10000) return REYNUX_ENOENT;   /* I/O 空间只有 64K */

    pci_enable_io(d);
    pci_enable_bus_master(d);

    rtl8139_priv *p = &g_rtl;
    memset(p, 0, sizeof(*p));
    p->io = (u16)base_io;
    spin_init(&p->lock, "rtl8139");

    /* 收包缓冲：必须物理连续，见文件头坑 1。 */
    paddr_t buf = pmm_alloc_pages(RX_PAGES);
    if (!buf) return REYNUX_ENOMEM;
    p->rx_phys = buf;
    p->rx_buf = (u8 *)PHYS_TO_VIRT(buf);
    memset(p->rx_buf, 0, RX_PAGES * PAGE_SIZE);

    /* ---- 复位 ---- */
    ROUT(p, R_CFG9346, 0xC0);       /* 解锁配置寄存器（不改这个就不能复位）*/
    ROUT(p, R_CMD, CMD_RST);
    for (int i = 0; i < 1000; i++) {
        if (!(RIN(p, R_CMD) & CMD_RST)) break;
        time_delay_ms(1);
    }
    ROUT(p, R_CFG9346, 0x00);       /* 锁回去（正常操作模式）*/

    /* ---- 读 MAC（IDR0..5，按字节）**/
    u8 mac[MAC_LEN];
    for (int i = 0; i < MAC_LEN; i++)
        mac[i] = RIN(p, R_IDR0 + i);

    if (mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
        mac[3] == 0 && mac[4] == 0 && mac[5] == 0) {
        u64 r = net_now();
        mac[0] = 0x02;
        mac[1] = (u8)(r & 0xFF);
        mac[2] = (u8)((r >> 8) & 0xFF);
        mac[3] = (u8)((r >> 16) & 0xFF);
        mac[4] = (u8)((r >> 24) & 0xFF);
        mac[5] = (u8)((r >> 32) & 0xFF);
    }

    /* ---- 配置 ---- */
    ROUTL(p, R_RBSTART, (u32)p->rx_phys);
    /* RCR：AB(接受广播) | AM(接受组播) | WRAP(环回) | RBLEN=11b(8KB) |
     *      MXDMA=111b(不限) | 接受物理匹配 + 广播 */
    ROUTL(p, R_RCR, BIT(0) | BIT(3) | BIT(1) | (0x7 << 8));
    /* TCR：IFG 标准 | MXDMA 不限 */
    ROUTL(p, R_TCR, (0x3 << 8));

    p->rx_off = 0;
    ROUT(p, R_CAPR, 0);
    ROUT(p, R_CAPR + 1, 0);

    /* ---- 注册 ---- */
    netif *n = netif_register("eth0", mac, rtl_transmit, p, d->irq, d);
    if (!n) return REYNUX_ENOBUFS;
    p->netif = n;
    n->poll = rtl_poll;

    /* ---- 中断 + 开收发 ---- */
    if (d->irq && d->irq < 24) {
        irq_register(d->irq, rtl_irq, n);
        ioapic_mask(d->irq, 0);
        /* IMR：只开收包完成/溢出/发包完成 */
        outw((u16)(p->io + R_IMR), ISR_ROK | ISR_RXOVW | ISR_FOVW | ISR_TOK);
    } else {
        outw((u16)(p->io + R_IMR), 0);
        klog(4, "[rtl8139] no usable IRQ (register says %u), polling only\n",
             d->irq);
    }
    ROUT(p, R_CMD, CMD_RX_EN | CMD_TX_EN);

    klog(7, "[rtl8139] at io=%04x mac=%02x:%02x:%02x:%02x:%02x:%02x irq=%u\n",
         p->io, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], d->irq);
    return 0;
}
