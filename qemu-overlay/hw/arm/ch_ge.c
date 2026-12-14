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

#define CH_GE_REG(x) ((x) * 4)

#define GE_EN              CH_GE_REG(0x00)
#define GE_STAT            CH_GE_REG(0x07)
#define GE_ROP2            CH_GE_REG(0x10)
#define GE_BLEND           CH_GE_REG(0x11)
#define GE_ALPHA           CH_GE_REG(0x12)
#define GE_ALPHA_CONST     CH_GE_REG(0x13)
#define GE_DFB_BLD_OP      CH_GE_REG(0x2a)
#define GE_DFB_BLD_FLAGS   CH_GE_REG(0x2b)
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

#define GE_KERNEL_PROTECT_START (MIU0_BUS_BASE + 0x200000ULL)
#define GE_KERNEL_PROTECT_END   (MIU0_BUS_BASE + 0xc00000ULL)

static bool ge_rw(hwaddr addr, void *buf, hwaddr len, bool write)
{
    /* The stock uncompressed kernel is loaded at MIU0+2MiB and occupies
     * roughly the next 9MiB. On real hardware a DMA client must never be
     * able to overwrite that image; the firmware memory allocator places
     * graphics surfaces in reserved holes outside the kernel text. The
     * userspace boot path can otherwise program a full-screen clear at MIU
     * offset zero whose pitch makes it overlap and destroy the kernel.
     * Treat writes intersecting the kernel-image window as blocked by the
     * MIU firewall. Reads are left untouched. */
    if (write && len) {
        hwaddr end = addr + len - 1;
        if (end >= addr && addr < GE_KERNEL_PROTECT_END &&
            end >= GE_KERNEL_PROTECT_START) {
            qemu_log_mask(LOG_UNIMP,
                          "ch-ge0: blocked kernel-overlap write addr=0x%llx len=0x%llx\n",
                          (unsigned long long)addr,
                          (unsigned long long)len);
            return true;
        }
    }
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
        return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
               ((uint32_t)p[1] << 8) | p[0];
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

static bool ge_rw_iova(hwaddr addr, void *buf, hwaddr len, bool write);

#define GE_EN_BLEND_BIT      0x0004
#define GE_EN_DFB_BLD_BIT    0x0400
#define GE_DFB_FLAG_COLORALPHA   0x01
#define GE_DFB_FLAG_ALPHACHANNEL 0x02
#define GE_DFB_FLAG_COLORIZE     0x04
#define GE_DFB_FLAG_XOR          0x40

static unsigned ge_bld_factor(unsigned op, unsigned sc, unsigned dc,
                              unsigned sa, unsigned da)
{
    switch (op & 0xf) {
    case 0: /* ZERO */
        return 0;
    case 1: /* ONE */
        return 255;
    case 2: /* SRCCOLOR */
        return sc;
    case 3: /* INVSRCCOLOR */
        return 255 - sc;
    case 4: /* SRCALPHA */
        return sa;
    case 5: /* INVSRCALPHA */
        return 255 - sa;
    case 6: /* DESTALPHA */
        return da;
    case 7: /* INVDESTALPHA */
        return 255 - da;
    case 8: /* DESTCOLOR */
        return dc;
    case 9: /* INVDESTCOLOR */
        return 255 - dc;
    case 10: /* SRCALPHASAT */
        return MIN(sa, 255 - da);
    default:
        return 255;
    }
}

static unsigned ge_bld_channel(unsigned sc, unsigned dc, unsigned sa,
                               unsigned da, unsigned srcop, unsigned dstop)
{
    unsigned fs = ge_bld_factor(srcop, sc, dc, sa, da);
    unsigned fd = ge_bld_factor(dstop, sc, dc, sa, da);
    return MIN(255, (sc * fs + dc * fd + 127) / 255);
}

/* Apply the DirectFB-style blending pair exposed by MStar GE. The firmware
 * primarily uses three pairs: ONE/ZERO (copy), SRCALPHA/INVSRCALPHA
 * (straight-alpha source-over), and ONE/INVSRCALPHA (premultiplied
 * source-over). The factor evaluation is generic so less frequent pairs keep
 * a sane approximation instead of silently becoming copies. */
static uint32_t ge_apply_raster(uint8_t *regs, uint32_t base,
                                uint32_t src, uint32_t dst)
{
    uint16_t en = ge_r16(regs, base + GE_EN);
    uint16_t dfbop = ge_r16(regs, base + GE_DFB_BLD_OP);
    uint16_t flags = ge_r16(regs, base + GE_DFB_BLD_FLAGS) & 0xff;
    unsigned srcop = (dfbop >> 8) & 0xf;
    unsigned dstop = (dfbop >> 12) & 0xf;
    unsigned sa = (src >> 24) & 0xff;
    unsigned da = (dst >> 24) & 0xff;
    unsigned sr = (src >> 16) & 0xff;
    unsigned sg = (src >> 8) & 0xff;
    unsigned sb = src & 0xff;
    unsigned dr = (dst >> 16) & 0xff;
    unsigned dg = (dst >> 8) & 0xff;
    unsigned db = dst & 0xff;
    unsigned ca, cr, cg, cb, oa;

    if (!(en & GE_EN_DFB_BLD_BIT) || !(en & GE_EN_BLEND_BIT)) {
        return src;
    }

    ca = ge_r16(regs, base + GE_ALPHA_CONST) & 0xff;
    cb = (ge_r16(regs, base + GE_DFB_BLD_FLAGS) >> 8) & 0xff;
    cg = ge_r16(regs, base + CH_GE_REG(0x2c)) & 0xff;
    cr = (ge_r16(regs, base + CH_GE_REG(0x2c)) >> 8) & 0xff;

    if (!(flags & GE_DFB_FLAG_ALPHACHANNEL)) {
        sa = 0xff;
    }
    if (flags & GE_DFB_FLAG_COLORALPHA) {
        sa = (sa * ca + 127) / 255;
    }
    if (flags & GE_DFB_FLAG_COLORIZE) {
        sr = (sr * cr + 127) / 255;
        sg = (sg * cg + 127) / 255;
        sb = (sb * cb + 127) / 255;
    }

    if (flags & GE_DFB_FLAG_XOR) {
        return 0xff000000u |
               (((sr ^ dr) & 0xff) << 16) |
               (((sg ^ dg) & 0xff) << 8) |
               ((sb ^ db) & 0xff);
    }

    /* Alpha is not a colour channel in the usual DirectFB source-over cases:
     * straight and premultiplied alpha-over both converge to the normal
     * Porter-Duff coverage alpha. For the remaining factor pairs use the
     * generic factor equation as an approximation. */
    if ((srcop == 4 || srcop == 1) && dstop == 5) {
        oa = MIN(255, sa + (da * (255 - sa) + 127) / 255);
    } else {
        unsigned fa_s = srcop == 2 || srcop == 3 ? sa :
                        ge_bld_factor(srcop, sa, da, sa, da);
        unsigned fa_d = dstop == 2 || dstop == 3 ? da :
                        ge_bld_factor(dstop, sa, da, sa, da);
        oa = MIN(255, (sa * fa_s + da * fa_d + 127) / 255);
    }

    return (oa << 24) |
           (ge_bld_channel(sr, dr, sa, da, srcop, dstop) << 16) |
           (ge_bld_channel(sg, dg, sa, da, srcop, dstop) << 8) |
           ge_bld_channel(sb, db, sa, da, srcop, dstop);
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
    if (ge_rw_iova(srca, src, slen, false) && ge_rw_iova(dsta, dst, dlen, false)) {
        for (int y = 0; y < dh; y++) {
            int sy = sy0 + (int)(((int64_t)y * sh) / dh);
            for (int x = 0; x < dw; x++) {
                int sx = sx0 + (int)(((int64_t)x * sw) / dw);
                uint32_t p = ge_src_argb(src, spit, sfmt, yuv_order, sx, sy);
                uint32_t old = ge_src_argb(dst, dpit, dfmt, 0, dx + x, dy + y);
                p = ge_apply_raster(regs, base, p, old);
                ge_store_argb(dst, dpit, dfmt, dx + x, dy + y, p);
            }
        }
        if (!ge_rw_iova(dsta, dst, dlen, true)) {
            qemu_log_mask(LOG_GUEST_ERROR, "ch-ge: bitblt dst write failed\n");
        }
        qemu_log_mask(LOG_UNIMP,
                      "ch-ge%u: bitblt src=0x%x dst=0x%x sp=%u dp=%u %dx%d->%dx%d fmt %x>%x\n",
                      0,
                      srca, dsta, spit, dpit, sw, sh, dw, dh, sfmt, dfmt);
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
    if (ge_rw_iova(dsta, dst, len, false)) {
        for (int y = 0; y < dh; y++) {
            for (int x = 0; x < dw; x++) {
                uint32_t old = ge_src_argb(dst, dpit, dfmt, 0,
                                           dx + x, dy + y);
                uint32_t out = ge_apply_raster(regs, base, color, old);
                ge_store_argb(dst, dpit, dfmt, dx + x, dy + y, out);
            }
        }
        ge_rw_iova(dsta, dst, len, true);
        qemu_log_mask(LOG_UNIMP, "ch-ge%u: rect dst=0x%x pitch=%u %dx%d color=0x%x\n",
                      0, dsta, dpit, dw, dh, color);
    }
    g_free(dst);
}

static void ge_note_pipeline_state(uint8_t *regs, uint32_t base,
                                   unsigned prim)
{
    static GHashTable *seen;
    static GMutex seen_lock;
    uint16_t en = ge_r16(regs, base + GE_EN);
    uint16_t rop2 = ge_r16(regs, base + GE_ROP2);
    uint16_t blend = ge_r16(regs, base + GE_BLEND);
    uint16_t alpha = ge_r16(regs, base + GE_ALPHA);
    uint16_t aconst = ge_r16(regs, base + GE_ALPHA_CONST);
    uint16_t dfbop = ge_r16(regs, base + GE_DFB_BLD_OP);
    uint16_t dfbflags = ge_r16(regs, base + GE_DFB_BLD_FLAGS);
    char *key;

    /* Most stock operations are plain copies. Log each distinct raster
     * pipeline state once so unsupported modes can be implemented from
     * real firmware traffic instead of guessed register semantics. */
    if (!(en & 0x1fff) && !(rop2 & 0xf) && !(blend & 0xff0f) &&
        !(alpha & 0x1f00) && !(aconst & 0xff)) {
        return;
    }
    g_mutex_lock(&seen_lock);
    if (!seen) {
        seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    key = g_strdup_printf("%u:%x:%x:%x:%x:%x:%x:%x", prim, en, rop2,
                          blend, alpha, aconst, dfbop, dfbflags);
    if (g_hash_table_contains(seen, key)) {
        g_free(key);
    } else {
        g_hash_table_insert(seen, key, GINT_TO_POINTER(1));
        qemu_log_mask(LOG_UNIMP,
                      "ch-ge0: pipe prim=%u en=0x%x rop2=0x%x blend=0x%x alpha=0x%x aconst=0x%x dfbop=0x%x dfbflags=0x%x\n",
                      prim, en, rop2, blend, alpha, aconst, dfbop,
                      dfbflags);
    }
    g_mutex_unlock(&seen_lock);
}

static void ge_execute(uint8_t *regs, uint32_t base)
{
    static GMutex exec_lock;
    unsigned prim;

    /* The real engine consumes one command stream; concurrent vCPU writes
     * must not interleave two software raster operations. */
    g_mutex_lock(&exec_lock);
    prim = (ge_r16(regs, base + GE_CMD) >> 4) & 7;
    ge_note_pipeline_state(regs, base, prim);
    if (prim == GE_PRIM_BITBLT) {
        ge_bitblt(regs, base);
    } else if (prim == GE_PRIM_RECT) {
        ge_rectfill(regs, base);
    }
    /* Synchronous completion: idle busy bit and free command queues.
     * MHal_GFLIP_IsTagIDBack requires >= 16 free entries in BOTH the
     * CMDQ1 (bits 7:3) and CMDQ2 (bits 15:11) fields before treating a
     * flip tag as consumed. */
    ge_w16(regs, base + GE_STAT, (16U << 11) | (16U << 3));
    g_mutex_unlock(&exec_lock);
}

void ch_ge_write(uint8_t *regs, hwaddr offset, uint64_t value,
                 unsigned size)
{
    static const uint32_t bases[] = { CH_GE0_BASE };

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

void ch_mma_note_map(uint32_t pa_list_phys, uint32_t pa_list_len,
                     uint32_t va_out_phys);
void ch_mma_note_unmap(uint64_t iova);

/* ------------------------------------------------------------------------
 * MMA/IOVA translation.
 *
 * On real hardware the userspace graphics stack programs GE (and GOP) with
 * the low 32 bits of IOVAs allocated in the 0x2_00000000 window; a per-page
 * IOMMU in front of the MIU translates them to the scattered backing pages.
 * The page tables are maintained by the OP-TEE MMA trusted application and
 * their format is not public, so this model learns the mappings from the
 * OP-TEE shared-memory traffic instead: the kernel MMA driver hands the TA
 * a physical page list plus an output cell for the assigned IOVA. The SMC
 * hook records those buffers; the first DMA access to an unmapped IOVA
 * page resolves the record lazily (by then the TA has written the IOVA).
 * ------------------------------------------------------------------------ */

#define CH_MMA_MAX_RECS 64
#define CH_MMA_MAX_RANGES 256
#define CH_MMA_MAP_SIZE 16384 /* power-of-two open-addressing table */
#define CH_MMA_IOVA_BASE 0x200000000ULL

typedef struct ChMmaRec {
    uint32_t pa_list_phys;
    uint32_t pa_list_len;
    uint32_t va_out_phys;
    uint64_t initial_iova;
    int64_t entry_ns;
    uint32_t iova_page;
    uint32_t num_pages;
    bool used;
    bool resolved;
    /* Temp memrefs are reused by the kernel TEE glue. Snapshot the input
     * page list at SMC entry so later invocations cannot overwrite it. */
    uint8_t pa_list[1024];
} ChMmaRec;

typedef struct ChMmaRange {
    uint32_t iova_page;
    uint32_t num_pages;
    bool used;
} ChMmaRange;

static ChMmaRec ch_mma_recs[CH_MMA_MAX_RECS];
static ChMmaRange ch_mma_ranges[CH_MMA_MAX_RANGES];
static uint32_t ch_mma_map_key[CH_MMA_MAP_SIZE]; /* iova page index +1, 0=never used */
static uint64_t ch_mma_map_val[CH_MMA_MAP_SIZE]; /* bus phys page base */
static bool ch_mma_map_used[CH_MMA_MAP_SIZE];
static QEMUTimer *ch_mma_timer;
static void ch_mma_learn(void);
static void ch_mma_timer_cb(void *opaque);

static void ch_mma_timer_kick(void)
{
    if (!ch_mma_timer) {
        ch_mma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ch_mma_timer_cb, NULL);
    }
    /* Poll soon after the SMC entry. The OP-TEE invocation normally completes
     * before the next Linux ioctl; polling while records are unresolved avoids
     * depending on an exact emulation-time duration for the secure call. */
    timer_mod(ch_mma_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
}

static uint64_t ch_mem_rd64(uint32_t phys)
{
    uint64_t v = 0;
    address_space_rw(&address_space_memory, phys, MEMTXATTRS_UNSPECIFIED,
                     &v, sizeof(v), false);
    return v;
}

void ch_mma_note_map(uint32_t pa_list_phys, uint32_t pa_list_len,
                     uint32_t va_out_phys)
{
    int i;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t copy_len = MIN(pa_list_len,
                            (uint32_t)sizeof(ch_mma_recs[0].pa_list));
    uint8_t list_copy[sizeof(ch_mma_recs[0].pa_list)];

    cpu_physical_memory_read(pa_list_phys, list_copy, copy_len);
    /* OP-TEE may yield for RPC and be resumed with the same teesmc buffer.
     * Those resumes are separate SMC entries but one logical TA invocation. */
    for (i = 0; i < CH_MMA_MAX_RECS; i++) {
        ChMmaRec *rec = &ch_mma_recs[i];
        if (rec->used && rec->pa_list_phys == pa_list_phys &&
            rec->pa_list_len == copy_len && rec->va_out_phys == va_out_phys &&
            now - rec->entry_ns < 1000000 &&
            !memcmp(rec->pa_list, list_copy, copy_len)) {
            return;
        }
    }
    for (i = 0; i < CH_MMA_MAX_RECS; i++) {
        if (!ch_mma_recs[i].used) {
            ch_mma_recs[i] = (ChMmaRec){
                .pa_list_phys = pa_list_phys,
                .pa_list_len = copy_len,
                .va_out_phys = va_out_phys,
                .entry_ns = now,
                .used = true,
            };
            memcpy(ch_mma_recs[i].pa_list, list_copy, copy_len);
            ch_mma_recs[i].initial_iova = ch_mem_rd64(va_out_phys);
            qemu_log_mask(LOG_UNIMP,
                          "ch-mma: rec%d map pa_list=0x%x len=0x%x va_out=0x%x initial=0x%llx\n",
                          i, pa_list_phys, copy_len, va_out_phys,
                          (unsigned long long)ch_mma_recs[i].initial_iova);
            ch_mma_timer_kick();
            return;
        }
    }
}

static void ch_mma_note_range(uint32_t iova_page, uint32_t num_pages)
{
    int i, free_slot = -1;
    if (!num_pages) {
        return;
    }
    for (i = 0; i < CH_MMA_MAX_RANGES; i++) {
        if (ch_mma_ranges[i].used && ch_mma_ranges[i].iova_page == iova_page) {
            ch_mma_ranges[i].num_pages = num_pages;
            return;
        }
        if (!ch_mma_ranges[i].used && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        ch_mma_ranges[free_slot] = (ChMmaRange){
            .iova_page = iova_page,
            .num_pages = num_pages,
            .used = true,
        };
    }
}

void ch_mma_note_unmap(uint64_t iova)
{
    uint32_t base = (uint32_t)(iova & 0xffffffff) >> 12;
    uint32_t pages = 0;
    int i, r;

    for (r = 0; r < CH_MMA_MAX_RANGES; r++) {
        if (ch_mma_ranges[r].used && ch_mma_ranges[r].iova_page == base) {
            pages = MAX(pages, ch_mma_ranges[r].num_pages);
            ch_mma_ranges[r].used = false;
        }
    }
    if (!pages) {
        for (r = 0; r < CH_MMA_MAX_RECS; r++) {
            ChMmaRec *rec = &ch_mma_recs[r];
            if (rec->used && rec->resolved && rec->iova_page == base) {
                pages = MAX(pages, rec->num_pages);
            } else if (rec->used && !rec->resolved &&
                       ch_mem_rd64(rec->va_out_phys) == iova) {
                rec->used = false;
            }
        }
    }
    if (!pages) {
        pages = 1;
    }
    for (i = 0; i < CH_MMA_MAP_SIZE; i++) {
        uint32_t k = ch_mma_map_key[i];
        if (k && (k - 1) >= base && (k - 1) < base + pages) {
            ch_mma_map_used[i] = false;
        }
    }
    qemu_log_mask(LOG_UNIMP, "ch-mma: unmap iova=0x%llx pages=%u\n",
                  (unsigned long long)iova, pages);
}

static void ch_mma_insert(uint32_t iova_page, uint64_t phys)
{
    uint32_t h = (iova_page * 2654435761u) >> 18;
    int i;
    for (i = 0; i < 64; i++) {
        uint32_t slot = (h + i) & (CH_MMA_MAP_SIZE - 1);
        if (!ch_mma_map_used[slot] || ch_mma_map_key[slot] == iova_page + 1) {
            ch_mma_map_key[slot] = iova_page + 1;
            ch_mma_map_val[slot] = phys;
            ch_mma_map_used[slot] = true;
            return;
        }
    }
}

static int ch_mma_lookup(uint32_t iova_page, uint64_t *phys)
{
    uint32_t h = (iova_page * 2654435761u) >> 18;
    int i;
    for (i = 0; i < 64; i++) {
        uint32_t slot = (h + i) & (CH_MMA_MAP_SIZE - 1);
        if (!ch_mma_map_key[slot]) {
            return 0;
        }
        if (ch_mma_map_used[slot] && ch_mma_map_key[slot] == iova_page + 1) {
            *phys = ch_mma_map_val[slot];
            return 1;
        }
    }
    return 0;
}

static void ch_mma_learn(void)
{
    int r;
    for (r = 0; r < CH_MMA_MAX_RECS; r++) {
        ChMmaRec *rec = &ch_mma_recs[r];
        uint64_t iova, pa;
        uint64_t learned = 0;
        uint32_t low, off, total;
        if (!rec->used || rec->resolved) {
            continue;
        }
        iova = ch_mem_rd64(rec->va_out_phys);
        if (iova == rec->initial_iova) {
            if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - rec->entry_ns <
                100000000) {
                continue;
            }
            rec->resolved = true;
            rec->used = false;
            qemu_log_mask(LOG_UNIMP,
                          "ch-mma: rec%d expired unchanged iova=0x%llx\n",
                          r, (unsigned long long)iova);
            continue;
        }
        if (!(iova & CH_MMA_IOVA_BASE) || (iova & 0xfff)) {
            continue;
        }
        low = (uint32_t)(iova & 0xffffffffULL);
        /* Walk the (start,size) run list; IOVA pages are sequential. */
        {
            uint32_t iova_page = low >> 12;
            uint32_t pos;
            learned = 0;
            for (pos = 0; pos + 16 <= rec->pa_list_len; pos += 16) {
                uint64_t start, size;
                memcpy(&start, rec->pa_list + pos, sizeof(start));
                memcpy(&size, rec->pa_list + pos + 8, sizeof(size));
                uint64_t p;
                if (!size || size > 0x2000000) {
                    break;
                }
                for (p = 0; p < size; p += 0x1000) {
                    ch_mma_insert(iova_page, start + p);
                    iova_page++;
                    learned++;
                }
            }
            qemu_log_mask(LOG_UNIMP,
                          "ch-mma: rec%d iova=0x%llx pages=%llu\n",
                          r, (unsigned long long)iova,
                          (unsigned long long)learned);
        }
        rec->iova_page = low >> 12;
        rec->num_pages = learned;
        rec->resolved = true;
        ch_mma_note_range(rec->iova_page, rec->num_pages);
        rec->used = false;
        (void)pa; (void)off; (void)total;
    }
}

static void ch_mma_timer_cb(void *opaque)
{
    bool pending = false;
    (void)opaque;
    ch_mma_learn();
    for (int i = 0; i < CH_MMA_MAX_RECS; i++) {
        if (ch_mma_recs[i].used && !ch_mma_recs[i].resolved) {
            pending = true;
            break;
        }
    }
    if (pending) {
        timer_mod(ch_mma_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
}

/* Translate a MIU0 bus address produced from a 32-bit GE/GOP register value.
 * Returns the backing physical page base + offset when the page is a learned
 * IOVA mapping, or the input unchanged otherwise. */
hwaddr ch_mma_translate(hwaddr addr)
{
    uint32_t low;
    uint32_t page;
    uint64_t phys;
    if (addr < MIU0_BUS_BASE || addr >= MIU1_BUS_BASE) {
        return addr;
    }
    low = (uint32_t)(addr - MIU0_BUS_BASE);
    page = low >> 12;
    if (!ch_mma_lookup(page, &phys)) {
        ch_mma_learn();
        if (!ch_mma_lookup(page, &phys)) {
            return addr;
        }
    }
    return (hwaddr)(phys + (low & 0xfff));
}

static bool ge_rw_iova(hwaddr addr, void *buf, hwaddr len, bool write)
{
    /* Split every transfer at 4k boundaries: the backing pages of an IOVA
     * buffer are physically scattered, so bulk contiguous access is only
     * valid within one page. */
    uint8_t *p = buf;
    hwaddr done = 0;
    while (done < len) {
        hwaddr chunk = MIN(len - done, 0x1000 - (addr & 0xfff));
        hwaddr taddr = ch_mma_translate(addr);
        if (!ge_rw(taddr, p + done, chunk, write)) {
            return false;
        }
        done += chunk;
        addr += chunk;
    }
    return true;
}
