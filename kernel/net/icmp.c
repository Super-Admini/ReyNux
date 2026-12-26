/*
 * ReyNux Kernel — ICMP（echo request/reply，即 ping）
 *
 * ICMP 很小，但它是**整条网络栈最好的探针**：一个 echo 往返就把
 * ARP → 以太 → IP → ICMP 发送路径 和 驱动收包 → 以太分用 → IP → ICMP
 * 接收路径 两整条链路都跑了一遍。所以自检用它，而不是用"发一个 UDP 看看
 * 有没有报错"——后者在包被静默丢弃时也是"成功"。
 *
 * ------------------------------------------------------------------ 一个坑
 * 回显请求的应答要**原样带回数据部分**。第一版实现只回了 8 字节头
 * （type/code/csum/id/seq），把数据丢了。现象很有迷惑性：
 *   · Linux 的 ping 会打印 "wrong data byte #0" 但仍然算通
 *   · 一些严格的实现（以及某些云厂商的路径检测）直接判为失败
 * 所以这里把数据原样 memcpy 回去。
 *
 * 另一个坑：**应答的校验和要重新算**。ICMP 校验和覆盖整个 ICMP 报文，
 * 而应答的 type 从 8 变成 0，所以旧校验和一定不成立。直接复用请求的
 * 校验和在"只改 type 不改校验和"的实现里是经典错误。
 */
#include "net_internal.h"

typedef struct PACKED icmp_hdr {
    u8  type;
    u8  code;
    u16 checksum;
    u16 id;
    u16 seq;
} icmp_hdr;

#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8
#define ICMP_DEST_UNREACH 3
#define ICMP_TIME_EXCEED  11

/* 回显数据。**内容无所谓，但长度要在**：太短的包在以太层会被补齐，
 * 而"请求带 32 字节、应答只带 8 字节"会被严格的实现判为不匹配。 */
static const u8 echo_payload[] =
    "ReyNux network stack self-test payload";

/* 发请求时记下时刻与序号，收到应答时用来算往返时间。
 * 只有一个槽 —— 因为 ping 是串行的：自检一次只等一个包，
 * 用户态的 ping 工具也应该串行发。要做并发 ping 的话这里得改成小表。 */
static u64 g_req_ns;
static u16 g_req_seq;

/* ============================================================ 发送 */
int icmp_echo_request(netif *n, ip4_t dst, u16 id, u16 seq)
{
    if (!n) return REYNUX_EINVAL;

    u8 buf[sizeof(icmp_hdr) + sizeof(echo_payload)];
    icmp_hdr *h = (icmp_hdr *)buf;
    h->type = ICMP_ECHO_REQUEST;
    h->code = 0;
    be16_put(&h->checksum, 0);          /* 先清零再算 */
    be16_put(&h->id, id);
    be16_put(&h->seq, seq);
    memcpy(buf + sizeof(icmp_hdr), echo_payload, sizeof(echo_payload));

    u32 total = (u32)sizeof(buf);
    be16_put(&h->checksum, net_checksum(buf, total));

    g_req_ns = net_now();
    g_req_seq = seq;

    atomic_inc32(&g_netstat.icmp_tx);
    return ipv4_output(n, dst, IP4_PROTO_ICMP, buf, total);
}

/* ============================================================ 接收 */
static void icmp_echo_reply(netif *n, ip4_t src, const u8 *pkt, u32 len)
{
    const icmp_hdr *h = (const icmp_hdr *)pkt;
    u16 seq = be16_get(&h->seq);
    (void)len;

    u64 rtt = 0;
    if (seq == g_req_seq && g_req_ns) {
        u64 now = net_now();
        rtt = now >= g_req_ns ? now - g_req_ns : 0;
    }
    /* 无论 rtt 是否算出（可能是不匹配的迟到应答），都通知等待者：
     * 等待者只认序号匹配的那些，这里把判断权交给它，避免两处各判一次
     * 而产生"一处以为匹配、另一处以为不匹配"的分歧。 */
    net_ping_note_reply(seq, src, rtt);
    klog(7, "[net] icmp echo reply from %u.%u.%u.%u seq=%u\n",
         ip4_oct(src,0), ip4_oct(src,1), ip4_oct(src,2), ip4_oct(src,3),
         (unsigned)seq);
}

static void icmp_echo_request_in(netif *n, ip4_t src, const u8 *pkt, u32 len)
{
    const icmp_hdr *req = (const icmp_hdr *)pkt;
    if (len < sizeof(icmp_hdr)) return;

    u8 buf[NET_MAX_PKT];
    if (len > sizeof(buf)) len = sizeof(buf);      /* 不可能，但别越界 */

    memcpy(buf, pkt, len);
    icmp_hdr *r = (icmp_hdr *)buf;
    r->type = ICMP_ECHO_REPLY;                     /* 8 → 0 */
    r->code = 0;
    be16_put(&r->checksum, 0);
    be16_put(&r->checksum, net_checksum(buf, len));  /* 必须重算，见文件头 */

    atomic_inc32(&g_netstat.icmp_tx);
    /* 数据部分原样带回（buf 里已经是请求的完整副本）*/
    ipv4_output(n, src, IP4_PROTO_ICMP, buf, len);
    (void)req;
}

int icmp_input(netif *n, ip4_t src, const u8 *pkt, u32 len)
{
    if (len < sizeof(icmp_hdr)) return REYNUX_EINVAL;

    /* 诊断：ICMP 入站（klog(7)，含校验和失败）*/
    {
        static u32 ic_logged;
        if (ic_logged < 32) {
            ic_logged++;
            char b1[16];
            const icmp_hdr *h0 = (const icmp_hdr *)pkt;
            klog(7, "[icmp] in: type=%u from=%s len=%u csum_ok=%d\n",
                 h0->type, ip4_fmt(src, b1, sizeof(b1)), len,
                 net_checksum(pkt, len) == 0);
        }
    }

    /* 校验和验证 */
    if (net_checksum(pkt, len) != 0)
        return REYNUX_EINVAL;

    atomic_inc32(&g_netstat.icmp_rx);

    const icmp_hdr *h = (const icmp_hdr *)pkt;
    switch (h->type) {
    case ICMP_ECHO_REPLY:
        icmp_echo_reply(n, src, pkt, len);
        return 0;
    case ICMP_ECHO_REQUEST:
        icmp_echo_request_in(n, src, pkt, len);
        return 0;
    case ICMP_DEST_UNREACH:
        klog(7, "[net] icmp dest-unreachable code=%u from %u.%u.%u.%u\n",
             h->code, ip4_oct(src,0), ip4_oct(src,1), ip4_oct(src,2),
             ip4_oct(src,3));
        return 0;
    case ICMP_TIME_EXCEED:
        klog(7, "[net] icmp time-exceeded from %u.%u.%u.%u\n",
             ip4_oct(src,0), ip4_oct(src,1), ip4_oct(src,2), ip4_oct(src,3));
        return 0;
    default:
        return 0;
    }
}
