; ============================================================================
; ReyNux Kernel — BIOS stage2（自研引导第二级，LBA 2049，加载至 0x7E00）
;
; 流程（两个变体**完全一致**；8.2 起不再按介质所在总线分叉）：
;   [16位] 读镜像头 → E820 内存图 → 扫描 RSDP → A20
;          → load_payload：INT 13h 读一块到 64KB 暂存区 → 保护模式 rep movsd
;            搬到终址 → 回实模式读下一块（内核 → 1MB，initrd → 8MB）
;          → 构建初始页表 → 进 32 位
;   [32位] 开长模式
;   [64位] RDI=bootinfo(HHDM)，跳内核固定入口 REYNUX_KERNEL_VMA
;
; 8.2 的核心改动：载荷读取改成 **BIOS INT 13h 扩展读**。
;   8.1 把"从哪读"硬编码死了：光盘当 secondary master 上的 ATAPI（端口 0x170），
;   磁盘当 primary master 上的 ATA（0x1F0）。虚拟机只要换一种挂法就会失败，
;   而且失败路径处在保护模式里 —— VMware 直接报"客户机操作系统已禁用 CPU"，
;   现场除了一句话什么都没有。用户那台 ReyaiOS8.2 虚拟机正是
;   光盘挂 sata0:1（AHCI）、磁盘挂 scsi0:0（LSI SAS），两条路都撞上。
;   INT 13h 是 BIOS 提供的**总线无关**抽象：IDE / SATA-AHCI / SCSI / USB
;   都是同一个设备号。实测同一张光盘在 ide1:0 与 sata0:1 上，
;   INT 13h 读同一 LBA 的结果逐字节相同（tools/_exp_int13/probe_final.asm）。
;
; 注意：内核入口固定为链接基址（.text.boot 位于最前），loader 无需解析
;       entry 字段；镜像头的 entry 仅作校验。
; ============================================================================

BITS 16
%ifdef REYNUX_ISO
; ISO 变体：boot image 里**只有 stage2 与镜像头**，随 El Torito 无仿真引导
; 直接载入 0x7C00。
;
; 为什么不能把内核/initrd 内嵌进 boot image：
;   内核 285KB + initrd 3MB ≈ 3.3MB，而 El Torito 无仿真的载入窗口是
;   0xA0000-0x7C00 = 609KB。超窗的直接后果是**固件根本没把映像载进内存**，
;   现象是屏幕停在 ROM 起始光标、串口零字节 —— 完全看不出是哪一步失败的。
;   （实测：--iso --firmware bios 得 0 字节，磁盘路径 3513 字节。）
;
; 关于"实模式 INT 13h 读光盘"的**更正**（8.1 在这里下过错误结论）：
;   8.1 断言"INT 13h 扩展读在光盘上不能用"，理由是"实模式物理上限约
;   0x10FFEF，而内核目标地址是 0x100000，跨 1MB 的传输会静默挂死"。
;   前半句（跨 1MB 的传输确实不行）是**对的**；但由此推出"INT 13h 不能用"
;   是错的 —— 只要传输的入口和出口都在 1MB 以下就够了。8.2 的做法：
;     INT 13h 读到 0x20000 的 64KB 暂存区（不跨 1MB），再用保护模式
;     rep movsd 搬到 1MB / 8MB。既拿到 INT 13h 的设备无关性，
;     又绕开实模式地址上限。
;   实测（tools/_exp_int13/probe_final.asm）：
;     * fn 48h 报告光盘每扇区 0x0800 = 2048 字节；
;     * 读 LBA 16/17/18 到暂存区再搬到 1MB，逐双字比对 0 处不符；
;     * ide1:0 与 sata0:1 两种挂法串口输出**完全一致**。
;   代价是多一次保护模式往返，而那次往返的指令顺序有讲究 —— 见 load_payload。
ORG 0x7C00
%define HDR_PHYS        (0x7C00 + 0x2000)   ; 镜像头在 boot image 内偏移 0x2000
%else
ORG 0x7E00
%define HDR_PHYS        0x5000      ; 镜像头缓冲（由 MBR 之后从磁盘读入）
%endif

; 注意：-f bin 下**文件偏移 0 就是入口**（MBR 跳 0x7E00）。%include 必须放在
; entry16 代码之后，否则偏移 0 处会变成被 include 的第一个例程。

%define BOOTINFO_PHYS   0x60000
%define PML4_PHYS       0x90000
%define PDPT_HHDM_PHYS  0x91000
%define PDPT_KERN_PHYS  0x92000
%define PD_HHDM_PHYS    0x93000
%define PD_KERN_PHYS    0x94000
%define HHDM_BASE       0xFFFF800000000000
%define KERNEL_VMA      0xFFFFFFFF80100000

%define HDR_KERNEL_LBA      0x0C    ; reynux_img_hdr 字段偏移
%define HDR_KERNEL_SECTORS  0x10
%define HDR_INITRD_LBA      0x14
%define HDR_INITRD_SECTORS  0x18
%define HDR_LOAD_PHYS       0x28

; bootinfo 字段偏移（与 include/reynux/bootinfo.h 同步）
%define BI_FLAGS        0x10
%define BI_KPHYS        0x18
%define BI_KSIZE        0x20
%define BI_INITRD       0x28
%define BI_INITRD_SZ    0x30
%define BI_RSDP         0x38
%define BI_LAPIC        0x40
%define BI_MM_COUNT     0x48
%define BI_FB_PHYS      0x50
%define BI_FB_SIZE      0x58
%define BI_FB_W         0x60
%define BI_FB_H         0x64
%define BI_FB_PITCH     0x68
%define BI_FB_FMT       0x6C
%define BI_MM_ENTRIES   0x70        ; 每项 24 字节（帧缓冲字段插在 memmap 之前）

; ---- VBE 缓冲区（实模式，必须避开 bootinfo 0x60000 与镜像头 0x5000）----
%define VBE_INFO        0x1000      ; VbeInfoBlock（512 字节）
%define VBE_MODE        0x1200      ; ModeInfoBlock（256 字节）
; 归一后的像素格式，与 include/reynux/bootinfo.h 的 REYNUX_FB_* 一致。
;
; 命名规则（容易看反，写清楚）：**名字描述内存里字节由低到高的顺序**。
;   FB_FMT_RGBX(0) → 内存字节 R,G,B,X → 32 位小端值 0x00BBGGRR（低字节红）
;   FB_FMT_BGRX(1) → 内存字节 B,G,R,X → 32 位小端值 0x00RRGGBB（低字节蓝）
;
; 这里**不能写死**。曾经写死成 RGBX，理由是"VBE 的 32bpp 一定是 B,G,R,X"，
; 那恰好把名字和字节序搞反了：VBE 直彩色 32bpp 的标准布局是
; RedFieldPosition=16（红在高位），也就是 **BGRX**。写死 0 的后果是内核与
; 用户态把红蓝通道对调 —— 蓝色标题栏会显示成橙色，而且只看灰度界面时
; 完全发现不了。正确做法是 SetMode 之后回读模式信息里的 RedFieldPosition：
;   0  → 红在低字节 → RGBX(0)
;   16 → 红在高字节 → BGRX(1)
%define FB_FMT_RGBX     0
%define FB_FMT_BGRX     1

entry16:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    cld
    mov [boot_drive], dl

    ; 串口只在 MBR 里 init 过一次；这里再 init 一遍，让 stage2 能单独调试
    ; （直接由别的 loader 跳进来时端口状态未知）。'D' = stage2 入口。
    call serial_init
    mov al, 'D'
    call serial_putc16
    mov al, ':'
    call serial_putc16
    mov al, [boot_drive]
    call serial_puthex8                 ; 打印启动驱动器号（应为 80）

    ; ---- 清零 bootinfo 区（0x60000..0x61000）---------------------------
    mov di, 0x0000
    mov ax, 0x6000
    mov es, ax
    xor eax, eax
    mov cx, 0x800
    rep stosw
    xor ax, ax
    mov es, ax
    mov al, 'z'                                 ; bootinfo 区已清零
    call serial_putc16

    ; ---- 读镜像头（LBA 2048，1 扇区）到 0x5000 ------------------------
%ifdef REYNUX_ISO
    ; ISO 变体：头已经在 boot image 内（El Torito 已把 boot image 载入），
    ; 无需 I/O。头里的 kernel/initrd LBA 字段语义是「**光盘绝对 LBA**，
    ; 2048 字节扇区」—— 由 mkiso.py 填好，见那里的说明。
    mov al, 'r'
    call serial_putc16
%else
    ; 段:偏移必须**分解**开：线性地址 = seg*16 + off。旧代码把 off 设成
    ; HDR_PHYS 低 16 位（0x5000）、seg 又设成 HDR_PHYS>>4（0x0500），
    ; 两者叠加成 0x0500*16 + 0x5000 = 0xA000 —— 头确实读进来了，但落在
    ; 0xA000，而后面用 DS:0x5000 比 magic，比到的是垃圾，于是永远
    ; "bad image header"。正确写法是 off = 低 4 位、seg = 高 12 位。
    mov word [dap_off], HDR_PHYS & 0x0F
    mov word [dap_seg], HDR_PHYS >> 4
    mov word [dap_sect], 1
    mov dword [dap_lba], 2048
    call int13_read
    mov al, 'r'                                 ; LBA2048 读成功
    call serial_putc16
%endif
    mov si, HDR_PHYS
    mov di, img_magic
    mov cx, 8
    repe cmpsb
    jne entry16_bad_hdr
    mov al, 'H'
    call serial_putc16

    ; ---- E820 → bootinfo.memmap ---------------------------------------
    ; 注意：实模式下 [绝对地址] 只能寻址 16 位（<64KB），而 bootinfo 在
    ; 0x60000。必须用段基址寻址（ES=0x6000 + 16 位偏移），否则 NASM 会
    ; 截断位移，数据被写到中断向量表上。
    xor ebx, ebx
    xor bp, bp
    mov word [e820_di], BI_MM_ENTRIES
.e820_loop:
    mov ax, 0x6000
    mov es, ax
    mov di, [e820_di]
    mov eax, 0xE820
    mov edx, 0x534D4150       ; 'SMAP'
    mov ecx, 24
    int 0x15
    jc  .e820_done
    cmp eax, 0x534D4150
    jne .e820_done
    add word [e820_di], 24    ; BIOS 已把 24 字节写到 ES:DI
    inc bp
    cmp bp, 64
    jae .e820_done            ; 上限保护（bootinfo 区共 4KB）
    test ebx, ebx
    jnz .e820_loop
.e820_done:
    mov ax, 0x6000
    mov es, ax
    mov [es:BI_MM_COUNT], bp
    mov al, 'E'
    call serial_putc16

    ; ---- bootinfo 固定字段（ES = 0x6000）--------------------------------
    xor di, di
    mov si, bi_magic_str
    mov cx, 8
.fix_loop:
    lodsb
    stosb
    loop .fix_loop
    mov dword [es:0x08], 2                  ; version（2 = 含帧缓冲字段）
    mov dword [es:0x0C], 0
    mov dword [es:BI_FLAGS], 1              ; REYNUX_BOOT_FROM_BIOS
    mov dword [es:BI_FLAGS + 4], 0
    mov eax, [HDR_PHYS + HDR_LOAD_PHYS]
    mov [es:BI_KPHYS], eax
    mov dword [es:BI_KPHYS + 4], 0
    mov eax, [HDR_PHYS + HDR_KERNEL_SECTORS]
    shl eax, 9
    mov [es:BI_KSIZE], eax
    mov dword [es:BI_KSIZE + 4], 0
    cmp dword [HDR_PHYS + HDR_INITRD_SECTORS], 0
    je  .no_initrd
    ; bootinfo 里报的是 initrd **最终**物理地址（8MB）。
    ; ISO 变体会先把它读进低内存暂存区，但 entry32 一定会搬到 8MB
    ; 再跳内核 —— 内核侧不该知道、也不需要知道引导器用了什么中转。
    ; 如果搬运用途的 704KB 暂存区不够（initrd 太大），引导器会直接报错停下，
    ; 所以"bootinfo 说有 initrd"永远意味着"8MB 处那份是完整的"。
    mov dword [es:BI_INITRD], 0x800000
    mov eax, [HDR_PHYS + HDR_INITRD_SECTORS]
    shl eax, 9
    mov [es:BI_INITRD_SZ], eax
    jmp .initrd_done
.no_initrd:
    mov dword [es:BI_INITRD], 0
    mov dword [es:BI_INITRD_SZ], 0
.initrd_done:
    mov dword [es:BI_LAPIC], 0              ; 内核自行读取
    mov dword [es:BI_LAPIC + 4], 0

    mov al, 'B'
    call serial_putc16                 ; bootinfo 固定字段写完
    ; ---- 扫描 RSDP（0xE0000-0xFFFFF，16 字节对齐）----------------------
    mov ax, 0xE000
    mov es, ax
    xor di, di
.scan_off:
    push di
    mov si, rsdp_sig
    mov cx, 8
    repe cmpsb
    pop di
    je .rsdp_found
    add di, 16
    jnz .scan_off
    mov ax, es
    add ax, 0x1000
    test ax, ax
    jz  .rsdp_done
    mov es, ax
    jmp .scan_off
.rsdp_found:
    ; 先把命中地址算出来存到 rsdp_val（此时 ES 是扫描段，不能直接用来写
    ; bootinfo），扫描结束后再统一写入。
    mov eax, es
    shl eax, 4
    movzx edi, di
    add eax, edi
    mov [rsdp_val], eax
.rsdp_done:
    xor ax, ax
    mov es, ax

    mov al, 'R'
    call serial_putc16                 ; RSDP 扫描结束
    ; 写入 bootinfo.rsdp
    mov ax, 0x6000
    mov es, ax
    mov eax, [rsdp_val]
    mov [es:BI_RSDP], eax
    mov dword [es:BI_RSDP + 4], 0
    xor ax, ax
    mov es, ax

    ; ---- A20：BIOS INT15 + fast A20（port 0x92）------------------------
    mov ax, 0x2401
    int 0x15
    in  al, 0x92
    or  al, 2
    and al, 0xFE
    out 0x92, al

    mov al, 'A'
    call serial_putc16                 ; A20 已开

    ; ---- 载荷加载：设备无关（INT 13h + 保护模式搬运）--------------------
    ; 8.2 起内核/initrd 的读取**回到实模式**做，但用的是 BIOS 的 INT 13h，
    ; 而不是硬编码端口的 ATAPI/ATA —— 只有这样才能不管介质挂在哪条总线上。
    ; 这段内部有保护模式往返，所以用"跳进去 / 跳回来"而不是 call/ret，
    ; 细节与踩过的四个坑见 load_payload 上方的长注释。
    jmp load_payload
after_load_payload:
    mov al, 'L'
    call serial_putc16                 ; 载荷已落到最终物理地址

    ; ---- 帧缓冲（VBE）---------------------------------------------------
    ; 放在这里而不是 entry16 靠前的位置：一旦切了图形模式，INT 10h 的文本
    ; 输出（fail16 用的就是它）就没有意义了，所以必须等所有可能失败的
    ; 磁盘动作都做完再切。
    call vbe_setup

    ; ---- bootinfo 固定字段（帧缓冲部分，ES = 0x6000）---------------------
    mov ax, 0x6000
    mov es, ax
    mov eax, [fb_phys]
    mov [es:BI_FB_PHYS], eax
    mov dword [es:BI_FB_PHYS + 4], 0
    mov eax, [fb_size]
    mov [es:BI_FB_SIZE], eax
    mov dword [es:BI_FB_SIZE + 4], 0
    mov eax, [fb_w]
    mov [es:BI_FB_W], eax
    mov eax, [fb_h]
    mov [es:BI_FB_H], eax
    mov eax, [fb_pitch]
    mov [es:BI_FB_PITCH], eax
    mov eax, [fb_fmt]
    mov [es:BI_FB_FMT], eax
    xor ax, ax
    mov es, ax

    ; ---- 构建初始页表 ---------------------------------------------------
    mov di, PML4_PHYS & 0xFFFF
    mov ax, PML4_PHYS >> 4
    mov es, ax
    xor eax, eax
    mov cx, 0x3000                             ; 清 6 页（含 identity PDPT）
    rep stosw

    mov di, 256*8                               ; PML4[256] = PDPT_HHDM
    mov eax, PDPT_HHDM_PHYS | 3
    stosd
    xor eax, eax
    stosd
    mov di, 511*8                               ; PML4[511] = PDPT_KERN
    mov eax, PDPT_KERN_PHYS | 3
    stosd
    xor eax, eax
    stosd
    mov di, 0*8                                 ; PML4[0] = PDPT_IDENT（1GB，过渡用）
    mov eax, 0x95000 | 3
    stosd
    xor eax, eax
    stosd
    mov di, (PDPT_HHDM_PHYS - PML4_PHYS)        ; PDPT_HHDM[0] = PD_HHDM
    mov eax, PD_HHDM_PHYS | 3
    stosd
    xor eax, eax
    stosd
    mov di, (PDPT_KERN_PHYS - PML4_PHYS) + 510*8 ; PDPT_KERN[510] = PD_KERN
    mov eax, PD_KERN_PHYS | 3
    stosd
    xor eax, eax
    stosd
    mov di, (0x95000 - PML4_PHYS)               ; PDPT_IDENT[0] = 1GB 大页
    mov eax, 0x83
    stosd
    xor eax, eax
    stosd

    mov di, (PD_HHDM_PHYS - PML4_PHYS)          ; HHDM: phys 0..1GB，2MB 页
    mov eax, 0x83
    mov cx, 512
.fill_hhdm:
    stosd
    push eax
    xor eax, eax
    stosd
    pop eax
    add eax, 0x200000
    loop .fill_hhdm

    ; 内核区：PML4[511] → PDPT_KERN[510] → PD_KERN[0..7]
    ;   虚拟基址 = 0xFFFFFFFF80000000，覆盖 phys 0..16MB（2MB 大页 ×8）。
    ;   内核入口 0xFFFFFFFF80100000 = 基址 + 1MB，落在 PD_KERN[0] 内，
    ;   所以必须从索引 0 开始填。
    mov di, (PD_KERN_PHYS - PML4_PHYS)          ; PD_KERN[0]
    mov eax, 0x83
    mov cx, 8
.fill_kern:
    stosd
    push eax
    xor eax, eax
    stosd
    pop eax
    add eax, 0x200000
    loop .fill_kern

    mov al, 'T'
    call serial_putc16                 ; 页表构建完成
    xor ax, ax
    mov es, ax

    ; ---- 进入 32 位保护模式（分页未开）----------------------------------
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    and eax, ~(1 << 31)
    or  eax, 1                                 ; PE
    mov cr0, eax
    ; 保护模式跳转用 **32 位代码段**（GDT 的 0x18）。此刻还没进长模式，
    ; 装一个 L=1 的代码段是非法的，所以这里不能用 0x08。
    jmp 0x18:entry32

; 用非局部名字（而不是 `.bad_hdr`）：`.bad_hdr` 的父标签是**离它最近的非局部
; 标签**，而中间插进 `after_load_payload:` 之后父标签就变成了它，导致前面
; `entry16` 里的引用找不到符号（NASM 报 `entry16.bad_hdr not defined`）。
entry16_bad_hdr:
    mov si, msg_badhdr
    jmp fail16

; ===========================================================================
; vbe_setup —— 用 VESA VBE 设一个线性帧缓冲图形模式（**只能在实模式调**）
;
; 目的与 UEFI 路径的 gop_setup 完全一致：给内核一个每像素 3~4 字节的线性
; 帧缓冲。这里只能走 INT 0x10 的 VESA 调用（4F00/4F01/4F02）—— 一进长模式
; 就再也回不到实模式 BIOS 了。
;
; 失败不是致命错误：fb_* 全清零，内核回落 VGA 文本控制台。
; 串口面包屑：'V' = 成功，'v' = 失败。
;
; 缓冲区放在 0x1000 / 0x1200：都低于 stage2 自身（0x7C00/0x7E00）、
; 高于 BDA（0x500），也不碰 bootinfo（0x60000）与镜像头（0x5000）。
;
; 几个必须点：
;   · 每个 INT 10h 之后都要把 DS 复位成 0 —— 好几个 BIOS 会顺手改掉
;     DS/ES，之后 `[变量]` 就全偏了，症状是"选出来的模式号是垃圾"。
;   · 只要 Direct Color（MemoryModel=6）且 **32 bpp**。调色板模式（4/5）
;     内核画不了 —— 每个像素要查表，还得先建一份调色板；24bpp 同样不收，
;     内核帧缓冲层按 4 字节/像素写（见 vbe_setup 里的说明）。
;   · ModeAttributes 必须同时有 bit0(支持) / bit4(图形) / bit7(有 LFB)，
;     缺任一个就用不上 PhysBasePtr。
;   · 只在实模式有效，且**必须在所有文本输出之后调用**。
; ===========================================================================
vbe_setup:
    ; ---- 4F00：取 VBE 控制器信息 ---------------------------------------
    mov ax, VBE_INFO >> 4
    mov es, ax
    xor di, di
    ; 请求 VBE 2.0+：签名要按**内存字节序**逐字节写 "VBE2"。
    ; 不能写 `mov dword [es:di], 'VBE2'` —— NASM 的多字符常量把 'V' 放在
    ; 最高字节，小端存下来变成 "2EBV"，BIOS 于是认为请求的是 1.x。
    mov byte [es:di+0], 'V'
    mov byte [es:di+1], 'B'
    mov byte [es:di+2], 'E'
    mov byte [es:di+3], '2'
    mov ax, 0x4F00
    int 0x10
    xor dx, dx
    mov ds, dx
    cmp ax, 0x004F
    jne .fail
    mov ax, VBE_INFO >> 4
    mov es, ax
    cmp dword [es:0], 0x41534556        ; 内存里是 'V','E','S','A'
    jne .fail

    ; 模式列表的线性地址 = segment*16 + offset
    movzx eax, word [es:0x0E]
    movzx ebx, word [es:0x10]
    shl ebx, 4
    add eax, ebx
    mov [vbe_list], eax
    mov ax, [es:0x12]                   ; TotalMemory（64KB 单位）
    mov [vbe_mem64k], ax

    mov dword [vbe_best], 0
    mov dword [vbe_bestscore], 0
    mov word [vbe_i], 0

.mloop:
    xor dx, dx
    mov ds, dx
    mov eax, [vbe_list]
    movzx ecx, word [vbe_i]
    add eax, ecx
    add eax, ecx                        ; 列表项是 word，×2
    mov ebx, eax
    shr ebx, 4
    mov es, bx
    mov di, ax
    and di, 0x0F
    mov cx, [es:di]                     ; 候选模式号
    xor ax, ax
    mov ds, ax
    cmp cx, 0xFFFF
    je  .pick
    mov [vbe_cur], cx

    ; ---- 4F01：取该模式的详细信息 ---------------------------------------
    mov ax, VBE_MODE >> 4
    mov es, ax
    xor di, di
    mov cx, [vbe_cur]
    mov ax, 0x4F01
    int 0x10
    xor dx, dx
    mov ds, dx
    cmp ax, 0x004F
    jne .next
    mov ax, VBE_MODE >> 4
    mov es, ax

    mov dx, [es:0x00]                   ; ModeAttributes
    test dx, 0x0001                     ; 模式可用
    jz  .next
    test dx, 0x0010                     ; 是图形模式
    jz  .next
    test dx, 0x0080                     ; 有线性帧缓冲
    jz  .next
    cmp byte [es:0x1B], 6               ; MemoryModel = Direct Color
    jne .next
    mov bl, [es:0x19]                   ; BitsPerPixel
    ; 只接受 32bpp。内核 fb.c 按 4 字节/像素访问帧缓冲（stride = pitch>>2），
    ; 而 24bpp 模式的 BytesPerScanLine = width*3 —— 按 4 字节步长画上去会
    ; 行行错位，末列像素还会写过 pitch*height 的映射末尾（显示越界写）。
    ; 曾经 24bpp 也放行，靠"32bpp 打分加权"祈祷选不中它，这不是校验。
    cmp bl, 32
    jne .next
    cmp dword [es:0x28], 0              ; PhysBasePtr 必须非 0
    je  .next

    movzx ecx, word [es:0x12]           ; XResolution
    movzx edx, word [es:0x14]           ; YResolution
    cmp ecx, 1920
    ja  .next
    cmp edx, 1200
    ja  .next

    ; 打分：1920x1080 是首选（本版验收目标），其次 1280x720、1024x768，再次按面积。
    ; 必须与 boot/uefi.asm 的 GOP 打分一致，详见那里的说明。
    mov esi, 0
    cmp ecx, 1920
    jne .s720
    cmp edx, 1080
    jne .s720
    mov esi, 0x40000000
    jmp .sdim
.s720:
    cmp ecx, 1280
    jne .s768
    cmp edx, 720
    jne .s768
    mov esi, 0x20000000
    jmp .sdim
.s768:
    cmp ecx, 1024
    jne .sarea
    cmp edx, 768
    jne .sarea
    mov esi, 0x10000000
    jmp .sdim
.sarea:
    mov eax, ecx
    imul eax, edx
    mov esi, eax
.sdim:
    cmp bl, 32                          ; 32bpp 优先（每像素 4 字节，对齐最好）
    jne .nobpp
    add esi, 0x08000000
.nobpp:
    cmp esi, [vbe_bestscore]
    jbe .next
    mov [vbe_bestscore], esi
    mov ax, [vbe_cur]
    mov [vbe_best], ax
.next:
    inc word [vbe_i]
    cmp word [vbe_i], 0x200             ; 上限保护：防列表不终止
    jae .pick
    jmp .mloop

.pick:
    cmp dword [vbe_bestscore], 0
    je  .fail
    mov bx, [vbe_best]
    or  bx, 0x4000                      ; bit14 = 用线性帧缓冲
    mov ax, 0x4F02
    int 0x10
    xor dx, dx
    mov ds, dx
    cmp ax, 0x004F
    jne .fail

    ; 重新 4F01 取**实际生效**的参数（SetMode 不保证等于请求的那个）
    mov ax, VBE_MODE >> 4
    mov es, ax
    xor di, di
    mov cx, [vbe_best]
    mov ax, 0x4F01
    int 0x10
    xor dx, dx
    mov ds, dx
    cmp ax, 0x004F
    jne .fail
    mov ax, VBE_MODE >> 4
    mov es, ax

    mov eax, [es:0x28]
    test eax, eax
    jz  .fail
    mov [fb_phys], eax
    movzx eax, word [es:0x10]           ; BytesPerScanLine
    test eax, eax
    jz  .fail
    mov [fb_pitch], eax
    movzx ecx, word [es:0x12]
    mov [fb_w], ecx
    movzx edx, word [es:0x14]
    mov [fb_h], edx
    imul eax, edx                       ; size = pitch * height
    mov [fb_size], eax

    ; 像素格式：按 RedFieldPosition 判定（见文件顶部 FB_FMT_* 的说明）。
    ; es 仍指向 ModeInfoBlock，0x20 是 RedFieldPosition 字节。
    movzx eax, byte [es:0x20]
    xor edx, edx                        ; 默认 RGBX(0)：红在低字节
    cmp eax, 16
    jne .fmtset
    mov edx, FB_FMT_BGRX                ; 红在高字节 → 内存 B,G,R,X
.fmtset:
    mov [fb_fmt], edx

    xor ax, ax
    mov ds, ax
    mov es, ax
    mov al, 'V'
    call serial_putc16
    ret

.fail:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov dword [fb_phys], 0
    mov dword [fb_size], 0
    mov dword [fb_w], 0
    mov dword [fb_h], 0
    mov dword [fb_pitch], 0
    mov dword [fb_fmt], 0
    mov al, 'v'
    call serial_putc16
    ret

; ===========================================================================
; load_payload —— 把内核与 initrd 读进内存（**设备无关**）
;
; 为什么 8.1 会在别人的虚拟机上弹出"客户机操作系统已禁用 CPU"：
;   旧代码把"从哪读介质"硬编码死了 —— 光盘当 secondary master 上的 ATAPI
;   （端口 0x170），磁盘当 primary master 上的 ATA（端口 0x1F0）。只要把光盘
;   挂在 sata0:1（AHCI）、或把磁盘挂在 scsi0:0（LSI SAS），IDENTIFY 就会失败，
;   代码走进报错路径并停在那儿。用户那台 ReyaiOS8.2 虚拟机恰好是
;   光盘 sata0:1 + 磁盘 scsi0:0，两条路都撞上。
;
; 8.2 的做法：读取交给 BIOS 的 INT 13h 扩展读（fn 42h）。BIOS 在内部把
;   IDE / SATA-AHCI / SCSI / USB 全部抽象成同一个 INT 13h 设备号，引导器
;   不需要知道介质挂在哪条总线上。
;   实测：同一张光盘在 ide1:0 与 sata0:1 上，fn 48h 都报 2048 字节/扇区，
;   读同一 LBA 的结果逐字节相同（tools/_exp_int13/probe_final.asm）。
;
; 代价与对策：
;   INT 13h 只能把数据写进 1MB 以下（实模式物理上限约 0x10FFEF），而内核要
;   落在 1MB、initrd 要落在 8MB。所以分两步走：
;       1) 纯实模式 INT 13h 读一块（<=32 扇区）到 64KB 暂存区 0x20000；
;       2) 保护模式 rep movsd 把暂存区搬到终址；
;       3) 按下面的顺序回实模式，再读下一块。
;
;   ★ 回实模式的顺序是整套方案唯一的雷区，踩过四个坑（都有实测记录）：
;     (a) 清 PE 之后用 `jmp 0x0000:xxx` 回实模式，CS.D 会**保持为 1**，
;         后面所有 16 位编码全部错位 —— `B8 34 12`(mov ax,0x1234) 会被念成
;         `B8 34 12 B0 56`(mov eax,0x56B01234)。实测串口打出 '4' 而不是 'V'。
;         正确做法：**清 PE 之前**先 `jmp 0x28:xxx` 把 CS 换成 16 位代码段
;         （GDT 0x28，D=0），这样回到实模式时 CS.D 才是 0。
;     (b) 只做 (a) 还不够：此时 CS 的**选择子**还是 0x0028。BIOS 的 int 13h
;         处理程序最后要 iret 回来，弹回的选择子会被实模式解释成段基址
;         0x28<<4 = 0x280，于是"返回到"错误地址 → 第二次调 INT 13h 必卡死。
;         所以清 PE 之后必须再远跳一次 `jmp 0x0000:xxx` 把选择子归零。
;         归零不会破坏 D 位（实测归零后 D 仍为 0）。
;     (c) A20 必须在动手之前开好，否则写 1MB 会回绕到 0，rep movsd 会把
;         自己的代码覆盖掉（表现为刚打完点就静默）。entry16 里已经开过。
;     (d) 回到实模式后 DS/ES/FS/GS 还停在保护模式的 0x10（实模式里那意味着
;         段基址 0x100），必须显式清零 —— 否则后面每个 `[变量]` 都偏 0x100。
;         （这个坑很阴：偏了以后读写仍然"自洽"，只是搬到了另一块内存。）
;
; 一次 32 扇区（光盘 64KB / 磁盘 16KB）是权衡结果：
;   * 不超过部分 BIOS 的 127 扇区上限；
;   * 64KB 传输从 0x20000 开始，正好在同一个 64KB 边界内，不跨界；
;   * 暂存区也就正好 64KB。
; ===========================================================================
%ifdef REYNUX_ISO
%define LDR_DEF_SHIFT   11              ; 光盘：2048 字节/扇区
%else
%define LDR_DEF_SHIFT   9               ; 磁盘：512 字节/扇区
%endif
%define LDR_BOUNCE      0x20000
%define LDR_BOUNCE_SEG  (LDR_BOUNCE >> 4)
%define LDR_MAXSECT     32

load_payload:
    ; 面包屑：'l' + ':' + 启动驱动器号（判断"读的是哪台设备"的第一手证据）。
    ; 冒号必须打 —— 与 entry16 的 'D:' 保持同一套格式，否则读日志时要
    ; 自己判断后面几个十六进制位属于谁（实测踩过：'l9F' 被判成"没有面包屑"）。
    mov al, 'l'
    call serial_putc16
    mov al, ':'
    call serial_putc16
    mov al, [boot_drive]
    call serial_puthex8

    ; ---- fn 48h：问 BIOS 每扇区多少字节（光盘 2048 / 磁盘 512）---------
    ; 单位不同直接影响 LBA 步进，所以问清楚；答得不可信（0 或非 2 的幂）
    ; 就退回编译期默认值 —— 不能让 BIOS 把寻址单位带偏。
    mov word [ldr_pbuf], 0x001A
    mov si, ldr_pbuf
    mov ah, 0x48
    mov dl, [boot_drive]
    int 0x13
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ax, [ldr_pbuf + 24]
    test ax, ax
    jz  .def_shift
    xor cx, cx
    mov bx, ax
.shl:
    cmp bx, 1
    jbe .shl_done
    shr bx, 1
    inc cx
    jmp .shl
.shl_done:
    mov bx, 1
    shl bx, cl
    cmp bx, ax                      ; 1<<shift == 报告值？
    jne .def_shift                  ; 不是 2 的幂 —— 不信它
    mov [ldr_shift], cl
    mov al, 's'                     ; fn48h 的答案可信
    call serial_putc16
    jmp .shift_ok
.def_shift:
    mov byte [ldr_shift], LDR_DEF_SHIFT
    mov al, 'S'                     ; fn48h 不可信，用编译期默认
    call serial_putc16
.shift_ok:
    xor ax, ax
    mov ds, ax
    mov es, ax

    mov word [ldr_idx], 0
ldr_region_begin:
    mov bx, [ldr_idx]
    cmp bx, 1
    ja  ldr_all_done
    test bx, bx
    jnz .initrd
    ; ---- 内核 → HDR_LOAD_PHYS（0x100000）------------------------------
    mov ecx, [HDR_PHYS + HDR_KERNEL_SECTORS]
    test ecx, ecx
    jz  .skip
    mov esi, [HDR_PHYS + HDR_KERNEL_LBA]
    mov edi, [HDR_PHYS + HDR_LOAD_PHYS]
    jmp .go
.initrd:
    ; ---- initrd → 0x800000 ----------------------------------------------
    mov ecx, [HDR_PHYS + HDR_INITRD_SECTORS]
    test ecx, ecx
    jz  .skip
    mov esi, [HDR_PHYS + HDR_INITRD_LBA]
    mov edi, 0x800000
.go:
    shl ecx, 9                      ; *_sectors 是 512B 单位 → 字节数
    mov [ldr_lba], esi
    mov [ldr_left], ecx
    mov [ldr_dst], edi
    jmp ldr_chunk_loop
.skip:
    inc word [ldr_idx]
    jmp ldr_region_begin

ldr_region_next:
    mov ax, [ldr_idx]
    test ax, ax
    jnz .was_initrd
    mov al, '1'                     ; 内核已读到 load_phys
    call serial_putc16
    jmp .next
.was_initrd:
    mov al, '2'                     ; initrd 已读到 8MB
    call serial_putc16
.next:
    inc word [ldr_idx]
    cmp word [ldr_idx], 2
    jb ldr_region_begin

ldr_all_done:
    xor ax, ax
    mov ds, ax
    mov es, ax
    jmp after_load_payload

ldr_chunk_loop:
    mov eax, [ldr_left]
    test eax, eax
    jz  ldr_region_next
    ; 本块扇区数 = ceil(left / 每扇区字节数)，上限 LDR_MAXSECT
    movzx ecx, byte [ldr_shift]
    mov edx, eax
    shr edx, cl
    mov ebx, 1
    shl ebx, cl
    dec ebx                         ; S-1
    test eax, ebx
    jz  .aligned
    inc edx
.aligned:
    cmp edx, LDR_MAXSECT
    jbe .capped
    mov edx, LDR_MAXSECT
.capped:
    mov [ldr_chunksect], edx
    mov eax, edx
    shl eax, cl
    mov [ldr_cbytes], eax
    cmp eax, [ldr_left]             ; 末块可能多算不足一扇区，别搬过头
    jbe .c_ok
    mov eax, [ldr_left]
    mov [ldr_cbytes], eax
.c_ok:
    ; ---- 填 DAP 并发 INT 13h 扩展读 --------------------------------------
    mov word [ldr_dap], 0x0010
    mov [ldr_dap + 2], dx           ; 扇区数（<=32，DX 的低 16 位）
    mov word [ldr_dap + 4], 0
    mov word [ldr_dap + 6], LDR_BOUNCE_SEG
    mov eax, [ldr_lba]
    mov [ldr_dap + 8], eax
    mov dword [ldr_dap + 12], 0
    mov al, 'i'
    call serial_putc16
    mov si, ldr_dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    pushf                           ; BIOS 可能破坏 DS/ES
    xor ax, ax
    mov ds, ax
    mov es, ax
    popf
    jc  ldr_fail
    jmp ldr_pm_move                 ; 不用 call：见上方 (a)/(b)

; ---- 保护模式往返：暂存区 → [ldr_dst] -------------------------------------
; 由 jmp 进入、jmp 离开，**全程不能有 call/ret**（往返会破坏近返回地址）。
ldr_pm_move:
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or  eax, 1
    mov cr0, eax
    jmp 0x18:ldr_pm32

bits 32
ldr_pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov esi, LDR_BOUNCE
    mov edi, [ldr_dst]
    mov ecx, [ldr_cbytes]
    shr ecx, 2
    cld
    rep movsd
    jmp 0x28:ldr_pm16                 ; (a) 清 PE **之前**换 16 位代码段（D=0）

bits 16
ldr_pm16:
    mov eax, cr0
    and eax, ~1
    mov cr0, eax
    jmp 0x0000:ldr_pm_back            ; (b) 选择子归零，否则 BIOS iret 会跑飞

ldr_pm_back:
    ; (d) 保护模式留下的段寄存器在实模式里基址不是 0，必须清零
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov eax, [ldr_chunksect]
    add [ldr_lba], eax
    mov eax, [ldr_cbytes]
    add [ldr_dst], eax
    sub [ldr_left], eax
    jmp ldr_chunk_loop

ldr_fail:
    mov si, msg_ldrfail
    jmp fail16


; ---- INT 13h 扩展读（DAP 已填充）---------------------------------------
int13_read:
    mov si, dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc  disk_fail
    ret

disk_fail:
    mov si, msg_disk
fail16:
    ; 同一条消息同时打串口和 VGA。引导失败时 VGA 在自动化测试里看不到，
    ; 串口是唯一能留档的通道 —— 只写 VGA 等于没写。
    mov al, '!'
    call serial_putc16
    push si
    call serial_puts16
    call serial_crlf16
    pop si
    mov ah, 0x0E
    xor bh, bh
.print_loop:
    lodsb
    test al, al
    jz  .halt
    int 0x10
    jmp .print_loop
.halt:
    ; 同 boot/mbr.asm：实模式 + BIOS IVT 还在，sti;hlt 安全；
    ; 裸 hlt（IF=0）会被 VMware 判成"客户机禁用了 CPU"。
    sti
    hlt
    jmp .halt

; --- 串口例程（放这里：文件偏移 0 必须留给 entry16）---------------------
%include "boot/serial16.inc"
BITS 16

; ---------------------------------------------------------------- 数据
boot_drive:   db 0
e820_di:      dw 0          ; E820 当前写入偏移（ES 固定 0x6000）
rsdp_val:     dd 0          ; 扫描命中的 RSDP 物理地址
img_magic:    db 'R','E','Y','N','I','X',0,0
bi_magic_str: db 'R','E','Y','N','I','X','B','0'
rsdp_sig:     db 'R','S','D',' ','P','T','R',' '
msg_badhdr:   db 'REYNUX: bad image header', 0
msg_disk:     db 'REYNUX: disk read failed', 0
msg_ldrfail:  db 'REYNUX: INT13h payload read failed', 0

; ---- 变体标识（4 字节：'S2D'/'S2I' + ORG 低字节）-----------------------
; 为什么要这个东西：stage2 有两个变体，只差 ORG（光盘版 0x7C00，
; 磁盘版 0x7E00），但**文件内容不同、绝不能互换**。曾经安装器把光盘版
; 装到了磁盘上，后果是"安装 7 步全过、所有校验 OK，但拔盘重启时 MBR
; 打完 M/m/S 面包屑后 stage2 在错误基址上跑，镜像头魔数比对失败，
; 连错误消息的指针都偏了 0x200 字节，串口只吐出 25 字节乱码" ——
; 从现象完全看不出原因，定位代价极大。
;
; 有了这个标识，构建期（mkiso.py 写 ISO 前）和安装期（install.c 搬
; stage2 前）都能**当场**判断版本对不对，把"装完重启才炸"变成
; "构建/安装时明确报错"。字节序刻意选成好认的：'S','2','D',0x7E。
stage2_ident:
%ifdef REYNUX_ISO
    db 'S','2','I',0x7C           ; 光盘版：ORG 0x7C00
%else
    db 'S','2','D',0x7E           ; 磁盘版：ORG 0x7E00
%endif

align 4
dap:
    db 0x10, 0
dap_sect: dw 1
dap_off:  dw 0
dap_seg:  dw 0
dap_lba:  dq 0

; ---- vbe_setup 的状态 -----------------------------------------------------
vbe_list:      dd 0             ; 模式列表的线性地址
vbe_mem64k:    dw 0             ; TotalMemory（64KB 单位），仅用于日志
vbe_i:         dw 0
vbe_cur:       dw 0
vbe_curscore:  dd 0
vbe_best:      dd 0
vbe_bestscore: dd 0
; 帧缓冲参数（写进 bootinfo；全 0 = 没拿到，内核回落 VGA 文本）
fb_phys:       dd 0
fb_size:       dd 0
fb_w:          dd 0
fb_h:          dd 0
fb_pitch:      dd 0
fb_fmt:        dd 0

; ---- load_payload 的状态 --------------------------------------------------
; 全部用「绝对偏移」寻址（DS=0）。data 段就在本文件里，所以 16 位实模式
; （DS=0）与 32 位保护模式（DS=0x10，base 0）看到的是同一份内存。
ldr_idx:       dw 0                 ; 0=内核 1=initrd
ldr_shift:     db 0                 ; log2(每扇区字节数)：磁盘 9，光盘 11
ldr_chunksect: dd 0                 ; 本次 INT 13h 读的扇区数
ldr_cbytes:    dd 0                 ; 本块实际要搬的字节数（<= ldr_left）
ldr_lba:       dd 0                 ; 当前 LBA（介质扇区单位）
ldr_left:      dd 0                 ; 本区域还剩多少字节
ldr_dst:       dd 0                 ; 当前终址
ldr_pbuf:      times 32 db 0        ; fn 48h 的结果缓冲
align 4
ldr_dap:       times 16 db 0        ; load_payload 专用 DAP

align 8
gdt:
    dq 0                                        ; 0x00 null
    ; 0x08 / 0x10 必须与内核 GDT 的 SEL_KCODE / SEL_KDATA **同槽位同语义**：
    ; 内核 interrupts_init() 会立刻 lgdt 换成自己的 GDT，而 CS 里留着的
    ; 选择子是按这张表解释的。详见下面 `jmp 0x08:entry64` 处的说明。
    dq 0x00AF9A000000FFFF                       ; 0x08 64位 code（= 内核 kcode64）
    dq 0x00CF92000000FFFF                       ; 0x10 data（= 内核 kdata）
    dq 0x00CF9A000000FFFF                       ; 0x18 32位 code（引导器自用）
    dq 0x00CF92000000FFFF                       ; 0x20 data（引导器自用）
    ; 0x28：16 位代码段（D=0）。**回实模式专用** —— 清 CR0.PE 之前必须先把
    ; CS 换成它，否则回到实模式时 CS.D 仍是 1，后面所有 16 位指令都会错位。
    ; 详见 load_payload 上方的 (a)。flags 字节 0x8F = G=1,D=0 → 限长 4GB。
    dq 0x008F9A000000FFFF                       ; 0x28 16位 code（D=0）
gdt_desc:
    dw gdt_desc - gdt - 1
    dd gdt

e820_buf: times 24 db 0

; ========================================================================
BITS 32

entry32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov esp, 0x70000

    mov al, 'X'                                 ; 已进入 32 位保护模式
    call serial_putc32

    ; ---- 内核与 initrd 已在实模式阶段由 load_payload 读好了 -----------------
    ; 8.1 这里原本分两条路：ISO 变体在 32 位保护模式里手写 ATAPI（端口 0x170），
    ; 磁盘变体手写 ATA PIO（端口 0x1F0）。两条路都把总线硬编码死了，只要
    ; 虚拟机换一种挂法就全盘失败 —— 这就是"客户机操作系统已禁用 CPU"的根因。
    ; 8.2 起统一走 BIOS INT 13h（设备无关），代码见上方 load_payload。


    ; ---- 打开长模式 ------------------------------------------------------
    mov eax, 0xA0                               ; PAE | PGE
    mov cr4, eax
    mov eax, PML4_PHYS
    mov cr3, eax
    mov ecx, 0xC0000080                         ; EFER
    rdmsr
    or  eax, 0x100                              ; LME
    wrmsr
    mov eax, cr0
    or  eax, 0x80000000                         ; PG（PE 已置位）
    mov cr0, eax
    mov al, 'P'
    call serial_putc32
    ; 用 0x08 进长模式：这个选择子会一直留在 BSP 的 CS 里，而内核
    ; interrupts_init() 紧接着就会 lgdt 装上内核 GDT —— 那里 0x08 正好也是
    ; 64 位内核代码段（SEL_KCODE），语义不变。
    ; 原来这里写的是 0x18，而内核 GDT 的 0x18 是 **DPL3 用户代码段**：
    ; BSP 会带着"CPL=0 但 CS=0x18"跑下去。因为进用户态之前 IF 一直是 0，
    ; 从来没被中断过，所以一直没暴露；一旦有人在首次 iretq 到 ring3 之前
    ; 开了中断（例如 idle_loop 在还没有用户线程时先跑起来），第一次
    ; 中断返回就是 #GP err=0x18。AP 蹦床就是因为 sti() 得早就直接踩响了。
    jmp 0x08:entry64

; ===========================================================================
; 8.2 起这里**不再有** ATA PIO（0x1F0）与 ATAPI（0x170）读代码。
;
; 它们就是"客户机操作系统已禁用 CPU"的根因：把介质所在总线硬编码成端口，
; 虚拟机把光盘挂到 sata0:1（AHCI）、或把磁盘挂到 scsi0:0（LSI SAS）时
; IDENTIFY 会直接失败。8.1 曾试图用更细的错误路径去覆盖这件事，但
; **根本问题是"引导器不该知道总线"** —— BIOS 的 INT 13h 已经把这件事做好了。
;
; 现方案见上方 load_payload：INT 13h 读到 1MB 以下暂存区，再保护模式
; rep movsd 搬到终址。两个变体共用同一段代码，不再按介质分叉。
;
; 顺带：这 500 余字节的删除也让 stage2 稳在 4KB 以内 —— MBR 只加载 8 个
; 扇区，超了会被静默截断（见文件末尾的 times 4096-($-$$)）。
; ===========================================================================

; --- 串口例程（32 位版；同样只放代码、不放入口前面）--------------------
%include "boot/serial32.inc"
BITS 32

; ========================================================================
BITS 64

entry64:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, HHDM_BASE + 0x70000                ; 栈必须位于已映射区域

    mov rdi, HHDM_BASE + BOOTINFO_PHYS           ; RDI = bootinfo 虚拟地址
    ; 'k' = 即将跳内核入口。端口 I/O 在 64 位下同样可用，且此时已是最末一步，
    ; 不需要为它单开一个 putc 例程，直接内联轮询 THRE。
    mov dx, COM1_BASE+5
.w:
    in al, dx
    test al, 0x20
    jz .w
    mov dx, COM1_BASE+0
    mov al, 'k'
    out dx, al
    mov rax, KERNEL_VMA
    jmp rax

; 填充到 4KB（MBR 只加载 8 扇区）
times 4096-($-$$) db 0
