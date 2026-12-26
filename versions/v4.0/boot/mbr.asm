; ============================================================================
; ReyNux Kernel — BIOS MBR（LBA 0，自研引导第一级）
;
; 职责：极简。用 INT 13h 扩展读把 BIOS stage2（LBA 2049，≤8 扇区）加载到
;       0x7E00，然后跳过去。不做任何其他事——复杂度全部留给 stage2。
; 磁盘：GPT 保护性 MBR，分区表仅一条 0xEE 项。
; ============================================================================

BITS 16
ORG 0x7C00

; 注意：-f bin 下**文件偏移 0 就是入口**（固件跳 0x7C00）。所以 %include
; 绝不能放在 start: 前面 —— 否则 0x7C00 处变成被 include 进来的第一个例程，
; MBR 还没开始跑就 ret 到垃圾地址了。include 一律放在代码区末尾。

%define STAGE2_LBA    2049
; 读多少扇区。**这个值必须 >= stage2.bin 的实际大小**，否则尾部（数据段：
; 消息字符串、img_magic、dap）不会被加载，磁盘启动时会"魔数比对失败"或
; 打印乱码 —— 而磁盘上的内容逐字节都是对的，极难定位。
; build.py 的 STAGE2_SECT 必须与本值一致，build_boot() 会据此硬断言。
; （stage2 目前约 4KB；留到 6KB 是为了给后续加代码留余量。）
%define STAGE2_SECT   12
%define STAGE2_SEG    0x0000
%define STAGE2_OFF    0x7E00

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    cld

    ; 最早的串口面包屑：只要 serial.log 里出现 'M'，就说明固件确实把
    ; LBA0 的代码加载并执行了，问题在 MBR 之后而不是"没找到启动盘"。
    call serial_init
    mov al, 'M'
    call serial_putc16

    ; 保存启动驱动器号（DL）；serial_init 保留了 DX，所以此处的 DL 仍有效
    mov [boot_drive], dl

    ; --- 检查 INT 13h 扩展读（AH=41h）是否可用 --------------------------
    mov ah, 0x41
    mov bx, 0x55AA
    mov dl, [boot_drive]
    int 0x13
    jc  .no_ext
    cmp bx, 0xAA55
    jne .no_ext
    mov al, 'm'
    call serial_putc16

    ; --- INT 13h AH=42h 扩展读：DAP --------------------------------------
    mov si, dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc  .disk_err

    ; 跳转 stage2（0x7E00）
    mov al, 'S'
    call serial_putc16
    mov dl, [boot_drive]
    jmp STAGE2_SEG:STAGE2_OFF

.no_ext:
    mov al, '!'
    call serial_putc16
    mov si, msg_noext
    call serial_puts16
    call serial_crlf16
    mov si, msg_noext
    jmp panic_print
.disk_err:
    mov al, '!'
    call serial_putc16
    mov si, msg_disk
    call serial_puts16
    call serial_crlf16
    mov si, msg_disk
panic_print:
    mov ah, 0x0E
    xor bh, bh
.load_char:
    lodsb
    test al, al
    jz  .halt
    int 0x10
    jmp .load_char
.halt:
    ; **不能裸写 hlt**：实模式阶段 IF=0，而 VMware 把"IF=0 时执行 HLT"
    ; 解释成"客户机操作系统主动禁用了 CPU"，直接抛 msg.monitorevent.halt，
    ; GUI 弹 "此客户机系统已禁用 CPU"，甚至掉电 —— 上面刚打到串口/VGA 的
    ; 失败原因会被这个弹窗盖过去，排查方向全歪。
    ; 这里在实模式、BIOS 中断向量表还在，sti 是安全的（IRQ 仍由 BIOS 处理）。
    sti
    hlt
    jmp .halt

; --- 串口例程（放在代码区末尾：文件偏移 0 必须留给 start）---------------
%include "boot/serial16.inc"
BITS 16

; --- 数据 --------------------------------------------------------------
boot_drive: db 0
msg_noext:  db 'REYNUX: no int13 ext', 0
msg_disk:   db 'REYNUX: disk error', 0

; INT 13h AH=42h 磁盘地址包
dap:
    db 0x10, 0            ; size
    dw STAGE2_SECT        ; 扇区数
    dw STAGE2_OFF         ; offset
    dw STAGE2_SEG         ; segment
    dq STAGE2_LBA         ; LBA

; --- GPT 保护性 MBR 分区表（一条 0xEE）----------------------------------
times 446-($-$$) db 0
part_entry:
    db 0                  ; boot flag（我们靠代码，不靠标志）
    db 0,0,0              ; CHS start
    db 0xEE               ; GPT protective
    db 0xFF,0xFF,0xFF     ; CHS end
    dd 1                  ; LBA start
    dd 0xFFFFFFFF         ; LBA end
times 510-($-$$) db 0
dw 0xAA55
