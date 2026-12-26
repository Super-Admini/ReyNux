/*
 * ReyNux Kernel — 等待队列
 *
 * 实现位于 kernel/spinlock.c（与自旋锁同源，便于共享 this_cpu()/调度
 * 原语）。本文件保留为占位，避免同名符号重复定义。
 *
 * 接口（wq_init / wq_wait_locked / wq_wait / wq_wake_one / wq_wake_all）
 * 见 include/reynux/kernel.h 与 kernel/spinlock.c。
 */
#include "reynux/kernel.h"
