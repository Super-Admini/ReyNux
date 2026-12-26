#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
ReyNux/ReyaiOS — 用「命名管道串口」做交互式自动化测试。

为什么需要这个：
  本机 VMware 没有可用键鼠注入通道（vmrun 只能 copyFile/runProgram/captureScreen），
  所以 PS/2 键盘在 headless 下等于不可用。内核因此把 COM1 接收轮询并进键盘
  环形缓冲（kernel/console.c:console_poll_serial，挂在 1kHz tick 上）。
  把 VM 串口接成命名管道后，「读串口输出 + 往串口写按键」就是完整的交互终端 ——
  可以无人值守地走完"登录 → 执行命令 → 退出"。

管道角色：**VMware 当服务端**（vmx: serial0.pipe.endPoint = "server"），
本脚本当客户端去连。反过来（我们建服务端、VMware 当客户端）vmware.log 会报
    [msg.serial.pipe.win32.connect.protocol] serial0: The server process that
    created the "\\.\pipe\reynuxserial" named pipe did not set it up as expected.
然后直接 disconnect —— VMware 对服务端管道的属性有额外要求，没必要去猜。
让 VMware 建、我们连，最省事。

注意：必须在 `vmrun start` **之后**再连（服务端是 VM 建的）；
连上之前 guest 往串口写的东西会丢，所以要尽快连。

----------------------------------------------------------------------------
两个踩过的坑（都留在这里，别再用别的写法）：

1) **不要在同一个句柄上并发读写。**
   以同步方式打开的管道句柄（dwFlagsAndAttributes = 0），Windows 只允许
   **一个**未完成的 I/O。原来用一个读线程持续阻塞在 ReadFile 上，于是主线程
   的 WriteFile 拿不到 I/O 槽位，实测直接返回 ERROR_NO_DATA(232)
   「The pipe is being closed」—— 看起来像"对端把管道关了"，实际是
   "这个句柄同时只能排一个操作"。症状极具误导性：**能读到 guest 输出，
   一个字节也送不进去**。
   改成 FILE_FLAG_OVERLAPPED + 每操作自带 OVERLAPPED/事件，读和写确实能
   各自排队了，但 ctypes 手工拼 OVERLAPPED 结构在本机直接让 Python
   **段错误**（进程 SIGSEGV，连 traceback 都没有）。
   最终方案最土也最稳：**单线程轮询**。用 PeekNamedPipe 先问"有没有数据"，
   有才 ReadFile（必然立即返回），没有就 sleep 50ms。任何时刻句柄上最多
   只有一个未完成操作，不需要线程、不需要 OVERLAPPED。

2) **收尾必须先关管道，再关虚拟机。**
   VMware 的串口管道服务端要等客户端断开才会随 VM 退出；反过来先调
   `vmrun stop` 的话，stop 在等 VM 退出、VM 在等我们松手 —— 循环等待，
   实测卡 5 分钟以上，而且两边都在"正常"地等，没有任何提示。
"""
import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import sys
import time

VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
VM_DIR = os.environ.get("REYNUX_VMDIR") or r"D:\reynuxvm"

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

k32.CreateFileW.restype = wt.HANDLE
k32.CreateFileW.argtypes = [
    wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.c_void_p, wt.DWORD, wt.DWORD,
    wt.HANDLE,
]
k32.ReadFile.restype = wt.BOOL
k32.ReadFile.argtypes = [
    wt.HANDLE, ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD),
    ctypes.c_void_p,
]
k32.WriteFile.restype = wt.BOOL
k32.WriteFile.argtypes = [
    wt.HANDLE, ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD),
    ctypes.c_void_p,
]
k32.PeekNamedPipe.restype = wt.BOOL
k32.PeekNamedPipe.argtypes = [
    wt.HANDLE, ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD),
    ctypes.POINTER(wt.DWORD), ctypes.POINTER(wt.DWORD),
]
k32.CloseHandle.restype = wt.BOOL
k32.CloseHandle.argtypes = [wt.HANDLE]


def open_pipe_client(name, timeout=15.0):
    """连接 VMware 建好的命名管道服务端（轮询重试，直到出现或超时）。"""
    path = r"\\.\pipe" + "\\" + name
    deadline = time.time() + timeout
    last = 0
    while time.time() < deadline:
        h = k32.CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, None,
                            OPEN_EXISTING, 0, None)
        if h != INVALID_HANDLE_VALUE:
            return h
        last = ctypes.get_last_error()
        time.sleep(0.2)
    raise OSError(f"cannot connect to {path} (last error {last})")


def write_pipe(h, data: bytes):
    """同步写。返回写入字节数；失败返回 -errno。"""
    n = wt.DWORD(0)
    buf = ctypes.create_string_buffer(data, len(data))
    ok = k32.WriteFile(h, buf, wt.DWORD(len(data)), ctypes.byref(n), None)
    if not ok:
        return -ctypes.get_last_error()
    return n.value


def drain(h, out: bytearray):
    """把当前可读的串口数据全部读出来（非阻塞）。

    返回本轮的字节数；管道断开返回 -1。
    """
    avail = wt.DWORD(0)
    if not k32.PeekNamedPipe(h, None, 0, None, ctypes.byref(avail), None):
        return -1
    if avail.value == 0:
        return 0
    got = 0
    while avail.value > 0:
        want = min(4096, avail.value)
        buf = ctypes.create_string_buffer(4096)
        n = wt.DWORD(0)
        if not k32.ReadFile(h, buf, wt.DWORD(want), ctypes.byref(n), None):
            return -1
        if n.value == 0:
            break
        chunk = buf.raw[: n.value]
        out += chunk
        sys.stdout.write(chunk.decode("utf-8", "replace"))
        sys.stdout.flush()
        got += n.value
        avail = wt.DWORD(0)
        if not k32.PeekNamedPipe(h, None, 0, None, ctypes.byref(avail), None):
            return got
    return got


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=int, default=20)
    ap.add_argument("--pipe", default="reynuxserial")
    ap.add_argument("--lines", default="help,info,yield",
                    help="按顺序发送的行（逗号分隔）；一行一条命令")
    ap.add_argument("--send-after", type=float, default=4.0,
                    help="连接之后等多少秒再发第一行")
    ap.add_argument("--gap", type=float, default=2.5,
                    help="两行之间的间隔秒数")
    ap.add_argument("--out", default="", help="把完整转录写到该文件")
    ap.add_argument("--linger", type=float, default=2.0,
                    help="最后一行发完后再采集多少秒")
    args = ap.parse_args()

    vmx = os.path.join(VM_DIR, "reynux.vmx")
    if not os.path.exists(vmx):
        print("reynux.vmx not found; run tools/vmtest.py --serial-pipe X --vmx-only")
        return 1

    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"[vm] start rc={r.returncode} {r.stdout.strip()}", flush=True)
    if r.returncode != 0:
        print(r.stderr)
        return 1

    # 从这里开始无论成败都必须把 VM 关掉，否则下一轮 vmrun start 会因为
    # "VM 已在运行"直接失败 —— 那个报错看起来和串口测试毫无关系。
    h = None
    out = bytearray()
    lines = [l for l in args.lines.split(",") if l]
    try:
        try:
            h = open_pipe_client(args.pipe)
        except OSError as e:
            print(f"[pipe] {e}", flush=True)
            return 1
        print("[pipe] connected", flush=True)

        # 时间预算：等首行 + 每行间隔 + 收尾采集，再留一段硬上限兜底。
        # 硬上限是必要的：guest 崩了以后串口不会有任何数据，而"等数据"的
        # 循环如果只看"有没有数据"就会永远转下去。
        t0 = time.time()
        deadline = t0 + args.send_after + args.gap * len(lines) + args.linger + 15.0
        next_send = t0 + args.send_after
        queue = list(lines)

        while time.time() < deadline:
            if drain(h, out) < 0:
                print("\n[pipe] guest 端断开", flush=True)
                break
            now = time.time()
            if queue and now >= next_send:
                cmd = queue.pop(0)
                nw = write_pipe(h, (cmd + "\n").encode())
                note = "" if nw > 0 else "  <-- 写入失败！"
                print(f"\n>>> [sent] {cmd!r} ({nw} bytes){note}", flush=True)
                next_send = now + args.gap
                if not queue:
                    deadline = now + args.linger + 1.0
            time.sleep(0.05)

        # 收尾：把剩余的串口数据采干净
        end_at = time.time() + args.linger
        while time.time() < end_at:
            drain(h, out)
            time.sleep(0.05)
    finally:
        # 顺序是硬性的：先放管道，再关 VM。见文件头注释 2)。
        if h is not None:
            k32.CloseHandle(h)
        subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                       capture_output=True, text=True)

    if args.out:
        with open(args.out, "wb") as f:
            f.write(bytes(out))
    print("\n=== end of serial transcript ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
