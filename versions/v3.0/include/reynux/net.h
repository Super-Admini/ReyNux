/*
 * ReyNux Kernel — 网络栈对外接口
 *
 * 分层（自下而上）：
 *   PCI 枚举            include/reynux/pci.h + kernel/pci.c
 *   网卡驱动            kernel/net/e1000.c、rtl8139.c
 *   接口层 netif        kernel/net/net.c      设备注册、收发、ARP 表
 *   链路层 ethernet     kernel/net/ethernet.c 帧封装、EtherType 分用
 *   网络层 ipv4/icmp    kernel/net/ipv4.c     地址、路由、校验和、ping
 *   传输层 udp/tcp      kernel/net/udp.c、tcp.c
 *   配置层 dhcp         kernel/net/dhcp.c      自动取地址
 *   套接字层 socket     kernel/net/socket.c    fd 语义（read/write/close）
 *
 * 三层各自把包交给上一层，逐层剥头。**所有协议处理都在收包的那个上下文
 * 里同步完成**（IRQ 或定时器轮询），只有"往 socket 缓冲里投递 + 唤醒等待者"
 * 这一步涉及睡眠语义 —— 它靠环形缓冲 + wait_queue 解耦，见 socket.c。
 *
 * ------------------------------------------------------------------ 字节序
 * 这里只有一个约定，全栈统一，因为字节序混乱是网络代码最难查的一类 bug：
 *
 *   ip4_t  是"按网线字节序解释的原生 u32"。
 *          也就是说 ip4_t 的**内存表示**恰好就是 a.b.c.d 四个字节，
 *          直接 memcpy 进报文/从报文 memcpy 出来，不需要任何转换。
 *          在 x86（小端）上 IP4(192,168,1,1) 的数值是 0x0101A8C0。
 *          ------ 千万不要把它 printf("%08x") 后当成 IP 看 ------
 *          打印用 ip4_fmt()，取某一段用 ip4_oct(ip, n)。
 *
 *   端口 / 长度 / 校验和这类 16 位字段用 htons/ntohs 显式转。
 *
 * 为什么选这个表示而不是"主机字节序的 u32"：
 *   报文收发处要做的第一件事永远是"把 4 个字节搬进/搬出结构体"。用网线
 *   字节序表示，收发路径上一次 bswap 都不需要；用主机字节序表示，则每一处
 *   都必须记得 bswap，漏一处就是"ping 不通但抓包看着完全正常"。
 */
#pragma once
#include "reynux/types.h"

/* ============================================================ 基本类型 */
typedef u32 ip4_t;      /* 网线字节序，见文件头 */
typedef u16 port_t;     /* 网线字节序 */

#define MAC_LEN     6
#define NETIF_MAX   4
#define ARP_TABLE   16
#define IP4_NONE    0u

/* IP4(192,168,1,1) —— 展开成"内存里就是 C0 A8 01 01"的原生 u32。
 * 在小端机器上等价于 (a) | (b<<8) | (c<<16) | (d<<24)，
 * 但**不要**依赖这个等价关系去手写移位，一律用这个宏。 */
#define IP4(a, b, c, d) ((ip4_t)((u32)(a) | ((u32)(b) << 8) | \
                                 ((u32)(c) << 16) | ((u32)(d) << 24)))

#define IP4_BCAST   0xFFFFFFFFu     /* 255.255.255.255 */
#define IP4_ANY     0x00000000u     /* 0.0.0.0（未绑定）*/
#define IP4_LOOPBACK IP4(127, 0, 0, 1)

static inline u8 ip4_oct(ip4_t ip, int i)
{
    return (u8)((ip >> (8 * i)) & 0xFF);
}

/* 16 位网络字节序转换。名字沿用 BSD 惯例（h=host, n=network, s=short, l=long）。 */
static inline u16 bswap16(u16 v) { return __builtin_bswap16(v); }
static inline u32 bswap32(u32 v) { return __builtin_bswap32(v); }
#define htons(v) bswap16(v)
#define ntohs(v) bswap16(v)
#define htonl(v) bswap32(v)
#define ntohl(v) bswap32(v)

/* 给用户态用的别名 —— syscall.h 面向用户态，REYNUX_ 前缀比裸 IP4 醒目。
 * 刻意**不另定义语义**，只是把已有宏改个名字：两套宏各自演化、哪天语义
 * 跑偏，就是下一个"连接被拒"。 */
#define REYNUX_IP4(a, b, c, d)  IP4(a, b, c, d)
/* 参数是**主机序**端口（比如 80），展开成网线序 port_t。 */
#define REYNUX_PORT(h)          ((port_t)htons((u16)(h)))

/* ============================================================ 接口（netif）*/
typedef struct netif netif;

/* 驱动回调：把一帧原样发出去（不含前导码/FCS，含 14 字节以太头）。
 * 返回 0 成功，< 0 失败（无链路、环满）。 */
typedef int (*netif_xmit_fn)(netif *n, const void *frame, u32 len);

/* 驱动的"轮询收包"入口。中断不可用时由 net_poll 每个 tick 调用它。
 * 驱动必须允许它和中断处理并发调用（内部用 trylock 即可）。 */
typedef void (*netif_poll_fn)(netif *n);

struct netif {
    char  name[8];              /* "eth0" / "lo" */
    u8    mac[MAC_LEN];
    int   used;                 /* 槽位是否被占用 */
    int   link_up;
    int   is_loopback;          /* 1 = 回环接口（不发网卡、不做 ARP）*/

    /* 本机地址。ip == IP4_NONE 表示尚未配置（此时只能收 ARP/DHCP）。 */
    ip4_t ip, mask, gw, dns;
    int   configured;
    int   dhcp_state;

    netif_xmit_fn transmit;
    netif_poll_fn poll;         /* 可为 NULL（回环接口就没有）*/
    void *priv;                 /* 驱动私有（寄存器基址等）*/
    u32   irq;
    u8    pci_bus, pci_dev, pci_func;

    /* "当前正在中断上下文里跑收包路径"。
     *
     * 由驱动在中断处理函数里置位、退出前置零（定时器轮询路径不置）。
     * 为什么需要一个显式标志、而不是靠"IF 是否为 0"或"当前线程是不是用户进程"
     * 去猜：中断可能是**打断了一个正在跑系统调用的用户进程**进来的，那两种
     * 启发式都会判错，而判错的后果是把"允许睡眠"错误地开放给了中断上下文
     * —— 在那里睡眠是死机级的错误（那台 CPU 再也回不到被中断的现场）。
     *
     * 唯一的使用者：arp_resolve 决定"能不能在这里短睡等 ARP 回包"。 */
    int   rx_in_irq;

    /* 统计 */
    u64 tx_packets, tx_bytes, tx_errors;
    u64 rx_packets, rx_bytes, rx_dropped;

    /* 发送串行化：多个上下文（IRQ 里回的 ARP/ICMP、进程里的 send）都会发包 */
    spinlock tx_lock;

    /* ARP 表。state: 0=空 1=待解析 2=已就绪 */
    struct arp_entry {
        ip4_t ip;
        u8    mac[MAC_LEN];
        u8    state;
        u64   expires_ns;       /* 到期时间（单调时钟）*/
        u64   retry_ns;         /* 下一次重发 ARP 请求的时间 */
        int   tries;
    } arp[ARP_TABLE];
    spinlock arp_lock;
};

/* ============================================================ 初始化 */
/* 网卡探测 + 协议栈初始化。kmain 在 ata_init() 之后、smp_init() 之前调用。 */
void net_init(void);
void net_bootstrap(void);   /* 正常启动路径：有实网就 DHCP，不阻塞开机 */
/* 收包轮询：由定时器 tick 调用。用于两件事 ——
 *   1) 中断没接上时兜底收包（这是驱动必须能自证的降级路径）
 *   2) 有中断时以低频率兜住"中断恰好落在收包循环末尾"的竞态 */
void net_poll(void);
/* 协议定时器（ARP 重试、TCP 重传、DHCP 超时）。由定时器 tick 调用。 */
void net_timer_tick(void);
/* 定时器 tick 的统一入口（net_poll + net_timer_tick），由 interrupts.c 调。 */
void net_tick(void);

u32   net_iface_count(void);
netif *net_iface(u32 idx);
netif *net_iface_first(void);          /* 第一张**真实网卡**（无网卡则 NULL）*/
/* 真实网卡与回环接口分开数。lo 一律排在列表末尾（见 net.c 文件头约定），
 * 所以"前 net_hw_count() 个是真实网卡"就是全部规则。 */
u32    net_hw_count(void);
netif *net_hw_iface(u32 i);

/* 按索引格式化接口信息（给 SYS_NETIF 用，避免内核直接往用户态写结构体）*/
typedef struct reynux_netif {
    char  name[8];
    u8    mac[MAC_LEN];
    u16   _pad;
    ip4_t ip, mask, gw, dns;
    u32   link_up;
    u32   configured;
    u64   rx_packets, rx_bytes, tx_packets, tx_bytes, rx_dropped, tx_errors;
} reynux_netif;

/* 网络统计（给 SYS_NETINFO）*/
typedef struct reynux_netstat {
    u32 n_ifaces;
    u32 n_pci;
    u32 arp_hits, arp_misses;
    u32 ip_rx, ip_tx, ip_bad;
    u32 icmp_rx, icmp_tx;
    u32 udp_rx, udp_tx;
    u32 tcp_rx, tcp_tx, tcp_retrans;
    int dhcp_state;
} reynux_netstat;

u32 net_fill_iface(reynux_netif *out, u32 max);
int net_fill_iface_idx(reynux_netif *out, u32 idx);   /* 按索引取单张；越界返回 <0 */
void net_fill_stat(reynux_netstat *out);

/* ============================================================ 地址配置 */
int net_set_addr(netif *n, ip4_t ip, ip4_t mask, ip4_t gw);
void net_set_dns(netif *n, ip4_t dns);
int net_dhcp_start(netif *n);          /* 异步发起 DHCP（不阻塞）*/
int net_dhcp_wait(netif *n, u64 timeout_ns);   /* 等拿到地址或超时 */

/* ============================================================ socket ABI */
#define AF_INET     2
#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3

#define NET_BUF_SZ  8192

/* socket 选项 */
#define SO_RCVTIMEO 1       /* 参数是毫秒；0 = 无限阻塞 */
#define SO_REUSE    2

/* 这些由 kernel/net/socket.c 实现，kernel/syscall.c 只做参数搬运。
 * 返回值：0 或 -errno；*out_fd 是装入进程 fd 表的描述符。
 *
 * 为什么要传 process*：socket 的 fd 是走**同一条 VFS fd 表**的
 * （socket 本身就是个 vnode），所以"fd → socket"这一步得从进程的文件表
 * 里查回来。process->files 是公开字段，socket.c 直接读它即可，
 * 不需要给 VFS 加新接口。 */
struct process;
int  net_socket_create(struct process *p, int type, int *out_fd);
int  net_socket_bind(struct process *p, int fd, ip4_t ip, port_t port);
int  net_socket_connect(struct process *p, int fd, ip4_t ip, port_t port);
int  net_socket_sendto(struct process *p, int fd, const void *buf, u32 len,
                       ip4_t ip, port_t port);
int  net_socket_recvfrom(struct process *p, int fd, void *buf, u32 len,
                         ip4_t *ip, port_t *port);
int  net_socket_listen(struct process *p, int fd, int backlog);
int  net_socket_accept(struct process *p, int fd, ip4_t *ip, port_t *port,
                       int *out_fd);
int  net_socket_setopt(struct process *p, int fd, int opt, u64 val);
int  net_socket_local(struct process *p, int fd, ip4_t *ip, port_t *port);
int  net_socket_peer(struct process *p, int fd, ip4_t *ip, port_t *port);

/* ============================================================ ICMP 自检 */
/* 往指定地址发一个 ICMP echo 并等回复。
 * **用轮询实现**（不依赖中断、不依赖调度器），因为主要调用者是纯内核构型的
 * 开机自检 —— 那时没有一个可靠的可睡眠上下文可供使用。
 * 成功返回往返纳秒，超时返回 -1。 */
long net_ping(ip4_t dst, u16 seq, u64 timeout_ns);
long net_ping_on(netif *n, ip4_t dst, u16 seq, u64 timeout_ns);

/* 纯回环自检：不碰硬件，走 127.0.0.1 的完整 IP→ICMP 栈。
 * 这个测试的意义是**把"协议逻辑错"和"驱动/硬件错"分开** ——
 * 没有它，实网不通时你无法判断该查哪一层：两种故障的现象
 * （收不到回包）完全一样。
 * 返回 0 通过，< 0 失败。 */
int  net_loopback_selftest(void);
int  net_loopback_result(ip4_t *from, u16 *seq);

/* TCP 回环自检：在 lo 上跑一次完整的"listen → 三次握手 → 发数据 → 收数据"，
 * 走真实的 TCP 段处理路径。**不需要任何外部设备**，所以在纯内核构型里
 * 也能对"TCP 状态机到底对不对"给出一个确定答案 —— 这是"连一下网关 80 端口"
 * 做不到的（NAT 环境下那个测试收不到回应，既可能是我们对、也可能是对端不理）。
 * 返回 0 通过，< 0 = 失败且数值指出卡在哪一步。 */
int  net_selftest_tcp_loopback(void);
/* 上一次回环 TCP 自检实际搬运的字节数（没跑过时为 0）。只用于日志 */
u32  net_tcp_lb_bytes(void);

/* 纯内核构型的开机网络自检：打印接口信息、跑回环测试，
 * 有实网就 DHCP + ping 网关。**同步阻塞完成**（内部自己轮询），
 * 所以可以从 kmain 直接调，不需要调度器配合。
 * 返回 0 = 全部通过，> 0 = 通过但有降级（返回降级项数），< 0 = 失败。 */
int  net_kernel_selftest(void);

/* 由驱动在中断里汇报"这次中断收了多少包"（供"中断是否真的在工作"判定）*/
void net_note_irq_rx(u32 count);
/* 由 icmp_input 回填 ping 结果 */
void net_ping_note_reply(u16 seq, ip4_t from, u64 rtt_ns);


/* ============================================================ 内部工具 */
/* 网线字节序 16 位字段的内存访问（**不对齐安全**：IP 头里
 * total_len 在偏移 2 是 2 字节对齐的，但 TCP 头的很多字段不是）。
 * 直接用 u16* 解引用在 x86 上能跑，但那是碰巧；这里显式按字节拼。 */
static inline u16 be16_get(const void *p)
{
    const u8 *b = p;
    return (u16)(((u16)b[0] << 8) | b[1]);
}
static inline void be16_put(void *p, u16 v)
{
    u8 *b = p;
    b[0] = (u8)(v >> 8);
    b[1] = (u8)v;
}
static inline u32 be32_get(const void *p)
{
    const u8 *b = p;
    return ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3];
}
static inline void be32_put(void *p, u32 v)
{
    u8 *b = p;
    b[0] = (u8)(v >> 24); b[1] = (u8)(v >> 16);
    b[2] = (u8)(v >> 8);  b[3] = (u8)v;
}

/* 把 ip4_t 写进"网线字节序的 4 字节"。
 *
 * 这里**故意**写成一次裸 memcpy，而不是 `be32_put(p, bswap32(ip))`：
 * ip4_t 的定义就是"内存表示恰好等于网线字节序的那个原生 u32"，所以
 * memcpy 在任何字节序的机器上都正确 —— 它只是把定义搬出来而已。
 * 写成 bswap 反而错了：那是在假设本机是小端，把定义当成了巧合。
 * 这两个函数存在的意义是让读代码的人**一眼看出这里在做字节序相关的事**，
 * 而不是散落一地的裸 memcpy 让人不确定到底转没转。 */
static inline void ip4_put(void *p, ip4_t ip)   { memcpy(p, &ip, 4); }
static inline ip4_t ip4_get(const void *p)      { ip4_t v; memcpy(&v, p, 4); return v; }

/* 端口同理，而且这里**必须**和上面的 IP 用同一套约定 ——
 * 混用是这套代码最容易犯、也最难查的错：报文里的端口字段用 be16_get
 * 读出来是"主机序数值"（比如 80），而 socket 里存的 port_t 是
 * "网线序"（在小端机器上是 0x5000）。两者不等，于是
 *     收包时 sock_lookup(80 的两种写法) 永远匹配不上已绑定的 socket，
 * 现象是"UDP 包收得到、recvfrom 永远超时"；TCP 更隐蔽 ——
 * 监听 socket 匹配不上，于是每一个 SYN 都被当成"给未知端口的段"回 RST，
 * 表现为"连接被立刻拒绝"，看起来像对端没开服务。
 * 所以端口一律走 port_get / port_put，绝不用 be16_get 读端口字段。 */
static inline void port_put(void *p, port_t v)  { memcpy(p, &v, 2); }
static inline port_t port_get(const void *p)    { port_t v; memcpy(&v, p, 2); return v; }

/* 生成 ip4_t 的可读形式（调用方给缓冲，至少 16 字节）*/
char *ip4_fmt(ip4_t ip, char *buf, u32 bufsz);
