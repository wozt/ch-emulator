/*
 * arch_probe32.S - AArch32 (ARM state) bare-metal architectural probe.
 *
 * Enters at EL1/SVC on ch-emulator-m7322's DEFAULT AArch32 reset state
 * (the real firmware boot path - no CH_AARCH64_RESET). MMU off, IRQ/FIQ
 * masked by the probe. Results stored at RES_BASE for monitor `xp`.
 *
 * Exception handlers are stackless (banked SP_* are 0 at reset) and only
 * clobber r0-r3/r12, so the main loop keeps its state in r4-r9.
 *
 * The data-abort handler exploits that r5 (table index) and r6 (target
 * address) are shared, unbanked registers: it stores DFAR into a
 * per-address result slot, giving one fault record per probed address.
 *
 * Build (ARM state; -mfpu is required because gnueabihf defaults to
 * -mfloat-abi=hard even though the probe is integer-only):
 *   arm-linux-gnueabihf-gcc -nostdlib -ffreestanding -march=armv8-a -marm \
 *       -mfpu=vfpv4 \
 *       -DGICD_BASE=.. -DGICC_BASE=.. -DRES_BASE=.. -DSTACK_TOP=.. \
 *       -c arch_probe32.S -o arch_probe32.o
 *   arm-linux-gnueabihf-ld -Ttext=<0x1000-aligned ENTRY> -o ..elf ..o
 *   arm-linux-gnueabihf-objcopy -O binary ..elf ..bin
 */

#ifndef GICD_BASE
#define GICD_BASE  0x16001000
#endif
#ifndef GICC_BASE
#define GICC_BASE  0x16002000
#endif
#ifndef RES_BASE
#define RES_BASE   0x50000000
#endif
#ifndef STACK_TOP
#define STACK_TOP  0x5ff00000
#endif

    .arch armv8-a
    .arm
    .section .text.boot
    .global _start
    .type _start, %function

/* result slots: every store is a 4-byte word at a 4-byte boundary */
#define R_MAGIC      0x00
#define R_CPSR       0x04            /* CPSR at entry: mode/T/E bits */
#define R_MIDR       0x08
#define R_MPIDR      0x0C
#define R_PFR0       0x10            /* ID_PFR0 */
#define R_PFR1       0x14            /* ID_PFR1 */
#define R_DFR0       0x18            /* ID_DFR0 */
#define R_AFR0       0x1C            /* ID_AFR0 */
#define R_MMFR0      0x20
#define R_MMFR1      0x24
#define R_MMFR2      0x28
#define R_MMFR3      0x2C
#define R_ISAR0      0x30
#define R_ISAR1      0x34
#define R_ISAR2      0x38
#define R_ISAR3      0x3C
#define R_SCTLR      0x40
#define R_ACTLR      0x44
#define R_CNTFRQ     0x48
#define R_FLAG_ABORT 0x4C            /* 1 = survived the abort loop */
#define R_FLAG_SVC   0x50            /* 1 = survived svc */
#define R_EXCL_STXR  0x54            /* strex status */
#define R_EXCL_MEM   0x58            /* memory after strex */
#define R_EXCL_LDXR  0x5C            /* ldrex value */
#define R_GICD_CTLR  0x60
#define R_GICD_TYPER 0x64
#define R_GICC_CTLR  0x68
#define R_EXC_COUNT  0x6C            /* total exceptions taken */
#define R_LAST_DFSR  0x70
#define R_LAST_DFAR  0x74
#define R_LAST_IFSR  0x78
#define R_LAST_LR    0x7C
#define R_LAST_SPSR  0x80
#define R_ABORT_RES  0x84            /* 6 words: DFAR per table addr */

    .p2align 2
_start:
    ldr     r9, =RES_BASE
    /* record entry CPSR (reveals mode + ARM/Thumb) */
    mrs     r0, cpsr
    str     r0, [r9, #R_CPSR]
    /* stack + mask IRQ/FIQ */
    ldr     sp, =STACK_TOP
    cpsid   if
    /* VBAR = vectors */
    ldr     r0, =vectors
    mcr     p15, 0, r0, c12, c0, 0
    isb
    /* magic 0x4f4f5032 */
    movw    r0, #0x5032
    movt    r0, #0x4f4f
    str     r0, [r9, #R_MAGIC]

    /* ---- CP15 ID registers ---- */
    mrc     p15, 0, r0, c0, c0, 0
    str     r0, [r9, #R_MIDR]
    mrc     p15, 0, r0, c0, c0, 5
    str     r0, [r9, #R_MPIDR]
    mrc     p15, 0, r0, c0, c1, 0
    str     r0, [r9, #R_PFR0]
    mrc     p15, 0, r0, c0, c1, 1
    str     r0, [r9, #R_PFR1]
    mrc     p15, 0, r0, c0, c1, 2
    str     r0, [r9, #R_DFR0]
    mrc     p15, 0, r0, c0, c1, 3
    str     r0, [r9, #R_AFR0]
    mrc     p15, 0, r0, c0, c2, 0
    str     r0, [r9, #R_MMFR0]
    mrc     p15, 0, r0, c0, c2, 1
    str     r0, [r9, #R_MMFR1]
    mrc     p15, 0, r0, c0, c2, 2
    str     r0, [r9, #R_MMFR2]
    mrc     p15, 0, r0, c0, c2, 3
    str     r0, [r9, #R_MMFR3]
    mrc     p15, 0, r0, c0, c2, 4
    str     r0, [r9, #R_ISAR0]
    mrc     p15, 0, r0, c0, c2, 5
    str     r0, [r9, #R_ISAR1]
    mrc     p15, 0, r0, c0, c2, 6
    str     r0, [r9, #R_ISAR2]
    mrc     p15, 0, r0, c0, c2, 7
    str     r0, [r9, #R_ISAR3]

    /* ---- EL1 sysregs ---- */
    mrc     p15, 0, r0, c1, c0, 0        /* SCTLR */
    str     r0, [r9, #R_SCTLR]
    mrc     p15, 0, r0, c1, c0, 1        /* ACTLR */
    str     r0, [r9, #R_ACTLR]
    mrc     p15, 0, r0, c14, c0, 0       /* CNTFRQ */
    str     r0, [r9, #R_CNTFRQ]

    /* ---- data abort: probe table of addresses ----
     * r4=table, r5=index, r6=addr, r7=value. Handler keeps r4-r9. */
    ldr     r4, =abort_table
    mov     r5, #0
1:  ldr     r6, [r4, r5, lsl #2]        /* table entry = target addr */
    cmp     r6, #0
    beq     2f
    ldr     r7, [r6]                    /* may data-abort -> vec_dabt */
    str     r7, [r4, r5, lsl #2]        /* store read value back */
    add     r5, r5, #1
    cmp     r5, #6
    blo     1b
2:
    mov     r0, #1
    str     r0, [r9, #R_FLAG_ABORT]     /* survived */

    /* ---- svc ---- */
    svc     #0                           /* -> vec_svc, skip, return */
    mov     r0, #1
    str     r0, [r9, #R_FLAG_SVC]

    /* ---- exclusive access ---- */
    ldr     r1, =RES_BASE + 0x200
    mov     r2, #0x1234
    str     r2, [r1]
    ldrex   r3, [r1]
    mov     r4, #0x5678
    strex   r5, r4, [r1]                 /* r5=status */
    ldr     r6, [r1]                     /* memory after */
    str     r5, [r9, #R_EXCL_STXR]
    str     r6, [r9, #R_EXCL_MEM]
    str     r3, [r9, #R_EXCL_LDXR]

    /* ---- GICv2 ---- */
    ldr     r8, =GICD_BASE
    ldr     r0, [r8]
    str     r0, [r9, #R_GICD_CTLR]
    ldr     r0, [r8, #4]
    str     r0, [r9, #R_GICD_TYPER]
    ldr     r8, =GICC_BASE
    ldr     r0, [r8, #0x0C]
    str     r0, [r9, #R_GICC_CTLR]

5:  wfi
    b       5b
    .size _start, .-_start

/* ============ exception vectors (VBAR base, 32-byte aligned) ======== */
    .p2align 5
    .global vectors32
vectors:
vectors32:
    b       .                        /* +0x00 reset   */
    b       vec_undef                /* +0x04 undef    */
    b       vec_svc                  /* +0x08 svc      */
    b       .                        /* +0x0c pabt    */
    b       vec_dabt                 /* +0x10 dabt    */
    b       .                        /* +0x14         */
    b       .                        /* +0x18 irq     */
    b       .                        /* +0x1c fiq     */

/* ---- data abort handler (ABT mode, stackless) ----
 * r5 = table index (shared), r6 = faulting address (shared).
 * Store DFAR into R_ABORT_RES[r5]; bump count + LAST slots.
 * Clobbers r0-r3, r12 only. */
vec_dabt:
    mrc     p15, 0, r0, c5, c0, 0     /* DFSR */
    mrc     p15, 0, r1, c6, c0, 0     /* DFAR */
    mov     r2, lr                   /* exception LR */
    mrs     r3, spsr                 /* saved CPSR */
    ldr     r12, =RES_BASE
    /* LAST slots */
    str     r0, [r12, #R_LAST_DFSR]
    str     r1, [r12, #R_LAST_DFAR]
    str     r2, [r12, #R_LAST_LR]
    str     r3, [r12, #R_LAST_SPSR]
    str     r0, [r12, #R_LAST_IFSR]
    /* per-address DFAR into R_ABORT_RES[r5] when r5 is a table index */
    cmp     r5, #6
    bhs     8f
    ldr     r3, [r12, #R_LAST_DFAR]  /* DFAR -> r3 (r3 free: spsr saved) */
    mov     r0, #R_ABORT_RES
    add     r0, r0, r5, lsl #2
    add     r0, r12, r0             /* r0 = &RES[R_ABORT_RES + r5*4] */
    str     r3, [r0]
8:  /* bump exception count */
    ldr     r0, [r12, #R_EXC_COUNT]
    add     r0, r0, #1
    str     r0, [r12, #R_EXC_COUNT]
    subs    pc, lr, #4              /* skip faulting insn, restore CPSR */

/* ---- svc handler (SVC mode, stackless) ---- */
vec_svc:
    ldr     r12, =RES_BASE
    /* debug: record lr_svc and spsr_svc to see the return convention */
    mov     r0, lr
    str     r0, [r12, #R_LAST_LR]
    mrs     r0, spsr
    str     r0, [r12, #R_LAST_SPSR]
    ldr     r0, [r12, #R_EXC_COUNT]
    add     r0, r0, #1
    str     r0, [r12, #R_EXC_COUNT]
    mov     r0, #0x56000000         /* SVC32-ish marker */
    str     r0, [r12, #R_LAST_DFSR]
    /* QEMU/ARM: for SVC the saved LR already points at the NEXT
     * instruction (exception offset=0), unlike aborts (offset=8). So the
     * return must NOT subtract 4 - that would re-execute the svc. */
    subs    pc, lr, #0

/* ---- undef handler: count + skip (should not happen).
 * UNDEF offset=4 -> LR already = next insn, so return with #0. */
vec_undef:
    ldr     r12, =RES_BASE
    ldr     r0, [r12, #R_EXC_COUNT]
    add     r0, r0, #1
    str     r0, [r12, #R_EXC_COUNT]
    subs    pc, lr, #0

/* ============ abort address table (clobbered with read values) ====== */
    .p2align 2
abort_table:
    .word 0xf0000000
    .word 0xe0000000
    .word 0x10000000
    .word 0xdead0000               /* MIU1 RAM on ch: no fault expected */
    .word 0xdeadbeef               /* unaligned word: AArch32 tolerates */
    .word 0
