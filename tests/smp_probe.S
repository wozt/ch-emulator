/*
 * smp_probe.S - minimal SMP probe: each CPU stores its MPIDR and a
 * per-CPU marker into a private result slot, then halts.
 *
 * Slot index = MPIDR affinity bits [15:8] (ch assigns cpuN -> N<<8).
 * Slot stride 0x100, base RES_BASE. 8-byte aligned stores only.
 *
 * Build like arch_probe.S with -DRES_BASE=... -DSTACK_TOP=...
 */
#ifndef RES_BASE
#define RES_BASE 0x50000000
#endif
#ifndef STACK_TOP
#define STACK_TOP 0x5ff00000
#endif
/* MPIDR cpu-index extraction. ch-m7322 (like SBoot) puts the core id in
 * affinity bits [15:8] -> shift 8. QEMU virt GICv2 uses the low bits ->
 * shift 0. Override with -DSMP_INDEX_SHIFT=. */
#ifndef SMP_INDEX_SHIFT
#define SMP_INDEX_SHIFT 8
#endif

    .arch armv8-a
    .section .text.boot
    .global _start
    .type _start, %function

_start:
    /* drop to EL1/AArch64 from whatever reset EL we entered at */
    mrs     x9, CurrentEL
    cmp     x9, #4                  /* EL1: already there */
    b.eq    1f
    cmp     x9, #0xc                /* EL3 */
    b.eq    2f
    /* EL2 */
    mrs     x3, hcr_el2
    orr     x3, x3, #(1 << 31)
    msr     hcr_el2, x3
    isb
    ldr     x1, =el1_entry
    mov     w2, #0x3c5
    msr     spsr_el2, x2
    msr     elr_el2, x1
    eret
2:  mrs     x3, scr_el3
    orr     x3, x3, #(1 << 10)
    msr     scr_el3, x3
    mrs     x3, hcr_el2
    orr     x3, x3, #(1 << 31)
    msr     hcr_el2, x3
    isb
    ldr     x1, =el1_entry
    mov     w2, #0x3c5
    msr     spsr_el3, x2
    msr     elr_el3, x1
    eret
1:el1_entry:
    ldr     x0, =STACK_TOP
    mov     sp, x0
    msr     daifset, #0xf

    mrs     x10, mpidr_el1         /* ch: 0x80000000|(N<<8), virt: 0x8000000N */
    ubfx    x11, x10, #SMP_INDEX_SHIFT, #8   /* cpu index N */
    mov     x12, #0x100
    mul     x11, x11, x12          /* slot offset */
    ldr     x13, =RES_BASE
    add     x13, x13, x11          /* this CPU's slot */

    /* magic + mpidr + slot offset + a per-cpu counter value */
    movz    w14, #0x5053
    movk    w14, #0x4d50, lsl #16    /* 'PMSP' marker */
    str     w14, [x13]
    str     x10, [x13, #8]          /* MPIDR */
    str     w11, [x13, #16]        /* slot byte offset */
    mrs     x15, cntvct_el0
    str     x15, [x13, #24]        /* timer (proves it ran) */

5:  wfi
    b       5b

    .size _start, .-_start
