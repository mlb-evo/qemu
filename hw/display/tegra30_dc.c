/*
 * nVidia Tegra 3 Display Controller (DC).
 *
 * Models enough of the display controller for the head unit to present its
 * framebuffer in a QEMU window.  Registers are RAM-backed (so any write reads
 * back), and a small subset is interpreted to locate the active overlay
 * window's framebuffer in guest RAM:
 *
 *   DC_CMD_DISPLAY_WINDOW_HEADER selects window A/B/C; subsequent DC_WIN and
 *   DC_WINBUF writes are routed to the selected window's state.  Per window we
 *   track WIN_OPTIONS (enable), COLOR_DEPTH (pixel format), SIZE
 *   (width/height), LINE_STRIDE (bytes per line) and START_ADDR (framebuffer
 *   base).  Each gfx_update we (re)wrap the guest framebuffer in a
 *   DisplaySurface so QEMU scans pixels straight out of guest RAM.
 *
 * The register indices and field layouts follow the Tegra3 register spec
 * (hwinc/t30 ardisplay.h / ardisplay_b.h); the byte offset of register index N
 * is N*4.
 */

#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "ui/console.h"
#include "exec/cpu-common.h"
#include "hw/display/tegra30_dc.h"

/* Register indices (NOT byte offsets; byte offset = index * 4). */
enum {
    DC_CMD_DISPLAY_WINDOW_HEADER = 0x042,
    DC_DISP_DISP_ACTIVE          = 0x409,
    DC_WIN_WIN_OPTIONS           = 0x700,
    DC_WIN_COLOR_DEPTH           = 0x703,
    DC_WIN_POSITION              = 0x704,
    DC_WIN_SIZE                  = 0x705,
    DC_WIN_LINE_STRIDE           = 0x70a,
    DC_WINBUF_START_ADDR         = 0x800,
};

/* DC_CMD_DISPLAY_WINDOW_HEADER: window-select bits. */
#define WINDOW_A_SELECT     (1u << 4)
#define WINDOW_B_SELECT     (1u << 5)
#define WINDOW_C_SELECT     (1u << 6)

/* DC_WIN_WIN_OPTIONS. */
#define WIN_ENABLE          (1u << 30)
#define WIN_V_DIRECTION     (1u << 2)   /* scan from the last line upwards */

/* DC_WIN_SIZE / DC_DISP_DISP_ACTIVE field layout. */
#define SIZE_H_SHIFT        0
#define SIZE_V_SHIFT        16
#define SIZE_MASK           0x1fff

/* DC_WIN_LINE_STRIDE: bytes-per-line live in [15:0]. */
#define LINE_STRIDE_MASK    0xffff

/* DC_WIN_COLOR_DEPTH: format enum in [4:0]. */
#define COLOR_DEPTH_MASK    0x1f

/* DC_WIN_x_COLOR_DEPTH enum values we recognise (see ardisplay_b.h). */
enum {
    WIN_COLOR_DEPTH_B5G5R5A  = 5,
    WIN_COLOR_DEPTH_B5G6R5   = 6,
    WIN_COLOR_DEPTH_AB5G5R5  = 7,
    WIN_COLOR_DEPTH_B8G8R8A8 = 12,
    WIN_COLOR_DEPTH_R8G8B8A8 = 13,
};

/* Fallback panel geometry until the guest programs DISP_ACTIVE / window SIZE. */
#define TEGRA30_DC_DEFAULT_WIDTH    800
#define TEGRA30_DC_DEFAULT_HEIGHT   480

/*
 * Release the guest-RAM mapping backing a surface when pixman tears the image
 * down.  The mapped length is recovered from the image itself (stride*height),
 * mirroring hw/display/ramfb.c.
 */
static void tegra30_dc_unmap_surface(pixman_image_t *image, void *unused)
{
    void *data = pixman_image_get_data(image);
    hwaddr len = (hwaddr)pixman_image_get_stride(image) *
                 pixman_image_get_height(image);

    address_space_unmap(&address_space_memory, data, len, false, len);
}

/*
 * Translate a Tegra COLOR_DEPTH enum into a pixman format.  Tegra names the
 * format by in-memory byte order; pixman names it by the value read as a
 * native (host-endian) word, so the mapping below assumes a little-endian
 * host (which is what this emulator targets).  Returns 0 for formats we do not
 * handle yet.
 */
static pixman_format_code_t tegra30_dc_pixman_format(uint32_t color_depth)
{
    switch (color_depth & COLOR_DEPTH_MASK) {
    case WIN_COLOR_DEPTH_B8G8R8A8:
        /* bytes B,G,R,A -> LE word 0xAARRGGBB */
        return PIXMAN_a8r8g8b8;
    case WIN_COLOR_DEPTH_R8G8B8A8:
        /* bytes R,G,B,A -> LE word 0xAABBGGRR */
        return PIXMAN_a8b8g8r8;
    case WIN_COLOR_DEPTH_B5G6R5:
        return PIXMAN_r5g6b5;
    case WIN_COLOR_DEPTH_B5G5R5A:
    case WIN_COLOR_DEPTH_AB5G5R5:
        return PIXMAN_a1r5g5b5;
    default:
        return 0;
    }
}

/* Bytes per pixel for a recognised COLOR_DEPTH, or 0 if unknown. */
static unsigned tegra30_dc_bytes_per_pixel(uint32_t color_depth)
{
    pixman_format_code_t fmt = tegra30_dc_pixman_format(color_depth);

    return fmt ? (PIXMAN_FORMAT_BPP(fmt) / 8) : 0;
}

/*
 * Framebuffer geometry of window w: the address of the first row in memory,
 * its size and stride, whether rows are scanned upwards (then display row y
 * is memory row height - 1 - y) and the byte swap. Returns the pixman format,
 * 0 if the window is off or not usable.
 */
static pixman_format_code_t tegra30_dc_window_fb(Tegra30DCState *s, int w,
                                                 hwaddr *addr,
                                                 uint32_t *width,
                                                 uint32_t *height,
                                                 uint32_t *stride,
                                                 bool *flip,
                                                 uint32_t *byte_swap)
{
    Tegra30DCWindow *win = &s->win[w];
    pixman_format_code_t fmt;
    unsigned bpp;
    uint32_t ww, wh, ws;

    if (!(win->win_options & WIN_ENABLE) || win->start_addr == 0) {
        return 0;
    }

    fmt = tegra30_dc_pixman_format(win->color_depth);
    bpp = tegra30_dc_bytes_per_pixel(win->color_depth);
    if (fmt == 0 || bpp == 0) {
        return 0;
    }

    ww = (win->size >> SIZE_H_SHIFT) & SIZE_MASK;
    wh = (win->size >> SIZE_V_SHIFT) & SIZE_MASK;
    if (ww == 0 || wh == 0) {
        return 0;
    }

    ws = win->line_stride & LINE_STRIDE_MASK;
    if (ws == 0) {
        ws = ww * bpp;
    }

    uint32_t h_offset = win->capture_regs[0x106];
    uint32_t v_offset = win->capture_regs[0x108];
    *flip = win->win_options & WIN_V_DIRECTION;
    /* V_OFFSET names the first scanned row. Keep the old implicit-last-row
     * convention for guests which only program V_DIRECTION. */
    if (*flip && v_offset) {
        if (v_offset < wh - 1) {
            return 0;
        }
        v_offset -= wh - 1;
    }
    *addr = (hwaddr)win->start_addr + h_offset + (hwaddr)v_offset * ws;
    *byte_swap = win->capture_regs[1] & 3;
    *width = ww;
    *height = wh;
    *stride = ws;
    return fmt;
}

/*
 * Work out the framebuffer geometry for the first enabled window.  Falls back
 * to a blank default panel if nothing is enabled/programmed yet.  Returns the
 * pixman format (0 means "render blank").
 */
static pixman_format_code_t tegra30_dc_active_fb(Tegra30DCState *s,
                                                 hwaddr *addr,
                                                 uint32_t *width,
                                                 uint32_t *height,
                                                 uint32_t *stride,
                                                 bool *flip,
                                                 uint32_t *byte_swap)
{
    *flip = false;
    *byte_swap = 0;
    for (int w = 0; w < TEGRA30_DC_NUM_WINDOWS; w++) {
        pixman_format_code_t fmt = tegra30_dc_window_fb(s, w, addr, width, height,
                                                        stride, flip, byte_swap);
        if (fmt) {
            return fmt;
        }
    }

    /* Nothing enabled: blank panel at DISP_ACTIVE (or the default) size. */
    *addr = 0;
    *width = (s->disp_active >> SIZE_H_SHIFT) & SIZE_MASK;
    *height = (s->disp_active >> SIZE_V_SHIFT) & SIZE_MASK;
    if (*width == 0 || *height == 0) {
        *width = TEGRA30_DC_DEFAULT_WIDTH;
        *height = TEGRA30_DC_DEFAULT_HEIGHT;
    }
    *stride = 0;
    return 0;
}

/* Paint a black placeholder surface of the given size. */
static void tegra30_dc_blank(Tegra30DCState *s, uint32_t width, uint32_t height)
{
    DisplaySurface *surface = qemu_console_surface(s->con);

    /*
     * Make sure the console owns its surface: the previous frame may have
     * installed a surface aliasing guest RAM, which we must not scribble on.
     * A resize allocates a fresh QEMU-owned surface; force one if the current
     * surface is the wrong size or is not QEMU-allocated.
     */
    if (!surface ||
        surface_width(surface) != width ||
        surface_height(surface) != height ||
        !surface_is_allocated(surface)) {
        qemu_console_resize(s->con, width, height);
        surface = qemu_console_surface(s->con);
    }
    if (surface && surface_is_allocated(surface)) {
        memset(surface_data(surface), 0,
               (size_t)surface_stride(surface) * surface_height(surface));
    }
    qemu_console_update_full(s->con);

    s->surface_valid = false;
    s->last_format = 0;
}

/*
 * Several enabled windows: blend them as the Tegra 2/3 DC does. Each window
 * has a weight register for each overlap case (DC_WIN_BLEND_NOKEY 0x70f,
 * 1WIN 0x710, 2WIN_X 0x711, 2WIN_Y 0x712, 3WIN_XY 0x713; X and Y are the
 * other two windows in A, B, C order): [3:2] control (0 fixed weight
 * [15:8], 1 alpha, 2 dependent: one minus the other windows' weights,
 * 3 premultiplied alpha). kdgui_2dmgr puts the HMI in window A with
 * premultiplied alpha and the LVDS capture in window B, dependent, so the
 * video shows where the HMI is transparent. Colour keys are not modelled.
 * R8G8B8A8 and B8G8R8A8 carry alpha; other formats count as opaque.
 */
typedef struct DCLayer {
    uint8_t *data;
    hwaddr addr, mapsize;
    uint32_t x, y, width, height, stride, depth, swap;
    bool flip;
} DCLayer;

static unsigned tegra30_dc_layers(Tegra30DCState *s, DCLayer *layer, int *index)
{
    unsigned count = 0;
    for (int w = 0; w < TEGRA30_DC_NUM_WINDOWS; w++) {
        DCLayer *l = &layer[count];
        pixman_format_code_t fmt = tegra30_dc_window_fb(s, w, &l->addr, &l->width, &l->height,
                                                        &l->stride, &l->flip, &l->swap);
        if (!fmt || PIXMAN_FORMAT_BPP(fmt) != 32) {
            continue;
        }
        l->x = s->win[w].position & SIZE_MASK;
        l->y = (s->win[w].position >> 16) & SIZE_MASK;
        l->depth = s->win[w].color_depth & COLOR_DEPTH_MASK;
        index[count++] = w;
    }
    return count;
}

static bool tegra30_dc_compose(Tegra30DCState *s, DCLayer *layer, int *index, unsigned count)
{
    uint32_t width = (s->disp_active >> SIZE_H_SHIFT) & SIZE_MASK;
    uint32_t height = (s->disp_active >> SIZE_V_SHIFT) & SIZE_MASK;
    if (width == 0 || height == 0) {
        width = layer[0].x + layer[0].width;
        height = layer[0].y + layer[0].height;
    }
    for (unsigned i = 0; i < count; i++) {
        DCLayer *l = &layer[i];
        hwaddr size = (hwaddr)l->stride * (l->height - 1) + (hwaddr)l->width * 4;
        l->mapsize = size;
        l->data = address_space_map(&address_space_memory, l->addr, &l->mapsize, false,
                                    MEMTXATTRS_UNSPECIFIED);
        if (!l->data || l->mapsize != size) {
            for (unsigned j = 0; j <= i; j++) {
                if (layer[j].data) {
                    address_space_unmap(&address_space_memory, layer[j].data,
                                        layer[j].mapsize, false, 0);
                }
            }
            return false;
        }
    }
    DisplaySurface *surface = qemu_console_surface(s->con);
    if (!surface || surface_width(surface) != width || surface_height(surface) != height ||
        !surface_is_allocated(surface) || surface_format(surface) != PIXMAN_x8r8g8b8) {
        qemu_console_resize(s->con, width, height);
        surface = qemu_console_surface(s->con);
    }
    for (uint32_t y = 0; surface && y < height; y++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(surface) +
                                     (size_t)y * surface_stride(surface));
        for (uint32_t x = 0; x < width; x++) {
            float rgb[TEGRA30_DC_NUM_WINDOWS][3], alpha[TEGRA30_DC_NUM_WINDOWS];
            int cover[TEGRA30_DC_NUM_WINDOWS];
            unsigned n = 0;
            for (unsigned i = 0; i < count; i++) {
                DCLayer *l = &layer[i];
                if (x < l->x || y < l->y || x >= l->x + l->width || y >= l->y + l->height) {
                    continue;
                }
                uint32_t row = y - l->y;
                const uint8_t *src = l->data +
                    (size_t)(l->flip ? l->height - 1 - row : row) * l->stride + (x - l->x) * 4;
                unsigned xor_byte = l->swap == 2 ? 3 : 0;
                uint8_t b[4];
                for (unsigned k = 0; k < 4; k++) {
                    b[k] = src[k ^ xor_byte];
                }
                /* R8G8B8A8: bytes R, G, B, A; B8G8R8A8: B, G, R, A. */
                bool bgr = l->depth == WIN_COLOR_DEPTH_B8G8R8A8;
                rgb[n][0] = b[bgr ? 2 : 0] / 255.0f;
                rgb[n][1] = b[1] / 255.0f;
                rgb[n][2] = b[bgr ? 0 : 2] / 255.0f;
                alpha[n] = l->depth == WIN_COLOR_DEPTH_B8G8R8A8 ||
                           l->depth == WIN_COLOR_DEPTH_R8G8B8A8 ? b[3] / 255.0f : 1.0f;
                cover[n++] = index[i];
            }
            float out[3] = {0, 0, 0}, used = 0;
            uint32_t controls[TEGRA30_DC_NUM_WINDOWS];
            for (unsigned i = 0; i < n; i++) {
                unsigned reg = 0x10;
                if (n == 2) {
                    int other = cover[1 - i];
                    reg = other == (cover[i] == 0 ? 1 : 0) ? 0x11 : 0x12;
                } else if (n == 3) {
                    reg = 0x13;
                }
                controls[i] = s->win[cover[i]].capture_regs[reg];
            }
            for (int pass = 0; pass < 2; pass++) {
                for (unsigned i = 0; i < n; i++) {
                    unsigned control = (controls[i] >> 2) & 3;
                    float weight, colour;
                    if ((control == 2) != (pass == 1)) {
                        continue;
                    }
                    switch (control) {
                    case 0:
                        weight = colour = ((controls[i] >> 8) & 0xff) / 255.0f;
                        break;
                    case 1:
                        weight = colour = alpha[i];
                        break;
                    case 3:
                        weight = alpha[i];
                        colour = 1;
                        break;
                    default:
                        weight = colour = used < 1 ? 1 - used : 0;
                        break;
                    }
                    for (unsigned k = 0; k < 3; k++) {
                        out[k] += rgb[i][k] * colour;
                    }
                    used += weight;
                }
            }
            uint32_t pixel = 0;
            for (unsigned k = 0; k < 3; k++) {
                float v = out[k] > 1 ? 255 : out[k] * 255 + 0.5f;
                pixel |= (uint32_t)v << (16 - 8 * k);
            }
            dst[x] = pixel;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        address_space_unmap(&address_space_memory, layer[i].data, layer[i].mapsize, false, 0);
    }
    /* TEGRA_DC_DUMP=DIR: the blended picture once a (virtual) second, as
       DIR/dc_NNNNN.ppm, NNNNN the second. */
    const char *dump = getenv("TEGRA_DC_DUMP");
    int64_t second = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) / 1000;
    if (dump && surface && second != s->dump_second) {
        s->dump_second = second;
        g_autofree char *path = g_strdup_printf("%s/dc_%05" PRId64 ".ppm", dump, second);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", width, height);
            for (uint32_t y = 0; y < height; y++) {
                const uint32_t *row = (const uint32_t *)((uint8_t *)surface_data(surface) +
                                                         (size_t)y * surface_stride(surface));
                for (uint32_t x = 0; x < width; x++) {
                    uint8_t rgb[3] = {row[x] >> 16, row[x] >> 8, row[x]};
                    fwrite(rgb, 1, 3, f);
                }
            }
            fclose(f);
        }
    }
    s->surface_valid = false;
    s->last_format = 0;
    qemu_console_update_full(s->con);
    return true;
}

static bool tegra30_dc_update_display(void *opaque)
{
    Tegra30DCState *s = opaque;
    pixman_format_code_t format;
    hwaddr addr, mapsize, size, linesize;
    uint32_t width, height, stride;
    uint32_t byte_swap;
    DisplaySurface *surface;
    void *data;
    bool flip;

    /* TEGRA_DC_WINDOWS=1: log the windows' state whenever it changes. */
    if (getenv("TEGRA_DC_WINDOWS")) {
        char now[512];
        int n = 0;
        for (int w = 0; w < TEGRA30_DC_NUM_WINDOWS; w++) {
            uint32_t *r = s->win[w].capture_regs;
            n += snprintf(now + n, sizeof(now) - n,
                          " %c opt %08x depth %x pos %08x size %08x stride %x addr %08x"
                          " swap %x blend %x %x %x %x %x;", 'A' + w,
                          s->win[w].win_options, s->win[w].color_depth, s->win[w].position,
                          s->win[w].size, s->win[w].line_stride, s->win[w].start_addr,
                          r[1], r[0x0f], r[0x10], r[0x11], r[0x12], r[0x13]);
        }
        static char last[2][512];
        int dc = s->con && qemu_console_get_index(s->con) > 0;
        if (strcmp(now, last[dc])) {
            strcpy(last[dc], now);
            fprintf(stderr, "dc%d windows:%s\n", dc, now);
        }
    }
    {
        DCLayer layer[TEGRA30_DC_NUM_WINDOWS];
        int index[TEGRA30_DC_NUM_WINDOWS];
        unsigned count = tegra30_dc_layers(s, layer, index);
        if (count > 1 && tegra30_dc_compose(s, layer, index, count)) {
            return true;
        }
    }
    format = tegra30_dc_active_fb(s, &addr, &width, &height, &stride, &flip,
                                 &byte_swap);
    if (format == 0) {
        /* No usable framebuffer yet; show a blank panel. */
        tegra30_dc_blank(s, width, height);
        return true;
    }

    /*
     * If geometry/format/base are unchanged and we already installed a
     * surface, the surface still aliases guest RAM, so just push an update.
     */
    if (s->surface_valid && !s->invalidate &&
        addr == s->last_addr && width == s->last_width &&
        height == s->last_height && stride == s->last_stride &&
        format == s->last_format) {
        qemu_console_update_full(s->con);
        return true;
    }

    /* Map the guest framebuffer and wrap it in a surface (read directly). */
    linesize = (hwaddr)width * (PIXMAN_FORMAT_BPP(format) / 8);
    size = (hwaddr)stride * (height - 1) + linesize;
    mapsize = size;
    data = address_space_map(&address_space_memory, addr, &mapsize, false, MEMTXATTRS_UNSPECIFIED);
    if (!data || mapsize != size) {
        if (data) {
            address_space_unmap(&address_space_memory, data, mapsize, 0, 0);
        }
        tegra30_dc_blank(s, width, height);
        return true;
    }

    if (flip || byte_swap) {
        /*
         * Copy into a console-owned surface using the programmed row
         * direction and byte order on every refresh.
         */
        surface = qemu_console_surface(s->con);
        if (!surface || surface_width(surface) != width ||
            surface_height(surface) != height ||
            !surface_is_allocated(surface) ||
            surface_format(surface) != format) {
            surface = qemu_create_displaysurface_from(width, height, format,
                                                      linesize, NULL);
            qemu_console_set_surface(s->con, surface);
        }
        unsigned xor_byte = byte_swap == 1 ? 1 : byte_swap == 2 ? 3 : 2;
        if (byte_swap && linesize % (byte_swap == 1 ? 2 : 4)) {
            address_space_unmap(&address_space_memory, data, mapsize, 0, 0);
            tegra30_dc_blank(s, width, height);
            return true;
        }
        for (uint32_t y = 0; surface && y < height; y++) {
            uint8_t *dst = (uint8_t *)surface_data(surface) +
                           (size_t)y * surface_stride(surface);
            uint8_t *src = (uint8_t *)data +
                           (size_t)(flip ? height - 1 - y : y) * stride;
            if (byte_swap) {
                for (hwaddr x = 0; x < linesize; x++) {
                    dst[x] = src[x ^ xor_byte];
                }
            } else {
                memcpy(dst, src, linesize);
            }
        }
        address_space_unmap(&address_space_memory, data, mapsize, 0, 0);
        s->surface_valid = false;
        s->last_format = 0;
        qemu_console_update_full(s->con);
        return true;
    }

    surface = qemu_create_displaysurface_from(width, height, format,
                                              stride, data);
    if (!surface) {
        address_space_unmap(&address_space_memory, data, mapsize, 0, 0);
        tegra30_dc_blank(s, width, height);
        return true;
    }
    /* Release the guest mapping when the surface is torn down/replaced. */
    pixman_image_set_destroy_function(surface->image,
                                      tegra30_dc_unmap_surface, NULL);

    qemu_console_set_surface(s->con, surface);

    s->surface_valid = true;
    s->invalidate = false;
    s->last_addr = addr;
    s->last_width = width;
    s->last_height = height;
    s->last_stride = stride;
    s->last_format = format;

    qemu_console_update_full(s->con);
    return true;
}

static void tegra30_dc_invalidate_display(void *opaque)
{
    Tegra30DCState *s = opaque;

    s->invalidate = true;
    s->surface_valid = false;
}

/* Route a window register write to the currently selected window(s). */
static void tegra30_dc_window_write(Tegra30DCState *s, uint32_t index,
                                    uint32_t value)
{
    uint32_t sel = s->regs[DC_CMD_DISPLAY_WINDOW_HEADER];
    bool any = false;

    for (int w = 0; w < TEGRA30_DC_NUM_WINDOWS; w++) {
        if (!(sel & (WINDOW_A_SELECT << w))) {
            continue;
        }
        any = true;
        s->win[w].capture_regs[index - 0x700] = value;
        if (getenv("TEGRA_DC_DEBUG")) {
            static unsigned logged;
            if (logged++ < 400) {
                fprintf(stderr, "dc %p win %c reg %03x <- %08x\n", (void *)s,
                        'A' + w, index, (unsigned)value);
            }
        }
        switch (index) {
        case DC_WIN_WIN_OPTIONS:  s->win[w].win_options = value; break;
        case DC_WIN_COLOR_DEPTH:  s->win[w].color_depth = value; break;
        case DC_WIN_POSITION:     s->win[w].position    = value; break;
        case DC_WIN_SIZE:         s->win[w].size        = value; break;
        case DC_WIN_LINE_STRIDE:  s->win[w].line_stride = value; break;
        case DC_WINBUF_START_ADDR: s->win[w].start_addr = value; break;
        default: break;
        }
    }

    /* Re-evaluate the framebuffer on the next refresh. */
    if (any) {
        s->surface_valid = false;
    }
}

static void tegra30_dc_update_irq(Tegra30DCState *s)
{
    qemu_set_irq(s->irq, !!(s->regs[0x37] & s->regs[0x38] & s->regs[0x39]));
}

static void tegra30_dc_frame(void *opaque)
{
    Tegra30DCState *s = opaque;
    if (s->regs[0x32] & 0x60) {
        for (unsigned id = 0; id < 32; id++) {
            while (s->pending_sync[id]) {
                s->pending_sync[id]--;
                tegra30_host1x_increment(s->host1x, id);
            }
        }
        if (s->regs[0x28] & 0x100) {
            tegra30_host1x_increment(s->host1x, s->regs[0x28] & 0xff);
        }
        s->regs[0x37] |= 6; /* FRAME_END and V_BLANK */
        s->regs[0x41] = 0; /* Pending state committed at frame boundary. */
        tegra30_dc_update_irq(s);
        /* Without a display window nothing refreshes the console. */
        if (getenv("TEGRA_DC_DUMP") &&
            qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) / 1000 != s->dump_second) {
            tegra30_dc_update_display(s);
        }
        timer_mod(s->frame_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 16666667);
    }
}

static uint64_t tegra30_dc_read(void *opaque, hwaddr offset, unsigned size)
{
    Tegra30DCState *s = TEGRA30_DC(opaque);
    uint32_t index = offset >> 2;

    if (index >= TEGRA30_DC_NUM_REGS) {
        return 0;
    }
    return s->regs[index];
}

static void tegra30_dc_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    Tegra30DCState *s = TEGRA30_DC(opaque);
    uint32_t index = offset >> 2;

    if (index >= TEGRA30_DC_NUM_REGS) {
        return;
    }

    if (index == 0x37) { /* interrupt status is write-one-to-clear */
        s->regs[index] &= ~value;
        tegra30_dc_update_irq(s);
        return;
    }
    if (getenv("TEGRA_DC_DEBUG") && index < 0x80) {
        fprintf(stderr, "dc %p reg %03x <- %08x\n", (void *)s, index, (unsigned)value);
    }
    /* RAM-backed: keep the raw value so any register reads back. */
    s->regs[index] = value;

    switch (index) {
    case 0: /* GENERAL_INCR_SYNCPT */
    case 8: /* WIN_A_INCR_SYNCPT */
    case 0x10: /* WIN_B_INCR_SYNCPT */
    case 0x18: { /* WIN_C_INCR_SYNCPT */
        unsigned id = value & 0xff;
        unsigned condition = (value >> 8) & 0xff;
        if (condition == 0 || condition == 3 || !(s->regs[0x32] & 0x60)) {
            tegra30_host1x_increment(s->host1x, id);
        } else if (id < 32) {
            s->pending_sync[id]++;
        }
        break;
    }
    case 0x32:
        if (value & 0x60) {
            timer_mod(s->frame_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 16666667);
        } else {
            timer_del(s->frame_timer);
        }
        break;
    case 0x38:
    case 0x39:
        tegra30_dc_update_irq(s);
        break;
    case 0x41:
        /* No shadow banks yet: programmed registers are active immediately. */
        s->regs[index] = 0;
        break;
    case DC_DISP_DISP_ACTIVE:
        s->disp_active = value;
        s->surface_valid = false;
        break;
    case DC_WIN_WIN_OPTIONS:
    case DC_WIN_COLOR_DEPTH:
    case DC_WIN_POSITION:
    case DC_WIN_SIZE:
    case DC_WIN_LINE_STRIDE:
    case DC_WINBUF_START_ADDR:
        tegra30_dc_window_write(s, index, value);
        break;
    default:
        if (index >= 0x700 && index < 0x840) {
            tegra30_dc_window_write(s, index, value);
        }
        break;
    }
}

static const MemoryRegionOps tegra30_dc_ops = {
    .read = tegra30_dc_read,
    .write = tegra30_dc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static const GraphicHwOps tegra30_dc_gfx_ops = {
    .invalidate = tegra30_dc_invalidate_display,
    .gfx_update = tegra30_dc_update_display,
};

static void tegra30_dc_reset(DeviceState *dev)
{
    Tegra30DCState *s = TEGRA30_DC(dev);

    timer_del(s->frame_timer);
    qemu_set_irq(s->irq, 0);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->win, 0, sizeof(s->win));
    memset(s->pending_sync, 0, sizeof(s->pending_sync));
    s->cur_window = -1;
    s->disp_active = 0;
    s->surface_valid = false;
    s->invalidate = true;
    s->last_addr = 0;
    s->last_width = 0;
    s->last_height = 0;
    s->last_stride = 0;
    s->last_format = 0;
}

static void tegra30_dc_realize(DeviceState *dev, Error **errp)
{
    Tegra30DCState *s = TEGRA30_DC(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &tegra30_dc_ops, s,
                          TYPE_TEGRA30_DC, TEGRA30_DC_IOSIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->frame_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tegra30_dc_frame, s);

    if (s->show_console) {
        s->con = qemu_graphic_console_create(dev, 0, &tegra30_dc_gfx_ops, s);
        qemu_console_resize(s->con, TEGRA30_DC_DEFAULT_WIDTH,
                            TEGRA30_DC_DEFAULT_HEIGHT);
    }
}

static const Property tegra30_dc_properties[] = {
    DEFINE_PROP_BOOL("show-console", Tegra30DCState, show_console, true),
};

static const VMStateDescription tegra30_dc_vmstate = {
    .name = "tegra30-dc",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(frame_timer, Tegra30DCState),
        VMSTATE_UINT32_ARRAY(pending_sync, Tegra30DCState, 32),
        VMSTATE_UINT32_ARRAY(regs, Tegra30DCState, TEGRA30_DC_NUM_REGS),
        VMSTATE_INT32(cur_window, Tegra30DCState),
        VMSTATE_UINT32(disp_active, Tegra30DCState),
        VMSTATE_END_OF_LIST()
    }
};

/* Read-only local diagnostics; does not change scanout or guest registers. */
static char *tegra30_dc_scanout_state(Object *obj, Error **errp)
{
    Tegra30DCState *s = TEGRA30_DC(obj);
    GString *json = g_string_new(NULL);

    g_string_append_printf(json,
        "{\"display_active\":%u,\"display_command\":%u,"
        "\"display_options\":%u,\"background\":%u,\"windows\":[",
        s->disp_active, s->regs[0x32], s->regs[0x402], s->regs[0x4e4]);
    for (int w = 0; w < TEGRA30_DC_NUM_WINDOWS; w++) {
        g_string_append_printf(json, "%s{\"name\":\"%c\",\"registers\":{",
                               w ? "," : "", 'A' + w);
        for (unsigned r = 0; r < 0x140; r++) {
            g_string_append_printf(json, "%s\"%03x\":%u", r ? "," : "",
                                   0x700 + r, s->win[w].capture_regs[r]);
        }
        g_string_append(json, "}}");
    }
    g_string_append(json, "]}");
    return g_string_free(json, false);
}

static void tegra30_dc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_legacy_reset(dc, tegra30_dc_reset);
    dc->vmsd = &tegra30_dc_vmstate;
    dc->realize = tegra30_dc_realize;
    device_class_set_props(dc, tegra30_dc_properties);
    object_class_property_add_str(klass, "scanout-state",
                                  tegra30_dc_scanout_state, NULL);
}

static const TypeInfo tegra30_dc_info = {
    .name          = TYPE_TEGRA30_DC,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Tegra30DCState),
    .class_init    = tegra30_dc_class_init,
};

static void tegra30_dc_register(void)
{
    type_register_static(&tegra30_dc_info);
}

type_init(tegra30_dc_register)
