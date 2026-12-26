# ReyaiOS 8.2

基于 **ReyNux** 内核构建的纯命令行操作系统。x86_64，BIOS + UEFI 双启动，
自带登录机制、运行库、shell、工具集、软件包管理器，以及文件管理器 /
记事本 / 终端三个全屏应用。

```
产物:  build/reyaios-8.2.iso     可引导 CD（BIOS El Torito + UEFI）
       build/reyaios-8.2.img     可引导磁盘（MBR + GPT，可挂载查看）
构建:  python build_reyai.py [--preinstall base64,calc,hangman]
校验:  python tools/verify.py --img reyaios-8.2.img --iso reyaios-8.2.iso
```

登录：`root / reyai`（管理员），`user / user`（普通用户）

---

## 0. 快速上手：登录，以及能输入什么

开机自检结束后屏幕上是 `reyai login:`（同时也会从串口输出）。

| 账号 | 口令 | 身份 |
|---|---|---|
| `root` | `reyai` | 管理员，uid 0 —— 能跑 `/bin/install` 把系统装到硬盘 |
| `user` | `user` | 普通用户 |

先打用户名回车，再打口令回车（口令不回显，这是对的，不是卡住）。登录后是 shell，
提示符形如 `root@reyai:~#`。

### 内置命令（`help` 打印同一份清单）

| 命令 | 作用 |
|---|---|
| `help` | 列出全部内置命令 |
| `cd [目录]` / `pwd` | 切换 / 显示当前目录（默认回 `$HOME`） |
| `exit [码]` | 退出 shell，回到登录提示符 |
| `export N=V` / `unset N` / `env` / `set` | 环境变量 |
| `alias [N=V]` / `unalias N` / `history` | 别名与历史 |
| `echo ARG...` | 回显（支持 `$VAR` 与 `-n`） |
| `source FILE` / `type CMD` / `test 表达式` | 执行脚本 / 查命令来源 / 条件判断 |

语法：`cmd1 ; cmd2`、`a && b`、`a || c`、`a | b`、`cmd > file`、`cmd >> file`、
`cmd < file`、引号 `'...' "..."`、转义 `\`、变量 `$VAR` `$?`、通配 `* ? [...]`。

### 外部命令（`ls /bin` 全量列出）

| 类别 | 命令 |
|---|---|
| 文件 | `ls` `cat` `cp` `mv` `rm` `mkdir` `rmdir` `touch` `stat` `tree` `df` |
| 文本 | `grep` `head` `tail` `sort` `uniq` `cut` `tr` `wc` `tee` `more` `hexdump` |
| 系统 | `date`（UTC）`free` `ps` `uptime` `uname` `hostname` `id` `whoami` `which` `sleep` |
| 路径 | `basename` `dirname` |
| 序列 / 真假 | `seq` `true` `false` `yes` |
| 其他 | `clear` `env` `echo` |

### 全屏应用

| 命令 | 说明 |
|---|---|
| `reyfm [目录]` | **图形化**文件资源管理器（自绘 GUI）：双窗格（目录树 + 文件列表）、详细/图标/简要三种视图、可点菜单栏、模拟指针（`p` 开启，方向键移动，`Enter` 点击）、对话框带投影。在 `/var/cache/rpkg` 里选中 `.rpkg` 按 `I` 即安装，`U` 卸载 |
| `fm [目录]` | 文件管理器：`↑↓` 选择、`Enter` 打开、`Backspace` 上级、`v` 查看、`e` 用记事本编辑、`n` 新建、`k` 建目录、`d` 删除（需确认）、`r` 改名、`c` 复制、`m` 移动、`i` 属性、`I` 安装选中的 `.rpkg`、`.` 显示隐藏、`h` 帮助、`q` 退出 |
| `notepad [文件]` | 记事本：`Ctrl+S` 保存、`Ctrl+Q` 退出（未保存会问）、`Ctrl+G` 帮助 |
| `term` | 终端模拟器：内嵌一个会话控制台 |

四个都走 `/dev/kbd` 原始模式，方向键可用。

### 软件包管理

```bash
pkg repo                    # 看仓库位置
pkg list                    # 已安装的包
pkg search calc             # 搜索
pkg info calc               # 包详情
pkg install calc            # 从仓库安装
pkg remove calc             # 卸载
pkg verify calc             # 校验已安装文件
```

自带的三个可安装包：`base64`、`calc`、`hangman`。

### 把系统装到硬盘

```bash
root@reyai:~# install       # 回车后按提示选目标设备号，再输入 yes 确认
```

安装器会做 7 步（引导扇区+stage2 / 内核 / initrd / ESP / 镜像头 / GPT / 回读校验），
最后一步是**回读校验**：镜像头、内核首扇、GPT HeaderCRC32 全部重读比对，任一
不符就报错。装完关机、把目标盘设为唯一启动设备即可（BIOS 与 UEFI 都能引导）。

---

## 1. 它由什么组成

| 层 | 位置 | 说明 |
|---|---|---|
| 引导 | `boot/mbr.asm`, `stage2.asm`, `uefi.asm` | MBR + GPT 双分区、El Torito、UEFI PE32+ |
| 内核 | `kernel/` | ReyNux：EEVDF 调度、COW fork、capability IPC、ramfs、SMP |
| 运行库 | `user/lib/` | 自研 freestanding C 运行库，**不依赖任何 libc** |
| 登录 | `user/init/` | PID 1，认证 + 会话管理 |
| shell | `user/sh/` | 管道/重定向/引号/变量/通配/别名/历史/行编辑 |
| 工具 | `user/coreutils/` | 42 个命令（多调用二进制） |
| 软件管理 | `user/pkg/` | .rpkg 包格式，install/remove/list/repo/search/info/verify |
| 应用 | `user/apps/` | `fm` 文件管理器、`notepad` 记事本、`term` 终端 |
| 可安装软件 | `user/pkgsrc/` | `base64` `calc` `hangman`（专门为 ReyaiOS 编写） |

交付物里**不含任何源码**：ISO 里只有两个引导映像，映像里只有编译后的
内核与 initrd；initrd 里只有 ELF 与数据文件。

## 2. 用户空间运行库（`user/lib/`）

不是"把 glibc 编进去"，而是从零写的八个模块：

* `sys.c` — 系统调用封装。**唯一的"进内核"入口**；`sys_read/sys_write`
  按 1024 字节分块（内核的 bounce buffer 就是这么大，绕过它只会写出去一半）。
* `str.c` — 字符串/内存/`atoi`/严格整数解析
* `fmt.c` — `printf` 家族（`%% %c %s %d %u %x %o %p` + 宽度/左对齐/补零/精度）
* `heap.c` — `malloc/free`，底层是 VMO + `vm_map`，带切分与合并
* `fs.c` — 文件/目录/路径规范化/递归操作
* `tty.c` — 终端控制 + 按键解码 + 行编辑（方向键/历史/Ctrl 键）
* `sha256.c` — 口令散列
* `account.c` — `/etc/passwd` + `/etc/shadow` 解析与认证
* `crt0.c` — `_start` → `main`，**只在 fd 0/1/2 真的缺失时**才打开控制台
  （无条件打开会把 shell 接好的管道顶掉）

## 3. 为支撑用户空间而给内核加的东西

写用户空间的过程暴露了内核里几处真实的缺口。补的是最小集合，全部追加在
syscall 枚举末尾（调用号是 ABI，插值会让已编好的二进制改语义）：

| 新增 | 为什么非加不可 |
|---|---|
| `SYS_READDIR` / `SYS_MKDIR` / `SYS_UNLINK` | 内核 ramfs 早就实现了这三个 vnode_ops，但没有任何 syscall 暴露给用户态 —— 用户态既列不了目录也建不了目录，只能读 initrd 里预置的那几个路径 |
| `SYS_PIPE` / `SYS_DUP2` | 少了这两个，`\|` 和 `>` 只能在父进程里靠临时文件中转（顺序执行、不能并发），那样的 shell 是假的 |
| `SYS_CHDIR` / `SYS_GETCWD` | exec 会换掉整个用户态映像，"我在哪个目录下"必须由进程自己记住并继承 |
| `SYS_PROCLIST` | 内核里**原本没有任何全系统进程表**（只有父子链），`ps` 无从实现。新增 `g_procs` 链表 + `proc_snapshot()` |
| `SYS_RTC` | 内核原先只有单调时钟，`date` 只能显示"开机多久"。新增 `kernel/rtc.c`：CMOS 读取 + 双读一致性校验 + BCD/12小时制处理 + 民用历↔纪元秒闭式换算 |
| `vfs_alloc_file` / `vfs_dup2` / O_TRUNC / `truncate` op | 重定向截断、`dup2` 语义 |
| `/dev/kbd` 原始设备 + 控制台 ANSI CSI 解析 | 全屏应用要拿原始按键、要能定位光标；VGA 文本模式本身不认识 ANSI |
| `vm_prefault` + 内核侧铺 argv | exec 时把 argv 铺到新用户栈上（不能依赖 kmain 上下文里的 #PF） |

### 顺带修掉的一个内核 bug（被新 init 触发）

`kernel/elf.c` 的段装载循环：

```c
for (u64 o = 0; o < filesz; o += PAGE_SIZE)
    memcpy(dst + (va & PAGE_OFF_MASK), src, MIN(PAGE_SIZE, filesz - o));
```

步长是页，但**拷贝长度没有按"本页还剩多少"夹一下**。只要某个 `PT_LOAD`
的 `p_vaddr` 不是页对齐（链接器经常这样：`.rodata` 紧接 `.text` 另起一段，
`vaddr = 0x405ea0`），第一次迭代就会从页内偏移 `0xea0` 处写满 `0x1000`
字节 —— 越过本页帧尾，把**物理上紧邻的下一页**写坏。

旧 init 的第二个段是 `vaddr=0x401241 filesz=0x31b`，`0x241+0x31b=0x55c<0x1000`，
正好没越界，所以这个 bug 一直潜伏。ReyaiOS 的 init 稍大，立刻踩中，症状是
"内核正常启动、init 被拉起来、然后整台机器一声不吭" —— 因为 init 的代码段
把相邻帧改坏了。修法是按本页剩余空间切块、源与目标同步推进。

### 登录成功却"秒退"：COW 引用计数差一

症状：`reyai login:` 用户名口令都对、欢迎语打印完，紧接着就是 `[已注销]`，
shell 一秒都没活。**没有任何报错**：不 panic、不报 `exec` 失败，日志里也看不到
子分支的任何一行 —— 看起来像"子进程跑了，但跑的是父进程的代码"。

根因在 `kernel/vmm.c` 的写缺页处理。本机的引用计数约定是「**refs 计的是额外
映射数**」：`pmm_alloc_page()` 不设 refs，所以刚分配、只被一个地址空间映射的页
`refs == 0`（`pmm.c` 写得很明确："refcnt==0 表示该页从未被共享（独占映射）"）；
fork 时对双方各 `pmm_ref_page()` 一次，于是"父+子两个映射"的页 `refs == 1`。
而判据写的是

```c
if (pmm_page_refs(old) > 1)      /* 想表达"被多个地址空间映射" */
```

`> 1` 对"正好 fork 一次"这种最常见的情形**永远不成立**：写缺页不复制，直接给
共享页重新置上 `W` 位，父子从此共用同一张物理页。

后果很隐蔽：父进程 fork 之后只要用到自己的用户栈（`call sys_wait` 压返回地址），
就会原地改掉子进程栈上"fork 返回地址"那个槽位 —— 子进程 `ret` 出去直接落进父
分支，既不执行子分支、也不报错。修法：判据改成 `> 0`。

同一族还有三处"持有者没计数"，会在进程 exec / 退出时释放别人仍在用的页
（症状是 `pmm: double free or bad page`）：`vmo_fault_page()` 漏了 VMO 自己那一份
引用、`map_user_page()` 漏了每条 PTE 的计数、`vmo_unref()` 无条件
`pmm_free_page()`。补齐后 `vm_space_destroy()` 的"引用归零才释放"才真正成立
—— 注意这三处在修掉 fork 之前**跑不到**，因为子进程根本活不到退出。

还有一个同源小 bug：`SYS_WAIT` 只把结果当返回值返回，**从没拷回用户传进来的
两个指针**，所以 init 打出 `wait -> rc=0 pid=0 status=0`，看着像"没等到任何
子进程"，其实内核那边 `process_wait` 早就拿到了 `child=3`。

### "键盘输入不进去"：串口接收轮询的并发竞争

原始反馈是"只有一个光标在闪，键盘打不进命令"。屏幕已经在 `reyai login:`，
用户名也**能**打进去、能回显，问题出在下一行：

```
reyai login: root
Password:
Login incorrect          <- 口令一个字都没读到
reyai login: reyai       <- 刚才当口令打的那行，变成了下一轮用户名
```

看起来像认证失败，或像"按键丢失"。实测排除了时序因素：光盘启动、硬盘启动、
每行间隔 4 秒和 0.2 秒，**六种组合的失败形状一模一样**，而同样的硬件上
`/etc/rc` 那条非交互认证路径（直接调 `acct_auth`，不过终端读）一直是对的 ——
所以问题在**输入流**，不在认证。

给终端读路径加了一层按需追踪（`REYNUX_TTY_TRACE=1` 构建，见 `user/lib/tty.c`
的 `TTY_TRACE` 块）之后，字节级的证据直接指出来了：

```
[T fill a=1 0a ]          <- 读到一个 0x0A，但这一轮**没有任何人发过它**
```

根因在 `kernel/console.c` 的 `serial_rx_poll()`：

```c
while ((inb(COM1_BASE + 5) & 0x01) != 0)   /* 查 LSR */
    console_kbd_push((char)inb(COM1_BASE)); /* 读 RBR */
```

这个函数挂在 **LAPIC 定时器 tick** 上，而 tick 在**每个 CPU** 上都会触发 ——
`cpus=4` 时 4 个 CPU 会同时执行上面这两步：

| 时刻 | CPU0 | CPU1 |
|---|---|---|
| 1 | LSR 说有数据 | LSR 说有数据（看到的是同一个字节）|
| 2 | 读 RBR → 拿到 `\n` | |
| 3 | | 读 RBR → 接收 FIFO 已空；16550 的 RBR 是**保持寄存器**，于是把上次那个字节又返回一遍 |

所以不是"偶尔丢输入"，而是**确定性的重复注入**：一行输入后面凭空多出 1~2 个
换行（几个 CPU 挤进循环就有几个，个数随 tick 相位变化）。落在登录上就是：
用户名那一行读到 `root` 后正常结束，而 `Password: ` 之后读到的第一个键正好是
幽灵 `\n` —— 口令读成空串，`Login incorrect`，剩下的输入被当下一轮用户名。
交互式 shell 里则是"随手多出一个空行"。

修法是把「查 LSR」与「读 RBR」放进**同一个临界区**（只包其中一个都还留着窗口，
竞争正发生在两者之间）。验证方式是把同一个追踪构建再跑一遍：每一批读到的字节
都精确等于发送的字节，`[T fill a=1 0a ]` 不再出现。

```c
static spinlock serial_rx_lock = SPINLOCK_INIT("serial_rx");

static void serial_rx_poll(void)
{
    uptr f = spin_lock_irqsave(&serial_rx_lock);
    while ((inb(COM1_BASE + 5) & 0x01) != 0)
        console_kbd_push((char)inb(COM1_BASE));
    spin_unlock_irqrestore(&serial_rx_lock, f);
}
```

注意这个缺陷**只在多核下出现** —— 而"CPU 核心数无限制"正是本系统的目标配置，
单核测试永远不会暴露它。

### 信号机制：Ctrl+C 为什么能停下来

用户报的第一个现象是 `yes` 打出一屏 `y` 之后 **Ctrl+C 完全没用**。表面看是
"终端没接好"，实际是内核根本没有信号机制：0x03 被当成普通字节塞进了行编辑器。
补这一块时做了四个决定，每个决定背后都有一条被拒掉的替代方案：

1. **投递点只有一个**：`idt.asm:syscall_entry` 返回用户态之前的
   `sched_resched_point(regs*)`。中断返回路径（`isr_common`）**不做**投递 ——
   它的返回不做内核栈切换（pop 完寄存器直接 `iretq`），在那种上下文里终止
   一个进程会把中断帧永久留在内核栈上，之后任何切到该线程的动作都会"从一帧
   异常现场里返回"，栈立刻错乱。代价写在上面第 6 节里。
2. **异步只置位**：IRQ 里调 `signal_send` 只把 `sig_pending` 的某一位置 1，
   不做任何动作。真正的动作（终止进程 / 改 rip）全部发生在投递点。
3. **`SIGKILL` / `SIGSEGV` 不查表**：不读处理函数表、也不读忽略表，直接终止。
   "不可捕获"是这样实现的，不是靠用户态自觉。
4. **用户处理函数的返回走一个只读跳板页**：在 `REYNUX_SIGTRAMP_VA` 映射一页
   只读可执行页（`VMO_PHYS`，用户能执行不能改写），里面是
   `mov rax,SYS_SIGRETURN; syscall; ud2`。处理函数 `ret` 之后落进跳板，
   内核从用户栈上的信号帧恢复现场。

**第一版在这里踩了一个只靠读代码看不出来的坑**：跳板第一个版本把 imm32 写在
页偏移 12（`((u32*)kva)[3] = SYS_SIGRETURN`），而 `mov rax,imm32` 的立即数
在**指令偏移 3**。字节序列"看起来"完全正确，症状却是处理函数跑完返回时
带着 `rax=0` 进 syscall → 内核回 `ENOSYS` → 顺序执行到 `ud2` → 用户态 `#UD`。
修法是把跳板改成**按顺序拼字节**，立即数跟在哪儿就写哪儿，并断言拼出的长度
等于预期值 —— 从此没有"偏移常量"这个可以写错的东西。

#### 顺带修掉：用户态异常会让整个内核 panic

`isr_dispatch` 原来对**所有**异常一律 `dump_frame` + `panic`。也就是说用户程序
执行一条 `ud2`、或者解引用一个空指针，整台机器就停死，屏幕上一屏 dump。
而"用户程序写错了"和"内核有 bug"这两件性质完全不同的事，表现形式一模一样 ——
这是最坏的一种诊断体验。

做法是**改写 iretq 帧**，而不是在异常处理函数里直接 `process_exit`（原因同上面
第 1 条：ISR 返回路径不做内核栈切换，从异常里调 `schedule()` 会把帧永久留在
栈上）：

```
用户态异常 (cs & 3) ─────────► rip ← 跳板页的"退出桩"（mov rax,SYS_EXIT; syscall）
                               rdi ← 128 + signo
内核态异常 (cs & 3 == 0) ────► 保持原样 dump_frame + panic（这才是内核 bug）
```

用同一个跳板页的第二段桩（偏移 16）是刻意的：退出桩**不需要用户栈**
（`syscall` 只把 rip/rflags 存进 rcx/r11），所以哪怕用户是"栈指针也坏了"
才崩的，这条路照样走得通。

两个细节值得记下来：

* **向量号不直接当退出码**。x86 的 `#PF` 是向量 14，但 Unix 上段错误的
  `$?` 是 **139**（128+SIGSEGV=11）。差一位数字就足够让人误以为内核挂了。
  所以有一张向量→POSIX 信号的映射表：`#DE/#MF/#XM→SIGFPE`、`#UD→SIGILL`、
  `#GP/#PF→SIGSEGV`、`#AC→SIGBUS`。
* **防活锁**：如果崩的**就是跳板页自己**（只可能是地址空间已经坏了），
  再改写一次帧只会让 CPU 回到同一地址、再崩一次 —— 无输出的死循环，
  比 panic 还难查。所以跳板页内的异常直接放行给 panic。

#### 8.2 信号与异常的验收证据（2026-09-24 实测）

真机（BIOS + 光驱 + 命名管道串口，`tools/_sig_test.py`，**20/20 通过**）：

```
sigcatch: ready pid=9
sigcatch: install SIGINT->handler old=0, SIGUSR1->handler old=0
sigcatch: caught SIGUSR1 #1 (sig=10)          ← 自投信号走用户处理函数
sigcatch: after self-kill, usr_count=1        ← 处理函数返回后控制流接上了
.1.2.3.4.5.6.7.8.9.10  [alive: int=0 usr=1 ticks_after_handler=0]
sigcatch: caught SIGINT #1 (sig=2)            ← Ctrl+C 走用户处理函数
sigcatch: caught SIGINT #2 (sig=2)
sigcatch: SIGINT -> SIG_DFL (下次 Ctrl+C 应当终止本进程)
.13.14.15.16.17.18.19.20  [alive: int=2 usr=1 ticks_after_handler=10]
root@reyai:~#                                 ← 第 3 次 Ctrl+C 按默认动作终止，提示符回来
crash pf
[reynux] pid 13: 用户态异常 int=14(sig 11) rip=0x000000400057 -> 终止
pf=139                                        ← #PF → 128+SIGSEGV
crash ud
[reynux] pid 15: 用户态异常 int=6(sig 4) rip=0x000000400042 -> 终止
ud=132                                        ← #UD → 128+SIGILL
```

用户真机配置（**x64 UEFI** + `sata0:1` 光驱 + `scsi0:0` LSI SAS，
`tools/_real_accept.py`，**7/7 通过**）：

```
1. x64 UEFI 固件加载 BOOTX64.EFI 并走到 login:       OK
2. 横幅是 ReyaiOS 8.2                                OK
3. root/reyai 登录成功、拿到 shell 提示符             OK
4. `yes` 被 Ctrl+C 停住（用户报的 bug）  — 刷屏 4753 个 y；停住后新增 124 个   OK
5a. kill -l 列出信号表                               OK
5b. kill 99999 报 no such process                    OK
6a. shell 仍正常（echo 有回显）                      OK
vmware.log CLIHLT/CPU-disabled 事件: 无
```

第四项是本轮工作的**唯一目的**：同一个 `yes`、同一次 Ctrl+C，现在是"刷屏
4753 个 y 之后停住"，而不是"刷到天荒地老"。`tools/_yes_repro.py` 保留着
修复前复现这个 bug 的脚本，两个脚本对着看就是完整的前后对照。

## 4. 软件包与安装

包格式 `.rpkg` 就是**一个 POSIX ustar 归档**：

```
reyai-pkg          元数据（name/version/summary/description/depends/author/arch）
files/<路径>        安装时映射到 /<路径>
```

选 tar 而不是自造二进制容器的理由很直接：包必须**可检查**。`tar tf x.rpkg`
就能看内容，用户不必相信实现者的话。initrd 那边吃过一次反例（手写 tar 头
校验和算错，产物连标准工具都读不了），不再犯第二次。

```
pkg repo              列出仓库内容
pkg install calc      安装（自动装依赖、失败自动回滚）
pkg list              已安装清单
pkg verify            逐文件检查完整性
pkg remove calc       卸载
```

### 关于持久化：一个必须讲清楚的事实

**运行时安装的软件活不过重启。** ReyaiOS 的内核只有一个内存文件系统
（ramfs），没有块设备层、没有可写的磁盘文件系统。`pkg install` 写进去的
东西在内存里，关机即消失。

这不是 pkg 的实现缺陷，是存储模型的直接结果。所以：

* 每次 `pkg install` 结束都会把这句告示打在屏幕上（不是藏在文档里）；
* 想要"开箱即带"，用构建期预装 —— **这是唯一真正持久的路径**：

```bash
python build_reyai.py --preinstall base64,calc,hangman
```

预装做的是 pkg 安装时做的同一件事（载荷落盘 + 数据库记录 + world 清单），
只不过发生在制作镜像的时候。

## 5. 三个全屏应用

| 应用 | 说明 |
|---|---|
| `fm` | 文件管理器：浏览/进入/查看/新建/改名/复制/移动/删除/属性/跳转，多列或长格式列表 |
| `notepad` | 记事本：逐行动态缓冲、光标移动、插入/删除/拆行/并行、水平滚动、Ctrl+S 保存、未保存退出需确认 |
| `term` | 终端：会话控制台，输出留在回看缓冲里（PgUp/PgDn 可翻），`cd` 由终端自己处理 |

`term` **不是**终端模拟器，这一点写在它自己的帮助里：内核没有伪终端（pty）
也没有 `poll/select`，既无法把一个交互式子 shell 塞进子进程再代理，
也无法同时等命令和等输出。所以它采用一个在约束下完全确定的做法 ——
每条命令 fork 一个 `/bin/sh -c`，输出经管道收回来，**等它退出**（`wait`
返回即"命令结束"，不需要任何超时或启发式猜测）。代价是不支持交互式全屏
程序在 term 里启动，这一点也写在它的启动提示里。

## 6. 已知限制（都是设计边界，不是待修的 bug）

* **无持久化存储**：见上一节。整个 `/` 是 ramfs，重启回到镜像初始状态。
* **信号机制的投递点是唯一且明确的**：所有信号只在"系统调用返回用户态之前"
  那一刻投递。后果是 **一个完全不调系统调用的纯计算循环既收不到信号、
  也收不到抢占** —— 这两件事本来就是同一个事实的两面。`sleep` / `read` /
  `wait` 这类会进内核的循环不受影响，日常使用碰不到。见第 3 节。
* **无信号屏蔽字（`sigprocmask`）与 `SIGSTOP/SIGCONT`**：没有屏蔽字，
  所以用"同一个信号在处理函数执行期间被挡住"来替代，防止无限套娃。
* **ramfs 不存权限位与所有者**：所以没有 `chmod`，`ls -l` 的权限列显示为
  占位符，`stat` 会明说"ramfs 不存储权限位"。给一个改不动的东西配一个
  `chmod` 命令，只会让人以为设置生效了。
* **无符号链接/硬链接**：所以没有 `ln`。coreutils 里 `bin/ls` 等 42 个
  名字是**同一个二进制**（busybox 式多调用）复制出来的，不是链接。
* **无 FD 查询接口**：控制台固定按 80×25 处理（内核驱动的就是 VGA 文本
  模式，去"探测"一个查不到的尺寸只会得到猜测值）。
* **口令方案不是生产级**：`sha256("<salt>:<password>")`，没有迭代拉伸。
  承诺的只是不存明文、比对用 constant-time 写法；**挡不住离线暴破**。
  原因同样诚实：内核没有可信时钟、没有熵源，任何"增强"都只是自我安慰。
* **`ln` / `chmod` 缺席是刻意的**：一个会撒谎的工具比没有这个工具
  更糟 —— 用户会以为操作生效了。（`kill` 曾经也在这条里，8.2 补上信号
  机制之后它变成了真工具，从名单里移出。）

## 7. 构建与验证

```bash
python build_reyai.py                       # 产出 img + iso
python tools/verify.py --img reyaios-8.2.img --iso reyaios-8.2.iso
python tools/repro.py                       # 两次全量构建逐字节比对

# 交互链路（提示符驱动：看见哪个提示符才发对应的回答）
python tools/vmlogin.py  --boot cd   --firmware bios \
       --cmds "date,free,ps,ls /bin,help,exit" --out build/_acc_cd.txt
python tools/vmlogin.py  --boot installed --firmware efi \
       --cmds "uname -a,id,exit" --out build/_uefi.txt

# 安装 → 只挂硬盘独立启动（安装结果的最终验收）
python tools/vminstall.py --out build/_inst.txt
python tools/vmlogin.py   --boot installed --out build/_acc_disk.txt

# 总线组合矩阵（9 种接线 × BIOS：ide/sata/scsi/user 各挂光驱与硬盘 + 安装）
python tools/busmatrix.py

# 信号机制 + 用户态异常（需要先出带验收程序的调试构建）
REYNUX_TESTS=1 python build_reyai.py
cp build/reyaios-8.2.iso D:/reynuxvm/sig.iso
python tools/_sig_test.py                   # 20 项，真机 BIOS+光驱+管道串口

# 交付 ISO 在**用户真机配置**上验收（克隆后再改，源 VM 零改动）
python tools/_real_accept.py                # 7 项，x64 UEFI + sata 光驱 + LSI SAS
```

**顺序不能反的几条**：`REYNUX_TESTS=1` 的调试构建和交付构建共用同一个
`initrd.tar`，所以跑完验收**必须重出一次不带该变量的交付构建**，否则交付
ISO 里会混进 `sigcatch` / `crash`。这条纪律现在由 `verify.py` 的第 9 项
（交付纯净性）把关 —— 调试构建跑 verify 会以退出码 1 失败，这是刻意的。

三条独立的证据链：

1. **静态结构** —— `tools/verify.py` 逐字段校验 MBR/GPT/REYNUX 头/ESP/FAT/
   PE32+/ISO El Torito，并把两条引导映像里的内核与 `build/reynux.bin` 逐字节
   对比。8.2 又加了两组防线：
   * **stage2 的设备无关性**：两个变体都不许再出现 `mov dx,0x1F0` / `0x170`
     之类的端口常量，必须有 INT 13h 扩展读（`B4 42` + 多次 `CD 13`）与
     GDT `0x28`（16 位代码段 D=0），源码里每个 `hlt` 前面必须有 `sti`
     （这条只能查源码：`EB F4`（`jmp short`）也含 `F4`，扫机器码会误报）。
   * **版本标识一致性**：三处版本号相同、源码无旧版本残留、`build/etc/issue`
     与 `tools/banner.py` 的输出逐字节相同。
   **100 项全过**。
2. **宿主仿真** —— `tests/host/` 把 `kernel/pmm.c` 原封不动编到宿主上跑，
   核对 256GB / 512GB 内存布局的关键不变量（位图放进低 1GB、引用计数表覆盖
   全部页、可用内存与 memtop 的差值只来自低 1MB 与 3–4GB 空洞）。
3. **真机（VMware）** —— 见下面的启动矩阵；串口接命名管道后即为完整的交互
   终端（本机没有键鼠注入通道，串口就是键盘），可以无人值守地走完
   "登录 → 执行命令 → 退出 → 回到登录提示"。

无头自检：`python build_reyai.py --test-rc` 会额外写入 `/etc/rc`，开机后**真的
走一遍认证**（`root` / `reyai`）再以该用户跑 `/etc/rc.session`，脚本覆盖
身份 / 内核 / 文件工具 / 管道重定向 / 包管理 / 退出码六大块。
**注意 `/etc/rc` 绕过终端读路径**（凭证直接来自文件），所以它绿**不能**代表
"键盘能输入" —— 交互链必须用 `tools/vmlogin.py` 单独验一遍，这正是上面那个
并发缺陷曾经长期隐藏的地方。

诊断构建：`REYNUX_TTY_TRACE=1 python build_reyai.py` 会把用户态终端读路径的
每一步（每次 read 拿到的字节的十六进制）打到串口，交付构建里没有这段代码。
改 `-D` 开关后**必须**重编 —— 增量判断只看 mtime，构建脚本为此维护了一个
编译标志戳 `build/.uccflags`，标志变了就全量重编用户空间。

### 启动矩阵（2026-09-23 实测，全部跑到登录并执行命令后注销）

| 路径 | 状态 | 证据 |
|---|---|---|
| 光盘 / BIOS | ✅ | `vmlogin.py --boot cd` 7 条命令全过，12.9s |
| 光盘 / UEFI | ✅ | `vmlogin.py --boot cd --firmware efi` 26.2s |
| 硬盘(安装产物) / BIOS | ✅ | 装盘后**不挂光驱**启动，`--boot installed` 11.5s |
| 硬盘(安装产物) / UEFI | ✅ | 用安装程序写下的 ESP 引导，22.7s |
| 硬盘(构建 img) / BIOS | ✅ | `--boot disk`，9.8s |
| 硬盘(构建 img) / UEFI | ✅ | `--boot disk --firmware efi`，22.0s |

ISO/BIOS 这条**曾经是坏的**，当时的记录是"串口一个字节都没有、客户机随后被
VMware 判成'已禁用 CPU'"，并归因于旧 `mkiso.py` 把内核**和 initrd 一起**塞进
了 El Torito 映像、`biosboot.img` 涨到 3.1MB 而超出无仿真模式的载入窗口
（`0xA0000 - 0x7C00 ≈ 609KB`）。缩短引导映像这个**修法是对的**，但那句
症状描述与归因**后来被受控实验推翻了一半**，见下面"一次实验纠正了两条结论"。

现在的做法是让 `biosboot.img` 只装 **stage2(8192B) + 镜像头(512B) = 8704B**，
内核与 initrd 留在光盘上由 stage2 按镜像头里的 CD LBA 自己读 —— 代价是需要
一次从光盘读内核的路径（stage2 里已经打通），换来引导映像重新落回载入窗口内。
`tools/verify.py` 对这条路径的校验也相应改成了"按头里的 CD LBA 回光盘定位内核"
（原来写死了"0x2200 起就是内核"的旧布局，改布局后会**误报失败**）。

### 一次实验纠正了两条结论

**① 超出载入窗口的症状不是"串口一字不发"。**
`tools/_exp_eltorito_window.py` 做了对照：拿**真实的那一份**引导映像，只把它撑到
3.1MB（旧布局的实际大小）再重打光盘，其余参数不动。结果固件**照样加载并执行**
了它 —— 串口出了 41 字节，`vmware.log` 里**没有任何** CLIHLT 事件：

```
D:70zrHzrHBRpH!Rg~NIX: bad image header
```

注意这串是**乱的**：正常应当是 `D:9Fzr!REYNUX: bad image header`，而这里连
驱动器号都读成了 `0x70`（真实值 `0x9F`）。也就是说"超载入窗口"的真实后果是
**读到的内容不完整/不可信**，而不是"固件拒绝加载"。把它缩回窗口内依然是必须的，
但"一字不发 + 被禁用 CPU"这个描述对不上实测。

**② "已禁用 CPU" 的真凶：介质挂在了引导器认不出的总线上。**
用户实机（VMware 里那台 `ReyaiOS8.1（ReyNux1.0）`）上电约 1.3 秒就弹
"此客户机系统已禁用 CPU"，`vmware.log` 里只有一行 `VMAutomation_HandleCLIHLTEvent`
（vcpu-0）。`tools/_exp_cd_bus.py` 用**同一份交付 ISO**、只改光驱接线做对照：

| 光驱接线 | 串口输出 | CLIHLT 事件 |
|---|---|---|
| `ide1:0`（传统 ATA；测试脚本一贯的接法） | 1747 字节，跑到 `reyai login:` | 0 条 |
| `sata0:1`（AHCI；用户实机接法） | 76 字节：`REYNUX: no ATAPI CD-ROM on secondary master (ISO/BIOS path)` | **4 条** |

根因：`stage2` 的载荷读取把端口写死成传统 ATA —— 光盘走 secondary master
（`0x170`），硬盘走 primary master（`0x1F0`）。那台机器把光驱挂在 `sata0:1`
（AHCI，走 MMIO 命令队列）、硬盘挂在 `scsi0:0`（LSI SAS），两条路都**不在**这
两个端口上，于是 stage2 读不到任何载荷 → 打印原因 → 停住。**而当时那个收尾是
裸 `hlt`、此刻 IF=0** —— VMware 正是把这个组合解释成"客户机主动禁用了 CPU"，
弹窗盖住了屏幕上真正的原因。

结论（8.1 当时的记录）：换 IDE 接线即可正常启动。根治要把 stage2 的读盘改成
"实模式 INT 13h 读到低内存暂存区 + 保护模式 `rep movsd` 搬到终址"，这样 BIOS
能引导的任何介质（AHCI / SCSI / USB）都能读。**8.2 已经这么做了**，见下面的
「8.2：把载荷读取做成设备无关」。

这里还有一条方法论上的教训，比修复本身更值得记住：

> **测试接法与被测假设同构时，测试等于没测。** 原来所有自动化测试都把光驱挂
> `ide1:0`（`tools/vmtest.py` 的默认接法），恰好就是"端口 0x170 成立"的那种
> 接法，所以 8.1 一路全绿。`tools/busmatrix.py` 因此把"介质挂在哪条总线"当成
> **被测变量**，而不是背景条件。

### 8.2：把载荷读取做成设备无关

改动集中在 `boot/stage2.asm`（另删掉两段硬编码代码）：

* **读** —— 全部改走 BIOS 的 `INT 13h` 扩展读（`AH=42h`）。BIOS 在内部把
  IDE / SATA-AHCI / SCSI / USB 抽象成同一个设备号，引导器不需要知道介质挂在
  哪条总线上。`AH=48h` 顺便问一次每扇区字节数（光盘 `0x0800` = 2048、
  磁盘 `0x0200` = 512）并用它决定 LBA 步进；答案不是 2 的幂或为 0 时退回
  编译期默认值（光盘 11 / 磁盘 9）。
* **搬** —— `INT 13h` 只能写进 1MB 以下（实模式物理上限约 `0x10FFEF`），
  而内核要落在 1MB、initrd 要落在 8MB。所以一次读 32 扇区（光盘 64KB /
  磁盘 16KB）到 `0x20000` 的 64KB 暂存区，再用保护模式 `rep movsd` 搬到终址，
  然后回实模式读下一块。32 扇区是上限的折中：不撞部分 BIOS 的 127 扇区限制，
  64KB 传输从 `0x20000` 起也不跨 64KB 边界。
* **删** —— `ata_read`（`0x1F0` LBA28 PIO）、`atapi_load_payload` 及其
  `atapi_read_run` / `atapi_read_sector_probe` / `atapi_wait_*`（`0x170`），
  以及只在保护模式里用的 `fail32` / `vga_puts32`。删掉之后所有失败路径都回到
  实模式的 `fail16`（同时写串口和 VGA），而且两个变体都稳定压在 4096 字节内。

**回实模式的顺序是这套方案唯一的雷区**，四个坑全是真机实测踩出来的
（探针脚本 `tools/_exp_int13/probe_*.asm`，参考实现 `probe_final.asm`）：

| 坑 | 现象 | 正确做法 |
|---|---|---|
| (a) `CS.D` 残留 | 清 `CR0.PE` 后 `jmp 0x0000:xxx` 回实模式，`CS.D` **仍为 1**；后续 16 位编码全部错位 —— `B8 34 12`(`mov ax,0x1234`) 被念成 `B8 34 12 B0 56`（`mov eax,0x56B01234`） | **清 PE 之前**先 `jmp 0x28:xxx` 换到 16 位代码段（GDT `0x28`，D=0） |
| (b) `CS` 选择子残留 | 只做 (a) 还不够：选择子停在 `0x0028`，BIOS 的 `int 13h` 处理程序 `iret` 回来时把它当成实模式段基址 `0x280`，"返回"到错误地址 → **第二次调 `INT 13h` 必卡死** | 清 PE 之后再远跳一次 `jmp 0x0000:xxx` 把选择子归零（D 位不受影响） |
| (c) A20 未开 | 写 1MB 回绕到 0，`rep movsd` 把自己的代码覆盖掉（表现为刚打完面包屑就静默） | 动手前先开 A20（`INT 15h/2401` + 端口 `0x92`） |
| (d) 段寄存器未清零 | 保护模式留下的 `DS/ES = 0x10`，在实模式里是基址 `0x100`，后面每个 `[变量]` 都偏 0x100 字节 —— 而且读写依然"自洽"，**不会报错** | 回到实模式后立刻 `xor ax,ax` 清 `ds/es/fs/gs` |

两条被实测否掉的方案也记在这里，免得有人再走一遍：

* **`INT 15h AH=87h`（Move Extended Memory Block）** —— 第一次调用返回成功
  （`CF=0`），第二次"从 1MB 以上读"直接挂死，拿不到任何错误码。
* **只靠 `sgdt`/`lgdt` 恢复 GDT** —— 对 (b) 完全无效：GDT 本身没坏，
  坏的是 `CS` 里的选择子。

顺带修掉一个**只有真机截图才看得见**的版本漂移：开机横幅的 ASCII-art 里版本
号是按「数字 空格 点 空格 数字」排开的，而机械替换只认连续写法，于是
8.2 的横幅上仍印着旧版号。现在那行由 `version` 参数生成
（`" ".join("8.2")`），并且 `tools/verify.py` 会把这种「空格分隔的旧版号」
形态列为残留 —— 否则这条漂移下次还会重演一遍。

#### 8.2 的验收证据

| 验收项 | 结果 | 证据落点 |
|---|---|---|
| 结构校验 `tools/verify.py` | **100 项 0 失败** | 新增 `v_stage2()`（禁用端口编码不得出现、`B4 42`+`CD 13` 必须在、GDT `0x28` = `ffff0000009a8f00`、`FB F4` 必须在）与 `v_version()`（三处版本号一致 + 旧版号残留扫描 + `/etc/issue` 与 `banner.py` 逐字节一致） |
| 接线矩阵 `tools/busmatrix.py` | **9/9 PASS**，每例 `CLIHLT` = 0 | `ide` / `sata` / `scsi` / `user` × `光盘` / `硬盘`，另加 `user-inst` |
| 用户真机**克隆**（逐字节复刻 vmx+盘） | 走到 `reyai login:` | `D:\reynuxvm\user_real\serial.log` |
| 用户真机**本体**（VMware 在用户目录里那台） | 走到 `reyai login:` | `D:\reynuxvm\real_serial.log` |

真机的 `vmware.log` 里 `VMAutomation_HandleCLIHLTEvent` / `msg.monitorevent.halt` /
`has been disabled` 三条特征**全部归零** —— 也就是说"客户机操作系统已禁用 CPU"
这个弹窗的成因在这台机器上已经消失。

顺带修了一个**会让 8.2 看起来像回归**的工具链问题：`tools/verify.py` 原本把被校验
的文件名硬编码成 `reynux.img`（`build.py` 的纯内核产物，带 40KB stub initrd），
而 `build.py` → `build_reyai.py` 顺序跑完之后 `build/initrd.tar` 会被换成 3MB 的
真发行版，于是不带参数跑 verify 必然报"initrd 内容与 initrd.tar 不一致"。
现在改成自动探测：`build/reyaios-<版本>.img` 存在就优先校验发行版产物。

### 引导器失败路径的收尾：`hlt` 之前必须有 `sti`，或者干脆别 `hlt`

引导失败时"留下是什么失败了"远比"停住"重要，而裸 `hlt`（IF=0）会把这件事变成
一句和真因无关的 VMware 弹窗。三处收尾都改了 —— `tools/_chk_halt_fix.py`
从**交付产物**里按机器码核对（`fb f4 eb fc` / `eb fe`）：

| 位置 | 环境 | 改法 |
|---|---|---|
| `boot/mbr.asm` `.halt` | 实模式，BIOS IVT 完好 | `sti; hlt`（IRQ 仍由 BIOS 处理） |
| `boot/stage2.asm` `fail16` | 实模式 | `sti; hlt` |
| ~~`boot/stage2.asm` `fail32`~~ | 32 位保护模式，**还没装 IDT** | **8.2 已整体删除**：载荷读取搬回实模式之后，引导器不再有"在保护模式里失败"的路径（剩下的 `entry32` 只做开长模式，失败无从报告）。所有失败都收敛到 `fail16` |

`fail32` 当时另外把失败文本写进了 **VGA 文本缓冲**（`0xB8000` 倒数两行，
红底白字，`tools/_chk_stage2_vga.py` 校验立即数 `0xB8E60` / `0xB8F00` 在交付的
stage2 里）。那个脚本随 `fail32` 一起作废了 —— **不是**因为 VGA 上报被砍掉：
`fail16` 本来就用 BIOS `int 10h` 同时往串口和屏幕写（见 `boot/stage2.asm`
`fail16` 上方注释），比手写 `0xB8000` 偏移更稳（不用自己管滚动和光标位置）。
`tools/verify.py` 现在以"源码里每个 `hlt` 前必须有 `sti`"来接替这条防线，
覆盖范围比原来那个立即数检查更广。

为什么当初非要把失败信息弄到屏幕上：用户那台虚拟机的串口接的是 thinprint
（`serial0.fileType = "thinprint"`），屏幕上原本一个字都没有，只有 VMware
那句和真因无关的弹窗。**注意：VGA 这一路的屏幕效果仍未取得运行时证据**
（本机没装 VMware Tools，`vmrun captureScreen` 不可用），目前实测的是串口侧
和"CLIHLT 事件归零"。

## 8. 无头测试的三个坑（写在工具注释里）

* **命名管道必须用重叠 I/O**。以同步方式打开的句柄上，读线程那个阻塞的
  `ReadFile` 会一直占着唯一的 I/O 槽位，主线程的 `WriteFile` 直接返回
  `ERROR_NO_DATA(232)`「管道正在被关闭」—— 看起来像对端关了管道，实际是
  "这个句柄同时只能有一个操作排队"。症状极具误导性：**能读到 guest 输出，
  一个字节也送不进去**。
* **收尾必须先关管道再关虚拟机**。VMware 的串口管道服务端要等客户端断开
  才随 VM 退出；反过来先调 `vmrun stop` 的话，stop 在等 VM 退出、VM 在等
  我们松手，循环等待，实测卡 5 分钟以上且看不到任何提示。
* **交互链必须"按提示符驱动"，不能按固定间隔发**。`tools/vmserial.py` 那种
  `--send-after 4 --gap 0.2` 的写法只适合"每步耗时相近"的场景；用在登录上，
  一串 `root\n reyai\n date\n` 里只要有一行走早或走晚，字符就会被**上一个
  提示符**读走 —— 成品是"用户名字段很正常、口令字段全空、之后每行错位一格"，
  和真正的认证失败长得一模一样。`tools/vmlogin.py` / `tools/vminstall.py`
  的规则是硬的：**看见哪个提示符，才发对应的回答**，并且在等到 shell 提示符
  之前一旦看到 `Login incorrect` 就立刻判失败（否则剩下的输入会被逐个当成
  用户名消费掉，转录看着"每步都有反应"，实际一次都没登录成功）。

  > 这条是**上一轮排查里最贵的教训**：先怀疑时序、把间隔从 0.2 秒调到 4 秒、
  > 又换光盘启动与硬盘启动对照，全都失败 —— 因为真因根本不在主机这一侧，
  > 而在客户机输入流被内核自己污染（见 §3 的串口轮询竞争）。驱动方式规范化
  > 只是让"信号"变干净，让那条字节级证据浮出来。
