#include "ch_emulator.h"


static void ch_sha_dma_start(uint8_t *regs);

/* Observed register layout, not yet a functional crypto engine. */
static uint32_t ch_aes_pair(const uint8_t *regs, hwaddr offset)
{
    return (uint32_t)ch_fcie_reg(regs, offset) |
           ((uint32_t)ch_fcie_reg(regs, offset + 4) << 16);
}

/* eFuse-backed AES ops cannot be computed in software. The TEE keybank
 * seed step is the only one observed so far: CBC-encrypt of the
 * compile-time constant 0xAA*16 with EFUSEKEY0. Its result is a fixed
 * per-device value; CH_EFUSE_SEED_TEE points to a 16-byte file holding
 * it (extracted once from real hardware, never committed). */
uint8_t ch_rpmb_auto_key[32];
bool ch_rpmb_auto_key_valid;

static void ch_aes_secret(uint8_t *regs, uint32_t src, uint32_t dst,
                          uint32_t len, uint16_t mode)
{
    g_autofree uint8_t *buf = g_malloc0(len ? len : 16);
    /* GetHmacKey(): AES-ECB encrypt of the 32-byte auto_key buffer with
     * EFUSEKEY0. The engine is a no-op here, so the buffer still holds
     * the CID-derived plaintext - snapshot it for the RPMB HMAC. */
    if (len == 32 && mode == 0x8100 &&
        address_space_read(&address_space_memory, 0x20000000ULL + src,
                           MEMTXATTRS_UNSPECIFIED, ch_rpmb_auto_key, 32)
            == MEMTX_OK) {
        ch_rpmb_auto_key_valid = true;
        qemu_log_mask(LOG_UNIMP,
                      "ch-aesdma: captured RPMB auto_key "
                      "%02x%02x%02x%02x%02x%02x%02x%02x"
                      "%02x%02x%02x%02x%02x%02x%02x%02x\n",
                      ch_rpmb_auto_key[0], ch_rpmb_auto_key[1],
                      ch_rpmb_auto_key[2], ch_rpmb_auto_key[3],
                      ch_rpmb_auto_key[4], ch_rpmb_auto_key[5],
                      ch_rpmb_auto_key[6], ch_rpmb_auto_key[7],
                      ch_rpmb_auto_key[8], ch_rpmb_auto_key[9],
                      ch_rpmb_auto_key[10], ch_rpmb_auto_key[11],
                      ch_rpmb_auto_key[12], ch_rpmb_auto_key[13],
                      ch_rpmb_auto_key[14], ch_rpmb_auto_key[15]);
    }
    bool match = len == 16 && src == dst &&
                 ch_fcie_reg(regs, 0x247978) == 0x1000 &&
                 mode == 0xa100 &&
                 address_space_read(&address_space_memory,
                                    0x20000000ULL + src,
                                    MEMTXATTRS_UNSPECIFIED, buf, len)
                     == MEMTX_OK;
    for (unsigned i = 0; match && i < len; i++) {
        match = buf[i] == 0xaa;
    }
    regs[0x2479fc] |= 1;
    if (!match) {
        qemu_log_mask(LOG_UNIMP,
                      "ch-aesdma: unhandled secret-key op mode=0x%04x "
                      "keysel=0x%04x len=%u - DONE only\n",
                      mode, ch_fcie_reg(regs, 0x247978), len);
        return;
    }
    const char *path = g_getenv("CH_EFUSE_SEED_TEE");
    g_autofree uint8_t *wrap = NULL;
    size_t wraplen = 0;
    if (path && g_file_get_contents(path, (char **)&wrap, &wraplen, NULL) &&
        wraplen == 16) {
        address_space_write(&address_space_memory, 0x20000000ULL + dst,
                            MEMTXATTRS_UNSPECIFIED, wrap, 16);
        qemu_log_mask(LOG_UNIMP,
                      "ch-aesdma: injected wrapped TEE seed\n");
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-aesdma: CH_EFUSE_SEED_TEE missing/invalid\n");
    }
}

/* Software-key AES-128-CBC (engine 0xa100 encrypt / 0xa300 decrypt,
 * CIPHER_DECRYPT bit 0x0200 in the engine register). Key and IV share
 * the ECB convention verified against the keybank plaintext: u16 regs
 * read descending, high byte first (0x24799C down to 0x247980 for the
 * key, 0x2479BC down to 0x2479A0 for the IV). */
static void ch_aes_cbc(uint8_t *regs, uint32_t src, uint32_t dst,
                       uint32_t len, bool decrypt)
{
    uint8_t key[16], iv[16];
    for (unsigned i = 0; i < 8; i++) {
        uint16_t kw = ch_fcie_reg(regs, 0x24799c - i * 4);
        uint16_t vw = ch_fcie_reg(regs, 0x2479bc - i * 4);
        key[2 * i] = kw >> 8;
        key[2 * i + 1] = kw;
        iv[2 * i] = vw >> 8;
        iv[2 * i + 1] = vw;
    }
    g_autofree uint8_t *input = g_malloc(len);
    g_autofree uint8_t *output = g_malloc(len);
    Error *err = NULL;
    QCryptoCipher *cipher = qcrypto_cipher_new(QCRYPTO_CIPHER_ALGO_AES_128,
                                               QCRYPTO_CIPHER_MODE_CBC,
                                               key, sizeof(key), &err);
    bool ok = cipher &&
        qcrypto_cipher_setiv(cipher, iv, sizeof(iv), &err) == 0 &&
        address_space_read(&address_space_memory, 0x20000000ULL + src,
                           MEMTXATTRS_UNSPECIFIED, input, len) == MEMTX_OK &&
        (decrypt ? qcrypto_cipher_decrypt(cipher, input, output, len, &err)
                 : qcrypto_cipher_encrypt(cipher, input, output, len, &err))
            == 0 &&
        address_space_write(&address_space_memory, 0x20000000ULL + dst,
                            MEMTXATTRS_UNSPECIFIED, output, len) == MEMTX_OK;
    if (cipher) {
        qcrypto_cipher_free(cipher);
    }
    error_free(err);
    if (ok) {
        regs[0x2479fc] |= 1;
    }
    qemu_log_mask(LOG_UNIMP, "ch-aesdma: CBC-%s len=%u %s\n",
                  decrypt ? "dec" : "enc", len, ok ? "done" : "FAILED");
    if (ok) {
        char hex[200];
        unsigned p = 0;
        for (unsigned i = 0; i < 16 && p + 3 < sizeof(hex); i++) {
            p += snprintf(hex + p, sizeof(hex) - p, "%02x", key[i]);
        }
        qemu_log_mask(LOG_UNIMP, "ch-aesdma: CBC key=%s\n", hex);
        p = 0;
        for (unsigned i = 0; i < 16 && p + 3 < sizeof(hex); i++) {
            p += snprintf(hex + p, sizeof(hex) - p, "%02x", output[i]);
        }
        qemu_log_mask(LOG_UNIMP, "ch-aesdma: CBC out0=%s\n", hex);
        if (len >= 272) {
            p = 0;
            for (unsigned i = 264; i < 272 && p + 3 < sizeof(hex); i++) {
                p += snprintf(hex + p, sizeof(hex) - p, "%02x", output[i]);
            }
            qemu_log_mask(LOG_UNIMP, "ch-aesdma: CBC out264=%s\n", hex);
        }
    }
}


/* OP-TEE uses a second AESDMA-compatible engine at RIU 0x227b40.
 * Its front-end layout matches the SBoot engine at 0x247940:
 *   ctrl  +0x00/+0x04, src +0x08/+0x0c, len +0x10/+0x14,
 *   dst   +0x18/+0x1c, end +0x20/+0x24, key +0x40..+0x5c,
 *   iv    +0x60..+0x7c, status +0xb8/+0xbc.
 * The driver polls bit0 of the high status lane (+0xbc), seen as bit16
 * of its combined 32-bit status read. Unlike the SBoot engine this one
 * is mainly used as a symmetric secure-storage cipher. eFuse keys are
 * unavailable in the emulator, but the exact key value is not externally
 * observable: use the programmed key bytes (zero when a hardware key was
 * requested) so encryption/decryption remain self-consistent. */
void ch_aes2_observe(uint8_t *regs)
{
    const hwaddr base = 0x227b40;
    uint32_t src = ch_aes_pair(regs, base + 0x08);
    uint32_t len = ch_aes_pair(regs, base + 0x10);
    uint32_t dst = ch_aes_pair(regs, base + 0x18);
    uint32_t end = ch_aes_pair(regs, base + 0x20);
    uint16_t mode = ch_fcie_reg(regs, base + 0x04);
    uint16_t keysel = ch_fcie_reg(regs, base + 0x38);
    bool decrypt = mode == 0xa300;
    bool bounds = len && !(len & 15) && src < ch_miu0_size &&
                  dst < ch_miu0_size && len <= ch_miu0_size - src &&
                  len <= ch_miu0_size - dst && len <= 16 * 1024 * 1024;

    qemu_log_mask(LOG_UNIMP,
                  "ch-aesdma2: start ctrl=0x%04x mode=0x%04x keysel=0x%04x "
                  "src=0x%08" PRIx32 " dst=0x%08" PRIx32
                  " len=%" PRIu32 " end=0x%08" PRIx32 " bounds=%s\n",
                  ch_fcie_reg(regs, base), mode, keysel, src, dst, len, end,
                  bounds ? "valid" : "invalid");
    regs[base + 0xbc] &= ~1;
    if (!bounds || (mode != 0xa100 && mode != 0xa300)) {
        return;
    }

    uint8_t key[16], iv[16];
    for (unsigned i = 0; i < 8; i++) {
        uint16_t kw = ch_fcie_reg(regs, base + 0x40 + i * 4);
        uint16_t vw = ch_fcie_reg(regs, base + 0x60 + i * 4);
        key[2 * i] = kw;
        key[2 * i + 1] = kw >> 8;
        iv[2 * i] = vw;
        iv[2 * i + 1] = vw >> 8;
    }
    g_autofree uint8_t *input = g_malloc(len);
    g_autofree uint8_t *output = g_malloc(len);
    Error *err = NULL;
    QCryptoCipher *cipher = qcrypto_cipher_new(QCRYPTO_CIPHER_ALGO_AES_128,
                                               QCRYPTO_CIPHER_MODE_CBC,
                                               key, sizeof(key), &err);
    bool ok = cipher &&
        qcrypto_cipher_setiv(cipher, iv, sizeof(iv), &err) == 0 &&
        address_space_read(&address_space_memory, 0x20000000ULL + src,
                           MEMTXATTRS_UNSPECIFIED, input, len) == MEMTX_OK &&
        (decrypt ? qcrypto_cipher_decrypt(cipher, input, output, len, &err)
                 : qcrypto_cipher_encrypt(cipher, input, output, len, &err))
            == 0 &&
        address_space_write(&address_space_memory, 0x20000000ULL + dst,
                            MEMTXATTRS_UNSPECIFIED, output, len) == MEMTX_OK;
    if (cipher) {
        qcrypto_cipher_free(cipher);
    }
    error_free(err);
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-aesdma2: CBC-%s len=%u failed\n",
                      decrypt ? "dec" : "enc", len);
        return;
    }
    regs[base + 0xbc] |= 1;
    qemu_log_mask(LOG_UNIMP, "ch-aesdma2: CBC-%s len=%u done\n",
                  decrypt ? "dec" : "enc", len);
}

void ch_aes_observe(uint8_t *regs)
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
    if (ch_fcie_reg(regs, CH_AESDMA_CTRL2) & 0x0100) {
        ch_sha_dma_start(regs);
        return;
    }
    uint16_t mode = ch_fcie_reg(regs, 0x247944);
    uint16_t keysel = ch_fcie_reg(regs, 0x247978);
    bool secret = keysel & 0x1000;      /* USE_SECRET_KEY (eFuse/uniform) */
    bool bounds = len && !(len & 15) && src < ch_miu0_size &&
                  dst < ch_miu0_size && len <= ch_miu0_size - src &&
                  len <= ch_miu0_size - dst && len <= 16 * 1024 * 1024;
    if (!bounds) {
        return;
    }
    if (secret) {
        ch_aes_secret(regs, src, dst, len, mode);
        return;
    }
    if (mode == 0xa100 || mode == 0xa300) {
        ch_aes_cbc(regs, src, dst, len, mode == 0xa300);
        return;
    }
    if (!valid || (mode != 0x0300 && mode != 0x8300) ||
        ch_fcie_reg(regs, 0x247940) != 0x0101 ||
        (ch_fcie_reg(regs, 0x247978) & ~0x0080) != 0 ||
        ch_fcie_reg(regs, 0x24797c) != 0 ||
        ch_fcie_reg(regs, 0x2479dc) != 0 ||
        ch_fcie_reg(regs, 0x2479e4) != 0 ||
        g_strcmp0(g_getenv("CH_AES_EXPERIMENTAL"), "1") != 0) {
        return;
    }
    uint8_t key[16];
    bool swkey_zero = true;
    for (unsigned i = 0; i < 8; i++) {
        uint16_t word = ch_fcie_reg(regs, 0x24799c - i * 4);
        key[2 * i] = word >> 8;
        key[2 * i + 1] = word;
        if (word) {
            swkey_zero = false;
        }
    }
    /* Housekeeping secure boot reads the AES boot key from the customer
     * key-bank structure. That provisioning chain is outside the ARM CPUs;
     * when the key-bank model has not populated it, the guest programs an
     * all-zero software key. Permit an externally provisioned key file to
     * stand for the secure-key content in that case. The file is local,
     * gitignored, and never embedded in this repository. */
    if (swkey_zero || len > 1024 * 1024) {
        const char *keypath = g_getenv("CH_AES_BOOT_KEY");
        if (!keypath || !*keypath) {
            keypath = "firmware/aes-boot-key.bin";
        }
        g_autofree uint8_t *filekey = NULL;
        size_t filekey_len = 0;
        if (g_file_get_contents(keypath, (char **)&filekey,
                                &filekey_len, NULL) && filekey_len == 16) {
            memcpy(key, filekey, 16);
            qemu_log_mask(LOG_UNIMP,
                          "ch-aesdma: using provisioned AES boot key\n");
        }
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

bool ch_sha_ready, ch_sha_stream, ch_aes_filein;
static bool ch_sha_busy;
static uint32_t ch_sha_stream_len, ch_sha_stream_pos;
static uint8_t *ch_sha_stream_buf;
uint8_t *ch_riu_regs;

void ch_sha_status(uint8_t *regs)
{
    regs[CH_SHA_STAT] = (uint8_t)(ch_sha_ready | (ch_sha_busy << 1));
    regs[CH_SHA_STAT + 1] = 0;
}

void ch_sha_reset_state(uint8_t *regs)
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
    /* HAL_SHA_Out reads u16 lanes at stride 4 from CH_SHA_OUT and the
     * firmware compares them as u32 against the RSAOut limbs. The
     * lanes must therefore hold the digest 16-bit words in reverse
     * order, big-endian within each pair (verified against a real
     * boot0 chunk-header signature: RSAOut^SHAOut == 0). */
    unsigned k;
    memset(regs + CH_SHA_OUT, 0, 0x48);
    for (k = 0; k < len / 2; k++) {
        hwaddr o = CH_SHA_OUT + 4 * k;
        regs[o] = digest[len - 1 - 2 * k];
        regs[o + 1] = digest[len - 2 - 2 * k];
    }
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
void ch_sha_direct(uint8_t *regs)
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
        /* SHA_FROM_IN file mode completes synchronously; raise DMA_DONE
         * so the firmware's AESDMA status poll does not hang. */
        regs[0x2479fc] |= 1;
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

void ch_sha_stream_feed(uint8_t *xiu, hwaddr offset, unsigned size)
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
        if (ch_riu_regs) {
            ch_riu_regs[0x2479fc] |= 1;
        }
    }
}

/* RSA engine (SDK halAESDMA.h): IND32 window loads E/N/A key words and
 * FileOut reads Z words. Register indices map to RIU byte offsets:
 *   IND32_START 0x247880 bit0, IND32_CTRL 0x247884 (dir bit1),
 *   IND32_ADDR 0x247888 (u32-word units: E@0x00 N@0x40 A@0x80 Z@0xC0),
 *   IND32_D0/D1 0x24788C/0x247890 (byte-swapped u16 pair per u32),
 *   FOUT 0x247894/0x247898, INT_EXP 0x24789C (bit0 exp, bit1 clr),
 *   CTRL 0x2478A0 (bit0 rst, bits15:8 keylen, bit1 hwkey, bit2 pubkey),
 *   STAT 0x2478A4 bit0 busy. Operand length = (keylen+1)*4 bytes.
 * Key byte order inside each u32 word is a hypothesis pending MBoot. */

uint32_t ch_rsa_ram[256]; /* E@0x00, N@0x40, A@0x80, Z@0xC0 (u32 idx) */
uint32_t ch_rsa_ind_ptr;
uint16_t ch_rsa_ind_d0;
bool ch_rsa_ind_armed, ch_rsa_ind_d0_v;

typedef struct { uint32_t d[CH_RSA_MAX_LIMBS]; } ChBn;

static int ch_bn_cmp(const uint32_t *a, const uint32_t *b, unsigned n)
{
    int i;
    for (i = (int)n - 1; i >= 0; i--) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return 0;
}

/* t[s+1 limbs] -= n[s limbs]; returns borrow out */
static int ch_bn_sub_n1(uint32_t *t, const uint32_t *n, unsigned s)
{
    uint64_t bor = 0;
    unsigned i;
    for (i = 0; i < s; i++) {
        uint64_t d = (uint64_t)t[i] - n[i] - bor;
        t[i] = (uint32_t)d;
        bor = (d >> 63) & 1;
    }
    for (; i <= s; i++) {
        uint64_t d = (uint64_t)t[i] - bor;
        t[i] = (uint32_t)d;
        bor = (d >> 63) & 1;
    }
    return (int)bor;
}

/* a = 2a mod n, a < n, both s limbs */
static void ch_bn_dbl_mod(ChBn *a, const ChBn *n, unsigned s)
{
    uint32_t t[CH_RSA_MAX_LIMBS + 1];
    uint32_t carry = 0;
    unsigned i;

    for (i = 0; i < s; i++) {
        uint32_t nc = a->d[i] >> 31;
        t[i] = (a->d[i] << 1) | carry;
        carry = nc;
    }
    t[s] = carry;
    if (t[s] || ch_bn_cmp(t, n->d, s) >= 0) {
        ch_bn_sub_n1(t, n->d, s);
    }
    memcpy(a->d, t, s * sizeof(uint32_t));
    memset(a->d + s, 0, (CH_RSA_MAX_LIMBS - s) * sizeof(uint32_t));
}

static uint32_t ch_bn_n0inv(uint32_t n0)
{
    uint32_t inv = n0;
    int i;
    for (i = 0; i < 6; i++) {
        inv *= 2 - n0 * inv;
    }
    return 0 - inv;
}

/* Montgomery CIOS multiplication: r = a*b*R^-1 mod n, s limbs */
static void ch_bn_mont_mul(ChBn *r, const ChBn *a, const ChBn *b,
                           const ChBn *n, uint32_t n0inv, unsigned s)
{
    uint32_t t[CH_RSA_MAX_LIMBS + 2];
    unsigned i, j;

    memset(t, 0, sizeof(t));
    for (i = 0; i < s; i++) {
        uint64_t C = 0;
        for (j = 0; j < s; j++) {
            unsigned __int128 uv = (unsigned __int128)a->d[j] * b->d[i] +
                                   t[j] + C;
            t[j] = (uint32_t)uv;
            C = (uint64_t)(uv >> 32);
        }
        uint64_t uv = (uint64_t)t[s] + C;
        t[s] = (uint32_t)uv;
        t[s + 1] = (uint32_t)(uv >> 32);
        uint32_t m = t[0] * n0inv;
        uv = (unsigned __int128)m * n->d[0] + t[0];
        C = (uint64_t)(uv >> 32);
        for (j = 1; j < s; j++) {
            uv = (unsigned __int128)m * n->d[j] + t[j] + C;
            t[j - 1] = (uint32_t)uv;
            C = (uint64_t)(uv >> 32);
        }
        uv = (uint64_t)t[s] + C;
        t[s - 1] = (uint32_t)uv;
        C = (uint64_t)(uv >> 32);
        uv = (uint64_t)t[s + 1] + C;
        t[s] = (uint32_t)uv;
        t[s + 1] = (uint32_t)(uv >> 32);
    }
    for (;;) {
        int ge = t[s + 1] || t[s] || ch_bn_cmp(t, n->d, s) >= 0;
        if (!ge) {
            break;
        }
        if (ch_bn_sub_n1(t, n->d, s)) {
            break;
        }
    }
    memcpy(r->d, t, s * sizeof(uint32_t));
    memset(r->d + s, 0, (CH_RSA_MAX_LIMBS - s) * sizeof(uint32_t));
}

void ch_rsa_modexp(uint8_t *regs)
{
    unsigned keylen = (ch_fcie_reg(regs, CH_RSA_CTRL) >> 8) & 0xff;
    unsigned nbytes = (keylen + 1) * 4;
    unsigned s = nbytes / 4, i;
    ChBn n, a, acc, base, r2, one;

    if (!s || s > CH_RSA_MAX_LIMBS - 2 || (ch_fcie_reg(regs, CH_RSA_CTRL) & 0x0002)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-rsa: rejected keylen=%u ctrl=0x%04x\n",
                      keylen, ch_fcie_reg(regs, CH_RSA_CTRL));
        return;
    }
    {
        unsigned nz_e = 0, nz_n = 0, nz_a = 0, k;
        for (k = 0; k < 64; k++) {
            nz_e += ch_rsa_ram[k] != 0;
            nz_n += ch_rsa_ram[0x40 + k] != 0;
            nz_a += ch_rsa_ram[0x80 + k] != 0;
        }
        qemu_log_mask(LOG_UNIMP,
                      "ch-rsa: ram nonzero E=%u N=%u A=%u ptr=%u armed=%u"
                      " E0=%08x N0=%08x A0=%08x N63=%08x\n",
                      nz_e, nz_n, nz_a, ch_rsa_ind_ptr,
                      ch_rsa_ind_armed ? 1 : 0,
                      ch_rsa_ram[0], ch_rsa_ram[0x40], ch_rsa_ram[0x80],
                      ch_rsa_ram[0x7f]);
    }
    /* v2 key loads (SecureMain_v2, embedded .data keys such as
     * EmbeddedTeeRsaPub) feed N and E as big-endian byte strings read
     * backwards through IND32, so each stored u32 is byte-swapped vs
     * the limb convention used by the v1 SRAM keybank path. The
     * exponent word 0x01000100 (bswapped 0x10001) is the tell-tale;
     * an even modulus limb is impossible for a valid RSA modulus and
     * catches the same condition if the exponent differs. Only the E
     * and N regions are swapped here: A is a byte string in both
     * variants and is normalized below. */
    if (ch_rsa_ram[0] == 0x01000100 || !(ch_rsa_ram[0x40] & 1)) {
        for (i = 0; i < 0x80; i++) {
            uint32_t w = ch_rsa_ram[i];
            ch_rsa_ram[i] = (w >> 24) | ((w >> 8) & 0xff00) |
                            ((w << 8) & 0xff0000) | (w << 24);
        }
        qemu_log_mask(LOG_UNIMP, "ch-rsa: v2 byte-string key order fixed\n");
    }
    memset(&n, 0, sizeof(n));
    memset(&a, 0, sizeof(a));
    memcpy(n.d, ch_rsa_ram + 0x40, s * sizeof(uint32_t));
    memcpy(a.d, ch_rsa_ram + 0x80, s * sizeof(uint32_t));
    /* The signature buffer is a byte string read backwards through
     * IND32, so each stored u32 arrives byte-swapped relative to the
     * little-endian limb convention used for N/E. Swap back per word;
     * verified against a real boot0 signature (valid PKCS#1 padding). */
    for (i = 0; i < s; i++) {
        a.d[i] = (a.d[i] >> 24) | ((a.d[i] >> 8) & 0xff00) |
                 ((a.d[i] << 8) & 0xff0000) | (a.d[i] << 24);
    }
    if (!n.d[0] || !(n.d[0] & 1)) {
        qemu_log_mask(LOG_GUEST_ERROR, "ch-rsa: invalid modulus\n");
        return;
    }
    {
        uint32_t n0inv = ch_bn_n0inv(n.d[0]);
        unsigned bits = nbytes * 8;
        /* R = 2^(32s) mod n, R2 = 2^(64s) mod n by repeated doubling */
        memset(&acc, 0, sizeof(acc));
        acc.d[0] = 1;
        for (i = 0; i < 32 * s; i++) {
            ch_bn_dbl_mod(&acc, &n, s);
        }
        r2 = acc;
        for (i = 0; i < 32 * s; i++) {
            ch_bn_dbl_mod(&r2, &n, s);
        }
        memset(&base, 0, sizeof(base));
        ch_bn_mont_mul(&base, &a, &r2, &n, n0inv, s);
        /* acc currently = R mod n = Montgomery form of 1 */
        for (i = bits; i-- > 0;) {
            ch_bn_mont_mul(&acc, &acc, &acc, &n, n0inv, s);
            if ((ch_rsa_ram[i >> 5] >> (i & 31)) & 1) {
                ch_bn_mont_mul(&acc, &acc, &base, &n, n0inv, s);
            }
        }
        memset(&one, 0, sizeof(one));
        one.d[0] = 1;
        ch_bn_mont_mul(&acc, &acc, &one, &n, n0inv, s);
    }
    memset(ch_rsa_ram + 0xc0, 0, s * sizeof(uint32_t));
    memcpy(ch_rsa_ram + 0xc0, acc.d, s * sizeof(uint32_t));
    regs[CH_RSA_STAT] = regs[CH_RSA_STAT + 1] = 0;
    /* EXP_START is a strobe on hardware: clear it so the next
     * read-modify-write by the firmware produces a new rising edge. */
    regs[CH_RSA_INT_EXP] &= ~1;
    {
        char zhex[600];
        unsigned zi;
        for (zi = 0; zi < s && zi < 64; zi++) {
            snprintf(zhex + zi * 8, 9, "%08x", acc.d[zi]);
        }
        qemu_log_mask(LOG_UNIMP, "ch-rsa: Z limbs=%s\n", zhex);
        for (zi = 0; zi < s && zi < 64; zi++) {
            snprintf(zhex + zi * 8, 9, "%08x", ch_rsa_ram[0x80 + zi]);
        }
        qemu_log_mask(LOG_UNIMP, "ch-rsa: A limbs=%s\n", zhex);
    }
    qemu_log_mask(LOG_UNIMP, "ch-rsa: EXP done s=%u ctrl=0x%04x\n",
                  s, ch_fcie_reg(regs, CH_RSA_CTRL));
}

void ch_rsa_reset(uint8_t *regs)
{
    memset(ch_rsa_ram, 0, sizeof(ch_rsa_ram));
    ch_rsa_ind_ptr = 0;
    ch_rsa_ind_d0 = 0;
    ch_rsa_ind_armed = ch_rsa_ind_d0_v = false;
    regs[CH_RSA_STAT] = regs[CH_RSA_STAT + 1] = 0;
    regs[CH_RSA_INT_EXP] &= ~1;
}
