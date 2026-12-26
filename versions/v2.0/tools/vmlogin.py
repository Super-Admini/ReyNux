#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
ReyaiOS「登录 → 执行命令 → 注销」链路的提示符驱动自动化测试。

为什么单独一个脚本（而不是复用 vmserial.py）：
  vmserial.py 按**固定间隔**发命令。登录链路上每一步的耗时不同（内核启动 →
  账号库读取 → sha256 校验 → fork/exec shell），固定间隔必然在某些步骤上
  过早或过晚 —— 过早发出的字符会被**上一个提示符**读走，于是"密码"变成空、
  "date" 变成用户名。实测就是这样一串看起来像"认证失败"的假象。
  这里的规则是硬的：**看见哪个提示符，才发对应的回答**。

为什么还要判"失败即停"：
  登录失败时 init 会立刻回到 `reyai login:`，如果继续按队列发，剩下的命令会
  被当作用户名逐个消费掉，转录看着"每步都有反应"，实际上一次都没登录成功。
  所以一旦在等到 shell 提示符之前看到 "Login incorrect" 就直接判失败。

用法：
    # 光盘启动（不用装盘，最快的回归）
    python tools/vmlogin.py --boot cd --out build/_login_cd.txt
    # 硬盘启动（安装结果的最终验收）
    python tools/vmlogin.py --boot disk --cmds "date,free,ps,ls /bin,exit" \
        --out build/_login_disk.txt
返回码：0 = 全链通过；1 = 失败（失败点会打印在 stdout，并落在 --out 转录里）。
"""
import argparse
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import vmserial
import vmtest

VM_DIR = vmserial.VM_DIR
VMRUN = vmserial.VMRUN

LOGIN_PROMPT = b"login: "
PASS_PROMPT = b"Password: "
BAD_LOGIN = b"Login incorrect"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--firmware", default="bios", choices=("bios", "efi"),
                    help="固件类型。四条启动路径 = {光盘,硬盘} × {bios,efi}，"
                         "换一个值就换一条路径 —— 四条都要能走到 login:")
    ap.add_argument("--boot", default="cd", choices=("cd", "disk", "installed"),
                    help="cd = 只用光盘；disk = 只用构建产出的可引导盘镜像；"
                         "installed = 用 VM 目录里**当前那块盘**（安装程序刚写完的"
                         "目标盘）原样启动 —— 这才是'装好的系统能独立跑'的验收")
    ap.add_argument("--iso", default="reyaios-8.2.iso")
    ap.add_argument("--img", default="reyaios-8.2.img")
    ap.add_argument("--user", default="root")
    ap.add_argument("--pass", dest="pwd", default="reyai")
    ap.add_argument("--cmds", default="date,free,ps,ls /bin,exit",
                    help="登录成功后依次执行的命令；空串表示登录后就退出")
    ap.add_argument("--out", default="build/_login.txt")
    ap.add_argument("--pipe", default="reynuxserial")
    ap.add_argument("--seconds", type=int, default=240)
    ap.add_argument("--mem", type=int, default=4096)
    ap.add_argument("--cpus", type=int, default=4)
    args = ap.parse_args()

    vmx = os.path.join(VM_DIR, "reynux.vmx")
    vm_iso = os.path.join(VM_DIR, "reynux.iso")
    vm_vmdk = os.path.join(VM_DIR, "reynux.vmdk")
    flat = os.path.join(VM_DIR, "reynux-flat.vmdk")

    # ---- 介质刷新：与 vminstall.py 同样的理由，介质不刷新 = 测的是上一次的产物
    if args.boot == "cd":
        src = os.path.join(ROOT, "build", args.iso)
        if not os.path.exists(src):
            print(f"找不到 {src}")
            return 1
        import shutil
        shutil.copyfile(src, vm_iso)
        print(f"[vm] 光盘已刷新 {os.path.getsize(src)} 字节", flush=True)
        vmtest.make_vmx(vm_vmdk, vmx, firmware=args.firmware, mem=args.mem,
                        cpus=args.cpus, serial_pipe=args.pipe,
                        iso_path=vm_iso, boot="cdrom")
    else:
        if args.boot == "installed":
            # 一点都不碰 flat vmdk：它就是安装程序的产物。覆盖掉就等于
            # "用构建出来的盘冒充安装结果"，验收会变成假通过。
            if not os.path.exists(flat):
                print(f"找不到 {flat}（先跑 tools/vminstall.py 安装）")
                return 1
            print(f"[vm] 用当前盘原样启动 {os.path.getsize(flat)} 字节",
                  flush=True)
        else:
            src = os.path.join(ROOT, "build", args.img)
            if not os.path.exists(src):
                print(f"找不到 {src}")
                return 1
            print(f"[vm] 硬盘刷新为构建产出的盘镜像 {os.path.getsize(src)} 字节",
                  flush=True)
            vmtest.make_vmdk(src, vm_vmdk)     # 内部会把 img 拷成 flat extent
        # 只挂硬盘、不挂光驱：这是"拔掉安装盘也能起来"的直接证据
        vmtest.make_vmx(vm_vmdk, vmx, firmware=args.firmware, mem=args.mem,
                        cpus=args.cpus, serial_pipe=args.pipe,
                        iso_path=vm_iso, boot="disk")

    # nvram 里记着上次的启动项顺序；不清掉会跑到"上次那台机器"上
    nv = os.path.join(VM_DIR, "nvram")
    if os.path.exists(nv):
        try:
            os.remove(nv)
        except OSError as e:
            print(f"[warn] 无法删除 nvram（{e}）", flush=True)

    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"[vm] start rc={r.returncode}", flush=True)
    if r.returncode != 0:
        print(r.stderr)
        return 1

    cmds = [c for c in args.cmds.split(",") if c.strip()]
    # 只有用例里真的要求 exit 时才去等注销提示符，否则等一个永远不会出现的
    # 东西 —— 那是脚本的假失败，不是被测系统的问题。
    need_exit = bool(cmds) and cmds[-1].strip().split()[0] == "exit"
    out = bytearray()
    h = None
    ok = False
    why = "超时"
    t0 = time.time()
    deadline = t0 + args.seconds
    try:
        for _ in range(200):
            try:
                h = vmserial.open_pipe_client(args.pipe)
                break
            except OSError:
                time.sleep(0.25)
        else:
            print("[pipe] 连不上", flush=True)
            return 1
        print("[pipe] connected", flush=True)

        # 状态机：'user' → 'pass' → 'shell' → 'cmds' → 'logout'
        state = "user"
        scan = 0          # 在累积缓冲里已消费到的位置
        ci = 0
        next_send = 0.0
        shell_hits = 0

        while time.time() < deadline:
            if vmserial.drain(h, out) < 0:
                print("\n[pipe] guest 端断开", flush=True)
                why = "串口断开"
                break
            buf = bytes(out)
            now = time.time()

            if now >= next_send:
                if state == "user":
                    p = buf.find(LOGIN_PROMPT, scan)
                    if p >= 0:
                        scan = p + len(LOGIN_PROMPT)
                        # 登录失败会重新出现 login:，此时 account 还能再试一次；
                        # 只有在**已经发过密码**之后再次看到 login: 才算失败。
                        nw = vmserial.write_pipe(h, args.user.encode() + b"\n")
                        print(f"\n[login] 用户名 -> {args.user} ({nw}B)", flush=True)
                        state = "pass"
                        next_send = now + 1.0
                elif state == "pass":
                    p = buf.find(PASS_PROMPT, scan)
                    if p >= 0:
                        scan = p + len(PASS_PROMPT)
                        nw = vmserial.write_pipe(h, args.pwd.encode() + b"\n")
                        print(f"[login] 口令 -> {'*' * len(args.pwd)} ({nw}B)",
                              flush=True)
                        state = "shell"
                        next_send = now + 1.5
                elif state == "shell":
                    if buf.find(BAD_LOGIN, scan) >= 0:
                        why = "认证被拒（Login incorrect）"
                        break
                    p = buf.find(b"@reyai:", scan)
                    if p >= 0:
                        scan = p + 8
                        shell_hits += 1
                        print(f"[login] 登录成功，已进入 shell "
                              f"({now - t0:.1f}s)", flush=True)
                        state = "cmds"
                        next_send = now + 0.5
                elif state == "cmds":
                    if ci < len(cmds):
                        nw = vmserial.write_pipe(h, cmds[ci].encode() + b"\n")
                        print(f"[cmd {ci + 1}/{len(cmds)}] {cmds[ci]} ({nw}B)",
                              flush=True)
                        ci += 1
                        # 等这一条跑完：要么出现新的提示符，要么到下一轮再看
                        next_send = now + 0.4
                        state = "cmdwait"
                    elif need_exit:
                        state = "logout"
                    else:
                        # 队列里没有 exit：到此为止。进入这里的前提是"最后一条
                        # 命令的提示符已经回来"（cmdwait 只在看见新提示符后才
                        # 切回 cmds），所以此刻输出已经采全，可以直接判通过。
                        # 之前这里一律去等注销提示符，结果"没要求注销"的用例
                        # 必然跑满 240 秒然后报 FAIL —— 假失败会掩盖真问题。
                        ok = True
                        why = "命令全部执行完毕（未要求注销）"
                        break
                elif state == "cmdwait":
                    p = buf.find(b"@reyai:", scan)
                    if p >= 0:
                        scan = p + 8
                        shell_hits += 1
                        next_send = now + 0.3
                        state = "cmds"
                    elif need_exit and ci == len(cmds) and \
                            (buf.find(b"[logged out]", scan) >= 0 or
                             buf.find(LOGIN_PROMPT, scan) >= 0):
                        # exit 之后 shell 进程没了，@reyai: 提示符不会再出现 ——
                        # 注销的标志是 init 打印的 [logged out] 和重新出现的
                        # login: 提示符。只等 @reyai: 会空转到超时，报假失败。
                        ok = True
                        why = "已注销并回到登录提示符"
                        break
                elif state == "logout":
                    if buf.find(LOGIN_PROMPT, scan) >= 0 or \
                       buf.find(b"[logged out]", scan) >= 0:
                        ok = True
                        why = "整链通过"
                        break
                    next_send = now + 0.5
            time.sleep(0.05)

        # 收尾采集
        end_at = time.time() + 3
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
    print(f"[result] {'PASS' if ok else 'FAIL'} — {why} "
          f"(shell 提示符出现 {shell_hits} 次，耗时 {time.time() - t0:.1f}s)",
          flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
