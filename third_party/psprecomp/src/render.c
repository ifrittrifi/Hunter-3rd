/* psprecomp - software rasterizer: triangles and sprites with textures
 * (all PSP formats, CLUT, swizzle, DXT), depth, alpha test, blending, fog and
 * clear mode. Pixels go straight into guest VRAM. */

#include "psprecomp/render.h"
#include "psprecomp/mem.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static _Thread_local uint64_t g_pixels;   /* per thread: the stats count the caller's */

/* A host with spare cores installs a pool: run() calls job(ctx, band, n) once
 * per band, concurrently, and returns when all are done. Each band owns its own
 * rows, so every pixel still sees the primitives in order. */
static int  g_bands = 1;
static void (*g_run)(void (*job)(void *, int, int), void *ctx);
void psp_render_set_pool(int bands, void (*run)(void (*)(void *, int, int), void *)) {
    g_bands = run && bands > 1 ? bands : 1;
    g_run = run;
}
void psp_render_parallel(void (*job)(void *, int, int), void *ctx) {
    if (g_run) g_run(job, ctx);
    else job(ctx, 0, 1);
}
#define BAND_ROWS 4
uint64_t psp_render_pixels(void) { return g_pixels; }
void     psp_render_reset_pixels(void) { g_pixels = 0; }

/* ---- guest memory ranges ------------------------------------------------- */

/* Host pointer for [addr, addr+len), or NULL if it is not plain RAM/VRAM. */
static uint8_t *range(uint32_t addr, uint32_t len) {
    uint32_t a = addr & 0x1FFFFFFFu;
    if (a >= PSP_VRAM_BASE && a < PSP_VRAM_BASE + 0x800000u) {
        uint32_t off = a & (PSP_VRAM_SIZE - 1);
        return off + len <= PSP_VRAM_SIZE ? (uint8_t *)psp_mem_ptr(PSP_VRAM_BASE + off, len) : NULL;
    }
    if (a >= 0x08000000u && a + len <= 0x0A000000u && a + len >= a) return (uint8_t *)psp_mem_ptr(a, len);
    return NULL;
}

/* ---- colours ------------------------------------------------------------- */

static inline uint32_t rgba(int r, int g, int b, int a) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}
#define CR(c) ((int)((c) & 255))
#define CG(c) ((int)(((c) >> 8) & 255))
#define CB(c) ((int)(((c) >> 16) & 255))
#define CA(c) ((int)((c) >> 24))

static inline uint32_t from16(uint32_t p, int fmt) {
    if (fmt == 0) {
        int r = p & 31, g = (p >> 5) & 63, b = (p >> 11) & 31;
        return rgba((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2), 255);
    }
    if (fmt == 1) {
        int r = p & 31, g = (p >> 5) & 31, b = (p >> 10) & 31;
        return rgba((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2), (p & 0x8000) ? 255 : 0);
    }
    return rgba((p & 15) * 17, ((p >> 4) & 15) * 17, ((p >> 8) & 15) * 17, ((p >> 12) & 15) * 17);
}

static inline uint16_t to16(uint32_t c, int fmt) {
    if (fmt == 0) return (uint16_t)((CR(c) >> 3) | ((CG(c) >> 2) << 5) | ((CB(c) >> 3) << 11));
    if (fmt == 1) return (uint16_t)((CR(c) >> 3) | ((CG(c) >> 3) << 5) | ((CB(c) >> 3) << 10) | ((CA(c) >> 7) << 15));
    return (uint16_t)((CR(c) >> 4) | ((CG(c) >> 4) << 4) | ((CB(c) >> 4) << 8) | ((CA(c) >> 4) << 12));
}

/* ---- textures ------------------------------------------------------------ */

typedef struct {
    uint32_t addr, bufw, fmt, swz, clutkey, serial;
    int      w, h;
    uint64_t hash, gen;
    uint32_t *px;
    size_t   cap;
    uint64_t used;
} texture;

#define NTEX 256
static texture g_tex[NTEX];
static uint64_t g_tick;

static uint64_t hash_bytes(const uint8_t *p, size_t n, uint64_t h) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v; memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

static const int BPP[11] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 };

static uint32_t clut_color(const psp_draw_state *st, uint32_t idx) {
    uint32_t m = st->reg[0xC5];
    int fmt = m & 3, shift = (m >> 2) & 31;
    uint32_t mask = (m >> 8) & 255, base = ((m >> 16) & 31) << 4;
    uint32_t i = ((idx >> shift) & mask) | base;
    if (fmt == 3) { uint32_t c; memcpy(&c, st->clut + (i & 255) * 4, 4); return c; }
    uint16_t c; memcpy(&c, st->clut + (i & 511) * 2, 2);
    return from16(c, fmt);
}

static void dxt_block(const uint8_t *s, int fmt, uint32_t out[16]) {
    uint16_t c0, c1;
    memcpy(&c0, s + 4, 2); memcpy(&c1, s + 6, 2);
    int r[4], g[4], b[4], a[4] = { 255, 255, 255, 255 };
    r[0] = (c0 >> 11) << 3; g[0] = ((c0 >> 5) & 63) << 2; b[0] = (c0 & 31) << 3;
    r[1] = (c1 >> 11) << 3; g[1] = ((c1 >> 5) & 63) << 2; b[1] = (c1 & 31) << 3;
    if (fmt != 8 || c0 > c1) {
        for (int k = 0; k < 2; k++) {
            r[2 + k] = (r[k] * 2 + r[1 - k]) / 3;
            g[2 + k] = (g[k] * 2 + g[1 - k]) / 3;
            b[2 + k] = (b[k] * 2 + b[1 - k]) / 3;
        }
    } else {
        r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; b[2] = (b[0] + b[1]) / 2;
        r[3] = g[3] = b[3] = a[3] = 0;
    }
    for (int i = 0; i < 16; i++) {
        int k = (s[i >> 2] >> ((i & 3) * 2)) & 3;
        out[i] = rgba(r[k], g[k], b[k], a[k]);
    }
    if (fmt == 9) {                                   /* DXT3: 4-bit alpha */
        for (int i = 0; i < 16; i++) {
            int al = (s[8 + (i >> 1)] >> ((i & 1) * 4)) & 15;
            out[i] = (out[i] & 0xFFFFFF) | ((uint32_t)(al * 17) << 24);
        }
    } else if (fmt == 10) {                           /* DXT5 */
        uint64_t bits = 0;
        memcpy(&bits, s + 8, 6);
        int al[8] = { s[14], s[15] };
        if (al[0] > al[1]) for (int i = 1; i < 7; i++) al[i + 1] = ((7 - i) * al[0] + i * al[1]) / 7;
        else {
            for (int i = 1; i < 5; i++) al[i + 1] = ((5 - i) * al[0] + i * al[1]) / 5;
            al[6] = 0; al[7] = 255;
        }
        for (int i = 0; i < 16; i++)
            out[i] = (out[i] & 0xFFFFFF) | ((uint32_t)al[(bits >> (3 * i)) & 7] << 24);
    }
}

static void decode(const psp_draw_state *st, texture *t, const uint8_t *src) {
    int fmt = (int)t->fmt, w = t->w, h = t->h;
    if (fmt >= 8) {
        int bs = fmt == 8 ? 8 : 16, bw = (int)(t->bufw / 4);
        for (int by = 0; by < (h + 3) / 4; by++)
            for (int bx = 0; bx < (w + 3) / 4; bx++) {
                uint32_t px[16];
                dxt_block(src + (size_t)(by * bw + bx) * bs, fmt, px);
                for (int y = 0; y < 4 && by * 4 + y < h; y++)
                    for (int x = 0; x < 4 && bx * 4 + x < w; x++)
                        t->px[(by * 4 + y) * w + bx * 4 + x] = px[y * 4 + x];
            }
        return;
    }
    int bpp = BPP[fmt];
    uint32_t rowb = t->bufw * (uint32_t)bpp / 8;
    uint32_t lut[256];
    if (fmt == 4 || fmt == 5)
        for (int i = 0; i < (fmt == 4 ? 16 : 256); i++) lut[i] = clut_color(st, (uint32_t)i);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t bx = (uint32_t)(x * bpp) / 8, off;
            if (t->swz) off = ((uint32_t)(y / 8) * (rowb / 16) + bx / 16) * 128 + (uint32_t)(y % 8) * 16 + bx % 16;
            else        off = (uint32_t)y * rowb + bx;
            uint32_t c = 0;
            switch (fmt) {
            case 3: memcpy(&c, src + off, 4); break;
            case 4: c = lut[(src[off] >> ((x & 1) * 4)) & 15]; break;
            case 5: c = lut[src[off]]; break;
            case 6: { uint16_t v; memcpy(&v, src + off, 2); c = clut_color(st, v); break; }
            case 7: { uint32_t v; memcpy(&v, src + off, 4); c = clut_color(st, v); break; }
            default: { uint16_t v; memcpy(&v, src + off, 2); c = from16(v, fmt); break; }
            }
            t->px[y * w + x] = c;
        }
    }
}

static const texture *get_texture(const psp_draw_state *st) {
    const uint32_t *r = st->reg;
    uint32_t addr = (r[0xA0] & 0xFFFFF0) | ((r[0xA8] & 0x0F0000) << 8);
    uint32_t bufw = r[0xA8] & 0x7FF, fmt = r[0xC3] & 15, swz = r[0xC2] & 1;
    int lw = r[0xB8] & 15, lh = (r[0xB8] >> 8) & 15;
    if (lw > 9) lw = 9;
    if (lh > 9) lh = 9;
    int w = 1 << lw, h = 1 << lh;
    if (fmt > 10) return NULL;
    if (!bufw) bufw = (uint32_t)w;
    uint32_t clutkey = 0;
    if (fmt >= 4 && fmt <= 7)
        clutkey = (uint32_t)hash_bytes(st->clut, 1024, r[0xC5] + 1) | 1;

    texture *t = NULL, *old = &g_tex[0];
    for (int i = 0; i < NTEX; i++) {
        texture *c = &g_tex[i];
        if (c->px && c->addr == addr && c->bufw == bufw && c->fmt == fmt && c->swz == swz &&
            c->clutkey == clutkey && c->w == w && c->h == h) { t = c; break; }
        if (c->used < old->used) old = c;
    }
    if (t && t->serial == st->serial) { t->used = ++g_tick; return t; }

    uint32_t len;
    int rows = h;                                   /* rows that exist in memory */
    if (fmt >= 8) len = bufw / 4 * (uint32_t)((h + 3) / 4) * (fmt == 8 ? 8u : 16u);
    else {
        uint32_t rowb = bufw * (uint32_t)BPP[fmt] / 8;
        if (swz && rowb < 16) rowb = 16;
        len = rowb * (uint32_t)(swz ? (h + 7) & ~7 : h);
        /* A screen-sized effect samples the frame buffer as a 512x512 texture,
         * which runs past the end of VRAM: keep the rows that are there. */
        const uint32_t a = addr & 0x1FFFFFFFu;
        if (a >= PSP_VRAM_BASE && a < PSP_VRAM_BASE + 0x800000u) {
            const uint32_t left = PSP_VRAM_SIZE - (a & (PSP_VRAM_SIZE - 1));
            if (len > left) {
                rows = (int)(left / rowb);
                if (swz) rows &= ~7;
                if (rows > h) rows = h;
                len = rowb * (uint32_t)rows;
            }
        }
    }
    const uint8_t *src = range(addr, len);
    if (!src || !len) return NULL;
    uint64_t hv = hash_bytes(src, len, len);

    if (t && t->hash == hv) { t->serial = st->serial; t->used = ++g_tick; return t; }
    if (!t) {
        t = old;
        t->addr = addr; t->bufw = bufw; t->fmt = fmt; t->swz = swz; t->clutkey = clutkey;
        t->w = w; t->h = h;
    }
    size_t need = (size_t)w * (size_t)h;
    if (need > t->cap) {
        uint32_t *n = (uint32_t *)realloc(t->px, need * 4);
        if (!n) return NULL;
        t->px = n; t->cap = need;
    }
    t->hash = hv; t->serial = st->serial; t->used = ++g_tick;
    static uint64_t generation;
    t->gen = ++generation;
    t->h = rows;
    decode(st, t, src);
    t->h = h;
    memset(t->px + (size_t)rows * (size_t)w, 0, (size_t)(h - rows) * (size_t)w * 4);
    return t;
}

int psp_render_texture(const psp_draw_state *st, psp_texture_info *out) {
    const texture *t = get_texture(st);
    if (!t) return 0;
    out->px = t->px; out->w = t->w; out->h = t->h;
    out->slot = (uint32_t)(t - g_tex); out->gen = t->gen;
    return 1;
}

void (*psp_render_before_read)(uint32_t addr, uint32_t len);
void (*psp_render_after_write)(uint32_t addr, uint32_t len);

/* ---- per-draw state ------------------------------------------------------ */

typedef struct {
    uint8_t *fb; uint16_t *zb;
    int fbfmt, fbw, zbw, x0, y0, x1, y1;           /* scissor, inclusive */
    const texture *tex;
    int clampu, clampv, linear, tfunc, talpha, dbl;
    uint32_t env;
    int ztest, zfunc, zwrite, atest, afunc, aref, amask;
    int blend, sfac, dfac, beq; uint32_t sfix, dfix;
    int fog; uint32_t fogc;
    int clear, ccolor, calpha, cdepth;
    /* The stencil lives in the alpha channel of the colour buffer. */
    int stest, sfunc, sref, smask, sfail, zfail, zpass, sfmt;
    uint32_t pmask;
    int gouraud;
    int band, nbands;            /* draw only the rows this band owns */
    int scale;                   /* above 1 when fb is a high resolution copy */
    uint8_t *gfb;                /* then: the guest buffer behind it */
    int gfmt, gfbw;
} raster;

static inline int mine(const raster *s, int y) {
    return s->nbands <= 1 || (y / BAND_ROWS) % s->nbands == s->band;
}

/* ---- internal resolution ------------------------------------------------- */

/* Above 1x, draws into display-sized buffers (stride 512) go to a larger copy
 * kept beside VRAM. After each draw the guest buffer receives every second
 * pixel of it, so whatever reads VRAM (textures, the CPU) still sees the
 * picture at the PSP's size. Writes the CPU makes into VRAM are not copied
 * the other way; the presenter shows them at 1x. */
#define HI_W 512
#define HI_H 272
#define HI_TARGETS 4
#define HI_MAX 4

typedef struct { uint32_t addr; uint32_t *color; uint16_t *z; } hi_target;
static hi_target g_hi[HI_TARGETS];
static int g_scale = 1;

void psp_render_set_scale(int scale) {
    g_scale = scale < 1 ? 1 : scale > HI_MAX ? HI_MAX : scale;
}
int psp_render_scale(void) { return g_scale; }

static hi_target *hi_find(uint32_t addr) {
    for (int i = 0; i < HI_TARGETS; i++)
        if (g_hi[i].color && g_hi[i].addr == addr) return &g_hi[i];
    return NULL;
}

static hi_target *hi_get(uint32_t addr, const uint8_t *guest, int fmt) {
    hi_target *t = hi_find(addr);
    if (t) return t;
    for (int i = 0; i < HI_TARGETS && !t; i++)
        if (!g_hi[i].color) t = &g_hi[i];
    if (!t) return NULL;
    const int k = g_scale;
    const size_t n = (size_t)HI_W * HI_H * (size_t)(k * k);
    t->color = (uint32_t *)malloc(n * sizeof *t->color);
    t->z = (uint16_t *)calloc(n, sizeof *t->z);
    if (!t->color || !t->z) {
        free(t->color); free(t->z);
        t->color = NULL; t->z = NULL;
        return NULL;
    }
    t->addr = addr;
    for (int y = 0; y < HI_H * k; y++)
        for (int x = 0; x < HI_W * k; x++) {
            const size_t at = (size_t)(y / k) * HI_W + (size_t)(x / k);
            t->color[(size_t)y * HI_W * k + x] =
                fmt == 3 ? ((const uint32_t *)(const void *)guest)[at]
                         : from16(((const uint16_t *)(const void *)guest)[at], fmt);
        }
    return t;
}

/* Point the raster at the high resolution copy of its target, if it has one. */
static void hi_redirect(raster *s, uint32_t fbaddr) {
    s->scale = 1;
    const int k = g_scale;
    if (k == 1 || s->fbw != HI_W || s->y1 >= HI_H) return;
    if (!range(fbaddr, HI_W * HI_H * (s->fbfmt == 3 ? 4u : 2u))) return;
    hi_target *t = hi_get(fbaddr, s->fb, s->fbfmt);
    if (!t) return;
    s->gfb = s->fb; s->gfmt = s->fbfmt; s->gfbw = s->fbw;
    s->scale = k;
    s->fb = (uint8_t *)t->color; s->fbfmt = 3; s->fbw = HI_W * k;
    if (s->zb) { s->zb = t->z; s->zbw = HI_W * k; }
    s->x0 *= k; s->y0 *= k;
    s->x1 = (s->x1 + 1) * k - 1; s->y1 = (s->y1 + 1) * k - 1;
}

/* Copy the drawn area (high resolution pixels, far edge excluded) back. */
typedef struct { const raster *s; int x0, y0, x1, y1; } back_job;

static void back_band(void *ctx, int band, int nbands) {
    const back_job *j = (const back_job *)ctx;
    const raster *s = j->s;
    const int x0 = j->x0, y0 = j->y0, x1 = j->x1, y1 = j->y1;
    const int k = s->scale;
    for (int y = (y0 + k - 1) / k; y * k < y1; y++) {
        if (nbands > 1 && (y / BAND_ROWS) % nbands != band) continue;
        const uint32_t *src = (const uint32_t *)(const void *)s->fb + (size_t)y * k * s->fbw;
        if (s->gfmt == 3) {
            uint32_t *d = (uint32_t *)(void *)s->gfb + (size_t)y * s->gfbw;
            for (int x = (x0 + k - 1) / k; x * k < x1; x++) d[x] = src[x * k];
        } else {
            uint16_t *d = (uint16_t *)(void *)s->gfb + (size_t)y * s->gfbw;
            const int from = (x0 + k - 1) / k, to = (x1 + k - 1) / k;
            /* One loop per format, so the compiler can vectorise it. */
            if (s->gfmt == 0) for (int x = from; x < to; x++) d[x] = to16(src[x * k], 0);
            else if (s->gfmt == 1) for (int x = from; x < to; x++) d[x] = to16(src[x * k], 1);
            else for (int x = from; x < to; x++) d[x] = to16(src[x * k], 2);
        }
    }
}

static void hi_write_back(const raster *s, int x0, int y0, int x1, int y1) {
    back_job j = { s, x0, y0, x1, y1 };
    if (g_bands > 1 && (x1 - x0) * (y1 - y0) >= 40000) g_run(back_band, &j);
    else back_band(&j, 0, 1);
}

static int setup(const psp_draw_state *st, raster *s) {
    const uint32_t *r = st->reg;
    memset(s, 0, sizeof *s);
    s->fbfmt = r[0xD2] & 3;
    s->fbw = r[0x9D] & 0x7FC;
    uint32_t fbaddr = PSP_VRAM_BASE | (r[0x9C] & (PSP_VRAM_SIZE - 1) & ~15u);
    if (!s->fbw) return 0;
    s->x0 = r[0xD4] & 1023; s->y0 = (r[0xD4] >> 10) & 1023;
    s->x1 = r[0xD5] & 1023; s->y1 = (r[0xD5] >> 10) & 1023;
    if (!r[0xD5]) { s->x1 = 479; s->y1 = 271; }
    if (s->x1 >= s->fbw) s->x1 = s->fbw - 1;
    if (s->y1 > 511) s->y1 = 511;
    s->fb = range(fbaddr, (uint32_t)(s->fbw * (s->y1 + 1)) * (s->fbfmt == 3 ? 4u : 2u));
    if (!s->fb) return 0;

    s->clear = r[0xD3] & 1;
    s->ccolor = (r[0xD3] >> 8) & 1; s->calpha = (r[0xD3] >> 9) & 1; s->cdepth = (r[0xD3] >> 10) & 1;
    s->zbw = r[0x9F] & 0x7FC;
    s->ztest = !s->clear && (r[0x23] & 1);
    s->zfunc = r[0xDE] & 7;
    s->zwrite = s->clear ? s->cdepth : (s->ztest && !(r[0xE7] & 1));
    if ((s->ztest || s->zwrite) && s->zbw) {
        uint32_t zaddr = PSP_VRAM_BASE | (r[0x9E] & (PSP_VRAM_SIZE - 1) & ~15u);
        int h = s->y1 + 1;
        s->zb = (uint16_t *)(void *)range(zaddr, (uint32_t)(s->zbw * h) * 2u);
        if (s->x1 >= s->zbw) s->x1 = s->zbw - 1;
    }
    if (!s->zb) s->ztest = s->zwrite = 0;
    hi_redirect(s, fbaddr);
    s->gouraud = r[0x50] & 1;
    if (s->clear) return 1;

    s->stest = r[0x24] & 1;
    s->sfunc = r[0xDC] & 7; s->sref = (r[0xDC] >> 8) & 255; s->smask = (r[0xDC] >> 16) & 255;
    s->sfail = r[0xDD] & 7; s->zfail = (r[0xDD] >> 8) & 7; s->zpass = (r[0xDD] >> 16) & 7;
    s->sfmt = r[0xD2] & 3;

    s->tex = (r[0x1E] & 1) ? get_texture(st) : NULL;
    s->clampu = r[0xC7] & 1; s->clampv = (r[0xC7] >> 8) & 1;
    s->linear = (r[0xC6] >> 8) & 1;
    s->tfunc = r[0xC9] & 7; s->talpha = (r[0xC9] >> 8) & 1; s->dbl = (r[0xC9] >> 16) & 1;
    s->env = r[0xCA];
    s->atest = r[0x22] & 1; s->afunc = r[0xDB] & 7;
    s->aref = (r[0xDB] >> 8) & 255; s->amask = (r[0xDB] >> 16) & 255;
    s->aref &= s->amask;
    s->blend = r[0x21] & 1; s->sfac = r[0xDF] & 15; s->dfac = (r[0xDF] >> 4) & 15; s->beq = (r[0xDF] >> 8) & 7;
    s->sfix = r[0xE0]; s->dfix = r[0xE1];
    s->fog = r[0x1F] & 1; s->fogc = r[0xCF];
    s->pmask = (r[0xE8] & 0xFFFFFF) | ((r[0xE9] & 255) << 24);
    return 1;
}

/* ---- pixel pipeline ------------------------------------------------------ */

static inline int compare(int func, int v, int ref) {
    switch (func) {
    case 0: return 0;
    case 1: return 1;
    case 2: return v == ref;
    case 3: return v != ref;
    case 4: return v < ref;
    case 5: return v <= ref;
    case 6: return v > ref;
    default: return v >= ref;
    }
}

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static inline int wrap(int c, int size, int clamp) {
    if (clamp) return c < 0 ? 0 : c >= size ? size - 1 : c;
    return c & (size - 1);
}

static inline uint32_t sample(const raster *s, float u, float v) {
    const texture *t = s->tex;
    if (!(u > -1e6f && u < 1e6f)) u = 0;
    if (!(v > -1e6f && v < 1e6f)) v = 0;
    if (!s->linear) {
        int x = wrap((int)floorf(u), t->w, s->clampu), y = wrap((int)floorf(v), t->h, s->clampv);
        return t->px[y * t->w + x];
    }
    int fu = (int)floorf(u * 256.0f) - 128, fv = (int)floorf(v * 256.0f) - 128;
    int x = fu >> 8, y = fv >> 8, ax = fu & 255, ay = fv & 255;
    int x0 = wrap(x, t->w, s->clampu), x1 = wrap(x + 1, t->w, s->clampu);
    int y0 = wrap(y, t->h, s->clampv) * t->w, y1 = wrap(y + 1, t->h, s->clampv) * t->w;
    uint32_t a = t->px[y0 + x0], b = t->px[y0 + x1], c = t->px[y1 + x0], d = t->px[y1 + x1];
    if (a == b && a == c && a == d) return a;
    /* Two channels per 64 bit multiply, 32 bits each: same result as one by one. */
#define PAIR(p, sh) ((uint64_t)(((p) >> (sh)) & 255u) | (uint64_t)(((p) >> ((sh) + 16)) & 255u) << 32)
    uint32_t out = 0;
    for (int sh = 0; sh < 16; sh += 8) {
        const uint64_t top = PAIR(a, sh) * (uint64_t)(256 - ax) + PAIR(b, sh) * (uint64_t)ax;
        const uint64_t bot = PAIR(c, sh) * (uint64_t)(256 - ax) + PAIR(d, sh) * (uint64_t)ax;
        const uint64_t mix = top * (uint64_t)(256 - ay) + bot * (uint64_t)ay;
        out |= (uint32_t)((mix >> 16) & 255u) << sh;
        out |= (uint32_t)((mix >> 48) & 255u) << (sh + 16);
    }
#undef PAIR
    return out;
}

static inline uint32_t texfunc(const raster *s, uint32_t tx, uint32_t c) {
    int r, g, b, a = CA(c);
    switch (s->tfunc) {
    case 0:   /* modulate */
        r = (CR(c) * (CR(tx) + 1)) >> 8; g = (CG(c) * (CG(tx) + 1)) >> 8; b = (CB(c) * (CB(tx) + 1)) >> 8;
        if (s->talpha) a = (a * (CA(tx) + 1)) >> 8;
        break;
    case 1:   /* decal */
        if (s->talpha) {
            int ta = CA(tx);
            r = (CR(tx) * ta + CR(c) * (255 - ta)) / 255;
            g = (CG(tx) * ta + CG(c) * (255 - ta)) / 255;
            b = (CB(tx) * ta + CB(c) * (255 - ta)) / 255;
        } else { r = CR(tx); g = CG(tx); b = CB(tx); }
        break;
    case 2:   /* blend with the environment colour */
        r = (CR(c) * (255 - CR(tx)) + CR(s->env) * CR(tx)) / 255;
        g = (CG(c) * (255 - CG(tx)) + CG(s->env) * CG(tx)) / 255;
        b = (CB(c) * (255 - CB(tx)) + CB(s->env) * CB(tx)) / 255;
        if (s->talpha) a = (a * (CA(tx) + 1)) >> 8;
        break;
    case 3:   /* replace */
        r = CR(tx); g = CG(tx); b = CB(tx);
        if (s->talpha) a = CA(tx);
        break;
    default:  /* add */
        r = CR(c) + CR(tx); g = CG(c) + CG(tx); b = CB(c) + CB(tx);
        if (s->talpha) a = (a * (CA(tx) + 1)) >> 8;
        break;
    }
    if (s->dbl) { r *= 2; g *= 2; b *= 2; }
    return rgba(clamp255(r), clamp255(g), clamp255(b), a);
}

/* Factor as per-channel 0..255; `other` is dst for the source factor and
 * src for the destination factor. */
static inline void factor(int f, uint32_t other, int sa, int da, uint32_t fix, int out[3]) {
    int v;
    switch (f) {
    case 0: out[0] = CR(other); out[1] = CG(other); out[2] = CB(other); return;
    case 1: out[0] = 255 - CR(other); out[1] = 255 - CG(other); out[2] = 255 - CB(other); return;
    case 2: v = sa; break;
    case 3: v = 255 - sa; break;
    case 4: v = da; break;
    case 5: v = 255 - da; break;
    case 6: v = clamp255(2 * sa); break;
    case 7: v = 255 - clamp255(2 * sa); break;
    case 8: v = clamp255(2 * da); break;
    case 9: v = 255 - clamp255(2 * da); break;
    default: out[0] = CR(fix); out[1] = CG(fix); out[2] = CB(fix); return;
    }
    out[0] = out[1] = out[2] = v;
}

static inline uint32_t blend(const raster *s, uint32_t src, uint32_t dst) {
    int sf[3], df[3], out[3];
    factor(s->sfac, dst, CA(src), CA(dst), s->sfix, sf);
    factor(s->dfac, src, CA(src), CA(dst), s->dfix, df);
    for (int k = 0; k < 3; k++) {
        int a = (int)((src >> (8 * k)) & 255), b = (int)((dst >> (8 * k)) & 255);
        int x = (a * (sf[k] + (sf[k] >> 7))) >> 8, y = (b * (df[k] + (df[k] >> 7))) >> 8;
        switch (s->beq) {
        case 0: out[k] = x + y; break;
        case 1: out[k] = x - y; break;
        case 2: out[k] = y - x; break;
        case 3: out[k] = a < b ? a : b; break;
        case 4: out[k] = a > b ? a : b; break;
        default: out[k] = abs(a - b); break;
        }
        out[k] = clamp255(out[k]);
    }
    return rgba(out[0], out[1], out[2], CA(src));
}

/* The stencil value after `op`, in the precision of the guest buffer. */
static inline int stencil_op(const raster *s, int op, int a) {
    const int step = s->sfmt == 1 ? 255 : s->sfmt == 2 ? 17 : 1;
    int v;
    switch (op) {
    case 1: v = 0; break;
    case 2: v = s->sref; break;
    case 3: v = 255 - a; break;
    case 4: v = clamp255(a + step); break;
    case 5: v = clamp255(a - step); break;
    default: return a;
    }
    if (s->sfmt == 1) v = v & 0x80 ? 255 : 0;
    else if (s->sfmt == 2) v = (v >> 4) * 17;
    return v;
}

/* A fragment that failed a test still updates the stencil. */
static void stencil_fail(const raster *s, int x, int y, int op) {
    if (!op || s->sfmt == 0) return;
    if (s->fbfmt == 3) {
        uint32_t *p = (uint32_t *)(void *)s->fb + y * s->fbw + x;
        *p = (*p & 0x00FFFFFFu) | (uint32_t)stencil_op(s, op, (int)(*p >> 24)) << 24;
    } else {
        uint16_t *p = (uint16_t *)(void *)s->fb + y * s->fbw + x;
        const uint32_t d = from16(*p, s->fbfmt);
        *p = to16((d & 0x00FFFFFFu) | (uint32_t)stencil_op(s, op, (int)(d >> 24)) << 24, s->fbfmt);
    }
}

static inline void pixel(const raster *s, int x, int y, int z, float u, float v,
                         uint32_t col, float fog) {
    uint16_t *zp = s->zb ? s->zb + y * s->zbw + x : NULL;
    if (z < 0) z = 0; else if (z > 65535) z = 65535;
    const int hidden = s->ztest && !compare(s->zfunc, z, *zp);
    if (hidden && !s->stest) return;

    uint32_t c = col;
    if (s->tex) c = texfunc(s, sample(s, u, v), c);
    if (s->atest && !compare(s->afunc, CA(c) & s->amask, s->aref)) return;
    if (s->fog) {
        int f = fog >= 1.0f ? 256 : fog <= 0.0f ? 0 : (int)(fog * 256.0f);
        if (f < 256)
            c = rgba((CR(c) * f + CR(s->fogc) * (256 - f)) >> 8, (CG(c) * f + CG(s->fogc) * (256 - f)) >> 8,
                     (CB(c) * f + CB(s->fogc) * (256 - f)) >> 8, CA(c));
    }
    if (s->stest) {
        const uint32_t d = s->fbfmt == 3 ? ((const uint32_t *)(const void *)s->fb)[y * s->fbw + x]
                         : from16(((const uint16_t *)(const void *)s->fb)[y * s->fbw + x], s->fbfmt);
        const int a = s->sfmt == 0 ? 0 : (int)(d >> 24);
        if (!compare(s->sfunc, s->sref & s->smask, a & s->smask)) { stencil_fail(s, x, y, s->sfail); return; }
        if (hidden) { stencil_fail(s, x, y, s->zfail); return; }
    }
    if (s->zwrite) *zp = (uint16_t)z;

    uint32_t dst = 0;
    /* Outside clear mode the fragment's alpha never reaches the buffer. */
    int need_dst = !s->clear || !(s->ccolor && s->calpha);
    if (s->fbfmt == 3) {
        uint32_t *p = (uint32_t *)(void *)s->fb + y * s->fbw + x;
        if (need_dst) dst = *p;
        if (s->blend) c = blend(s, c, dst);
        if (s->clear) {
            if (!s->ccolor) c = (c & 0xFF000000u) | (dst & 0xFFFFFF);
            if (!s->calpha) c = (c & 0xFFFFFF) | (dst & 0xFF000000u);
        } else {
            const int a = s->stest ? stencil_op(s, s->zpass, (int)(dst >> 24)) : (int)(dst >> 24);
            c = (c & 0x00FFFFFFu) | (uint32_t)a << 24;
            if (s->pmask) c = (c & ~s->pmask) | (dst & s->pmask);
        }
        *p = c;
    } else {
        uint16_t *p = (uint16_t *)(void *)s->fb + y * s->fbw + x;
        if (need_dst) dst = from16(*p, s->fbfmt);
        if (s->blend) c = blend(s, c, dst);
        if (s->clear) {
            if (!s->ccolor) c = (c & 0xFF000000u) | (dst & 0xFFFFFF);
            if (!s->calpha) c = (c & 0xFFFFFF) | (dst & 0xFF000000u);
        } else {
            const int a = s->stest ? stencil_op(s, s->zpass, (int)(dst >> 24)) : (int)(dst >> 24);
            c = (c & 0x00FFFFFFu) | (uint32_t)a << 24;
            if (s->pmask) c = (c & ~s->pmask) | (dst & s->pmask);
        }
        *p = to16(c, s->fbfmt);
    }
    g_pixels++;
}

/* ---- primitives ---------------------------------------------------------- */

static inline int sub(float v) {          /* 28.4 fixed point, bounded */
    if (!(v > -8192.0f)) v = -8192.0f;
    if (v > 8192.0f) v = 8192.0f;
    return (int)lrintf(v * 16.0f);
}

static void triangle(const raster *s, const psp_vertex *a, const psp_vertex *b, const psp_vertex *c) {
    int ax = sub(a->x), ay = sub(a->y), bx = sub(b->x), by = sub(b->y), cx = sub(c->x), cy = sub(c->y);
    int64_t area = (int64_t)(bx - ax) * (cy - ay) - (int64_t)(by - ay) * (cx - ax);
    if (!area) return;
    const psp_vertex *flat = c;
    if (area < 0) {
        const psp_vertex *t = b; b = c; c = t;
        int i = bx; bx = cx; cx = i; i = by; by = cy; cy = i;
        area = -area;
    }
    int minx = (ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx)) >> 4;
    int maxx = (ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx)) >> 4;
    int miny = (ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy)) >> 4;
    int maxy = (ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy)) >> 4;
    if (minx < s->x0) minx = s->x0;
    if (miny < s->y0) miny = s->y0;
    if (maxx > s->x1) maxx = s->x1;
    if (maxy > s->y1) maxy = s->y1;
    if (minx > maxx || miny > maxy) return;

    /* Edge i is opposite vertex i. Top and left edges own their pixels. */
    const int ex[3][4] = { { bx, by, cx, cy }, { cx, cy, ax, ay }, { ax, ay, bx, by } };
    int64_t row[3], dx[3], dy[3];
    int bias[3];
    for (int i = 0; i < 3; i++) {
        int x0 = ex[i][0], y0 = ex[i][1], x1 = ex[i][2], y1 = ex[i][3];
        int px = minx * 16 + 8, py = miny * 16 + 8;
        row[i] = (int64_t)(x1 - x0) * (py - y0) - (int64_t)(y1 - y0) * (px - x0);
        dx[i] = -(int64_t)(y1 - y0) * 16;
        dy[i] = (int64_t)(x1 - x0) * 16;
        bias[i] = (y1 < y0 || (y1 == y0 && x1 > x0)) ? 0 : -1;
    }
    float inv = 1.0f / (float)area;
    float uw[3] = { a->u * a->rhw, b->u * b->rhw, c->u * c->rhw };
    float vw[3] = { a->v * a->rhw, b->v * b->rhw, c->v * c->rhw };
    int smooth = s->gouraud && (a->rgba != b->rgba || a->rgba != c->rgba);

    for (int y = miny; y <= maxy; y++) {
        if (!mine(s, y)) { row[0] += dy[0]; row[1] += dy[1]; row[2] += dy[2]; continue; }
        int64_t e0 = row[0], e1 = row[1], e2 = row[2];
        int inside = 0;
        for (int x = minx; x <= maxx; x++) {
            if ((e0 + bias[0]) >= 0 && (e1 + bias[1]) >= 0 && (e2 + bias[2]) >= 0) {
                inside = 1;
                float l0 = (float)e0 * inv, l1 = (float)e1 * inv, l2 = 1.0f - l0 - l1;
                int z = (int)(l0 * a->z + l1 * b->z + l2 * c->z + 0.5f);
                float u = 0, v = 0, fog = 1;
                if (s->tex) {
                    float w = 1.0f / (l0 * a->rhw + l1 * b->rhw + l2 * c->rhw);
                    u = (l0 * uw[0] + l1 * uw[1] + l2 * uw[2]) * w;
                    v = (l0 * vw[0] + l1 * vw[1] + l2 * vw[2]) * w;
                }
                if (s->fog) fog = l0 * a->fog + l1 * b->fog + l2 * c->fog;
                uint32_t col = flat->rgba;
                if (smooth) {
                    col = 0;
                    for (int k = 0; k < 32; k += 8)
                        col |= (uint32_t)clamp255((int)(l0 * ((a->rgba >> k) & 255) + l1 * ((b->rgba >> k) & 255) +
                                                        l2 * ((c->rgba >> k) & 255) + 0.5f)) << k;
                }
                pixel(s, x, y, z, u, v, col, fog);
            } else if (inside) break;
            e0 += dx[0]; e1 += dx[1]; e2 += dx[2];
        }
        row[0] += dy[0]; row[1] += dy[1]; row[2] += dy[2];
    }
}

/* ---- rectangles ---------------------------------------------------------- */

/* Menus and 2D scenes are flat, screen-aligned rectangles (sprites, or two
 * triangles). They need no edge tests, barycentrics or perspective divide, so
 * they get their own loops; the per-pixel rules are those of pixel(). */
typedef struct {
    int x0, x1, y0, y1;          /* pixels, far edge excluded */
    float u0, v0, du, dv, ox, oy;/* u = u0 + (x + 0.5 - ox) * du */
    uint32_t col;
    int z;
} rect;

static void clear_rect(const raster *s, const rect *q) {
    const uint32_t keep = (s->ccolor ? 0 : 0x00FFFFFFu) | (s->calpha ? 0 : 0xFF000000u);
    const uint16_t keep16 = keep ? to16(keep, s->fbfmt) : 0;
    const uint16_t set16 = (uint16_t)(to16(q->col, s->fbfmt) & ~keep16);
    for (int y = q->y0; y < q->y1; y++) {
        if (!mine(s, y)) continue;
        if (s->zwrite) {
            uint16_t *zp = s->zb + y * s->zbw;
            for (int x = q->x0; x < q->x1; x++) zp[x] = (uint16_t)q->z;
        }
        if (keep == 0xFFFFFFFFu) continue;
        if (s->fbfmt == 3) {
            uint32_t *p = (uint32_t *)(void *)s->fb + y * s->fbw;
            if (!keep) for (int x = q->x0; x < q->x1; x++) p[x] = q->col;
            else for (int x = q->x0; x < q->x1; x++) p[x] = (p[x] & keep) | (q->col & ~keep);
        } else {
            uint16_t *p = (uint16_t *)(void *)s->fb + y * s->fbw;
            if (!keep16) for (int x = q->x0; x < q->x1; x++) p[x] = set16;
            else for (int x = q->x0; x < q->x1; x++) p[x] = (uint16_t)((p[x] & keep16) | set16);
        }
    }
}

/* src over dst as in fill_rect, red and blue in one multiply. The two weights
 * add up to 256, so no channel can carry into the next. */
static inline uint32_t over_pixel(uint32_t c, uint32_t dst) {
    const uint32_t a = c >> 24, na = 255 - a, sf = a + (a >> 7), df = na + (na >> 7);
    const uint32_t rb = ((((c & 0x00FF00FFu) * sf) >> 8) & 0x00FF00FFu) +
                        ((((dst & 0x00FF00FFu) * df) >> 8) & 0x00FF00FFu);
    const uint32_t g = ((((c & 0x0000FF00u) * sf) >> 8) & 0x0000FF00u) +
                       ((((dst & 0x0000FF00u) * df) >> 8) & 0x0000FF00u);
    return rb | g | (dst & 0xFF000000u);
}

/* The two fills that make up nearly all of the 2D drawing, into a 16 bit
 * buffer with no blending or the usual "source over". Same result, pixel for
 * pixel, as the general loop in fill_rect. */

/* One colour over a rectangle. A channel of the result depends only on the
 * same channel underneath, so it comes from a small table. */
static void flat32(const raster *s, const rect *q) {
    const int zt = s->ztest && s->zfunc != 1, blended = s->blend && CA(q->col) != 255;
    for (int y = q->y0; y < q->y1; y++) {
        if (!mine(s, y)) continue;
        const uint16_t *zp = zt ? s->zb + y * s->zbw : NULL;
        uint16_t *zw = s->zwrite ? s->zb + y * s->zbw : NULL;
        uint32_t *p = (uint32_t *)(void *)s->fb + y * s->fbw;
        if (!zp) {                      /* plain loops, so they vectorise */
            if (zw) for (int x = q->x0; x < q->x1; x++) zw[x] = (uint16_t)q->z;
            if (blended) for (int x = q->x0; x < q->x1; x++) p[x] = over_pixel(q->col, p[x]);
            else for (int x = q->x0; x < q->x1; x++) p[x] = (q->col & 0x00FFFFFFu) | (p[x] & 0xFF000000u);
            continue;
        }
        for (int x = q->x0; x < q->x1; x++) {
            if (!compare(s->zfunc, q->z, zp[x])) continue;
            if (zw) zw[x] = (uint16_t)q->z;
            p[x] = blended ? over_pixel(q->col, p[x]) : (q->col & 0x00FFFFFFu) | (p[x] & 0xFF000000u);
        }
    }
}

static void flat16(const raster *s, const rect *q) {
    static const uint16_t MASK[3][4] = { { 0x001F, 0x07E0, 0xF800, 0 },
                                         { 0x001F, 0x03E0, 0x7C00, 0x8000 },
                                         { 0x000F, 0x00F0, 0x0F00, 0xF000 } };
    static const uint8_t SHIFT[3][3] = { { 0, 5, 11 }, { 0, 5, 10 }, { 0, 4, 8 } };
    const int fmt = s->fbfmt, a = CA(q->col), na = 255 - a;
    const int sf = a + (a >> 7), df = na + (na >> 7);
    const int zt = s->ztest && s->zfunc != 1, blended = s->blend && a != 255;
    uint16_t lut[3][64], fixed = to16(q->col, fmt);

    if (blended) {
        for (int c = 0; c < 3; c++) {
            const int shift = SHIFT[fmt][c], n = MASK[fmt][c] >> shift;
            for (int i = 0; i <= n; i++) {
                const uint32_t dst = from16((uint32_t)i << shift, fmt);
                const uint32_t o = rgba(((CR(q->col) * sf) >> 8) + ((CR(dst) * df) >> 8),
                                        ((CG(q->col) * sf) >> 8) + ((CG(dst) * df) >> 8),
                                        ((CB(q->col) * sf) >> 8) + ((CB(dst) * df) >> 8), a);
                lut[c][i] = (uint16_t)(to16(o, fmt) & MASK[fmt][c]);
            }
        }
        fixed &= MASK[fmt][3];
    }
    const uint16_t amask = MASK[fmt][3];
    const int sg = SHIFT[fmt][1], sb = SHIFT[fmt][2];
    const int mr = MASK[fmt][0], mg = MASK[fmt][1] >> sg, mb = MASK[fmt][2] >> sb;

    for (int y = q->y0; y < q->y1; y++) {
        if (!mine(s, y)) continue;
        const uint16_t *zp = zt ? s->zb + y * s->zbw : NULL;
        uint16_t *zw = s->zwrite ? s->zb + y * s->zbw : NULL;
        uint16_t *p = (uint16_t *)(void *)s->fb + y * s->fbw;
        for (int x = q->x0; x < q->x1; x++) {
            if (zp && !compare(s->zfunc, q->z, zp[x])) continue;
            if (zw) zw[x] = (uint16_t)q->z;
            const uint32_t d = p[x];
            p[x] = (uint16_t)((blended ? (lut[0][d & mr] | lut[1][(d >> sg) & mg] | lut[2][(d >> sb) & mb])
                                       : (fixed & ~amask)) | (d & amask));
        }
    }
}

/* Unfiltered texels passed straight through. */
static inline void copy_as(const raster *s, const rect *q, int fmt) {
    const texture *t = s->tex;
    const int zt = s->ztest && s->zfunc != 1;
    const uint32_t force = s->talpha ? 0u : 0xFF000000u;
    const int du16 = (int)lrintf(q->du * 65536.0f);
    const int64_t first = (int64_t)floor((double)(q->u0 + ((float)q->x0 + 0.5f - q->ox) * q->du) * 65536.0);
    const int64_t last = first + (int64_t)du16 * (q->x1 - 1 - q->x0);
    const int inside = first >= 0 && last >= 0 && (first >> 16) < t->w && (last >> 16) < t->w;
    uint8_t pass[256];
    for (int a = 0; a < 256; a++)
        pass[a] = (uint8_t)(!s->atest || compare(s->afunc, a & s->amask, s->aref));

    for (int y = q->y0; y < q->y1; y++) {
        if (!mine(s, y)) continue;
        const float v = q->v0 + ((float)y + 0.5f - q->oy) * q->dv;
        const uint32_t *row = t->px + (size_t)wrap((int)floorf(v), t->h, s->clampv) * (size_t)t->w;
        const uint16_t *zp = zt ? s->zb + y * s->zbw : NULL;
        uint16_t *zw = s->zwrite ? s->zb + y * s->zbw : NULL;
        uint16_t *p = (uint16_t *)(void *)s->fb + y * s->fbw;
        uint32_t *p32 = (uint32_t *)(void *)s->fb + y * s->fbw;
        int64_t u16 = first;
        for (int x = q->x0; x < q->x1; x++, u16 += du16) {
            if (zp && !compare(s->zfunc, q->z, zp[x])) continue;
            const int u = (int)(u16 >> 16);
            uint32_t c = row[inside ? u : wrap(u, t->w, s->clampu)] | force;
            const int a = CA(c);
            if (!pass[a]) continue;
            if (zw) zw[x] = (uint16_t)q->z;
            const uint32_t d = fmt == 3 ? p32[x] : from16(p[x], fmt);
            if (s->blend && a != 255) c = over_pixel(c, d);
            else c = (c & 0x00FFFFFFu) | (d & 0xFF000000u);
            if (fmt == 3) p32[x] = c;
            else p[x] = to16(c, fmt);
        }
    }
}

static void fill_rect(const raster *s, const rect *q) {
    if (q->x0 >= q->x1 || q->y0 >= q->y1) return;
    if (s->clear) { clear_rect(s, q); return; }

    const texture *t = s->tex;
    /* Texels land one to one on pixels: filtering cannot change them. */
    const float k = (float)s->scale;
    const float ex = q->u0 - q->ox / k, ey = q->v0 - q->oy / k;
    const int exact = t && q->du * k == 1.0f && q->dv * k == 1.0f && ex == floorf(ex) && ey == floorf(ey);
    const int point = t && (exact || !s->linear);
    /* White modulate passes the texel through. */
    const int copy = t && s->tfunc == 0 && !s->dbl && (q->col | (s->talpha ? 0u : 0xFF000000u)) == 0xFFFFFFFFu;
    /* Source alpha over (1 - source alpha), the usual 2D blend. */
    const int over = s->blend && s->sfac == 2 && s->dfac == 3 && s->beq == 0;
    const int du16 = (int)lrintf(q->du * 65536.0f);

    if (!s->stest && !s->pmask && (!s->blend || over) && (!t || (point && copy))) {
        const uint64_t area = (uint64_t)(q->x1 - q->x0) * (uint64_t)(q->y1 - q->y0);
        if (!t && s->atest && !compare(s->afunc, CA(q->col) & s->amask, s->aref)) {
            g_pixels += area;
            return;
        }
        if (t || s->fbfmt == 3 || area > 256) {
            if (!t && s->fbfmt == 3) flat32(s, q);
            else if (!t) flat16(s, q);
            else if (s->fbfmt == 3) copy_as(s, q, 3);
            else if (s->fbfmt == 1) copy_as(s, q, 1);
            else copy_as(s, q, s->fbfmt);
            g_pixels += area;
            return;
        }
    }

    for (int y = q->y0; y < q->y1; y++) {
        if (!mine(s, y)) continue;
        const float v = q->v0 + ((float)y + 0.5f - q->oy) * q->dv;
        const uint32_t *row = NULL;
        int64_t u16 = 0;
        if (point) {
            row = t->px + (size_t)wrap((int)floorf(v), t->h, s->clampv) * (size_t)t->w;
            u16 = (int64_t)floor((double)(q->u0 + ((float)q->x0 + 0.5f - q->ox) * q->du) * 65536.0);
        }
        const uint16_t *zp = s->ztest ? s->zb + y * s->zbw : NULL;
        uint16_t *zw = s->zwrite ? s->zb + y * s->zbw : NULL;
        uint32_t *p32 = (uint32_t *)(void *)s->fb + y * s->fbw;
        uint16_t *p16 = (uint16_t *)(void *)s->fb + y * s->fbw;

        if (s->stest) {                     /* rare in 2D: the full pipeline */
            for (int x = q->x0; x < q->x1; x++, u16 += du16) {
                const float tu = q->u0 + ((float)x + 0.5f - q->ox) * q->du;
                pixel(s, x, y, q->z, tu, v, q->col, 1.0f);
            }
            continue;
        }
        for (int x = q->x0; x < q->x1; x++, u16 += du16) {
            if (zp && !compare(s->zfunc, q->z, zp[x])) continue;
            uint32_t c = q->col;
            if (t) {
                const uint32_t tx = point ? row[wrap((int)(u16 >> 16), t->w, s->clampu)]
                                          : sample(s, q->u0 + ((float)x + 0.5f - q->ox) * q->du, v);
                c = !copy ? texfunc(s, tx, c) : s->talpha ? tx : (tx | 0xFF000000u);
            }
            if (s->atest && !compare(s->afunc, CA(c) & s->amask, s->aref)) continue;
            if (zw) zw[x] = (uint16_t)q->z;
            if (s->blend && !(over && CA(c) == 255)) {
                const uint32_t dst = s->fbfmt == 3 ? p32[x] : from16(p16[x], s->fbfmt);
                if (over) {
                    const int a = CA(c), na = 255 - a;
                    const int sf = a + (a >> 7), df = na + (na >> 7);
                    c = rgba(((CR(c) * sf) >> 8) + ((CR(dst) * df) >> 8),
                             ((CG(c) * sf) >> 8) + ((CG(dst) * df) >> 8),
                             ((CB(c) * sf) >> 8) + ((CB(dst) * df) >> 8), a);
                } else c = blend(s, c, dst);
                c = (c & 0x00FFFFFFu) | (dst & 0xFF000000u);
                if (s->pmask) c = (c & ~s->pmask) | (dst & s->pmask);
            } else {
                const uint32_t dst = s->fbfmt == 3 ? p32[x] : from16(p16[x], s->fbfmt);
                c = (c & 0x00FFFFFFu) | (dst & 0xFF000000u);
                if (s->pmask) c = (c & ~s->pmask) | (dst & s->pmask);
            }
            if (s->fbfmt == 3) p32[x] = c;
            else p16[x] = to16(c, s->fbfmt);
        }
    }
    if (!s->stest) g_pixels += (uint64_t)(q->x1 - q->x0) * (uint64_t)(q->y1 - q->y0);
}

/* Two triangles that are together one flat rectangle with an unrotated
 * texture: draw it as such. Returns 0 to take the general path. */
static int quad_as_rect(const raster *s, const psp_vertex *v) {
    if (s->fog) return 0;
    float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0;
    for (int i = 1; i < 6; i++) {
        x0 = fminf(x0, v[i].x); x1 = fmaxf(x1, v[i].x);
        y0 = fminf(y0, v[i].y); y1 = fmaxf(y1, v[i].y);
        if (v[i].rgba != v[0].rgba || v[i].z != v[0].z || v[i].rhw != v[0].rhw) return 0;
    }
    if (!(x1 > x0 && y1 > y0 && x0 > -4096 && x1 < 4096 && y0 > -4096 && y1 < 4096)) return 0;
    float u[2] = { 0, 0 }, vv[2] = { 0, 0 };
    int seen = 0, mask[2] = { 0, 0 };
    for (int i = 0; i < 6; i++) {
        if ((v[i].x != x0 && v[i].x != x1) || (v[i].y != y0 && v[i].y != y1)) return 0;
        const int cx = v[i].x == x1, cy = v[i].y == y1;
        mask[i / 3] |= 1 << (cx | cy << 1);
        if (seen & (1 << cx)) { if (u[cx] != v[i].u) return 0; }
        else { u[cx] = v[i].u; seen |= 1 << cx; }
        if (seen & (4 << cy)) { if (vv[cy] != v[i].v) return 0; }
        else { vv[cy] = v[i].v; seen |= 4 << cy; }
    }
    /* Each triangle has three corners, and they leave out opposite ones. */
    int missing[2];
    for (int k = 0; k < 2; k++) {
        int m = 15 & ~mask[k];
        if (!m || (m & (m - 1))) return 0;
        missing[k] = m == 1 ? 0 : m == 2 ? 1 : m == 4 ? 2 : 3;
    }
    if ((missing[0] ^ missing[1]) != 3) return 0;

    rect q;
    q.x0 = (sub(x0) + 7) >> 4; q.x1 = (sub(x1) + 7) >> 4;
    q.y0 = (sub(y0) + 7) >> 4; q.y1 = (sub(y1) + 7) >> 4;
    if (q.x0 < s->x0) q.x0 = s->x0;
    if (q.y0 < s->y0) q.y0 = s->y0;
    if (q.x1 > s->x1 + 1) q.x1 = s->x1 + 1;
    if (q.y1 > s->y1 + 1) q.y1 = s->y1 + 1;
    q.ox = x0; q.oy = y0; q.u0 = u[0]; q.v0 = vv[0];
    q.du = (u[1] - u[0]) / (x1 - x0); q.dv = (vv[1] - vv[0]) / (y1 - y0);
    q.col = v[0].rgba;
    q.z = (int)(v[0].z + 0.5f);
    if (q.z < 0) q.z = 0; else if (q.z > 65535) q.z = 65535;
    fill_rect(s, &q);
    return 1;
}

/* Two opposite corners of a rectangle; colour, depth and fog come from the
 * second. The far edge is exclusive so adjacent sprites tile. */
static void sprite(const raster *s, const psp_vertex *a, const psp_vertex *b) {
    float fx0 = a->x, fx1 = b->x, fy0 = a->y, fy1 = b->y;
    if (fx0 == fx1 || fy0 == fy1) return;
    float du = (b->u - a->u) / (fx1 - fx0), dv = (b->v - a->v) / (fy1 - fy0);
    float lx = fx0 < fx1 ? fx0 : fx1, hx = fx0 < fx1 ? fx1 : fx0;
    float ly = fy0 < fy1 ? fy0 : fy1, hy = fy0 < fy1 ? fy1 : fy0;
    if (!(hx > 0) || !(hy > 0) || !(lx < 4096) || !(ly < 4096)) return;
    if (lx < -4096) lx = -4096;
    if (ly < -4096) ly = -4096;
    if (hx > 4096) hx = 4096;
    if (hy > 4096) hy = 4096;
    int x0 = (int)ceilf(lx - 0.5f), x1 = (int)ceilf(hx - 0.5f);
    int y0 = (int)ceilf(ly - 0.5f), y1 = (int)ceilf(hy - 0.5f);
    if (x0 < s->x0) x0 = s->x0;
    if (y0 < s->y0) y0 = s->y0;
    if (x1 > s->x1 + 1) x1 = s->x1 + 1;
    if (y1 > s->y1 + 1) y1 = s->y1 + 1;
    int z = (int)b->z;
    if (z < 0) z = 0; else if (z > 65535) z = 65535;
    if (!s->fog || s->clear) {
        const rect q = { x0, x1, y0, y1, a->u, a->v, du, dv, fx0, fy0, b->rgba, z };
        fill_rect(s, &q);
        return;
    }
    for (int y = y0; y < y1; y++) {
        if (!mine(s, y)) continue;
        float v = a->v + ((float)y + 0.5f - fy0) * dv;
        for (int x = x0; x < x1; x++)
            pixel(s, x, y, z, a->u + ((float)x + 0.5f - fx0) * du, v, b->rgba, b->fog);
    }
}

/* Diagnostik: satu baris per jenis gambar yang baru (maks. 200), supaya
 * tampilan yang salah di konsol bisa dilacak dari log. */
static void describe(const psp_draw_state *st, const raster *s, int prim, const psp_vertex *v, int count) {
    static uint64_t seen[200];
    static int n;
    const uint32_t *r = st->reg;
    /* MHP: while ./drawflag exists, log every large 2D quad */
    const int all = access("drawflag", 0) == 0;
    if (all) { int hit = 0; for (int i = 0; i + 1 < count; i++) if (v[i].y >= 205 && v[i].y <= 260 && v[i].x >= 0 && v[i].x <= 60) hit = 1; if (!hit) return; n = 0; }
    if (n >= 200 || count < 2 || (r[0xD3] & 1 && !all)) return;
    uint32_t key[] = { (uint32_t)prim, r[0x12], r[0x1E] & 1, r[0xC3], r[0xC2], r[0xB8], r[0xC9],
                       r[0x21] & 1, r[0xDF], r[0x22] & 1, r[0xDB], v[0].rgba };
    uint64_t h = hash_bytes((const uint8_t *)key, sizeof key, 1);
    for (int i = 0; i < n; i++) if (seen[i] == h) return;
    seen[n++] = h;
    uint32_t taddr = (r[0xA0] & 0xFFFFF0) | ((r[0xA8] & 0x0F0000) << 8);
    fprintf(stderr, "draw p%d vt%06X c%08X xy(%.0f,%.0f)-(%.0f,%.0f) uv(%.0f,%.0f)-(%.0f,%.0f) "
            "tme%u %08X bw%u %06X f%u swz%06X tfunc%06X blend%u,%03X fix%06X,%06X atest%u,%06X",
            prim, r[0x12], v[0].rgba, v[0].x, v[0].y, v[1].x, v[1].y, v[0].u, v[0].v, v[1].u, v[1].v,
            r[0x1E] & 1, taddr, r[0xA8] & 0x7FF, r[0xB8], r[0xC3], r[0xC2], r[0xC9],
            r[0x21] & 1, r[0xDF], r[0xE0], r[0xE1], r[0x22] & 1, r[0xDB]);
    if (r[0x1E] & 1) {
        const uint8_t *src = range(taddr, 16);
        fprintf(stderr, " raw");
        for (int i = 0; src && i < 16; i++) fprintf(stderr, " %02X", src[i]);
        if (s->tex) {
            const texture *t = s->tex;
            fprintf(stderr, " texel %08X %08X %08X", t->px[0], t->px[(t->h / 2) * t->w + t->w / 2],
                    t->px[t->w * t->h - 1]);
        } else fprintf(stderr, " (tekstur tidak terbaca)");
        uint32_t c[4];
        memcpy(c, st->clut, 16);
        fprintf(stderr, " cmode%06X clut %08X %08X %08X %08X", r[0xC5], c[0], c[1], c[2], c[3]);
    }
    fprintf(stderr, "\n");
}

static int sw_init(int w, int h) { (void)w; (void)h; return 0; }
static void sw_shutdown(void) { }

static void draw_prims(const raster *s, int prim, const psp_vertex *v, int count) {
    if (prim == PSP_PRIM_SPRITES)
        for (int i = 0; i + 1 < count; i += 2) sprite(s, &v[i], &v[i + 1]);
    else
        for (int i = 0; i + 2 < count; i += 3) {
            if (i + 5 < count && quad_as_rect(s, &v[i])) { i += 3; continue; }
            triangle(s, &v[i], &v[i + 1], &v[i + 2]);
        }
}

typedef struct { raster s; int prim, count; const psp_vertex *v; } band_job;

static void run_band(void *ctx, int band, int nbands) {
    const band_job *j = (const band_job *)ctx;
    raster s = j->s;
    s.band = band; s.nbands = nbands;
    draw_prims(&s, j->prim, j->v, j->count);
}

/* Rough pixel count of a draw: the bounding boxes of its primitives, clipped to
 * the scissor. Waking the pool costs more than a few thousand pixels. */
static int worth_splitting(const raster *s, int prim, const psp_vertex *v, int count) {
    const int step = prim == PSP_PRIM_SPRITES ? 2 : 3;
    float total = 0;
    for (int i = 0; i + step - 1 < count; i += step) {
        float lx = v[i].x, hx = v[i].x, ly = v[i].y, hy = v[i].y;
        for (int k = 1; k < step; k++) {
            lx = fminf(lx, v[i + k].x); hx = fmaxf(hx, v[i + k].x);
            ly = fminf(ly, v[i + k].y); hy = fmaxf(hy, v[i + k].y);
        }
        lx = fmaxf(lx, (float)s->x0); hx = fminf(hx, (float)s->x1 + 1);
        ly = fmaxf(ly, (float)s->y0); hy = fminf(hy, (float)s->y1 + 1);
        if (hx > lx && hy > ly) total += (hx - lx) * (hy - ly);
        if (total >= 6000) return 1;
    }
    return 0;
}

static void rasterize(const raster *s, int prim, const psp_vertex *v, int count) {
    if (g_bands > 1 && worth_splitting(s, prim, v, count)) {
        band_job j;
        j.s = *s; j.prim = prim; j.v = v; j.count = count;
        g_run(run_band, &j);
    } else draw_prims(s, prim, v, count);
}

static void sw_draw(const psp_draw_state *st, int prim, const psp_vertex *v, int count) {
    raster s;
    if (!setup(st, &s)) return;
    describe(st, &s, prim, v, count);
    /* MHP workaround: UI texture pointer is null (+offset); draw those quads dark */
    static psp_vertex dark[256];
    if ((st->reg[0x1E] & 1) && !(st->reg[0xD3] & 1) && count <= 256 &&
        ((st->reg[0xA0] & 0xFFFFF0) | ((st->reg[0xA8] & 0x0F0000) << 8)) < 0x10000) {
        for (int i = 0; i < count; i++) { dark[i] = v[i]; dark[i].rgba = 0xB0101820u; }
        v = dark;
    }
    if (s.scale == 1) { rasterize(&s, prim, v, count); return; }

    static psp_vertex *big;
    static int cap;
    if (count <= 0) return;
    if (count > cap) {
        psp_vertex *n = (psp_vertex *)realloc(big, (size_t)count * sizeof *n);
        if (!n) return;
        big = n; cap = count;
    }
    float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
    for (int i = 0; i < count; i++) {
        big[i] = v[i];
        big[i].x *= (float)s.scale; big[i].y *= (float)s.scale;
        lx = fminf(lx, big[i].x); hx = fmaxf(hx, big[i].x);
        ly = fminf(ly, big[i].y); hy = fmaxf(hy, big[i].y);
    }
    rasterize(&s, prim, big, count);
    lx = fmaxf(lx - 1.0f, (float)s.x0); hx = fminf(hx + 1.0f, (float)s.x1 + 1);
    ly = fmaxf(ly - 1.0f, (float)s.y0); hy = fminf(hy + 1.0f, (float)s.y1 + 1);
    if (hx > lx && hy > ly) hi_write_back(&s, (int)lx, (int)ly, (int)ceilf(hx), (int)ceilf(hy));
}

/* The front buffer as RGBA8, (480 * scale) x (272 * scale), alpha full. */
static inline uint32_t opaque_of(uint32_t p, int fmt) {
    return (fmt == 3 ? p : from16(p, fmt)) | 0xFF000000u;
}

typedef struct {
    uint32_t *out; const uint8_t *src; const hi_target *t; uint32_t stride; int fmt;
} read_job;

static void read_band(void *ctx, int band, int nbands) {
    const read_job *r = (const read_job *)ctx;
    uint32_t *out = r->out;
    const uint8_t *src = r->src;
    const hi_target *t = r->t;
    const uint32_t stride = r->stride;
    const int fmt = r->fmt, k = g_scale, w = 480 * k;
    for (int y = 0; y < 272; y++) {
        if (nbands > 1 && (y / BAND_ROWS) % nbands != band) continue;
        const uint32_t *s32 = (const uint32_t *)(const void *)src + (size_t)y * stride;
        const uint16_t *s16 = (const uint16_t *)(const void *)src + (size_t)y * stride;
        uint32_t *d = out + (size_t)y * k * w;
        if (k == 1) {
            if (fmt == 3) for (int x = 0; x < 480; x++) d[x] = s32[x] | 0xFF000000u;
            else for (int x = 0; x < 480; x++) d[x] = opaque_of(s16[x], fmt);
            continue;
        }
        const uint32_t *h = t ? t->color + (size_t)y * k * HI_W * k : NULL;
        for (int x = 0; x < 480; x++) {
            const uint32_t g = fmt == 3 ? s32[x] : s16[x];
            /* Still what the draws left there: show the fine pixels. */
            const int fine = h && g == (fmt == 3 ? h[k * x] : (uint32_t)to16(h[k * x], fmt));
            const uint32_t flat = fine ? 0 : opaque_of(g, fmt);
            for (int j = 0; j < k; j++) {
                uint32_t *to = d + (size_t)j * w + (size_t)k * x;
                const uint32_t *from = fine ? h + (size_t)j * HI_W * k + (size_t)k * x : NULL;
                for (int i = 0; i < k; i++) to[i] = fine ? from[i] | 0xFF000000u : flat;
            }
        }
    }
}

int psp_render_read_display(uint32_t *out, uint32_t base, uint32_t stride, int fmt) {
    if (!base || !stride || stride > 2048) return 0;
    const uint32_t addr = PSP_VRAM_BASE | (base & (PSP_VRAM_SIZE - 1) & ~15u);
    const uint32_t in_vram = (base & 0x1F000000u) == PSP_VRAM_BASE ? addr : base;
    const uint32_t bpp = fmt == 3 ? 4u : 2u;
    const uint8_t *src = range(in_vram, (stride * 271u + 480u) * bpp);
    if (!src) return 0;
    const hi_target *t = g_scale > 1 && stride == HI_W ? hi_find(in_vram) : NULL;
    read_job j = { out, src, t, stride, fmt };
    if (g_bands > 1) g_run(read_band, &j);
    else read_band(&j, 0, 1);
    return 1;
}

const psp_render_backend psp_render_software = { "software", sw_init, sw_shutdown, sw_draw };

static void null_draw(const psp_draw_state *st, int p, const psp_vertex *v, int n) {
    (void)st; (void)p; (void)v; (void)n;
}
const psp_render_backend psp_render_null = { "null", sw_init, sw_shutdown, null_draw };

/* ---- selection ----------------------------------------------------------- */

static const psp_render_backend *g_backend = &psp_render_software;

const psp_render_backend *psp_render_current(void) { return g_backend; }
void psp_render_set_backend(const psp_render_backend *b) { if (b) g_backend = b; }

int psp_render_select(const char *name) {
    static const psp_render_backend *const all[] = { &psp_render_software, &psp_render_null };
    if (!name) return -1;
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++)
        if (strcmp(all[i]->name, name) == 0) { g_backend = all[i]; return 0; }
    return -1;
}
