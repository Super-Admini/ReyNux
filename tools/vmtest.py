#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ReyNux Kernel — VMware 测试封装

把 build/reynux.img（raw 磁盘）包装成 VMware flat vmdk + vmx，并用 vmrun 启动，
串口输出重定向到 serial.log，运行后采集。
"""
import os, sys, subprocess, time, struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
VMRUN = r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"
# VM 工作目录必须是**纯 ASCII 路径**：vmx/vmdk 描述文件按字节读写，
# 而工程路径可能含中文（本机就是 <含中文的项目路径>）。可设 REYNUX_VMDIR 覆盖。
VM_DIR = os.environ.get("REYNUX_VMDIR") or r"D:\reynuxvm"

def make_vmdk(img_path, vmdk_path):
    """把 raw img 包成 monolithicFlat vmdk。"""
    size = os.path.getsize(img_path)
    # 复制为 flat extent（同名 -flat）
    base = os.path.splitext(vmdk_path)[0]
    flat_path = base + "-flat.vmdk"
    if os.path.abspath(img_path) != os.path.abspath(flat_path):
        import shutil
        shutil.copyfile(img_path, flat_path)
    cylinders = size // (63 * 16 * 512)  # 粗略几何
    if cylinders < 1: cylinders = 1
    desc = (
        "# Disk DescriptorFile\n"
        "version=1\n"
        "encoding=\"UTF-8\"\n"
        "CID=fffffffe\n"
        "parentCID=ffffffff\n"
        "isNativeSnapshot=\"no\"\n"
        "createType=\"monolithicFlat\"\n"
        "\n"
        f"# Extent description\n"
        f"RW {size//512} FLAT \"{os.path.basename(flat_path)}\" 0\n"
        "\n"
        "# The Disk Data Base\n"
        "#DDB\n"
        "\n"
        f'ddb.adapterType = "ide"\n'
        f'ddb.geometry.cylinders = "{cylinders}"\n'
        f'ddb.geometry.heads = "16"\n'
        f'ddb.geometry.sectors = "63"\n'
        f'ddb.virtualHWVersion = "16"\n'
    )
    with open(vmdk_path, "w", encoding="latin-1", newline="\n") as f:
        f.write(desc)
    return vmdk_path

def make_vmx(vmdk_path, vmx_path, firmware="bios", mem=512, cpus=1,
             serial_pipe=None, iso_path=None, boot="disk", net=None):
    """生成 vmx。

    boot 决定设备接线，三个取值对应三种真实场景：
      "disk"  —— 只挂 ide0:0 磁盘（默认；测硬盘独立启动）
      "cdrom" —— 只挂 ide1:0 光驱（测 ISO 启动；**必须摘掉硬盘**，否则两个
                 设备都含 REYNUX payload，引导器取先枚举到的那个，结果不可信）
      "inst"  —— 光驱 + 硬盘**同时**挂上，并从光驱启动。这是安装场景：
                 安装器需要一个源（光驱里的 ISO）和一个目标（空硬盘）。
                 之前没有这个模式，所以"装到硬盘"这件事根本无法被真机验证。

    net 决定网卡型号，None = 不挂网卡（默认）：
      "e1000"  —— Intel 8254x（kernel/net/e1000.c 的驱动目标）
      "vlance" —— AMD PCnet 的 VMware 虚拟版；RTL8139 的 8139cp 兼容型号
                 在 Workstation 里叫 "vlance"，走 kernel/net/rtl8139.c
    """
    name = os.path.splitext(os.path.basename(vmx_path))[0]
    serial_log = os.path.join(VM_DIR, "serial.log")
    if serial_pipe:
        # 命名管道后端：既能读 guest 输出，也能**往 guest 写**
        # （配合内核的 console_poll_serial，就等于给 headless VM 接了个键盘）。
        #
        # 角色：管道由 **VMware 当服务端**创建，tools/vmserial.py 作为客户端连。
        #   反过来（我们建服务端、VMware 当客户端）vmware.log 会报
        #     [msg.serial.pipe.win32.connect.protocol] serial0: The server
        #     process that created the "\\.\pipe\reynuxserial" named pipe did not
        #     set it up as expected by this program.
        #   然后直接 disconnect —— VMware 对服务端管道的属性有额外要求。
        #
        # startConnected + autoend=FALSE 是**往 guest 写**的关键：
        #   autoend=TRUE（默认）时 VMware 会在对端一断开就拆掉这条连接，
        #   客户端 WriteFile 直接拿到 ERROR_NO_DATA(232)「pipe is being closed」，
        #   表现为"能读到 guest 输出，但一个字节也送不进去"。
        serial_lines = [
            'serial0.present = "TRUE"',
            'serial0.fileType = "pipe"',
            f'serial0.fileName = "\\\\.\\pipe\\{serial_pipe}"',
            'serial0.pipe.endPoint = "server"',
            'serial0.pipe.autoend = "FALSE"',
            'serial0.startConnected = "TRUE"',
            'serial0.tryNoRxLoss = "FALSE"',
            'serial0.yieldOnMsr = "TRUE"',
        ]
    else:
        serial_lines = [
            'serial0.present = "TRUE"',
            'serial0.fileType = "file"',
            f'serial0.fileName = "{serial_log}"',
            'serial0.tryRxNoCD = "TRUE"',
            'serial0.yieldOnMsr = "TRUE"',
        ]
    lines = [
        '.encoding = "windows-1252"',
        f'config.version = "8"',
        f'virtualHW.version = "16"',
        # guestOS 决定 VMware 给虚拟机配哪套固件：
        #   "other"    → 32 位 EFI 固件（日志会打印 "The EFI ROM is 32-bit."）
        #                固件只找 \EFI\BOOT\BOOTIA32.EFI，对我们的 x86_64
        #                BOOTX64.EFI 视而不见 → "No compatible bootloader found"
        #   "other-64" → 64 位 EFI 固件，才会去加载 BOOTX64.EFI
        # 见 VMware 官方说明：EFI 架构（IA32/X64）由 guest OS 类型决定。
        # 内核本身就是 x86_64，用 64 位类型语义上也正确。
        f'guestOS = "other-64"',
        f'displayName = "ReyNux"',
        f'firmware = "{firmware}"',
        f'memsize = "{mem}"',
        f'numvcpus = "{cpus}"',
        f'cpuid0.edx = "0000:0000:0000:0000:0000:0000:0000:0000"',
        f'cpuid0.ebx = "0000:0000:0000:0000:0000:0000:0000:0000"',
        f'msvmm0.present = "FALSE"',
        f'hpet0.present = "TRUE"',
    ]
    if iso_path:
        # 从 ISO 启动：只挂光驱、不挂硬盘。
        # 必须把 HDD 摘掉 —— 磁盘镜像里同样有一份 payload，两个设备都含
        # REYNUX 时，引导器会采用**先枚举到的那个**，测出来的结果就不可信了。
        # 光驱放 ide1:0（secondary master），配合 bios.bootOrder 明确从光驱启。
        #
        # boot="inst" 是唯一的例外：安装场景**需要两个都在**（源+目标），
        # 但引导顺序仍是光驱优先，所以"引导器取先枚举到的设备"这条风险
        # 依然通过 bootOrder 被消掉了。
        attach_disk = (boot == "inst")
        if attach_disk:
            lines += [
                f'ide0:0.present = "TRUE"',
                f'ide0:0.deviceType = "disk"',
                f'ide0:0.fileName = "{vmdk_path}"',
                f'ide0:0.mode = "persistent"',
                f'ide0:0.redo = ""',
            ]
        else:
            lines += [f'ide0:0.present = "FALSE"']
        lines += [
            f'ide1:0.present = "TRUE"',
            f'ide1:0.deviceType = "cdrom-image"',
            f'ide1:0.fileName = "{iso_path}"',
            f'ide1:0.startConnected = "TRUE"',
            f'bios.bootOrder = "cdrom"',
        ]
    else:
        lines += [
            f'ide0:0.present = "TRUE"',
            f'ide0:0.deviceType = "disk"',
            f'ide0:0.fileName = "{vmdk_path}"',
            f'ide0:0.mode = "persistent"',
            f'ide0:0.redo = ""',
        ]
    # ---- 网卡 -----------------------------------------------------------
    # 默认**不挂**网卡。绝大多数回归测试跑的是"纯内核自检 + 空闲停机"，
    # 挂一块网卡只是让启动多等几百毫秒的链路协商，还可能把"没有网卡时
    # 不该崩"这条路径给掩盖掉。要测网络栈时才传 --net e1000。
    #
    # virtualDev 必须是内核真写了驱动的型号：
    #   e1000  → Intel 8254x，见 kernel/net/e1000.c
    #   vlance → 8139cp 兼容芯片，见 kernel/net/rtl8139.c
    # 名字写错（比如 vmxnet3）时 VMware 会接受 vmx，但 guest 里 PCI 枚举
    # 不到任何已知 NIC，自检打印 "no NIC" —— 那是可诊断的，不用额外防。
    #
    # connectionType="nat"：让 VMware 自带一个 DHCP/网关，于是内核自检里
    #   的 DHCP 与 ping 网关都有**真实对端**可打。用 "hostonly" 则没有
    #   DHCP，自检会停在 DHCP 超时 —— 也算有效结果，但不是我们想测的。
    # addressType="generated"：由 VMware 生成 MAC，避免多台 VM 撞 MAC。
    # linkStatePropagation.enable=TRUE：把"NIC 已连接但没插网线"这个状态
    #   真实传给 guest，否则 guest 永远看到 link up，"网线拔了"测不出来。
    if net:
        nic_lines = [
            f'ethernet0.present = "TRUE"',
            f'ethernet0.virtualDev = "{net}"',
            f'ethernet0.connectionType = "nat"',
            f'ethernet0.addressType = "generated"',
            f'ethernet0.startConnected = "TRUE"',
            f'ethernet0.linkStatePropagation.enable = "TRUE"',
        ]
    else:
        nic_lines = [f'ethernet0.present = "FALSE"']
    lines += serial_lines + [
        f'usb.present = "FALSE"',
        f'ehci.present = "FALSE"',
    ] + nic_lines + [
        f'mks.enable3d = "FALSE"',
        f'svga.autodetect = "TRUE"',
        f'priority.grabbed = "normal"',
        f'priority.ungrabbed = "normal"',
        f'virtualHW.productCompatibility = "hosted"',
        # FALSE：guest 执行 cli+hlt 时**不要**动虚拟机。
        # 原来这里写 TRUE，于是只要内核有一处 cli+hlt（例如 panic），
        # Workstation 就抛 msg.monitorevent.halt 并弹
        # “此客户机系统已禁用 CPU。请关闭或重置虚拟机。”，甚至直接掉电——
        # 调试时你正想看 panic 现场，窗口却没了。
        # 内核侧已经把"空闲 cli+hlt"彻底改掉（见 kernel/sched.c idle_loop），
        # 这项只是别再让调试用的虚拟机被顺手关掉。
        f'gui.exitOnCLIHLT = "FALSE"',
        f'gui.fullScreenAtPowerOn = "FALSE"',
    ]
    # vmx 是 **ANSI(latin-1) 文本**，VMware 不接受 UTF-8。而本工程的路径里带中文
    # （`<含中文的项目路径>\rey`），把 build/ 下的路径直接写进 vmx 会炸在
    # "UnicodeEncodeError: latin-1 codec can't encode ..." —— 报错位置在 open()，
    # 和"路径里有中文"这个真因隔了好几层。这里提前拦一下，把话说明白：
    # 调用方要先把介质拷到 VM 目录（ASCII 路径）再传进来。
    for p in (vmdk_path, vmx_path) + ((iso_path,) if iso_path else ()):
        try:
            str(p).encode("ascii")
        except UnicodeEncodeError:
            raise SystemExit(
                f"vmx 只能写 ASCII 路径，收到的是：{p}\n"
                f"  请把介质先拷到 VM 目录（默认 {VM_DIR}）再用 ASCII 名字传入。")

    with open(vmx_path, "w", encoding="latin-1", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    return vmx_path

def check_no_clihlt():
    """确认本次运行里 guest 没有执行 cli+hlt。

    VMware 把 "IF=0 时执行 HLT" 解释成"客户机操作系统主动禁用了 CPU"：
    vmware.log 会写下 VMAutomation_HandleCLIHLTEvent + MsgHint:
    msg.monitorevent.halt，GUI 窗口弹
        “此客户机系统已禁用 CPU。请关闭或重置虚拟机。”
    无 GUI 时它**静默**发生（日志里只有 HINT(no connection)），所以 headless
    测试必须主动查——否则内核里一处 cli+hlt 会长期潜伏。

    历史：kmain 的尾巴写成 `for (;;) { cli(); hlt(); }`，而 sched_start()
    只是把 cpu_table[0].cur 指到 idle 线程、并**没有**真的切到 idle 的栈上，
    于是那次 schedule() 把 kmain 的现场存成了 idle 的上下文；系统第一次真正
    空闲（shell 阻塞在读键盘上）就恢复成 kmain 的尾巴 → cli+hlt → 虚拟机停死。
    """
    log = os.path.join(VM_DIR, "vmware.log")
    try:
        with open(log, "r", encoding="utf-8", errors="replace") as f:
            txt = f.read()
    except OSError:
        return
    if "VMAutomation_HandleCLIHLTEvent" in txt or "monitorevent.halt" in txt:
        i = txt.find("monitorevent.halt")
        print("!!! [vm] guest 执行了 cli+hlt —— VMware 判定"
              "『此客户机系统已禁用 CPU』（GUI 弹窗 / 掉电）：", flush=True)
        for ln in txt[max(0, i - 400):i + 200].splitlines()[-6:]:
            print("    " + ln, flush=True)
        print("    ↑ 查内核里所有 `cli(); hlt();`：空闲必须 sti+hlt。"
              "（见 kernel/sched.c idle_loop 的说明）", flush=True)
    else:
        print("[vm] ok: 本次运行无 cli+hlt 事件（空闲路径正常）", flush=True)

def run_vm(vmx_path, seconds=8):
    os.makedirs(VM_DIR, exist_ok=True)
    serial_log = os.path.join(VM_DIR, "serial.log")
    if os.path.exists(serial_log):
        os.remove(serial_log)
    print(f"[vm] starting {vmx_path} ...", flush=True)
    r = subprocess.run([VMRUN, "-T", "ws", "start", vmx_path, "nogui"],
                       capture_output=True, text=True)
    print(f"[vm] start rc={r.returncode} out={r.stdout.strip()!r} "
          f"err={r.stderr.strip()!r}", flush=True)
    if r.returncode != 0:
        return ""
    # 轮询串口，看到"这次启动已经走完"的标记就提前硬停；否则等满 seconds。
    # 为什么不用一个固定 sleep：启动耗时随 CPU 数 / 内存 / 固件变化太大，
    # 定死必然两头不对 —— 短了会把"还没跑完"误判成"挂死"（本工具真制造过
    # 一次假警报：EFI/4 核 14s 时停在横幅后，看着像 SMP 死锁），长了每轮
    # 都白等。标记同时覆盖成功（到登录提示符）与失败（panic/异常/halt）。
    DONE = ("login:", "reynux#", "[halt_cpu]", "KERNEL PANIC",
            "user exception", "int=14", "triple fault",
            # 纯内核构建的收尾：网络自检打完最后一行就进入空闲。没有这个
            # 标记时，跑 --net 的纯内核 ISO 每次都要等满 seconds 上限，
            # 只因为它不会出现 "login:"。
            "[net] result:")
    deadline = time.time() + seconds
    waited = 0.0
    hit = None
    while time.time() < deadline:
        time.sleep(0.5)
        waited += 0.5
        try:
            with open(serial_log, "r", encoding="utf-8", errors="replace") as f:
                txt = f.read()
        except OSError:
            continue
        hit = next((m for m in DONE if m in txt), None)
        if hit:
            print(f"[vm] 看到完成标记 {hit!r}，提前停止"
                  f"（等了 {waited:.1f}s / 上限 {seconds}s）", flush=True)
            break
    if not hit:
        print(f"[vm] 到 {seconds}s 上限仍无完成标记 —— 可能确实没跑完，"
              f"也可能真挂住了（加大 --seconds 再看一次）", flush=True)
    print(f"[vm] stopping ...", flush=True)
    # 本机未装 VMware Tools，soft 关机必然失败（127），直接硬关。
    r = subprocess.run([VMRUN, "-T", "ws", "stop", vmx_path, "hard"],
                       capture_output=True, text=True)
    print(f"[vm] stop rc={r.returncode}", flush=True)
    # 等 vmx 进程真正退出并 flush 掉 vmware.log：否则下面的 cli+hlt 检查会
    # 读到上一轮的日志（vmware.log 每轮启动时轮转），或者读到写了一半的内容。
    log_path = os.path.join(VM_DIR, "vmware.log")
    for _ in range(25):
        time.sleep(0.2)
        try:
            with open(log_path, "r", encoding="utf-8", errors="replace") as f:
                if "VMX exit" in f.read():
                    break
        except OSError:
            pass
    check_no_clihlt()
    if os.path.exists(serial_log):
        with open(serial_log, "r", encoding="utf-8", errors="replace") as f:
            return f.read()
    return ""

def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--firmware", default="bios", choices=["bios","efi"])
    ap.add_argument("--seconds", type=int, default=None,
                    help="运行多少秒后硬停。不指定时按 --cpus/--mem 自动放大 —— "
                         "8 核 / 8GB 的 UEFI 启动在默认 8 秒内跑不完 AP bring-up，"
                         "日志会停在 [kbd] 之后，看起来像 SMP 挂死，其实只是被掐掉了。")
    ap.add_argument("--mem", type=int, default=512)
    ap.add_argument("--cpus", type=int, default=1,
                    help="vCPU 数。默认 1 —— 手工新建的 VM 常是 2，"
                         "SMP 路径只在 >1 时才真正被走到，务必两种都测。")
    ap.add_argument("--serial-pipe", default=None,
                    help="把串口接到该命名管道（改用 tools/vmserial.py 交互）")
    ap.add_argument("--vmx-only", action="store_true",
                    help="只生成 vmdk/vmx 不启动（供 vmserial.py 接管）")
    ap.add_argument("--iso", action="store_true",
                    help="从 ISO 启动（只挂光驱，不挂硬盘）")
    ap.add_argument("--boot", default="disk", choices=["disk", "cdrom", "inst"],
                    help="设备接线：disk=只挂硬盘 / cdrom=只挂光驱 / "
                         "inst=光驱+硬盘同时挂且从光驱启（测安装器用）。"
                         "cdrom/inst 会自动启用 --iso 的挂载方式。")
    # 发行版产物名可覆盖：ReyaiOS 用的是同一套布局，只是文件名叫
    # reyaios-8.2.img/.iso。没有这两个开关就只能测内核自己的 reynux.img。
    ap.add_argument("--img-name", default="reynux.img",
                    help="build/ 下的磁盘镜像名（默认 reynux.img）")
    ap.add_argument("--iso-name", default="reynux.iso",
                    help="build/ 下的 ISO 名（默认 reynux.iso）")
    ap.add_argument("--net", default=None,
                    help="挂一块网卡并指定型号：e1000（Intel 8254x，"
                         "kernel/net/e1000.c）/ vlance（8139cp 兼容，"
                         "kernel/net/rtl8139.c）。不传则不挂网卡。"
                         "NAT 接入，VMware 自带 DHCP/网关，于是内核自检里的 "
                         "DHCP 与 ping 网关有真实对端可打。")
    args = ap.parse_args()

    if args.seconds is None:
        # 启动耗时主要吃在 AP bring-up（每核 INIT/SIPI 握手）、4GB 以上的大页
        # 拆分，以及固件本身（同配置下 UEFI 明显比 BIOS 慢）。
        # 这里给的是**上限**，不是固定等待时长：run_vm 会轮询串口，一看到
        # "已经跑完"的标记就提前停（见 run_vm 的 DONE 标记）。所以上限可以
        # 给得宽松些 —— 正常情况不等满，真挂住才等满。
        # 教训：旧版这里算出来是 8+2*(cpus-1)，EFI/4 核得 14s，实测卡在
        # "还没跑完"上，日志停在横幅之后，看起来像 SMP 死锁，其实只是被掐断。
        args.seconds = 25 + 20 * (args.firmware == "efi")
        if args.cpus > 1:
            args.seconds += 3 * (args.cpus - 1)
        if args.mem > 4096:
            args.seconds += 10
        print(f"[vm] auto --seconds {args.seconds}（上限；出现完成标记会提前停）"
              f" (cpus={args.cpus} mem={args.mem}MB fw={args.firmware})")

    if args.boot != "disk":
        args.iso = True

    os.makedirs(VM_DIR, exist_ok=True)
    vmdk = os.path.join(VM_DIR, "reynux.vmdk")
    vmx  = os.path.join(VM_DIR, "reynux.vmx")
    if args.iso:
        src = os.path.join(BUILD, args.iso_name)
        if not os.path.exists(src):
            print(f"build/{args.iso_name} not found; 先构建")
            sys.exit(1)
        # 复制到 ASCII 目录：vmx 按 windows-1252 读写，中文路径会被写坏。
        iso = os.path.join(VM_DIR, "reynux.iso")
        import shutil
        shutil.copyfile(src, iso)
        # boot="inst" 时磁盘也挂上：安装器的**目标**。这里必须在复制 ISO
        # **之前**保留一份可写副本 —— 不能用 build/ 里的原文件当目标盘，
        # 安装器会把它真写坏（镜像就不再等于源产物了）。
        vmdk_arg = None
        if args.boot == "inst":
            img = os.path.join(BUILD, args.img_name)
            if not os.path.exists(img):
                print(f"build/{args.img_name} not found; 先构建")
                sys.exit(1)
            make_vmdk(img, vmdk)
            vmdk_arg = vmdk
        make_vmx(vmdk_arg, vmx, firmware=args.firmware, mem=args.mem,
                 cpus=args.cpus, serial_pipe=args.serial_pipe, iso_path=iso,
                 boot=args.boot, net=args.net)
    else:
        img = os.path.join(BUILD, args.img_name)
        if not os.path.exists(img):
            print(f"build/{args.img_name} not found; 先构建")
            sys.exit(1)
        make_vmdk(img, vmdk)
        make_vmx(vmdk, vmx, firmware=args.firmware, mem=args.mem,
                 cpus=args.cpus, serial_pipe=args.serial_pipe, net=args.net)
    if args.vmx_only:
        print(f"[vm] wrote {vmx} (not started)")
        return
    out = run_vm(vmx, args.seconds)
    print("=== serial output ===")
    print(out)
    print("=== end ===")

if __name__ == "__main__":
    main()
