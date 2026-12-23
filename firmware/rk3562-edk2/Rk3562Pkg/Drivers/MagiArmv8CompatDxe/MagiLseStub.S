/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Position-independent AArch64 EL1/EL0 synchronous Undefined-Instruction trap stub
 * emulating ARMv8.1 LSE atomics (LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/
 * SWP/CAS/CASP), ARMv8.3 RCPC (LDAPR/LDAPRB/LDAPRH), and ARMv8.4 RCPC2 (LDAPUR/STLUR) using
 * native ARMv8.0 LDAXR/STLXR/LDAXP/STLXP/DMB primitives.
 *
 * Includes an EL1h Data Abort fixup hook (MagiNtosEl1hFixupSym / MagiEl1hEntrySym) covering
 * [MagiAccessStart, MagiAccessEnd) so concurrent SMP TLB shootdowns (TOCTOU between AT probe
 * and EL1 memory access) cleanly retry via ERET without ever crashing the kernel.
 */

.section .text.MagiLseStub, "ax"
.balign 16

.global MagiLseStubStart
.global MagiLseStubEnd
.global MagiEl1EntrySym
.global MagiEl1OrigJumpSym
.global MagiEl1hEntrySym
.global MagiEl1hOrigJumpSym
.global MagiNtosEl1hEntrySym
.global MagiNtosEl1hOrigJumpSym
.global MagiEl0EntrySym
.global MagiEl0OrigJumpSym
.global MagiReadIsar0El1
.global MagiReadIsar1El1
.global MagiIsPageWritable

MagiLseStubStart:

/* --------------------------------------------------------------------------
 * Entry 1: Hook at KiArm64ExceptionVectors + 0x000 (EL1 SP0 Synchronous)
 * Windows ARM64 does NOT keep a dedicated stack in SP_EL1 during EL1t:
 *   +0x000: mrs x18, SP_EL0
 *   +0x004: and sp, x18, #~0xF
 * Both x18 and SP_EL1 are dead on entry to .Lel1_orig. We stash orig x18 in
 * SP_EL1, check ESR_EL1 with ZERO memory/stack accesses on non-UNDEF traps
 * (safe on guard pages / misaligned SP_EL0), and on EC==0 establish a 16-byte
 * aligned save frame at (SP_EL0 & ~0xF) - 288 just like Windows +0x004.
 * Replaces: mrs x18, SP_EL0 (0xD5384112)
 * -------------------------------------------------------------------------- */
MagiEl1EntrySym:
    mov     sp,  x18                    /* SP_EL1 is dead at +0x004; stash orig x18 */
    mrs     x18, ESR_EL1
    lsr     x18, x18, #26
    cbz     x18, .Lel1_undef
.Lel1_orig:
    mrs     x18, SP_EL0
MagiEl1OrigJumpSym:
    b       .

.Lel1_undef:
    mrs     x18, SP_EL0
    and     x18, x18, #~0xF
    sub     x18, x18, #288
    stp     x0,  x1,  [x18, #0]
    mov     x0,  sp                     /* x0 = orig x18 */
    mov     sp,  x18                    /* SP_EL1 = aligned (SP_EL0 & ~0xF) - 288 */
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x0,  x19, [sp, #144]        /* regs[18]=orig x18, regs[19]=x19 */
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    mrs     x0,  SP_EL0
    stp     x30, x0,  [sp, #240]        /* regs[30]=x30, regs[31]=orig SP_EL0 */
    mrs     x0,  NZCV
    str     x0,  [sp, #256]
    mrs     x20, ELR_EL1
    mrs     x1,  SPSR_EL1
    stp     x20, x1,  [sp, #264]        /* [264]=orig ELR_EL1, [272]=orig SPSR_EL1 */
    str     xzr, [sp, #280]             /* [280]=saved PAN | 1 if FEAT_PAN present */

    /* On ARMv8.1+ FEAT_PAN cores, save entry PAN and clear PAN while reading the faulting
     * instruction word, then mirror orig SPSR_EL1.PAN before emulating data accesses. */
    mrs     x0,  ID_AA64MMFR1_EL1
    ubfx    x0,  x0,  #20, #4
    cbz     x0,  0f
    .inst   0xD5384260                  /* mrs x0, PAN */
    orr     x0,  x0,  #1
    str     x0,  [sp, #280]
    .inst   0xD518427F                  /* msr PAN, xzr */
    isb
0:
    mov     x9,  sp
    mov     w11, #0                     /* is_el0 = 0 */
    bl      .Lfetch_insn
    cmp     w0,  #2
    b.eq    .Lel1_retry

    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    ldr     x0,  [sp, #272]
    and     x0,  x0,  #0x400000         /* mirror SPSR_EL1.PAN (bit 22) without clobbering w1 */
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
    mov     x0,  sp
    mov     w2,  #0
    bl      .Lemu_insn
    cbz     w0,  .Lel1_fallback
    cmp     w0,  #2
    b.eq    .Lel1_retry

    add     x20, x20, #4
    msr     ELR_EL1, x20
.Lel1_retry:
    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    bic     x0,  x0,  #1
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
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
    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    bic     x0,  x0,  #1
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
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
    b       .Lel1_orig

/* --------------------------------------------------------------------------
 * Entry 1b: Hook at winload.efi VBAR_EL1 + 0x200 (EL1h SPSel=1 Synchronous)
 * Handles early ntoskrnl.exe LSE/LDAPR and nested EL1h TOCTOU fixups.
 * -------------------------------------------------------------------------- */
MagiEl1hEntrySym:
    stp     x0,  x1,  [sp, #-288]!
    mrs     x0,  ESR_EL1
    lsr     x1,  x0,  #26
    cbz     x1,  .Lel1h_undef
    cmp     x1,  #0x25
    b.ne    1f
    and     w1,  w0,  #0x3C             /* DFSC[5:2]: only redirect transient MMU faults (0x04..0x0F) */
    cmp     w1,  #0x04
    b.lo    1f
    cmp     w1,  #0x0C
    b.hi    1f
    mrs     x0,  ELR_EL1
    adr     x1,  MagiAccessStart
    cmp     x0,  x1
    b.lo    1f
    adr     x1,  MagiAccessEnd
    cmp     x0,  x1
    b.hs    1f
    adr     x0,  .Ltoctou_abort
    msr     ELR_EL1, x0
    ldp     x0,  x1,  [sp], #288
    eret
1:  ldp     x0,  x1,  [sp], #288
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
    mrs     x1,  SPSR_EL1
    stp     x20, x1,  [sp, #264]
    str     xzr, [sp, #280]

    mrs     x0,  ID_AA64MMFR1_EL1
    ubfx    x0,  x0,  #20, #4
    cbz     x0,  0f
    .inst   0xD5384260                  /* mrs x0, PAN */
    orr     x0,  x0,  #1
    str     x0,  [sp, #280]
    .inst   0xD518427F                  /* msr PAN, xzr */
    isb
0:
    mov     x9,  sp
    mov     w11, #0
    bl      .Lfetch_insn
    cmp     w0,  #2
    b.eq    .Lel1_retry

    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    ldr     x0,  [sp, #272]
    and     x0,  x0,  #0x400000         /* mirror SPSR_EL1.PAN (bit 22) without clobbering w1 */
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
    mov     x0,  sp
    mov     w2,  #0
    bl      .Lemu_insn
    cbz     w0,  .Lel1h_fallback
    cmp     w0,  #2
    b.eq    .Lel1_retry

    add     x20, x20, #4
    msr     ELR_EL1, x20
    b       .Lel1_retry

.Lel1h_fallback:
    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    bic     x0,  x0,  #1
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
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
 * Entry 1c: Hook at ntoskrnl KiArm64ExceptionVectors + 0x200 (EL1h Sync)
 * Windows KiArm64El1hSync immediately overwrites x18 with TPIDR_EL1 & ~0xFFF
 * (kernel ABI KPCR). We inspect ESR_EL1 and probe SP_EL1 alignment + writability
 * with ZERO memory accesses so EL1h guard-page / misaligned-SP traps always reach
 * KiArm64El1hSync without recursive faults, while valid-SP EC=0x00 LSE/RCPC traps
 * and EC=0x25 SMP TOCTOU faults inside [MagiAccessStart, MagiAccessEnd) are handled.
 * -------------------------------------------------------------------------- */
MagiNtosEl1hEntrySym:
    mrs     x18, ESR_EL1
    lsr     x18, x18, #26
    cbz     x18, .Lntos_el1h_chk_sp_undef
    cmp     x18, #0x25
    b.ne    .Lntos_el1h_orig
    mrs     x18, ESR_EL1
    and     w18, w18, #0x3C             /* DFSC[5:2] in 0x04..0x0F (transient MMU fault) */
    cmp     w18, #0x04
    b.lo    .Lntos_el1h_orig
    cmp     w18, #0x0C
    b.hi    .Lntos_el1h_orig
    /* Nested TOCTOU fixup only needs 16 bytes of stack ({x0, x1}), so probe [sp-16] only. */
    mov     x18, sp
    tst     x18, #0xF
    b.ne    .Lntos_el1h_orig
    sub     x18, x18, #16
    at      s1e1w, x18
    isb
    mrs     x18, PAR_EL1
    tbnz    x18, #0, .Lntos_el1h_orig
    stp     x0,  x1,  [sp, #-16]!
    mrs     x0,  ELR_EL1
    adr     x1,  MagiAccessStart
    cmp     x0,  x1
    b.lo    1f
    adr     x1,  MagiAccessEnd
    cmp     x0,  x1
    b.hs    1f
    adr     x0,  .Ltoctou_abort
    msr     ELR_EL1, x0
    ldp     x0,  x1,  [sp], #16
    eret
1:  ldp     x0,  x1,  [sp], #16
    b       .Lntos_el1h_orig

.Lntos_el1h_chk_sp_undef:
    mov     x18, sp
    tst     x18, #0xF
    b.ne    .Lntos_el1h_orig            /* misaligned SP_EL1 -> forward with zero stack touch */
    sub     x18, x18, #288
    at      s1e1w, x18
    isb
    mrs     x18, PAR_EL1
    tbnz    x18, #0, .Lntos_el1h_orig
    mov     x18, sp
    sub     x18, x18, #16
    at      s1e1w, x18
    isb
    mrs     x18, PAR_EL1
    tbnz    x18, #0, .Lntos_el1h_orig
    stp     x0,  x1,  [sp, #-288]!
    mrs     x18, TPIDR_EL1
    and     x18, x18, #~0xFFF
    b       .Lel1h_undef

.Lntos_el1h_orig:
MagiNtosEl1hOrigJumpSym:
    b       .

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
    mrs     x1,  SPSR_EL1
    stp     x20, x1,  [sp, #264]        /* [264]=orig ELR_EL1, [272]=orig SPSR_EL1 */
    str     xzr, [sp, #280]             /* [280]=saved PAN | 1 if FEAT_PAN active */

    /* On ARMv8.1+ CPUs with FEAT_PAN (ID_AA64MMFR1_EL1.PAN[23:20] != 0), temporarily
     * clear PSTATE.PAN while emulating EL0 memory accesses and restore on every exit. */
    mrs     x0,  ID_AA64MMFR1_EL1
    ubfx    x0,  x0,  #20, #4
    cbz     x0,  0f
    .inst   0xD5384261                  /* mrs x1, PAN */
    orr     x1,  x1,  #1
    str     x1,  [sp, #280]
    .inst   0xD518427F                  /* msr PAN, xzr */
    isb
0:

    at      s1e0r, x20
    isb
    mrs     x0,  PAR_EL1
    tbz     x0,  #0,  1f
    ubfx    x1,  x0,  #1,  #6           /* PAR_EL1.FST[6:1] */
    and     w1,  w1,  #0x3C             /* Translation (0x04..0x07) / AccessFlag (0x08..0x0B) -> retry */
    cmp     w1,  #0x04
    b.lo    .Lel0_fallback
    cmp     w1,  #0x08
    b.hi    .Lel0_fallback              /* Permission fault (e.g. execute-only page) -> fallback, no livelock */
    b       .Lel0_retry
1:

    mov     x9,  sp
    mov     w11, #1
    bl      .Lfetch_insn
    cmp     w0,  #2
    b.eq    .Lel0_retry

    mov     x0,  sp
    mov     w2,  #1                     /* is_el0 = 1 */
    bl      .Lemu_insn
    cbz     w0,  .Lel0_fallback
    cmp     w0,  #2
    b.eq    .Lel0_retry

    add     x20, x20, #4
    msr     ELR_EL1, x20
.Lel0_retry:
    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    bic     x0,  x0,  #1
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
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
    ldr     x0,  [sp, #280]
    tbz     x0,  #0,  0f
    bic     x0,  x0,  #1
    .inst   0xD5184260                  /* msr PAN, x0 */
    isb
0:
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
    mrs     x30, ESR_EL1
    lsr     x30, x30, #26
    b       .Lel0_orig

/* --------------------------------------------------------------------------
 * Leaf emulator: w0 = .Lemu_insn(x0 = regs[32], w1 = insn, w2 = is_el0)
 * Returns: 0 = fallback / synthesized fault, 1 = emulated OK (advance ELR+4),
 *          2 = transient retry (ERET without advancing ELR).
 * Preserves x19..x30 and sp. Uses x0..x17 only.
 * -------------------------------------------------------------------------- */
.Lemu_insn:
    mov     x17, x30                    /* save LR so leaf helpers can use bl/ret */
    mov     x9,  x0                     /* x9  = regs[] */
    mov     w10, w1                     /* w10 = insn */
    mov     w11, w2                     /* w11 = is_el0 */

    /* Extract Rn = bits[9:5], load base address x12 = regs[Rn] (Rn=31 -> SP).
     * Keep w0 = Rn for CheckSPAlignment() on matched memory instructions. */
    ubfx    w0,  w10, #5, #5
    ldr     x12, [x9, x0, lsl #3]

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

/* ARMv8 CheckSPAlignment() (C6.2): when Rn==31 and SCTLR_EL1.{SA,SA0} enabled,
 * a non-16-byte-aligned SP raises SP Alignment Fault (EC=0x26, IL=1). */
.Lcheck_sp_align:
    cmp     w0,  #31
    b.ne    1f
    tst     x12, #0xF
    b.eq    1f
    mrs     x4,  SCTLR_EL1
    cbnz    w11, 2f
    tbz     x4,  #3,  1f                /* EL1: SCTLR_EL1.SA (bit 3) */
    b       3f
2:  tbz     x4,  #4,  1f                /* EL0: SCTLR_EL1.SA0 (bit 4) */
3:  mov     w16, #0x0000
    movk    w16, #0x9A00, lsl #16       /* EC=0x26 (SP Alignment Fault), IL=1 */
    msr     ESR_EL1, x16
    isb
    mov     w0,  #0
    ret     x17
1:  ret

/* Recovery landing pad for nested EL1h Data Abort inside [MagiAccessStart, MagiAccessEnd). */
.Ltoctou_abort:
    clrex
    ldr     x0,  [x9, #264]
    msr     ELR_EL1, x0
    ldr     x0,  [x9, #272]
    msr     SPSR_EL1, x0
    isb
    mov     w0,  #2
    ret     x17

/* Shared EL1/EL0 alignment & address translation probes forwarding architectural ESR/FAR. */
.Lcheck_align_w:
    tst     x12, x4
    b.ne    .Lsynth_align_w
    ret

.Lsynth_align_w:
    mov     w16, #0x61                  /* WnR=1 (0x40) | DFSC=0x21 (Alignment fault) */
    b       .Lsynth_align_common
.Lsynth_align_r:
    mov     w16, #0x21                  /* WnR=0 | DFSC=0x21 (Alignment fault) */
.Lsynth_align_common:
    msr     FAR_EL1, x12
    mov     w5,  #0x0000
    movk    w5,  #0x9600, lsl #16       /* EC=0x25 (same-EL Data Abort), IL=1 */
    cbz     w11, 1f
    movk    w5,  #0x9200, lsl #16       /* EC=0x24 (lower-EL Data Abort), IL=1 */
1:  orr     w16, w16, w5
    msr     ESR_EL1, x16
    isb
    mov     w0,  #0
    ret     x17

/* Probe [x12 .. x12 + (1<<w8) - 1] for read; enforce PAN (EL1) and alignment on Device/SCTLR.A. */
.Lprobe_r_span:
    mov     x15, x12
    cbnz    w11, 1f
    at      s1e1r, x15
    b       2f
1:  at      s1e0r, x15
2:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_r
    lsr     x6,  x16, #56               /* page 1 ATTR[7:0]; Device iff (ATTR & 0xF0) == 0 */
    and     w6,  w6,  #0xF0
    cbnz    w11, 7f
    ldr     x5,  [x9, #280]
    tbz     x5,  #0,  7f                /* no FEAT_PAN */
    ldr     x5,  [x9, #272]
    tbz     x5,  #22, 7f                /* orig SPSR_EL1.PAN == 0 */
    mrs     x5,  SCTLR_EL1
    tbz     x5,  #0,  7f                /* MMU off: PAN inactive */
    at      s1e0r, x15
    isb
    mrs     x5,  PAR_EL1
    tbnz    x5,  #0,  7f                /* not EL0-accessible -> PAN OK */
    mov     x16, #(0x0F << 1)           /* Level-3 Permission Fault (PAN violation) */
    b       .Lsynth_dabt_r
7:  cbz     w8,  3f
    mov     x4,  #1
    lsl     x4,  x4,  x8
    sub     x4,  x4,  #1
    add     x15, x12, x4
    eor     x5,  x12, x15
    lsr     x5,  x5,  #12
    cbz     x5,  6f
    cbnz    w11, 4f
    at      s1e1r, x15
    b       5f
4:  at      s1e0r, x15
5:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_r
    lsr     x5,  x16, #56
    and     w5,  w5,  #0xF0
    cbnz    w5,  8f
    mov     w6,  #0                     /* page 2 is Device */
8:  cbnz    w11, 6f
    ldr     x5,  [x9, #280]
    tbz     x5,  #0,  6f
    ldr     x5,  [x9, #272]
    tbz     x5,  #22, 6f
    mrs     x5,  SCTLR_EL1
    tbz     x5,  #0,  6f
    at      s1e0r, x15
    isb
    mrs     x5,  PAR_EL1
    tbnz    x5,  #0,  6f
    mov     x16, #(0x0F << 1)
    b       .Lsynth_dabt_r
6:  tst     x12, x4
    b.eq    3f                          /* naturally aligned -> always safe */
    cbz     w6,  .Lsynth_align_r        /* unaligned on Device memory -> Alignment Fault */
    mrs     x5,  SCTLR_EL1
    tbnz    x5,  #1,  .Lsynth_align_r   /* SCTLR_EL1.A == 1 -> Alignment Fault */
3:  ret

/* Probe [x12 .. x12 + (1<<w8) - 1] for write; enforce PAN (EL1) and alignment on Device/SCTLR.A. */
.Lprobe_w_span:
    mov     x15, x12
    cbnz    w11, 1f
    at      s1e1w, x15
    b       2f
1:  at      s1e0w, x15
2:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_w
    lsr     x6,  x16, #56
    and     w6,  w6,  #0xF0
    cbnz    w11, 7f
    ldr     x5,  [x9, #280]
    tbz     x5,  #0,  7f
    ldr     x5,  [x9, #272]
    tbz     x5,  #22, 7f
    mrs     x5,  SCTLR_EL1
    tbz     x5,  #0,  7f
    at      s1e0r, x15
    isb
    mrs     x5,  PAR_EL1
    tbnz    x5,  #0,  7f
    mov     x16, #(0x0F << 1)
    b       .Lsynth_dabt_w
7:  cbz     w8,  3f
    mov     x4,  #1
    lsl     x4,  x4,  x8
    sub     x4,  x4,  #1
    add     x15, x12, x4
    eor     x5,  x12, x15
    lsr     x5,  x5,  #12
    cbz     x5,  6f
    cbnz    w11, 4f
    at      s1e1w, x15
    b       5f
4:  at      s1e0w, x15
5:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_w
    lsr     x5,  x16, #56
    and     w5,  w5,  #0xF0
    cbnz    w5,  8f
    mov     w6,  #0
8:  cbnz    w11, 6f
    ldr     x5,  [x9, #280]
    tbz     x5,  #0,  6f
    ldr     x5,  [x9, #272]
    tbz     x5,  #22, 6f
    mrs     x5,  SCTLR_EL1
    tbz     x5,  #0,  6f
    at      s1e0r, x15
    isb
    mrs     x5,  PAR_EL1
    tbnz    x5,  #0,  6f
    mov     x16, #(0x0F << 1)
    b       .Lsynth_dabt_w
6:  tst     x12, x4
    b.eq    3f
    cbz     w6,  .Lsynth_align_w
    mrs     x5,  SCTLR_EL1
    tbnz    x5,  #1,  .Lsynth_align_w
3:  ret

/* Probe aligned target for exclusives (LSE/CAS/CASP); enforce PAN (EL1) and reject Device memory. */
.Lprobe_w_excl:
    mov     x15, x12
    cbnz    w11, 1f
    at      s1e1w, x15
    b       2f
1:  at      s1e0w, x15
2:  isb
    mrs     x16, PAR_EL1
    tbnz    x16, #0, .Lsynth_dabt_w
    mrs     x5,  SCTLR_EL1
    tbz     x5,  #0, 3f                 /* MMU off -> AT returns ATTR=0x00 and PAN inactive */
    lsr     x6,  x16, #56
    and     w6,  w6,  #0xF0
    cbz     w6,  .Lsynth_align_w        /* exclusives on Device memory are UNPREDICTABLE/fault */
    cbnz    w11, 3f
    ldr     x5,  [x9, #280]
    tbz     x5,  #0,  3f
    ldr     x5,  [x9, #272]
    tbz     x5,  #22, 3f
    at      s1e0r, x15
    isb
    mrs     x5,  PAR_EL1
    tbnz    x5,  #0,  3f
    mov     x16, #(0x0F << 1)
    b       .Lsynth_dabt_w
3:  ret

.Lsynth_dabt_w:
    mov     w4,  #0x40                  /* WnR = 1 */
    b       .Lsynth_dabt
.Lsynth_dabt_r:
    mov     w4,  #0x00                  /* WnR = 0 */
.Lsynth_dabt:
    msr     FAR_EL1, x15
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

/* Shared LSE ALU helper: computes x15 = op(x14=old, x13=val, w7=op, w8=size_log2). */
.Llse_alu:
    cmp     w7,  #0
    b.ne    1f
    add     x15, x14, x13
    ret
1:  cmp     w7,  #1
    b.ne    2f
    bic     x15, x14, x13
    ret
2:  cmp     w7,  #2
    b.ne    3f
    eor     x15, x14, x13
    ret
3:  cmp     w7,  #3
    b.ne    4f
    orr     x15, x14, x13
    ret
4:  cmp     w7,  #8
    b.ne    5f
    mov     x15, x13
    ret
5:  cmp     w7,  #6
    b.hs    7f
    /* Signed SMAX(4) / SMIN(5): sign-extend x14/x13 according to w8 (0=8b,1=16b,2=32b,3=64b). */
    cmp     w8,  #0
    b.ne    51f
    sxtb    x4,  w14
    sxtb    x5,  w13
    b       54f
51: cmp     w8,  #1
    b.ne    52f
    sxth    x4,  w14
    sxth    x5,  w13
    b       54f
52: cmp     w8,  #2
    b.ne    53f
    sxtw    x4,  w14
    sxtw    x5,  w13
    b       54f
53: mov     x4,  x14
    mov     x5,  x13
54: cmp     w7,  #4
    b.ne    55f
    cmp     x4,  x5
    csel    x15, x14, x13, gt
    ret
55: cmp     x4,  x5
    csel    x15, x14, x13, lt
    ret
7:  /* Unsigned UMAX(6) / UMIN(7): x14 & x13 are already zero-extended to 64 bits. */
    cmp     w7,  #6
    b.ne    8f
    cmp     x14, x13
    csel    x15, x14, x13, hi
    ret
8:  cmp     x14, x13
    csel    x15, x14, x13, lo
    ret

/* ==========================================================================
 * Protected guest-memory access region [MagiAccessStart, MagiAccessEnd).
 * Any nested EL1h Data Abort (SMP TOCTOU) inside this range is caught by
 * MagiNtosEl1hFixupSym / MagiEl1hEntrySym and redirected to .Ltoctou_abort.
 * ========================================================================== */
MagiAccessStart:

.Lfetch_insn:
    mov     x17, x30
    ldr     w1,  [x20]
    mov     w0,  #1
    ret     x17

/* --- LDAPR{B,H,} --- */
.Ldo_ldapr:
    bl      .Lcheck_sp_align
    bl      .Lprobe_r_span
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
    dmb     sy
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

    bl      .Lcheck_sp_align
    mov     w4,  #1
    lsl     w4,  w4,  w8
    sub     w4,  w4,  #1
    bl      .Lcheck_align_w
    bl      .Lprobe_w_excl

    /* Load Rs operand into x13 (Rs=31 -> 0), zero-extended to access width. */
    ubfx    w3,  w10, #16, #5
    mov     x13, #0
    cmp     w3,  #31
    b.eq    2f
    ldr     x13, [x9, x3, lsl #3]
2:
    mov     w2,  #1024                  /* bounded exclusive retry counter */
    cmp     w8,  #3
    b.eq    .Llse64_loop
    cmp     w8,  #2
    b.eq    .Llse32
    cmp     w8,  #1
    b.eq    .Llse16

.Llse8:
    and     w13, w13, #0xFF
.Llse8_loop:
    ldaxrb  w14, [x12]
    bl      .Llse_alu
    stlxrb  w16, w15, [x12]
    cbz     w16, .Llse_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Llse8_loop
    b       .Lexcl_retry

.Llse16:
    and     w13, w13, #0xFFFF
.Llse16_loop:
    ldaxrh  w14, [x12]
    bl      .Llse_alu
    stlxrh  w16, w15, [x12]
    cbz     w16, .Llse_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Llse16_loop
    b       .Lexcl_retry

.Llse32:
    mov     w13, w13                    /* zero-extend 32-bit operand into x13 */
.Llse32_loop:
    ldaxr   w14, [x12]
    bl      .Llse_alu
    stlxr   w16, w15, [x12]
    cbz     w16, .Llse_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Llse32_loop
    b       .Lexcl_retry

.Llse64_loop:
    ldaxr   x14, [x12]
    bl      .Llse_alu
    stlxr   w16, x15, [x12]
    cbz     w16, .Llse_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Llse64_loop

.Lexcl_retry:
    clrex
    mov     w0,  #2                     /* bounded retry -> ERET so IRQs fire cleanly */
    ret     x17

.Llse_wb:
    and     w3,  w10, #31               /* Rt */
    cmp     w3,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x3, lsl #3]
    b       .Lemu_ok

/* --- ARMv8.1 CAS{B,H,} --- */
.Ldo_cas:
    bl      .Lcheck_sp_align
    mov     w4,  #1
    lsl     w4,  w4,  w8
    sub     w4,  w4,  #1
    bl      .Lcheck_align_w
    bl      .Lprobe_w_excl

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
    mov     w2,  #1024
    cmp     w8,  #3
    b.eq    .Lcas64_loop
    cmp     w8,  #2
    b.eq    .Lcas32_loop
    cmp     w8,  #1
    b.eq    .Lcas16

    and     w13, w13, #0xFF
.Lcas8_loop:
    ldaxrb  w14, [x12]
    cmp     w14, w13
    b.ne    .Lcas_clrex
    stlxrb  w16, w15, [x12]
    cbz     w16, .Lcas_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Lcas8_loop
    b       .Lexcl_retry

.Lcas16:
    and     w13, w13, #0xFFFF
.Lcas16_loop:
    ldaxrh  w14, [x12]
    cmp     w14, w13
    b.ne    .Lcas_clrex
    stlxrh  w16, w15, [x12]
    cbz     w16, .Lcas_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Lcas16_loop
    b       .Lexcl_retry

.Lcas32_loop:
    ldaxr   w14, [x12]
    cmp     w14, w13
    b.ne    .Lcas_clrex
    stlxr   w16, w15, [x12]
    cbz     w16, .Lcas_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Lcas32_loop
    b       .Lexcl_retry

.Lcas64_loop:
    ldaxr   x14, [x12]
    cmp     x14, x13
    b.ne    .Lcas_clrex
    stlxr   w16, x15, [x12]
    cbz     w16, .Lcas_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Lcas64_loop
    b       .Lexcl_retry

.Lcas_clrex:
    clrex
.Lcas_wb:
    cmp     w7,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x7, lsl #3]
    b       .Lemu_ok

/* --- ARMv8.1 CASP (2x32-bit or 2x64-bit) --- */
.Ldo_casp:
    ubfx    w7,  w10, #16, #5           /* Rs (must be even) */
    and     w3,  w10, #31               /* Rt (must be even) */
    tbnz    w7,  #0,  .Lemu_fail        /* odd Rs is UNALLOCATED */
    tbnz    w3,  #0,  .Lemu_fail        /* odd Rt is UNALLOCATED */
    bl      .Lcheck_sp_align
    mov     w4,  #7                     /* 8-byte alignment for 2x32-bit CASP */
    tbz     w10, #30, 1f
    mov     w4,  #15                    /* 16-byte alignment for 2x64-bit CASP */
1:  bl      .Lcheck_align_w
    bl      .Lprobe_w_excl

    mov     x13, #0
    mov     x4,  #0
    cmp     w7,  #30
    b.eq    2f
    add     x16, x9, x7, lsl #3
    ldp     x13, x4, [x16]              /* expected pair */
    b       3f
2:  ldr     x13, [x9, #240]             /* Rs=30 -> X30, Rs+1=XZR(0) */
3:
    mov     x5,  #0
    mov     x6,  #0
    cmp     w3,  #30
    b.eq    4f
    add     x16, x9, x3, lsl #3
    ldp     x5,  x6, [x16]              /* new pair */
    b       5f
4:  ldr     x5,  [x9, #240]             /* Rt=30 -> X30, Rt+1=XZR(0) */
5:
    mov     w2,  #1024
    tbnz    w10, #30, .Lcasp64_loop

.Lcasp32_loop:
    ldaxp   w14, w15, [x12]
    cmp     w14, w13
    b.ne    .Lcasp_clrex
    cmp     w15, w4
    b.ne    .Lcasp_clrex
    stlxp   w16, w5, w6, [x12]
    cbz     w16, .Lcasp_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Lcasp32_loop
    b       .Lexcl_retry

.Lcasp64_loop:
    ldaxp   x14, x15, [x12]
    cmp     x14, x13
    b.ne    .Lcasp_clrex
    cmp     x15, x4
    b.ne    .Lcasp_clrex
    stlxp   w16, x5, x6, [x12]
    cbz     w16, .Lcasp_wb
    sub     w2,  w2,  #1
    cbnz    w2,  .Lcasp64_loop
    b       .Lexcl_retry

.Lcasp_clrex:
    clrex
.Lcasp_wb:
    cmp     w7,  #30
    b.eq    1f
    add     x16, x9, x7, lsl #3
    stp     x14, x15, [x16]
    b       .Lemu_ok
1:  str     x14, [x9, #240]             /* Rs=30 -> write X30 only, discard XZR */
    b       .Lemu_ok

/* --- ARMv8.4 RCPC2 LDAPUR / STLUR --- */
.Ldo_rcpc2:
    ubfx    w7,  w10, #22, #2           /* opc: 0=STLUR, 1=LDAPUR, 2=LDAPURS64, 3=LDAPURS32 */
    and     w3,  w10, #31               /* Rt */
    cmp     w7,  #2
    b.lo    0f
    cmp     w8,  #3
    b.eq    .Lemu_fail
    cmp     w8,  #2
    b.ne    0f
    cmp     w7,  #3
    b.eq    .Lemu_fail
0:  bl      .Lcheck_sp_align
    sbfx    x13, x10, #12, #9           /* signed imm9 */
    add     x12, x12, x13               /* effective address */
    cbnz    w7,  .Lrcpc2_load

    /* STLUR */
    bl      .Lprobe_w_span
    mov     x14, #0
    cmp     w3,  #31
    b.eq    2f
    ldr     x14, [x9, x3, lsl #3]
2:
    dmb     sy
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
    dmb     sy
    b       .Lemu_ok

.Lrcpc2_load:
    bl      .Lprobe_r_span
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
    dmb     sy
    cmp     w3,  #31
    b.eq    .Lemu_ok
    str     x14, [x9, x3, lsl #3]
    b       .Lemu_ok

.Lrcpc2_signed:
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
2:  ldrsw   x14, [x12]
    b       5b

MagiAccessEnd:

.balign 16
MagiLseStubEnd:

/* Helper routines called only during UEFI DXE boot services (not copied to ntoskrnl). */
MagiReadIsar0El1:
    mrs     x0, ID_AA64ISAR0_EL1
    ret

MagiReadIsar1El1:
    mrs     x0, ID_AA64ISAR1_EL1
    ret

MagiIsPageWritable:
    mrs     x1, CurrentEL
    lsr     x1, x1, #2
    and     x1, x1, #3
    cmp     x1, #2
    b.eq    1f
    cmp     x1, #1
    b.ne    3f
    at      s1e1w, x0
    b       2f
1:  at      s1e2w, x0
2:  isb
    mrs     x0, PAR_EL1
    and     x0, x0, #1
    eor     x0, x0, #1
    ret
3:  mov     x0, #0
    ret
