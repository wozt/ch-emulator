/*
 * arch32_shim.S - AArch64 EL3 stub that drops into AArch32 SVC/EL1.
 *
 * virt (secure=on, cortex-a55) resets at EL3/AArch64 with EL1 already
 * configured for AArch32 (SCR_EL3.RW=0 at reset). This stub programs
 * SPSR_EL3/ELR_EL3 and ERETs into the AArch32 probe, reproducing the
 * firmware-style AArch32 boot path on a reference machine.
 *
 * SPSR_EL3=0xd3: AArch32 SVC mode (0x13) with IRQ+FIQ masked; bit4 set
 * selects the AArch32 return path (PSTATE.nRW).
 *
 * Build (AArch64):
 *   aarch64-linux-gnu-gcc -nostdlib -ffreestanding -mgeneral-regs-only \
 *       -DPROBE_ADDR=0x... -Ttext=<SHIM_ADDR> -c arch32_shim.S -o ..o
 *   aarch64-linux-gnu-ld -o ..elf ..o
 *   aarch64-linux-gnu-objcopy -O binary ..elf ..bin
 */
#ifndef PROBE_ADDR
#define PROBE_ADDR 0x40201000
#endif

    .arch armv8-a
    .section .text.boot
    .global _start
    .type _start, %function
_start:
    mov     x0, #0xd3               /* AArch32 SVC, DAIF masked */
    msr     spsr_el3, x0
    ldr     x0, =PROBE_ADDR
    msr     elr_el3, x0
    isb
    eret
    .size _start, .-_start
