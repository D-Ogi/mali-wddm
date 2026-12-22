/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/* Position-independent flat binary linker script for E01b AArch64 probe. */

ENTRY(_start)

SECTIONS {
    . = 0x0;

    .text : {
        KEEP(*(.text.head))
        *(.text .text.*)
    }

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(16) {
        *(.data .data.*)
    }

    .bss : ALIGN(16) {
        _bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        _bss_end = .;
    }

    . = ALIGN(4096);
    _image_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
