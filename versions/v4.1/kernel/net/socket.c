/*
 * ReyNux Kernel — 套接字层（socket）
 *
 * --------------------------------------------------- 最重要的一个设计决定
 * **socket 就是一个 vnode**，走和普通文件/管道完全同一条 fd 通路。
 *
 * 这带来三个直接好处，都是不这么做就要自己重写一遍的东西：
 *   1) read/write/close 不用新增系统调用。TCP 连接建立之后，
 *      用户态可以直接 read()/write()，因为 vfs_read → vnode_ops.read。
 *   2) close 的引用计数语义（fork 后共享、最后一个 close 才真正释放）
 *      直接复用 VFS 的 ref/unref，不必自己再发明一套。
 *   3) 管道重定向、dup2 之类的东西对 socket 天然成立 ——
 *      `exec 3<>/dev/tcp/...` 这种玩法在原理上就是通的。
 * 代价是 socket 必须有个 vnode 头，以及 read/write 的签名要迁就
 * vnode_ops（带 offset 参数，socket 用不到，忽略即可）。
 *
 * ---------------------------------------------------------- 阻塞与唤醒约定
 * 所有阻塞都发生在 **vnode_ops.read / accept / connect** 里，顺序固定为：
 *      spin_lock  →  检查条件  →  不满足则 wq_wait_locked（放锁+睡眠）
 *      →  被唤醒后重新拿锁 →  重新检查条件  →  ...
 * 这个"检查—睡眠"必须在**同一把锁**里完成，否则会丢唤醒：
 * 判断完还没入队时数据到了，wake 找不到等待者，于是自己一睡不醒。
 * （管道那边踩过同一个坑，见 kernel/fs/pipe.c 的文件头。）
 *
 * 唤醒方（收包路径，可能在 IRQ 上下文）的约定：
 *      spin_lock_irqsave  →  改状态  →  spin_unlock_irqrestore
 *      →  wq_wake_one/all（**必须在放锁之后**）
 * 放锁之后再唤醒，等待者拿到锁重查条件时必然能看到新的状态。
 *
 * ------------------------------------------------------------ 引用计数（坑）
 * socket 的 refs 由两个来源增加：fd 表（vfs_alloc_file → vn->ops->ref）
 * 和"被别的结构引用"（监听 socket 的 pending 子连接）。
 * 保证：refs 归零时才 kfree。释放路径必须先**从全局表里摘掉**再 kfree，
 * 否则收包路径可能刚查到它、还没来得及加锁，对象就没了 —— 这是最难复现
 * 的一类崩溃（只在收包和 close 恰好重叠时出现）。摘表的顺序是：
 *      spin_lock(表锁) → g_socks[i] = NULL → spin_unlock → kfree
 */
#include "net_internal.h"

socket *g_socks[SOCK_MAX];
static spinlock g_sock_lock;

/* 临时端口游标。从 49152 起（RFC 6335 的"动态/私有"区间），
 * 单调递增、回绕时跳过已占用的。 */
static port_t g_eph_cursor = 0;     /* 0 表示"还没初始化" */
#define EPH_PORT_MIN 49152
#define EPH_PORT_MAX 65535

/* ============================================================ 分配 / 释放 */
socket *sock_alloc(int type)
{
    uptr f = spin_lock_irqsave(&g_sock_lock);
    int slot = -1;
    for (int i = 0; i < SOCK_MAX; i++) {
        if (!g_socks[i]) { slot = i; break; }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_sock_lock, f);
        return 0;
    }
    socket *s = kzalloc(sizeof(*s));
    if (!s) {
        spin_unlock_irqrestore(&g_sock_lock, f);
        return 0;
    }
    g_socks[slot] = s;
    spin_unlock_irqrestore(&g_sock_lock, f);

    s->type = type;
    s->state = TCPS_CLOSED;
    s->rcv_wnd = NET_BUF_SZ;
    s->rcvtimeo_ms = 0;
    s->rto_ns = 1000000000ULL;          /* 初始 RTO 1s（RFC 6298 的下限）*/
    wq_init(&s->wq);
    atomic_store32(&s->refs, 1);
    return s;
}

void sock_free(socket *s)
{
    if (!s) return;

    /* 先从全局表摘掉，再释放内存（见文件头"引用计数"）。 */
    uptr f = spin_lock_irqsave(&g_sock_lock);
    for (int i = 0; i < SOCK_MAX; i++) {
        if (g_socks[i] == s) { g_socks[i] = 0; break; }
    }
    spin_unlock_irqrestore(&g_sock_lock, f);

    if (s->umsg)   kfree(s->umsg);
    if (s->rcv_buf) kfree(s->rcv_buf);
    kfree(s);
}

/* ref/unref 不设为 static：TCP 层要为"内核自检创建的连接"和
 * "监听 socket 挂起的子连接"管理引用，那些路径不在本文件里。 */
void sock_ref(socket *s)   { atomic_inc32(&s->refs); }
void sock_unref(socket *s)
{
    if (atomic_dec32(&s->refs) == 1)
        sock_free(s);
}

/* 懒分配 UDP 报文队列 */
static int sock_ensure_umsg(socket *s)
{
    if (s->umsg) return 0;
    s->umsg = kzalloc(sizeof(udpmsg) * UDP_MSG_MAX);
    return s->umsg ? 0 : REYNUX_ENOMEM;
}

/* 懒分配 TCP 接收缓冲 */
static int sock_ensure_rcvbuf(socket *s)
{
    if (s->rcv_buf) return 0;
    s->rcv_buf = kmalloc(NET_BUF_SZ);
    return s->rcv_buf ? 0 : REYNUX_ENOMEM;
}

/* ============================================================ 端口 */
port_t sock_alloc_port(void)
{
    uptr f = spin_lock_irqsave(&g_sock_lock);
    if (!g_eph_cursor)
        g_eph_cursor = EPH_PORT_MIN;

    port_t start = g_eph_cursor;
    port_t got = 0;
    u32 span = EPH_PORT_MAX - EPH_PORT_MIN + 1;
    for (u32 i = 0; i < span; i++) {
        port_t cand = (port_t)(EPH_PORT_MIN + ((start - EPH_PORT_MIN + i) % span));
        int used = 0;
        for (int k = 0; k < SOCK_MAX; k++) {
            socket *o = g_socks[k];
            if (o && o->lport == htons(cand)) { used = 1; break; }
        }
        if (!used) { got = cand; g_eph_cursor = (port_t)(cand + 1); break; }
    }
    spin_unlock_irqrestore(&g_sock_lock, f);

    if (!got) return 0;
    if (g_eph_cursor > EPH_PORT_MAX) g_eph_cursor = EPH_PORT_MIN;
    return htons(got);
}

int sock_port_in_use(netif *n, port_t port)
{
    (void)n;
    uptr f = spin_lock_irqsave(&g_sock_lock);
    int used = 0;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket *o = g_socks[i];
        if (o && o->lport == port) { used = 1; break; }
    }
    spin_unlock_irqrestore(&g_sock_lock, f);
    return used;
}

/* ============================================================ 查找
 * 收包路径用它把 (本地端口, 对端) 映射到一个 socket。
 * 匹配优先级：完全匹配 > 只匹配本地端口 > 监听 socket。
 * 这个顺序是必须的：一台机器上可以同时有一个"监听 80 的 socket"和
 * 若干"已连接到 80 的 socket"（它们的本地端口各不相同，但监听 socket
 * 的本地端口是 80）。先找精确匹配就不会把已连接连接的数据喂给监听者。 */
socket *sock_lookup(netif *n, port_t lport, int type)
{
    uptr f = spin_lock_irqsave(&g_sock_lock);
    socket *best = 0;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket *o = g_socks[i];
        if (!o || o->type != type) continue;
        if (o->lport != lport) continue;
        if (o->state == TCPS_LISTEN) { if (!best) best = o; continue; }
        best = o;
        break;
    }
    spin_unlock_irqrestore(&g_sock_lock, f);
    (void)n;
    return best;
}

static socket *sock_lookup_full(netif *n, port_t lport, ip4_t paddr, port_t pport,
                                int type)
{
    uptr f = spin_lock_irqsave(&g_sock_lock);
    socket *best = 0, *listen = 0;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket *o = g_socks[i];
        if (!o || o->type != type) continue;
        if (o->lport != lport) continue;
        if (o->state == TCPS_LISTEN) { if (!listen) listen = o; continue; }
        if (o->paddr == paddr && o->pport == pport) { best = o; break; }
        if (o->paddr == IP4_NONE && !best) best = o;   /* 未连接（UDP 常见）*/
    }
    spin_unlock_irqrestore(&g_sock_lock, f);
    (void)n;
    return best ? best : listen;
}

void sock_wake(socket *s)
{
    if (s) wq_wake_all(&s->wq);
}

void sock_on_addr_change(netif *n) { (void)n; }

/* ============================================================ 投递 */
int sock_deliver_udp(netif *n, ip4_t src, port_t sport,
                     ip4_t dst, port_t dport, const u8 *data, u32 len)
{
    socket *s = sock_lookup_full(n, dport, src, sport, SOCK_DGRAM);
    if (!s) return 0;
    if (sock_ensure_umsg(s) < 0) return 0;
    if (len > UDP_MSG_SZ) {                 /* 截断而不是拒绝 */
        len = UDP_MSG_SZ;
    }

    uptr f = spin_lock_irqsave(&s->wq.lock);
    if (s->um_count >= UDP_MSG_MAX) {
        /* 队列满：**丢最旧的**而不是丢最新的。
         * 丢最新的话，一个持续高速的发送方会把队列钉死在"永远满、
         * 应用读到的永远是旧包"，而且新包全靠对端重传 —— 对端根本
         * 不会重传（UDP 没有重传）。丢最旧至少让应用看到"最近的"数据。 */
        s->um_head = (s->um_head + 1) % UDP_MSG_MAX;
        s->um_count--;
        n->rx_dropped++;
    }
    int idx = (s->um_head + s->um_count) % UDP_MSG_MAX;
    udpmsg *m = &s->umsg[idx];
    m->len = len;
    m->src = src;
    m->sport = sport;
    memcpy(m->data, data, len);
    s->um_count++;
    s->rx_bytes += len;
    spin_unlock_irqrestore(&s->wq.lock, f);

    sock_wake(s);           /* 放锁之后唤醒，见文件头约定 */
    return 1;
}

/* TCP 段交给 tcp.c 的状态机 —— 它的状态迁移比 UDP 复杂得多，
 * 单独放一个文件。这里只做"找到 socket 并转交"。 */
int sock_deliver_tcp(netif *n, ip4_t src, port_t sport,
                     ip4_t dst, port_t dport, const u8 *seg, u32 len)
{
    socket *s = sock_lookup_full(n, dport, src, sport, SOCK_STREAM);
    if (!s) return 0;
    return tcp_input_segment(n, s, src, sport, seg, len);
}

/* TCP 收到数据后调用（在 tcp.c 里），把有序字节塞进环形缓冲 */
/* 接收缓冲写入的**核心**。调用方必须已经持有 s->wq.lock。
 *
 * 为什么必须把它和加锁版本分开（这不是洁癖，是一个真挂死过的 bug）：
 *   TCP 的收包路径 tcp_input_segment 一进门就 spin_lock_irqsave(&s->wq.lock)，
 *   然后在**持锁状态**下把数据交给这里。如果这里再自己加一次同一把锁，
 *   而 spinlock 是不可重入的，第二次加锁会在同一个 CPU 上原地自旋到死。
 *   更糟的是 irqsave 已经把中断关了 —— 连时钟都停，于是现象是
 *   "内核在两行日志之间彻底静止"，没有任何 panic、没有任何寄存器 dump。
 *
 *   这个 bug 只在**真的传到用户数据**时才会触发：三次握手、纯 ACK、FIN
 *   都不带数据，所以握手能成功、看起来"TCP 通了"，一到发数据就死。
 *   反过来说，它和网卡型号、和是不是回环都无关 —— 任何接口上跑 TCP
 *   都会撞上，只是回环自检让它第一次被暴露出来。 */
int sock_rx_push_locked(socket *s, const u8 *data, u32 len)
{
    /* kmalloc 只拿 heap_lock、不睡眠，所以在关中断的持锁上下文里调用是安全的
     * （见 kernel/heap.c）。这是这里敢在持锁状态下按需分配缓冲的前提。 */
    if (sock_ensure_rcvbuf(s) < 0) return REYNUX_ENOMEM;

    u32 space = NET_BUF_SZ - s->rcv_count;
    u32 take = MIN(len, space);
    for (u32 i = 0; i < take; i++) {
        u32 idx = (s->rcv_head + s->rcv_count) % NET_BUF_SZ;
        s->rcv_buf[idx] = data[i];
        s->rcv_count++;
    }
    s->rx_bytes += take;
    s->rcv_wnd = NET_BUF_SZ - s->rcv_count;
    return (int)take;
}

/* 自带加锁的版本：给"调用方没有持锁"的场合用。
 * 唤醒放在解锁之后 —— 见文件头"等待队列的唤醒必须在锁外"那条约定。 */
int sock_rx_push(socket *s, const u8 *data, u32 len)
{
    uptr f = spin_lock_irqsave(&s->wq.lock);
    int take = sock_rx_push_locked(s, data, len);
    spin_unlock_irqrestore(&s->wq.lock, f);

    if (take > 0) sock_wake(s);
    return take;
}

static u32 sock_rx_take(socket *s, u8 *out, u32 max)
{
    uptr f = spin_lock_irqsave(&s->wq.lock);
    u32 n = MIN(max, s->rcv_count);
    for (u32 i = 0; i < n; i++) {
        out[i] = s->rcv_buf[s->rcv_head];
        s->rcv_head = (s->rcv_head + 1) % NET_BUF_SZ;
    }
    s->rcv_count -= n;
    s->rcv_wnd = NET_BUF_SZ - s->rcv_count;
    spin_unlock_irqrestore(&s->wq.lock, f);
    return n;
}

u32 sock_rx_pending(socket *s)
{
    uptr f = spin_lock_irqsave(&s->wq.lock);
    u32 n = s->rcv_count;
    spin_unlock_irqrestore(&s->wq.lock, f);
    return n;
}

/* 非阻塞取走接收缓冲里已有的字节（内核自检用，见 net_internal.h 说明）。
 * 直接复用 sock_rx_take，所以"取走"这件事只有一份实现。 */
int sock_rx_read(socket *s, void *buf, u32 max)
{
    if (!s || !buf || !max) return 0;
    return (int)sock_rx_take(s, (u8 *)buf, max);
}

/* ============================================================ vnode_ops */
static int sock_vn_read(vnode *vn, void *buf, u64 off, u64 len)
{
    (void)off;
    socket *s = (socket *)vn->priv;
    if (!len) return 0;

    if (s->type == SOCK_DGRAM) {
        /* UDP：一次调用正好吐出一个报文（报文边界必须保留）*/
        spin_lock(&s->wq.lock);
        for (;;) {
            if (s->um_count > 0) break;
            if (s->rcvtimeo_ms) {
                spin_unlock(&s->wq.lock);
                return REYNUX_ETIMEDOUT;
            }
            wq_wait_locked(&s->wq);
            spin_lock(&s->wq.lock);
        }
        udpmsg *m = &s->umsg[s->um_head];
        u32 n = MIN(len, (u64)m->len);
        memcpy(buf, m->data, n);
        s->um_head = (s->um_head + 1) % UDP_MSG_MAX;
        s->um_count--;
        spin_unlock(&s->wq.lock);
        return (int)n;
    }

    /* TCP：字节流，先阻塞到有数据 */
    spin_lock(&s->wq.lock);
    for (;;) {
        if (s->rcv_count > 0) break;
        /* 对端已关闭且没有残留数据 → EOF（返回 0）*/
        if (s->state == TCPS_CLOSE_WAIT || s->state == TCPS_CLOSED ||
            s->state == TCPS_LAST_ACK || s->state == TCPS_TIME_WAIT) {
            spin_unlock(&s->wq.lock);
            return 0;
        }
        if (s->rcvtimeo_ms) {
            spin_unlock(&s->wq.lock);
            return REYNUX_ETIMEDOUT;
        }
        wq_wait_locked(&s->wq);       /* 放锁 + 睡眠 */
        spin_lock(&s->wq.lock);
    }
    spin_unlock(&s->wq.lock);
    return (int)sock_rx_take(s, buf, (u32)len);
}

/* UDP 发送的唯一实现。用户态 sendto、vnode write、内核自检都走这里。 */
static int sock_udp_send(socket *s, ip4_t dst, port_t dpt,
                         const void *buf, u32 len)
{
    if (s->type != SOCK_DGRAM) return REYNUX_EINVAL;
    if (!dpt) return REYNUX_EINVAL;
    if (!s->n) s->n = net_iface_first();
    if (!s->n) return REYNUX_EIO;
    if (!s->lport) {
        s->lport = sock_alloc_port();
        if (!s->lport) return REYNUX_ENOBUFS;
    }
    ip4_t src = s->laddr ? s->laddr : s->n->ip;
    int rc = udp_output_raw(s->n, src, dst, s->lport, dpt, buf, len);
    if (rc == 0) { s->tx_bytes += len; return (int)len; }
    return rc;
}

static int sock_vn_write(vnode *vn, const void *buf, u64 off, u64 len)
{
    (void)off;
    socket *s = (socket *)vn->priv;
    if (!len) return 0;

    if (s->type == SOCK_DGRAM) {
        /* UDP 的 write 需要一个默认对端（connect 过的）。
         * 这是刻意的：让 write 悄悄发到一个"猜出来的"地址看起来很友好，
         * 但会让"忘了 connect 就 write"变成静默发错人，而不是一个明确错误。 */
        if (s->paddr == IP4_NONE || s->pport == 0)
            return REYNUX_ENOTCONN;
        return sock_udp_send(s, s->paddr, s->pport, buf, (u32)len);
    }

    return tcp_send_data(s, buf, (u32)len);
}

/* 最后一个 fd 引用消失前的收尾。**必须在 refs 归零之前调**，
 * 因为收尾要发包（FIN/RST），而发包需要 socket 结构还活着。 */
static void sock_prepare_release(socket *s)
{
    switch (s->state) {
    case TCPS_ESTABLISHED:
    case TCPS_SYN_SENT:
    case TCPS_SYN_RCVD:
    case TCPS_CLOSE_WAIT:
        tcp_abort(s, 0);            /* 优雅关闭：发 FIN */
        break;
    case TCPS_LISTEN:
        /* 监听 socket 关闭时把挂起的子连接一并清掉，否则它们会永远留在
         * 全局表里（再也没有人会来 accept 了）。 */
        for (int i = 0; i < s->n_pending; i++) {
            if (s->pending[i]) {
                s->pending[i]->parent = 0;
                sock_unref(s->pending[i]);
                s->pending[i] = 0;
            }
        }
        s->n_pending = 0;
        break;
    default:
        break;
    }
}

static void sock_vn_ref(vnode *vn)
{
    socket *s = (socket *)vn->priv;
    atomic_inc32(&vn->refs);
    sock_ref(s);
}

static void sock_vn_unref(vnode *vn)
{
    socket *s = (socket *)vn->priv;
    atomic_dec32(&vn->refs);

    /* refs == 1 表示"只剩 sock_alloc 那一份"，也就是所有 fd 和内部引用
     * 都没了 —— 这正是"最后一个 close"。 */
    if (atomic_load32(&s->refs) == 1)
        sock_prepare_release(s);

    sock_unref(s);      /* 归零则真正释放（先摘表再 free，见文件头） */
}

static const vnode_ops sock_ops = {
    .read = sock_vn_read, .write = sock_vn_write,
    .ref = sock_vn_ref,   .unref = sock_vn_unref,
};

/* ============================================================ fd → socket */
socket *sock_of_fd(process *p, int fd)
{
    if (!p || fd < 0 || (u32)fd >= p->file_count) return 0;
    file *fl = p->files[fd];
    if (!fl || !fl->vn) return 0;
    if (fl->vn->ops != &sock_ops) return 0;
    return (socket *)fl->vn->priv;
}

/* ============================================================ 公开 API */
/* 把 socket 装进进程 fd 表。
 *
 * 引用计数的配对规则（这是最容易漏的一处）：
 *   sock_alloc() 给出一个初始引用（refs=1），代表"这个对象存在"。
 *   vfs_alloc_file 成功时会对 vnode 再 ref 一次（refs=2），
 *   此时 fd 已经能独立持有这个 socket，所以**必须把初始那一份放掉**，
 *   否则每个 socket 都会永久多一个引用、永远不释放。
 *   失败时不放 —— 调用方看到错误码后会自己 unref 并回收。 */
static int sock_install_fd(process *p, socket *s, int *out_fd)
{
    s->vn.ops = &sock_ops;
    s->vn.type = VN_DEV;          /* 字符设备语义：无 size、可阻塞 */
    s->vn.priv = s;
    int rc = vfs_alloc_file(p, &s->vn, O_RDWR, out_fd);
    if (rc == 0)
        sock_unref(s);
    return rc;
}

int sock_accept_enqueue(socket *ls, socket *child)
{
    uptr f = spin_lock_irqsave(&ls->wq.lock);
    if (ls->n_pending >= (int)ARRAY_SIZE(ls->pending)) {
        spin_unlock_irqrestore(&ls->wq.lock, f);
        return REYNUX_ENOBUFS;
    }
    ls->pending[ls->n_pending++] = child;
    child->parent = ls;
    spin_unlock_irqrestore(&ls->wq.lock, f);
    sock_wake(ls);
    return 0;
}

int net_socket_create(process *p, int type, int *out_fd)
{
    if (!p || !out_fd) return REYNUX_EINVAL;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return REYNUX_EINVAL;

    socket *s = sock_alloc(type);
    if (!s) return REYNUX_ENOBUFS;
    s->n = net_iface_first();

    int rc = sock_install_fd(p, s, out_fd);
    if (rc < 0) { sock_unref(s); return rc; }
    return 0;
}

int net_socket_bind(process *p, int fd, ip4_t ip, port_t port)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;
    if (s->lport) return REYNUX_EINVAL;         /* 已绑定 */
    if (!s->n) s->n = net_iface_first();
    if (!s->n) return REYNUX_EIO;

    if (port == 0) {
        port = sock_alloc_port();
        if (!port) return REYNUX_ENOBUFS;
    } else {
        /* 显式指定端口：检查冲突。
         * 不做检查的后果是两个 socket 绑同一个端口，谁收到包取决于
         * 遍历顺序 —— 表现为"随机的连接错乱"，几乎无法调试。
         * STREAM 允许：listen 会在这个端口上再接受连接，
         * 已建立连接的 socket 用的是各自的临时本地端口，不冲突。 */
        if (sock_port_in_use(s->n, port) && s->type != SOCK_STREAM)
            return REYNUX_EADDRINUSE;
    }

    /* IP4_ANY 表示"不确定用哪个本地地址"：拿接口的主地址顶上。
     * 取接口地址而不是保留 0.0.0.0，是因为 0.0.0.0 在发送时会被当成
     * "本机所有地址"，而在接收匹配时会跟任何地址都相等 —— 那会让
     * "未绑定"和"绑到 0.0.0.0"两种状态无法区分。 */
    if (ip == IP4_ANY && s->n)
        ip = s->n->ip;

    s->laddr = ip;
    s->lport = port;
    s->state = TCPS_CLOSED;
    return 0;
}

int net_socket_connect(process *p, int fd, ip4_t ip, port_t port)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;
    if (s->type != SOCK_STREAM) {
        /* UDP 的 connect 只是记下默认对端，不发包 */
        s->paddr = ip; s->pport = port;
        if (!s->lport) {
            s->lport = sock_alloc_port();
            if (!s->lport) return REYNUX_ENOBUFS;
        }
        if (s->laddr == IP4_ANY && s->n) s->laddr = s->n->ip;
        s->state = TCPS_ESTABLISHED;
        return 0;
    }

    if (!s->n) s->n = net_iface_first();
    if (!s->n) return REYNUX_EIO;
    if (!s->n->configured && ip4_oct(ip, 0) != 127 && ip != IP4_BCAST)
        return REYNUX_EIO;
    if (!s->lport) {
        s->lport = sock_alloc_port();
        if (!s->lport) return REYNUX_ENOBUFS;
    }
    if (s->laddr == IP4_ANY) s->laddr = s->n->ip;
    s->paddr = ip;
    s->pport = port;
    return tcp_connect_start(s);
}

int net_socket_sendto(process *p, int fd, const void *buf, u32 len,
                      ip4_t ip, port_t port)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;

    if (s->type == SOCK_DGRAM) {
        ip4_t  dst = ip   ? ip   : s->paddr;
        port_t dpt = port ? port : s->pport;
        return sock_udp_send(s, dst, dpt, buf, len);
    }
    return tcp_send_data(s, buf, len);
}

int net_socket_recvfrom(process *p, int fd, void *buf, u32 len,
                        ip4_t *ip, port_t *port)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;

    if (s->type == SOCK_DGRAM) {
        spin_lock(&s->wq.lock);
        for (;;) {
            if (s->um_count > 0) break;
            if (s->rcvtimeo_ms) {
                spin_unlock(&s->wq.lock);
                return REYNUX_ETIMEDOUT;
            }
            wq_wait_locked(&s->wq);
            spin_lock(&s->wq.lock);
        }
        udpmsg *m = &s->umsg[s->um_head];
        u32 n = MIN(len, m->len);
        memcpy(buf, m->data, n);
        if (ip)   *ip = m->src;
        if (port) *port = m->sport;
        s->um_head = (s->um_head + 1) % UDP_MSG_MAX;
        s->um_count--;
        spin_unlock(&s->wq.lock);
        return (int)n;
    }

    int n = sock_vn_read(&s->vn, buf, 0, len);
    if (n >= 0) {
        if (ip)   *ip = s->paddr;
        if (port) *port = s->pport;
    }
    return n;
}

int net_socket_listen(process *p, int fd, int backlog)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;
    if (s->type != SOCK_STREAM) return REYNUX_EINVAL;
    if (!s->lport) {
        s->lport = sock_alloc_port();
        if (!s->lport) return REYNUX_ENOBUFS;
    }
    if (s->laddr == IP4_ANY && s->n) s->laddr = s->n->ip;
    if (!s->n) s->n = net_iface_first();
    s->state = TCPS_LISTEN;
    (void)backlog;
    return 0;
}

int net_socket_accept(process *p, int fd, ip4_t *ip, port_t *port, int *out_fd)
{
    socket *ls = sock_of_fd(p, fd);
    if (!ls) return REYNUX_EBADF;
    if (ls->state != TCPS_LISTEN) return REYNUX_EINVAL;

    spin_lock(&ls->wq.lock);
    for (;;) {
        if (ls->n_pending > 0) break;
        if (ls->rcvtimeo_ms) {
            spin_unlock(&ls->wq.lock);
            return REYNUX_ETIMEDOUT;
        }
        wq_wait_locked(&ls->wq);
        spin_lock(&ls->wq.lock);
    }
    socket *child = ls->pending[0];
    for (int i = 1; i < ls->n_pending; i++)
        ls->pending[i - 1] = ls->pending[i];
    ls->pending[--ls->n_pending] = 0;
    spin_unlock(&ls->wq.lock);

    if (!child) return REYNUX_EAGAIN;
    child->parent = 0;
    child->accepted = 1;
    if (ip)   *ip = child->paddr;
    if (port) *port = child->pport;

    /* sock_install_fd 内部已经做完引用配对（fd 持有、初始引用已放），
     * 所以这里不需要再动引用计数。 */
    int rc = sock_install_fd(p, child, out_fd);
    if (rc < 0) { sock_unref(child); return rc; }
    return 0;
}

int net_socket_setopt(process *p, int fd, int opt, u64 val)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;
    switch (opt) {
    case SO_RCVTIMEO: s->rcvtimeo_ms = val; return 0;
    case SO_REUSE:    return 0;              /* 语义上接受，不做额外处理 */
    default:          return REYNUX_EINVAL;
    }
}

int net_socket_local(process *p, int fd, ip4_t *ip, port_t *port)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;
    if (ip)   *ip = s->laddr;
    if (port) *port = s->lport;
    return 0;
}

int net_socket_peer(process *p, int fd, ip4_t *ip, port_t *port)
{
    socket *s = sock_of_fd(p, fd);
    if (!s) return REYNUX_EBADF;
    if (ip)   *ip = s->paddr;
    if (port) *port = s->pport;
    return 0;
}

/* ============================================================ 定时 / 收尾 */
void sock_timer(void)
{
    /* TIME_WAIT 回收。TIME_WAIT 存在的意义是"让迟到的旧报文在网络里
     * 自然消亡"，所以这段时间里这个端口不能被复用（否则旧报文会窜进
     * 新连接，表现为"新连接收到上一轮的数据"）。
     * 本实现取 30 秒而不是 RFC 的 2MSL=120 秒：这是个自用的玩具栈，
     * 30 秒足够覆盖本地虚拟网络里可能出现的最大往返延迟，而 2 分钟的
     * 端口占用延迟在频繁 connect/close 的自检里会明显拖慢流程。 */
    u64 now = net_now();
    for (int i = 0; i < SOCK_MAX; i++) {
        socket *s = g_socks[i];
        if (!s) continue;
        if (s->state == TCPS_TIME_WAIT && s->timewait_ns &&
            now >= s->timewait_ns) {
            s->state = TCPS_CLOSED;
            s->timewait_ns = 0;
            sock_wake(s);
        }
    }
}

void sock_init(void)
{
    spin_init(&g_sock_lock, "sock");
    memset(g_socks, 0, sizeof(g_socks));
    g_eph_cursor = 0;
}
