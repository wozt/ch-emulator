/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Initial M7322 graphics engine model.
 *
 * GE is a command-queue based 2D raster engine. The model currently executes
 * the register-programmed rectangle fill and bitblt primitives synchronously.
 * It implements the pixel formats and nearest-neighbour scaling needed by the
 * U-Boot bootlogo path (YUV422 JPEG decoder output into an ARGB8888 GOP
 * framebuffer). ROP2/alpha/color-key/rotation, line/trapezoid primitives and
 * virtual command queues are future work.
 */
#include "ch_emulator.h"

#define CH_GE0_BASE 0x205000
#define CH_GE1_BASE 0x220e00
#define CH_GE_REG(x) ((x) * 4)

#define GE_EN              CH_GE_REG(0x00)
#define GE_STAT            CH_GE_REG(0x07)
#define GE_YUV_MODE        CH_GE_REG(0x1f)
#define GE_SRC_BASE_L      CH_GE_REG(0x20)
#define GE_DST_BASE_L      CH_GE_REG(0x26)
#define GE_SRC_PITCH       CH_GE_REG(0x30)
#define GE_DST_PITCH       CH_GE_REG(0x33)
#define GE_FMT             CH_GE_REG(0x34)
#define GE_CMD             CH_GE_REG(0x60)
#define GE_PRIM_V0_X       CH_GE_REG(0x68)
#define GE_PRIM_V0_Y       CH_GE_REG(0x69)
#define GE_PRIM_V1_X       CH_GE_REG(0x6a)
#define GE_PRIM_V1_Y       CH_GE_REG(0x6b)
#define GE_PRIM_V2_X       CH_GE_REG(0x6c)
#define GE_PRIM_V2_Y       CH_GE_REG(0x6d)
#define GE_BLT_SRC_W       CH_GE_REG(0x6e)
#define GE_BLT_SRC_H       CH_GE_REG(0x6f)
#define GE_PRIM_C_L        CH_GE_REG(0x70)
#define GE_PRIM_C_H        CH_GE_REG(0x71)

#define GE_PRIM_RECT       0x3
#define GE_PRIM_BITBLT     0x4

#define GE_FMT_RGB565      0x8
#define GE_FMT_YUV422      0xe
#define GE_FMT_ARGB8888    0xf

#define MIU0_BUS_BASE 0x20000000ULL
#define MIU1_BUS_BASE 0xa0000000ULL

static uint16_t ge_r16(const uint8_t *regs, uint32_t addr)
{
    return (uint16_t)regs[addr] | ((uint16_t)regs[addr + 1] << 8);
}

static void ge_w16(uint8_t *regs, uint32_t addr, uint16_t value)
{
    regs[addr] = value;
    regs[addr + 1] = value >> 8;
}

static uint32_t ge_addr32(const uint8_t *regs, uint32_t base, uint32_t low)
{
    uint32_t lo = ge_r16(regs, base + low);
    uint32_t hi = ge_r16(regs, base + low + 4);
    bool miu1 = hi & 0x8000;
    uint32_t a = (lo | ((hi & 0x7fff) << 16));
    return (uint32_t)((miu1 ? MIU1_BUS_BASE : MIU0_BUS_BASE) + a);
}

static bool ge_rw(hwaddr addr, void *buf, hwaddr len, bool write)
{
    return len == 0 || address_space_rw(&address_space_memory, addr,
                                        MEMTXATTRS_UNSPECIFIED, buf, len,
                                        write) == MEMTX_OK;
}

static uint8_t ge_clip(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static void ge_yuv_rgb(unsigned y, unsigned cb, unsigned cr,
                       uint8_t *r, uint8_t *g, uint8_t *b)
{
    /* JPEG/MStar graphics use full-range BT.601 for this boot path. */
    int yy = (int)y;
    int u = (int)cb - 128;
    int v = (int)cr - 128;
    *r = ge_clip(yy + ((359 * v) >> 8));
    *g = ge_clip(yy - ((88 * u + 183 * v) >> 8));
    *b = ge_clip(yy + ((454 * u) >> 8));
}

/* Decode one pair of packed-YUV pixels according to the MStar byte-order
 * names/comments in GE_YUV_MODE. Returns Y0,Cb,Cr,Y1. */
static void ge_yuv_pair(const uint8_t *p, unsigned order,
                        unsigned *y0, unsigned *cb, unsigned *cr, unsigned *y1)
{
    switch (order & 3) {
    case 0: /* YVYU: Cb Y1 Cr Y0 */
        *cb = p[0]; *y1 = p[1]; *cr = p[2]; *y0 = p[3]; break;
    case 1: /* YUYV: Cr Y1 Cb Y0 */
        *cr = p[0]; *y1 = p[1]; *cb = p[2]; *y0 = p[3]; break;
    case 2: /* VYUY: Y1 Cb Y0 Cr */
        *y1 = p[0]; *cb = p[1]; *y0 = p[2]; *cr = p[3]; break;
    default: /* UYVY: Y1 Cr Y0 Cb */
        *y1 = p[0]; *cr = p[1]; *y0 = p[2]; *cb = p[3]; break;
    }
}

static uint32_t ge_src_argb(const uint8_t *src, uint32_t pitch, unsigned fmt,
                            unsigned yuv_order, unsigned x, unsigned y)
{
    const uint8_t *row = src + (size_t)y * pitch;
    uint8_t r = 0, g = 0, b = 0;

    if (fmt == GE_FMT_ARGB8888) {
        const uint8_t *p = row + x * 4;
        return 0xff000000u | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
    }
    if (fmt == GE_FMT_RGB565) {
        uint16_t v = row[x * 2] | ((uint16_t)row[x * 2 + 1] << 8);
        r = ((v >> 11) & 31) * 255 / 31;
        g = ((v >> 5) & 63) * 255 / 63;
        b = (v & 31) * 255 / 31;
        return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
    if (fmt == GE_FMT_YUV422) {
        const uint8_t *p = row + (x & ~1U) * 2;
        unsigned y0, cb, cr, y1, yy;
        ge_yuv_pair(p, yuv_order, &y0, &cb, &cr, &y1);
        yy = (x & 1) ? y1 : y0;
        ge_yuv_rgb(yy, cb, cr, &r, &g, &b);
        return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
    return 0xff000000u;
}

static void ge_store_argb(uint8_t *dst, uint32_t pitch, unsigned fmt,
                          unsigned x, unsigned y, uint32_t argb)
{
    uint8_t *row = dst + (size_t)y * pitch;
    if (fmt == GE_FMT_ARGB8888) {
        uint8_t *p = row + x * 4;
        p[0] = argb;
        p[1] = argb >> 8;
        p[2] = argb >> 16;
        p[3] = argb >> 24;
    } else if (fmt == GE_FMT_RGB565) {
        unsigned r = (argb >> 16) & 0xff;
        unsigned g = (argb >> 8) & 0xff;
        unsigned b = argb & 0xff;
        uint16_t v = ((r * 31 / 255) << 11) | ((g * 63 / 255) << 5) |
                     (b * 31 / 255);
        row[x * 2] = v;
        row[x * 2 + 1] = v >> 8;
    } else if (fmt == GE_FMT_YUV422) {
        /* Chroma-preserving packed 4:2:2 output is not needed by bootlogo;
         * write neutral chroma and a crude RGB-to-Y luma. */
        unsigned r = (argb >> 16) & 0xff, g = (argb >> 8) & 0xff;
        unsigned b = argb & 0xff;
        uint8_t *p = row + (x & ~1U) * 2;
        unsigned yy = (77 * r + 150 * g + 29 * b) >> 8;
        int cb = 128 + ((-43 * (int)r - 85 * (int)g + 128 * (int)b) >> 8);
        int cr = 128 + ((128 * (int)r - 107 * (int)g - 21 * (int)b) >> 8);
        cb = cb < 0 ? 0 : (cb > 255 ? 255 : cb);
        cr = cr < 0 ? 0 : (cr > 255 ? 255 : cr);
        /* Emit GE YUV422 destination order 1 (Cr Y1 Cb Y0), selected by
         * the observed bootlogo GE_YUV_MODE=0x44. Per-pixel chroma is a
         * point-sampled approximation until pair averaging is implemented. */
        if (x & 1) {
            p[1] = yy;
        } else {
            p[3] = yy;
        }
        p[0] = cr;
        p[2] = cb;
    }
}

static void ge_bitblt(uint8_t *regs, uint32_t base)
{
    uint32_t srca = ge_addr32(regs, base, GE_SRC_BASE_L);
    uint32_t dsta = ge_addr32(regs, base, GE_DST_BASE_L);
    uint32_t spit = ge_r16(regs, base + GE_SRC_PITCH);
    uint32_t dpit = ge_r16(regs, base + GE_DST_PITCH);
    uint16_t fmtreg = ge_r16(regs, base + GE_FMT);
    unsigned sfmt = fmtreg & 0x1f;
    unsigned dfmt = (fmtreg >> 8) & 0x1f;
    unsigned yuv_order = (ge_r16(regs, base + GE_YUV_MODE) >> 4) & 3;
    int dx = ge_r16(regs, base + GE_PRIM_V0_X);
    int dy = ge_r16(regs, base + GE_PRIM_V0_Y);
    int dw = ge_r16(regs, base + GE_PRIM_V1_X) - dx + 1;
    int dh = ge_r16(regs, base + GE_PRIM_V1_Y) - dy + 1;
    int sx0 = ge_r16(regs, base + GE_PRIM_V2_X);
    int sy0 = ge_r16(regs, base + GE_PRIM_V2_Y);
    int sw = ge_r16(regs, base + GE_BLT_SRC_W);
    int sh = ge_r16(regs, base + GE_BLT_SRC_H);
    size_t slen, dlen;
    uint8_t *src, *dst;

    if (dx < 0 || dy < 0 || dw <= 0 || dh <= 0 || !spit || !dpit ||
        dw > 8192 || dh > 8192) {
        return;
    }
    if (!sw) {
        sw = dw;
    }
    if (!sh) {
        sh = dh;
    }
    if (sw <= 0 || sh <= 0 || sw > 8192 || sh > 8192 ||
        sx0 < 0 || sy0 < 0) {
        return;
    }

    slen = (size_t)(sy0 + sh) * spit;
    dlen = (size_t)(dy + dh) * dpit;
    if (!slen || !dlen || slen > 96U * 1024U * 1024U ||
        dlen > 96U * 1024U * 1024U) {
        return;
    }
    src = g_malloc(slen);
    dst = g_malloc(dlen);
    if (ge_rw(srca, src, slen, false) && ge_rw(dsta, dst, dlen, false)) {
        for (int y = 0; y < dh; y++) {
            int sy = sy0 + (int)(((int64_t)y * sh) / dh);
            for (int x = 0; x < dw; x++) {
                int sx = sx0 + (int)(((int64_t)x * sw) / dw);
                uint32_t p = ge_src_argb(src, spit, sfmt, yuv_order, sx, sy);
                ge_store_argb(dst, dpit, dfmt, dx + x, dy + y, p);
            }
        }
        if (!ge_rw(dsta, dst, dlen, true)) {
            qemu_log_mask(LOG_GUEST_ERROR, "ch-ge: bitblt dst write failed\n");
        }
        qemu_log_mask(LOG_UNIMP,
                      "ch-ge: bitblt src=0x%x dst=0x%x %dx%d->%dx%d fmt %x>%x\n",
                      srca, dsta, sw, sh, dw, dh, sfmt, dfmt);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ch-ge: bitblt memory failed src=0x%x dst=0x%x\n",
                      srca, dsta);
    }
    g_free(src);
    g_free(dst);
}

static void ge_rectfill(uint8_t *regs, uint32_t base)
{
    uint32_t dsta = ge_addr32(regs, base, GE_DST_BASE_L);
    uint32_t dpit = ge_r16(regs, base + GE_DST_PITCH);
    uint16_t fmtreg = ge_r16(regs, base + GE_FMT);
    unsigned dfmt = (fmtreg >> 8) & 0x1f;
    int dx = ge_r16(regs, base + GE_PRIM_V0_X);
    int dy = ge_r16(regs, base + GE_PRIM_V0_Y);
    int dw = ge_r16(regs, base + GE_PRIM_V1_X) - dx + 1;
    int dh = ge_r16(regs, base + GE_PRIM_V1_Y) - dy + 1;
    uint32_t color = ge_r16(regs, base + GE_PRIM_C_L) |
                     ((uint32_t)ge_r16(regs, base + GE_PRIM_C_H) << 16);
    size_t len;
    uint8_t *dst;

    if (dx < 0 || dy < 0 || dw <= 0 || dh <= 0 || !dpit ||
        dw > 8192 || dh > 8192) {
        return;
    }
    len = (size_t)(dy + dh) * dpit;
    dst = g_malloc(len);
    if (ge_rw(dsta, dst, len, false)) {
        for (int y = 0; y < dh; y++) {
            for (int x = 0; x < dw; x++) {
                ge_store_argb(dst, dpit, dfmt, dx + x, dy + y, color);
            }
        }
        ge_rw(dsta, dst, len, true);
        qemu_log_mask(LOG_UNIMP, "ch-ge: rect dst=0x%x %dx%d color=0x%x\n",
                      dsta, dw, dh, color);
    }
    g_free(dst);
}

static void ge_execute(uint8_t *regs, uint32_t base)
{
    unsigned prim = (ge_r16(regs, base + GE_CMD) >> 4) & 7;

    if (prim == GE_PRIM_BITBLT) {
        ge_bitblt(regs, base);
    } else if (prim == GE_PRIM_RECT) {
        ge_rectfill(regs, base);
    }
    /* Synchronous completion: idle busy bit and free command queues. */
    ge_w16(regs, base + GE_STAT, (8U << 11) | (16U << 3));
}

void ch_ge_write(uint8_t *regs, hwaddr offset, uint64_t value,
                 unsigned size)
{
    static const uint32_t bases[] = { CH_GE0_BASE, CH_GE1_BASE };

    for (size_t b = 0; b < ARRAY_SIZE(bases); b++) {
        uint32_t base = bases[b];
        uint32_t cmd = base + GE_CMD;
        if (offset <= cmd + 1 && offset + size > cmd &&
            (ge_r16(regs, cmd) & 0x70)) {
            ge_execute(regs, base);
        }
    }
    (void)value;
}

void ch_ge_reset(void)
{
}
