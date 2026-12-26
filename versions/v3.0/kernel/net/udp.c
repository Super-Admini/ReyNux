/*
 * ReyNux Kernel — UDP
 *
 * UDP 在协议栈里的角色是"最薄的一层"：没有连接、没有重传、没有排序，
 * 只有一个 8 字节头和端口的查找。它在本内核上有两个实际使用者：
 *   · DHCP 客户端（kernel/net/dhcp.c）—— 系统启动时第一个能跑通的协议
 *   · 用户态 socket（AF_INET + SOCK_DGRAM）
 *
 * ------------------------------------------------------------------ 三个坑
 * 1) **长度字段有两个，"哪个该被信任"不是随便选的**
 *    UDP 头里有自己的 length，IP 头里也有 total_length。两者不一致时
 *    （有的实现对最后一个包不裁长度、有的会补零）应该以**较小者**为准，
 *    否则会把 IP 层填充的字节当成应用数据交给用户。
 *
 * 2) **校验和算出来恰好是 0 时要发 0xFFFF，不能发 0**
 *    IPv4 下 UDP 校验和为 0 有特殊含义："发送方没有计算校验和"。
 *    所以如果算出来的真的就是 0，必须写成 0xFFFF（在线路上，0x0000 和
 *    0xFFFF 作为校验和是等价的 —— 这是反码求和的性质）。发 0 的话，
 *    严格的接收端会认为我们没算校验和而跳过验证（能通），
 *    但有些防火墙/负载均衡会直接丢弃"没有校验和"的包。
 *
 * 3) **无人认领的 UDP 包要不要回 ICMP 端口不可达**
 *    本实现**不回**。理由：回了之后，只要有一个扫描器对着我们的网段
 *    乱扫，我们就会产生与扫描量等量的出向流量（放大效应），而且
 *    回包的目标是伪造源地址的可能性很高。代价是"端口不可达"这类
 *    诊断信息在用户态看不到 —— 用户态的 recvfrom 用超时来体现。
 */
#include "net_internal.h"

typedef struct PACKED udp_hdr {
    u16 sport;
    u16 dport;
    u16 len;          /* 头 + 数据，网络字节序 */
    u16 checksum;
} udp_hdr;

#define UDP_HDR_SZ 8

/* ============================================================ 发送 */
int udp_output_raw(netif *n, ip4_t src, ip4_t dst,
                   port_t sport, port_t dport,
                   const void *data, u32 len)
{
    if (!n) return REYNUX_EINVAL;
    if (sport == 0) return REYNUX_EINVAL;     /* 源端口必须由调用方定，见文件头 */
    if (len > ETH_MTU - IP4_HDR_MIN - UDP_HDR_SZ) return REYNUX_EINVAL;

    /* 回环时源地址要跟着变成 127.0.0.1，否则回来的包过不了
     * ipv4_input 的"目的地址是不是我"判断。 */
    if (ip4_oct(dst, 0) == 127 && ip4_oct(src, 0) != 127)
        src = IP4_LOOPBACK;

    u8 buf[UDP_HDR_SZ + ETH_MTU];
    udp_hdr *h = (udp_hdr *)buf;
    port_put(&h->sport, sport);
    port_put(&h->dport, dport);
    be16_put(&h->len, (u16)(UDP_HDR_SZ + len));
    be16_put(&h->checksum, 0);
    if (len) memcpy(buf + UDP_HDR_SZ, data, len);

    u32 total = UDP_HDR_SZ + len;
    u16 ck = ip4_l4_checksum(src, dst, IP4_PROTO_UDP, buf, total);
    if (ck == 0) ck = 0xFFFF;                 /* 见文件头"坑 2" */
    be16_put(&h->checksum, ck);

    atomic_inc32(&g_netstat.udp_tx);
    return ipv4_output_raw(n, src, dst, IP4_PROTO_UDP, buf, total);
}

int udp_output(netif *n, ip4_t dst, port_t sport, port_t dport,
               const void *data, u32 len)
{
    if (!n) return REYNUX_EINVAL;
    return udp_output_raw(n, n->ip, dst, sport, dport, data, len);
}

/* ============================================================ 接收 */
int udp_input(netif *n, ip4_t src, ip4_t dst, const u8 *pkt, u32 len)
{
    if (len < UDP_HDR_SZ) return REYNUX_EINVAL;

    const udp_hdr *h = (const udp_hdr *)pkt;
    u32 ulen = be16_get(&h->len);

    /* 取较小者，见文件头"坑 1" */
    if (ulen < UDP_HDR_SZ) return REYNUX_EINVAL;
    if (ulen < len) len = ulen;

    port_t sport = port_get(&h->sport);
    port_t dport = port_get(&h->dport);

    /* 校验和：命令行为 0 表示对端没算，此时按 RFC 应接受。
     * 非 0 就必须验证 —— 不验证等于把损坏的数据当正常数据。 */
    u16 ck = be16_get(&h->checksum);
    if (ck != 0) {
        if (ip4_l4_checksum(src, dst, IP4_PROTO_UDP, pkt, len) != 0)
            return REYNUX_EINVAL;
    }

    atomic_inc32(&g_netstat.udp_rx);

    const u8 *data = pkt + UDP_HDR_SZ;
    u32 dlen = len - UDP_HDR_SZ;

    /* 交给 socket 层。返回 0 = 没人认领（见文件头"坑 3"）。 */
    sock_deliver_udp(n, src, sport, dst, dport, data, dlen);

    /* DHCP 是特殊路径：它跑在 socket 层之外（内核自己的客户端），
     * 端口 68。DHCP 在 socket 层注册之前就要能用，所以这里显式分一路。 */
    if (dport == htons(68))
        dhcp_input(n, src, data, dlen);

    return 0;
}
