#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ReyNux Kernel — 从内核产物生成可引导 ISO（BIOS + UEFI 双路径）。

为什么 ISO 不能直接复用磁盘镜像的那套布局：
  * 磁盘镜像靠"整盘第 1MB 处放 REYNUX 头"，BIOS 侧用 ATA PIO 读 LBA2048。
    CD 上既没有 ATA 设备，也没有"整盘第 1MB"这种可控位置（ISO9660 的
    元数据与文件排布由 mkisofs 决定，文件数据从第 24 扇区左右就开始铺）。
  * El Torito 无仿真模式的 INT 13h 语义（扇区大小、是否覆盖整片光盘）
    各家 BIOS 实现不一致，属于能跑但说不清的依赖。

所以两条路径各自换一个"把内核送进内存"的通道：

  BIOS —— boot image 里**内嵌**内核，El Torito 一次性整块载到 0x7C00：
      [0x0000, 0x2000)  stage2_iso.bin（-dREYNUX_ISO=1 汇编，ORG 0x7C00）
      [0x2000, 0x2200)  reynux_img_hdr（512B；此变体下 LBA 字段 = 相对本映像的扇区号）
      [0x2200, ...)     kernel
      [...]             initrd
      总长 ~287KB，远小于 El Torito 的 640KB 载入窗口，引导器全程零磁盘 I/O。

  UEFI —— efiboot.img 是个 FAT16 卷（固件从中读 \\EFI\\BOOT\\BOOTX64.EFI），
      在其后 8MB 处紧跟一份标准的 REYNUX payload。UEFI 引导器改成了
      "逐设备逐候选偏移读 512B 校验 REYNUX 魔数"（见 boot/uefi.asm），
      所以同一份 BOOTX64.EFI 在 GPT 磁盘（偏移 1MB）和 ISO（偏移 8MB）上
      都能自己找到内核，不需要任何编译期开关。

最后交给 mkisofs 打包成标准 ISO9660 + El Torito（两个启动目录项：
BIOS 一条、EFI 一条），挂载后也能直接看到文件。
"""
import os
import shutil
import struct
import subprocess
import sys

# layout.py 是磁盘/光盘布局的**唯一真值**。SRC_HDR_CD_LBA 由构建期（这里）
# 与运行期（安装器，经生成的 disk_layout.h）共用 —— 绝不在这里另写一个数字，
# 那正是"两份实现必然漂移"的老路。
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from layout import SRC_HDR_CD_LBA, SRC_MBR_CD_LBA, SRC_STAGE2_CD_LBA

ROOT = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(ROOT, "build")

sys.path.insert(0, ROOT)
import toolchain as _tc                                   # noqa: E402

# mkisofs 同样不写死：REYNUX_MKISOFS > PATH/常见安装路径 > genisoimage。
MKISOFS = _tc.mkisofs()
# mkisofs 是 Cygwin 构建，argv 按字节走；本工程路径含中文（<含中文的项目路径>），
# 会被它按本地代码页误读。所有输入/输出都改在纯 ASCII 目录里中转。
# 为什么默认放在 D 盘根而不是系统临时目录：ISO 载荷是几百 MB 级，且
# mkisofs 的 Cytwin 构建对超长/含空格路径也有意见。可用 REYNUX_ISODIR 覆盖。
STAGE = os.environ.get("REYNUX_ISODIR") or os.path.join(
    (os.environ.get("SystemDrive") or "C:") + os.sep, "reynuxiso")

SECTOR = 512
BIOS_HDR_OFF = 0x2000          # boot image 内镜像头偏移（= 0x7C00 + 0x2000 in RAM）

# ISO 树里载荷的文件名。必须遵守 ISO9660 Level 1 的 8.3 大写规则 ——
# 用别的名字 mkisofs 会改名（加 ";1"、截断或转成 Joliet 变体），
# 于是 _find_file_lba 按名字查不到，回填就会失败。
KERNEL_FILE = "REYNUX.BIN"
INITRD_FILE = "INITRD.TAR"

# FAT16 要求 >= 4085 簇；fat16_image() 用 2KB 簇，8MB 卷只有 4079 簇（差一点）。
#
# 9.5MB 曾经够用（那时 initrd 只有几十 KB），但 ReyaiOS 的 initrd 有 3MB 多，
# 于是 payload 从 0x900000 一路越过卷尾 —— 断言报的是"payload 与已分配簇重叠"，
# 真实原因是**卷装不下**（越界读 FAT 表读到了垃圾，看起来像"簇已被占用"）。
# 16MB 给 payload 留出 7MB 余量；仍是 2KB 簇 / 8167 簇，稳稳落在 FAT16 区间内。
EFI_FAT_SECTORS = 65535        # 32MB−512B —— 批3 后 initrd 16.9MB：9MB 偏移 +
                               # 17.4MB payload ≈ 26.4MB，16MB 装不下了。
                               # 批9：必须是 512B 扇单位的 16 位上限 0xFFFF ——
                               # El Torito 目录项的扇区计数字段只有 16 位，
                               # 65536 扇的卷会被 mkisofs 截断成 0（16 位溢出），
                               # 固件按"无仿真加载 0 扇区"处理，UEFI 光盘引导
                               # 直接失效（verify.py 的 El Torito 项实锤）。
# payload 起点。为什么是 0x900000 而不是紧跟 FAT 数据区：
#   固件挂载 El Torito 映像时，暴露给你的块设备长度取决于它认哪个数字。
#   实测（VMware/EDK2 的 El Torito 实现）取的是 **FAT BPB 里的 TotalSectors**。
#   早先的写法是"FAT 卷 9MB + 之后追加 payload"，于是 BPB 写着 18432 扇区、
#   而文件有 18990 扇区 —— payload 正好落在设备末尾之外，UEFI 引导器
#   读 0x900000 直接失败，现象是"ReyNux: no block device"。
#   现在让 **FAT 卷覆盖整个映像**（TotalSectors = 文件大小），payload 写在
#   数据区里那一片**没有被任何目录项引用**的空闲簇上：文件系统侧看不见它，
#   但块设备能按绝对偏移读到，两边都满足。
EFI_PAYLOAD_OFF = 0x900000
ISO_LABEL = "REYNUX"

# ---------------------------------------------------------------- 可复现性
# mkisofs 会把**构建时刻**写进 ISO9660 的 PVD 与每个目录记录里
# （Volume Creation/Modification Date、各 record 的 7 字节日期）。
# 于是同一份输入隔一分钟再构建，ISO 的 sha256 就变了 —— 实测两次构建
# 得到 8a270d2d… 与 79b8c890…。而 disk img 是同一天两次完全一致的，
# 说明差异**只**来自 mkisofs 的时间戳，不是内容。
#
# 为什么要较真：安装器要"把我验过的那份介质原样写到用户盘上，并校验"。
# 只要介质字节会随构建时刻漂移，"校验"就退化成"看起来差不多"。
#
# 规范化成一个固定的过去时刻（不选 1970-01-01：某些工具把它当"未设置"，
# 显示成空白或报错；2000-01-01 是个安全的、所有工具都认的常量）。
ISO_EPOCH = "2000010100000000"

# 上面那个时刻的 7 字节二进制形式（年-1900, 月, 日, 时, 分, 秒, GMT 偏移）。
# ISO9660 目录记录与 Rock Ridge TF 条目都用这个编码。
RR_BIN_TS = bytes([100, 1, 1, 0, 0, 0, 0])


def normalize_iso_timestamps(data):
    """把所有 ISO9660 日期字段改写成同一个常量，让产出的字节只依赖内容。

    这个 mkisofs 构建**没有**任何 -creation-date/-modification-date 之类的
    选项（-help 里 grep 不到），所以只能在生成之后扫出来改。要改两处，
    漏一处就不生效（实测只改 PVD 时仍有 15 段差异）：

      1) PVD（第 16 扇区）偏移 813 起的 17 字节 ascii 日期 ——
         Creation / Modification / Expiration / Effective 四个字段连排，
         每 17 字节一个。只改前两个不够，后两个同样带时刻。
      2) 每个目录记录（Directory Record）偏移 18 的 **7 字节二进制日期**
         （年-1900, 月, 日, 时, 分, 秒, GMT 偏移，各 1 字节）。

    第 2 类没法靠"找固定偏移"处理，因为它散在整个目录树里。这里的办法是
    **按 ISO9660 的目录记录格式遍历**：从 PVD 的根目录记录出发，逐层解析
    每个目录的数据区，把每个记录的日期字段就地改写 —— 这也顺便保证了
    只改真正的日期字段，不会误伤碰巧长得像日期的文件内容。
    """
    b = bytearray(data)
    pvd = 16 * 2048
    if bytes(b[pvd:pvd + 6]) != b"\x01CD001":
        return bytes(b)          # 不是我们认识的 ISO，原样返回

    # 二进制日期：2000-01-01 00:00:00，GMT 偏移 0
    bin_ts = bytes([100, 1, 1, 0, 0, 0, 0])
    ts = ISO_EPOCH.encode("ascii") + b" "
    logical_block = 2048
    def norm_descriptor(off):
        """抹平一份卷描述符（PVD 或 SVD）里的**所有**日期。

        一份描述符里有两种日期，必须都处理 —— 这是踩过的坑：
          a) 描述符自身的 4 个 17 字节 ascii 时刻（偏移 813/830/847/864）。
          b) **内嵌的根目录记录**（偏移 156 起）自带一个 7 字节二进制日期
             （在 +18）和一个 17 字节 ascii 时刻（在 +813）。它不在任何
             目录数据区里，所以"遍历目录树"永远碰不到它。
        第一版只做了 (a)，结果 diff 顽固地停在扇区 18（= Joliet 的 SVD）
        偏移 824 —— 正是这份内嵌记录的位置。
        """
        for delta in (813, 830, 847, 864):
            o = off + delta
            if o + 17 > len(b):
                continue
            cur = bytes(b[o:o + 17])
            # 全 0 表示"未指定"，别去动（Expiration 常见如此）
            if cur.strip(b"0 ") == b"":
                continue
            b[o:o + 17] = ts
        rid = off + 156
        if rid + 34 <= len(b) and b[rid] >= 33:
            b[rid + 18:rid + 18 + 7] = bin_ts
            b[rid + 813:rid + 813 + 17] = ts

    descs = []          # (可读名字, 描述符偏移)
    for vd in range(16, 64):
        off = vd * logical_block
        if off + 7 > len(b):
            break
        if bytes(b[off + 1:off + 6]) != b"CD001":
            break                        # 卷描述符序列结束
        if b[off] == 255:                # Terminator
            break
        if b[off] not in (1, 2):
            continue
        norm_descriptor(off)
        descs.append((off, b[off]))

    def scrub_sua(rec_off, rec_len):
        """改写一条目录记录的 System Use Area 里的 Rock Ridge TF 时间戳。

        这是**第三套**日期，与 ISO9660 目录记录本身的 7 字节二进制日期、
        卷描述符的 17 字节 ascii 时刻都无关 —— 前两套都改干净之后，diff
        依然顽固地停在扇区 29 的 `\x167` vs `\x164`（相差一秒）上，就是它。

        结构（签名 "TF"，位于记录末尾的 SUA 区）：
            'T' 'F' len ver flags <按 flags 位依次排列，每项 7 字节>
        flags 的 bit0..bit6 = creation/modify/access/attributes/backup/
        expiration/effective 是否存在。按位逐项定位，长度对了才改。

        注意 -R 会写 TF，但不写 TF 也是合法的（没有 RR 的盘）；所以这里
        找不到签名就安静返回 —— 不是错误。
        """
        nlen = b[rec_off + 32]
        # 记录 = 33 字节定长头 + 名字（长度补齐到偶数）+ 1 字节 padding + SUA
        sua_off = rec_off + 33 + nlen
        if nlen % 2 == 0:
            sua_off += 1
        end = rec_off + rec_len
        p = sua_off
        while p + 4 <= end and p + 4 <= len(b):
            sig = bytes(b[p:p + 2])
            ln = b[p + 2]
            if ln < 4 or p + ln > end:
                break
            if sig == b"TF":
                flags = b[p + 4] if p + 4 < len(b) else 0
                q = p + 5
                for bit in range(7):
                    if not (flags & (1 << bit)):
                        continue
                    if q + 7 > p + ln or q + 7 > len(b):
                        break
                    b[q:q + 7] = RR_BIN_TS
                    q += 7
            p += ln

    def scrub_dir(extent_lba, size, sua):
        """改写一个目录数据区里所有目录记录的日期（二进制 + ascii + RR）。"""
        base = extent_lba * logical_block
        end = min(base + size, len(b))
        p = base
        while p + 33 <= end:
            reclen = b[p]
            if reclen < 33:
                # 记录长度 0：本逻辑块剩余部分是填充，跳到下一个块边界
                nxt = ((p // logical_block) + 1) * logical_block
                if nxt <= p:
                    break
                p = nxt
                continue
            if p + 26 <= len(b):
                b[p + 18:p + 18 + 7] = bin_ts
            if sua and p + reclen <= len(b):
                scrub_sua(p, reclen)
            p += reclen
        return

    seen = set()

    def walk(extent_lba, size, depth=0, sua=False):
        if depth > 12 or (extent_lba, size) in seen:
            return                       # ../ 会指回父目录，必须有环检测
        seen.add((extent_lba, size))
        base = extent_lba * logical_block
        end = min(base + size, len(b))
        subs = []
        p = base
        while p + 33 <= end:
            reclen = b[p]
            if reclen < 33:
                nxt = ((p // logical_block) + 1) * logical_block
                if nxt <= p:
                    break
                p = nxt
                continue
            nlen = b[p + 32]
            flags = b[p + 25]
            elba = int.from_bytes(b[p + 2:p + 6], "little")
            esz = int.from_bytes(b[p + 10:p + 14], "little")
            # 0x02 = 目录；跳过 "."(0x00) 与 ".."(0x01)
            if (flags & 0x02) and nlen and b[p + 33] not in (0x00, 0x01):
                subs.append((elba, esz))
            p += reclen
        scrub_dir(extent_lba, size, sua)
        for (elba, esz) in subs:
            walk(elba, esz, depth + 1, sua)

    # 两棵独立的树都要走：ISO9660 主卷与 Joliet(-J) 卷。
    #
    # **seen 必须在每棵树开始前清空**：mkisofs 常把两棵树的根目录数据
    # 放在同一个 LBA（实测主卷根与 Joliet 根都是扇区 29，但内容不同）。
    # 共享 seen 会让第二棵树在第一步就被判"已访问"直接返回，
    # 于是 Joliet 侧的目录记录仍然带着构建时刻 —— 这是最难查的一种残留，
    # 因为 ISO 主卷看着已经完全确定性了，只有 -J 那一层还在漂。
    for (off, kind) in descs:
        rlba = int.from_bytes(b[off + 156 + 2:off + 156 + 6], "little")
        rsz = int.from_bytes(b[off + 156 + 10:off + 156 + 14], "little")
        if not rlba or not rsz:
            continue
        seen.clear()
        walk(rlba, rsz, sua=True)

    scrub_application_use(b)

    return bytes(b)


def scrub_application_use(b):
    """抹平 mkisofs 写下的构建时刻（Application Use 区域）。

    mkisofs 会把**完整命令行 + 构建时刻**写进 ISO9660 的 Application Use
    区域（实测形如：
        MKI Tue Sep 22 18:06:52 2026
        mkisofs 2.01-bootcd.ru -quiet -o reynux.iso -V REYAIOS ...）
    命令行本身是有价值的信息（它记录了这份介质是怎么做出来的），
    所以只替换日期、保留命令 —— 那串命令还能用来复现构建。
    """
    import re
    pat = re.compile(rb"MKI [A-Z][a-z]{2} [A-Z][a-z]{2} [ \d]\d "
                     rb"\d\d:\d\d:\d\d \d{4}")
    repl = b"MKI Mon Jan  1 00:00:00 2000"
    hits = 0
    for m in pat.finditer(b):
        b[m.start():m.end()] = repl
        hits += 1
    if hits:
        print(f"[iso] Application Use 时刻规范化：{hits} 处")


def reynux_hdr(kernel_lba, kernel_sectors, initrd_lba, initrd_sectors,
               esp_lba=0, stage2_lba=0, stage2_sec=0, mbr_lba=0):
    """构造 reynux_img_hdr（512B）。字段含义与 mkimage.py 完全一致。

    esp_lba（0x1c，可选）：UEFI 引导映像（efiboot.img）在**源介质**上的
    光盘 LBA，单位 2048 字节。

    为什么需要它：安装器要把 UEFI 引导内容搬到目标盘的 ESP。磁盘源上
    ESP 在固定 LBA（DISK_ESP_LBA），照着搬即可；但 **ISO 源上没有 ESP**
    —— 那里是一个 efiboot.img 文件，位置由 mkisofs 决定，运行期无从得知。
    不记下来的话，从 ISO 装出来的盘**只能 BIOS 启动、不能 UEFI 启动**，
    而用户不会立刻发现（两个固件下都能到登录界面，只有换 UEFI 才暴露）。
    所以构建期顺手把位置写进头，安装器直接读。

    stage2_lba / stage2_sec（0x30 / 0x34，可选）：**磁盘版** stage2
    （ORG 0x7E00）在源介质上的光盘 LBA 与它的 512B 扇区数。

    为什么需要它们 —— 这是本项目最贵的一个 bug：
      stage2 有两个汇编变体，只差 ORG，但**绝对不能互换**：
        * 光盘版（ORG 0x7C00）：El Torito 把 boot image 载到 0x7C00；
        * 磁盘版（ORG 0x7E00）：MBR 在 0x7E00 处跳进来。
      安装器要把**磁盘版**放到目标盘的 DISK_STAGE2_LBA。它原来从 ISO 的
      `biosboot.img` 里取 stage2 —— 那是**光盘版**。结果磁盘上被放了一份
      ORG 0x7C00 的 stage2，所有绝对引用整体偏移 0x200。
      这个故障的表现极具迷惑性：**安装 7 步全过、逐块校验全 OK、回读校验
      也 OK**（因为目标盘确实"等于它复制的源"），但拔盘重启时 MBR 打完
      M/m/S 面包屑后，stage2 在错误基址上跑，镜像头魔数比对失败，吐出
      "bad image header" —— 而且连消息指针都偏了 0x200，串口里出来的是
      **代码字节的乱码**。整份串口输出只有 25 字节。
      所以构建期把 build/stage2.bin（磁盘版）单独放到 SRC_STAGE2_CD_LBA，
      位置写进头。biosboot.img 保持原样，只管"从光盘能启动"这一件事。

    mbr_lba（0x38，可选）：MBR 引导代码在源介质上的光盘 LBA。

    为什么需要它：安装器要写目标盘 LBA 0 的**可引导 MBR**。磁盘源上
    LBA 0 就是 MBR；但 **ISO 上没有磁盘 MBR** —— LBA 0 是 ISO9660
    系统区（全 0），而 El Torito 的 biosboot.img 是另一套东西（固件直接
    载入 0x7C00 执行，不解析分区表、也不从 2049 取 stage2）。
    曾经安装器直接从"源 LBA 0"抄，从 ISO 装出来的盘因此拿到一块
    **全 0 的引导扇区**。这个故障最阴的地方在于**安装日志完全正常**：
    7 个步骤全过、逐块校验全 OK、回读校验也 OK（因为目标盘确实
    "等于源"——源那边也是 0）。只有拔掉光盘重启才发现 BIOS 直接跳过它。
    所以构建期把 mbr.bin 放到 SRC_MBR_CD_LBA 并把位置写进头。
    """
    hdr = bytearray(512)
    hdr[0:8] = b"REYNUX\0\0"
    struct.pack_into("<I", hdr, 8, 1)                      # version
    struct.pack_into("<I", hdr, 0x0C, kernel_lba)
    struct.pack_into("<I", hdr, 0x10, kernel_sectors)
    struct.pack_into("<I", hdr, 0x14, initrd_lba)
    struct.pack_into("<I", hdr, 0x18, initrd_sectors)
    struct.pack_into("<I", hdr, 0x1C, esp_lba)             # efiboot.img 的 CD LBA
    struct.pack_into("<Q", hdr, 0x20, 0xFFFFFFFF80100000)  # entry
    struct.pack_into("<Q", hdr, 0x28, 0x100000)            # load_phys
    struct.pack_into("<I", hdr, 0x30, stage2_lba)          # 磁盘版 stage2 的 CD LBA
    struct.pack_into("<I", hdr, 0x34, stage2_sec)           # 磁盘版 stage2 的扇区数
    struct.pack_into("<I", hdr, 0x38, mbr_lba)             # MBR 的 CD LBA
    return bytes(hdr)


def _sect(nbytes):
    return (nbytes + SECTOR - 1) // SECTOR


def build_biosboot(stage2_iso, kern_lba, ksec, init_lba, isec, out):
    """El Torito BIOS 引导映像：**只有 stage2 + 镜像头**（约 8.7KB）。

    内核与 initrd 不在这里 —— 它们在 ISO9660 数据区里，由 stage2 用
    INT 13h 扩展按绝对 LBA 读出来。这是本文件最重要的一处设计约束：

        El Torito 无仿真的载入窗口 = 0xA0000 - 0x7C00 = 609KB

    早先把内核(285KB)+initrd(3MB)内嵌进这个映像，总长 3.27MB，
    **超窗 5.4 倍**。超窗的后果不是报错而是静默失败：固件根本没把映像
    载进内存，于是 stage2 一条指令都没跑，屏幕停在 ROM 起始光标、
    串口零字节 —— 从现象上完全看不出是哪一步崩的。
    （实测：--iso --firmware bios 串口 0 字节，磁盘路径 3513 字节。）

    所以这里让 boot image 保持"只有引导代码 + 头"的小尺寸，
    载荷位置通过头里的 LBA 字段传达给 stage2。头里的
    kernel/initrd LBA 是**光盘绝对 LBA（2048B 单位）**，
    而 *_sectors 仍是 512B 单位（与磁盘变体、内核侧一致）。
    """
    img = bytearray()
    img += stage2_iso.ljust(BIOS_HDR_OFF, b"\0")
    img += reynux_hdr(kern_lba, ksec, init_lba, isec)
    with open(out, "wb") as f:
        f.write(img)
    print(f"[iso] biosboot.img: {len(img)}B "
          f"(仅 stage2+头; kernel@CD-LBA {kern_lba}, initrd@{init_lba})")
    return _sect(len(img))


def _align_up(v, a):
    return (v + a - 1) // a * a


def build_efiboot(uefi, kernel, initrd, out):
    """El Torito EFI 引导映像：FAT16 卷（内含 BOOTX64.EFI）+ 空闲簇里的 payload。

    卷覆盖整个映像（BPB TotalSectors == 文件扇区数），payload 写在未被任何
    目录项引用的空闲簇上 —— 这样"固件按 BPB 定设备长度"和"payload 能被按
    偏移读到"两件事同时成立。

    payload 内部按 **2048 对齐**排布：ISO 上固件暴露的设备块大小是 2048
    （实测对 512 字节读一律回 EFI_BAD_BUFFER_SIZE），而 REYNUX 头里的
    kernel/initrd 字段是 512B 扇区号，引导器会把它右移 2 位换算成设备 LBA
    —— 只有 2048 对齐时右移才是精确的，否则会把内核地址算到头的正上方。
    """
    from mkimage import fat16_image
    fat = fat16_image([("EFI/BOOT/BOOTX64.EFI", uefi)], EFI_FAT_SECTORS)
    if len(fat) != EFI_FAT_SECTORS * SECTOR:
        raise AssertionError("EFI FAT 卷大小异常")

    ks, is_ = _sect(len(kernel)), _sect(len(initrd))
    kern_off = EFI_PAYLOAD_OFF + 2048
    init_off = _align_up(kern_off + ks * SECTOR, 2048)
    kern_lba = kern_off // SECTOR          # 512B 基准的 LBA（头里存的就是它）
    init_lba = init_off // SECTOR
    hdr = reynux_hdr(kern_lba, ks, init_lba, is_)

    payload = bytearray(init_off + is_ * SECTOR - EFI_PAYLOAD_OFF)
    payload[0:SECTOR] = hdr
    o = kern_off - EFI_PAYLOAD_OFF
    payload[o:o + len(kernel)] = kernel
    o = init_off - EFI_PAYLOAD_OFF
    payload[o:o + len(initrd)] = initrd

    _assert_payload_in_free_space(fat, EFI_PAYLOAD_OFF, len(payload))

    if len(fat) < EFI_PAYLOAD_OFF + len(payload):
        raise ValueError("EFI FAT 卷装不下 payload（%d < %d）"
                         % (len(fat), EFI_PAYLOAD_OFF + len(payload)))
    img = bytearray(fat)
    img[EFI_PAYLOAD_OFF:EFI_PAYLOAD_OFF + len(payload)] = payload
    with open(out, "wb") as f:
        f.write(img)
    print(f"[iso] efiboot.img: {len(img)}B (payload@{EFI_PAYLOAD_OFF:#x}, "
          f"kernel@{kern_lba} (2048-aligned), initrd@{init_lba})")


def _assert_payload_in_free_space(fat_img, off, length):
    """确认 payload 覆盖的簇在 FAT 里全是"未分配"（值为 0）。

    这是本方案唯一的隐性契约：payload 藏在空闲簇里。真踩到已分配簇
    （比如以后往这个 FAT 卷里多塞了文件，簇往前长），文件系统会看到一个
    内容诡异的文件，而且现象极难查 —— 所以直接在这里硬失败。
    """
    bps = struct.unpack_from("<H", fat_img, 11)[0]
    spc = fat_img[13]
    reserved = struct.unpack_from("<H", fat_img, 14)[0]
    num_fats = fat_img[16]
    root_entries = struct.unpack_from("<H", fat_img, 17)[0]
    fat_sectors = struct.unpack_from("<H", fat_img, 22)[0]
    data_off = (reserved + num_fats * fat_sectors
                + (root_entries * 32) // bps) * bps
    clus_bytes = spc * bps
    fat_off = reserved * bps

    c0 = max(2, (off - data_off) // clus_bytes + 2)
    c1 = (off + length - data_off + clus_bytes - 1) // clus_bytes + 2
    bad = [c for c in range(c0, c1)
           if struct.unpack_from("<H", fat_img, fat_off + c * 2)[0] != 0]
    if bad:
        raise AssertionError(
            "payload 与已分配簇重叠：簇 %s（payload@%#x len=%d）"
            % (bad[:8], off, length))


# 这两个名字由调用方覆盖（build_reyai.py 会改成 ReyaiOS / 8.2）。
# 不写死成 ReyaiOS 是因为 build.py（纯内核构建）也走这条路径，
# 而它的产物确实不是 ReyaiOS —— ISO 里的 README 说不符会让用户困惑。
PRODUCT_NAME = "ReyNux"
PRODUCT_VERSION = ""

# 纯内核 ISO 与发行版 ISO 共用这套打包逻辑，差别只有两处：
#   · initrd 是不是空的（纯内核构建不带用户空间）
#   · ISO 内 README 里"串口带出什么"那句话
# 用模块级开关而不是函数参数：readme_text() 是在 stage_dir() 深处被调用的，
# 为一句文案把参数一路穿五层得不偿失。
KERNEL_ONLY = False


def readme_text():
    title = PRODUCT_NAME if not PRODUCT_VERSION else \
        f"{PRODUCT_NAME} {PRODUCT_VERSION}"
    if KERNEL_ONLY:
        body = ("This disc contains a kernel and nothing else.\n"
                "\n"
                "There is no initrd and no userland. The kernel initialises the\n"
                "machine, runs its self-check (including a network loopback test\n"
                "and, if a NIC and a DHCP server are present, DHCP + an ICMP\n"
                "round trip), prints the results and then parks the CPU.\n"
                "\n"
                "Serial console (115200 8N1) carries the kernel log -- that is\n"
                "where the self-check report appears. The VGA console shows the\n"
                "same text.")
        boot_tail = "   (the kernel is embedded in this boot image; no initrd)"
    else:
        body = ("Serial console (115200 8N1) carries the kernel log and the\n"
                "login prompt.")
        boot_tail = "   (self-contained: second-stage loader + kernel + initrd,\n" \
                    "    loaded at 0x7C00)"
    return f"""{title} - bootable ISO
{'=' * (len(title) + 16)}

This disc boots {PRODUCT_NAME} on both BIOS and UEFI machines.

  BIOS : El Torito no-emulation entry -> /biosboot.img
{boot_tail}
  UEFI : El Torito EFI entry -> /efiboot.img
         (FAT16 volume with \\EFI\\BOOT\\BOOTX64.EFI, kernel payload at 8MB offset)

{body}

This disc contains no source code: only the two boot images above.
"""


def stage_dir(bios_img, efi_img, kern_payload=None, initrd_payload=None):
    d = os.path.join(STAGE, "isodir")
    # 这个目录每次构建都必须"内容恰好等于下面这几个文件"。历史上这里是
    # 无条件 rmtree + 重建；改成先比对再决定，原因有两个：
    #   1) 宿主机上有"单轮批量删除"的安全阈值，repro.py 那种连跑两轮的
    #      流程会被半路拦死（SAFE_DELETE_BULK_CONFIRM_REQUIRED），看着像
    #      构建脚本崩了。正常路径下现在一次删除都不做。
    #   2) 无谓地删自己刚写的文件本来也没意义。
    # 但"恰好"这条仍要守住：os.listdir 会把多余文件一起固定 mtime，
    # 它们随后会被 mkisofs 收进 ISO —— 上一轮的残留文件会污染可复现性，
    # 所以只有内容确实是预期集合时才走覆盖路径。
    want = {"README.TXT", "biosboot.img", "efiboot.img"}
    if kern_payload is not None:
        want.add(KERNEL_FILE)
    if initrd_payload is not None:
        want.add(INITRD_FILE)
    if os.path.isdir(d) and set(os.listdir(d)) - want:
        shutil.rmtree(d)
    os.makedirs(d, exist_ok=True)
    shutil.copyfile(bios_img, os.path.join(d, "biosboot.img"))
    shutil.copyfile(efi_img, os.path.join(d, "efiboot.img"))
    with open(os.path.join(d, "README.TXT"), "w", encoding="ascii",
              newline="\r\n") as f:
        f.write(readme_text())
    # 内核与 initrd 作为**普通文件**放进 ISO 树：stage2 按绝对 LBA 读它们，
    # 而"它们落在哪个 LBA"由 mkisofs 决定（生成后回填进镜像头，见
    # patch_iso_payload_lbas）。同时它们也是用户挂载 ISO 时能直接看到、
    # 从而自己校验的实物。
    if kern_payload is not None:
        with open(os.path.join(d, KERNEL_FILE), "wb") as f:
            f.write(kern_payload)
    if initrd_payload is not None:
        with open(os.path.join(d, INITRD_FILE), "wb") as f:
            f.write(initrd_payload)
    # 目录记录的 7 字节日期取自文件的 mtime，所以要固定它。
    # 不固定的话：同一份输入，两个文件的相对新旧关系会随"本次构建耗时"变化，
    # 目录记录里的日期跟着变，ISO 字节又漂了 —— PVD 规范化只治了一半。
    fixed = 946684800          # 2000-01-01 00:00:00 UTC
    for fn in os.listdir(d):
        os.utime(os.path.join(d, fn), (fixed, fixed))
    os.utime(d, (fixed, fixed))
    return d


def build_iso(bios_img, efi_img, out, bios_sectors,
              kern_payload=None, initrd_payload=None, mbr=None, stage2=None):
    if not os.path.exists(MKISOFS):
        raise FileNotFoundError("找不到 mkisofs: %s" % MKISOFS)
    os.makedirs(STAGE, exist_ok=True)
    d = stage_dir(bios_img, efi_img, kern_payload, initrd_payload)
    iso_stage = os.path.join(STAGE, "reynux.iso")
    # 截断而不是删除：mkisofs 只是想拿一个"不是硬链接/不是旧数据"的输出位，
    # 而删除在宿主的批量删除保护下会被拦（同上）。截断成 0 字节同样满足它。
    if os.path.exists(iso_stage):
        open(iso_stage, "wb").close()
    cmd = [
        MKISOFS, "-quiet",
        "-o", "reynux.iso",
        "-V", ISO_LABEL,
        "-J", "-R",                       # Joliet + Rock Ridge，方便挂载查看
        "-b", "biosboot.img", "-c", "boot.cat",
        "-no-emul-boot", "-boot-load-size", str(bios_sectors),
        "-eltorito-alt-boot",
        # 注意用长选项：这个 mkisofs 构建里 `-e' 是**歧义**前缀（-exclude/-eff/...），
        # 写 -e 直接报 "option `-e' is ambiguous" 然后吞掉整条命令行。
        "-eltorito-boot", "efiboot.img", "-no-emul-boot",
        # 批9：load size 必须**显式**传。实测（本工程工具链）对 ≥32MB 的
        # no-emulation 映像，mkisofs 自算的扇数在 16 位字段里溢出成 0
        # （目录项写着"加载 0 扇区"，UEFI 固件无从引导）——即便映像已经
        # 缩到 65535 扇也不放过。BIOS 条目一直显式传（上面那行）所以没踩过；
        # EFI 条目同样按 512B 扇单位传整个映像的大小。
        "-boot-load-size", str(os.path.getsize(efi_img) // 512),
        "isodir",
    ]
    # cwd 固定在 ASCII 目录：mkisofs 按本地代码页解析 argv，
    # 直接把 <含中文的项目路径>\... 传进去会被读成乱码路径。
    r = subprocess.run(cmd, cwd=STAGE, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        raise RuntimeError("mkisofs 失败 (rc=%d)" % r.returncode)

    # ---- 回填内核/initrd 的真实光盘 LBA 到 biosboot.img 的镜像头 ----
    # 注意条件只要求有内核：**纯内核 ISO 也必须回填**，因为 stage2 要靠
    # 头里的 LBA 去找内核。原来这里写的是 `kernel and initrd`，于是纯内核
    # 镜像的头里 kernel_lba 停在第一趟的占位值 0 —— stage2 会去读 LBA 0
    # （ISO9660 系统区，全 0），魔数比对失败，报"bad image header"。
    if kern_payload is not None:
        with open(iso_stage, "rb") as f:
            iso = f.read()
        rk = _find_file_lba(iso, KERNEL_FILE)
        if not rk:
            raise RuntimeError("ISO 里找不到内核（%r）" % (rk,))
        ksec = _sect(len(kern_payload))
        init_lba, isec = 0, 0
        if initrd_payload is not None:
            ri = _find_file_lba(iso, INITRD_FILE)
            if not ri:
                raise RuntimeError("ISO 里有 initrd 载荷但找不到文件（%r）" % (ri,))
            init_lba, isec = ri[0], _sect(len(initrd_payload))
        patch_iso_payload_lbas(iso_stage,
                               open(bios_img, "rb").read(),
                               rk[0], ksec, init_lba, isec)
        print(f"[iso] 载荷 LBA 回填：kernel@CD-LBA {rk[0]}, "
              f"initrd@{init_lba}{'' if init_lba else ' (纯内核盘，无 initrd)'}")

    # 固定 LBA 上的镜像头副本 + MBR 副本。**必须在 mkisofs 之后**：
    # 先让 mkisofs 把引导目录(LBA 32)与 boot image(LBA 33+) 摆好，
    # 再往 42/43 写，免得覆盖它自己的布局。这两份都是给**安装器**用的 ——
    # 安装器在运行期不知道 biosboot.img 落在哪个 LBA，只能按约定位置找。
    if kern_payload is not None:
        lba = patch_iso_src_header(iso_stage, mbr=mbr, stage2=stage2)
        print(f"[iso] 源介质镜像头副本 @ CD-LBA {lba}（安装器按此定位源盘）")

    # 把 mkisofs 写进 PVD 的构建时刻抹平，让产出只依赖内容（见 ISO_EPOCH）。
    with open(iso_stage, "rb") as f:
        raw = f.read()
    norm = normalize_iso_timestamps(raw)
    with open(iso_stage, "wb") as f:
        f.write(norm)
    if norm != raw:
        diffs = sum(1 for i in range(min(len(norm), len(raw))) if norm[i] != raw[i])
        print(f"[iso] 时间戳规范化：改写 {diffs} 个字节（可复现构建）")
    shutil.copyfile(iso_stage, out)
    print(f"[iso] {out}: {os.path.getsize(out)} bytes")


def _find_file_lba(iso, name):
    """在 ISO9660 目录树里找出某个文件的起始 LBA（2048B 单位）。

    为什么需要它：stage2 要在**光盘绝对 LBA** 上读内核与 initrd，而
    "文件落在哪个 LBA"是 mkisofs 决定的 —— 我们无法在生成 ISO 之前知道。
    所以走两趟：先生成 ISO，再从这里查回真实 LBA，然后回填镜像头。

    走的是 ISO9660 的路径表（Path Table）而不是遍历目录记录 ——
    路径表按目录层级顺序排列，找起来直观且不依赖目录记录的顺序。

    返回 (lba, size) 或 None。
    """
    import struct as _s
    # 先定位 PVD（LBA 16 = 偏移 16*2048），从它拿根目录记录与路径表位置
    pvd = iso[16 * 2048:17 * 2048]
    if pvd[0:1] != b"\x01" or pvd[1:6] != b"CD001":
        return None
    root_rec = pvd[156:156 + 34]
    root_lba = _s.unpack_from("<I", root_rec, 2)[0]
    root_len = _s.unpack_from("<I", root_rec, 10)[0]

    # 逐层在目录记录里找。ISO9660 里文件名的形式是 'NAME.EXT;1'，
    # 下面比对前**统一剥掉 ';1' 版本后缀** —— 只在一处剥（这里），
    # 不要既剥又给 target 加，那样两边都不匹配（本函数第一版就是这么错的）。
    target = name.upper().rstrip(";1")

    def walk(lba, length, depth):
        if depth > 4:
            return None
        data = iso[lba * 2048: lba * 2048 + length]
        o = 0
        while o < len(data):
            rec_len = data[o]
            if rec_len == 0:
                # 记录不跨扇区：跳到下一个扇区边界
                o = ((o // 2048) + 1) * 2048
                continue
            rec = data[o:o + rec_len]
            nl = rec[32]
            raw = rec[33:33 + nl]
            o += rec_len
            if nl == 1 and raw in (b"\x00", b"\x01"):
                continue                     # '.' / '..'
            nm = raw.decode("ascii", "replace").rstrip(";1")
            flba = _s.unpack_from("<I", rec, 2)[0]
            flen = _s.unpack_from("<I", rec, 10)[0]
            flags = rec[25]
            if nm == target:
                return (flba, flen)
            if flags & 0x02:                 # 目录：进一层
                r = walk(flba, flen, depth + 1)
                if r:
                    return r
        return None

    return walk(root_lba, root_len, 0)


def patch_iso_payload_lbas(iso_path, stage2_iso, kern_lba, ksec,
                           init_lba, isec):
    """把内核/initrd 的真实光盘 LBA 回填进镜像头（biosboot.img 里那份 +
    固定 LBA SRC_HDR_CD_LBA 上的那份副本）。

    为什么是"回填"而不是"先生成头"：
        mkisofs 决定文件布局，而我们要在文件里写"我自己的位置" ——
        这是一个自指问题（头在文件里，文件要记录自己的位置）。
        唯一自洽的解法是先做出成品、再查真实位置、再改回去。
        因为改的是同一长度的字段（4 字节 LBA），ISO 结构尺寸完全不变，
        所以**不需要重新生成**，也就不会引起第二轮布局变化。
    """
    with open(iso_path, "rb") as f:
        iso = bytearray(f.read())

    # biosboot.img 自身的 LBA（要从 ISO 里找到它，再算出头字段的绝对偏移）
    r = _find_file_lba(iso, "BOOTBOOT.IMG")
    if r is None:
        r = _find_file_lba(iso, "BIOSBOOT.IMG")
    if r is None:
        raise RuntimeError("ISO 里找不到 biosboot.img")
    boot_lba = r[0]

    import struct as _s

    hdr_off = boot_lba * 2048 + BIOS_HDR_OFF
    cur = bytes(iso[hdr_off:hdr_off + 8])
    if cur[:8] != b"REYNUX\0\0":
        raise RuntimeError("biosboot.img 里的镜像头魔数不对：%r" % cur)

    # 先把 LBA/尺寸字段填进 biosboot.img 里那份头，再把**整份头**
    # （0x40 字节：魔数 + 版本 + LBA + 尺寸 + 入口 + 加载物理地址）
    # 复制到固定 LBA。用复制而不是逐字段重写，是为了让两份头**逐字节
    # 相同** —— 只要有一处字段将来加了而只更新了一边，两份头就会不一致，
    # 而这种不一致极难发现（两份都是"合法头"，读到哪份看运气）。
    _s.pack_into("<I", iso, hdr_off + 0x0C, kern_lba)
    _s.pack_into("<I", iso, hdr_off + 0x10, ksec)
    _s.pack_into("<I", iso, hdr_off + 0x14, init_lba)
    _s.pack_into("<I", iso, hdr_off + 0x18, isec)

    # 引导映像自身的位置与长度（0x30 / 0x34）。安装器据此把 stage2 从源盘
    # 搬到目标盘 —— **绝不能让它猜"源盘 LBA 0 就是 stage2"**：ISO 的 LBA 0
    # 是 ISO9660 系统区（全 0），引导映像实际在 LBA 33，长度只有 8704B。
    # 尺寸取 ISO 目录记录里的真实字节数（r[1]），换算成 512B 扇区并向上取整，
    # 与安装器 copy_region 的单位一致。
    boot_sec512 = (r[1] + 511) // 512
    _s.pack_into("<I", iso, hdr_off + 0x30, boot_lba)
    _s.pack_into("<I", iso, hdr_off + 0x34, boot_sec512)
    print(f"[iso] biosboot.img 自身：CD-LBA {boot_lba}, {r[1]}B "
          f"= {boot_sec512} 扇(512B)")

    dst_off = SRC_HDR_CD_LBA * 2048
    if dst_off + 0x40 > len(iso):
        raise RuntimeError("固定头位置 %d 超出 ISO 长度" % SRC_HDR_CD_LBA)
    iso[dst_off:dst_off + 0x40] = iso[hdr_off:hdr_off + 0x40]
    if bytes(iso[dst_off:dst_off + 8]) != b"REYNUX\0\0":
        raise RuntimeError("固定头副本写入后魔数不对")

    with open(iso_path, "wb") as f:
        f.write(iso)
    return kern_lba, init_lba


def patch_iso_src_header(iso_path, mbr=None, stage2=None):
    """在 ISO 的固定 LBA 上放好安装器需要的"源侧引导材料"：

      * SRC_HDR_CD_LBA    —— 镜像头副本（安装器靠它找到源介质）
      * SRC_MBR_CD_LBA    —— MBR 引导代码（安装器靠它写目标盘 LBA 0）
      * SRC_STAGE2_CD_LBA —— **磁盘版** stage2（安装器靠它写目标盘 stage2 区）

    为什么需要镜像头副本：安装器要从源介质上找到 REYNUX 镜像头才知道
    去哪儿取载荷，而 biosboot.img 里那份头的 CD LBA 由 mkisofs 决定
    （不可预知），ISO 的 LBA 0 又是系统区（全 0）。没有这个固定副本，
    安装器在一张完全正常的安装盘上会报"找不到源介质"。

    为什么需要 MBR 副本：见 layout.py 里 SRC_MBR_CD_LBA 的注释 ——
    ISO 上**没有**磁盘 MBR，不从别处补一份，装出来的盘 LBA 0 就是全 0，
    BIOS 根本不会把它当可引导盘（而这个故障在安装日志上完全看不出来）。

    为什么需要**磁盘版** stage2 副本：见 layout.py 里 SRC_STAGE2_CD_LBA
    的注释 —— biosboot.img 里那份 stage2 是**光盘版**（ORG 0x7C00），
    装到磁盘上会让 stage2 在错误基址运行，M/m/S 之后直接吐乱码。

    必须在 build_iso() **之后**调用：先让 mkisofs 放好引导目录与 boot image
    （它们会占用 LBA 32/33），再往 42/43/44 写，避免覆盖它们的布局。
    """
    with open(iso_path, "rb") as f:
        iso = bytearray(f.read())

    r = _find_file_lba(iso, "BIOSBOOT.IMG")
    if r is None:
        r = _find_file_lba(iso, "BOOTBOOT.IMG")
    if r is None:
        raise RuntimeError("ISO 里找不到 biosboot.img（无法取得镜像头）")
    src_off = r[0] * 2048 + BIOS_HDR_OFF

    if bytes(iso[src_off:src_off + 8]) != b"REYNUX\0\0":
        raise RuntimeError("biosboot.img 里的镜像头魔数不对")

    dst_off = SRC_HDR_CD_LBA * 2048
    if dst_off + 0x40 > len(iso):
        raise RuntimeError("固定头位置 %d 超出 ISO 长度" % SRC_HDR_CD_LBA)
    iso[dst_off:dst_off + 0x40] = iso[src_off:src_off + 0x40]

    # 顺带把 efiboot.img 的光盘 LBA 写进**两份头**（biosboot 里那份 + 固定副本）。
    # 安装器靠它从 ISO 源复制 UEFI 引导内容到目标盘的 ESP ——
    # 少了它，从光盘装出来的系统只能 BIOS 启动（见 reynux_hdr 的注释）。
    re_ = _find_file_lba(iso, "EFIBOOT.IMG")
    if re_ is not None:
        for off in (src_off, dst_off):
            struct.pack_into("<I", iso, off + 0x1C, re_[0])
        print(f"[iso] efiboot.img @ CD-LBA {re_[0]}（安装器据此填目标盘 ESP）")

    # MBR 引导代码 → 固定 LBA，并把位置写进两份头的 0x38。
    mbr_lba = 0
    if mbr:
        if len(mbr) != 512:
            raise RuntimeError("mbr 必须正好 512 字节，实际 %d" % len(mbr))
        mbr_lba = SRC_MBR_CD_LBA
        m_off = mbr_lba * 2048
        if m_off + 512 > len(iso):
            raise RuntimeError("MBR 位置 %d 超出 ISO 长度" % mbr_lba)
        iso[m_off:m_off + 512] = mbr
        if bytes(iso[m_off + 510:m_off + 512]) != b"\x55\xaa":
            raise RuntimeError("写入的 MBR 缺少 0x55AA 引导签名")
        for off in (src_off, dst_off):
            struct.pack_into("<I", iso, off + 0x38, mbr_lba)
        print(f"[iso] MBR @ CD-LBA {mbr_lba}（安装器据此写目标盘 LBA 0）")

    # **磁盘版** stage2 → 固定 LBA，位置写进两份头的 0x30/0x34。
    if stage2:
        s2_lba = SRC_STAGE2_CD_LBA
        s2_off = s2_lba * 2048
        s2_sec = (len(stage2) + 511) // 512
        if s2_off + s2_sec * 512 > len(iso):
            raise RuntimeError("磁盘版 stage2 位置 %d 超出 ISO 长度" % s2_lba)
        # 关键防呆：写进去的必须是磁盘版（ORG 0x7E00）。变体标识由
        # boot/stage2.asm 的 stage2_ident 提供；这里直接校验，
        # 免得构建期就把两版搞混 —— 那种错要到"装完重启"才暴露。
        if b"S2D\x7e" not in stage2:
            raise RuntimeError(
                "传给 patch_iso_src_header 的不是磁盘版 stage2"
                "（未找到 S2D + ORG 0x7E00 标识）")
        iso[s2_off:s2_off + len(stage2)] = stage2
        for off in (src_off, dst_off):
            struct.pack_into("<I", iso, off + 0x30, s2_lba)
            struct.pack_into("<I", iso, off + 0x34, s2_sec)
        print(f"[iso] 磁盘版 stage2 @ CD-LBA {s2_lba}"
              f"（{len(stage2)}B = {s2_sec} 扇；安装器据此写目标盘 stage2 区）")

    with open(iso_path, "wb") as f:
        f.write(iso)
    return SRC_HDR_CD_LBA

def build_from_build_dir(out=None, kernel=None, initrd=None, quiet=False,
                         kernel_only=False):
    """按 build/ 里的现有产物生成 ISO。返回 ISO 路径。

    流程（两趟 —— 因为"文件里的头要记录文件自己的位置"是自指的）：
      1. 内核/initrd 作为普通文件放进 ISO 树，biosboot.img 只用占位 LBA
      2. mkisofs 生成 ISO
      3. 从 ISO 里查回内核/initrd 的真实 LBA，回填进 biosboot.img 的头
         （原地改 4 字节字段，ISO 尺寸不变，所以不必重做第 2 步）
      4. 规范化时间戳，产出可复现的 ISO

    kernel_only=True 时**不挂 initrd**：镜像头里 initrd_sectors 写 0，
    引导器据此把 bootinfo 的 initrd_phys 报成 0，内核于是知道
    "这是一张纯内核盘"，走自检 + 停机那条路而不是 panic。
    为什么用"没有 initrd"而不是"挂一个空的 initrd"来表达：
    后者会让内核看到 initrd_phys != 0 却找不到 /bin/init，
    而那正是发行版构建出问题时的**真错误特征** —— 两者混在一起，
    那条断言就失效了。宁可让"纯内核"和"发行版"在引导期就是两种可区分的状态。
    """
    global KERNEL_ONLY
    KERNEL_ONLY = bool(kernel_only)

    stage2_iso = os.path.join(BUILD, "stage2_iso.bin")
    uefi = os.path.join(BUILD, "uefi.efi")
    kernel = kernel or os.path.join(BUILD, "reynux.bin")
    out = out or os.path.join(BUILD,
                              "reynux-kernel.iso" if kernel_only else "reynux.iso")
    if kernel_only:
        initrd = None
    else:
        initrd = initrd or os.path.join(BUILD, "initrd.tar")

    need = [stage2_iso, uefi, kernel] + ([] if kernel_only else [initrd])
    for p in need:
        if not os.path.exists(p):
            raise FileNotFoundError(p)
    os.makedirs(STAGE, exist_ok=True)

    kb = open(kernel, "rb").read()
    ib = open(initrd, "rb").read() if initrd else b""
    ksec, isec = _sect(len(kb)), _sect(len(ib))

    bios_img = os.path.join(STAGE, "biosboot.img")
    efi_img = os.path.join(STAGE, "efiboot.img")
    # 第一趟：占位 LBA（0），只为把尺寸定下来；真实值第 3 步回填
    sectors = build_biosboot(open(stage2_iso, "rb").read(),
                             0, ksec, 0, isec, bios_img)
    build_efiboot(open(uefi, "rb").read(), kb, ib, efi_img)
    # MBR 引导代码：ISO 上没有磁盘 MBR，必须由构建期放一份，
    # 否则安装器写出来的目标盘 LBA 0 是全 0（BIOS 直接跳过）。
    mbr_path = os.path.join(BUILD, "mbr.bin")
    mbr = open(mbr_path, "rb").read() if os.path.exists(mbr_path) else None
    if mbr is None:
        print("[iso] 警告：找不到 build/mbr.bin —— "
              "从这张盘装出来**不能 BIOS 启动**")

    # **磁盘版** stage2（ORG 0x7E00）：安装器要把它写到目标盘的 stage2 区。
    # 绝不能用 biosboot.img 里那份（ORG 0x7C00，光盘版）——
    # 那会让磁盘上的 stage2 在错误基址运行，装得完但起不来。
    s2_path = os.path.join(BUILD, "stage2.bin")
    s2 = open(s2_path, "rb").read() if os.path.exists(s2_path) else None
    if s2 is None:
        print("[iso] 警告：找不到 build/stage2.bin —— "
              "从这张盘装出来**不能 BIOS 启动**")

    build_iso(bios_img, efi_img, out, sectors, kern_payload=kb,
              initrd_payload=(ib if not kernel_only else None),
              mbr=mbr, stage2=s2)
    return out


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser(description="从 build/ 产物生成可引导 ISO")
    ap.add_argument("--kernel-only", action="store_true",
                    help="生成纯内核 ISO（不含 initrd；内核自检后停机）")
    ap.add_argument("-o", "--out", default=None, help="输出路径")
    a = ap.parse_args()
    p = build_from_build_dir(out=a.out, kernel_only=a.kernel_only)
    print(f"[iso] {p}")
