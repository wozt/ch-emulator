/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CHiQ U43H7L experimental board: synthetic bring-up map, not MSD6886 silicon. */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/boards.h"
#include "hw/sysbus.h"
#include "hw/intc/arm_gic.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/char/pl011.h"
#include "hw/char/serial-mm.h"
#include "sysemu/reset.h"
#include "exec/address-spaces.h"
#include "sysemu/sysemu.h"
#include "target/arm/cpu.h"

#define CH_RAM_BASE  0x40000000ULL
#define CH_UART_BASE 0x10000000ULL
#define CH_MAX_RAM   (1024ULL * 1024 * 1024)

static ARMCPU *ch_cpu_ram_at(MachineState *ms, hwaddr base)
{
    Object *cpu;
    MemoryRegion *sysmem = get_system_memory();

    if (!ms->ram || ms->ram_size > CH_MAX_RAM) {
        error_report("ch-emulator: use RAM size <= 1024 MiB");
        exit(EXIT_FAILURE);
    }
    if (ms->kernel_filename || ms->firmware || ms->initrd_filename) {
        error_report("ch-emulator: stock boot is not implemented; use a synthetic loader");
        exit(EXIT_FAILURE);
    }

    memory_region_add_subregion(sysmem, base, ms->ram);
    cpu = object_new(ms->cpu_type);
    object_property_set_link(cpu, "memory", OBJECT(sysmem), &error_fatal);
    qdev_realize(DEVICE(cpu), NULL, &error_fatal);
    object_unref(cpu);
    return ARM_CPU(cpu);
}

static void ch_cpu_ram_init(MachineState *ms)
{
    ch_cpu_ram_at(ms, CH_RAM_BASE);
}

static void ch_emulator_init(MachineState *ms)
{
    ch_cpu_ram_init(ms);
    /* Polling-only test UART; no target IRQ routing is claimed. */
    pl011_create(CH_UART_BASE, NULL, serial_hd(0));
}

static void ch_emulator_machine_init(MachineClass *mc)
{
    mc->desc = "CHiQ U43H7L experimental skeleton (synthetic map)";
    mc->init = ch_emulator_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->min_cpus = 1;
    mc->max_cpus = 1;
    mc->default_cpus = 1;
    mc->default_ram_size = 64ULL * 1024 * 1024;
    mc->default_ram_id = "ch-emulator.ram";
    mc->no_cdrom = true;
    mc->no_floppy = true;
    mc->no_parallel = true;
}

DEFINE_MACHINE("ch-emulator", ch_emulator_machine_init)

static void ch_emulator32_machine_init(MachineClass *mc)
{
    ch_emulator_machine_init(mc);
    mc->desc = "CHiQ experimental AArch32 skeleton (synthetic map)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->default_ram_id = "ch-emulator32.ram";
}

DEFINE_MACHINE("ch-emulator32", ch_emulator32_machine_init)

/* Experimental RIU aperture, not a verified target physical address. */
#define CH_RIU_TEST_BASE 0x1f000000ULL
#define CH_RIU_TEST_SIZE 0x00400000ULL

static uint64_t ch_riu_read(void *opaque, hwaddr offset, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "ch-riu: read offset=0x%" HWADDR_PRIx
                  " size=%u\n", offset, size);
    return 0;
}

static void ch_riu_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "ch-riu: write offset=0x%" HWADDR_PRIx
                  " size=%u value=0x%" PRIx64 "\n", offset, size, value);
}

static const MemoryRegionOps ch_riu_ops = {
    .read = ch_riu_read,
    .write = ch_riu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ch_riu_machine_start(MachineState *ms)
{
    MemoryRegion *riu = g_new0(MemoryRegion, 1);

    ch_emulator_init(ms);
    memory_region_init_io(riu, OBJECT(ms), &ch_riu_ops, NULL,
                          "ch-riu-test", CH_RIU_TEST_SIZE);
    memory_region_add_subregion(get_system_memory(), CH_RIU_TEST_BASE, riu);
}

static void ch_riu_machine_init(MachineClass *mc)
{
    ch_emulator32_machine_init(mc);
    mc->desc = "CHiQ RIU experimental trace fixture (synthetic map)";
    mc->init = ch_riu_machine_start;
    mc->default_ram_id = "ch-emulator-riu.ram";
}

DEFINE_MACHINE("ch-emulator-riu", ch_riu_machine_init)

/* Sample repeated read tuples, including alternating polling registers.
 * Direct-mapped slots: collisions merely cause additional logging. */
typedef struct ChReadSample {
    hwaddr offset;
    uint64_t value, count;
    unsigned size;
} ChReadSample;

static bool ch_sample_read(ChReadSample *slots, hwaddr offset,
                           unsigned size, uint64_t value)
{
    ChReadSample *r = &slots[(offset ^ (offset >> 8) ^ size ^ value ^ (value >> 8)) & 255];
    if (!r->count || r->offset != offset || r->size != size ||
        r->value != value) {
        *r = (ChReadSample){ .offset = offset, .size = size,
                             .value = value, .count = 1 };
    } else {
        r->count++;
    }
    return r->count <= 4 || !(r->count & (r->count - 1));
}

static ChReadSample ch_riu_samples[256], ch_xiu_samples[256];
static ChReadSample ch_riu_writes[256], ch_xiu_writes[256];

/* Stateful experimental aperture; no silicon reset values are assumed. */
static uint64_t ch_riu_state_read(void *opaque, hwaddr offset, unsigned size)
{
    uint8_t *regs = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        value |= (uint64_t)regs[offset + i] << (8 * i);
    }
    if (ch_sample_read(ch_riu_samples, offset, size, value)) {
        qemu_log_mask(LOG_UNIMP, "ch-riu-state: read offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", offset, size, value);
    }
    return value;
}

static void ch_riu_state_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    uint8_t *regs = opaque;
    unsigned i;

    for (i = 0; i < size; i++) {
        regs[offset + i] = value >> (8 * i);
    }
    if (ch_sample_read(ch_riu_writes, offset, size, value)) {
        ch_riu_write(NULL, offset, value, size);
    }
}

static const MemoryRegionOps ch_riu_state_ops = {
    .read = ch_riu_state_read,
    .write = ch_riu_state_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ch_riu_state_start(MachineState *ms)
{
    MemoryRegion *riu = g_new0(MemoryRegion, 1);
    uint8_t *regs = g_malloc0(CH_RIU_TEST_SIZE);

    ch_emulator_init(ms);
    memory_region_init_io(riu, OBJECT(ms), &ch_riu_state_ops, regs,
                          "ch-riu-state", CH_RIU_TEST_SIZE);
    memory_region_add_subregion(get_system_memory(), CH_RIU_TEST_BASE, riu);
}

static void ch_riu_state_init(MachineClass *mc)
{
    ch_emulator32_machine_init(mc);
    mc->desc = "CHiQ stateful RIU experimental fixture (synthetic map)";
    mc->init = ch_riu_state_start;
    mc->default_ram_id = "ch-emulator-riu-state.ram";
}

DEFINE_MACHINE("ch-emulator-riu-state", ch_riu_state_init)

/* Candidate UART placement and stride, not verified on MSD6886. */
#define CH_UART_CANDIDATE 0x1f201300ULL

/* M7322 MIU pipe handshake: immediate completion in the coherent model. */
#define CH_MIU_FIRE 0x203114
#define CH_MIU_DONE 0x203140
#define CH_FCIE_EVENT 0x222600
#define CH_FCIE_INT_EN 0x222604
#define CH_FCIE_RST 0x2226fc
#define CH_FCIE_STATUS 0x1e

static void ch_fcie_reset_value(uint8_t *regs)
{
    regs[CH_FCIE_RST] = (regs[CH_FCIE_RST] & ~CH_FCIE_STATUS) |
        ((regs[CH_FCIE_RST] & 1) ? 0 : CH_FCIE_STATUS);
}

static void ch_m7322_riu_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    uint8_t *regs = opaque;

    uint16_t old_event = regs[CH_FCIE_EVENT] |
                         ((uint16_t)regs[CH_FCIE_EVENT + 1] << 8);
    unsigned i;

    ch_riu_state_write(opaque, offset, value, size);
    /* Event bits are hardware-owned; guest writes only acknowledge them. */
    for (i = 0; i < size; i++) {
        hwaddr a = offset + i;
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
        }
        qemu_log_mask(LOG_UNIMP, "ch-fcie: reset=0x%02x\n",
                      regs[CH_FCIE_RST]);
    }
    if (offset <= CH_MIU_FIRE && offset + size > CH_MIU_FIRE) {
        if (regs[CH_MIU_FIRE] & 1) {
            regs[CH_MIU_DONE + 1] |= 0x10;
        } else {
            regs[CH_MIU_DONE + 1] &= ~0x10;
        }
    }
}

static const MemoryRegionOps ch_m7322_riu_ops = {
    .read = ch_riu_state_read,
    .write = ch_m7322_riu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ch_mstar_reset(void *opaque)
{
    memset(opaque, 0, CH_RIU_TEST_SIZE);
    memset(ch_riu_samples, 0, sizeof(ch_riu_samples));
    memset(ch_riu_writes, 0, sizeof(ch_riu_writes));
}

static void ch_m7322_reset(void *opaque)
{
    uint8_t *regs = opaque;
    ch_mstar_reset(opaque);
    regs[CH_FCIE_RST] = 1;
}

static void ch_mstar_devices(MachineState *ms, int regshift)
{
    MemoryRegion *riu = g_new0(MemoryRegion, 1);
    uint8_t *regs = g_malloc0(CH_RIU_TEST_SIZE);

    memory_region_init_io(riu, OBJECT(ms),
                          regshift == 3 ? &ch_m7322_riu_ops : &ch_riu_state_ops, regs,
                          "ch-mstar-riu", CH_RIU_TEST_SIZE);
    if (regshift == 3) {
        ch_m7322_reset(regs);
        qemu_register_reset(ch_m7322_reset, regs);
    } else {
        qemu_register_reset(ch_mstar_reset, regs);
    }
    /* serial_mm_init uses an overlapping mapping at priority zero;
     * put the RIU backing at lower priority so the UART wins. */
    memory_region_add_subregion_overlap(get_system_memory(), CH_RIU_TEST_BASE,
                                        riu, -1);
    serial_mm_init(get_system_memory(), CH_UART_CANDIDATE, regshift, NULL,
                   115200, serial_hd(0), DEVICE_LITTLE_ENDIAN);
}

static void ch_mstar_start(MachineState *ms)
{
    ch_cpu_ram_init(ms);
    ch_mstar_devices(ms, 2);
}

static void ch_mstar_init(MachineClass *mc)
{
    ch_emulator32_machine_init(mc);
    mc->desc = "CHiQ candidate MStar UART fixture (unverified map)";
    mc->init = ch_mstar_start;
    mc->default_ram_id = "ch-emulator-mstar.ram";
}

DEFINE_MACHINE("ch-emulator-mstar", ch_mstar_init)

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
    if (t->reads <= 32 || !(t->reads & (t->reads - 1))) {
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
    qemu_log_mask(LOG_UNIMP, "ch-timer: write offset=0x%" HWADDR_PRIx
                  " size=%u value=0x%" PRIx64 "\n", offset, size, value);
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

static void ch_timer_init(MachineState *ms)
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

/* SDK XIU base; 64 KiB is an experimental aperture, not a silicon size. */
#define CH_XIU_BASE 0x1f600000ULL
#define CH_XIU_SIZE 0x10000ULL

static uint64_t ch_xiu_read(void *opaque, hwaddr offset, unsigned size)
{
    uint8_t *regs = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        value |= (uint64_t)regs[offset + i] << (8 * i);
    }
    if (ch_sample_read(ch_xiu_samples, offset, size, value)) {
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
    if (ch_sample_read(ch_xiu_writes, offset, size, value)) {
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

static void ch_xiu_init(MachineState *ms)
{
    MemoryRegion *xiu = g_new0(MemoryRegion, 1);
    uint8_t *regs = g_malloc0(CH_XIU_SIZE);

    memory_region_init_io(xiu, OBJECT(ms), &ch_xiu_ops, regs,
                          "ch-m7322-xiu", CH_XIU_SIZE);
    memory_region_add_subregion(get_system_memory(), CH_XIU_BASE, xiu);
    qemu_register_reset(ch_xiu_reset, regs);
}

/* SDK MIU0 bus base; size is a bring-up choice, not measured silicon. */
static void ch_m7322_start(MachineState *ms)
{
    ARMCPU *cpu = ch_cpu_ram_at(ms, 0x20000000ULL);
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
    ch_mstar_devices(ms, 3);
    ch_xiu_init(ms);
    ch_timer_init(ms);
}

static void ch_m7322_init(MachineClass *mc)
{
    ch_mstar_init(mc);
    mc->desc = "CHiQ M7322 MBoot bring-up (partial hardware)";
    mc->init = ch_m7322_start;
    mc->default_ram_size = 128ULL * 1024 * 1024;
    mc->default_ram_id = "ch-emulator-m7322.ram";
}

DEFINE_MACHINE("ch-emulator-m7322", ch_m7322_init)
