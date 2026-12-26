/*
 * ReyNux Kernel — 字符串/内存 + 红黑树 + 随机数
 */
#include "reynux/kernel.h"

void *memset(void *s, int c, usize n)
{
    u8 *p = s;
    u64 cq = (u8)c;
    cq |= cq << 8; cq |= cq << 16; cq |= cq << 32;
    while (n >= 8 && ((uptr)p & 7)) { *p++ = (u8)c; n--; }
    while (n >= 32) {
        u64 *q = (u64 *)p;
        q[0] = q[1] = q[2] = q[3] = cq;
        p += 32; n -= 32;
    }
    while (n >= 8) { *(u64 *)p = cq; p += 8; n -= 8; }
    while (n--) *p++ = (u8)c;
    return s;
}

void *memcpy(void *d, const void *s, usize n)
{
    u8 *dp = d; const u8 *sp = s;
    while (n >= 8 && !(((uptr)dp | (uptr)sp) & 7)) {
        *(u64 *)dp = *(const u64 *)sp; dp += 8; sp += 8; n -= 8;
    }
    while (n--) *dp++ = *sp++;
    return d;
}

void *memmove(void *d, const void *s, usize n)
{
    u8 *dp = d; const u8 *sp = s;
    if (dp < sp || dp >= sp + n) return memcpy(d, s, n);
    dp += n; sp += n;
    while (n--) *--dp = *--sp;
    return d;
}

int memcmp(const void *a, const void *b, usize n)
{
    const u8 *x = a, *y = b;
    while (n--) {
        if (*x != *y) return *x - *y;
        x++; y++;
    }
    return 0;
}

usize strlen(const char *s)
{
    const char *p = s;
    while (*p) p++;
    return p - s;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (u8)*a - (u8)*b;
}

int strncmp(const char *a, const char *b, usize n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? (u8)*a - (u8)*b : 0;
}

char *strcpy(char *d, const char *s)
{
    char *r = d;
    while ((*d++ = *s++)) ;
    return r;
}

char *strncpy(char *d, const char *s, usize n)
{
    usize i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}

int strncpy_safe(char *d, usize dsz, const char *s)
{
    if (!dsz) return 0;      /* 否则结尾的 d[i] = 0 会写越界 1 字节 */
    usize i = 0;
    for (; i + 1 < dsz && s[i]; i++) d[i] = s[i];
    d[i] = 0;
    return (int)i;
}

char *strchr(const char *s, int c)
{
    for (; *s; s++) if (*s == (char)c) return (char *)s;
    return c ? NULL : (char *)s;
}

int atoi(const char *s)
{
    int neg = 0, v = 0;
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

/* --------------------------------------------------------------- 红黑树
 * 经典 Linux 风格实现：颜色位藏在 parent 指针低位。
 */
static inline void rb_set_parent(rb_node *n, rb_node *p)
{
    n->parent_color = (n->parent_color & 1UL) | (uptr)p;
}
static inline void rb_set_color(rb_node *n, u64 c)
{
    n->parent_color = (n->parent_color & ~1UL) | c;
}
static inline void rb_link(rb_node *child, rb_node *parent, rb_node **link)
{
    child->parent_color = (uptr)parent;
    child->left = child->right = NULL;
    *link = child;
}

static void rb_rotate_left(rb_root *root, rb_node *n)
{
    rb_node *r = n->right;
    n->right = r->left;
    if (r->left) rb_set_parent(r->left, n);
    rb_set_parent(r, RB_PARENT(n));
    if (!RB_PARENT(n)) root->node = r;
    else if (RB_PARENT(n)->left == n) RB_PARENT(n)->left = r;
    else RB_PARENT(n)->right = r;
    r->left = n;
    rb_set_parent(n, r);
}

static void rb_rotate_right(rb_root *root, rb_node *n)
{
    rb_node *l = n->left;
    n->left = l->right;
    if (l->right) rb_set_parent(l->right, n);
    rb_set_parent(l, RB_PARENT(n));
    if (!RB_PARENT(n)) root->node = l;
    else if (RB_PARENT(n)->right == n) RB_PARENT(n)->right = l;
    else RB_PARENT(n)->left = l;
    l->right = n;
    rb_set_parent(n, l);
}

void rb_insert(rb_root *root, rb_node *node, int (*cmp)(rb_node *a, rb_node *b))
{
    rb_node **link = &root->node, *parent = NULL;
    while (*link) {
        parent = *link;
        if (cmp(node, parent) < 0) link = &parent->left;
        else link = &parent->right;
    }
    rb_link(node, parent, link);
    rb_set_color(node, RB_RED);

    rb_node *gparent;
    while ((parent = RB_PARENT(node)) && RB_COLOR(parent) == RB_RED) {
        gparent = RB_PARENT(parent);
        if (parent == gparent->left) {
            rb_node *uncle = gparent->right;
            if (uncle && RB_COLOR(uncle) == RB_RED) {
                rb_set_color(parent, RB_BLACK);
                rb_set_color(uncle, RB_BLACK);
                rb_set_color(gparent, RB_RED);
                node = gparent;
            } else {
                if (node == parent->right) {
                    node = parent;
                    rb_rotate_left(root, node);
                    parent = RB_PARENT(node);
                }
                rb_set_color(parent, RB_BLACK);
                rb_set_color(gparent, RB_RED);
                rb_rotate_right(root, gparent);
            }
        } else {
            rb_node *uncle = gparent->left;
            if (uncle && RB_COLOR(uncle) == RB_RED) {
                rb_set_color(parent, RB_BLACK);
                rb_set_color(uncle, RB_BLACK);
                rb_set_color(gparent, RB_RED);
                node = gparent;
            } else {
                if (node == parent->left) {
                    node = parent;
                    rb_rotate_right(root, node);
                    parent = RB_PARENT(node);
                }
                rb_set_color(parent, RB_BLACK);
                rb_set_color(gparent, RB_RED);
                rb_rotate_left(root, gparent);
            }
        }
    }
    rb_set_color(root->node, RB_BLACK);
}

static void rb_erase_color(rb_root *root, rb_node *parent, rb_node *node)
{
    while ((!node || RB_COLOR(node) == RB_BLACK) && node != root->node) {
        if (parent->left == node) {
            rb_node *sib = parent->right;
            if (RB_COLOR(sib) == RB_RED) {
                rb_set_color(sib, RB_BLACK);
                rb_set_color(parent, RB_RED);
                rb_rotate_left(root, parent);
                sib = parent->right;
            }
            if ((!sib->left || RB_COLOR(sib->left) == RB_BLACK) &&
                (!sib->right || RB_COLOR(sib->right) == RB_BLACK)) {
                rb_set_color(sib, RB_RED);
                node = parent;
                parent = RB_PARENT(node);
            } else {
                if (!sib->right || RB_COLOR(sib->right) == RB_BLACK) {
                    rb_set_color(sib->left, RB_BLACK);
                    rb_set_color(sib, RB_RED);
                    rb_rotate_right(root, sib);
                    sib = parent->right;
                }
                rb_set_color(sib, RB_COLOR(parent));
                rb_set_color(parent, RB_BLACK);
                rb_set_color(sib->right, RB_BLACK);
                rb_rotate_left(root, parent);
                node = root->node;
                break;
            }
        } else {
            rb_node *sib = parent->left;
            if (RB_COLOR(sib) == RB_RED) {
                rb_set_color(sib, RB_BLACK);
                rb_set_color(parent, RB_RED);
                rb_rotate_right(root, parent);
                sib = parent->left;
            }
            if ((!sib->right || RB_COLOR(sib->right) == RB_BLACK) &&
                (!sib->left || RB_COLOR(sib->left) == RB_BLACK)) {
                rb_set_color(sib, RB_RED);
                node = parent;
                parent = RB_PARENT(node);
            } else {
                if (!sib->left || RB_COLOR(sib->left) == RB_BLACK) {
                    rb_set_color(sib->right, RB_BLACK);
                    rb_set_color(sib, RB_RED);
                    rb_rotate_left(root, sib);
                    sib = parent->left;
                }
                rb_set_color(sib, RB_COLOR(parent));
                rb_set_color(parent, RB_BLACK);
                rb_set_color(sib->left, RB_BLACK);
                rb_rotate_right(root, parent);
                node = root->node;
                break;
            }
        }
    }
    if (node) rb_set_color(node, RB_BLACK);
}

void rb_remove(rb_root *root, rb_node *node)
{
    rb_node *child, *parent;
    u64 color;

    if (!node->left) {
        child = node->right;
    } else if (!node->right) {
        child = node->left;
    } else {
        rb_node *old = node, *left;
        node = node->right;
        while ((left = node->left)) node = left;
        child = node->right;
        parent = RB_PARENT(node);
        color = RB_COLOR(node);

        if (child) rb_set_parent(child, parent);
        if (parent == old) parent->right = child;
        else parent->left = child;

        node->parent_color = old->parent_color;
        node->left = old->left;
        node->right = old->right;
        if (RB_PARENT(old)) {
            if (RB_PARENT(old)->left == old) RB_PARENT(old)->left = node;
            else RB_PARENT(old)->right = node;
        } else root->node = node;
        rb_set_parent(old->left, node);
        if (old->right) rb_set_parent(old->right, node);
        goto rebalance;
    }

    parent = RB_PARENT(node);
    color = RB_COLOR(node);
    if (child) rb_set_parent(child, parent);
    if (parent) {
        if (parent->left == node) parent->left = child;
        else parent->right = child;
    } else root->node = child;

rebalance:
    if (color == RB_BLACK)
        rb_erase_color(root, parent, child);
}

rb_node *rb_first(rb_root *root)
{
    rb_node *n = root->node;
    if (!n) return NULL;
    while (n->left) n = n->left;
    return n;
}

rb_node *rb_next(rb_node *node)
{
    if (node->right) {
        node = node->right;
        while (node->left) node = node->left;
        return node;
    }
    rb_node *parent;
    while ((parent = RB_PARENT(node)) && node == parent->right)
        node = parent;
    return parent;
}

/* ------------------------------------------------------------ xorshift64 随机 */
static atomic64 rand_state = { 0x9E3779B97F4A7C15ULL };

u64 rand64(void)
{
    u64 s = atomic_load64(&rand_state);
    u64 x = s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    atomic_store64(&rand_state, x);
    return x;
}
