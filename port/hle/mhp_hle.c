/* Firmware functions MHP3rd needs that psprecomp lacks. Fonts, video
 * and networking are stubs for now. */
#include <string.h>
#include <psprecomp/hle.h>
#include <psprecomp/mem.h>
void psp_mhp_thread_register(void);

static uint32_t blk[64];
static void AllocBlock(void) {            /* (name, type, size, opt) */
    for (int i = 0; i < 64; i++) if (!blk[i]) {
        blk[i] = psp_sysmem_alloc(psp_arg(2), psp_arg(1) == 1);
        psp_ret(blk[i] ? 0x20000u + i : SCE_KERNEL_ERROR_NO_MEMORY); return;
    }
    psp_ret(SCE_KERNEL_ERROR_NO_MEMORY);
}
static void BlockAddr(void) {
    uint32_t i = psp_arg(0) - 0x20000u;
    if (i >= 64 || !blk[i]) { psp_ret(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    psp_write32(psp_arg(1), blk[i]); psp_ret(0);
}
static void FreeBlock(void) {
    uint32_t i = psp_arg(0) - 0x20000u;
    if (i < 64 && blk[i]) { psp_sysmem_release(blk[i]); blk[i] = 0; }
    psp_ret(0);
}
static void Ok(void)   { psp_ret(0); }
static void Fail(void) { psp_ret(0x80020001u); }
static void NoMpeg(void)  { psp_ret(0x80618001u); }
static void FontNew(void)  { if (psp_arg(1)) psp_write32(psp_arg(1), 0); psp_ret(0x30000); }
static void FontNum(void)  { if (psp_arg(1)) psp_write32(psp_arg(1), 0); psp_ret(1); }
static void FontFind(void) { if (psp_arg(2)) psp_write32(psp_arg(2), 0); psp_ret(0); }
static void FontOpen(void) { if (psp_arg(3)) psp_write32(psp_arg(3), 0); psp_ret(0x30001); }
#include "font_data.h"
#define ASC 12
#define DESC 4
static void wf(uint32_t a, float v) { union { float f; uint32_t u; } x = { v }; psp_write32(a, x.u); }
static void FontInfo(void) {
    uint32_t p = psp_arg(1);
    for (int i = 0; i < 0x108; i += 4) psp_write32(p + i, 0);
    /* maxWidth maxHeight ascender descender leftX baseY minCenterX maxTopY advanceX advanceY */
    const int m[10] = { 14, 16, ASC, -DESC, 0, ASC, 7, ASC, 14, 16 };
    for (int i = 0; i < 10; i++) { psp_write32(p + i * 4, (uint32_t)(m[i] * 64)); wf(p + 40 + i * 4, m[i]); }
    psp_write16(p + 0x50, 14); psp_write16(p + 0x52, 16);
    psp_write32(p + 0x54, 95);
    psp_ret(0);
}
static int glyph(uint32_t code) {
    if (code >= 0xFF01 && code <= 0xFF5E) code -= 0xFEE0;
    if (code == 0x3000) code = ' ';
    return code >= 32 && code < 127 ? (int)code - 32 : '?' - 32;
}
static void CharInfo(void) {              /* (font, code, info*) */
    const int g = glyph(psp_arg(1) & 0xFFFF);
    uint32_t p = psp_arg(2);
    for (int i = 0; i < 0x3C; i += 4) psp_write32(p + i, 0);
    psp_write32(p + 0, GL[g].w); psp_write32(p + 4, GL[g].h);
    psp_write32(p + 8, (uint32_t)GL[g].left); psp_write32(p + 12, (uint32_t)GL[g].top);
    const int m[10] = { GL[g].w, GL[g].h, ASC, -DESC, GL[g].left, GL[g].top, 0, 0, GL[g].adv, 16 };
    for (int i = 0; i < 10; i++) psp_write32(p + 16 + i * 4, (uint32_t)(m[i] * 64));
    psp_ret(0);
}
static void CharGlyph(void) {             /* (font, code, image*) */
    const int g = glyph(psp_arg(1) & 0xFFFF);
    uint32_t p = psp_arg(2);
    const uint32_t fmt = psp_read32(p), buf = psp_read32(p + 20);
    const int x0 = (int32_t)psp_read32(p + 4) >> 6, y0 = (int32_t)psp_read32(p + 8) >> 6;
    const int bw = psp_read16(p + 12), bh = psp_read16(p + 14), bpl = psp_read16(p + 16);
    for (int y = 0; y < GL[g].h; y++) for (int x = 0; x < GL[g].w; x++) {
        const int X = x0 + x, Y = y0 + y, v = PX[GL[g].off + y * GL[g].w + x];
        if (X < 0 || Y < 0 || X >= bw || Y >= bh) continue;
        if (fmt < 2) {
            const uint32_t a = buf + Y * bpl + X / 2;
            const uint8_t o = psp_read8(a);
            psp_write8(a, (uint32_t)(X & 1) != fmt ? (o & 0x0F) | v << 4 : (o & 0xF0) | v);
        } else if (fmt == 2) psp_write8(buf + Y * bpl + X, v * 17);
    }
    psp_ret(0);
}

/* Minimal sceMpeg: movies parse, but hold no frames, so they end at once. */
static uint32_t be32(uint32_t a) { return psp_read8(a) << 24 | psp_read8(a+1) << 16 | psp_read8(a+2) << 8 | psp_read8(a+3); }
static void MpegMem(void)    { psp_ret(0x10000); }
static void MpegRbMem(void)  { psp_ret(psp_arg(0) * (104 + 2048)); }
static void MpegRbNew(void) {   /* (rb, packets, data, size, cb, cbArg) */
    uint32_t r = psp_arg(0), n = psp_arg(1);
    const uint32_t f[12] = { n, 0, 0, 0, 2048, psp_arg(2), psp_arg(4), psp_arg(5), psp_arg(2) + n * 2048, 0, 0, 0 };
    for (int i = 0; i < 11; i++) psp_write32(r + i * 4, f[i]);
    psp_ret(0);
}
static void MpegCreate(void) {  /* (mpeg*, data, size, rb, width, mode, ddrTop) */
    psp_write32(psp_arg(0), psp_arg(1) + 0x30); psp_write32(psp_arg(3) + 40, psp_arg(0)); psp_ret(0);
}
static void MpegOffset(void) { psp_write32(psp_arg(2), be32(psp_arg(1) + 8)); psp_ret(0); }
static void MpegSize(void)   { psp_write32(psp_arg(1), be32(psp_arg(0) + 12)); psp_ret(0); }
static void MpegAvail(void)  { psp_ret(psp_read32(psp_arg(0))); }
static void MpegPut(void)    { uint32_t n = psp_arg(1), a = psp_arg(2); psp_thread_sleep_usec(1000); psp_ret(n < a ? n : a); }
static void MpegStream(void) { static uint32_t n; psp_ret(0x100 + ++n); }
static void MpegNoData(void) { psp_thread_sleep_usec(3000); psp_ret(0x80618001u); }
static void MpegEsBuf(void)  { psp_ret(1); }
static void MpegAtracSize(void) { psp_write32(psp_arg(1), 2112); psp_write32(psp_arg(2), 8192); psp_ret(0); }

void psp_mhp_atrac_register(void);

void psp_mhp_register(void) {
    psp_mhp_thread_register();
#include "mhp_reg.inc"
    psp_mhp_atrac_register();
}
