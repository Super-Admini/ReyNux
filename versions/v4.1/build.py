#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyNux Kernel — 构建脚本

调用 NASM（汇编）+ zig cc（C 编译/链接）产出：
  - boot/mbr.bin          BIOS MBR
  - boot/stage2.bin       BIOS stage2
  - boot/uefi.efi         UEFI loader (PE32+)
  - reynux.elf               内核 ELF
  - reynux.bin                内核 flat binary（loader 加载）
  - init.elf / init.bin    用户态 init
  - initrd.tar             initrd（含 /bin/init）
  - disk.img               GPT 磁盘镜像（含双引导）
"""
import os, subprocess, struct, sys, shutil

ROOT = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, ROOT)
import toolchain as _tc                                   # noqa: E402

# 工具链不再写死路径：环境变量 > 相邻 toolchain 目录 > PATH。
# 详见 toolchain.py 的文件头（为什么必须这样：写死路径 = 别人 clone 下来必炸）。
TOOLCHAIN = os.path.join(os.path.dirname(ROOT), "toolchain")
NASM = _tc.nasm()
ZIG = _tc.zig()
ZIG_DIR = os.path.dirname(ZIG)
BUILD = os.path.join(ROOT, "build")
os.makedirs(BUILD, exist_ok=True)

KERN_VMA = 0xFFFFFFFF80100000
KERN_PHYS = 0x100000

# MBR 从 DISK_STAGE2_LBA 读多少个扇区（必须与 boot/mbr.asm 的 STAGE2_SECT 一致）。
# stage2 超过这个长度会被 MBR 静默截断 —— 被截掉的多半是数据段，
# 于是"镜像头魔数比对失败"或"打印乱码"，而磁盘内容本身完全正确。
# build_boot() 会用它做硬断言。改这里时**同时**改 boot/mbr.asm。
STAGE2_SECT = 12
STAGE2_MAX_BYTES = STAGE2_SECT * 512

def rel(p):
    """把绝对路径尽量转成相对 ROOT 的形式。

    NASM 2.16 (Windows) 用 fopen() 打开 `-o` / `-I` 参数里的路径时只认 ANSI，
    当工程位于非 ASCII 目录（例如 <含中文的项目路径>）下，绝对路径会打不开，
    报 "fatal: unable to open output file"。统一改用相对路径即可规避。
    """
    try:
        rp = os.path.relpath(p, ROOT)
    except ValueError:
        return p
    return p if rp.startswith("..") else rp


# 额外的内核编译宏（-D...），由命令行 --cdefine 追加。
#
# 为什么要有这个而不是直接改 cc() 的硬编码列表：诊断用的开关
# （REYNUX_VGA_DUMP、REYNUX_DEBUG）必须能**只在取证那次构建里**打开。
# 写死在列表里就等于永久打开，而永久打开的问题是它会改变被验证对象的
# 二进制 —— "我验的这个镜像"和"我交付的那个镜像"从此不是同一份。
C_DEFINES = []


def add_cdefines(items):
    C_DEFINES.extend(items)

def _newest(paths):
    """这些路径（文件或目录）里最新的修改时间。目录递归取最大。

    相对路径一律锚定到工程根（ROOT），**绝不相对进程 cwd 解析**。
    从别的目录跑 `python D:\\ReyNux3\\build_reyai.py` 时，"kernel/net/net.c"
    这类相对路径在 cwd 下不存在，getmtime 抛 OSError 被下面的 except
    静默吞掉，_newest 返回 0.0，于是所有产物都比"依赖"新而全部 [skip] ——
    构建显示成功，产物却是旧代码。2026-10-07 实锤：net.c/e1000.c 的诊断
    改动没进 reynux.bin，症状是"加了 kprintf 但串口一行都没有"。
    """
    t = 0.0
    for p in paths:
        if p and not os.path.isabs(p):
            p = os.path.join(ROOT, p)
        try:
            if os.path.isdir(p):
                for dp, _dn, fn in os.walk(p):
                    for f in fn:
                        try:
                            t = max(t, os.path.getmtime(os.path.join(dp, f)))
                        except OSError:
                            pass
            elif os.path.exists(p):
                t = max(t, os.path.getmtime(p))
        except OSError:
            pass
    return t


def up_to_date(out, src, deps=()):
    """增量判断：产物比源文件和所有依赖都新就跳过编译。

    依赖列表里必须包含**头文件目录**，不能只看 .c 的 mtime ——
    改了 include/reynux/*.h 而 .c 没动时，只看 .c 会静默地继续用旧对象，
    症状是"改了个结构体成员，行为一点没变"，比编译慢难受得多。
    """
    if os.environ.get("REYNUX_FORCE"):
        return False
    if not os.path.exists(out):
        return False
    return os.path.getmtime(out) > _newest([src] + list(deps))


def run(cmd, cwd=None):
    print("$", " ".join(str(c) for c in cmd), flush=True)
    # encoding/errors 必须显式给：诊断信息会**引用源码行**，而本工程的注释是
    # 中文。默认按系统代码页（cp936）解码时，读 stderr 的那个线程会直接抛
    # UnicodeDecodeError，于是编译失败的真实原因被吞掉、只剩一行无关的
    # threading traceback —— 排查时极具误导性。
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        print("STDOUT:", r.stdout)
        print("STDERR:", r.stderr)
        raise SystemExit(f"command failed: {cmd[0]}")
    return r

def nasm(src, out, fmt="bin", extra=None):
    # 汇编也要看依赖：.asm 里 incbin 别处的产物（ap_blob.asm 就 incbin 了
    # build/ap_trampoline.bin），只比 .c 更不靠谱。这里把 include/ 与
    # 同目录的 bin 产物一起算进依赖。
    deps = ["include", os.path.join(BUILD, "ap_trampoline.bin")]
    if up_to_date(out, src, deps):
        print(f"[skip] {out}")
        return
    run([NASM, "-f", fmt, "-I", "include"] + (extra or []) +
        [rel(src), "-o", rel(out)], cwd=ROOT)

def cc(src, out, extra=None):
    # -mno-sse/-mno-sse2/-mno-mmx：**必须显式给**。
    #   clang 在 x86 目标上其实忽略 -mgeneral-regs-only（它只对 AArch64
    #   生效），所以不给这几个开关时，编译器会用 XMM 实现 16 字节的结构体
    #   清零/拷贝。内核不做 FPU 上下文切换，让内核态完全不碰 XMM 更干净。
    #   注意这只是"减少使用"，真正的硬性要求是在 entry.asm 里打开
    #   CR4.OSFXSR —— 少了它，任何一条 SSE 指令都是 #UD → 三重故障。
    cmd = [ZIG, "cc", "-target", "x86_64-freestanding-none",
           "-mcmodel=kernel", "-mno-red-zone", "-mgeneral-regs-only",
           "-mno-sse", "-mno-sse2", "-mno-mmx", "-mno-3dnow",
           "-ffreestanding", "-fno-stack-protector", "-fno-pic",
           "-fno-builtin", "-O2", "-std=gnu11", "-Wall", "-Wextra",
           "-Wno-unused-parameter", "-Wno-unused-function"]
    cmd += C_DEFINES
    cmd += ["-I", "include",
            "-c", rel(src), "-o", rel(out)]
    if extra: cmd += extra
    # 增量判断必须把 C_DEFINES 算进去。
    # 否则 --cdefine REYNUX_VGA_DUMP 会被静默忽略：所有 .o 都比源码新，
    # 直接 [skip]，产物和上一次一模一样，而你以为打开的那个开关根本没生效。
    # 这类"开关没生效"的错误极其难查 —— 现象是"加了诊断代码但什么也没打出来"，
    # 一般会先怀疑代码逻辑，而不是构建系统。
    if up_to_date(out, src, ["include"]) and not C_DEFINES:
        print(f"[skip] {out}")
        return
    run(cmd, cwd=ROOT)

def link(objs, out, script, entry=None, oformat=None):
    cmd = [ZIG, "cc", "-target", "x86_64-freestanding-none",
           "-nostdlib", "-static", "-no-pie", "-Wl,-T,"+script]
    if entry: cmd += [f"-Wl,-e,{entry}"]
    if oformat: cmd += [f"-Wl,--oformat={oformat}"]
    cmd += [rel(o) for o in objs] + ["-o", rel(out)]
    run(cmd, cwd=ROOT)

def build_boot():
    nasm("boot/mbr.asm", os.path.join(BUILD,"mbr.bin"))
    nasm("boot/stage2.asm", os.path.join(BUILD,"stage2.bin"))
    # ISO 变体：ORG 0x7C00（由 El Torito 直接载入）+ 内核内嵌在 boot image 里，
    # 引导器不做任何磁盘 I/O。见 boot/stage2.asm 顶部与 mkiso.py。
    nasm("boot/stage2.asm", os.path.join(BUILD,"stage2_iso.bin"), extra=["-dREYNUX_ISO=1"])

    # ---- stage2 尺寸硬约束 ------------------------------------------------
    # MBR 只把 stage2 从 DISK_STAGE2_LBA 读 **STAGE2_SECT 个扇区**（见
    # boot/mbr.asm）。stage2.bin 超过这个长度会被**静默截断**：截掉的多半
    # 是数据段（消息字符串、img_magic、dap），于是磁盘启动时表现为
    # "魔数比对失败"或"打印乱码"，而磁盘上的镜像**看起来完全正常**
    # （安装器逐块校验过，确实全搬对了）。
    # 这类故障排查代价极高，所以在这里当场卡死 —— 宁可构建失败。
    _limit = STAGE2_MAX_BYTES
    for _n in ("stage2.bin", "stage2_iso.bin"):
        _p = os.path.join(BUILD, _n)
        _sz = os.path.getsize(_p)
        if _sz > _limit:
            raise RuntimeError(
                f"{_n} 有 {_sz} 字节，超过 MBR 能加载的 {_limit} 字节"
                f"（STAGE2_SECT 扇区）。请调大 boot/mbr.asm 的 STAGE2_SECT"
                f" —— 否则被截断的部分不会被加载，启动会莫名其妙地失败。")
        print(f"  [boot] {_n}: {_sz} 字节（上限 {_limit}）")
    nasm("boot/uefi.asm", os.path.join(BUILD,"uefi.efi"), fmt="bin")
    # SMP AP 蹦床：必须单独编成 flat bin（实模式代码需要 ORG 0x8000），
    # 之后由 kernel/arch/x86_64/ap_blob.asm 用 incbin 嵌进内核映像。
    nasm("kernel/arch/x86_64/smp.asm", os.path.join(BUILD,"ap_trampoline.bin"))

def build_kernel():
    kern_c = []
    # 递归收集 kernel/ 下所有 .c（跳过 arch/，那里是纯汇编）
    for dirpath, dirnames, filenames in os.walk(os.path.join(ROOT, "kernel")):
        if "arch" in dirnames:
            dirnames.remove("arch")
        for f in sorted(filenames):
            if f.endswith(".c"):
                kern_c.append(os.path.relpath(os.path.join(dirpath, f), ROOT))
    kern_c.sort()
    asm_files = [
        "kernel/arch/x86_64/entry.asm",
        "kernel/arch/x86_64/idt.asm",
        "kernel/arch/x86_64/userret.asm",
        "kernel/arch/x86_64/ap_blob.asm",   # incbin AP 蹦床（smp.asm 的 bin 产物）
    ]
    objs = []
    # C
    for c in kern_c:
        o = os.path.join(BUILD, c.replace("/","_").replace(".c",".o"))
        os.makedirs(os.path.dirname(o), exist_ok=True)
        cc(c, o)
        objs.append(o)
    # ASM (nasm -f elf64)
    for a in asm_files:
        o = os.path.join(BUILD, a.replace("/","_").replace(".asm",".o"))
        nasm(a, o, fmt="elf64")
        objs.append(o)
    # link
    elf = os.path.join(BUILD,"reynux.elf")
    link(objs, elf, "linker_kernel.ld")
    # flat binary: extract PT_LOAD via zig objcopy? zig 没有 objcopy；用本脚本的 elf2bin
    reynux_bin = os.path.join(BUILD,"reynux.bin")
    elf2bin(elf, reynux_bin)
    return reynux_bin

def elf2bin(elf, out):
    # 用 zig 的 lld 不便；改用 Python 解析 ELF 提取 PT_LOAD 段
    with open(elf,"rb") as f: data = f.read()
    e_phoff = int.from_bytes(data[0x20:0x28],"little")
    e_phnum = int.from_bytes(data[0x38:0x3a],"little")
    e_phentsize = int.from_bytes(data[0x36:0x38],"little")
    segs = []
    min_va = None; max_end = None
    for i in range(e_phnum):
        off = e_phoff + i*e_phentsize
        p_type = int.from_bytes(data[off:off+4],"little")
        if p_type != 1: continue
        p_offset = int.from_bytes(data[off+8:off+16],"little")
        p_vaddr = int.from_bytes(data[off+16:off+24],"little")
        p_filesz = int.from_bytes(data[off+32:off+40],"little")
        p_memsz = int.from_bytes(data[off+40:off+48],"little")
        segs.append((p_vaddr, p_offset, p_filesz, p_memsz))
        if min_va is None or p_vaddr < min_va: min_va = p_vaddr
        end = p_vaddr + p_memsz
        if max_end is None or end > max_end: max_end = end
    base = min_va
    size = max_end - base
    img = bytearray(size)
    for vaddr, off, fsz, msz in segs:
        dst = vaddr - base
        img[dst:dst+fsz] = data[off:off+fsz]
    with open(out,"wb") as f: f.write(img)
    print(f"[elf2bin] {out}: {size} bytes (base vaddr {base:#x})")

def build_user():
    src = "user/init.c"
    o = os.path.join(BUILD, "init.o")
    # 用户态：freestanding，无 SSE（内核目前不做 FPU/XMM 上下文切换，
    # 用户态用 SSE 会与内核态互相踩；见 cc() 上方的说明）
    cmd = [ZIG, "cc", "-target","x86_64-freestanding-none",
           "-mno-red-zone","-mno-sse","-mno-sse2","-mno-mmx",
           "-ffreestanding","-fno-stack-protector",
           "-fno-pic","-fno-builtin","-O2","-std=gnu11",
           "-I", "include",
           "-c", rel(src), "-o", rel(o)]
    run(cmd, cwd=ROOT)
    elf = os.path.join(BUILD,"init.elf")
    run([ZIG,"cc","-target","x86_64-freestanding-none","-nostdlib","-static","-no-pie",
         "-Wl,-T,linker_user.ld","-Wl,-e,_start", rel(o), "-o", rel(elf)], cwd=ROOT)
    init_bin = os.path.join(BUILD,"init.bin")
    elf2bin(elf, init_bin)
    # initrd 里必须放 **ELF**，不是 flat 的 init.bin。
    # 内核 exec 走 elf_load()，它要读 ELF 头、按 PT_LOAD 装载、用 e_entry
    # 作入口；塞 flat 二进制进去只会在 elf_load 的魔数检查处失败
    # （症状是 "exec /bin/init failed"，很容易误判成 initrd 没解包）。
    # init.bin 保留给 objdump/反汇编之类的离线工具用。
    return elf

def make_tar(files, out):
    """用标准库写 POSIX ustar 归档（内核解析器只看 name/size/typeflag）。

    这里原本是手写 512B 头 + 八进制字段 + 校验和，但校验和算出来是错的：
    写出的 initrd.tar 连 Python 自己的 tarfile 都读不了（bad checksum）。
    内核解析器不校验 checksum，所以这个 bug 一直没暴露，只是让 initrd
    无法被任何标准工具检查。标准库写 tar 不会错，也省得维护字段布局。
    """
    import tarfile
    with tarfile.open(out, "w", format=tarfile.USTAR_FORMAT) as tf:
        for name, path in files:
            ti = tf.gettarinfo(path, arcname=name)
            ti.mtime = 0                 # 固定元数据 → 可重现构建
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = ""
            ti.mode = 0o755
            with open(path, "rb") as f:
                tf.addfile(ti, f)

def main():
    import argparse
    ap = argparse.ArgumentParser(description="ReyNux Kernel build")
    ap.add_argument("--rc", default=None,
                    help="逗号分隔的 shell 命令，写进 initrd 的 /etc/rc。"
                         "init 启动时会自动执行（headless 下没有键鼠注入通道，"
                         "这是跑通命令集的唯一途径）。默认不生成 /etc/rc。")
    ap.add_argument("--no-iso", action="store_true",
                    help="跳过 ISO 生成（默认同时产出 build/reynux.iso，"
                         "BIOS + UEFI 双启动，方便分发）")
    ap.add_argument("--cdefine", action="append", default=[], metavar="NAME[=V]",
                    help="追加内核编译宏（可重复）。例如 "
                         "--cdefine REYNUX_LOGLEVEL=7 打开全部诊断输出。"
                         "默认日志级别是 4，[ata]/[blk] 这类 level 7 的"
                         "排查信息平时是不打的 —— 现场定位问题时需要它。")
    args = ap.parse_args()

    if args.cdefine:
        add_cdefines(["-D" + d for d in args.cdefine])

    print("=== ReyNux build ===")
    build_boot()
    reynux_bin = build_kernel()
    init_bin = build_user()
    # initrd
    initrd = os.path.join(BUILD,"initrd.tar")
    entries = [("bin/init", init_bin)]
    if args.rc is not None:
        rc_path = os.path.join(BUILD, "rc.txt")
        lines = [l.strip() for l in args.rc.split(",") if l.strip()]
        with open(rc_path, "w", encoding="ascii", newline="\n") as f:
            f.write("# ReyNux boot script (generated by build.py --rc)\n")
            f.write("\n".join(lines) + "\n")
        entries.append(("etc/rc", rc_path))
    make_tar(entries, initrd)
    # 磁盘镜像
    from mkimage import build_disk
    disk = os.path.join(BUILD,"reynux.img")
    build_disk(
        mbr=open(os.path.join(BUILD,"mbr.bin"),"rb").read(),
        stage2=open(os.path.join(BUILD,"stage2.bin"),"rb").read(),
        uefi=open(os.path.join(BUILD,"uefi.efi"),"rb").read(),
        kernel=open(reynux_bin,"rb").read(),
        initrd=open(initrd,"rb").read(),
        out=disk,
    )
    print(f"\n[done] disk image: {disk} ({os.path.getsize(disk)} bytes)")

    # ---- 可引导 ISO（BIOS + UEFI 双路径）----------------------------------
    if not args.no_iso:
        try:
            from mkiso import build_from_build_dir
            iso = build_from_build_dir()
            print(f"[done] bootable ISO: {iso} ({os.path.getsize(iso)} bytes)")
        except Exception as e:
            # ISO 是分发用的附加产物，失败不该把已经做好的磁盘镜像一起判死。
            print(f"[warn] ISO 生成失败：{e}")

if __name__ == "__main__":
    main()
