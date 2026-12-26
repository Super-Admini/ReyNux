#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""受控实验：引导映像超出 El Torito 无仿真载入窗口时，固件到底做了什么。

对照两组，除 -boot-load-size / 引导映像大小外其余完全相同：
  A) 小映像（8704B，当前交付布局）  -> 期望：正常引导，串口有输出
  B) 大映像（3.1MB，旧布局）        -> 期望：串口一字不发，VMware 报"已禁用 CPU"

每组都：截图（固件写在 VGA 上，串口看不到）+ 读串口文件 + grep vmware.log。
"""
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))

import vmtest  # noqa: E402

VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
MKISOFS = r"C:\Program Files (x86)\VMware\VMware Workstation\mkisofs.exe"
VM_DIR = r"D:\reynuxvm"
BIG = 3276800          # 3.1MB —— 旧 biosboot.img 的实际大小


def make_iso(dst, boot_img, load_size, work):
    isodir = os.path.join(work, "isodir")
    if os.path.exists(isodir):
        shutil.rmtree(isodir)
    os.makedirs(isodir)
    shutil.copyfile(boot_img, os.path.join(isodir, "biosboot.img"))
    cmd = [MKISOFS, "-quiet", "-o", dst, "-V", "REYAIEXP", "-J", "-R",
           "-b", "biosboot.img", "-c", "boot.cat", "-no-emul-boot",
           "-boot-load-size", str(load_size), isodir]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"mkisofs 失败: {r.stderr}")
    return os.path.getsize(dst)


def run_case(name, iso, shot):
    vmx = os.path.join(VM_DIR, "reynux.vmx")
    vmdk = os.path.join(VM_DIR, "reynux.vmdk")
    serial = os.path.join(VM_DIR, "serial.log")
    os.makedirs(VM_DIR, exist_ok=True)
    # vmx 只能写 ASCII 路径（工程目录是中文），所以介质必须先落到 VM 目录。
    staged = os.path.join(VM_DIR, "exp.iso")
    shutil.copyfile(iso, staged)
    # 实验只从光盘启动，盘本身用不上；但 vmx 里要有个合法设备描述。
    vmtest.make_vmdk(os.path.join(ROOT, "build", "reyaios-8.2.img"), vmdk)
    for f in (serial, os.path.join(VM_DIR, "nvram")):
        if os.path.exists(f):
            try:
                os.remove(f)
            except OSError:
                pass
    vmtest.make_vmx(vmdk, vmx, firmware="bios", mem=2048, cpus=4,
                    serial_pipe=None, iso_path=staged, boot="cdrom")
    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"\n=== {name} === start rc={r.returncode}", flush=True)
    time.sleep(16)                       # 足够固件跑完并进入终止状态
    cap = subprocess.run([VMRUN, "-T", "ws", "captureScreen", vmx, shot],
                         capture_output=True, text=True)
    print(f"  captureScreen rc={cap.returncode} {cap.stderr.strip()[:80]}")
    time.sleep(1)
    subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                   capture_output=True, text=True)
    time.sleep(2)

    slen = os.path.getsize(serial) if os.path.exists(serial) else -1
    print(f"  串口文件: {slen} 字节")
    log = os.path.join(VM_DIR, "vmware.log")
    keys = ("monitorevent", "CLIHLT", "has been disabled", "no boot",
            "Operating System")
    hits = []
    with open(log, "rb") as f:
        for line in f.read().decode("utf-8", "replace").splitlines():
            if any(k.lower() in line.lower() for k in keys):
                hits.append(line.strip())
    print(f"  vmware.log 命中 {len(hits)} 行：")
    for h in hits[:8]:
        print("   ", h[:150])
    print(f"  截图: {shot}")


def main():
    work = os.path.join(ROOT, "build", "_expbig")
    os.makedirs(work, exist_ok=True)

    # A 组直接用**真实的交付 ISO**：它一定引导得起来（已经跑到 login）。
    iso_a = os.path.join(ROOT, "build", "reyaios-8.2.iso")
    if not os.path.exists(iso_a):
        raise SystemExit("先构建 build/reyaios-8.2.iso")

    # B 组要把引导映像撑到旧布局的大小。biosboot.img 是构建期的临时产物，
    # 没落在 build/ 下 —— 直接从真实 ISO 的 CD-LBA 33 里切出来（mkiso.py 打印过
    # 它的位置和长度），这样实验用的就是**真实那一份**而不是重新拼的。
    with open(iso_a, "rb") as f:
        f.seek(33 * 2048)
        small_data = f.read(8704)
    small = os.path.join(work, "biosboot_real.img")
    with open(small, "wb") as f:
        f.write(small_data)
    big = os.path.join(work, "biosboot_big.img")
    with open(big, "wb") as f:                 # 只把映像撑大，内容语义不变
        f.write(small_data)
        f.write(b"\0" * (BIG - len(small_data)))
    print(f"真实引导映像 {len(small_data)}B；撑大到 {os.path.getsize(big)}B"
          f"（旧布局的实际大小）")

    iso_b = os.path.join(work, "b_big.iso")
    load = BIG // 512
    sb = make_iso(iso_b, big, load, work)
    print(f"[B] {iso_b} ({sb}B)  -boot-load-size {load}（= 3.1MB，超出 ~609KB 窗口）")

    run_case("A 真实交付 ISO（对照：应当正常引导）", iso_a,
             os.path.join(VM_DIR, "shot_a.png"))
    run_case("B 引导映像 3.1MB（复现旧故障）", iso_b,
             os.path.join(VM_DIR, "shot_b.png"))


if __name__ == "__main__":
    main()
