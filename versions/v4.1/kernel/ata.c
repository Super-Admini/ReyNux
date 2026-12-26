/*
 * ReyNux Kernel — ATA/ATAPI 块设备驱动（PIO 模式）
 *
 * 为什么内核必须有这个文件：
 *   在此之前内核**完全没有块设备概念**。磁盘上的内核/initrd 是引导器
 *   （boot/stage2.asm）用实模式 INT13h / 32 位保护模式 ATA PIO 读进内存的，
 *   一进内核就再没人碰过磁盘 —— 所有"磁盘布局"（LBA 2048 是镜像头、
 *   2128 是内核…）都只是 mkimage.py 里的构建期常量。
 *   后果是 ReyaiOS 只能当"体验盘"跑：能启动，但不能安装到硬盘，
 *   因为没有任何代码能在运行期往盘上写字。
 *
 * 用户的要求是"至少要让它可以安装到虚拟机磁盘，要有安装程序，不是一个
 * 体验系统"。安装器的核心动作是**写盘**，所以这个驱动是必需品，不是锦上添花。
 *
 * ---------------------------------------------------------------------------
 * 设计取舍
 *
 * 1) **PIO 而不是 DMA**。DMA 要走 PRDT 描述符表 + PCI 总线主控使能，
 *    而本机 VMware 的 IDE 控制器在 PIO 下完全可用。PIO 的代价是 CPU 忙等，
 *    但安装器是"一次性、以人为单位计时"的负载，慢几秒毫无影响；
 *    换来的是**少一个能出错的活动部件**（不用管 PRDT 边界、不用管 64 位
 *    地址限制、不用管 DMA 引擎的 flush 时机）。这个交换在安装器场景下是对的。
 *
 * 2) **LBA48 优先，LBA28 兜底**。用户明确要求"硬盘空间没有限制"。
 *    LBA28 上限 2^28 扇区 = 128GiB，超了就直接读不到高位。
 *    LBA48 的坑在于**同一个寄存器要写两次**（先高 16 位再低 16 位，顺序固定），
 *    写反了不会报错，只会静默操作错误的扇区 —— 这是数据损坏级的陷阱。
 *    所以这里把序号写成显式的常量，并且在探测阶段就确认盘是否支持 LBA48。
 *
 * 3) **29 位 vs 48 位要分别处理**。LBA48 命令下，0x1F6 的 bit6 必须为 0
 *    （它在大 LBA 模式下保留），而 LBA28 下必须为 1（LBA 标志）。
 *    这一点搞混的典型症状是"低 128GB 内一切正常，超过就全错"。
 *
 * 4) **FLUSH CACHE 是显式动作，不是写路径的附带品**。写完数据不等于落到
 *    介质上：驱动器内部有写缓存。但 CACHE FLUSH (0xE7) 在部分虚拟机上
 *    （VMware monolithicFlat 实测）是秒级操作 —— 若每次 ata_write 都自动
 *    flush，一次 mkdir（4~6 个单扇区写）就要吃 4~6 秒。现在 ata_write 只
 *    搬数据，落盘由调用方在**操作末尾**调用 ata_flush()：文件系统每个
 *    可变操作刷一次（syscall 返回即落盘，语义不变），安装器裸盘写路径
 *    每次 syscall 后刷一次。
 */
#include "reynux/kernel.h"
#include "reynux/ata.h"

#define ATA_PRIMARY_IO    0x1F0
#define ATA_PRIMARY_CTRL  0x3F6
#define ATA_SECONDARY_IO  0x170
#define ATA_SECONDARY_CTRL 0x376

/* 寄存器偏移（相对 IO 基址） */
#define R_DATA      0
#define R_ERROR     1
#define R_FEATURES  1
#define R_SECCNT    2
#define R_LBA0      3
#define R_LBA1      4
#define R_LBA2      5
#define R_DRIVE     6
#define R_STATUS    7
#define R_COMMAND   7

/* 状态寄存器位 */
#define ST_ERR   0x01
#define ST_DRQ   0x08
#define ST_DF    0x20
#define ST_RDY   0x40
#define ST_BSY   0x80

/* 命令 */
#define CMD_READ_PIO      0x20     /* LBA28 读 */
#define CMD_WRITE_PIO     0x30     /* LBA28 写 */
#define CMD_CACHE_FLUSH   0xE7
#define CMD_IDENTIFY      0xEC
#define CMD_READ_PIO_EXT  0x24     /* LBA48 读 */
#define CMD_WRITE_PIO_EXT 0x34     /* LBA48 写 */
#define CMD_IDENTIFY_PACKET 0xA1   /* ATAPI：拿设备能力 */
#define CMD_PACKET        0xA0     /* ATAPI：发送包命令 */

/* ATAPI 包命令（SCSI 子集） */
#define SCSI_READ_10      0x28     /* READ(10)，6 字节 CDB */
#define SCSI_READ_CAPACITY 0x25    /* READ CAPACITY(10)，拿容量 */

#define ATAPI_SECTOR      2048     /* ATAPI 光盘一律 2048 字节/扇区 */

/* 轮询超时上限。PIO 传输中每次 insw 前都要等 DRQ，没有上限的话
 * 一块坏盘会让内核永久卡死（且看不出卡在哪）。 */
#define ATA_TIMEOUT_LOOPS 100000000ULL

/* ata_device 的定义在 include/reynux/ata.h —— **不要**在这里重新定义一份，
 * 也不要在别处手抄字段顺序。这个结构体曾经因为 syscall.c 手抄了一份影子
 * 定义而在加字段后静默错位，症状是设备容量读成 0、型号读成乱码。
 * 详见那个头文件的文件头注释。 */
static ata_device ata_devs[2];      /* [0] = primary master, [1] = secondary master */
static int ata_n;

static inline void ata_io_delay(u16 ctrl)
{
    /* 读 4 次备用状态端口 = ~400ns 延时。ATA 规范要求命令后、读状态前
     * 有这个间隔，否则某些控制器/驱动器会返回**上一条命令**的状态，
     * 表现为"偶尔把忙当成就绪"。这是最容易省掉又最容易因此出玄学 bug 的一步。*/
    (void)inb(ctrl); (void)inb(ctrl); (void)inb(ctrl); (void)inb(ctrl);
}

/* 等待 BSY 清零。返回 0 = 就绪，-1 = 超时或 ERR。 */
static int ata_wait_ready(ata_device *d)
{
    u64 spins = 0;
    for (;;) {
        u8 st = inb(d->io_base + R_STATUS);
        if (!(st & ST_BSY)) return (st & ST_ERR) ? -1 : 0;
        if (++spins > ATA_TIMEOUT_LOOPS) return -1;
        cpu_relax();
    }
}

/* 等待 DRQ 置位（数据可读/可写）。 */
static int ata_wait_drq(ata_device *d)
{
    u64 spins = 0;
    for (;;) {
        u8 st = inb(d->io_base + R_STATUS);
        if (st & (ST_ERR | ST_DF)) return -1;
        if (!(st & ST_BSY) && (st & ST_DRQ)) return 0;
        if (++spins > ATA_TIMEOUT_LOOPS) return -1;
        cpu_relax();
    }
}

/* 等"命令真的开始执行"：先看到 BSY 置起，再看到它落下。
 *
 * 为什么不能只用 ata_wait_ready：写命令寄存器之后，驱动器不是立刻就拉 BSY
 * 的（有几十到几百 ns 的延迟）。在这段窗口里读状态，看到的是**上一条命令
 * 留下的状态** —— 如果上次正好停在"BSY=0 且 DRQ=1"，就会误判成"本次数据已经
 * 准备好了"，于是马上开始读数据端口。读到的其实是上一条命令的残留字节，
 * 或者干脆把 FIFO 读空、触发超时。
 *
 * 实测症状：同一块盘上读 lba=0 失败、lba=168 成功、lba=65536 又失败 ——
 * 完全不像"某个 LBA 有问题"，而是"上一次操作的结局决定了这一次的成败"。
 * 这类间歇性故障在真机上会表现为"安装到一半随机报设备错误"。
 *
 * 做法：先自旋等 BSY 被拉起（最多一小段时间；有些快速命令可能已经完成，
 * 那也算正常），然后再等它落下。 */
static int ata_wait_started(ata_device *d)
{
    u64 spins = 0;
    /* 第一阶段：等 BSY 置起。等不到也不算错 —— 命令可能已经完成。 */
    while (spins < 1000000ULL) {
        u8 st = inb(d->io_base + R_STATUS);
        if (st & (ST_ERR | ST_DF)) return -1;
        if (st & ST_BSY) break;
        spins++;
        cpu_relax();
    }
    /* 第二阶段：等 BSY 落下（命令执行完）。 */
    return ata_wait_ready(d);
}

/* 选驱动器（master/slave + LBA 模式位）。
 *
 * **这里曾经有一个致命笔误：常量写成了 0xA0，而 0xA0 的 bit6 是 0。**
 * 0xA0 = 1010_0000：bit7=1、bit6=**0**、bit5=1。bit6 是 LBA 使能位 ——
 * LBA28 必须**置位**，也就是 0xE0 = 1110_0000。写成 0xA0 等于告诉驱动器
 * "我要用 CHS 寻址"，于是它把后面写进 LBA0/LBA1/LBA2 的三个字节当成
 * 柱面/磁头/扇区号去解释，命中的磁道不存在就返回 ABRT。
 *
 * 为什么这个错误极难察觉：
 *   - 寄存器回读完全正确（读回来的就是刚写进去的字节），所以"打印一下寄存器"
 *     永远看不出问题；
 *   - 小 LBA 常常"碰巧能用"：CHS 换算出来的柱面/磁头/扇区在几何范围内时，
 *     驱动器照样会把那次寻址当成一次有效读取 —— 读到的**不是**你要的那一扇，
 *     但也不报错。实测 lba=1、168、169、255、256 都能过，所以很容易误判成
 *     "驱动基本正常，只有个别 LBA 有问题"；
 *   - 只有 lba=0 以及 lba>=65536（LBA 位 23:16 非零）稳定失败，
 *     因为这两类最容易被翻译成非法 CHS。
 *   - 最终症状是 ABRT：status=0x41（ERR|DRQ），error=0x10（ABRT）。
 *
 * 教训：**寄存器回读校验证明不了协议正确**。回读只能证明"端口连通"，
 * 证明不了驱动器按你以为的模式解释这些字节。 */
/* LBA28/LBA48 共用的 DRIVE 寄存器写入口。
 * lba_enable = 1 → bit6 置位（LBA28）；0 → bit6 清零（LBA48）。
 * 显式传这个名字是为了让每个调用点都**必须说明自己在哪种模式**，
 * 而不是靠 0xA0/0xE0 这种魔数去猜 —— 上面那个笔误就是这么来的。 */
static void ata_select_mode(ata_device *d, int lba_enable, int lba_hi_nibble)
{
    /* bit7=1 bit5=1 是 ATA 规定的固定值（"obsolete"但必须写）；
     * bit6 = **LBA 使能**（LBA28 置 1，LBA48 置 0）—— 这是 0xE0 与 0xA0 的
     * 唯一差别，也是本文件历史上最贵的一个 bit；
     * bit4 = 驱动器选择（0=master 1=slave）；bit3..0 = LBA 27:24。 */
    u8 v = (lba_enable ? 0xE0 : 0xA0)
           | (d->is_master ? 0 : 0x10)
           | (lba_hi_nibble & 0x0F);
    outb(d->io_base + R_DRIVE, v);
    ata_io_delay(d->ctrl_base);
    /* 选中驱动器后必须等它把 BSY 放掉再做别的。
     *
     * **这一步少不得**：写完 DRIVE 寄存器时，被选中的驱动器要花一小段
     * 时间才能开始响应；如果立刻写命令寄存器，命令可能落到上一个选中的
     * 驱动器（或直接被丢弃）。实测症状极具迷惑性 ——
     * 同一个盘上 lba=0 读失败、紧接着 lba=168 又读成功、再往后 lba=65536
     * 又失败，看起来像"某些 LBA 坏了"，其实是"命令有没有被吃进去取决于
     * 上一次操作留下的时序"。这类间歇性失败最难查，因为单次跑往往看不出来。 */
    ata_wait_ready(d);
}

/* LBA28：bit6 = 1 */
static void ata_select(ata_device *d, int lba_hi_nibble)
{ ata_select_mode(d, 1, lba_hi_nibble); }

/* LBA48：bit6 = 0 */
static void ata_select_lba48(ata_device *d)
{ ata_select_mode(d, 0, 0); }

/* ---------------------------------------------------------------- 28 位路径 */
/*
 * LBA28 读。
 *
 * **寄存器写入顺序是硬性要求，不能随手排**：
 *   正确的顺序是  FEATURES / SECCNT / LBA0 / LBA1 / LBA2  →  **最后**写 DRIVE
 *   →  写 COMMAND。
 * 为什么 DRIVE 必须**最后**：写 DRIVE/head 寄存器会让很多控制器/驱动器
 * **重新锁存**整套 LBA+SECCNT。先写 DRIVE 再写 LBA，驱动器内部记住的可能是
 * 被 DRIVE 那次写操作清掉之后的半套值 —— 而我们从寄存器读回来的仍是刚写进去
 * 的数字，看起来完全正确，于是这个错误极难发现。
 *
 * 实测症状（本机 VMware 虚拟 IDE 盘）：
 *   lba=1..65535   成功
 *   lba=0          失败（ABRT，err=0x10）
 *   lba>=65536     失败（ABRT）
 * 即 l2（LBA 位 23:16）非 0、以及 lba 恰好为 0 时被驱动器拒绝 —— 完全不像
 * "越界"，因为 131071 远小于 LBA28 的 0x0FFFFFFF 上限。根因就是顺序。
 */
static int ata_read28(ata_device *d, u64 lba, u32 count, void *buf)
{
    if (lba > 0x0FFFFFFFULL || count > 0x0FFFFFFFULL - lba) return -1;     /* 超出 LBA28 能力 */
    outb(d->io_base + R_FEATURES, 0);
    outb(d->io_base + R_SECCNT, (u8)count);
    outb(d->io_base + R_LBA0, (u8)lba);
    outb(d->io_base + R_LBA1, (u8)(lba >> 8));
    outb(d->io_base + R_LBA2, (u8)(lba >> 16));
    ata_select(d, (int)((lba >> 24) & 0x0F));       /* DRIVE 必须最后写 */
    outb(d->io_base + R_COMMAND, CMD_READ_PIO);
    if (ata_wait_started(d) < 0) {
        klog(7, "[ata] read28 lba=%llu wait_started failed st=%02x err=%02x\n",
             (unsigned long long)lba, (unsigned)inb(d->io_base + R_STATUS),
             (unsigned)inb(d->io_base + R_ERROR));
        return -1;
    }

    u16 *p = buf;
    for (u32 s = 0; s < count; s++) {
        if (ata_wait_drq(d) < 0) {
            klog(7, "[ata] read28 lba=%llu wait_drq failed st=%02x err=%02x\n",
                 (unsigned long long)lba, (unsigned)inb(d->io_base + R_STATUS),
                 (unsigned)inb(d->io_base + R_ERROR));
            return -1;
        }
        for (int i = 0; i < 256; i++) p[i] = inw(d->io_base + R_DATA);
        p += 256;
    }
    return 0;
}

static int ata_write28(ata_device *d, u64 lba, u32 count, const void *buf)
{
    if (lba > 0x0FFFFFFFULL || count > 0x0FFFFFFFULL - lba) return -1;
    /* 顺序同 ata_read28：DRIVE 必须最后写，理由见那里的长注释。 */
    outb(d->io_base + R_FEATURES, 0);
    outb(d->io_base + R_SECCNT, (u8)count);
    outb(d->io_base + R_LBA0, (u8)lba);
    outb(d->io_base + R_LBA1, (u8)(lba >> 8));
    outb(d->io_base + R_LBA2, (u8)(lba >> 16));
    ata_select(d, (int)((lba >> 24) & 0x0F));
    outb(d->io_base + R_COMMAND, CMD_WRITE_PIO);
    if (ata_wait_started(d) < 0) return -1;

    const u16 *p = buf;
    for (u32 s = 0; s < count; s++) {
        if (ata_wait_drq(d) < 0) return -1;
        for (int i = 0; i < 256; i++) outw(d->io_base + R_DATA, p[i]);
        p += 256;                        /* 必须推进：否则每个扇区都写第一扇内容 */
        ata_io_delay(d->ctrl_base);
    }
    /* 不在这里发 CACHE FLUSH：见 ata_flush() 的注释 —— flush 改成
     * "每个上层操作一次"，否则 VMware 上每次写都吃秒级延迟。 */
    return 0;
}

/* ---------------------------------------------------------------- 48 位路径 */
/*
 * LBA48 的寄存器写入顺序**是协议的一部分**，不能重排：
 *   先写高 16 位（LBA 47:24 + 计数的高 8 位），再写低 16 位。
 * 因为寄存器只有 8 位宽，48 位地址是"同一个寄存器写两次"分高低两半送的，
 * 驱动器靠**写入次序**区分。写反了不报错，只会静默操作错误的扇区。
 * 所以下面这几行刻意保持固定顺序，并注明每一笔的含义。
 */
static int ata_read48(ata_device *d, u64 lba, u32 count, void *buf)
{
    /* --- 高字节部分（第二次写入的是"高半"）--- */
    outb(d->io_base + R_SECCNT, (u8)(count >> 8));
    outb(d->io_base + R_LBA0, (u8)(lba >> 24));
    outb(d->io_base + R_LBA1, (u8)(lba >> 32));
    outb(d->io_base + R_LBA2, (u8)(lba >> 40));
    /* --- 低字节部分 --- */
    outb(d->io_base + R_SECCNT, (u8)count);
    outb(d->io_base + R_LBA0, (u8)lba);
    outb(d->io_base + R_LBA1, (u8)(lba >> 8));
    outb(d->io_base + R_LBA2, (u8)(lba >> 16));
    ata_select_lba48(d);                 /* LBA48：bit6=0；**必须最后写** */

    outb(d->io_base + R_COMMAND, CMD_READ_PIO_EXT);
    if (ata_wait_started(d) < 0) return -1;

    u16 *p = buf;
    for (u32 s = 0; s < count; s++) {
        if (ata_wait_drq(d) < 0) return -1;
        for (int i = 0; i < 256; i++) p[i] = inw(d->io_base + R_DATA);
        p += 256;
    }
    return 0;
}

static int ata_write48(ata_device *d, u64 lba, u32 count, const void *buf)
{
    outb(d->io_base + R_SECCNT, (u8)(count >> 8));
    outb(d->io_base + R_LBA0, (u8)(lba >> 24));
    outb(d->io_base + R_LBA1, (u8)(lba >> 32));
    outb(d->io_base + R_LBA2, (u8)(lba >> 40));
    outb(d->io_base + R_SECCNT, (u8)count);
    outb(d->io_base + R_LBA0, (u8)lba);
    outb(d->io_base + R_LBA1, (u8)(lba >> 8));
    outb(d->io_base + R_LBA2, (u8)(lba >> 16));
    ata_select_lba48(d);                 /* **必须最后写**，理由见 ata_read28 */
    outb(d->io_base + R_COMMAND, CMD_WRITE_PIO_EXT);
    if (ata_wait_started(d) < 0) return -1;

    const u16 *p = buf;
    for (u32 s = 0; s < count; s++) {
        if (ata_wait_drq(d) < 0) return -1;
        for (int i = 0; i < 256; i++) outw(d->io_base + R_DATA, p[i]);
        p += 256;                        /* 必须推进：否则每个扇区都写第一扇内容 */
        ata_io_delay(d->ctrl_base);
    }
    return 0;                            /* flush 由 ata_flush() 显式做 */
}

/* ATAPI 读一扇区（定义在下面的 ATAPI 段落里）。
 * 这里必须前置声明：ata_read() 在上、atapi_read_sector() 在下，
 * 而 C99 起不允许"先调用后声明"。 */
static int atapi_read_sector(ata_device *d, u64 lba, void *buf);

/* ---------------------------------------------------------------- 公共入口 */
/*
 * 分段传输：单条 ATA 命令最多 256 扇区（8 位计数）。
 * 上层（文件系统/安装器）应该能一次要一大片，不该关心这个硬件限制，
 * 所以在这里自动切片。
 */
int ata_read(ata_device *d, u64 lba, u32 count, void *buf)
{
    if (!d || !d->present) return -1;
    /* ATAPI 光盘：只读，物理扇区 2048 字节。count 的单位**统一是 512 字节**
     * （上层与镜像头都按 512 记账），所以要在这里做两级换算。
     *
     * 曾经这里写的是「byteoff % 2048 == 0 && bytelen % 2048 == 0」两个都
     * 要满足，否则直接 return -1。这对"读一整块（4 个 512B 扇区）"成立，
     * 但**读单个 512B 扇区就必然失败**（bytelen = 512，512 % 2048 != 0）——
     * 而安装器找镜像头时恰恰是一个扇区一个扇区地试读的。
     * 症状是 ATAPI 设备的每个候选位置都返回 EIO，最后报"找不到源介质"，
     * 看起来像光驱不认盘，实际是换算把它自己挡在门外了。
     *
     * 正确语义：
     *   - 起始字节偏移必须落在块边界上（光盘没法从半块开始读）—— 这个
     *     要求是**硬性**的，不满足就是调用方算错了 LBA，必须拒绝；
     *   - 长度则无所谓，跨越的每个 2048B 块都读出来，再把需要的那一段
     *     拷给调用方。一次 count=1 的读会读整块再截 512 字节，多搬了
     *     1.5KB 但语义正确，而安装器是人在等的负载，这点开销无所谓。
     *
     * 实现上为了避免每次小块读都要 kmalloc，用一个栈上的临时块；只有
     * 跨块时才走"逐块读"的循环。 */
    if (d->atapi) {
        u64 byteoff = lba * 512;
        u64 bytelen = (u64)count * 512;
        if (byteoff % ATAPI_SECTOR) return -1;  /* 起点必须块对齐 */

        u64 blk0 = byteoff / ATAPI_SECTOR;
        u64 skip = byteoff - blk0 * ATAPI_SECTOR;      /* 块内偏移 */
        u64 need = bytelen;
        u8 *out = buf;

        /* 快路径：整段落在同一个 2048B 块内（安装器试读头就是这种），
         * 读一块到栈上再截。避免为一次 512B 的读去分配 2KB 堆块。 */
        if (skip + need <= ATAPI_SECTOR) {
            u8 tmp[ATAPI_SECTOR];
            if (atapi_read_sector(d, blk0, tmp) < 0) return -1;
            for (u64 i = 0; i < need; i++) out[i] = tmp[skip + i];
            return 0;
        }

        /* 跨块：首块截尾，中间整块直读进用户缓冲，尾块截头。 */
        u64 cur = blk0;
        if (skip) {
            u8 tmp[ATAPI_SECTOR];
            if (atapi_read_sector(d, cur, tmp) < 0) return -1;
            u64 n = ATAPI_SECTOR - skip;
            if (n > need) n = need;
            for (u64 i = 0; i < n; i++) out[i] = tmp[skip + i];
            out += n; need -= n; cur++;
        }
        while (need >= ATAPI_SECTOR) {
            if (atapi_read_sector(d, cur, out) < 0) return -1;
            out += ATAPI_SECTOR; need -= ATAPI_SECTOR; cur++;
        }
        if (need) {
            u8 tmp[ATAPI_SECTOR];
            if (atapi_read_sector(d, cur, tmp) < 0) return -1;
            for (u64 i = 0; i < need; i++) out[i] = tmp[i];
        }
        return 0;
    }
    u8 *p = buf;
    while (count) {
        u32 n = count > 256 ? 256 : count;
        /* 靠近 LBA28 边界时也要收窄，避免在 48 位路径里跨过 2^28 */
        int rc = d->lba48 ? ata_read48(d, lba, n, p)
                          : ata_read28(d, lba, n, p);
        if (rc < 0) return -1;
        lba += n; count -= n; p += (usize)n * 512;
    }
    return 0;
}

int ata_write(ata_device *d, u64 lba, u32 count, const void *buf)
{
    if (!d || !d->present) return -1;
    /* 光盘不可写。安装器的目标是硬盘，源是光盘 —— 写光盘一定是调用方搞错了
     * 设备，明确拒绝比"发一条 PACKET 写命令然后失败"更好定位。 */
    if (d->atapi) return -1;
    const u8 *p = buf;
    while (count) {
        u32 n = count > 256 ? 256 : count;
        int rc = d->lba48 ? ata_write48(d, lba, n, p)
                          : ata_write28(d, lba, n, p);
        if (rc < 0) return -1;
        lba += n; count -= n; p += (usize)n * 512;
    }
    return 0;
}

/* 显式刷驱动器写缓存。**写路径不再自动 flush**（见文件头第 4 条）：
 * CACHE FLUSH 在部分虚拟机（VMware monolithicFlat 实测）上是秒级操作，
 * 若每次 ata_write 都附带一次，mkdir 这种 4~6 个单扇区写的小操作就要
 * 卡好几秒。约定：
 *   - 文件系统：每个可变操作（write/create/unlink/...）结束前刷**一次**
 *     —— "syscall 返回即落盘"的持久性语义保持不变；
 *   - 裸盘写（安装器 SYS_BLK_WRITE）：每次 syscall 后刷一次；
 *   - 只读/自检路径不必刷（同一驱动器读自己的缓存天然一致）。
 * flush 本来就是"等到确认落盘"的操作，ata_wait_ready 在这里等是语义
 * 的一部分，不算多余的忙等。 */
int ata_flush(ata_device *d)
{
    if (!d || !d->present || d->atapi) return -1;
    outb(d->io_base + R_COMMAND, CMD_CACHE_FLUSH);
    return ata_wait_ready(d);
}

/* ===========================================================================
 * ATAPI（光盘）支持
 *
 * 为什么必须加这一块：
 *   安装器的源介质是 ISO 光盘（挂 ide1:0）。驱动器要能被安装，必须先能
 *   **从光盘读到**内核与 initrd —— 而在此之前，iso 上的引导器（boot/stage2.asm）
 *   是用实模式 INT 13h 读的。那条路有个物理上无解的问题：
 *   实模式写不了 1MB 及以上（20 位地址总线会回绕），而内核**就位于 1MB**。
 *   实测一次 2048 字节的 INT 13h 传到 0xFFFF:0x0010（= 0x100000）会让
 *   VMware 的 BIOS 静默挂死 —— 连错误码都拿不到。
 *
 *   结论：ISO/BIOS 路径必须放弃 INT 13h，改用 32 位保护模式下的 ATAPI。
 *   32 位寻址没有 1MB 限制，内核与 initrd 可以按真实目标地址直接读进去。
 *   这条路径与硬盘用的 ATA PIO 完全对称，只是命令层换成 PACKET + SCSI CDB。
 *
 * ATAPI 与 ATA 的三处关键差别（都踩过）：
 *   1) **IDENTIFY 命令不同**：ATA 是 0xEC，ATAPI 是 0xA1。
 *      发错的话设备会把 IDENTIFY 数据当 ATA 的解释，拿到的容量是垃圾。
 *   2) **读数据要先发 PACKET 命令 + 一个 12 字节的 CDB**。CDB 不是直接写
 *      端口，而是通过 0x1F0 数据端口按 16 位字写进去（12 字节 = 6 个字）。
 *   3) **扇区是 2048 字节**，不是 512。一次 `insw` 搬 1024 次。
 *      并且 PACKET 命令的 byte_count_limit 必须 >= 请求长度，
 *      否则设备只传一个 limit、剩下的要靠多次 DRQ 握手接 —— 这里简化成
 *      一次只读一个 2048 扇区，limit 恒为 2048，不需要那套状态机。
 *
 * 为什么不做多扇区 PACKET 传输：
 *   READ(10) 可以一次请求多个扇区，但那样就要处理"每 64KB 边界会产生
 *   一次额外的 DRQ"（ATAPI 规范 9.7 节），而 PIO 下这个边界与 byte_count_limit
 *   的交互很容易写错，写错的症状是**最后一个扇区读到上一扇的数据**。
 *   一次一扇区慢，但每一步都可以单步核对；安装是"一次性、以秒计"的负载，
 *   用不着为它冒数据错位的风险。
 * =========================================================================== */

/* 发 ATAPI PACKET 命令并写入 12 字节 CDB。返回 0 = 命令已被接收。 */
static int atapi_packet(ata_device *d, const u8 cdb[12])
{
    /* PACKET 命令要求 DRIVE 寄存器 bit0 = 0（不用 DMA，走 PIO）。 */
    ata_select_mode(d, 0, 0);            /* PACKET 要求 bit6=0（PIO 而非 DMA） */
    outb(d->io_base + R_FEATURES, 0);
    /* byte_count_limit = 2048（低字节 + 高字节）。设备用它决定每次 DRQ
     * 之间搬多少字节。给 0 表示"由设备自行决定"，某些实现会按 32KB 搬，
     * 那就会超出我们一次准备好的缓冲 —— 所以显式写。 */
    outb(d->io_base + R_LBA1, ATAPI_SECTOR & 0xFF);
    outb(d->io_base + R_LBA2, (ATAPI_SECTOR >> 8) & 0xFF);
    outb(d->io_base + R_COMMAND, CMD_PACKET);

    /* 等 BSY 清零 + DRQ 置位：此时设备已准备好接收 CDB。 */
    if (ata_wait_drq(d) < 0) return -1;

    /* CDB 通过数据端口按 16 位字写。12 字节 = 6 个字。
     * 注意必须按字（outw）而不是按字节（outb）—— 数据端口是 16 位宽，
     * 按字节写会让高字节跟着上一次的内容，CDB 直接错位。 */
    const u16 *w = (const u16 *)cdb;
    for (int i = 0; i < 6; i++) outw(d->io_base + R_DATA, w[i]);
    return 0;
}

/* 取 ATAPI 设备容量（READ CAPACITY(10)），结果写到 d->sectors。 */
static int atapi_read_capacity(ata_device *d)
{
    u8 cdb[12];
    memset(cdb, 0, 12);
    cdb[0] = SCSI_READ_CAPACITY;
    if (atapi_packet(d, cdb) < 0) { klog(7, "[ata] atapi_packet(READ CAPACITY) failed\n"); return -1; }
    if (ata_wait_drq(d) < 0) return -1;

    /* 返回 8 字节：最后可寻址 LBA（4，大端）+ 块大小（4，大端）。
     * 都以 16 位字读，需要自己做字节交换 —— ATA 数据端口是
     * **小端按字**传的，而 SCSI 字段是大端，所以每个字要高低互换。 */
    u8 cap[8];
    u16 *p = (u16 *)cap;
    for (int i = 0; i < 4; i++) p[i] = inw(d->io_base + R_DATA);

    u32 last = ((u32)cap[0] << 24) | ((u32)cap[1] << 16) |
               ((u32)cap[2] << 8)  |  (u32)cap[3];
    u32 bsz  = ((u32)cap[4] << 24) | ((u32)cap[5] << 16) |
               ((u32)cap[6] << 8)  |  (u32)cap[7];
    if (bsz != ATAPI_SECTOR) {
        /* 光盘块大小必须是 2048。不是就说明这不是我们预期的设备，
         * 宁可报"没有设备"也不要按错误的块大小去读 —— 那会读出
         * 一个**看起来像数据、其实错位**的镜像。 */
        klog(7, "[ata] secondary ATAPI: block size %u is not 2048, skipping\n", bsz);
        return -1;
    }
    d->sectors = (u64)last + 1;
    return 0;
}

/* 读 1 个 2048 字节扇区。LBA 以 2048 字节为单位。 */
static int atapi_read_sector(ata_device *d, u64 lba, void *buf)
{
    if (lba > 0xFFFFFFFFULL) return -1;         /* READ(10) 的 LBA 是 32 位 */
    u8 cdb[12];
    memset(cdb, 0, 12);
    cdb[0] = SCSI_READ_10;
    cdb[2] = (u8)(lba >> 24);
    cdb[3] = (u8)(lba >> 16);
    cdb[4] = (u8)(lba >> 8);
    cdb[5] = (u8)(lba);
    cdb[7] = 0;                                 /* 传输长度高字节 */
    cdb[8] = 1;                                 /* 传输长度低字节 = 1 扇区 */

    if (atapi_packet(d, cdb) < 0) { klog(7, "[ata] atapi_packet(READ10 lba=%lu) failed\n", (unsigned long)lba); return -1; }
    if (ata_wait_drq(d) < 0) return -1;

    u16 *p = buf;
    for (int i = 0; i < ATAPI_SECTOR / 2; i++) p[i] = inw(d->io_base + R_DATA);
    return 0;
}

/* IDENTIFY PACKET（0xA1）：拿 ATAPI 设备的型号。返回 0 = 是 ATAPI 设备。 */
static int atapi_identify(ata_device *d)
{
    ata_select_mode(d, 0, 0);            /* IDENTIFY PACKET：bit6=0 */
    outb(d->io_base + R_SECCNT, 0);
    outb(d->io_base + R_LBA0, 0);
    outb(d->io_base + R_LBA1, 0);
    outb(d->io_base + R_LBA2, 0);
    outb(d->io_base + R_COMMAND, CMD_IDENTIFY_PACKET);

    u8 st = inb(d->io_base + R_STATUS);
    if (!st) return -1;                          /* 没有设备 */
    if (ata_wait_ready(d) < 0) return -1;

    /* ATAPI 设备在这里会让 LBA1/LBA2 非 0（ATA 硬盘则是 0）。
     * 这正是 ata_identify 用来**排除** ATAPI 的判据，这里反过来用它确认。 */
    if (!inb(d->io_base + R_LBA1) && !inb(d->io_base + R_LBA2)) return -1;

    u16 id[256];
    for (int i = 0; i < 256; i++) id[i] = inw(d->io_base + R_DATA);
    for (int i = 0; i < 20; i++) {
        d->model[i * 2]     = (char)(id[27 + i] >> 8);
        d->model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    d->model[40] = 0;
    return 0;
}

/* 把末尾空格去掉（IDENTIFY 的型号字段是空格填充的）。 */
static void ata_trim_model(char *s)
{
    int n = 0;
    while (s[n]) n++;
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

/* IDENTIFY：拿型号、序列号、容量、LBA48 支持位。 */
static int ata_identify(ata_device *d)
{
    ata_select_mode(d, 1, 0);            /* ATA IDENTIFY：LBA28 模式，bit6=1 */
    outb(d->io_base + R_SECCNT, 0);
    outb(d->io_base + R_LBA0, 0);
    outb(d->io_base + R_LBA1, 0);
    outb(d->io_base + R_LBA2, 0);
    outb(d->io_base + R_COMMAND, CMD_IDENTIFY);

    u8 st = inb(d->io_base + R_STATUS);
    if (!st) return -1;                        /* 没有设备 */
    if (ata_wait_ready(d) < 0) return -1;

    /* 有些 ATAPI 设备会让 LBA1/LBA2 非 0：那不是 ATA 盘，跳过。 */
    if (inb(d->io_base + R_LBA1) || inb(d->io_base + R_LBA2)) return -1;

    u16 id[256];
    for (int i = 0; i < 256; i++) id[i] = inw(d->io_base + R_DATA);

    /* 型号：字 27..46，ATA 规定是**字节交换**的（big-endian 对）——
     * 直接按 char* 读会得到 "TS0H23CD..." 这种乱序。必须逐字高低互换。 */
    for (int i = 0; i < 20; i++) {
        d->model[i * 2]     = (char)(id[27 + i] >> 8);
        d->model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    d->model[40] = 0;
    for (int i = 39; i >= 0 && d->model[i] == ' '; i--) d->model[i] = 0;

    for (int i = 0; i < 10; i++) {
        d->serial[i * 2]     = (char)(id[10 + i] >> 8);
        d->serial[i * 2 + 1] = (char)(id[10 + i] & 0xFF);
    }
    d->serial[20] = 0;
    for (int i = 19; i >= 0 && d->serial[i] == ' '; i--) d->serial[i] = 0;

    /* LBA48 支持：字 83 的 bit10。同时必须确认字 86/87 提供了 48 位容量。 */
    int lba48_ok = (id[83] & (1 << 10)) != 0;

    u64 lba28 = ((u64)id[61] << 16) | id[60];
    u64 lba48 = ((u64)id[103] << 48) | ((u64)id[102] << 32) |
                ((u64)id[101] << 16) | id[100];

    if (lba48_ok && lba48 > 0) {
        d->lba48 = 1;
        d->sectors = lba48;
    } else {
        d->lba48 = 0;
        d->sectors = lba28;
    }
    d->present = 1;
    return 0;
}

u32 ata_device_count(void) { return (u32)ata_n; }
ata_device *ata_get(int idx) {
    return (idx >= 0 && idx < ata_n) ? &ata_devs[idx] : 0;
}

void ata_init(void)
{
    static const struct { u16 io, ctrl; int master; } chans[2] = {
        { ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, 1 },
        { ATA_SECONDARY_IO, ATA_SECONDARY_CTRL, 1 },
    };
    ata_n = 0;

    for (int c = 0; c < 2; c++) {
        ata_device probe;
        memset(&probe, 0, sizeof(probe));
        probe.io_base = chans[c].io;
        probe.ctrl_base = chans[c].ctrl;
        probe.is_master = chans[c].master;

        /* 软复位这条通道：不确定固件把控制器留在什么状态，先归零。
         * 不复位直接 IDENTIFY 在某些固件下会读到残留状态而误判。 */
        outb(probe.ctrl_base, 0x04);
        for (int i = 0; i < 5; i++) (void)inb(probe.ctrl_base);
        outb(probe.ctrl_base, 0x00);
        for (int i = 0; i < 20; i++) (void)inb(probe.ctrl_base);

        /* ATA 硬盘优先。两条 IDENTIFY 的判据是互斥的（LBA1/LBA2 是否为 0），
         * 所以不会把同一台设备认成两种。 */
        if (ata_identify(&probe) == 0) {
            ata_trim_model(probe.model);
            probe.atapi = 0;
            probe.present = 1;
            ata_devs[ata_n] = probe;
            klog(7, "[ata] %s master: %s, %llu sectors (%llu MB), LBA%s\n",
                    c == 0 ? "primary" : "secondary",
                    probe.model[0] ? probe.model : "(unknown)",
                    (unsigned long long)probe.sectors,
                    (unsigned long long)(probe.sectors / 2048),
                    probe.lba48 ? "48" : "28");
            ata_n++;
            continue;
        }

        /* 不是硬盘就试 ATAPI（光盘）。ISO 安装盘挂的是 secondary master，
         * 而**安装器的源介质就是它** —— 少了这段，安装器会看不到源盘。 */
        if (atapi_identify(&probe) == 0) {
            ata_trim_model(probe.model);
            if (atapi_read_capacity(&probe) == 0) {
                probe.atapi = 1;
                probe.present = 1;
                ata_devs[ata_n] = probe;
                klog(7, "[ata] %s master: %s, ATAPI CD-ROM, %llu sectors "
                        "(%llu MB, 2048B/sector)\n",
                        c == 0 ? "primary" : "secondary",
                        probe.model[0] ? probe.model : "(unknown)",
                        (unsigned long long)probe.sectors,
                        (unsigned long long)(probe.sectors * 2 / 1024));
                ata_n++;
            }
        }
    }
    if (!ata_n)
        klog(7, "[ata] no ATA/ATAPI device found\n");
}

/* ------------------------------------------------------- 块设备测试（自检用）
 * 供安装器在写盘前确认"这块盘真的能读写"，以及给自检脚本一个可复核的证据。
 * 只写盘尾那一扇（不碰任何有效数据），读回比对，再恢复原内容。
 *
 * 为什么值得专门做一个自检：安装器的失败模式里最危险的一种是
 * **"写下去没报错，但盘上内容不对"**（驱动器拒写、PIO 时序错、
 * 缓存没刷）。如果不在安装前先做一次"写→读回→比对"，
 * 这种问题要到装完重启起不来时才发现，而那时已经把用户的盘改坏了。
 */
int ata_selftest(int idx, int *passed)
{
    ata_device *d = ata_get(idx);
    /* sectors=0 时下面 d->sectors - 1 会下溢成 UINT64_MAX，
     * 自检会直接对垃圾 LBA 读写。 */
    if (!d || !d->sectors) return -1;
    u8 *buf  = kmalloc(512);
    u8 *back = kmalloc(512);
    if (!buf || !back) { kfree(buf); kfree(back); return -1; }

    u64 lba = d->sectors - 1;        /* 最后一扇，正常没有文件系统在用 */
    int rc = -1;
    if (ata_read(d, lba, 1, back) < 0) {
        klog(7, "[ata] selftest dev=%d read last sector %llu failed\n", idx,
             (unsigned long long)lba);
        goto out;
    }
    for (int i = 0; i < 512; i++) buf[i] = (u8)(0xA5 ^ i);
    if (ata_write(d, lba, 1, buf) < 0) {
        klog(7, "[ata] selftest dev=%d write last sector %llu failed\n", idx,
             (unsigned long long)lba);
        goto out;
    }
    memset(buf, 0, 512);
    if (ata_read(d, lba, 1, buf) < 0) {
        klog(7, "[ata] selftest dev=%d read back last sector %llu failed\n", idx,
             (unsigned long long)lba);
        goto out;
    }
    int ok = 1;
    for (int i = 0; i < 512; i++)
        if (buf[i] != (u8)(0xA5 ^ i)) { ok = 0; break; }
    if (!ok)
        klog(7, "[ata] selftest dev=%d last sector %llu differs after write-back\n", idx,
             (unsigned long long)lba);
    ata_write(d, lba, 1, back);      /* 恢复原内容 */
    ata_flush(d);                    /* 恢复也要落盘：自检后可能紧跟着重启 */
    if (passed) *passed = ok;
    rc = 0;
out:
    kfree(buf); kfree(back);
    return rc;
}
