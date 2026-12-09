/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CHiQ U43H7L experimental board: synthetic bring-up map, not MSD6886 silicon. */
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

/* Conservatively redact the entire candidate crypto material window. */
static bool ch_crypto_sensitive(hwaddr offset, unsigned size)
{
    return offset < 0x2479d8 && offset + size > 0x247980;
}

/* Stateful experimental aperture; no silicon reset values are assumed. */
static uint64_t ch_riu_state_read(void *opaque, hwaddr offset, unsigned size)
{
    uint8_t *regs = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        value |= (uint64_t)regs[offset + i] << (8 * i);
    }
    if (ch_crypto_sensitive(offset, size)) {
        return value;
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

/* Candidate UART placement and stride, not verified on MSD6886. */
#define CH_UART_CANDIDATE 0x1f201300ULL

/* M7322 MIU pipe handshake: immediate completion in the coherent model. */
#define CH_MIU_FIRE 0x203114
#define CH_MIU_DONE 0x203140
#define CH_FCIE_EVENT 0x222600
#define CH_FCIE_INT_EN 0x222604
#define CH_FCIE_CTRL 0x222630
#define CH_FCIE_SD_STATUS 0x222634
#define CH_FCIE_FIFO 0x222680
enum ChEmmcState { CH_IDLE, CH_READY, CH_IDENT, CH_STBY, CH_TRAN };
static enum ChEmmcState ch_emmc_state;
static uint16_t ch_emmc_rca;
static uint8_t ch_ext_csd[512];
static uint64_t ch_miu0_size;
static int ch_emmc_fd = -1;
static uint64_t ch_emmc_sectors;
static uint32_t ch_emmc_block_count;
static bool ch_emmc_reliable_write;

static void ch_emmc_open(void)
{
    const char *path = getenv("CH_EMMC_IMAGE");
    struct stat st;
    if (!path || !*path) {
        return;
    }
    ch_emmc_fd = open(path, O_RDONLY | O_NONBLOCK);
    if (ch_emmc_fd < 0 || fstat(ch_emmc_fd, &st) < 0 ||
        !S_ISREG(st.st_mode) || st.st_size < 512 || st.st_size % 512 ||
        (uint64_t)st.st_size / 512 > UINT32_MAX) {
        error_report("ch-emulator: invalid read-only eMMC image");
        exit(EXIT_FAILURE);
    }
    ch_emmc_sectors = st.st_size / 512;
}


static void ch_ext_reset(void)
{
    memset(ch_ext_csd, 0, sizeof(ch_ext_csd));
    ch_ext_csd[192] = 7; /* EXT_CSD revision 7 (MMC 5.0) */
    ch_ext_csd[196] = 3; /* 26/52 MHz */
    uint32_t sectors = ch_emmc_sectors ? ch_emmc_sectors : 0x800000;
    unsigned i;
    for (i = 0; i < 4; i++) {
        ch_ext_csd[212 + i] = sectors >> (8 * i);
    }
    ch_emmc_block_count = 0;
    ch_emmc_reliable_write = false;
}

static uint16_t ch_fcie_reg(const uint8_t *regs, unsigned off)
{
    return regs[off] | ((uint16_t)regs[off + 1] << 8);
}

static bool ch_fcie_ext_dma(uint8_t *regs)
{
    uint64_t addr = ch_fcie_reg(regs, 0x22260c) |
                    ((uint64_t)ch_fcie_reg(regs, 0x222610) << 16);
    uint32_t len = ch_fcie_reg(regs, 0x222614) |
                   ((uint32_t)ch_fcie_reg(regs, 0x222618) << 16);
    if ((ch_fcie_reg(regs, 0x222620) & 0x1fff) != 1 ||
        ch_fcie_reg(regs, 0x222624) != 512 || len != 512 ||
        (regs[0x222608] & 0x0c)) {
        return false;
    }
    /* MIU0 bus offsets only; never allow DMA into MMIO. */
    if (addr > ch_miu0_size || len > ch_miu0_size - addr) {
        return false;
    }
    if (address_space_write(&address_space_memory, 0x20000000ULL + addr,
                            MEMTXATTRS_UNSPECIFIED, ch_ext_csd, len) != MEMTX_OK) {
        return false;
    }
    qemu_log_mask(LOG_UNIMP, "ch-fcie: EXT_CSD DMA addr=0x%08" PRIx64 " len=%u\n",
                  addr, len);
    return true;
}

/* Read-only, synchronous MIU0 transfer. No ADMA or write support. */
static bool ch_fcie_read_dma(uint8_t *regs, uint8_t cmd, uint32_t lba)
{
    uint64_t addr = ch_fcie_reg(regs, 0x22260c) |
                    ((uint64_t)ch_fcie_reg(regs, 0x222610) << 16);
    uint32_t len = ch_fcie_reg(regs, 0x222614) |
                   ((uint32_t)ch_fcie_reg(regs, 0x222618) << 16);
    unsigned blocks = ch_fcie_reg(regs, 0x222620) & 0x1fff;
    g_autofree uint8_t *data = NULL;
    qemu_log_mask(LOG_UNIMP, "ch-fcie: read CMD%u LBA=%u blocks=%u DMA=0x%08" PRIx64 " len=%u\n",
                  cmd, lba, blocks, addr, len);
    /* Vendor firmware sets Reliable Write even before CMD18. It has
     * no effect on a read-only transfer; retain all DMA bounds checks. */
    if (ch_emmc_fd < 0 || !blocks || (cmd == 17 && blocks != 1) ||
        (cmd == 18 && ch_emmc_block_count && blocks != ch_emmc_block_count) ||
        ch_fcie_reg(regs, 0x222624) != 512 || len != blocks * 512u ||
        (regs[0x222608] & 0x0c) || addr > ch_miu0_size ||
        len > ch_miu0_size - addr || lba >= ch_emmc_sectors ||
        blocks > ch_emmc_sectors - lba || (ch_ext_csd[179] & 7)) {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: DMA validation failed fd=%d expected_blocks=%u block_size=%u miu_sel=0x%x ram=%" PRIu64 " sectors=%" PRIu64 " partition=%u\n",
                      ch_emmc_fd, (unsigned)ch_emmc_block_count,
                      (unsigned)ch_fcie_reg(regs, 0x222624),
                      (unsigned)(regs[0x222608] & 0x0c),
                      (uint64_t)ch_miu0_size, (uint64_t)ch_emmc_sectors,
                      (unsigned)(ch_ext_csd[179] & 7));
        return false;
    }
    data = g_malloc(len);
    if (pread(ch_emmc_fd, data, len, (off_t)((uint64_t)lba * 512)) != len) {
        return false;
    }
    return address_space_write(&address_space_memory, 0x20000000ULL + addr,
                               MEMTXATTRS_UNSPECIFIED, data, len) == MEMTX_OK;
}

static void ch_fcie_response(uint8_t *regs, const uint8_t *bytes, unsigned n)
{
    unsigned i;
    for (i = 0; i < 18; i++) {
        regs[CH_FCIE_FIFO + (i / 2) * 4 + i % 2] = i < n ? bytes[i] : 0;
    }
}

static void ch_fcie_r1(uint8_t *regs, uint8_t cmd)
{
    uint32_t status = ((uint32_t)ch_emmc_state << 9) | 0x100;
    uint8_t rsp[] = { cmd, status >> 24, status >> 16, status >> 8, status, 0xff };
    ch_fcie_response(regs, rsp, sizeof(rsp));
}
#define CH_FCIE_RST 0x2226fc
#define CH_FCIE_STATUS 0x1e
#define CH_AESDMA_CTRL2 0x24797c /* SHA_FROM_IN 0x0100, OUT 0x0200, XIU_CA9 0x1000 */

static void ch_fcie_reset_value(uint8_t *regs)
{
    regs[CH_FCIE_RST] = (regs[CH_FCIE_RST] & ~CH_FCIE_STATUS) |
        ((regs[CH_FCIE_RST] & 1) ? 0 : CH_FCIE_STATUS);
}

/* Limited command model and bounded EXT_CSD DMA. */
static void ch_fcie_command(uint8_t *regs)
{
    uint8_t cmd = regs[CH_FCIE_FIFO] & 0x3f;
    uint32_t arg = ((uint32_t)regs[CH_FCIE_FIFO + 1] << 24) |
                   ((uint32_t)regs[CH_FCIE_FIFO + 4] << 16) |
                   ((uint32_t)regs[CH_FCIE_FIFO + 5] << 8) |
                   regs[CH_FCIE_FIFO + 8];
    uint16_t ctrl = ch_fcie_reg(regs, CH_FCIE_CTRL);
    regs[CH_FCIE_CTRL] &= ~0x40;
    qemu_log_mask(LOG_UNIMP, "ch-fcie: job CMD%u ctrl=0x%04x mode=0x%04x state=%u\n",
                  cmd, ctrl, ch_fcie_reg(regs, 0x22262c), ch_emmc_state);
    if (!(ctrl & 4) || ((ctrl & 8) && cmd != 8 && cmd != 17 && cmd != 18)) {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: unsupported data job\n");
        regs[CH_FCIE_SD_STATUS] |= 0x20;
        regs[CH_FCIE_EVENT] |= 4;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "ch-fcie: CMD%u arg=0x%08" PRIx32 "\n", cmd, arg);
    if ((regs[CH_FCIE_FIFO] & 0xc0) != 0x40) {
        regs[CH_FCIE_SD_STATUS] |= 8;
        regs[CH_FCIE_EVENT] |= 4;
        return;
    }
    if (cmd == 0 && !(ctrl & 2)) {
        ch_emmc_state = CH_IDLE;
        ch_emmc_rca = 0;
        ch_emmc_block_count = 0;
        ch_emmc_reliable_write = false;
    } else if (cmd == 1 && (ctrl & 2) && ch_emmc_state <= CH_READY) {
        uint32_t ocr = arg & 0x40ff8080u;
        if (ocr & 0x00ff8080u) {
            ch_emmc_state = CH_READY;
            ocr |= 0x80000000u;
        }
        regs[CH_FCIE_FIFO] = 0x3f;
        regs[CH_FCIE_FIFO + 1] = ocr >> 24;
        regs[CH_FCIE_FIFO + 4] = ocr >> 16;
        regs[CH_FCIE_FIFO + 5] = ocr >> 8;
        regs[CH_FCIE_FIFO + 8] = ocr;
        regs[CH_FCIE_FIFO + 9] = 0xff;
    } else if (cmd == 2 && (ctrl & 3) == 3 && ch_emmc_state == CH_READY) {
        /* Synthetic MMC CID: manufacturer, OEM, product, revision, serial. */
        static const uint8_t cid[17] = {
            0x3f, 0x01, 0x00, 0x01, 'C', 'H', 'E', 'M', 'U', '0',
            0x10, 0, 0, 0, 1, 0x91, 0xff
        };
        ch_emmc_state = CH_IDENT;
        ch_fcie_response(regs, cid, sizeof(cid));
    } else if (cmd == 3 && (ctrl & 2) && ch_emmc_state == CH_IDENT &&
               (arg >> 16)) {
        ch_emmc_rca = arg >> 16;
        ch_emmc_state = CH_STBY;
        ch_fcie_r1(regs, cmd);
    } else if (cmd == 9 && (ctrl & 3) == 3 && ch_emmc_state == CH_STBY &&
               (arg >> 16) == ch_emmc_rca) {
        /* MMC CSD v1.2, spec v4, 512-byte blocks; capacity via EXT_CSD later. */
        static const uint8_t csd[17] = {
            0x3f, 0xd0, 0x0e, 0x00, 0x32, 0x5b, 0x59, 0x03,
            0xff, 0xff, 0xff, 0x80, 0x0a, 0x40, 0, 0, 0xff
        };
        ch_fcie_response(regs, csd, sizeof(csd));
    } else if (cmd == 7 && ch_emmc_state >= CH_STBY &&
               ((arg >> 16) == ch_emmc_rca || arg == 0)) {
        ch_emmc_state = arg ? CH_TRAN : CH_STBY;
        if (ctrl & 2) {
            ch_fcie_r1(regs, cmd);
        }
    } else if (cmd == 13 && (ctrl & 2) && ch_emmc_state >= CH_STBY &&
               (arg >> 16) == ch_emmc_rca) {
        ch_fcie_r1(regs, cmd);
    } else if (cmd == 6 && (ctrl & 2) && ch_emmc_state == CH_TRAN) {
        unsigned access = arg >> 24;
        unsigned index = (arg >> 16) & 0xff;
        uint8_t value = arg >> 8;
        uint8_t old = ch_ext_csd[index];
        uint8_t next = access == 1 ? old | value :
                       access == 2 ? old & ~value : value;
        /* Synthetic card: allow only modeled configuration values.
         * Partition access remains user-area only until backing exists. */
        bool allowed = (index == 162 && next <= 2 &&
                        (old == 0 || old == next)) ||
                       (index == 175 && next <= 1) ||
                       (index == 179 && !(next & 0x87) &&
                        ((next >> 3) & 7) <= 2) ||
                       (index == 183 && next <= 2) ||
                       (index == 185 && next <= 1) ||
                       (index == 187 && next <= 15);
        if (access >= 1 && access <= 3 && !(arg & 0xff) &&
            allowed) {
            ch_ext_csd[index] = next;
            ch_fcie_r1(regs, cmd);
            /* Synchronous R1b: card is already ready when command ends. */
            regs[CH_FCIE_SD_STATUS] &= ~0x40;
            regs[CH_FCIE_EVENT] |= 0x10;
            qemu_log_mask(LOG_UNIMP,
                          "ch-fcie: EXT_CSD[%u] 0x%02x -> 0x%02x\n",
                          index, old, next);
        } else {
            /* R1 SWITCH_ERROR, not a fabricated transport timeout. */
            ch_fcie_r1(regs, cmd);
            regs[CH_FCIE_FIFO + 8] |= 0x80;
            regs[CH_FCIE_SD_STATUS] &= ~0x40;
            regs[CH_FCIE_EVENT] |= 0x10;
            qemu_log_mask(LOG_UNIMP,
                          "ch-fcie: rejected EXT_CSD[%u] access=%u value=0x%02x old=0x%02x next=0x%02x\n",
                          index, access, value, old, next);
        }
    } else if (cmd == 8 && (ctrl & 0x1e) == 0x0e &&
               ch_emmc_state == CH_TRAN && arg == 0) {
        ch_fcie_r1(regs, cmd);
        if (!(ctrl & 0x20) && !(regs[0x22262c] & 0x10) &&
            ch_fcie_ext_dma(regs)) {
            regs[CH_FCIE_EVENT] |= 1;
        } else {
            qemu_log_mask(LOG_UNIMP, "ch-fcie: unsupported EXT_CSD DMA setup\n");
            regs[CH_FCIE_SD_STATUS] |= 0x20;
            regs[CH_FCIE_EVENT] |= 4;
        }
    } else if ((cmd == 17 || cmd == 18) && (ctrl & 0x1e) == 0x0e &&
               ch_emmc_state == CH_TRAN) {
        ch_fcie_r1(regs, cmd);
        if (!(ctrl & 0x20) && !(regs[0x22262c] & 0x10) &&
            ch_fcie_read_dma(regs, cmd, arg)) {
            regs[CH_FCIE_EVENT] |= 1;
        } else {
            qemu_log_mask(LOG_UNIMP, "ch-fcie: sector read rejected\n");
            regs[CH_FCIE_SD_STATUS] |= 0x20;
            regs[CH_FCIE_EVENT] |= 4;
        }
        ch_emmc_block_count = 0;
        ch_emmc_reliable_write = false;
    } else if (cmd == 23 && (ctrl & 2) && ch_emmc_state == CH_TRAN &&
               (arg & 0xffffu) && !(arg & 0x7fff0000u)) {
        ch_emmc_block_count = arg & 0xffffu;
        ch_emmc_reliable_write = !!(arg & 0x80000000u);
        qemu_log_mask(LOG_UNIMP, "ch-fcie: CMD23 blocks=%u reliable=%u\n",
                      ch_emmc_block_count, ch_emmc_reliable_write);
        ch_fcie_r1(regs, cmd);
    } else if (cmd == 12 && (ctrl & 2) && ch_emmc_state == CH_TRAN) {
        ch_emmc_block_count = 0;
        ch_emmc_reliable_write = false;
        ch_fcie_r1(regs, cmd);
        regs[CH_FCIE_EVENT] |= 0x10;
    } else if (cmd == 16 && (ctrl & 2) && ch_emmc_state == CH_TRAN && arg == 512) {
        ch_fcie_r1(regs, cmd);
    } else {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: unsupported CMD%u\n", cmd);
        regs[CH_FCIE_SD_STATUS] |= 8;
        regs[CH_FCIE_EVENT] |= 4;
    }
    regs[CH_FCIE_EVENT] |= 2;
    qemu_log_mask(LOG_UNIMP, "ch-fcie: complete CMD%u events=0x%04x status=0x%04x width=%u timing=%u\n",
                  cmd, ch_fcie_reg(regs, CH_FCIE_EVENT),
                  ch_fcie_reg(regs, CH_FCIE_SD_STATUS),
                  ch_ext_csd[183], ch_ext_csd[185]);
}

static void ch_sha_dma_start(uint8_t *regs);

/* Observed register layout, not yet a functional crypto engine. */
static uint32_t ch_aes_pair(const uint8_t *regs, hwaddr offset)
{
    return (uint32_t)ch_fcie_reg(regs, offset) |
           ((uint32_t)ch_fcie_reg(regs, offset + 4) << 16);
}

static void ch_aes_observe(uint8_t *regs)
{
    uint32_t src = ch_aes_pair(regs, 0x247948);
    uint32_t len = ch_aes_pair(regs, 0x247950);
    uint32_t dst = ch_aes_pair(regs, 0x247958);
    uint32_t end = ch_aes_pair(regs, 0x247960);
    bool valid = len && !(len & 15) && src < ch_miu0_size &&
                 dst < ch_miu0_size && len <= ch_miu0_size - src &&
                 len <= ch_miu0_size - dst &&
                 (uint64_t)dst + len - 1 == end;

    qemu_log_mask(LOG_UNIMP,
                  "ch-aesdma: observed start ctrl=0x%04x mode=0x%04x "
                  "src=0x%08" PRIx32 " dst=0x%08" PRIx32
                  " len=%" PRIu32 " end=0x%08" PRIx32
                  " bounds=%s\n",
                  ch_fcie_reg(regs, 0x247940),
                  ch_fcie_reg(regs, 0x247944), src, dst, len, end,
                  valid ? "valid" : "invalid");

    /* Experimental software-key ECB only; 0x8300 and DONE are
     * compatibility hypotheses from related SigmaStar hardware. */
    regs[0x2479fc] &= ~1;
    if (regs[CH_AESDMA_CTRL2] & 0x0100) {
        ch_sha_dma_start(regs);
        return;
    }
    uint16_t mode = ch_fcie_reg(regs, 0x247944);
    if (!valid || len > 16 * 1024 * 1024 ||
        (mode != 0x0300 && mode != 0x8300) ||
        ch_fcie_reg(regs, 0x247940) != 0x0101 ||
        (ch_fcie_reg(regs, 0x247978) & ~0x0080) != 0 ||
        ch_fcie_reg(regs, 0x24797c) != 0 ||
        ch_fcie_reg(regs, 0x2479dc) != 0 ||
        ch_fcie_reg(regs, 0x2479e4) != 0 ||
        g_strcmp0(g_getenv("CH_AES_EXPERIMENTAL"), "1") != 0) {
        return;
    }
    uint8_t key[16];
    for (unsigned i = 0; i < 8; i++) {
        uint16_t word = ch_fcie_reg(regs, 0x24799c - i * 4);
        key[2 * i] = word >> 8;
        key[2 * i + 1] = word;
    }
    Error *err = NULL;
    QCryptoCipher *cipher = qcrypto_cipher_new(QCRYPTO_CIPHER_ALGO_AES_128,
                                               QCRYPTO_CIPHER_MODE_ECB,
                                               key, sizeof(key), &err);
    g_autofree uint8_t *input = g_malloc(len);
    g_autofree uint8_t *output = g_malloc(len);
    bool ok = cipher &&
        address_space_read(&address_space_memory, 0x20000000ULL + src,
                           MEMTXATTRS_UNSPECIFIED, input, len) == MEMTX_OK &&
        qcrypto_cipher_decrypt(cipher, input, output, len, &err) == 0 &&
        address_space_write(&address_space_memory, 0x20000000ULL + dst,
                            MEMTXATTRS_UNSPECIFIED, output, len) == MEMTX_OK;
    if (cipher) {
        qcrypto_cipher_free(cipher);
    }
    error_free(err);
    if (ok) {
        regs[0x2479fc] |= 1;
    }
    qemu_log_mask(LOG_UNIMP, "ch-aesdma: experimental ECB %s; done=%u\n",
                  ok ? "computed" : "failed", ok ? 1 : 0);
}

/* SHARNG shares the AESDMA register block (SDK halAESDMA.h). Byte offsets
 * below are RIU byte offsets; SDK register indices map as byte = idx*4.
 *   ctrl    0x247820  bit0 start(v2), bit1 busy, bit6 clr, bit7 rst,
 *                     bit9 sel_sha256, bit11 bypass_table
 *   addr    0x247828/0x24782C  v2 MIU address (bus - 0x20000000)
 *   length  0x247830/0x247834  message length u32
 *   status  0x24783C  bit0 ready, bit1 busy (hardware-owned)
 *   digest  0x247840  16 x u16 output
 * AESDMA ctrl2 0x24797C: SHA_FROM_IN 0x0100, SHA_FROM_OUT 0x0200,
 * XIU_SEL_CA9 0x1000. Digest byte order is a hypothesis pending MBoot. */
#define CH_SHA_CTRL      0x247820
#define CH_SHA_ADDR_LO   0x247828
#define CH_SHA_ADDR_HI   0x24782c
#define CH_SHA_LEN_LO    0x247830
#define CH_SHA_LEN_HI    0x247834
#define CH_SHA_STAT      0x24783c
#define CH_SHA_OUT       0x247840
#define CH_SHA_MAX_LEN   (256ULL * 1024 * 1024)

static bool ch_sha_ready, ch_sha_busy, ch_sha_stream, ch_aes_filein;
static uint32_t ch_sha_stream_len, ch_sha_stream_pos;
static uint8_t *ch_sha_stream_buf;
static uint8_t *ch_riu_regs;

static void ch_sha_status(uint8_t *regs)
{
    regs[CH_SHA_STAT] = (uint8_t)(ch_sha_ready | (ch_sha_busy << 1));
    regs[CH_SHA_STAT + 1] = 0;
}

static void ch_sha_reset_state(uint8_t *regs)
{
    ch_sha_ready = ch_sha_busy = ch_sha_stream = ch_aes_filein = false;
    ch_sha_stream_len = ch_sha_stream_pos = 0;
    g_free(ch_sha_stream_buf);
    ch_sha_stream_buf = NULL;
    if (regs) {
        ch_sha_status(regs);
    }
}

static void ch_sha_store(uint8_t *regs, const uint8_t *digest, unsigned len)
{
    memset(regs + CH_SHA_OUT, 0, 0x24);
    memcpy(regs + CH_SHA_OUT, digest, len);
    ch_sha_ready = true;
    ch_sha_busy = false;
    ch_sha_status(regs);
    regs[0x2479fc] |= 1; /* AESDMA status DMA_DONE for the v1 auth path */
}

static void ch_sha_compute(uint8_t *regs, uint64_t bus, uint32_t len,
                           bool sha256)
{
    g_autofree uint8_t *buf = g_malloc0(len);
    g_autofree uint8_t *result = NULL;
    size_t resultlen = 0;
    Error *err = NULL;
    size_t dlen = sha256 ? 32 : 20;

    if (bus < 0x20000000ULL || bus + len > 0x20000000ULL + ch_miu0_size ||
        address_space_read(&address_space_memory, bus,
                           MEMTXATTRS_UNSPECIFIED, buf, len) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-sha: input read failed bus=0x%" PRIx64 " len=%u\n",
                      bus, len);
    }
    if (qcrypto_hash_bytes(sha256 ? QCRYPTO_HASH_ALGO_SHA256
                                  : QCRYPTO_HASH_ALGO_SHA1,
                           (const char *)buf, len, &result, &resultlen,
                           &err) < 0 || resultlen != dlen) {
        error_report("ch-sha: %s", error_get_pretty(err));
        error_free(err);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "ch-sha: %s bus=0x%" PRIx64 " len=%u\n",
                  sha256 ? "SHA-256" : "SHA-1", bus, len);
    ch_sha_store(regs, result, dlen);
}

static uint32_t ch_sha_len_get(uint8_t *regs)
{
    return ch_fcie_reg(regs, CH_SHA_LEN_LO) |
           ((uint32_t)ch_fcie_reg(regs, CH_SHA_LEN_HI) << 16);
}

/* v2 path: SHA_Start toggles ctrl bit0; input is a MIU bus address. */
static void ch_sha_direct(uint8_t *regs)
{
    uint64_t bus = (uint64_t)ch_fcie_reg(regs, CH_SHA_ADDR_LO) |
                   ((uint64_t)ch_fcie_reg(regs, CH_SHA_ADDR_HI) << 16);
    uint32_t len = ch_sha_len_get(regs);
    bus += 0x20000000ULL;
    if (!len || len > CH_SHA_MAX_LEN) {
        qemu_log_mask(LOG_GUEST_ERROR, "ch-sha: rejected len=%u\n", len);
        return;
    }
    ch_sha_compute(regs, bus, len, ch_fcie_reg(regs, CH_SHA_CTRL) & 0x0200);
}

/* v1 path: AESDMA_Start with SHA_FROM_IN. sel==0 hashes the programmed
 * file-in MIU buffer; sel==1 streams plaintext through the XIU FIFO. */
static void ch_sha_dma_start(uint8_t *regs)
{
    uint32_t len = ch_sha_len_get(regs);
    uint64_t bus = (uint64_t)ch_fcie_reg(regs, 0x247948) |
                   ((uint64_t)ch_fcie_reg(regs, 0x24794c) << 16);
    bus += 0x20000000ULL;
    if (!len || len > CH_SHA_MAX_LEN) {
        qemu_log_mask(LOG_GUEST_ERROR, "ch-sha: DMA rejected len=%u\n", len);
        return;
    }
    if (ch_aes_filein) {
        ch_sha_compute(regs, bus, len, true);
        return;
    }
    /* Stream mode: firmware pushes 16-byte XIU entries; it only sends
     * floor(len/16) entries, so hash that many bytes (hypothesis). */
    ch_sha_stream_len = len & ~15u;
    ch_sha_stream_pos = 0;
    ch_sha_stream_buf = g_malloc0(ch_sha_stream_len ? ch_sha_stream_len : 16);
    ch_sha_busy = true;
    ch_sha_ready = false;
    ch_sha_stream = true;
    ch_sha_status(regs);
    qemu_log_mask(LOG_UNIMP, "ch-sha: stream len=%u\n", len);
}

static void ch_sha_stream_feed(uint8_t *xiu, hwaddr offset, unsigned size)
{
    if (!ch_sha_stream || !ch_riu_regs || offset >= 0x10) {
        return;
    }
    unsigned n = MIN(size, 0x10 - offset);
    if (ch_sha_stream_pos + n <= ch_sha_stream_len) {
        memcpy(ch_sha_stream_buf + ch_sha_stream_pos, xiu + offset, n);
    }
    ch_sha_stream_pos += n;
    if (ch_sha_stream_pos >= ch_sha_stream_len) {
        g_autofree uint8_t *result = NULL;
        size_t resultlen = 0;
        Error *err = NULL;
        ch_sha_stream = false;
        if (qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256,
                               (const char *)ch_sha_stream_buf,
                               ch_sha_stream_len, &result, &resultlen,
                               &err) == 0 && resultlen == 32) {
            qemu_log_mask(LOG_UNIMP, "ch-sha: stream SHA-256 len=%u\n",
                          ch_sha_stream_len);
            ch_sha_store(ch_riu_regs, result, resultlen);
        } else {
            error_free(err);
        }
        g_free(ch_sha_stream_buf);
        ch_sha_stream_buf = NULL;
    }
}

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
    ch_riu_state_write(opaque, offset, value, size);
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
    ch_emmc_state = CH_IDLE;
    ch_emmc_rca = 0;
    ch_ext_reset();
    ch_sha_reset_state(regs);
}

static void ch_mstar_devices(MachineState *ms, int regshift)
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
    if (ch_sha_stream && offset == 0x20) {
        /* SHA streaming: accept one 16-byte W-FIFO entry per poll. */
        value = (value & ~0x1ffULL) | 0x11;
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
    ch_sha_stream_feed(regs, offset, size);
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

/* SDK confirms SRAM base; capacity is an experimental configuration. */
static void ch_boot_window_init(MachineState *ms)
{
    const char *path = g_getenv("CH_BOOT_WINDOW_IMAGE");
    const char *size_arg = g_getenv("CH_SRAM_SIZE");
    uint64_t size = 64 * 1024;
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
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_ram_nomigrate(mr, OBJECT(ms), "ch-sram", size, &error_fatal);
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
}

/* SDK MIU0 bus base; size is a bring-up choice, not measured silicon. */
static void ch_m7322_start(MachineState *ms)
{
    ch_emmc_open();
    ch_boot_window_init(ms);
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
    mc->default_ram_size = 128ULL * 1024 * 1024;
    mc->default_ram_id = "ch-emulator-m7322.ram";
}

DEFINE_MACHINE("ch-emulator-m7322", ch_m7322_init)
