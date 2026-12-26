; ============================================================================
; ReyNux Kernel — IDT 桩 + 通用 ISR + syscall 入口 + 上下文切换
;
; cpu 结构偏移（见 include/reynux/kernel.h）：
;   +0  self       +8  scratch_rsp    +16 apic_id    +20 idx
;   +24 cur        +32 idle
; thread 偏移：
;   +0  hdr(16)    +16 proc          +24 tid/+28 state  +32 kstack
;   +48 ctx_rsp
; regs 结构偏移（见 include/reynux/x86_64.h）
; ============================================================================

BITS 64

; 本文件引用的 C 侧符号。NASM 在 -f elf64 下必须显式 extern，
; 否则会报 "symbol not defined"。
extern isr_dispatch
extern syscall_dispatch
extern sched_resched_point
extern smp_ap_main
extern reynux_early_putc        ; entry.asm 里的无锁 COM1 单字符输出（终态留痕用）

%define CPU_CUR        24
%define TH_KSTACK      32

; GDT 选择子（与 kernel/interrupts.c 里 gdt[] 的槽位顺序一致）：
;   gdt[1]=kcode 0x08  gdt[2]=kdata 0x10  gdt[3]=ucode 0x18  gdt[4]=udata 0x20
; RPL=3 版本必须由基值推导。曾经手写 0x23/0x2B，结果 CS 装到了 udata、
; SS 装到了 TSS 槽，iretq 直接 #GP。
%define SEL_KCODE      0x08
%define SEL_UCODE_LO   (0x18 | 3)      ; 0x1B
%define SEL_UDATA_LO   (0x20 | 3)      ; 0x23
%define TH_CTX_RSP     48

%define REG_R15   0
%define REG_R14   8
%define REG_R13   16
%define REG_R12   24
%define REG_R11   32
%define REG_R10   40
%define REG_R9    48
%define REG_R8    56
%define REG_RBP   64
%define REG_RDI   72
%define REG_RSI   80
%define REG_RDX   88
%define REG_RCX   96
%define REG_RBX   104
%define REG_RAX   112
%define REG_INT   120
%define REG_ERR   128
%define REG_RIP   136
%define REG_CS    144
%define REG_RFLAGS 152
%define REG_RSP   160
%define REG_SS    168

; ------------------------------------------------------------- ISR 桩 -----
%macro ISR_NOERR 1
global isr_stub_%1
isr_stub_%1:
    push qword 0
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
global isr_stub_%1
isr_stub_%1:
    push qword %1
    jmp isr_common
%endmacro

%assign i 0
%rep 256
    %if i == 8 || i == 10 || i == 11 || i == 12 || i == 13 || i == 14 || i == 17
        ISR_ERR i
    %else
        ISR_NOERR i
    %endif
%assign i i+1
%endrep

global isr_table
isr_table:
%assign i 0
%rep 256
    dq isr_stub_%+i
%assign i i+1
%endrep

; ------------------------------------------------------ 通用 ISR -----
; 异常/中断可能来自内核态或用户态。来自用户态时 GS base 仍是用户值，
; this_cpu()（读 gs:0）会取到垃圾，因此必须先 swapgs 切到内核 GS，
; 返回前再换回去。判断依据：栈帧里的 CS 低 2 位（RPL）。
; 栈上布局（从 rsp 起）：int_no, err_code, rip, cs, rflags, rsp, ss
isr_common:
    test byte [rsp + 24], 3
    jz .no_in_swapgs
    swapgs
.no_in_swapgs:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp
    cld
    call isr_dispatch

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    test byte [rsp + 24], 3
    jz .no_out_swapgs
    swapgs
.no_out_swapgs:
    add rsp, 16               ; 丢弃 int_no + err_code
    iretq

; ---------------------------------------------------------- syscall ----
; 入口：RAX=号 RDI RSI RDX R10 R8 R9=参数；RCX=返回 RIP；R11=返回 RFLAGS；RSP=用户栈
global syscall_entry
syscall_entry:
    swapgs                     ; 切到内核 GS（用户态若用 GS 留在 KGS_BASE）
    mov [gs:8], rsp            ; cpu.scratch_rsp = 用户 rsp

    ; ------------------------------------------------------------------
    ; 取内核栈这一段**只准动 RSP，不准借道任何通用寄存器**。
    ;
    ; 用户态 RAX 里装的是 syscall 号，而 syscall_dispatch() 读的正是帧里的
    ; rax。原先这里写的是
    ;     mov rax,[gs:0] / mov rax,[rax+CPU_CUR] / mov rsp,[rax+TH_KSTACK]
    ; 号就被 cpu->cur 指针顶掉了：dispatch 拿到一个非法号 → 一律返回
    ; ENOSYS。用户态 open/read/write 全部失败，于是"已经进了用户态但一个
    ; 字都不打"，不 panic、不报错、也没有面包屑 —— 最难查的一类症状。
    ;
    ; 用 RSP 自己当草稿寄存器链式取值就没这个问题：cpu->self 就在 gs:0
    ; （见 kernel.h 的 STATIC_ASSERT 与 smp.c 对 self 的初始化），
    ; cur 在 cpu+24，kstack 在 thread+32。
    ; 这样后面 `push rax` 压进帧的就是**用户原本的 rax**，语义自然正确。
    ; ------------------------------------------------------------------
    mov rsp, [gs:0]            ; rsp = cpu->self = cpu*
    mov rsp, [rsp + CPU_CUR]   ; rsp = cpu->cur
    mov rsp, [rsp + TH_KSTACK] ; rsp = cur->kstack（内核栈顶）

    ; 构造 iretq 帧（高地址→低地址：SS,RSP,RFLAGS,CS,RIP）
    push qword SEL_UDATA_LO    ; SS = 用户数据 + RPL3
    push qword [gs:8]          ; RSP = 用户 rsp
    push r11                   ; RFLAGS
    push qword SEL_UCODE_LO    ; CS = 用户代码 + RPL3
    push rcx                   ; RIP = 返回地址

    ; 占位 err + int_no（与 ISR 帧对齐，便于统一调度/抢占返回）
    push qword 0
    push qword 0x1FF           ; int_no 哨兵 = syscall

    ; 保存通用寄存器
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp
    cld
    call syscall_dispatch
    ; ------------------------------------------------------------------
    ; 返回值必须**显式写回帧里的 rax 槽**，否则用户态永远拿不到结果。
    ; syscall_dispatch() 是按 `返回值放 r->rax` 的约定写的，但 rax 是调用
    ; 返回值寄存器：不写回的话，下面的 `pop rax` 会把当初 push 进去的旧值
    ; 还给用户（而且紧接着 call sched_resched_point 还会再冲一次）。
    ; 帧布局见文件头 offsetof(regs, rax) == 112。
    ;
    ; 顺序也有讲究：必须在 sched_resched_point **之前**写回。抢占点可能触发
    ; schedule() 切走，回来时 rax 早已不是 dispatch 的返回值了。
    ; ------------------------------------------------------------------
    mov [rsp + REG_RAX], rax
    ; 抢占点要拿到这一帧：信号投递必须能改写 rip/rsp 才谈得上"把控制权
    ; 交给用户处理函数"，所以这里把帧指针按 System V 第一参数（rdi）传进去。
    mov rdi, rsp
    call sched_resched_point     ; 系统调用返回前的抢占点 + 信号投递点

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                ; 丢弃 int_no + err

    swapgs                     ; 还原用户 GS
    iretq

; ------------------------------------------------------ 上下文切换 -----
; void switch_to(thread *prev, thread *next)
;   rdi = prev, rsi = next
global switch_to
switch_to:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rdi + TH_CTX_RSP], rsp
    mov rsp, [rsi + TH_CTX_RSP]
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret

; ---------------------------------------------------- AP 通用入口 -----
; smp.asm 跳到此处（已切到内核页表/GS），调用 smp_ap_main
global ap_entry64
ap_entry64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    ; ！！！不要在这里碰 GS ！！！
    ; smp.asm 的 ap_lm 刚刚用 wrmsr 把 MSR_GS_BASE 写成 &cpu_table[idx]，
    ; 这正是 this_cpu() 需要的。而 64 位模式下给 GS 装**空选择子**
    ; （xor eax,eax / mov gs,ax）会把 hidden base 清成 0 —— 不是「保持不动」。
    ; 装非空选择子则会用描述符里的 base（长模式下为 0）覆盖掉，同样废掉。
    ; 两种写法都会让 this_cpu()/spin_lock() 去读 0 号地址，内核在第一次
    ; 拿自旋锁时就无声挂死。要改 GS 只能写 MSR（见 kernel/interrupts.c）。
    ; 栈由蹦床设好：每 AP 一段专属低地址临时栈（见 smp.asm 参数块 0x7020）。
    ; 不要改用 kentry_stack_top —— 那是 BSP 正在用的栈。
    call smp_ap_main

    ; smp_ap_main **不会**返回（它最后落到 idle_loop）。真回来就打 '!' 留痕，
    ; 然后 sti+hlt 安全空闲。绝不 cli+hlt：那会被 VMware 判成
    ; "客户机操作系统已禁用 CPU" 并弹窗/掉电（见 kernel/sched.c 的说明）。
    mov dil, '!'
    call reynux_early_putc
.hang:
    sti
    hlt
    jmp .hang
