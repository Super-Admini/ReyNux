/*
 * ReyNux Kernel — 同步原语：自旋锁（ticket）、等待队列、自旋锁辅助
 *
 * ticket lock：每 CPU 公平排队，避免惊群；owner_cpu 便于死锁诊断。
 * spin_lock_irqsave 保存并清除 EFLAGS.IF，返回 flags；restore 时恢复。
 */
#include "reynux/kernel.h"

void spin_init(spinlock *l, const char *name)
{
    atomic_store32(&l->ticket, 0);
    atomic_store32(&l->serving, 0);
    l->owner_cpu = 0xFFFFFFFFu;
    l->name = name;
    l->depth = 0;
}

void spin_lock(spinlock *l)
{
    u32 t = atomic_fetch_add32(&l->ticket, 1);
    for (;;) {
        if (atomic_load32(&l->serving) == t) break;
        cpu_relax();
    }
    l->owner_cpu = this_cpu()->idx;
}

void spin_unlock(spinlock *l)
{
    l->owner_cpu = 0xFFFFFFFFu;
    atomic_fetch_add32(&l->serving, 1);
}

int spin_trylock(spinlock *l)
{
    u32 t = atomic_load32(&l->ticket);
    atomic32 e = { t };
    u32 next = t + 1;
    if (atomic_cas32(&l->ticket, &e.v, next)) {
        l->owner_cpu = this_cpu()->idx;
        return 1;
    }
    return 0;
}

uptr spin_lock_irqsave(spinlock *l)
{
    u64 flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags));
    spin_lock(l);
    return (uptr)flags;
}

void spin_unlock_irqrestore(spinlock *l, uptr flags)
{
    spin_unlock(l);
    if (flags & 0x200) {    /* IF */
        __asm__ volatile("sti");
    }
}

/* ------------------------------------------------------------- 等待队列 */
void wq_init(wait_queue *wq)
{
    spin_init(&wq->lock, "wq");
    list_init(&wq->waiters);
}

void wq_wait_locked(wait_queue *wq)
{
    thread *t = current_thread();
    t->state = TS_WAITING;
    t->waiting_on = wq;
    list_push_back(&wq->waiters, &t->wait_link);
    spin_unlock(&wq->lock);
    schedule();
    /* 唤醒后返回；锁由调用者按需重取 */
}

int wq_wait(wait_queue *wq)
{
    spin_lock(&wq->lock);
    wq_wait_locked(wq);
    spin_lock(&wq->lock);
    spin_unlock(&wq->lock);
    return current_thread()->wait_result;
}

void wq_wake_one(wait_queue *wq)
{
    spin_lock(&wq->lock);
    list_node *n = list_pop_front(&wq->waiters);
    if (n) {
        thread *t = CONTAINER_OF(n, thread, wait_link);
        t->wait_result = 0;
        t->waiting_on = NULL;
        /* 不要在这里写 t->state = TS_READY：sched_enqueue() 内部会设。
         * 提前设过就会命中它旧的 "已经是 READY 就早退" 分支，线程被标记
         * 为就绪却没有进 runqueue —— 永远醒不过来的睡死。 */
        spin_unlock(&wq->lock);
        sched_enqueue(t);
        sched_set_need_resched();
    } else {
        spin_unlock(&wq->lock);
    }
}

void wq_wake_all(wait_queue *wq)
{
    spin_lock(&wq->lock);
    while (!list_empty(&wq->waiters)) {
        list_node *n = list_pop_front(&wq->waiters);
        thread *t = CONTAINER_OF(n, thread, wait_link);
        t->wait_result = 0;
        t->waiting_on = NULL;
        spin_unlock(&wq->lock);
        sched_enqueue(t);         /* 同上：状态由 sched_enqueue 负责 */
        sched_set_need_resched();
        spin_lock(&wq->lock);
    }
    spin_unlock(&wq->lock);
}
