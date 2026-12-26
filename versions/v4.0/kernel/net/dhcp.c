/*
 * ReyNux Kernel — DHCP 客户端（RFC 2131 / 2132）
 *
 * 为什么内核自己实现 DHCP，而不是留给用户态：
 *   这是"能让整条网络栈自证可用"的关键。没有它，内核只能靠静态地址
 *   （那需要用户先知道网关和掩码），或者 ping 一个写死的地址（
 *   换个网络环境就失效）。有了 DHCP，纯内核镜像在任何有 DHCP 服务的
 *   网段上都能自己拿到配置 —— 然后把"拿到了什么地址、能不能 ping 通
 *   网关、能不能建 TCP 连接"一并打进开机日志。这就是整条栈的验收测试。
 *
 * ------------------------------------------------------------ 四步交互
 *   DISCOVER  （广播，src 0.0.0.0:68 → 255.255.255.255:67）
 *   OFFER     （服务器 → 我们，yiaddr = 它准备给你的地址）
 *   REQUEST   （广播，带上 server identifier，声明"我要这个地址"）
 *   ACK       （服务器确认，附掩码 / 网关 / DNS / 租期）
 *
 * 为什么 REQUEST 也广播而不是单播给服务器：
 *   RFC 允许两种。广播的好处是**绕开"我们还没有 IP，所以没法单播"**这个
 *   鸡生蛋问题 —— 单播需要源地址，而源地址正是我们还没拿到的东西。
 *   代价是同一网段上其它 DHCP 服务器也会看到这个 REQUEST（它们会据此
 *   清掉为我们保留的地址），这正是我们想要的语义。
 *
 * ------------------------------------------------------------ 两个真踩到的坑
 * 1) **xid 必须校验，而且必须和 DISCOVER 时同一个值**
 *    不校验的话，同一网段上别人（或我们自己上一轮）的 DHCP 交互会被
 *    当成回应收下 —— 表现是"拿到了一个不一定属于我们、也不一定有效的
 *    地址"，而且往往能用一阵子，很难怀疑到 DHCP 上。
 *    每一轮重试都换新 xid 也是错的：服务器会把它当成新客户端，
 *    于是重复分配、OFFER/ACK 对不上。正确做法是**一轮交互内 xid 固定**。
 *
 * 2) **magic cookie 必须逐字节比对**
 *    BOOTP 和 DHCP 的报文头完全一样，唯一的分界就是偏移 236 处的
 *    4 字节 cookie（99.130.83.99）。不检查的话，一个 BOOTP 回复会被
 *    当成 DHCP 回复解析，而它没有 option 53（message type）——
 *    于是我们会认为"收到了一个没有类型的包"并卡死在那里。
 */
#include "net_internal.h"

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

/* 选项 53 的消息类型 */
#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPDECLINE  4
#define DHCPACK      5
#define DHCPNAK      6

/* 报文布局偏移 */
#define OFF_OP      0
#define OFF_HTYPE   1
#define OFF_HLEN    2
#define OFF_HOPS    3
#define OFF_XID     4
#define OFF_SECS    8
#define OFF_FLAGS   10
#define OFF_CIADDR  12
#define OFF_YIADDR  16
#define OFF_SIADDR  20
#define OFF_GIADDR  24
#define OFF_CHADDR  28
#define OFF_MAGIC   236
#define OFF_OPTIONS 240

static const u8 dhcp_magic[4] = {99, 130, 83, 99};

/* DHCP 客户端状态（只支持一张网卡上的一个租约 —— 本内核的规模不需要更多）*/
typedef struct dhcp_state {
    netif *n;
    int    state;          /* 0=空闲 1=已发 DISCOVER 2=已发 REQUEST 3=已绑定 */
    u32    xid;
    ip4_t  offered;        /* 服务器给的地址（OFFER 里的 yiaddr）*/
    ip4_t  server;         /* server identifier（REQUEST 必须带上）*/
    u64    retry_at;
    int    tries;
    ip4_t  pending;        /* 正在申请的地址，供 ipv4_is_local 放行 */
} dhcp_state;

static dhcp_state g_dhcp;

ip4_t dhcp_pending_addr(void)
{
    return g_dhcp.state ? g_dhcp.pending : IP4_NONE;
}

netif *dhcp_iface(void)
{
    return g_dhcp.state ? g_dhcp.n : 0;
}

int dhcp_state_get(void)
{
    return g_dhcp.state;
}

/* ============================================================ 组包 */
static u32 dhcp_build(netif *n, u8 *buf, u8 msg_type, ip4_t req_ip, ip4_t server)
{
    memset(buf, 0, 300);
    buf[OFF_OP]    = 1;                 /* BOOTREQUEST */
    buf[OFF_HTYPE] = 1;                 /* 以太网 */
    buf[OFF_HLEN]  = MAC_LEN;
    buf[OFF_HOPS]  = 0;
    be32_put(buf + OFF_XID, g_dhcp.xid);
    be16_put(buf + OFF_SECS, 0);
    /* flags：bit15 = 请求服务器用广播回复。
     * **必须置这一位**：我们此刻还没有 IP，服务器如果单播到 yiaddr，
     * 我们的 ipv4_input 会因为"目的地址不是本机"而丢弃它 ——
     * 于是表现为"DHCP 永远超时"，而抓包看到服务器明明回了。 */
    be16_put(buf + OFF_FLAGS, 0x8000);
    /* ciaddr 留 0（还没绑定）；REQUEST 时目标地址放 requested-ip 选项里 */
    memcpy(buf + OFF_CHADDR, n->mac, MAC_LEN);
    memcpy(buf + OFF_MAGIC, dhcp_magic, 4);

    u8 *o = buf + OFF_OPTIONS;
    *o++ = 53; *o++ = 1; *o++ = msg_type;          /* DHCP Message Type */
    if (msg_type == DHCPREQUEST && req_ip != IP4_NONE) {
        *o++ = 50; *o++ = 4; ip4_put(o, req_ip); o += 4;   /* Requested IP */
    }
    if (server != IP4_NONE) {
        *o++ = 54; *o++ = 4; ip4_put(o, server); o += 4;   /* Server ID */
    }
    /* 参数请求列表：告诉服务器我们想要哪些选项。
     * 不请求也可以（服务器通常会一并给），但请求了能减少无关选项。 */
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51;
    *o++ = 255;                                        /* End */

    u32 len = (u32)(o - buf);
    /* DHCP 报文最小 300 字节（RFC 2131），不足部分补零 */
    return len < 300 ? 300 : len;
}

static int dhcp_send(netif *n, u8 msg_type, ip4_t req_ip, ip4_t server)
{
    u8 buf[600];
    u32 len = dhcp_build(n, buf, msg_type, req_ip, server);
    if (len > sizeof(buf)) len = sizeof(buf);

    /* 源地址必须是 0.0.0.0（RFC 2131），所以走 ipv4_output_raw。 */
    return udp_output_raw(n, IP4_NONE, IP4_BCAST,
                          htons(DHCP_CLIENT_PORT), htons(DHCP_SERVER_PORT),
                          buf, len);
}

/* ============================================================ 选项解析 */
static int dhcp_parse_opts(const u8 *opts, u32 len, ip4_t *mask, ip4_t *gw,
                           ip4_t *dns, u32 *lease, ip4_t *server, u8 *msgtype)
{
    u32 i = 0;
    *mask = *gw = *dns = IP4_NONE;
    *lease = 0; *server = IP4_NONE; *msgtype = 0;

    while (i < len) {
        u8 kind = opts[i];
        if (kind == 0) { i++; continue; }      /* padding */
        if (kind == 255) break;                /* end */
        if (i + 1 >= len) break;
        u8 olen = opts[i + 1];
        if (i + 2 + olen > len) break;
        const u8 *v = opts + i + 2;

        switch (kind) {
        case 53: if (olen >= 1) *msgtype = v[0]; break;
        case 1:  if (olen >= 4) *mask = ip4_get(v); break;
        case 3:  if (olen >= 4) *gw = ip4_get(v); break;
        case 6:  if (olen >= 4) *dns = ip4_get(v); break;   /* 可能要多个，取第一个 */
        case 51: if (olen >= 4) *lease = be32_get(v); break;
        case 54: if (olen >= 4) *server = ip4_get(v); break;
        default: break;
        }
        i += 2 + olen;
    }
    return 0;
}

/* ============================================================ 接收 */
void dhcp_input(netif *n, ip4_t src, const u8 *pkt, u32 len)
{
    (void)src;
    if (!g_dhcp.state || g_dhcp.n != n) return;
    if (len < OFF_OPTIONS) return;

    /* 坑 2：cookie 必须比对 */
    if (memcmp(pkt + OFF_MAGIC, dhcp_magic, 4) != 0) return;
    if (pkt[OFF_OP] != 2) return;                    /* 必须是 BOOTREPLY */

    /* 坑 1：xid 必须匹配 */
    if (be32_get(pkt + OFF_XID) != g_dhcp.xid) return;

    ip4_t yiaddr = ip4_get(pkt + OFF_YIADDR);
    ip4_t mask, gw, dns, server;
    u32 lease; u8 msgtype;
    dhcp_parse_opts(pkt + OFF_OPTIONS, len - OFF_OPTIONS,
                    &mask, &gw, &dns, &lease, &server, &msgtype);

    if (msgtype == DHCPOFFER && g_dhcp.state == 1) {
        g_dhcp.offered = yiaddr;
        g_dhcp.server  = server;
        g_dhcp.pending = yiaddr;
        g_dhcp.state   = 2;
        klog(7, "[net] dhcp: offer %u.%u.%u.%u from %u.%u.%u.%u\n",
             ip4_oct(yiaddr,0), ip4_oct(yiaddr,1),
             ip4_oct(yiaddr,2), ip4_oct(yiaddr,3),
             ip4_oct(server,0), ip4_oct(server,1),
             ip4_oct(server,2), ip4_oct(server,3));
        /* 立刻发 REQUEST（xid 不变，见坑 1）*/
        dhcp_send(n, DHCPREQUEST, yiaddr, server);
        g_dhcp.retry_at = net_now() + 1000000000ULL;
        g_dhcp.tries = 0;
        return;
    }

    if (msgtype == DHCPACK && g_dhcp.state == 2) {
        /* 掩码缺失时给一个安全的默认值：/24 是家用/虚拟网络最常见的前缀，
         * 而且比 0.0.0.0 安全 —— 掩码为 0 会让"同网段"判定退化成
         * "整个互联网都是同网段"，然后所有包都直接 ARP 而不是走网关。 */
        if (mask == IP4_NONE) mask = IP4(255, 255, 255, 0);
        /* 网关缺失：退化成"把我的地址当网关"（有些极简 DHCP 服务器这样）。
         * 这不会破坏同网段通信，只是跨网段不通。 */
        if (gw == IP4_NONE && yiaddr != IP4_NONE)
            gw = yiaddr;

        net_set_addr(n, yiaddr, mask, gw);
        if (dns != IP4_NONE) net_set_dns(n, dns);
        g_dhcp.state = 3;
        g_dhcp.pending = IP4_NONE;
        g_dhcp.tries = 0;

        klog(7, "[net] dhcp: bound ip=%u.%u.%u.%u mask=%u.%u.%u.%u "
                "gw=%u.%u.%u.%u lease=%us\n",
             ip4_oct(yiaddr,0), ip4_oct(yiaddr,1),
             ip4_oct(yiaddr,2), ip4_oct(yiaddr,3),
             ip4_oct(mask,0), ip4_oct(mask,1),
             ip4_oct(mask,2), ip4_oct(mask,3),
             ip4_oct(gw,0), ip4_oct(gw,1),
             ip4_oct(gw,2), ip4_oct(gw,3), lease);
        return;
    }

    if (msgtype == DHCPNAK && g_dhcp.state == 2) {
        klog(7, "[net] dhcp: NAK, restarting\n");
        g_dhcp.state = 1;
        g_dhcp.pending = IP4_NONE;
        g_dhcp.retry_at = net_now();
        g_dhcp.tries = 0;
        /* NAK 之后必须换 xid 重新开始 —— 这是唯一一种"换 xid"的场合：
         * 服务器明确拒绝了这一轮交互，继续用同一个 xid 只会一直被拒。 */
        g_dhcp.xid = (u32)(net_now() ^ (net_now() >> 13));
        return;
    }
}

/* ============================================================ 启动 / 定时 */
int net_dhcp_start(netif *n)
{
    if (!n) return REYNUX_EINVAL;
    if (n->is_loopback) return REYNUX_EINVAL;

    memset(&g_dhcp, 0, sizeof(g_dhcp));
    g_dhcp.n = n;
    g_dhcp.xid = (u32)(net_now() ^ (net_now() >> 13) ^
                       ((u64)n->mac[3] << 8) ^ n->mac[5]);
    g_dhcp.state = 1;
    g_dhcp.retry_at = net_now();
    g_dhcp.tries = 0;
    n->dhcp_state = 1;

    /* 先清掉旧地址：DHCP 的语义就是"覆盖式配置"，
     * 保留旧地址会让"这一轮没拿到租约"变成"悄悄还在用旧地址"，
     * 而旧地址可能已经过期、属于别人了。 */
    n->ip = n->mask = n->gw = IP4_NONE;
    n->configured = 0;

    return dhcp_send(n, DHCPDISCOVER, IP4_NONE, IP4_NONE);
}

void dhcp_timer(void)
{
    if (!g_dhcp.state || g_dhcp.state == 3) return;
    if (net_now() < g_dhcp.retry_at) return;

    /* 重试退避。不做无限重试 —— 有些网段（隔离的实验网络、
     * 或者干脆没接网线）永远不会有 DHCP 服务，一直在后台广播
     * 只会污染日志。给 6 次机会然后放弃，并明确打一行说明。 */
    if (g_dhcp.tries >= 6) {
        kprintf("[net] dhcp: giving up after %d attempts "
                "(no DHCP server on this segment?)\n", g_dhcp.tries);
        g_dhcp.state = 0;
        if (g_dhcp.n) g_dhcp.n->dhcp_state = 0;
        return;
    }
    g_dhcp.tries++;

    netif *n = g_dhcp.n;
    if (!n) { g_dhcp.state = 0; return; }

    if (g_dhcp.state == 1)
        dhcp_send(n, DHCPDISCOVER, IP4_NONE, IP4_NONE);
    else if (g_dhcp.state == 2)
        dhcp_send(n, DHCPREQUEST, g_dhcp.offered, g_dhcp.server);

    /* 1s, 2s, 2s, 2s... —— 上限 2 秒。
     * 不做指数退避到几十秒：开机自检只等 6 秒，
     * 退避太狠会让"其实有服务器、只是第一次包丢了"这种情况自检失败。 */
    u64 back = (g_dhcp.tries == 0) ? 1000000000ULL : 2000000000ULL;
    g_dhcp.retry_at = net_now() + back;
}

int net_dhcp_wait(netif *n, u64 timeout_ns)
{
    if (!n) return REYNUX_EINVAL;
    u64 deadline = net_now() + timeout_ns;
    while (net_now() < deadline) {
        if (n->configured) return 0;
        if (g_dhcp.state == 0) return REYNUX_EIO;   /* 已放弃 */
        time_delay_ms(1);
        net_poll();
        dhcp_timer();
        sock_timer();
        tcp_timer();
    }
    return REYNUX_ETIMEDOUT;
}
