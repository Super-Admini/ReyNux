#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyNux Kernel — VMware 截图诊断

引导在串口还没输出之前就停了（kmain 里的 console_init 打不出任何东西），
说明问题出在引导器阶段。串口对引导器是黑盒，只能看 VGA。

本脚本启动 VM，按时间点连拍若干张截图，再关机。图片落在 VM 目录下。
用法：python tools/vmshot.py [--firmware bios|efi] [--shots 2,4,7]
"""
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
VM_DIR = os.environ.get("REYNUX_VMDIR") or r"D:\reynuxvm"


def main():
    argv = sys.argv[1:]
    firmware = "bios"
    shots = [2, 4, 7]
    for i, a in enumerate(argv):
        if a == "--firmware":
            firmware = argv[i + 1]
        if a == "--shots":
            shots = [float(x) for x in argv[i + 1].split(",")]

    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import vmtest

    img = os.path.join(BUILD, "reynux.img")
    os.makedirs(VM_DIR, exist_ok=True)
    vmtest.VM_DIR = VM_DIR
    vmdk = os.path.join(VM_DIR, "reynux.vmdk")
    vmx = os.path.join(VM_DIR, "reynux.vmx")
    vmtest.make_vmdk(img, vmdk)
    vmtest.make_vmx(vmdk, vmx, firmware=firmware)

    serial_log = os.path.join(VM_DIR, "serial.log")
    for f in (serial_log,):
        if os.path.exists(f):
            os.remove(f)

    print(f"[vm] start ({firmware}) ...", flush=True)
    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"[vm] rc={r.returncode} {r.stdout.strip()} {r.stderr.strip()}", flush=True)
    if r.returncode != 0:
        return 1

    prev = 0.0
    for t in shots:
        time.sleep(max(0.0, t - prev))
        prev = t
        png = os.path.join(VM_DIR, f"shot_{t:g}s.png")
        rr = subprocess.run([VMRUN, "-T", "ws", "captureScreen", vmx, png],
                            capture_output=True, text=True)
        ok = os.path.exists(png)
        print(f"[vm] t={t:g}s screenshot -> {png} (rc={rr.returncode}, "
              f"{'ok' if ok else 'MISSING'}) {rr.stderr.strip()}", flush=True)

    subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                   capture_output=True, text=True)
    print("[vm] stopped", flush=True)

    if os.path.exists(serial_log):
        data = open(serial_log, "rb").read()
        print(f"[serial] {len(data)} bytes")
        if data:
            print(data.decode("utf-8", "replace"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
