; ============================================================================
; ReyNux Kernel — 引导器串口输出（32 位保护模式）
;
; 端口 I/O 与 CPU 位宽无关，逻辑和 serial16.inc 一样，只是寄存器前缀变成
; e**。COM1 的编程（serial_init）在实模式阶段已经做过，这里不再重复。
;
; 用法：%include 之后必须重新声明调用方的 BITS（本文件末尾是 BITS 32）。
; ============================================================================

%ifndef COM1_BASE
%define COM1_BASE 0x3F8
%endif

; AL = 字符。保留 EAX、EDX。
serial_putc32:
    push edx
    push eax
    mov dx, COM1_BASE+5
.wait:
    in al, dx
    test al, 0x20
    jz .wait
    mov dx, COM1_BASE+0
    pop eax
    out dx, al
    pop edx
    ret

; ESI = ASCIIZ 串。返回时 ESI 指向结尾的 0。
serial_puts32:
    push eax
.next:
    lodsb
    test al, al
    jz .done
    call serial_putc32
    jmp .next
.done:
    pop eax
    ret

BITS 32
