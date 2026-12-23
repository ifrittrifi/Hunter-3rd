/* Fallback for code the translator missed (a function reached only through a
 * pointer, hidden behind data, ...): run it from guest memory, one Allegrex
 * instruction at a time, on the same psp_cpu state the recompiled code uses.
 * Calls go back through psp_dispatch, so everything already translated still
 * runs natively. Integer and FPU instructions only; no VFPU. */
#include "psprecomp/dispatch.h"
#include "psprecomp/mem.h"
#include "psprecomp/recomp_rt.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define R(i)  psp_cpu.r[i]
#define F(i)  psp_cpu.f[i]

static void set(int i, uint32_t v) { if (i) R(i) = v; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float ffrom(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static uint32_t to_word(float x) {
    if (!(x >= -2147483648.0f && x < 2147483648.0f)) return 0x7FFFFFFFu;
    return (uint32_t)(int32_t)x;
}

/* One instruction that is not a jump or branch. 0 = not supported. */
static int plain(uint32_t in) {
    const int op = in >> 26, rs = (in >> 21) & 31, rt = (in >> 16) & 31;
    const int rd = (in >> 11) & 31, sa = (in >> 6) & 31, fn = in & 63;
    const uint32_t imm = in & 0xFFFF, simm = (uint32_t)(int32_t)(int16_t)imm;
    const uint32_t a = R(rs), b = R(rt), ea = a + simm;

    switch (op) {
    case 0x00:
        switch (fn) {
        case 0x00: set(rd, b << sa); return 1;
        case 0x02: set(rd, (rs & 1) ? (b >> sa | b << ((32 - sa) & 31)) : b >> sa); return 1;
        case 0x03: set(rd, (uint32_t)((int32_t)b >> sa)); return 1;
        case 0x04: set(rd, b << (a & 31)); return 1;
        case 0x06: set(rd, (sa & 1) ? (b >> (a & 31) | b << ((32 - (a & 31)) & 31)) : b >> (a & 31)); return 1;
        case 0x07: set(rd, (uint32_t)((int32_t)b >> (a & 31))); return 1;
        case 0x0A: if (!b) set(rd, a); return 1;
        case 0x0B: if (b) set(rd, a); return 1;
        case 0x0F: return 1;                                  /* sync */
        case 0x10: set(rd, psp_cpu.hi); return 1;
        case 0x11: psp_cpu.hi = a; return 1;
        case 0x12: set(rd, psp_cpu.lo); return 1;
        case 0x13: psp_cpu.lo = a; return 1;
        case 0x16: set(rd, psp_clz(a)); return 1;
        case 0x17: set(rd, psp_clo(a)); return 1;
        case 0x18: psp_mult(a, b); return 1;
        case 0x19: psp_multu(a, b); return 1;
        case 0x1A: psp_div(a, b); return 1;
        case 0x1B: psp_divu(a, b); return 1;
        case 0x1C: psp_madd(a, b); return 1;
        case 0x1D: psp_maddu(a, b); return 1;
        case 0x20: case 0x21: set(rd, a + b); return 1;
        case 0x22: case 0x23: set(rd, a - b); return 1;
        case 0x24: set(rd, a & b); return 1;
        case 0x25: set(rd, a | b); return 1;
        case 0x26: set(rd, a ^ b); return 1;
        case 0x27: set(rd, ~(a | b)); return 1;
        case 0x2A: set(rd, (int32_t)a < (int32_t)b); return 1;
        case 0x2B: set(rd, a < b); return 1;
        case 0x2C: set(rd, (int32_t)a > (int32_t)b ? a : b); return 1;
        case 0x2D: set(rd, (int32_t)a < (int32_t)b ? a : b); return 1;
        case 0x2E: psp_msub(a, b); return 1;
        case 0x2F: psp_msubu(a, b); return 1;
        }
        return 0;
    case 0x08: case 0x09: set(rt, a + simm); return 1;
    case 0x0A: set(rt, (int32_t)a < (int32_t)simm); return 1;
    case 0x0B: set(rt, a < simm); return 1;
    case 0x0C: set(rt, a & imm); return 1;
    case 0x0D: set(rt, a | imm); return 1;
    case 0x0E: set(rt, a ^ imm); return 1;
    case 0x0F: set(rt, imm << 16); return 1;
    case 0x11:                                                /* FPU */
        if (rs == 0x00) { set(rt, fbits(F(rd))); return 1; }
        if (rs == 0x02) { set(rt, rd == 31 ? psp_cpu.fcr31 : 0); return 1; }
        if (rs == 0x04) { F(rd) = ffrom(b); return 1; }
        if (rs == 0x06) { if (rd == 31) psp_cpu.fcr31 = b; return 1; }
        if (rs == 0x14 && fn == 0x20) { F(sa) = (float)(int32_t)fbits(F(rd)); return 1; }
        if (rs == 0x10) {
            const float x = F(rd), y = F(rt);
            if (fn >= 0x30) {                                 /* c.cond.s */
                const int un = isnan(x) || isnan(y);
                const int v = ((fn & 4) && !un && x < y) || ((fn & 2) && !un && x == y) || ((fn & 1) && un);
                psp_cpu.fcr31 = (psp_cpu.fcr31 & ~(1u << 23)) | ((uint32_t)v << 23);
                return 1;
            }
            switch (fn) {
            case 0x00: F(sa) = x + y; return 1;
            case 0x01: F(sa) = x - y; return 1;
            case 0x02: F(sa) = x * y; return 1;
            case 0x03: F(sa) = x / y; return 1;
            case 0x04: F(sa) = sqrtf(x); return 1;
            case 0x05: F(sa) = fabsf(x); return 1;
            case 0x06: F(sa) = x; return 1;
            case 0x07: F(sa) = -x; return 1;
            case 0x0C: F(sa) = ffrom(to_word(nearbyintf(x))); return 1;
            case 0x0D: F(sa) = ffrom(to_word(truncf(x))); return 1;
            case 0x0E: F(sa) = ffrom(to_word(ceilf(x))); return 1;
            case 0x0F: F(sa) = ffrom(to_word(floorf(x))); return 1;
            case 0x24: {
                const int m = psp_cpu.fcr31 & 3;
                F(sa) = ffrom(to_word(m == 0 ? nearbyintf(x) : m == 1 ? truncf(x) : m == 2 ? ceilf(x) : floorf(x)));
                return 1;
            }
            }
        }
        return 0;
    case 0x1F:
        if (fn == 0x00) { set(rt, psp_ext(a, (uint32_t)sa, (uint32_t)rd + 1)); return 1; }
        if (fn == 0x04) { set(rt, psp_ins(b, a, (uint32_t)sa, (uint32_t)(rd - sa + 1))); return 1; }
        if (fn == 0x20) {
            if (sa == 0x02) { set(rd, psp_wsbh(b)); return 1; }
            if (sa == 0x03) { set(rd, psp_wsbw(b)); return 1; }
            if (sa == 0x10) { set(rd, psp_seb(b)); return 1; }
            if (sa == 0x14) { set(rd, psp_bitrev(b)); return 1; }
            if (sa == 0x18) { set(rd, psp_seh(b)); return 1; }
        }
        return 0;
    case 0x20: set(rt, psp_seb(psp_read8(ea))); return 1;
    case 0x21: set(rt, psp_seh(psp_read16(ea))); return 1;
    case 0x22: set(rt, psp_lwl(b, ea)); return 1;
    case 0x23: set(rt, psp_read32(ea)); return 1;
    case 0x24: set(rt, psp_read8(ea)); return 1;
    case 0x25: set(rt, psp_read16(ea)); return 1;
    case 0x26: set(rt, psp_lwr(b, ea)); return 1;
    case 0x28: psp_write8(ea, (uint8_t)b); return 1;
    case 0x29: psp_write16(ea, (uint16_t)b); return 1;
    case 0x2A: psp_swl(b, ea); return 1;
    case 0x2B: psp_write32(ea, b); return 1;
    case 0x2E: psp_swr(b, ea); return 1;
    case 0x2F: return 1;                                      /* cache */
    case 0x31: F(rt) = ffrom(psp_read32(ea)); return 1;
    case 0x39: psp_write32(ea, fbits(F(rt))); return 1;
    }
    return 0;
}

static int in_ram(uint32_t a) {
    const uint32_t p = a & 0x1FFFFFFFu;
    return !(a & 3) && p >= 0x08800000u && p < 0x0A000000u;
}

int psp_interp(uint32_t addr) {
    if (!in_ram(addr) || !psp_read32(addr)) return 0;
    static int logged;
    if (logged < 64) { logged++; fprintf(stderr, "interp: 0x%08X (ra 0x%08X)\n", addr, R(31)); }

    const uint32_t home = R(31);       /* jr to this address returns */
    uint32_t pc = addr;
    for (;;) {
        if (!in_ram(pc)) break;
        const uint32_t in = psp_read32(pc);
        const int op = in >> 26, rs = (in >> 21) & 31, rt = (in >> 16) & 31, fn = in & 63;
        const uint32_t rel = pc + 4 + ((uint32_t)(int32_t)(int16_t)(in & 0xFFFF) << 2);
        int cond = -1, likely = 0, link = 0;

        if (op == 0x02 || op == 0x03 || (op == 0 && (fn == 0x08 || fn == 0x09))) {
            const uint32_t target = op ? ((pc + 4) & 0xF0000000u) | ((in & 0x03FFFFFFu) << 2) : R(rs);
            const int call = op == 0x03 || (!op && fn == 0x09);
            if (call) set(op ? 31 : (int)((in >> 11) & 31), pc + 8);
            if (!plain(psp_read32(pc + 4))) { pc += 4; break; }
            if (call) { psp_dispatch(target); pc += 8; continue; }
            if (!op && target == home) return 1;
            if (psp_lookup(target)) { psp_dispatch(target); return 1; }     /* tail call */
            pc = target;
            continue;
        }

        if (op == 0x04 || op == 0x14) cond = R(rs) == R(rt);
        else if (op == 0x05 || op == 0x15) cond = R(rs) != R(rt);
        else if (op == 0x06 || op == 0x16) cond = (int32_t)R(rs) <= 0;
        else if (op == 0x07 || op == 0x17) cond = (int32_t)R(rs) > 0;
        else if (op == 0x01 && !(rt & 0x0C)) {
            cond = (rt & 1) ? (int32_t)R(rs) >= 0 : (int32_t)R(rs) < 0;
            likely = rt & 2; link = rt & 0x10;
        } else if (op == 0x11 && rs == 0x08) {
            cond = (int)((psp_cpu.fcr31 >> 23) & 1) == (rt & 1);
            likely = rt & 2;
        }
        if (op >= 0x14 && op <= 0x17) likely = 1;

        if (cond >= 0) {
            if (link) set(31, pc + 8);
            if (cond || !likely)
                if (!plain(psp_read32(pc + 4))) { pc += 4; break; }
            if (cond && link) { psp_dispatch(rel); pc += 8; continue; }
            pc = cond ? rel : pc + 8;
            continue;
        }

        if (!plain(in)) break;
        pc += 4;
    }
    fprintf(stderr, "interp: cannot run 0x%08X: 0x%08X (entered at 0x%08X)\n",
            pc, in_ram(pc) ? psp_read32(pc) : 0, addr);
    psp_miss(pc);
    return 1;
}
