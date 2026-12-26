/*
 * ReyNux Kernel — Intel 8254x（e1000）网卡驱动
 *
 * 选这个型号的理由：它是 VMware 显式支持的网卡之一
 * （.vmx 里写 `ethernet0.virtualDev = "e1000"` 就行），也是 QEMU 的默认
 * 网卡之一。虚拟化环境里"能指定型号"这一点的价值极高 —— 它把
 * "驱动到底对不对"和"虚拟硬件今天心情如何"彻底分开了：只要测试环境
 * 固定成 e1000，任何不通都必然是驱动或协议栈的问题。
 *
 * ------------------------------------------------------------ 硬件工作方式
 * 收：一片**描述符环**，每个描述符指向一个数据缓冲。
 *     软件预先填好缓冲地址并把"环尾指针"RDT 告诉硬件；硬件收到包就
 *     往后取一个描述符、把数据 DMA 进去、置 status.DD（descriptor done）。
 *     软件的职责是"看到 DD 就取走数据、清 DD、把 RDT 往前推"——
 *     推 RDT 这个动作才是"这个缓冲还给你了"。
 * 发：同样的环，但反过来：软件填地址+长度，把 TDT 往前推表示"这个给你发"。
 *     **必须保留缓冲的地址直到硬件置了 DD** —— 提前覆盖或释放，硬件就会
 *     DMA 到一块已经属于别人的内存里（现象是随机的内存损坏，极难查）。
 *
 * ------------------------------------------------------------ 四个真踩到的坑
 * 1) **CTRL.RST 之后必须等它自己清零才能碰任何寄存器**
 *    复位期间整个寄存器空间是没响应的（读回全 1）。写完 RST 立刻往下配，
 *    会把配置写进"还没准备好的设备"里，全部丢失，而代码看起来一切正常。
 *
 * 2) **环形描述符数组和缓冲必须物理连续且物理地址对齐**
 *    描述符环要求 16 字节对齐（硬件就是这么规定的），缓冲没有对齐要求但
 *    必须物理连续（每页 4KB 一个缓冲，天然满足）。
 *    用 kmalloc 拿到的内存**不一定**物理连续（内核堆是页级分配拼起来的），
 *    所以这里必须用 pmm_alloc_page() 逐页拿、并用 PHYS_TO_VIRT 当虚拟地址
 *    访问。这就是本驱动不做任何 kmalloc 的原因。
 *
 * 3) **中断和轮询可能同时进来，必须用 trylock 而不是 lock**
 *    定时器 tick 里的兜底轮询和网卡中断会调同一个收包函数。
 *    如果用 spin_lock，那么"中断打断了正在收包的定时器路径"就会
 *    永久自旋（中断上下文等一个被自己打断的上下文释放锁）。
 *    trylock 的语义是"别人在收就让给他" —— 因为收包循环会一直跑到环空，
 *    让出去不会漏包。
 *
 * 4) **IMC 要写全 1 清中断，而 IMS 是按位置位**
 *    这两个是"清"/"置"两套语义，写错一个就会出现"中断一次都没来"
 *    或者"中断疯狂来、清不掉"。一开始写成了 `write(IMS, 0xFFFFFFFF)`
 *    （想"全开"），实际是把所有位都打开了，包括那些我们没处理的
 *    错误中断 —— 于是设备进入"报警风暴"状态，主循环被中断淹没。
 */
#include "net_internal.h"
#include "reynux/pci.h"

/* ---------------------------------------------------------------- 寄存器 */
#define E1000_CTRL   0x0000
#define E1000_STATUS 0x0008
#define E1000_EECD   0x0010
#define E1000_ICR    0x00C0
#define E1000_IMS    0x00D0
#define E1000_IMC    0x00D8
#define E1000_RCTL   0x0100
#define E1000_TCTL   0x0400
#define E1000_TIPG   0x0410
#define E1000_MTA    0x5200      /* 128 × u32 组播过滤表 */
#define E1000_RAL    0x5400
#define E1000_RAH    0x5404
#define E1000_RDBAL  0x2800
#define E1000_RDBAH  0x2804
#define E1000_RDLEN  0x2808
#define E1000_RDH    0x2810
#define E1000_RDT    0x2818
#define E1000_TDBAL  0x3800
#define E1000_TDBAH  0x3804
#define E1000_TDLEN  0x3808
#define E1000_TDH    0x3810
#define E1000_TDT    0x3818

/* CTRL 位 */
#define CTRL_RST   BIT(26)
#define CTRL_SLU   BIT(6)        /* Set Link Up：某些 PHY 不给这一位就不协商 */
#define CTRL_PHY_RST BIT(31)

/* RCTL 位 */
#define RCTL_EN     BIT(1)
#define RCTL_UPE    BIT(3)       /* 单播混杂 */
#define RCTL_MPE    BIT(4)       /* 组播混杂 */
#define RCTL_BAM    BIT(15)      /* 接受广播 */
#define RCTL_SECRC  BIT(26)      /* 硬件去掉 4 字节 CRC */

/* TCTL 位 */
#define TCTL_EN     BIT(1)
#define TCTL_PSP    BIT(3)       /* Pad Short Packets */

/* 中断位 */
#define ICR_TXDW    BIT(0)       /* 发送描述符写完 */
#define ICR_LSC     BIT(2)       /* 链路状态变化 */
#define ICR_RXSEQ   BIT(3)
#define ICR_RXDMT0  BIT(4)
#define ICR_RXT0    BIT(7)       /* 接收定时器（有小包到达）*/
#define ICR_RXO     BIT(6)       /* 接收溢出 */

#define RING_RX     32
#define RING_TX     16
#define RX_BUF_SZ   2048

typedef struct PACKED e1000_rx_desc {
    u64 addr;
    u16 length;
    u16 checksum;
    u8  status;
    u8  errors;
    u16 special;
} e1000_rx_desc;

typedef struct PACKED e1000_tx_desc {
    u64 addr;
    u16 length;
    u8  cso;
    u8  cmd;
    u8  status;
    u8  css;
    u16 special;
} e1000_tx_desc;

#define RXD_STAT_DD  0x01
#define RXD_STAT_EOP 0x02
#define TXD_CMD_EOP  0x01
#define TXD_CMD_IFCS 0x02
#define TXD_CMD_RS   0x08
#define TXD_STAT_DD  0x01

typedef struct e1000_priv {
    netif *netif;
    volatile u8 *mmio;
    /* 描述符环：必须物理连续 → 用 pmm_alloc_page 逐页拿 */
    e1000_rx_desc *rx_ring;   paddr_t rx_ring_phys;
    paddr_t rx_buf[RING_RX];
    e1000_tx_desc *tx_ring;   paddr_t tx_ring_phys;
    paddr_t tx_buf[RING_TX];
    u32 tx_head, tx_tail;
    u32 rx_cur;               /* 下一个要检查的描述符下标 */
    spinlock lock;            /* 用 trylock，见文件头坑 3 */
    u32 irq_rx_count;
} e1000_priv;

static e1000_priv g_e1000;

#define REG(off) (*(volatile u32 *)(p->mmio + (off)))

/* ============================================================ MMIO 读写
 * 加一道内存屏障：网卡的寄存器写入是**有顺序要求**的（先填描述符、
 * 再推 TDT）。编译器把两次 MMIO 写重排会让硬件看到"指针先动、
 * 描述符还没填"—— 结果是硬件 DMA 到垃圾地址。 */
static inline void e1000_write(e1000_priv *p, u32 off, u32 v)
{
    __asm__ volatile("" ::: "memory");
    REG(off) = v;
    __asm__ volatile("" ::: "memory");
}

static inline u32 e1000_read(e1000_priv *p, u32 off)
{
    u32 v = REG(off);
    __asm__ volatile("" ::: "memory");
    return v;
}

/* ============================================================ 收包 */
static void e1000_rx_drain(e1000_priv *p)
{
    /* trylock 而不是 lock，见文件头坑 3 */
    if (!spin_trylock(&p->lock))
        return;

    u32 drained = 0;
    for (int guard = 0; guard < RING_RX * 2; guard++) {
        e1000_rx_desc *d = &p->rx_ring[p->rx_cur];
        if (!(d->status & RXD_STAT_DD))
            break;

        u32 len = d->length;
        if ((d->status & RXD_STAT_EOP) && len >= ETH_HDR_LEN &&
            len <= ETH_MAX_FRAME) {
            /* SECRC 已置位，所以 len 不含 CRC，可以整帧直接用。
             * 取的是**描述符里的地址**（d->addr）而不是环基址 ——
             * 每个描述符指向各自的缓冲，用环基址会让每一帧都读到同一个
             * 缓冲的内容（现象是"收到的包永远长一样"）。 */
            netif_rx(p->netif, PHYS_TO_VIRT(d->addr), len);
            drained++;
        } else if (len) {
            p->netif->rx_dropped++;
        }

        /* 归还描述符：清状态位、把 RDT 推到"我后面一个"。 */
        d->status = 0;
        e1000_write(p, E1000_RDT, p->rx_cur);
        p->rx_cur = (p->rx_cur + 1) % RING_RX;
    }
    spin_unlock(&p->lock);

    if (drained)
        net_note_irq_rx(drained);
}

/* 定时器兜底轮询入口 */
static void tx_reclaim(e1000_priv *p);

static void e1000_poll(netif *n)
{
    e1000_priv *p = (e1000_priv *)n->priv;
    if (!p) return;
    /* 轮询路径里也顺手清一下中断状态位：如果中断没接上，
     * 这些位会一直积着，某些实现会因此在"状态位已置位"时
     * 拒绝继续 DMA（表现为收一两个包之后彻底静默）。 */
    (void)e1000_read(p, E1000_ICR);
    e1000_rx_drain(p);
    tx_reclaim(p);          /* IRQ 没接上的卡：发完的描述符只能在这里回收 */
}

static void e1000_irq(void *arg)
{
    netif *n = arg;
    e1000_priv *p = (e1000_priv *)n->priv;
    if (!p) return;

    /* 读 ICR 会**清掉**所有已置位的中断位（这是 8254x 的语义）。 */
    u32 icr = e1000_read(p, E1000_ICR);
    (void)icr;

    /* 标记"当前在中断上下文"：ARP 解析要靠它决定"绝不能在这里等"。
     * 见 include/reynux/net.h 里 rx_in_irq 的说明。 */
    n->rx_in_irq = 1;
    e1000_rx_drain(p);
    n->rx_in_irq = 0;

    tx_reclaim(p);
}

/* 发送完成：把 tx_head 追上去。轮询与中断两条路共用 ——
 * 本卡的 IRQ line 寄存器是 255（没接），中断路径实际不会跑，
 * 全靠 e1000_poll 每个 tick 调这里。 */
static void tx_reclaim(e1000_priv *p)
{
    while (p->tx_head != p->tx_tail) {
        if (!(p->tx_ring[p->tx_head].status & TXD_STAT_DD))
            break;
        p->tx_head = (p->tx_head + 1) % RING_TX;
    }
}

/* ============================================================ 发包 */
static int e1000_transmit(netif *n, const void *frame, u32 len)
{
    e1000_priv *p = (e1000_priv *)n->priv;
    if (!p || len > ETH_MAX_FRAME) return REYNUX_EINVAL;

    u32 next = (p->tx_tail + 1) % RING_TX;
    if (next == p->tx_head) {
        /* 环满。先尝试回收一轮（可能中断还没来得及跑）。 */
        while (p->tx_head != p->tx_tail &&
               (p->tx_ring[p->tx_head].status & TXD_STAT_DD))
            p->tx_head = (p->tx_head + 1) % RING_TX;
        if (next == p->tx_head) {
            klog(7, "[e1000] tx ring FULL head=%u tail=%u dd=%02x TDH=%u\n",
                 p->tx_head, p->tx_tail,
                 p->tx_ring[p->tx_head].status,
                 e1000_read(p, E1000_TDH));
            return REYNUX_EBUSY;
        }
    }

    paddr_t buf = p->tx_buf[p->tx_tail];
    memcpy(PHYS_TO_VIRT(buf), frame, len);

    e1000_tx_desc *d = &p->tx_ring[p->tx_tail];
    d->addr = buf;
    d->length = (u16)len;
    d->cso = 0;
    /* RS 位让硬件在发完后置 status.DD —— 没有它我们就无从知道
     * 缓冲什么时候可以复用，只能靠"等很久"，那会显著降低吞吐。 */
    d->cmd = TXD_CMD_EOP | TXD_CMD_IFCS | TXD_CMD_RS;
    d->status = 0;

    /* 先填描述符、再推 TDT（屏障在 e1000_write 里）*/
    p->tx_tail = next;
    e1000_write(p, E1000_TDT, p->tx_tail);
    return 0;
}

/* ============================================================ 探测 */
static void e1000_read_mac(e1000_priv *p, u8 *mac)
{
    u32 ral = e1000_read(p, E1000_RAL);
    u32 rah = e1000_read(p, E1000_RAH);
    mac[0] = (u8)(ral & 0xFF);
    mac[1] = (u8)((ral >> 8) & 0xFF);
    mac[2] = (u8)((ral >> 16) & 0xFF);
    mac[3] = (u8)((ral >> 24) & 0xFF);
    mac[4] = (u8)(rah & 0xFF);
    mac[5] = (u8)((rah >> 8) & 0xFF);
}

static int e1000_setup_rings(e1000_priv *p)
{
    /* 描述符环必须物理连续：一页 4KB 装 32 个 16 字节描述符绰绰有余。 */
    paddr_t ring = pmm_alloc_zeroed();
    if (!ring) return REYNUX_ENOMEM;
    p->rx_ring_phys = ring;
    p->rx_ring = (e1000_rx_desc *)PHYS_TO_VIRT(ring);

    ring = pmm_alloc_zeroed();
    if (!ring) return REYNUX_ENOMEM;
    p->tx_ring_phys = ring;
    p->tx_ring = (e1000_tx_desc *)PHYS_TO_VIRT(ring);

    for (int i = 0; i < RING_RX; i++) {
        paddr_t b = pmm_alloc_zeroed();
        if (!b) return REYNUX_ENOMEM;
        p->rx_buf[i] = b;
        p->rx_ring[i].addr = b;
        p->rx_ring[i].status = 0;
    }
    for (int i = 0; i < RING_TX; i++) {
        paddr_t b = pmm_alloc_zeroed();
        if (!b) return REYNUX_ENOMEM;
        p->tx_buf[i] = b;
        p->tx_ring[i].addr = b;
        p->tx_ring[i].status = TXD_STAT_DD;   /* 标记为空闲 */
    }
    return 0;
}

int e1000_probe(void)
{
    const pci_dev *d = pci_find(PCI_VENDOR_INTEL, PCI_ANY_ID);
    /* 逐个候选找：82540EM(0x100E)、82545EM(0x100F)、82574L(0x10D3)、
     * 以及 VMware 的 e1000e 变体。不用"类代码=网卡"来选，因为
     * 那会挑到我们不支持的型号上去（比如 vmxnet3），然后驱动在
     * 一堆不认识的寄存器上乱写。 */
    static const u16 ids[] = { 0x100E, 0x100F, 0x10D3, 0x1015, 0x1004 };
    d = 0;
    for (u32 i = 0; i < ARRAY_SIZE(ids) && !d; i++)
        d = pci_find(PCI_VENDOR_INTEL, ids[i]);
    if (!d) return REYNUX_ENOENT;

    /* BAR0 是 MMIO 寄存器窗口（有的是 128KB，有的是 32KB）*/
    paddr_t mmio_phys = 0;
    u64 mmio_size = 0;
    for (int i = 0; i < 6; i++) {
        if (!d->bar[i].size || d->bar[i].is_io) continue;
        mmio_phys = d->bar[i].base;
        mmio_size = d->bar[i].size;
        break;
    }
    if (!mmio_phys) return REYNUX_ENOENT;

    klog(7, "[e1000] found %04x:%04x at %02x:%02x.%u bar0=%p size=%uKB irq=%u\n",
         d->vendor, d->device, d->bus, d->dev, d->func,
         (void *)mmio_phys, (u32)(mmio_size / 1024), d->irq);

    /* MMIO 必须显式映射进 HHDM。默认 HHDM 只铺到"物理内存"，
     * 而 BAR 落在 0xFEB00000 这类高地址 —— 那不在 RAM 范围内，
     * 页表里没有对应项，直接解引用就是 #PF。
     * 这个坑的表现是"一访问网卡寄存器就三重故障"，而地址看起来
     * 完全正常（0xFEB… 就是标准的 PCI BAR 地址）。 */
    if (vmm_map_mmio(mmio_phys, mmio_size) < 0) {
        klog(4, "[e1000] cannot map MMIO at %p\n", (void *)mmio_phys);
        return REYNUX_ENOMEM;
    }

    /* 命令寄存器：开 MMIO + bus-master。
     * bus-master 少了就是"中断照来、描述符状态位不更新、长度永远是 0"，
     * 见 include/reynux/pci.h 的说明。 */
    pci_enable_mmio(d);
    pci_enable_bus_master(d);

    e1000_priv *p = &g_e1000;
    memset(p, 0, sizeof(*p));
    p->mmio = (volatile u8 *)PHYS_TO_VIRT(mmio_phys);
    spin_init(&p->lock, "e1000");

    /* ---- 复位 ---- */
    e1000_write(p, E1000_IMC, 0xFFFFFFFF);      /* 先关所有中断 */
    u32 ctrl = e1000_read(p, E1000_CTRL);
    e1000_write(p, E1000_CTRL, ctrl | CTRL_RST);

    /* 等 RST 自己清零。**必须等**，见文件头坑 1。
     * 给 10ms 的上限：正常在微秒级完成，卡满说明设备不在那儿。 */
    int ok = 0;
    for (int i = 0; i < 1000; i++) {
        if (!(e1000_read(p, E1000_CTRL) & CTRL_RST)) { ok = 1; break; }
        time_delay_ms(1);
    }
    if (!ok) {
        klog(4, "[e1000] reset did not complete\n");
        return REYNUX_EIO;
    }

    e1000_write(p, E1000_IMC, 0xFFFFFFFF);      /* 复位可能重新打开中断，再关一次 */

    /* ---- MAC ---- */
    u8 mac[MAC_LEN];
    e1000_read_mac(p, mac);
    /* 全 0 或全 FF 说明 EEPROM 没被正确读取（有些虚拟机不烧 EEPROM）。
     * 用一个本地管理地址区（02:…）的随机 MAC 顶上，否则整个网段会
     * 因为"两台机器 MAC 相同"而出现各种诡异现象。 */
    if ((mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
         mac[3] == 0 && mac[4] == 0 && mac[5] == 0) ||
        (mac[0] == 0xFF && mac[1] == 0xFF && mac[2] == 0xFF)) {
        u64 r = net_now();
        mac[0] = 0x02;                        /* 本地管理位 + 单播 */
        mac[1] = (u8)(r & 0xFF);
        mac[2] = (u8)((r >> 8) & 0xFF);
        mac[3] = (u8)((r >> 16) & 0xFF);
        mac[4] = (u8)((r >> 24) & 0xFF);
        mac[5] = (u8)((r >> 32) & 0xFF);
        klog(4, "[e1000] EEPROM produced no MAC, using %02x:%02x:%02x:%02x:%02x:%02x\n",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    /* 写回接收地址过滤器（第 0 条 = 本机地址，RAH 的 bit31 = Address Valid）*/
    e1000_write(p, E1000_RAL, (u32)(mac[0] | (mac[1] << 8) |
                                   (mac[2] << 16) | ((u32)mac[3] << 24)));
    e1000_write(p, E1000_RAH, (u32)(mac[4] | (mac[5] << 8)) | BIT(31));

    /* 清组播过滤表（128 项）*/
    for (int i = 0; i < 128; i++)
        e1000_write(p, E1000_MTA + i * 4, 0);

    /* ---- 环 ---- */
    int rc = e1000_setup_rings(p);
    if (rc < 0) { klog(4, "[e1000] cannot allocate rings\n"); return rc; }

    e1000_write(p, E1000_RDBAL, (u32)(p->rx_ring_phys & 0xFFFFFFFF));
    e1000_write(p, E1000_RDBAH, (u32)(p->rx_ring_phys >> 32));
    e1000_write(p, E1000_RDLEN, RING_RX * sizeof(e1000_rx_desc));
    e1000_write(p, E1000_RDH, 0);
    /* RDT 指向"最后一个可用描述符"，也就是 RING_RX-1。
     * 写 0 的话硬件认为环是空的，**一个包都不会收** ——
     * 表现为"RCTL 开了、链路是 up、就是一个包都没有"，极难怀疑到这一行。 */
    e1000_write(p, E1000_RDT, RING_RX - 1);
    p->rx_cur = 0;

    e1000_write(p, E1000_TDBAL, (u32)(p->tx_ring_phys & 0xFFFFFFFF));
    e1000_write(p, E1000_TDBAH, (u32)(p->tx_ring_phys >> 32));
    e1000_write(p, E1000_TDLEN, RING_TX * sizeof(e1000_tx_desc));
    e1000_write(p, E1000_TDH, 0);
    e1000_write(p, E1000_TDT, 0);
    p->tx_head = p->tx_tail = 0;

    /* ---- 控制寄存器 ---- */
    /* RCTL：开接收 + 收广播 + 硬件去 CRC + 缓冲 2048。
     * 不置 UPE/MPE：我们不想要同网段别人的单播流量，
     * 那只会让协议栈对着别人的包做无谓处理。
     *
     * 【批4 诊断】VMnet8 实测：广播/组播照进、驱动/软件栈全好，
     * 唯独 dst == 本机 MAC 的完美过滤单播一帧都到不了 netif_rx。
     * 这里临时开 UPE 做鉴别实验：UPE 一开单播就到 → 仿真完美过滤的毛病
     * （软件层 netif_rx 本来就有 MAC 过滤兜底，UPE 不放过任何垃圾）；
     * 还不到 → 帧根本没出交换机，往 VMware 虚拟交换机方向查。 */
    e1000_write(p, E1000_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    kprintf("[e1000] RAL0=%08x RAH0=%08x RCTL=%08x\n",
            e1000_read(p, E1000_RAL), e1000_read(p, E1000_RAH),
            e1000_read(p, E1000_RCTL));
    /* TCTL：开发送 + 短包填充 + 碰撞参数（照 8254x 手册的推荐值）*/
    e1000_write(p, E1000_TCTL, TCTL_EN | TCTL_PSP | (0x10 << 4) | (0x40 << 8));
    e1000_write(p, E1000_TIPG, 0x0060200A);

    /* 链路拉起来。有些 PHY 不给 SLU 就不协商，链路永远 down。 */
    ctrl = e1000_read(p, E1000_CTRL);
    e1000_write(p, E1000_CTRL, ctrl | CTRL_SLU);

    /* ---- 注册到网络核心 ---- */
    netif *n = netif_register("eth0", mac, e1000_transmit, p, d->irq, d);
    if (!n) return REYNUX_ENOBUFS;
    p->netif = n;
    n->poll = e1000_poll;

    /* 链路状态：STATUS bit1 = Link Up */
    u32 st = e1000_read(p, E1000_STATUS);
    n->link_up = (st & BIT(1)) ? 1 : 0;
    klog(7, "[e1000] status=%08x link=%s\n", st, n->link_up ? "up" : "down");

    /* ---- 中断 ---- */
    /* 只打开我们真正处理的三类。写 IMS 是"按位置位"，
     * 不是"全开" —— 见文件头坑 4。 */
    if (d->irq && d->irq < 24) {
        irq_register(d->irq, e1000_irq, n);
        ioapic_mask(d->irq, 0);
        e1000_write(p, E1000_IMS, ICR_RXT0 | ICR_RXO | ICR_TXDW | ICR_LSC);
        klog(7, "[e1000] irq %u enabled\n", d->irq);
    } else {
        klog(4, "[e1000] no usable IRQ line (register says %u); "
                "relying on timer polling\n", d->irq);
    }

    return 0;
}
