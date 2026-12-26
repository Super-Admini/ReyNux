#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""信号机制真机验收。

用**固定时序**发字节而不是等提示符：验收对象里包含"永不返回提示符"的
程序（`yes`）和"处理函数跑起来之后才继续"的程序（`sigcatch`），
vmlogin.py 那套按提示符驱动的流程发不进去。

五项验收，每项都要在串口转录里留下可逐字核对的痕迹：
  1. 用户处理函数被调用（sigcatch 自己给自己发 SIGUSR1）
  2. sigreturn 恢复现场（处理函数返回后 sleep 循环继续往下数）
  3. Ctrl+C 走用户处理函数（SIGINT #1 / #2）
  4. 改回 SIG_DFL 之后同一个信号按默认动作杀死进程（第 3 次 Ctrl+C）
  5. 默认动作对 `yes` 有效（用户报的那个场景）
  6. kill 命令（-l 列表 / 不存在的 pid 报 no such process）
  7. 用户态异常不 panic：crash pf / crash ud 只杀自己、$? = 128+signo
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
PIPE = "reynuxsigtest"
VMX = os.path.join(VM_DIR, "sig_test.vmx")
VMDK = os.path.join(VM_DIR, "sig_test.vmdk")
ISO = os.path.join(VM_DIR, "sig.iso")

out = bytearray()
h = None


def pump(sec):
    end = time.time() + sec
    while time.time() < end:
        if vmserial.drain(h, out) < 0:
            return False
        time.sleep(0.05)
    return True


def wait_for(needle, sec, start=0):
    """等到**新增的**输出里出现 needle。

    start 这个参数是必须的：提示符 `@reyai:` 在整段会话里会出现很多次，
    搜整个缓冲的话"等提示符回来"这种判断会立刻为真（旧的那次命中），
    于是"进程是否真的被终止"永远测不出来 —— 这正是本次要验的东西。
    """
    end = time.time() + sec
    while time.time() < end:
        if vmserial.drain(h, out) < 0:
            return False
        if needle in bytes(out)[start:]:
            return True
        time.sleep(0.05)
    return False


def send(b):
    return vmserial.write_pipe(h, b)


def check(name, cond, detail=""):
    print("  [%s] %s%s" % ("OK " if cond else "FAIL", name,
                           ("  — " + detail) if detail else ""))
    return bool(cond)


def main():
    os.makedirs(VM_DIR, exist_ok=True)
    if not os.path.exists(ISO):
        print("缺 %s（先拷测试构建的 ISO 过来）" % ISO)
        return 1
    vmtest.make_vmdk(os.path.join(VM_DIR, "blank.img"), VMDK)
    vmtest.make_vmx(VMDK, VMX, firmware="bios", mem=1024, cpus=2,
                    serial_pipe=PIPE, iso_path=ISO, boot="cdrom")

    p = subprocess.run([vmtest.VMRUN, "-T", "ws", "start", VMX, "nogui"],
                       capture_output=True, text=True)
    print("start rc=%d %s" % (p.returncode, (p.stdout + p.stderr).strip()[:160]))
    if p.returncode != 0:
        return 1

    results = []
    try:
        global h
        h = vmserial.open_pipe_client(PIPE, timeout=30.0)

        if not wait_for(b"reyai login:", 60):
            print("没等到 login:，串口 %d 字节" % len(out))
            print(bytes(out)[-500:])
            return 1
        send(b"root\n")
        if not wait_for(b"Password:", 12):
            print("没等到 Password:")
            return 1
        send(b"reyai\n")
        if not wait_for(b"@reyai:", 20):
            print("登录失败")
            print(bytes(out)[-500:])
            return 1
        print("[login] 已进 shell\n")

        # ---------------- kill 命令：-l 列表 ----------------
        m = len(out)
        send(b"kill -l\n")
        pump(2.5)
        seg = bytes(out)[m:]
        results.append(check("kill -l 列出信号表",
                             b"SIGTERM" in seg and b"SIGKILL" in seg))

        # ---------------- kill 命令：不存在的 pid ----------------
        m = len(out)
        send(b"kill 99999\n")
        pump(2.5)
        seg = bytes(out)[m:]
        results.append(check("kill 99999 报 no such process（-ESRCH 翻译正确）",
                             b"no such process" in seg, repr(seg[-70:])))

        # ---------------- 1 & 2：用户处理函数 + sigreturn ----------------
        m = len(out)
        send(b"sigcatch\n")
        ok_ready = wait_for(b"sigcatch: ready pid=", 15, m)
        ok_install = wait_for(b"old=0, SIGUSR1->handler old=0", 5, m)
        # 自己给自己发 SIGUSR1 -> 处理函数必须被调用
        ok_usr = wait_for(b"caught SIGUSR1 #1", 10, m)
        ok_after = wait_for(b"after self-kill, usr_count=1", 10, m)
        results.append(check("1. 用户处理函数被调用（自投 SIGUSR1）", ok_usr))
        results.append(check("1b. sys_signal 返回旧动作 SIG_DFL=0", ok_install))
        results.append(check("2. 处理函数返回后控制流接上（usr_count=1 可见）",
                             ok_after))

        # ---------------- 3：Ctrl+C 走用户处理函数 ----------------
        # 等第一行"存活心跳"，确认循环真的在跑
        ok_live = wait_for(b"[alive: int=0 usr=1", 20, m)
        results.append(check("2b. 处理函数返回后 sleep 循环继续推进",
                             ok_live))

        m = len(out)
        send(b"\x03")
        ok_int1 = wait_for(b"caught SIGINT #1", 8, m)
        results.append(check("3. Ctrl+C 走用户处理函数（SIGINT #1）", ok_int1))

        m = len(out)
        send(b"\x03")
        ok_int2 = wait_for(b"caught SIGINT #2", 8, m)
        ok_dfl = wait_for(b"SIGINT -> SIG_DFL", 5, m)
        results.append(check("3b. 第二次 Ctrl+C（SIGINT #2）", ok_int2))
        results.append(check("3c. 处理函数把动作改回 SIG_DFL", ok_dfl))

        # 再确认循环还在推进（说明两次处理函数返回都恢复了现场）
        ok_still = wait_for(b"[alive: int=2", 25, m)
        results.append(check("3d. 两次处理函数之后循环仍在推进（int=2 心跳）",
                             ok_still, "这是 sigreturn 正确性的硬证据"))

        # ---------------- 4：默认动作终止 ----------------
        m = len(out)
        send(b"\x03")
        ok_prompt = wait_for(b"@reyai:", 15, m)
        seg = bytes(out)[m:]
        results.append(check("4. 第 3 次 Ctrl+C 按默认动作终止进程、提示符回来",
                             ok_prompt and b"60 \xe8\xbd\xae\xe8\xb7\x91\xe5\xae\x8c\xe4\xba\x86" not in seg,
                             repr(seg[-60:])))

        # ---------------- 5：yes + Ctrl+C（用户报的场景） ----------------
        m = len(out)
        send(b"yes\n")
        pump(2.0)
        seg = bytes(out)[m:]
        ys_before = seg.count(ord("y"))
        m2 = len(out)
        send(b"\x03")
        ok_prompt2 = wait_for(b"@reyai:", 12, m2)
        after = bytes(out)[m2:]
        results.append(check("5. `yes` 被 Ctrl+C 终止（默认动作）",
                             ys_before > 50 and ok_prompt2
                             and after.count(ord("y")) < ys_before // 4,
                             "刷屏 %d 个 y；终止后新增 %d 个"
                             % (ys_before, after.count(ord("y")))))

        # ---------------- 7：用户态跑飞不许带走内核 ----------------
        # 这一项验的是"用户进程写错了"和"内核有 bug"在表现上必须能分开。
        # 修这条之前，用户程序随便执行一条 ud2 就会走进 isr_dispatch 的
        # panic()，屏幕上一屏 dump、机器停死 —— 排查的人会以为内核坏了。
        #
        # 期望链路：用户态异常 → 内核改写 iretq 帧 → 用户态自己调 sys_exit
        #          → shell 拿到退出码 → `$?` = 128+signo。
        # 所以脚本要验三件事，缺一不可：
        #   a. 内核打出诊断行（说明走的是新路径，不是 panic）
        #   b. 提示符回来（说明死的是它自己、内核还在跑）
        #   c. `$?` 数字对（说明退出码语义与 Unix 一致）
        # 中文字节直接用 str.encode()，不写 b"..." 字面量 ——
        # 上次写成 b"<中文>" 直接 SyntaxError: bytes can only contain ASCII。
        for tag, cmd, needle, want in [
            ("pf", b"crash pf\n", "用户态异常 int=14(sig 11)", b"pf=139"),
            ("ud", b"crash ud\n", "用户态异常 int=6(sig 4)",   b"ud=132"),
        ]:
            m = len(out)
            send(cmd)
            ok_diag = wait_for(needle.encode("utf-8"), 12, m)
            ok_back = wait_for(b"@reyai:", 12, m)
            send(b"echo %s=$?\n" % tag.encode())
            ok_rc = wait_for(want, 8, m)
            seg = bytes(out)[m:]
            results.append(check("7.%s 内核打诊断行而不 panic（%s）"
                                 % (tag, needle), ok_diag,
                                 repr(seg[:90])))
            results.append(check("7.%s 进程自己死、shell 回来" % tag, ok_back))
            results.append(check("7.%s 退出码 %s（128+signo）"
                                 % (tag, want.decode()), ok_rc))

        # 最后再确认系统整体还活着：能正常跑一条命令并拿到输出
        m = len(out)
        send(b"echo after-crash ok\n")
        results.append(check("7.z 两次用户态跑飞之后系统正常（echo 有回显）",
                             wait_for(b"after-crash ok", 8, m)))

        # ---------------- 6：kill 真的能杀（$$ 自投 SIGTERM 给 shell） ----
        m = len(out)
        send(b"kill $$\n")
        ok_logout = wait_for(b"[logged out]", 12, m)
        results.append(check("6. kill $$ 用 SIGTERM 杀掉 shell，回到登录提示符",
                             ok_logout))

        print("\n==== 验收小结 ====")
        print("  %d/%d 通过" % (sum(1 for r in results if r), len(results)))
        return 0 if all(results) else 2
    finally:
        subprocess.run([vmtest.VMRUN, "-T", "ws", "stop", VMX, "hard"],
                       capture_output=True, text=True)
        time.sleep(1.5)
        tail = bytes(out)[-1200:]
        with open(os.path.join(VM_DIR, "sig_test_serial.txt"), "wb") as f:
            f.write(bytes(out))
        print("\n---- 串口尾部 ----")
        print(tail.decode("latin-1", "replace"))


if __name__ == "__main__":
    sys.exit(main())
