/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Position-independent AArch64 Linux Image entry stub for E01b bare-metal read-only probe.
 * Starts with the standard 64-byte AArch64 Linux Image header ("ARM\x64" at 0x38).
 */

    .section .text.head, "ax"
    .global _start
_start:
    /* 0x00: code0 = branch over 64-byte header */
    b       entry_main
    /* 0x04: code1 = nop */
    nop
    /* 0x08: text_offset = 0x80000 */
    .quad   0x0000000000080000
    /* 0x10: image_size (linker computed) */
    .quad   _image_end - _start
    /* 0x18: flags = 0x0A (LE, 4 KB pages, load anywhere in RAM) */
    .quad   0x000000000000000A
    /* 0x20..0x37: reserved */
    .quad   0
    .quad   0
    .quad   0
    /* 0x38: magic = "ARM\x64" */
    .ascii  "ARM\x64"
    /* 0x3C: res5 */
    .word   0

entry_main:
    /* Mask DAIF interrupts and save x0 (FDT physical address from U-Boot) in x19. */
    msr     daifset, #0xf
    mov     x19, x0

    /* Zero .bss using PC-relative adrp/add (100% position independent). */
    adrp    x1, _bss_start
    add     x1, x1, :lo12:_bss_start
    adrp    x2, _bss_end
    add     x2, x2, :lo12:_bss_end
1:
    cmp     x1, x2
    b.hs    2f
    str     xzr, [x1], #8
    b       1b
2:
    /* Establish 16-byte aligned stack at top of internal stack buffer. */
    adrp    x3, _stack_top
    add     x3, x3, :lo12:_stack_top
    mov     sp, x3

    /* Call C entry: e01b_main(uint64_t fdt_phys). */
    mov     x0, x19
    bl      e01b_main

3:
    wfe
    b       3b

    .section .bss.stack, "aw", %nobits
    .balign 16
_stack_bottom:
    .space  16384
_stack_top:
