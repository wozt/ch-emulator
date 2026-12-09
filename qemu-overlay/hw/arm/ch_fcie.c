#include "ch_emulator.h"

static enum ChEmmcState ch_emmc_state;
static uint16_t ch_emmc_rca;
static uint8_t ch_ext_csd[512];
uint64_t ch_miu0_size;
static int ch_emmc_fd = -1;
static int ch_emmc_boot_fd[2] = { -1, -1 };
static uint64_t ch_emmc_sectors[3];
static uint32_t ch_emmc_block_count;
static bool ch_emmc_reliable_write;

void ch_emmc_open(void)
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
    ch_emmc_sectors[0] = st.st_size / 512;

    /* Optional boot partitions (boot0/boot1) selected via EXT_CSD[179]. */
    for (unsigned p = 0; p < 2; p++) {
        const char *bpath = getenv(p ? "CH_EMMC_BOOT1" : "CH_EMMC_BOOT0");
        struct stat bst;
        if (!bpath || !*bpath) {
            continue;
        }
        int bfd = open(bpath, O_RDONLY | O_NONBLOCK);
        if (bfd < 0 || fstat(bfd, &bst) < 0 || !S_ISREG(bst.st_mode) ||
            bst.st_size < 512 || bst.st_size % 512 ||
            (uint64_t)bst.st_size / 512 > UINT32_MAX) {
            error_report("ch-emulator: invalid read-only eMMC boot image");
            exit(EXIT_FAILURE);
        }
        ch_emmc_boot_fd[p] = bfd;
        ch_emmc_sectors[p + 1] = bst.st_size / 512;
    }
}


static void ch_ext_reset(void)
{
    memset(ch_ext_csd, 0, sizeof(ch_ext_csd));
    ch_ext_csd[192] = 7; /* EXT_CSD revision 7 (MMC 5.0) */
    ch_ext_csd[196] = 3; /* 26/52 MHz */
    uint32_t sectors = ch_emmc_sectors[0] ? ch_emmc_sectors[0] : 0x800000;
    unsigned i;
    for (i = 0; i < 4; i++) {
        ch_ext_csd[212 + i] = sectors >> (8 * i);
    }
    ch_emmc_block_count = 0;
    ch_emmc_reliable_write = false;
}

uint16_t ch_fcie_reg(const uint8_t *regs, unsigned off)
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
    /* EXT_CSD[179] bits 0-2 select the accessed partition:
     * 0=user, 1=boot0, 2=boot1, 3=RPMB (unsupported). */
    unsigned part = ch_ext_csd[179] & 7;
    int fd = part == 0 ? ch_emmc_fd :
             part <= 2 ? ch_emmc_boot_fd[part - 1] : -1;
    uint64_t sectors = part <= 2 ? ch_emmc_sectors[part] : 0;
    qemu_log_mask(LOG_UNIMP, "ch-fcie: read CMD%u LBA=%u blocks=%u DMA=0x%08" PRIx64 " len=%u part=%u\n",
                  cmd, lba, blocks, addr, len, part);
    /* Vendor firmware sets Reliable Write even before CMD18. It has
     * no effect on a read-only transfer; retain all DMA bounds checks. */
    if (fd < 0 || !blocks || (cmd == 17 && blocks != 1) ||
        (cmd == 18 && ch_emmc_block_count && blocks != ch_emmc_block_count) ||
        ch_fcie_reg(regs, 0x222624) != 512 || len != blocks * 512u ||
        (regs[0x222608] & 0x0c) || addr > ch_miu0_size ||
        len > ch_miu0_size - addr || lba >= sectors ||
        blocks > sectors - lba) {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: DMA validation failed fd=%d expected_blocks=%u block_size=%u miu_sel=0x%x ram=%" PRIu64 " sectors=%" PRIu64 " part=%u\n",
                      fd, (unsigned)ch_emmc_block_count,
                      (unsigned)ch_fcie_reg(regs, 0x222624),
                      (unsigned)(regs[0x222608] & 0x0c),
                      (uint64_t)ch_miu0_size, sectors, part);
        return false;
    }
    data = g_malloc(len);
    if (pread(fd, data, len, (off_t)((uint64_t)lba * 512)) != len) {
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
void ch_fcie_reset_value(uint8_t *regs)
{
    regs[CH_FCIE_RST] = (regs[CH_FCIE_RST] & ~CH_FCIE_STATUS) |
        ((regs[CH_FCIE_RST] & 1) ? 0 : CH_FCIE_STATUS);
}

/* Limited command model and bounded EXT_CSD DMA. */
void ch_fcie_command(uint8_t *regs)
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
                       (index == 179 && next <= 0x1f) ||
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

int ch_emmc_boot_fd_get(unsigned partition)
{
    return partition < 2 ? ch_emmc_boot_fd[partition] : -1;
}

/* Machine-level reset of the FCIE/eMMC state (called from ch_m7322_reset). */
void ch_fcie_reset_state(void)
{
    ch_emmc_state = CH_IDLE;
    ch_emmc_rca = 0;
    ch_ext_reset();
}
