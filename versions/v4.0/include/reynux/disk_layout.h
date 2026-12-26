/* 自动生成 —— 请勿手工编辑。
 *
 * 来源：layout.py（磁盘布局的唯一定义）
 * 生成：tools/gen_disk_layout.py
 *
 * 磁盘结构（512B 扇区）：
 *     LBA 0       保护性 MBR（含 BIOS 引导代码）
 *     LBA 1-33    GPT 头 + 128 项分区表
 *     LBA 34-2047 保留
 *     LBA 2048    REYNUX 镜像头
 *     LBA 2049    BIOS stage2
 *     LBA 2128    内核
 *     LBA 16384   ESP（FAT16，32MB）
 *     LBA 81920   initrd（紧跟 ESP 之后，头驱动位置）
 *     最后 33 扇  备份 GPT 头 + 表
 */
#pragma once

#include "reynux/kernel.h"

/* ---- 扇区 ---- */
#define DISK_SECTOR_SIZE      512
#define DISK_SECTOR_SHIFT     9

/* ---- 固定载荷位置 ----
 * initrd 在 ESP 之后（INITRD_LBA = ESP_LBA + ESP_SECTORS = 81920）：
 * 位置仍是常量，但不再卡在老槽位 8192 —— initrd 长到 18MB 后老槽位
 * 既塞不下、又会骑到 ESP 头上（安装器 [4/7] 会把 initrd 尾部盖掉）。
 * 引导链按镜像头 0x14 字段取 initrd（stage2/uefi 都读头），所以换位置
 * 只需改这一处常量 + 头里写的值。 */
#define DISK_HDR_LBA          2048
#define DISK_STAGE2_LBA       2049
#define DISK_KERNEL_LBA       2128
#define DISK_INITRD_LBA       81920
#define DISK_ESP_LBA          16384
#define DISK_ESP_SECTORS      65536

/* ---- 载荷容量上限（安装器的"装得下吗"前置检查用）----
 * initrd 没有静态上限 —— 它在 ESP 之后，容量受目标盘大小约束，
 * 安装器按读到的头动态检查（DISK_INITRD_LBA + 扇数 + 34 <= 盘容量）。 */
#define DISK_MAX_STAGE2       40448
#define DISK_MAX_KERNEL       7299072

/* ---- 盘尺寸约束 ----
 * MIN 是硬约束不是建议：ESP 位置固定，备份 GPT 要贴盘尾，再小就会重叠。
 * 安装器必须在写任何东西之前先检查这个，而不是写完了才发现。
 * 没有上限 —— 所有结构都在盘首，盘多大都能装。 */
#define DISK_MIN_SECTORS      81954
#define DISK_DEFAULT_SECTORS  131072

/* ---- 源介质（ISO）上镜像头副本的光盘 LBA ----
 * 安装器按这个位置去源盘读镜像头。与 mkiso.py 共用 layout.py 里的
 * 同一个常量 —— 改动会同时生效，不会漂移。 */
#define DISK_SRC_HDR_CD_LBA   42
/* 源介质（ISO）上 MBR 引导代码副本的光盘 LBA。
 * ISO 上没有磁盘 MBR（LBA 0 是 ISO9660 系统区，全 0），安装器要写
 * 目标盘 LBA 0 就只能读这个位置。取不到会写出一块全 0 的引导扇区，
 * 而**安装日志上完全正常** —— 只有拔盘重启才发现 BIOS 跳过它。 */
#define DISK_SRC_MBR_CD_LBA   43
/* 源介质（ISO）上**磁盘版 stage2** 副本的光盘 LBA。
 * 安装器把这块内容放到目标盘的 DISK_STAGE2_LBA。
 * **不要用 biosboot.img 代替** —— 那是光盘版 stage2（ORG 0x7C00），
 * MBR 按 ORG 0x7E00 跳转，装到磁盘上会得到一块"装得完但起不来"的盘，
 * 且串口只吐出 25 字节乱码（见 layout.py 里 SRC_STAGE2_CD_LBA 的注释）。 */
#define DISK_SRC_STAGE2_CD_LBA 44

/* ---- REYNUX 镜像头字段偏移 ---- */
#define REYNUX_HDR_MAGIC_OFF         0x0
#define REYNUX_HDR_VERSION_OFF       0x8
#define REYNUX_HDR_KERNEL_LBA_OFF    0xc
#define REYNUX_HDR_KERNEL_SECT_OFF   0x10
#define REYNUX_HDR_INITRD_LBA_OFF    0x14
#define REYNUX_HDR_INITRD_SECT_OFF   0x18
#define REYNUX_HDR_ESP_LBA_OFF       0x1c
/* BIOS 引导映像（biosboot.img）里的 stage2 是**光盘版**（ORG 0x7C00）；
 * 下面这两个字段说的是**磁盘版** stage2（ORG 0x7E00），安装器用它写目标盘。
 * 两者内容不同、不可互换 —— 互换的后果是"装得完但起不来"。 */
#define REYNUX_HDR_STAGE2_LBA_OFF    0x30
#define REYNUX_HDR_STAGE2_SEC_OFF    0x34
/* MBR 引导代码在源介质上的光盘 LBA（0x38）。只有 ISO 源填非 0。
 * 安装器写目标盘 LBA 0 时必须用它 —— ISO 上没有磁盘 MBR，
 * 直接抄源 LBA 0 只会得到全 0（那是 ISO9660 系统区）。 */
#define REYNUX_HDR_MBR_LBA_OFF       0x38
#define REYNUX_HDR_ENTRY_OFF         0x20
#define REYNUX_HDR_LOAD_PHYS_OFF     0x28
#define REYNUX_HDR_SIZE              512
#define REYNUX_KERNEL_ENTRY_VADDR    0xffffffff80100000ULL
#define REYNUX_KERNEL_LOAD_PHYS      0x100000ULL

/* 镜像头里的内核/initrd 字段是**512B 扇区号**（与 mkimage.py 一致）。 */
#define REYNUX_HDR_MAGIC_STR   "REYNUX"
/* 魔数是 6 个 ASCII 字符 + 2 个填充字节（mkimage.py 写的是 b"REYNUX\0\0"）。
 * **比较/拷贝一律用 LEN，不要用 8** —— 字面量总共只有 7 字节（含结尾 NUL），
 * 头 cmp/mov 第 8 字节是越界读，取到什么取决于链接器把哪个常量排在后面。
 * 实测症状：读回来的前 6 字节明明是 "REYNUX"，memcmp 却报不相等，
 * 于是安装器永远找不到源介质 —— 一个纯粹由常量长度写错引发的假故障。 */
#define REYNUX_HDR_MAGIC_LEN   6

/* ---- GPT 分区类型 GUID（GPT 存储用的混合端序字节）---- */
static const u8 DISK_GPT_TYPE_BIOSBOOT[16] = {0x48, 0x61, 0x68, 0x21, 0x49, 0x64, 0x6f, 0x6e, 0x74, 0x4e, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49};
static const u8 DISK_GPT_TYPE_ESP[16]      = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
static const u8 DISK_GPT_TYPE_REYNUX[16]   = {0x7e, 0x8c, 0x3a, 0x9e, 0x4f, 0x1d, 0x52, 0x4a, 0xb2, 0x8c, 0x7c, 0x0f, 0x6e, 0x2a, 0x9b, 0x13};

/* GPT 头/表的固定尺寸 */
#define DISK_GPT_ENTRY_SIZE    128
#define DISK_GPT_ENTRY_COUNT   128
#define DISK_GPT_TABLE_SECTORS (DISK_GPT_ENTRY_SIZE * DISK_GPT_ENTRY_COUNT / DISK_SECTOR_SIZE)
