#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""从 layout.py 生成 include/reynux/disk_layout.h。

为什么用生成而不是手写：
    布局数字如果手抄进 C，就会有**两份真值**。两份真值的结果必然是漂移，
    而漂移在磁盘结构上的表现是"装出来的盘看起来对、其实某处差一点"，
    要到装完重启起不来时才发现。生成保证 C 侧的数字在物理上就是从
    layout.py 取的同一批数字 —— 改一处，两边同时变。

用法（由 build_reyai.py 在编译内核前自动调用）：
    python tools/gen_disk_layout.py
"""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

import layout  # noqa: E402


def c_guid_bytes(text):
    """'xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx' → C 的 16 字节数组字面量。

    端序规则与 mkimage.guid_parse 完全一致（Data1/2/3 小端，Data4/5 原序）——
    这两处的规则如果不同，GPT 分区类型 GUID 就会被固件认成别的东西，
    典型症状是"ESP 明明在，固件却说没有 EFI 系统分区"。
    """
    h = text.replace("-", "")
    b = bytes.fromhex(h)
    raw = b[0:4][::-1] + b[4:6][::-1] + b[6:8][::-1] + b[8:10] + b[10:16]
    return "{" + ", ".join("0x%02x" % x for x in raw) + "}"


def main():
    out_path = os.path.join(ROOT, "include", "reynux", "disk_layout.h")
    L = layout

    text = """/* 自动生成 —— 请勿手工编辑。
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
#define DISK_SECTOR_SIZE      %(sector)d
#define DISK_SECTOR_SHIFT     %(sector_shift)d

/* ---- 固定载荷位置 ----
 * initrd 在 ESP 之后（INITRD_LBA = ESP_LBA + ESP_SECTORS = 81920）：
 * 位置仍是常量，但不再卡在老槽位 8192 —— initrd 长到 18MB 后老槽位
 * 既塞不下、又会骑到 ESP 头上（安装器 [4/7] 会把 initrd 尾部盖掉）。
 * 引导链按镜像头 0x14 字段取 initrd（stage2/uefi 都读头），所以换位置
 * 只需改这一处常量 + 头里写的值。 */
#define DISK_HDR_LBA          %(hdr_lba)d
#define DISK_STAGE2_LBA       %(stage2_lba)d
#define DISK_KERNEL_LBA       %(kernel_lba)d
#define DISK_INITRD_LBA       %(initrd_lba)d
#define DISK_ESP_LBA          %(esp_lba)d
#define DISK_ESP_SECTORS      %(esp_sectors)d

/* ---- 载荷容量上限（安装器的"装得下吗"前置检查用）----
 * initrd 没有静态上限 —— 它在 ESP 之后，容量受目标盘大小约束，
 * 安装器按读到的头动态检查（DISK_INITRD_LBA + 扇数 + 34 <= 盘容量）。 */
#define DISK_MAX_STAGE2       %(max_stage2)d
#define DISK_MAX_KERNEL       %(max_kernel)d

/* ---- 盘尺寸约束 ----
 * MIN 是硬约束不是建议：ESP 位置固定，备份 GPT 要贴盘尾，再小就会重叠。
 * 安装器必须在写任何东西之前先检查这个，而不是写完了才发现。
 * 没有上限 —— 所有结构都在盘首，盘多大都能装。 */
#define DISK_MIN_SECTORS      %(min_disk_sectors)d
#define DISK_DEFAULT_SECTORS  %(default_disk_sectors)d

/* ---- 源介质（ISO）上镜像头副本的光盘 LBA ----
 * 安装器按这个位置去源盘读镜像头。与 mkiso.py 共用 layout.py 里的
 * 同一个常量 —— 改动会同时生效，不会漂移。 */
#define DISK_SRC_HDR_CD_LBA   %(src_hdr_cd_lba)d
/* 源介质（ISO）上 MBR 引导代码副本的光盘 LBA。
 * ISO 上没有磁盘 MBR（LBA 0 是 ISO9660 系统区，全 0），安装器要写
 * 目标盘 LBA 0 就只能读这个位置。取不到会写出一块全 0 的引导扇区，
 * 而**安装日志上完全正常** —— 只有拔盘重启才发现 BIOS 跳过它。 */
#define DISK_SRC_MBR_CD_LBA   %(src_mbr_cd_lba)d
/* 源介质（ISO）上**磁盘版 stage2** 副本的光盘 LBA。
 * 安装器把这块内容放到目标盘的 DISK_STAGE2_LBA。
 * **不要用 biosboot.img 代替** —— 那是光盘版 stage2（ORG 0x7C00），
 * MBR 按 ORG 0x7E00 跳转，装到磁盘上会得到一块"装得完但起不来"的盘，
 * 且串口只吐出 25 字节乱码（见 layout.py 里 SRC_STAGE2_CD_LBA 的注释）。 */
#define DISK_SRC_STAGE2_CD_LBA %(src_stage2_cd_lba)d

/* ---- REYNUX 镜像头字段偏移 ---- */
#define REYNUX_HDR_MAGIC_OFF         %(hdr_magic_off)#x
#define REYNUX_HDR_VERSION_OFF       %(hdr_version_off)#x
#define REYNUX_HDR_KERNEL_LBA_OFF    %(hdr_kernel_lba_off)#x
#define REYNUX_HDR_KERNEL_SECT_OFF   %(hdr_kernel_sect_off)#x
#define REYNUX_HDR_INITRD_LBA_OFF    %(hdr_initrd_lba_off)#x
#define REYNUX_HDR_INITRD_SECT_OFF   %(hdr_initrd_sect_off)#x
#define REYNUX_HDR_ESP_LBA_OFF       %(hdr_esp_lba_off)#x
/* BIOS 引导映像（biosboot.img）里的 stage2 是**光盘版**（ORG 0x7C00）；
 * 下面这两个字段说的是**磁盘版** stage2（ORG 0x7E00），安装器用它写目标盘。
 * 两者内容不同、不可互换 —— 互换的后果是"装得完但起不来"。 */
#define REYNUX_HDR_STAGE2_LBA_OFF    %(hdr_stage2_lba_off)#x
#define REYNUX_HDR_STAGE2_SEC_OFF    %(hdr_stage2_sec_off)#x
/* MBR 引导代码在源介质上的光盘 LBA（0x38）。只有 ISO 源填非 0。
 * 安装器写目标盘 LBA 0 时必须用它 —— ISO 上没有磁盘 MBR，
 * 直接抄源 LBA 0 只会得到全 0（那是 ISO9660 系统区）。 */
#define REYNUX_HDR_MBR_LBA_OFF       %(hdr_mbr_lba_off)#x
#define REYNUX_HDR_ENTRY_OFF         %(hdr_entry_off)#x
#define REYNUX_HDR_LOAD_PHYS_OFF     %(hdr_load_phys_off)#x
#define REYNUX_HDR_SIZE              %(sector)d
#define REYNUX_KERNEL_ENTRY_VADDR    0x%(entry_vaddr)xULL
#define REYNUX_KERNEL_LOAD_PHYS      0x%(load_phys)xULL

/* 镜像头里的内核/initrd 字段是**512B 扇区号**（与 mkimage.py 一致）。 */
#define REYNUX_HDR_MAGIC_STR   "REYNUX"
/* 魔数是 6 个 ASCII 字符 + 2 个填充字节（mkimage.py 写的是 b"REYNUX\\0\\0"）。
 * **比较/拷贝一律用 LEN，不要用 8** —— 字面量总共只有 7 字节（含结尾 NUL），
 * 头 cmp/mov 第 8 字节是越界读，取到什么取决于链接器把哪个常量排在后面。
 * 实测症状：读回来的前 6 字节明明是 "REYNUX"，memcmp 却报不相等，
 * 于是安装器永远找不到源介质 —— 一个纯粹由常量长度写错引发的假故障。 */
#define REYNUX_HDR_MAGIC_LEN   6

/* ---- GPT 分区类型 GUID（GPT 存储用的混合端序字节）---- */
static const u8 DISK_GPT_TYPE_BIOSBOOT[16] = %(guid_biosboot)s;
static const u8 DISK_GPT_TYPE_ESP[16]      = %(guid_esp)s;
static const u8 DISK_GPT_TYPE_REYNUX[16]   = %(guid_reynux)s;

/* GPT 头/表的固定尺寸 */
#define DISK_GPT_ENTRY_SIZE    128
#define DISK_GPT_ENTRY_COUNT   128
#define DISK_GPT_TABLE_SECTORS (DISK_GPT_ENTRY_SIZE * DISK_GPT_ENTRY_COUNT / DISK_SECTOR_SIZE)
""" % dict(
        sector=L.SECTOR,
        sector_shift=L.SECTOR_SHIFT,
        hdr_lba=L.HDR_LBA,
        stage2_lba=L.STAGE2_LBA,
        kernel_lba=L.KERNEL_LBA,
        initrd_lba=L.INITRD_LBA,
        esp_lba=L.ESP_LBA,
        esp_sectors=L.ESP_SECTORS,
        max_stage2=L.MAX_STAGE2,
        max_kernel=L.MAX_KERNEL,
        min_disk_sectors=L.MIN_DISK_SECTORS,
        default_disk_sectors=L.DEFAULT_DISK_SECTORS,
        src_hdr_cd_lba=L.SRC_HDR_CD_LBA,
        hdr_magic_off=L.HDR_OFF_MAGIC,
        hdr_version_off=L.HDR_OFF_VERSION,
        hdr_kernel_lba_off=L.HDR_OFF_KERNEL_LBA,
        hdr_kernel_sect_off=L.HDR_OFF_KERNEL_SECT,
        hdr_initrd_lba_off=L.HDR_OFF_INITRD_LBA,
        hdr_initrd_sect_off=L.HDR_OFF_INITRD_SECT,
        hdr_esp_lba_off=L.HDR_OFF_ESP_LBA,
        hdr_stage2_lba_off=L.HDR_OFF_STAGE2_LBA,
        hdr_stage2_sec_off=L.HDR_OFF_STAGE2_SEC,
        hdr_mbr_lba_off=L.HDR_OFF_MBR_LBA,
        src_mbr_cd_lba=L.SRC_MBR_CD_LBA,
        src_stage2_cd_lba=L.SRC_STAGE2_CD_LBA,
        hdr_entry_off=L.HDR_OFF_ENTRY,
        hdr_load_phys_off=L.HDR_OFF_LOAD_PHYS,
        entry_vaddr=L.KERNEL_ENTRY_VADDR,
        load_phys=L.KERNEL_LOAD_PHYS,
        guid_biosboot=c_guid_bytes(L.GPT_PART_BIOSBOOT),
        guid_esp=c_guid_bytes(L.GPT_PART_ESP),
        guid_reynux=c_guid_bytes(L.GPT_PART_REYNUX),
    )

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    old = None
    if os.path.exists(out_path):
        with open(out_path, "r", encoding="utf-8") as f:
            old = f.read()
    if old == text:
        print("[layout] disk_layout.h 无变化")
        return 0
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("[layout] 生成 include/reynux/disk_layout.h")
    return 0


if __name__ == "__main__":
    sys.exit(main())
