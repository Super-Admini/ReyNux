#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ReyaiOS 8.2 验收：载荷读取是不是真的**设备无关**。

为什么需要这个脚本（而不是只跑原来的 6 路矩阵）：
    8.1 的 bug 是"引导器把介质所在总线硬编码成 ATA/ATAPI 端口"。原来的测试
    全部把光驱挂 ide1:0、硬盘挂 ide0:0 —— **恰好就是硬编码假设成立的那种
    接法**，所以 8.1 一路测试全绿，却在用户机器上炸（用户的光驱在 sata0:1
    AHCI、硬盘在 scsi0:0 LSI SAS）。测试接法与被测假设同构，等于没测。

    所以这里把"介质挂在哪条总线"当成被测变量，逐一实测：
        cd 路径（从 ISO 启动）：光驱挂 ide1:0 / sata0:1 / scsi0:1
        disk 路径（从硬盘启动）：硬盘挂 ide0:0 / sata0:0 / scsi0:0
        user 路径：用户的真实接线（光驱 sata0:1 + 硬盘 scsi0:0 LSI SAS）

判定标准（三条缺一不可）：
    1) 串口里出现阶段面包屑 D:xx ... A l:xx s/S i...i 1 2 L，即载荷真的
       通过 BIOS INT 13h 读进来了；
    2) 出现内核横幅 "ReyaiOS 8.2"；
    3) vmware.log 里 **0 条** CLIHLT / "has been disabled" —— 也就是不再有
       VMware 那句"此客户机操作系统已禁用 CPU"。

用法：python tools/busmatrix.py [--wait 28] [--only user-cd]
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

import vmtest  # noqa: E402

VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
VM_DIR = r"D:\reynuxvm"
BANNER = "ReyaiOS 8.2"
CLIHLT_KEYS = ("VMAutomation_HandleCLIHLTEvent", "msg.monitorevent.halt",
               "has been disabled")

# name -> (光驱插槽, 硬盘插槽, disk_src, 从哪启, 说明)
CASES = {
    "ide-cd":    ("ide1:0",  "ide0:0",  "blank", "cdrom", "传统 ATA 通道"),
    "sata-cd":   ("sata0:1", "sata0:0", "blank", "cdrom", "AHCI 通道"),
    "scsi-cd":   ("scsi0:1", "scsi0:0", "blank", "cdrom", "LSI SAS 通道"),
    "user-cd":   ("sata0:1", "scsi0:0", "blank", "cdrom", "**用户实机接法**"),
    "ide-disk":  (None,      "ide0:0",  "img",   "hdd",   "传统 ATA 通道"),
    "sata-disk": (None,      "sata0:0", "img",   "hdd",   "AHCI 通道"),
    "scsi-disk": (None,      "scsi0:0", "img",   "hdd",   "LSI SAS 通道"),
    "user-disk": (None,      "scsi0:0", "img",   "hdd",   "**用户实机接法**"),
    "user-inst": ("sata0:1", "scsi0:0", "img",   "cdrom", "**用户实机·装盘场景**"),
}


def device_block(cd, disk, iso, vmdk, order):
    # pciBridge4..7：LSI SAS（scsi0）要占一个 PCIe 槽，而 vmtest.make_vmx 的
    # 最小配置里槽位不够，VMware 会拒绝上电：
    #   [msg.pci.noslotavail] No PCIe slot available for SCSI0.
    #   [msg.lsilogic.badPCI] Unable to allocate a PCI SCSI adapter.
    #   [msg.vmxlsilogic.poweronFailed] Failed to configure 'scsi0'.
    # 但只写 present=TRUE 是不够的 —— 还得给 virtualDev=pcieRootPort 且
    # functions=8，否则每个根端口只暴露 1 个功能位，照样没槽。
    # 这几行是照着用户那台真机的 vmx 抄的。
    out = ['pciBridge0.present = "TRUE"']
    for i in (4, 5, 6, 7):
        out += [f'pciBridge{i}.present = "TRUE"',
                f'pciBridge{i}.virtualDev = "pcieRootPort"',
                f'pciBridge{i}.functions = "8"']
    ctrls = set()
    for spec, kind, path in ((disk, "disk", vmdk), (cd, "cdrom-image", iso)):
        if not spec:
            continue
        ctrl = spec.split(":")[0]
        if ctrl not in ctrls:
            ctrls.add(ctrl)
            out.append(f'{ctrl}.present = "TRUE"')
            if ctrl == "scsi0":
                # 与用户实机一致：LSI SAS 1068（不是默认的 BusLogic / paravirt）
                out.append('scsi0.virtualDev = "lsisas1068"')
        out += [f'{spec}.present = "TRUE"',
                f'{spec}.deviceType = "{kind}"',
                f'{spec}.fileName = "{path}"']
        if kind == "disk":
            out += [f'{spec}.mode = "persistent"', f'{spec}.redo = ""']
        else:
            out.append(f'{spec}.startConnected = "TRUE"')
    out.append(f'bios.bootOrder = "{order}"')
    return out


def run_case(name, wait, mem, cpus, iso, img, blank):
    cd, disk, src, order, _ = CASES[name]
    tag = name.replace("-", "_")
    vmx = os.path.join(VM_DIR, f"bus_{tag}.vmx")
    vmdk = os.path.join(VM_DIR, f"bus_{tag}.vmdk")

    # 先借 vmtest.make_vmx 生成公共配置（串口/固件/内存），设备段整体重写
    vmtest.make_vmx(vmdk, vmx, firmware="bios", mem=mem, cpus=cpus,
                    serial_pipe=None, iso_path=None, boot="disk")
    text = open(vmx, "r", encoding="latin-1").read()
    text = "\n".join(l for l in text.split("\n")
                     if not l.strip().startswith(
                         ("ide0:0", "ide1:0", "usb.present", "ehci.present",
                          "bios.bootOrder", "pciBridge")))
    block = "\n".join(device_block(cd, disk, iso, vmdk, order))
    # virtualHW 16 的 PCIe 拓扑没法给 LSI SAS 分槽；用户真机是 18。
    text = text.replace('virtualHW.version = "16"', 'virtualHW.version = "18"')
    i = text.index("virtualHW.productCompatibility")
    # 每个用例一份独立 nvram：BIOS 会把"上次从哪启动"记在 nvram 里，共用一份
    # 会让后面的用例继承前面用例的引导顺序，而失败时的表现是"CD 用例莫名从盘启动"。
    # 以前靠每轮删掉共用 nvram 来绕，但这台机器有单轮删除次数阈值，跑满 9 轮会被拦。
    text = (text[:i] + f'nvram = "bus_{name}.nvram"\n' + block + "\n" + text[i:])
    open(vmx, "w", encoding="latin-1", newline="\n").write(text)

    vmtest.make_vmdk(img if src == "img" else blank, vmdk)

    # 只截断日志，不做 unlink —— 见上面 nvram 那段的说明。
    for f in ("serial.log", "vmware.log"):
        p = os.path.join(VM_DIR, f)
        if os.path.exists(p):
            try:
                open(p, "wb").close()
            except OSError:
                pass

    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return {"name": name, "err": (r.stderr or r.stdout).strip()[:140],
                "vmx": vmx}
    time.sleep(wait)
    subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                   capture_output=True, text=True)
    time.sleep(2)

    ser = os.path.join(VM_DIR, "serial.log")
    data = open(ser, "rb").read() if os.path.exists(ser) else b""
    vmlog = os.path.join(VM_DIR, "vmware.log")
    hits = []
    if os.path.exists(vmlog):
        for line in open(vmlog, "rb").read().decode("utf-8", "replace").splitlines():
            if any(k.lower() in line.lower() for k in CLIHLT_KEYS):
                hits.append(line.strip())
    return {"name": name, "serial": data, "clihlt": hits, "vmx": vmx}


def verdict(r):
    if "err" in r:
        return False, "VM 启动失败: " + r["err"]
    d = r["serial"]
    bad = []
    if b"D:" not in d:
        bad.append("stage2 没执行（串口无 D:）")
    if b"l:" not in d:
        bad.append("没进 load_payload（无 l:）")
    if b"L" not in d:
        bad.append("load_payload 没走完（无 L）")
    if BANNER.encode() not in d:
        bad.append("内核横幅未出现")
    if b"REYNUX:" in d:
        bad.append("引导器报错 " + repr(d.split(b"REYNUX:", 1)[1][:48]))
    if r["clihlt"]:
        bad.append("%d 条 CLIHLT/禁用 CPU" % len(r["clihlt"]))
    return (not bad), ("; ".join(bad) if bad else "OK")


def crumbs(d):
    """截出 stage2 的面包屑段（到 L 为止）。"""
    if b"D:" not in d:
        return b""
    s = d[d.index(b"D:"):]
    i = s.find(b"L")
    return s[:i + 1] if i >= 0 else s[:90]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wait", type=int, default=28)
    ap.add_argument("--only", default=None)
    ap.add_argument("--mem", type=int, default=2048)
    ap.add_argument("--cpus", type=int, default=2)
    a = ap.parse_args()

    os.makedirs(VM_DIR, exist_ok=True)
    iso_src = os.path.join(ROOT, "build", "reyaios-8.2.iso")
    img_src = os.path.join(ROOT, "build", "reyaios-8.2.img")
    for p in (iso_src, img_src):
        if not os.path.exists(p):
            raise SystemExit("先构建 " + p)

    iso = os.path.join(VM_DIR, "bus.iso")
    img = os.path.join(VM_DIR, "bus.img")
    blank = os.path.join(VM_DIR, "blank.img")
    shutil.copyfile(iso_src, iso)
    shutil.copyfile(img_src, img)
    with open(blank, "wb") as f:            # 全零盘：只占住插槽，不含任何引导码
        f.truncate(64 * 1024 * 1024)

    names = [a.only] if a.only else list(CASES)
    results, ok = [], 0
    for name in names:
        r = run_case(name, a.wait, a.mem, a.cpus, iso, img, blank)
        passed, why = verdict(r)
        ok += passed
        results.append((name, passed, why, r))
        print(f"\n=== {name:10} {'PASS' if passed else 'FAIL'}  {why}", flush=True)
        print("    stage2: %r" % crumbs(r.get("serial", b"")))
        print("    串口 %d 字节" % len(r.get("serial", b"")))

    print("\n================ 汇总 ================")
    for name, passed, why, r in results:
        print(f"  {name:10} {'PASS' if passed else 'FAIL'}"
              f"  串口{len(r.get('serial', b'')):>6}B"
              f"  CLIHLT {len(r.get('clihlt', []))}  {why}")
    print(f"\n{ok}/{len(names)} 通过")
    return 0 if ok == len(names) else 1


if __name__ == "__main__":
    sys.exit(main())
