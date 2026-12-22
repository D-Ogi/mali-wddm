/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Position-independent AArch64 EL1/EL0 synchronous Undefined-Instruction trap stub
 * emulating ARMv8.1 LSE atomics (LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/
 * SWP/CAS/CASP), ARMv8.3 RCPC (LDAPR/LDAPRB/LDAPRH), and ARMv8.4 RCPC2 (LDAPUR/STLUR) using
 * native ARMv8.0 LDAXR/STLXR/LDAXP/STLXP/DMB primitives.
 *
 * Relocated at ExitBootServices into ntoskrnl.exe .text page slack; only two branch
 * instructions (MagiEl1OrigJump and MagiEl0OrigJump) are patched by MagiArmv8CompatDxe.c.
 */

.section .text.MagiLseStub, "ax"
.balign 16

.global MagiLseStubStart
.global MagiLseStubEnd
.global MagiEl1EntrySym
.global MagiEl1OrigJumpSym
.global MagiEl1hEntrySym
.global MagiEl1hOrigJumpSym
.global MagiEl0EntrySym
.global MagiEl0OrigJumpSym
.global MagiReadIsar0El1
.global MagiReadIsar1El1

MagiLseStubStart:

/* --------------------------------------------------------------------------
 * Entry 1: Hook at KiArm64ExceptionVectors + 0x000 (EL1 SP0 Synchronous)
 * Replaces: mrs x18, SP_EL0 (0xD5384112)
 * -------------------------------------------------------------------------- */
MagiEl1EntrySym:
    msr     SPSel, #0
    stp     x0, x1, [sp, #-288]!
    mrs     x0, ESR_EL1
    lsr     x1, x0, #26
    cbz     x1, .Lel1_undef
    ldp     x0, x1, [sp], #288
    msr     SPSel, #1
.Lel1_orig:
    mrs     x18, SP_EL0
MagiEl1OrigJumpSym:
    b       .

.Lel1_undef:
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    add     x0,  sp,  #288
    stp     x30, x0,  [sp, #240]        /* regs[30]=x30, regs[31]=orig SP_EL0 */
    mrs     x0,  NZCV
    str     x0,  [sp, #256]

    mrs     x20, ELR_EL1
    ldr     w1,  [x20]
    mov     x0,  sp
    mov     w2,  #0                     /* is_el0 = 0 */
    bl      .Lemu_insn
    cbz     w0,  .Lel1_fallback

    add     x20, x20, #4
    msr     ELR_EL1, x20
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0,  x1,  [sp], #288
    eret

.Lel1_fallback:
    ldr     x0,  [sp, #256]
    msr     NZCV, x0
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0,  x1,  [sp], #288
    msr     SPSel, #1
    b       .Lel1_orig

/* --------------------------------------------------------------------------
 * Entry 1b: Hook at winload.efi VBAR_EL1 + 0x200 (EL1h SPSel=1 Synchronous)
 * Handles early ntoskrnl.exe LSE/LDAPR instructions before KiArm64ExceptionVectors.
 * -------------------------------------------------------------------------- */
MagiEl1hEntrySym:
    stp     x0,  x1,  [sp, #-288]!
    mrs     x0,  ESR_EL1
    lsr     x1,  x0,  #26
    cbz     x1,  .Lel1h_undef
    ldp     x0,  x1,  [sp], #288
MagiEl1hOrigJumpSym:
    b       .

.Lel1h_undef:
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    add     x0,  sp,  #288
    stp     x30, x0,  [sp, #240]        /* regs[30]=x30, regs[31]=orig SP_EL1 */
    mrs     x0,  NZCV
    str     x0,  [sp, #256]

    mrs     x20, ELR_EL1
    ldr     w1,  [x20]
    mov     x0,  sp
    mov     w2,  #0                     /* is_el0 = 0 */
    bl      .Lemu_insn
    cbz     w0,  .Lel1h_fallback

    add     x20, x20, #4
    msr     ELR_EL1, x20
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0,  x1,  [sp], #288
    eret

.Lel1h_fallback:
    ldr     x0,  [sp, #256]
    msr     NZCV, x0
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0,  x1,  [sp], #288
    b       MagiEl1hOrigJumpSym

/* --------------------------------------------------------------------------
 * Entry 2: Hook at El0NonSvc (target of b.ne after cmp x30, #0x15 at +0x400)
 * On entry: SP = SP_EL1 - 0x370, [SP+0x130] = {orig x18, orig x30}, x30 = EC.
 * Replaces: mrs x18, TPIDR_EL1 (0xD538D092)
 * -------------------------------------------------------------------------- */
MagiEl0EntrySym:
    cbz     x30, .Lel0_undef
.Lel0_orig:
    mrs     x18, TPIDR_EL1
MagiEl0OrigJumpSym:
    b       .

.Lel0_undef:
    stp     x0,  x1,  [sp, #-288]!
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]

    /* Copy original EL0 x18 and x30 from Windows trap frame at [sp + 288 + 0x130]. */
    add     x0,  sp,  #288
    ldp     x1,  x2,  [x0, #0x130]
    str     x1,  [sp, #144]             /* regs[18] = orig EL0 x18 */
    mrs     x3,  SP_EL0
    stp     x2,  x3,  [sp, #240]        /* regs[30] = orig EL0 x30, regs[31] = EL0 SP */

    mrs     x20, ELR_EL1
    at      s1e0r, x20
    isb
    mrs     x0,  PAR_EL1
    tbnz    x0,  #0,  .Lel0_fallback

    ldr     w1,  [x20]
    mov     x0,  sp
    mov     w2,  #1                     /* is_el0 = 1 */
    bl      .Lemu_insn
    cbz     w0,  .Lel0_fallback

    add     x20, x20, #4
    msr     ELR_EL1, x20
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0,  x1,  [sp], #288
    add     sp,  sp,  #0x370
    eret

.Lel0_fallback:
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldp     x0,  x1,  [sp], #288
    b       .Lel0_orig

/* --------------------------------------------------------------------------
 * Leaf emulator: w0 = .Lemu_insn(x0 = regs[32], w1 = insn, w2 = is_el0)
 * Preserves x19..x30 and sp. Uses x0..x17 only.
 * -------------------------------------------------------------------------- */
.Lemu_insn:
    mov     x17, x30                    /* save LR so leaf helpers can use bl/ret */
    mov     x9,  x0                     /* x9  = regs[] */
    mov     w10, w1                     /* w10 = insn */
    mov     w11, w2                     /* w11 = is_el0 */

    /* Extract Rn = bits[9:5], load base address x12 = regs[Rn] (Rn=31 -> SP_EL0). */
    ubfx    w3,  w10, #5, #5
    ldr     x12, [x9, x3, lsl #3]

    /* Extract size = bits[31:30] into w8. */
    lsr     w8,  w10, #30

    /* 1. Check ARMv8.3 LDAPR{B,H,}: (w10 & 0x3FFFFC00) == 0x38BFC000 */
    mov     w4,  #0xFC00
    movk    w4,  #0x3FFF, lsl #16
    and     w5,  w10, w4
    mov     w6,  #0xC000
    movk    w6,  #0x38BF, lsl #16
    cmp     w5,  w6
    b.eq    .Ldo_ldapr

    /* 2. Check ARMv8.1 LSE Atomic ops: (w10 & 0x3F200C00) == 0x38200000 */
    mov     w4,  #0x0C00
    movk    w4,  #0x3F20, lsl #16
    and     w5,  w10, w4
    mov     w6,  #0x0000
    movk    w6,  #0x3820, lsl #16
    cmp     w5,  w6
    b.eq    .Ldo_lse_atomic

    /* 3. Check ARMv8.1 CAS: (w10 & 0x3FA07C00) == 0x08A07C00 */
    mov     w4,  #0x7C00
    movk    w4,  #0x3FA0, lsl #16
    and     w5,  w10, w4
    mov     w6,  #0x7C00
    movk    w6,  #0x08A0, lsl #16
    cmp     w5,  w6
    b.eq    .Ldo_cas

    /* 4. Check ARMv8.1 CASP: (w10 & 0xBFA07C00) == 0x08207C00 */
    mov     w4,  #0x7C00
    movk    w4,  #0xBFA0, lsl #16
    and     w5,  w10, w4
    mov     w6,  #0x7C00
    movk    w6,  #0x0820, lsl #16
    cmp     w5,  w6
    b.eq    .Ldo_casp

    /* 5. Check ARMv8.4 RCPC2 LDAPUR/STLUR: (w10 & 0x3F200C00) == 0x19000000 */
    mov     w4,  #0x0C00
    movk    w4,  #0x3F20, lsl #16
    and     w5,  w10, w4
    mov     w6,  #0x0000
    movk    w6,  #0x1900, lsl #16
    cmp     w5,  w6
    b.eq    .Ldo_rcpc2

.Lemu_fail:
    mov     w0,  #0
    ret     x17

/* Shared EL1/EL0 address translation probes forwarding faults with architectural ESR/FAR. */
.Lprobe_r:
    cbnz    w11, 1f
    at      s1e1r, x12
    b       2f
1:  at      s1e0r, x12
2:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_r
    ret

.Lprobe_w:
    cbnz    w11, 1f
    at      s1e1w, x12
    b       2f
1:  at      s1e0w, x12
2:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_w
    ret

.Lsynth_dabt_w:
    mov     w4,  #0x40                  /* WnR = 1 */
    b       .Lsynth_dabt
.Lsynth_dabt_r:
    mov     w4,  #0x00                  /* WnR = 0 */
.Lsynth_dabt:
    msr     FAR_EL1, x12
    ubfx    x16, x16, #1, #6            /* DFSC from PAR_EL1[6:1] */
    orr     w16, w16, w4
    mov     w5,  #0x0000
    movk    w5,  #0x9600, lsl #16       /* EC=0x25 (same-EL Data Abort), IL=1 */
    cbz     w11, 1f
    movk    w5,  #0x9200, lsl #16       /* EC=0x24 (lower-EL Data Abort), IL=1 */
1:  orr     w16, w16, w5
    msr     ESR_EL1, x16
    isb
    mov     w0,  #0
    ret     x17

/* --- LDAPR{B,H,} --- */
.Ldo_ldapr:
    bl      .Lprobe_r
    cmp     w8,  #0
    b.eq    2f
    cmp     w8,  #1
    b.eq    3f
    cmp     w8,  #2
    b.eq    4f
    ldr     x14, [x12]
    b       5f
2:  ldrb    w14, [x12]
    b       5f
3:  ldrh    w14, [x12]
    b       5f
4:  ldr     w14, [x12]
5:
    dmb     ish
    and     w3,  w10, #31               /* Rt */
    cmp     w3,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x3, lsl #3]
.Lemu_ok:
    mov     w0,  #1
    ret     x17

/* --- ARMv8.1 LSE LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP --- */
.Ldo_lse_atomic:
    ubfx    w7,  w10, #12, #4           /* o3:opc in 0..8 */
    cmp     w7,  #8
    b.hi    .Lemu_fail

    bl      .Lprobe_w
    /* Load Rs operand into x13 (Rs=31 -> 0). */
    ubfx    w3,  w10, #16, #5
    mov     x13, #0
    cmp     w3,  #31
    b.eq    2f
    ldr     x13, [x9, x3, lsl #3]
2:
    /* Dispatch by size (0=8b, 1=16b, 2=32b, 3=64b). */
    cmp     w8,  #3
    b.eq    .Llse64
    cmp     w8,  #2
    b.eq    .Llse32
    cmp     w8,  #1
    b.eq    .Llse16

/* 8-bit LSE */
.Llse8:
    and     w13, w13, #0xFF
.Llse8_loop:
    ldaxrb  w14, [x12]
    /* Compute new in w15 from (w14=old, w13=val, w7=op). */
    cmp     w7,  #0
    b.ne    1f
    add     w15, w14, w13
    b       9f
1:  cmp     w7,  #1
    b.ne    2f
    bic     w15, w14, w13
    b       9f
2:  cmp     w7,  #2
    b.ne    3f
    eor     w15, w14, w13
    b       9f
3:  cmp     w7,  #3
    b.ne    4f
    orr     w15, w14, w13
    b       9f
4:  cmp     w7,  #8
    b.ne    5f
    mov     w15, w13
    b       9f
5:  cmp     w7,  #6
    b.hs    7f
    /* Signed 8-bit SMAX(4)/SMIN(5) */
    sxtb    w4,  w14
    sxtb    w5,  w13
    cmp     w4,  w5
    cmp     w7,  #4
    b.ne    6f
    cmp     w4,  w5
    csel    w15, w14, w13, gt
    b       9f
6:  cmp     w4,  w5
    csel    w15, w14, w13, lt
    b       9f
7:  /* Unsigned 8-bit UMAX(6)/UMIN(7) */
    cmp     w7,  #6
    b.ne    8f
    cmp     w14, w13
    csel    w15, w14, w13, hi
    b       9f
8:  cmp     w14, w13
    csel    w15, w14, w13, lo
9:
    stlxrb  w16, w15, [x12]
    cbnz    w16, .Llse8_loop
    b       .Llse_wb

/* 16-bit LSE */
.Llse16:
    and     w13, w13, #0xFFFF
.Llse16_loop:
    ldaxrh  w14, [x12]
    cmp     w7,  #0
    b.ne    1f
    add     w15, w14, w13
    b       9f
1:  cmp     w7,  #1
    b.ne    2f
    bic     w15, w14, w13
    b       9f
2:  cmp     w7,  #2
    b.ne    3f
    eor     w15, w14, w13
    b       9f
3:  cmp     w7,  #3
    b.ne    4f
    orr     w15, w14, w13
    b       9f
4:  cmp     w7,  #8
    b.ne    5f
    mov     w15, w13
    b       9f
5:  cmp     w7,  #6
    b.hs    7f
    sxth    w4,  w14
    sxth    w5,  w13
    cmp     w7,  #4
    b.ne    6f
    cmp     w4,  w5
    csel    w15, w14, w13, gt
    b       9f
6:  cmp     w4,  w5
    csel    w15, w14, w13, lt
    b       9f
7:  cmp     w7,  #6
    b.ne    8f
    cmp     w14, w13
    csel    w15, w14, w13, hi
    b       9f
8:  cmp     w14, w13
    csel    w15, w14, w13, lo
9:
    stlxrh  w16, w15, [x12]
    cbnz    w16, .Llse16_loop
    b       .Llse_wb

/* 32-bit LSE */
.Llse32:
.Llse32_loop:
    ldaxr   w14, [x12]
    cmp     w7,  #0
    b.ne    1f
    add     w15, w14, w13
    b       9f
1:  cmp     w7,  #1
    b.ne    2f
    bic     w15, w14, w13
    b       9f
2:  cmp     w7,  #2
    b.ne    3f
    eor     w15, w14, w13
    b       9f
3:  cmp     w7,  #3
    b.ne    4f
    orr     w15, w14, w13
    b       9f
4:  cmp     w7,  #8
    b.ne    5f
    mov     w15, w13
    b       9f
5:  cmp     w7,  #4
    b.ne    6f
    cmp     w14, w13
    csel    w15, w14, w13, gt
    b       9f
6:  cmp     w7,  #5
    b.ne    7f
    cmp     w14, w13
    csel    w15, w14, w13, lt
    b       9f
7:  cmp     w7,  #6
    b.ne    8f
    cmp     w14, w13
    csel    w15, w14, w13, hi
    b       9f
8:  cmp     w14, w13
    csel    w15, w14, w13, lo
9:
    stlxr   w16, w15, [x12]
    cbnz    w16, .Llse32_loop
    b       .Llse_wb

/* 64-bit LSE */
.Llse64:
.Llse64_loop:
    ldaxr   x14, [x12]
    cmp     w7,  #0
    b.ne    1f
    add     x15, x14, x13
    b       9f
1:  cmp     w7,  #1
    b.ne    2f
    bic     x15, x14, x13
    b       9f
2:  cmp     w7,  #2
    b.ne    3f
    eor     x15, x14, x13
    b       9f
3:  cmp     w7,  #3
    b.ne    4f
    orr     x15, x14, x13
    b       9f
4:  cmp     w7,  #8
    b.ne    5f
    mov     x15, x13
    b       9f
5:  cmp     w7,  #4
    b.ne    6f
    cmp     x14, x13
    csel    x15, x14, x13, gt
    b       9f
6:  cmp     w7,  #5
    b.ne    7f
    cmp     x14, x13
    csel    x15, x14, x13, lt
    b       9f
7:  cmp     w7,  #6
    b.ne    8f
    cmp     x14, x13
    csel    x15, x14, x13, hi
    b       9f
8:  cmp     x14, x13
    csel    x15, x14, x13, lo
9:
    stlxr   w16, x15, [x12]
    cbnz    w16, .Llse64_loop

.Llse_wb:
    and     w3,  w10, #31               /* Rt */
    cmp     w3,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x3, lsl #3]
    b       .Lemu_ok

/* --- ARMv8.1 CAS{B,H,} --- */
.Ldo_cas:
    bl      .Lprobe_w
    ubfx    w7,  w10, #16, #5           /* Rs = expected / old output */
    mov     x13, #0
    cmp     w7,  #31
    b.eq    2f
    ldr     x13, [x9, x7, lsl #3]
2:
    and     w3,  w10, #31               /* Rt = new value */
    mov     x15, #0
    cmp     w3,  #31
    b.eq    3f
    ldr     x15, [x9, x3, lsl #3]
3:
    cmp     w8,  #3
    b.eq    .Lcas64
    cmp     w8,  #2
    b.eq    .Lcas32
    cmp     w8,  #1
    b.eq    .Lcas16

/* 8-bit CAS */
    and     w13, w13, #0xFF
.Lcas8_loop:
    ldaxrb  w14, [x12]
    cmp     w14, w13
    b.ne    .Lcas_clrex
    stlxrb  w16, w15, [x12]
    cbnz    w16, .Lcas8_loop
    b       .Lcas_wb

/* 16-bit CAS */
.Lcas16:
    and     w13, w13, #0xFFFF
.Lcas16_loop:
    ldaxrh  w14, [x12]
    cmp     w14, w13
    b.ne    .Lcas_clrex
    stlxrh  w16, w15, [x12]
    cbnz    w16, .Lcas16_loop
    b       .Lcas_wb

/* 32-bit CAS */
.Lcas32:
.Lcas32_loop:
    ldaxr   w14, [x12]
    cmp     w14, w13
    b.ne    .Lcas_clrex
    stlxr   w16, w15, [x12]
    cbnz    w16, .Lcas32_loop
    b       .Lcas_wb

/* 64-bit CAS */
.Lcas64:
.Lcas64_loop:
    ldaxr   x14, [x12]
    cmp     x14, x13
    b.ne    .Lcas_clrex
    stlxr   w16, x15, [x12]
    cbnz    w16, .Lcas64_loop
    b       .Lcas_wb

.Lcas_clrex:
    clrex
.Lcas_wb:
    cmp     w7,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x7, lsl #3]
    b       .Lemu_ok

/* --- ARMv8.1 CASP (2x32-bit or 2x64-bit) --- */
.Ldo_casp:
    bl      .Lprobe_w
    ubfx    w7,  w10, #16, #5           /* Rs (even) */
    and     w3,  w10, #31               /* Rt (even) */
    mov     x13, #0
    mov     x4,  #0
    cmp     w7,  #30
    b.hs    2f
    add     x16, x9, x7, lsl #3
    ldp     x13, x4, [x16]              /* expected pair */
2:
    mov     x5,  #0
    mov     x6,  #0
    cmp     w3,  #30
    b.hs    3f
    add     x16, x9, x3, lsl #3
    ldp     x5,  x6, [x16]              /* new pair */
3:
    tbnz    w10, #30, .Lcasp64

/* 2x32-bit CASP */
.Lcasp32_loop:
    ldaxp   w14, w15, [x12]
    cmp     w14, w13
    b.ne    .Lcasp_clrex
    cmp     w15, w4
    b.ne    .Lcasp_clrex
    stlxp   w16, w5, w6, [x12]
    cbnz    w16, .Lcasp32_loop
    b       .Lcasp_wb

/* 2x64-bit CASP */
.Lcasp64:
.Lcasp64_loop:
    ldaxp   x14, x15, [x12]
    cmp     x14, x13
    b.ne    .Lcasp_clrex
    cmp     x15, x4
    b.ne    .Lcasp_clrex
    stlxp   w16, x5, x6, [x12]
    cbnz    w16, .Lcasp64_loop
    b       .Lcasp_wb

.Lcasp_clrex:
    clrex
.Lcasp_wb:
    cmp     w7,  #30
    b.hs    .Lemu_ok
    add     x16, x9, x7, lsl #3
    stp     x14, x15, [x16]
    b       .Lemu_ok

/* --- ARMv8.4 RCPC2 LDAPUR / STLUR --- */
.Ldo_rcpc2:
    sbfx    x13, x10, #12, #9           /* signed imm9 */
    add     x12, x12, x13               /* effective address */
    ubfx    w7,  w10, #22, #2           /* opc: 0=STLUR, 1=LDAPUR, 2=LDAPURS64, 3=LDAPURS32 */
    and     w3,  w10, #31               /* Rt */
    cbnz    w7,  .Lrcpc2_load

    /* STLUR */
    bl      .Lprobe_w
    mov     x14, #0
    cmp     w3,  #31
    b.eq    2f
    ldr     x14, [x9, x3, lsl #3]
2:
    dmb     ish
    cmp     w8,  #0
    b.eq    3f
    cmp     w8,  #1
    b.eq    4f
    cmp     w8,  #2
    b.eq    5f
    str     x14, [x12]
    b       6f
3:  strb    w14, [x12]
    b       6f
4:  strh    w14, [x12]
    b       6f
5:  str     w14, [x12]
6:
    dmb     ish
    b       .Lemu_ok

.Lrcpc2_load:
    bl      .Lprobe_r
    cmp     w7,  #1
    b.ne    .Lrcpc2_signed
    cmp     w8,  #0
    b.eq    2f
    cmp     w8,  #1
    b.eq    3f
    cmp     w8,  #2
    b.eq    4f
    ldr     x14, [x12]
    b       5f
2:  ldrb    w14, [x12]
    b       5f
3:  ldrh    w14, [x12]
    b       5f
4:  ldr     w14, [x12]
5:
    dmb     ish
    cmp     w3,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x3, lsl #3]
    b       .Lemu_ok

.Lrcpc2_signed:
    /* opc=2 (64-bit sign-ext: size 0=sb, 1=sh, 2=sw), opc=3 (32-bit sign-ext: size 0=sb, 1=sh). */
    cmp     w8,  #0
    b.ne    1f
    cmp     w7,  #2
    b.ne    0f
    ldrsb   x14, [x12]
    b       5b
0:  ldrsb   w14, [x12]
    b       5b
1:  cmp     w8,  #1
    b.ne    2f
    cmp     w7,  #2
    b.ne    0f
    ldrsh   x14, [x12]
    b       5b
0:  ldrsh   w14, [x12]
    b       5b
2:  cmp     w8,  #2
    b.ne    .Lemu_fail
    cmp     w7,  #2
    b.ne    .Lemu_fail
    ldrsw   x14, [x12]
    b       5b

.balign 16
MagiLseStubEnd:

/* Helper routines called only during UEFI DXE boot services (not copied to ntoskrnl). */
MagiReadIsar0El1:
    mrs     x0, ID_AA64ISAR0_EL1
    ret

MagiReadIsar1El1:
    mrs     x0, ID_AA64ISAR1_EL1
    ret
