/*
 * ReyNux Kernel — 链接脚本
 *
 * 内核链接到高半区 REYNUX_KERNEL_VMA = 0xFFFFFFFF80100000（phys 1MB）。
 * .text.boot 必须在最前（loader 直接跳到入口符号 kentry）。
 */
ENTRY(kentry)

KERNEL_VMA = 0xFFFFFFFF80100000;

SECTIONS
{
    . = KERNEL_VMA;

    .text.boot : {
        *(.text.boot)
    }

    .text : {
        *(.text)
        *(.text.*)
    }

    .rodata : {
        *(.rodata)
        *(.rodata.*)
    }

    .data : {
        *(.data)
        *(.data.*)
    }

    .bss : {
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.eh_frame)
        *(.eh_frame_hdr)
        *(.comment)
        *(.note*)
        *(.debug*)
    }
}
