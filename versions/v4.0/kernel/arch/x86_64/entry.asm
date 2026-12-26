; ============================================================================
; ReyNux Kernel — 内核入口（.text.boot，地址 = REYNUX_KERNEL_VMA）
;
; 进入条件（BIOS stage2 / UEFI loader 共同保证）：
;   - 长模式已启用，CR3 指向 0x90000 页表（HHDM + 内核区 + identity）
;   - RDI = bootinfo 的 HHDM 虚拟地址
;   - 中断关闭
; ============================================================================

BITS 64

section .text.boot
global kentry
extern kmain
extern cpu_table
extern __bss_start
extern __bss_end

kentry:
    mov rsp, kentry_stack_top
    xor rbp, rbp

    ; ------------------------------------------------------------------
    ; 打开 SSE / x87。
    ;
    ; 为什么必须在这里做：x86-64 的编译器会用 XMM 寄存器实现 16 字节的
    ; 结构体清零/拷贝（例如 `l->head = l->tail = NULL` 会变成
    ;   xorps  %xmm0, %xmm0
    ;   movups %xmm0, 32(%rdi)
    ; ）。而 **clang 在 x86 上其实忽略 -mgeneral-regs-only**，所以不能
    ; 指望编译开关挡住它。CR4.OSFXSR 没置位时，执行任何 SSE 指令都是
    ; #UD —— 此时还没有 IDT，任何异常都直接三重故障重启，现场什么都留
    ; 不下（就是"日志停在某处然后无限重启"）。
    ;
    ; CR0: 清 EM(2) / TS(3)，置 MP(1)
    ; CR4: 置 OSFXSR(9)（允许 SSE）、OSXMMEXCPT(10)（允许 #XM）
    ; ------------------------------------------------------------------
    mov rax, cr0
    and eax, ~((1 << 2) | (1 << 3))
    or  eax, (1 << 1)
    mov cr0, rax
    mov rax, cr4
    or  eax, (1 << 9) | (1 << 10)
    mov cr4, rax
    fninit                              ; x87 → 默认状态

    ; 面包屑 'K'：证明 stage2 的长模式切换、页表和跳转都成功了。
    ;
    ; ！！！陷阱！！！ 参数走 DIL（SysV 第一个整型参数），而 DIL 正是 RDI
    ; 的低字节 —— RDI 此刻装的是 bootinfo 指针 0xFFFF800000060000。
    ; 直接 `mov dil,'K'` 会把它写成 0xFFFF80000006004B，内核拿到野指针后
    ; 读出全 0 的内存图，表现为让人完全摸不着头脑的
    ;   "pmm: no usable memory"
    ; 且 magic/flags 全是 0（其实读的是 0x6004B 处的填充字节）。
    ; 所以调用前后必须自己保存 RDI —— 不要依赖“只动 al/dx”这种约定。
    push rdi
    mov dil, 'K'
    call reynux_early_putc
    pop rdi

    mov r12, rdi

    ; 清零 BSS
    ;   rcx = 字节数 → 先清 qword 部分（rcx>>3），再清尾部余数（rcx&7）
    ;   注意 rep stosq/stosb 都以 RCX 为计数器，必须分别装载。
    lea rdi, [rel __bss_start]
    lea rcx, [rel __bss_end]
    sub rcx, rdi
    xor eax, eax
    mov rdx, rcx
    shr rcx, 3
    rep stosq
    mov rcx, rdx
    and rcx, 7
    rep stosb

    ; GS base = &cpu_table[0]（BSP），this_cpu() 读 gs:0
    lea rax, [rel cpu_table]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000101          ; MSR_GS_BASE
    wrmsr
    mov qword [rax], rax          ; cpu_table[0].self = &cpu_table[0]

    ; RDI = bootinfo（kmain 的第一个参数）
    mov rdi, r12
    call kmain

    ; ------------------------------------------------------------------
    ; kmain **不会**返回：它最后落到 idle_loop()（见 kernel/kmain.c）。
    ; 真回到这里说明内核提前退出了，属于 bug。此时：
    ;   - 先往 COM1 打一个 '!' 留痕（reynux_early_putc 不取锁，任何阶段都能用）
    ;   - 然后 **sti + hlt** 安全空闲
    ;
    ; 绝不能写 `cli; hlt`：VMware 把"IF=0 时 HLT"解释成"客户机操作系统
    ; 主动禁用了 CPU"，会弹窗 “此客户机系统已禁用 CPU。请关闭或重置虚拟机。”
    ; （甚至直接掉电），而 vmware.log 里只有一行
    ; VMAutomation_HandleCLIHLTEvent —— 完全看不出是内核哪条路径停的。
    ; 本机就是靠这个 vs "空闲必须 sti+hlt" 的区分才定位到 kmain 的尾巴。
    ; ------------------------------------------------------------------
.hang:
    mov dil, '!'
    call reynux_early_putc
.hang_idle:
    sti
    hlt
    jmp .hang_idle

; ---------------------------------------------------------------------------
; void reynux_early_putc(char c)  —— 参数 DIL
;
; 引导早期（还没 IDT、还没 console_init）唯一可用的输出是 COM1 轮询写。
; stage2 已经把 COM1 编程好，这里只写数据；不用 C 是因为一旦进了内核
; 就可能已经踩到异常，任何多余的东西（栈、全局变量）都是风险。
; ---------------------------------------------------------------------------
global reynux_early_putc
reynux_early_putc:
    push rdx
    push rax
.e_wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jz .e_wait
    mov dx, 0x3F8
    mov al, dil
    out dx, al
    pop rax
    pop rdx
    ret

section .bss
align 16
kentry_stack: resb 16384
kentry_stack_top:
