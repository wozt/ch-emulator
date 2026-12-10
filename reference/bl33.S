/*
 * Synthetic BL33 for the OP-TEE-on-QEMU reference environment.
 *
 * Entered by TF-A (PLAT=qemu) at EL1/AArch64 (SPSR=0x3c5), PC =
 * NS_IMAGE_OFFSET (0x60000000). Flat, no MMU.
 *
 * All SMC results are stored to 0x70000000. SMC return values live in
 * x0-x3 and may be clobbered by anything that runs between the smc and
 * the store, so stores use x9 as address register and happen first.
 * IRQ/FIQ are masked for determinism (SMCs are not maskable).
 *
 * Tests:
 *   - PSCI_VERSION
 *   - OPTEE_SMC_GET_OS_UUID / CALLS_REVISION / GET_SHM_CONFIG
 *   - MPIDR_EL1 readout (SMP affinity discovery)
 *   - PSCI_CPU_ON for CPUs 1..3
 */

    .arch armv8-a
    .section .text.boot
    .global _start
    .type _start, %function

#define UART_BASE   0x09000000
#define RES_BASE    0x70000000

/* result slots */
#define RES_MAGIC   0x00
#define RES_PSCI    0x04
#define RES_UUID    0x08            /* 4 words */
#define RES_REV     0x18
#define RES_SHM     0x1C            /* 4 words */
#define RES_MPIDR   0x2C            /* cpu0 mpidr (2 words) */
#define RES_CPUON   0x34            /* cpu1..3 results, 3 words */
#define RES_SEC     0x40            /* secondary markers, 4 words */

_start:
    ldr     x0, =0x70010000
    mov     sp, x0

    msr     daifset, #0xf

    /* magic */
    movz    w0, #0x3333
    movk    w0, #0x4c42, lsl #16
    ldr     x9, =RES_BASE + RES_MAGIC
    str     w0, [x9]

    /* MPIDR of cpu0 (for SMP discovery) */
    mrs     x0, mpidr_el1
    ldr     x9, =RES_BASE + RES_MPIDR
    stp     w0, w1, [x9]

    /* ---- PSCI_VERSION (0x84000000) ---- */
    movz    x0, #0x8400, lsl #16
    smc     #0
    ldr     x9, =RES_BASE + RES_PSCI
    str     w0, [x9]

    /* ---- OPTEE_SMC_GET_OS_UUID = 0xB2000000 ---- */
    movz    x0, #0xB200, lsl #16
    smc     #0
    ldr     x9, =RES_BASE + RES_UUID
    stp     w0, w1, [x9]
    stp     w2, w3, [x9, #8]

    /* ---- OPTEE_SMC_CALLS_REVISION = 0xBF00FF03 ---- */
    movz    x0, #0xFF03
    movk    x0, #0xBF00, lsl #16
    smc     #0
    ldr     x9, =RES_BASE + RES_REV
    str     w0, [x9]

    /* ---- OPTEE_SMC_GET_SHM_CONFIG = 0xB2000007 ---- */
    movz    x0, #0xB200, lsl #16
    movk    x0, #7
    smc     #0
    ldr     x9, =RES_BASE + RES_SHM
    stp     w0, w1, [x9]
    stp     w2, w3, [x9, #8]

    /* ---- PSCI_CPU_ON cpu1..3 ----
     * x0=0x84000003, x1=mpidr(i<<8), x2=entry, x3=context=i
     */
    ldr     x20, =sec_entry
    mov     x19, #1
1:
    cmp     x19, #4
    b.ge    2f
    movz    x0, #0x8400, lsl #16
    movk    x0, #3
    mov     x1, x19                 /* mpidr = cpu index (virt/GICv2) */
    mov     x2, x20                 /* entry pc */
    mov     x3, x19                 /* context id */
    smc     #0
    add     x21, x19, #2            /* slot index i-1 */
    sub     x22, x21, #3
    ldr     x23, =RES_BASE + RES_CPUON
    add     x23, x23, x22, lsl #2
    str     w0, [x23]
    add     x19, x19, #1
    b       1b
2:
    /* ---- all smcs done: UART output last ---- */
    bl      uart_init
    ldr     x0, =msg_alive
    bl      puts
    ldr     x0, =msg_done
    bl      puts
3:
    wfi
    b       3b

/*
 * Secondary core entry (same EL). x0 = context id (cpu index).
 * Writes own MPIDR and 0xA5+cpu to RES_SEC, parks in wfi.
 */
    .align 4
sec_entry:
    msr     daifset, #0xf
    mov     x19, x0                 /* cpu index */
    /* own stack: 0x70080000 - i*0x1000 */
    mov     x1, #0x70080000
    sub     x1, x1, x19, lsl #12
    mov     sp, x1
    /* record own mpidr at RES_SEC[cpu] (full 64-bit at +0x10+i*8? keep simple:
       store mpidr low/high words into RES_SEC[2i], RES_SEC[2i+1]) */
    mrs     x0, mpidr_el1
    ldr     x1, =RES_BASE + RES_SEC
    add     x1, x1, x19, lsl #3     /* 8 bytes per cpu */
    str     x0, [x1]
    mov     w0, #0xA5
    add     w0, w0, w19
    add     x1, x1, #4
    str     w0, [x1]
4:
    wfi
    b       4b

/* ---- PL011 helpers ---- */
#define UART_DR   0x00
#define UART_FR   0x18
#define UART_IBRD 0x24
#define UART_FBRD 0x28
#define UART_LCRH 0x2C
#define UART_CR   0x30

uart_init:
    mov     x1, #UART_BASE
    mov     w2, #13                 /* IBRD: 24MHz/16/115200 = 13.02 */
    str     w2, [x1, #UART_IBRD]
    mov     w2, #1                 /* FBRD */
    str     w2, [x1, #UART_FBRD]
    mov     w2, #0x70               /* 8N1 + FIFO enable */
    str     w2, [x1, #UART_LCRH]
    mov     w2, #0x301              /* UARTEN | TXE | RXE */
    str     w2, [x1, #UART_CR]
    ret

/* x0 = char */
putc:
    mov     x9, #UART_BASE
1:
    ldr     w10, [x9, #UART_FR]
    tbnz    w10, #5, 1b             /* wait TXFF == 0 */
    str     w0, [x9, #UART_DR]
    ret

/* x0 = NUL-terminated string; uses callee-saved x19 */
puts:
    mov     x19, x0
1:
    ldrb    w0, [x19], #1
    cbz     w0, 2f
    bl      putc
    b       1b
2:
    ret

    .section .rodata
msg_alive: .asciz "BL33: all SMC tests done\r\n"
msg_done:  .asciz "BL33: parked\r\n"
