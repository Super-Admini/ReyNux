#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyaiOS 启动横幅（内核横幅之后、登录之前的那一段）—— 单一数据源。

为什么单独一个文件而不是散在 init.c / /etc/issue 里：
    用户的反馈是"你没有标识这个是 ReyaiOS 8.1"。查下来有两个独立原因：
      1) 内核横幅（kmain 的 banner）写的是 "ReyNux v0.1"，ReyaiOS 只在下面
         一行小字里出现 —— 视觉上主标识是 Reya 之前的内核名；
      2) VGA 文本模式是 CP437，中文/破折号被逐字节写进显存变成乱码点，
         品牌行在屏幕上根本读不出来。
    所以横幅文案必须：**(a) 以 ReyaiOS <版本> 为视觉主体，(b) 纯 ASCII**。
    放在这里集中管理，是为了让"两个通道（/etc/issue 文件与 init 内建兜底）
    永远说同样的话" —— 分成两份手写文本必然漂移。

ASCII-art 用 '#' 和 '=' 拼，避免任何非 ASCII 字符。
"""
import sys, os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# 内核版本标识的**单一数据源**。横幅、SYS_GETINFO、REYAI_KERNEL、UEFI
# loader、userland init 与 /etc/issue 都要说同一个版本；升版时只改这里，
# verify.py 的 v_core_version() 会逐个站点核对，漏改一处就报错。
CORE_VERSION = "4.2A"


def _reyai_identity():
    """从 build_reyai.py 读 VERSION/EDITION（读不到就退回 ("10", "plus")）。

    版本显示名 = "VERSION EDITION" 无缝拼接（如 "10plus"），与 desktop.c 等
    用户态程序的 REYAI_VERSION/REYAI_EDITION 拼法一致（批10 起 EDITION 直接
    跟在 VERSION 后面，不加空格：用户指定的版本名是 "ReyaiOS 10plus"）。"""
    try:
        text = open(os.path.join(ROOT, "build_reyai.py"), encoding="utf-8").read()
        vi = text.find('VERSION = "')
        version = text[vi + len('VERSION = "'):text.find('"', vi + len('VERSION = "'))]
        ei = text.find('EDITION = "')
        edition = text[ei + len('EDITION = "'):text.find('"', ei + len('EDITION = "'))] \
            if ei >= 0 else "plus"
    except (OSError, ValueError):
        return "10", "plus"
    return version or "10", edition or "plus"


def shipped_kwargs():
    """发行版构建写 /etc/issue 时的实参（单一数据源的另一半）。

    build_reyai.py 用 banner_text(**shipped_kwargs()) 生成 /etc/issue，
    那么 verify.py / _chk_issue.py 的比对就必须用**同样的实参**生成期望
    文本 —— 批9 实锤：比对端拿默认实参（旧版本号）去比，
    结果构建侧每升一版校验器就红一次，漂移检测形同虚设。"""
    v, e = _reyai_identity()
    return dict(version=f"{v}{e}")


def banner_lines(version="10plus", core=CORE_VERSION, build=""):
    """返回启动横幅的行列表（纯 ASCII）。"""
    # 框宽 60。ASCII-art 里的版本号**必须由 version 生成**：写死过一次，
    # 8.1 -> 8.2 时机械替换只认连续写法，框里那种"数字 空格 点 空格 数字"
    # 逃过去了，结果新版本开机横幅上仍印着旧版本（真机截图才发现）。
    # 这里的 " ".join 就是把它排成带空格的形式，长度固定 5，对齐不会变。
    # （下面注释里提到的旧写法标记 STALE-OK：那是例子，不是残留）  # STALE-OK
    art = ("  ##     R E Y A I O S     " + " ".join(version)).ljust(58) + "##"
    lines = [
        "",
        "  ##########################################################",
        "  ##                                                      ##",
        art,
        "  ##     64-bit command-line operating system             ##",
        "  ##                                                      ##",
        "  ##########################################################",
        "",
        f"  ReyaiOS {version}  (kernel: ReyNux core v{core})",
        "  Architecture : x86_64 (64-bit only)",
        "  Memory       : up to 512 GB",
        "  Storage      : no size limit",
        "  CPU cores    : up to 128 (SMART SMP)",
        "  Clock        : UTC",
        "",
        "  ----------------------------------------------------------",
        "   LOGIN:   root / reyai        (administrator)",
        "            user / user         (normal user)",
        "  ----------------------------------------------------------",
        "",
        "   Type these commands after login:",
        "",
        "     help              list all shell built-in commands",
        "     ls /bin           list every available tool (~60)",
        "     pkg list          list installed software packages",
        "     pkg install calc  install a package from the repository",
        "     date              show current UTC date and time",
        "     free              show memory usage",
        "     ps                show running processes",
        "     reyfm             graphical file manager (full screen)",
        "     clear             clear the screen",
        "     exit              log out",
        "",
        "  ----------------------------------------------------------",
        "",
        "",
    ]
    return lines


def banner_text(**kw):
    return "\n".join(banner_lines(**kw)) + "\n"


if __name__ == "__main__":
    sys.stdout.write(banner_text())
