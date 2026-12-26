#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyaiOS — VGA 屏幕取证（不依赖 vmrun captureScreen）

为什么要自己写：`vmrun ... captureScreen` 在本机实测**只在 GUI 模式下可用**，
而 GUI 模式需要一个交互式桌面会话；自动化环境下经常拿不到，返回的 PNG 直接
不存在。于是"用户到底在屏幕上看到了什么"长期只能靠串口反推 —— 而串口和 VGA
是两条独立通道，串口正常不代表屏幕正常（反之亦然）。

这里的办法是让内核把 VGA **文本帧缓冲**（0xB8000，80x25 个 u16）原样扫出来，
经串口吐成可解析的文本。好处是零依赖、纯文本、可 diff；代价是要往内核里加
一段一次性诊断代码。

注意本脚本只是驱动与解析，它假定内核里存在 VGA dump 能力。
"""
import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
VM_DIR = os.environ.get("REYNUX_VMDIR") or r"D:\reynuxvm"


def parse_vga_dump(serial_text):
    """从串口输出里抽出 BEGIN/END 之间的 VGA 屏内容，还原成 25 行文本。"""
    m = re.search(r"<<<VGA-DUMP>>>\n(.*?)\n<<<END-VGA>>>", serial_text, re.S)
    if not m:
        return None
    rows = []
    for line in m.group(1).split("\n"):
        # 每行形式： RRR| <80 个已过滤的可见字符 >  —— 保留前导空格
        mm = re.match(r"^(\d+)\|(.*)$", line)
        if not mm:
            continue
        rows.append((int(mm.group(1)), mm.group(2)))
    rows.sort()
    return [t.rstrip() for _, t in rows]


def main():
    img_name = "reyaios-8.2.img"
    seconds = 18
    for i, a in enumerate(sys.argv):
        if a == "--img-name":
            img_name = sys.argv[i + 1]
        if a == "--seconds":
            seconds = int(sys.argv[i + 1])

    sys.path.insert(0, os.path.join(ROOT, "tools"))
    import vmtest

    img = os.path.join(BUILD, img_name)
    if not os.path.exists(img):
        print(f"build/{img_name} not found")
        return 1
    os.makedirs(VM_DIR, exist_ok=True)
    vmtest.VM_DIR = VM_DIR
    vmdk = os.path.join(VM_DIR, "reynux.vmdk")
    vmx = os.path.join(VM_DIR, "reynux.vmx")
    vmtest.make_vmdk(img, vmdk)
    vmtest.make_vmx(vmdk, vmx, firmware="bios")

    serial_log = os.path.join(VM_DIR, "serial.log")
    if os.path.exists(serial_log):
        os.remove(serial_log)

    print(f"[vm] start ({img_name}) ...", flush=True)
    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print("[vm] start failed:", r.stderr)
        return 1
    time.sleep(seconds)
    subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                   capture_output=True, text=True)
    time.sleep(2)

    if not os.path.exists(serial_log):
        print("[serial] 无输出")
        return 1
    txt = open(serial_log, "r", encoding="utf-8", errors="replace").read()
    print(f"[serial] {len(txt)} 字节")
    vga = parse_vga_dump(txt)
    if vga is None:
        print("[vga] 串口里没有 VGA-DUMP 段 —— 内核还没实现这个能力")
        return 2
    print("=== VGA 屏幕（80x25 文本缓冲，原样）===")
    for i, line in enumerate(vga):
        print(f"{i:2d}|{line}")
    print("=== VGA END ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
