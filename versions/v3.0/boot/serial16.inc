; ============================================================================
; ReyNux Kernel — 引导器串口输出（16 位实模式）
;
; 引导阶段没有控制台，失败时只能看 VGA；而 VMware 的串口可以直接落盘成
; serial.log，是引导器唯一可留存的"日志"。这里是最小的 COM1 输出。
;
; 面包屑约定（整条链，MBR → stage2 → 内核）：
;   ---- MBR ----
;   M  MBR 开始              m  MBR INT 13h 扩展读可用
;   S  MBR 已跳转 stage2      !  失败（后面跟说明文字）
;   ---- stage2 ----
;   D   stage2 入口
;   :xx 启动驱动器号（两位十六进制；MBR 路径正常为 80，
;       El Torito 光盘路径由固件给，一般是 9F 或 E0）
;   z  bootinfo 区已清零      r  LBA2048 镜像头已读入
;   H  镜像头 magic 校验通过   E  E820 内存图取完
;   B  bootinfo 固定字段写完   R  RSDP 扫描结束
;   A  A20 已开
;   ---- stage2 / load_payload（8.2 起设备无关，两个变体共用同一段）----
;   l  进入载荷加载           紧接着的 :xx 是它认到的启动驱动器号
;   s  fn 48h 报告的每扇区字节数可信（据此定 LBA 步进）
;   S  fn 48h 不可信 → 退回编译期默认（光盘 11 / 磁盘 9 = 2048 / 512 字节）
;   i  即将发一次 INT 13h 扩展读（每块一个 'i'）
;   1  内核已读到 load_phys   2  initrd 已读到 8MB
;   L  全部载荷已落到最终物理地址
;   ---- stage2 收尾 ----
;   T  页表构建完成          X  已进入 32 位保护模式
;   P  分页已开、即将切长模式  k  即将跳内核入口
;   !  失败（后面跟说明文字）
;   ---- 内核 ----
;   K  kentry 已执行（entry.asm）
;   m  已进入 kmain           c  console_init 返回（此后走 kprintf）
;
; 用法：%include 之后**必须重新声明调用方的 BITS**，因为本文件末尾是
;       BITS 16，会改变 nasm 的当前位宽状态。
; ============================================================================

%ifndef COM1_BASE
%define COM1_BASE 0x3F8
%endif

; 初始化 COM1：8N1 / 115200 / FIFO 开。保留 AX、DX。
serial_init:
    push ax
    push dx
    mov dx, COM1_BASE+1
    xor al, al
    out dx, al                  ; IER = 0，关中断（轮询）
    mov dx, COM1_BASE+3
    mov al, 0x80
    out dx, al                  ; LCR.DLAB = 1
    mov dx, COM1_BASE+0
    mov al, 1
    out dx, al                  ; 除数低字节 = 1
    mov dx, COM1_BASE+1
    xor al, al
    out dx, al                  ; 除数高字节 = 0  → 115200
    mov dx, COM1_BASE+3
    mov al, 0x03
    out dx, al                  ; 8N1，DLAB = 0
    mov dx, COM1_BASE+2
    mov al, 0xC7
    out dx, al                  ; FIFO 使能 + 清空 + 14 字节阈值
    mov dx, COM1_BASE+4
    mov al, 0x0B
    out dx, al                  ; DTR | RTS
    pop dx
    pop ax
    ret

; AL = 字符。保留 AX、DX（其它寄存器不动）。
serial_putc16:
    push dx
    push ax                     ; 栈顶存字符
    mov dx, COM1_BASE+5
.wait:
    in al, dx
    test al, 0x20               ; LSR.THRE：发送保持寄存器空
    jz .wait
    mov dx, COM1_BASE+0
    pop ax                      ; 取回字符
    out dx, al
    pop dx
    ret

; SI = ASCIIZ 串。返回时 SI 指向结尾的 0（调用方若还要用串首需自行重载）。
serial_puts16:
    push ax
.next:
    lodsb
    test al, al
    jz .done
    call serial_putc16
    jmp .next
.done:
    pop ax
    ret

; 打一个 CRLF（串口日志每行结尾用）。
serial_crlf16:
    push ax
    mov al, 13
    call serial_putc16
    mov al, 10
    call serial_putc16
    pop ax
    ret

; AL = 字节，打印成两位大写十六进制。保留 AX、BX、DX。
serial_puthex8:
    push ax
    push bx
    mov bl, al
    mov al, bl
    shr al, 4
    call .one
    mov al, bl
    call .one
    pop bx
    pop ax
    ret
.one:
    and al, 0x0F
    cmp al, 10
    jb .d
    add al, 7                   ; 10..15 -> 'A'..'F'
.d:
    add al, '0'
    call serial_putc16
    ret

BITS 16
