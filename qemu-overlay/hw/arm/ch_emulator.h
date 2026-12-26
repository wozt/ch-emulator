/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Shared declarations for the CHiQ experimental machine devices.
 * The monolithic ch_emulator.c was split per device block; this header
 * carries the cross-module state and prototypes. */
#ifndef CH_EMULATOR_H
#define CH_EMULATOR_H

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "crypto/cipher.h"
#include "crypto/hash.h"
#include "hw/boards.h"
#include "hw/sysbus.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/a9scu.h"
#include "hw/timer/a9gtimer.h"
#include "hw/timer/arm_mptimer.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/char/pl011.h"
#include "hw/char/serial-mm.h"
#include "sysemu/reset.h"
#include "exec/address-spaces.h"
#include "sysemu/sysemu.h"
#include "target/arm/cpu.h"

#define CH_RIU_TEST_BASE 0x1f000000ULL
#define CH_RIU_TEST_SIZE 0x00400000ULL

/* Candidate UART placement and stride, not verified on MSD6886. */
#define CH_UART_CANDIDATE 0x1f201300ULL

/* M7322 MIU pipe handshake: immediate completion in the coherent model. */
#define CH_MIU_FIRE 0x203114
#define CH_MIU_DONE 0x203140
#define CH_CLK_MEAS_COUNT 0x203be8
#define CH_CLK_MEAS_CTRL  0x203bec
#define CH_CLK_TYPE_CA55  0x203bf0
#define CH_CLK_TYPE_MPL   0x203bf4

/* Local BDMA (SBoot _memcpy): src/dst/len as u16 lo/hi pairs, fire+status. */
#define CH_BDMA_FIRE   0x201200
#define CH_BDMA_STAT   0x201204
#define CH_BDMA_CFG    0x201208
#define CH_BDMA_DIR    0x20120c
#define CH_BDMA_SRC_LO 0x201210
#define CH_BDMA_SRC_HI 0x201214
#define CH_BDMA_DST_LO 0x201218
#define CH_BDMA_DST_HI 0x20121c
#define CH_BDMA_LEN_LO 0x201220
#define CH_BDMA_LEN_HI 0x201224
#define CH_FCIE_EVENT 0x222600
#define CH_FCIE_INT_EN 0x222604
#define CH_FCIE_CTRL 0x222630
#define CH_FCIE_SD_STATUS 0x222634
#define CH_FCIE_FIFO 0x222680
#define CH_FCIE_RST 0x2226fc
#define CH_FCIE_STATUS 0x1e

/* AESDMA/SHA/RSA register offsets inside the RIU crypto window. */
#define CH_AESDMA_CTRL2 0x24797c /* SHA_FROM_IN 0x0100, OUT 0x0200, XIU_CA9 0x1000 */
#define CH_SHA_CTRL      0x247820
#define CH_SHA_ADDR_LO   0x247828
#define CH_SHA_ADDR_HI   0x24782c
#define CH_SHA_LEN_LO    0x247830
#define CH_SHA_LEN_HI    0x247834
#define CH_SHA_STAT      0x24783c
#define CH_SHA_OUT       0x247840
#define CH_SHA_MAX_LEN   (256ULL * 1024 * 1024)
#define CH_RSA_IND_START  0x247880
#define CH_RSA_IND_CTRL   0x247884
#define CH_RSA_IND_ADDR   0x247888
#define CH_RSA_IND_D0     0x24788c
#define CH_RSA_IND_D1     0x247890
#define CH_RSA_FOUT_LO    0x247894
#define CH_RSA_FOUT_HI    0x247898
#define CH_RSA_INT_EXP    0x24789c
#define CH_RSA_CTRL       0x2478a0
#define CH_RSA_STAT       0x2478a4
#define CH_RSA_MAX_LIMBS  72

/* FCIE eMMC command-engine states. */
enum ChEmmcState { CH_IDLE, CH_READY, CH_IDENT, CH_STBY, CH_TRAN };

/* Sample repeated read tuples, including alternating polling registers.
 * Direct-mapped slots: collisions merely cause additional logging. */
typedef struct ChReadSample {
    hwaddr offset;
    uint64_t value, count;
    unsigned size;
} ChReadSample;

static inline bool ch_sample_read(ChReadSample *slots, hwaddr offset,
                                  unsigned size, uint64_t value)
{
    ChReadSample *r = &slots[(offset ^ (offset >> 8) ^ size ^ value ^
                              (value >> 8)) & 255];
    if (!r->count || r->offset != offset || r->size != size ||
        r->value != value) {
        *r = (ChReadSample){ .offset = offset, .size = size,
                             .value = value, .count = 1 };
    } else {
        r->count++;
    }
    return r->count <= 4 || !(r->count & (r->count - 1));
}

/* Cross-module state. */
extern uint8_t *ch_riu_regs;
extern uint64_t ch_miu0_size;

#define CH_GE0_BASE 0x205000
extern bool ch_sha_stream;
extern bool ch_sha_ready;
extern bool ch_aes_filein;
extern uint32_t ch_rsa_ram[256];
extern uint32_t ch_rsa_ind_ptr;
extern uint16_t ch_rsa_ind_d0;
extern bool ch_rsa_ind_armed, ch_rsa_ind_d0_v;
/* RPMB HMAC key material: gu8_auto_key captured from the guest when the
 * GetHmacKey AES-ECB op runs (EFUSEKEY0 is a no-op, so it stays the
 * CID-derived plaintext). ch_fcie.c falls back to a CID guess. */
extern uint8_t ch_rpmb_auto_key[32];
extern bool ch_rpmb_auto_key_valid;

/* Machine helpers (ch_emulator.c). */
/* Defined in target/arm/cpu.c: force AArch32 reset state on AArch64
 * cores (ch-emulator machines boot ARMv7 sboot payloads). */
extern bool arm_cpu_force_aarch32_reset;
ARMCPU *ch_cpu_ram_at(MachineState *ms, hwaddr base, int64_t mpidr);
void ch_cpu_ram_init(MachineState *ms);
void ch_emulator_init(MachineState *ms);
void ch_emulator32_machine_init(MachineClass *mc);
void ch_mstar_init(MachineClass *mc);
void ch_mstar_reset(void *opaque);
void ch_mstar_devices(MachineState *ms, int regshift, qemu_irq uart_irq);
uint64_t ch_riu_state_read(void *opaque, hwaddr offset, unsigned size);
void ch_riu_state_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size);
/* Verbose per-access register tracing (CH_TRACE_REGS=1). Real firmware
 * issues thousands of MMIO accesses/sec, so the default -d unimp stream is
 * flooded with ch-riu/ch-timer/ch-xiu register dumps. Those are gated
 * behind this flag; milestone and error events stay unconditional. */
bool ch_trace_regs(void);

/* FCIE/eMMC engine (ch_fcie.c). */
void ch_emmc_open(void);
uint16_t ch_fcie_reg(const uint8_t *regs, unsigned off);
void ch_fcie_reset_value(uint8_t *regs);
void ch_fcie_command(uint8_t *regs);
void ch_fcie_reset_state(void);
int ch_emmc_boot_fd_get(unsigned partition);

/* AES/SHA/RSA engines (ch_crypto.c). */
void ch_aes_observe(uint8_t *regs);
void ch_aes2_observe(uint8_t *regs);
void ch_sha_status(uint8_t *regs);
void ch_rsa_modexp(uint8_t *regs);
void ch_sha_direct(uint8_t *regs);
void ch_sha_reset_state(uint8_t *regs);
void ch_sha_stream_feed(uint8_t *xiu, hwaddr offset, unsigned size);
void ch_rsa_reset(uint8_t *regs);

/* Peripherals. */
void ch_xiu_init(MachineState *ms);
void ch_timer_init(MachineState *ms);
void ch_display_init(MachineState *ms);
void ch_display_reset(void);
const char *ch_video_frame(void);
void ch_mali_init(MachineState *ms, qemu_irq irq);
void ch_gpuhost_init(void);
void ch_jpeg_write(uint8_t *regs, hwaddr offset, uint64_t value,
                   unsigned size);
void ch_jpeg_reset(void);
void ch_ge_write(uint8_t *regs, hwaddr offset, uint64_t value,
                 unsigned size);
void ch_ge_reset(void);
hwaddr ch_mma_translate(hwaddr addr);

/* M7322 machine (ch_m7322.c), referenced by the shared mstar glue. */
extern const MemoryRegionOps ch_m7322_riu_ops;
void ch_m7322_reset(void *opaque);

#endif /* CH_EMULATOR_H */
