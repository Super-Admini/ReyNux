/*
 * ReyNux Kernel — 以太网链路层 + ARP
 *
 * 这一层做两件事：
 *   1) 把以太头拼上/剥掉，按 EtherType 把载荷分给 ARP 或 IPv4
 *   2) ARP 解析：把 IPv4 地址换成 MAC 地址
 *
 * ---------------------------------------------------------- ARP 的设计取舍
 * ARP 的本质是"发一个问题，等一个回答"，天然是异步的。有两条实现路线：
 *
 *   A. 阻塞式：arp_resolve 发请求，然后睡眠等回包。
 *      上层调用起来最舒服（`mac = arp(ip)` 直接拿到结果），但要求调用者
 *      **可以睡眠**。而收包路径（IRQ 上下文）里也要回 ARP，那里绝不能睡。
 *      于是要么把收包挪出 IRQ，要么给 arp_resolve 加两套语义 —— 两条
 *      都会把复杂度扩散到整个栈。
 *
 *   B. 非阻塞式：arp_resolve 查表，命中就返回 MAC，未命中就**发一个请求
 *      然后立刻返回失败**，让上层把包丢掉、过一会儿重发。
 *
 * 本实现选 B 作为**协议层的行为约定**，但在进程上下文里额外允许一次短等待：
 *   · 在中断上下文（netif->rx_in_irq）→ 纯 B：发请求，返回 -EAGAIN，绝不阻塞
 *   · 在进程/内核线程上下文        → 发请求后最多轮询 200ms 等回包
 * 这样"用户态 sendto 第一包就成功"和"中断路径绝不睡眠"两个要求同时满足，
 * 而且两者的行为差异被收敛在**一个函数里的一个判断**，不是两套代码。
 *
 * 为什么不做 ARP 等待队列（把待发包存起来，回包后统一重发）：
 *   队列要有超时、要有容量上限、要有"上层已经放弃但队列还在重发"的清理，
 *   而这些状态全在收包上下文的临界区里。用"丢弃 + 上层重试"能在 TCP
 *   （本来就有重传）和 UDP（调用方自然重试）下都成立，代价只是首个包可能
 *   丢一次 —— 而首个包本来就经常丢，协议设计早就容忍了这一点。
 *
 * ------------------------------------------------------- 学到的两个坑（记下）
 * 1) ARP 请求的以太目的地址必须是**广播**（ff:ff:ff:ff:ff:ff），
 *    不是接收方的 MAC —— 因为我们恰恰是不知道对方 MAC 才发 ARP 的。
 *    曾经写成"填对方 MAC"，结果是在 fill 阶段就得先知道 MAC，
 *    逻辑上是个循环，运行期则表现为请求永远发不出去（因为无从填起）。
 * 2) ARP 表里的 IP 必须用 ip4_t 存、用 ip4_get/ip4_put 搬，不能按 u32
 *    直接比 —— 见 net.h 关于字节序的说明。这里曾把报文里的 4 字节直接
 *    塞进 u32 比较，于是"表里存的是 10.0.2.2、报文里是 2.2.0.10"，
 *    永远不命中，每次都要重新 ARP。
 */
#include "net_internal.h"

/* 以太头 */
typedef struct PACKED eth_hdr {
    u8  dst[MAC_LEN];
    u8  src[MAC_LEN];
    u16 type;                 /* 网络字节序 */
} eth_hdr;

#define ETH_HDR_SZ 14

/* ARP 报文（以太网/IPv4 下 28 字节；之后是填充）*/
typedef struct PACKED arp_pkt {
    u16 htype;                /* 1 = 以太网 */
    u16 ptype;                /* 0x0800 = IPv4 */
    u8  hlen;                 /* 6 */
    u8  plen;                 /* 4 */
    u16 oper;                 /* 1 = request, 2 = reply */
    u8  sha[MAC_LEN];         /* sender hardware */
    u8  spa[4];               /* sender protocol */
    u8  tha[MAC_LEN];         /* target hardware */
    u8  tpa[4];               /* target protocol */
} arp_pkt;

static const u8 MAC_BCAST[MAC_LEN] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
static const u8 MAC_ZERO[MAC_LEN]  = {0,0,0,0,0,0};

/* ARP 表项有效期。定得比较长（5 分钟）是有意的：
 * 表项过期只会让我们多发一个 ARP 请求，而表项**太短**则会在高频通信下
 * 制造大量 ARP 流量（每个包都要先 ARP）。VMware 的虚拟网络对 ARP 广播
 * 没有限速，但真机上的交换机可能有广播抑制。 */
#define ARP_TTL_NS       (300ULL * 1000000000ULL)
#define ARP_RETRY_NS     (1000000000ULL)      /* 未命中时 1 秒重试 */
#define ARP_MAX_TRIES    5

/* ============================================================ 发送 */
int ethernet_output(netif *n, const u8 *dst_mac, u16 ethertype,
                    const void *payload, u32 len)
{
    if (!n) return REYNUX_EINVAL;
    if (len > ETH_MTU) return REYNUX_EINVAL;      /* 不做 IP 分片，见 ipv4.c */

    u8 buf[ETH_MAX_FRAME];
    eth_hdr *h = (eth_hdr *)buf;
    memcpy(h->dst, dst_mac, MAC_LEN);
    memcpy(h->src, n->mac, MAC_LEN);
    be16_put(&h->type, ethertype);
    memcpy(buf + ETH_HDR_SZ, payload, len);

    u32 total = ETH_HDR_SZ + len;
    /* 不足 60 字节要补齐：60 是"以太网最小帧"（不含 FCS），
     * 不够的部分由硬件补零。软件补一次更保险 —— 某些虚拟交换机
     * 会把短帧直接当 runt 丢掉。ARP 请求只有 42 字节，必然走到这条分支。
     * （2026-10-07 曾把 pad 提到 400 做帧长鉴别实验：VMnet 上行丢帧的
     * 根因在宿主机侧而非帧长，见 project_memory —— 实验代码已恢复。）*/
    if (total < ETH_HDR_SZ + ETH_MIN_PAYLOAD) {
        memset(buf + total, 0, ETH_HDR_SZ + ETH_MIN_PAYLOAD - total);
        total = ETH_HDR_SZ + ETH_MIN_PAYLOAD;
    }

    /* 诊断：出站帧汇聚点（klog(7) 默认关闭，排查网络问题时打开）*/
    {
        static u32 tx_logged;
        if (tx_logged < 64) {
            tx_logged++;
            klog(7, "[eth] tx: dst=%02x:%02x:%02x:%02x:%02x:%02x type=%04x len=%u\n",
                 dst_mac[0], dst_mac[1], dst_mac[2],
                 dst_mac[3], dst_mac[4], dst_mac[5], ethertype, len);
        }
    }

    return netif_xmit(n, buf, total);
}

/* ============================================================ ARP 表 */
const u8 *arp_lookup(netif *n, ip4_t ip)
{
    uptr f = spin_lock_irqsave(&n->arp_lock);
    for (int i = 0; i < ARP_TABLE; i++) {
        struct arp_entry *e = &n->arp[i];
        if (e->state == 2 && e->ip == ip && e->expires_ns > net_now()) {
            spin_unlock_irqrestore(&n->arp_lock, f);
            atomic_inc32(&g_netstat.arp_hits);
            return e->mac;
        }
    }
    spin_unlock_irqrestore(&n->arp_lock, f);
    atomic_inc32(&g_netstat.arp_misses);
    return 0;
}

/* 插入/更新一个表项。state: 1 = 刚发请求，2 = 已确认。 */
static void arp_put(netif *n, ip4_t ip, const u8 *mac, int state)
{
    uptr f = spin_lock_irqsave(&n->arp_lock);

    /* 先找已有的（同一个 IP 只应有一条）*/
    struct arp_entry *slot = 0, *free_slot = 0, *oldest = 0;
    u64 oldest_exp = ~0ULL;
    for (int i = 0; i < ARP_TABLE; i++) {
        struct arp_entry *e = &n->arp[i];
        if (e->state && e->ip == ip) { slot = e; break; }
        if (!e->state) { free_slot = e; }
        if (e->expires_ns < oldest_exp) { oldest_exp = e->expires_ns; oldest = e; }
    }
    if (!slot) slot = free_slot ? free_slot : oldest;
    if (!slot) { spin_unlock_irqrestore(&n->arp_lock, f); return; }

    slot->ip = ip;
    if (mac) memcpy(slot->mac, mac, MAC_LEN);
    slot->state = (u8)state;
    if (state == 2) {
        slot->expires_ns = net_now() + ARP_TTL_NS;
        slot->tries = 0;
    } else {
        slot->expires_ns = net_now() + ARP_TTL_NS;   /* 占位，别被当成 oldest */
    }
    spin_unlock_irqrestore(&n->arp_lock, f);
}

/* 驱动/自检可以用它手动灌一条静态项（比如网关），省掉首包 ARP。 */
void arp_add_static(netif *n, ip4_t ip, const u8 *mac)
{
    if (!n || !mac) return;
    arp_put(n, ip, mac, 2);
}

/* ============================================================ ARP 发送 */
static void arp_send(netif *n, u16 oper, const u8 *dst_mac, const u8 *dst_mac_field,
                     ip4_t target_ip)
{
    /* 回环接口不发 ARP：它的"MAC 解析"没意义（见 arp_resolve 的特判）。 */
    if (n->is_loopback) return;

    arp_pkt a;
    be16_put(&a.htype, 1);
    be16_put(&a.ptype, ETHERTYPE_ARP);
    a.hlen = MAC_LEN;
    a.plen = 4;
    be16_put(&a.oper, oper);
    memcpy(a.sha, n->mac, MAC_LEN);
    ip4_put(a.spa, n->ip);
    /* 请求时 target hardware 字段填零（我们不知道）；应答时填请求方的 MAC。 */
    if (dst_mac_field) memcpy(a.tha, dst_mac_field, MAC_LEN);
    else               memcpy(a.tha, MAC_ZERO, MAC_LEN);
    ip4_put(a.tpa, target_ip);

    /* 以太目的地址：请求广播、应答单播。见文件头"坑 1"。 */
    ethernet_output(n, dst_mac, ETHERTYPE_ARP, &a, sizeof(a));
}

/* ============================================================ ARP 输入 */
static void arp_reply(netif *n, const arp_pkt *req)
{
    /* 直接把请求里的字段换个位置就是应答：
     *   sha/spa 用我自己的，tha/tpa 用请求方的 sha/spa。
     * 注意以太层的目的地址是**请求方的 MAC**（单播），不是广播。
     * （2026-10-07 曾改广播+假 IP 鉴别 VMnet 上行：结论是宿主机侧
     * 丢帧，与本栈无关 —— 实验代码已恢复单播+真 IP。）*/
    arp_pkt r;
    be16_put(&r.htype, 1);
    be16_put(&r.ptype, ETHERTYPE_ARP);
    r.hlen = MAC_LEN;
    r.plen = 4;
    be16_put(&r.oper, 2);
    memcpy(r.sha, n->mac, MAC_LEN);
    ip4_put(r.spa, n->ip);
    memcpy(r.tha, req->sha, MAC_LEN);
    ip4_put(r.tpa, ip4_get(req->spa));

    ethernet_output(n, req->sha, ETHERTYPE_ARP, &r, sizeof(r));
}

int arp_input(netif *n, const u8 *frame, u32 len)
{
    const eth_hdr *eh = (const eth_hdr *)frame;
    const arp_pkt *a = (const arp_pkt *)(frame + ETH_HDR_SZ);
    u32 plen = len - ETH_HDR_SZ;

    if (plen < sizeof(arp_pkt)) return REYNUX_EINVAL;
    if (be16_get(&a->htype) != 1) return REYNUX_EINVAL;      /* 只支持以太网 */
    if (be16_get(&a->ptype) != ETHERTYPE_IP4) return REYNUX_EINVAL;
    if (a->hlen != MAC_LEN || a->plen != 4) return REYNUX_EINVAL;

    ip4_t spa = ip4_get(a->spa);
    ip4_t tpa = ip4_get(a->tpa);
    u16   oper = be16_get(&a->oper);

    /* 诊断：ARP 入站（klog(7)，排查网络问题时看宿主机解析请求是否到达）*/
    {
        static u32 ai_logged;
        if (ai_logged < 64) {
            ai_logged++;
            char b1[16], b2[16];
            klog(7, "[arp] in: oper=%u spa=%s tpa=%s\n",
                 oper, ip4_fmt(spa, b1, sizeof(b1)),
                 ip4_fmt(tpa, b2, sizeof(b2)));
        }
    }

    /* 收到任何 ARP 都顺手记下发送方 —— 这叫"被动学习"。
     * 不做这一步的话，同一网段的机器来问我们的地址，我们回完就把它忘了，
     * 等我们要主动联系它时又得重新 ARP 一轮。 */
    if (spa != IP4_NONE)
        arp_put(n, spa, a->sha, 2);

    if (oper == 1) {
        /* 请求：只回答"问的是我"的那些。
         * 不判这一下的后果：我们会替**别人**回 ARP（代理 ARP 的语义），
         * 在有两个网段的机器上会把流量引到自己身上来。 */
        if (tpa == n->ip)
            arp_reply(n, a);
        return 0;
    }

    if (oper == 2) {
        /* 应答：上面那句被动学习已经把它记下了 */
        return 0;
    }
    return 0;
}

/* 供 icmp/ipv4 之外的层直接记录（DHCP 等）*/
void arp_input_reply(netif *n, ip4_t ip, const u8 *mac, int state)
{
    arp_put(n, ip, mac, state);
}

/* ============================================================ ARP 解析 */
int arp_resolve(netif *n, ip4_t ip, u8 *out_mac)
{
    if (!n || !out_mac) return REYNUX_EINVAL;

    /* 回环接口自己回答自己，见文件头。 */
    if (n->is_loopback) {
        memcpy(out_mac, n->mac, MAC_LEN);
        return 0;
    }
    if (ip == IP4_BCAST) {
        memcpy(out_mac, MAC_BCAST, MAC_LEN);
        return 0;
    }

    const u8 *m = arp_lookup(n, ip);       /* 内部已含静态项（state=2）*/
    if (m) {
        memcpy(out_mac, m, MAC_LEN);
        return 0;
    }

    /* 未命中：发一个请求，然后决定要不要等。
     *
     * 中断上下文里**绝不能等** —— 在那里睡眠会让被中断的现场永远回不去。
     * 进程上下文里则允许一次有界短等，这样"用户态第一次 sendto"就能成功，
     * 而不必依赖上层重试。 */
    arp_put(n, ip, 0, 1);
    arp_send(n, 1, MAC_BCAST, 0, ip);

    if (n->rx_in_irq)
        return REYNUX_EAGAIN;

    /* 有界等待：最多 200ms。等不到就放弃，由上层重试。 */
    u64 deadline = net_now() + 200000000ULL;
    while (net_now() < deadline) {
        m = arp_lookup(n, ip);
        if (m) { memcpy(out_mac, m, MAC_LEN); return 0; }
        time_delay_ms(1);
    }
    return REYNUX_EAGAIN;
}

/* ============================================================ ARP 定时器 */
static void arp_send_request_for(netif *n, ip4_t ip)
{
    arp_send(n, 1, MAC_BCAST, 0, ip);
}

void arp_timer(netif *n)
{
    if (!n || n->is_loopback) return;

    u64 now = net_now();
    ip4_t retry[ARP_TABLE];
    int n_retry = 0;
    int expired = 0;

    uptr f = spin_lock_irqsave(&n->arp_lock);
    for (int i = 0; i < ARP_TABLE; i++) {
        struct arp_entry *e = &n->arp[i];
        if (!e->state) continue;
        if (e->state == 1) {
            /* 待解析项：到点就重发，超次数就放弃（腾出槽位）*/
            if (now >= e->retry_ns) {
                if (e->tries >= ARP_MAX_TRIES) {
                    memset(e, 0, sizeof(*e));
                } else {
                    e->tries++;
                    e->retry_ns = now + ARP_RETRY_NS;
                    if (n_retry < ARP_TABLE) retry[n_retry++] = e->ip;
                }
            }
        } else if (e->state == 2 && now >= e->expires_ns) {
            /* 已就绪项过期：降级成"待解析"并重新问一次。
             * 不能直接删 —— 删了的话下一次发包会走 arp_resolve 的
             * "未命中"分支，那条路径在中断上下文里是"丢掉包"，
             * 于是链路空闲一阵之后的第一个包必然丢。降级 + 主动重问
             * 能在后台把表修好。 */
            e->state = 1;
            e->tries = 1;
            e->retry_ns = now + ARP_RETRY_NS;
            if (n_retry < ARP_TABLE) retry[n_retry++] = e->ip;
            expired++;
        }
    }
    spin_unlock_irqrestore(&n->arp_lock, f);

    /* 发包必须在**放锁之后**做：arp_send 会走 netif_xmit → 驱动 → 可能
     * 触发 tx 完成中断，那个中断路径会去拿 arp_lock（收 ARP 应答时）。
     * 持锁发包就是"在临界区里等待一个也要拿这把锁的中断"—— 死锁。 */
    for (int i = 0; i < n_retry; i++)
        arp_send_request_for(n, retry[i]);

    (void)expired;
}

/* ============================================================ 以太分用 */
int ethernet_input(netif *n, const u8 *frame, u32 len)
{
    if (len < ETH_HDR_SZ) return REYNUX_EINVAL;

    const eth_hdr *h = (const eth_hdr *)frame;
    u16 type = be16_get(&h->type);
    const u8 *payload = frame + ETH_HDR_SZ;
    u32 plen = len - ETH_HDR_SZ;

    /* 去掉尾部填充。
     * 送进来的 len 是**帧长度**（含为凑最小帧而补的零）。如果不去掉，
     * 一个 42 字节的 ARP 请求会被当成 46 字节的载荷 —— ARP 自己能容忍
     * （它只读前 28 字节），但 UDP 会把那 4 个零字节当成数据交给应用，
     * 症状是"收到的每个小包末尾多几个 0"。 */
    if (type == ETHERTYPE_IP4 && plen >= IP4_HDR_MIN) {
        u16 tot = be16_get(payload + 2);          /* IP 头的 total_length */
        if (tot >= IP4_HDR_MIN && tot <= plen)
            plen = tot;
    }

    switch (type) {
    case ETHERTYPE_ARP:
        return arp_input(n, frame, len);
    case ETHERTYPE_IP4:
        /* 从 IP 包里顺带学习 (源 IP → 源 MAC)。
         *
         * 为什么需要这个（不是可有可无的优化）：收包路径在**中断上下文**里，
         * 那里绝不能等 ARP（见 arp_resolve 的说明），所以任何"要回一个包
         * 但 ARP 表里没有对端 MAC"的情况都会导致回包被丢弃。
         * 而被动打开（对方 SYN 进来、我们回 SYN-ACK）恰好就是这种情况 ——
         * 对方刚发来包，它的 MAC 就在以太头里，但我们如果只从 ARP 报文学习，
         * 表里就是空的，于是 SYN-ACK 发不出去、TCP 永远握不上手。
         * 学习之后，所有"回应刚收到的包"的场景都不需要再 ARP 一次。
         *
         * 代价：这是可以被伪造的（攻击者能污染我们的 ARP 表）。
         * 在一个自用的玩具系统 + 可信网段的定位下，这个代价换来的正确性
         * 是值得的；真要做生产系统就得配合 DHCP snooping / 静态表。 */
        if (plen >= IP4_HDR_MIN) {
            ip4_t si = ip4_get(payload + 12);      /* IP 头的源地址 */
            if (si != IP4_NONE && !(h->src[0] & 0x01))   /* 组播源 MAC 不可信 */
                arp_put(n, si, h->src, 2);
        }
        return ipv4_input(n, payload, plen);
    default:
        /* 未知 EtherType 直接丢。统计上不单列 —— 真实网络里
         * IPv6、LLDP、STP 到处都是，全记下来只会淹没有用信息。 */
        return 0;
    }
}
