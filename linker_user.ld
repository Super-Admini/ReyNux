/*
 * ReyNux 用户态程序链接脚本
 * 链接到 0x400000（REYNUX_USER_BASE），静态、不可执行位由内核 ELF loader 处理
 */
ENTRY(_start)

SECTIONS
{
    . = 0x400000;

    .text : {
        *(.text._start)
        *(.text)
        *(.text.*)
    }

    .rodata : { *(.rodata) *(.rodata.*) }

    .data : { *(.data) *(.data.*) }

    .bss : {
        __bss_start = .;
        *(.bss) *(.bss.*) *(COMMON)
        __bss_end = .;
    }
}
