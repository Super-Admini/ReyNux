#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyaiOS 8.7 — 发行版构建脚本

与 build.py（纯内核构建）的分工：
    build.py       只管「内核」——boot/ + kernel/，产出 reynux.bin / initrd.tar / reynux.iso
    build_reyai.py 在内核之上叠「用户空间发行版」——user/ 下的运行库、init、
                   shell、工具、应用，打包成 initrd，再产出 reyaios-8.7.iso

产物：
    build/reyaios-8.7.iso     可引导 CD（BIOS El Torito + UEFI 双路径）
    build/reyaios-8.7.img     可引导磁盘（MBR + GPT 双路径，便于挂载/拷贝）
    build/initrd.tar          initrd 归档（内含 /bin /etc /var，**只有二进制与数据**）

交付物里不含任何源码：initrd 装的是编译后的 ELF，ISO 里只有引导器+内核+initrd。
"""
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
TOOLCHAIN = os.path.join(os.path.dirname(ROOT), "toolchain")
ZIG = os.path.join(TOOLCHAIN, "zig-x86_64-windows-0.14.1", "zig.exe")
BUILD = os.path.join(ROOT, "build")

# 复用 build.py 的内核构建逻辑（boot/kernel/elf2bin/增量判断），
# 而不是在这里复制一份 —— 两份构建规则一定会漂移，而漂移的后果是
# "用 build.py 编出来的内核和用 build_reyai.py 编出来的不是同一个东西"。
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, "tools"))   # banner.py 在这
import build as kb   # noqa: E402
import banner as _banner   # noqa: E402
import gen_cmds   # noqa: E402  # tools/ 在上面已入 sys.path

VERSION = "10"
EDITION = "plus"         # ReyaiOS 10plus —— 用户指定的版本名（显示 "ReyaiOS 10plus"）
PRODUCT = "ReyaiOS"
ISO_NAME = f"reyaios-{VERSION}{EDITION}.iso"
IMG_NAME = f"reyaios-{VERSION}{EDITION}.img"

# ------------------------------------------- headless 无人值守自检脚本
# 只在 --test-rc 构建里进镜像。每一行都是"这台机器真的能干什么"的直接证据：
# 身份/内核状态/文件工具/管道重定向/包管理器/外部程序，最后 exit 让会话真的
# 走到注销，从而把 init 的"登录→会话→注销→再登录"整条环路跑通一遍。
RC_SESSION = """\
# ReyaiOS headless 自检（由 /bin/sh 以脚本模式执行）
echo "=== ReyaiOS 自检开始 ==="
echo "--- 身份 ---"
whoami
id
pwd
echo "HOME=$HOME"
echo "SHELL=$SHELL"
echo "--- 内核 ---"
uname -a
free
uptime
date
ps
echo "--- 文件工具 ---"
ls /bin
cat /etc/reyai-release
head -2 /etc/passwd
grep user /etc/passwd
wc -l /etc/passwd
stat /etc/passwd
tree /etc
echo "--- 管道与重定向 ---"
echo hello-world | tr abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ
seq 1 5
seq 1 5 | sort
echo "重定向写入" > /tmp/t.txt
cat /tmp/t.txt
echo "--- 包管理器 ---"
pkg repo
pkg list
pkg install calc
which calc
calc "6*7"
echo "--- ReyNuxFS (/disk 磁盘文件系统) ---"
# 持久性探针：放在写入**之前**。首次启动这里还没有文件（ENOENT 是预期）；
# 第二次启动能 cat 出来，就证明 ReyNuxFS 真的落盘了。
cat /disk/hello.txt
echo hello-reynux3 > /disk/hello.txt
cat /disk/hello.txt
stat /disk/hello.txt
chmod 700 /disk/hello.txt
stat /disk/hello.txt
ln /disk/hello.txt /disk/hard.txt
stat /disk/hard.txt
ls /disk
echo "--- 退出码 ---"
/bin/true
echo "true -> $?"
/bin/false
echo "false -> $?"
echo "=== ReyaiOS 自检结束 ==="
exit
"""

# ---------------------------------------------------------------- 用户态编译
# 与内核的编译开关有两处关键差别：
#   1. 不给 -mcmodel=kernel —— 用户态代码按小代码模型（0x400000 起）链接；
#   2. 不用 -mgeneral-regs-only（它只对 AArch64 有语义），改为显式 -mno-sse
#      系列。原因和内核一致：内核目前不做 FPU/XMM 上下文切换，用户态一旦
#      用上 XMM，就和内核态互相踩寄存器。这是**设计取舍**，不是遗漏。
UCC_FLAGS = [
    "-target", "x86_64-freestanding-none",
    "-mno-red-zone", "-mno-sse", "-mno-sse2", "-mno-mmx", "-mno-3dnow",
    "-ffreestanding", "-fno-stack-protector", "-fno-pic", "-fno-builtin",
    "-O2", "-std=gnu11",
    "-Wall", "-Wextra",
    "-Wno-unused-parameter", "-Wno-unused-function",
]

# 诊断开关：REYNUX_TTY_TRACE=1 时把用户态终端读路径的每一步打出来
# （见 user/lib/tty.c 的 TTY_TRACE 块）。默认关闭，交付镜像里没有这段代码。
if os.environ.get("REYNUX_TTY_TRACE"):
    UCC_FLAGS.append("-DTTY_TRACE")

# 测试开关：REYNUX_TESTS=1 时把"只用于验收、不属于发行版"的程序也装进 initrd。
#
# 为什么需要一个开关而不是直接加进 PROGRAMS：这几个程序存在的唯一理由是
# **证明某条内核机制真的能用**（比如信号处理函数真的会被调用），它们不是
# 用户会用到的东西。放进交付镜像会让"发行版里都有什么"这句话变得不准确，
# 而这条准确性正是"交付物不含源码"那套纪律的同一个来源。
# 交付构建下（不带这个变量）它们一个字节都不进 initrd，verify.py 会据此断言。
TEST_PROGRAMS = {}
if os.environ.get("REYNUX_TESTS"):
    TEST_PROGRAMS["sigcatch"] = ("tests/user/sigcatch.c", "bin/sigcatch")
    TEST_PROGRAMS["crash"]    = ("tests/user/crash.c",    "bin/crash")

# 编译标志戳。
#
# 为什么需要：增量判断（kb.up_to_date）只比 mtime，**不看编译标志**。改一个
# -D 不会让任何目标文件"过期"，于是诊断构建留下的 .o 会被交付构建直接复用。
# 实测踩到：REYNUX_TTY_TRACE 关掉后重新出 ISO，串口里仍然带着 [T fill ...]
# 追踪输出 —— 屏幕上看着是"新构建"，二进制其实是旧的。
# 用一个戳文件把"标志集合"纳入依赖：变了就整体重编一轮（代价小，误判安全）。
_FLAGS_STAMP = os.path.join(BUILD, ".uccflags")
_FLAGS_UNCHANGED = True


def _sync_flags_stamp():
    global _FLAGS_UNCHANGED
    cur = " ".join(str(f) for f in UCC_FLAGS)
    old = ""
    if os.path.exists(_FLAGS_STAMP):
        with open(_FLAGS_STAMP, "r", encoding="utf-8") as f:
            old = f.read()
    if old == cur:
        return
    _FLAGS_UNCHANGED = False
    os.makedirs(BUILD, exist_ok=True)
    with open(_FLAGS_STAMP, "w", encoding="utf-8") as f:
        f.write(cur)
    print(f"[flags] 用户态编译标志已变化 → 全量重编用户空间（{cur}）",
          flush=True)


USER_LIB = [
    "user/lib/sys.c",
    "user/lib/str.c",
    "user/lib/fmt.c",
    "user/lib/heap.c",
    "user/lib/fs.c",
    "user/lib/tty.c",
    "user/lib/sha256.c",
    "user/lib/account.c",
    "user/lib/rpkg.c",
]
CRT0 = "user/lib/crt0.c"

# 独立程序：源码 → 安装到 initrd 里的路径
PROGRAMS = {
    "init":    ("user/init/init.c",       "bin/init"),
    "sh":      ("user/sh/sh.c",           "bin/sh"),
    "pkg":     ("user/pkg/pkg.c",         "bin/pkg"),
    "reyfm":   ("user/apps/reyfm.c",      "bin/reyfm"),
    # 批10：fm/fm10/notepad/term 四个 ANSI 终端 UI 应用按用户要求整体删除
    # （reyfm 是自绘 GUI 非 TUI，保留）。剩：init/sh/pkg/reyfm/shell10/cu。
    # 批10e：旧 8.8 风格 desktop.c 一并删除 —— gui 会话真入口是 /bin/shell10
    # （/etc/rc.session），旧桌面只剩"文本壳里敲 desktop"这一条死路。
    "shell10": ("user/apps/shell10.c",     "bin/shell10"),
    "install": ("user/install/install.c",  "bin/install"),
    "cu":      ("user/coreutils/cu.c",    "bin/.cu"),
}

# 多调用（multi-call）工具：同一个二进制，按 argv[0] 分派。
# 这就是 busybox 的做法 —— 27 份几乎相同的 main() 没有任何价值，反而让
# "每个工具都是独立程序"变成 27 份要各自维护的解析代码。内存里多存 26 份
# 同样的 ELF 是唯一代价，而 ramfs 是内存文件系统，这个代价可以接受。
# 有意**不提供**的几个"标准"工具，以及为什么：
#   chmod / ln
#     —— ramfs 节点不存权限位与链接计数。写出来只能靠假装成功（打印一行
#        "ok" 然后什么都不做）来糊过去。一个会撒谎的工具比没有这个工具更糟：
#        用户会以为设置生效了。
#     这两条路要打通，得给 ramfs 节点加 mode/owner、实现 link/unlink 语义 ——
#     那是下一版的事，不是靠用户态补得出来的。
#
#   kill —— **曾经**也在这个名单里，理由是"内核没有信号机制"。8.2 之后
#     内核有了（kernel/signal.c：pending 位图 + 默认动作 + 用户处理函数 +
#     sigreturn 跳板 + 前台进程组），前提变了，所以它被移出名单。
#     这段注释留着是因为它记的是**判断依据**：一个工具能不能做，取决于
#     它底下那层有没有真东西，而不取决于它看起来多标准。
COREUTILS = [
    "ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir", "touch",
    "head", "tail", "wc", "grep", "echo", "pwd", "uname", "whoami",
    "id", "date", "sleep", "clear", "df", "free", "ps",
    "tree", "stat", "tee", "more", "seq", "true", "false", "env",
    "hostname", "uptime", "hexdump", "which", "basename", "dirname",
    "yes", "tr", "sort", "uniq", "cut",
    # kill 原先列在"有意不提供"里（见下方注释块）——内核现在有信号机制了，
    # 它才从一个"只能假装成功"的工具变成一个真工具。
    "kill",
    # 批3：cmds 自证命令（列出全部 1020 条生成命令 + 手写工具）。
    # cu.c TOOLS 表加了条目还不够——不装进 /bin 的话 sh 直接 not found。
    "cmds",
    # 批4：网络默认启用 —— netinfo 看接口与计数，ping 发真 ICMP echo。
    "netinfo", "ping",
    # 批5：内存记账总览（slab/kmap/每进程 RSS）。
    "meminfo",
    # 批11：内核/用户态隔离自检（坏指针 syscall 全部 EFAULT）。
    "sectest",
]
_seen = set()
COREUTILS = [x for x in COREUTILS if not (x in _seen or _seen.add(x))]

# 可安装的软件包（.rpkg）。这些是"专门为 ReyaiOS 写的软件"：
# freestanding C + ReyaiOS 运行库，编成 ReyaiOS 的 ELF，由 pkg 装到 /bin。
# 字段：源码, 版本, 一句话简介, 详细说明, 依赖（逗号分隔，可空）
PACKAGES = {
    "base64": ("user/pkgsrc/base64.c", "1.0",
               "Base64 encoder/decoder",
               "Encodes binary data safely into text, or decodes it back.",
               ""),
    "calc": ("user/pkgsrc/calc.c", "1.0",
             "Integer expression calculator",
             "Supports + - * / % ^ and parentheses; variables can be assigned. "
             "Integers only; division truncates.",
             ""),
    "hangman": ("user/pkgsrc/hangman.c", "1.0",
                "Word guessing game",
                "Command-line word guessing game with 6 misses allowed. "
                "The word list is built in; no external data files.",
                ""),
    # reyfm 既编进 /bin（开箱就能跑），也打成 .rpkg 放进仓库 —— 后者让
    # "找到 /var/cache/rpkg，选中按 I 安装"这条路径有一个真实对象可装，
    # 而不是只能拿别人当例子。两处是同一份源码编出来的同一个程序。
    # 元数据用英文：它由 pkg 打印到屏幕上，而 VGA 文本模式是 CP437 字库，
    # 中文在屏幕上只会得到 '?'（见 kernel/console.c 的说明）。
    "reyfm":   ("user/apps/reyfm.c", "1.0",
                "Graphical file manager",
                "Full-screen file manager with a self-drawn GUI: dual panes "
                "(directory tree + file list), detail/icon/brief views, "
                "clickable menus, a simulated pointer, and built-in .rpkg "
                "installation (press I on a package).",
                ""),
}


def rel(p):
    """NASM/zig 在非 ASCII 工程路径下的老问题：统一用相对路径（见 build.py）。"""
    try:
        rp = os.path.relpath(p, ROOT)
    except ValueError:
        return p
    return p if rp.startswith("..") else rp


def run(cmd, cwd=None, quiet=False):
    if not quiet:
        print("  $", " ".join(str(c) for c in cmd), flush=True)
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True,
                       text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        print("STDOUT:", r.stdout)
        print("STDERR:", r.stderr)
        raise SystemExit(f"命令失败: {cmd[0]}")
    if r.stderr.strip():
        # 警告不能吞掉：用户态这里我们把 warning 当 error 看，见 build_objs()
        print(r.stderr, flush=True)
    return r


def ucc(src, out, extra_deps=()):
    """编译单个用户态源文件（对象文件）。

    增量：产物比源码和 user/lib、include 下任何文件都新就跳过。
    头文件必须算进依赖（rey.h 改一个原型，所有 .c 都得重编，
    只看 .c 的 mtime 会拿到一堆互相不匹配的旧对象，链接期报错莫名其妙）。
    extra_deps：额外依赖文件（如 cu.c include 的 tools_gen.c——它不在
    user/lib、include 下，漏掉它会出现"生成器改了、cu 还在跑旧代码"的
    隐形坑，批3 冒烟实测中招）。
    """
    if kb.up_to_date(out, src, ["user/lib", "include", *extra_deps]) and _FLAGS_UNCHANGED:
        return
    os.makedirs(os.path.dirname(out), exist_ok=True)
    run([ZIG, "cc"] + UCC_FLAGS + ["-I", "user/lib", "-I", "include",
                                   "-c", rel(src), "-o", rel(out)], cwd=ROOT, quiet=True)


def ulink(objs, out):
    # -Wl,-s = 链接时去掉符号表。用户态程序在目标系统上没有任何符号用途：
    # 内核的 ELF loader 只读 program header（PT_LOAD + e_entry），不做
    # 重定位、不解析符号。不去掉的话每个程序里有近 2/3 是 .symtab/.strtab，
    # 而 coreutils 是"一个二进制装成 42 个名字"，这份开销要乘以 42。
    if not os.environ.get("REYNUX_FORCE") and os.path.exists(out):
        newest = kb._newest(list(objs) + [os.path.join(ROOT, "linker_user.ld")])
        if os.path.getmtime(out) > newest:
            return
    run([ZIG, "cc", "-target", "x86_64-freestanding-none",
         "-nostdlib", "-static", "-no-pie",
         "-Wl,-T," + rel(os.path.join(ROOT, "linker_user.ld")),
         "-Wl,-e,_start", "-Wl,-s"]
        + [rel(o) for o in objs] + ["-o", rel(out)], cwd=ROOT, quiet=True)


def build_lib():
    """编译运行库，返回 (库对象列表, crt0 对象)。所有程序都链它。"""
    libo = []
    for s in USER_LIB:
        o = os.path.join(BUILD, "u", s.replace("/", "_").replace(".c", ".o"))
        ucc(s, o)
        libo.append(o)
    crt = os.path.join(BUILD, "u", "crt0.o")
    ucc(CRT0, crt)
    return libo, crt


def build_packages(libo, crt):
    """编译 pkgsrc/ 下的每个软件，打成 .rpkg（ustar 归档）。

    返回 {initrd 内路径: 本地 .rpkg 文件}。
    """
    print("=== 软件包 ===")
    out = {}
    for name, (src, ver, summary, desc, depends) in PACKAGES.items():
        o = os.path.join(BUILD, "u", f"pkg_{name}.o")
        ucc(src, o)
        elf = os.path.join(BUILD, "u", f"pkgbin_{name}.elf")
        ulink([o, crt] + libo, elf)

        # 元数据：key: value 纯文本行。刻意保持"人能直接读"的形式 ——
        # pkg info 会把这几行原样打出来，用户不需要任何工具就能看懂。
        meta = (f"name: {name}\n"
                f"version: {ver}\n"
                f"summary: {summary}\n"
                f"description: {desc}\n"
                f"depends: {depends}\n"
                f"author: ReyaiOS Project\n"
                f"arch: x86_64\n")

        import tarfile, io
        rpkg = os.path.join(BUILD, "u", f"{name}-{ver}.rpkg")
        with tarfile.open(rpkg, "w", format=tarfile.USTAR_FORMAT) as tf:
            # 1) 元数据
            mb = meta.encode("utf-8")
            ti = tarfile.TarInfo("reyai-pkg")
            ti.size = len(mb); ti.mode = 0o644; ti.mtime = 0
            tf.addfile(ti, io.BytesIO(mb))
            # 2) 载荷：files/<路径>，安装时映射到 /<路径>
            ti = tf.gettarinfo(elf, arcname=f"files/bin/{name}")
            ti.mtime = 0; ti.uid = ti.gid = 0
            ti.uname = ti.gname = ""
            ti.mode = 0o755
            with open(elf, "rb") as f:
                tf.addfile(ti, f)
        out[f"var/cache/rpkg/{name}.rpkg"] = rpkg
        print(f"  [pkg] {name}-{ver}.rpkg  (bin/{name}, "
              f"{os.path.getsize(rpkg)} 字节)")
    return out


def build_user():
    """编译运行库 + 全部程序，返回 {initrd 内路径: 本地文件路径}。"""
    print("=== 用户空间 ===")
    libo, crt = build_lib()

    # 批3「终端 1000+ 命令」：生成命令矩阵（cu.c include 的 tools_gen.c）
    # 和 /bin/.cmdlist 名单（sh 回退分发用）。内容没变就不重写 tools_gen.c，
    # 保持 mtime 稳定，让增量构建能跳过 cu.c 重编。
    gsrc, gnames = gen_cmds.build_gen()
    gen_c = os.path.join(ROOT, "user", "coreutils", "tools_gen.c")
    gold = None
    if os.path.exists(gen_c):
        with open(gen_c, "r", encoding="utf-8") as f:
            gold = f.read()
    if gold != gsrc:
        with open(gen_c, "w", encoding="utf-8", newline="\n") as f:
            f.write(gsrc)
        print(f"[gen] tools_gen.c 重新生成（{len(gnames)} 条命令）")
    else:
        print(f"[gen] tools_gen.c 未变化（{len(gnames)} 条命令）")
    os.makedirs(BUILD, exist_ok=True)
    cmdlist = os.path.join(BUILD, "cmdlist.txt")
    with open(cmdlist, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(gnames) + "\n")

    # 字体/数据文件之外的"文字资源"由 make_text_tree() 生成
    out = {}
    out["bin/.cmdlist"] = cmdlist
    for name, (src, dest) in {**PROGRAMS, **TEST_PROGRAMS}.items():
        # cu.c include tools_gen.c：生成代码一变必须重编（见 ucc 的 extra_deps）
        extra = [gen_c] if src.replace("\\", "/").endswith("coreutils/cu.c") else ()
        o = os.path.join(BUILD, "u", f"prog_{name}.o")
        ucc(src, o, extra_deps=extra)
        elf = os.path.join(BUILD, "u", f"{name}.elf")
        ulink([o, crt] + libo, elf)
        out[dest] = elf
        print(f"  [prog] {dest:16s} <- {src}")

    # coreutils：一份二进制，安装成 N 个名字
    cu_elf = out["bin/.cu"]
    for t in COREUTILS:
        out[f"bin/{t}"] = cu_elf
    print(f"  [prog] bin/<{len(COREUTILS)} 个工具> <- user/coreutils/cu.c（多调用）")

    # 软件仓库（.rpkg 放进 /var/cache/rpkg）
    out.update(build_packages(libo, crt))
    return out


# ---------------------------------------------------------------- /etc 内容
def make_text_tree(test_rc=False, gui=True):
    """生成 /etc、/home、/var 下的文本资源。返回 {路径: 本地文件}。

    test_rc=True 时额外放进 /etc/rc + /etc/rc.session：开机由 init 走一遍
    **真实认证**再执行会话脚本。为什么要这个而不是直接往串口敲命令：
      1) 串口管道在客户端连上之前的数据会丢，开机阶段的输出尤其容易缺行，
         而排查"进程为什么不见了"恰恰全靠那几行；改成串口写文件就是全保真。
      2) 写文件 = 单向，headless 下没法注入按键，所以必须让镜像自己动起来。
    交付镜像**不要**开这个开关（等于内置了 root 明文口令的自动登录）。

    gui=True（本版默认）时写一条 /etc/rc：开机自动以 gui 用户进入 /bin/shell10，
    桌面退出后回落到登录界面。它靠的是同一套 rc 机制 —— 一次**真实认证**，
    只是这个账号的 shell 就是桌面程序。想回到纯命令行镜像用 --no-gui。
    """
    import hashlib

    d = os.path.join(BUILD, "etc")
    os.makedirs(d, exist_ok=True)

    def w(relname, text):
        p = os.path.join(d, relname.replace("/", "_"))
        with open(p, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        return p

    files = {}

    # ---- 账号 -------------------------------------------------------------
    # uid 0 = root（唯一能登录的管理员），uid 1000 = 普通用户，
    # uid 1001 = gui（桌面会话用；口令是公开的 gui，它没有任何特权）。
    # 口令用 sha256("<salt>:<password>")，盐明文存 shadow，理由见 lib/account.c。
    def sh_line(name, salt, password):
        h = hashlib.sha256(f"{salt}:{password}".encode("utf-8")).hexdigest()
        return f"{name}:{salt}:{h}\n"

    files["etc/passwd"] = w("passwd",
        "root:0:0:ReyaiOS Administrator:/root:/bin/sh\n"
        "user:1000:1000:ReyaiOS User:/home/user:/bin/sh\n"
        # gui 账号的 shell 直接就是桌面程序：登录（或 rc 自动登录）之后
        # init 会 exec 这个 shell，于是"会话"本身就是桌面。
        # 桌面退出 → 会话结束 → init 回到登录提示，与其它 shell 完全同构。
        "gui:1001:1001:ReyaiOS Desktop:/home/gui:/bin/shell10\n")
    files["etc/shadow"] = w("shadow",
        sh_line("root", "reyai87", "reyai") +
        sh_line("user", "user87", "user") +
        # 口令就是用户名：这是一个**图形会话账号**，不是权限边界。
        # 真正需要权限的动作（写整盘等）在内核里按 uid 判，uid 1001 一律拒绝。
        sh_line("gui", "gui87", "gui"))
    files["etc/group"] = w("group", "root:x:0:\nuser:x:1000:\ngui:x:1001:\n")

    files["etc/hostname"] = w("hostname", "reyai\n")
    files["etc/reyai-release"] = w("reyai-release",
        f"{PRODUCT} {VERSION}{EDITION} (ReyNux kernel)\n"
        "Built from source; no source code shipped in this distribution.\n")

    # ---- /etc/issue：登录前显示的启动横幅 --------------------------------
    # 全部 ASCII，且以 ReyaiOS <版本> 为视觉主体（版本号取自 VERSION，避免
    # 改了版本号这里却留着旧字）。两条硬要求的原因：
    #   * 用户反馈"没有标识这个是 ReyaiOS 8.1" —— 原 issue 里 ReyaiOS
    #     只是一行普通文字，主体的 ASCII-art 是"REYAI"（字母间距大、认不出来），
    #     加上下面一行中文被 VGA 打成乱码，屏幕上有效信息≈0。
    #   * VGA 文本模式是 CP437，非 ASCII 会变噪声（详见 kernel/console.c
    #     的 utf8_to_cp437 说明）。文案从源头用 ASCII 比事后转码可靠。
    # 单一数据源：tools/banner.py，与 init 的内建兜底共用，避免两份漂移。
    files["etc/issue"] = w("issue", _banner.banner_text(version=f"{VERSION}{EDITION}",
                                                        core="3.0"))

    files["etc/motd"] = w("motd",
        f"Welcome to {PRODUCT} {VERSION}{EDITION}.\n"
        "  Type 'help'        to list shell built-in commands\n"
        "  Type 'ls /bin'     to list available tools\n"
        "  Type 'pkg list'    to list installed software\n"
        "  Type 'pkg install calc'   to install a package\n"
        "  Type 'reyfm'       for the graphical file manager\n"
        "                     (go to /var/cache/rpkg and press I to install)\n"
        "  Type 'exit'        to log out\n")

    files["etc/profile"] = w("profile",
        "# ReyaiOS login profile (read by /bin/sh)\n"
        "export PATH=/bin:/usr/bin\n"
        "export PAGER=/bin/more\n"
        "alias ll='ls -l'\n"
        "alias la='ls -la'\n"
        "alias ..='cd ..'\n"
        "echo 'Login OK. Type help for usage.'\n")

    files["etc/environment"] = w("environment",
        "PATH=/bin:/usr/bin\n"
        "TERM=reyai\n"
        f"OS={PRODUCT}\n"
        f"OS_VERSION={VERSION}{EDITION}\n")

    files["etc/fstab"] = w("fstab",
        "# ReyaiOS currently has a single in-memory filesystem (ramfs), mounted by\n"
        "# the kernel at boot. This table is documentation for the reader, not mount\n"
        "# configuration -- it is kept because every Unix-like system should have one,\n"
        "# and a missing /etc/fstab confuses a lot of scripts.\n"
        "none  /      ramfs  rw  0 0\n"
        "none  /dev   ramfs  rw  0 0\n")

    # ---- 家目录 -----------------------------------------------------------
    # 路径必须和 /etc/passwd 里写的 home 字段**逐字一致**：
    # init 和 shell 都拿 passwd 的 home 当 cd 目标，对不上就是"登录进去
    # 直接卡在一个不存在的目录"。所以这里是 /root 与 /home/user。
    files["root/README"] = w("root_README",
        f"This is the root home directory of {PRODUCT} {VERSION}{EDITION}.\n"
        "Try:\n"
        "  echo hello > hi.txt  write something\n"
        "  cat hi.txt           read it back\n"
        "  pkg repo             see what is available to install\n"
        "  pkg install calc     install a calculator\n"
        "  reyfm                open the graphical file manager\n")
    files["root/.profile"] = w("root_profile",
        "export HOME=/root\nexport USER=root\n")
    files["home/user/README"] = w("home_user_README",
        "This is the normal user's home directory.\n")
    files["home/user/.profile"] = w("home_user_profile",
        "export HOME=/home/user\nexport USER=user\n")
    # gui 的家目录。路径必须与 passwd 里 gui 的 home 字段逐字一致，理由同上。
    files["home/gui/README"] = w("home_gui_README",
        f"This is the desktop session's home directory ({PRODUCT} {VERSION}{EDITION}).\n"
        "The graphical session runs as this account; it has no privileges\n"
        "(uid 1001 is refused by every kernel operation that needs root).\n")
    files["home/gui/.profile"] = w("home_gui_profile",
        "export HOME=/home/gui\nexport USER=gui\n")

    # ---- /var -------------------------------------------------------------
    files["var/lib/reyapkg/world"] = w("world",
        "# Installed package list, one name per line (maintained by pkg)\n")
    files["var/log/boot.log"] = w("bootlog", "")

    # ---- 开机直进桌面 ------------------------------------------------------
    # 与 test_rc 走的是同一条机制（init 解析 /etc/rc → 对 gui 做一次**真实**
    # 认证 → exec 该用户的 shell），区别只在于 gui 的 shell 就是 /bin/shell10。
    # 所以这里不是"绕过登录的后门"，而是"gui 这个账号的会话恰好是桌面"。
    # 桌面退出后 init 照常回到登录提示，可以用 root/user 登录。
    if gui:
        files["etc/rc"] = w("rc", "gui gui /etc/rc.session\n")
        files["etc/rc.session"] = w("rc.session",
            f"# {PRODUCT} {VERSION} -- auto start of the graphical session.\n"
            "# Launched by init's /etc/rc mechanism after a real login of the\n"
            "# 'gui' account. Quitting the desktop returns to the login prompt.\n"
            "/bin/shell10\n")

    # ---- 无人值守自检（仅测试镜像）----------------------------------------
    # 放在 gui 之后：--test-rc 的镜像要能纯命令行自检，不能被桌面占住屏幕。
    if test_rc:
        files["etc/rc"] = w("rc", "root reyai /etc/rc.session\n")
        files["etc/rc.session"] = w("rc.session", RC_SESSION)

    # ---- /usr/share -------------------------------------------------------
    files["usr/share/doc/reyaios/README"] = w("doc_readme",
        f"{PRODUCT} {VERSION}{EDITION}\n"
        "====================\n\n"
        "Kernel    : ReyNux (x86_64, BIOS+UEFI dual boot, EEVDF scheduling,\n"
        "            COW fork, capability-based IPC)\n"
        "Filesystem: ramfs (in memory), rebuilt on every boot; see /etc/fstab.\n"
        "Userland  : freestanding runtime of our own (no libc dependency)\n"
        "            + init + sh + the tool set.\n\n"
        "Login: root / reyai      user / user\n\n"
        "Common commands:\n"
        "  ls cd pwd cat cp mv rm mkdir touch tree stat\n"
        "  head tail wc grep more tee seq hexdump\n"
        "  ps free df uptime uname whoami id date clear\n"
        "  pkg install|remove|list|info|verify|search\n"
        "  reyfm graphical file explorer (self-drawn bitmap+line GUI, two panes,\n"
        "        three view modes, simulated pointer; select a .rpkg under\n"
        "        /var/cache/rpkg and press I to install)\n")
    return files


# ------------------------------------------------------------ 预装（持久化）
def make_preinstall(files, names):
    """把指定软件"预装"进镜像。

    这是**唯一真正持久**的安装方式：安装动作发生在制作镜像的时候，
    所以每次开机它就已经在那儿了。运行时用 `pkg install` 装的东西在
    ramfs 里，重启即消失（见 user/pkg/pkg.c 顶部的说明）。

    做法就是 pkg 安装时做的三件事，只不过在构建期静态完成：
      1. 载荷文件直接放进 /        （bin/<名字>）
      2. /var/lib/reyapkg/db/<名字> 写入元数据 + 文件清单
      3. 名字追加到 /var/lib/reyapkg/world
    """
    if not names:
        return files
    dbdir = os.path.join(BUILD, "pkgdb")
    os.makedirs(dbdir, exist_ok=True)
    world = []

    for name in names:
        if name not in PACKAGES:
            raise SystemExit(
                f"--preinstall: 未知软件包 '{name}'；可用：{', '.join(PACKAGES)}")
        src, ver, summary, desc, depends = PACKAGES[name]
        rpkg = os.path.join(BUILD, "u", f"{name}-{ver}.rpkg")
        if not os.path.exists(rpkg):
            raise SystemExit(f"--preinstall: 找不到 {rpkg}（先编译软件包）")

        # 从 .rpkg 里把载荷抽出来直接落盘到 /bin/<name>
        import tarfile
        binout = os.path.join(BUILD, "pkgdb", f"{name}.bin")
        with tarfile.open(rpkg, "r") as tf:
            member = tf.getmember(f"files/bin/{name}")
            with tf.extractfile(member) as f, open(binout, "wb") as g:
                g.write(f.read())
        files[f"bin/{name}"] = binout

        meta = (f"name: {name}\nversion: {ver}\nsummary: {summary}\n"
                f"description: {desc}\ndepends: {depends}\n"
                f"author: ReyaiOS Project\narch: x86_64\n")
        db = meta + "----\n" + f"/bin/{name}\n"
        dbp = os.path.join(dbdir, f"{name}.db")
        with open(dbp, "w", encoding="utf-8", newline="\n") as f:
            f.write(db)
        files[f"var/lib/reyapkg/db/{name}"] = dbp
        world.append(name)
        print(f"  [preinstall] {name} {ver} -> /bin/{name}")

    # world 文件重写（make_text_tree 生成的是一份只有注释头的空清单）
    wp = os.path.join(BUILD, "etc", "world")
    with open(wp, "w", encoding="utf-8", newline="\n") as f:
        f.write("# 已安装软件清单，每行一个包名（由 pkg 维护）\n")
        for w in world:
            f.write(w + "\n")
    files["var/lib/reyapkg/world"] = wp
    return files


# ---------------------------------------------------------------- initrd
def make_initrd(files, out):
    """把 {initrd 内路径: 本地文件} 打成一个 POSIX ustar 归档。

    内核的 ramfs_unpack_initrd() 只读 name/size/typeflag 三个字段，
    但这里坚持用标准库写 —— 之前手写 tar 头的校验和算错，产物连 Python
    自己的 tarfile 都读不了；内核不校验因而一直没暴露，这种"只有我能读"
    的私有格式没有存在价值。
    """
    import tarfile
    # 先确保所有父目录都在归档里有显式条目（内核会隐式建，但显式更明确，
    # 也让 tar -t 的输出能反映真实目录结构）
    dirs = set()
    for name in files:
        parts = name.split("/")[:-1]
        for i in range(1, len(parts) + 1):
            dirs.add("/".join(parts[:i]))
    # 没有任何文件落进去、但必须存在的目录。缺席的话症状很隐蔽：
    # PATH 里有 /usr/bin，`ls /usr/bin` 却报"不存在"。
    dirs |= {"usr/bin", "usr/lib", "usr/share", "var/cache/rpkg",
             "var/lib/reyapkg/db", "var/log", "tmp", "dev", "proc",
             "home", "home/gui", "home/user", "root"}
    with tarfile.open(out, "w", format=tarfile.USTAR_FORMAT) as tf:
        for dd in sorted(dirs):
            ti = tarfile.TarInfo(dd)
            ti.type = tarfile.DIRTYPE
            ti.mode = 0o755
            ti.mtime = 0
            tf.addfile(ti)
        for name in sorted(files):
            ti = tf.gettarinfo(files[name], arcname=name)
            ti.mtime = 0
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = ""
            ti.mode = 0o755
            with open(files[name], "rb") as f:
                tf.addfile(ti, f)
    return out


# ---------------------------------------------------------------- main
def main():
    import argparse
    ap = argparse.ArgumentParser(description=f"{PRODUCT} {VERSION} build")
    ap.add_argument("--no-iso", action="store_true")
    ap.add_argument("--preinstall", default="",
                    help="逗号分隔的软件包名，开机即为已安装状态"
                         "（这是唯一真正持久的安装方式）。"
                         f"可用：{', '.join(PACKAGES)}")
    ap.add_argument("--test-rc", action="store_true",
                    help="放进 /etc/rc + /etc/rc.session：开机即以 root 走一遍"
                         "真实认证并执行自检脚本（headless 全保真验证用）。"
                         "交付镜像不要开 —— 等于内置了明文口令的自动登录。")
    ap.add_argument("--no-gui", action="store_true",
                    help="不写开机直进桌面的 /etc/rc：镜像变成纯命令行系统"
                         "（用于排查桌面本身的问题，或做 headless 自检）。")
    ap.add_argument("--cdefine", action="append", default=[],
                    metavar="NAME",
                    help="追加内核编译宏 -DNAME（可重复）。诊断专用，例如 "
                         "--cdefine REYNUX_VGA_DUMP —— 编进去之后内核会在"
                         "空闲约 6 秒时把 VGA 文本屏 dump 到串口。"
                         "**交付构建不要带任何 --cdefine**：它改变二进制。")
    args = ap.parse_args()

    kb.add_cdefines([f"-D{x}" for x in args.cdefine])
    if args.cdefine:
        print(f"[cdefine] {' '.join(args.cdefine)}（诊断构建，非交付）")

    os.makedirs(BUILD, exist_ok=True)
    _sync_flags_stamp()          # 标志变了要让 ucc() 全量重编，见上面说明
    print(f"=== {PRODUCT} {VERSION} 构建 ===")

    # 0) 由 layout.py 生成 include/reynux/disk_layout.h
    # 必须在编译任何 C 之前做：安装器与内核都 include 这个头。
    # 放在这里而不是"手工记得跑一下"，是因为忘了跑的后果是编译出
    # 一份布局与 mkimage.py 不一致的安装器 —— 那种盘装出来是坏的，
    # 而且从错误信息里看不出原因。
    import subprocess as _sp
    _sp.run([sys.executable, os.path.join(ROOT, "tools", "gen_disk_layout.py")],
            check=True)

    # 1) 内核（复用 build.py 的既有逻辑，避免两份构建规则漂移）
    print("=== 内核 ===")
    kb.build_boot()
    print("  [boot] mbr/stage2/stage2_iso/uefi/ap_trampoline")
    kern_bin = kb.build_kernel()
    print(f"  [kern] {kern_bin} ({os.path.getsize(kern_bin)} 字节)")

    # 2) 用户空间
    files = build_user()

    # 3) /etc 等文本资源
    files.update(make_text_tree(test_rc=args.test_rc, gui=not args.no_gui))

    # 3b) 预装（可选；唯一持久的安装路径）
    pre = [x.strip() for x in args.preinstall.split(",") if x.strip()]
    make_preinstall(files, pre)

    # 3c) 壁纸素材（10.0S shell10 用）
    wp = os.path.join(ROOT, "art", "wallpaper.bmp")
    if os.path.exists(wp):
        files["art/wallpaper.bmp"] = wp
    # 批7：26H1 粉蓝渐变壁纸（tools/mkwallpaper26.py 生成）
    wp26 = os.path.join(ROOT, "art", "wallpaper26.bmp")
    if os.path.exists(wp26):
        files["art/wallpaper26.bmp"] = wp26
    # 批10：开机 splash（tools/mksplash.py 生成；内核 splash.c 从 initrd
    # 里找 art/splash.bmp 画到帧缓冲 —— 缺失时诚实回落文字控制台）
    sp = os.path.join(ROOT, "art", "splash.bmp")
    if os.path.exists(sp):
        files["art/splash.bmp"] = sp

    # 4) initrd
    initrd = os.path.join(BUILD, "initrd.tar")
    make_initrd(files, initrd)
    print(f"[initrd] {initrd} ({os.path.getsize(initrd)} 字节, {len(files)} 个条目)")

    # 5) 磁盘镜像
    from mkimage import build_disk
    disk = os.path.join(BUILD, IMG_NAME)
    build_disk(
        mbr=open(os.path.join(BUILD, "mbr.bin"), "rb").read(),
        stage2=open(os.path.join(BUILD, "stage2.bin"), "rb").read(),
        uefi=open(os.path.join(BUILD, "uefi.efi"), "rb").read(),
        kernel=open(kern_bin, "rb").read(),
        initrd=open(initrd, "rb").read(),
        out=disk,
    )
    print(f"[img] {disk} ({os.path.getsize(disk)} 字节)")

    # 6) ISO
    if not args.no_iso:
        import mkiso
        mkiso.ISO_LABEL = "REYAIOS"
        mkiso.PRODUCT_NAME = PRODUCT
        mkiso.PRODUCT_VERSION = f"{VERSION}{EDITION}"
        iso = os.path.join(BUILD, ISO_NAME)
        mkiso.build_from_build_dir(out=iso, kernel=kern_bin, initrd=initrd)
        print(f"[iso] {iso} ({os.path.getsize(iso)} 字节)")

    print(f"\n[done] {PRODUCT} {VERSION}")


if __name__ == "__main__":
    main()
