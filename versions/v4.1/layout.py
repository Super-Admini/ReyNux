#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ReyNux / ReyaiOS — 磁盘布局的**唯一定义**。

为什么必须有这个文件：
    磁盘布局原本只写在 mkimage.py 里（构建期常量），而安装器要在**运行期**
    把同一套布局写到用户的盘上。如果安装器自己再抄一份常量，两份实现必然
    漂移 —— 而且漂移的方式是"装出来的盘结构上微妙地不对"，症状要到
    装完重启起不来时才发现，是最难查的一类 bug。

    所以：布局在这里定义一次，mkimage.py（造镜像）和
    user/install/install.c（写盘）都从这里取。C 侧不是"抄"，
    而是由 build_reyai.py 用 **同一个模块** 生成 include/reynux/disk_layout.h，
    所以两边的数字物理上不可能不一致。

磁盘结构（512B 扇区）：
    LBA 0       保护性 MBR（含 BIOS 引导代码）
    LBA 1-33    GPT 头 + 128 项分区表
    LBA 34-2047 保留（分区对齐用）
    LBA 2048    REYNUX 镜像头（1 扇）
    LBA 2049    BIOS stage2（≤16KB，实际约 1.5KB）
    LBA 2128    内核 flat binary
    LBA 16384   ESP（FAT16，含 EFI/BOOT/BOOTX64.EFI，32MB）
    LBA 81920   initrd（tar，紧跟 ESP 之后 —— 头驱动，位置不参与引导约定）
    最后 33 扇  备份 GPT
"""

SECTOR = 512
SECTOR_SHIFT = 9               # 512 = 1 << 9

HDR_LBA = 2048                 # REYNUX 镜像头
STAGE2_LBA = 2049              # BIOS stage2
KERNEL_LBA = 2128              # 内核（2049 + 79：stage2 留 79 扇 ≈ 40KB 余量）
ESP_LBA = 16384                # EFI 系统分区
# 32MB ESP —— 必须与 mkiso.py 的 EFI_FAT_SECTORS 一致：ISO 里的 efiboot.img
# 本身就是一个 EFI_FAT_SECTORS 扇区的 FAT16 卷，安装器把它整卷搬进目标盘的
# ESP 区间。这里小了会搬出**半卷**（FAT 表/目录记录在、卷尾被截断），
# 而且安装日志完全看不出来 —— 只有 UEFI 从装好的盘引导失败才暴露。
# 批3 因 initrd 变大把 efiboot.img 扩到 32MB 时漏了同步这一处，批6 实测补上。
ESP_SECTORS = 65536            # 32MB ESP
# initrd 放在 **ESP 之后**。为什么不留在老的 8192 槽位：
# initrd 从 3MB 长到 18MB+，8192..16384 的固定槽位早塞不下，照老布局写盘
# 会让 initrd 直接骑到 ESP 头上（安装器 [4/7] 再把 ESP 盖回去 = initrd 尾部
# 被换成了 FAT 卷数据，装出来的盘必坏）。initrd 在盘上的位置是**头驱动**的
# ——镜像头 0x14 字段写着它的 LBA，stage2（boot/stage2.asm）和 UEFI 引导器
# （boot/uefi.asm）都按头取，位置随便挪；而 ESP 位置必须固定（GPT 分区表 +
# UEFI 固件按分区表找 ESP）。所以：固定结构在前，按需生长的载荷放最后。
INITRD_LBA = ESP_LBA + ESP_SECTORS   # 81920，紧跟 ESP 之后
GPT_LAST_LBA_RESERVED = 34     # 头部保留：1(头) + 32(表) + 1

# ISO 上镜像头副本固定落在的光盘 LBA（2048 字节扇区）。
#
# 这是**跨构建期与运行期的约定**：mkiso.py 把镜像头写到这个位置，
# 安装器（运行在目标机上）按同一个常量去读它。两边共用这个数字，
# 改动必须同时生效 —— 所以放在这里而不是各自写死。
#
# 为什么是 42：ISO9660 规定 LBA 16 = PVD、17 = Boot Record VD、
# 18 = 补充 VD、19 = 卷描述符集终止；20..31 mkisofs 用作路径表/目录记录；
# 32 = El Torito 引导目录、33+ = boot image。42 落在这些之外，
# 且 2048 字节对齐，不会被 mkisofs 的布局撞上。
#
# 作用：安装器要"从源介质找到 REYNUX 镜像头"才知道去哪儿取内核与 initrd。
# biosboot.img 里那份头的 CD LBA 由 mkisofs 决定（不可预知），
# ISO 的 LBA 0 又是系统区（全 0），所以必须有这个固定位置的副本。
SRC_HDR_CD_LBA = 42

# ISO 上 MBR 引导代码副本固定落在的光盘 LBA（2048 字节扇区）。
#
# 为什么需要它：安装器要在目标盘 LBA 0 写**能引导的 MBR**（含分区表 +
# 引导代码）。磁盘源上 LBA 0 就是 MBR，直接抄即可；但 **ISO 上没有 MBR** ——
# El Torito 无仿真引导映像（biosboot.img）是"stage2 + 镜像头"，
# 由固件直接载入 0x7C00 执行，它**不是**磁盘 MBR（不解析分区表、
# 也不从 LBA 2049 取 stage2，而是按头里的 CD LBA 去光盘读）。
# 而 ISO 的 LBA 0 是 ISO9660 系统区（16 扇区全 0）。
#
# 曾经安装器直接从"源 LBA 0"抄 MBR，从 ISO 装出来的盘因此得到一块
# **全 0 的引导扇区**（只有 protective_mbr 补的 55AA 签名）。表症极具
# 迷惑性：安装过程 7 个步骤全部通过、所有校验都 OK、GPT 也正确，
# 但拔掉光盘从硬盘启动时 **BIOS 直接跳过这块盘**，串口零字节 ——
# 看起来像"引导器坏了"，其实是根上就没有引导代码。
#
# 所以构建期把 mbr.bin 也放进 ISO 的固定位置，并把它的 CD LBA 写进
# 镜像头（HDR_OFF_MBR_LBA），安装器照着读。取 43 = 头副本 42 的下一扇，
# 同样落在 mkisofs 布局之外（见上面对 42 的解释）。
SRC_MBR_CD_LBA = 43

# ISO 上**磁盘版 stage2** 副本固定落在的光盘 LBA（2048 字节扇区）。
#
# 为什么需要它（这是本项目最贵的一个 bug，务必读完）：
#   stage2 有**两个汇编变体**，靠 ORG 区分：
#     * 光盘版（-dREYNUX_ISO=1，ORG 0x7C00）：El Torito 无仿真引导把整个
#       boot image 载到 0x7C00，所以它的 ORG 必须是 0x7C00。
#     * 磁盘版（ORG 0x7E00）：MBR 在第 0x7E00 处跳进来，所以 ORG 必须是 0x7E00。
#   两者的**文件内容不同**（所有绝对引用差 0x200），绝不能互换。
#
#   安装器的 stage2 步骤原本从 ISO 的 `biosboot.img` 里取值 —— 那是**光盘版**，
#   于是磁盘上被放了一份 ORG 0x7C00 的 stage2。后果不是"装不进去"，而是
#   **装得完、校验全过、但一启动就死在 stage2 里**：
#     MBR 打印 M/m/S 面包屑（说明它自己没问题）→ stage2 在错误基址上运行
#     → 读到的镜像头魔数比对失败 → 打 "bad image header" →
#     连错误消息的指针都偏了 0x200 字节，串口里出来的是**代码字节的乱码**。
#   症状与原因相距极远：串口只有 25 字节、内容是乱码、VGA 也看不到，
#   非常容易误判成"引导器坏了"或"串口坏了"。
#
#   所以构建期把**磁盘版** stage2 单独放进 ISO 的固定位置，
#   并把位置写进镜像头（HDR_OFF_STAGE2_LBA），安装器照着读。
#   biosboot.img 保持原样（它只负责"从光盘能启动"这一件事）。
#
# 取 44 = MBR 副本 43 的下一扇，仍在 mkisofs 布局之外。
SRC_STAGE2_CD_LBA = 44

# 各载荷的容量上限（安装器用它做"装得下吗"的前置检查）。
# 注意这些不是"尽量大"的数字，而是**由别的约束推出来的**：
#   MAX_STAGE2  = KERNEL_LBA 之前留给 stage2 的空间
#   MAX_KERNEL  = 内核必须结束于 ESP 之前
#   initrd 没有固定上限：它坐在 ESP 之后，容量只受"目标盘大小 -
#   INITRD_LBA - 备份 GPT"约束，安装器写盘前按真实盘容量动态检查。
#   （旧版曾有一条 MAX_INITRD = INITRD_LBA..ESP_LBA 空隙推出来的 4MB 上限，
#   initrd 长到 18MB 后它成了纯遗迹 —— 安装器源检测若还拿它当筛子，
#   会把唯一合法的安装源拒掉，实测症状"no source medium found"。）
MAX_STAGE2 = (KERNEL_LBA - STAGE2_LBA) * SECTOR        # 40448 B
MAX_KERNEL = (ESP_LBA - KERNEL_LBA) * SECTOR           # 7,307,264 B

# 默认目标盘大小。用户要求"硬盘空间没有限制"，所以这不是上限 ——
# 只是"新建一块目标盘时默认给多大"。安装器会自动适配更大的盘：
# 所有结构都在盘首，GPT 备份头/表写到**盘尾**，所以盘多大都能装。
DEFAULT_DISK_SECTORS = 131072  # 64MB

# **最小盘尺寸**（无 initrd 时的地板）：真实约束是备份 GPT 需要盘尾 33 扇区，
# 而 ESP 必须在那之前结束。ESP 位置是固定的（16384，占 65536 扇），所以：
#     有效上界 = ESP_LBA + ESP_SECTORS - 1 之后不能再有东西被固定住
# 为了让"ESP 固定 + 备份 GPT 贴盘尾"两条同时成立，盘至少要大到
# 81920 + 33 + 1 扇区。小于这个值时必须**明确拒绝**，而不是写出一块
# 备份 GPT 与 ESP 重叠的盘（那是会在下次分区工具检查时被判为损坏的盘）。
# initrd 坐在 ESP 之后、备份 GPT 之前，所以含 initrd 的实际下限是
#     INITRD_LBA + initrd 扇数 + 34
# —— 这个数只有装的时候（头读出来）才知道，由安装器动态检查，
# 这里只定义不含 initrd 的地板。
MIN_DISK_SECTORS = ESP_LBA + ESP_SECTORS + 33 + 1      # 81954 扇区 ≈ 40.0MB

# ---- GPT 分区类型 GUID -----------------------------------------------------
GPT_PART_BIOSBOOT = "21686148-6449-6e6f-744e-656564454649"
GPT_PART_ESP      = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
GPT_PART_REYNUX   = "9e3a8c7e-1d4f-4a52-b28c-7c0f6e2a9b13"

PART_NAMES = {
    GPT_PART_BIOSBOOT: "BIOS boot",
    GPT_PART_ESP:      "EFI System Partition",
    GPT_PART_REYNUX:   "ReyNux",
}

# ---- REYNUX 镜像头字段偏移（mkimage.py / install.c / boot/*.asm 共用）------
HDR_OFF_MAGIC        = 0x00    # "REYNUX\0\0"
HDR_OFF_VERSION      = 0x08
HDR_OFF_KERNEL_LBA   = 0x0C
HDR_OFF_KERNEL_SECT  = 0x10
HDR_OFF_INITRD_LBA   = 0x14
HDR_OFF_INITRD_SECT  = 0x18
# efiboot.img 在源介质上的光盘 LBA（2048B 单位）。只有 ISO 源会填；
# 磁盘源写 0。用途：从 ISO 装到硬盘时，目标盘的 ESP 要从这里复制 ——
# ISO 上没有 ESP，只有一个 efiboot.img 文件，位置运行期推不出来。
HDR_OFF_ESP_LBA      = 0x1C
# **磁盘版** stage2 在源介质上的光盘 LBA 与它的 512B 扇区数。只有 ISO 源
# 会填；磁盘源写 0（磁盘源的 stage2 已在 DISK_STAGE2_LBA）。
#
# 注意这两个字段与 `biosboot.img` **无关**。biosboot.img 是 El Torito 引导
# 映像（内含**光盘版** stage2，ORG 0x7C00）；本字段指的是**磁盘版**
# stage2（ORG 0x7E00）。混用的后果见 SRC_STAGE2_CD_LBA 的注释。
HDR_OFF_STAGE2_LBA   = 0x30
HDR_OFF_STAGE2_SEC   = 0x34
# MBR 引导代码在**源介质**上的光盘 LBA（2048B 单位）。只有 ISO 源会填；
# 磁盘源写 0（磁盘源的 MBR 就在 LBA 0）。
# 用途：ISO 上没有磁盘 MBR，安装器要写目标盘 LBA 0 就必须从别处取 ——
# 取不到就写出一块全 0 的引导扇区，装出来的盘 BIOS 起不来（见 layout.py
# 里 SRC_MBR_CD_LBA 的注释：那种失败从安装日志上完全看不出来）。
HDR_OFF_MBR_LBA      = 0x38
HDR_OFF_ENTRY        = 0x20    # u64 虚拟入口
HDR_OFF_LOAD_PHYS    = 0x28    # u64 内核加载物理地址
HDR_MAGIC            = b"REYNUX\0\0"

KERNEL_ENTRY_VADDR   = 0xFFFFFFFF80100000
KERNEL_LOAD_PHYS     = 0x100000


def disk_geometry(sectors):
    """给定盘扇区数，算出 GPT 头里要写的几个边界值。

    所有值都是"随盘大小变化"的 —— 这正是"硬盘空间没有限制"能成立的原因：
    盘首结构固定，GPT 备份头/表贴到盘尾，中间空白无所谓。
    """
    if sectors < MIN_DISK_SECTORS:
        raise ValueError(
            "盘太小：%d 扇区（至少 %d，即 %.1f MB）—— ESP 固定占 "
            "LBA %d..%d，备份 GPT 必须紧跟其后贴盘尾，再小就会重叠"
            % (sectors, MIN_DISK_SECTORS, MIN_DISK_SECTORS * SECTOR / 1048576,
               ESP_LBA, ESP_LBA + ESP_SECTORS - 1))
    return {
        "sectors": sectors,
        "last_lba": sectors - 1,
        "first_usable": GPT_LAST_LBA_RESERVED,
        "last_usable": sectors - 1 - 32,
        "backup_tbl_lba": sectors - 33,
        "backup_hdr_lba": sectors - 1,
    }


def parts_for(sectors, initrd_sectors=0):
    """返回 [(start_lba, end_lba, type_guid), ...]。

    ReyNux 固定区（头 + stage2 + 内核）刻意从 HDR_LBA 起而不是从
    first_usable 起，语义是"这块归 ReyNux"。initrd 坐在 ESP 之后，
    大小要到装的时候才知道，用 initrd_sectors 传入（0 = 不出这一项）。
    四项互不重叠 —— 重叠的 GPT 会被工具/固件判为损坏。
    """
    g = disk_geometry(sectors)
    if initrd_sectors > 0 and INITRD_LBA + initrd_sectors - 1 > g["backup_tbl_lba"] - 1:
        raise ValueError("initrd 越过备份 GPT：末扇 %d，最后可用扇 %d"
                         % (INITRD_LBA + initrd_sectors - 1,
                            g["backup_tbl_lba"] - 1))
    parts = [
        (GPT_LAST_LBA_RESERVED, HDR_LBA - 1, GPT_PART_BIOSBOOT),
        (HDR_LBA, ESP_LBA - 1, GPT_PART_REYNUX),
        (ESP_LBA, ESP_LBA + ESP_SECTORS - 1, GPT_PART_ESP),
    ]
    if initrd_sectors > 0:
        parts.append((INITRD_LBA, INITRD_LBA + initrd_sectors - 1,
                      GPT_PART_REYNUX))
    return parts
