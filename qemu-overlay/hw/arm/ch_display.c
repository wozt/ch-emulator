/* SPDX-License-Identifier: GPL-2.0-or-later */
/* M7322 GOP/GWIN composition and QEMU console integration.
 *
 * This is a progressive model of the display path. It currently observes
 * the MStar GOP register banks in the non-PM RIU window and renders enabled
 * GWINs from guest memory. XC scaling, panel timing, VSync and colour-space
 * conversion are not complete yet.
 */
#include "ch_emulator.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "ui/qemu-pixman.h"

#define CH_PANEL_WIDTH  3840
#define CH_PANEL_HEIGHT 2160
#define CH_PANEL_MAX_W  3840
#define CH_PANEL_MAX_H  2160

/* MStar RIU addresses are expressed in u16 register indexes. The byte
 * offset in the non-PM RIU aperture is twice the logical index. GOP direct
 * banks are documented in the M7322 U-Boot RIU table. */
#define GOP_DIRECT_BASE 0x120200U
#define GOP_BANK(bk)    (GOP_DIRECT_BASE + ((bk) << 8))
#define GOP_REG(bk, r)  (GOP_BANK(bk) + ((r) * 2))

/* Control banks: GOP0=0, GOP1(2G)=3, GOP2(1G)=6.
 * GWIN banks: GOP0=1, GOP1(2G)=4, GOP2(1G)=7. */
#define GOP_CTRL0        0x00
#define GOP_CTRL1        0x01
#define GOP_MIU_SEL      0x1f
#define GOP_STRCH_HSZ    0x30
#define GOP_STRCH_VSZ    0x31
#define GOP_STRCH_HSTR   0x32
#define GOP_STRCH_VSTR   0x34
#define GOP_HSTRCH       0x35
#define GOP_VSTRCH       0x36
#define GOP_SCALE_UNIT   0x1000U

#define GW_CTRL          0x00
#define GW_RBLK_L        0x01
#define GW_RBLK_H        0x02
#define GW_HSTR          0x04
#define GW_HEND          0x05
#define GW_VSTR          0x06
#define GW_VEND          0x08
#define GW_RBLK_HSIZE    0x09
#define GW_ALPHA01       0x0a
#define GW_STRIDE_REGS   0x20

#define GOP_FMT_RGB565       1
#define GOP_FMT_ARGB4444     2
#define GOP_FMT_ARGB8888     5
#define GOP_FMT_ARGB1555     6
#define GOP_FMT_ABGR8888     7
#define GOP_FMT_YUV422       9
#define GOP_FMT_RGBA5551     10
#define GOP_FMT_RGBA4444     11
#define GOP_FMT_RGBA8888     12

#define GOP_WORD_BYTES       32U
#define MIU0_BUS_BASE        0x20000000ULL
#define MIU1_BUS_BASE        0xa0000000ULL

typedef struct ChDisplayState {
    QemuConsole *con;
    uint8_t *riu;
    int width;
    int height;
    int64_t last_redraw_ns;
    uint64_t last_signature;
    bool native_ui;
    uint32_t *osd;
    bool osd_valid;
} ChDisplayState;

typedef struct ChGwinPlane {
    bool enabled;
    unsigned gop;
    unsigned gwin;
    uint32_t ctrl;
    uint32_t fmt;
    uint64_t addr;
    uint32_t pitch;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t dst_x, dst_y, dst_w, dst_h;
    uint32_t alpha;
    uint32_t hratio, vratio;
    bool pixel_alpha;
    bool premultiply;
} ChGwinPlane;

static ChDisplayState *ch_display;

static uint16_t ch_gop_reg16(uint8_t *riu, uint32_t logical)
{
    uint32_t off = logical * 2;
    if (off + 1 >= CH_RIU_TEST_SIZE) {
        return 0;
    }
    return (uint16_t)riu[off] | ((uint16_t)riu[off + 1] << 8);
}

static uint32_t ch_expand5(unsigned v)
{
    return (v << 3) | (v >> 2);
}

static uint32_t ch_expand6(unsigned v)
{
    return (v << 2) | (v >> 4);
}

static void ch_decode_rgb(uint32_t raw, uint32_t fmt,
                          uint8_t *r, uint8_t *g, uint8_t *b, uint8_t *a)
{
    uint32_t v;

    *a = 0xff;
    switch (fmt) {
    case GOP_FMT_RGB565:
        *r = ch_expand5((raw >> 11) & 0x1f);
        *g = ch_expand6((raw >> 5) & 0x3f);
        *b = ch_expand5(raw & 0x1f);
        break;
    case GOP_FMT_ARGB4444:
        *a = (uint8_t)(((raw >> 12) & 0xf) * 0x11);
        *r = (uint8_t)(((raw >> 8) & 0xf) * 0x11);
        *g = (uint8_t)(((raw >> 4) & 0xf) * 0x11);
        *b = (uint8_t)((raw & 0xf) * 0x11);
        break;
    case GOP_FMT_ARGB1555:
        *a = (raw & 0x8000) ? 0xff : 0;
        *r = ch_expand5((raw >> 10) & 0x1f);
        *g = ch_expand5((raw >> 5) & 0x1f);
        *b = ch_expand5(raw & 0x1f);
        break;
    case GOP_FMT_RGBA4444:
        *r = (uint8_t)(((raw >> 12) & 0xf) * 0x11);
        *g = (uint8_t)(((raw >> 8) & 0xf) * 0x11);
        *b = (uint8_t)(((raw >> 4) & 0xf) * 0x11);
        *a = (uint8_t)((raw & 0xf) * 0x11);
        break;
    case GOP_FMT_RGBA5551:
        *r = ch_expand5((raw >> 11) & 0x1f);
        *g = ch_expand5((raw >> 6) & 0x1f);
        *b = ch_expand5((raw >> 1) & 0x1f);
        *a = (raw & 1) ? 0xff : 0;
        break;
    case GOP_FMT_ABGR8888:
        *a = (raw >> 24) & 0xff;
        *b = (raw >> 16) & 0xff;
        *g = (raw >> 8) & 0xff;
        *r = raw & 0xff;
        break;
    case GOP_FMT_RGBA8888:
        *r = (raw >> 24) & 0xff;
        *g = (raw >> 16) & 0xff;
        *b = (raw >> 8) & 0xff;
        *a = raw & 0xff;
        break;
    case GOP_FMT_ARGB8888:
    default:
        v = raw;
        *a = (v >> 24) & 0xff;
        *r = (v >> 16) & 0xff;
        *g = (v >> 8) & 0xff;
        *b = v & 0xff;
        break;
    }
}

static unsigned ch_format_bpp(uint32_t fmt)
{
    switch (fmt) {
    case GOP_FMT_ARGB8888:
    case GOP_FMT_ABGR8888:
    case GOP_FMT_RGBA8888:
        return 32;
    case GOP_FMT_RGB565:
    case GOP_FMT_ARGB4444:
    case GOP_FMT_ARGB1555:
    case GOP_FMT_YUV422:
    case GOP_FMT_RGBA5551:
    case GOP_FMT_RGBA4444:
        return 16;
    default:
        return 0;
    }
}

static uint32_t ch_scaled_extent(uint32_t input, uint32_t ratio)
{
    if (!input || !ratio || ratio == GOP_SCALE_UNIT) {
        return input;
    }
    /* MStar programs ratio = input * 0x1000 / output. Recover the output
     * extent in output pixels, rounded to the nearest integer. */
    return (uint32_t)(((uint64_t)input * GOP_SCALE_UNIT + ratio / 2) / ratio);
}

static void ch_gop_read_plane(uint8_t *riu, unsigned gop, unsigned gwin,
                              unsigned ctrl_bank, unsigned gwin_bank,
                              ChGwinPlane *p)
{
    uint32_t cb = GOP_BANK(ctrl_bank);
    uint32_t gb = GOP_BANK(gwin_bank) + gwin * GW_STRIDE_REGS * 2;
    uint16_t ctrl = ch_gop_reg16(riu, gb + GW_CTRL * 2);
    uint16_t lo = ch_gop_reg16(riu, gb + GW_RBLK_L * 2);
    uint16_t hi = ch_gop_reg16(riu, gb + GW_RBLK_H * 2);
    uint16_t pitch = ch_gop_reg16(riu, gb + GW_RBLK_HSIZE * 2);
    uint16_t hstr = ch_gop_reg16(riu, gb + GW_HSTR * 2);
    uint16_t hend = ch_gop_reg16(riu, gb + GW_HEND * 2);
    uint16_t vstr = ch_gop_reg16(riu, gb + GW_VSTR * 2);
    uint16_t vend = ch_gop_reg16(riu, gb + GW_VEND * 2);
    uint16_t alpha = ch_gop_reg16(riu, gb + GW_ALPHA01 * 2);
    uint16_t miusel = ch_gop_reg16(riu, cb + GOP_MIU_SEL * 2);
    unsigned bpp;

    memset(p, 0, sizeof(*p));
    p->gop = gop;
    p->gwin = gwin;
    p->ctrl = ctrl;
    p->enabled = ctrl & 1;
    if (!p->enabled) {
        return;
    }

    p->fmt = (ctrl >> 4) & 0xf;
    bpp = ch_format_bpp(p->fmt);
    if (!bpp) {
        p->enabled = false;
        return;
    }

    /* DRAM block addresses are in 32-byte units relative to the selected
     * MIU bank. HSIZE is likewise a 32-byte-unit pitch in the normal
     * (non-pixel-addressing) mode used by U-Boot. */
    /* M7322 GOP2G/1G firmware traffic programs byte addresses and a
     * horizontal size in pixels. Older 4G documentation often describes
     * 32-byte units; prefer the empirically observed M7322 bootlogo layout. */
    p->addr = ((uint32_t)lo | ((uint32_t)hi << 16));
    p->addr += (miusel & 3) ? MIU1_BUS_BASE : MIU0_BUS_BASE;
    p->pitch = (uint32_t)pitch * (bpp / 8);
    if (!p->pitch) {
        p->enabled = false;
        return;
    }

    /* H window positions are aligned memory-access units: 32 bytes hold
     * 8 pixels at 32 bpp or 16 pixels at 16 bpp. */
    p->src_x = hstr;
    p->src_w = hend > hstr ? (uint32_t)(hend - hstr) : 0;
    p->src_y = vstr;
    p->src_h = vend > vstr ? (uint32_t)(vend - vstr) : 0;

    p->dst_x = ch_gop_reg16(riu, cb + GOP_STRCH_HSTR * 2);
    p->dst_y = ch_gop_reg16(riu, cb + GOP_STRCH_VSTR * 2);
    p->hratio = ch_gop_reg16(riu, cb + GOP_HSTRCH * 2);
    p->vratio = ch_gop_reg16(riu, cb + GOP_VSTRCH * 2);
    /* STRCH_HSZ/VSZ describe the pre-scaler stretch window, not the final
     * output size. The MStar API example is 960x540 -> 1920x1080: ratios
     * are programmed from source/destination while the stretch window keeps
     * the source size. Apply HSTRCH/VSTRCH to recover the true output
     * extent. */
    p->dst_w = ch_scaled_extent(
        (uint32_t)ch_gop_reg16(riu, cb + GOP_STRCH_HSZ * 2) * 2,
        p->hratio);
    p->dst_h = ch_scaled_extent(
        ch_gop_reg16(riu, cb + GOP_STRCH_VSZ * 2),
        p->vratio);
    if (!p->dst_w) {
        p->dst_w = p->src_w;
    }
    if (!p->dst_h) {
        p->dst_h = p->src_h;
    }

    p->alpha = alpha & 0xff;
    /* M7322 GOP semantics from the MStar HAL/debug code: GWIN_CTRL bit 14
     * selects per-pixel alpha (otherwise ALPHA01[7:0] is global alpha), and
     * ALPHA01 bit 15 selects premultiplied source-over composition. */
    p->pixel_alpha = (ctrl & 0x4000) != 0;
    p->premultiply = (alpha & 0x8000) != 0;
    if (!p->src_w || !p->src_h || !p->dst_w || !p->dst_h) {
        p->enabled = false;
    }
}

static size_t ch_gop_collect(ChDisplayState *s, ChGwinPlane *planes,
                             size_t max_planes)
{
    static const struct {
        unsigned gop, ctrl_bank, gwin_bank, count;
    } engines[] = {
        { 2, 6, 7, 1 }, /* GOP2 / 1G, normally bottom-most OSD plane */
        { 1, 3, 4, 2 }, /* GOP1 / 2G */
        { 0, 0, 1, 2 }, /* GOP0 / 4G */
    };
    size_t n = 0;

    for (size_t e = 0; e < ARRAY_SIZE(engines) && n < max_planes; e++) {
        for (unsigned w = 0; w < engines[e].count && n < max_planes; w++) {
            ch_gop_read_plane(s->riu, engines[e].gop, w,
                              engines[e].ctrl_bank, engines[e].gwin_bank,
                              &planes[n]);
            if (planes[n].enabled) {
                n++;
            }
        }
    }
    return n;
}

static uint64_t ch_gop_signature(ChGwinPlane *planes, size_t n)
{
    uint64_t sig = 0xcbf29ce484222325ULL;

    for (size_t i = 0; i < n; i++) {
        ChGwinPlane *p = &planes[i];
        uint64_t vals[] = {
            p->ctrl, p->addr, p->pitch, p->src_x, p->src_y,
            p->src_w, p->src_h, p->dst_x, p->dst_y, p->dst_w,
            p->dst_h, p->alpha, p->hratio, p->vratio, p->pixel_alpha,
            p->premultiply,
        };
        for (size_t j = 0; j < ARRAY_SIZE(vals); j++) {
            sig ^= vals[j] + 0x100000001b3ULL * (j + 1);
            sig *= 0x100000001b3ULL;
        }
    }
    return sig;
}

static bool ch_read_guest(hwaddr addr, void *buf, hwaddr len)
{
    return address_space_rw(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                            buf, len, false) == MEMTX_OK;
}

static bool ch_read_guest_iova(hwaddr addr, void *buf, hwaddr len)
{
    /* GOP scanout addresses use the same MMA IOVA space as GE in userspace.
     * The backing pages are physically scattered, so translate and copy one
     * guest page at a time rather than treating a whole row as contiguous. */
    uint8_t *p = buf;
    while (len) {
        hwaddr chunk = MIN(len, 0x1000 - (addr & 0xfff));
        hwaddr taddr = ch_mma_translate(addr);
        if (!ch_read_guest(taddr, p, chunk)) {
            return false;
        }
        p += chunk;
        addr += chunk;
        len -= chunk;
    }
    return true;
}

static void ch_blend_pixel(uint32_t *dst, uint8_t r, uint8_t g, uint8_t b,
                           unsigned alpha, bool premultiply)
{
    uint32_t d = *dst;
    unsigned dr = (d >> 16) & 0xff;
    unsigned dg = (d >> 8) & 0xff;
    unsigned db = d & 0xff;
    unsigned inv = 255 - alpha;
    unsigned or_, og, ob;

    if (alpha >= 255) {
        *dst = 0xff000000U | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        return;
    }
    if (!alpha) {
        return;
    }
    if (premultiply) {
        or_ = r + dr * inv / 255;
        og = g + dg * inv / 255;
        ob = b + db * inv / 255;
    } else {
        or_ = (r * alpha + dr * inv) / 255;
        og = (g * alpha + dg * inv) / 255;
        ob = (b * alpha + db * inv) / 255;
    }
    *dst = 0xff000000U | (MIN(or_, 255) << 16) |
           (MIN(og, 255) << 8) | MIN(ob, 255);
}

static void ch_decode_yuv422_pair(const uint8_t *p, unsigned x,
                                  uint8_t *r, uint8_t *g, uint8_t *b)
{
    /* GOP YUV422 bootlogo scanout uses GE destination order 1:
     * packed Cr Y1 Cb Y0 bytes. */
    unsigned yy = (x & 1) ? p[1] : p[3];
    int cb = (int)p[2] - 128;
    int cr = (int)p[0] - 128;
    int y = yy;
    int rr = y + ((359 * cr) >> 8);
    int gg = y - ((88 * cb + 183 * cr) >> 8);
    int bb = y + ((454 * cb) >> 8);
    *r = rr < 0 ? 0 : (rr > 255 ? 255 : rr);
    *g = gg < 0 ? 0 : (gg > 255 ? 255 : gg);
    *b = bb < 0 ? 0 : (bb > 255 ? 255 : bb);
}

static void ch_render_plane(ChDisplayState *s, ChGwinPlane *p,
                            uint32_t *fb, int surface_w, int surface_h)
{
    unsigned bpp = ch_format_bpp(p->fmt);
    unsigned bytespp = bpp / 8;
    uint8_t *row = g_malloc(p->pitch);
    int x0 = p->dst_x < (uint32_t)surface_w ? (int)p->dst_x : surface_w;
    int x1 = p->dst_x + p->dst_w < (uint32_t)surface_w ?
             (int)(p->dst_x + p->dst_w) : surface_w;
    int y0 = p->dst_y < (uint32_t)surface_h ? (int)p->dst_y : surface_h;
    int y1 = p->dst_y + p->dst_h < (uint32_t)surface_h ?
             (int)(p->dst_y + p->dst_h) : surface_h;

    if (x0 >= x1 || y0 >= y1) {
        g_free(row);
        return;
    }

    for (int y = y0; y < y1; y++) {
        uint32_t sy = p->src_y +
            (uint32_t)(y - p->dst_y) * p->src_h / p->dst_h;
        hwaddr rowaddr = p->addr + (uint64_t)sy * p->pitch +
                         (uint64_t)p->src_x * bytespp;
        uint32_t *out = fb + (size_t)y * surface_w;

        if (!ch_read_guest_iova(rowaddr, row, p->pitch)) {
            continue;
        }
        for (int x = x0; x < x1; x++) {
            uint32_t sx = (uint32_t)(x - p->dst_x) * p->src_w / p->dst_w;
            uint64_t off = (uint64_t)sx * bytespp;
            uint32_t raw = 0;
            uint8_t r, g, b, a;

            if (off + bytespp > p->pitch) {
                continue;
            }
            if (bytespp == 4) {
                raw = (uint32_t)row[off] | ((uint32_t)row[off + 1] << 8) |
                      ((uint32_t)row[off + 2] << 16) |
                      ((uint32_t)row[off + 3] << 24);
            } else {
                raw = (uint32_t)row[off] | ((uint32_t)row[off + 1] << 8);
            }
            if (p->fmt == GOP_FMT_YUV422) {
                a = 0xff;
                ch_decode_yuv422_pair(row + (sx & ~1U) * 2, sx, &r, &g, &b);
            } else {
                ch_decode_rgb(raw, p->fmt, &r, &g, &b, &a);
            }
            if (!p->pixel_alpha) {
                a = p->alpha;
            }
            ch_blend_pixel(&out[x], r, g, b, a, p->premultiply);
        }
    }
    g_free(row);
}

/* The stock UI normally has one full-screen ARGB plane. Compare actual
 * guest rows: firmware can repaint in place without changing any GOP regs. */
static void ch_native_update(ChDisplayState *s, ChGwinPlane *p, uint32_t *fb,
                             int stride, const uint32_t *video)
{
    uint32_t row[1920];
    int first = 1080, last = -1;

    if (!s->osd) {
        s->osd = g_new(uint32_t, 1920 * 1080);
    }
    for (int y = 0; y < 1080; y++) {
        uint32_t *prev = s->osd + y * 1920;
        uint32_t *dst = fb + y * stride;
        if (!ch_read_guest_iova(p->addr + (uint64_t)y * p->pitch,
                                row, sizeof(row))) {
            memset(row, 0, sizeof(row));
        }
        if (!video && s->osd_valid && !memcmp(prev, row, sizeof(row))) {
            continue;
        }
        first = MIN(first, y);
        last = y;
        if (!video) {
            memcpy(prev, row, sizeof(row));
            memset(dst, 0, sizeof(row));
        } else {
            memcpy(dst, video + y * 1920, sizeof(row));
        }
        for (int x = 0; x < 1920; x++) {
            uint32_t v = le32_to_cpu(row[x]);
            if (v >> 24) {
                ch_blend_pixel(&dst[x], v >> 16, v >> 8, v, v >> 24,
                               p->premultiply);
            }
        }
    }
    s->osd_valid = !video;
    if (last >= first) {
        dpy_gfx_update(s->con, 0, first, 1920, last - first + 1);
    }
}

static void ch_display_update(void *opaque)
{
    ChDisplayState *s = opaque;
    ChGwinPlane planes[8];
    size_t n = ch_gop_collect(s, planes, ARRAY_SIZE(planes));
    uint64_t sig = ch_gop_signature(planes, n);
    int width = 640, height = 480;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_HOST);

    for (size_t i = 0; i < n; i++) {
        uint64_t right = (uint64_t)planes[i].dst_x + planes[i].dst_w;
        uint64_t bottom = (uint64_t)planes[i].dst_y + planes[i].dst_h;
        if (right > (uint64_t)width) {
            width = MIN((uint64_t)CH_PANEL_MAX_W, right);
        }
        if (bottom > (uint64_t)height) {
            height = MIN((uint64_t)CH_PANEL_MAX_H, bottom);
        }
    }

    /* Stock firmware doubles both axes for its UHD panel. Avoid software
     * upscaling on desktop; SDL/GTK can scale the finished image instead. */
    if (s->native_ui && width == 3840 && height == 2160) {
        width /= 2;
        height /= 2;
        for (size_t i = 0; i < n; i++) {
            planes[i].dst_x /= 2;
            planes[i].dst_y /= 2;
            planes[i].dst_w = (planes[i].dst_w + 1) / 2;
            planes[i].dst_h = (planes[i].dst_h + 1) / 2;
        }
    }
    if (width != s->width || height != s->height) {
        qemu_console_resize(s->con, width, height);
        s->width = width;
        s->height = height;
        s->last_signature = 0;
    }

    bool native = n == 1 && width == 1920 && height == 1080 &&
                  planes[0].fmt == GOP_FMT_ARGB8888 && planes[0].pixel_alpha &&
                  !planes[0].src_x && !planes[0].src_y &&
                  !planes[0].dst_x && !planes[0].dst_y &&
                  planes[0].pitch >= 1920 * 4 &&
                  planes[0].src_w == 1920 && planes[0].src_h == 1080 &&
                  planes[0].dst_w == 1920 && planes[0].dst_h == 1080;
    if (sig == s->last_signature &&
        now - s->last_redraw_ns < (native ? 30 : 200) * SCALE_MS) {
        return;
    }
    if (sig != s->last_signature) {
        s->osd_valid = false;
        for (size_t i = 0; i < n; i++) {
            ChGwinPlane *p = &planes[i];
            qemu_log_mask(LOG_UNIMP,
                          "ch-display: gop%u gwin%u ctrl=0x%x fmt=%u"
                          " addr=0x%llx pitch=%u src=%u,%u %ux%u"
                          " dst=%u,%u %ux%u alpha=%u hscale=0x%x vscale=0x%x pxalpha=%u premul=%u\n",
                          p->gop, p->gwin, p->ctrl, p->fmt,
                          (unsigned long long)p->addr, p->pitch,
                          p->src_x, p->src_y, p->src_w, p->src_h,
                          p->dst_x, p->dst_y, p->dst_w, p->dst_h,
                          p->alpha, p->hratio, p->vratio, p->pixel_alpha,
                          p->premultiply);
        }
        if (!n) {
            qemu_log_mask(LOG_UNIMP, "ch-display: no enabled gwins\n");
        }
    }
    s->last_signature = sig;
    s->last_redraw_ns = now;

    DisplaySurface *surface = qemu_console_surface(s->con);
    if (!surface || surface_is_placeholder(surface)) {
        return;
    }
    uint32_t *fb = surface_data(surface);
    int stride = surface_stride(surface) / 4;

    /* FFmpeg publishes complete frames by rename. A mapping owns the old
     * inode until composition finishes, even if the producer races ahead. */
    g_autoptr(GMappedFile) frame = NULL;
    const uint32_t *video = NULL;
    const char *path = ch_video_frame();
    if (path &&
        (width == 1920 || width == 3840) && height * 16 == width * 9) {
        frame = g_mapped_file_new(path, false, NULL);
        if (frame && g_mapped_file_get_length(frame) == 1920 * 1080 * 4) {
            video = (const uint32_t *)g_mapped_file_get_contents(frame);
        }
    }
    if (native) {
        ch_native_update(s, &planes[0], fb, stride, video);
        return;
    }
    s->osd_valid = false;
    for (int y = 0; y < height; y++) {
        uint32_t *dst = fb + (size_t)y * stride;
        if (!video) {
            memset(dst, 0, width * 4);
        } else if (width == 1920) {
            memcpy(dst, video + y * 1920, width * 4);
        } else {
            for (int x = 0; x < width; x++) {
                dst[x] = video[(y / 2) * 1920 + x / 2];
            }
        }
    }
    for (size_t i = 0; i < n; i++) {
        ch_render_plane(s, &planes[i], fb, stride, height);
    }
    dpy_gfx_update_full(s->con);
}

static void ch_display_invalidate(void *opaque)
{
    ChDisplayState *s = opaque;
    s->last_signature = 0;
    s->last_redraw_ns = 0;
}

static const GraphicHwOps ch_display_ops = {
    .invalidate = ch_display_invalidate,
    .gfx_update = ch_display_update,
};

void ch_display_init(MachineState *ms)
{
    if (ch_display) {
        return;
    }
    ch_display = g_new0(ChDisplayState, 1);
    ch_display->native_ui = g_getenv("CH_NATIVE_UI") != NULL;
    ch_display->riu = ch_riu_regs;
    ch_display->con = graphic_console_init(NULL, 0, &ch_display_ops,
                                           ch_display);
}

void ch_display_reset(void)
{
    if (ch_display) {
        ch_display_invalidate(ch_display);
    }
}
