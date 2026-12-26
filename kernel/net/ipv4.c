/*
 * ReyNux Kernel — IPv4（收发生成、校验和、选路）
 *
 * --------------------------------------------------------- 明确的范围取舍
 * **不做 IP 分片重组**。收到的分片（MF 置位，或 fragment offset != 0）
 * 一律丢弃；发送时超过 MTU 直接返回错误而不是分片。
 *
 * 为什么这么定：
 *   · 重组需要"按 (src,dst,id,proto) 聚合 + 超时 + 总长上限"的一套独立状态
 *     机，而这套状态机只在收大包（>MTU）时才会被触发。同网段通信里，
 *     除了"对端 MTU 比我们小"这种少见情况，大包基本不出现。
 *   · 一个做错了的重组器比"不分片"更危险：它会在内存里缓存任意长度、
 *     任意来源的数据，是最好用的 DoS 入口。
 * 代价：收到分片的 UDP/TCP 大包会静默失败。实践中通过 TCP MSS 协商
 * （见 tcp.c）让对端不发大包，这条路走得通。
 *
 * ------------------------------------------------------------- 一个坑（记下）
 * 头部校验和是"**先清零再算**"的。第一版实现直接对已经填好校验和的缓冲区
 * 算校验和，于是结果永远是错的（因为它把旧值也加进去了）。正确的顺序是：
 *   填好所有字段 → 校验和字段置 0 → 算 → 写回。
 * 更隐蔽的是"算完写回"这一步：如果把算出的校验和写回后再算一遍验证，
 * 结果应该是 0（校验和的这个性质常被用来做验证），但如果写回时用的不是
 * 校验和字段本身而是别的位置，验证就会莫名其妙地过/不过。
 */
#include "net_internal.h"

typedef struct PACKED ip4_hdr {
    u8  ver_ihl;        /* version(4) | ihl(4)，IPv4 无选项时 = 0x45 */
    u8  tos;
    u16 total_len;
    u16 id;
    u16 frag;           /* flags(3) | fragment offset(13) */
    u8  ttl;
    u8  proto;
    u16 checksum;
    u8  src[4];
    u8  dst[4];
} ip4_hdr;

#define IP4_FRAG_MF      0x2000     /* "more fragments" 标志位 */
#define IP4_FRAG_OFFMASK 0x1FFF
#define IP4_HDR_SZ       20

/* ============================================================ 传输层校验和
 * 伪首部（RFC 793 / RFC 768）：
 *     +--------+--------+--------+--------+
 *     |           源 IPv4 地址             |
 *     +--------+--------+--------+--------+
 *     |           目的 IPv4 地址           |
 *     +--------+--------+--------+--------+
 *     |  0x00  |  协议  |    长度（大端）   |
 *     +--------+--------+--------+--------+
 * 长度是**传输层报文长度**（UDP 头+数据 / TCP 头+数据），不含 IP 头。
 * 这里算错过一次：用了 IP 的 total_length，于是每个包对端都判校验和错。
 * 之所以不好查，是因为"校验和错"和"校验和字段没填对"的现象一样，
 * 而抓包工具只能告诉你"校验和不对"，不会告诉你伪首部里长度填错了。 */
u16 ip4_l4_checksum(ip4_t src, ip4_t dst, u8 proto, const void *seg, u32 len)
{
    u8 pseudo[12];
    ip4_put(pseudo + 0, src);
    ip4_put(pseudo + 4, dst);
    pseudo[8]  = 0;
    pseudo[9]  = proto;
    be16_put(pseudo + 10, (u16)len);

    u32 sum = net_csum_acc(0, pseudo, 12);
    sum = net_csum_acc(sum, seg, len);
    return net_csum_fin(sum);
}

/* ============================================================ 选路 */
int ipv4_same_subnet(netif *n, ip4_t a, ip4_t b)
{
    if (!n) return 0;
    /* 逐位与掩码比较。ip4_t 的字节序不影响这个运算 —— 按位与在两个
     * 一致的表示上是逐字节独立的。 */
    return (a & n->mask) == (b & n->mask);
}

ip4_t ipv4_route(netif *n, ip4_t dst)
{
    if (!n) return IP4_NONE;
    if (n->is_loopback) return dst;               /* 回环：直接给自己 */
    if (ip4_oct(dst, 0) == 127) return dst;       /* 127/8 一律走回环 */
    if (dst == IP4_BCAST) return IP4_BCAST;

    if (n->configured && ipv4_same_subnet(n, dst, n->ip))
        return dst;                               /* 同网段：直接发 */

    if (n->gw != IP4_NONE)
        return n->gw;                             /* 否则交给网关 */

    /* 没网关、也不同网段：没有出路。返回 IP4_NONE，调用方报 ENETUNREACH。 */
    return IP4_NONE;
}

int ipv4_is_local(netif *n, ip4_t ip)
{
    if (!n) return 0;
    if (ip == n->ip) return 1;
    if (ip == IP4_BCAST) return 1;
    if (n->configured) {
        /* 子网广播地址（比如 10.0.2.255）也算本机要处理的 */
        ip4_t bc = n->ip | ~n->mask;
        if (ip == bc) return 1;
    }
    if (n->is_loopback && ip4_oct(ip, 0) == 127) return 1;
    /* DHCP 特例：还没配置地址时，"即将属于我们"的那个地址也要放行。
     * 见 net_internal.h 里 dhcp_pending_addr() 的说明 —— 不放行的话，
     * 服务器单播回来的 ACK 会被当成"发给别人的包"丢掉。 */
    if (dhcp_pending_addr() != IP4_NONE && ip == dhcp_pending_addr())
        return 1;
    return 0;
}

/* ============================================================ 发送 */
/* src 可以是 IP4_NONE（DHCP 在拿到地址前必须用 0.0.0.0 作源）。 */
int ipv4_output_raw(netif *n, ip4_t src, ip4_t dst, u8 proto,
                    const void *payload, u32 len)
{
    if (!n) return REYNUX_EINVAL;
    if (len > ETH_MTU - IP4_HDR_SZ)
        return REYNUX_EINVAL;                     /* 不分片，见文件头 */

    u8 buf[IP4_HDR_SZ + ETH_MTU];
    ip4_hdr *h = (ip4_hdr *)buf;

    h->ver_ihl = 0x45;
    h->tos     = 0;
    be16_put(&h->total_len, (u16)(IP4_HDR_SZ + len));
    be16_put(&h->id, (u16)(net_now() & 0xFFFF));  /* 不分片，id 只求唯一 */
    be16_put(&h->frag, 0);                        /* 不分片 → 全 0 */
    h->ttl     = IP4_TTL_DEFAULT;
    h->proto   = proto;
    be16_put(&h->checksum, 0);                    /* 先清零再算，见文件头 */
    ip4_put(h->src, src);
    ip4_put(h->dst, dst);
    memcpy(buf + IP4_HDR_SZ, payload, len);

    u16 ck = net_checksum(buf, IP4_HDR_SZ);
    be16_put(&h->checksum, ck);

    /* 下一跳 */
    ip4_t nexthop = ipv4_route(n, dst);
    if (nexthop == IP4_NONE) {
        atomic_inc32(&g_netstat.ip_bad);
        return REYNUX_EIO;                        /* 无路可走 */
    }

    u8 dst_mac[MAC_LEN];
    if (dst == IP4_BCAST) {
        memset(dst_mac, 0xFF, MAC_LEN);
    } else if (arp_resolve(n, nexthop, dst_mac) < 0) {
        /* ARP 没解出来。包丢在这里是**预期行为** —— 见 ethernet.c 文件头
         * 关于"丢弃 + 上层重试"的说明。统计上不计入错误，因为这不是故障。 */
        return REYNUX_EAGAIN;
    }

    atomic_inc32(&g_netstat.ip_tx);
    return ethernet_output(n, dst_mac, ETHERTYPE_IP4, buf, IP4_HDR_SZ + len);
}

int ipv4_output(netif *n, ip4_t dst, u8 proto, const void *payload, u32 len)
{
    if (!n) return REYNUX_EINVAL;
    ip4_t src = n->ip;
    /* 回环时源地址用 127.0.0.1：用 0.0.0.0 当源会让回环回来的包
     * 在 ipv4_input 的"目的地址是不是我"判断上通不过。 */
    if (ip4_oct(dst, 0) == 127 && ip4_oct(src, 0) != 127)
        src = IP4_LOOPBACK;
    return ipv4_output_raw(n, src, dst, proto, payload, len);
}

/* ============================================================ 接收 */
int ipv4_input(netif *n, const u8 *pkt, u32 len)
{
    if (!n || len < IP4_HDR_SZ)
        return REYNUX_EINVAL;

    const ip4_hdr *h = (const ip4_hdr *)pkt;

    if ((h->ver_ihl >> 4) != 4)
        return REYNUX_EINVAL;                     /* 不是 IPv4 */

    u32 ihl = (u32)(h->ver_ihl & 0x0F) * 4;
    if (ihl < IP4_HDR_SZ || ihl > len)
        return REYNUX_EINVAL;

    u32 total = be16_get(&h->total_len);
    if (total < ihl || total > len)
        total = len;          /* 收到的比声明的短：按实际长度处理 */

    /* 分片：一律丢，见文件头。统计上不单列 —— 那是设计取舍不是错误。 */
    u16 frag = be16_get(&h->frag);
    if ((frag & IP4_FRAG_MF) || (frag & IP4_FRAG_OFFMASK))
        return 0;

    /* 头部校验和验证。**必须验证**：不验的话，一个位翻转的包会被当成
     * 正常数据交给传输层，而传输层拿到的是错乱的端口号/序列号 ——
     * 现象是"偶发地连错端口/丢段"，几乎不可能定位。 */
    if (net_checksum(pkt, ihl) != 0) {
        atomic_inc32(&g_netstat.ip_bad);
        {
            static u32 bad_logged;
            if (bad_logged < 16) {
                bad_logged++;
                klog(7, "[ip] in: hdr csum BAD proto=%u len=%u\n", h->proto, len);
            }
        }
        return REYNUX_EINVAL;
    }

    ip4_t src = ip4_get(h->src);
    ip4_t dst = ip4_get(h->dst);

    /* 只接受发给自己的包。不判的话我们会对**别人的**流量做出反应
     * （回 ICMP 不可达、回 TCP RST），那是在制造网络噪声。 */
    if (!ipv4_is_local(n, dst)) {
        atomic_inc32(&g_netstat.ip_bad);
        {
            static u32 loc_logged;
            if (loc_logged < 16) {
                loc_logged++;
                char b1[16], b2[16];
                klog(7, "[ip] in: not local dst=%s me=%s src=%s\n",
                     ip4_fmt(dst, b1, sizeof(b1)),
                     ip4_fmt(n->ip, b2, sizeof(b2)),
                     ip4_fmt(src, b1, sizeof(b1)));
            }
        }
        return 0;
    }

    atomic_inc32(&g_netstat.ip_rx);

    const u8 *payload = pkt + ihl;
    u32 plen = total - ihl;

    switch (h->proto) {
    case IP4_PROTO_ICMP:
        return icmp_input(n, src, payload, plen);
    case IP4_PROTO_UDP:
        return udp_input(n, src, dst, payload, plen);
    case IP4_PROTO_TCP:
        return tcp_input(n, src, dst, payload, plen);
    default:
        /* 未知上层协议：按 RFC 应该回一个 ICMP 协议不可达。
         * 本栈不回 —— 回了容易被当成"扫描反射器"。静默丢弃。 */
        return 0;
    }
}
