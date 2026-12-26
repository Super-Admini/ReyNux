/*
 * ReyNux Kernel — IPC：同步 endpoint（rendezvous）+ 异步 channel（位通知）
 *
 * endpoint：send 阻塞直到有 recv；recv 阻塞直到有 send；可随消息传递
 *          capability（cap_transfer）。seL4 同源语义。
 * channel：64 位异步通知；notify 置位并唤醒一个等待者；poll 取走位。
 */
#include "reynux/kernel.h"

static kmem_cache *ep_cache;
static kmem_cache *ch_cache;

void ipc_init(void)
{
    ep_cache = kmem_cache_create("endpoint", sizeof(endpoint));
    ch_cache = kmem_cache_create("channel", sizeof(channel));
}

endpoint *endpoint_create(void)
{
    endpoint *e = kmem_cache_alloc(ep_cache);
    if (!e) return NULL;
    memset(e, 0, sizeof(*e));
    kobject_init(&e->hdr, KOBJ_ENDPOINT);
    spin_init(&e->lock, "ep");
    list_init(&e->senders);
    list_init(&e->receivers);
    return e;
}

channel *channel_create(void)
{
    channel *c = kmem_cache_alloc(ch_cache);
    if (!c) return NULL;
    memset(c, 0, sizeof(*c));
    kobject_init(&c->hdr, KOBJ_CHANNEL);
    spin_init(&c->lock, "ch");
    atomic_store64(&c->pending, 0);
    wq_init(&c->wq);
    return c;
}

/* 同步 send：阻塞至对端 recv。msg 内嵌小消息 + cap 传递。 */
typedef struct ep_blocked {
    ipc_kmsg *msg;
    thread *t;
    int done;
} ep_blocked;

int ipc_send(process *p, u64 ep_handle, ipc_kmsg *msg)
{
    endpoint *e = (endpoint *)cap_lookup(p, ep_handle, CAP_WRITE);
    if (!e) return REYNUX_EBADF;

    uptr f = spin_lock_irqsave(&e->lock);
    /* 检查是否有等待的接收者 */
    if (!list_empty(&e->receivers)) {
        list_node *n = list_pop_front(&e->receivers);
        thread *rt = CONTAINER_OF(n, thread, wait_link);
        /* 把消息写入接收者预存的缓冲 */
        /* 简化：接收者在 rt->entry_arg 里存了目标缓冲指针 */
        ipc_kmsg *dst = (ipc_kmsg *)rt->entry_arg;
        if (dst) memcpy(dst, msg, sizeof(*msg));
        rt->wait_result = 0;
        rt->state = TS_READY;
        rt->waiting_on = NULL;
        spin_unlock_irqrestore(&e->lock, f);
        wakeup_thread(rt);
        return 0;
    }
    /* 无接收者：阻塞自己 */
    thread *cur = current_thread();
    cur->entry_arg = (u64)msg;   /* 临时存消息指针（接收者读）*/
    cur->state = TS_WAITING;
    cur->waiting_on = (wait_queue *)e;
    list_push_back(&e->senders, &cur->wait_link);
    spin_unlock_irqrestore(&e->lock, f);
    schedule();
    return cur->wait_result;
}

int ipc_recv(process *p, u64 ep_handle, ipc_kmsg *out)
{
    endpoint *e = (endpoint *)cap_lookup(p, ep_handle, CAP_READ);
    if (!e) return REYNUX_EBADF;
    uptr f = spin_lock_irqsave(&e->lock);
    if (!list_empty(&e->senders)) {
        list_node *n = list_pop_front(&e->senders);
        thread *st = CONTAINER_OF(n, thread, wait_link);
        ipc_kmsg *src = (ipc_kmsg *)st->entry_arg;
        if (src) memcpy(out, src, sizeof(*out));
        st->wait_result = 0;
        st->state = TS_READY;
        st->waiting_on = NULL;
        spin_unlock_irqrestore(&e->lock, f);
        wakeup_thread(st);
        return 0;
    }
    thread *cur = current_thread();
    cur->entry_arg = (u64)out;
    cur->state = TS_WAITING;
    cur->waiting_on = (wait_queue *)e;
    list_push_back(&e->receivers, &cur->wait_link);
    spin_unlock_irqrestore(&e->lock, f);
    schedule();
    return cur->wait_result;
}

int channel_notify(process *p, u64 ch_handle, u64 bits)
{
    channel *c = (channel *)cap_lookup(p, ch_handle, CAP_WRITE);
    if (!c) return REYNUX_EBADF;
    atomic_fetch_or64(&c->pending, bits);
    wq_wake_one(&c->wq);
    return 0;
}

int channel_poll(process *p, u64 ch_handle, u64 *bits)
{
    channel *c = (channel *)cap_lookup(p, ch_handle, CAP_READ);
    if (!c) return REYNUX_EBADF;
    u64 cur;
    do {
        cur = atomic_load64(&c->pending);
    } while (!atomic_cas64(&c->pending, &cur, 0));
    if (bits) *bits = cur;
    return cur ? 1 : 0;
}
