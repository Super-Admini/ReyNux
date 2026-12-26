/*
 * ReyNux Kernel — 网络栈内部接口（只在 kernel/net 下的各 .c 之间使用）
 *
 * 对外接口在 include/reynux/net.h；这里放的是"上一层怎么调下一层"。
 *
 * 分层的调用方向是**双向**的，这是 IP 栈的固有形状，不是设计缺陷：
 *   收：driver → netif_rx → ethernet_input → arp_input / ipv4_input
 *                                          → icmp_input / udp_input / tcp_input
 *   发：socket → tcp_send/udp_send → ipv4_output → arp_resolve → netif_xmit
 * 也就是说 ipv4_input 里会调 icmp_input，而 icmp_input 里又会调 ipv4_output
 * （回 eigen 的 echo reply）。所以这个头文件里同时声明两个方向。
 */
#pragma once
#include "reynux/kernel.h"
#include "reynux/net.h"

/* ============================================================ 常量 */
#define ETH_HDR_LEN     14
#define ETH_MIN_PAYLOAD 46      /* 不够要补零，否则是" runt"，某些交换机丢 */
#define ETH_MAX_FRAME   1518    /* 不分片前提下以太网帧上限 */
#define ETH_MTU         1500

#define ETHERTYPE_IP4   0x0800
#define ETHERTYPE_ARP   0x0806

#define IP4_PROTO_ICMP  1
#define IP4_PROTO_TCP   6
#define IP4_PROTO_UDP   17

#define IP4_HDR_MIN     20
#define IP4_TTL_DEFAULT 64

/* 协议处理能接受的最大包。超过直接丢 —— 本内核**不做 IP 分片重组**，
 * 这是明确的范围取舍（见 ipv4.c 文件头）。 */
#define NET_MAX_PKT     1600

/* ============================================================ 统计 */
typedef struct net_stats {
    atomic32 arp_hits, arp_misses;
    atomic32 ip_rx, ip_tx, ip_bad;
    atomic32 icmp_rx, icmp_tx;
    atomic32 udp_rx, udp_tx;
    atomic32 tcp_rx, tcp_tx, tcp_retrans;
} net_stats;

extern net_stats g_netstat;

/* ============================================================ 时钟 */
/* 单调时钟，纳秒。协议超时（ARP 重试、TCP 重传、DHCP）都用它，
 * **不用** tick 计数：tick 频率是可变的，用它算超时会在调频时全乱。 */
static inline u64 net_now(void) { return time_uptime_ns(); }

/* ============================================================ 校验和 */
/* RFC 1071。拆成"累加 + 折叠"两步的原因见 net.c 的实现说明：传输层
 * 校验和要把"伪首部 + 报文"两段拼起来算，用累加器可以零拷贝地边遍历边加。 */
u32 net_csum_acc(u32 sum, const void *data, u32 len);
u16 net_csum_fin(u32 sum);
u16 net_checksum(const void *data, u32 len);

/* ============================================================ 接收路径 */
/* 驱动收到一帧后调用。frame 指向 14 字节以太头，len 含头不含 FCS。
 * 本函数可能在 IRQ 上下文执行，只做同步处理、不做任何阻塞。 */
void netif_rx(netif *n, const void *frame, u32 len);
/* 驱动层发包的最终出口（netif->transmit + 统计 + 锁）。 */
int  netif_xmit(netif *n, const void *frame, u32 len);
/* 回环注入：把一帧重新喂回输入路径（只给回环接口用）*/
void netif_loopback_inject(netif *n, const void *frame, u32 len);

/* ============================================================ 链路层 */
int  ethernet_output(netif *n, const u8 *dst_mac, u16 ethertype,
                     const void *payload, u32 len);
int  ethernet_input(netif *n, const u8 *frame, u32 len);

/* ============================================================ ARP */
int  arp_input(netif *n, const u8 *frame, u32 len);
/* 解析一个 IPv4 地址到 MAC。成功返回 0 并把 MAC 写进 out_mac。
 * **不阻塞**：未命中就发一个 ARP 请求并返回 -REYNUX_EAGAIN，
 * 调用方（ipv4_output）据此把包丢掉 —— 等 ARP 回包后上层会重发。
 * 为什么不做"睡眠等 ARP"：那会让收包上下文（IRQ）里的回复路径也可能要睡，
 * 而 IRQ 上下文绝不能睡眠。用"丢弃 + 上层重试"换掉整类死锁。 */
int  arp_resolve(netif *n, ip4_t ip, u8 *out_mac);
void arp_input_reply(netif *n, ip4_t ip, const u8 *mac, int state);
void arp_timer(netif *n);
void arp_add_static(netif *n, ip4_t ip, const u8 *mac);
const u8 *arp_lookup(netif *n, ip4_t ip);   /* 只查不发（含静态项）*/

/* ============================================================ IPv4 */
int  ipv4_input(netif *n, const u8 *pkt, u32 len);
/* 发一个 IPv4 包（含 IP 头）。proto 是 IP4_PROTO_*。
 * payload 已经是完整的传输层报文（UDP/TCP 头 + 数据）。 */
int  ipv4_output(netif *n, ip4_t dst, u8 proto, const void *payload, u32 len);
/* 同上，但显式指定源地址。DHCP 必须走这个 —— 在拿到租约之前，
 * 源地址只能是 0.0.0.0（RFC 2131 要求），而 ipv4_output 会用 n->ip。 */
int  ipv4_output_raw(netif *n, ip4_t src, ip4_t dst, u8 proto,
                     const void *payload, u32 len);
/* 传输层校验和（含 IPv4 伪首部）。UDP 和 TCP 共用。 */
u16  ip4_l4_checksum(ip4_t src, ip4_t dst, u8 proto, const void *seg, u32 len);
/* 选路：返回下一跳。同网段直接给 dst，否则给网关；都没配置返回 IP4_NONE。 */
ip4_t ipv4_route(netif *n, ip4_t dst);
int  ipv4_same_subnet(netif *n, ip4_t a, ip4_t b);
/* 本机是否拥有这个地址（含广播/回环特判）*/
int  ipv4_is_local(netif *n, ip4_t ip);

/* ============================================================ ICMP */
int  icmp_input(netif *n, ip4_t src, const u8 *pkt, u32 len);
int  icmp_echo_request(netif *n, ip4_t dst, u16 id, u16 seq);

/* ============================================================ UDP */
int  udp_input(netif *n, ip4_t src, ip4_t dst, const u8 *pkt, u32 len);
/* 发一个 UDP 报文。src 为 IP4_NONE 时表示 0.0.0.0（DHCP 必须这样）。 */
int  udp_output(netif *n, ip4_t dst, port_t sport, port_t dport,
                const void *data, u32 len);
int  udp_output_raw(netif *n, ip4_t src, ip4_t dst,
                    port_t sport, port_t dport, const void *data, u32 len);

/* ============================================================ TCP */
int  tcp_input(netif *n, ip4_t src, ip4_t dst, const u8 *pkt, u32 len);
void tcp_timer(void);
/* 自检：向 ip:80 发起一次完整三次握手，握手完成（或收到 RST）就关闭。
 * 目的不是"连上服务"，而是**让 SYN/SYN-ACK/ACK 这条状态机路径真的跑一遍**。
 * 返回 0 = 握手成功，< 0 = -errno（对端没人听时通常是 ECONNREFUSED，
 * 那也说明包发出去且有回应 —— 同样是有效证据）。 */
int  net_selftest_tcp(netif *n);

/* ============================================================ DHCP */
void dhcp_input(netif *n, ip4_t src, const u8 *pkt, u32 len);
void dhcp_timer(void);
/* 正在申请中的地址（空闲时返回 IP4_NONE）。
 * ipv4_input 用它放行一个特例：在还没配置地址时，DHCP 服务器可能
 * **单播**把 ACK 发到"即将属于我们"的那个地址上。不放行的话，
 * 这个 ACK 会因为"目的地址不是本机"被丢掉 —— 现象是 DHCP 永远超时，
 * 而抓包看得见服务器明明回了。 */
ip4_t dhcp_pending_addr(void);

/* ============================================================ socket 对象
 * 一个 socket 同时承载 UDP 和 TCP 两种语义 —— 为什么不拆成两个结构：
 *   fd 表里"一个描述符对应一个东西"，而 AF_INET 下的东西既有 DGRAM 也有
 *   STREAM。拆开就得在每次 fd 操作时先判类型再转指针，而且
 *   "close 一个 socket"这个动作会分裂成两份。合并成一个结构、用 type 区分
 *   分支，代价是结构体偏大（每个 ~20KB，其中大部分是收发缓冲），
 *   换来的是所有 fd 路径只有一条。
 *
 * 收发缓冲**懒分配**：UDP 用报文队列（每个报文自带边界），
 * TCP 用字节环形缓冲（TCP 本来就是字节流，没有边界概念）。
 * 这个区别是本质的，不能统一 —— 用字节流收 UDP 会让应用读不出包边界。
 */
#define SOCK_MAX      32
#define TCP_MSS       1460
#define TCP_SND_WND   (4 * TCP_MSS)
#define UDP_MSG_MAX   8
#define UDP_MSG_SZ    1472          /* 1500 - 20(IP) - 8(UDP) */

/* TCP 状态机（RFC 793 的那张图，去掉同时打开/同时关闭两条罕见分支）*/
enum tcp_state {
    TCPS_CLOSED = 0,
    TCPS_LISTEN,
    TCPS_SYN_SENT,
    TCPS_SYN_RCVD,
    TCPS_ESTABLISHED,
    TCPS_FIN_WAIT_1,
    TCPS_FIN_WAIT_2,
    TCPS_CLOSE_WAIT,
    TCPS_LAST_ACK,
    TCPS_TIME_WAIT,
};

#define TCP_FIN BIT(0)
#define TCP_SYN BIT(1)
#define TCP_RST BIT(2)
#define TCP_PSH BIT(3)
#define TCP_ACK BIT(4)

typedef struct udpmsg {
    u32   len;
    ip4_t src;
    port_t sport;
    u8    data[UDP_MSG_SZ];
} udpmsg;

typedef struct socket {
    int   type;                 /* SOCK_STREAM / SOCK_DGRAM */
    int   state;                /* enum tcp_state（UDP 只用 CLOSED/ESTABLISHED）*/
    netif *n;                   /* 绑定的接口（NULL = 未绑定）*/
    atomic32 refs;

    ip4_t  laddr; port_t lport;
    ip4_t  paddr; port_t pport;

    u64    rcvtimeo_ms;         /* 0 = 无限阻塞 */

    /* 所有"条件可能成立"的场合都叫醒这个队列：
     * 收到数据、连接状态变化、对端关闭、发送窗口腾出空间。 */
    wait_queue wq;

    u64    rx_bytes, tx_bytes;

    /* ---- UDP ---- */
    udpmsg *umsg;               /* UDP_MSG_MAX 个的数组，懒分配 */
    int     um_head, um_count;

    /* ---- TCP 发送 ---- */
    u32 snd_una;                /* 最早未确认的序列号 */
    u32 snd_nxt;                /* 下一个要发的序列号 */
    u32 snd_wnd;                /* 对端通告的窗口 */
    u32 iss;                    /* 初始发送序列号 */
    u8  snd_buf[TCP_SND_WND];   /* 未确认数据的副本（重传要用）*/
    u32 snd_len;                /* snd_buf 里有效字节数（从 snd_una 起）*/
    u32 snd_mss;

    /* ---- TCP 接收 ---- */
    u32 rcv_nxt;                /* 期望收到的下一个序列号 */
    u32 rcv_wnd;
    u8 *rcv_buf;                /* NET_BUF_SZ 字节环形缓冲，懒分配 */
    u32 rcv_head, rcv_count;

    /* ---- TCP 定时器 / 重传 ---- */
    u64 rto_ns;                 /* 当前重传超时 */
    u64 rtx_deadline;
    int rtx_count;
    int dup_acks;               /* 连续重复 ACK 计数（满 3 触发快速重传）*/
    u32 last_ack_sent;
    u64 last_ack_ns;
    u64 timewait_ns;            /* TIME_WAIT 到期时刻 */

    /* ---- 被动打开（accept 用）----
     * 监听 socket 上维护一个**固定 4 项的挂起队列**而不是链表：
     *   backlog 语义本来就允许内核限制长度（超了就是"对端应重试"），
     *   而固定数组让"关闭监听 socket 时把挂起的子连接一并清掉"变成
     *   一个 for 循环，不必处理"链表节点是子连接自己的嵌入字段、
     *   一边遍历一边 free"这类顺序陷阱。
     * 挂起的子连接**没有 fd、靠 sock_alloc 的那一份引用活着**，
     * 只有 accept 时才装进 fd 表。 */
    struct socket *parent;      /* 指向监听 socket（accept 后置 0）*/
    int     accepted;           /* 已被 accept 取走 */
    struct socket *pending[4];
    int     n_pending;

    /* 内核自检要用它：没有进程、没有 fd，但仍然是一个完整的连接。 */
    int     kernel_owned;

    vnode   vn;                 /* 装进 fd 表时用这个 */
} socket;

extern socket *g_socks[SOCK_MAX];

socket *sock_alloc(int type);
void    sock_free(socket *s);
/* 引用管理。TCP 层要直接用它（内核自检的连接、监听 socket 挂起的子连接
 * 都靠 sock_alloc 那一份引用活着，不由任何 fd 持有）。 */
void    sock_ref(socket *s);
void    sock_unref(socket *s);
socket *sock_of_fd(process *p, int fd);
socket *sock_lookup(netif *n, port_t lport, int type);
port_t  sock_alloc_port(void);
void    sock_wake(socket *s);
int     sock_port_in_use(netif *n, port_t port);
/* 等一个 socket 进入"可读"状态（供内核自检与阻塞 recv 共用）。
 * 返回 0 可读，-ETIMEDOUT 超时；会推进协议定时器所以必须**在可睡眠上下文**调用。 */
int     sock_wait_readable(socket *s, u64 timeout_ns);

/* TCP 主动发起连接。
 *   tcp_connect_start：异步版，发 SYN 就返回（用户态 connect 用）
 *   tcp_connect_sync ：发 SYN 后轮询等到建立/失败（内核自检用）*/
int     tcp_connect_start(socket *s);
int     tcp_connect_sync(socket *s, ip4_t dst, port_t dport, u64 timeout_ns);
/* TCP 段处理本体（由 sock_deliver_tcp 调用，参数已解析好）*/
int     tcp_input_segment(netif *n, socket *s, ip4_t src, port_t sport,
                          const u8 *seg, u32 len);
/* TCP 发送（供 socket 层调用）*/
int     tcp_send_data(socket *s, const void *buf, u32 len);
/* 关闭：send_rst=1 直接发 RST（异常终止），0 走 FIN 四路挥手 */
void    tcp_abort(socket *s, int send_rst);

/* socket 层给 TCP 用的收/发缓冲接口 */
/* 收数据。**tcp_input_segment 必须用 _locked 版本**：它已经持有 s->wq.lock，
 * 再调自带加锁的 sock_rx_push 会在同一把不可重入的自旋锁上自旋到死
 * （IRQ 也已关闭，现象是内核彻底静止、无任何输出）。详见 socket.c 的说明。 */
int     sock_rx_push_locked(socket *s, const u8 *data, u32 len);
int     sock_rx_push(socket *s, const u8 *data, u32 len);
u32     sock_rx_pending(socket *s);
/* 非阻塞取走接收缓冲里已有的字节（内核自检用）。
 * 与 sock_vn_read 的区别是**没有数据就返回 0，绝不阻塞** —— 自检跑在
 * 没有任何可睡眠上下文的地方，一旦在这里睡下去就是死机。 */
int     sock_rx_read(socket *s, void *buf, u32 max);
/* 把"挂起的子连接"挂到监听 socket 上（TCP 收到 SYN 后调用）。
 * 队列满返回 -ENOBUFS，TCP 会静默丢弃该 SYN（对端会重试）。 */
int     sock_accept_enqueue(socket *listen_s, socket *child);


/* 协议层把收到的载荷投递给 socket。返回 1 = 有人收下了，0 = 无人认领。 */
int  sock_deliver_udp(netif *n, ip4_t src, port_t sport,
                      ip4_t dst, port_t dport, const u8 *data, u32 len);
int  sock_deliver_tcp(netif *n, ip4_t src, port_t sport,
                      ip4_t dst, port_t dport, const u8 *seg, u32 len);
void sock_timer(void);              /* socket 级定时任务（TIME_WAIT 回收等）*/
void sock_init(void);
/* 接口地址变化时通知 socket（把监听/已连接的对端地址刷新）*/
void sock_on_addr_change(netif *n);



/* ============================================================ 接口注册 */
/* 驱动探测成功后调用。返回 0 与 netif 指针。 */
netif *netif_register(const char *name, const u8 *mac, netif_xmit_fn xmit,
                      void *priv, u32 irq, const void *pci);

/* ============================================================ 驱动 */
int e1000_probe(void);
int rtl8139_probe(void);
