#include "ch_emulator.h"

/* PIU timer: 12 MHz per M7322 SDK. Wrap/HIT and stop semantics provisional. */
#define CH_TIMER_BASE 0x1f006040ULL
#define CH_TIMER_SIZE 0x18

typedef struct ChTimer {
    uint16_t enable, hit;
    uint32_t max, stopped;
    int64_t start_ns;
    uint64_t reads;
} ChTimer;

static uint32_t ch_timer_count(ChTimer *t)
{
    uint64_t ns, ticks, period;

    if (!(t->enable & 1)) {
        return t->stopped;
    }
    ns = MAX(0, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start_ns);
    ticks = (ns / 1000) * 12 + (ns % 1000) * 12 / 1000;
    period = (uint64_t)t->max + 1;
    if (ticks >= period) {
        t->hit |= 1;
    }
    return ticks % period;
}

static uint64_t ch_timer_read(void *opaque, hwaddr offset, unsigned size)
{
    ChTimer *t = opaque;
    uint32_t count = ch_timer_count(t);
    uint16_t value = 0;

    switch (offset) {
    case 0: value = t->enable; break;
    case 4: value = t->hit; break;
    case 8: value = t->max; break;
    case 12: value = t->max >> 16; break;
    case 16: value = count; break;
    case 20: value = count >> 16; break;
    }
    /* Sample polling traffic even when alternating registers/values. */
    t->reads++;
    if (ch_trace_regs() &&
        (t->reads <= 32 || !(t->reads & (t->reads - 1)))) {
        qemu_log_mask(LOG_UNIMP, "ch-timer: read offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%x reads=%" PRIu64 "\n",
                      offset, size, value, t->reads);
    }
    return value;
}

static void ch_timer_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    ChTimer *t = opaque;

    switch (offset) {
    case 0:
        if ((t->enable & 1) && !(value & 1)) {
            t->stopped = ch_timer_count(t);
        } else if (!(t->enable & 1) && (value & 1)) {
            t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            t->stopped = 0;
            t->hit = 0;
        }
        t->enable = value;
        break;
    case 4: t->hit &= ~value; break;
    case 8: t->max = (t->max & 0xffff0000U) | (value & 0xffff); break;
    case 12: t->max = (t->max & 0xffffU) | ((value & 0xffff) << 16); break;
    }
    if (ch_trace_regs()) {
        qemu_log_mask(LOG_UNIMP, "ch-timer: write offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", offset, size, value);
    }
}

static const MemoryRegionOps ch_timer_ops = {
    .read = ch_timer_read,
    .write = ch_timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 2 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void ch_timer_reset(void *opaque)
{
    ChTimer *t = opaque;
    memset(t, 0, sizeof(*t));
    t->max = UINT32_MAX;
}

void ch_timer_init(MachineState *ms)
{
    ChTimer *t = g_new0(ChTimer, 1);
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    ch_timer_reset(t);
    memory_region_init_io(mr, OBJECT(ms), &ch_timer_ops, t,
                          "ch-m7322-timer", CH_TIMER_SIZE);
    memory_region_add_subregion_overlap(get_system_memory(), CH_TIMER_BASE,
                                        mr, 0);
    qemu_register_reset(ch_timer_reset, t);
}
