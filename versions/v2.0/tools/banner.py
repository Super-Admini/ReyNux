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
    所以横幅文案必须：**(a) 以 ReyaiOS 8.8 为视觉主体，(b) 纯 ASCII**。
    放在这里集中管理，是为了让"两个通道（/etc/issue 文件与 init 内建兜底）
    永远说同样的话" —— 分成两份手写文本必然漂移。

ASCII-art 用 '#' 和 '=' 拼，避免任何非 ASCII 字符。
"""
import sys, os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def banner_lines(version="8.8", core="2.0", build=""):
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
        "     ls /bin           list every available tool (~42)",
        "     pkg list          list installed software packages",
        "     pkg install calc  install a package from the repository",
        "     date              show current UTC date and time",
        "     free              show memory usage",
        "     ps                show running processes",
        "     fm                file manager (full screen)",
        "     notepad           text editor (full screen)",
        "     term              terminal emulator (full screen)",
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
