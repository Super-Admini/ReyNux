; ============================================================================
; ReyNux Kernel — 用户态进入辅助
;
; void arch_enter_user(u64 entry, u64 arg, u64 user_rsp)
;   构造 iretq 帧并跳到 ring3。调用前已处内核态、GS=kernel。
; ============================================================================

BITS 64
global arch_enter_user

; 用户段选择子（RPL=3）。必须与 kernel/interrupts.c 的 gdt[] 槽位一致：
;   gdt[3]=ucode → 0x18  gdt[4]=udata → 0x20
; 写成 (基值|3) 而不是手写常量：这里原本是 SS=0x2B / CS=0x23，
; 而 0x23 其实指向 udata、0x2B 指向 TSS 槽 —— iretq 把**数据段**当 CS 载入，
; 用户态首次进入就 #GP（错误码 0x20 = 选择子索引 4）。
%define SEL_UCODE_LO   (0x18 | 3)      ; 0x1B
%define SEL_UDATA_LO   (0x20 | 3)      ; 0x23

arch_enter_user:
    ; rdi=entry rsi=arg rdx=user_rsp
    ; 取当前 rflags，置 IF
    pushfq
    pop rax
    or rax, 0x200
    ; 建栈帧（高→低）：SS, RSP, RFLAGS, CS, RIP
    push qword SEL_UDATA_LO ; SS
    push rdx                ; RSP
    push rax                ; RFLAGS
    push qword SEL_UCODE_LO ; CS
    push rdi                ; RIP
    ; 用户入口参数 rdi = arg
    mov rdi, rsi
    swapgs                  ; 切用户 GS
    iretq

; fork 子线程专用：恢复寄存器（switch_to 已恢复 r15/r14/r13/r12/rbx/rbp）
; 栈中剩余：r11,r10,r9,r8,rdi,rsi,rdx,rcx,rax,int_no,err,rip,cs,rflags,rsp,ss
;
; 帧偏移备忘（写调试代码/离线解帧时用得着）：
;   本函数入口 rsp == process_fork 铺的 sp 基址 + 0x38
;   —— switch_to 先 pop 了 r15..rbp 六个寄存器，ret 又吃掉 sp[6]。
;   所以相对**入口 rsp**：rax = +64、rip = +88、rsp = +112。
;   别拿 ct->ctx_rsp 直接加 sp[i]*8 去读，那样整帧都会偏 0x38
;   （曾据此打出"rip=0 rax=0x23(其实是 SS 槽) ursp=0"的假证据）。
global return_to_userframe
return_to_userframe:
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    add rsp, 16              ; 丢弃 int_no + err
    swapgs
    iretq
