/*
 * ReyNux Kernel — 网络栈核心：接口注册、收发调度、校验和、自检
 *
 * 这个文件是网络栈的"第 2.5 层"：上面接着协议层，下面接着驱动。
 * 它要回答的是三个问题：
 *
 * 一、收包在哪个上下文里做？
 *   **在驱动发现包的那个上下文里同步做完**，不排队、不起工作线程。
 *   理由：排队就得有队列、有队列就得有唤醒策略，而在 IRQ 上下文里唤醒一个
 *   睡眠线程本身就是个雷（见 socket.c 的说明）。同步做完则整条收包路径只有
 *   很短的一段、全是纯计算，不需要睡眠。
 *   代价是收包路径**绝不能阻塞** —— 这是本栈的硬约定，所有协议处理函数都
 *   必须遵守（`arp_resolve` 用"丢弃 + 上层重试"换掉睡眠就是这个原因）。
 *
 * 二、中断没接上怎么办？
 *   必须有降级路径。PCI 的 interrupt_line 寄存器在很多机器上是不可信的
 *   （固件没填、或者 _PRT 路由跟它不一致），照着它注册 IRQ 就会"驱动看起来
 *   正常、就是永远收不到包"。所以：
 *     · 驱动先按 interrupt_line 注册中断
 *     · 同时每个 tick 都调 net_poll() 兜底收一遍
 *     · 如果"轮询收到了几十个包、中断一次都没来"，就打一行明确的告警并降频
 *   这样"中断坏掉"表现为"网络变慢"而不是"完全不通"，而且日志里说得清清楚楚。
 *
 * 三、多核怎么办？
 *   收包只在 CPU 0 上做（net_poll 里有 idx 检查，驱动中断也只投递给 BSP）。
 *   网卡的收包环是单生产者的：让两个 CPU 同时摸描述符就会出现"同一个包被
 *   投递两次"或"描述符被跳过"。把收包钉在一个 CPU 上是最简单的正确做法。
 *   发包仍可来自任意 CPU（每个 netif 的 tx_lock 串行化）。
 *
 * ------------------------------------------------------------- 接口编号约定
 *   回环接口 "lo" **排在最后**，真实网卡在前。这样 net_iface(0) 就是第一张
 *   真实网卡，"遍历所有网卡做 DHCP"之类的代码不必先跳过 lo。
 *   需要区分时用 net_hw_count()/net_hw_iface()。
 */
#include "net_internal.h"
#include "reynux/pci.h"

/* ============================================================ 全局状态 */
static netif  g_ifaces[NETIF_MAX];
static u32    g_nifaces;
static u32    g_nhw;               /* 其中前 g_nhw 个是真实网卡，其余是 lo */
static spinlock g_net_lock;

net_stats g_netstat;

/* 轮询 / 中断的收包计数，用于判定"中断是否真的在工作" */
static u32 g_poll_rx_total;
static u32 g_irq_rx_total;
static int g_irq_warned;
static u32 g_poll_div;
static u32 g_tick_ctr;

/* 自检用的 ping 结果槽（由 icmp_input 通过 net_ping_note_reply 回填）*/
static spinlock g_ping_lock;
static volatile u16 g_ping_want_seq;
static volatile int g_ping_got;
static volatile u64 g_ping_rtt_ns;
static volatile ip4_t g_ping_from;

/* 回环自检结果 */
static int   g_lo_ok;
static ip4_t g_lo_from;
static u16   g_lo_seq;

/* ============================================================ 校验和
 * RFC 1071。注意**分两段**：累加器（可能超过 16 位）与折叠取反。
 * 拆开的原因：传输层校验和要把"伪首部 + 报文"两段拼起来算，如果只有一个
 * "输入整段、输出 u16"的接口，就得先把两段 memcpy 到一块临时缓冲 ——
 * 那既慢又要求缓冲够大。用累加器可以边遍历边加，零拷贝。 */
u32 net_csum_acc(u32 sum, const void *data, u32 len)
{
    const u8 *p = data;
    /* 大端 16 位字：高位字节在前。**不能**直接按本机 u16 读 —— x86 是小端，
     * 直接读会把每个字的两个字节对调。算出来的校验和"看起来像对的"，
     * 但对端一律判错，典型症状是：抓包看结构完全正常、就是对端不回。 */
    while (len >= 2) {
        sum += ((u32)p[0] << 8) | (u32)p[1];
        p += 2;
        len -= 2;
    }
    if (len)
        sum += (u32)p[0] << 8;      /* 奇数长度：末字节当高位，低位补 0 */
    return sum;
}

u16 net_csum_fin(u32 sum)
{
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (u16)(~sum & 0xFFFF);
}

u16 net_checksum(const void *data, u32 len)
{
    return net_csum_fin(net_csum_acc(0, data, len));
}

/* ============================================================ 地址格式化 */
char *ip4_fmt(ip4_t ip, char *buf, u32 bufsz)
{
    if (!buf || bufsz < 16) return buf;
    u32 o = 0;
    for (int i = 0; i < 4; i++) {
        u8 v = ip4_oct(ip, i);
        if (v >= 100) buf[o++] = (char)('0' + v / 100);
        if (v >= 10)  buf[o++] = (char)('0' + (v / 10) % 10);
        buf[o++] = (char)('0' + v % 10);
        if (i != 3) buf[o++] = '.';
    }
    buf[o] = 0;
    return buf;
}

/* ============================================================ 接口注册 */
netif *netif_register(const char *name, const u8 *mac, netif_xmit_fn xmit,
                      void *priv, u32 irq, const void *pci)
{
    if (g_nifaces >= NETIF_MAX) return 0;
    netif *n = &g_ifaces[g_nifaces++];
    memset(n, 0, sizeof(*n));

    strncpy_safe(n->name, sizeof(n->name), name);
    memcpy(n->mac, mac, MAC_LEN);
    n->transmit = xmit;
    n->priv = priv;
    n->irq = irq;
    n->used = 1;
    n->link_up = 1;
    spin_init(&n->tx_lock, "net_tx");
    spin_init(&n->arp_lock, "net_arp");
    if (pci) {
        const pci_dev *d = pci;
        n->pci_bus = d->bus; n->pci_dev = d->dev; n->pci_func = d->func;
    }
    klog(7, "[net] %s registered mac=%02x:%02x:%02x:%02x:%02x:%02x irq=%u\n",
         n->name, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], irq);
    return n;
}

u32   net_iface_count(void) { return g_nifaces; }
netif *net_iface(u32 idx)   { return idx < g_nifaces ? &g_ifaces[idx] : 0; }
netif *net_iface_first(void) { return g_nhw ? &g_ifaces[0] : 0; }
u32   net_hw_count(void)    { return g_nhw; }
netif *net_hw_iface(u32 i)  { return i < g_nhw ? &g_ifaces[i] : 0; }

/* ============================================================ 发送 */
int netif_xmit(netif *n, const void *frame, u32 len)
{
    if (!n || !n->transmit) return REYNUX_EIO;
    if (len < ETH_HDR_LEN || len > ETH_MAX_FRAME) {
        n->tx_errors++;
        return REYNUX_EINVAL;
    }
    if (!n->link_up) {
        n->tx_errors++;
        return REYNUX_EIO;
    }

    int rc;
    if (n->is_loopback) {
        /* 回环口**不能**走 tx_lock —— 这是一处会真挂死的重入。
         *
         * 链条：ipv4_output → netif_xmit(lo) → loopback_xmit →
         *       netif_loopback_inject → netif_rx → ethernet_input →
         *       ipv4_input → icmp_input
         * 到这里收到的是一发 ICMP echo **request**，而 icmp_input 会**立刻
         * 回一发 echo reply** —— 那又是一次 ipv4_output → netif_xmit(lo)。
         *
         * tx_lock 是不可重入的自旋锁，第二次加锁会在同一个 CPU 上原地自旋
         * 到死；而 spin_lock_irqsave 已经关了中断，于是连时钟都停了。
         * 现象：纯内核自检卡在 "no physical NIC present" 之后一行不打印，
         * 虚拟机看着像"启动到一半死机"，且**没有任何 panic 输出** ——
         * 因为死的是自旋锁、不是异常，报错机制自己也被关掉了。
         *
         * 回环本身是纯软件路径、不进任何硬件队列，也没有跨 CPU 的共享描述符
         * 需要串行化，所以这把锁对回环本来就没有意义。深度也固定为 2
         * （只有"请求类"报文触发应答，应答不再产生应答），不会无限递归。 */
        rc = n->transmit(n, frame, len);
        if (rc == 0) {
            n->tx_packets++;
            n->tx_bytes += len;
        } else {
            n->tx_errors++;
        }
        return rc;
    }

    uptr f = spin_lock_irqsave(&n->tx_lock);
    rc = n->transmit(n, frame, len);
    spin_unlock_irqrestore(&n->tx_lock, f);

    if (rc == 0) {
        n->tx_packets++;
        n->tx_bytes += len;
    } else {
        n->tx_errors++;
    }
    return rc;
}

/* ============================================================ 接收 */
void netif_rx(netif *n, const void *frame, u32 len)
{
    if (!n || !frame || len < ETH_HDR_LEN)
        return;

    n->rx_packets++;
    n->rx_bytes += len;

    /* 批4 诊断插桩：VMnet8 上广播/组播照常进，但"发给本机的单播"从来没到过
     * 协议栈（ip rx 只涨过 DHCP 的两个广播包）。把到达 netif_rx 的纯单播帧
     * 打印出来，一锤定音是"交换机没投递 / 硬件没收"还是"软件过滤丢的"。
     * 上限 24 条，只走串口日志，不改变任何行为。 */
    {
        static u32 uc_logged;
        const u8 *f = frame;
        if (uc_logged < 24 && !(f[0] & 0x01)) {     /* bit0=0：纯单播目的地址 */
            uc_logged++;
            klog(7, "[net] unicast in: dst=%02x:%02x:%02x:%02x:%02x:%02x "
                    "src=%02x:%02x:%02x:%02x:%02x:%02x type=%04x len=%u\n",
                 f[0], f[1], f[2], f[3], f[4], f[5],
                 f[6], f[7], f[8], f[9], f[10], f[11],
                 ((unsigned)f[12] << 8) | f[13], (unsigned)len);
        }
    }

    /* 只认发给本机 MAC / 广播的帧。
     * 不做这个过滤的后果：在混杂模式下会把同网段其它机器的流量全收进来，
     * 然后每一帧都往上走一遍协议栈 —— 不致命，但会让我们对着别人的
     * IP 包回一堆"端口不可达"，也可能被当成攻击行为。 */
    const u8 *f = frame;
    static const u8 bcast[MAC_LEN] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    if (memcmp(f, bcast, MAC_LEN) != 0 && memcmp(f, n->mac, MAC_LEN) != 0) {
        /* 组播（首字节 bit0 = 1）本栈不使用，一并丢弃。 */
        if (!(f[0] & 0x01)) {
            n->rx_dropped++;
            return;
        }
    }

    ethernet_input(n, f, len);
}

void netif_loopback_inject(netif *n, const void *frame, u32 len)
{
    /* 回环：把帧原样再喂回输入路径。
     *
     * 会不会无限递归？不会。只有"请求类"报文才会触发应答
     * （echo request → echo reply、ARP request → ARP reply），
     * 而应答本身不再产生应答。深度固定为 2。
     *
     * 为什么不做成"直接在 ipv4_input 里特判 127.0.0.1"：
     * 那样回环路径就绕过了 ethernet_input 的分用，等于测的是另一条代码路径，
     * 自检通过也不代表真实收包路径是对的。这里走的是**和网卡一模一样**的路。 */
    netif_rx(n, frame, len);
}

/* ============================================================ 地址配置 */
int net_set_addr(netif *n, ip4_t ip, ip4_t mask, ip4_t gw)
{
    if (!n) return REYNUX_EINVAL;
    n->ip   = ip;
    n->mask = mask;
    n->gw   = gw;
    n->configured = (ip != IP4_NONE);
    if (n->configured)
        n->dhcp_state = 3;      /* bound */
    sock_on_addr_change(n);
    return 0;
}

void net_set_dns(netif *n, ip4_t dns)
{
    if (n) n->dns = dns;
}

/* ============================================================ 统计导出 */
/* 把一张接口的状态搬进 ABI 结构体。两个导出函数共用，避免"抄两遍之后
 * 某一遍忘了加新字段"这种典型的双份实现漂移。 */
static void net_fill_one(reynux_netif *o, const netif *n)
{
    memset(o, 0, sizeof(*o));
    memcpy(o->name, n->name, sizeof(o->name));
    memcpy(o->mac, n->mac, MAC_LEN);
    o->ip = n->ip; o->mask = n->mask; o->gw = n->gw; o->dns = n->dns;
    o->link_up = (u32)n->link_up;
    o->configured = (u32)n->configured;
    o->rx_packets = n->rx_packets; o->rx_bytes = n->rx_bytes;
    o->tx_packets = n->tx_packets; o->tx_bytes = n->tx_bytes;
    o->rx_dropped = n->rx_dropped; o->tx_errors = n->tx_errors;
}

u32 net_fill_iface(reynux_netif *out, u32 max)
{
    u32 n_out = 0;
    for (u32 i = 0; i < g_nifaces && n_out < max; i++)
        net_fill_one(&out[n_out++], &g_ifaces[i]);
    return n_out;
}

/* 按**索引**取单张接口（SYS_NETIF 用）。
 *
 * 为什么不复用 net_fill_iface(out, idx+1) 再取最后一项：那要调用方先在
 * 栈上开一个 VLA 大小的数组（idx 是用户给的任意值），既浪费又给了越界
 * 想象空间。一个 by-index 版本只有 4 行，边界检查一眼看得完。
 * 返回 0 成功，< 0 = 索引越界。 */
int net_fill_iface_idx(reynux_netif *out, u32 idx)
{
    if (!out || idx >= g_nifaces) return -1;
    net_fill_one(out, &g_ifaces[idx]);
    return 0;
}


void net_fill_stat(reynux_netstat *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->n_ifaces = g_nifaces;
    out->n_pci = pci_device_count();
    out->arp_hits     = (u32)atomic_load32(&g_netstat.arp_hits);
    out->arp_misses   = (u32)atomic_load32(&g_netstat.arp_misses);
    out->ip_rx        = (u32)atomic_load32(&g_netstat.ip_rx);
    out->ip_tx        = (u32)atomic_load32(&g_netstat.ip_tx);
    out->ip_bad       = (u32)atomic_load32(&g_netstat.ip_bad);
    out->icmp_rx      = (u32)atomic_load32(&g_netstat.icmp_rx);
    out->icmp_tx      = (u32)atomic_load32(&g_netstat.icmp_tx);
    out->udp_rx       = (u32)atomic_load32(&g_netstat.udp_rx);
    out->udp_tx       = (u32)atomic_load32(&g_netstat.udp_tx);
    out->tcp_rx       = (u32)atomic_load32(&g_netstat.tcp_rx);
    out->tcp_tx       = (u32)atomic_load32(&g_netstat.tcp_tx);
    out->tcp_retrans  = (u32)atomic_load32(&g_netstat.tcp_retrans);
    out->dhcp_state   = g_nhw ? g_ifaces[0].dhcp_state : 0;
}

/* ============================================================ 回环接口 */
static int loopback_xmit(netif *n, const void *frame, u32 len)
{
    netif_loopback_inject(n, frame, len);
    return 0;
}

static void loopback_register(void)
{
    static const u8 lo_mac[MAC_LEN] = {0x00,0x00,0x00,0x00,0x00,0x00};
    netif *n = netif_register("lo", lo_mac, loopback_xmit, 0, 0, 0);
    if (!n) return;
    n->is_loopback = 1;
    n->poll = 0;
    n->ip   = IP4_LOOPBACK;
    n->mask = IP4(255, 0, 0, 0);
    n->gw   = IP4_NONE;
    n->configured = 1;
    n->dhcp_state = 3;
}

/* ============================================================ 初始化 */
void net_init(void)
{
    spin_init(&g_net_lock, "net");
    spin_init(&g_ping_lock, "ping");
    g_nifaces = 0;
    g_nhw = 0;
    g_poll_div = 1;
    g_tick_ctr = 0;
    memset(&g_netstat, 0, sizeof(g_netstat));
    memset(g_ifaces, 0, sizeof(g_ifaces));

    /* 先扫 PCI：网卡驱动要靠它找到设备 */
    pci_init();

    /* socket 层要先于协议层就绪 —— 协议层收到包时立刻要用它查端口表 */
    sock_init();

    int found = 0;
    if (e1000_probe() == 0)  found++;
    if (rtl8139_probe() == 0) found++;

    /* 真实网卡登记完，把 g_nhw 定格；回环接口排在它们后面 */
    g_nhw = g_nifaces;
    loopback_register();

    if (!found)
        klog(4, "[net] no supported NIC found (%u PCI devices scanned); "
                "loopback-only\n", pci_device_count());
}

/* 定时器 tick 的入口。由 kernel/interrupts.c 的 LAPIC 定时器分支调用
 * （和 console_poll_serial 并列 —— 那里是全内核"每 tick 要做一次的杂事"
 * 唯一的汇合点）。
 *
 * 为什么挂在定时器上而不是起一个内核线程：
 *   · 内核线程要能被调度，而纯内核镜像在自检之后就进 idle 了，
 *     多一个常驻线程会让"空闲时 CPU 在做什么"变得不明确。
 *   · 协议定时任务（ARP 重试、TCP 重传、DHCP 超时）本来就该跟着
 *     系统 tick 走，它们的精度要求是毫秒级，不需要独立时基。
 *   · **最关键**：收包必须能兜底。网卡中断在有些机器上不可靠
 *     （PCI interrupt_line 不可信），定时器轮询是唯一的降级路径。
 *     挂在 tick 上保证"只要系统还活着，网络就还在收"。 */
void net_tick(void)
{
    if (!g_ifaces[0].used) return;      /* net_init 还没跑（开机早期）*/
    net_timer_tick();
}

/* ============================================================ 轮询 / 定时 */
/* 是否跑在收包 CPU 上。收包钉在 CPU 0，见文件头"三"。 */
static int net_on_rx_cpu(void)
{
    return this_cpu()->idx == 0;
}

void net_poll(void)
{
    if (!g_nhw) return;                 /* 只有 lo 时没什么可轮的 */
    if (!net_on_rx_cpu()) return;

    /* 降频：中断工作正常时不必每 tick 都去摸驱动；中断彻底没来时保持每 tick。 */
    g_tick_ctr++;
    if (g_irq_warned && g_poll_div > 1 && (g_tick_ctr % g_poll_div) != 0)
        return;

    u32 before = 0;
    for (u32 i = 0; i < g_nhw; i++)
        before += g_ifaces[i].rx_packets;

    for (u32 i = 0; i < g_nhw; i++) {
        netif *n = &g_ifaces[i];
        if (n->poll)
            n->poll(n);
    }

    u32 after = 0;
    for (u32 i = 0; i < g_nhw; i++)
        after += g_ifaces[i].rx_packets;
    if (after > before)
        g_poll_rx_total += after - before;

    /* "轮询一直收到包、中断一个都没来"→ 告警一次并降频。
     * 阈值取 32 是为了避开开机时序造成的误报：中断注册晚于第一包、
     * 或者 DHCP 的第一个包恰好落在中断使能之前，都会让计数短暂失衡。 */
    if (!g_irq_warned && g_poll_rx_total >= 32 && g_irq_rx_total == 0) {
        g_irq_warned = 1;
        g_poll_div = 8;
        kprintf("[net] warning: NIC interrupt never fired after %u polled "
                "packets; falling back to timer polling (slower)\n",
                g_poll_rx_total);
    }
}

void net_note_irq_rx(u32 count)
{
    g_irq_rx_total += count;
}

void net_timer_tick(void)
{
    if (!g_nifaces) return;
    if (!net_on_rx_cpu()) return;

    for (u32 i = 0; i < g_nhw; i++)
        arp_timer(&g_ifaces[i]);

    tcp_timer();
    dhcp_timer();
    sock_timer();
    net_poll();
}

/* ============================================================ ICMP ping */
static void ping_slot_arm(u16 seq)
{
    uptr f = spin_lock_irqsave(&g_ping_lock);
    g_ping_want_seq = seq;
    g_ping_got = 0;
    g_ping_rtt_ns = 0;
    spin_unlock_irqrestore(&g_ping_lock, f);
}

void net_ping_note_reply(u16 seq, ip4_t from, u64 rtt_ns)
{
    uptr f = spin_lock_irqsave(&g_ping_lock);
    if (seq == g_ping_want_seq) {
        g_ping_got = 1;
        g_ping_from = from;
        g_ping_rtt_ns = rtt_ns;
    }
    spin_unlock_irqrestore(&g_ping_lock, f);
}

/* 轮询一小段时间（同时推进协议定时器），给"等 ARP"这类短等待用。 */
static void net_pump(u64 ns)
{
    u64 t = net_now();
    while (net_now() - t < ns) {
        net_poll();
        net_timer_tick();
        time_delay_ms(1);
    }
}

/* 正常启动路径的网络引导。
 *
 * 为什么不直接跑 net_kernel_selftest：那是**纯内核构型**的专利 —— 它还要
 * 跑回环 TCP、ping 网关一整套（见 kernel_idle），在带 initrd 的正常启动里
 * 这些结果没人看，白白拖慢开机。这里只做一件事：有实网就 DHCP 拿地址，
 * 拿不到也不阻塞启动（用户随时可用 netinfo 诚实看到当前状态）。
 *
 * 调用位置：kmain 里 net_init 之后、smp_init 之前 —— 与"收包刻意钉在
 * CPU 0"的注释一致：此时 AP 还没上线，轮询收包必然落在 BSP。
 * 全程自轮询（net_pump，所以定义必须在它之后），不依赖中断与调度器，
 * 和开机自检同一条可靠性路径。 */
void net_bootstrap(void)
{
    netif *n = net_iface_first();
    if (!n) return;

    char b1[20], b2[20];
    if (!n->link_up) {
        kprintf("[net] %s: link down, DHCP skipped\n", n->name);
        return;
    }
    if (net_dhcp_start(n) < 0) {
        kprintf("[net] %s: DHCP could not start\n", n->name);
        return;
    }
    /* 正常情况 VMware/家用路由的 DHCP 在 1 秒内回 ACK；6 秒拿不到就放弃，
     * 让开机继续 —— 地址这东西，有就是有，没有不能装作有。 */
    u64 deadline = net_now() + 6000000000ULL;
    while (!n->configured && net_now() < deadline)
        net_pump(2000000ULL);           /* 2ms */

    if (!n->configured) {
        kprintf("[net] %s: no DHCP address after 6s (state=%d)\n",
                n->name, n->dhcp_state);
        return;
    }
    kprintf("[net] %s: ip=%s gw=%s\n",
            n->name, ip4_fmt(n->ip, b1, sizeof(b1)),
            ip4_fmt(n->gw, b2, sizeof(b2)));

    /* 开机探针：ping 一次网关。链路、ARP、单播收发是否健康，
     * 开机串口日志直接给结论 —— 不用为了验证再进系统敲命令。
     * 结果只用 kprintf 记录，不影响任何后续流程。 */
    {
        u32 ic0 = atomic_load32(&g_netstat.icmp_rx);
        long rtt = n->gw != IP4_NONE && n->gw != 0
                   ? net_ping(n->gw, 1, 2000000000ULL) : -1;
        char b3[20];
        ip4_fmt(n->gw, b3, sizeof(b3));
        if (rtt >= 0)
            kprintf("[net] probe ping %s: reply rtt=%u.%u ms (icmp rx +%u)\n",
                    b3, (unsigned)(rtt / 1000000ULL),
                    (unsigned)((rtt % 1000000ULL) / 100000ULL),
                    atomic_load32(&g_netstat.icmp_rx) - ic0);
        else
            kprintf("[net] probe ping %s: no reply (icmp rx +%u)\n",
                    b3, atomic_load32(&g_netstat.icmp_rx) - ic0);
    }
}

long net_ping_on(netif *n, ip4_t dst, u16 seq, u64 timeout_ns)
{
    if (!n || !n->configured) return -1;

    ping_slot_arm(seq);

    /* 先把 ARP 解出来。
     * 为什么必须等：第一次 ping 时 ARP 表是空的，如果不等 ARP 就发 ICMP，
     * 包会因为"下一跳 MAC 未知"被丢掉 —— 表现为"第一次 ping 超时、第二次才通"。
     * 这是这类实现最常见的假故障，所以这里显式把 ARP 解完再发。 */
    if (!n->is_loopback) {
        int resolved = 0;
        for (int i = 0; i < 25; i++) {
            u8 mac[MAC_LEN];
            if (arp_resolve(n, ipv4_route(n, dst), mac) == 0) { resolved = 1; break; }
            net_pump(50000000ULL);      /* 50ms */
        }
        if (!resolved) {
            /* ARP 解不出来还硬发 echo request，帧会带着垃圾目的 MAC 出门，
             * 必然石沉大海 —— 那不是"超时"，是"主机不可达"。诚实上报
             * EHOSTUNREACH，不让用户盯着一串注定 timeout 干猜。 */
            kprintf("[net] ping: ARP unresolved, echo not sent\n");
            return (long)REYNUX_EHOSTUNREACH;
        }
    }

    if (icmp_echo_request(n, dst, 0x524E, seq) < 0)   /* id = 'RN' */
        return -1;

    u64 deadline = net_now() + timeout_ns;
    for (;;) {
        if (g_ping_got)
            return (long)g_ping_rtt_ns;
        if (net_now() >= deadline)
            return -1;
        net_pump(1000000ULL);           /* 1ms */
    }
}

long net_ping(ip4_t dst, u16 seq, u64 timeout_ns)
{
    /* 目标是回环地址就挑 lo，否则挑第一张真实网卡 */
    netif *n = (ip4_oct(dst, 0) == 127) ? net_iface(net_hw_count())
                                        : net_iface_first();
    if (!n) return -1;
    return net_ping_on(n, dst, seq, timeout_ns);
}

/* ============================================================ 回环自检
 * 走 127.0.0.1 的**完整**协议栈：ICMP → IPv4 → 回环接口 → 以太分用 →
 * IPv4 → ICMP → 回来。
 *
 * 为什么要专门做这个而不是直接 ping 网关：
 *   实网不通时，"协议逻辑写错了"和"网卡/PCI/中断有问题"的现象**完全一样**
 *   —— 都是收不到回包。有这个测试就能把两者分开：
 *     回环通过 + 实网不通 ⇒ 问题在驱动/硬件/链路配置
 *     回环都不通过       ⇒ 问题在协议逻辑本身
 *   没有它，排查方向只能靠猜（而这两类问题的修法完全不相干）。 */
int net_loopback_selftest(void)
{
    netif *lo = net_iface(net_hw_count());
    if (!lo || !lo->is_loopback) return -1;

    g_lo_ok = 0;
    ping_slot_arm(0x0001);

    if (icmp_echo_request(lo, IP4_LOOPBACK, 0x4C4F, 0x0001) < 0)
        return -1;

    /* 回环是**同步**的：icmp_echo_request → ipv4_output → netif_xmit →
     * loopback_xmit → netif_rx → ethernet_input → ipv4_input → icmp_input →
     * 回一个 echo reply → 又走一遍 → 填进 ping 槽。
     * 全程没有排队、没有中断、没有睡眠，所以这里不需要等待，直接看结果。
     * 如果这里需要等，说明回环路径被做成了异步 —— 那本身就是个缺陷。 */
    if (g_ping_got && g_ping_from == IP4_LOOPBACK) {
        g_lo_ok = 1;
        g_lo_from = g_ping_from;
        g_lo_seq = 0x0001;
        return 0;
    }
    return -1;
}

int net_loopback_result(ip4_t *from, u16 *seq)
{
    if (from) *from = g_lo_from;
    if (seq)  *seq  = g_lo_seq;
    return g_lo_ok;
}

/* ============================================================ 开机自检
 * 纯内核构型的网络自检。**同步阻塞完成**（内部自己轮询硬件 + 推进定时器），
 * 因此可以从 kmain 直接调，不需要调度器、不需要中断、不需要内核线程。
 *
 * 这个设计是刻意的：自检要用在最早期、最不可靠的时刻，"能跑通"这件事本身
 * 不应该依赖被测对象（中断、调度）。所以它全程轮询。
 *
 * 返回：0 = 全通过；> 0 = 通过但有降级（返回降级项数）；< 0 = 关键失败。 */
int net_kernel_selftest(void)
{
    int degrade = 0;
    char b1[20], b2[20], b3[20], b4[20];

    /* ---- 1. 接口清单 ---- */
    kprintf("  [net] %u interface(s), %u PCI device(s)\n",
            g_nifaces, pci_device_count());

    if (!g_nhw) {
        kprintf("  [net] no physical NIC present -- skipping link tests\n");
        /* 把枚举到的 PCI 设备全列出来。没有这段，"没找到网卡"就是一句
         * 无法行动的结论：可能是虚拟机压根没接网卡、可能是型号内核没写
         * 驱动、也可能是 PCI 扫描本身错了 —— 三种情况的排查方向完全
         * 不同，现象却一模一样（都是"收不到包"）。
         * 列出 vendor:device + class 之后，至少能立刻分开"设备在不在"
         * 和"驱动认不认"：列表里有 8086:100f 却报 no NIC，就是驱动问题；
         * 列表里根本没有 class=02 的设备，就是虚拟机没接网卡。
         *
         * 特意打印成 4 位十六进制、而不是"%x"：PCI ID 是 16 位，
         * 少打前导零会让人把 0x100f 看成 0x100f 还是 0x010f 都要数一遍。 */
        u32 nd = pci_device_count();
        for (u32 i = 0; i < nd; i++) {
            const pci_dev *d = pci_device(i);
            if (!d) break;
            kprintf("  [net]   pci %02x:%02x.%u %04x:%04x class=%02x:%02x\n",
                    d->bus, d->dev, d->func, d->vendor, d->device,
                    d->class, d->subclass);
        }
        /* 没有网卡不是"失败"：虚拟机上没接网卡、或者用了不支持的型号，
         * 都属正常。回环测试仍然要跑通，因为它验证的是协议逻辑。 */
        degrade++;
    }

    for (u32 i = 0; i < g_nhw; i++) {
        netif *n = &g_ifaces[i];
        kprintf("  [net] %s: mac=%02x:%02x:%02x:%02x:%02x:%02x irq=%u%s\n",
                n->name, n->mac[0], n->mac[1], n->mac[2],
                n->mac[3], n->mac[4], n->mac[5], n->irq,
                n->link_up ? "" : " (link down)");
    }

    /* ---- 2. 回环协议自检（不依赖任何硬件）---- */
    ip4_t lf = 0; u16 ls = 0;
    if (net_loopback_selftest() == 0) {
        net_loopback_result(&lf, &ls);
        kprintf("  [net] loopback: ping 127.0.0.1 seq=%u from %s  OK\n",
                (unsigned)ls, ip4_fmt(lf, b1, sizeof(b1)));
    } else {
        kprintf("  [net] loopback: ping 127.0.0.1  FAILED "
                "(protocol stack broken -- this is not a hardware issue)\n");
        return -1;
    }

    /* ---- 2b. TCP 回环自检（同样不依赖硬件）----
     * 放在 DHCP 之前：它不需要地址，而且如果 TCP 状态机是坏的，后面那个
     * "连网关 80 端口"的测试一定也会失败 —— 先跑这个能把"TCP 坏了"和
     * "对端不理我们"彻底分开。 */
    int tcp_lb = net_selftest_tcp_loopback();
    if (tcp_lb == 0) {
        kprintf("  [net] loopback tcp: handshake + %uB echo over 127.0.0.1  OK\n",
                net_tcp_lb_bytes());
    } else {
        kprintf("  [net] loopback tcp: FAILED (step %d) "
                "(TCP state machine or socket layer broken)\n", tcp_lb);
        degrade++;
    }

    /* ---- 3. 实网：DHCP 拿地址 ---- */
    netif *n = net_iface_first();
    if (!n) {
        kprintf("  [net] no physical NIC -- link tests skipped\n");
        return degrade;
    }

    net_set_addr(n, IP4_NONE, IP4_NONE, IP4_NONE);
    if (net_dhcp_start(n) < 0) {
        kprintf("  [net] dhcp: could not start\n");
        return degrade + 1;
    }

    /* 有界等待：DHCP 正常在 1 秒内完成，给 6 秒余量。
     * 全程轮询，所以即使中断是坏的也能拿到地址。 */
    u64 deadline = net_now() + 6000000000ULL;
    while (!n->configured && net_now() < deadline)
        net_pump(2000000ULL);           /* 2ms */

    if (!n->configured) {
        kprintf("  [net] dhcp: no address after 6s (state=%d) -- "
                "link tests need a DHCP server on the segment\n",
                n->dhcp_state);
        return degrade + 1;
    }

    /* 四个 %s 就必须给四个缓冲。这里曾经只传了三个（b1/b2/b3）——
     * 于是 dns=%s 从栈上读到了一个**野指针**，打印出 "dns=V" 这种
     * 单个字符。它不崩、不报错，看起来像"DNS 地址解析出了个怪值"，
     * 很容易让人去查 DHCP 选项解析，而真因只是少传了一个参数。 */
    kprintf("  [net] dhcp: ip=%s mask=%s gw=%s dns=%s\n",
            ip4_fmt(n->ip, b1, sizeof(b1)),
            ip4_fmt(n->mask, b2, sizeof(b2)),
            ip4_fmt(n->gw, b3, sizeof(b3)),
            ip4_fmt(n->dns, b4, sizeof(b4)));

    /* ---- 4. 实网：ping 网关 ---- */
    if (n->gw != IP4_NONE) {
        long rtt = net_ping_on(n, n->gw, 0x0002, 2000000000ULL);
        char g[20];
        ip4_fmt(n->gw, g, sizeof(g));
        if (rtt >= 0)
            kprintf("  [net] ping %s: reply in %ld.%03ld ms  OK\n",
                    g, rtt / 1000000, (rtt / 1000) % 1000);
        else
            kprintf("  [net] ping %s: no reply (ICMP may be filtered; "
                    "not necessarily a bug)\n", g);
    }

    /* ---- 5. 端到端：TCP 连一次真实网段上的地址 ----
     *
     * 注意这一步**本身不构成"TCP 可用"的证据** —— 真正证明 TCP 状态机的是
     * 上面第 2b 步的回环测试。这一步只是顺带看看"经真实链路发一个 SYN
     * 出去会怎样"，而它的结果高度依赖网段上有没有对端：
     *   · 192.168.52.2:80 是 VMware NAT 网关自己的地址，它上面没有 HTTP
     *     服务，而且**通常连 RST 都不回**（对发往它自身的连接静默丢弃），
     *     所以 ETIMEDOUT 是这种环境下的正常结果，不是缺陷。
     *   · 真收到 RST（ECONNREFUSED）反而是好消息 —— 说明 SYN 出去了、
     *     对方的 RST 也回来了，一个完整来回被验证了。
     * 把这两种情况分开写清楚，读者才不会把"没有对端"误读成"我们坏了"。 */
    if (n->gw != IP4_NONE) {
        int rc = net_selftest_tcp(n);
        if (rc == 0) {
            kprintf("  [net] tcp: handshake with %s:80  OK\n",
                    ip4_fmt(n->gw, b1, sizeof(b1)));
        } else if (rc == REYNUX_ECONNREFUSED) {
            kprintf("  [net] tcp: %s:80 refused (RST received -- "
                    "full round trip verified)\n",
                    ip4_fmt(n->gw, b1, sizeof(b1)));
        } else if (rc == REYNUX_ETIMEDOUT) {
            kprintf("  [net] tcp: %s:80 no response (rc=%d) -- normal for a "
                    "NAT gateway with nothing listening\n",
                    ip4_fmt(n->gw, b1, sizeof(b1)), rc);
        } else {
            kprintf("  [net] tcp: %s:80 failed rc=%d\n",
                    ip4_fmt(n->gw, b1, sizeof(b1)), rc);
        }
    }

    return degrade;
}
