#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyNux Kernel — 磁盘镜像端到端校验

在刷盘/虚拟机启动之前，先把 reynux.img 里整条引导链逐字段验一遍：
固件能找到什么、会跳到哪、跳过去之后拿到的是不是我们编译出来的东西。

校验项（任一项失败即 FIXME，退出码非 0）：
  1. MBR：0x55AA 签名 + 0xEE 保护性分区表指向 LBA1
  2. GPT 主头：签名/HeaderCRC32/MyLBA/PartitionEntryLBA/备份头 LBA
  3. GPT 分区表：PartitionEntryArrayCRC32、三个分区类型 GUID 与区间
  4. GPT 备份头 + 备份表：与主表逐字节一致（GUID 也要一致）
  5. ReyNux 镜像头（LBA 2048）：magic / 版本 / kernel,initrd 的 LBA 与扇区数
  6. 内核 / initrd / stage2 落在头里声明的 LBA 上，内容与 build/ 一致
  7. ESP：FAT16 BPB 自洽 + 根目录下 EFI/BOOT/BOOTX64.EFI 存在且内容一致
  8. 版本标识一致性：三处版本号相同、源码无旧版本残留、内核各标识串与
     tools/banner.py 的 CORE_VERSION 一致、/etc/issue 与 banner.py 输出
     逐字节相同（防"改了 8.2 却漏掉横幅里的 8-点-2"这类漂移）
     —— 有意提到旧版本号的行请加 `STALE-OK` 记号  # STALE-OK
  9. 交付纯净性：initrd.tar 里**不许有源码**（.c/.h/.asm/.py/.ld），
     也不许有 REYNUX_TESTS 门控的验收程序（bin/sigcatch、bin/crash）
     —— 这条是用户明说的硬要求，所以它必须由构建期断言守住，而不是靠记性

用法：python tools/verify.py
     自动优先校验 build/reyaios-<版本>.{img,iso}（发行版产物），
     发行版产物不存在时退回 build/reynux.{img,iso}。
     也可以 --img/--iso 显式指定文件名。
"""
import os
import re
import struct
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
SECTOR = 512

HDR_LBA = 2048
STAGE2_LBA = 2049
KERNEL_LBA = 2128
ESP_LBA = 16384
ESP_SECTORS = 65536            # 与 layout.py ESP_SECTORS / mkiso.py EFI_FAT_SECTORS 一致
INITRD_LBA = ESP_LBA + ESP_SECTORS   # 81920，initrd 在 ESP 之后（与 layout.py 同步）
DISK_SECTORS = 131072

# 被校验的产物文件名。默认是内核自己的发行版（build.py），
# 但 ReyaiOS（build_reyai.py）用的是同一套磁盘/ISO 布局、同一个内核 bin、
# 同一个 initrd.tar，只有文件名不同 —— 所以这两个名字允许由命令行覆盖，
# 好让 ReyaiOS 的产物也能走完全同一套结构校验，而不是另写一份。
#
# 但"允许覆盖"被踩过一次：build.py 只出内核（带 40KB 的 stub initrd），
# build_reyai.py 再把 build/initrd.tar 换成真发行版的（3MB+）。两个脚本先后
# 跑完，build/reynux.img 里的 initrd 就必然落后于 build/initrd.tar，
# 于是**不带参数**跑 verify.py 会在第 6 项上报"内容与 initrd.tar 不一致"，
# 看着像 8.2 的回归，其实是构建顺序的固有现象。所以这里改成自动探测：
# 只要 build/reyaios-<版本>.img 存在就优先校验发行版产物，命令行仍可覆盖。
def _release_names():
    """读 build_reyai.py 的 VERSION/EDITION，返回 (img, iso)；读不到就退回内核名。

    批9 教训：这里原来只拼 VERSION，找 reyaios-10.0.iso 找不到（实际产物
    叫 reyaios-10.0S.iso，EDITION 没参与），于是静默退回遗留的 reynux.iso ——
    一个 build.py 时代的旧产物，ISO 侧 4 项校验全在对着过期文件红。"""
    try:
        text = open(os.path.join(ROOT, "build_reyai.py"), encoding="utf-8").read()
        i = text.find('VERSION = "')
        v = text[i + len('VERSION = "'):text.find('"', i + len('VERSION = "'))]
        e = ""
        j = text.find('EDITION = "')
        if j >= 0:
            e = text[j + len('EDITION = "'):text.find('"', j + len('EDITION = "'))]
    except (OSError, ValueError):
        return "reynux.img", "reynux.iso"
    for cand in (f"reyaios-{v}{e}", f"reyaios-{v}"):
        img, iso = f"{cand}.img", f"{cand}.iso"
        if os.path.exists(os.path.join(BUILD, img)):
            return img, iso
    return "reynux.img", "reynux.iso"


IMG_NAME, ISO_NAME = _release_names()

GPT_PART_BIOSBOOT = "21686148-6449-6e6f-744e-656564454649"
GPT_PART_ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
GPT_PART_REYNUX = "9e3a8c7e-1d4f-4a52-b28c-7c0f6e2a9b13"

fails = []
oks = []

# 旧版本标识的形态。注意 "8 . 1"（带空格）是横幅 ASCII-art 的写法：
# 8.1 -> 8.2 那次就是它逃过了机械替换，所以必须一起查。
# 下面这行自己会命中这些模式，用 STALE-OK 显式豁免。
STALE_PATTERNS = ("8 . 1", "reyaios-8.1", "ReyaiOS 8.1", 'REYAI_VERSION     "8.1',
                  # 内核版本 0.1 -> 2.0。只查**横幅/标识串**里的写法：
                  # 代码注释里的 "v0.1" 是设计说明（"v0.1 起就只支持整区域 unmap"
                  # 这类），属于正当引用，不能一并报错，所以模式要写得够具体。
                  "ReyNux core v0.1", "ReyNux 0.1",
                  "ReyNux UEFI loader v0.1", "ReyNux userland init v0.1")  # STALE-OK


def ok(msg):
    oks.append(msg)
    print(f"  [ok]   {msg}")


def bad(msg):
    fails.append(msg)
    print(f"  [FAIL] {msg}")


def check(cond, good, evil):
    ok(good) if cond else bad(evil)
    return cond


def guid_bytes(s):
    """'xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx' → GPT 存储字节序（前三段小端）。"""
    b = bytes.fromhex(s.replace("-", ""))
    return b[0:4][::-1] + b[4:6][::-1] + b[6:8][::-1] + b[8:10] + b[10:16]


def guid_str(b):
    return "%s-%s-%s-%s-%s" % (
        b[0:4][::-1].hex(), b[4:6][::-1].hex(), b[6:8][::-1].hex(),
        b[8:10].hex(), b[10:16].hex())


# ------------------------------------------------------------------ G1 MBR
def v_mbr(img):
    print("[1] MBR / 保护性分区表")
    boot = img[0:512]
    check(boot[510:512] == b"\x55\xAA", "0x55AA 引导签名", "缺少 0x55AA 签名")
    e = boot[446:446 + 16]
    check(e[4] == 0xEE, "分区项 1 类型 = 0xEE (GPT 保护)", "分区类型不是 0xEE")
    start = struct.unpack_from("<I", e, 8)[0]
    n = struct.unpack_from("<I", e, 12)[0]
    check(start == 1, "保护分区起始 LBA = 1", f"保护分区起始 LBA = {start}，应为 1")
    # UEFI 5.2.3：SizeInLBA = 整盘块数-1；若 >= 2^32 块则填 0xFFFFFFFF。
    want_n = min(DISK_SECTORS - 1, 0xFFFFFFFF)
    check(n in (want_n, 0xFFFFFFFF),
          f"保护分区长度 = {n}（期望 {want_n}；0xFFFFFFFF 亦可接受）",
          f"保护分区长度 = {n}，期望 {want_n}")


# ------------------------------------------------------------ G2/G3/G4 GPT
def gpt_crc_ok(hdr, label):
    """HeaderCRC32 校验：算之前必须把 CRC 字段本身（16..19）清零。"""
    hsize = struct.unpack_from("<I", hdr, 12)[0]
    stored = struct.unpack_from("<I", hdr, 16)[0]
    body = bytearray(hdr[:hsize])
    body[16:20] = b"\0\0\0\0"
    calc = zlib.crc32(bytes(body)) & 0xFFFFFFFF
    check(stored == calc, f"{label} HeaderCRC32 自洽 (0x{stored:08X})",
          f"{label} HeaderCRC32 不符: 头里 0x{stored:08X}, 实算 0x{calc:08X}")
    return hsize
def v_gpt(img):
    print("[2] GPT 主头")
    h = img[SECTOR:2 * SECTOR]
    check(h[0:8] == b"EFI PART", '签名 "EFI PART"', '主头签名错误')
    hsize = gpt_crc_ok(h, "主头")
    check(hsize >= 92, f"HeaderSize = {hsize}", f"HeaderSize = {hsize} 过小")
    mylba = struct.unpack_from("<Q", h, 24)[0]
    altlba = struct.unpack_from("<Q", h, 32)[0]
    first_usable = struct.unpack_from("<Q", h, 40)[0]
    last_usable = struct.unpack_from("<Q", h, 48)[0]
    pelba = struct.unpack_from("<Q", h, 72)[0]     # PartitionEntryLBA
    nelba = struct.unpack_from("<I", h, 80)[0]     # NumberOfPartitionEntries
    psz = struct.unpack_from("<I", h, 84)[0]       # SizeOfPartitionEntry
    check(mylba == 1, "MyLBA = 1", f"MyLBA = {mylba}，应为 1")
    check(altlba == DISK_SECTORS - 1, f"AlternateLBA = {altlba} (末扇区)",
          f"AlternateLBA = {altlba}，应为 {DISK_SECTORS-1}")
    check(pelba == 2, "PartitionEntryLBA = 2", f"PartitionEntryLBA = {pelba}，应为 2")
    check(first_usable == 34, f"FirstUsableLBA = {first_usable}",
          f"FirstUsableLBA = {first_usable}，应为 34")
    check(last_usable <= DISK_SECTORS - 34, f"LastUsableLBA = {last_usable} 未侵入备份 GPT",
          f"LastUsableLBA = {last_usable} 侵入备份 GPT({DISK_SECTORS-34})")
    check(nelba == 128, f"NumberOfPartitionEntries = {nelba}",
          f"NumberOfPartitionEntries = {nelba}，应为 128")
    check(psz == 128, f"SizeOfPartitionEntry = {psz}",
          f"SizeOfPartitionEntry = {psz}，UEFI 要求 128")

    print("[3] GPT 分区表")
    tbl = img[pelba * SECTOR:(pelba + 32) * SECTOR]
    stored = struct.unpack_from("<I", h, 88)[0]
    calc = zlib.crc32(tbl[:nelba * psz]) & 0xFFFFFFFF
    check(stored == calc, f"PartitionEntryArrayCRC32 自洽 (0x{stored:08X})",
          f"分区表 CRC 不符: 头里 0x{stored:08X}, 实算 0x{calc:08X}")

    want = [
        (GPT_PART_BIOSBOOT, 34, 2047, "BIOS boot"),
        (GPT_PART_REYNUX, HDR_LBA, ESP_LBA - 1, "ReyNux 数据"),
        (GPT_PART_ESP, ESP_LBA, ESP_LBA + ESP_SECTORS - 1, "EFI 系统分区"),
    ]
    found = []
    for i, (tg, s, e, name) in enumerate(want):
        ent = tbl[i * psz:(i + 1) * psz]
        got = guid_str(ent[0:16])
        gs, ge = struct.unpack_from("<Q", ent, 32)[0], struct.unpack_from("<Q", ent, 40)[0]
        nm = ent[56:56 + 72].decode("utf-16-le", errors="replace").split("\0")[0]
        if got.lower() != tg.lower():
            bad(f"分区{i+1}({name}) 类型 GUID = {got}，应为 {tg}"
                f"  ← 注意：GPT 项必须是 128 字节，长度不对会让所有项整体错位")
        elif (gs, ge) != (s, e):
            bad(f"分区{i+1}({name}) 区间 = {gs}..{ge}，应为 {s}..{e}")
        else:
            found.append(nm)
            ok(f"分区{i+1} {name}: GUID 正确, LBA {gs}..{ge}, 名称 {nm!r}")
    # 分区项名非空说明 PartitionName 字段确实被写了（而不是靠后面的垃圾字节）
    for nm in found:
        if not nm.strip():
            bad("某个 GPT 分区项的名称为空 —— 128 字节项很可能被截短成 64 字节")
            break

    print("[4] GPT 备份头 / 备份表")
    bak_hdr = img[(DISK_SECTORS - 1) * SECTOR:DISK_SECTORS * SECTOR]
    bak_tbl_lba = DISK_SECTORS - 33
    bak_tbl = img[bak_tbl_lba * SECTOR:(bak_tbl_lba + 32) * SECTOR]
    check(bak_hdr[0:8] == b"EFI PART", "备份头签名", "备份头签名错误")
    gpt_crc_ok(bak_hdr, "备份头")
    check(struct.unpack_from("<Q", bak_hdr, 24)[0] == DISK_SECTORS - 1,
          "备份头 MyLBA 指向末扇区", "备份头 MyLBA 错误")
    check(struct.unpack_from("<Q", bak_hdr, 32)[0] == 1,
          "备份头 AlternateLBA = 1", "备份头 AlternateLBA 错误")
    check(struct.unpack_from("<Q", bak_hdr, 72)[0] == bak_tbl_lba,
          f"备份头 PartitionEntryLBA = {bak_tbl_lba}", "备份头 PartitionEntryLBA 错误")
    check(bak_hdr[56:72] == h[56:72], "主/备份 DiskGUID 一致（固件会比对）",
          "主/备份 DiskGUID 不一致 —— 固件可能判 GPT 损坏")
    check(bak_tbl == tbl, "主/备份分区表逐字节一致", "主/备份分区表不一致")


# ------------------------------------------------------- G5/G6 ReyNux 镜像头
def v_reynuxhdr(img):
    print("[5] ReyNux 镜像头 (LBA 2048)")
    h = img[HDR_LBA * SECTOR:HDR_LBA * SECTOR + 512]
    check(h[0:6] == b"REYNUX", 'magic "REYNUX"', "magic 错误")
    ver = struct.unpack_from("<I", h, 8)[0]
    klba = struct.unpack_from("<I", h, 0x0C)[0]
    ksec = struct.unpack_from("<I", h, 0x10)[0]
    ilba = struct.unpack_from("<I", h, 0x14)[0]
    isec = struct.unpack_from("<I", h, 0x18)[0]
    entry = struct.unpack_from("<Q", h, 0x20)[0]
    lphys = struct.unpack_from("<Q", h, 0x28)[0]
    check(ver == 1, f"version = {ver}", f"version = {ver}，期望 1")
    check(klba == KERNEL_LBA, f"kernel_lba = {klba}", f"kernel_lba = {klba}")
    check(ilba == INITRD_LBA, f"initrd_lba = {ilba}", f"initrd_lba = {ilba}")
    check(entry == 0xFFFFFFFF80100000, f"entry = {entry:#x} (内核 VMA)",
          f"entry = {entry:#x}，与链接地址不符")
    check(lphys == 0x100000, f"load_phys = {lphys:#x} (1MB)",
          f"load_phys = {lphys:#x}")
    check(ilba >= ESP_LBA + ESP_SECTORS,
          f"initrd LBA {ilba} 在 ESP 之后({ESP_LBA + ESP_SECTORS})",
          f"initrd LBA {ilba} 与 ESP({ESP_LBA}..{ESP_LBA + ESP_SECTORS - 1}) 重叠 —— 会互相覆盖")
    # GPT 第 4 项（initrd）与头字段自洽（mkimage 写表，头也是它写的，两边必须一致）
    ent = img[2 * SECTOR + 3 * 128: 2 * SECTOR + 4 * 128]
    gs = struct.unpack_from("<Q", ent, 32)[0]
    ge = struct.unpack_from("<Q", ent, 40)[0]
    iend = INITRD_LBA + max(isec, 1) - 1
    check((gs, ge) == (INITRD_LBA, iend),
          f"GPT initrd 项区间 {gs}..{ge} 与头字段一致",
          f"GPT initrd 项区间 {gs}..{ge}，应为 {INITRD_LBA}..{iend}")
    return ksec, isec


def v_payload(img, ksec, isec):
    print("[6] 内核 / initrd / stage2 载荷")
    for name, lba, path, nsec in [
        ("stage2", STAGE2_LBA, "stage2.bin", None),
        ("kernel", KERNEL_LBA, "reynux.bin", ksec),
        ("initrd", INITRD_LBA, "initrd.tar", isec),
    ]:
        p = os.path.join(BUILD, path)
        if not os.path.exists(p):
            bad(f"{name}: 找不到 {path}")
            continue
        want = open(p, "rb").read()
        off = lba * SECTOR
        got = img[off:off + len(want)]
        if got != want:
            bad(f"{name}: LBA {lba} 处内容与 {path} 不一致")
        elif nsec is not None and nsec * SECTOR < len(want):
            bad(f"{name}: 头里声明 {nsec} 扇区 < 实际 {len(want)} 字节")
        else:
            ok(f"{name}: LBA {lba}, {len(want)} 字节, 内容一致")


# ------------------------------------------------------------------- G7 ESP
def v_esp(img):
    print("[7] ESP (FAT16)")
    base = ESP_LBA * SECTOR
    bpb = img[base:base + 512]
    check(bpb[510:512] == b"\x55\xAA", "引导扇区签名", "引导扇区缺 0x55AA")
    fmt = bpb[54:62]
    check(fmt.startswith(b"FAT16"), f'FS 类型 "{fmt.decode(errors="replace").strip()}"',
          f'FS 类型 "{fmt.decode(errors="replace").strip()}" 不是 FAT16')
    bps = struct.unpack_from("<H", bpb, 11)[0]
    spc = bpb[13]
    nres = struct.unpack_from("<H", bpb, 14)[0]
    nfat = bpb[16]
    root_entries = struct.unpack_from("<H", bpb, 17)[0]
    tot16 = struct.unpack_from("<H", bpb, 19)[0]
    spf = struct.unpack_from("<H", bpb, 22)[0]
    tot32 = struct.unpack_from("<I", bpb, 32)[0]
    check(bps == 512, f"BytesPerSector = {bps}", f"BytesPerSector = {bps}")
    check(nres >= 1, f"ReservedSectors = {nres}", "ReservedSectors = 0")
    check(nfat >= 1, f"NumFATs = {nfat}", f"NumFATs = {nfat}")
    check(spc in (1, 2, 4, 8, 16), f"SectorsPerCluster = {spc}", f"异常 SPC = {spc}")
    if not check(spf != 0 and root_entries != 0,
                 f"FATSize16 = {spf}, RootEntryCount = {root_entries}（FAT16 布局）",
                 f"FATSize16 = {spf}, RootEntryCount = {root_entries}"
                 " —— 这不是 FAT16 布局（FAT32 才用 RootCluster）"):
        return
    total = tot16 or tot32
    check(total <= ESP_SECTORS, f"BPB TotalSectors = {total} <= 分区 {ESP_SECTORS}",
          f"BPB TotalSectors = {total} > 分区 {ESP_SECTORS}")

    # FAT16：根目录是紧跟在 FAT 之后的**固定区**，不走簇链。
    # 子目录才在数据区里按簇分配。
    fat_off = base + nres * bps
    root_off = base + (nres + nfat * spf) * bps
    root_bytes = root_entries * 32
    data_off = root_off + root_bytes
    cluster_bytes = spc * bps

    # 数据区起始簇号（FAT16 为 2，簇号 -> 数据区偏移）
    def cluster_off(cl):
        return data_off + (cl - 2) * cluster_bytes

    def parse_dir(raw):
        out = []
        for i in range(0, len(raw) - 31, 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                continue
            attr = e[11]
            if attr & 0x0F == 0x0F:      # LFN 项
                continue
            low = struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            out.append((e[0:11], attr, low, size))
        return out

    def nm(rec):
        n = rec[0]
        base_n = n[0:8].decode("latin1").rstrip()
        ext = n[8:11].decode("latin1").rstrip()
        return base_n + ("." + ext if ext else "")

    check(bpb[510:512] == b"\x55\xAA", "引导扇区签名", "引导扇区缺 0x55AA")
    entries = parse_dir(img[root_off:root_off + root_bytes])
    names = [nm(e) for e in entries]
    if "EFI" not in names:
        bad(f"根目录缺 EFI 目录（现有: {names}）")
        return
    ok(f"根目录含 {len(entries)} 项: {names}")

    efi_cl = entries[names.index("EFI")][2]
    if not check(2 <= efi_cl < 0xFFF0, f"EFI/ 起始簇 = {efi_cl}", f"EFI/ 簇号 {efi_cl} 非法"):
        return
    sub = parse_dir(img[cluster_off(efi_cl):cluster_off(efi_cl) + cluster_bytes])
    subnames = [nm(s) for s in sub]
    if "BOOT" not in subnames:
        bad(f"EFI/ 下缺 BOOT 目录（现有: {subnames}）")
        return
    ok(f"EFI/ 含: {subnames}")

    boot_cl = sub[subnames.index("BOOT")][2]
    files = parse_dir(img[cluster_off(boot_cl):cluster_off(boot_cl) + cluster_bytes])
    fnames = [nm(f) for f in files]
    if "BOOTX64.EFI" not in fnames:
        bad(f"EFI/BOOT/ 下缺 BOOTX64.EFI（现有: {fnames}）")
        return
    ok(f"EFI/BOOT/ 含: {fnames}")

    frec = files[fnames.index("BOOTX64.EFI")]
    fsize, fcl = frec[3], frec[2]
    want = open(os.path.join(BUILD, "uefi.efi"), "rb").read()
    check(fsize == len(want), f"BOOTX64.EFI 目录项大小 = {fsize}",
          f"BOOTX64.EFI 目录项大小 = {fsize}，实际 {len(want)}")
    got = img[cluster_off(fcl):cluster_off(fcl) + len(want)]
    check(got == want, "BOOTX64.EFI 内容与 build/uefi.efi 一致",
          "BOOTX64.EFI 内容不一致")

    # 多个 FAT 副本必须逐字节一致（驱动可能读任意一份）
    if nfat >= 2:
        fat1 = img[fat_off:fat_off + spf * bps]
        fat2 = img[fat_off + spf * bps:fat_off + 2 * spf * bps]
        check(fat1 == fat2, f"FAT1/FAT2 两个副本一致 ({spf} 扇区)",
              "FAT1/FAT2 不一致 —— 读第二份的驱动会看到空簇链")


# --------------------------------------------------------- G8 UEFI PE 结构
def v_pe():
    print("[8] UEFI 载荷 PE32+ 结构（固件解析用）")
    p = os.path.join(BUILD, "uefi.efi")
    if not os.path.exists(p):
        bad("找不到 build/uefi.efi")
        return
    d = open(p, "rb").read()
    check(d[0:2] == b"MZ", "DOS 头 MZ", "缺 MZ")
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    check(d[pe:pe + 4] == b"PE\0\0", f"PE 签名 @0x{pe:X}", "PE 签名错误")
    mach = struct.unpack_from("<H", d, pe + 4)[0]
    check(mach == 0x8664, "Machine = x86_64", f"Machine = {mach:#x}")
    nsec = struct.unpack_from("<H", d, pe + 6)[0]
    optsz = struct.unpack_from("<H", d, pe + 20)[0]
    chars = struct.unpack_from("<H", d, pe + 22)[0]
    check(optsz == 240, f"SizeOfOptionalHeader = {optsz} (PE32+)",
          f"SizeOfOptionalHeader = {optsz}，PE32+ 应为 240")
    check(bool(chars & 0x0002), "IMAGE_FILE_EXECUTABLE_IMAGE 已置",
          "未置 EXECUTABLE_IMAGE")
    # RELOCS_STRIPPED = 0x0001。EDK2 BasePeCoff.c 的规则：
    # 若该位为 1 且 ImageBase != 实际加载地址，直接拒绝加载。
    # 我们用 ImageBase=0 的可重定位映像，所以这一位必须是 0。
    check(not (chars & 0x0001),
          "IMAGE_FILE_RELOCS_STRIPPED 未置（配合 ImageBase=0 才能被固件重定位加载）",
          "RELOCS_STRIPPED 已置 —— ImageBase=0 时 EDK2 会拒绝加载")
    opt = pe + 24
    magic = struct.unpack_from("<H", d, opt)[0]
    check(magic == 0x20B, f"OptionalHeader Magic = {magic:#x} (PE32+)",
          f"OptionalHeader Magic = {magic:#x}，应为 0x20B")
    ib = struct.unpack_from("<Q", d, opt + 24)[0]
    secalign = struct.unpack_from("<I", d, opt + 32)[0]
    filealign = struct.unpack_from("<I", d, opt + 36)[0]
    sizeofimg = struct.unpack_from("<I", d, opt + 56)[0]
    check(ib == 0, f"ImageBase = {ib:#x}（可重定位）", f"ImageBase = {ib:#x}")
    check(secalign == 0x1000, f"SectionAlignment = {secalign:#x}",
          f"SectionAlignment = {secalign:#x}")
    check(filealign in (0x200, 0x1000), f"FileAlignment = {filealign:#x}",
          f"FileAlignment = {filealign:#x} 不是 0x200/0x1000")
    # SizeOfImage 是**内存**映像大小（>= 文件大小是正常的），应等于
    # 最后一个节的 VA + 对齐(VirtualSize)。跟文件大小比是错的判据。
    need = 0
    for i in range(nsec):
        s = pe + 24 + optsz + i * 40
        va = struct.unpack_from("<I", d, s + 12)[0]
        vsz = struct.unpack_from("<I", d, s + 8)[0]
        need = max(need, va + ((vsz + secalign - 1) & ~(secalign - 1)))
    check(sizeofimg >= need, f"SizeOfImage = {sizeofimg:#x} >= 各节末端 {need:#x}",
          f"SizeOfImage = {sizeofimg:#x} < 各节末端 {need:#x} —— 节数据会被截断")
    check(sizeofimg % secalign == 0,
          f"SizeOfImage = {sizeofimg:#x} 页对齐", f"SizeOfImage = {sizeofimg:#x} 未对齐")
    # 数据目录 5 = BASERELOC
    reloc_rva, reloc_sz = struct.unpack_from("<II", d, opt + 112 + 5 * 8)
    check(reloc_sz > 0, f"BASERELOC 目录存在 (rva={reloc_rva:#x} size={reloc_sz})",
          "BASERELOC 目录为空 —— ImageBase=0 会加载失败")

    # 节表：名字必须正好 8 字节
    names = []
    for i in range(nsec):
        s = pe + 24 + optsz + i * 40
        nm = d[s:s + 8]
        vsz = struct.unpack_from("<I", d, s + 8)[0]
        va = struct.unpack_from("<I", d, s + 12)[0]
        rawsz = struct.unpack_from("<I", d, s + 16)[0]
        rawoff = struct.unpack_from("<I", d, s + 20)[0]
        names.append(nm.rstrip(b"\0").decode("latin1"))
        if vsz == 0 and rawsz == 0:
            bad(f"节{i+1} 名 {names[-1]!r} 的 VirtualSize/RawSize 全 0 —— 节表错位")
        elif rawoff + rawsz > len(d):
            bad(f"节{i+1} {names[-1]!r} 原始数据越界 (off={rawoff:#x}+{rawsz:#x})")
    check(nsec >= 2, f"NumberOfSections = {nsec} ({names})",
          f"NumberOfSections = {nsec}，应 >= 2")
    ep = struct.unpack_from("<I", d, opt + 16)[0]
    inside = any(
        struct.unpack_from("<I", d, pe + 24 + optsz + i * 40 + 12)[0]
        <= ep < struct.unpack_from("<I", d, pe + 24 + optsz + i * 40 + 12)[0]
        + max(struct.unpack_from("<I", d, pe + 24 + optsz + i * 40 + 8)[0], 1)
        for i in range(nsec))
    check(inside, f"EntryPoint RVA {ep:#x} 落在某个节内",
          f"EntryPoint RVA {ep:#x} 不在任何节内")


def v_iso():
    """校验 build/reynux.iso：ISO9660 + El Torito 两条启动条目 + 内嵌内核字节一致。

    这里刻意不按"平台 ID 字段"去认条目 —— El Torito 的条目/分区头字节 1
    高低半字节含义容易记反。改成按**映像内容**判断：开头是 FAT BPB 的就是
    UEFI 映像，否则是 BIOS 映像（其内部 0x2000 处应有 REYNUX 头）。
    两条都认到、且各自内嵌的内核与 build/reynux.bin 逐字节一致，才算通过。
    """
    isop = os.path.join(BUILD, ISO_NAME)
    if not os.path.exists(isop):
        print(f"\n[iso] build/{ISO_NAME} 不存在，跳过 ISO 校验")
        return
    iso = open(isop, "rb").read()
    print(f"\n=== ISO 校验: {isop} ({len(iso)} 字节, {len(iso)//2048} 个 2048B 扇区) ===\n")

    nsec_iso = len(iso) // 2048
    check(len(iso) % 2048 == 0, "ISO 大小是 2048 的整数倍",
          f"ISO 大小 {len(iso)} 不是 2048 的整数倍")

    def sec(n):
        return iso[n * 2048:(n + 1) * 2048]

    pvd = sec(16)
    check(pvd[0] == 1 and pvd[1:6] == b"CD001" and pvd[6] == 1,
          "扇区 16 是 Primary Volume Descriptor (CD001)", "扇区 16 不是合法 PVD")

    brvd = sec(17)
    check(brvd[0] == 0 and brvd[1:6] == b"CD001",
          "扇区 17 是 Boot Record Volume Descriptor", "扇区 17 不是 Boot Record VD")
    check(brvd[7:30] == b"EL TORITO SPECIFICATION",
          "Boot Record VD 声明 El Torito 规范", "Boot Record VD 缺少 El Torito 标识")

    cat_lba = struct.unpack_from("<I", brvd, 0x47)[0]
    check(0 < cat_lba < nsec_iso, f"引导目录位于 LBA {cat_lba}（在范围内）",
          f"引导目录 LBA {cat_lba} 越界")

    cat = sec(cat_lba)
    check(cat[0] == 1 and cat[1] == 0 and cat[0x1E:0x20] == b"\x55\xAA",
          "引导目录校验项通过（header id 1 / 平台 x86 / 0x55AA）",
          "引导目录校验项不合法")

    kernel = open(os.path.join(BUILD, "reynux.bin"), "rb").read()
    kinds = {}
    i = 0x20
    while i + 32 <= 2048:
        hdr_id = cat[i]
        if cat[i:i + 32] == b"\0" * 32:
            break                       # 目录条目列表结束（其余填 0）
        if hdr_id in (0x90, 0x91):  # 段头（0x90 后面还有段 / 0x91 最后一段）：
            i += 32                     # 段头本身不是引导条目，跳过看下一条
            continue
        if hdr_id not in (0x88, 0x00):
            break
        media_type = cat[i + 1] & 0x0F
        rba = struct.unpack_from("<I", cat, i + 8)[0]
        nsec = struct.unpack_from("<H", cat, i + 6)[0]
        i += 32
        if media_type != 0:
            bad(f"引导条目 media type = {media_type}（应为 0 = 无仿真）")
            continue
        if not (0 < rba < nsec_iso):
            bad(f"引导映像 RBA {rba} 越界")
            continue
        off = rba * 2048
        # El Torito 的扇区计数字段单位是 **512B 虚拟扇**（不是 2048B CD 扇）。
        # 批9 实锤：之前按 2048 乘，UEFI 条目（0xFFFF 扇）会读出 128MB"映像"；
        # 而真正的坑是条目里 16 位字段装不下 65536 —— mkisofs 把 65536 扇的
        # 卷溢出截断成 0，img 切出 0 字节报"太短"。根因修在 mkiso.py 的
        # EFI_FAT_SECTORS（65535 = 恰好装满字段），这里保持按规范 ×512。
        img = iso[off:off + nsec * 512]
        if len(img) < 512:
            bad(f"引导映像 (RBA {rba}) 太短（条目声明 {nsec} 个 512B 扇）")
            continue

        is_fat = img[510:512] == b"\x55\xAA" and b"FAT" in img[54:62]
        if is_fat:
            # EFI 映像：FAT 卷 + 9MB 处的 REYNUX payload
            kind = "UEFI"
            p = 0x900000
            m = img[p:p + 8] if len(img) >= p + 8 else b""
            check(m == b"REYNUX\0\0",
                  f"UEFI 引导映像 (RBA {rba}) 的 payload 在偏移 {p:#x} 命中 REYNUX",
                  f"UEFI 引导映像 (RBA {rba}) 的 payload 缺失（读到 {m!r}）")
            hdr = img[p:p + 512]
            koff = p + 2048                      # 内核在 payload 内 2048 对齐
            src = img
        else:
            kind = "BIOS"
            m = img[0x2000:0x2008]
            check(m == b"REYNUX\0\0",
                  f"BIOS 引导映像 (RBA {rba}) 的镜像头在偏移 0x2000 命中 REYNUX",
                  f"BIOS 引导映像 (RBA {rba}) 缺少镜像头（读到 {m!r}）")
            hdr = img[0x2000:0x2200]
            # **内核不在引导映像里，别照着老布局去 0x2200 找。**
            # biosboot.img 现在只有 stage2(8192B) + 镜像头(512B) = 8704B：内核由
            # stage2 按头字段 HDR_OFF_KERNEL_LBA 从**光盘本体**读进来，这样引导
            # 映像才能小到不占用多余的 CD 扇区。所以要查内核内容，就得拿头里的
            # CD LBA（2048B 单位）回到 ISO 上定位。
            # 之前这里保留着"0x2200 起就是内核"的旧假设，结果是校验器自己报
            # 假失败 —— 比漏报更贵的是它会让人去改一个本来就正确的东西。
            klba = struct.unpack_from("<I", hdr, 0x0C)[0]
            koff = klba * 2048
            src = iso
            if not (0 < klba < nsec_iso):
                bad(f"BIOS 头里的内核 CD LBA {klba} 越界")
        if hdr[:8] == b"REYNUX\0\0":
            ksect = struct.unpack_from("<I", hdr, 0x10)[0]
            kbytes = ksect * SECTOR
            got = src[koff:koff + len(kernel)]
            check(got == kernel,
                  f"{kind} 引导映像内嵌的内核与 build/reynux.bin 逐字节一致"
                  f"（{len(kernel)} 字节, 头声明 {ksect} 扇区）",
                  f"{kind} 引导映像内嵌的内核与 build/reynux.bin 不一致")
            check(kbytes >= len(kernel),
                  f"{kind} 头声明的内核长度 {kbytes} >= 实际 {len(kernel)}",
                  f"{kind} 头声明的内核长度 {kbytes} < 实际 {len(kernel)}")
            kinds[kind] = rba
    check(set(kinds) == {"BIOS", "UEFI"},
          f"El Torito 同时提供 BIOS 与 UEFI 两条启动路径（RBA {kinds}）",
          f"引导条目不全：只找到 {sorted(kinds) or '无'}")


def v_delivery_purity():
    """交付纯净性。

    为什么需要这一项：`REYNUX_TESTS=1` 的调试构建和交付构建共用同一个
    build/ 目录、同一个 initrd.tar 文件名。人在两种构建之间来回切的时候，
    只要有一次忘了把 ISO 重出一遍，"交付物里就混进了测试程序"这件事
    不会报任何错 —— 系统照样启动、照样能跑，只是发行版清单不再诚实。
    用户的硬要求是"交付物里绝不含源码"，而诚实的清单是同一个纪律的另一半。
    所以这里不是"检查某个文件名"，而是断言两条规则：
      A. 没有任何源码扩展名（.c/.h/.asm/.py/.ld/...）
      B. 没有 REYNUX_TESTS 门控的验收程序
    """
    print("\n=== 交付纯净性 ===")
    tar_path = os.path.join(BUILD, "initrd.tar")
    if not os.path.exists(tar_path):
        bad("initrd.tar 不存在，无法校验交付纯净性")
        return
    import tarfile
    with tarfile.open(tar_path) as t:
        names = [m.name for m in t.getmembers() if m.isfile()]

    src_ext = (".c", ".h", ".asm", ".py", ".ld", ".s", ".inc", ".mk", ".sh")
    src = [n for n in names if n.lower().endswith(src_ext)]
    check(not src, "initrd 里没有源码文件",
          "initrd 里混进了源码: " + "; ".join(src[:6]) +
          (f" (共 {len(src)})" if len(src) > 6 else ""))

    # 验收程序表 —— 和 build_reyai.py 的 TEST_PROGRAMS 一一对应。
    # 名字故意写死在这里：如果 build_reyai.py 新增了验收程序却忘了同步，
    # 这一项会失效，而"两个地方各写一遍"正是下面 v_version() 说的漂移源。
    # 折中办法是让 build_reyai.py 把 TEST_PROGRAMS 也导出一份清单文件，
    # 这里读清单；但在那之前，写死 + 注释比"自动发现"更不容易骗过人。
    tests = ["bin/sigcatch", "bin/crash"]
    found = [n for n in names if n in tests]
    check(not found, "initrd 里没有验收程序（交付构建）",
          "initrd 里混进了验收程序: " + "; ".join(found) +
          " —— 这是一次 REYNUX_TESTS 调试构建，别当成交付物")
    print(f"        (initrd 条目 {len(names)} 个，其中 bin/ 下 "
          f"{sum(1 for n in names if n.startswith('bin/'))} 个)")


def v_version():
    """版本标识一致性。

    为什么值得单独校验：8.1 -> 8.2 那次，机械替换只认 "8.1" / "ReyaiOS 8.1"
    这类连续写法，而横幅 ASCII-art 里写的是 "8 . 1"（带空格），于是新版
    开机横幅上仍然印着 8.1 —— 静态检查和构建**都是绿的**，只有真机截图
    才看得出来。凡是"同一个事实在多个文件里各写一遍"的地方都会这样漂移，
    所以这里把"写几遍"变成"构建期必须一致"。

    同时确认 build/etc/issue 与 tools/banner.py 的当前输出逐字节相同：
    那两份分别是正常路径和内建兜底，必须说同样的话。
    """
    print("\n=== 版本标识一致性 ===")
    # 批10 起：显示名 = VERSION+EDITION 无缝拼接（如 "10" + "plus" -> "10plus"），
    # 所以这里比对的是**显示名**：build_reyai.py 与 rey.h 各拼自己的
    # VERSION/EDITION，banner.py 的 banner_lines 默认参数本身就是显示名。
    def _pair(text, ver_pat, ed_pat, ed_default=""):
        i = text.find(ver_pat)
        if i < 0:
            return None
        j = text.find('"', i + len(ver_pat))
        v = text[i + len(ver_pat):j]
        e = ed_default
        if ed_pat:
            k = text.find(ed_pat)
            if k >= 0:
                m = text.find('"', k + len(ed_pat))
                e = text[k + len(ed_pat):m]
        return v + e

    def _simple(text, pat):
        i = text.find(pat)
        if i < 0:
            return None
        j = text.find('"', i + len(pat))
        return text[i + len(pat):j]

    br = open(os.path.join(ROOT, "build_reyai.py"), encoding="utf-8").read()
    rh = open(os.path.join(ROOT, "user", "lib", "rey.h"), encoding="utf-8").read()
    bn = open(os.path.join(ROOT, "tools", "banner.py"), encoding="utf-8").read()
    disp = {
        "build_reyai.py": _pair(br, 'VERSION = "', 'EDITION = "'),
        "user/lib/rey.h": _pair(rh, 'REYAI_VERSION     "', 'REYAI_EDITION     "'),
        "tools/banner.py": _simple(bn, 'def banner_lines(version="'),
    }
    vers = set()
    for name, v in disp.items():
        if v is None:
            bad(f"{name} 里找不到版本标记")
            continue
        vers.add(v)
        ok(f"{name} 版本显示名 = {v}")

    # 交付源码里不允许再有旧版本标识残留（历史引语除外）
    codepaths = []
    for dirpath, dirnames, filenames in os.walk(ROOT):
        dirnames[:] = [d for d in dirnames
                       if d not in ("build", ".git", "__pycache__", "node_modules")]
        for fn in filenames:
            if os.path.splitext(fn)[1].lower() in (
                    ".py", ".c", ".h", ".asm", ".inc", ".md"):
                codepaths.append(os.path.join(dirpath, fn))
    stale = []
    me = os.path.abspath(__file__)
    for p in codepaths:
        # 不扫自己：本文件里出现的旧版本号只有两种可能 —— STALE_PATTERNS 的
        # 模式字面量，以及解释这条规则的注释。扫自己只会一直误报。
        if os.path.abspath(p) == me:
            continue
        try:
            text = open(p, encoding="utf-8").read()
        except (OSError, UnicodeDecodeError):
            continue
        for ln, line in enumerate(text.split("\n"), 1):
            if any(h in line for h in ("反馈", "你没有标识", "原 issue", "ReyNux1.0")):
                continue                      # 历史引语：允许出现旧版本号
            if "STALE-OK" in line:
                continue                      # 显式豁免：说明/检测器自身的引例
            for pat in STALE_PATTERNS:
                if pat in line:
                    stale.append(f"{os.path.relpath(p, ROOT)}:{ln} 残留 {pat!r}")
    check(not stale, "源码里没有旧版本标识残留", "旧版本标识残留: " + "; ".join(stale[:4]))

    check(len(vers) == 1, f"三处版本号一致（{sorted(vers)[0] if vers else '?'}）",
          "版本号不一致: " + repr(sorted(vers)))

    # /etc/issue 与 tools/banner.py 输出必须逐字节相同
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    try:
        import banner as _b
        # 与 build_reyai.py 写 /etc/issue 完全相同的实参 —— 比对端必须
        # 复刻生产端的调用，否则永远比的是两份不同实参的产物（批9 实锤）。
        want = _b.banner_text(**_b.shipped_kwargs())
    except Exception as e:                          # noqa: BLE001
        bad(f"无法调用 tools/banner.py：{e}")
        return
    issue = os.path.join(BUILD, "etc", "issue")
    if os.path.exists(issue):
        got = open(issue, encoding="utf-8").read()
        check(got == want, "build/etc/issue 与 tools/banner.py 输出一致",
              "build/etc/issue 与 tools/banner.py 输出不一致")
    else:
        bad("build/etc/issue 不存在（先构建）")


def v_core_version():
    """内核版本标识必须与 tools/banner.py 的 CORE_VERSION 一致。

    v4.1 实锤：v4 相对 v3 只新增数据文件，kmain 横幅、SYS_GETINFO、
    REYAI_KERNEL、UEFI loader、userland init 与 /etc/issue 里仍全是 3.0/2.0；
    而 STALE_PATTERNS 只认 8.1 与 v0.1 形态，升版漏改一项都不会红。
    所以把「当前内核版本」收敛成 CORE_VERSION 单一数据源，逐站点核对：
    找不到标识、或标识不是当前版本，都算失败。正则只匹配标识串形态，
    注释里「ReyNux 3.0：新增 statx」这类历史功能标记不受影响。
    """
    print("\n=== 内核版本标识一致性（升版漏改防线）===")
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    try:
        import banner as _b
        core = _b.CORE_VERSION
    except Exception as e:                          # noqa: BLE001
        bad(f"无法读取 tools/banner.py 的 CORE_VERSION：{e}")
        return
    if not re.fullmatch(r"[0-9]+\.[0-9]+[A-Za-z]?", str(core)):
        bad(f"CORE_VERSION 格式不对：{core!r}")
        return
    ok(f"单一数据源 CORE_VERSION = {core}")

    sites = {
        "kernel/kmain.c":    r"ReyNux core v([0-9]+\.[0-9]+[A-Za-z]?)",
        "kernel/syscall.c":  r'"ReyNux v([0-9]+\.[0-9]+[A-Za-z]?)',
        "user/lib/rey.h":    r'REYAI_KERNEL\s+"ReyNux ([0-9]+\.[0-9]+[A-Za-z]?)"',
        "boot/uefi.asm":     r"ReyNux UEFI loader v([0-9]+\.[0-9]+[A-Za-z]?)",
        "user/init.c":       r"ReyNux userland init v([0-9]+\.[0-9]+[A-Za-z]?)",
        "user/init/init.c":  r"ReyNux core v([0-9]+\.[0-9]+[A-Za-z]?)",
        "tools/banner.py":   r'CORE_VERSION\s*=\s*"([0-9]+\.[0-9]+[A-Za-z]?)"',
    }
    for rel, pat in sites.items():
        p = os.path.join(ROOT, *rel.split("/"))
        try:
            text = open(p, encoding="utf-8").read()
        except (OSError, UnicodeDecodeError) as e:
            bad(f"{rel} 读不到：{e}")
            continue
        found = re.findall(pat, text)
        if not found:
            bad(f"{rel} 找不到内核版本标识（检查器与源码脱节）")
        elif any(v != core for v in found):
            bad(f"{rel} 版本标识残留 {sorted(set(found))}，应为 {core}")
        else:
            ok(f"{rel} 内核标识 = v{core}")

    # 发行版构建不许再写死 core 实参：写死一次，升版时 /etc/issue 就会
    # 和 banner.py / init.c 的兜底各说各话（批9 同款漂移）。
    try:
        br = open(os.path.join(ROOT, "build_reyai.py"), encoding="utf-8").read()
        check(not re.search(r"""\bcore\s*=\s*["'][0-9]""", br),
              "build_reyai.py 未写死 core 版本（统一走 shipped_kwargs）",
              "build_reyai.py 写死了 core 版本实参，会与 banner.py 漂移")
    except (OSError, UnicodeDecodeError) as e:
        bad(f"build_reyai.py 读不到：{e}")


def v_stage2():
    """stage2 的**设备无关性**——结构性回归防线。

    为什么值得单独查：8.1 那个 bug 不在"某个函数写错了"，而在"引导器知道
    介质挂在哪条总线上"这个**架构选择**。它不会让任何单元测试变红，只有
    换一台虚拟机（或换一个插槽）才会暴露 —— 原来那套自动化测试恰好把光驱
    挂在 ide1:0，正好是硬编码假设成立的那一种接法，所以一路全绿。
    把"不许再出现 ATA/ATAPI 端口常量"变成构建期断言，比事后靠人眼审代码可靠。
    """
    print("\n=== stage2 设备无关性（结构性防线）===")
    # 旧实现的端口选择指令：mov dx, imm16
    banned = {
        bytes.fromhex("ba7001"): "mov dx,0x170（ATAPI secondary master）",
        bytes.fromhex("ba7603"): "mov dx,0x376（ATAPI 控制口）",
        bytes.fromhex("baf001"): "mov dx,0x1F0（ATA primary master）",
        bytes.fromhex("baf701"): "mov dx,0x1F7（ATA 状态口）",
    }
    # GDT 0x28：16 位代码段（D=0）。清 CR0.PE 之前必须先把 CS 换成它，
    # 否则回到实模式时 CS.D 仍为 1，后续 16 位指令全部错位。
    dq16 = bytes.fromhex("ffff0000009a8f00")
    for label, name in (("磁盘变体", "stage2.bin"), ("光盘变体", "stage2_iso.bin")):
        p = os.path.join(BUILD, name)
        if not os.path.exists(p):
            bad(f"{name} 不存在（先构建）")
            continue
        b = open(p, "rb").read()
        check(len(b) == 4096,
              f"{label} {name} 恰好 4096 字节（MBR 只读 8 扇区，超了会静默截断）",
              f"{label} {name} 大小 {len(b)} != 4096")
        hits = [d for pat, d in banned.items() if pat in b]
        check(not hits, f"{label} 不含硬编码 ATA/ATAPI 端口选择",
              f"{label} 仍含硬编码端口: {'; '.join(hits)}")
        check(b.count(b"\xb4\x42") >= 1 and b.count(b"\xcd\x13") >= 2,
              f"{label} 用 INT 13h 扩展读（AH=42h + 多次 int 0x13）",
              f"{label} 找不到 INT 13h 扩展读的机器码")
        check(dq16 in b, f"{label} 含 GDT 0x28（16 位代码段 D=0，回实模式专用）",
              f"{label} 缺少 GDT 0x28 描述符（回实模式会踩 CS.D 的坑）")
        # "不许有裸 hlt" 这条**不能**靠扫机器码：0xEB 0xF4（jmp short $-12）
        # 也含 F4，实测就在 serial32.inc 的循环里，会误报。源码级判据才准，
        # 见下面 _check_no_bare_hlt()。这里只做正向断言：失败路径确实用了
        # sti;hlt（FB F4）。
        check(b"\xfb\xf4" in b,
              f"{label} 失败路径用 sti;hlt（机器码 FB F4）",
              f"{label} 找不到 sti;hlt —— 停机路径可能退化成裸 hlt")
        check(b.count(b"\xe9") >= 1 and b.count(b"\xea") >= 3,
              f"{label} 含段内与远跳转（载荷循环 + 保护模式往返）",
              f"{label} 缺少预期的跳转指令")

    d = open(os.path.join(BUILD, "stage2.bin"), "rb").read() \
        if os.path.exists(os.path.join(BUILD, "stage2.bin")) else b""
    i = open(os.path.join(BUILD, "stage2_iso.bin"), "rb").read() \
        if os.path.exists(os.path.join(BUILD, "stage2_iso.bin")) else b""
    if d and i:
        check(d != i, "两个 stage2 变体内容不同（ORG 不同，绝不能互换）",
              "两个 stage2 变体内容相同 —— 其中一个装错了变体")

    # 源码级：任何 hlt 前面必须有 sti。
    # 裸 hlt（IF=0 时执行 HLT）就是 VMware 那句"客户机操作系统已禁用 CPU"
    # 的触发条件 —— 它会把真正的原因（屏幕上/串口里的失败信息）盖掉。
    for src in ("boot/mbr.asm", "boot/stage2.asm"):
        path = os.path.join(ROOT, src)
        if not os.path.exists(path):
            bad(f"{src} 不存在")
            continue
        lines = open(path, encoding="utf-8").read().split("\n")
        bare = []
        for n, ln in enumerate(lines):
            if ln.split(";")[0].strip().startswith("hlt"):
                prev = [x.split(";")[0].strip()
                        for x in lines[max(0, n - 3):n]]
                if not any(x.startswith("sti") for x in prev if x):
                    bare.append(n + 1)
        check(not bare, f"{src}：每个 hlt 前面都有 sti",
              f"{src} 第 {bare} 行的 hlt 前没有 sti"
              f"—— VMware 会判成“客户机操作系统已禁用 CPU”")


def v_issue_fallback():
    """init 的内建兜底横幅必须和 /etc/issue 说同样的话。

    为什么值得单独校验：/etc/issue（正常路径）与 user/init/init.c 里的
    DEF_ISSUE（读不到 /etc/issue 时的兜底）是同一段文案的**两份手抄**。
    v_version() 只比了 build/etc/issue 与 tools/banner.py 的输出，兜底那份
    从来没被比过 —— 于是它悄悄漂移了：少了 "(SMART SMP)"、少了 "(~42)"、
    内存还停在 "up to 256 GB"（内核早已支持 512GB）。兜底路径平时不走，一旦
    真走（镜像里缺 /etc/issue）用户看到的就是这份过时文案。
    这个检查就是补上那条一直缺席的比较。
    """
    print("\n=== 内建兜底横幅一致性 ===")
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    try:
        import banner as _b
        import _chk_issue as _ci
    except Exception as e:                          # noqa: BLE001
        bad(f"无法导入 banner/_chk_issue：{e}")
        return
    # 与 build_reyai.py 写 /etc/issue 相同的实参（见 v_version 的同款注释）。
    want = _b.banner_text(**_b.shipped_kwargs())
    try:
        got = _ci.c_strings(_ci.extract(_ci.INIT_C))
    except Exception as e:                          # noqa: BLE001
        bad(f"无法解析 user/init/init.c 的 DEF_ISSUE：{e}")
        return
    check(got == want,
          f"init.c 内建横幅与 banner.py 逐字节一致（{len(want)} 字节）",
          f"init.c 内建横幅与 banner.py 不一致"
          f"（init.c {len(got)} 字节 / banner.py {len(want)} 字节）")


def v_ascii_strings():
    """用户可见的字符串字面量必须是纯 ASCII。

    为什么值得单独校验：VGA 文本模式是 CP437 字库，没有 CJK 字形，
    kernel/console.c 会把非 ASCII 降级成 '?' —— 也就是说中文文案打到屏幕上
    就是一串 '?'。这个坑被踩过很多次（pkg 的安装提示、.rpkg 的元数据、
    安装器的一大段说明），而且**构建和静态检查都是绿的**，只有真机看屏幕
    才发现。所以在这里把"字符串里不许有非 ASCII"变成一条硬检查。
    注释里的中文不受影响（注释根本不进二进制）。

    豁免名单（GUI_PIXEL）是这条规则唯一的例外，理由必须站得住：
    它列出的程序自己光栅化像素（走 SYS_FB_BLIT 直写帧缓冲），自带
    8bpp 覆盖率字模表（user/lib/gui_font.h，含 CJK 子集），**根本不经过
    kernel/console.c 的 CP437 逐字节路径**。对它们来说中文文案是渲染得出来
    的正文，把它当违规删掉反而会让界面退化成拼音 —— 那是把检查器的适用
    范围记错了，不是把代码写错了。
    """
    print("\n=== 用户可见字符串的 ASCII 纯净性 ===")
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    try:
        import _i18n
    except Exception as e:                          # noqa: BLE001
        bad(f"无法导入 tools/_i18n.py：{e}")
        return
    tops = ("user", "kernel", "include", "boot")
    exts = (".c", ".h", ".asm", ".inc")
    # 自绘像素的 GUI 程序：不经内核 CP437 控制台，中文由自带字模渲染。
    # 名单 = 所有 include gui_font.h 的程序（批9 起与实际渲染路径对齐：
    # shell10 是批0f 的 GUI 应用，当年漏登名单造成误报；批10 删 fm10.c，
    # 批10e 删旧 8.8 桌面 desktop.c —— gui 会话真入口是 shell10）。
    GUI_PIXEL = {os.path.join("user", "apps", "shell10.c")}
    offenders = []
    scanned = 0
    for top in tops:
        base = os.path.join(ROOT, top)
        if not os.path.isdir(base):
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d != "__pycache__"]
            for fn in filenames:
                if not fn.lower().endswith(exts):
                    continue
                p = os.path.join(dirpath, fn)
                if os.path.relpath(p, ROOT) in GUI_PIXEL:
                    continue
                try:
                    text = open(p, encoding="utf-8").read()
                except (OSError, UnicodeDecodeError):
                    continue
                scanned += 1
                asm = os.path.splitext(p)[1].lower() in (".asm", ".inc")
                mask = _i18n.comment_mask(text, asm=asm)
                for m in _i18n._litpat(asm).finditer(text):
                    if mask[m.start()]:
                        continue                    # 注释里的引号，不算文案
                    inner = m.group(1) if m.group(1) is not None else m.group(2)
                    if _i18n.has_nonascii(inner):
                        offenders.append("%s:%d" % (
                            os.path.relpath(p, ROOT),
                            text.count("\n", 0, m.start()) + 1))
    check(not offenders,
          f"用户可见字符串全部为 ASCII（扫了 {scanned} 个源文件）",
          "仍有非 ASCII 字符串字面量（VGA 上会显示成 '?'）: "
          + "; ".join(offenders[:8]))


def main():
    global IMG_NAME, ISO_NAME
    import argparse
    ap = argparse.ArgumentParser(description="ReyNux/ReyaiOS 镜像结构校验")
    ap.add_argument("--img", default=IMG_NAME,
                    help=f"build/ 下的磁盘镜像文件名（默认 {IMG_NAME}）")
    ap.add_argument("--iso", default=ISO_NAME,
                    help=f"build/ 下的 ISO 文件名（默认 {ISO_NAME}）")
    args = ap.parse_args()
    IMG_NAME, ISO_NAME = args.img, args.iso

    imgp = os.path.join(BUILD, IMG_NAME)
    if not os.path.exists(imgp):
        print(f"build/{IMG_NAME} 不存在，先构建")
        return 1
    img = open(imgp, "rb").read()
    print(f"=== ReyNux 镜像校验: {imgp} ({len(img)} 字节) ===\n")
    if len(img) != DISK_SECTORS * SECTOR:
        bad(f"镜像大小 {len(img)} != 期望 {DISK_SECTORS*SECTOR}")
    v_mbr(img)
    v_gpt(img)
    ksec, isec = v_reynuxhdr(img)
    v_payload(img, ksec, isec)
    v_esp(img)
    v_pe()
    v_iso()
    v_stage2()
    v_version()
    v_core_version()
    v_issue_fallback()
    v_ascii_strings()
    v_delivery_purity()
    print(f"\n=== 结果: {len(oks)} 项通过, {len(fails)} 项失败 ===")
    if fails:
        print("\n失败项：")
        for f in fails:
            print(f"  - {f}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
