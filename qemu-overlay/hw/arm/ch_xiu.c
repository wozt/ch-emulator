#include "ch_emulator.h"

static ChReadSample ch_xiu_samples[256], ch_xiu_writes[256];

/* SDK XIU base; 64 KiB is an experimental aperture, not a silicon size. */
#define CH_XIU_BASE 0x1f600000ULL
/* XIU/XC extended banks share this aperture on M7322. The panel
 * driver reaches at least 0x1F661B48; use the same 4 MiB span as the
 * PM RIU window so high register banks decode instead of aborting. */
#define CH_XIU_SIZE 0x400000ULL

static uint64_t ch_xiu_read(void *opaque, hwaddr offset, unsigned size)
{
    uint8_t *regs = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        value |= (uint64_t)regs[offset + i] << (8 * i);
    }
    if (ch_sha_stream && offset == 0x20) {
        /* SHA streaming: accept one 16-byte W-FIFO entry per poll. */
        value = (value & ~0x1ffULL) | 0x11;
    }
    if (ch_trace_regs() &&
        ch_sample_read(ch_xiu_samples, offset, size, value)) {
        qemu_log_mask(LOG_UNIMP, "ch-xiu: read offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", offset, size, value);
    }
    return value;
}

static void ch_xiu_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    uint8_t *regs = opaque;
    unsigned i;

    for (i = 0; i < size; i++) {
        regs[offset + i] = value >> (8 * i);
    }
    ch_sha_stream_feed(regs, offset, size);
    if (ch_trace_regs() &&
        ch_sample_read(ch_xiu_writes, offset, size, value)) {
        qemu_log_mask(LOG_UNIMP, "ch-xiu: write offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", offset, size, value);
    }
}

static const MemoryRegionOps ch_xiu_ops = {
    .read = ch_xiu_read,
    .write = ch_xiu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ch_xiu_reset(void *opaque)
{
    memset(opaque, 0, CH_XIU_SIZE);
    memset(ch_xiu_samples, 0, sizeof(ch_xiu_samples));
    memset(ch_xiu_writes, 0, sizeof(ch_xiu_writes));
}

void ch_xiu_init(MachineState *ms)
{
    MemoryRegion *xiu = g_new0(MemoryRegion, 1);
    uint8_t *regs = g_malloc0(CH_XIU_SIZE);

    memory_region_init_io(xiu, OBJECT(ms), &ch_xiu_ops, regs,
                          "ch-m7322-xiu", CH_XIU_SIZE);
    memory_region_add_subregion(get_system_memory(), CH_XIU_BASE, xiu);
    qemu_register_reset(ch_xiu_reset, regs);
}
