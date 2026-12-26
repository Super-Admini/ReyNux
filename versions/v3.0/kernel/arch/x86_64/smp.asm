; ============================================================================
; ReyNux Kernel — SMP AP 蹦床（实模式 → 长模式 → ap_entry64）
;
; 本文件用 **nasm -f bin** 单独汇编成 build/ap_trampoline.bin，
; 再由 ap_blob.asm 用 incbin 嵌进内核映像（见 build.py）。
;
; 为什么不能用 -f elf64 直接链进内核：
;   这是运行在物理 0x8000 的实模式代码，必须有固定原点（ORG 0x8000），
;   而 ORG 只对 -f bin 有效；同时 elf64 下引用内核高半区符号会产生
;   链接期重定位，蹦床在被 AP 执行前根本没有重定位过程。
;   因此这里只用低地址绝对量，唯一需要的内核地址通过参数块间接取得。
;
; BSP 把参数写到物理 0x7000 区（启动后空闲）：
;   0x7000 u64  ap_pml4
;   0x7008 u32  ap_cpu_idx
;   0x7010 u64  ap_gs_base
;   0x7018 u64  ap_entry64 运行期地址
;   0x7020 u64  ap_temp_stack_top（每 AP 独立的低地址临时栈顶）
; 复制本蹦床到 0x8000，INIT-SIPI-SIPI 后 AP 从 0x8000:0000 执行。
;
; 注意：临时栈绝不能共用。smp_init() 正跑在 BSP 的 kentry_stack 上，
; 若 AP 把 rsp 设成同一个栈顶，AP 一压栈就会踩掉 BSP 的活动栈帧。
; 因此 BSP 为每个 AP 分配一段独立的低地址临时栈，经 0x7020 传入。
;
; ★ 段选择子不变量（踩过一次，代价很大）：
;   蹦床的 GDT 与内核的 GDT 是**两张不同的表**，而 AP 换上内核 GDT 之后
;   CS 寄存器里还存着蹦床给的选择子。因此 **蹦床必须让它进入长模式时用的
;   那个选择子，在内核 GDT 里指同一个语义的段** —— 也就是 0x08 = 64 位内核
;   代码段（SEL_KCODE）。否则 AP 会带着一个"旧表里合法、新表里非法"的 CS
;   继续跑：CPL 仍是 0 所以平时代码照跑，但第一次 iretq 恢复 CS 就 #GP
;   err=0x18，RIP 停在 isr_common 的 iretq，看起来完全不像段的问题。
;   同理，保护模式阶段（进长模式之前）必须用 0x18 那个 **32 位**代码段。
; ============================================================================

BITS 16
ORG 0x8000

ap_trampoline:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    cld

    in  al, 0x92
    or  al, 2
    and al, 0xFE
    out 0x92, al

    lgdt [ap_gdt_desc]

    ; CR0：清 EM(2)/TS(3)、置 MP(1)、置 PE(0) —— 和 kentry 给 BSP 做的
    ; 完全一致。INIT 之后 AP 的 CR0 是复位值，EM/TS 虽为 0，但显式清一遍
    ; 才能保证与 BSP 同构（否则 AP 跑同一份 C 代码时行为可能不同）。
    mov eax, cr0
    and eax, 0xFFFFFFF3            ; ~(EM | TS)
    or  eax, (1 << 1)              ; MP
    or  eax, (1 << 0)              ; PE
    mov cr0, eax
    ; 保护模式跳转：用 **32 位代码段**（本蹦床 GDT 的 0x18）。此刻还没进长模式，
    ; 装一个 L=1 的代码段是非法的，所以这一跳不能用 0x08。
    jmp 0x18:ap_pm

ap_pm:
    BITS 32
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov esp, 0x70000

    ; CR4：**不能**写死一个常数。旧代码是 `mov eax, 0xA0 / mov cr4, eax`，
    ; 它把 OSFXSR(9)/OSXMMEXCPT(10) 一起清掉了 —— 而 kentry 给 BSP 是置上
    ; 的（因为 clang 会用 XMM 实现 16 字节结构体清零）。AP 一旦执行 SSE
    ; 指令就是 #UD，此时 AP 还没有 IDT（idt_load 在 smp_ap_main 里才做），
    ; 直接三重故障、静默消失。
    ; INIT 后的 CR4 是复位值（不含 OSFXSR/OSXMMEXCPT），所以这里必须是
    ; "按需要的位或上去"，而不是覆盖：
    ;   PAE(5) + PGE(7) + OSFXSR(9) + OSXMMEXCPT(10) = 0x6A0
    mov eax, cr4
    or  eax, 0x6A0
    mov cr4, eax
    mov eax, [0x7000]
    mov cr3, eax
    mov ecx, 0xC0000080
    rdmsr
    or  eax, 0x100
    wrmsr
    mov eax, cr0
    or  eax, 0x80000000
    mov cr0, eax
    ; ------------------------------------------------------------------
    ; 长模式跳转：**必须用 0x08**，而且这一跳的选择子会一直留在 AP 的 CS 里。
    ;
    ; 这里原来是 `jmp 0x18:ap_lm`。蹦床自带 GDT 把 0x18 定义成 64 位代码段，
    ; 所以那一跳本身没问题 —— 问题在后面：AP 接着会调 interrupts_init_ap()
    ; → lgdt 装上**内核的 GDT**，而内核 GDT 的槽位布局是
    ;     0x08 kcode64 / 0x10 kdata / 0x18 **ucode64 DPL3（用户代码）**
    ; 于是 AP 的 CS 寄存器里那个 0x18，在新 GDT 下变成了"DPL3 的用户代码段"。
    ; CPL 仍是 0（装 CS 时取的是旧描述符的 DPL=0），所以代码照跑、看不出异常；
    ; 但任何一次中断/异常返回都会用 iretq 恢复 CS=0x18 —— DPL(3) ≠ CPL(0)，
    ; 直接 #GP，错误码就是 0x18，RIP 停在 isr_common 的 iretq 上。
    ;
    ; 本机现象：AP 上线（0xCAFEBABE 已置）、lapic 也配好了，然后在第一次
    ; LAPIC 定时器中断返回时 panic：#GP err=18 rip=isr_common+... cs=8。
    ; 现在把蹦床 GDT 的 0x08 定义成 64 位代码段、并在这里跳 0x08，
    ; 于是换上内核 GDT 之后 CS 的语义完全不变（都是 kcode64）。
    ; 同样的道理适用于 boot/stage2.asm（BSP 路径），那里也一并改过。
    ; ------------------------------------------------------------------
    jmp 0x08:ap_lm

ap_lm:
    BITS 64
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax                     ; 这会把 GS.base 清 0，但下面立刻用 wrmsr 修回来
    ; 临时栈。ap_entry64 一进入就会把 rsp 换成自己的内核栈，
    ; 这里只要给一个可用的低地址即可（不能用内核符号，见文件头说明）。
    mov rsp, [0x7020]              ; 本 AP 专属的低地址临时栈顶
    ; 注意：这条 wrmsr 必须留在上面 `mov gs, ax` 的**后面**。
    ; 给 GS 装选择子会用描述符的 base 覆盖 hidden base，写 MSR 才能定回
    ; &cpu_table[idx]；顺序反了 this_cpu() 就永远读 0 地址。
    mov rax, [0x7010]              ; GS base = &cpu_table[idx]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000101            ; MSR_GS_BASE
    wrmsr
    ; ap_entry64 位于内核高半区，地址只有链接后才知道，
    ; 由 BSP 在参数块里填好，这里间接跳转。
    mov rax, [0x7018]              ; ap_entry64 运行期地址
    jmp rax

align 8
ap_gdt:
    dq 0
    dq 0x00AF9A000000FFFF          ; 0x08 64 位代码段 —— 槽位号必须与内核 GDT 的
                                   ;      SEL_KCODE(0x08) 一致，见文件头说明
    dq 0x00CF92000000FFFF          ; 0x10 数据段 —— 与内核 SEL_KDATA 同槽位
    dq 0x00CF9A000000FFFF          ; 0x18 32 位代码段（仅保护模式阶段用）
    dq 0x00CF92000000FFFF          ; 0x20 数据段（蹦床自用）
ap_gdt_desc:
    dw ap_gdt_desc - ap_gdt - 1
    dd ap_gdt

times 4096-($-$$) db 0
