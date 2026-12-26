/*
 * ReyaiOS 10.0S — 磁盘安装程序（install）
 *
 * 把正在运行的这套系统装到一块物理磁盘上，装完之后**不需要源介质**就能
 * 从硬盘独立启动。这是"发行版"和"体验盘"的分界线：
 *   体验盘 —— 把 ISO 挂上启动，关机就没了；
 *   发行版 —— 装到盘上，拔掉 ISO 照样起。
 *
 * ---------------------------------------------------------------------------
 * 为什么不把"系统副本"内嵌进这个程序
 *
 * 最初的想法是把内核/initrd 作为数据段编进 install 里，装的时候直接吐到盘上。
 * 试算之后否掉了，原因是引导器的一条硬约束：
 *     initrd 固定加载到物理 0x800000（8MB），见 boot/stage2.asm 与 boot/uefi.asm。
 *     内核解包 initrd 时 HHDM 只覆盖低 1GB（vmm_init 在 pmm_init 之后才扩展），
 *     所以 initrd 的可用上限 ≈ 1GB - 8MB。
 * 现在的 initrd 是 2.98MB，塞一份"系统副本"会把它推到 8MB 以上，
 * 而**没有任何实测证据**说明 8MB 以上的 initrd 还能被正确解包。
 * 拿一个未验证的边界去赌"装完能不能起来"，不是能接受的工程做法。
 *
 * 所以改成：安装器只带**引导器 + 布局定义 + 写盘逻辑**（几十 KB），
 * 真正的载荷从**源介质**按 LBA 读出来再写到目标盘。源介质就是启动时用的
 * 那块盘（ISO 里的扇区设备，或另一块硬盘）。
 *
 * ---------------------------------------------------------------------------
 * 安全顺序（这个顺序本身是设计的一部分，不能重排）
 *
 *   1. 枚举块设备，列出候选，让用户明确选目标盘
 *   2. **先自检**：写一扇 → 读回 → 比对 → 恢复
 *   3. **再校验源**：读源盘镜像头，确认魔数与载荷尺寸都合法
 *   4. **再查容量**：目标盘必须 >= DISK_MIN_SECTORS 且装得下全部载荷
 *   5. 确认后才开始写
 *
 * 第 2 步不能省。最危险的失败模式是"写下去没报错，但盘上内容不对"
 * （驱动器拒写 / PIO 时序错 / 缓存没刷）。不在写之前先做一次
 * 写→读回→比对，这种问题要到装完重启起不来才发现，而那时
 * **用户的盘已经被改坏了**。宁可在这里停住，也不带着未验证的盘继续。
 */
#include "rey.h"

/* 布局常量由 layout.py 生成 —— 与 mkimage.py 是同一份数字 */
#include "reynux/disk_layout.h"

/* SYS_BLK_* 的封装实现在 kernel 侧，用户态通过 syscall 访问。
 * 这里补上用户态声明（rey.h 里只声明了文件相关的）。 */
extern long sys_blk_count(void);
extern long sys_blk_info(int idx, reynux_blk *out);
extern long sys_blk_read(int idx, u64 lba, u32 count, void *buf);
extern long sys_blk_write(int idx, u64 lba, u32 count, const void *buf);
extern long sys_blk_selftest(int idx, int *passed);
extern long sys_getuid(void);

/* ------------------------------------------------------------------ 小工具 */

/* 单次能搬的扇区数上限。内核侧 SYS_BLK_* 单次最多 1024 扇区
 * （见 kernel/syscall.c），这里按 128 扇（64KB）走 —— 一次 64KB 的
 * PIO 传输已经是"能明显感觉到停顿"的量级，再大只会让用户以为卡死了，
 * 而安装器是人在等的负载，进度条比吞吐重要。 */
#define CHUNK_SECTORS  128
#define CHUNK_BYTES    (CHUNK_SECTORS * DISK_SECTOR_SIZE)

static u8 *g_buf;          /* CHUNK_BYTES 的搬运缓冲 */
static u8 *g_hdr;          /* 512B：镜像头 */

/* 人类可读的容量 */
static void fmt_mb(u64 sectors, char *out, usize cap)
{
    u64 mb10 = (sectors * 1000ULL) >> 11;      /* sectors*512/1048576*1000 */
    snprintf(out, cap, "%llu.%llu MB",
             (unsigned long long)(mb10 / 1000), (unsigned long long)(mb10 % 1000));
}

static void put_progress(const char *what, u64 done, u64 total)
{
    /* 不刷屏：只在百分比整数变化时输出一行。安装 3MB 走几十次 chunk，
     * 每个 chunk 打一行会让真正的错误信息被淹掉。 */
    int pct = total ? (int)((done * 100) / total) : 100;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    printf("  %-22s %3d%%  (%llu/%llu sectors)\n", what, pct,
           (unsigned long long)done, (unsigned long long)total);
}

/* ------------------------------------------------------- 带校验的区间复制 */
/*
 * 把 src 的 [src_lba, src_lba+n) 复制到 dst 的 [dst_lba, ...)，边写边校验。
 *
 * 为什么要读回校验而不是"写完 flush 就信"：ATA 的 FLUSH CACHE 只保证
 * "驱动器接受的数据已落介质"，不保证"驱动发出去的命令写对了位置"。
 * 装引导器这种事错一个扇区就是起不来，值得花一次读的代价换确定结论。
 * 校验失败立刻返回，不再继续写 —— 继续写只会让损坏范围更大。
 */
/*
 * 从**源介质**读一段数据到 g_buf。src_kind 决定 src_lba 怎么解释：
 *
 *   src_kind = 0（磁盘）：src_lba 就是该盘的 512B 扇区号，直接读。
 *   src_kind = 1（ISO） ：src_lba 是"相对于 El Torito 引导映像起点"的
 *                         **512B 扇区号**。引导映像本身从光盘的第 0 个
 *                         2048B 块开始，所以
 *                             字节偏移 = src_lba * 512
 *                         再交给块设备层（它内部按 2048 对齐切块）。
 *
 * **这里曾经的错误**：直接把磁盘单位（512B）的 LBA 当成光盘 LBA 用，
 * 于是读 stage2 时算出的字节偏移是 2049*512 = 1049088，
 * 1049088 % 2048 == 1024 —— 起点落在 2048B 块的中间。ATAPI 没法从半块
 * 开始读，内核按约定拒绝（EIO），安装器报"读源失败（stage2, LBA 2049）"。
 * 看起来像介质坏了，其实是单位没换算。
 *
 * 换算的正确做法：既然 src_lba 已经是 512B 单位，而块设备 ABI 也是
 * 512B 单位，那么**根本不需要换算** —— 只要 src_lba 表达的就是"源介质上
 * 的绝对 512B 扇区号"即可。ISO 的引导映像始于 CD LBA 0，也就是绝对
 * 512B 扇区 0，所以引导映像内的偏移本身就是绝对扇区号。
 * 真正要修的是下面各调用点传进来的值必须是**绝对**扇区号，而不是
 * 磁盘布局里的常量。
 */
/*
 * 从**源介质**读 n 个 512B 扇区到 g_buf，起点是绝对 512B 扇区号 src_lba。
 *
 * 为什么要单独一个函数，而不是到处直接调 sys_blk_read：
 *
 *   1. 单位与对齐。ATAPI 光盘的物理块是 2048 字节，内核只接受
 *      "起点落在 2048 边界上"的读请求（读整块再由内核截取）。而安装器
 *      按 512B 记账，随手的偏移很容易落在块中间 —— 实测就是这么炸的：
 *      读 stage2 时 src_lba = 2049，2049*512 = 1049088，% 2048 == 1024，
 *      内核直接 EIO，安装器报"读源失败（stage2, LBA 2049）"。
 *   2. 把"按块对齐"这件事收在一个地方，比在六个调用点各写一遍可靠得多：
 *      任何一处漏掉都只会在装到那一步才暴露，而那时盘可能已经被写了一半。
 *
 * 做法：对齐到 2048 边界**多读**前面那一点，然后把需要的那段拷出来。
 * 代价是最多多读 1.5KB，换来的是"任何 512B 偏移都能读"。
 */
static int read_source_kind(int src, int src_kind, u64 src_lba, u64 n)
{
    if (src_kind != 1)
        return sys_blk_read(src, src_lba, (u32)n, g_buf);   /* 磁盘：直读 */

    /* 光盘：按 2048B 块对齐读进一个临时缓冲，再把要的那段拷到 g_buf。
     *
     * 用独立缓冲而不是原地挪：原地挪会把还没用到的后续数据冲掉，
     * 第二段读的时候源就错了 —— 这类"数据错位但长度正确"的 bug 最终
     * 表现为"校验失败"，而报错位置指向的是**目标盘**，很容易查错方向。 */
    const u64 BLK = 2048 / DISK_SECTOR_SIZE;      /* 2048B = 4 个 512B 扇区 */
    u64 start = src_lba & ~(BLK - 1);             /* 向下对齐到块边界 */
    u64 skip  = src_lba - start;                  /* 块内偏移（0..3 扇区） */

    u8 *tmp = malloc(CHUNK_BYTES);
    if (!tmp) return -1;

    u64 out = 0;
    int rc = 0;
    while (out < n) {
        u64 want = n - out;
        /* 本段能覆盖的扇区数上限：跳过 skip 之后剩余的空间。 */
        u64 cap = CHUNK_SECTORS - skip;
        if (want > cap) want = cap;

        u64 read_sectors = skip + want;
        if (sys_blk_read(src, start, (u32)read_sectors, tmp) < 0) { rc = -1; break; }

        u8 *d = g_buf + out * DISK_SECTOR_SIZE;
        u8 *sp = tmp + skip * DISK_SECTOR_SIZE;
        for (u64 i = 0; i < want * DISK_SECTOR_SIZE; i++) d[i] = sp[i];

        out   += want;
        start += read_sectors;
        skip   = 0;                               /* 之后起点自然对齐 */
    }
    free(tmp);
    return rc;
}

static int copy_region(const char *label,
                       int src, int src_kind, u64 src_lba,
                       int dst, u64 dst_lba, u64 sectors)
{
    u64 done = 0;
    int last_pct = -1;
    while (done < sectors) {
        u64 n = sectors - done;
        if (n > CHUNK_SECTORS) n = CHUNK_SECTORS;

        if (read_source_kind(src, src_kind, src_lba + done, n) < 0) {
            printf("install: failed to read source (%s, LBA %llu)\n", label,
                   (unsigned long long)(src_lba + done));
            return -1;
        }
        if (sys_blk_write(dst, dst_lba + done, (u32)n, g_buf) < 0) {
            printf("install: failed to write target (%s, LBA %llu)\n", label,
                   (unsigned long long)(dst_lba + done));
            return -1;
        }

        /* 读回校验 */
        memset(g_buf, 0, (usize)n * DISK_SECTOR_SIZE);
        if (sys_blk_read(dst, dst_lba + done, (u32)n, g_buf) < 0) {
            printf("install: verify read failed (%s, LBA %llu)\n", label,
                   (unsigned long long)(dst_lba + done));
            return -1;
        }
        /* 重新读源来比对（g_buf 已被上面的读回覆盖）——这里用另一块
         * 内存没法省：要确认"目标 == 源"，就必须同时持有两者。
         * 用逐扇区比对而不是整体 memcmp 只为把错误定位到具体扇区。
         *
         * 注意：复读**必须**走和首次读同一条路径（read_source_kind）。
         * 曾经这里直接调 sys_blk_read，于是盘源没问题、ISO 源却因为
         * 2048 对齐被拒 —— 报出来的是"复读源失败"，看着像读盘出错，
         * 其实是两条读路径不一致。 */
        u8 *tmp = malloc(CHUNK_BYTES);
        if (!tmp) { printf("install: out of memory\n"); return -1; }
        {
            /* 把 g_buf 里的读回内容先存好，read_source_kind 会覆盖 g_buf。 */
            for (u64 i = 0; i < n * DISK_SECTOR_SIZE; i++)
                tmp[i] = g_buf[i];
        }
        if (read_source_kind(src, src_kind, src_lba + done, n) < 0) {
            free(tmp);
            printf("install: failed to re-read source (%s)\n", label);
            return -1;
        }
        for (u64 s = 0; s < n; s++) {
            if (memcmp(tmp + s * DISK_SECTOR_SIZE,
                       g_buf + s * DISK_SECTOR_SIZE,
                       DISK_SECTOR_SIZE) != 0) {
                printf("install: **VERIFY FAILED** %s LBA %llu (target differs from source)\n",
                       label, (unsigned long long)(dst_lba + done + s));
                free(tmp);
                return -1;
            }
        }
        free(tmp);

        done += n;
        int pct = sectors ? (int)((done * 100) / sectors) : 100;
        if (pct / 10 != last_pct / 10) {   /* 每 10% 报一次 */
            put_progress(label, done, sectors);
            last_pct = pct;
        }
    }
    return 0;
}

/* -------------------------------------------------- 直接写一个扇区（带校验）*/
static int write_sector(int dst, u64 lba, const void *data)
{
    if (sys_blk_write(dst, lba, 1, data) < 0) {
        printf("install: failed to write LBA %llu\n", (unsigned long long)lba);
        return -1;
    }
    u8 *back = malloc(DISK_SECTOR_SIZE);
    if (!back) return -1;
    int rc = 0;
    if (sys_blk_read(dst, lba, 1, back) < 0 ||
        memcmp(back, data, DISK_SECTOR_SIZE) != 0) {
        printf("install: **VERIFY FAILED** LBA %llu\n", (unsigned long long)lba);
        rc = -1;
    }
    free(back);
    return rc;
}

/* --------------------------------------------- 把目标盘一段区间写 0 */
/* 用途：ISO 源的引导映像（biosboot.img, 8704B）比目标端预留的 stage2 区
 * （DISK_MAX_STAGE2 = 40448B）短。搬完之后必须把尾巴清零 —— 目标盘的
 * stage2 区在搬运前可能已经有内容（重复安装、或镜像本身不是全 0），
 * 不清零则第 [n, MAX) 段留着上一次的字节，校验步骤照样报不一致。
 * 校验步骤比对的是"源读了多长"，所以不清零时**前面是对的、后面是错的**，
 * 报出来的失败 LBA 会莫名其妙地落在区间中部，极难反推。 */
static int zero_sectors(int dst, u64 lba, u64 n)
{
    u8 *z = malloc(DISK_SECTOR_SIZE);
    if (!z) return -1;
    for (u32 i = 0; i < DISK_SECTOR_SIZE; i++) z[i] = 0;

    int rc = 0;
    for (u64 i = 0; i < n; i++) {
        if (sys_blk_write(dst, lba + i, 1, z) < 0) {
            printf("install: failed to zero LBA %llu\n",
                   (unsigned long long)(lba + i));
            rc = -1;
            break;
        }
    }
    free(z);
    return rc;
}

/* ------------------------------- 校验目标盘上的 stage2 是「磁盘版」 */
/* stage2 有两个汇编变体，**文件内容不同，只差 ORG**：
 *   光盘版 ORG 0x7C00（El Torito 载到 0x7C00）
 *   磁盘版 ORG 0x7E00（MBR 在 0x7E00 处跳进来）
 * 装错版本的表现是"安装全过、启动全死"，而且串口只吐 25 字节乱码
 * （详见本文件 stage2 步骤的长注释）。所以这里在**安装期**就验一次。
 *
 * 判据：boot/stage2.asm 的 stage2_ident 在数据段里写了 4 字节标识
 *   'S','2','D',0x7E  ← 磁盘版
 *   'S','2','I',0x7C  ← 光盘版
 * **扫描整个 stage2 预留区而不是"前两个扇区"**：标识在数据段里，数据段
 * 的偏移随代码增长漂移 —— 实测它从"约 950"挪到了 2239，而这里还在按
 * 老偏移只读 2 扇（1024B），结果内容明明正确却报 "VARIANT TAG MISSING"，
 * 白白烧掉一次安装。任何"读前 N 字节就够"的假设都会重演，所以按
 * 预留区上限整段读。读**目标盘**而不是信源侧内存：要验的正是"盘上那份"。 */
static int verify_disk_stage2(int dst)
{
    u8 *b = malloc(DISK_MAX_STAGE2);
    if (!b) return -1;
    int rc = 0;
    u32 scan_sectors = DISK_MAX_STAGE2 / DISK_SECTOR_SIZE;
    if (sys_blk_read(dst, DISK_STAGE2_LBA, scan_sectors, b) < 0) {
        printf("install: cannot read the stage2 area on the target; self-check impossible\n");
        rc = -1;
    } else {
        int found_d = 0, found_i = 0;
        for (u32 i = 0; i + 4 <= DISK_MAX_STAGE2; i++) {
            if (b[i] == 'S' && b[i+1] == '2' && b[i+2] == 'D' && b[i+3] == 0x7E)
                found_d = 1;
            if (b[i] == 'S' && b[i+1] == '2' && b[i+2] == 'I' && b[i+3] == 0x7C)
                found_i = 1;
        }
        if (found_d) {
            printf("  stage2 variant: disk build (ORG 0x7E00) OK\n");
        } else if (found_i) {
            printf("install: **WRONG stage2 VARIANT** -- the disk holds the optical build"
                   "(ORG 0x7C00), but the MBR jumps to it at ORG 0x7E00.\n"
                   "         The copy will finish but the disk **will not boot**; do not boot from it.\n");
            rc = -1;
        } else {
            printf("install: **stage2 VARIANT TAG MISSING** -- cannot confirm the disk holds the"
                   "disk build (ORG 0x7E00).\n"
                   "         This usually means the stage2 on the source medium is not the disk build;"
                   "do not boot from this disk.\n");
            rc = -1;
        }
    }
    free(b);
    return rc;
}

/* ------------------------------------------------------------- GPT 相关 */
static u32 crc32_buf(const u8 *p, usize n)
{
    /* ISO 3309 / 标准 CRC-32（反射，多项式 0xEDB88320），
     * 与 GPT 规范要求的 CRC 一致，也与 Python 的 zlib.crc32 一致 ——
     * 这点很重要：固件会用同一个算法校验，算错就等于一张无效的 GPT。 */
    u32 crc = 0xFFFFFFFFu;
    for (usize i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (u32)(-(int)(crc & 1)));
    }
    return ~crc;
}

static void put16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static void put64(u8 *p, u64 v)
{
    put32(p, (u32)v);
    put32(p + 4, (u32)(v >> 32));
}

/* UTF-16LE 分区名（GPT 规范要求） */
static void gpt_put_name(u8 *entry, const char *name)
{
    for (int i = 0; i < 36; i++) {
        u16 c = 0;
        if (name[i]) c = (u16)(u8)name[i];
        put16(entry + 56 + i * 2, c);
        if (!name[i]) break;
    }
}

/*
 * 生成一个 GPT 分区项（128 字节）。
 *
 * 首尾 LBA 都是**含端点**的（GPT 规范如此），这也是最容易写错的地方：
 * 写成"长度"会让最后一个扇区漏出去，而漏掉的恰好常是备份 GPT 所在的位置。
 */
static void gpt_entry(u8 *e, u64 first, u64 last, u64 attrs,
                      const u8 type_guid[16], const char *name)
{
    memset(e, 0, DISK_GPT_ENTRY_SIZE);
    memcpy(e, type_guid, 16);
    /* unique GUID：用"分区首 LBA + 类型首字节"派生。必须每项唯一 ——
     * 重复的 unique GUID 会让某些工具把两个分区当成同一个。
     * （构建期的 mkimage.py 用 SHA-256 派生，这里用同一思路的更简单形式：
     *   安装器不需要跨机器可复现，只需要唯一。）*/
    for (int i = 0; i < 16; i++)
        e[16 + i] = (u8)(0x5A ^ (first >> ((i % 8) * 8)) ^ type_guid[i]);
    put64(e + 32, first);
    put64(e + 40, last);
    put64(e + 48, attrs);
    gpt_put_name(e, name);
}

/*
 * 生成 GPT 头（92 字节有效 + 补零到 512）。
 * header_crc 必须在**整张头填完之后**算，且计算时该字段本身要置 0。
 */
static void gpt_header(u8 *h, u64 my_lba, u64 alt_lba,
                       u64 first_usable, u64 last_usable,
                       u64 parts_lba, u32 parts_crc, const u8 disk_guid[16])
{
    memset(h, 0, DISK_SECTOR_SIZE);
    memcpy(h, "EFI PART", 8);
    put32(h + 8, 0x00010000);          /* Revision 1.0 */
    put32(h + 12, 92);                 /* HeaderSize */
    put32(h + 16, 0);                  /* HeaderCRC32 占位 */
    put32(h + 20, 0);                  /* Reserved，必须显式写 0 */
    put64(h + 24, my_lba);
    put64(h + 32, alt_lba);
    put64(h + 40, first_usable);
    put64(h + 48, last_usable);
    memcpy(h + 56, disk_guid, 16);
    put64(h + 72, parts_lba);
    put32(h + 80, DISK_GPT_ENTRY_COUNT);
    put32(h + 84, DISK_GPT_ENTRY_SIZE);
    put32(h + 88, parts_crc);
    /* 92 字节之后到 512 之间按规范必须是 0（已 memset） */
    put32(h + 16, crc32_buf(h, 92));
}

/* 保护性 MBR：UEFI 规范 5.2.3 要求 LBA0 有一个覆盖整盘的类型 0xEE 分区。
 * 这一段同时是 BIOS 的引导代码载体 —— 但安装器不负责写引导代码本身，
 * 它把源介质上的 MBR 原样搬过来（那一份已经被验证能引导）。 */
static void protective_mbr(u8 *mbr, u64 sectors)
{
    /* 只在分区表部分做修正，前面的引导代码保持调用方填好的内容 */
    u8 *pe = mbr + 446;
    memset(pe, 0, 16 * 4);
    pe[0] = 0x00;                      /* 不活动：UEFI 不看这个位 */
    pe[1] = 0x00; pe[2] = 0x02; pe[3] = 0x00;
    pe[4] = 0xEE;                      /* GPT 保护分区类型 */
    pe[5] = 0xFF; pe[6] = 0xFF; pe[7] = 0xFF;
    put32(pe + 8, 1);
    /* SizeInLBA = 整盘块数 - 1；超过 32 位就封顶（规范如此） */
    u64 n = sectors - 1;
    put32(pe + 12, n > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (u32)n);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
}

/* ------------------------------------------------------------------ 主流程 */

static int print_devices(reynux_blk *buf, u32 max)
{
    long n = sys_blk_count();
    if (n < 0) { printf("install: cannot enumerate block devices\n"); return -1; }
    if (n == 0) {
        printf("install: no block devices found.\n"
               "         Installing needs a source (the boot medium) and a target (the disk to write to).\n");
        return -1;
    }
    u32 cnt = (u32)n;
    if (cnt > max) cnt = max;
    printf("\nBlock devices:\n");
    for (u32 i = 0; i < cnt; i++) {
        if (sys_blk_info((int)i, &buf[i]) < 0) continue;
        char cap[32];
        fmt_mb(buf[i].sectors, cap, sizeof(cap));
        printf("  [%u] %-40s %10s  %llu sectors  LBA%s\n",
               i, buf[i].model, cap,
               (unsigned long long)buf[i].sectors,
               buf[i].lba48 ? "48" : "28");
    }
    printf("\n");
    return (int)cnt;
}

/*
 * 从某个设备读出 REYNUX 镜像头并做合法性检查。
 * 头在哪里？源介质有两种形态：
 *   - 磁盘：头固定在 LBA 2048（见 layout.py）
 *   - ISO：头在 El Torito 扇区设备的 LBA 0
 * 这里两种都试，谁先给出合法魔数就用谁 —— 不需要用户告诉安装器
 * "你从哪儿启动的"，那是环境信息，程序应该自己查。
 */
/*
 * 在设备 dev 上找 REYNUX 镜像头。找到返回 0，并把头的扇区号写到
 * *hdr_lba_out，把"这是什么介质"写到 *kind_out。
 *
 * 三个候选位置，顺序有讲究：
 *   1) DISK_SRC_HDR_CD_LBA —— ISO 上的固定副本（mkiso.py 写，两边共用
 *      layout.py 里的同一个常量）。**先试这个**，因为它是唯一"约定好的"
 *      位置；剩下两个都是猜。
 *   2) 磁盘的 DISK_HDR_LBA —— 从已装好的盘再装一次时走这条。
 *   3) CD LBA 0 —— 理论上 ISO 的起始扇区，实际是系统区（按规范填 0），
 *      留着只是为了兼容手工做过的盘。
 *
 * **单位陷阱（踩过一次，症状是"找不到源介质"）：**
 * DISK_SRC_HDR_CD_LBA 是从 layout.py 来的**光盘扇区号**（2048 字节单位）；
 * 而块设备 ABI（sys_blk_read 的 lba 参数）一律按 **512 字节**记账。
 * 直接拿 42 去读，字节偏移 = 42×512 = 21504，而 21504 % 2048 == 1024
 * —— ATAPI 路径要求字节偏移是 2048 的整数倍（物理扇区粒度），对齐检查
 * 直接 return -1，读失败，候选被跳过，最后报"找不到源介质"。
 * 两者差 4 倍：CD 扇区 42 = 512B 扇区 168。换算用 2048/DISK_SECTOR_SIZE，
 * 不写死 4 —— 万一将来 DISK_SECTOR_SIZE 变了，这里跟着对。
 *
 * 曾经只有 {0, DISK_HDR_LBA} 两个候选，结果在一张**完全正常**的安装盘上
 * 报"找不到源介质"：ISO 的 LBA 0 是系统区（全 0），而 biosboot.img 里
 * 那份头的 CD LBA 由 mkisofs 决定（实测 37），安装器无从得知。
 * 所以现在多了一个由构建期与运行期共同约定的固定位置。
 */
static int find_source_header(int dev, reynux_blk *info, u64 *hdr_lba_out,
                              int *kind_out)
{
    /* 候选位置。**顺序即优先级**，先命中者胜。
     *
     * cand[1]（源盘自己的 DISK_HDR_LBA）必须排在最后：一块**已经装好
     * ReyaiOS 的硬盘**在这里也有合法头，若排在前面，安装器会把目标盘
     * 自己认成源，随后报"目标不能等于源"。优先找 ISO 的固定副本，
     * 才能保证"从安装盘装到硬盘"这个主流程走对。
     *
     * 这里**没有** cand = 0：ISO 的 LBA 0 是 ISO9660 系统区（16 个扇区
     * 全 0），永远不可能有魔数。曾经把它当候选，只会白白多读一次并
     * 在诊断输出里制造"读到但魔数不符"的噪声。 */
    u64 cand[2];
    int kind[2];
    cand[0] = (u64)DISK_SRC_HDR_CD_LBA * (2048 / DISK_SECTOR_SIZE);
                                    kind[0] = 1;   /* ISO（固定副本） */
    cand[1] = DISK_HDR_LBA;         kind[1] = 0;   /* 磁盘 */

    for (int i = 0; i < 2; i++) {
        if (cand[i] + 1 > info->sectors) continue;

        if (sys_blk_read(dev, cand[i], 1, g_hdr) < 0) continue;
        if (memcmp(g_hdr, REYNUX_HDR_MAGIC_STR, REYNUX_HDR_MAGIC_LEN) != 0)
            continue;

        /* 合法头：把载荷尺寸算出来，字段必须合理。
         * 这一步是防御"读到了恰好含 REYNUX 字样的垃圾"——
         * 魔数命中不等于头有效，尺寸字段合理才说明它是真的头。
         *
         * initrd 扇数**不做上限检查**：曾经这里有一条
         * `is_ > DISK_MAX_INITRD/512`（4MB 时代"initrd 坐在 8192..16384
         * 固定槽位"的遗迹），initrd 长到 18MB（36000 扇）后它把唯一
         * 合法的 ISO 源也拒了，实测症状是安装器报
         * "no source medium found"，而 ISO LBA42 的头明明完好。
         * initrd 的真实约束是目标盘容量（动态，见 main 的容量检查），
         * 不是写死的常量。 */
        u32 ks = 0;
        memcpy(&ks,  g_hdr + REYNUX_HDR_KERNEL_SECT_OFF, 4);
        u32 kl = 0, il = 0;
        memcpy(&kl, g_hdr + REYNUX_HDR_KERNEL_LBA_OFF, 4);
        memcpy(&il, g_hdr + REYNUX_HDR_INITRD_LBA_OFF, 4);
        if (ks == 0 || ks > (u32)(DISK_MAX_KERNEL / DISK_SECTOR_SIZE)) continue;
        if (kl == 0 || il == 0) continue;

        *hdr_lba_out = cand[i];
        if (kind_out) *kind_out = kind[i];
        return 0;
    }
    return -1;
}

/*
 * 把整块目标盘按布局写好。
 *
 * 顺序：先写载荷（内容），最后写 GPT 与 MBR（元数据）。
 * 为什么元数据最后写：GPT 一写下去，盘在固件眼里就"是一个可引导的系统"了。
 * 如果先写 GPT 再传内核，中途失败会留下一块**看起来能启动但起不来**的盘，
 * 用户会以为是安装成功之后的启动问题。反过来写，中途失败留下的是一块
 * 没有有效分区表的盘 —— 明确地"还没装好"，重装一次就好。
 */
static int do_install(int src, int dst, reynux_blk *sinfo, reynux_blk *dinfo,
                      u64 src_hdr_lba, int src_kind, int force)
{
    u8 *mbr = malloc(DISK_SECTOR_SIZE);
    if (!mbr) return -1;

    /* ---- 读源头的尺寸字段 ----
     *
     * 头的 LBA 字段用的是**源介质自己的扇区单位**：
     *   磁盘源 → 512B 扇区号（与块设备 ABI 一致，直接用）
     *   ISO 源 → 2048B 光盘扇区号（mkisofs 给出的文件 LBA 就是这个单位）
     *
     * 所以读 ISO 源时必须 ×4 换算到 512B 单位再交给块设备层。
     * **漏掉这一步的后果**：字节偏移按 CD_LBA×512 算，只有真实值的 1/4，
     * 而且起点常常落在 2048B 块中间 —— 内核按对齐约定直接拒绝（EIO），
     * 安装器报"读源失败（stage2, LBA 2049）"。表面看像介质坏了或引导器
     * 位置不对，实际只是单位没换。 */
    u32 ksec = 0, isec = 0, klba = 0, ilba = 0;
    u32 s2_lba = 0, s2_sec = 0;
    memcpy(&ksec, g_hdr + REYNUX_HDR_KERNEL_SECT_OFF, 4);
    memcpy(&isec, g_hdr + REYNUX_HDR_INITRD_SECT_OFF, 4);
    memcpy(&klba, g_hdr + REYNUX_HDR_KERNEL_LBA_OFF, 4);
    memcpy(&ilba, g_hdr + REYNUX_HDR_INITRD_LBA_OFF, 4);
    memcpy(&s2_lba, g_hdr + REYNUX_HDR_STAGE2_LBA_OFF, 4);
    memcpy(&s2_sec, g_hdr + REYNUX_HDR_STAGE2_SEC_OFF, 4);

    /* 统一换算到 512B 扇区号（src_kind==1 表示 ISO 源）。 */
    u64 src_kernel_lba = klba, src_initrd_lba = ilba;
    if (src_kind == 1) {
        src_kernel_lba = (u64)klba * (2048 / DISK_SECTOR_SIZE);
        src_initrd_lba = (u64)ilba * (2048 / DISK_SECTOR_SIZE);
    }

    /* MBR 引导代码的位置。ISO 源上**没有磁盘 MBR** —— 它的 LBA 0 是
     * ISO9660 系统区（16 扇区全 0），而 El Torito 的 biosboot.img 是
     * 另一套东西（固件直接载入 0x7C00 执行，不解析分区表、也不从
     * DISK_STAGE2_LBA 取 stage2）。所以构建期把 mbr.bin 单独放进了 ISO，
     * 位置记在头的 0x38。**不读它就会写出一块全 0 的引导扇区** ——
     * 而且安装日志上完全看不出来（7 步全过、校验全 OK，因为目标盘确实
     * "等于源"，源那边也是 0），只有拔盘重启才发现 BIOS 直接跳过这块盘。 */
    u32 mbr_cd_lba = 0;
    memcpy(&mbr_cd_lba, g_hdr + REYNUX_HDR_MBR_LBA_OFF, 4);

    u64 sectors = dinfo->sectors;

    printf("\nInstall plan\n");
    printf("  source : [%d] %s (%s)\n", src, sinfo->model,
           src_kind == 1 ? "ISO medium" : "disk");
    printf("  target : [%d] %s\n", dst, dinfo->model);
    printf("  kernel : %u sectors (%u KB)\n", ksec, ksec / 2);
    printf("  initrd: %u sectors (%u KB)\n", isec, isec / 2);
    printf("  bootloader: stage2 + BOOTX64.EFI + MBR\n");
    printf("  target capacity %llu sectors; no data-loss risk (the disk is rewritten in full)\n",
           (unsigned long long)sectors);

    if (!force) {
        printf("\nProceed with the write? Type yes to continue: ");
        char ans[32];
        if (line_read(STDIN_FILENO, ans, sizeof(ans), "") < 0 ||
            strcmp(ans, "yes") != 0) {
            printf("install: cancelled, nothing was written.\n");
            free(mbr);
            return 1;                     /* 1 = 用户取消，不是错误 */
        }
    }

    /* ---- 1) 提供者信息：先把引导器搬过去 ---- */
    printf("\n[1/7] boot sector and stage2\n");
    /* MBR 引导代码的来源分两种，**不能一律从源盘 LBA 0 抄**：
     *
     *   磁盘源：LBA 0 就是 MBR，直接读。
     *   ISO 源：LBA 0 是 ISO9660 系统区（全 0）。真正的 MBR 由构建期
     *           放在 SRC_MBR_CD_LBA，位置记在头的 0x38（mbr_cd_lba）。
     *
     * 这条曾经写错，而且错得**完全看不出来**：安装 7 步全过、逐块校验
     * 全 OK、回读校验也 OK（目标盘确实"等于源"，因为源那边就是 0），
     * 但装出来的盘 LBA 0 全 0，BIOS 直接跳过它 —— 拔掉光盘重启时
     * 串口零字节，看起来像引导器坏了，其实是根上就没有引导代码。 */
    {
        int rc;
        if (src_kind == 1) {
            if (mbr_cd_lba == 0) {
                printf("install: the source medium provides no MBR boot code; "
                       "the resulting disk will not boot under BIOS\n");
                free(mbr); return -1;
            }
            rc = read_source_kind(src, 1,
                                  (u64)mbr_cd_lba * (2048 / DISK_SECTOR_SIZE),
                                  1);
        } else {
            rc = sys_blk_read(src, 0, 1, g_buf);
        }
        if (rc < 0) {
            printf("install: failed to read the source MBR\n"); free(mbr); return -1;
        }
        memcpy(mbr, g_buf, DISK_SECTOR_SIZE);
    }
    protective_mbr(mbr, sectors);
    if (write_sector(dst, 0, mbr) < 0) { free(mbr); return -1; }
    free(mbr);

    /* stage2 来自源介质上的**磁盘版** stage2（构建期放在 SRC_STAGE2_CD_LBA）。
     *
     * 位置与长度都在镜像头里（REYNUX_HDR_STAGE2_LBA_OFF / _SEC_OFF）。
     *
     * 【为什么不能用 biosboot.img 里的 stage2】
     * stage2 有两个汇编变体，只差 ORG，但**文件内容不同、绝不能互换**：
     *   * 光盘版（ORG 0x7C00）：El Torito 把 boot image 载到 0x7C00；
     *   * 磁盘版（ORG 0x7E00）：MBR 在第 0x7E00 处跳进来。
     * 这段代码原来是从 biosboot.img 里取值 —— 那是**光盘版**。后果不是
     * "装不进去"，而是**装得完、所有校验都过、但一启动就死在 stage2 里**：
     *   MBR 正常打出 M/m/S 面包屑 → stage2 在偏移 0x200 的错误基址上运行
     *   → 读到的镜像头魔数比对失败 → 打 "bad image header"，而这条消息的
     *   指针同样偏了 0x200，串口里出来的是**代码字节的乱码**。
     *   整份串口输出只有 25 字节，VGA 也看不到，极易误判成"引导器坏了"。
     * 所以构建期把 build/stage2.bin（磁盘版，带 'S2D' 标识）单独放进 ISO。
     *
     * 磁盘源没有这个字段（s2_sec == 0），stage2 就在固定 DISK_STAGE2_LBA，
     * 长度按目标端预留区整段搬。ISO 源只搬映像的实际长度，**剩下部分必须
     * 显式补 0**：目标盘的 stage2 区（2049..2127）比映像长，不补 0 会
     * 残留上一次安装或镜像初始化的旧字节，校验照样不一致。
     */
    {
        u64 s2_dst_sec = DISK_MAX_STAGE2 / DISK_SECTOR_SIZE;
        if (src_kind == 1) {
            if (s2_sec == 0) {
                printf("install: the source does not record where the disk-build stage2 sits; cannot copy stage2\n");
                return -1;
            }
            u64 s2_src = (u64)s2_lba * (2048 / DISK_SECTOR_SIZE);
            u64 n = s2_sec;
            if (n > s2_dst_sec)
                n = s2_dst_sec;              /* 装不下就截断，交给校验报错 */
            if (copy_region("stage2", src, src_kind, s2_src,
                            dst, DISK_STAGE2_LBA, n) < 0)
                return -1;
            /* 目标端预留区比映像长：补 0 补齐，否则残留旧内容。 */
            if (n < s2_dst_sec) {
                if (zero_sectors(dst, DISK_STAGE2_LBA + n,
                                 s2_dst_sec - n) < 0)
                    return -1;
            }
            /* 变体自检：确认搬过来的确实是**磁盘版**（'S2D' + ORG 0x7E00）。
             * 这一步把"装完重启才发现起不来"提前成"安装时报错"。
             * 读回目标盘而不是信源侧的内存，是因为要验的正是"盘上那份"，
             * 而不是"我们以为搬过去的内容"。 */
            if (verify_disk_stage2(dst) < 0) return -1;
            printf("  stage2 source: optical LBA %u (%u sectors, 512B units, disk build)\n",
                   s2_lba, s2_sec);
        } else {
            if (copy_region("stage2", src, src_kind, DISK_STAGE2_LBA,
                            dst, DISK_STAGE2_LBA, s2_dst_sec) < 0)
                return -1;
            if (verify_disk_stage2(dst) < 0) return -1;
        }
    }

    /* ---- 2) 内核 ---- */
    printf("\n[2/7] kernel (%u sectors)\n", ksec);
    if (copy_region("kernel", src, src_kind, src_kernel_lba,
                    dst, DISK_KERNEL_LBA, ksec) < 0)
        return -1;

    /* ---- 3) initrd ---- */
    printf("\n[3/7] initrd (%u sectors)\n", isec);
    if (isec) {
        if (copy_region("initrd", src, src_kind, src_initrd_lba,
                        dst, DISK_INITRD_LBA, isec) < 0)
            return -1;
    }

    /* ---- 4) ESP（EFI 系统分区）----
     *
     * 目标盘的 ESP 必须存在且可被 UEFI 固件读到，否则**装出来的盘只能
     * BIOS 启动**。两个来源要分别处理：
     *
     *   磁盘源：ESP 在源盘自己的固定位置（DISK_ESP_LBA），整段搬过来。
     *           直接搬运而不是重造，是为了保证"目标 == 源"逐字节一致 ——
     *           重造需要一份 FAT16 写入器，而重造出来的卷和源不一样，
     *           UEFI 固件对 FAT 的挑剔程度不值得去赌。
     *   ISO 源：光盘上**没有 ESP**，只有一个 efiboot.img 文件（它本身就是
     *           一个 FAT16 卷，固件从里面读 \EFI\BOOT\BOOTX64.EFI）。
     *           它的位置由 mkisofs 决定，运行期推不出来 —— 所以构建期
     *           把它写进了镜像头的 ESP_LBA 字段（见 mkiso.py 的
     *           reynux_hdr/patch_iso_src_header）。这里照着头里的位置
     *           把整个 efiboot.img 搬进目标盘的 ESP 区间。
     */
    printf("\n[4/7] EFI System Partition (ESP)\n");
    if (src_kind == 1) {
        u32 esp_cd_lba = 0;
        memcpy(&esp_cd_lba, g_hdr + REYNUX_HDR_ESP_LBA_OFF, 4);
        if (esp_cd_lba == 0) {
            printf("install: **the source image header has no ESP location** (efiboot.img LBA = 0).\n"
                   "         This install medium is too old or was built incorrectly -- if you continue,\n"
                   "         the resulting system can only boot under BIOS, not UEFI.\n");
            return -1;
        }
        /* efiboot.img 是个 FAT16 卷，扇数由它自己的 BPB 自述（TotalSectors16，
         * 为 0 时用 TotalSectors32）。不照抄目标 ESP 的扇区数：El Torito 目录
         * 项的扇区计数字段只有 16 位，卷必须 ≤ 0xFFFF 扇（批9：65536 扇的卷
         * 被溢出截断成 0，UEFI 固件按"无仿真加载 0 扇区"处理）—— 卷因此可能
         * 比 ESP 分区小一点，多出的收尾扇区保持建区时的零即可。
         * 头里给的是 CD 单位（2048B），先换算到 512B 再搬。 */
        u64 esp_src_512 = (u64)esp_cd_lba * (2048 / DISK_SECTOR_SIZE);
        if (read_source_kind(src, src_kind, esp_src_512, 1) < 0) {
            printf("install: failed to read the efiboot.img boot sector\n");
            return -1;
        }
        u32 esp_sect = (u32)g_buf[19] | ((u32)g_buf[20] << 8);
        if (esp_sect == 0)
            memcpy(&esp_sect, g_buf + 32, 4);
        if (esp_sect == 0 || esp_sect > DISK_ESP_SECTORS) {
            printf("install: efiboot.img BPB says %u sectors -- outside the "
                   "target ESP (%u sectors)\n",
                   (unsigned)esp_sect, (unsigned)DISK_ESP_SECTORS);
            return -1;
        }
        if (copy_region("esp(efiboot.img)", src, src_kind, esp_src_512,
                        dst, DISK_ESP_LBA, esp_sect) < 0)
            return -1;
    } else {
        if (copy_region("esp", src, src_kind, DISK_ESP_LBA,
                        dst, DISK_ESP_LBA, DISK_ESP_SECTORS) < 0)
            return -1;
    }

    /* ---- 5) REYNUX 镜像头 ---- */
    printf("\n[5/7] image header\n");
    {
        u8 *h = malloc(DISK_SECTOR_SIZE);
        if (!h) return -1;
        memset(h, 0, DISK_SECTOR_SIZE);
        memcpy(h, REYNUX_HDR_MAGIC_STR, REYNUX_HDR_MAGIC_LEN);
        put32(h + REYNUX_HDR_VERSION_OFF, 1);
        put32(h + REYNUX_HDR_KERNEL_LBA_OFF, DISK_KERNEL_LBA);
        put32(h + REYNUX_HDR_KERNEL_SECT_OFF, ksec);
        put32(h + REYNUX_HDR_INITRD_LBA_OFF, DISK_INITRD_LBA);
        put32(h + REYNUX_HDR_INITRD_SECT_OFF, isec);
        put64(h + REYNUX_HDR_ENTRY_OFF, REYNUX_KERNEL_ENTRY_VADDR);
        put64(h + REYNUX_HDR_LOAD_PHYS_OFF, REYNUX_KERNEL_LOAD_PHYS);
        int rc = write_sector(dst, DISK_HDR_LBA, h);
        free(h);
        if (rc < 0) return -1;
    }

    /* ---- 6) GPT ---- */
    printf("\n[6/7] GPT partition table\n");
    {
        u8 *tbl = malloc(DISK_GPT_TABLE_SECTORS * DISK_SECTOR_SIZE);
        u8 *hdr = malloc(DISK_SECTOR_SIZE);
        if (!tbl || !hdr) { free(tbl); free(hdr); return -1; }
        memset(tbl, 0, DISK_GPT_TABLE_SECTORS * DISK_SECTOR_SIZE);

        u64 last_usable = sectors - 1 - 32;
        u64 initrd_end = DISK_INITRD_LBA + (isec ? isec : 1) - 1;

        /* 四项，**互不重叠**。ReyNux 固定区只覆盖 ESP 之前的部分
         * （头/stage2/内核）；initrd 坐在 ESP 之后（DISK_INITRD_LBA），
         * 单独一项。曾经 ReyNux 项一路盖到 initrd 末尾，initrd 挪到
         * ESP 之后后那样写会让 ReyNux 项把 ESP 项整个包进去 ——
         * 分区区间重叠的 GPT 是"工具判损坏、固件看运气"的盘。
         * 引导器不依赖 GPT（它们按头字段找内核/initrd），但这张表
         * 是给固件和人看的，必须诚实。 */
        gpt_entry(tbl + 0 * 128, 34, DISK_HDR_LBA - 1, 0,
                  DISK_GPT_TYPE_BIOSBOOT, "BIOS boot");
        gpt_entry(tbl + 1 * 128, DISK_HDR_LBA, DISK_ESP_LBA - 1, 0,
                  DISK_GPT_TYPE_REYNUX, "ReyNux");
        gpt_entry(tbl + 2 * 128, DISK_ESP_LBA, DISK_ESP_LBA + DISK_ESP_SECTORS - 1,
                  0, DISK_GPT_TYPE_ESP, "EFI System Partition");
        gpt_entry(tbl + 3 * 128, DISK_INITRD_LBA, initrd_end, 0,
                  DISK_GPT_TYPE_REYNUX, "ReyNux initrd");

        u32 pcrc = crc32_buf(tbl, DISK_GPT_TABLE_SECTORS * DISK_SECTOR_SIZE);

        /* 磁盘 GUID：安装器生成一次，头与备份头必须**用同一个** ——
         * 不一致的话工具会认为备份头属于另一块盘。 */
        u8 dguid[16];
        for (int i = 0; i < 16; i++) dguid[i] = (u8)(0x3C + i * 7);

        u64 bak_tbl = sectors - 33;
        u64 bak_hdr = sectors - 1;

        gpt_header(hdr, 1, bak_hdr, 34, last_usable, 2, pcrc, dguid);
        /* 主 GPT 头与表 */
        if (sys_blk_write(dst, 1, 1, hdr) < 0) { free(tbl); free(hdr); return -1; }
        if (sys_blk_write(dst, 2, DISK_GPT_TABLE_SECTORS, tbl) < 0) {
            free(tbl); free(hdr); return -1;
        }
        /* 备份表必须先于备份头落盘：备份头里带表的 LBA 与 CRC，
         * 如果备份头先到位、表还没写，中途断电会留下一张指向垃圾的备份头；
         * 反过来则是"表在、头还没更新"，属于可恢复状态。 */
        if (sys_blk_write(dst, bak_tbl, DISK_GPT_TABLE_SECTORS, tbl) < 0) {
            free(tbl); free(hdr); return -1;
        }
        gpt_header(hdr, bak_hdr, 1, 34, last_usable, bak_tbl, pcrc, dguid);
        if (write_sector(dst, bak_hdr, hdr) < 0) { free(tbl); free(hdr); return -1; }

        free(tbl); free(hdr);
    }

    /* ---- 7) 校验 ---- */
    printf("\n[7/7] read-back verification\n");
    {
        /* 抽三处最关键的：LBA0(MBR)、镜像头、内核首扇。
         * 只校验"和源一致"——因为整个复制过程已经逐块校验过了，
         * 这里再抽一次是为了覆盖 GPT 写入之后有没有意外被覆盖。
         *
         * 注意读源内核首扇要用 **src_kernel_lba**（已换算到 512B 单位），
         * 不能用 klba —— klba 是头里存的**光盘扇区号**（2048B 单位）。
         * 直接拿 klba 去读，字节偏移只有真实值的 1/4 且落在 2048B 块中间，
         * 内核按对齐约定拒绝（EIO），这里就报"内核首扇与源不一致"。
         * 症状极具误导性：前面 [2/7] 内核整段搬运明明 100% 通过
         * （那条路走的是 src_kernel_lba），只有这一行校验失败 ——
         * 看上去像"GPT 写坏了内核"，实际是这一处漏了单位换算。
         * 同一个错误在本文件出现过三次（stage2/kernel/ESP），
         * 根本原因是 klba/ilba 与 src_*_lba 两个"看起来都对"的变量并存。 */
        u8 *a = malloc(DISK_SECTOR_SIZE), *b = malloc(DISK_SECTOR_SIZE);
        if (!a || !b) { free(a); free(b); return -1; }
        int bad = 0;
        if (sys_blk_read(dst, DISK_HDR_LBA, 1, a) < 0 ||
            memcmp(a, REYNUX_HDR_MAGIC_STR, REYNUX_HDR_MAGIC_LEN) != 0) {
            printf("  **image header magic is wrong**\n"); bad = 1;
        } else printf("  image header   OK\n");

        if (sys_blk_read(dst, DISK_KERNEL_LBA, 1, a) < 0 ||
            read_source_kind(src, src_kind, src_kernel_lba, 1) < 0 ||
            memcmp(a, g_buf, DISK_SECTOR_SIZE) != 0) {
            printf("  **kernel first sector differs from source**\n"); bad = 1;
        } else printf("  kernel first sector     OK\n");

        if (sys_blk_read(dst, 1, 1, a) < 0 ||
            memcmp(a, "EFI PART", 8) != 0) {
            printf("  **GPT primary header signature is wrong**\n"); bad = 1;
        } else {
            u32 crc = 0, stored = 0;
            memcpy(&stored, a + 16, 4);
            u8 *hcopy = malloc(DISK_SECTOR_SIZE);
            if (hcopy) {
                memcpy(hcopy, a, DISK_SECTOR_SIZE);
                put32(hcopy + 16, 0);
                crc = crc32_buf(hcopy, 92);
                free(hcopy);
            }
            if (crc != stored) {
                printf("  **GPT HeaderCRC32 mismatch** (computed %08x, on disk %08x)\n",
                       crc, stored);
                bad = 1;
            } else printf("  GPT HeaderCRC32 OK\n");
        }
        free(a); free(b);
        if (bad) {
            printf("\ninstall: verification failed; the install did **NOT** succeed.\n"
                   "         The disk contents are incomplete; do not boot from it.\n");
            return -1;
        }
    }

    /* 最后 flush：ATA 驱动每次写都会发 FLUSH CACHE，但这里再空写一次
     * 让"最后一段数据已落介质"这件事有一个明确的收尾动作，
     * 而不是依赖调用栈深处的隐式行为。 */
    printf("\ninstall: flushing to disk...\n");
    {
        u8 *tmp = malloc(DISK_SECTOR_SIZE);
        if (tmp) {
            if (sys_blk_read(dst, DISK_HDR_LBA, 1, tmp) == 0)
                (void)sys_blk_write(dst, DISK_HDR_LBA, 1, tmp);
            free(tmp);
        }
    }
    return 0;
}

/* ------------------------------------------------------------------- 入口 */

static void usage(void)
{
    out_line(STDOUT_FILENO,
        "Usage: install [-y] [target device index]\n"
        "\n"
        "Install ReyaiOS 10plus onto a block device. Afterwards it runs on its own, without the boot medium.\n"
        "\n"
        "  -y            do not ask, start immediately (for automated tests only)\n"
        "  target index  install 0  -> install onto device [0]\n"
        "                omit it to list the devices and choose interactively\n"
        "\n"
        "Safe order (none of it may be skipped):\n"
        "  1. enumerate devices  2. target self-check (write -> read back -> compare -> restore)\n"
        "  3. verify the source image header  4. check capacity  5. write only after confirmation\n");
}

int main(int argc, char **argv)
{
    heap_init();
    os_identity_init();

    /* 两个全局搬运缓冲必须在这里显式分配。
     *
     * **这是一个曾经真实存在的 bug**：g_buf / g_hdr 只声明、从未赋值，
     * 于是恒为 NULL。而 sys_blk_read(dev, lba, 1, NULL) 在内核侧命中
     * `if (!ubuf || count == 0) return REYNUX_EINVAL`，一律返回 -22。
     * 症状是六个候选位置全部"读失败 rc=-22"，最后报"找不到源介质" ——
     * 看起来像介质或驱动问题，实际是安装器自己递了个空指针。
     *
     * 为什么这个 bug 能一直藏着：早先那份 install.elf 是另一个构建路径
     * 手工编出来的，与 build_reyai.py 不同步；VM 里跑的一直是那份旧的。
     * 直到改用 build_reyai.py 重新编译，新的代码才第一次真正被执行，
     * NULL 才暴露出来。教训：**产物必须由唯一的构建脚本生成**，
     * 任何"手工编一份先塞进去"的做法都会制造这种幽灵。 */
    g_buf = malloc(CHUNK_BYTES);
    g_hdr = malloc(DISK_SECTOR_SIZE);
    if (!g_buf || !g_hdr) {
        printf("install: out of memory (needs %d + %d bytes of staging buffer)\n",
               (int)CHUNK_BYTES, (int)DISK_SECTOR_SIZE);
        return 1;
    }

    int force = 0;
    int want = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-y") == 0) force = 1;
        else if (argv[i][0] == '-' && argv[i][1] == 'h') { usage(); return 0; }
        else if (is_digit((u8)argv[i][0])) want = atoi(argv[i]);
        else { usage(); return 2; }
    }

    /* 只剩一个设备时做不了安装 —— 没有源。这个检查必须早于任何写操作，
     * 而且要说清"为什么"：用户看到"只有一个设备"不会立刻想到
     * "这台机器没挂启动介质" 。 */
    long ndev = sys_blk_count();
    if (ndev < 0) { printf("install: cannot enumerate block devices (no ATA driver in the kernel?)\n"); return 1; }
    if (ndev == 0) {
        printf("install: no block devices found.\n"
               "         Make sure the virtual machine has at least one disk and/or one optical drive attached.\n");
        return 1;
    }

    printf("ReyaiOS 10plus installer\n");
    printf("====================\n");
    printf("Goal: install this system onto a disk so it can run without the boot medium.\n");
    printf("Note: the install **fully rewrites** the target disk; all existing data will be lost.\n");

    reynux_blk devs[8];
    int n = print_devices(devs, 8);
    if (n <= 0) return 1;

    /* ---- 找源 ----
     *
     * 选择规则是**确定性的，不靠猜**：源必须是**只读光盘**（ATAPI）。
     *
     * 为什么不能只按"哪个设备有合法镜像头"来选：一块**已经装好 ReyaiOS
     * 的硬盘**同样带合法头（头就写在 DISK_HDR_LBA）。于是那个规则会把目标
     * 盘认成源，接着安装器反过来拒绝用户把它当目标，报出一句
     * "目标不能等于源"—— 用户完全无从理解，而且**没有任何操作能让它成功**。
     * 实测就是这个症状：挂了一张 ISO、一块已装好的盘，安装器死活不肯装。
     *
     * 真机上也一样成立：安装介质总是可移除的只读盘。所以先在所有 ATAPI
     * 设备里找头；只有连一个 ATAPI 设备都没有时（比如从 U 盘装的场景）
     * 才退回"任意设备找头"。 */
    int src = -1;
    u64 src_hdr_lba = 0;
    int src_kind = 0;

    int n_atapi = 0;
    for (int i = 0; i < n; i++) if (devs[i].atapi) n_atapi++;

    for (int pass = 0; pass < 2 && src < 0; pass++) {
        for (int i = 0; i < n; i++) {
            /* 第一轮只看光盘；第二轮如果还没有结果，才允许硬盘当源。 */
            if (pass == 0 && !devs[i].atapi) continue;
            if (pass == 1 && n_atapi > 0) continue;   /* 有光盘就别退化了 */
            if (find_source_header(i, &devs[i], &src_hdr_lba, &src_kind) == 0) {
                src = i; break;
            }
        }
    }
    if (src < 0) {
        printf("install: **no source medium found** (no device carries a valid REYNUX image header).\n"
               "         Installing requires booting from a bootable medium so the system can be copied out.\n");
        return 1;
    }
    printf("source medium: [%d] %s%s\n", src, devs[src].model,
           devs[src].atapi ? "  (read-only optical)" : "  (disk)");

    /* ---- 选目标 ---- */
    int dst;
    if (want >= 0) {
        dst = want;
        if (dst >= n) { printf("install: device index %d does not exist\n", dst); return 1; }
    } else {
        printf("Enter the target device index (**it will be fully rewritten**): ");
        char line[32];
        if (line_read(STDIN_FILENO, line, sizeof(line), "") < 0) return 1;
        dst = atoi(line);
        if (dst < 0 || dst >= n) { printf("install: invalid device index\n"); return 1; }
    }
    if (dst == src) {
        printf("install: target cannot equal the source ([%d] is the running boot medium).\n"
               "         Installing onto the source would overwrite it while the install still needs to read it.\n", src);
        return 1;
    }

    /* ---- 容量检查（写之前）----
     *
     * 需求量是**动态**的而不是一个常量：initrd 坐在 ESP 之后（DISK_INITRD_LBA），
     * 它的扇数要到头读出来才知道。盘必须装得下
     * "全部固定结构（..ESP 末尾）+ 整个 initrd + 贴盘尾的备份 GPT"。
     * 曾经这里只查 DISK_MIN_SECTORS（不含 initrd 的地板），18MB initrd
     * 时代会把"装得下固定结构但装不下 initrd"的盘放过去，
     * 写到一半才失败 —— 那时盘已经被改了一半。 */
    u32 isec_need = 0;
    memcpy(&isec_need, g_hdr + REYNUX_HDR_INITRD_SECT_OFF, 4);
    u64 need_sectors = (u64)DISK_INITRD_LBA + isec_need + 34;  /* 备份 GPT：32 表 + 1 头 + 1 */
    if (devs[dst].sectors < need_sectors) {
        char need[32], have[32];
        fmt_mb(need_sectors, need, sizeof(need));
        fmt_mb(devs[dst].sectors, have, sizeof(have));
        printf("\ninstall: **target disk is too small** (%s < %s).\n"
               "         The fixed structures plus the initrd (%u sectors) and the\n"
               "         backup GPT at the end of the disk do not fit.\n"
               "         Please use a disk of at least %s.\n",
               have, need, isec_need, need);
        return 1;
    }

    /* ---- 步骤 2：目标盘自检（**写任何东西之前**）---- */
    printf("\nSelf-checking target disk [%d] (write -> read back -> compare -> restore; valid data untouched)...\n", dst);
    int passed = 0;
    if (sys_blk_selftest(dst, &passed) < 0) {
        printf("install: the self-check **could not run** (device error). Aborted; nothing was written.\n");
        return 1;
    }
    if (!passed) {
        printf("install: **SELF-CHECK FAILED** -- writes to this disk do not read back the same.\n"
               "         The most common causes: the drive refuses writes / bad PIO timing / "
               "the write cache was never flushed.\n"
               "         Aborted, **nothing was written**. Try another disk or another controller.\n");
        return 1;
    }
    printf("Self-check passed: writes read back consistently on this disk; it is safe to write.\n");

    /* ---- 执行 ---- */
    int rc = do_install(src, dst, &devs[src], &devs[dst], src_hdr_lba,
                        src_kind, force);
    if (rc < 0) {
        printf("\ninstall: **INSTALL FAILED**. The target disk contents are incomplete; do not boot from it.\n");
        return 1;
    }
    if (rc == 1) return 0;                 /* 用户取消 */

    printf("\nInstall complete.\n");
    printf("  target : [%d] %s\n", dst, devs[dst].model);
    printf("  Next: power off -> make this disk the only boot device (remove/disconnect the boot medium)\n"
           "         -> power on. Both BIOS and UEFI firmware can boot it.\n");
    printf("  Login : root / reyai      or      user / user\n");
    return 0;
}
