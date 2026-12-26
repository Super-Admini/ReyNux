/*
 * ReyNux Kernel — 内核对象 + Capability（句柄）表
 *
 * handle = (gen << 20) | index。index 在进程句柄表内；gen 防复用。
 * capability 携带权限位（读/写/授予）。对象通过引用计数管理寿命。
 */
#include "reynux/kernel.h"

void kobject_init(struct kobject *o, int type)
{
    o->type = (u8)type;
    atomic_store32(&o->refs, 1);
    o->gen = 0;
}

void kobject_ref(struct kobject *o)
{
    if (o) atomic_fetch_add32(&o->refs, 1);
}

/* 返回 1 表示引用归零（调用者据此释放对象） */
int kobject_unref_and_test(struct kobject *o)
{
    if (!o) return 0;
    return atomic_fetch_add32(&o->refs, -1) == 1;
}

void cap_init(void)
{
    /* Capability系统初始化 */
}

void waitqueue_init(void)
{
    /* 等待队列系统初始化 */
}

void vfs_init(void)
{
    /* VFS系统初始化 */
}

static void kobject_free(struct kobject *o)
{
    switch (o->type) {
    case KOBJ_VMO: {
        vmo *v = (vmo *)o;
        if (v->type == VMO_ANON && v->frames) {
            u64 n = v->size >> PAGE_SHIFT;
            for (u64 i = 0; i < n; i++)
                if (v->frames[i]) pmm_free_page(v->frames[i]);
            kfree(v->frames);
        }
        kfree(o);
        break;
    }
    case KOBJ_ENDPOINT:
    case KOBJ_CHANNEL:
        kfree(o);
        break;
    case KOBJ_THREAD:
    case KOBJ_PROCESS:
        /* 由 slab/process 专门处理，不在此释放 */
        break;
    }
}

/* 引用归零时真正释放对象。进程退出时也要走这里（thread.c 的
 * process_reap），否则 VMO 的 frames[] 和物理页会永久泄漏。 */
void kobject_put(struct kobject *o)
{
    if (o && kobject_unref_and_test(o))
        kobject_free(o);
}

/* ----------------------------------------------------------- 句柄表 */
static int cap_grow(process *p)
{
    u32 newcap = p->handle_cap ? p->handle_cap * 2 : MAX_HANDLES_PER_PROC;
    struct hslot *nh = kmalloc(newcap * sizeof(*nh));
    if (!nh) return -1;
    if (p->handles) {
        memcpy(nh, p->handles, p->handle_count * sizeof(*nh));
        kfree(p->handles);
    }
    p->handles = nh;
    p->handle_cap = newcap;
    return 0;
}

u64 cap_insert(process *p, struct kobject *obj, u8 rights)
{
    uptr f = spin_lock_irqsave(&p->lock);
    if (p->handle_count >= p->handle_cap) {
        if (cap_grow(p) < 0) { spin_unlock_irqrestore(&p->lock, f); return 0; }
    }
    u32 idx = p->handle_count++;
    /* gen 复用对象已有 gen + 1（避免与刚释放的同槽冲突）*/
    u16 gen = (u16)((obj->gen + 1) & HANDLE_GEN_MASK);
    if (gen == 0) gen = 1;
    obj->gen = gen;
    p->handles[idx].obj = obj;
    p->handles[idx].gen = gen;
    p->handles[idx].rights = rights;
    kobject_ref(obj);
    spin_unlock_irqrestore(&p->lock, f);
    return ((u64)gen << 20) | idx;
}

struct kobject *cap_lookup(process *p, u64 handle, u8 need_rights)
{
    u32 idx = handle & HANDLE_IDX_MASK;
    u16 gen = (handle >> 20) & HANDLE_GEN_MASK;
    struct kobject *obj = NULL;
    uptr f = spin_lock_irqsave(&p->lock);
    if (idx < p->handle_count && p->handles[idx].gen == gen &&
        p->handles[idx].obj) {
        if (need_rights && (p->handles[idx].rights & need_rights) != need_rights) {
            /* 权限不足 */
        } else {
            obj = p->handles[idx].obj;
        }
    }
    spin_unlock_irqrestore(&p->lock, f);
    return obj;
}

int cap_remove(process *p, u64 handle)
{
    u32 idx = handle & HANDLE_IDX_MASK;
    u16 gen = (handle >> 20) & HANDLE_GEN_MASK;
    struct kobject *obj = NULL;
    uptr f = spin_lock_irqsave(&p->lock);
    if (idx >= p->handle_count || p->handles[idx].gen != gen) {
        spin_unlock_irqrestore(&p->lock, f);
        return -1;
    }
    obj = p->handles[idx].obj;
    p->handles[idx].obj = NULL;
    p->handles[idx].gen = 0;
    p->handles[idx].rights = 0;
    spin_unlock_irqrestore(&p->lock, f);
    kobject_put(obj);
    return 0;
}

int cap_transfer(process *dst, process *src, u64 src_handle, u8 rights)
{
    struct kobject *obj = cap_lookup(src, src_handle, CAP_GRANT);
    if (!obj) return -1;
    u64 h = cap_insert(dst, obj, rights);
    if (!h) return -1;
    return 0;
}
