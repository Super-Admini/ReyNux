# ReyNux Kernel

## Authorship

ReyNux is an x86-64 operating system kernel written by AI under the direction
and supervision of the maintainer (Super-Admini): the maintainer sets the
architecture, milestones, acceptance criteria and final decisions; AI writes
and verifies the implementation step by step.

作者说明：ReyNux 是由作者指挥 AI 协作编写的操作系统内核，架构、里程碑、
验收标准与最终决策均由作者主导，代码由 AI 在指挥下实现并逐项验证。

A from-scratch x86_64 kernel with self-authored BIOS **and** UEFI bootloaders.
Not a toy — a real microkernel-ish core with capability-based IPC, EEVDF
scheduling, copy-on-write fork, and SMP support.

## Why this exists

The brief: a complete kernel (just the kernel — no network stack), fast, stable,
hackable, forward-looking and innovative, named **ReyNux**, not bloated.

## Design pillars (the "innovation" angle)

1. **Capability-based resource model.** Every kernel resource is a `kobject`
   with a reference count and generation number. Userland never touches raw
   pointers or integer IDs — it holds *handles* (`gen<<20 | index`) whose
   generation field makes use-after-free and stale-handle bugs impossible by
   construction. seL4 / Fuchsia lineage, in a few hundred lines.

2. **EEVDF-style fair scheduling.** Per-CPU red-black-tree runqueue keyed on
   `deadline = vruntime + slice`. vruntime advances by `delta * NICE0/weight`,
   so heavier-weight (lower-nice) threads run proportionally longer. New tasks
   seed at `min_vruntime` — no starvation, no thundering-herd.

3. **Copy-on-write everything.** `fork()` shares every private page read-only
   in both parent and child page tables, bumps per-page refcounts, and lets the
   fault handler clone lazily on first write. The same `vmo` (virtual memory
   object) abstraction backs anonymous memory, shared mappings, and (future)
   file-backed pages.

4. **Synchronous + asynchronous IPC, unified.** `endpoint` = blocking
   rendezvous (send blocks until a recv, and vice versa) that can transfer
   capabilities in-band; `channel` = 64-bit async notification mask (io_uring-ish
   wake primitive). One mental model covers both RPC and event loops.

5. **Self-authored dual boot.** No GRUB, no shim. A 512-byte BIOS MBR → a 4 KB
   stage2 (16→32→64, E820, ATA LBA48 PIO, identity+HHDM page tables) and a
   hand-rolled PE32+ UEFI application (BlockIO enumeration, GetMemoryMap,
   ExitBootServices, own GDT/CR3 handoff). Both land on the exact same kernel
   entry with the exact same `bootinfo` ABI.

## Layout

```
reynux/
  boot/          mbr.asm  stage2.asm  uefi.asm     (自研双引导)
  include/reynux/   types.h bootinfo.h x86_64.h kernel.h syscall.h
  kernel/        kmain.c console.c string.c spinlock.c
                 pmm.c vmm.c heap.c              (内存)
                 interrupts.c lapic.c acpi.c time.c  (硬件/中断/时钟)
                 sched.c thread.c elf.c cap.c ipc.c syscall.c smp.c  (核心)
                 fs/vfs.c fs/ramfs.c              (VFS)
                 keyboard.c                       (输入)
  kernel/arch/x86_64/  entry.asm idt.asm userret.asm smp.asm
  user/          init.c   (用户态 shell — info/fork/ipc/cat)
  tools/         vmtest.py  (VMware flat-vmdk + vmx + vmrun 串口采集)
                 verify.py  (磁盘镜像 + ISO 全链路逐字段校验)
  build.py       (NASM + zig cc → reynux.img + reynux.iso)
  mkimage.py     (GPT + FAT16 ESP + ReyNux image header)
  mkiso.py       (ISO9660 + El Torito 双启动映像)
  linker_kernel.ld  linker_user.ld
```

## Build & test

```bash
# 工具链：NASM + zig（经 toolchain.py 定位：REYNUX_* 环境变量 > 相邻 toolchain/ 目录 > PATH）
cd reynux
python build.py                 # 产出 build/reynux.img 与 build/reynux.iso
python tools/verify.py          # 逐字段校验两个产物（79 项）
python tools/vmtest.py --firmware bios   # VMware BIOS 启动，串口输出
python tools/vmtest.py --firmware efi    # UEFI 启动
python tools/vmtest.py --iso --firmware efi   # 从 ISO 启动（只挂光驱）
```

`vmtest.py` 把 `reynux.img` 包成 VMware flat vmdk，写一个 `.vmx`（IDE 磁盘、
串口重定向到 `serial.log`），`vmrun start … nogui` 跑 N 秒后 `stop hard`，
再回读串口日志。加 `--iso` 则改为挂载 `build/reynux.iso` 并**摘掉硬盘**——
两个介质里都含 payload 时必须只留一个，否则测出来的结果不可信。

headless 下没有键鼠注入通道，想在启动后自动跑一遍命令集，用：

```bash
python build.py --rc "info,help,yield,fork,cat /etc/rc"   # 把命令写进 initrd 的 /etc/rc
```

`python build.py --no-iso` 可跳过 ISO 生成。

## Fonts & licensing（开源合规）

内核与 GUI 的点阵字模全部由开源字体光栅化生成（`python tools/genfont.py`）：

- **DejaVu Sans Mono** —— 控制台 8x16 等宽字库（`include/reynux/font8x16.h`）
- **DejaVu Sans** —— GUI 比例字体（`user/lib/gui_font.h`）
- **Noto Sans SC**（思源黑体）或 **WenQuanYi Micro Hei**（文泉驿微米黑）—— CJK 子集

字体文件不进仓库：首次运行 `genfont.py` 会自动下载到 `tools/fonts/` 并以
`AddFontResourceExW(FR_PRIVATE)` 私有加载，不污染系统字体表。各字体的许可
证（Bitstream Vera / SIL OFL / Apache-2.0）均允许随本项目分发光栅化产物。
**不要**把字模来源换回 Consolas / 微软雅黑等 Windows 随机字体 —— 那些字体的
EULA 不授权把字形数据嵌进可再分发的操作系统镜像。

## 可引导 ISO（`build/reynux.iso`，约 10MB）

一个文件同时支持 BIOS 与 UEFI，直接挂虚拟机光驱或写入 U 盘都能起。
ISO 里没有沿用磁盘镜像那套"整盘第 1MB 放镜像头"的布局，因为 CD 上
既没有 ATA 设备，ISO9660 的文件排布也不由我们决定。两条路径各自换通道：

| 平台 | 通道 | 内核来自 |
|---|---|---|
| BIOS | El Torito 无仿真条目 → `biosboot.img` | **内嵌在引导映像里**（El Torito 一次性整块载到 0x7C00，引导器全程零磁盘 I/O） |
| UEFI | El Torito 无仿真条目 → `efiboot.img` | FAT16 卷之后的**空闲簇**里放一份标准 REYNUX payload，引导器按魔数探测到它 |

`biosboot.img` 内部结构：`stage2_iso`(8KB) + `reynux_img_hdr`(512B) + 内核 + initrd，
总长约 287KB，远小于 El Torito 的 640KB 载入窗口。

UEFI 侧的 payload 之所以塞进 FAT 卷的空闲簇、而不是跟在卷后面，是因为固件给
El Torito 映像建的块设备长度取决于 **FAT BPB 里的 TotalSectors**：跟在后面就
落在设备之外，引导器读到的是"没找到 payload"。塞在空闲簇里则两边都成立 ——
文件系统看不见它，块设备能按绝对偏移读到。`mkiso.py` 里有断言守着这条契约。

另外实测这家固件暴露的块大小是 2048（对 512 字节读一律回
`EFI_BAD_BUFFER_SIZE`），所以 `uefi.asm` 的探测会 512/2048 各试一次，
并按块大小换算头里那些 512B 基准的 LBA 字段。

## 测试

三条证据链彼此独立，覆盖不同层面：

| 命令 | 覆盖 | 耗时 |
|---|---|---|
| `python tools/verify.py` | 镜像静态结构：PE32+ 头、El Torito 双路径、内嵌内核逐字节一致（79 项） | 秒级 |
| `python tests/host/run_pmm_layout.py` | 把 `pmm.c` 原封不动编到宿主，灌合成的 512MB…640GB 内存图，核对位图落点 / 引用计数覆盖 / 容量算术 | ~20s |
| `python tools/vmtest.py --firmware {bios,efi} --cpus 8 --mem 8192` | 真机启动：AP 上线、跨 4GB 内存、空闲路径无 `cli; hlt` | ~40s |

### 为什么需要宿主侧仿真

开发机只有 4 核 15GB，开不出 256GB/100 核的虚拟机；而 PMM 的容量类缺陷恰恰只在
几百 GB 量级才暴露（4GB 硬切、引用计数只覆盖前 4GB、逐页原子计数要跑几秒、位图放
不进 bootloader 已映射的低 1GB）。所以 `tests/host/` 把 `kernel/pmm.c` **原封不动**
编译到宿主（`include/reynux/kernel.h` 换成垫片），喂合成的 E820 图，直接量它的行为。

设计上有三条硬性要求，每条都是踩过坑之后才加上的：

1. **仿真层不能自己先崩。** 第一版按 2MB 块惰性提交，而 `memset(refcnt, 0, bytes)`
   只翻译一次基址、接着一口气写穿好几个块 → 测试进程自己访问违例。日志停在
   `[pmm] memtop=…` 那一行，看起来活像内核崩在引用计数表分配上，实际是仿真器
   崩在清零上 —— **这种测试比没有测试更坏**。现在 1GB arena 整块提交，
   仿真层唯一会失败的判断只剩一条明确的边界检查。
2. **一个场景一个进程。** `scan_hint` 是 pmm.c 的进程级静态变量，共用进程会让上游
   场景的分配游标泄漏到下游（640GB 场景因此把计数表放到 1GB 处、撞上 arena 上限）；
   分进程同时隔离崩溃，一次失败不会连带抹掉其余五份证据。
3. **期望值必须显式写出来。** 合成内存图保留了 3–4GB PCI 空洞，所以"插 4GB"的有效
   `memtop` 是 3GB；`usable` 还要再减去元数据（引用计数表是 4 字节/页 = 内存总量的
   1/1024，512GB 时高达 512MB）。拿输入容量、或拿 `memtop` 当期望值，都会报出方向
   完全错误的失败信息 —— 这两种写法在本文件里都真实发生过。

`SIM_TRACE=1 python tests/host/run_pmm_layout.py` 会打印每次物理地址翻译和合成内存图，
崩溃时按最后一行定位；不带参数单独跑 `build/pmm_layout_test.exe` 则在一个进程里
跑完全部场景（人工调试用）。

## VMware 下的调试

### 空闲绝不能 `cli; hlt`

VMware（和 ESXi）把 **IF=0 时执行 HLT** 解释成"客户机操作系统主动禁用了 CPU"：
抛 `msg.monitorevent.halt`，GUI 弹 **"此客户机系统已禁用 CPU。请关闭或重置虚拟机。"**，
vmx 里 `gui.exitOnCLIHLT = "TRUE"` 时甚至直接掉电（VMware KB 2000542）。
而 IF=1 时的 HLT 完全不特殊 —— 那正是正常 idle。

所以内核里有一条硬性不变量：

> **空闲路径必须 `sti; hlt`。`cli; hlt` 只留给 panic 这类真终态。**

本机曾在这个坑里躺了很久，真凶相当隐蔽：`sched_start()` 只是把
`cpu_table[0].cur` 指到 idle 线程，并**没有**真的把 CPU 切到 idle 自己的栈上。
于是 `kmain` 收尾那一次 `schedule()` 把 **kmain 自己的现场**（跑在
`kentry_stack` 上）存进了 `idle->ctx` —— idle 线程的"上下文"其实是 kmain 的尾巴。
系统第一次真正空闲（shell 阻塞在读键盘上、runqueue 为空）时调度器切回 idle，
恢复出来的就是 kmain 的尾巴，而那里当时写着 `for (;;) { cli(); hlt(); }`。

现象有欺骗性：**启动一切正常、shell 能敲几条命令，然后虚拟机"死"在 idle 的瞬间**
（本机是开机后约 19 秒）。修法是让引导线程直接成为 idle 本体：

```c
schedule();        /* 先让 init 跑起来（不返回） */
idle_loop(NULL);   /* 再兜住 rq 为空 / 以后又切回 idle 的情形 */
```

同类收尾（`kthread_exit()`、`smp_ap_main()`，以及 `entry.asm` / `idt.asm` 的兜底
标签）也一并改成落到 idle 本体或带名字的 `halt_cpu()`，不再有裸的 `cli; hlt`。

### headless 测试会把这件事**静默**吞掉

`vmrun start … nogui` 时没有 GUI 接收那个消息（日志里只有 `HINT(no connection)`），
虚拟机照样跑满 N 秒、串口日志看起来完全正常。所以 `tools/vmtest.py` 每轮结束都会
主动 grep `vmware.log`，命中就打印一段醒目告警 —— 这个 bug 不能再在测试全绿的情况下潜伏。

### 排查看哪里

| 现象 | 看什么 |
|---|---|
| 虚拟机掉电 / 弹"已禁用 CPU" | `vmware.log` 里的 `VMAutomation_HandleCLIHLTEvent`，以及**哪个 vcpu**（vcpu-0=BSP，vcpu-1=AP） |
| 内核停在哪 | 串口日志里的 `*** CPU HALT: <位置> ***`（所有终态出口都走 `halt_cpu()`） |
| idle 路径还健康吗 | 串口里不应出现 `[idle] BUG: hlt with IF=0` |

另外把 vmx 的 `gui.exitOnCLIHLT` 设成 `"FALSE"`：调试时你正想看 panic 现场，
不该被 GUI 顺手把窗口关掉。注意这只是别让 GUI 帮倒忙 —— 真正要修的是内核里的 `cli; hlt`。

## Memory map

| Region | virt | notes |
|---|---|---|
| user | `0x400000+` | 4KB pages, COW, lazy |
| HHDM | `0xFFFF800000000000 + p` | direct map all phys（`[0,1GB)` 用 1GB 大页，之上用 2MB 大页，上限 512GB）|
| kernel vmap | `0xFFFFFFFF40000000` | kmalloc large blocks |
| kernel image | `0xFFFFFFFF80100000` | phys 1MB |

设备 MMIO（LAPIC `0xFEE00000`、IOAPIC `0xFEC00000`）在 HHDM 之外，由
`vmm_map_mmio()` 按 4KB 补映射并置 `PTE_NOCACHE`；memtop > 4GB 时这段地址已被
HHDM 的 2MB 大页覆盖，需要先拆分（`walk_split()`）。

已知取舍：memtop > 4GB 时 HHDM 会把 E820 标记为 reserved 的区间（含 3–4GB
PCI/MMIO 空洞）也 1:1 映射成 write-back。当前内核只通过 `vmm_map_mmio()`
访问 LAPIC/IOAPIC（已改为非缓存），所以没有实际影响；将来接 PCI 驱动时，
BAR 必须走 `vmm_map_mmio()` 而不是直接 `PHYS_TO_VIRT()`。

## Syscall ABI

`syscall`; `RAX`=nr; args in `RDI RSI RDX R10 R8 R9`; returns 0 or `-errno`.
See `include/reynux/syscall.h` for the full table (log/yield/time/sleep,
fork/exec/wait/exit, vmo+vm_map, send/recv/channel, open/read/write/close,
thread_create/exit, getinfo).

## Status (v0.1 "Core")

Boots, prints banner via serial+VGA, manages physical/virtual memory, runs an
EEVDF scheduler with kernel threads, spawns a userland init/shell, supports
fork(COW)+exec(ELF), capability IPC. Boots from a GPT disk image **and** from a
single bootable ISO on both BIOS and UEFI.

**规模：128 核 / 512GB。** 目标配置是 256GB 内存 + 100 核，为此三个相互耦合的
上限都已拆掉：

| 上限 | 原来 | 现在 | 关键改动 |
|---|---|---|---|
| 物理内存 | 4GB 硬切 | 512GB（HHDM/PDPT 上限） | 位图放低 1GB、引用计数表推迟到 `vmm_init()` 之后分配、按 64 位字批量清位图 |
| CPU 数 | 2（只 1 个上线） | 128（`MAX_CPUS`） | AP 上线三处根因全修（见下）+ MADT type 9（x2APIC）解析 + APIC ID 越界保护 |
| MMIO 映射 | HHDM 只到 memtop | 大页可拆分 + 非缓存 | `walk_split()`；memtop > 4GB 时 LAPIC 落在 HHDM 大页里，必须先拆分 |

**AP 上线已经打通**（`[smp] 8 CPUs online`）。根因是三处叠加，任何一处单独修都
还是会失败，所以逐层排查时每次只看到下一个症状：

1. **ICR 投递模式位放错。** `APIC_DELIV_INIT/STARTUP` 写成了 `0x50000/0x60000`，
   而投递模式在 **bit 8–10**（`0x500/0x600`）；bit 16–18 是 **LVT 专用**的掩码位。
   于是 BSP 实际发出的是"Fixed 投递、向量 0"的普通 IPI，AP 从未进入 wait-for-SIPI。
2. **AP 没有重设 `EFER.NXE`。** INIT 会复位 EFER，AP 侧又漏调
   `setup_syscall_msrs()`；NX 位（bit 63）在 NXE=0 时是**保留位**，
   于是第一次访问 `PTE_NOEXEC` 页（LAPIC MMIO）就 #PF，错误码 b（RSVD）。
3. **GDT 选择子语义在交接处不一致。** 蹦床用 `jmp 0x18:...` 进入长模式，
   而内核 GDT 的 `0x18` 是 DPL3 用户代码段 —— CS 还留在 CPU 里就被换了 GDT，
   第一次 `iretq` 直接 #GP（错误码 18）。现在蹦床与 stage2 的 GDT 槽位和内核
   对齐（`0x08` = 64 位内核代码）。

顺带修掉的三个缺陷：

* **`ALIGN_UP/ALIGN_DOWN/PAGE_MASK` 的掩码宽度**（`include/reynux/types.h`）。
  原来写 `& ~((a) - 1)`，取反以 `a` 的原生宽度发生；`PAGE_SIZE` 是 `4096UL`，
  在 **LLP64**（Windows x64，含 PE32+ 的 UEFI 装载器）上 `unsigned long` 只有
  32 位，掩码高位被零扩展抹掉 —— `ALIGN_UP(0x100000000, PAGE_SIZE)` 得到 `0`。
  内核目标是 `x86_64-freestanding-none`（`long` 64 位）所以线上没暴露，
  但在宿主侧 256GB 布局测试里表现为"64GB 机器只认出 3GB 可用"，方向完全指错。
* **`walk_split()`**：HHDM 用 1GB/2MB 大页铺开，`vmm_map_mmio()` 撞上大页只能
  返回 NULL。memtop ≤ 2GB 时 LAPIC 在 HHDM 覆盖范围之外（临时建表，正常），
  memtop > 4GB 时被 2MB 大页罩住 → `panic("lapic: cannot map LAPIC MMIO")`，
  **内存越大越起不来**。MMIO 页现在同时置 `PTE_NOCACHE`（设备寄存器不能走 cache）。
* **`pmm_total_bytes()` 虚高**：`usable` 未按夹取后的 `memtop` 统计，
  "装 640GB、HHDM 只覆盖 512GB"的机器上会报出 654GB 可用。

**验证方式（重要）。** 开发机是 4 核 15GB，开不出 256GB/100 核的虚拟机，
所以三条证据链是分开的，缺一不可：

| 证据 | 覆盖什么 | 怎么跑 |
|---|---|---|
| 宿主侧布局仿真 | **256GB/512GB 的位图与引用计数表算术**（这台机器上唯一的办法） | `python tests/host/run_pmm_layout.py` |
| VMware 实测 | 8GB 内存（跨 4GB 线，5GB 在 4GB 以上）+ 8 vCPU + BIOS/UEFI 两条路径 | `python tools/vmtest.py --firmware bios --cpus 8 --mem 8192` |
| 镜像静态校验 | 79 项：PE32+ 头、El Torito 双路径、内嵌内核逐字节一致 | `python tools/verify.py` |

宿主侧仿真把 `kernel/pmm.c` **原封不动**编译到宿主（`tests/host/include/reynux/kernel.h`
是垫片），喂合成的 E820 图，跑 512MB / 3GB / 64GB / 256GB / 512GB / 640GB 六个场景。
它已经抓到两个真缺陷：`pmm_unref_page` 的返回值判据（`== 0` 永远不成立，
COW 会漏放页）和上面那条掩码宽度问题。**真实 256GB/100 核硬件未做实测。**

The network stack, a persistent on-disk filesystem, and signal delivery are
deliberately out of scope for this cut — the seams (VFS, VMO) are designed so
they drop in without restructuring.
