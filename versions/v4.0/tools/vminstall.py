#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
ReyaiOS 安装流程的**提示符驱动**自动化测试。

与 vmserial.py 的区别（为什么需要另写一个）：
  vmserial.py 按**固定时间间隔**发命令，适合"登录 → 跑几条只读命令 → 退出"
  这类每步耗时相近的场景。但安装程序不同：

    * 目标设备号 → 自检要跑 10 个探针（约 15 秒，且随盘速浮动）
    * 自检完成 → 打印安装计划 → 停在 "确认写入？" 等 yes

  用固定间隔发，输入会**串到下一个提示符上**：实测把 "0\n" 和 "yes\n"
  按 22 秒间隔发，结果 yes 落在自检之前，被当成"设备号"读走；
  而设备号的回车落在 "确认写入？" 上，空行 != yes，安装直接被取消
  （输出 "已取消，未写入任何内容"，看着像脚本写错，其实是时序错位）。

  正确做法是**看输出决定下一步**：等到看见某个提示符再发对应的回答。

本脚本还额外做两件事：
  1. 记录每一步的等待耗时，便于判断该调 timeout 还是找性能问题；
  2. 收尾时把完整转录写文件，便于事后 grep（本机 PowerShell stdout 不回显，
     所以一律落盘再读）。

用法：
    python tools/vminstall.py --img reyaios-8.2.img --iso reyaios-8.2.iso \
        --out build/_install.txt [--seconds 420] [--mem 4096] [--cpus 4]
"""
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import vmserial  # 复用它的管道读写与 vmx 路径常量

VM_DIR = vmserial.VM_DIR
VMRUN = vmserial.VMRUN


def find(hay: bytes, needle: bytes, start: int = 0):
    """在累积输出里找 needle，返回位置；找不到返回 -1。

    一律在**累积缓冲**里找而不是只看本次新数据 —— 提示符很可能被拆成
    两次 read 返回（尤其串口分片时），只看新数据会漏判。
    """
    return hay.find(needle, start)


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--img", default="reyaios-8.2.img",
                    help="目标盘镜像（会被整体重写）")
    ap.add_argument("--iso", default="reyaios-8.2.iso")
    ap.add_argument("--pipe", default="reynuxserial")
    ap.add_argument("--out", default="build/_install.txt")
    ap.add_argument("--seconds", type=int, default=420)
    ap.add_argument("--mem", type=int, default=4096)
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--user", default="root")
    ap.add_argument("--pass", dest="pwd", default="reyai")
    ap.add_argument("--target", default="0")
    args = ap.parse_args()

    vmx = os.path.join(VM_DIR, "reynux.vmx")
    if not os.path.exists(vmx):
        print("reynux.vmx 不存在；先跑 tools/vmtest.py --boot inst --vmx-only")
        return 1

    # ---- 平台盘：把 build/<img> 拷成 VM 的 flat vmdk ----
    src_img = os.path.join(ROOT, "build", args.img)
    flat = os.path.join(VM_DIR, "reynux-flat.vmdk")
    if not os.path.exists(src_img):
        print(f"找不到 {src_img}")
        return 1
    import shutil
    shutil.copyfile(src_img, flat)

    # ---- 安装介质：把 build/<iso> 拷到 vmx 指向的位置 ----
    # **这一步绝不能省。** vmx 里光驱写死指向 D:\reynuxvm\reynux.iso，
    # 而 build/ 与 VM 目录是两个地方 —— 重新构建后不拷过来，
    # VM 读到的仍是**上一次**的安装盘，于是"改了代码但行为一模一样"，
    # 而且串口输出的内核日志看起来完全正常（它确实是能跑的内核，只是旧的）。
    # 实测代价：一次完整的 7 分钟安装测试白跑，还差点去改已经正确的代码。
    src_iso = os.path.join(ROOT, "build", args.iso)
    vm_iso = os.path.join(VM_DIR, "reynux.iso")
    if not os.path.exists(src_iso):
        print(f"找不到 {src_iso}")
        return 1
    shutil.copyfile(src_iso, vm_iso)
    print(f"[vm] 安装介质已刷新：{os.path.getsize(src_iso)} 字节", flush=True)

    # ---- vmx 必须每次重建 ----
    # **这一条也是踩出来的。** vmx 描述的是"设备怎么接线"：安装测试需要
    # 光驱（源）+ 硬盘（目标）同时挂上、且从光驱启动。而 tools/vmtest.py
    # 的 --boot disk 会生成"只有硬盘"的 vmx —— 两者共用同一个文件。
    # 只要中间跑过一次 --boot disk，再跑本脚本就会**从硬盘启动**：
    # 引导日志整段消失、1 秒多就到登录界面，看起来像"串口没接上"或
    # "登录凭据错了"，实际是根本没用安装盘。
    # 所以这里显式重建，不依赖外部 vmx 状态。
    import vmtest
    vmtest.make_vmdk(src_img, os.path.join(VM_DIR, "reynux.vmdk"))
    vmtest.make_vmx(os.path.join(VM_DIR, "reynux.vmdk"), vmx,
                    firmware="bios", mem=args.mem, cpus=args.cpus,
                    serial_pipe=args.pipe, iso_path=vm_iso, boot="inst")
    # 顺带把两个文件的 mtime 打出来。ISO 比内核源码旧就说明"忘了重新构建"，
    # 这种情况下跑出来的结果没有意义 —— 早发现比跑完 7 分钟再发现划算。
    import glob
    newest_src = 0.0
    newest_name = ""
    for pat in ("kernel/*.c", "kernel/*.h", "boot/*.asm", "user/**/*.c",
                "include/**/*.h", "build_reyai.py", "layout.py", "mkiso.py"):
        for f in glob.glob(os.path.join(ROOT, pat), recursive=True):
            m = os.path.getmtime(f)
            if m > newest_src:
                newest_src, newest_name = m, os.path.relpath(f, ROOT)
    iso_m = os.path.getmtime(src_iso)
    if newest_src > iso_m + 1.0:
        print(f"[warn] 源码 {newest_name} 比 ISO 新（差 "
              f"{newest_src - iso_m:.0f}s）—— 先重新构建再测，否则测的是旧内核！",
              flush=True)

    # nvram 留着会让 guest 记住"从硬盘启动"，装到一半重启就跑到旧系统上 ——
    # 每次测试都清掉，保证从光驱（vmx 里 boot 顺序）开始。
    # 删除失败不算致命（可能被虚拟机占用），只是提示 —— 不要因此中断测试。
    nv = os.path.join(VM_DIR, "nvram")
    if os.path.exists(nv):
        try:
            os.remove(nv)
        except OSError as e:
            print(f"[warn] 无法删除 nvram（{e}）；若启动顺序不对请手动删",
                  flush=True)

    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"[vm] start rc={r.returncode}", flush=True)
    if r.returncode != 0:
        print(r.stderr)
        return 1

    out = bytearray()
    h = None
    # 每一步都是"等到看见 pattern 才回答"。**pattern 必须是该步骤独有的，
    # 且在转录里只出现一次** —— 否则会匹配到更早的无关文本，提前把回答发出去。
    # 实测踩过：用 b"重写" 当"选择目标盘"的触发词，结果安装程序一开头就打印
    # "安装会**整体重写**目标盘"，于是回答在真正的提示符出现前 10 秒就发了。
    # 所以这里用完整的提示符句子，并且从上次匹配位置之后开始找。
    steps = [
        (b"login: ",                            args.user.encode(), "登录用户名"),
        (b"Password: ",                         args.pwd.encode(),  "登录口令"),
        (b"root@reyai:",                        b"install",         "启动安装程序"),
        ("请输入目标设备号".encode(),             args.target.encode(), "选择目标盘"),
        ("确认写入？".encode(),                   b"yes",             "确认写入"),
        ("安装完成".encode(),                     None,               "等待安装完成"),
    ]
    si = 0
    scan_from = 0
    t0 = time.time()
    deadline = t0 + args.seconds
    # 步骤 2（口令）与步骤 0（用户名）都会看到 "Password: " 之后的同名提示，
    # 但顺序固定，靠 si 递增天然区分；scan_from 保证不复用同一处匹配。
    seen_done = False
    try:
        for attempt in range(200):
            try:
                h = vmserial.open_pipe_client(args.pipe)
                break
            except OSError:
                time.sleep(0.25)
        else:
            print("[pipe] 连不上", flush=True)
            return 1
        print("[pipe] connected", flush=True)

        while time.time() < deadline:
            if vmserial.drain(h, out) < 0:
                print("\n[pipe] guest 端断开", flush=True)
                break

            if si < len(steps):
                pat, ans, name = steps[si]
                pos = bytes(out).find(pat, scan_from)
                if pos >= 0:
                    scan_from = pos + len(pat)
                    print(f"\n[step {si+1}/{len(steps)}] {name}"
                          f" — 提示 {pat!r} @{pos} ({time.time()-t0:.1f}s)",
                          flush=True)
                    if ans is not None:
                        nw = vmserial.write_pipe(h, ans + b"\n")
                        print(f"   -> 发送 {ans!r} ({nw} bytes)", flush=True)
                    si += 1
                    if ans is not None:
                        time.sleep(2.0)   # 等 guest 消化，避免抢发下一步
                    continue
            else:
                seen_done = True
                if b"[7/7]" in out:
                    print("\n[ok] 已进入回读校验阶段，等收尾", flush=True)
                    time.sleep(6)
                    break
            time.sleep(0.05)

        if not seen_done:
            print(f"\n[warn] 未走完全部步骤（停在 {si}/{len(steps)}）", flush=True)

        # 收尾采集
        end_at = time.time() + 4
        while time.time() < end_at:
            vmserial.drain(h, out)
            time.sleep(0.05)
    finally:
        if h is not None:
            vmserial.k32.CloseHandle(h)
        subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                       capture_output=True, text=True)

    if args.out:
        p = os.path.join(ROOT, args.out)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(bytes(out))
        print(f"[out] {p}", flush=True)
    print("\n=== end of serial transcript ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
