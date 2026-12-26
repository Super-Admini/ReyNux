#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyNux Kernel — 磁盘镜像生成器（GPT + 双引导）

布局（512B 扇区）：
  LBA 0       : 保护性 MBR（含 BIOS 引导代码）
  LBA 1-33    : GPT 头 + 128 项分区表
  LBA 34-2047 : 保留
  LBA 2048    : ReyNux image header（1 扇）
  LBA 2049    : BIOS stage2（≤16KB）
  LBA 2128    : 内核 flat binary（≤2MB）
  LBA 8192    : initrd（≤2MB）
  LBA 16384   : ESP（FAT16，含 EFI/BOOT/BOOTX64.EFI）
"""
import os, struct, sys, zlib

# 布局常量的**唯一定义**在 layout.py —— 安装器（user/install/install.c）
# 用的是同一份数字（由 build_reyai.py 生成 include/reynux/disk_layout.h）。
# 这里 import 而不是重写一遍：两份实现必然会漂移，而漂移的表现是
# "安装器装出来的盘结构微妙地不对"，属于装完重启才发现的那种 bug。
from layout import (
    SECTOR, HDR_LBA, STAGE2_LBA, KERNEL_LBA, INITRD_LBA,
    ESP_LBA, ESP_SECTORS, DEFAULT_DISK_SECTORS,
    GPT_PART_BIOSBOOT, GPT_PART_ESP, GPT_PART_REYNUX, PART_NAMES,
)

DISK_SECTORS = DEFAULT_DISK_SECTORS  # 兼容旧名字；仅是默认值，不是上限

def guid_parse(s):
    """'xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx' → GPT 存储用的 16 字节混合端序。

    GUID 文本 → 字节的规则：Data1/Data2/Data3 各自**按小端**存放，
    Data4/Data5 保持原序。旧实现按 8/4/4/4/12 字节切分 raw（raw 只有 16 字节），
    后两段直接取到空，结果 16 字节全是错的 —— 固件按目录里的 ESP 类型 GUID
    找分区，GUID 错了就找不到 EFI 系统分区。
    """
    h = s.replace("-", "")
    if len(h) != 32:
        raise ValueError("bad GUID: %r" % s)
    b = bytes.fromhex(h)
    return (b[0:4][::-1]      # Data1  LE
            + b[4:6][::-1]    # Data2  LE
            + b[6:8][::-1]    # Data3  LE
            + b[8:10]         # Data4  原序
            + b[10:16])       # Data5  原序


# ---------------------------------------------------------------- 确定性随机源
# 为什么要替换掉 os.urandom：
#   安装器要做的核心动作是"把我验过的那份系统原样写到用户的盘上，然后校验"。
#   而 os.urandom 让**每次构建产出的字节都不同**（实测同一输入连跑三次
#   sha256 各不相同的 FAT 卷ID），于是"我验证过的镜像"和"用户装到盘上的
#   镜像"在字节层面就不是同一个东西 —— 既没法比对，也没法复现问题。
#
# 这里改用"命名空间 + 种子"派生：同一份输入内容永远得到同一串字节，
# 换一个 seed 就得到另一串（用于"想造两个不冲突的镜像"的场合）。
# 用的是 SHA-256 的前 n 字节 —— 不是加密用途，只需要稳定 + 分布均匀 +
# 不随 Python 版本变化（不能图省事用 hash()：它按进程随机加盐）。
def derive_bytes(namespace, length, seed=b""):
    """从 (namespace, seed) 稳定派生出 length 字节。"""
    import hashlib
    out = b""
    ctr = 0
    while len(out) < length:
        out += hashlib.sha256(
            b"reynux:" + namespace.encode("utf-8") + b":" +
            str(ctr).encode("ascii") + b":" + seed).digest()
        ctr += 1
    return out[:length]


def derive_u32(namespace, seed=b""):
    """稳定的 4 字节值，给 FAT 卷ID / 卷序列号用。"""
    return struct.unpack("<I", derive_bytes(namespace, 4, seed))[0]


def gpt_header(lba, backup_lba, first_usable, last_usable, parts_crc=0,
               parts_start=2, parts_n=128, parts_size=128, disk_guid=None):
    """构造 512 字节 GPT 头（按 UEFI 规范 92 字节 + 保留区，并算好 HeaderCRC32）。

    旧实现里 `0*b"\\0"*4` 求值为 b""（0 乘任何东西都是空），少了第 20 字节的
    Reserved 和末尾的 Reserved，导致 MyLBA 之后所有字段整体前移 4 字节，
    而且没有算 HeaderCRC32 —— 这是一个彻底无效的 GPT。
    """
    if disk_guid is None:
        disk_guid = derive_bytes("gpt-disk-guid", 16)
    if len(disk_guid) != 16:
        raise ValueError("disk_guid must be 16 bytes")

    hdr = (b"EFI PART"
           + struct.pack("<I", 0x00010000)      # Revision 1.0
           + struct.pack("<I", 92)              # HeaderSize
           + struct.pack("<I", 0)               # HeaderCRC32（占位，稍后回填）
           + struct.pack("<I", 0)               # Reserved
           + struct.pack("<Q", lba)             # MyLBA
           + struct.pack("<Q", backup_lba)      # AlternateLBA
           + struct.pack("<Q", first_usable)    # FirstUsableLBA
           + struct.pack("<Q", last_usable)     # LastUsableLBA
           + disk_guid
           + struct.pack("<Q", parts_start)     # PartitionEntryLBA
           + struct.pack("<I", parts_n)         # NumberOfPartitionEntries
           + struct.pack("<I", parts_size)      # SizeOfPartitionEntry
           + struct.pack("<I", parts_crc)       # PartitionEntryArrayCRC32
           + b"\0" * 420)                       # Reserved，补足到 512

    crc = zlib.crc32(hdr[:92]) & 0xFFFFFFFF
    return hdr[:16] + struct.pack("<I", crc) + hdr[20:]

def gpt_entry(start_lba, end_lba, attrs, type_guid, part_guid=None, name=""):
    """单个 GPT 分区项，**必须正好 128 字节**（UEFI 规范 5.3.3）。

    布局：TypeGUID(16) + UniqueGUID(16) + FirstLBA(8) + LastLBA(8)
          + Attributes(8) + PartitionName(72，36 个 UTF-16 字符)

    旧实现漏掉了末尾 72 字节的 PartitionName，每项只有 64 字节。表头里
    SizeOfPartitionEntry 声明的却是 128，于是 64 字节的项被按 128 字节步长
    读取：项 0 看着还像 BIOS boot（类型 GUID 在首 16 字节，恰好对），
    项 1 的类型 GUID 变成下一个分区（ESP），真正的数据分区直接消失。
    更坏的是 PartitionEntryArrayCRC32 是按同一份错字节算的，CRC 自洽，
    固件不会报 GPT 损坏 —— 只会安静地少认几个分区。所以这里显式断言长度。
    """
    if part_guid is None:
        part_guid = derive_bytes("gpt-part-guid:" + name, 16)
    if len(part_guid) != 16:
        raise ValueError("part_guid must be 16 bytes")
    nm = name.encode("utf-16-le")[:72].ljust(72, b"\0")
    ent = (guid_parse(type_guid) + part_guid
           + struct.pack("<Q", start_lba)
           + struct.pack("<Q", end_lba)
           + struct.pack("<Q", attrs)
           + nm)
    if len(ent) != 128:
        raise AssertionError("GPT entry must be 128 bytes, got %d" % len(ent))
    return ent

def _dirname(path):
    """路径的父目录（'' 表示根）。"""
    return path.rsplit("/", 1)[0] if "/" in path else ""


def _n83(name):
    """把名字转成 8.3 大写（"./".." 是特例：点号占满整个名字域）。"""
    if name in (".", ".."):
        return name.ljust(11)
    name = name.upper()
    if "." in name:
        base, _, ext = name.rpartition(".")
    else:
        base, ext = name, ""
    return base[:8].ljust(8) + ext[:3].ljust(3)


def fat16_image(files, size_sectors):
    """生成最小 FAT16 镜像。

    files = [(path, data)]，path 用 '/' 分隔，例如 "EFI/BOOT/BOOTX64.EFI"，
    中间目录会自动创建。UEFI 固件只认 \\EFI\\BOOT\\BOOTX64.EFI，
    所以这里必须真正建出目录树（旧版把 loader 平铺在根目录，固件找不到）。
    """
    bps = SECTOR
    spc = 4                       # 2KB 簇
    reserved = 1
    # FAT 规范允许 NumFATs = 1，EDK2 也只读第一份；但真实 U 盘/卷一律是 2 份，
    # 部分第三方 FAT 驱动（以及 fsck/挂载工具）会假设第二份存在。ESP 有 16MB，
    # 多一份 FAT 只多 16KB，换最大兼容性划算。
    num_fats = 2
    root_entries = 512
    total_sectors = size_sectors
    root_dir_sectors = (root_entries * 32) // bps

    # 自洽求 FAT 扇区数（数据区大小依赖 FAT 大小，迭代收敛）
    fat_sectors = 1
    for _ in range(16):
        data_sectors = total_sectors - reserved - num_fats * fat_sectors - root_dir_sectors
        clusters = data_sectors // spc
        need = (clusters * 2 + bps - 1) // bps
        if need == fat_sectors:
            break
        fat_sectors = need
    if clusters < 4085:
        raise ValueError("FAT16 需要 >=4085 簇，当前 %d（ESP 太小）" % clusters)

    img = bytearray(total_sectors * bps)

    # ---- BPB ----
    bpb = bytearray(512)
    bpb[0:3] = b"\xEB\x3C\x90"
    bpb[3:11] = b"MSDOS5.0"
    bpb[11:13] = struct.pack("<H", bps)
    bpb[13] = spc
    bpb[14:16] = struct.pack("<H", reserved)
    bpb[16] = num_fats
    bpb[17:19] = struct.pack("<H", root_entries)
    bpb[19:21] = struct.pack("<H", 0 if total_sectors >= 65536 else total_sectors)
    bpb[21:23] = struct.pack("<H", 0xF8)          # media
    bpb[22:24] = struct.pack("<H", fat_sectors)
    bpb[24:26] = struct.pack("<H", 63)            # spt
    bpb[26:28] = struct.pack("<H", 255)           # heads
    bpb[28:32] = struct.pack("<I", 0)             # hidden
    bpb[32:36] = struct.pack("<I", total_sectors if total_sectors >= 65536 else 0)
    bpb[36] = 0x80                                # drive
    bpb[37] = 0
    bpb[38] = 0x29                                # ext boot sig
    bpb[39:43] = struct.pack("<I", derive_u32("fat16-volid"))   # 卷ID（确定性）
    # 卷标是**恰好 11 字节**的定宽字段。
    #
    # 这里踩过一次：把 "REY ESP    "（11B）改名成 "REYNUX ESP    "（14B）时，
    # 字节切片赋值在长度不等时会**静默扩容 bytearray** —— 整个 FAT 镜像因此
    # 长了 3 字节（9961475 vs 9961472），而 BPB 里没有任何字段提示这件事。
    # 是 mkiso.py 的 "EFI FAT 卷大小异常" 断言把它拦下来的。
    # 所以这里断言长度：定宽字段的写入不允许"顺手变宽"。
    _label = b"REYNUX ESP "
    assert len(_label) == 11, "FAT 卷标必须是 11 字节，当前 %d" % len(_label)
    bpb[43:54] = _label
    bpb[54:62] = b"FAT16   "
    bpb[510:512] = b"\x55\xAA"
    img[0:512] = bpb

    fat_off = reserved * bps
    root_off = fat_off + num_fats * fat_sectors * bps
    data_off = root_off + root_dir_sectors * bps

    # FAT[0]/FAT[1] 保留项
    img[fat_off + 0:fat_off + 2] = b"\xF8\xFF"
    img[fat_off + 2:fat_off + 4] = b"\xFF\xFF"

    _next = [2]   # 下一个空闲簇

    def alloc_chain(nbytes):
        n = max(1, (nbytes + spc * bps - 1) // (spc * bps))
        first = _next[0]
        _next[0] += n
        if _next[0] > clusters - 2 + 2:
            raise ValueError("ESP 空间不足")
        for i in range(n):
            c = first + i
            nxt = c + 1 if i < n - 1 else 0xFFFF
            img[fat_off + c * 2] = nxt & 0xFF
            img[fat_off + c * 2 + 1] = (nxt >> 8) & 0xFF
        return first

    def write_data(first, data):
        cstart = data_off + (first - 2) * spc * bps
        img[cstart:cstart + len(data)] = data

    def drec(name, attr, first, size=0):
        de = bytearray(32)
        de[0:11] = _n83(name).encode("ascii")
        de[11] = attr
        # ctime/cdate 与 wtime/wdate 留 0（固件不校验）
        de[26:28] = struct.pack("<H", first & 0xFFFF)   # 首簇低 16 位
        de[20:22] = struct.pack("<H", (first >> 16) & 0xFFFF)  # 首簇高 16 位（FAT32 用）
        de[28:32] = struct.pack("<I", size)             # 文件大小（4 字节，偏移 28！）
        return de

    # ---- 收集目录树 ----
    norm = [(p.replace("\\", "/").strip("/"), d) for p, d in files]
    dirs = set()
    for path, _ in norm:
        parts = path.split("/")
        for i in range(1, len(parts)):
            dirs.add("/".join(parts[:i]))

    dcluster = {"": 0}          # 根目录用固定区，簇号记 0
    for d in sorted(dirs):      # 字典序保证父目录先于子目录
        dcluster[d] = alloc_chain(spc * bps)

    # ---- 先分配所有文件的数据簇（保证目录簇与数据簇不冲突）----
    file_clusters = {}
    for path, data in norm:
        first = alloc_chain(len(data))
        write_data(first, data)
        file_clusters[path] = first

    # ---- 填充各目录内容 ----
    def fill_dir(d):
        ents = []
        if d:
            # "." 与 ".."
            ents.append(drec(".", 0x10, dcluster[d]))
            ents.append(drec("..", 0x10, dcluster[_dirname(d)]))
        for sub in sorted(x for x in dirs if _dirname(x) == d):
            ents.append(drec(sub.split("/")[-1], 0x10, dcluster[sub]))
        for path, data in norm:
            if _dirname(path) != d:
                continue
            ents.append(drec(path.split("/")[-1], 0x20,
                             file_clusters[path], len(data)))
        raw = b"".join(ents)
        if d == "":
            img[root_off:root_off + len(raw)] = raw
        else:
            write_data(dcluster[d], raw)

    for d in [""] + sorted(dirs):
        fill_dir(d)

    # ---- FAT 镜像：把 FAT1 整体复制到其余副本 ----
    # 上面的簇链只写在第一份 FAT 上；num_fats > 1 时必须逐字节同步，
    # 否则读第二份的驱动会看到全 0 的簇链（文件全部变 0 字节）。
    if num_fats > 1:
        fat1 = bytes(img[fat_off:fat_off + fat_sectors * bps])
        for k in range(1, num_fats):
            o = fat_off + k * fat_sectors * bps
            img[o:o + fat_sectors * bps] = fat1

    return bytes(img)

def build_disk(mbr, stage2, uefi, kernel, initrd, out):
    img = bytearray(DISK_SECTORS * SECTOR)
    # MBR (LBA0) — 已含 GPT 保护分区表，直接写入
    img[0:len(mbr)] = mbr
    # 保护性 MBR 的 SizeInLBA 按 UEFI 规范 5.2.3 修正为「整盘块数 - 1」。
    # asm 里写死的 0xFFFFFFFF 只对 >= 2^32 块的盘成立；64MB 的盘若照抄，
    # gdisk/部分固件会判定几何不一致并警告。asm 读不到盘容量，只能这里改。
    struct.pack_into("<I", img, 446 + 12, min(DISK_SECTORS - 1, 0xFFFFFFFF))

    # GPT 头 (LBA1) + 分区表 (LBA2..33)
    kernel_sectors = (len(kernel) + SECTOR - 1)//SECTOR
    initrd_sectors = (len(initrd) + SECTOR - 1)//SECTOR
    # bytearray 切片赋值会静默把镜像撑大，GPT 头却仍按 DISK_SECTORS 写；
    # 超限时必须在这里拒绝，而不是产出一张尺寸自相矛盾的盘。
    if KERNEL_LBA + kernel_sectors > ESP_LBA:
        raise ValueError("kernel 超出保留区：%d 扇 > %d 扇"
                         % (kernel_sectors, ESP_LBA - KERNEL_LBA))
    if INITRD_LBA + initrd_sectors - 1 > DISK_SECTORS - 34:
        raise ValueError("initrd 超出盘容量：末扇 %d > 最后可用扇 %d"
                         % (INITRD_LBA + initrd_sectors - 1, DISK_SECTORS - 34))
    parts = [
        # (start, end, type_guid)
        (34, 2047, GPT_PART_BIOSBOOT),   # BIOS boot
        (HDR_LBA, ESP_LBA - 1, GPT_PART_REYNUX),   # ReyNux：头+stage2+内核
        (ESP_LBA, ESP_LBA+ESP_SECTORS-1, GPT_PART_ESP),
        (INITRD_LBA, INITRD_LBA + initrd_sectors - 1,
         GPT_PART_REYNUX),               # initrd（ESP 之后，与 install.c 同构）
    ]
    entries = b""
    for s, e, t in parts:
        entries += gpt_entry(s, e, 0, t, name=PART_NAMES.get(t, ""))
    if len(entries) != len(parts) * 128:
        raise AssertionError("分区表长度不对：%d != %d"
                             % (len(entries), len(parts) * 128))
    entries = entries.ljust(128*128, b"\0")  # 128 项 * 128 字节

    # 备份 GPT 占最后 33 个扇区（1 头 + 32 表），可用区间到此为止
    last_usable = DISK_SECTORS - 34
    parts_crc = zlib.crc32(entries) & 0xFFFFFFFF
    disk_guid = derive_bytes("gpt-disk-guid", 16)

    primary_hdr = gpt_header(1, DISK_SECTORS-1, 34, last_usable,
                             parts_crc, parts_start=2, disk_guid=disk_guid)
    img[SECTOR:2*SECTOR] = primary_hdr
    img[2*SECTOR:2*SECTOR+len(entries)] = entries

    # 备份分区表 + 备份头（同一份 GUID 与 CRC）
    bak_tbl_lba = DISK_SECTORS - 33
    bak_hdr = gpt_header(DISK_SECTORS-1, 1, 34, last_usable,
                         parts_crc, parts_start=bak_tbl_lba, disk_guid=disk_guid)
    img[bak_tbl_lba*SECTOR:(bak_tbl_lba+32)*SECTOR] = entries
    img[(DISK_SECTORS-1)*SECTOR:DISK_SECTORS*SECTOR] = bak_hdr

    # ReyNux image header (LBA 2048)
    hdr = bytearray(512)
    hdr[0:8] = b"REYNUX\0\0"
    struct.pack_into("<I", hdr, 8, 1)                    # version
    struct.pack_into("<I", hdr, 0x0C, KERNEL_LBA)
    struct.pack_into("<I", hdr, 0x10, kernel_sectors)
    struct.pack_into("<I", hdr, 0x14, INITRD_LBA)
    struct.pack_into("<I", hdr, 0x18, initrd_sectors)
    struct.pack_into("<Q", hdr, 0x20, 0xFFFFFFFF80100000)  # entry
    struct.pack_into("<Q", hdr, 0x28, 0x100000)            # load_phys
    struct.pack_into("<I", hdr, 0x30, 0)
    struct.pack_into("<I", hdr, 0x34, 0)
    img[HDR_LBA*SECTOR:HDR_LBA*SECTOR+512] = hdr

    # stage2 (LBA 2049)
    img[STAGE2_LBA*SECTOR:STAGE2_LBA*SECTOR+len(stage2)] = stage2

    # kernel (LBA 2128) — 按 header 的 kernel_sectors 对齐
    kpad = kernel.ljust(kernel_sectors*SECTOR, b"\0")
    img[KERNEL_LBA*SECTOR:KERNEL_LBA*SECTOR+len(kpad)] = kpad

    # initrd (LBA 8192)
    ipad = initrd.ljust(initrd_sectors*SECTOR, b"\0")
    img[INITRD_LBA*SECTOR:INITRD_LBA*SECTOR+len(ipad)] = ipad

    # ESP FAT16 (LBA 16384) — 必须放在 EFI/BOOT/BOOTX64.EFI，否则固件定位不到
    fat = fat16_image([("EFI/BOOT/BOOTX64.EFI", uefi)], ESP_SECTORS)
    img[ESP_LBA*SECTOR:ESP_LBA*SECTOR+len(fat)] = fat

    with open(out,"wb") as f: f.write(img)
    print(f"[mkimage] {out}: {len(img)} bytes")
    print(f"  kernel: {len(kernel)}B ({kernel_sectors} sectors)")
    print(f"  initrd: {len(initrd)}B ({initrd_sectors} sectors)")
    print(f"  uefi:   {len(uefi)}B")

if __name__ == "__main__":
    b = os.path.join(os.path.dirname(os.path.abspath(__file__)),"build")
    build_disk(
        mbr=open(os.path.join(b,"mbr.bin"),"rb").read(),
        stage2=open(os.path.join(b,"stage2.bin"),"rb").read(),
        uefi=open(os.path.join(b,"uefi.efi"),"rb").read(),
        kernel=open(os.path.join(b,"reynux.bin"),"rb").read(),
        initrd=open(os.path.join(b,"initrd.tar"),"rb").read(),
        out=os.path.join(b,"reynux.img"),
    )
