#include "ch_emulator.h"

static uint8_t *ch_sram_ptr;
static uint64_t ch_sram_size = 64 * 1024;
static uint8_t *ch_rsa_keybuf;

static void ch_m7322_riu_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    uint8_t *regs = opaque;

    uint16_t old_event = regs[CH_FCIE_EVENT] |
                         ((uint16_t)regs[CH_FCIE_EVENT + 1] << 8);
    uint8_t old_status = regs[CH_FCIE_SD_STATUS];
    uint8_t old_status_hi = regs[CH_FCIE_SD_STATUS + 1];
    unsigned i;

    uint16_t old_aes_ctrl = ch_fcie_reg(regs, 0x247940);
    uint16_t old_aes_status = ch_fcie_reg(regs, 0x2479fc);
    uint16_t old_sha_ctrl = ch_fcie_reg(regs, CH_SHA_CTRL);
    uint16_t old_rsa_ctrl = ch_fcie_reg(regs, CH_RSA_CTRL);
    uint16_t old_int_exp = ch_fcie_reg(regs, CH_RSA_INT_EXP);

    /* STR presence ping at 0x1F001D54: firmware writes 0xbabe and polls for
     * the 0xdead acknowledgement normally produced by the secure agent.
     * Answer instantly; no resident STR agent is emulated yet. */
    if (offset == 0x1d54 && size == 4 && value == 0xbabe) {
        value = 0xdead;
    }
    ch_riu_state_write(opaque, offset, value, size);
    if (offset < CH_RSA_STAT + 2 && offset + size > CH_RSA_STAT) {
        regs[CH_RSA_STAT] = regs[CH_RSA_STAT + 1] = 0;
    }
    if (offset <= CH_RSA_CTRL && offset + size > CH_RSA_CTRL &&
        (old_rsa_ctrl & 1) && !(ch_fcie_reg(regs, CH_RSA_CTRL) & 1)) {
        ch_rsa_reset(regs);
    }
    if (offset <= CH_RSA_IND_START && offset + size > CH_RSA_IND_START &&
        (ch_fcie_reg(regs, CH_RSA_IND_START) & 1)) {
        if (ch_fcie_reg(regs, CH_RSA_IND_CTRL) & 0x0002) {
            ch_rsa_ind_ptr = ch_fcie_reg(regs, CH_RSA_IND_ADDR);
            ch_rsa_ind_armed = true;
            ch_rsa_ind_d0_v = false;
            qemu_log_mask(LOG_UNIMP, "ch-rsa: ind32 arm addr=0x%x\n",
                          ch_rsa_ind_ptr);
        } else {
            uint32_t idx = ch_fcie_reg(regs, CH_RSA_IND_ADDR);
            uint32_t w = idx < 256 ? ch_rsa_ram[idx] : 0;
            regs[CH_RSA_FOUT_LO] = w;
            regs[CH_RSA_FOUT_LO + 1] = w >> 8;
            regs[CH_RSA_FOUT_HI] = w >> 16;
            regs[CH_RSA_FOUT_HI + 1] = w >> 24;
        }
    }
    if (offset <= CH_RSA_IND_D0 && offset + size > CH_RSA_IND_D0) {
        ch_rsa_ind_d0 = (uint16_t)value;
        ch_rsa_ind_d0_v = true;
    }
    if (offset <= CH_RSA_IND_D1 && offset + size > CH_RSA_IND_D1 &&
        ch_rsa_ind_armed && ch_rsa_ind_d0_v) {
        uint16_t d1 = (uint16_t)value;
        uint32_t v = ((uint32_t)(ch_rsa_ind_d0 & 0xff) << 24) |
                     ((uint32_t)(ch_rsa_ind_d0 >> 8) << 16) |
                     ((uint32_t)(d1 & 0xff) << 8) | (uint32_t)(d1 >> 8);
        if (ch_rsa_ind_ptr < 256) {
            ch_rsa_ram[ch_rsa_ind_ptr] = v;
        }
        ch_rsa_ind_ptr++;
        ch_rsa_ind_d0_v = false;
    }
    if (offset <= CH_RSA_INT_EXP && offset + size > CH_RSA_INT_EXP &&
        !(old_int_exp & 1) && (ch_fcie_reg(regs, CH_RSA_INT_EXP) & 1)) {
        ch_rsa_modexp(regs);
    }
    if (offset <= 0x247948 && offset + size > 0x247948) {
        ch_aes_filein = true;
    }
    if (offset < CH_SHA_STAT + 2 && offset + size > CH_SHA_STAT) {
        ch_sha_status(regs);
    }
    if (offset <= CH_SHA_CTRL && offset + size > CH_SHA_CTRL) {
        uint16_t now = ch_fcie_reg(regs, CH_SHA_CTRL);
        if ((old_sha_ctrl ^ now) & 0x0080 && !(now & 0x0080)) {
            ch_sha_reset_state(regs);
        }
        if (!(old_sha_ctrl & 0x0040) && (now & 0x0040)) {
            ch_sha_ready = false;
            ch_sha_status(regs);
        }
        if (!(old_sha_ctrl & 1) && (now & 1)) {
            ch_sha_direct(regs);
        }
    }
    if (offset < 0x2479fe && offset + size > 0x2479fc) {
        regs[0x2479fc] = old_aes_status;
        regs[0x2479fd] = old_aes_status >> 8;
    }
    if (offset <= 0x247940 && offset + size > 0x247940 &&
        (regs[0x247940] & 0x80)) {
        regs[0x2479fc] = 0;
        regs[0x2479fd] = 0;
    } else if (offset <= 0x247940 && offset + size > 0x247940 &&
               !(old_aes_ctrl & 1) && (regs[0x247940] & 1)) {
        ch_aes_observe(regs);
    }
    /* Event bits are hardware-owned; guest writes only acknowledge them. */
    for (i = 0; i < size; i++) {
        hwaddr a = offset + i;
        if (a == CH_FCIE_SD_STATUS) {
            regs[a] = old_status & ~((value >> (8 * i)) & 0x3f);
        } else if (a == CH_FCIE_SD_STATUS + 1) {
            regs[a] = old_status_hi;
        }
        if (a == CH_FCIE_EVENT || a == CH_FCIE_EVENT + 1) {
            regs[a] = (old_event >> (8 * (a - CH_FCIE_EVENT))) &
                      ~(value >> (8 * i));
        }
    }
    if (offset < CH_FCIE_EVENT + 2 && offset + size > CH_FCIE_EVENT &&
        old_event != (regs[CH_FCIE_EVENT] |
                      ((uint16_t)regs[CH_FCIE_EVENT + 1] << 8))) {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: events=0x%04x\n",
                      regs[CH_FCIE_EVENT] | (regs[CH_FCIE_EVENT + 1] << 8));
    }
    if (offset <= CH_FCIE_RST && offset + size > CH_FCIE_RST) {
        ch_fcie_reset_value(regs);
        if (!(regs[CH_FCIE_RST] & 1)) {
            regs[CH_FCIE_EVENT] = regs[CH_FCIE_EVENT + 1] = 0;
            regs[CH_FCIE_INT_EN] = regs[CH_FCIE_INT_EN + 1] = 0;
            regs[CH_FCIE_CTRL] = regs[CH_FCIE_CTRL + 1] = 0;
            regs[CH_FCIE_SD_STATUS] = 0;
        }
        qemu_log_mask(LOG_UNIMP, "ch-fcie: reset=0x%02x\n",
                      regs[CH_FCIE_RST]);
    }
    if (offset <= CH_FCIE_CTRL && offset + size > CH_FCIE_CTRL &&
        (regs[CH_FCIE_CTRL] & 0x40) && (regs[CH_FCIE_RST] & 1)) {
        ch_fcie_command(regs);
    }
    if (offset <= CH_MIU_FIRE && offset + size > CH_MIU_FIRE) {
        if (regs[CH_MIU_FIRE] & 1) {
            regs[CH_MIU_DONE + 1] |= 0x10;
        } else {
            regs[CH_MIU_DONE + 1] &= ~0x10;
        }
    }
}

static uint64_t ch_m7322_riu_read(void *opaque, hwaddr offset, unsigned size)
{
    uint64_t value = ch_riu_state_read(opaque, offset, size);

    /* eFuse/secure command status at 0x1F0040A0: bit 0x2000 is a busy flag
     * the hardware clears when the command completes. Model instant
     * completion so firmware polling does not stall. */
    if (offset <= 0x40a1 && offset + size > 0x40a1) {
        int bit = 13 - 8 * (int)(offset - 0x40a0);
        if (bit >= 0 && bit < 64) {
            value &= ~(1ULL << bit);
        }
    }
    /* Command/status port at 0x1F202400 (STR mailbox candidate): firmware
     * writes small command words and polls bit 15 for completion. No agent
     * is attached yet, so report instant completion. */
    if (offset <= 0x202401 && offset + size > 0x202401) {
        int bit = 15 - 8 * (int)(offset - 0x202400);
        if (bit >= 0 && bit < 64) {
            value |= 1ULL << bit;
        }
    }
    return value;
}

const MemoryRegionOps ch_m7322_riu_ops = {
    .read = ch_m7322_riu_read,
    .write = ch_m7322_riu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};
void ch_m7322_reset(void *opaque)
{
    uint8_t *regs = opaque;
    ch_mstar_reset(opaque);
    regs[CH_FCIE_RST] = 1;
    ch_fcie_reset_state();
    ch_sha_reset_state(regs);
    ch_rsa_reset(regs);
    /* Emulate BootROM key provisioning: the mask ROM deposits the RSA
     * boot public key in SRAM and publishes the E/N offsets through
     * POR_STATUS (RIU byte offsets 0x200A28/0x200A2C). The key bytes
     * themselves are served by a read-only overlay at 0x1FC0F000 (see
     * ch_boot_window_init) so image reloads cannot clobber them. */
    if (ch_sram_ptr && ch_sram_size > 0x10200 && ch_rsa_keybuf) {
        regs[0x200a28] = 0x00; regs[0x200a29] = 0xf1; /* E */
        regs[0x200a2c] = 0x00; regs[0x200a2d] = 0xf0; /* N */
    }
}
/* SDK confirms SRAM base; capacity is an experimental configuration. */

/* RSA boot public key overlay: N limbs at +0x000, exponent at +0x100.
 * Read-only so guest image reloads cannot overwrite the provisioned key. */
static uint64_t ch_rsa_key_read(void *opaque, hwaddr offset, unsigned size)
{
    uint64_t v = 0;
    unsigned i;
    for (i = 0; i < size && offset + i < 0x200; i++) {
        v |= (uint64_t)ch_rsa_keybuf[offset + i] << (8 * i);
    }
    return v;
}

static void ch_rsa_key_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    /* Key material is read-only for the guest. */
}

static const MemoryRegionOps ch_rsa_key_ops = {
    .read = ch_rsa_key_read,
    .write = ch_rsa_key_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ch_boot_window_init(MachineState *ms)
{
    const char *path = g_getenv("CH_BOOT_WINDOW_IMAGE");
    const char *size_arg = g_getenv("CH_SRAM_SIZE");
    uint64_t size = ch_sram_size;
    struct stat st;
    MemoryRegion *mr;
    if (size_arg && *size_arg) {
        char *end;
        size = g_ascii_strtoull(size_arg, &end, 0);
        if (*end || size < 0x3000 || size > 4 * 1024 * 1024 || size % 4096) {
            error_report("ch-emulator: invalid SRAM size");
            exit(EXIT_FAILURE);
        }
    }
    ch_sram_size = size;
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_ram_nomigrate(mr, OBJECT(ms), "ch-sram", size, &error_fatal);
    ch_sram_ptr = memory_region_get_ram_ptr(mr);
    if (path && *path) {
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
            st.st_size < 4 || (uint64_t)st.st_size > size || st.st_size % 4 ||
            pread(fd, memory_region_get_ram_ptr(mr), st.st_size, 0) != st.st_size) {
            error_report("ch-emulator: invalid SRAM snapshot");
            exit(EXIT_FAILURE);
        }
        close(fd);
    }
    memory_region_add_subregion(get_system_memory(), 0x1fc00000ULL, mr);
    qemu_log_mask(LOG_GUEST_ERROR, "ch-sram: mapped %" PRIu64
                  " bytes read/write at 0x1fc00000 (experimental size)\n", size);

    /* RSA boot public key at 0x1FC0F000 (N) / 0x1FC0F100 (E): the mask
     * ROM normally deposits it; SBoot finds it through POR_STATUS.
     * Modulus = boot0 partition bytes 0..255 as a big-endian integer,
     * stored as 64 little-endian u32 limbs (LSW first) to match the
     * forward IND32 loads. Exponent = 0x10001 in limb 0. */
    if (ch_emmc_boot_fd_get(0) >= 0 && size > 0x10200) {
        uint8_t pub[256];
        if (pread(ch_emmc_boot_fd_get(0), pub, sizeof(pub), 0) ==
            (ssize_t)sizeof(pub)) {
            unsigned i;
            uint32_t limb;
            ch_rsa_keybuf = g_malloc0(0x200);
            for (i = 0; i < 64; i++) {
                limb = ((uint32_t)pub[252 - 4 * i] << 24) |
                                ((uint32_t)pub[253 - 4 * i] << 16) |
                                ((uint32_t)pub[254 - 4 * i] << 8) |
                                (uint32_t)pub[255 - 4 * i];
                memcpy(ch_rsa_keybuf + 4 * i, &limb, 4);
            }
            limb = 0x00010001;
            memcpy(ch_rsa_keybuf + 0x100, &limb, 4);
            MemoryRegion *kr = g_new0(MemoryRegion, 1);
            memory_region_init_io(kr, OBJECT(ms), &ch_rsa_key_ops, NULL,
                                  "ch-rsa-key", 0x200);
            memory_region_add_subregion_overlap(get_system_memory(),
                                                0x1fc0f000ULL, kr, 1);
            qemu_log_mask(LOG_UNIMP, "ch-rsa: boot pubkey overlay"
                          " at 0x1fc0f000\n");
        }
    }
}

/* The mask ROM provides the initial stack before jumping to SBoot; model it
 * as the top of the SRAM window. SBoot later moves SP to DRAM itself. */
static ARMCPU *ch_m7322_boot_cpu;

static void ch_m7322_machine_reset(MachineState *ms, ResetType type)
{
    qemu_devices_reset(type);
    if (ch_m7322_boot_cpu) {
        ch_m7322_boot_cpu->env.regs[13] = 0x1fc00000ULL + ch_sram_size;
    }
}

/* SDK MIU0 bus base; size is a bring-up choice, not measured silicon. */
static void ch_m7322_start(MachineState *ms)
{
    ch_emmc_open();
    ch_boot_window_init(ms);
    ARMCPU *cpu = ch_cpu_ram_at(ms, 0x20000000ULL);
    /* MIU1 at 0xA0000000 (MSTAR_MIU1_BUS_BASE): second DRAM channel used
     * by SBoot for keybank/scratch buffers. Provisioned as separate RAM;
     * exact size/channel split is unverified. */
    MemoryRegion *miu1 = g_new0(MemoryRegion, 1);
    memory_region_init_ram_nomigrate(miu1, OBJECT(ms), "ch-miu1",
                                     256 * 1024 * 1024, &error_fatal);
    memory_region_add_subregion(get_system_memory(), 0xA0000000ULL, miu1);
    ch_m7322_boot_cpu = cpu;
    DeviceState *gic = qdev_new(TYPE_ARM_GIC);
    SysBusDevice *bus = SYS_BUS_DEVICE(gic);

    /* Stock DTB uses GICv2. 256 lines is a provisional capacity. */
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", 1);
    qdev_prop_set_uint32(gic, "num-irq", 256);
    sysbus_realize_and_unref(bus, &error_fatal);
    sysbus_mmio_map(bus, 0, 0x16001000ULL);
    sysbus_mmio_map(bus, 1, 0x16002000ULL);
    sysbus_connect_irq(bus, 0, qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(bus, 1, qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ));
    /* SDK TX/LSR spacing agrees with the original MBoot trace. */
    ch_miu0_size = ms->ram_size;
    ch_mstar_devices(ms, 3);
    ch_xiu_init(ms);
    ch_timer_init(ms);
}

static void ch_m7322_init(MachineClass *mc)
{
    ch_mstar_init(mc);
    mc->desc = "CHiQ M7322 MBoot bring-up (partial hardware)";
    mc->init = ch_m7322_start;
    mc->reset = ch_m7322_machine_reset;
    mc->default_ram_size = 128ULL * 1024 * 1024;
    mc->default_ram_id = "ch-emulator-m7322.ram";
}

DEFINE_MACHINE("ch-emulator-m7322", ch_m7322_init)
