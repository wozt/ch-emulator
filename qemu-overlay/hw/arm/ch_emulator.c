#include "ch_emulator.h"

/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CHiQ U43H7L experimental board: synthetic bring-up map, not MSD6886 silicon. */

#define CH_RAM_BASE  0x40000000ULL
#define CH_UART_BASE 0x10000000ULL
#define CH_MAX_RAM   (1024ULL * 1024 * 1024)

static bool ch_ram_mapped;

bool ch_trace_regs(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        enabled = g_getenv("CH_TRACE_REGS") != NULL;
    }
    return enabled;
}

ARMCPU *ch_cpu_ram_at(MachineState *ms, hwaddr base, int64_t mpidr)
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

    if (!ch_ram_mapped) {
        memory_region_add_subregion(sysmem, base, ms->ram);
        ch_ram_mapped = true;
    }
    cpu = object_new(ms->cpu_type);
    /* The M7322 architected timers tick at 12 MHz on real hardware. QEMU
     * defaults to 62.5 MHz (backcompat) or 1 GHz, which made guest time
     * run 5.2x faster than wall clock (measured 5.208 ~= 62.5/12) since
     * the vendor kernel timekeeps against the hardware frequency. */
    object_property_set_int(cpu, "cntfrq", 12000000, &error_fatal);
    if (mpidr >= 0) {
        object_property_set_int(cpu, "mp-affinity", mpidr, &error_fatal);
    }
    object_property_set_link(cpu, "memory", OBJECT(sysmem), &error_fatal);
    qdev_realize(DEVICE(cpu), NULL, &error_fatal);
    object_unref(cpu);
    return ARM_CPU(cpu);
}

void ch_cpu_ram_init(MachineState *ms)
{
    ch_cpu_ram_at(ms, CH_RAM_BASE, -1);
}

void ch_emulator_init(MachineState *ms)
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

void ch_emulator32_machine_init(MachineClass *mc)
{
    ch_emulator_machine_init(mc);
    mc->desc = "CHiQ experimental AArch32 skeleton (synthetic map)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->default_ram_id = "ch-emulator32.ram";
}

DEFINE_MACHINE("ch-emulator32", ch_emulator32_machine_init)

static uint64_t ch_riu_read(void *opaque, hwaddr offset, unsigned size)
{
    if (ch_trace_regs()) {
        qemu_log_mask(LOG_UNIMP, "ch-riu: read offset=0x%" HWADDR_PRIx
                      " size=%u\n", offset, size);
    }
    return 0;
}

static void ch_riu_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    if (ch_trace_regs()) {
        qemu_log_mask(LOG_UNIMP, "ch-riu: write offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", offset, size, value);
    }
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


static ChReadSample ch_riu_samples[256];
static ChReadSample ch_riu_writes[256];

/* Conservatively redact the entire candidate crypto material window. */
static bool ch_crypto_sensitive(hwaddr offset, unsigned size)
{
    return offset < 0x2479d8 && offset + size > 0x247980;
}

/* Stateful experimental aperture; no silicon reset values are assumed. */
/* Video-input register access logger (CH_VI_LOG). monaco banks are visible
 * in the aperture both direct-encoded (byte = riubase) and spread-encoded
 * (byte = riubase * 2); normalize to the canonical riubase byte and log
 * accesses to the banks that form the HDMI/CVBS input path. Writes are
 * always logged; reads are logged on first access and on value change,
 * which captures detection state transitions without flooding on polls. */
typedef struct {
    uint32_t base;
    uint32_t end;
    const char *name;
} ChViBank;

static const ChViBank ch_vi_banks[] = {
    { 0x101400, 0x101500, "MVOP" },
    { 0x101a00, 0x101b00, "HDMI2" },
    { 0x102500, 0x102600, "ADC_ATOP" },
    { 0x102600, 0x102700, "ADC_DTOP" },
    { 0x102700, 0x102800, "HDMI" },
    { 0x102b00, 0x102d00, "MIIC" },
    { 0x102e00, 0x103300, "SC" },
    { 0x103500, 0x103600, "AFEC" },
    { 0x103600, 0x103700, "COMB" },
    { 0x103700, 0x103800, "VBI" },
    { 0x103980, 0x103a00, "PATGEN" },
    { 0x103b00, 0x104000, "VE" },
    { 0x103d00, 0x103e00, "ADC_ATOPB" },
    { 0x130000, 0x130400, "SCMEAS" },
    { 0x110900, 0x110b00, "DVI0" },
    { 0x170600, 0x170c00, "HDMISTAT0" },
    { 0x170c00, 0x171200, "HDMISTAT1" },
    { 0x171200, 0x171800, "HDMISTAT2" },
    { 0x171800, 0x171e00, "HDMISTAT3" },
    { 0x171e00, 0x173c00, "HDMIMEAS" },
    { 0x110c00, 0x110d00, "ANA_MISC" },
    { 0x111200, 0x111300, "ADC_DTOPB" },
    { 0x111700, 0x111800, "HDCPKEY" },
    { 0x113200, 0x113400, "DVI1" },
    { 0x113400, 0x113600, "DVI2" },
    { 0x113600, 0x113700, "DVIPS" },
    { 0x113700, 0x113800, "DVI3" },
    { 0x120e00, 0x120f00, "GOPD" },
};

static int ch_vi_log_active(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        enabled = g_getenv("CH_VI_LOG") != NULL;
    }
    return enabled;
}

/* Map an aperture byte offset to its canonical riubase byte, or 0 when the
 * offset does not encode a video-input bank register. */
static uint32_t ch_vi_canonical(hwaddr offset, const char **name)
{
    hwaddr cand[2] = { offset, offset / 2 };
    unsigned c;

    if (offset >= 0x200000) {
        cand[0] = offset / 2;   /* spread encoding is the common case up there */
        cand[1] = offset;
    }
    for (c = 0; c < 2; c++) {
        uint32_t byte = (uint32_t)cand[c];
        size_t i;

        for (i = 0; i < ARRAY_SIZE(ch_vi_banks); i++) {
            if (byte >= ch_vi_banks[i].base && byte < ch_vi_banks[i].end) {
                *name = ch_vi_banks[i].name;
                return byte;
            }
        }
    }
    return 0;
}

static uint64_t *ch_vi_last_read;   /* indexed by aperture byte / 2 */
static uint8_t *ch_vi_read_seen;

static void ch_vi_log_access(hwaddr offset, uint64_t value, unsigned size,
                             bool is_write)
{
    const char *name = NULL;
    uint32_t byte;
    uint32_t idx;

    if (!ch_vi_log_active()) {
        return;
    }
    byte = ch_vi_canonical(offset, &name);
    if (!byte) {
        return;
    }
    idx = (uint32_t)offset / 2;
    if (!is_write) {
        if (!ch_vi_last_read) {
            ch_vi_last_read = g_malloc0_n(CH_RIU_TEST_SIZE / 2,
                                          sizeof(uint64_t));
            ch_vi_read_seen = g_malloc0(CH_RIU_TEST_SIZE / 2);
        }
        if (ch_vi_read_seen[idx] &&
            ch_vi_last_read[idx] == value) {
            return;
        }
        ch_vi_read_seen[idx] = 1;
        ch_vi_last_read[idx] = value;
    }
    qemu_log_mask(LOG_UNIMP,
                  "ch-vi: %s %s+0x%03x off=0x%" HWADDR_PRIx
                  " size=%u value=0x%" PRIx64 "\n",
                  is_write ? "write" : "read ", name,
                  (unsigned)(byte & 0xff), offset, size, value);
}

uint64_t ch_riu_state_read(void *opaque, hwaddr offset, unsigned size)
{
    uint8_t *regs = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        value |= (uint64_t)regs[offset + i] << (8 * i);
    }
    ch_vi_log_access(offset, value, size, false);
    if (ch_crypto_sensitive(offset, size)) {
        return value;
    }
    if (ch_trace_regs() && ch_sample_read(ch_riu_samples, offset, size, value)) {
        qemu_log_mask(LOG_UNIMP, "ch-riu-state: read offset=0x%" HWADDR_PRIx
                      " size=%u value=0x%" PRIx64 "\n", offset, size, value);
    }
    return value;
}

void ch_riu_state_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    uint8_t *regs = opaque;
    unsigned i;

    for (i = 0; i < size; i++) {
        regs[offset + i] = value >> (8 * i);
    }
    ch_vi_log_access(offset, value, size, true);
    if (ch_crypto_sensitive(offset, size)) {
        return;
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
void ch_mstar_reset(void *opaque)
{
    memset(opaque, 0, CH_RIU_TEST_SIZE);
    memset(ch_riu_samples, 0, sizeof(ch_riu_samples));
    memset(ch_riu_writes, 0, sizeof(ch_riu_writes));
}
void ch_mstar_devices(MachineState *ms, int regshift, qemu_irq uart_irq)
{
    MemoryRegion *riu = g_new0(MemoryRegion, 1);
    uint8_t *regs = g_malloc0(CH_RIU_TEST_SIZE);

    memory_region_init_io(riu, OBJECT(ms),
                          regshift == 3 ? &ch_m7322_riu_ops : &ch_riu_state_ops, regs,
                          "ch-mstar-riu", CH_RIU_TEST_SIZE);
    if (regshift == 3) {
        ch_riu_regs = regs;
        ch_m7322_reset(regs);
        qemu_register_reset(ch_m7322_reset, regs);
    } else {
        qemu_register_reset(ch_mstar_reset, regs);
    }
    /* serial_mm_init uses an overlapping mapping at priority zero;
     * put the RIU backing at lower priority so the UART wins. */
    memory_region_add_subregion_overlap(get_system_memory(), CH_RIU_TEST_BASE,
                                        riu, -1);
    /* Real M7322 wiring: console UART is GIC irq 32 on the stock kernel
     * (/proc/interrupts on the TV: "32: ... GIC-0 32 Edge serial"), which
     * is pin 0 of the emulated SPI block. Without the irq the 8250 driver
     * never reads the rx fifo and the boot shell ignores all input. */
    serial_mm_init(get_system_memory(), CH_UART_CANDIDATE, regshift, uart_irq,
                   115200, serial_hd(0), DEVICE_LITTLE_ENDIAN);
}

static void ch_mstar_start(MachineState *ms)
{
    ch_cpu_ram_init(ms);
    ch_mstar_devices(ms, 2, NULL);
}

void ch_mstar_init(MachineClass *mc)
{
    ch_emulator32_machine_init(mc);
    mc->desc = "CHiQ candidate MStar UART fixture (unverified map)";
    mc->init = ch_mstar_start;
    mc->default_ram_id = "ch-emulator-mstar.ram";
}

DEFINE_MACHINE("ch-emulator-mstar", ch_mstar_init)
