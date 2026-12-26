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

/* Synthetic card: manufacturer, OEM, product, revision, serial. The CID
 * also seeds the RPMB HMAC key derivation (host side GetHmacKey). */
static const uint8_t ch_emmc_cid[16] = {
    0x3f, 0x01, 0x00, 0x01, 'C', 'H', 'E', 'M', 'U', '0', 0x10, 0, 0, 0, 1, 0x91
};

/* RPMB partition (EXT_CSD[179] bits0-2 == 3). Each 512-byte wire block is
 * a byte-reversed eMMC_RPMB_DATA struct; the u8_auth_key field carries
 * HMAC-SHA256 over the reversed header+data region, keyed by the
 * host-derived key (CID||zeros: our EFUSE-key AES ops are no-ops, so
 * GetHmacKey leaves gu8_auto_key = CID + zero tail). */
#define CH_RPMB_FRAMES 128
static uint8_t ch_rpmb_data[CH_RPMB_FRAMES][256];
static uint32_t ch_rpmb_wcnt = 1;
static uint8_t ch_rpmb_req_rsp;
static uint16_t ch_rpmb_req_addr;
static bool ch_rpmb_pending;
static bool ch_write_pending;
static uint32_t ch_write_lba;

static bool ch_rpmb_active(void)
{
    return (ch_ext_csd[179] & 7) == 3;
}

static void ch_hmac_sha256(const uint8_t *key, unsigned klen,
                           const uint8_t *msg, unsigned mlen, uint8_t out[32])
{
    uint8_t k_pad[64];
    g_autofree uint8_t *inner = g_malloc(64 + mlen);
    g_autofree uint8_t *digest = NULL;
    g_autofree uint8_t *outer = g_malloc(64 + 32);
    size_t dlen = 0;
    Error *err = NULL;

    memset(k_pad, 0, sizeof(k_pad));
    memcpy(k_pad, key, klen > 64 ? 64 : klen);
    for (unsigned i = 0; i < 64; i++) {
        k_pad[i] ^= 0x36;
    }
    memcpy(inner, k_pad, 64);
    memcpy(inner + 64, msg, mlen);
    if (qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, (const char *)inner,
                           64 + mlen, &digest, &dlen, &err) < 0 || dlen != 32) {
        error_report("ch-rpmb: inner HMAC hash failed: %s",
                     error_get_pretty(err));
        error_free(err);
        memset(out, 0, 32);
        return;
    }
    error_free(err);
    memset(k_pad, 0, sizeof(k_pad));
    memcpy(k_pad, key, klen > 64 ? 64 : klen);
    for (unsigned i = 0; i < 64; i++) {
        k_pad[i] ^= 0x5c;
    }
    memcpy(outer, k_pad, 64);
    memcpy(outer + 64, digest, 32);
    g_free(digest);
    digest = NULL;
    dlen = 0;
    err = NULL;
    if (qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, (const char *)outer,
                           64 + 32, &digest, &dlen, &err) < 0 || dlen != 32) {
        error_report("ch-rpmb: outer HMAC hash failed: %s",
                     error_get_pretty(err));
        error_free(err);
        memset(out, 0, 32);
        return;
    }
    error_free(err);
    memcpy(out, digest, 32);
}

/* input_key = byte-reverse of gu8_auto_key. Once the guest ran
 * GetHmacKey, ch_rpmb_auto_key holds the real buffer; before that
 * (first RPMB response) predict it: eMMC_GetCID writes au8_CID[1..15]
 * = cid[1..15] into a zeroed 32-byte buffer and the EFUSEKEY0 AES op is
 * a no-op, so auto_key = cid[1..15] || zeros. */
static void ch_rpmb_input_key(uint8_t out[32])
{
    uint8_t ak[32];
    memset(ak, 0, sizeof(ak));
    if (ch_rpmb_auto_key_valid) {
        memcpy(ak, ch_rpmb_auto_key, 32);
    } else {
        for (unsigned i = 0; i < 15; i++) {
            ak[i] = ch_emmc_cid[i + 1];
        }
    }
    for (unsigned i = 0; i < 32; i++) {
        out[i] = ak[31 - i];
    }
}

static uint16_t ch_rpmb_ld16(const uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static void ch_rpmb_st16(uint8_t *p, uint16_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static void ch_rpmb_st32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

/* Preload RPMB frame 0 with an anti-rollback filesystem partition image.
 * The host reverses the extracted 256-byte payload, so store the reverse
 * of the desired partition image: fields sit at the tail of u8_data. */
static void ch_rpmb_init_frame0(void)
{
    uint8_t want[256];
    memset(want, 0, sizeof(want));
    ch_rpmb_st32(want + 96, 0);                 /* uboot_version */
    ch_rpmb_st32(want + 100, 0);                /* hash1_version */
    ch_rpmb_st32(want + 104, 0);                /* teekeybank_version */
    ch_rpmb_st32(want + 108, 0);                /* teeloader_version */
    ch_rpmb_st32(want + 112, 0);                /* reeloader_version */
    ch_rpmb_st32(want + 116, 0);                /* optee_version */
    ch_rpmb_st32(want + 120, 0);                /* armfw_version */
    ch_rpmb_st32(want + 124, 0x42525458);       /* FLAG_ANTIROLLBACK_INITIALIZED */
    for (unsigned i = 0; i < 256; i++) {
        ch_rpmb_data[0][i] = want[255 - i];
    }
}

static bool ch_rpmb_frame0_ready;

/* CMD25 data phase: the guest writes 512-byte request frames through the
 * MIU DMA buffer. Wire format = byte-reversed eMMC_RPMB_DATA struct. */
static void ch_rpmb_data_phase(uint8_t *regs)
{
    uint64_t addr = ch_fcie_reg(regs, 0x22260c) |
                    ((uint64_t)ch_fcie_reg(regs, 0x222610) << 16);
    uint32_t len = ch_fcie_reg(regs, 0x222614) |
                   ((uint32_t)ch_fcie_reg(regs, 0x222618) << 16);
    unsigned blocks = ch_fcie_reg(regs, 0x222620) & 0x1fff;
    g_autofree uint8_t *wire = NULL;
    bool wrote = false;

    if (ch_fcie_reg(regs, 0x222624) != 512 || !blocks || blocks > 2 ||
        len != blocks * 512u || addr > ch_miu0_size ||
        len > ch_miu0_size - addr) {
        qemu_log_mask(LOG_UNIMP, "ch-rpmb: bad write DMA addr=0x%" PRIx64
                      " len=%u blocks=%u\n", addr, len, blocks);
        regs[CH_FCIE_SD_STATUS] |= 0x20;
        return;
    }
    wire = g_malloc(len);
    if (address_space_read(&address_space_memory, 0x20000000ULL + addr,
                           MEMTXATTRS_UNSPECIFIED, wire, len) != MEMTX_OK) {
        regs[CH_FCIE_SD_STATUS] |= 0x20;
        return;
    }
    for (unsigned b = 0; b < blocks; b++) {
        uint8_t s[512];
        for (unsigned i = 0; i < 512; i++) {
            s[i] = wire[b * 512 + 511 - i];
        }
        uint16_t req = ch_rpmb_ld16(s);
        uint16_t faddr = ch_rpmb_ld16(s + 6);
        unsigned cnt = ch_rpmb_ld16(s + 4);
        ch_rpmb_req_rsp = req;
        ch_rpmb_req_addr = faddr;
        qemu_log_mask(LOG_UNIMP, "ch-rpmb: req=0x%02x addr=%u cnt=%u\n",
                      req, faddr, cnt);
        if (req == 0x03) { /* AUTH_DATA_W */
            for (unsigned k = 0; k < cnt && k < CH_RPMB_FRAMES; k++) {
                unsigned fa = (faddr + k) & (CH_RPMB_FRAMES - 1);
                memcpy(ch_rpmb_data[fa], s + 28, 256);
            }
            wrote = true;
        }
    }
    if (wrote) {
        ch_rpmb_wcnt++;
    }
}

/* Volatile copy-on-write overlay. The backing image remains read-only,
 * but sector writes must be visible to subsequent guest reads during the
 * same QEMU run or filesystem journal replay and write verification fail. */
static GHashTable *ch_emmc_cow;

static uint64_t ch_cow_key(unsigned part, uint32_t lba)
{
    return ((uint64_t)part << 32) | lba;
}

static void ch_emmc_cow_write(unsigned part, uint32_t lba,
                              const uint8_t *data, uint32_t len)
{
    if (!ch_emmc_cow) {
        ch_emmc_cow = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                            NULL, g_free);
    }
    for (uint32_t off = 0; off + 512 <= len; off += 512, lba++) {
        gpointer key = (gpointer)(uintptr_t)ch_cow_key(part, lba);
        uint8_t *sec = g_hash_table_lookup(ch_emmc_cow, key);
        if (!sec) {
            sec = g_malloc(512);
            g_hash_table_insert(ch_emmc_cow, key, sec);
        }
        memcpy(sec, data + off, 512);
    }
}

static void ch_emmc_cow_read(unsigned part, uint32_t lba,
                             uint8_t *data, uint32_t len)
{
    if (!ch_emmc_cow) {
        return;
    }
    for (uint32_t off = 0; off + 512 <= len; off += 512, lba++) {
        uint8_t *sec = g_hash_table_lookup(ch_emmc_cow,
            (gpointer)(uintptr_t)ch_cow_key(part, lba));
        if (sec) {
            memcpy(data + off, sec, 512);
        }
    }
}

/* User-area write data phase. The backing image is opened read-only;
 * payloads are committed to the volatile copy-on-write overlay instead. */
static void ch_fcie_write_discard(uint8_t *regs)
{
    uint64_t addr = ch_fcie_reg(regs, 0x22260c) |
                    ((uint64_t)ch_fcie_reg(regs, 0x222610) << 16);
    uint32_t len = ch_fcie_reg(regs, 0x222614) |
                   ((uint32_t)ch_fcie_reg(regs, 0x222618) << 16);
    unsigned blocks = ch_fcie_reg(regs, 0x222620) & 0x1fff;

    if (ch_fcie_reg(regs, 0x222624) != 512 || !blocks ||
        len != blocks * 512u || addr > ch_miu0_size ||
        len > ch_miu0_size - addr) {
        qemu_log_mask(LOG_UNIMP, "ch-fcie: bad write DMA addr=0x%" PRIx64
                      " len=%u blocks=%u\n", addr, len, blocks);
        regs[CH_FCIE_SD_STATUS] |= 0x20;
        return;
    }
    {
        g_autofree uint8_t *data = g_malloc(len);
        if (address_space_read(&address_space_memory,
                               0x20000000ULL + addr,
                               MEMTXATTRS_UNSPECIFIED, data, len) != MEMTX_OK) {
            regs[CH_FCIE_SD_STATUS] |= 0x20;
            return;
        }
        ch_emmc_cow_write(ch_ext_csd[179] & 7, ch_write_lba,
                          data, len);
    }
    qemu_log_mask(LOG_UNIMP, "ch-fcie: cow user write blocks=%u "
                  "len=%u dma=0x%08" PRIx64 "\n", blocks, len, addr);
}

/* CMD18 in RPMB mode: synthesize response frames for the last request.
 * Each 512-byte wire block is a reversed struct; the last block carries
 * HMAC-SHA256(input_key, concat of every block's struct[0:284)). */
static bool ch_rpmb_respond(uint8_t *regs)
{
    uint64_t addr = ch_fcie_reg(regs, 0x22260c) |
                    ((uint64_t)ch_fcie_reg(regs, 0x222610) << 16);
    uint32_t len = ch_fcie_reg(regs, 0x222614) |
                   ((uint32_t)ch_fcie_reg(regs, 0x222618) << 16);
    unsigned blocks = ch_fcie_reg(regs, 0x222620) & 0x1fff;
    g_autofree uint8_t *msg = NULL;
    g_autofree uint8_t *wire = NULL;
    uint8_t key[32], mac[32];

    if (!ch_rpmb_frame0_ready) {
        ch_rpmb_init_frame0();
        ch_rpmb_frame0_ready = true;
    }
    if (ch_fcie_reg(regs, 0x222624) != 512 || !blocks || blocks > 2 ||
        len != blocks * 512u || addr > ch_miu0_size ||
        len > ch_miu0_size - addr) {
        qemu_log_mask(LOG_UNIMP, "ch-rpmb: bad read DMA addr=0x%" PRIx64
                      " len=%u blocks=%u\n", addr, len, blocks);
        return false;
    }
    msg = g_malloc(blocks * 284);
    wire = g_malloc0(len);
    /* Build each struct, then emit wire = byte-reversed struct. The
     * firmware MACs wire[228:512) verbatim per block (= reverse of
     * struct[0:284)) and reads the tag at wire[196:228) verbatim, so the
     * auth_key field must hold the reversed digest. */
    for (unsigned b = 0; b < blocks; b++) {
        uint8_t s[512];
        memset(s, 0, sizeof(s));
        if (ch_rpmb_req_rsp == 0x04) { /* AUTH_DATA_R */
            unsigned fa = (ch_rpmb_req_addr + b) & (CH_RPMB_FRAMES - 1);
            ch_rpmb_st16(s + 0, 0x04);
            memcpy(s + 28, ch_rpmb_data[fa], 256);
        } else { /* RESULT_R / WRITE_CNT_VAL */
            ch_rpmb_st16(s + 0, ch_rpmb_req_rsp);
        }
        ch_rpmb_st16(s + 2, 0);                    /* result = success */
        ch_rpmb_st16(s + 4, blocks);
        ch_rpmb_st16(s + 6, ch_rpmb_req_addr + b);
        ch_rpmb_st32(s + 8, ch_rpmb_wcnt);
        for (unsigned i = 0; i < 284; i++) {
            msg[b * 284 + i] = s[283 - i];
        }
        memcpy(wire + b * 512, s, 512); /* reversed below, MAC pending */
    }
    ch_rpmb_input_key(key);
    ch_hmac_sha256(key, 32, msg, blocks * 284, mac);
    for (unsigned b = 0; b < blocks; b++) {
        uint8_t *w = wire + b * 512;
        /* struct was stored unreversed; reverse it now and inject the
         * reversed MAC into the last block's auth_key field. */
        uint8_t tmp[512];
        memcpy(tmp, w, 512);
        for (unsigned i = 0; i < 512; i++) {
            w[i] = tmp[511 - i];
        }
    }
    {
        uint8_t *last = wire + (blocks - 1) * 512;
        /* wire[196:228) must equal the digest: it maps to struct bytes
         * 284..315 reversed, i.e. store reverse(mac) pre-reversal. The
         * block is already reversed, so write mac directly at 196. */
        memcpy(last + 196, mac, 32);
    }
    qemu_log_mask(LOG_UNIMP, "ch-rpmb: respond req=0x%02x blocks=%u "
                  "wcnt=%u key=%s\n", ch_rpmb_req_rsp, blocks, ch_rpmb_wcnt,
                  ch_rpmb_auto_key_valid ? "captured" : "cid-guess");
    return address_space_write(&address_space_memory, 0x20000000ULL + addr,
                               MEMTXATTRS_UNSPECIFIED, wire, len) == MEMTX_OK;
}

/* HomePortal links libMali before SSH is available. Seed the volatile
 * user-area overlay, never the image. The stock MSLIB inode is one
 * contiguous extent (p18 LBA 2091136, block 6509, 4 KiB blocks). */
static void ch_emmc_overlay_gpu(void)
{
    const char *path = g_getenv("CH_GPU_SHIM");
    const uint32_t lba = 2091136 + 6509 * 8;
    const size_t size = 1516212;
    const size_t span = ROUND_UP(size, 512);
    g_autofree uint8_t *data = NULL;
    g_autofree char *digest = NULL;
    g_autoptr(GMappedFile) shim = NULL;
    g_autoptr(GError) err = NULL;

    if (!path || !*path) {
        return;
    }
    data = g_malloc(span);
    if (pread(ch_emmc_fd, data, span, (off_t)lba * 512) != span) {
        warn_report("GPU bridge: cannot read stock libMali extent, skipping");
        return;
    }
    digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, size);
    if (strcmp(digest, "140ce208d08eddbbe9afc7f5cc5eef1413e89e09756f9fec560944c8465b46fa")) {
        warn_report("GPU bridge: not the stock libMali extent, leaving image as-is");
        return;
    }
    shim = g_mapped_file_new(path, false, &err);
    if (!shim) {
        error_report("GPU bridge: %s", err->message);
        exit(EXIT_FAILURE);
    }
    size_t len = g_mapped_file_get_length(shim);
    const char *elf = g_mapped_file_get_contents(shim);
    if (len < 52 || len > size || memcmp(elf, "\177ELF\1\1", 6) ||
        lduw_le_p(elf + 16) != 3 || lduw_le_p(elf + 18) != 40) {
        error_report("GPU bridge: expected an ARM32 shared object fitting libMali");
        exit(EXIT_FAILURE);
    }
    /* Keep the inode size, pad the shorter ELF, preserve the sector tail. */
    memcpy(data, elf, len);
    memset(data + len, 0, size - len);
    ch_emmc_cow_write(0, lba, data, span);
    info_report("GPU bridge: stock libMali replaced in volatile eMMC overlay");
}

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
    ch_emmc_overlay_gpu();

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
    /* GENERIC_CMD6_TIME is in 10 ms units. Leaving it zero makes Linux
     * treat unblocking CMD6 switches as unspecified and sleep for its
     * 10-minute MMC_OPS_TIMEOUT_MS fallback after EXT_CSD_HS_TIMING. */
    ch_ext_csd[248] = 10; /* 100 ms generic CMD6 completion time */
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

#define CH_MIU0_BUS_BASE 0x20000000ULL
#define CH_MIU1_BUS_BASE 0xa0000000ULL
#define CH_MIU1_SIZE     (1024ULL * 1024 * 1024)
#define CH_ADMA_DESC_MAX 512

typedef struct ChAdmaSeg {
    uint64_t host;
    uint32_t len;
    uint32_t jobcnt;
} ChAdmaSeg;

static uint32_t ch_ldl_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool ch_fcie_dma_translate(unsigned miusel, uint64_t off, uint32_t len,
                                  uint64_t *host)
{
    uint64_t base, size;

    if (miusel == 0) {
        base = CH_MIU0_BUS_BASE;
        size = ch_miu0_size;
    } else if (miusel == 1) {
        base = CH_MIU1_BUS_BASE;
        size = CH_MIU1_SIZE;
    } else {
        return false;
    }
    if (off > size || len > size - off) {
        return false;
    }
    *host = base + off;
    return true;
}

/* MStar FCIE ADMA descriptors are 16-byte little-endian records:
 * word0 bit0=end, bits1-2=MIU select, bits16-31=job count;
 * word1=MIU offset, word2=byte length, word3=high address. */
static bool ch_fcie_adma_walk(uint8_t *regs, ChAdmaSeg *segs,
                              unsigned *nseg_out, uint32_t *total_out)
{
    uint64_t table_off = ch_fcie_reg(regs, 0x22260c) |
                         ((uint64_t)ch_fcie_reg(regs, 0x222610) << 16);
    uint32_t table_len = ch_fcie_reg(regs, 0x222614) |
                         ((uint32_t)ch_fcie_reg(regs, 0x222618) << 16);
    unsigned table_sel = (regs[0x222608] >> 2) & 3;
    uint64_t table_host;
    uint32_t total = 0;
    unsigned nseg = 0;

    /* The length register is the stride/length of one descriptor in this
     * mode, not the payload length. Only the first record needs a bounds
     * check here; every following record is validated by its memory read. */
    if (table_len != 0x10 ||
        !ch_fcie_dma_translate(table_sel, table_off, 0x10, &table_host)) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-fcie: bad ADMA table sel=%u off=0x%" PRIx64
                      " len=0x%x\n", table_sel, table_off, table_len);
        return false;
    }

    for (unsigned i = 0; i < CH_ADMA_DESC_MAX; i++) {
        uint8_t d[16];
        uint32_t ctrl, len, addr2;
        uint64_t off, host;
        unsigned miusel, jobcnt;

        if (address_space_read(&address_space_memory, table_host + i * 16,
                               MEMTXATTRS_UNSPECIFIED, d, sizeof(d)) != MEMTX_OK) {
            qemu_log_mask(LOG_UNIMP, "ch-fcie: ADMA desc%u read failed\n", i);
            return false;
        }
        ctrl = ch_ldl_le(d);
        off = ch_ldl_le(d + 4);
        len = ch_ldl_le(d + 8);
        addr2 = ch_ldl_le(d + 12);
        miusel = (ctrl >> 1) & 3;
        jobcnt = ctrl >> 16;
        if (addr2 || !len || !jobcnt || len > UINT32_MAX - total ||
            !ch_fcie_dma_translate(miusel, off, len, &host)) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-fcie: bad ADMA desc%u ctrl=0x%08x off=0x%" PRIx64
                          " len=0x%x hi=0x%x\n", i, ctrl, off, len, addr2);
            return false;
        }
        segs[nseg++] = (ChAdmaSeg){ .host = host, .len = len, .jobcnt = jobcnt };
        total += len;
        if (ctrl & 1) {
            *nseg_out = nseg;
            *total_out = total;
            qemu_log_mask(LOG_UNIMP,
                          "ch-fcie: ADMA table=0x%" PRIx64 " segs=%u total=%u\n",
                          table_host, nseg, total);
            return true;
        }
    }
    qemu_log_mask(LOG_UNIMP, "ch-fcie: unterminated ADMA table\n");
    return false;
}

static bool ch_fcie_ext_adma(uint8_t *regs)
{
    ChAdmaSeg segs[CH_ADMA_DESC_MAX];
    unsigned nseg = 0;
    uint32_t total = 0, done = 0;

    if (!ch_fcie_adma_walk(regs, segs, &nseg, &total) || total != 512 ||
        ch_fcie_reg(regs, 0x222624) != 512) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-fcie: bad EXT_CSD ADMA total=%u blk=%u\n",
                      total, ch_fcie_reg(regs, 0x222624));
        return false;
    }
    for (unsigned i = 0; i < nseg; i++) {
        if (address_space_write(&address_space_memory, segs[i].host,
                                MEMTXATTRS_UNSPECIFIED, ch_ext_csd + done,
                                segs[i].len) != MEMTX_OK) {
            return false;
        }
        done += segs[i].len;
    }
    qemu_log_mask(LOG_UNIMP, "ch-fcie: EXT_CSD ADMA segs=%u\n", nseg);
    return done == 512;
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

/* ADMA write data phase. The backing image remains read-only, so the
 * card accepts validated scatter-gather payloads and drops them. */
static void ch_fcie_write_discard_adma(uint8_t *regs)
{
    ChAdmaSeg segs[CH_ADMA_DESC_MAX];
    unsigned nseg = 0;
    uint32_t total = 0;

    if (!ch_fcie_adma_walk(regs, segs, &nseg, &total) ||
        !total || (total & 511) ||
        ch_fcie_reg(regs, 0x222624) != 512) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-fcie: bad write ADMA segs=%u len=%u blk=%u\n",
                      nseg, total, ch_fcie_reg(regs, 0x222624));
        regs[CH_FCIE_SD_STATUS] |= 0x20;
        return;
    }
    for (unsigned i = 0; i < nseg; i++) {
        if (segs[i].len & 511) {
            regs[CH_FCIE_SD_STATUS] |= 0x20;
            return;
        }
    }
    {
        uint32_t done = 0;
        for (unsigned i = 0; i < nseg; i++) {
            g_autofree uint8_t *data = g_malloc(segs[i].len);
            if (address_space_read(&address_space_memory, segs[i].host,
                                   MEMTXATTRS_UNSPECIFIED, data,
                                   segs[i].len) != MEMTX_OK) {
                regs[CH_FCIE_SD_STATUS] |= 0x20;
                return;
            }
            ch_emmc_cow_write(ch_ext_csd[179] & 7,
                              ch_write_lba + done / 512,
                              data, segs[i].len);
            done += segs[i].len;
        }
    }
    qemu_log_mask(LOG_UNIMP,
                  "ch-fcie: cow user ADMA write segs=%u len=%u\n",
                  nseg, total);
}

static bool ch_fcie_read_adma(uint8_t *regs, uint8_t cmd, uint32_t lba)
{
    ChAdmaSeg segs[CH_ADMA_DESC_MAX];
    unsigned nseg = 0;
    uint32_t total = 0, done = 0;
    unsigned part = ch_ext_csd[179] & 7;
    int fd = part == 0 ? ch_emmc_fd :
             part <= 2 ? ch_emmc_boot_fd[part - 1] : -1;
    uint64_t sectors = part <= 2 ? ch_emmc_sectors[part] : 0;
    uint64_t blocks;

    if (!ch_fcie_adma_walk(regs, segs, &nseg, &total)) {
        return false;
    }
    blocks = total / 512;
    qemu_log_mask(LOG_UNIMP,
                  "ch-fcie: read CMD%u LBA=%u ADMA segs=%u blocks=%" PRIu64
                  " len=%u part=%u\n", cmd, lba, nseg, blocks, total, part);
    if (fd < 0 || !total || (total & 511) ||
        (cmd == 17 && blocks != 1) ||
        ch_fcie_reg(regs, 0x222624) != 512 ||
        lba >= sectors || blocks > sectors - lba) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-fcie: ADMA read validation failed fd=%d total=%u"
                      " block_size=%u sectors=%" PRIu64 " part=%u\n",
                      fd, total, ch_fcie_reg(regs, 0x222624), sectors, part);
        return false;
    }
    for (unsigned i = 0; i < nseg; i++) {
        g_autofree uint8_t *data = g_malloc(segs[i].len);
        off_t off = (off_t)((uint64_t)lba * 512 + done);
        if (pread(fd, data, segs[i].len, off) != segs[i].len) {
            return false;
        }
        if (!(segs[i].len & 511)) {
            ch_emmc_cow_read(part, lba + done / 512, data, segs[i].len);
        }
        if (address_space_write(&address_space_memory, segs[i].host,
                                MEMTXATTRS_UNSPECIFIED, data,
                                segs[i].len) != MEMTX_OK) {
            return false;
        }
        done += segs[i].len;
    }
    return done == total;
}

/* Read-only, synchronous transfer. Write support is modelled separately. */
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
    ch_emmc_cow_read(part, lba, data, len);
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
    qemu_log_mask(LOG_UNIMP, "ch-fcie: job CMD%u ctrl=0x%04x mode=0x%04x state=%u host_ms=%" PRId64 "\n",
                  cmd, ctrl, ch_fcie_reg(regs, 0x22262c), ch_emmc_state,
                  qemu_clock_get_ms(QEMU_CLOCK_HOST));
    /* Write data phase: DAT_EN|DAT_DIR_W job following a CMD24/25
     * command (RPMB request frame or user-area payload). No command
     * index is involved; the FIFO still holds the write command. */
    if ((ctrl & 0x1e) == 0x18 && (ch_rpmb_pending || ch_write_pending)) {
        bool rpmb = ch_rpmb_pending;
        ch_rpmb_pending = false;
        ch_write_pending = false;
        if (rpmb) {
            ch_rpmb_data_phase(regs);
        } else if (ctrl & 0x20) {
            ch_fcie_write_discard_adma(regs);
        } else {
            ch_fcie_write_discard(regs);
        }
        regs[CH_FCIE_EVENT] |= 1;
        regs[CH_FCIE_EVENT] |= 2;
        return;
    }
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
        ch_write_pending = false;
        ch_rpmb_pending = false;
    } else if (cmd == 1 && (ctrl & 2) && ch_emmc_state <= CH_READY) {
        /* CMD1 with arg=0 is the standard OCR discovery probe used by the
         * Linux MMC core before it sends the host voltage mask. The card
         * response still carries its real OCR; it is not an echo of arg.
         * This synthetic card is sector-mode, 3.x-volt capable, and ready. */
        uint32_t ocr = 0xc0ff8080u;
        if (arg & 0x00ff8080u) {
            ch_emmc_state = CH_READY;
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
                       (index == 33 && next <= 1) ||
                       (index == 34 && next <= 3) ||
                       (index == 165 && next <= 1) ||
                       (index == 175 && next <= 1) ||
                       (index == 179 && next <= 0x1f) ||
                       (index == 183 && next <= 2) ||
                       (index == 185 && next <= 1) ||
                       (index == 187 && next <= 15);
        if (access >= 1 && access <= 3 && !(arg & 0xf8) &&
            allowed) {
            ch_ext_csd[index] = next;
            ch_fcie_r1(regs, cmd);
            if (index == 179 && old == 0xb) {
                /* RPMB session just ended: dump the firmware's HMAC
                 * buffers (golden/from_eMMC/auto_key/input_key). */
                static const char *names[4] = {
                    "golden", "fromEmmc", "auto", "in"
                };
                for (unsigned r = 0; r < 4; r++) {
                    uint8_t dbg[32];
                    char hex[65];
                    address_space_read(&address_space_memory,
                        0x20000000ULL + 0x120a00 + r * 0x20,
                        MEMTXATTRS_UNSPECIFIED, dbg, 32);
                    for (unsigned i = 0; i < 32; i++) {
                        snprintf(hex + i * 2, 3, "%02x", dbg[i]);
                    }
                    qemu_log_mask(LOG_UNIMP, "ch-rpmb: %s=%s\n",
                                  names[r], hex);
                }
            }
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
        if (!(regs[0x22262c] & 0x10) &&
            ((ctrl & 0x20) ? ch_fcie_ext_adma(regs) :
             ch_fcie_ext_dma(regs))) {
            regs[CH_FCIE_EVENT] |= 1;
        } else {
            qemu_log_mask(LOG_UNIMP, "ch-fcie: unsupported EXT_CSD DMA setup\n");
            regs[CH_FCIE_SD_STATUS] |= 0x20;
            regs[CH_FCIE_EVENT] |= 4;
        }
    } else if ((cmd == 17 || cmd == 18) && (ctrl & 0x1e) == 0x0e &&
               ch_emmc_state == CH_TRAN) {
        ch_fcie_r1(regs, cmd);
        if (cmd == 18 && ch_rpmb_active()) {
            if (ch_rpmb_respond(regs)) {
                regs[CH_FCIE_EVENT] |= 1;
            } else {
                regs[CH_FCIE_SD_STATUS] |= 0x20;
                regs[CH_FCIE_EVENT] |= 4;
            }
        } else if (!(regs[0x22262c] & 0x10) &&
            ((ctrl & 0x20) ? ch_fcie_read_adma(regs, cmd, arg) :
             ch_fcie_read_dma(regs, cmd, arg))) {
            regs[CH_FCIE_EVENT] |= 1;
        } else {
            qemu_log_mask(LOG_UNIMP, "ch-fcie: sector read rejected\n");
            regs[CH_FCIE_SD_STATUS] |= 0x20;
            regs[CH_FCIE_EVENT] |= 4;
        }
        ch_emmc_block_count = 0;
        ch_emmc_reliable_write = false;
    } else if (cmd == 25 && (ctrl & 0x1e) == 0x06 &&
               ch_emmc_state == CH_TRAN && ch_rpmb_active()) {
        /* RPMB request frame: R1 now, payload arrives in the DAT_EN|
         * DAT_DIR_W job that follows. */
        ch_rpmb_pending = true;
        ch_write_lba = arg;
        ch_fcie_r1(regs, cmd);
    } else if ((cmd == 24 || cmd == 25) && (ctrl & 0x1e) == 0x06 &&
               ch_emmc_state == CH_TRAN && !ch_rpmb_active()) {
        /* User/boot-area write: R1 now, payload arrives in the
         * DAT_EN|DAT_DIR_W job that follows and is discarded. */
        ch_write_pending = true;
        ch_write_lba = arg;
        ch_fcie_r1(regs, cmd);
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
        ch_write_pending = false;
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
    ch_write_pending = false;
    ch_rpmb_pending = false;
    ch_ext_reset();
}
