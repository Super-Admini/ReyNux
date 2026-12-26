#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""复现：`yes` 无限打印，且 Ctrl+C 停不下来。

为什么值得一个专门脚本：这条链路（键盘/串口输入 → shell → 前台子进程）在
之前所有自动化测试里**从来没被跑过** —— vmlogin.py 只按提示符发命令，
`yes` 这种"永不返回提示符"的程序它根本发不进去。

按**固定时间**发字节，不等提示符：因为 `yes` 跑起来之后提示符永远不会回来。
"""
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import vmtest      # noqa: E402
import vmserial    # noqa: E402

VM_DIR = vmtest.VM_DIR
PIPE = "reynuxserial03"
VMX = os.path.join(VM_DIR, "yes_repro.vmx")
VMDK = os.path.join(VM_DIR, "yes_repro.vmdk")
ISO = os.path.join(VM_DIR, "bus.iso")


def main():
    os.makedirs(VM_DIR, exist_ok=True)
    vmtest.make_vmdk(os.path.join(VM_DIR, "blank.img"), VMDK)
    vmtest.make_vmx(VMDK, VMX, firmware="bios", mem=1024, cpus=2,
                    serial_pipe=PIPE, iso_path=ISO, boot="cdrom")

    p = subprocess.run([vmtest.VMRUN, "-T", "ws", "start", VMX, "nogui"],
                       capture_output=True, text=True)
    print("start rc=%d %s" % (p.returncode, (p.stdout + p.stderr).strip()[:200]))
    if p.returncode != 0:
        return 1

    out = bytearray()
    try:
        h = vmserial.open_pipe_client(PIPE, timeout=25.0)
        print("已连上串口管道")

        def pump(sec):
            end = time.time() + sec
            while time.time() < end:
                if vmserial.drain(h, out) < 0:
                    return False
                time.sleep(0.05)
            return True

        def wait_for(needle, sec):
            end = time.time() + sec
            while time.time() < end:
                if vmserial.drain(h, out) < 0:
                    return False
                if needle in bytes(out):
                    return True
                time.sleep(0.05)
            return False

        if not wait_for(b"reyai login:", 45):
            print("没等到 login: —— 串口 %d 字节" % len(out))
            print(bytes(out)[-400:])
            return 1
        print("[1] 已到登录提示符")
        vmserial.write_pipe(h, b"root\n")
        if not wait_for(b"Password:", 10):
            print("没等到 Password:")
            return 1
        vmserial.write_pipe(h, b"reyai\n")
        if not wait_for(b"@reyai:", 15):
            print("登录失败")
            print(bytes(out)[-400:])
            return 1
        print("[2] 已进 shell")

        # ---- 输 yes ----
        mark = len(out)
        vmserial.write_pipe(h, b"yes\n")
        pump(4.0)
        seg = bytes(out)[mark:]
        ys = seg.count(ord("y"))
        print("[3] 执行 yes 后 4 秒：串口新增 %d 字节，其中 'y' %d 个"
              % (len(seg), ys))
        print("    片段: %r" % seg[:80])

        # ---- 发 Ctrl+C ----
        before = len(out)
        nw = vmserial.write_pipe(h, b"\x03")
        print("[4] 发出 Ctrl+C (0x03)，写入 %d 字节" % nw)
        pump(3.0)
        after = bytes(out)[before:]
        still = after.count(ord("y"))
        print("[5] Ctrl+C 之后 3 秒：串口新增 %d 字节，其中 'y' %d 个"
              % (len(after), still))
        print("    片段: %r" % after[:80])

        print("\n---- 判定 ----")
        grew = ys > 20
        print("  [%s] yes 会无限打印 'y'（源码 for(;;) 的行为）"
              % ("OK " if grew else "FAIL"))
        stopped = b"@reyai:" in after or still == 0
        print("  [%s] Ctrl+C 能停住 yes  %s"
              % ("OK " if stopped else "FAIL",
                 "" if stopped else "—— 停不下来，需要重启虚拟机"))
        return 0 if grown_check(grew, stopped) else 2
    finally:
        subprocess.run([vmtest.VMRUN, "-T", "ws", "stop", VMX, "hard"],
                       capture_output=True, text=True)
        time.sleep(1.5)

    return 0


def grown_check(grew, stopped):
    # 这次复现要证明的是"yes 会刷屏" + "Ctrl+C 无效"，两个都要成立才算复现成功
    return grew and not stopped


if __name__ == "__main__":
    sys.exit(main())
