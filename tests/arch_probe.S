/*
 * arch_probe.S - synthetic AArch64 architectural probe.
 *
 * Bare-metal, no OS, no UART. Entered at EL1/AArch64 with MMU off.
 * IRQ/FIQ masked here. Results stored at RES_BASE for QEMU monitor
 * `xp` inspection. All 64-bit stores are 8-byte aligned (unaligned
 * accesses fault in this environment).
 *
 * Covers: ID regs, EL1 sysregs, timers, exceptions (data abort, SVC),
 * exclusive accesses, GICv2 registers.
 *
 * Build:
 *   aarch64-linux-gnu-gcc -nostdlib -ffreestanding -mgeneral-regs-only \
 *       -DGICD_BASE=0x... -DGICC_BASE=0x... -DRES_BASE=0x... \
 *       -c arch_probe.S -o arch_probe.o
 *   aarch64-linux-gnu-ld -Ttext=<0x800-aligned ENTRY> -o arch_probe.elf arch_probe.o
 *   aarch64-linux-gnu-objcopy -O binary arch_probe.elf arch_probe.bin
 */

#ifndef GICD_BASE
#define GICD_BASE  0x08000000
#endif
#ifndef GICC_BASE
#define GICC_BASE  0x08010000
#endif
#ifndef RES_BASE
#define RES_BASE   0x70000000
#endif
#ifndef STACK_TOP
#define STACK_TOP  0x70010000
#endif
#ifndef ABORT_ADDR
/* Must be unmapped on BOTH virt and ch-m7322. 0xF0000000 sits above
 * every region on both maps (ch MIU1 ends at 0xE0000000). Do NOT reuse
 * 0xdead0000: on ch-m7322 it lands inside the 1 GiB MIU1 bank
 * (0xA0000000-0xE0000000) and is valid zeroed RAM, not an abort. */
#define ABORT_ADDR 0xf0000000
#endif

    .arch armv8-a
    .section .text.boot
    .global _start
    .type _start, %function

/* result slots: every 64-bit store lands on an 8-byte boundary */
#define R_MAGIC      0x000
#define R_MIDR       0x008
#define R_MPIDR      0x010
#define R_PFR0       0x018
#define R_PFR1       0x020
#define R_DFR0       0x028
#define R_ISAR0      0x030
#define R_MMFR0      0x038
#define R_MMFR1      0x040
#define R_SCTLR      0x048
#define R_ACTLR      0x050
#define R_TCR        0x058
#define R_MAIR       0x060
#define R_TTBR0      0x068
#define R_TTBR1      0x070
#define R_CNTFRQ     0x078
#define R_CNTPCT     0x080
#define R_CNTVCT     0x088
#define R_EXC_ESR    0x090            /* last exception: esr,far,elr,spsr */
#define R_EXC_FAR    0x098
#define R_EXC_ELR    0x0A0
#define R_EXC_SPSR   0x0A8
#define R_EXCL       0x0B0            /* status, mem, ldxr value (w) */
#define R_GICD_CTLR  0x0C0
#define R_GICD_TYPER 0x0C8
#define R_GICC_CTLR  0x0D0
#define R_FLAGS      0x0D8            /* bit0: survived data abort, bit1: svc */
#define R_CUR_EL     0x118            /* raw CurrentEL at entry */
#define R_DIAG       0x0F0            /* scr/hcr/spsr/elr diagnostics */

/* ============ main ============ */
    .p2align 3
_start:
    mrs     x0, CurrentEL
    ldr     x1, =RES_BASE + R_CUR_EL
    str     x0, [x1]
    cmp     x0, #4                  /* EL1: already there */
    b.eq    1f
    cmp     x0, #0xc                /* EL3 */
    b.eq    2f
    /* EL2: make EL1/EL0 AArch64 (HCR_EL2.RW) then drop to EL1 */
    mrs     x3, hcr_el2
    orr     x3, x3, #(1 << 31)
    msr     hcr_el2, x3
    isb
    ldr     x1, =el1_entry
    mov     w2, #0x3c5              /* SPSR: EL1h, DAIF masked */
    msr     spsr_el2, x2
    msr     elr_el2, x1
    eret
2:  /* EL3: make EL2/EL1/EL0 AArch64 (SCR_EL3.RW) then drop to EL1.
     * Without this, EL1 is AArch32 at reset and eret to AArch64 EL1
     * is an illegal exception return (UNDEF). */
    mrs     x3, scr_el3
    orr     x3, x3, #(1 << 10)
    msr     scr_el3, x3
    /* EL2 may be enabled below EL3 (SCR_EEL2): its RW bit also gates
     * the AArch64 width of EL1. */
    mrs     x3, hcr_el2
    orr     x3, x3, #(1 << 31)
    msr     hcr_el2, x3
    isb
    ldr     x1, =el1_entry
    mov     w2, #0x3c5
    msr     spsr_el3, x2
    msr     elr_el3, x1
    /* diagnostics: dump the regs that gate the eret legality */
    mrs     x3, scr_el3
    ldr     x4, =RES_BASE + R_DIAG
    str     x3, [x4]
    mrs     x3, hcr_el2
    str     x3, [x4, #8]
    mrs     x3, spsr_el3
    str     x3, [x4, #16]
    mrs     x3, elr_el3
    str     x3, [x4, #24]
    eret
1:
el1_entry:
    ldr     x0, =STACK_TOP
    mov     sp, x0
    msr     daifset, #0xf

    ldr     x0, =vectors
    msr     vbar_el1, x0
    isb

    movz    w0, #0x5052
    movk    w0, #0x4f4f, lsl #16
    ldr     x1, =RES_BASE + R_MAGIC
    str     w0, [x1]                  /* w-store: 4-align ok */

    /* ---- ID registers (all stored as x0, slots 8-aligned) ---- */
    mrs     x0, midr_el1
    ldr     x1, =RES_BASE + R_MIDR
    str     x0, [x1]
    mrs     x0, mpidr_el1
    ldr     x1, =RES_BASE + R_MPIDR
    str     x0, [x1]
    mrs     x0, id_aa64pfr0_el1
    ldr     x1, =RES_BASE + R_PFR0
    str     x0, [x1]
    mrs     x0, id_aa64pfr1_el1
    ldr     x1, =RES_BASE + R_PFR1
    str     x0, [x1]
    mrs     x0, id_aa64dfr0_el1
    ldr     x1, =RES_BASE + R_DFR0
    str     x0, [x1]
    mrs     x0, id_aa64isar0_el1
    ldr     x1, =RES_BASE + R_ISAR0
    str     x0, [x1]
    mrs     x0, id_aa64mmfr0_el1
    ldr     x1, =RES_BASE + R_MMFR0
    str     x0, [x1]
    mrs     x0, id_aa64mmfr1_el1
    ldr     x1, =RES_BASE + R_MMFR1
    str     x0, [x1]

    /* ---- EL1 control regs ---- */
    mrs     x0, sctlr_el1
    ldr     x1, =RES_BASE + R_SCTLR
    str     x0, [x1]
    mrs     x0, actlr_el1
    ldr     x1, =RES_BASE + R_ACTLR
    str     x0, [x1]
    mrs     x0, tcr_el1
    ldr     x1, =RES_BASE + R_TCR
    str     x0, [x1]
    mrs     x0, mair_el1
    ldr     x1, =RES_BASE + R_MAIR
    str     x0, [x1]
    mrs     x0, ttbr0_el1
    ldr     x1, =RES_BASE + R_TTBR0
    str     x0, [x1]
    mrs     x0, ttbr1_el1
    ldr     x1, =RES_BASE + R_TTBR1
    str     x0, [x1]

    /* ---- timers ---- */
    mrs     x0, cntfrq_el0
    ldr     x1, =RES_BASE + R_CNTFRQ
    str     x0, [x1]
    mrs     x0, cntpct_el0
    ldr     x1, =RES_BASE + R_CNTPCT
    str     x0, [x1]
    mrs     x0, cntvct_el0
    ldr     x1, =RES_BASE + R_CNTVCT
    str     x0, [x1]

    /* ---- data abort: probe a table of addresses ----
     * Loop state lives in callee-saved x19/x20: the exception handler
     * clobbers x9-x17 (mrs far/elr/...), so caller-saved regs would be
     * destroyed by the first abort and corrupt the store-back. */
    ldr     x19, =abort_table
    mov     x20, #0
1:  ldr     x12, [x19, x20, lsl #3]
    cbz     x12, 2f
    ldr     x13, [x12]               /* may fault -> vec_spx, +4 */
    str     x13, [x19, x20, lsl #3]  /* store read value back (clobbers table) */
    add     x20, x20, #1
    cmp     x20, #6
    b.lo    1b
2:  nop
    ldr     x12, =RES_BASE + R_FLAGS
    mov     w13, #1
    str     w13, [x12]               /* survived data abort */

    /* ---- svc ---- */
    svc     #0                        /* -> vec_spx (EC=0x15), returns elr */
    ldr     x12, =RES_BASE + R_FLAGS + 4
    mov     w13, #2
    str     w13, [x12]               /* survived svc */

    /* ---- exclusive access ---- */
    ldr     x1, =RES_BASE + 0x200
    mov     w2, #0x1234
    str     w2, [x1]
    ldxr   w3, [x1]
    mov     w4, #0x5678
    stxr   w5, w4, [x1]
    ldr     w6, [x1]
    ldr     x7, =RES_BASE + R_EXCL
    stp     w5, w6, [x7]
    str     w3, [x7, #8]

    /* ---- GICv2 ---- */
    ldr     x8, =GICD_BASE
    ldr     w9, [x8]
    ldr     x10, =RES_BASE + R_GICD_CTLR
    str     w9, [x10]
    ldr     w9, [x8, #4]
    ldr     x10, =RES_BASE + R_GICD_TYPER
    str     w9, [x10]
    ldr     x8, =GICC_BASE
    ldr     w9, [x8, #0x0C]
    ldr     x10, =RES_BASE + R_GICC_CTLR
    str     w9, [x10]

    /* ---- flags: stayed AArch64 ---- */
    ldr     x1, =RES_BASE + R_FLAGS + 8
    mov     w0, #0
    str     w0, [x1]

5:  wfi
    b       5b

/* ============ exception vectors (VBAR base) ============ */
    .p2align 11                       /* 0x800 */
    .global vectors
vectors:
    b       vec_spx                     /* +0x000 curEL SP0 sync */
    .balign 128
    b .                              /* +0x080 IRQ */
    .balign 128
    b .                              /* +0x100 FIQ */
    .balign 128
    b .                              /* +0x180 SError */
    .balign 128
vec_spx:                             /* +0x200 curEL SPx sync */
    ldr     x14, =RES_BASE + 0x130
    ldr     w15, [x14]
    add     w15, w15, #1
    str     w15, [x14]                /* exception counter */
    /* rotating detail slots: 0x140 + (n-1)*0x20, up to 4 exceptions */
    sub     w16, w15, #1
    cmp     w16, #4
    b.hs    9f
    mov     w17, #0x20
    mul     w16, w16, w17
    ldr     x13, =RES_BASE + 0x140
    add     x13, x13, x16
    mrs     x9, esr_el1
    mrs     x10, far_el1
    mrs     x11, elr_el1
    mrs     x12, spsr_el1
    stp     x9, x10, [x13]
    stp     x11, x12, [x13, #16]
9:  /* keep legacy last-exception slots too */
    mrs     x9, esr_el1
    mrs     x10, far_el1
    mrs     x11, elr_el1
    mrs     x12, spsr_el1
    ldr     x13, =RES_BASE + R_EXC_ESR
    stp     x9, x10, [x13]
    ldr     x13, =RES_BASE + R_EXC_ELR
    stp     x11, x12, [x13]
    ubfx    x9, x9, #26, #6          /* ESR EC */
    cmp     x9, #0x15                /* SVC64 */
    b.eq    1f
    add     x11, x11, #4             /* abort: skip faulting insn */
1:  msr     elr_el1, x11
    msr     spsr_el1, x12
    eret
    .balign 128
    b .                              /* +0x280 IRQ SPx */
    .balign 128
    b .                              /* +0x300 FIQ SPx */
    .balign 128
    b .                              /* +0x380 SError SPx */
    .balign 128
    b .                              /* +0x400 lower A64 sync */
    .balign 128
    b .                              /* +0x480 lower A64 IRQ */
    .balign 128
    b .                              /* +0x500 lower A64 FIQ */
    .balign 128
    b .                              /* +0x580 lower A64 SError */
    .balign 128
    b .                              /* +0x600 lower A32 sync */
    .balign 128
    b .                              /* +0x680 lower A32 IRQ */
    .balign 128
    b .                              /* +0x700 lower A32 FIQ */
    .balign 128
    b .                              /* +0x780 lower A32 SError */


/* ============ abort address table (writable: read values stored back) ============ */
    .p2align 3
/* Unmapped on both machines -> data abort expected:
 *   0xf0000000, 0xe0000000 (ch MIU1 ends at 0xE0000000), 0x10000000.
 * 0xdead0000/0xdeadbeef: VALID MIU1 RAM on ch (0xA0000000-0xE0000000)
 * -> reads return 0 with no abort; unmapped on virt -> aborts. Kept as a
 * differential probe documenting the MIU1 window. */
abort_table:
    .quad 0xf0000000
    .quad 0xe0000000
    .quad 0x10000000
    .quad 0xdead0000
    .quad 0xdeadbeef
    .quad 0
