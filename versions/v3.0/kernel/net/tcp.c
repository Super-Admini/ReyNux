/*
 * ReyNux Kernel — TCP
 *
 * 这是一个**能真的握手、传数据、挥手**的 TCP，但不是 RFC 793 的完整实现。
 * 明确列清楚做了什么、没做什么，比含混地说"支持 TCP"有用得多。
 *
 * ---------------------------------------------------------------- 已实现
 *   · 主动打开（connect：SYN → SYN-ACK → ACK）
 *   · 被动打开（listen/accept：SYN → SYN-ACK → ACK，并在握手完成时入队）
 *   · 数据收发：发送窗口 4×MSS，go-back-N 重传，单一定时器
 *   · 累积确认；收到重复 ACK 三次触发快速重传
 *   · RTO 指数退避（1s → 2 → 4 → 8s 封顶），连续 5 次失败后放弃并报错
 *   · 正常四次挥手（FIN_WAIT_1/2、CLOSE_WAIT、LAST_ACK、TIME_WAIT）
 *   · RST：对未知连接的段回 RST；收到 RST 则立刻把连接置为错误状态
 *   · SYN 里带 MSS 选项（1460），让自己的发送不超过对端 MTU
 *   · 校验和（含伪首部）验证与生成
 *
 * -------------------------------------------------------------- 明确不做
 *   · **乱序段不缓存**：只接受严格按序到达的数据，乱序段直接丢弃。
 *     这不是"偷懒"—— 丢掉的段对端一定会重传（因为我们的累积 ACK 没有
 *     推进），所以语义上是正确的，只是会重传、慢一些。做完整的重排队列
 *     需要"按区间聚合 + 超时清理 + 与接收窗口的联动"，那套状态机
 *     出错时会静默产生数据空洞（比慢一点危险得多）。
 *   · 无拥塞控制：窗口固定 4×MSS。在同网段/虚拟网络里够用。
 *   · 无 SACK、无窗口缩放、无时间戳、无 URG/PSH 语义处理。
 *   · 不做 SYN 洪泛防护（半连接队列就是 listen socket 的 4 项挂起队列）。
 *   · 无 Nagle（我们的发送已经是"攒满就发"）。
 *
 * ------------------------------------------------------------ 三个真踩到的坑
 * 1) **序列号的比较必须用模运算语义**
 *    序列号是 32 位循环的，203.0.113.1 万一位于回绕点附近，`a < b` 直接比
 *    大小就会判反。正确做法是把差当成有符号数看：`(s32)(a - b) < 0`。
 *    踩到的现象是：连到一台空闲的服务器一切正常，一连到忙的（序列号在
 *    高位）就永远握不上手 —— 因为 SYN-ACK 的 ack 被判定为"不在窗口内"。
 * 2) **校验和算完后必须写回缓冲区，但用哪个缓冲区算的必须一致**
 *    伪首部要用**最终的** src/dst 和长度。回环场景下源地址会被
 *    ipv4_output_raw 改成 127.0.0.1，如果校验和用的是改之前的 src，
 *    对端（也就是我们自己）一验就错。所以校验和我在这里自己算、
 *    用和发送完全相同的参数，不依赖下层替我做。
 * 3) **收到 FIN 时不能顺手把 socket 释放**
 *    FIN 只表示"对端没有更多数据"，本端可能还有大量数据要发
 *    （这正是 CLOSE_WAIT 的意义）。早期版本在收到 FIN 时直接 free，
 *    结果是"大文件下载到最后一段时连接被撕掉"——看起来像丢包，
 *    实际是提前释放。所以 FIN 只改状态，释放只发生在 LAST_ACK 收到
 *    ACK 之后、或者调用方显式 close。
 */
#include "net_internal.h"

typedef struct PACKED tcp_hdr {
    u16 sport;
    u16 dport;
    u32 seq;
    u32 ack;
    u8  data_off;        /* 高 4 位 = 头部长度/4，低 4 位保留 */
    u8  flags;
    u16 window;
    u16 checksum;
    u16 urg;
} tcp_hdr;

#define TCP_HDR_SZ   20
#define TCP_MAX_HDR  (TCP_HDR_SZ + 20)     /* 带选项的上限 */

#define FL_FIN 0x01
#define FL_SYN 0x02
#define FL_RST 0x04
#define FL_PSH 0x08
#define FL_ACK 0x10

/* RTO 参数（RFC 6298 的下限与上限）*/
#define RTO_MIN_NS   1000000000ULL
#define RTO_MAX_NS   8000000000ULL
#define RTO_MAX_RTX  5

#define TIME_WAIT_NS 30000000000ULL        /* 30s，见 socket.c 的说明 */

/* ---------------------------------------------------- 序列号比较（见文件头坑 1）
 * 判 a < b 时把差值当成有符号 32 位数：只有差值小于 2^31 时才是"真的小于"。
 * 这个写法在任意字节序、任意编译器上都成立（是 C 语言对无符号回绕的定义
 * 加上二进制补码的必然结果），比"直接比大小"或"比较高位"都可靠。 */
static inline int seq_lt(u32 a, u32 b) { return (s32)(a - b) < 0; }
static inline int seq_le(u32 a, u32 b) { return (s32)(a - b) <= 0; }
static inline int seq_gt(u32 a, u32 b) { return (s32)(a - b) > 0; }

/* ============================================================ 段发送 */
/* 组装并发出一个 TCP 段。
 * 注意 seq/ack 的具体含义由调用方给出（"我要相对某个基点偏移多少"这种
 * 语义在这里不做任何推断），因为不同场景的基点不同：
 *   SYN 占 1 个序列号、FIN 也占 1 个，而纯 ACK 不占 —— 让调用方算清楚，
 *   比在这里猜"这一位是数据还是控制位"要可靠。 */
static int tcp_emit(netif *n, socket *s, u8 flags, u32 seq, u32 ack,
                    const void *data, u32 len)
{
    u8 buf[TCP_MAX_HDR + TCP_MSS];
    tcp_hdr *h = (tcp_hdr *)buf;

    u32 optlen = 0;
    if (flags & FL_SYN) {
        /* MSS 选项：kind=2 len=4 value。带这个选项之后对端就不会发
         * 超过 1460 字节的段，从而**彻底回避**我们不做分片重组的限制。 */
        buf[TCP_HDR_SZ + 0] = 2;
        buf[TCP_HDR_SZ + 1] = 4;
        be16_put(buf + TCP_HDR_SZ + 2, TCP_MSS);
        optlen = 4;
    }

    port_put(&h->sport, s->lport);
    port_put(&h->dport, s->pport);
    be32_put(&h->seq, seq);
    be32_put(&h->ack, ack);
    h->data_off = (u8)(((TCP_HDR_SZ + optlen) / 4) << 4);
    h->flags = flags;
    be16_put(&h->window, (u16)MIN(s->rcv_wnd, 0xFFFFu));
    be16_put(&h->checksum, 0);
    be16_put(&h->urg, 0);
    if (len) memcpy(buf + TCP_HDR_SZ + optlen, data, len);

    u32 total = TCP_HDR_SZ + optlen + len;
    u16 ck = ip4_l4_checksum(n->ip, s->paddr, IP4_PROTO_TCP, buf, total);
    if (ck == 0) ck = 0xFFFF;
    be16_put(&h->checksum, ck);

    atomic_inc32(&g_netstat.tcp_tx);
    return ipv4_output(n, s->paddr, IP4_PROTO_TCP, buf, total);
}

/* 只发一个头部（ACK / RST / FIN 等不带数据的控制段）*/
static int tcp_emit_ctl(netif *n, socket *s, u8 flags, u32 seq, u32 ack)
{
    return tcp_emit(n, s, flags, seq, ack, 0, 0);
}

/* ============================================================ 发送窗口推进
 * go-back-N：窗口内能塞多少就发多少，从 snd_nxt 开始。
 *
 * 数据结构说明（这是理解整个发送路径的关键）：
 *   snd_buf[0 .. snd_len)   已交给内核但**尚未被确认**的数据
 *                           它的第一个字节就是 snd_una
 *   snd_una                 最早未被确认的序列号
 *   snd_nxt                 下一个要发出去的序列号
 *   飞行中字节数 = snd_nxt - snd_una
 *   可用窗口     = snd_wnd - 飞行中
 * 所以 snd_buf 的下标 = (序列号 - snd_una)。
 * 确认到达时把 snd_buf 整体前移（memmove），snd_len 相应减少。
 */
static void tcp_flush(netif *n, socket *s)
{
    while (seq_lt(s->snd_nxt, s->snd_una + s->snd_len)) {
        u32 inflight = s->snd_nxt - s->snd_una;
        if (inflight >= s->snd_wnd) break;          /* 窗口满了 */

        u32 off = s->snd_nxt - s->snd_una;
        u32 avail = s->snd_len - off;
        u32 win   = s->snd_wnd - inflight;
        u32 chunk = MIN(MIN(avail, win), s->snd_mss);

        /* **锁外发送**：tcp_emit 会一路走到 ipv4_output → arp_resolve，
         * 而 arp_resolve 在进程上下文里会短睡最多 200ms 等 ARP 回包。
         * 持锁睡 200ms 等于把收包路径（IRQ 里要拿这把锁）钉死 200ms，
         * 那期间所有收到的段都会因为拿不到锁而堆积/丢失。 */
        spin_unlock(&s->wq.lock);
        int rc = tcp_emit(n, s, FL_ACK | FL_PSH,
                          s->snd_nxt, s->rcv_nxt,
                          s->snd_buf + off, chunk);
        spin_lock(&s->wq.lock);
        if (rc < 0) break;      /* 发不出去（ARP 未解析/链路问题），留给重传 */

        s->snd_nxt += chunk;
    }

    /* 有未确认数据就武装重传定时器 */
    if (seq_lt(s->snd_una, s->snd_nxt) && !s->rtx_deadline) {
        s->rto_ns = RTO_MIN_NS;
        s->rtx_deadline = net_now() + s->rto_ns;
        s->rtx_count = 0;
    }
}

/* ============================================================ 重传 */
static void tcp_retransmit(netif *n, socket *s)
{
    u32 off = 0, rem = s->snd_len;
    u32 seq = s->snd_una;

    atomic_inc32(&g_netstat.tcp_retrans);

    /* go-back-N：从 snd_una 开始把窗口内所有未确认数据重发一遍。
     * 为什么整段重发而不是只发最早那一段：
     *   单段重发后如果对端缺的是后面的段，还得再等一个 RTO 才能补上，
     *   而 RTO 是指数退避的 —— 一次丢包要等好几秒才恢复。
     *   整段重发虽然浪费带宽，但恢复快，而且逻辑上只有"从头再发一遍"
     *   一个动作，没有"我到底缺哪些段"的状态需要维护。 */
    while (rem) {
        u32 chunk = MIN(rem, s->snd_mss);
        spin_unlock(&s->wq.lock);
        int rc = tcp_emit(n, s, FL_ACK | FL_PSH, seq, s->rcv_nxt,
                          s->snd_buf + off, chunk);
        spin_lock(&s->wq.lock);
        if (rc < 0) break;
        off += chunk; rem -= chunk; seq += chunk;
    }
    s->snd_nxt = s->snd_una + s->snd_len;   /* 重发之后"已发出"到达末尾 */

    s->rto_ns = MIN(s->rto_ns * 2, RTO_MAX_NS);
    s->rtx_deadline = net_now() + s->rto_ns;
}

/* ============================================================ 关闭连接的发送 */
void tcp_abort(socket *s, int send_rst)
{
    if (!s || !s->n) return;

    netif *n = s->n;
    uptr f = spin_lock_irqsave(&s->wq.lock);

    if (send_rst) {
        /* **锁外发送**：与 tcp_flush 同一条约定。回环下 tcp_emit 会把 RST
         * 同步投递给对端，而对端处理这个 RST 时可能反过来再拿我们这把锁
         * —— 持锁发送就是原地自旋到死（且 IRQ 已关，连报错都打不出来）。
         * 先把状态改完、把要用的序列号抄下来，再解锁发送。 */
        int do_rst = (s->state != TCPS_CLOSED && s->state != TCPS_LISTEN);
        u32 seq = s->snd_nxt, ack = s->rcv_nxt;
        s->state = TCPS_CLOSED;
        s->rtx_deadline = 0;
        spin_unlock_irqrestore(&s->wq.lock, f);
        if (do_rst)
            tcp_emit_ctl(n, s, FL_RST | FL_ACK, seq, ack);
        sock_wake(s);
        return;
    }

    if (s->state == TCPS_ESTABLISHED || s->state == TCPS_SYN_RCVD) {
        /* 主动关闭：把已缓冲的数据发完，再发 FIN。
         * FIN 占用一个序列号，所以 snd_nxt 要 +1。 */
        s->rtx_deadline = 0;
        u32 seq = s->snd_nxt;
        spin_unlock_irqrestore(&s->wq.lock, f);
        tcp_emit_ctl(n, s, FL_FIN | FL_ACK, seq, s->rcv_nxt);
        f = spin_lock_irqsave(&s->wq.lock);
        s->snd_nxt = seq + 1;
        s->state = TCPS_FIN_WAIT_1;
        s->rto_ns = RTO_MIN_NS;
        s->rtx_deadline = net_now() + s->rto_ns;
        s->rtx_count = 0;
    } else if (s->state == TCPS_CLOSE_WAIT) {
        /* 对端已经关了（我们收到过 FIN），现在我们也关 → LAST_ACK */
        u32 seq = s->snd_nxt;
        spin_unlock_irqrestore(&s->wq.lock, f);
        tcp_emit_ctl(n, s, FL_FIN | FL_ACK, seq, s->rcv_nxt);
        f = spin_lock_irqsave(&s->wq.lock);
        s->snd_nxt = seq + 1;
        s->state = TCPS_LAST_ACK;
        s->rto_ns = RTO_MIN_NS;
        s->rtx_deadline = net_now() + s->rto_ns;
        s->rtx_count = 0;
    } else if (s->state == TCPS_TIME_WAIT) {
        s->timewait_ns = net_now() + TIME_WAIT_NS;
    }

    spin_unlock_irqrestore(&s->wq.lock, f);
    sock_wake(s);
}

/* ============================================================ 发送数据 */
int tcp_send_data(socket *s, const void *buf, u32 len)
{
    if (!s) return REYNUX_EBADF;
    if (s->state != TCPS_ESTABLISHED) return REYNUX_ENOTCONN;
    if (len > TCP_SND_WND) len = TCP_SND_WND;      /* 一次最多塞一个窗口 */
    const u8 *src = buf;
    u32 done = 0;

    spin_lock(&s->wq.lock);
    while (done < len) {
        if (s->state != TCPS_ESTABLISHED) {
            spin_unlock(&s->wq.lock);
            return done ? (int)done : REYNUX_ENOTCONN;
        }
        u32 room = TCP_SND_WND - s->snd_len;
        if (room == 0) {
            /* 缓冲满了：等对端确认腾出空间。
             * 这是**唯一**允许在 TCP 里睡的地方，而它只可能从
             * 系统调用（vnode write）进来，绝不会从收包路径进来。 */
            if (s->n && s->n->rx_in_irq) {
                spin_unlock(&s->wq.lock);
                return done ? (int)done : REYNUX_EAGAIN;
            }
            wq_wait_locked(&s->wq);
            spin_lock(&s->wq.lock);
            continue;
        }
        u32 n = MIN(len - done, room);
        memcpy(s->snd_buf + s->snd_len, src + done, n);
        s->snd_len += n;
        done += n;
        tcp_flush(s->n, s);
    }
    spin_unlock(&s->wq.lock);
    s->tx_bytes += done;
    sock_wake(s);       /* 可能有别的等待者要发 */
    return (int)done;
}

/* ============================================================ 主动连接 */
int tcp_connect_start(socket *s)
{
    if (!s || !s->n) return REYNUX_EINVAL;
    uptr f = spin_lock_irqsave(&s->wq.lock);

    /* ISS 用时间戳做随机源。它不是密码学随机 —— 只要"不同连接的 ISS 不同"
     * 就够了（防的是同一四元组迅速重用时旧包的串扰，不是攻击者）。 */
    s->iss = (u32)(net_now() ^ (net_now() >> 17) ^ (u64)(uintptr_t)s);
    s->snd_una = s->iss;
    s->snd_nxt = s->iss + 1;            /* SYN 占一个序列号 */
    s->snd_len = 0;
    s->snd_mss = TCP_MSS;
    s->snd_wnd = TCP_MSS;               /* 拿到对端的窗口通告之前按 1 个 MSS 算 */
    s->rcv_nxt = 0;
    s->rtx_deadline = 0;
    s->rtx_count = 0;
    s->state = TCPS_SYN_SENT;

    spin_unlock_irqrestore(&s->wq.lock, f);
    return tcp_emit_ctl(s->n, s, FL_SYN, s->iss, 0);
}

int tcp_connect_sync(socket *s, ip4_t dst, port_t dport, u64 timeout_ns)
{
    s->paddr = dst;
    s->pport = dport;
    int rc = tcp_connect_start(s);
    if (rc < 0) return rc;

    u64 deadline = net_now() + timeout_ns;
    while (net_now() < deadline) {
        if (s->state == TCPS_ESTABLISHED) return 0;
        if (s->state == TCPS_CLOSED)      return REYNUX_ECONNREFUSED;
        /* 自检没有可睡眠的上下文，所以自己轮询 + 推定时器 */
        time_delay_ms(1);
        sock_timer();
        tcp_timer();
        net_poll();
    }
    return REYNUX_ETIMEDOUT;
}

/* ============================================================ 段处理 */
static u32 tcp_pick_mss(const u8 *opts, u32 optlen)
{
    u32 mss = TCP_MSS;
    u32 i = 0;
    while (i < optlen) {
        u8 kind = opts[i];
        if (kind == 0) break;              /* End of options */
        if (kind == 1) { i++; continue; }  /* NOP */
        if (i + 1 >= optlen) break;
        u8 olen = opts[i + 1];
        if (olen < 2 || i + olen > optlen) break;
        if (kind == 2 && olen == 4) {
            u32 v = be16_get(opts + i + 2);
            if (v >= 536 && v <= 1460) mss = v;
        }
        i += olen;
    }
    return mss;
}

/* 收到不认识的段：回 RST。
 * **例外：本身是 RST 的段绝不对它回 RST** —— 那会造成两台机器之间
 * 无限互发 RST 的风暴（RFC 793 明确要求这条）。 */
static void tcp_send_rst(netif *n, ip4_t src, port_t sport,
                         port_t dport, u32 seq, u32 ack, int with_ack)
{
    u8 buf[TCP_HDR_SZ];
    tcp_hdr *h = (tcp_hdr *)buf;
    port_put(&h->sport, dport);
    port_put(&h->dport, sport);
    be32_put(&h->seq, seq);
    be32_put(&h->ack, ack);
    h->data_off = (u8)((TCP_HDR_SZ / 4) << 4);
    h->flags = with_ack ? (FL_RST | FL_ACK) : FL_RST;
    be16_put(&h->window, 0);
    be16_put(&h->checksum, 0);
    be16_put(&h->urg, 0);
    u16 ck = ip4_l4_checksum(n->ip, src, IP4_PROTO_TCP, buf, TCP_HDR_SZ);
    if (ck == 0) ck = 0xFFFF;
    be16_put(&h->checksum, ck);
    ipv4_output(n, src, IP4_PROTO_TCP, buf, TCP_HDR_SZ);
}

/* ============================================================ 段处理入口
 * 从 ipv4_input 进来。这里只做"取出端口、找 socket、转交"，因为
 * sock_lookup_full 已经实现了正确的匹配优先级：
 *     精确四元组匹配 > 未连接的同端口 socket > 监听 socket
 * 这个顺序不能简化成"只看本地端口"：一台机器上可以同时存在
 *   · 监听 80 的 socket（本地端口 = 80）
 *   · 若干条已建立、本地端口各不相同的连接
 *   · 若某个客户端占用的临时端口恰好是 80（可能，虽然少见）
 * 只按本地端口找，最后那种情况会把客户端的段喂给监听 socket。 */
int tcp_input(netif *n, ip4_t src, ip4_t dst, const u8 *pkt, u32 len)
{
    if (len < 4) return REYNUX_EINVAL;
    port_t sport = port_get(pkt + 0);
    port_t dport = port_get(pkt + 2);
    return sock_deliver_tcp(n, src, sport, dst, dport, pkt, len);
}

int tcp_input_segment(netif *n, socket *s, ip4_t src, port_t sport,
                      const u8 *seg, u32 len)
{
    if (!n || len < TCP_HDR_SZ) return 0;

    const tcp_hdr *h = (const tcp_hdr *)seg;
    u32 doff = (u32)(h->data_off >> 4) * 4;
    if (doff < TCP_HDR_SZ || doff > len) return 0;

    /* 校验和：TCP 的校验和是**强制**的，没有"0 表示没算"这种例外。
     * 不验证等于把任意损坏的段当成正常数据（包括伪造的 ACK）。 */
    if (ip4_l4_checksum(src, n->ip, IP4_PROTO_TCP, seg, len) != 0)
        return 0;

    u8  flags = h->flags;
    u32 seq   = be32_get(&h->seq);
    u32 ack   = be32_get(&h->ack);
    u16 wnd   = be16_get(&h->window);
    u32 dlen  = len - doff;
    const u8 *data = seg + doff;

    atomic_inc32(&g_netstat.tcp_rx);

    /* ---- 没有对应的 socket ---- */
    if (!s) {
        if (!(flags & FL_RST))
            tcp_send_rst(n, src, sport, be16_get(&h->dport), 0,
                         (flags & FL_ACK) ? seq + dlen : 0,
                         (flags & FL_ACK) ? 1 : 0);
        return 0;
    }

    /* ---- LISTEN：只接受 SYN ---- */
    if (s->state == TCPS_LISTEN) {
        if (!(flags & FL_SYN)) {
            /* 到监听端口的非 SYN：按 RFC 回 RST */
            tcp_send_rst(n, src, sport, s->lport, 0, seq + dlen, 1);
            return 0;
        }
        socket *child = sock_alloc(SOCK_STREAM);
        if (!child) return 0;          /* 表满：静默丢弃，对端会重试 */
        child->n = n;
        child->laddr = s->laddr;
        child->lport = s->lport;
        child->paddr = src;
        child->pport = sport;
        child->snd_mss = tcp_pick_mss(seg + TCP_HDR_SZ, doff - TCP_HDR_SZ);
        child->iss = (u32)(net_now() ^ (u64)(uintptr_t)child);
        child->snd_una = child->iss;
        child->snd_nxt = child->iss + 1;      /* SYN-ACK 里的 SYN 占一位 */
        child->snd_len = 0;
        child->snd_wnd = wnd ? wnd : TCP_MSS;
        child->rcv_nxt = seq + 1;             /* 对端的 SYN 占一位 */
        child->rcv_wnd = NET_BUF_SZ;
        child->parent = s;
        child->rto_ns = RTO_MIN_NS;
        child->rtx_deadline = 0;
        child->rtx_count = 0;
        child->state = TCPS_SYN_RCVD;
        child->rto_ns = RTO_MIN_NS;

        /* 这个 SYN 也可能捎带了数据 —— 按 RFC 应该在握手完成后才接受，
         * 本实现直接丢弃（对端会重传）。 */
        tcp_emit_ctl(n, child, FL_SYN | FL_ACK, child->iss, child->rcv_nxt);
        child->rtx_deadline = net_now() + child->rto_ns;
        return 1;
    }

    /* ---- 已存在的连接：先核对四元组 ---- */
    if (s->pport != sport || s->paddr != src) {
        if (!(flags & FL_RST))
            tcp_send_rst(n, src, sport, s->lport, 0, seq + dlen, 1);
        return 0;
    }

    uptr f = spin_lock_irqsave(&s->wq.lock);
    int need_wake = 0;

    /* RST：立刻置错误状态。**不释放结构** —— 释放由 fd close 决定，
     * 因为调用方可能还要读走缓冲区里剩下的数据、或者调 getsockopt
     * 看错误原因。 */
    if (flags & FL_RST) {
        s->state = TCPS_CLOSED;
        s->rtx_deadline = 0;
        spin_unlock_irqrestore(&s->wq.lock, f);
        sock_wake(s);
        return 1;
    }

    switch (s->state) {
    /* ------------------------------------------------ SYN_SENT */
    case TCPS_SYN_SENT:
        if ((flags & FL_SYN) && (flags & FL_ACK) && ack == s->iss + 1) {
            s->snd_una = ack;
            s->snd_nxt = ack;
            s->snd_wnd = wnd ? wnd : TCP_MSS;
            s->rcv_nxt = seq + 1;
            s->snd_mss = tcp_pick_mss(seg + TCP_HDR_SZ, doff - TCP_HDR_SZ);
            s->state = TCPS_ESTABLISHED;
            s->rtx_deadline = 0;
            s->rtx_count = 0;
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_emit_ctl(n, s, FL_ACK, s->snd_nxt, s->rcv_nxt);
            sock_wake(s);
            klog(7, "[net] tcp: connected to %u.%u.%u.%u:%u\n",
                 ip4_oct(src,0), ip4_oct(src,1), ip4_oct(src,2), ip4_oct(src,3),
                 ntohs(sport));
            return 1;
        }
        if (flags & FL_SYN) {
            /* 同时打开（双方都先发 SYN）—— 罕见，回 RST 让对方重来。
             * 明确放弃而不是"半实现"：半实现的后果是两条连接状态不一致。 */
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_send_rst(n, src, sport, s->lport, seq + 1, 0, 0);
            return 0;
        }
        break;

    /* ------------------------------------------------ SYN_RCVD */
    case TCPS_SYN_RCVD:
        if (flags & FL_ACK) {
            if (ack == s->snd_nxt) {          /* 确认了我们的 SYN-ACK */
                s->snd_una = ack;
                s->snd_wnd = wnd ? wnd : TCP_MSS;
                s->state = TCPS_ESTABLISHED;
                s->rtx_deadline = 0;
                s->rtx_count = 0;
                socket *parent = s->parent;
                s->parent = 0;
                spin_unlock_irqrestore(&s->wq.lock, f);
                /* 握手完成才入队：这样 accept() 返回的连接一定已经
                 * 处于 ESTABLISHED，调用方可以直接发数据。 */
                if (parent)
                    sock_accept_enqueue(parent, s);
                else
                    sock_wake(s);
                return 1;
            }
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_send_rst(n, src, sport, s->lport, seq + dlen, 0, 0);
            s->state = TCPS_CLOSED;
            return 0;
        }
        break;

    /* ------------------------------------------------ ESTABLISHED */
    case TCPS_ESTABLISHED:
    case TCPS_FIN_WAIT_1:
    case TCPS_FIN_WAIT_2: {
        /* ACK 处理：推进 snd_una，释放已确认的发送缓冲 */
        if (flags & FL_ACK) {
            if (seq_le(ack, s->snd_una)) {
                /* 重复 ACK。三次重复 → 快速重传（不用等 RTO）。 */
                if (ack == s->snd_una && s->snd_len > 0) {
                    s->dup_acks++;
                    if (s->dup_acks >= 3) {
                        s->dup_acks = 0;
                        spin_unlock_irqrestore(&s->wq.lock, f);
                        tcp_retransmit(n, s);
                        sock_wake(s);
                        return 1;
                    }
                }
            } else if (seq_lt(ack, s->snd_nxt + 1)) {
                u32 acked = ack - s->snd_una;
                if (acked > s->snd_len) acked = s->snd_len;
                /* 把已确认的头部挪掉。memmove 而不是环缓冲：
                 * 发送缓冲最大 4×MSS ≈ 5.8KB，memmove 的代价可以忽略，
                 * 而环缓冲会让"下标 = 序列号 - snd_una"这个极其有用的
                 * 不变式失效（所有偏移计算都要变成取模，很容易错）。 */
                if (acked) {
                    memmove(s->snd_buf, s->snd_buf + acked,
                            s->snd_len - acked);
                    s->snd_len -= acked;
                    s->snd_una = ack;
                    s->dup_acks = 0;
                    s->rtx_count = 0;
                    s->rto_ns = RTO_MIN_NS;
                    if (s->snd_len == 0) s->rtx_deadline = 0;
                    else s->rtx_deadline = net_now() + s->rto_ns;
                    if (wnd) s->snd_wnd = wnd;
                    need_wake = 1;
                    tcp_flush(n, s);
                }
            }
            /* FIN_WAIT_1 收到对方对我们 FIN 的确认 → FIN_WAIT_2 */
            if (s->state == TCPS_FIN_WAIT_1 && ack == s->snd_nxt) {
                s->state = TCPS_FIN_WAIT_2;
                s->rtx_deadline = 0;
            }
        }

        /* 数据：只接受严格按序的（见文件头"明确不做"）*/
        if (dlen) {
            if (seq == s->rcv_nxt) {
                /* _locked 版本：本函数此刻正持着 s->wq.lock（见上面那句
                 * spin_lock_irqsave）。用自带加锁的 sock_rx_push 会在同一把
                 * 不可重入的自旋锁上自旋到死，而且因为关了中断，连报错都
                 * 打不出来 —— 现象只是"内核在两行日志之间静止"。 */
                u32 got = sock_rx_push_locked(s, data, dlen);
                s->rcv_nxt += got;
                /* 缓冲满导致只收了一部分：剩下的靠对端重传，
                 * 我们通告的窗口会自然缩小到 0，对端会停下来等窗口打开。 */
                need_wake = 1;
            } else if (seq_gt(seq, s->rcv_nxt)) {
                /* 乱序/空洞：丢弃，并**立刻重复 ACK 当前的 rcv_nxt** ——
                 * 这正是快速重传的触发信号，比默默丢弃能让对端早一步补发。 */
            }
            /* seq < rcv_nxt = 重复段（对端没收到我们的 ACK），
             * 什么也不用做，下面的 ACK 重发会解决。 */
        }

        /* 有数据（无论是否接受）都要回 ACK */
        if (dlen) {
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_emit_ctl(n, s, FL_ACK, s->snd_nxt, s->rcv_nxt);
            f = spin_lock_irqsave(&s->wq.lock);
        }

        /* FIN：对端关闭 */
        if (flags & FL_FIN) {
            s->rcv_nxt = seq + dlen + 1;         /* FIN 占一位 */
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_emit_ctl(n, s, FL_ACK, s->snd_nxt, s->rcv_nxt);
            f = spin_lock_irqsave(&s->wq.lock);

            if (s->state == TCPS_FIN_WAIT_1) {
                /* 同时收到对方的 FIN：进入 TIME_WAIT（跳过 FIN_WAIT_2）*/
                s->state = TCPS_TIME_WAIT;
                s->timewait_ns = net_now() + TIME_WAIT_NS;
                s->rtx_deadline = 0;
            } else if (s->state == TCPS_FIN_WAIT_2) {
                s->state = TCPS_TIME_WAIT;
                s->timewait_ns = net_now() + TIME_WAIT_NS;
            } else {
                /* 对端先关 → CLOSE_WAIT。
                 * **这里绝不能释放 socket**（见文件头坑 3）：
                 * 调用方可能还有数据要发、还可能要 read 到 EOF。 */
                s->state = TCPS_CLOSE_WAIT;
            }
            need_wake = 1;
        }
        break;
    }

    /* ------------------------------------------------ CLOSE_WAIT / LAST_ACK */
    case TCPS_CLOSE_WAIT:
        /* 只剩"等本端 close"。收到什么段都以 ACK 回应（可能对端在等我们的 FIN）。 */
        if (dlen) {
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_emit_ctl(n, s, FL_ACK, s->snd_nxt, s->rcv_nxt);
            f = spin_lock_irqsave(&s->wq.lock);
        }
        break;

    case TCPS_LAST_ACK:
        if ((flags & FL_ACK) && ack == s->snd_nxt) {
            s->state = TCPS_CLOSED;
            s->rtx_deadline = 0;
            need_wake = 1;
        }
        break;

    case TCPS_TIME_WAIT:
        /* TIME_WAIT 里收到的都是旧连接的残留段：重新武装 TIME_WAIT 定时器
         * 并回 ACK，但不再改变状态。 */
        s->timewait_ns = net_now() + TIME_WAIT_NS;
        if (dlen || (flags & FL_FIN)) {
            spin_unlock_irqrestore(&s->wq.lock, f);
            tcp_emit_ctl(n, s, FL_ACK, s->snd_nxt, s->rcv_nxt);
            f = spin_lock_irqsave(&s->wq.lock);
        }
        break;

    default:
        break;
    }

    spin_unlock_irqrestore(&s->wq.lock, f);
    if (need_wake) sock_wake(s);
    return 1;
}

/* ============================================================ 定时器 */
void tcp_timer(void)
{
    u64 now = net_now();

    for (int i = 0; i < SOCK_MAX; i++) {
        socket *s = g_socks[i];
        if (!s || s->type != SOCK_STREAM) continue;
        if (s->state == TCPS_LISTEN || s->state == TCPS_CLOSED) continue;
        if (!s->rtx_deadline || now < s->rtx_deadline) continue;

        if (s->rtx_count >= RTO_MAX_RTX) {
            /* 放弃：把连接置为错误状态。
             * **不在这里释放** —— 释放永远由 fd close 决定，
             * 否则"连接超时"会变成"用户态手里的 fd 突然失效"。 */
            s->state = TCPS_CLOSED;
            s->rtx_deadline = 0;
            sock_wake(s);
            klog(7, "[net] tcp: retransmit limit reached, connection aborted\n");
            continue;
        }
        s->rtx_count++;

        /* SYN 超时重发（此时 snd_len == 0，不能用 tcp_retransmit）*/
        if (s->state == TCPS_SYN_SENT) {
            tcp_emit_ctl(s->n, s, FL_SYN, s->iss, 0);
            s->rto_ns = MIN(s->rto_ns * 2, RTO_MAX_NS);
            s->rtx_deadline = now + s->rto_ns;
            continue;
        }
        if (s->state == TCPS_SYN_RCVD) {
            tcp_emit_ctl(s->n, s, FL_SYN | FL_ACK, s->iss, s->rcv_nxt);
            s->rto_ns = MIN(s->rto_ns * 2, RTO_MAX_NS);
            s->rtx_deadline = now + s->rto_ns;
            continue;
        }
        /* FIN 超时重发 */
        if (s->state == TCPS_FIN_WAIT_1 || s->state == TCPS_LAST_ACK) {
            tcp_emit_ctl(s->n, s, FL_FIN | FL_ACK, s->snd_nxt - 1, s->rcv_nxt);
            s->rto_ns = MIN(s->rto_ns * 2, RTO_MAX_NS);
            s->rtx_deadline = now + s->rto_ns;
            continue;
        }
        if (s->snd_len > 0) {
            uptr f = spin_lock_irqsave(&s->wq.lock);
            tcp_retransmit(s->n, s);
            spin_unlock_irqrestore(&s->wq.lock, f);
        } else {
            s->rtx_deadline = 0;
        }
    }
}

/* ============================================================ 内核自检
 * 目的不是"连上一个服务"，而是**让 SYN / SYN-ACK / ACK 这条状态机路径
 * 真的跑一遍、并且有真包在链路上往返**。
 *
 * 因此：对端没人听（回 RST → ECONNREFUSED）也算有效证据 ——
 * 它证明的正是"我们的 SYN 发出去了、对端的 RST 回来了"。
 * 自检的输出会区分这两种结果，而不是把 ECONNREFUSED 报成失败。 */
int net_selftest_tcp(netif *n)
{
    if (!n) return REYNUX_EINVAL;

    socket *s = sock_alloc(SOCK_STREAM);
    if (!s) return REYNUX_ENOBUFS;

    s->kernel_owned = 1;
    s->n = n;
    s->laddr = n->ip;
    s->lport = sock_alloc_port();
    if (!s->lport) { sock_unref(s); return REYNUX_ENOBUFS; }

    int rc = tcp_connect_sync(s, n->gw, htons(80), 3000000000ULL);

    /* 无论成不成，都要把连接收掉：成功就发 FIN，失败就发 RST。
     * 不收的话 socket 会一直留在全局表里，自检跑第二遍时端口就冲突了。 */
    tcp_abort(s, rc == 0 ? 0 : 1);
    sock_unref(s);
    return rc;
}

/* 回环 TCP 自检实际搬运的字节数（仅用于日志，见 net.h 的说明）*/
static u32 g_tcp_lb_bytes;
u32 net_tcp_lb_bytes(void) { return g_tcp_lb_bytes; }

/* ============================================================ TCP 回环自检
 *
 * net_selftest_tcp 只是"往网关的 80 端口发一个 SYN"，而在没有真实 HTTP
 * 服务的网段（几乎所有 NAT 环境）里，那一步**什么都证明不了**：收不到
 * SYN-ACK 既可能是我们的握手写错了，也可能是对端压根不回 —— 两种情况的
 * 现象完全一样。而 TCP 状态机恰恰是这层栈里最容易写错的部分。
 *
 * 所以这里用回环口跑一次**有确定答案**的完整会话：
 *     listen → 三次握手 → 客户端发 23 字节 → 服务端读回同样 23 字节
 * 全程走真实的 tcp_input_segment / tcp_emit / vnode 读路径，只是把链路
 * 换成 lo。不依赖任何外部设备，纯内核构型也能给出确定结论。
 *
 * 返回 0 通过；< 0 = 失败，数值标出卡在哪一步（-1x 见下面各 return），
 * 这样日志里一个数字就能定位，不必再插打印重跑。
 */
int net_selftest_tcp_loopback(void)
{
    /* lo 一律排在真实网卡之后（见 net.c 的接口编号约定）*/
    netif *lo = net_iface(net_hw_count());
    if (!lo || !lo->is_loopback) return -1;

    socket *srv = sock_alloc(SOCK_STREAM);
    if (!srv) return -2;
    srv->kernel_owned = 1;
    srv->n     = lo;
    srv->laddr = IP4_LOOPBACK;
    srv->lport = htons(4711);       /* 固定端口：自检只在 lo 上跑，不会撞 */
    srv->rcv_wnd = NET_BUF_SZ;
    srv->state = TCPS_LISTEN;

    socket *cli = sock_alloc(SOCK_STREAM);
    if (!cli) { sock_unref(srv); return -3; }
    cli->kernel_owned = 1;
    cli->n     = lo;
    cli->laddr = IP4_LOOPBACK;
    cli->lport = sock_alloc_port();
    if (!cli->lport) {
        sock_unref(cli); sock_unref(srv);
        return -4;
    }

    /* ---- 1. 三次握手 ----
     * 回环是同步的，所以这里几乎立刻返回；给 1 秒上限只是兜住"真的坏了"
     * 的情况，避免自检在开机时无限等下去。 */
    int rc = tcp_connect_sync(cli, IP4_LOOPBACK, srv->lport, 1000000000ULL);
    if (rc < 0 || cli->state != TCPS_ESTABLISHED) {
        tcp_abort(cli, 1); sock_unref(cli); sock_unref(srv);
        return -10;
    }

    /* ---- 2. 服务端应当已经入队一个 ESTABLISHED 的子连接 ---- */
    if (srv->n_pending < 1 || !srv->pending[0]) {
        tcp_abort(cli, 1); sock_unref(cli); sock_unref(srv);
        return -11;
    }
    socket *child = srv->pending[0];
    if (child->state != TCPS_ESTABLISHED) {
        tcp_abort(cli, 1); sock_unref(cli); sock_unref(srv);
        return -12;
    }

    /* ---- 3. 客户端 → 服务端：数据必须原样到达 ---- */
    static const char msg[] = "reynux-tcp-loopback-ok";
    u32 mlen = (u32)sizeof(msg) - 1;        /* 不含结尾 NUL */
    rc = tcp_send_data(cli, msg, mlen);
    if (rc != (int)mlen) {
        tcp_abort(cli, 1); sock_unref(cli); sock_unref(srv);
        return -13;
    }

    if (sock_rx_pending(child) != mlen) {
        tcp_abort(cli, 1); sock_unref(cli); sock_unref(srv);
        return -14;
    }

    char got[64];
    int rn = sock_rx_read(child, got, sizeof(got));
    if (rn != (int)mlen || memcmp(got, msg, mlen) != 0) {
        tcp_abort(cli, 1); sock_unref(cli); sock_unref(srv);
        return -15;
    }
    g_tcp_lb_bytes = mlen;      /* 供自检日志打印"实际搬了多少字节" */
    /* ---- 4. 收尾 ----
     * 用 RST 而不是 FIN 拆掉：FIN 会留下 TIME_WAIT（30 秒），而纯内核
     * 自检只跑一次就停机，留个定时器在那儿没有意义，反而多一条要维护的
     * 路径。这里要测的是"握手 + 传输"，不是"优雅关闭"。
     *
     * 子连接必须自己 unref：它的父（监听 socket）走的是 sock_free
     * 而不是 vnode 释放路径，而只有后者才会清理 pending 队列。
     */
    tcp_abort(child, 1);
    tcp_abort(cli, 1);
    srv->pending[0] = 0;
    srv->n_pending = 0;
    sock_unref(child);
    sock_unref(cli);
    sock_unref(srv);
    return 0;
}
