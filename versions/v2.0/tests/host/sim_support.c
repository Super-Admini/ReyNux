/*
 * ReyNux Kernel — 宿主侧测试支撑层
 *
 * 提供 pmm.c 在宿主上缺的那几个外部符号：自旋锁 + panic/kprintf 的落地实现。
 *
 * 为什么自旋锁能做成 no-op：仿真测试是**单线程**的，pmm.c 里的锁临界区
 * 在单线程下天然互斥。这里验证的是布局算术与容量边界，不是并发正确性 ——
 * 并发那部分只能靠 VMware 实测（tools/vmtest.py 的 8 vCPU 场景）。
 */
#include "reynux/kernel.h"
#include <stdarg.h>

/* pmm.c 通过 reynux/types.h 声明使用这些；这里给单线程实现。 */
void spin_init(spinlock *l, const char *name)
{
    l->ticket.v = 0;
    l->serving.v = 0;
    l->owner_cpu = 0xFFFFFFFFu;
    l->name = name;
    l->depth = 0;
}

void spin_lock(spinlock *l) { (void)l; }
void spin_unlock(spinlock *l) { (void)l; }
int  spin_trylock(spinlock *l) { (void)l; return 1; }

uptr spin_lock_irqsave(spinlock *l) { (void)l; return 0; }
void spin_unlock_irqrestore(spinlock *l, uptr flags) { (void)l; (void)flags; }

NORETURN void sim_panic(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "\n*** SIM PANIC ***\n");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    abort();
}
