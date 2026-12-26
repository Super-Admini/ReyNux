#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
reyfm 的屏幕取证：启动 GUI 模式的 VM，用 vmrun captureScreen 抓**真实的 VGA 屏幕**。

为什么要单独一个脚本、而不是拿串口转录当截图：
  串口和 VGA 是两条独立通道。串口正确只证明"程序发出的字节是对的"，
  证明不了屏幕上长出来的字形是对的还是问号 —— 内核要把 UTF-8 框线映射成
  CP437 字形才会在显存里得到 ─│┌┐█▓，这一步错了串口完全看不出来。
  所以要看到界面的真身，只能抓屏。

用法：python tools/_reyfm_shot.py [--dir build/shots]
"""
import argparse
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import vmserial        # noqa: E402
import vmtest          # noqa: E402
import _reyfm_test as T   # 复用串口会话与登录流程  # noqa: E402

VM_DIR = vmserial.VM_DIR
VMRUN = vmserial.VMRUN
PIPE = "reyfmshot"
KEY_UP = b"\x1b[A"
KEY_DOWN = b"\x1b[B"


def shoot(vmx, outdir, name):
    png = os.path.join(outdir, name + ".png")
    if os.path.exists(png):
        os.remove(png)
    r = subprocess.run([VMRUN, "-T", "ws", "captureScreen", vmx, png],
                       capture_output=True, text=True)
    ok = os.path.exists(png)
    size = os.path.getsize(png) if ok else 0
    print(f"[shot] {name:22s} -> {'ok' if ok else 'MISSING'} ({size} 字节)"
          f"{'' if ok else '  ' + r.stderr.strip()}", flush=True)
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", default="reyaios-8.2.iso")
    ap.add_argument("--dir", default="build/shots")
    args = ap.parse_args()

    outdir = os.path.join(ROOT, args.dir)
    os.makedirs(outdir, exist_ok=True)
    iso = os.path.join(ROOT, "build", args.iso)
    vm_iso = os.path.join(VM_DIR, "reyfmshot.iso")
    shutil.copyfile(iso, vm_iso)
    vmx = os.path.join(VM_DIR, "reyfmshot.vmx")
    vmdk = os.path.join(VM_DIR, "reyfmshot.vmdk")
    vmtest.make_vmx(vmdk, vmx, firmware="bios", mem=4096, cpus=4,
                    serial_pipe=PIPE, iso_path=vm_iso, boot="cdrom")
    nv = os.path.join(VM_DIR, "nvram")
    if os.path.exists(nv):
        try:
            os.remove(nv)
        except OSError:
            pass

    # 注意：这里**不带 nogui** —— captureScreen 需要图形模式的 VM。
    # 代价是会弹出窗口；好处是它抓的是真正的显示输出，不是我们的推断。
    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx],
                       capture_output=True, text=True)
    print(f"[vm] start rc={r.returncode} {r.stdout.strip()} {r.stderr.strip()}",
          flush=True)
    if r.returncode != 0:
        return 1

    h = None
    shotlist = []
    try:
        h = vmserial.open_pipe_client(PIPE, 25)
        s = T.Sess(h)
        print("[pipe] connected", flush=True)
        if not T.login(s):
            print("登录失败")
            return 1
        time.sleep(1.0)

        s.send("reyfm /var/cache/rpkg\n", 2.0)
        s.wait("ReyaiOS File Manager", 30)
        s.pump(2.0)
        shotlist.append(shoot(vmx, outdir, "01-detail-view"))

        s.send("V", 1.2)
        s.wait("View: icons", 10)
        shotlist.append(shoot(vmx, outdir, "02-icon-view"))

        s.send("V", 1.2)
        s.wait("View: brief", 10)
        shotlist.append(shoot(vmx, outdir, "03-brief-view"))

        s.send("V", 1.2)                       # 回到 detail
        s.send("\t", 0.8)                      # 焦点给目录树
        s.send("\x1b[B", 0.5)
        s.send("\r", 1.2)                      # 展开 + 右窗格切过去
        s.pump(1.0)
        shotlist.append(shoot(vmx, outdir, "04-tree-pane"))

        s.send("h", 1.2)
        s.wait("keys", 10)
        s.pump(1.0)
        shotlist.append(shoot(vmx, outdir, "05-help"))

        s.send("\x1b", 1.0)
        s.pump(0.6)

        s.send("p", 1.0)                       # 打开模拟指针
        s.send(KEY_DOWN, 0.4)
        s.send(KEY_DOWN, 0.6)
        shotlist.append(shoot(vmx, outdir, "06-pointer"))

        for _ in range(3):                     # 指针移到菜单栏
            s.send(KEY_UP, 0.3)
        s.send("\r", 1.2)
        s.pump(1.2)
        shotlist.append(shoot(vmx, outdir, "07-menu-dropdown"))
        s.send("\x1b", 1.0)                    # 关菜单
        s.send("\x1b", 1.0)                    # 关指针
        s.pump(0.5)

        s.send("I", 2.5)                       # 装 base64
        s.wait("Install base64", 40)
        s.pump(2.0)
        shotlist.append(shoot(vmx, outdir, "08-install-result"))
        s.send("\r", 1.2)

        s.send("k", 1.0)
        s.wait("Directory name:", 15)
        s.send("d", 0.5)
        shotlist.append(shoot(vmx, outdir, "09-input-dialog"))
        s.send("\x1b", 1.0)

        s.send("i", 1.2)
        s.pump(1.0)
        shotlist.append(shoot(vmx, outdir, "10-properties"))
        s.send("\x1b", 1.0)
        s.pump(0.5)

        s.send("q", 1.5)
    finally:
        if h is not None:
            vmserial.k32.CloseHandle(h)
        subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                       capture_output=True, text=True)

    with open(os.path.join(outdir, "serial.txt"), "wb") as f:
        f.write(bytes(s.buf) if 's' in dir() else b"")
    print(f"\n=== {sum(1 for x in shotlist if x)}/{len(shotlist)} 张截图成功 "
          f"-> {outdir} ===")
    return 0 if all(shotlist) else 1


if __name__ == "__main__":
    sys.exit(main())
