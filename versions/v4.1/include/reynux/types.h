/*
 * ReyNux Kernel — 基础类型与通用数据结构
 *
 * 设计取向：不引入 libc，不引入动态依赖。所有容器均为侵入式（节点嵌在宿主对象里），
 * 零额外分配，便于内核在任意上下文（包括中断、OOM）下安全使用。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   i8;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;
/* 有符号别名：内核代码两种写法混用，统一在这里补上 */
typedef i8       s8;
typedef i16      s16;
typedef i32      s32;
typedef i64      s64;
typedef size_t   usize;
typedef ptrdiff_t isize;
typedef uintptr_t uptr;
typedef u64      paddr_t;   /* 物理地址 */
typedef u64      vaddr_t;   /* 虚拟地址 */

#define BIT(n)          (1ULL << (n))

/*
 * 对齐原语。**(u64) 强转不是多余的** —— 它修的是一个已经在宿主侧
 * 测试里真实制造过假故障的缺陷。
 *
 * 原来的写法是 `~((a) - 1)`：取反以 **a 的原生宽度**发生。写成
 * `ALIGN_UP(x, PAGE_SIZE)` 时 a 展开为 `4096UL`，而在 LLP64 目标
 * （Windows x64，包括 PE32+ 的 UEFI 装载器）上 `unsigned long` 只有 32 位，
 * `~4095UL == 0x00000000FFFFF000` —— 零扩展回 64 位后**高位掩码全丢**：
 *
 *     ALIGN_UP(0x100000000, PAGE_SIZE)   // 想得到 0x100000000
 *       = (0x100000000 + 0xFFF) & 0x00000000FFFFF000
 *       = 0                              // 4GB 以上的地址被对齐到 0
 *
 * 内核侧编译目标是 `x86_64-freestanding-none`，`long` 是 64 位，
 * 所以线上一直没暴露；但把 pmm.c 原封不动编到宿主（x86_64-windows）跑
 * 256GB 布局测试时，pmm_init 的可用区间循环里
 *     si = ALIGN_UP(0x100000000, PAGE_SIZE) >> 12;   // = 0
 *     ei = ALIGN_DOWN(0x1000000000, PAGE_SIZE) >> 12;// = 0
 * 于是 `ei > si` 为假、整段 4GB 以上的内存被跳过不清位图 ——
 * 64GB 的机器只认出 3GB 可用，测试报"内存被丢了 61506MB"。
 * 那个报告是对的，但它指的方向完全不对：错的是对齐宏，不是 PMM。
 *
 * 教训：这种宏在两种数据模型下语义不同，属于"换个目标就静默改变行为"，
 * 所以掩码必须显式提升到 64 位。修完以后 ALIGN_* 在所有目标上一致。
 */
#define ALIGN_UP(x, a)  (((x) + ((a) - 1)) & ~((u64)(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((u64)(a) - 1))
#define IS_ALIGNED(x, a) (((x) & ((u64)(a) - 1)) == 0)
#define ARRAY_SIZE(a)   (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
#define CONTAINER_OF(p, T, m) ((T *)((char *)(p) - offsetof(T, m)))
#define UNUSED(x)       ((void)(x))
#define likely(x)       __builtin_expect(!!(x), 1)
#define unlikely(x)     __builtin_expect(!!(x), 0)

#define PAGE_SIZE       4096UL
#define PAGE_SHIFT      12
#define LARGE_PAGE_SIZE (2ULL * 1024 * 1024)

/* 这两个 mask 方向相反，混用是静默的数据破坏，所以必须各有一个名字。
 *
 *   PAGE_MASK     取帧内偏移的**高位**（帧基址），即 (addr & PAGE_MASK) 得到
 *                 页对齐地址 / 物理帧号。页表项里的地址字段就用它。
 *   PAGE_OFF_MASK 取帧内偏移的**低位**（页内偏移），即 (addr & PAGE_OFF_MASK)
 *                 ∈ [0, 4096)。
 *
 * 本机踩过的坑：elf.c 装载 PT_LOAD 时写了 `PHYS_TO_VIRT(pg) + (va & PAGE_MASK)`，
 * 想表达"页内偏移"，但 va=0x400000 时 va & PAGE_MASK 还是 0x400000 —— 于是每
 * 一页的映像都被写到目标帧**之后 4MB** 处。目标帧一个字节没动（全是 pmm 给的
 * 零页），用户态第一条指令读到 00 00（add [rax],al）当场 #PF，
 * 而内核自检打印的恰好是 code=00 00 00 00 00 00。字形极像"装载逻辑错"，
 * 实际是 mask 用反。 */
#define PAGE_MASK       (~((u64)PAGE_SIZE - 1))   /* 同 ALIGN_*：必须显式升到 64 位 */
#define PAGE_OFF_MASK   ((u64)PAGE_SIZE - 1)

/* ------------------------------------------------------------------ 编译器 */

#define NORETURN        __attribute__((noreturn))
#define PACKED          __attribute__((packed))
#define ALIGNED(x)      __attribute__((aligned(x)))
#define WEAK            __attribute__((weak))
#define SECTION(s)      __attribute__((section(s)))
#define NOINLINE        __attribute__((noinline))
#define UNREACHABLE()   __builtin_unreachable()

#define STRINGIFY_(x) #x
#define STRINGIFY(x)  STRINGIFY_(x)

/* C11 静态断言（freestanding 下 <assert.h> 不可用） */
#define STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)

/* ------------------------------------------------------------------- 原子 */

typedef struct { volatile u32 v; } atomic32;
typedef struct { volatile u64 v; } atomic64;

static inline u32 atomic_load32(atomic32 *a)          { return __atomic_load_n(&a->v, __ATOMIC_ACQUIRE); }
static inline void atomic_store32(atomic32 *a, u32 v) { __atomic_store_n(&a->v, v, __ATOMIC_RELEASE); }
static inline u64 atomic_load64(atomic64 *a)          { return __atomic_load_n(&a->v, __ATOMIC_ACQUIRE); }
static inline void atomic_store64(atomic64 *a, u64 v) { __atomic_store_n(&a->v, v, __ATOMIC_RELEASE); }
static inline u32 atomic_fetch_add32(atomic32 *a, u32 v) { return __atomic_fetch_add(&a->v, v, __ATOMIC_ACQ_REL); }
static inline u64 atomic_fetch_add64(atomic64 *a, u64 v) { return __atomic_fetch_add(&a->v, v, __ATOMIC_ACQ_REL); }
static inline u32 atomic_fetch_sub32(atomic32 *a, u32 v) { return __atomic_fetch_sub(&a->v, v, __ATOMIC_ACQ_REL); }
static inline u64 atomic_fetch_sub64(atomic64 *a, u64 v) { return __atomic_fetch_sub(&a->v, v, __ATOMIC_ACQ_REL); }
static inline u32 atomic_inc32(atomic32 *a) { return atomic_fetch_add32(a, 1); }
static inline u32 atomic_dec32(atomic32 *a) { return atomic_fetch_sub32(a, 1); }
static inline u64 atomic_inc64(atomic64 *a) { return atomic_fetch_add64(a, 1); }
static inline u64 atomic_dec64(atomic64 *a) { return atomic_fetch_sub64(a, 1); }
static inline u32 atomic_xchg32(atomic32 *a, u32 v) { return __atomic_exchange_n(&a->v, v, __ATOMIC_ACQ_REL); }
static inline int atomic_cas32(atomic32 *a, u32 *exp, u32 des)
{
    return __atomic_compare_exchange_n(&a->v, exp, des, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static inline int atomic_cas64(atomic64 *a, u64 *exp, u64 des)
{
    return __atomic_compare_exchange_n(&a->v, exp, des, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
/* 返回旧值 */
static inline u64 atomic_xchg64(atomic64 *a, u64 v)
{
    return __atomic_exchange_n(&a->v, v, __ATOMIC_ACQ_REL);
}
static inline u32 atomic_fetch_or32(atomic32 *a, u32 v) { return __atomic_fetch_or(&a->v, v, __ATOMIC_ACQ_REL); }
static inline u64 atomic_fetch_or64(atomic64 *a, u64 v) { return __atomic_fetch_or(&a->v, v, __ATOMIC_ACQ_REL); }
static inline u64 atomic_fetch_and64(atomic64 *a, u64 v) { return __atomic_fetch_and(&a->v, v, __ATOMIC_ACQ_REL); }
#define barrier()        __atomic_signal_fence(__ATOMIC_SEQ_CST)
#define cpu_relax()      __builtin_ia32_pause()
#define smp_mb()         __atomic_thread_fence(__ATOMIC_SEQ_CST)

/* ------------------------------------------------------------- 侵入式链表 */

typedef struct list_node {
    struct list_node *prev, *next;
} list_node;

typedef struct list {
    list_node *head, *tail;
} list;

static inline void list_init(list *l) { l->head = l->tail = NULL; }

static inline void list_push_back(list *l, list_node *n)
{
    n->next = NULL;
    n->prev = l->tail;
    if (l->tail) l->tail->next = n; else l->head = n;
    l->tail = n;
}

static inline void list_push_front(list *l, list_node *n)
{
    n->prev = NULL;
    n->next = l->head;
    if (l->head) l->head->prev = n; else l->tail = n;
    l->head = n;
}

static inline void list_remove(list *l, list_node *n)
{
    if (n->prev) n->prev->next = n->next; else l->head = n->next;
    if (n->next) n->next->prev = n->prev; else l->tail = n->prev;
    n->prev = n->next = NULL;
}

static inline int list_empty(list *l) { return l->head == NULL; }

static inline list_node *list_pop_front(list *l)
{
    list_node *n = l->head;
    if (n) list_remove(l, n);
    return n;
}

#define LIST_FOR_EACH(n, l) \
    for (list_node *n = (l)->head; n; n = n->next)

/* --------------------------------------------------- 侵入式红黑树（RB树）
 *
 * 用于调度器 runqueue：O(log n) 插入/删除/取最左。
 * 实现沿用经典的 Linux rbtree 风格（颜色位藏于父指针低位）。
 */
typedef struct rb_node {
    uptr parent_color;
    struct rb_node *left, *right;
} rb_node;

typedef struct rb_root { rb_node *node; } rb_root;

#define RB_PARENT(n)     ((rb_node *)((n)->parent_color & ~3UL))
#define RB_COLOR(n)      ((n)->parent_color & 1UL)
#define RB_BLACK          0UL
#define RB_RED            1UL

static inline void rb_init_node(rb_node *n)
{
    n->parent_color = 0;
    n->left = n->right = NULL;
}

static inline void rb_init_root(rb_root *r) { r->node = NULL; }

void rb_insert(rb_root *root, rb_node *node,
               int (*cmp)(rb_node *a, rb_node *b));
void rb_remove(rb_root *root, rb_node *node);
rb_node *rb_first(rb_root *root);
rb_node *rb_next(rb_node *node);

/* --------------------------------------------------------------- 自旋锁
 *
 * ticket lock：公平、可重入检测、带持有者 CPU 号便于调试。
 */
typedef struct spinlock {
    atomic32 ticket;
    atomic32 serving;
    u32      owner_cpu;
    const char *name;
    u32      depth;      /* 同一 CPU 递归计数（仅中断上下文允许） */
} spinlock;

#define SPINLOCK_INIT(nm) { {0}, {0}, 0xFFFFFFFFu, (nm), 0 }

void spin_init(spinlock *l, const char *name);
void spin_lock(spinlock *l);
void spin_unlock(spinlock *l);
int  spin_trylock(spinlock *l);

/* IRQ 安全版本：保存并清除 EFLAGS.IF */
uptr spin_lock_irqsave(spinlock *l);
void spin_unlock_irqrestore(spinlock *l, uptr flags);

/* ------------------------------------------------------------- 位图工具 */
static inline void bitmap_set(u64 *bm, u64 i)   { bm[i >> 6] |= BIT(i & 63); }
static inline void bitmap_clear(u64 *bm, u64 i) { bm[i >> 6] &= ~BIT(i & 63); }
static inline int  bitmap_test(u64 *bm, u64 i)  { return (bm[i >> 6] >> (i & 63)) & 1; }

/* ------------------------------------------------------------ 字符串/mem */
void *memset(void *s, int c, usize n);
void *memcpy(void *d, const void *s, usize n);
void *memmove(void *d, const void *s, usize n);
int   memcmp(const void *a, const void *b, usize n);
usize strlen(const char *s);
int   strcmp(const char *a, const char *b);
int   strncmp(const char *a, const char *b, usize n);
char *strcpy(char *d, const char *s);
char *strncpy(char *d, const char *s, usize n);
int   strncpy_safe(char *d, usize dsz, const char *s);
char *strchr(const char *s, int c);
int   atoi(const char *s);
