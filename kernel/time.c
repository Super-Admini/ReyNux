/*
 * ReyNux Kernel — 时间子系统：TSC 单调时钟 + 定时器轮（有序链表，v0.1）
 */
#include "reynux/kernel.h"

static u64 boot_tsc;
static atomic64 uptime_ns;

typedef struct timer {
    list_node link;
    u64 deadline_ns;
    void (*fn)(void *);
    void *arg;
    int armed;
} timer;

static spinlock timer_lock = SPINLOCK_INIT("timer");
static list timer_list;

/*
 * 定时器回调池。
 *
 * 这是一张**静态**表：槽位用完时 timer_call_after() 返回 -1，由调用方
 * 决定怎么处理（SYS_SLEEP 现在返回 EAGAIN，不再把线程置成永远无人
 * 唤醒的 WAITING）。
 * 调用者目前只有 SYS_SLEEP 一条（每个睡眠中的线程占一个槽），
 * 所以 64 个槽在单核上够用；但 100 核上同时睡眠的线程很容易超过 64。
 * 提到 256（每个 timer 约 48 字节，总共约 12KB）就够了，池满仍会
 * 打一次性告警：这类静默失败比失败本身更难查。
 */
#define TIMER_POOL 256
static timer pool[TIMER_POOL];
static u32 timer_pool_exhausted;

/* 全局 TSC 频率：BSP 校准一次，AP 直接沿用。
 * 见 tsc_to_ns() 上方关于"绝不能回落成 1GHz 猜测"的说明。 */
static u64 g_tsc_hz;

void time_init(void)
{
    /* 校准 TSC：粗略 */
    u64 hz = time_calibrate_tsc();
    if (hz < 1000000) hz = 1000000000ULL;   /* 兜底 1GHz */
    g_tsc_hz = hz;
    this_cpu()->tsc_hz = hz;
    boot_tsc = rdtscp();
    atomic_store64(&uptime_ns, 0);
    list_init(&timer_list);
    for (u32 i = 0; i < TIMER_POOL; i++) {
        pool[i].armed = 0;
        /* list_init() 接收的是 list*，不是链表节点。这里只需把节点的
         * prev/next 清空（两者布局相同，之前只是碰巧没出事）。 */
        pool[i].link.prev = NULL;
        pool[i].link.next = NULL;
    }
    klog(7,"[time] tsc_hz=%llu MHz\n", hz / 1000000);
}

u64 time_tsc_hz(void) { return g_tsc_hz; }

u64 tsc_to_ns(u64 tsc)
{
    /* 优先本 CPU 的校准值，AP 没校准就回落到全局值。
     * **绝不能直接回落到 1GHz 这个猜测值**：AP 的 tsc_hz 是 0，
     * 于是它的 time_uptime_ns() 会用 1e9 去除 TSC —— 在 2.8GHz 的机器上
     * 得到的时间轴只有真实值的 1/2.8。而 sched_tick(now_ns) 正是拿它算
     * vruntime 增量（delta = now_ns - last_tick），结果是被调度到 AP 上的
     * 线程时间片凭空放大几倍、优先级完全失真，现象是"某些 CPU 上跑得特别
     * 慢"，几乎不会有人往时间源上想。
     * （用 128 位中间量避免 64 位溢出与精度损失）*/
    u64 hz = this_cpu()->tsc_hz;
    if (!hz) hz = g_tsc_hz;
    if (!hz) hz = 1000000000ULL;
    return (u64)(((__uint128_t)tsc * 1000000000ULL) / hz);
}

u64 time_uptime_ns(void)
{
    u64 tsc = rdtscp();
    if (tsc < boot_tsc) boot_tsc = tsc;
    return tsc_to_ns(tsc - boot_tsc);
}

void time_delay_ms(u64 ms)
{
    u64 end = time_uptime_ns() + ms * 1000000ULL;
    while (time_uptime_ns() < end) cpu_relax();
}

int timer_call_after(void (*fn)(void *), void *arg, u64 ns)
{
    uptr f = spin_lock_irqsave(&timer_lock);
    timer *t = NULL;
    for (u32 i = 0; i < TIMER_POOL; i++)
        if (!pool[i].armed) { t = &pool[i]; break; }
    if (!t) {
        /* 不能静默丢弃：调用方（SYS_SLEEP）会以为定时器已经挂上，
         * 于是线程永远不被唤醒。至少让这件事在日志里出现一次。 */
        if (timer_pool_exhausted++ == 0)
            klog(7,"[time] timer callback pool is full (%u slots), request dropped; "
                    "further drops of the same kind will not be printed\n", (u32)TIMER_POOL);
        spin_unlock_irqrestore(&timer_lock, f);
        return -1;                 /* 调用方必须知道定时器没挂上 */
    }
    t->fn = fn;
    t->arg = arg;
    t->deadline_ns = time_uptime_ns() + ns;
    t->armed = 1;
    /* 按截止时间有序插入 */
    list_node *prev = NULL;
    list_node *n;
    LIST_FOR_EACH(n, &timer_list) {
        timer *cur = CONTAINER_OF(n, timer, link);
        if (cur->deadline_ns > t->deadline_ns) break;
        prev = n;
    }
    if (prev) {
        t->link.prev = prev;
        t->link.next = prev->next;
        if (prev->next) prev->next->prev = &t->link; else timer_list.tail = &t->link;
        prev->next = &t->link;
    } else {
        list_push_front(&timer_list, &t->link);
    }
    spin_unlock_irqrestore(&timer_lock, f);
    return 0;
}

void timer_fire(void)
{
    uptr f = spin_lock_irqsave(&timer_lock);
    u64 now = time_uptime_ns();
    while (!list_empty(&timer_list)) {
        list_node *n = timer_list.head;
        timer *t = CONTAINER_OF(n, timer, link);
        if (t->deadline_ns > now) break;
        list_remove(&timer_list, n);
        t->armed = 0;
        void (*fn)(void *) = t->fn;
        void *arg = t->arg;
        spin_unlock_irqrestore(&timer_lock, f);
        fn(arg);
        f = spin_lock_irqsave(&timer_lock);
    }
    spin_unlock_irqrestore(&timer_lock, f);
}

/* IRQ0 处理：唤醒定时器 + 调度 tick */
static void timer_irq_handler(void *arg)
{
    (void)arg;
    timer_fire();
    sched_tick(time_uptime_ns());
}

void timer_start_periodic(void)
{
    irq_register(0, timer_irq_handler, NULL);
    lapic_init_timer(LVT_TIMER_VEC, 1000);   /* 1kHz */
    klog(7,"[time] periodic timer @1kHz\n");
}
