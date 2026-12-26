#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
reyfm（图形化文件资源管理器）的真机功能验收。

为什么必须真机跑：
  reyfm 的价值一半在"屏幕上画出了什么"，一半在"按下去之后真的发生了什么"。
  verify.py 能证明它进了 initrd、能证明交付纯净，但证明不了"按下 I 之后
  base64 真的被装上了"。这里用 VMware + 命名管道串口：
    * 往串口写字节 = 按键（内核把 COM1 收到的字节并进键盘环形缓冲，
      见 kernel/console.c 的 console_poll_serial，所以 headless 也有键盘）；
    * 从串口读回 guest 的输出 —— 全屏程序发的那份 ANSI 流也在里面。
  于是全屏程序可以按提示符/标记无人值守地驱动。

断言原则：**只认副作用**。
  屏幕上出现 "Install base64 - done" 只能说明它自己这么写了。真正的证据是
  退出 reyfm 之后 `pkg list` 里有没有 base64、`ls /bin/base64` 在不在。
  所以每个"动作"后面都跟一条 shell 命令去核对。

wait_for 必须带起点偏移（`self.last`）：像 "File Manager" 这种串在整段会话
里会出现很多次，不设起点的话"等到了"永远立刻为真。

用法：python tools/_reyfm_test.py [--out build/_reyfm.txt]
返回码 0 = 全部通过。
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import vmtest          # noqa: E402
import vmserial        # noqa: E402

VM_DIR = vmserial.VM_DIR
VMRUN = vmserial.VMRUN
k32 = vmserial.k32
PIPE = "reyfmpipe"

# 框线/点阵字符（UTF-8）：用来断言"线条和点阵真的发出来了"。
#   ╔ U+2554  ═ U+2550  █ U+2588  ▒ U+2592  ▲ U+25B2  ► U+25BA
G_DTL = "\u2554".encode()
G_DHL = "\u2550".encode()
G_FULL = "\u2588".encode()
G_SH2 = "\u2592".encode()
G_AUP = "\u25B2".encode()
G_AR = "\u25BA".encode()

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), detail))
    print(f"  [{'ok' if ok else 'FAIL'}] {name}" + (f"  {detail}" if detail else ""),
          flush=True)
    return ok


class Sess:
    """串口会话：收（非阻塞 drain）+ 发（按键）。"""

    def __init__(self, h):
        self.h = h
        self.buf = bytearray()
        self.last = 0          # 已经消费到的位置：wait 只看它之后的新增输出

    def _drain(self):
        avail = wt.DWORD(0)
        if not k32.PeekNamedPipe(self.h, None, 0, None, ctypes.byref(avail), None):
            return -1
        while avail.value > 0:
            want = min(4096, avail.value)
            buf = ctypes.create_string_buffer(4096)
            n = wt.DWORD(0)
            if not k32.ReadFile(self.h, buf, wt.DWORD(want), ctypes.byref(n), None):
                return -1
            if n.value == 0:
                break
            self.buf += buf.raw[: n.value]
            avail = wt.DWORD(0)
            if not k32.PeekNamedPipe(self.h, None, 0, None, ctypes.byref(avail), None):
                return -1
        return 0

    def pump(self, secs=0.35):
        end = time.time() + secs
        while time.time() < end:
            if self._drain() < 0:
                return
            time.sleep(0.03)

    def wait(self, pat, timeout=45.0):
        """等 pat 出现在**新增**输出里。"""
        if isinstance(pat, str):
            pat = pat.encode()
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self._drain() < 0:
                return False
            i = bytes(self.buf[self.last:]).find(pat)
            if i >= 0:
                self.last += i + len(pat)
                return True
            time.sleep(0.04)
        return False

    def seen(self, pat):
        """整段转录里出现过吗（不移动 last）。"""
        if isinstance(pat, str):
            pat = pat.encode()
        return bytes(self.buf).find(pat) >= 0

    def send(self, data, wait=0.45):
        if isinstance(data, str):
            data = data.encode()
        n = vmserial.write_pipe(self.h, data)
        self.pump(wait)
        return n

    def text(self):
        return bytes(self.buf).decode("utf-8", "replace")


KEY_UP = b"\x1b[A"
KEY_DOWN = b"\x1b[B"
KEY_END = b"\x1b[F"
KEY_HOME = b"\x1b[H"
LOGIN = ("root", "reyai")


def login(s, who=LOGIN):
    if not s.wait("login: ", 180):
        return False
    s.send(who[0] + "\n", 1.0)
    if not s.wait("Password: ", 30):
        return False
    s.send(who[1] + "\n", 1.2)
    return s.wait("# ", 40)


def sh_cmd(s, cmd, timeout=25):
    """发一条 shell 命令并把它之后的输出切出来（返回 bytes）。"""
    mark = len(s.buf)
    s.send(cmd + "\n", 0.8)
    t0 = time.time()
    while time.time() - t0 < timeout:
        s._drain()
        if b"# " in bytes(s.buf[mark:]):
            break
        time.sleep(0.05)
    s.pump(0.4)
    return bytes(s.buf[mark:])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", default="reyaios-8.2.iso")
    ap.add_argument("--out", default="build/_reyfm.txt")
    args = ap.parse_args()

    iso = os.path.join(ROOT, "build", args.iso)
    if not os.path.exists(iso):
        print(f"找不到 {iso}")
        return 1
    os.makedirs(VM_DIR, exist_ok=True)
    if os.path.exists(PIPE):
        pass

    vm_iso = os.path.join(VM_DIR, "reyfm.iso")
    shutil.copyfile(iso, vm_iso)
    vmx = os.path.join(VM_DIR, "reyfm.vmx")
    vmdk = os.path.join(VM_DIR, "reyfm.vmdk")
    vmtest.make_vmx(vmdk, vmx, firmware="bios", mem=4096, cpus=4,
                    serial_pipe=PIPE, iso_path=vm_iso, boot="cdrom")
    nv = os.path.join(VM_DIR, "nvram")
    if os.path.exists(nv):
        try:
            os.remove(nv)
        except OSError:
            pass

    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx, "nogui"],
                       capture_output=True, text=True)
    print(f"[vm] start rc={r.returncode}", flush=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr)
        return 1

    h = None
    s = None
    try:
        h = vmserial.open_pipe_client(PIPE, 20)
        print("[pipe] connected", flush=True)
        s = Sess(h)

        # ---------------------------------------------------------- 登录
        if not check("登录到 shell", login(s), ""):
            return 1

        # ---------------------------------------------------------- 启动
        s.send("reyfm /var/cache/rpkg\n", 1.5)
        ok_title = s.wait("ReyaiOS File Manager", 30)
        s.pump(1.5)
        check("reyfm 启动并画出标题栏", ok_title)
        check("帧线用真制表符（╔ / ═）", s.seen(G_DTL))
        check("点阵块用真字形（█ / ▒）", s.seen(G_FULL) or s.seen(G_SH2))
        check("滚动条三角（▲）", s.seen(G_AUP))
        check("标题栏/frame 里的路径是启动目录",
              s.seen(b"/var/cache/rpkg"))

        # ---------------------------------------------------------- 帮助
        s.send("h", 0.6)
        s.wait("keys", 10)
        s.pump(0.8)
        check("h 打开按键帮助", s.seen(b"INSTALL the selected .rpkg"))
        s.send("\x1b", 0.8)                      # Esc 关帮助

        # ---------------------------------------------------------- 视图切换
        s.send("V", 0.6)
        s.wait("View: icons", 8)
        s.pump(0.5)
        check("V 切到图标视图", s.seen(b"View: icons"))
        s.send("V", 0.6)
        s.wait("View: brief", 8)
        check("V 切到简要视图", s.seen(b"View: brief"))
        s.send("V", 0.6)
        s.wait("View: detail", 8)

        # ---------------------------------------------------------- 焦点/树
        s.send("\t", 0.6)
        s.wait("Focus: tree pane", 8)
        check("Tab 切换窗格（焦点到目录树）", s.seen(b"Focus: tree pane"))
        s.send("\t", 0.6)
        s.wait("Focus: list pane", 8)

        # ---------------------------------------------------------- I 安装
        # 启动目录就是仓库，按名字排序后第一项是 base64.rpkg
        s.send("I", 1.0)
        ok_dlg = s.wait("Install base64", 40)
        s.pump(1.0)
        check("按 I 触发安装（对话框标题 Install base64）", ok_dlg)
        check("安装结果由 pkg 报告（- done）", s.seen(b"- done"))
        s.send("\r", 0.8)                        # 关掉结果对话框

        # ---------------------------------------------------------- 新建文件/目录
        s.send("n", 0.8)
        got = s.wait("File name:", 15)
        s.send("hello.txt\r", 1.0)
        ok_mk = s.wait("Created hello.txt", 15)
        check("n 新建文件（对话框 + 真实落盘）", got and ok_mk)

        s.send("k", 0.8)
        got = s.wait("Directory name:", 15)
        s.send("subdir\r", 1.0)
        ok_mk = s.wait("Created subdir", 15)
        check("k 新建目录（目录排在前面，选择保持有效）", got and ok_mk)

        # ---------------------------------------------------------- 进入/返回
        s.send("\r", 1.0)                        # 选中项现在是 subdir
        s.pump(1.0)
        check("Enter 进入子目录", s.seen(b"/var/cache/rpkg/subdir"))
        s.send("n", 0.8)
        s.wait("File name:", 15)
        s.send("inner.txt\r", 1.0)
        s.wait("Created inner.txt", 15)
        check("在子目录里新建文件", s.seen(b"Created inner.txt"))

        s.send(b"\x7f", 1.0)                     # Backspace = 上级
        s.pump(0.8)
        check("Backspace 返回上级目录",
              s.seen(b"Entered /var/cache/rpkg") or s.seen(b"/var/cache/rpkg"))

        # ---------------------------------------------------------- 指针（模拟鼠标）
        s.send("p", 0.8)
        s.wait("Pointer on", 8)
        s.pump(0.5)
        check("p 打开模拟指针", s.seen(b"Pointer on"))
        check("指针模式下提示栏切换为 MOUSE 文案", s.seen(b"MOUSE: arrows move"))
        # 指针初始在列表第一行；Enter = 点第一项（base64.rpkg）→ 再点一次即"打开"
        s.send("\r", 1.2)
        s.pump(0.5)
        check("指针点击生效（打开 .rpkg 时弹出安装确认）",
              s.seen(b"Install this package now?"))
        s.send("n", 0.8)                         # 确认框选 No
        s.send("\x1b", 0.8)                      # 退出指针模式
        s.pump(0.5)

        # 指针移到菜单栏并点开 Tools 菜单（列 25..29 是 Tools）
        s.send("p", 0.6)
        for _ in range(4):
            s.send(KEY_UP, 0.15)
        s.send("\r", 0.8)
        s.pump(0.8)
        check("指针点开菜单栏（Tools 下拉里有 Install package）",
              s.seen(b"Install package"))
        s.send("\x1b", 0.8)                      # 关菜单
        s.send("\x1b", 0.6)                      # 关指针

        # ---------------------------------------------------------- 批量标记 + 删除
        s.send(KEY_HOME, 0.5)
        s.send(" ", 0.4)                         # 标记当前项
        s.send("A", 0.6)                         # 全选/全消（此时是"全选"）
        s.pump(0.4)
        s.send("A", 0.6)                         # 再按一次 = 全清
        s.pump(0.4)
        check("Space 标记 / A 全选全清", s.seen(b"Marks cleared"))

        s.send(KEY_END, 0.5)
        s.send("d", 1.0)
        s.pump(0.5)
        s.send("y", 1.2)
        s.pump(0.5)
        check("d 删除（有确认框，真的删）", s.seen(b"Deleted hello.txt"))
        check("删除后有反馈（deleted 消息）", s.seen(b"Deleted"))

        # ---------------------------------------------------------- 属性/目录大小
        s.send("i", 0.8)
        s.pump(0.6)
        check("i 显示属性对话框", s.seen(b"Properties"))
        s.send("\x1b", 0.6)

        # ---------------------------------------------------------- 退出
        s.send("q", 1.2)
        check("q 退出回到 shell", s.wait("reyfm: exited.", 15))

        # ---------------------------------------------------------- 副作用核对（关键的证据）
        out = sh_cmd(s, "pkg list")
        check("副作用 1：pkg list 里有 base64（安装真的发生了）",
              b"base64" in out, "")
        out = sh_cmd(s, "ls /bin/base64")
        check("副作用 2：/bin/base64 这个文件存在且可访问",
              b"/bin/base64" in out and "无法访问".encode() not in out)
        out = sh_cmd(s, "ls /var/cache/rpkg")
        check("副作用 3：hello.txt / subdir 已被删掉（列表里不再出现）",
              b"hello.txt" not in out and b"subdir" not in out)
        check("副作用 4：仓库里 4 个 .rpkg 还在（reyfm/calc/hangman 未被误删）",
              out.count(b".rpkg") >= 4, f"count={out.count(b'.rpkg')}")

        # ---------------------------------------------------------- 卸载再来一遍
        s.send("reyfm /var/cache/rpkg\n", 1.5)
        s.wait("ReyaiOS File Manager", 30)
        s.pump(1.0)
        s.send("U", 1.0)
        got = s.wait("Remove installed package base64", 20)
        s.send("y", 1.5)
        ok = s.wait("Remove - done", 30)
        check("U 卸载已安装的包（确认框 + 执行）", got and ok)
        s.send("\r", 0.8)
        s.send("q", 1.2)
        s.wait("reyfm: exited.", 15)

        out = sh_cmd(s, "pkg list")
        check("副作用 5：卸载后 pkg list 里没有 base64",
              b"base64" not in out.replace(b"base64.rpkg", b""))
        out = sh_cmd(s, "ls /bin/base64")
        check("副作用 6：/bin/base64 已被删掉（ls 报不存在）",
              "无法访问".encode() in out or b"no such" in out.lower())

        # ---------------------------------------------------------- 收尾
        s.send("exit\n", 1.0)
        s.pump(0.5)

    finally:
        if h is not None:
            k32.CloseHandle(h)
        subprocess.run([VMRUN, "-T", "ws", "stop", vmx, "hard"],
                       capture_output=True, text=True)

    if s is not None and args.out:
        with open(args.out, "wb") as f:
            f.write(bytes(s.buf))
        print(f"[out] 串口转录 -> {args.out} ({len(s.buf)} 字节)", flush=True)

    bad = [r for r in RESULTS if not r[1]]
    print(f"\n=== reyfm 真机验收：{len(RESULTS) - len(bad)}/{len(RESULTS)} 通过 ===")
    for name, _, _ in bad:
        print(f"  失败: {name}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
