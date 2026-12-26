; ============================================================================
; ReyNux Kernel — AP 蹦床二进制嵌入
;
; 蹦床源码是 smp.asm。它必须用 `nasm -f bin` 单独汇编（实模式代码需要
; ORG 0x8000 固定原点），无法作为 elf64 目标文件链进内核，所以这里把
; 汇编产物 incbin 进内核映像的 .rodata，供 smp.c 使用：
;     memcpy(PHYS_TO_VIRT(0x8000), ap_trampoline, 4096);
;
; 构建顺序由 build.py 保证：先出 build/ap_trampoline.bin，再汇编本文件。
; ============================================================================

section .rodata progbits alloc noexec nowrite align=16

global ap_trampoline
global ap_trampoline_end

ap_trampoline:
    incbin "build/ap_trampoline.bin"
ap_trampoline_end:
