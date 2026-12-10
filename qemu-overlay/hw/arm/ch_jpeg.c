/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Progressive M7322 NJPD bootlogo decoder model.
 *
 * The real NJPD is a memory-to-memory JPEG decoder. Its driver pre-parses
 * JPEG headers, programs ring-buffer/table/output addresses in 16-bit RIU
 * lanes, starts the engine through the write-one-clear command register and
 * polls IRQ_FINAL_S. This model preserves that transport contract and uses
 * the host libjpeg decoder for the compressed scan. It currently implements
 * the baseline full-frame YUYV output needed by U-Boot's bootlogo path; ROI,
 * downscaling, progressive JPEG multi-pass signalling and exact hardware
 * padding/artefacts are future work.
 */
#include "ch_emulator.h"

#include <setjmp.h>
#include <stdio.h>
#include <jpeglib.h>

/* Byte offsets in the non-PM RIU backing store. On M7322 the observable
 * engine used by U-Boot is the second NJPD bank (logical RIU 0x123200). */
#define CH_NJPD0_BASE 0x246200
#define CH_NJPD1_BASE 0x246400
#define CH_NJPD_SIZE  0x200

/* NJPD register indexes are multiplied by four to obtain byte offsets. */
#define NJPD_OFF(x) ((x) * 4)
#define NJPD_GLOBAL0        NJPD_OFF(0x00)
#define NJPD_PITCH_WIDTH    NJPD_OFF(0x03)
#define NJPD_WRITE_ONE_CLR  NJPD_OFF(0x08)
#define NJPD_IMG_HSIZE      NJPD_OFF(0x06)
#define NJPD_IMG_VSIZE      NJPD_OFF(0x07)
#define NJPD_READ_START_L   NJPD_OFF(0x10)
#define NJPD_READ_START_H   NJPD_OFF(0x11)
#define NJPD_BUF0_START_L   NJPD_OFF(0x12)
#define NJPD_BUF0_START_H   NJPD_OFF(0x13)
#define NJPD_BUF0_END_L     NJPD_OFF(0x14)
#define NJPD_BUF0_END_H     NJPD_OFF(0x15)
#define NJPD_BUF1_START_L   NJPD_OFF(0x16)
#define NJPD_BUF1_START_H   NJPD_OFF(0x17)
#define NJPD_BUF1_END_L     NJPD_OFF(0x18)
#define NJPD_BUF1_END_H     NJPD_OFF(0x19)
#define NJPD_WRITE_START_L  NJPD_OFF(0x1a)
#define NJPD_WRITE_START_H  NJPD_OFF(0x1b)
#define NJPD_WRITE_PTR_L    NJPD_OFF(0x1c)
#define NJPD_WRITE_PTR_H    NJPD_OFF(0x1d)
#define NJPD_IRQ_CLEAR      NJPD_OFF(0x29)
#define NJPD_IRQ_MASK       NJPD_OFF(0x2b)
#define NJPD_IRQ_FINAL      NJPD_OFF(0x2c)
#define NJPD_IRQ_RAW        NJPD_OFF(0x2d)

#define NJPD_EVENT_DECODE_DONE 0x0001
#define NJPD_EVENT_ERROR_MASK  0x0a3e

#define MIU0_BUS_BASE 0x20000000ULL
#define MIU1_BUS_BASE 0xa0000000ULL
#define CH_NJPD_MAX_INPUT (8U * 1024U * 1024U)

typedef struct ChJpegError {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
} ChJpegError;

static void ch_jpeg_error_exit(j_common_ptr cinfo)
{
    ChJpegError *err = (ChJpegError *)cinfo->err;
    longjmp(err->jump, 1);
}

static uint16_t ch_njpd_r16(const uint8_t *regs, uint32_t addr)
{
    return (uint16_t)regs[addr] | ((uint16_t)regs[addr + 1] << 8);
}

static void ch_njpd_w16(uint8_t *regs, uint32_t addr, uint16_t value)
{
    regs[addr] = value;
    regs[addr + 1] = value >> 8;
}

static uint32_t ch_njpd_r32pair(const uint8_t *regs, uint32_t base,
                                uint32_t low_reg)
{
    return (uint32_t)ch_njpd_r16(regs, base + low_reg) |
           ((uint32_t)ch_njpd_r16(regs, base + low_reg + 4) << 16);
}

static void ch_njpd_w32pair(uint8_t *regs, uint32_t base,
                            uint32_t low_reg, uint32_t value)
{
    ch_njpd_w16(regs, base + low_reg, value);
    ch_njpd_w16(regs, base + low_reg + 4, value >> 16);
}

static hwaddr ch_njpd_bus_addr(uint32_t miu_addr)
{
    /* NJPD addresses are post-MIU-offset byte addresses. The bootlogo
     * allocations observed on M7322 live in MIU0. MIU1 selection is encoded
     * in global/MIu client bits and will be modelled when observed. */
    return MIU0_BUS_BASE + miu_addr;
}

static bool ch_guest_read(hwaddr addr, void *buf, hwaddr len)
{
    return address_space_rw(&address_space_memory, addr,
                            MEMTXATTRS_UNSPECIFIED, buf, len, false) == MEMTX_OK;
}

static bool ch_guest_write(hwaddr addr, void *buf, hwaddr len)
{
    return address_space_rw(&address_space_memory, addr,
                            MEMTXATTRS_UNSPECIFIED, buf, len, true) == MEMTX_OK;
}

static size_t ch_njpd_read_stream(uint8_t *regs, uint32_t base,
                                  uint8_t **out)
{
    uint32_t b0s = ch_njpd_r32pair(regs, base, NJPD_BUF0_START_L);
    uint32_t b0e = ch_njpd_r32pair(regs, base, NJPD_BUF0_END_L);
    uint32_t b1s = ch_njpd_r32pair(regs, base, NJPD_BUF1_START_L);
    uint32_t b1e = ch_njpd_r32pair(regs, base, NJPD_BUF1_END_L);
    uint64_t len0 = b0e >= b0s ? (uint64_t)b0e - b0s + 1 : 0;
    uint64_t len1 = b1e >= b1s ? (uint64_t)b1e - b1s + 1 : 0;
    uint64_t total = len0 + len1;
    uint8_t *buf;
    size_t eoi = 0;

    if (!total || total > CH_NJPD_MAX_INPUT) {
        return 0;
    }
    buf = g_malloc(total);
    if ((len0 && !ch_guest_read(ch_njpd_bus_addr(b0s), buf, len0)) ||
        (len1 && !ch_guest_read(ch_njpd_bus_addr(b1s), buf + len0, len1))) {
        g_free(buf);
        return 0;
    }

    /* The ring normally contains one complete JPEG followed by zero-filled
     * slack. Find EOI rather than making libjpeg consume ring padding. FF D9
     * cannot occur as byte-stuffed entropy data (those bytes are FF 00). */
    for (size_t i = 0; i + 1 < total; i++) {
        if (buf[i] == 0xff && buf[i + 1] == 0xd9) {
            eoi = i + 2;
        }
    }
    if (!eoi) {
        g_free(buf);
        return 0;
    }
    *out = buf;
    return eoi;
}

static unsigned ch_align(unsigned value, unsigned unit)
{
    return (value + unit - 1) & ~(unit - 1);
}

static bool ch_njpd_decode_to_yuyv(const uint8_t *jpeg, size_t jpeg_len,
                                   uint8_t **out, size_t *out_len,
                                   unsigned *out_w, unsigned *out_h)
{
    struct jpeg_decompress_struct cinfo;
    ChJpegError jerr;
    uint8_t *pixels = NULL;
    size_t pixels_len = 0;
    bool ok = false;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = ch_jpeg_error_exit;
    if (setjmp(jerr.jump)) {
        goto done;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, (const unsigned char *)jpeg, jpeg_len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        goto done;
    }
    cinfo.out_color_space = JCS_YCbCr;
    cinfo.do_fancy_upsampling = FALSE;
    if (!jpeg_start_decompress(&cinfo)) {
        goto done;
    }

    unsigned width = cinfo.output_width;
    unsigned height = cinfo.output_height;
    unsigned hsamp = cinfo.comp_info ? cinfo.comp_info[0].h_samp_factor : 2;
    unsigned vsamp = cinfo.comp_info ? cinfo.comp_info[0].v_samp_factor : 2;
    unsigned awidth = ch_align(width, (unsigned)hsamp * 8);
    unsigned aheight = ch_align(height, (unsigned)vsamp * 8);

    if (!width || !height || width > 8192 || height > 8192 ||
        awidth > 8192 || aheight > 8192) {
        goto done;
    }
    pixels_len = (size_t)awidth * aheight * 2;
    pixels = g_malloc0(pixels_len);

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW rows[1];
        uint8_t *rgbrow = g_malloc(width * 3);
        unsigned y = cinfo.output_scanline;
        rows[0] = rgbrow;
        if (jpeg_read_scanlines(&cinfo, rows, 1) != 1) {
            g_free(rgbrow);
            goto done;
        }
        if (y < aheight) {
            uint8_t *dst = pixels + (size_t)y * awidth * 2;
            for (unsigned x = 0; x < awidth; x += 2) {
                unsigned x0 = MIN(x, width - 1);
                unsigned x1 = MIN(x + 1, width - 1);
                uint8_t y0 = rgbrow[x0 * 3];
                uint8_t cb0 = rgbrow[x0 * 3 + 1];
                uint8_t cr0 = rgbrow[x0 * 3 + 2];
                uint8_t y1 = rgbrow[x1 * 3];
                uint8_t cb1 = rgbrow[x1 * 3 + 1];
                uint8_t cr1 = rgbrow[x1 * 3 + 2];
                dst[x * 2] = (uint8_t)((cb0 + cb1) / 2);
                dst[x * 2 + 1] = y1;
                dst[x * 2 + 2] = (uint8_t)((cr0 + cr1) / 2);
                dst[x * 2 + 3] = y0;
            }
        }
        g_free(rgbrow);
    }
    jpeg_finish_decompress(&cinfo);

    *out = pixels;
    *out_len = pixels_len;
    *out_w = awidth;
    *out_h = aheight;
    pixels = NULL;
    ok = true;

done:
    jpeg_destroy_decompress(&cinfo);
    g_free(pixels);
    return ok;
}

static void ch_njpd_decode(uint8_t *regs, uint32_t base)
{
    uint8_t *jpeg = NULL;
    uint8_t *pixels = NULL;
    size_t jpeg_len, pixels_len = 0;
    unsigned width = 0, height = 0;
    uint32_t write_miu = ch_njpd_r32pair(regs, base, NJPD_WRITE_START_L);
    hwaddr write_bus = ch_njpd_bus_addr(write_miu);

    jpeg_len = ch_njpd_read_stream(regs, base, &jpeg);
    qemu_log_mask(LOG_UNIMP,
                  "ch-njpd: decode start base=0x%x jpeg=%zu write=0x%x\n",
                  base, jpeg_len, write_miu);
    if (jpeg_len &&
        ch_njpd_decode_to_yuyv(jpeg, jpeg_len, &pixels, &pixels_len,
                               &width, &height) &&
        ch_guest_write(write_bus, pixels, pixels_len)) {
        uint32_t written = write_miu + pixels_len;
        ch_njpd_w32pair(regs, base, NJPD_WRITE_PTR_L, written);
        ch_njpd_w16(regs, base + NJPD_IMG_HSIZE, width);
        ch_njpd_w16(regs, base + NJPD_IMG_VSIZE, height);
        ch_njpd_w16(regs, base + NJPD_IRQ_FINAL, NJPD_EVENT_DECODE_DONE);
        ch_njpd_w16(regs, base + NJPD_IRQ_RAW, NJPD_EVENT_DECODE_DONE);
        qemu_log_mask(LOG_UNIMP,
                      "ch-njpd: decode done %ux%u bytes=%zu end=0x%x\n",
                      width, height, pixels_len, written);
    } else {
        ch_njpd_w16(regs, base + NJPD_IRQ_FINAL, NJPD_EVENT_ERROR_MASK);
        ch_njpd_w16(regs, base + NJPD_IRQ_RAW, NJPD_EVENT_ERROR_MASK);
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-njpd: decode failed jpeg=%zu write=0x%x\n",
                      jpeg_len, write_miu);
    }
    g_free(jpeg);
    g_free(pixels);
}

void ch_jpeg_write(uint8_t *regs, hwaddr offset, uint64_t value,
                   unsigned size)
{
    static const uint32_t bases[] = { CH_NJPD0_BASE, CH_NJPD1_BASE };

    for (size_t b = 0; b < ARRAY_SIZE(bases); b++) {
        uint32_t base = bases[b];
        uint32_t irq_clear = base + NJPD_IRQ_CLEAR;
        uint32_t trigger = base + NJPD_WRITE_ONE_CLR;

        if (offset < irq_clear + 2 && offset + size > irq_clear) {
            uint16_t clear = ch_njpd_r16(regs, irq_clear);
            uint16_t final = ch_njpd_r16(regs, base + NJPD_IRQ_FINAL);
            uint16_t raw = ch_njpd_r16(regs, base + NJPD_IRQ_RAW);
            ch_njpd_w16(regs, base + NJPD_IRQ_FINAL, final & ~clear);
            ch_njpd_w16(regs, base + NJPD_IRQ_RAW, raw & ~clear);
        }
        if (offset <= trigger && offset + size > trigger &&
            (ch_njpd_r16(regs, trigger) & NJPD_EVENT_DECODE_DONE)) {
            ch_njpd_decode(regs, base);
        }
    }
    (void)value;
}

void ch_jpeg_reset(void)
{
}
