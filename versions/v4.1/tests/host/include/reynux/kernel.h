/*
 * ReyNux Kernel — 宿主侧测试用 kernel.h 垫片
 *
 * 目的：把 kernel/pmm.c **原封不动**编译到宿主（Windows/Linux x86_64）上，
 * 喂它一张合成的超大内存图，从而验证"256GB 布局"的算术正确性 ——
 * 这台开发机只有 4 核 15GB，开不出 256GB 的虚拟机，而 PMM 的容量问题
 * 恰恰只在几百 GB 量级才暴露（4GB 硬上限、引用计数表覆盖不到、
 * 逐页原子计数耗时、位图放不进低 1GB）。
 *
 * 用法见 tests/host/run_pmm_layout.py。
 * 编译时 -Itests/host/include 必须排在 -Iinclude **前面**，
 * 这样 `#include "reynux/kernel.h"` 解析到本文件，而 reynux/types.h /
 * reynux/bootinfo.h 用真货（它们本来就是 freestanding 友好的）。
 */
#pragma once

#include "reynux/types.h"
#include "reynux/bootinfo.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------- 物理地址 → 宿主指针
 * 内核里 PHYS_TO_VIRT 是 HHDM 加法；宿主上没法真的 mmap 512GB，
 * 所以改成"按需窗口"：第一次访问某个物理区间时 mmap 一块对应大小的
 * 宿主内存，之后同一区间内线性偏移。
 * PMM 实际只会碰两个大区间（位图、引用计数表），合计约 270MB @ 256GB。 */
void *sim_phys_to_virt(u64 phys);
#define PHYS_TO_VIRT(p) sim_phys_to_virt((u64)(p))

/* ------------------------------------------------------------ 自旋锁垫片
 * 注意：**不能**在头文件里把 spin_* 定义成 static inline ——
 * reynux/types.h 已经把这一组声明成了外部函数（非 static），
 * 再给一个 static 定义会被编译器判为"static 声明跟在非 static 之后"。
 * 所以只声明，定义放在 tests/host/sim_support.c。 */
void  sim_spin_dummy(void);

/* --------------------------------------------------------------- 输出 */
#define kprintf(...)  do { printf(__VA_ARGS__); fflush(stdout); } while (0)

/* klog 带级别：真货在 kernel/console.c 里按 reynux_loglevel 过滤后才输出。
 * 宿主测试要的恰恰是"把 [pmm] 开头的诊断行原样打出来供脚本解析"，所以这里
 * **不过滤**，级别参数直接丢弃。
 * 必须补这一条：pmm.c 的大内存诊断走的就是 klog(7, ...)，垫片里没有声明会
 * 被 clang 16+ 判为隐式函数声明而直接编译失败。 */
#define klog(level, ...) \
    do { (void)(level); printf(__VA_ARGS__); fflush(stdout); } while (0)

NORETURN void sim_panic(const char *fmt, ...);
#define panic(...)  sim_panic(__VA_ARGS__)
#define kassert(cond) do { if (unlikely(!(cond))) \
    panic("kassert failed: %s at %s:%d\n", #cond, __FILE__, __LINE__); } while (0)

/* ------------------------------------------------------- 被测子系统的接口
 * 真货在 include/reynux/kernel.h 里；这里只抄 pmm.c 需要对外暴露的那几个，
 * 免得宿主编译时因为"隐式函数声明"报错（clang 16+ 默认把它当错误）。 */
void    pmm_init(bootinfo *bi);
void    pmm_init_refcnt(void);
paddr_t pmm_alloc_page(void);
paddr_t pmm_alloc_zeroed(void);
paddr_t pmm_alloc_page_below(paddr_t limit);
paddr_t pmm_alloc_zeroed_below(paddr_t limit);
void    pmm_free_page(paddr_t pa);
u64     pmm_total_bytes(void);
u64     pmm_free_bytes(void);
u64     pmm_memtop(void);
paddr_t pmm_alloc_pages(u32 n);
void    pmm_free_pages(paddr_t pa, u32 n);
void    pmm_ref_page(paddr_t pa);
int     pmm_unref_page(paddr_t pa);
u32     pmm_page_refs(paddr_t pa);
