#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyNux Kernel — PMM 大内存布局验证（宿主侧）

把 kernel/pmm.c 原封不动编译到宿主 x86_64 上运行，喂它合成的内存图，
核对 256GB 级配置下的关键不变量。

为什么需要它：开发机是 4 核 15GB，开不出 256GB 的虚拟机。PMM 的容量类
缺陷（4GB 硬上限、引用计数表只覆盖 4GB、位图放不进低 1GB、逐页原子计数
要跑几秒）全都在几百 GB 量级才暴露 —— 只能在宿主编译真实源码来量。

用法：python tests/host/run_pmm_layout.py
退出码 0 = 全部不变量成立。
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BUILD = os.path.join(ROOT, "build")

sys.path.insert(0, ROOT)
import toolchain as _tc                                   # noqa: E402
ZIG = _tc.zig()   # 环境变量 REYNUX_ZIG > 相邻 toolchain 目录 > PATH

HOST_INC = os.path.join(ROOT, "tests", "host", "include")

# bootloader 在引导期只把 HHDM 铺到低 1GB（见 boot/stage2.asm 的 PD_HHDM），
# 所以 PMM 的位图必须落在这个范围之内 —— 这是本测试要守的第一条不变量。
BOOT_MAPPED_LIMIT = 1 << 30

# 各场景期望：(生效 memtop MB, 位图期望 KB 下限, 上限)。
#
# 注意第一列是**生效的 memtop**，不是输入容量：
#   合成内存图里保留了 x86 传统的 3GB-4GB PCI/MMIO 洞，所以"插了 4GB"的机器
#   可用内存实际只到 3GB —— 这与真机一致，是本测试要如实反映的事实。
# 位图大小 = npages/8（页数按 4KB 算），所以它随有效 memtop 线性增长：
#   512MB→16KB、3GB→96KB、64GB→2MB、256GB→8MB、512GB→16MB。
EXPECT = [
    # (生效 memtop MB, 位图 KB 下限, 位图 KB 上限)
    (512,       12,      20),
    (3072,      90,      102),
    (64 << 10,  2000,    2100),
    (256 << 10, 8180,    8200),
    (512 << 10, 16380,   16400),
    (512 << 10, 16380,   16400),   # 输入 640GB，被夹到 512GB
]


def build(out_exe):
    os.makedirs(BUILD, exist_ok=True)
    cmd = [
        ZIG, "cc", "-O1", "-std=gnu11",
        "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-Wno-unused-function",
        # 注意顺序：垫片目录必须排在真 include 前面，
        # 这样 pmm.c 的 #include "reynux/kernel.h" 解析到 tests/host/include 里的桩，
        # 而 reynux/types.h / reynux/bootinfo.h 仍用真货。
        "-I", HOST_INC,
        "-I", os.path.join(ROOT, "include"),
        os.path.join(ROOT, "tests", "host", "pmm_layout_test.c"),
        os.path.join(ROOT, "tests", "host", "sim_support.c"),
        os.path.join(ROOT, "kernel", "pmm.c"),
        "-o", out_exe,
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print("编译失败：")
        print(r.stdout)
        print(r.stderr)
        return False
    if r.stderr.strip():
        # 警告也要看见：pmm.c 是内核源码，宿主编译出的警告往往指向真问题
        print("[编译警告]")
        print(r.stderr.strip())
    return True


def parse_pmm_lines(out):
    """从输出里抽出 pmm.c 打印的 [pmm] 行，用于核对布局。

    pmm.c 的原话格式：
      [pmm] memtop=<MB>MB usable=<MB>MB free=<n> pages (<MB>MB) bitmap=<KB>KB@<phys>
      [pmm] refcnt: <n> entries (<MB>MB) @ <phys>

    注意 <phys> 的写法**在两边上不一样**：pmm.c 用 %p 打地址，
    内核的 kprintf 输出 "0x3FFE8000"，而宿主 glibc/MinGW 的 printf 输出
    "000000003FFE8000"（不带 0x，而是补足到指针宽度）。
    pmm.c 是被原封不动编译的，所以这个差异会真实地漏到这里 ——
    正则必须把 "0x" 当成**可选**前缀，否则会解析到 0 行，
    然后报出一个和真正失败毫无关系的错误（"解析到 0 个 [pmm] memtop 行"）。
    """
    scenarios = []
    cur = None
    for line in out.splitlines():
        if line.startswith("=== "):
            cur = {"name": line, "memtop": None, "bitmap_kb": None,
                   "bitmap_phys": None, "refcnt": None, "usable": None}
            scenarios.append(cur)
        elif cur is not None:
            m = re.search(r"\[pmm\] memtop=(\d+)MB usable=(\d+)MB "
                          r"free=(\d+) pages \((\d+)MB\) "
                          r"bitmap=(\d+)KB@(?:0x)?([0-9a-fA-F]+)",
                          line)
            if m:
                cur["memtop"] = int(m.group(1))
                cur["usable"] = int(m.group(2))
                cur["bitmap_kb"] = int(m.group(5))
                cur["bitmap_phys"] = int(m.group(6), 16)
                continue
            m = re.search(r"\[pmm\] refcnt: (\d+) entries \((\d+)MB\) "
                          r"@ (?:0x)?([0-9a-fA-F]+)", line)
            if m:
                cur["refcnt"] = int(m.group(1))
                cur["refcnt_phys"] = int(m.group(3), 16)
    return scenarios


def decode_exit(code):
    """把 Windows 进程退出码翻译成能一眼看懂的话。

    0xC0000005 访问违例   —— 通常是仿真器/测试自己的内存 bug（本文件踩过）
    0xC0000409 __fastfail —— MinGW/UCRT 上 abort() 的退出码，即 sim_panic
    3          abort()    —— 旧版 msvcrt 的 abort
    """
    known = {
        0xC0000005: "访问违例（仿真器自身的指针错误？）",
        0xC0000409: "__fastfail / abort()（多半是被测代码 panic 了）",
        3: "abort()（多半是被测代码 panic 了）",
    }
    if code == 0:
        return "0（正常）"
    return f"{code} / {hex(code & 0xFFFFFFFF)} {known.get(code, '未知')}"


def main():
    exe = os.path.join(BUILD, "pmm_layout_test.exe")
    print("=== 编译 pmm.c 到宿主 ===")
    if not build(exe):
        return 1

    # 先跑对齐原语自检：ALIGN_UP/ALIGN_DOWN/PAGE_MASK 在 LLP64 上
    # 因为掩码宽度丢高位，曾让"64GB 机器只认出 3GB"看起来像 PMM 的锅。
    # 单独一条进程跑，失败就立刻停 —— 后面的容量结论都建立在它之上。
    print("=== 对齐原语自检 ===")
    rp = subprocess.run([exe, "prims"], capture_output=True, text=True)
    print(rp.stdout, end="")
    if rp.stderr.strip():
        print(rp.stderr)
    if rp.returncode != 0:
        print(f"*** 对齐原语自检失败（{decode_exit(rp.returncode)}）***")
        print("先看 include/reynux/types.h 的掩码宽度再查 PMM。")
        return 1

    # 一个场景一个进程：scan_hint 是 pmm.c 的进程级静态变量，
    # 共用进程会让上一个场景的分配游标泄漏到下一个（详见 pmm_layout_test.c）。
    # 分进程还能隔离崩溃 —— 某个场景崩了，其余场景的证据照样完整。
    print("=== 运行（每场景独立进程）===")
    outs = []
    exits = []
    for i, (want_mb, _lo, _hi) in enumerate(EXPECT):
        r = subprocess.run([exe, str(i)], capture_output=True, text=True)
        outs.append(r.stdout)
        exits.append(r.returncode)
        print(r.stdout, end="")
        if r.stderr.strip():
            print(f"[场景 {i} stderr]")
            print(r.stderr)
        if r.returncode != 0:
            print(f"[场景 {i} 退出码] {decode_exit(r.returncode)}")
    out = "".join(outs)
    err = ""  # stderr 已逐场景打印，这里只保留 stdout 供解析

    # ---- 不变量检查 ----
    print("=== 不变量核对 ===")
    fails = []

    sc = parse_pmm_lines(out)
    # 每个 scenario 块应当正好对应一组 (memtop, bitmap) 与一条 refcnt
    real = [s for s in sc if s["memtop"] is not None]
    if len(real) != len(EXPECT):
        fails.append(f"解析到 {len(real)} 个 [pmm] memtop 行，期望 {len(EXPECT)}")

    for i, (want_mb, lo, hi) in enumerate(EXPECT):
        if i >= len(real):
            break
        s = real[i]
        tag = f"{want_mb}MB"
        if s["memtop"] != want_mb:
            fails.append(f"{tag}: memtop 实为 {s['memtop']}MB")
        if s["bitmap_phys"] is None or s["bitmap_phys"] >= BOOT_MAPPED_LIMIT:
            fails.append(f"{tag}: 位图落在 {hex(s['bitmap_phys'] or 0)}，"
                         f"超出 bootloader 已映射的低 1GB —— vmm_init 之前"
                         f"会 #PF")
        else:
            print(f"  [{tag}] 位图 {s['bitmap_kb']}KB @ {hex(s['bitmap_phys'])} "
                  f"< 1GB ✓")
        if not (lo <= s["bitmap_kb"] <= hi):
            fails.append(f"{tag}: 位图 {s['bitmap_kb']}KB 不在期望区间 [{lo},{hi}]")
        npages = s["memtop"] * 1024 * 1024 // 4096
        if s["refcnt"] != npages:
            fails.append(f"{tag}: refcnt 覆盖 {s['refcnt']} 页，"
                         f"应为全部 {npages} 页 —— 覆盖不到的页在 COW 时"
                         f"会被父子进程双重释放")
        else:
            print(f"  [{tag}] refcnt 覆盖全部 {npages} 页 ✓")
        # 可用内存不能因为 4GB 硬切而整块丢失。
        #
        # 注意不能拿 usable 直接和 memtop 比：合成内存图里保留了 x86 传统的
        # 3GB-4GB PCI/MMIO 空洞，所以"插了 64GB"的机器可用内存只有 63GB 多一点，
        # memtop - usable ≈ 1GB 是完全正常的。第一版按 memtop 比，于是每个
        # >4GB 的场景都误报"内存被丢了" —— 又是一条方向错误的失败信息。
        # 正确的期望值 = memtop - 低 1MB - （memtop 超过 4GB 时的 1GB 空洞）。
        expect_usable = want_mb - 1 - (1024 if want_mb > 4096 else 0)
        if s["usable"] < expect_usable - 16:
            fails.append(f"{tag}: usable {s['usable']}MB 明显小于 "
                         f"折掉 PCI 空洞后的期望 {expect_usable}MB —— 内存被丢了")
        else:
            print(f"  [{tag}] usable {s['usable']}MB ≥ {expect_usable}MB "
                  f"(memtop {s['memtop']}MB 减去低 1MB 与 3-4GB 空洞) ✓")

    if "*** SIM PANIC ***" in out or "*** SIM PANIC ***" in err:
        fails.append("仿真过程中 panic")
    for i, rc in enumerate(exits):
        if rc != 0:
            fails.append(f"场景 {i}（{EXPECT[i][0]}MB）异常退出：{decode_exit(rc)}")

    print()
    if fails:
        print("*** 失败 ***")
        for f in fails:
            print("  -", f)
        return 1
    print("全部不变量成立：256GB 布局可用。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
