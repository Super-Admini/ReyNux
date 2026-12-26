/*
 * ReyNux Kernel — ATA/ATAPI 块设备接口
 *
 * 为什么这个头文件直到现在才存在（以及它为什么必须存在）：
 *
 *   在此之前 ata_device 是 kernel/ata.c 的**私有结构体**，而 syscall.c 要在
 *   SYS_BLK_INFO、SYS_BLK_READ/WRITE 里访问它。当时的做法是在 syscall.c 里
 *   手抄一份"字段顺序一样"的局部结构体（struct ata_view）去做指针别名。
 *
 *   这个做法有一个必然爆发的隐患：**两边一旦漂移，编译器不会报任何错**，
 *   只会安静地按错误的偏移读字段。而这里真的发生了 —— 给 ata_device
 *   加一个 atapi 字段（插在 present 之后）之后，syscall.c 那份影子定义
 *   没有同步，于是：
 *       lba48  读到了 atapi
 *       sectors 读到了 io_base|ctrl_base 拼起来的垃圾
 *       model  读到了 is_master|serial
 *   表现是安装器打出的设备列表写着"0.0 MB 0 扇区"加一串乱码型号，
 *   而设备其实是好的。查这个 bug 得先怀疑 ATA 驱动、再怀疑分区表、
 *   最后才会想到"两份结构体没对齐"。
 *
 *   所以把结构体定义搬到头文件里，让内核各处共用**同一份**定义。
 *   代价是 ata_device 不再私有；换来的是"加字段就自动同步"。
 *   在"私有 vs 正确"之间，这里选正确。
 */
#ifndef REYNUX_ATA_H
#define REYNUX_ATA_H

#include "reynux/types.h"

typedef struct ata_device {
    int      present;
    int      atapi;            /* 1 = ATAPI（光盘，只读，2048B 扇区） */
    int      lba48;
    u64      sectors;          /* 总扇区数。ATAPI 下是 2048B 扇区数 */
    u16      io_base;
    u16      ctrl_base;
    int      is_master;
    char     model[41];
    char     serial[21];
} ata_device;

/* 设备数 / 按索引取设备（越界返回 0）。 */
u32         ata_device_count(void);
ata_device *ata_get(int idx);

void ata_init(void);

/* 按 512 字节扇区读写。ATAPI 设备只读（写返回 -1）。
 * count 上限由调用方保证（syscall 层限制在 1024 扇区）。 */
int ata_read(ata_device *d, u64 lba, u32 count, void *buf);
int ata_write(ata_device *d, u64 lba, u32 count, const void *buf);
/* 显式刷驱动器写缓存。ata_write 不再自动 flush —— 每个上层可变操作
 * （FS 的 write/create/unlink/...、安装器的裸盘写）结束前调一次。 */
int ata_flush(ata_device *d);

/* 写→读回→比对自检（只碰盘尾一扇，结束会恢复原内容）。 */
int ata_selftest(int idx, int *passed);

#endif /* REYNUX_ATA_H */
