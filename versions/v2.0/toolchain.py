#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""定位构建所需的外部工具（nasm / zig / mkisofs）。

为什么需要这个文件
------------------
原来 `build.py` 把工具链写死成 `<工程上级>/toolchain/zig-x86_64-windows-0.14.1/zig.exe`，
`mkiso.py` 把 mkisofs 写死成 VMware 安装目录下的一个绝对路径。这在作者机器上
能跑，**别人 clone 下来必然 FileNotFoundError**，而且报错只有一个冷冰冰的路径，
根本不知道该怎么办。开源发布前必须把它变成"能从环境变量/PATH 找到，并且找不到
时说清楚去哪儿装"。

查找优先级（从高到低）
----------------------
1. 具体工具的环境变量：``REYNUX_NASM`` / ``REYNUX_ZIG`` / ``REYNUX_MKISOFS``
   （给可执行文件本身，或它所在的目录都行）
2. ``REYNUX_TOOLCHAIN`` 下的子目录（可用 ``;`` / ``:`` 分隔多个候选根）
3. 工程**相邻**目录 ``<工程上级>/toolchain/<子目录>`` —— 作者本机的布局
4. ``PATH`` 里的同名可执行文件 —— 别人 clone 之后最省事的一条路
"""
import glob
import os
import shutil
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
PARENT = os.path.dirname(ROOT)
EXE = ".exe" if os.name == "nt" else ""


def toolchain_roots():
    """返回所有候选的工具链根目录（按优先级）。"""
    roots = []
    env = os.environ.get("REYNUX_TOOLCHAIN")
    if env:
        roots += [d for d in env.split(os.pathsep) if d]
    roots.append(os.path.join(PARENT, "toolchain"))
    return roots


def _candidates(tool):
    """同一个工具在不同平台/发行版里的常见文件名。"""
    names = [tool + EXE]
    if EXE:                      # Windows 下也接受无后缀（可能是 bat/shim）
        names.append(tool + ".cmd")
    else:
        names.append(tool)
    return names


def find_tool(tool, subdir_patterns, env_var):
    """定位一个外部工具，返回绝对路径；找不到返回 None。"""
    # 1) 具体工具的环境变量（文件或目录都接受）
    p = os.environ.get(env_var)
    if p:
        cands = [p]
        if os.path.isdir(p):
            cands = [os.path.join(p, n) for n in _candidates(tool)]
        for c in cands:
            if os.path.isfile(c):
                return c

    # 2) REYNUX_TOOLCHAIN / 相邻 toolchain 下的版本目录
    for base in toolchain_roots():
        for pat in subdir_patterns:
            for d in sorted(glob.glob(os.path.join(base, pat))):
                for n in _candidates(tool):
                    c = os.path.join(d, n)
                    if os.path.isfile(c):
                        return c

    # 3) PATH
    return shutil.which(tool)


def _require(tool, subdir_patterns, env_var, hint):
    p = find_tool(tool, subdir_patterns, env_var)
    if p:
        return p
    print("=" * 68, file=sys.stderr)
    print("找不到 %s。" % tool, file=sys.stderr)
    print("", file=sys.stderr)
    print("已搜过这些位置：", file=sys.stderr)
    print("  - 环境变量 %s" % env_var, file=sys.stderr)
    for base in toolchain_roots():
        print("  - %s" % os.path.join(base, subdir_patterns[0]), file=sys.stderr)
    print("  - PATH 里的 %s" % tool, file=sys.stderr)
    print("", file=sys.stderr)
    print(hint, file=sys.stderr)
    print("=" * 68, file=sys.stderr)
    raise SystemExit(2)


NASM_HINT = """\
怎么装 / 怎么指路（任选一条）：
  1) 装到 PATH 里：https://www.nasm.us/pub/nasm/releasebuilds/2.16.03/
  2) 设环境变量指向可执行文件：
       Windows:  set REYNUX_NASM=D:\\toolchain\\nasm-2.16.03\\nasm.exe
       Linux:    export REYNUX_NASM=/usr/bin/nasm
  3) 把工具链放到工程的相邻目录（作者本机的布局）：
       <工程上级>/toolchain/nasm-2.16.03/nasm[.exe]
"""

ZIG_HINT = """\
怎么装 / 怎么指路（任选一条）：
  1) 装到 PATH 里：https://ziglang.org/download/  （本项目用 0.14.1）
  2) 设环境变量指向可执行文件：
       Windows:  set REYNUX_ZIG=D:\\toolchain\\zig-x86_64-windows-0.14.1\\zig.exe
       Linux:    export REYNUX_ZIG=/opt/zig/zig
  3) 把工具链放到工程的相邻目录（作者本机的布局）：
       <工程上级>/toolchain/zig-*/zig[.exe]
"""

MKISOFS_HINT = """\
怎么装 / 怎么指路（任选一条）：
  1) 装到 PATH 里：
       Windows: VMware Workstation 自带的 mkisofs 也能用，把它所在目录加进 PATH
       Linux:   apt install genisoimage       （提供 mkisofs 兼容命令）
                dnf install genisoimage
  2) 设环境变量指向可执行文件：
       set REYNUX_MKISOFS=C:\\Program Files (x86)\\VMware\\VMware Workstation\\mkisofs.exe

注意：ISO 的**可复现性**依赖 mkisofs 的具体实现与版本（作者用 VMware 自带的
2.01-bootcd.ru）。换一个实现编出来的 ISO 内容等价，但时间戳抹平逻辑可能不同，
`tools/repro.py` 的逐字节比对不保证跨实现成立。
"""


def nasm():
    return _require("nasm", ["nasm-*", "nasm"], "REYNUX_NASM", NASM_HINT)


def zig():
    return _require("zig", ["zig-*", "zig"], "REYNUX_ZIG", ZIG_HINT)


def mkisofs():
    """mkisofs。除了通用位置，再补几个常见安装路径。"""
    extra = [
        r"C:\Program Files (x86)\VMware\VMware Workstation\mkisofs.exe",
        r"C:\Program Files\VMware\VMware Workstation\mkisofs.exe",
    ]
    p = find_tool("mkisofs", ["mkisofs-*", "mkisofs"], "REYNUX_MKISOFS")
    if p:
        return p
    for c in extra:
        if os.path.isfile(c):
            return c
    # Linux 上 genisoimage 提供同名命令，但有些发行版只有 genisoimage 这个名字
    for alt in ("genisoimage", "xorriso"):
        w = shutil.which(alt)
        if w and alt == "genisoimage":
            return w
    _require("mkisofs", ["mkisofs-*", "mkisofs"], "REYNUX_MKISOFS", MKISOFS_HINT)


def describe():
    """给构建日志打一行"实际用的是哪套工具链"。"""
    lines = []
    for name, fn in (("nasm", nasm), ("zig", zig)):
        try:
            lines.append("%s=%s" % (name, fn()))
        except SystemExit:
            lines.append("%s=<missing>" % name)
    return " ".join(lines)
