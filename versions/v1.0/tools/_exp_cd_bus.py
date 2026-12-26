#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""受控实验：光驱挂在哪条总线上，决定了 ISO/BIOS 引导能不能读盘。

背景：用户在 VMware GUI 里跑真实虚拟机 ReyaiOS8.1（ReyNux1.0）时，
上电 1.3 秒后 VMware 就报 "此客户机系统已禁用 CPU"（vmware.log 里
VMAutomation_HandleCLIHLTEvent + msg.monitorevent.halt）。

假设：stage2 的 ISO 路径把 ATAPI 端口写死成 0x170（secondary master，
即 vmx 的 ide1:0）。用户的虚拟机把光驱挂在 sata0:1（AHCI），0x170 上
什么都没有 → IDENTIFY PACKET 失败 → .no_dev → fail32 → 裸 hlt（IF=0）
→ VMware 判成"客户机禁用了 CPU"。

对照两组，只有光驱挂载方式不同，用的是**同一份交付 ISO**：
  A) ide1:0    —— 传统 ATA 通道（测试脚本一直用的接法）→ 期望正常引导
  B) sata0:1   —— AHCI（用户真实虚拟机的接法）        → 期望 halt + CLIHLT
"""
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import vmtest  # noqa: E402

VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
VM_DIR = r"D:\reynuxvm"


def build_vmx(iso, vmx_path, bus):
    """按 vmtest.make_vmx 生成基准 vmx，再按 bus 改写光驱接线。"""
    dummy_vmdk = os.path.join(VM_DIR, "dummy.vmdk")
    vmtest.make_vmx(dummy_vmdk, vmx_path, firmware="bios", mem=2048, cpus=2,
                    serial_pipe=None, iso_path=iso, boot="cdrom")
    with open(vmx_path, "r", encoding="latin-1") as f:
        text = f.read()

    if bus == "ide":
        return  # make_vmx 的默认接法就是 ide1:0

    # 改成 sata0:1（AHCI），与用户真实虚拟机一致
    old = [
        f'ide1:0.present = "TRUE"',
        f'ide1:0.deviceType = "cdrom-image"',
        f'ide1:0.fileName = "{iso}"',
        f'ide1:0.startConnected = "TRUE"',
        f'bios.bootOrder = "cdrom"',
    ]
    new = [
        f'sata0.present = "TRUE"',
        f'sata0:1.present = "TRUE"',
        f'sata0:1.deviceType = "cdrom-image"',
        f'sata0:1.fileName = "{iso}"',
        f'sata0:1.startConnected = "TRUE"',
        f'bios.bootOrder = "cdrom"',
    ]
    for o, n in zip(old, new):
        assert o in text, f"vmx 里没找到：{o}"
        text = text.replace(o, n)
    with open(vmx_path, "w", encoding="latin-1", newline="\n") as f:
        f.write(text)


def run_case(name, vmx, vmdk, wait):
    serial = os.path.join(VM_DIR, "serial.log")
    vmware_log = os.path.join(VM_DIR, "vmware.log")
    for f in (serial, vmware_log, os.path.join(VM_DIR, "nvram")):
        if os.path.exists(f):
            try:
                os.remove(f)
            except OSError:
                pass
    vmtest.make_vmdk(os.path.join(ROOT, "build", "reyaios-8.2.img"), vmdk)

    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"\n=== {name} === start rc={r.returncode} {r.stderr.strip()[:60]}",
          flush=True)
    time.sleep(wait)
    subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                   capture_output=True, text=True)
    time.sleep(2)

    data = b""
    if os.path.exists(serial):
        data = open(serial, "rb").read()
    print(f"  串口 {len(data)} 字节：{data[-160:]!r}")

    keys = ("VMAutomation_HandleCLIHLTEvent", "msg.monitorevent.halt",
            "has been disabled")
    hits = []
    if os.path.exists(vmware_log):
        for line in open(vmware_log, "rb").read().decode("utf-8", "replace").splitlines():
            if any(k.lower() in line.lower() for k in keys):
                hits.append(line.strip())
    print(f"  CLIHLT 事件 {len(hits)} 条：")
    for h in hits:
        print("   ", h[:130])
    return len(data), len(hits)


def main():
    os.makedirs(VM_DIR, exist_ok=True)
    iso_src = os.path.join(ROOT, "build", "reyaios-8.2.iso")
    if not os.path.exists(iso_src):
        raise SystemExit("先构建 build/reyaios-8.2.iso")
    # vmx 只能写 ASCII 路径（工程目录是中文）
    iso = os.path.join(VM_DIR, "exp_cd.iso")
    shutil.copyfile(iso_src, iso)
    print(f"使用交付 ISO：{os.path.getsize(iso):,} 字节")

    res = {}
    for name, bus in (("A 光驱 ide1:0（传统 ATA）", "ide"),
                      ("B 光驱 sata0:1（AHCI，用户实机接法）", "sata")):
        tag = "a" if bus == "ide" else "b"
        vmx = os.path.join(VM_DIR, f"cdbus_{tag}.vmx")
        vmdk = os.path.join(VM_DIR, f"cdbus_{tag}.vmdk")
        build_vmx(iso, vmx, bus)
        res[bus] = run_case(name, vmx, vmdk, wait=20)

    print("\n================ 结论 ================")
    for bus, (n, h) in res.items():
        print(f"  {bus:5}  串口 {n:>5} 字节   CLIHLT {h} 条")


if __name__ == "__main__":
    main()
