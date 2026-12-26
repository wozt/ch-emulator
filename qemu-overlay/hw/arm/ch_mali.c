#include "ch_emulator.h"

/* Minimal Mali-470 (Utgard) register facade. The stock MStar r8p0 kernel
 * module discovers a three-PP configuration in the physical resource window
 * at 0xfd340000. MStar does not map offsets above 0xffff linearly: its
 * mali_hw_core_create() uses bit 16 as a bank bit shifted to bit 17, so the
 * broadcast blocks live at 0x23000..0x27100 rather than 0x13000..0x17100.
 * This model implements the management/reset/MMU semantics needed by that
 * driver; it does not yet interpret GPU command lists. */

#define CH_MALI_BASE 0xfd340000ULL
#define CH_MALI_RIU_BASE 0x1f340000ULL
#define CH_MALI_SIZE 0x28000ULL
#define CH_MALI_NREG (CH_MALI_SIZE / 4)

#define MALI_GP_RESET_COMPLETED (1U << 19)
#define MALI_GP_IRQ_VS_END (1U << 0)
#define MALI_GP_IRQ_PLBU_END (1U << 1)
#define MALI_GP_STATUS_BUS_STOPPED 0x4U

#define MALI_PP_IRQ_END_OF_FRAME (1U << 0)
#define MALI_PP_IRQ_RESET_COMPLETED (1U << 12)
#define MALI_PP_STATUS_BUS_STOPPED (1U << 4)

#define MALI_MMU_STATUS_PAGING (1U << 0)
#define MALI_MMU_STATUS_STALL_ACTIVE (1U << 2)
#define MALI_MMU_STATUS_IDLE (1U << 3)
#define MALI_MMU_STATUS_STALL_NOT_ACTIVE (1U << 31)

typedef struct ChMaliState {
    uint32_t regs[CH_MALI_NREG];
    qemu_irq irq;
    uint64_t reads, writes;
} ChMaliState;

static const hwaddr ch_mali_pp_bases[] = {
    0x8000, 0xa000, 0xc000, 0x26000,
};
static const hwaddr ch_mali_real_pp_bases[] = {
    0x8000, 0xa000, 0xc000,
};
static const hwaddr ch_mali_mmu_bases[] = {
    0x3000, 0x4000, 0x5000, 0x6000, 0x25000,
};
static const hwaddr ch_mali_real_pp_mmu_bases[] = {
    0x4000, 0x5000, 0x6000,
};

static inline uint32_t ch_mali_reg_read(ChMaliState *s, hwaddr off)
{
    return s->regs[off / 4];
}

static inline void ch_mali_reg_write(ChMaliState *s, hwaddr off, uint32_t v)
{
    s->regs[off / 4] = v;
}

static hwaddr ch_mali_pp_bank(hwaddr off)
{
    for (unsigned i = 0; i < ARRAY_SIZE(ch_mali_pp_bases); i++) {
        hwaddr base = ch_mali_pp_bases[i];
        if (off >= base && off < base + 0x1100) {
            return base;
        }
    }
    return (hwaddr)-1;
}

static hwaddr ch_mali_mmu_bank(hwaddr off)
{
    for (unsigned i = 0; i < ARRAY_SIZE(ch_mali_mmu_bases); i++) {
        hwaddr base = ch_mali_mmu_bases[i];
        if (off >= base && off < base + 0x24) {
            return base;
        }
    }
    return (hwaddr)-1;
}

static void ch_mali_update_irq(ChMaliState *s)
{
    bool active = false;

    if (!s->irq) {
        return;
    }

    if ((ch_mali_reg_read(s, 0x24) & ch_mali_reg_read(s, 0x2c)) != 0) {
        active = true;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(ch_mali_real_pp_bases); i++) {
        hwaddr base = ch_mali_real_pp_bases[i];
        if ((ch_mali_reg_read(s, base + 0x1020) &
             ch_mali_reg_read(s, base + 0x1028)) != 0) {
            active = true;
        }
    }
    for (unsigned i = 0; i < 4; i++) {
        hwaddr base = ch_mali_mmu_bases[i];
        if ((ch_mali_reg_read(s, base + 0x14) &
             ch_mali_reg_read(s, base + 0x1c)) != 0) {
            active = true;
        }
    }
    qemu_set_irq(s->irq, active);
}

static void ch_mali_bank_zero(ChMaliState *s, hwaddr base, size_t size)
{
    memset(&s->regs[base / 4], 0, size);
}

static void ch_mali_pp_reset(ChMaliState *s, hwaddr base)
{
    uint32_t mask = ch_mali_reg_read(s, base + 0x1028);
    ch_mali_bank_zero(s, base, 0x1100);
    ch_mali_reg_write(s, base + 0x1028, mask);
    ch_mali_reg_write(s, base + 0x1020, MALI_PP_IRQ_RESET_COMPLETED);
}

static void ch_mali_gp_reset(ChMaliState *s)
{
    uint32_t mask = ch_mali_reg_read(s, 0x2c);
    ch_mali_bank_zero(s, 0, 0x98);
    ch_mali_reg_write(s, 0x2c, mask);
    ch_mali_reg_write(s, 0x24, MALI_GP_RESET_COMPLETED);
}

static void ch_mali_mmu_reset(ChMaliState *s, hwaddr base)
{
    ch_mali_bank_zero(s, base, 0x24);
    ch_mali_reg_write(s, base + 0x04,
                      MALI_MMU_STATUS_IDLE | MALI_MMU_STATUS_STALL_NOT_ACTIVE);
}

static void ch_mali_write_reg(ChMaliState *s, hwaddr off, uint32_t v,
                              bool mirrored);

static void ch_mali_mirror_write(ChMaliState *s, hwaddr base, hwaddr reg,
                                 uint32_t v)
{
    if (base == 0x26000) {
        for (unsigned i = 0; i < ARRAY_SIZE(ch_mali_real_pp_bases); i++) {
            ch_mali_write_reg(s, ch_mali_real_pp_bases[i] + reg, v, true);
        }
    } else if (base == 0x25000) {
        for (unsigned i = 0; i < ARRAY_SIZE(ch_mali_real_pp_mmu_bases); i++) {
            ch_mali_write_reg(s, ch_mali_real_pp_mmu_bases[i] + reg, v, true);
        }
    }
}

static void ch_mali_write_reg(ChMaliState *s, hwaddr off, uint32_t v,
                              bool mirrored)
{
    hwaddr base, reg;

    base = ch_mali_pp_bank(off);
    if (base != (hwaddr)-1) {
        reg = off - base;
        switch (reg) {
        case 0x100c: /* PP control */
            if (v & ((1U << 5) | (1U << 7))) {
                ch_mali_pp_reset(s, base);
            } else {
                if (v & (1U << 0)) {
                    ch_mali_reg_write(s, base + 0x1008,
                                      ch_mali_reg_read(s, base + 0x1008) |
                                      MALI_PP_STATUS_BUS_STOPPED);
                }
                if (v & (1U << 6)) {
                    /* Rendering itself is not modelled yet. Complete the job
                     * immediately so the kernel scheduler and userspace ABI
                     * can initialize; command-list translation comes later. */
                    ch_mali_reg_write(s, base + 0x1020,
                                      ch_mali_reg_read(s, base + 0x1020) |
                                      MALI_PP_IRQ_END_OF_FRAME);
                }
            }
            break;
        case 0x1020: /* Raw IRQ status: writes are a test/debug trigger. */
            ch_mali_reg_write(s, off, ch_mali_reg_read(s, off) | v);
            break;
        case 0x1024: /* IRQ clear */
            ch_mali_reg_write(s, base + 0x1020,
                              ch_mali_reg_read(s, base + 0x1020) & ~v);
            break;
        default:
            ch_mali_reg_write(s, off, v);
            break;
        }
        if (!mirrored) {
            ch_mali_mirror_write(s, base, reg, v);
        }
        ch_mali_update_irq(s);
        return;
    }

    base = ch_mali_mmu_bank(off);
    if (base != (hwaddr)-1) {
        reg = off - base;
        switch (reg) {
        case 0x00: /* Page directory pointer is page aligned on hardware. */
            ch_mali_reg_write(s, off, v & ~0xfffU);
            break;
        case 0x08: { /* MMU command */
            uint32_t status = ch_mali_reg_read(s, base + 0x04);
            switch (v) {
            case 0: /* enable paging */
                status |= MALI_MMU_STATUS_PAGING | MALI_MMU_STATUS_IDLE |
                          MALI_MMU_STATUS_STALL_NOT_ACTIVE;
                break;
            case 1: /* disable paging */
                status &= ~MALI_MMU_STATUS_PAGING;
                break;
            case 2: /* enable stall */
                if (status & MALI_MMU_STATUS_PAGING) {
                    status |= MALI_MMU_STATUS_STALL_ACTIVE;
                    status &= ~MALI_MMU_STATUS_STALL_NOT_ACTIVE;
                }
                break;
            case 3: /* disable stall */
                status &= ~MALI_MMU_STATUS_STALL_ACTIVE;
                status |= MALI_MMU_STATUS_STALL_NOT_ACTIVE;
                break;
            case 6: /* hard reset */
                ch_mali_mmu_reset(s, base);
                goto mmu_done;
            default:
                break;
            }
            ch_mali_reg_write(s, base + 0x04, status);
        mmu_done:
            break;
        }
        case 0x18: /* IRQ clear */
            ch_mali_reg_write(s, base + 0x14,
                              ch_mali_reg_read(s, base + 0x14) & ~v);
            break;
        default:
            ch_mali_reg_write(s, off, v);
            break;
        }
        if (!mirrored) {
            ch_mali_mirror_write(s, base, reg, v);
        }
        ch_mali_update_irq(s);
        return;
    }

    if (off < 0x98) { /* GP */
        switch (off) {
        case 0x20: /* GP command */
            if (v & ((1U << 5) | (1U << 10))) {
                ch_mali_gp_reset(s);
            } else {
                uint32_t irq = 0;
                if (v & (1U << 0)) {
                    irq |= MALI_GP_IRQ_VS_END;
                }
                if (v & (1U << 1)) {
                    irq |= MALI_GP_IRQ_PLBU_END;
                }
                if (v & (1U << 9)) {
                    ch_mali_reg_write(s, 0x68,
                                      ch_mali_reg_read(s, 0x68) |
                                      MALI_GP_STATUS_BUS_STOPPED);
                }
                if (irq) {
                    ch_mali_reg_write(s, 0x24,
                                      ch_mali_reg_read(s, 0x24) | irq);
                }
            }
            break;
        case 0x24:
            ch_mali_reg_write(s, off, ch_mali_reg_read(s, off) | v);
            break;
        case 0x28:
            ch_mali_reg_write(s, 0x24, ch_mali_reg_read(s, 0x24) & ~v);
            break;
        default:
            ch_mali_reg_write(s, off, v);
            break;
        }
        ch_mali_update_irq(s);
        return;
    }

    ch_mali_reg_write(s, off, v);
}

static uint64_t ch_mali_read(void *opaque, hwaddr offset, unsigned size)
{
    ChMaliState *s = opaque;
    hwaddr base, roff = offset;
    uint32_t v;

    if (!size || (offset + size) > CH_MALI_SIZE) {
        return 0;
    }

    /* The broadcast blocks are write fan-out/read aggregate windows. Since
     * all real cores receive the same broadcast writes, PP0 (or its MMU) is
     * a valid readback representative and matches the virtual-core usage in
     * the Utgard driver. */
    base = ch_mali_pp_bank(offset);
    if (base == 0x26000) {
        roff = 0x8000 + (offset - 0x26000);
    }
    base = ch_mali_mmu_bank(offset);
    if (base == 0x25000) {
        roff = 0x4000 + (offset - 0x25000);
    }

    base = ch_mali_pp_bank(roff);
    if (base != (hwaddr)-1 && roff - base == 0x1000) {
        /* Product ID 0xcf08 in bits [31:16], r0p0 in the low half. */
        v = 0xcf080000U;
    } else if (base != (hwaddr)-1 && roff - base == 0x102c) {
        v = ch_mali_reg_read(s, base + 0x1020) &
            ch_mali_reg_read(s, base + 0x1028);
    } else if ((base = ch_mali_mmu_bank(roff)) != (hwaddr)-1 &&
               roff - base == 0x20) {
        v = ch_mali_reg_read(s, base + 0x14) &
            ch_mali_reg_read(s, base + 0x1c);
    } else if (roff == 0x0030) {
        v = ch_mali_reg_read(s, 0x24) & ch_mali_reg_read(s, 0x2c);
    } else if (roff == 0x006c) {
        /* GP uses the Mali-450 geometry block ID even on Mali-470. */
        v = 0x0d070000U;
    } else if (roff == 0x1004) {
        /* Plausible single 128 KiB, 4-way, 64-byte-line, 128-bit L2. Only
         * informative: the driver reads it solely for a debug message. */
        v = (7U << 24) | (17U << 16) | (2U << 8) | 6U;
    } else if (roff == 0x1008) {
        v = 0; /* L2 command interface idle */
    } else {
        v = ch_mali_reg_read(s, roff & ~3ULL);
    }

    s->reads++;
    if (getenv("CH_TRACE_MALI") &&
        (offset >= 0x23000 || s->reads <= 128 ||
         !(s->reads & (s->reads - 1)))) {
        qemu_log_mask(LOG_UNIMP, "ch-mali: read off=0x%" HWADDR_PRIx
                      " size=%u value=0x%08x\n", offset, size, v);
    }
    return v;
}

static void ch_mali_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    ChMaliState *s = opaque;

    if (!size || (offset + size) > CH_MALI_SIZE) {
        return;
    }
    s->writes++;
    if (getenv("CH_TRACE_MALI") &&
        (offset >= 0x23000 || s->writes <= 256 ||
         !(s->writes & (s->writes - 1)))) {
        qemu_log_mask(LOG_UNIMP, "ch-mali: write off=0x%" HWADDR_PRIx
                      " size=%u value=0x%08" PRIx64 "\n", offset, size, value);
    }
    ch_mali_write_reg(s, offset & ~3ULL, (uint32_t)value, false);
}

static const MemoryRegionOps ch_mali_ops = {
    .read = ch_mali_read,
    .write = ch_mali_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void ch_mali_reset(void *opaque)
{
    ChMaliState *s = opaque;
    memset(s->regs, 0, sizeof(s->regs));
    for (unsigned i = 0; i < ARRAY_SIZE(ch_mali_mmu_bases); i++) {
        ch_mali_mmu_reset(s, ch_mali_mmu_bases[i]);
    }
}

void ch_mali_init(MachineState *ms, qemu_irq irq)
{
    ChMaliState *s = g_new0(ChMaliState, 1);
    MemoryRegion *mr = g_new0(MemoryRegion, 1);
    MemoryRegion *riu = g_new0(MemoryRegion, 1);

    s->irq = irq;
    ch_mali_reset(s);
    memory_region_init_io(mr, OBJECT(ms), &ch_mali_ops, s,
                          "ch-mali-470", CH_MALI_SIZE);
    memory_region_add_subregion_overlap(get_system_memory(), CH_MALI_BASE,
                                        mr, 0);
    /* The stock kernel registers the static RIU virtual address in its
     * platform resources, then accesses the translated RIU physical bus
     * address. Expose the same state there as well. */
    memory_region_init_io(riu, OBJECT(ms), &ch_mali_ops, s,
                          "ch-mali-470-riu", CH_MALI_SIZE);
    memory_region_add_subregion_overlap(get_system_memory(), CH_MALI_RIU_BASE,
                                        riu, 1);
    qemu_register_reset(ch_mali_reset, s);
}
