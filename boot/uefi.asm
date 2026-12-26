; ============================================================================
; ReyNux Kernel — UEFI 引导加载器（自研，x86_64 EFI Application，纯 nasm）
;
; 职责：
;   1. EFI_BLOCK_IO（取 LastBlock 最大者 = 整盘）读镜像头/内核/initrd
;   2. 页表：HHDM(0..1GB) + 内核区(16MB) + 临时 identity(1GB，用于切换过渡)
;   3. bootinfo：EFI 内存图→ReyNux memmap，RSDP 取自配置表
;   4. ExitBootServices → 切 GDT/CR3 → RDI=bootinfo → 跳内核
;
; EFI ABI：Microsoft x64。调用前 RSP≡8 (mod 16)。
; ============================================================================

BITS 64
; 必须用 RIP 相对寻址：PE 镜像 ImageBase=0，而地址 0 不可能被分配，
; 固件会把镜像加载到任意可用地址；若用绝对寻址，所有数据引用都会指错。
default rel

%define HHDM_BASE       0xFFFF800000000000
%define KERNEL_VMA      0xFFFFFFFF80100000
%define BOOTINFO_PHYS   0x60000
%define PML4_PHYS       0x90000
%define PDPT_HHDM_PHYS  0x91000
%define PDPT_KERN_PHYS  0x92000
%define PD_HHDM_PHYS    0x93000
%define PD_KERN_PHYS    0x94000
%define PDPT_IDENT_PHYS 0x95000
%define REYNUX_IMG_HDR_LBA 2048    ; 磁盘镜像里头所在的 512B LBA（= 字节 1MB）。
                                ; 引导器现在不写死它，而是按 probe_bases 探测
                                ; （磁盘在 0x100000 命中，ISO 在 0x900000 命中）。

; reynux_img_hdr 偏移
%define HDR_KERNEL_LBA      0x0C
%define HDR_KERNEL_SECTORS  0x10
%define HDR_INITRD_LBA      0x14
%define HDR_INITRD_SECTORS  0x18
%define HDR_LOAD_PHYS       0x28

; bootinfo 偏移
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
%define BI_MM_ENTRIES   0x70        ; 帧缓冲字段插在 memmap 之前，见 bootinfo.h

; EFI_GRAPHICS_OUTPUT_PROTOCOL（UEFI 2.x）字段偏移
%define GOP_QUERY_MODE  0x00
%define GOP_SET_MODE    0x08
%define GOP_MODE        0x18        ; EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE*
; EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE
%define GOM_MAXMODE     0x00
%define GOM_INFO        0x08
%define GOM_FBBASE      0x18
%define GOM_FBSIZE      0x20
; EFI_GRAPHICS_OUTPUT_MODE_INFORMATION
%define GOMI_W          0x04
%define GOMI_H          0x08
%define GOMI_FMT        0x0C        ; 0=RGBx 1=BGRx 2=BitMask 3=BltOnly
%define GOMI_PPSL       0x20        ; PixelsPerScanLine

; EFI 结构偏移
%define BS_ALLOCATE_PAGES        0x28
%define BS_GET_MEMORY_MAP        0x38
%define BS_OPEN_PROTOCOL         0x118
%define BS_LOCATE_HANDLE_BUFFER  0x138
%define BS_EXIT_BOOT_SERVICES    0xE8
%define ST_CON_OUT               0x40
%define ST_BOOT_SERVICES         0x60
%define ST_NUM_CONFIG_ENTRIES    0x68
%define ST_CONFIG_TABLE          0x70
%define BLOCKIO_READ             0x18
%define BIO_MEDIA                0x08
; EFI_BLOCK_IO_MEDIA 按 UEFI 规范应是：
;   +0x00 MediaId(u32) / +0x04 RemovableMedia..WriteCaching / +0x0C IoAlign(u32)
;   +0x10 LastBlock(u64) / +0x18 BlockSize(u32) / +0x1C Pad(u32)
; 但实测 VMware 的 x64 UEFI 固件里 LastBlock 出现在 **+0x18**
; （+0x10 恒为 0，而 +0x18 的值正是各设备的"末块号"：CD 是 5191、
;  两个 El Torito 逻辑设备分别是 573 / 19455，与各自扇区数减一吻合）。
; 也就是说规范偏移在这套固件上对不上，BlockSize 干脆找不到。
; 结论：引导器**不再读这两个字段**，改成"直接试着读 + 校验魔数"
; （见下面的探测循环）—— 这是协议里唯一稳定可依赖的部分。
; 下面两个 %define 保留只为标明这段历史，代码里已不使用。
%define MEDIA_ID                 0x00
%define MEDIA_LASTBLOCK          0x18
%define MEDIA_BLOCK_SIZE         0x10

; UEFI 引导器在设备上寻找 payload 的候选字节偏移。探测时逐偏移、逐块大小
; （512 / 2048）真的读一次并校验 REYNUX 魔数，命中即采用，
; 因此引导介质布局不再和"整盘第 1MB"绑死。
;   0x100000 —— GPT 磁盘镜像（mkimage.py 把镜像头放在 LBA 2048）
;   0x900000 —— ISO 里的 efiboot.img（FAT 区之后的空闲簇，见 mkiso.py）

%define EFI_ALLOCATE_ADDRESS     2
%define EFI_LOADER_DATA          2
%define BY_HANDLE_PROTOCOL       1

; EFI 调用宏（4 参）
; 前置条件：调用点 RSP ≡ 8 (mod 16)（x86-64 MS ABI 的函数体内常态）。
; 别在这里攒 push —— 每多一个 push 就把奇偶翻一次，`sub rsp,0x28` 就不再
; 落在 16 字节边界上，固件里任何一条 movaps 都会 #GP。
; 所以调用点一律保持"净栈"，需要跨调用保存的寄存器用 callee-saved 的
; r12~r15（ABI 保证固件会原样还回来），不要 push。
; ⚠ 传参顺序陷阱：宏按 %2→%3→%4→%5 依次 mov rcx/rdx/r8/r9。
;   所以**后面的实参不能引用被前面实参占用的寄存器**：
;   `..., rcx, r10` 会先 mov rcx,%2 把 rcx 冲掉，再 mov r8,rcx —— 拿到的不是原值。
;   需要传递的值请先放进 r10/r11 这类宏不碰的寄存器再传进来。
%macro EFICALL4 5
    mov rax, %1
    mov rcx, %2
    mov rdx, %3
    mov r8, %4
    mov r9, %5
    sub rsp, 0x28
    call rax
    add rsp, 0x28
%endmacro

; EFI 调用宏（5 参，第 5 参在栈）
; 第 5 参必须正好落在 callee 眼里的 [rsp+0x28]，等价于 call 前的 [rsp+0x20]。
; 旧写法 `sub rsp,0x20` + `push %6` 把参数压在 [rsp]（call 前下移 0x20），
; 固件于是从没初始化过的栈槽里取第 5 参：LocateHandleBuffer 拿到的
; Buffer 指针是垃圾，真正的 handles_buf 永远是 0，随后 `mov r13,[handles_buf]`
; 得到 0，循环里 [r13] 解引用野指针 → 野跳（#UD，RIP=0x40）。
%macro EFICALL5 6
    mov rax, %1
    mov rcx, %2
    mov rdx, %3
    mov r8, %4
    mov r9, %5
    sub rsp, 0x28
    mov qword [rsp + 0x20], %6
    call rax
    add rsp, 0x28
%endmacro

; EFI 调用宏（6 参，第 5、6 参在栈）
; BootServices->OpenProtocol 是 6 参：
;   (Handle, Protocol, Interface**, AgentHandle, ControllerHandle, Attributes)
; 之前误用 5 参宏，等于把 Attributes 让给栈上的垃圾值、ControllerHandle
; 又错填了 BY_HANDLE_PROTOCOL(1) —— 固件直接判参数非法，
; 每个句柄都 Open 失败，最后 r15 仍是 0 → 报 "no block device"。
; 栈参数落点：第 5 参 call 前在 [rsp+0x20]，第 6 参在 [rsp+0x28]。
; 0x38 ≡ 8 (mod 16)，配合调用点 RSP ≡ 8，call 时正好 16 字节对齐。
%macro EFICALL6 7
    mov rax, %1
    mov rcx, %2
    mov rdx, %3
    mov r8, %4
    mov r9, %5
    sub rsp, 0x38
    mov qword [rsp + 0x20], %6
    mov qword [rsp + 0x28], %7
    call rax
    add rsp, 0x38
%endmacro

; ---------------------------------------------------------------- 诊断宏 ----
; 只在 `nasm -dDBGPROBE=1` 时汇编进来；常规构建里 DBGX 展开为空，
; serial_puthex64 与所有 dbg 字符串都不进映像 —— 不需要事后手工删探针。
%ifdef DBGPROBE
%macro DBGX 2
    push rax
    push rsi
    lea rsi, [%1]
    call serial_puts
    mov rax, %2
    call serial_puthex64
    pop rsi
    pop rax
%endmacro
%else
%macro DBGX 2
%endmacro
%endif

; ============================================================= PE 头 ======
section .head start=0
dos_header:
    db 'M', 'Z'
    times 0x3A db 0
    dd pe_header

pe_header:
    db 'P', 'E', 0, 0
    dw 0x8664                         ; AMD64
    dw 2                              ; NumberOfSections (.text + .reloc)
    dd 0, 0, 0                        ; Time/SymTable/Syms
    dw section_table - optional_hdr   ; SizeOfOptionalHeader
    dw 0x0022                         ; EXECUTABLE_IMAGE|LARGE_ADDRESS_AWARE

optional_hdr:
    dw 0x20B                          ; PE32+
    db 14, 0
    dd 0x200                          ; SizeOfCode
    dd 0, 0
    dd efi_main                       ; AddressOfEntryPoint (RVA)
    dd 0x1000                         ; BaseOfCode
    dq 0                              ; ImageBase
    dd 0x1000                         ; SectionAlignment
    dd 0x200                          ; FileAlignment
    dw 1, 0
    dw 0, 0
    dw 6, 0
    dd 0
    dd SIZE_OF_IMAGE
    dd 0x200                          ; SizeOfHeaders
    dd 0                              ; CheckSum
    dw 10                             ; Subsystem = EFI_APPLICATION
    dw 0                              ; DLLCharacteristics
    dq 0x100000                       ; StackReserve
    dq 0x2000                         ; StackCommit
    dq 0x100000                       ; HeapReserve
    dq 0x2000                         ; HeapCommit
    dd 0                              ; LoaderFlags
    dd 16                             ; NumberOfRvaAndSizes
    ; ---- 数据目录（16 项 × 8 字节）----
    dd 0, 0                           ; [0] EXPORT
    dd 0, 0                           ; [1] IMPORT
    dd 0, 0                           ; [2] RESOURCE
    dd 0, 0                           ; [3] EXCEPTION
    dd 0, 0                           ; [4] SECURITY
    dd RELOC_RVA, RELOC_SIZE          ; [5] BASERELOC —— 必须非空！
    times 10*8 db 0                   ; [6..15]

section_table:
    ; 注意：节名必须是恰好 8 字节。不要写成 db '.t','e','x','t',0,0,0,0
    ; —— NASM 会把 '.t' 当成 2 字节字符串，整个节表错位 1 字节，
    ; 导致 VirtualSize/VirtualAddress/Characteristics 全部无效，固件无法加载。
    db '.text', 0, 0, 0
    dd text_vsize                     ; VirtualSize
    dd 0x1000                         ; VirtualAddress
    dd text_fsize                     ; SizeOfRawData
    dd 0x200                          ; PointerToRawData
    dd 0, 0
    dw 0, 0
    dd 0x60000020                     ; CODE|EXECUTE|READ

    db '.reloc', 0, 0                  ; 恰好 8 字节
    dd RELOC_SIZE                     ; VirtualSize
    dd RELOC_RVA                      ; VirtualAddress
    dd RELOC_SIZE                     ; SizeOfRawData
    dd RELOC_RAW                      ; PointerToRawData
    dd 0, 0
    dw 0, 0
    dd 0x42000040                     ; INITIALIZED_DATA|READ

    times 0x200-($-$$) db 0

; ============================================================ 代码 ========
section .text follows=.head vstart=0x1000

efi_main:
    mov [image_handle], rcx
    mov [sys_table], rdx
    ; 这里不能 push rbp —— 入口时 RSP ≡ 8 (mod 16)，压一个 8 字节就把奇偶
    ; 翻成 0，后面所有 EFICALL 的 `sub rsp,0x28` 都落到 8 的偏移上，
    ; 固件里的 movaps / SSE 保存会因为栈未对齐而 #GP。
    ; 本函数不存在 ret（要么跳内核要么挂死），也不需要帧指针。

    lea rsi, [msg_banner]
    call print_ascii

    ; COM1 必须自己编程（EFI 下没有实模式阶段替我们做过），
    ; 否则后续内核的输出会被固件残留的 LCR 削成乱码。
    call serial_init
    ; 必须从 [sys_table] 取回 SystemTable 再取 BootServices。
    ; 不能直接 `mov rbx,[rdx+0x60]` —— rdx 是调用参数寄存器，
    ; 上面的 print_ascii（以及 serial_init 对 dx 的写入）早就把 rdx 冲掉了。
    ; 之前这里读的是被冲掉的 rdx，BootServices 拿到 0，
    ; LocateHandleBuffer 的 `mov rax,[rbx+0x138]` 于是从 [0x138] 取函数指针
    ; → call 到野地址 → 固件报 #UD，RIP=0x40。
    mov rbx, [sys_table]
    mov rbx, [rbx + ST_BOOT_SERVICES]
    mov [boot_services], rbx

    ; ---- 线性帧缓冲（GOP）------------------------------------------------
    ; 必须**在 GetMemoryMap 之前**做：SetMode 会改变内存映射，先取映射再换
    ; 模式的话那个键在 ExitBootServices 时已经失效（EFI_INVALID_PARAMETER），
    ; 症状是"引导器卡在 ExitBootServices 失败"。
    ; gop_setup 会破坏 rbx，所以回来之后重新取一次 BootServices。
    call gop_setup
    mov rbx, [boot_services]

    ; ---- 枚举 BlockIo，取 LastBlock 最大者（整盘）------------------------
    lea rsi, [guid_blockio]
    lea r10, [handles_count]
    lea r11, [handles_buf]
    EFICALL5 [rbx + BS_LOCATE_HANDLE_BUFFER], 2, rsi, 0, r10, r11
    test rax, rax
    jnz .fail_bs

    mov r12, [handles_count]
    mov r13, [handles_buf]
    xor r15, r15                       ; 命中 payload 的 BlockIo*
    mov qword [best_hdr_lba], 0
    DBGX dbg_cnt, r12                 ; 诊断：共枚举到几个 BlockIo 句柄
.bloop:
    test r12, r12
    jz  .bloop_done
    lea rsi, [guid_blockio]
    ; Interface** 必须经 r11 传：宏内部是 `mov rdx,%3` 在前、`mov r8,%4` 在后，
    ; 直接把 rdx 当第 4 参的话，读到的已经是 %3 写进去的值（&guid_blockio），
    ; 固件会把 BlockIo 接口指针写进只读的 GUID 里，而 bio 永远是 0。
    lea r11, [bio]                 ; Interface** —— 必须是 bio 的地址，不是 [bio]
    ; r12~r15 是 callee-saved（MS ABI），固件必须原样保留，所以不需要
    ; push/pop 保护；而 5 个 push 会把 RSP 奇偶翻一次，破坏 EFICALL 的对齐。
    ; 第 6 参 Attributes = BY_HANDLE_PROTOCOL，ControllerHandle 必须为 0。
    EFICALL6 [rbx + BS_OPEN_PROTOCOL], [r13], rsi, r11, [image_handle], 0, BY_HANDLE_PROTOCOL
    DBGX dbg_ops, rax                   ; 诊断：OpenProtocol 状态
    test rax, rax
    jnz .bnext
    mov rcx, [bio]
    test rcx, rcx
    jz  .bnext
    mov [cur_bio], rcx
    mov rcx, [rcx + BIO_MEDIA]          ; Media 为 NULL 的句柄必须跳过
    test rcx, rcx
    jz  .bnext
    mov eax, [rcx + MEDIA_ID]
    mov [cur_media_id], eax
    ; 这里**故意不读 BlockSize / LastBlock**。
    ; 实测（VMware 的 x64 UEFI 固件）：Media 里 LastBlock 出现在 +0x18，
    ; 而按 UEFI 规范 +0x18 应该是 BlockSize（+0x10 那个位置实测恒为 0）。
    ; 与其赌各家固件的结构偏移，不如只依赖协议里稳定的部分：
    ;   Media 指针在 +0x08、Read 在 +0x18、"读失败会返回错误码"。
    ; 而且块大小也不能假设是 512：ISO 上的设备（CD 裸设备、以及 El Torito
    ; 给引导映像建的逻辑设备）一律是 2048，直接读 512 字节会拿到
    ; EFI_BAD_BUFFER_SIZE(4)。所以这里对每个候选偏移先试 512 再试 2048，
    ; 读成功且首 8 字节是 REYNUX 才认账。
    lea rbp, [probe_bases]
.pbase:
    mov r14, [rbp]                      ; 候选字节偏移
    test r14, r14
    jz  .bnext                          ; 候选表尾（0 结束）
    add rbp, 8
    DBGX dbg_base, r14
    mov dword [kb_bsize], 512
.pbs:
    mov eax, dword [kb_bsize]
    mov rsi, r14
    cmp eax, 512
    jne .lba2k
    shr rsi, 9                          ; 字节偏移 → 512B LBA
    jmp .lbagot
.lba2k:
    shr rsi, 11                         ; 字节偏移 → 2048B LBA
.lbagot:
    mov edi, eax                        ; 读一个整块
    lea r11, [hdr_buf]
    mov r10, [cur_bio]
    EFICALL5 [r10 + BLOCKIO_READ], [cur_bio], [cur_media_id], rsi, rdi, r11
    DBGX dbg_rd, rax
    test rax, rax
    jz  .bsok
    cmp dword [kb_bsize], 512
    jne .pbase                          ; 512/2048 都读不动 → 换基址
    mov dword [kb_bsize], 2048
    jmp .pbs
.bsok:
    lea rsi, [hdr_buf]
    lea rdi, [img_magic]
    mov rax, [hdr_buf]
    DBGX dbg_mg, rax
    mov ecx, 8
    repe cmpsb
    je  .bshit
.bsnomatch:
    cmp dword [kb_bsize], 512
    jne .pbase                          ; 2048 也对不上 → 换基址
    mov dword [kb_bsize], 2048
    jmp .pbs
.bshit:
    ; 命中：记录设备、块大小、头所在 LBA 与换算参数
    mov r15, [cur_bio]
    mov eax, dword [kb_bsize]
    mov [best_bsize], eax
    mov rcx, r14
    cmp eax, 512
    jne .m2k
    shr rcx, 9
    mov dword [best_shift], 0           ; 头里 LBA 字段(512B) → 设备 LBA 需右移
    jmp .mstore
.m2k:
    shr rcx, 11
    mov dword [best_shift], 2
.mstore:
    mov [best_hdr_lba], rcx
    mov ecx, eax
    dec ecx
    mov [best_mask], ecx                ; 读长度需按块大小对齐
    jmp .bloop_done
.bnext:
    add r13, 8
    dec r12
    jmp .bloop
.bloop_done:
    test r15, r15
    jz  .fail_nobio
    mov [best_bio], r15
    mov rcx, [r15 + BIO_MEDIA]
    mov [best_media], rcx
    mov eax, [rcx + MEDIA_ID]
    mov [best_media_id], eax
    ; ---- 读镜像头 ---------------------------------------------------------
    mov esi, dword [best_hdr_lba]
    mov edi, dword [best_bsize]
    lea r11, [hdr_buf]
    mov r10, [best_bio]
    EFICALL5 [r10 + BLOCKIO_READ], [best_bio], [best_media_id], rsi, rdi, r11
    test rax, rax
    jnz .fail_read
    lea rsi, [hdr_buf]
    lea rdi, [img_magic]
    mov ecx, 8
    repe cmpsb
    jne .fail_hdr

    ; ---- 分配目标物理页 ---------------------------------------------------
    mov eax, [hdr_buf + HDR_KERNEL_SECTORS]
    add eax, 7
    shr eax, 3
    mov r11, rax                        ; 页数必须走 r11：宏里 rcx 先被 %2 覆盖，
    mov dword [alloc_addr], 0x100000    ; 直接传 rcx 会让 Pages 恒等于 EFI_ALLOCATE_ADDRESS(2)
    lea r10, [alloc_addr]
    EFICALL4 [rbx + BS_ALLOCATE_PAGES], EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, r11, r10
    test rax, rax
    jnz .fail_alloc

    mov eax, [hdr_buf + HDR_INITRD_SECTORS]
    mov [initrd_sect], eax
    test eax, eax
    jz  .no_initrd_alloc
    add eax, 7
    shr eax, 3
    mov r11, rax
    mov dword [alloc_addr], 0x800000
    lea r10, [alloc_addr]
    EFICALL4 [rbx + BS_ALLOCATE_PAGES], EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, r11, r10
    test rax, rax
    jnz .fail_alloc
.no_initrd_alloc:
    mov dword [alloc_addr], 0x90000
    mov r11, 6                          ; 6 页页表（含 identity PDPT）
    lea r10, [alloc_addr]
    EFICALL4 [rbx + BS_ALLOCATE_PAGES], EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, r11, r10
    test rax, rax
    jnz .fail_alloc
    mov dword [alloc_addr], 0x60000
    mov r11, 1
    lea r10, [alloc_addr]
    EFICALL4 [rbx + BS_ALLOCATE_PAGES], EFI_ALLOCATE_ADDRESS, EFI_LOADER_DATA, r11, r10
    test rax, rax
    jnz .fail_alloc

    ; ---- 读内核与 initrd --------------------------------------------------
    ; 头里的 kernel/initrd 字段是**512B 扇区号**（与 mkimage.py / mkiso.py 一致），
    ; 换到 2048B 块设备上要右移 2 位（best_shift）；读长度也必须按块大小对齐，
    ; 否则 CD 侧会以 EFI_BAD_BUFFER_SIZE 失败。这样两种介质共用同一份 loader。
    mov esi, dword [hdr_buf + HDR_KERNEL_LBA]
    mov ecx, dword [best_shift]
    shr esi, cl
    mov edi, dword [hdr_buf + HDR_KERNEL_SECTORS]
    shl edi, 9
    mov eax, dword [best_mask]
    add edi, eax
    not eax
    and edi, eax
    mov r10, [best_bio]
    EFICALL5 [r10 + BLOCKIO_READ], [best_bio], [best_media_id], rsi, rdi, 0x100000
    test rax, rax
    jnz .fail_read

    mov ecx, [initrd_sect]
    test ecx, ecx
    jz  .no_initrd_read
    mov esi, dword [hdr_buf + HDR_INITRD_LBA]
    mov edi, ecx
    shl edi, 9
    mov ecx, dword [best_shift]
    shr esi, cl
    mov eax, dword [best_mask]
    add edi, eax
    not eax
    and edi, eax
    mov r10, [best_bio]
    EFICALL5 [r10 + BLOCKIO_READ], [best_bio], [best_media_id], rsi, rdi, 0x800000
    test rax, rax
    jnz .fail_read
.no_initrd_read:

    ; ---- 构建页表 ---------------------------------------------------------
    mov rax, PDPT_HHDM_PHYS | 3
    mov [PML4_PHYS + 256*8], rax
    mov rax, PDPT_KERN_PHYS | 3
    mov [PML4_PHYS + 511*8], rax
    mov rax, PDPT_IDENT_PHYS | 3
    mov [PML4_PHYS + 0*8], rax          ; 临时 identity（内核可撤销）
    mov rax, PD_HHDM_PHYS | 3
    mov [PDPT_HHDM_PHYS], rax
    mov rax, PD_KERN_PHYS | 3
    mov [PDPT_KERN_PHYS + 510*8], rax
    mov rax, 0x83                        ; 1GB 大页 identity（切换过渡用）
    mov [PDPT_IDENT_PHYS], rax
    ; HHDM：phys 0..1GB，2MB 页
    mov rax, 0x83
    mov rcx, PD_HHDM_PHYS
    mov rdx, 512
.hhdm_fill:
    mov [rcx], rax
    add rax, 0x200000
    add rcx, 8
    dec rdx
    jnz .hhdm_fill
    ; 内核区：PML4[511] → PDPT_KERN[510] → PD_KERN[0..7]
    ;   虚拟基址 = 0xFFFFFFFF80000000，覆盖 phys 0..16MB（2MB 大页 ×8）。
    ;   内核入口 0xFFFFFFFF80100000 = 基址 + 1MB，落在 PD_KERN[0] 内，
    ;   所以必须从索引 0 开始填（之前误填在 448，导致入口地址未映射 → #PF）。
    mov rax, 0x83
    mov rcx, PD_KERN_PHYS
    mov rdx, 8
.kern_fill:
    mov [rcx], rax
    add rax, 0x200000
    add rcx, 8
    dec rdx
    jnz .kern_fill
    ; ---- bootinfo 固定字段 ------------------------------------------------
    lea rsi, [bi_magic_str]
    mov rdi, BOOTINFO_PHYS
    mov ecx, 8
    rep movsb
    mov dword [BOOTINFO_PHYS + 0x08], 2
    mov dword [BOOTINFO_PHYS + 0x0C], 0
    mov dword [BOOTINFO_PHYS + BI_FLAGS], 2        ; REYNUX_BOOT_FROM_UEFI
    mov dword [BOOTINFO_PHYS + BI_FLAGS + 4], 0
    mov eax, [hdr_buf + HDR_LOAD_PHYS]
    mov [BOOTINFO_PHYS + BI_KPHYS], eax
    mov dword [BOOTINFO_PHYS + BI_KPHYS + 4], 0
    mov eax, [hdr_buf + HDR_KERNEL_SECTORS]
    shl eax, 9
    mov [BOOTINFO_PHYS + BI_KSIZE], eax
    mov dword [BOOTINFO_PHYS + BI_KSIZE + 4], 0
    cmp dword [initrd_sect], 0
    je  .nord
    mov dword [BOOTINFO_PHYS + BI_INITRD], 0x800000
    mov dword [BOOTINFO_PHYS + BI_INITRD + 4], 0
    mov eax, [initrd_sect]
    shl eax, 9
    mov [BOOTINFO_PHYS + BI_INITRD_SZ], eax
    mov dword [BOOTINFO_PHYS + BI_INITRD_SZ + 4], 0
    jmp .rdok
.nord:
    mov qword [BOOTINFO_PHYS + BI_INITRD], 0
    mov qword [BOOTINFO_PHYS + BI_INITRD_SZ], 0
.rdok:
    mov qword [BOOTINFO_PHYS + BI_LAPIC], 0

    ; ---- 帧缓冲（GOP 结果；全 0 = 没拿到，内核回落 VGA 文本）-------------
    ; gop_setup 早在 GetMemoryMap 之前就跑完了，这里只是把结果抄进 ABI。
    mov rax, [fb_phys]
    mov [BOOTINFO_PHYS + BI_FB_PHYS], rax
    mov rax, [fb_size]
    mov [BOOTINFO_PHYS + BI_FB_SIZE], rax
    mov eax, [fb_w]
    mov [BOOTINFO_PHYS + BI_FB_W], eax
    mov eax, [fb_h]
    mov [BOOTINFO_PHYS + BI_FB_H], eax
    mov eax, [fb_pitch]
    mov [BOOTINFO_PHYS + BI_FB_PITCH], eax
    mov eax, [fb_fmt]
    mov [BOOTINFO_PHYS + BI_FB_FMT], eax

    ; ---- RSDP：配置表找 ACPI 2.0 -----------------------------------------
    ; 注意这里用 r10 而不是 rbx 装 SystemTable！rbx 此刻必须仍等于 BootServices，
    ; 因为后面 GetMemoryMap / ExitBootServices 都是 [rbx + 偏移] 形式调用的。
    ; 原先写 mov rbx,[sys_table]，于是 [rbx+0x38] 取到的是 SystemTable 的
    ; ConsoleOutHandle —— 那是 EDK2 里指向 IHANDLE 的**数据指针**，不是函数。
    ; 把它当函数 call 就跳进 'hndl' 魔数里执行 → 固件 #UD
    ; （RIP 落在固件区、"Can't find image information"，极难定位）。
    mov r10, [sys_table]
    mov rcx, [r10 + ST_NUM_CONFIG_ENTRIES]
    mov rdx, [r10 + ST_CONFIG_TABLE]
    test rcx, rcx
    jz  .rsdp_done
.rsdp_loop:
    lea rsi, [guid_acpi20]
    mov rdi, rdx
    push rcx
    mov ecx, 4
    repe cmpsd
    pop rcx
    je  .rsdp_found
    add rdx, 24
    dec rcx
    jnz .rsdp_loop
    jmp .rsdp_done
.rsdp_found:
    mov rax, [rdx + 16]
    mov [BOOTINFO_PHYS + BI_RSDP], rax
.rsdp_done:
    ; ---- GetMemoryMap（在最后一次分配之后）--------------------------------
    mov qword [mm_size], 16384
    lea r10, [mm_size]
    lea r11, [mm_buf]
    lea r12, [mm_key]
    lea rsi, [mm_desc_size]
    lea rdi, [mm_desc_ver]
    EFICALL5 [rbx + BS_GET_MEMORY_MAP], r10, r11, r12, rsi, rdi
    test rax, rax
    jnz .fail_gmm

    ; 转换 EFI 内存图 → ReyNux memmap
    lea r8, [mm_buf]
    mov r10, [mm_desc_size]
    mov r13, [mm_size]
    xor r11, r11
    mov r12, BOOTINFO_PHYS + BI_MM_ENTRIES
.mm_loop:
    test r13, r13
    jle .mm_done
    mov eax, [r8]
    cmp eax, 7
    jne .t2
    mov eax, 1
    jmp .tgot
.t2:
    cmp eax, 9
    jne .t3
    mov eax, 3
    jmp .tgot
.t3:
    cmp eax, 10
    jne .t4
    mov eax, 4
    jmp .tgot
.t4:
    cmp eax, 8
    jne .t5
    mov eax, 5
    jmp .tgot
.t5:
    mov eax, 6
.tgot:
    mov rcx, [r8 + 0x08]
    mov [r12], rcx
    mov rdx, [r8 + 0x18]
    shl rdx, 12
    mov [r12 + 8], rdx
    mov [r12 + 16], eax
    mov dword [r12 + 20], 0
    add r12, 24
    inc r11
    add r8, r10
    sub r13, r10
    jmp .mm_loop
.mm_done:
    mov [BOOTINFO_PHYS + BI_MM_COUNT], r11d
    ; ---- ExitBootServices（失败重试一次）----------------------------------
    EFICALL4 [rbx + BS_EXIT_BOOT_SERVICES], [image_handle], [mm_key], 0, 0
    test rax, rax
    jz  .ebs_ok
    mov qword [mm_size], 16384
    lea r10, [mm_size]
    lea r11, [mm_buf]
    lea r12, [mm_key]
    lea rsi, [mm_desc_size]
    lea rdi, [mm_desc_ver]
    EFICALL5 [rbx + BS_GET_MEMORY_MAP], r10, r11, r12, rsi, rdi
    EFICALL4 [rbx + BS_EXIT_BOOT_SERVICES], [image_handle], [mm_key], 0, 0
    test rax, rax
    jnz .fail_ebs
.ebs_ok:
    ; ---- 切换到自己的 GDT → CR3 → 内核 ------------------------------------
    cli
    lgdt [gdt_desc]
    push qword 0x08
    lea rax, [.cs64]
    push rax
    retfq
.cs64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rax, PML4_PHYS
    lea rsi, [msg_to_kern]
    call serial_puts
    mov cr3, rax
    mov rsp, HHDM_BASE + 0x70000
    mov rdi, HHDM_BASE + BOOTINFO_PHYS
    mov rax, KERNEL_VMA
    jmp rax

; ------------------------------------------------------------ 失败路径 ----
.fail_bs:
    lea rsi, [msg_bs_err]
    jmp print_and_hang
.fail_nobio:
    lea rsi, [msg_nobio_err]
    jmp print_and_hang
.fail_read:
    lea rsi, [msg_read_err]
    jmp print_and_hang
.fail_hdr:
    lea rsi, [msg_hdr_err]
    jmp print_and_hang
.fail_alloc:
    lea rsi, [msg_alloc_err]
    jmp print_and_hang
.fail_gmm:
    lea rsi, [msg_gmm_err]
    jmp print_and_hang
.fail_ebs:
    lea rsi, [msg_ebs_err]
print_and_hang:
    push rsi
    ; 失败信息同时打到 ConOut 和 COM1。
    ; 之前只打 ConOut，headless（nogui）下屏幕上什么都看不到，
    ; 失败就只剩"引导器没输出"这一种现象，完全没法定位是哪一步挂了。
    ; print_ascii 内部会把 rsi 还原，所以紧接着还能给 serial_puts 用。
    call print_ascii
    call serial_puts
.hang:
    hlt
    jmp .hang

; ------------------------------------------------------------ 串口 ------
; EFI 固件下**不存在实模式阶段**，serial32.inc 里那句"COM1 的编程在实模式阶段
; 已经做过"在这里根本不成立 —— 引导器从没碰过 0x3F8，只能捡固件留下的残局。
; 实测后果：不初始化就直接写 THR，VMware 抓到的是被固件残留 LCR 削过的字节
; （整体落进 5 位以下，banner/日志全成乱码）。
; 所以 UEFI 路径必须自己把 COM1 编程一遍，和内核 console.c 的
; serial_init_port() 保持逐字节一致。
%define COM1 0x3F8

serial_init:
    mov dx, COM1+1
    xor al, al
    out dx, al              ; IER = 0（关中断）
    mov dx, COM1+3
    mov al, 0x80
    out dx, al              ; DLAB = 1
    mov dx, COM1+0
    mov al, 1
    out dx, al              ; 除数低字节 = 1 → 115200
    mov dx, COM1+1
    xor al, al
    out dx, al              ; 除数高字节 = 0
    mov dx, COM1+3
    mov al, 0x03
    out dx, al              ; DLAB = 0，8N1
    mov dx, COM1+2
    mov al, 0xC7
    out dx, al              ; FIFO 使能 + 清空
    mov dx, COM1+4
    mov al, 0x0B
    out dx, al              ; DTR | RTS | OUT2
    ret

; RSI = ASCIIZ 串。保留 RAX/RDX/RSI。
serial_puts:
    push rax
    push rdx
    push rsi
.loop:
    lodsb
    test al, al
    jz .done
    mov ah, al              ; 字符存 AH，AL 留给状态轮询
.wait:
    mov dx, COM1+5
    in al, dx
    test al, 0x20           ; THRE
    jz .wait
    mov dx, COM1+0
    mov al, ah
    out dx, al
    jmp .loop
.done:
    pop rsi
    pop rdx
    pop rax
    ret

; RAX = 64 位值，打印 16 位十六进制 + CRLF
; （不放在 %ifdef DBGPROBE 里：引导器的图形模式探测在 headless 环境下
;   完全没有别的观测通道，ConOut 看不到，必须能从串口读出来。）
serial_puthex64:
    push rax
    push rbx
    push rcx
    push rdx
    mov rbx, rax
    mov ecx, 16
.ph:
    rol rbx, 4
    mov al, bl
    and al, 0x0F
    cmp al, 10
    jb  .digit
    add al, 7
.digit:
    add al, '0'
    mov ah, al
.pwait:
    mov dx, COM1+5
    in al, dx
    test al, 0x20
    jz  .pwait
    mov dx, COM1+0
    mov al, ah
    out dx, al
    dec ecx
    jnz .ph
    mov al, 13
    call .raw
    mov al, 10
    call .raw
    pop rdx
    pop rcx
    pop rbx
    pop rax
    ret
.raw:
    mov ah, al
.rw:
    mov dx, COM1+5
    in al, dx
    test al, 0x20
    jz  .rw
    mov dx, COM1+0
    mov al, ah
    out dx, al
    ret

; print_ascii：RSI = ASCII 串（0 结尾），转 UTF-16 打到 ConOut
print_ascii:
    push rsi
    push rbx                        ; rbx 是 ABI 的被调用者保存寄存器
    mov rbx, [sys_table]
    mov rbx, [rbx + ST_CON_OUT]
    lea rdi, [utf16_buf]
.conv:
    lodsb
    test al, al
    jz  .done
    mov ah, 0
    stosw
    jmp .conv
.done:
    mov word [rdi], 0
    EFICALL4 [rbx + 0x08], rbx, utf16_buf, 0, 0
    pop rbx
    pop rsi
    ret

; ============================================== GOP：选一个线性帧缓冲 ======
; 目标分辨率 1920x1080（其次 1280x720 / 1024x768），只接受 RGBx/BGRx 这类
; "每像素 4 字节"的格式 —— 内核与用户态的画布都按 u32 写像素。
;
; 为什么在引导器里做：GOP 是 UEFI Boot Services 的协议，ExitBootServices 之后
; 就没了；而 VBE 那一路（BIOS）需要实模式。两个窗口都只在引导阶段开着。
;
; 失败**不是致命错误**：fb_phys 保持 0，内核会回落 VGA 文本控制台
; （老样子）。引导器不能因为"没拿到显卡"就把系统拦下来。
;
; 栈对齐：call 进来时 RSP ≡ 0 (mod 16)，而 EFICALL 要求调用点 RSP ≡ 8 ——
; 所以这里 sub rsp,8 把奇偶扳回来（不能用 push rbp，理由见文件头）。
gop_setup:
    sub rsp, 8

    lea rsi, [msg_gop_probe]
    call serial_puts
    mov rax, [boot_services]
    lea rsi, [guid_gop]
    lea r10, [gop_count]
    lea r11, [gop_buf]
    EFICALL5 [rax + BS_LOCATE_HANDLE_BUFFER], 2, rsi, 0, r10, r11
    mov [gop_status], rax
    test rax, rax
    jnz .none1
    cmp qword [gop_count], 0
    je  .none2
    mov rax, [gop_count]
    call serial_puthex64

    ; ---- 逐个 GOP 句柄试 --------------------------------------------------
    ; 陷阱：LocateHandleBuffer 的 Buffer 出参类型是 **EFI_HANDLE\***，
    ; 也就是 gop_buf 里存的是"句柄数组的地址"，句柄本身还要再解引用一层
    ; （`mov r10,[gop_buf]` 拿到数组，`[r10 + index*8]` 才是句柄）。
    ; 把 [gop_buf] 直接当句柄交给 OpenProtocol，固件会拿数组指针去协议数据库
    ; 里比对 → EFI_INVALID_PARAMETER(2) 或 NOT_FOUND(14)，症状正是"明明枚举
    ; 到了句柄，却一个都打不开"。
    ;
    ; VMware 的 UEFI 还可能同时暴露多个 GOP 实例（多路显示输出），第一个未
    ; 必支持我们要的模式，所以"开协议 → 挑模式 → SetMode"整套对每个句柄跑一遍。
    mov dword [gop_h], 0
.hloop:
    mov eax, [gop_h]
    cmp rax, [gop_count]
    jae .none3                       ; 句柄都试完了，没有一个能用
    mov r10, [gop_buf]
    mov r10, [r10 + rax*8]           ; 数组指针 → 真正的 EFI_HANDLE
    test r10, r10
    jz  .hnext

    ; OpenProtocol(Handle, &guid_gop, &gop_iface, image, 0, BY_HANDLE_PROTOCOL)
    mov rax, [boot_services]
    lea rsi, [guid_gop]
    lea r11, [gop_iface]
    EFICALL6 [rax + BS_OPEN_PROTOCOL], r10, rsi, r11, [image_handle], 0, BY_HANDLE_PROTOCOL
    test rax, rax
    jnz .hnext
    mov rbx, [gop_iface]
    test rbx, rbx
    jz  .hnext

    mov r10, [rbx + GOP_MODE]
    test r10, r10
    jz  .hnext
    mov [gop_mode_ptr], r10
    mov eax, [r10 + GOM_MAXMODE]
    call serial_puthex64

    ; ---- 枚举所有模式，打分挑最合适的一个 --------------------------------
    mov dword [gop_i], 0
    mov dword [gop_best], 0
    mov dword [gop_bestscore], 0
.qloop:
    mov r10, [gop_mode_ptr]
    mov eax, [gop_i]
    cmp eax, [r10 + GOM_MAXMODE]
    jae .qdone

    mov rbx, [gop_iface]
    ; 模式号必须放进宏不碰的寄存器：EFICALL4 先 `mov rax,%1` 取函数指针，
    ; 之后才 `mov rdx,%3` —— 直接把 rax 当第 3 参会拿到刚写进去的函数指针。
    mov r10d, [gop_i]
    lea r8, [gop_qsize]
    lea r9, [gop_qinfo]
    EFICALL4 [rbx + GOP_QUERY_MODE], rbx, r10, r8, r9
    test rax, rax
    jnz .qnext

    mov r11, [gop_qinfo]
    test r11, r11
    jz  .qnext
    mov eax, [r11 + GOMI_FMT]
    cmp eax, 2
    jae .qnext                       ; BitMask/BltOnly：内核画不了
    mov ecx, [r11 + GOMI_W]
    mov [gop_cur_w], ecx
    mov ecx, [r11 + GOMI_H]
    mov [gop_cur_h], ecx

    ; 打分：1920x1080 > 1280x720 > 1024x768 > 其它（按面积，且不超过 1920x1200）
    ;
    ; 为什么 1920x1080 是首选：这是本版的目视验收目标（1080p 全高清）。
    ; 代价是软件渲染的像素量 —— 207 万像素，是 1280x720（92 万）的 2.25 倍。
    ; 这笔开销全靠用户态的**脏矩形 + 三缓冲**兜住：静止时一个像素都不重画，
    ; 只有当内容真的变了才重合成那一小块。若哪天桌面又出现"卡顿"，先怀疑
    ; 脏矩形是否退化成整屏重绘，而不是去降分辨率。
    ; 这里必须与 boot/stage2.asm 的 BIOS 打分**完全一致** —— 两条引导路径
    ; 选出不同分辨率，同一台机器换个固件就会看到桌面布局突变。
    mov eax, [gop_cur_w]
    cmp eax, 1920
    jne .s720
    cmp dword [gop_cur_h], 1080
    jne .s720
    mov eax, 0x40000000
    jmp .score
.s720:
    cmp dword [gop_cur_w], 1280
    jne .s768
    cmp dword [gop_cur_h], 720
    jne .s768
    mov eax, 0x20000000
    jmp .score
.s768:
    cmp dword [gop_cur_w], 1024
    jne .sarea
    cmp dword [gop_cur_h], 768
    jne .sarea
    mov eax, 0x10000000
    jmp .score
.sarea:
    cmp dword [gop_cur_w], 1920
    ja  .qnext
    cmp dword [gop_cur_h], 1200
    ja  .qnext
    mov eax, [gop_cur_w]
    mov ecx, [gop_cur_h]
    imul eax, ecx
.score:
    cmp eax, [gop_bestscore]
    jbe .qnext
    mov [gop_bestscore], eax
    mov ecx, [gop_i]
    mov [gop_best], ecx
.qnext:
    inc dword [gop_i]
    jmp .qloop
.qdone:
    cmp dword [gop_bestscore], 0
    je  .hnext                       ; 这个句柄没有任何可用模式
    mov eax, [gop_best]
    call serial_puthex64

    ; SetMode(gop, best, 0)
    mov r11, [gop_iface]
    mov rax, [r11 + GOP_SET_MODE]
    mov edx, [gop_best]
    EFICALL4 rax, r11, rdx, 0, 0
    test rax, rax
    jnz .hnext

    ; ---- 取回**实际生效**的模式信息（SetMode 不保证等于请求的那个）-------
    mov rbx, [gop_iface]
    mov r10, [rbx + GOP_MODE]
    mov r11, [r10 + GOM_INFO]
    test r11, r11
    jz  .hnext
    mov eax, [r11 + GOMI_FMT]
    cmp eax, 2
    jae .hnext
    mov [fb_fmt], eax
    mov eax, [r11 + GOMI_W]
    mov [fb_w], eax
    mov eax, [r11 + GOMI_H]
    mov [fb_h], eax
    mov eax, [r11 + GOMI_PPSL]
    shl eax, 2                       ; 每像素 4 字节
    mov [fb_pitch], eax
    mov rax, [r10 + GOM_FBBASE]
    mov [fb_phys], rax
    mov rax, [r10 + GOM_FBSIZE]
    mov [fb_size], rax

    ; 一致性检查：宽/高/跨度全非 0，且 pitch*height 不超过固件报的显存大小。
    ; 三者任一为 0 都会让内核算出"零像素画布"或除零，不如换下一个句柄。
    cmp dword [fb_w], 0
    je  .hnext
    cmp dword [fb_h], 0
    je  .hnext
    cmp dword [fb_pitch], 0
    je  .hnext
    cmp qword [fb_phys], 0
    je  .hnext
    mov eax, [fb_pitch]
    mov ecx, [fb_h]
    imul rax, rcx
    cmp rax, [fb_size]
    jbe .ok
    jmp .hnext

.hnext:
    inc dword [gop_h]
    jmp .hloop

; 失败阶段号：headless 下 ConOut 看不见，串口上那个数字就是"卡在哪一步"
; 的唯一证据（1=LocateHandleBuffer 报错 2=句柄数为 0 3=没有可用句柄/模式）。
.none1:
    mov eax, 1
    jmp .none
.none2:
    mov eax, 2
    jmp .none
.none3:
    mov eax, 3
.none:
    mov [gop_stage], eax
    lea rsi, [msg_gop_stage]
    call serial_puts
    call serial_puthex64
    lea rsi, [msg_gop_stat]
    call serial_puts
    mov rax, [gop_status]
    call serial_puthex64
    mov qword [fb_phys], 0
    mov qword [fb_size], 0
    mov dword [fb_w], 0
    mov dword [fb_h], 0
    mov dword [fb_pitch], 0
    mov dword [fb_fmt], 0
    lea rsi, [msg_gop_none]
    call print_ascii
    add rsp, 8
    ret
.ok:
    lea rsi, [msg_gop_ok]
    call print_ascii
    add rsp, 8
    ret

; --------------------------------------------------------------- 数据 ----
align 8
guid_gop:
    ; EFI_GRAPHICS_OUTPUT_PROTOCOL = {9042a9de-23dc-4a38-96fb-7aded080516a}
    dd 0x9042A9DE
    dw 0x23DC, 0x4A38
    db 0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A

align 8
gop_buf:       dq 0
gop_count:     dq 0
gop_iface:     dq 0
gop_mode_ptr:  dq 0
gop_qsize:     dq 0
gop_qinfo:     dq 0
gop_i:         dd 0
gop_h:         dd 0
gop_best:      dd 0
gop_bestscore: dd 0
gop_cur_w:     dd 0
gop_cur_h:     dd 0
fb_phys:       dq 0
fb_size:       dq 0
fb_w:          dd 0
fb_h:          dd 0
fb_pitch:      dd 0
fb_fmt:        dd 0
gop_stage:     dd 0        ; gop_setup 失败阶段号（0=成功），见 .none1..none8
gop_status:    dq 0        ; LocateHandleBuffer 的原始 EFI_STATUS

align 8
guid_blockio:
    ; EFI_BLOCK_IO_PROTOCOL = {964e5b21-6459-11d2-8e39-00a0c969723b}
    ; 注意 Data1 末位是 ...B21，曾经误写成 ...B22 —— 差一个 nibble 就匹配到
    ; 另一个协议，LocateHandleBuffer 照样能返回句柄、OpenProtocol 照样返回
    ; EFI_SUCCESS，但拿到的"接口"根本不是 BlockIo：它的 +0x08 指向代码，
    ; 于是 MediaId 读成 0xE5894855（"push rbp; mov rbp,rsp"），
    ; Read 自然也是野函数 → 固件 #UD。
    dd 0x964E5B21
    dw 0x6459, 0x11D2
    db 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B

guid_acpi20:
    dd 0x8868E871
    dw 0xE4F1, 0x11D3
    db 0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81

img_magic:    db 'R','E','Y','N','I','X',0,0
bi_magic_str: db 'R','E','Y','N','I','X','B','0'

msg_banner:    db 'ReyNux UEFI loader v4.2A', 13, 10, 0
msg_to_kern:   db 'ReyNux UEFI loader: handing off to kernel', 13, 10, 0
msg_gop_ok:    db 'ReyNux: GOP framebuffer ready', 13, 10, 0
msg_gop_none:  db 'ReyNux: no GOP, VGA text fallback', 13, 10, 0
msg_gop_probe: db 'ReyNux: GOP probe', 13, 10, 0
msg_gop_stage: db 'ReyNux: GOP stage=', 0
msg_gop_stat:  db 'ReyNux: GOP status=', 0
%ifdef DBGPROBE
dbg_cnt:   db 'DBG handles=', 0
dbg_ops:   db 'DBG OpenProtocol=', 0
dbg_bs:    db 'DBG BlockSize=', 0
dbg_lb:    db 'DBG LastBlock=', 0
dbg_m0:    db 'DBG media+00=', 0
dbg_m8:    db 'DBG media+08=', 0
dbg_m10:   db 'DBG media+10=', 0
dbg_m18:   db 'DBG media+18=', 0
dbg_m20:   db 'DBG media+20=', 0
dbg_base:  db 'DBG probe base=', 0
dbg_rd:    db 'DBG probe read=', 0
dbg_mg:    db 'DBG magic=', 0
%endif
msg_bs_err:    db 'ReyNux: boot services failed', 13, 10, 0
msg_nobio_err: db 'ReyNux: no block device', 13, 10, 0
msg_read_err:  db 'ReyNux: disk read failed', 13, 10, 0
msg_hdr_err:   db 'ReyNux: bad image header', 13, 10, 0
msg_alloc_err: db 'ReyNux: alloc failed', 13, 10, 0
msg_gmm_err:   db 'ReyNux: GetMemoryMap failed', 13, 10, 0
msg_ebs_err:   db 'ReyNux: ExitBootServices failed', 13, 10, 0

align 8
image_handle:    dq 0
sys_table:       dq 0
boot_services:   dq 0
handles_buf:     dq 0
handles_count:   dq 0
bio:             dq 0
best_bio:        dq 0
best_media:      dq 0
best_media_id:   dq 0
best_hdr_lba:    dq 0          ; 命中设备上镜像头的 LBA（按该设备的块大小计）
best_bsize:      dd 512        ; 命中设备的块大小（512 / 2048）
best_shift:      dd 0          ; 头里 512B 扇区号 → 设备 LBA 的右移量（0 或 2）
best_mask:       dd 0x1FF      ; 读长度按块大小对齐用的掩码
kb_bsize:        dd 512        ; 探测过程中的当前候选块大小
cur_bio:         dq 0          ; 探测循环内当前句柄的 BlockIo*
cur_media_id:    dd 0
probe_bases:     dq 0x100000   ; payload 候选字节偏移（升序，0 结束）
                 dq 0x900000
                 dq 0
alloc_addr:      dq 0
initrd_sect:     dd 0
mm_key:          dq 0
mm_size:         dq 0
mm_desc_size:    dq 0
mm_desc_ver:     dq 0

utf16_buf:       times 256 dw 0
hdr_buf:         times 2048 db 0    ; 探测时可能整块读 2048B（CD 侧块大小）
mm_buf:          times 16384 db 0

align 8
gdt:
    dq 0
    dq 0x00AF9A000000FFFF               ; 0x08 code64
    dq 0x00CF92000000FFFF               ; 0x10 data
gdt_desc:
    dw gdt_desc - gdt - 1
    dq gdt

text_vsize equ $-$$
section .text
text_fsize equ $-$$

; ---------------------------------------------------------------------------
; .reloc 段
;
; 为什么必须有：EDK2 的 PeCoffLoaderLoadImage 里有这段检查（BasePeCoff.c）：
;     if (RelocationsStripped && HeaderImageBase != ActualLoadAddress)  -> 加载失败
; 我们的 ImageBase = 0，而地址 0 不可能被分配，固件必然把镜像搬到别处。
; 所以必须提供一个「非空」的重定位目录，让 RelocationsStripped = FALSE。
;
; 代码本身已经用 `default rel` 做成位置无关，因此只需要修正**数据**里的
; 一个绝对地址：GDT 伪描述符里的基址 `dq gdt`（位于 gdt_desc+2）。
; 其余条目用 IMAGE_REL_BASED_ABSOLUTE(type 0) 填充，固件会直接跳过。
; ---------------------------------------------------------------------------
RELOC_RVA  equ 0x6000
RELOC_SIZE equ 12
RELOC_RAW  equ ((0x200 + text_fsize) + 0x1FF) & ~0x1FF
SIZE_OF_IMAGE equ RELOC_RVA + ((RELOC_SIZE + 0xFFF) & ~0xFFF)

; 待修正字段的 RVA。写成 `0x1000 + (sym - $$)` 而不是直接用 `sym`：
; NASM 在 -f bin 下把裸符号视为「可重定位量」，对它做 & / 取模会报错，
; 减去段基址 $$ 后才得到一个可以参与位运算的纯标量。
GDT_FIX_RVA equ 0x1000 + (gdt_desc - $$) + 2

section .reloc follows=.text vstart=RELOC_RVA align=0x200
    dd GDT_FIX_RVA & ~0xFFF                       ; PageRVA
    dd RELOC_SIZE                                 ; BlockSize = 8 + 2 + 2 填充
    dw (10 << 12) | (GDT_FIX_RVA & 0xFFF)         ; IMAGE_REL_BASED_DIR64
    dw 0                                          ; ABSOLUTE，忽略
