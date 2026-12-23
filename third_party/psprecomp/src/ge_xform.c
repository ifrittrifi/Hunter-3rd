/* psprecomp - GE vertex pipeline: decode, skinning, world/view/projection,
 * lighting, near-plane clipping, viewport and face culling. */

#include "ge_xform.h"
#include "psprecomp/mem.h"

#include <math.h>
#include <string.h>

static float f24(uint32_t arg) {
    uint32_t b = arg << 8; float f; memcpy(&f, &b, 4); return f;
}
#define F(c) f24(g->reg[c])

typedef struct {
    int stride, w_off, t_off, c_off, n_off, p_off;
    int wt, tt, ct, nt, pt, idx, nw, through;
} layout;

static int align_to(int off, int a) { return (off + a - 1) & ~(a - 1); }

static int make_layout(uint32_t vt, layout *l) {
    static const int sz[4] = { 0, 1, 2, 4 };
    l->tt = vt & 3; l->ct = (vt >> 2) & 7; l->nt = (vt >> 5) & 3; l->pt = (vt >> 7) & 3;
    l->wt = (vt >> 9) & 3; l->idx = (vt >> 11) & 3; l->nw = ((vt >> 14) & 7) + 1;
    l->through = (vt >> 23) & 1;
    int morph = ((vt >> 18) & 7) + 1;
    int off = 0, al = 1;
#define PART(field, size, n) do { int s_ = (size); if (s_) { off = align_to(off, s_); l->field = off; \
        off += s_ * (n); if (s_ > al) al = s_; } else l->field = -1; } while (0)
    PART(w_off, sz[l->wt], l->nw);
    PART(t_off, sz[l->tt], 2);
    PART(c_off, l->ct >= 4 ? (l->ct == 7 ? 4 : 2) : 0, 1);
    PART(n_off, sz[l->nt], 3);
    PART(p_off, sz[l->pt], 3);
#undef PART
    if (l->p_off < 0) return 0;
    l->stride = align_to(off, al) * morph;    /* morph targets: first one used */
    return 1;
}

/* Signed fixed-point or float component. */
static float comp(uint32_t a, int type, int i, float s8, float s16) {
    if (type == 1) return (float)(int8_t)psp_read8(a + (uint32_t)i) * s8;
    if (type == 2) return (float)(int16_t)psp_read16(a + (uint32_t)i * 2) * s16;
    return psp_read_f32(a + (uint32_t)i * 4);
}

static void mul34(const float *m, const float v[3], float w, float out[3]) {
    for (int k = 0; k < 3; k++)
        out[k] = m[k] * v[0] + m[3 + k] * v[1] + m[6 + k] * v[2] + m[9 + k] * w;
}

static void normalize(float v[3]) {
    float d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (d > 1e-12f) { v[0] /= d; v[1] /= d; v[2] /= d; }
}
static float dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

static void rgbf(uint32_t c, float o[3]) {
    o[0] = (float)(c & 255) / 255.0f; o[1] = (float)((c >> 8) & 255) / 255.0f; o[2] = (float)((c >> 16) & 255) / 255.0f;
}

static uint32_t light(const ge_state *g, const float wp[3], const float wn[3], uint32_t vcol, int has_col) {
    const uint32_t *r = g->reg;
    uint32_t upd = has_col ? (r[0x53] & 7) : 0;
    float ma[3], md[3], out[3], amb[3];
    rgbf((upd & 1) ? vcol : r[0x55], ma);
    rgbf((upd & 2) ? vcol : r[0x56], md);
    float alpha = (float)((upd & 1) ? vcol >> 24 : r[0x58] & 255);
    rgbf(r[0x54], out);
    rgbf(r[0x5C], amb);
    for (int k = 0; k < 3; k++) out[k] += ma[k] * amb[k];
    alpha = alpha * (float)(r[0x5D] & 255) / 255.0f;

    for (int i = 0; i < 4; i++) {
        if (!(r[0x18 + i] & 1)) continue;
        int type = (r[0x5F + i] >> 8) & 3;
        float l[3], att = 1.0f;
        for (int k = 0; k < 3; k++) l[k] = F(0x63 + i * 3 + k);
        if (type != 0) {
            for (int k = 0; k < 3; k++) l[k] -= wp[k];
            float d = sqrtf(dot(l, l));
            float den = F(0x7B + i * 3) + F(0x7C + i * 3) * d + F(0x7D + i * 3) * d * d;
            att = den > 1e-6f ? 1.0f / den : 1.0f;
            if (att > 1.0f) att = 1.0f;
        }
        normalize(l);
        if (type >= 2) {
            float dir[3] = { F(0x6F + i * 3), F(0x70 + i * 3), F(0x71 + i * 3) };
            normalize(dir);
            float c = -dot(l, dir);
            att *= c >= F(0x8B + i) ? powf(c > 0 ? c : 0, F(0x87 + i)) : 0.0f;
        }
        float nl = dot(wn, l);
        if (nl < 0) nl = 0;
        if ((r[0x5F + i] & 3) == 2) nl = powf(nl, F(0x5B));
        float la[3], ld[3];
        rgbf(r[0x8F + i * 3], la);
        rgbf(r[0x90 + i * 3], ld);
        for (int k = 0; k < 3; k++) out[k] += att * (la[k] * ma[k] + nl * ld[k] * md[k]);
    }
    uint32_t c = 0;
    for (int k = 0; k < 3; k++) {
        float v = out[k] < 0 ? 0 : out[k] > 1 ? 1 : out[k];
        c |= (uint32_t)(v * 255.0f + 0.5f) << (8 * k);
    }
    return c | ((uint32_t)(alpha + 0.5f) << 24);
}

/* A vertex in clip space (screen space already in through mode). */
typedef struct { float x, y, z, w, u, v, fog; uint32_t rgba; } cvert;

static void fetch(const ge_state *g, const layout *l, uint32_t a, cvert *o) {
    const uint32_t *r = g->reg;
    float p[3], n[3] = { 0, 0, 1 }, uv[2] = { 0, 0 };
    uint32_t col = (r[0x55] & 0xFFFFFF) | ((r[0x58] & 255) << 24);
    int has_col = l->c_off >= 0;
    if (has_col) {
        uint32_t c = l->ct == 7 ? psp_read32(a + (uint32_t)l->c_off) : psp_read16(a + (uint32_t)l->c_off);
        int cr, cg, cb, ca = 255;
        if (l->ct == 4)      { cr = (c & 31) << 3; cg = ((c >> 5) & 63) << 2; cb = ((c >> 11) & 31) << 3; }
        else if (l->ct == 5) { cr = (c & 31) << 3; cg = ((c >> 5) & 31) << 3; cb = ((c >> 10) & 31) << 3; ca = (c & 0x8000) ? 255 : 0; }
        else if (l->ct == 6) { cr = (c & 15) * 17; cg = ((c >> 4) & 15) * 17; cb = ((c >> 8) & 15) * 17; ca = ((c >> 12) & 15) * 17; }
        else                 { cr = c & 255; cg = (c >> 8) & 255; cb = (c >> 16) & 255; ca = c >> 24; }
        col = (uint32_t)cr | ((uint32_t)cg << 8) | ((uint32_t)cb << 16) | ((uint32_t)ca << 24);
    }

    if (l->through) {
        uint32_t pa = a + (uint32_t)l->p_off;
        o->x = comp(pa, l->pt, 0, 1, 1);
        o->y = comp(pa, l->pt, 1, 1, 1);
        if (l->pt == 2)      o->z = (float)psp_read16(pa + 4);
        else if (l->pt == 3) o->z = psp_read_f32(pa + 8);
        else                 o->z = 0;
        if (l->t_off >= 0) {
            uint32_t ta = a + (uint32_t)l->t_off;
            if (l->tt == 1)      { uv[0] = psp_read8(ta); uv[1] = psp_read8(ta + 1); }
            else if (l->tt == 2) { uv[0] = psp_read16(ta); uv[1] = psp_read16(ta + 2); }
            else                 { uv[0] = psp_read_f32(ta); uv[1] = psp_read_f32(ta + 4); }
        }
        o->w = 1; o->u = uv[0]; o->v = uv[1]; o->fog = 1; o->rgba = col;
        return;
    }

    for (int i = 0; i < 3; i++) p[i] = comp(a + (uint32_t)l->p_off, l->pt, i, 1.0f / 128, 1.0f / 32768);
    if (l->n_off >= 0)
        for (int i = 0; i < 3; i++) n[i] = comp(a + (uint32_t)l->n_off, l->nt, i, 1.0f / 127, 1.0f / 32767);
    if (l->t_off >= 0) {
        uint32_t ta = a + (uint32_t)l->t_off;
        if (l->tt == 1)      { uv[0] = psp_read8(ta) / 128.0f; uv[1] = psp_read8(ta + 1) / 128.0f; }
        else if (l->tt == 2) { uv[0] = psp_read16(ta) / 32768.0f; uv[1] = psp_read16(ta + 2) / 32768.0f; }
        else                 { uv[0] = psp_read_f32(ta); uv[1] = psp_read_f32(ta + 4); }
    }

    if (l->w_off >= 0) {
        float sp[3] = { 0, 0, 0 }, sn[3] = { 0, 0, 0 };
        for (int i = 0; i < l->nw; i++) {
            uint32_t wa = a + (uint32_t)l->w_off;
            float w = l->wt == 1 ? psp_read8(wa + (uint32_t)i) / 128.0f
                    : l->wt == 2 ? psp_read16(wa + (uint32_t)i * 2) / 32768.0f
                                 : psp_read_f32(wa + (uint32_t)i * 4);
            if (w == 0) continue;
            float tp[3], tn[3];
            mul34(g->bone + i * 12, p, 1, tp);
            mul34(g->bone + i * 12, n, 0, tn);
            for (int k = 0; k < 3; k++) { sp[k] += w * tp[k]; sn[k] += w * tn[k]; }
        }
        memcpy(p, sp, sizeof p); memcpy(n, sn, sizeof n);
    }
    if (r[0x51] & 1) for (int k = 0; k < 3; k++) n[k] = -n[k];

    float wp[3], wn[3], vp[3];
    mul34(g->world, p, 1, wp);
    mul34(g->world, n, 0, wn);
    normalize(wn);
    mul34(g->view, wp, 1, vp);
    const float *m = g->proj;
    o->x = m[0] * vp[0] + m[4] * vp[1] + m[8]  * vp[2] + m[12];
    o->y = m[1] * vp[0] + m[5] * vp[1] + m[9]  * vp[2] + m[13];
    o->z = m[2] * vp[0] + m[6] * vp[1] + m[10] * vp[2] + m[14];
    o->w = m[3] * vp[0] + m[7] * vp[1] + m[11] * vp[2] + m[15];

    o->rgba = (r[0x17] & 1) ? light(g, wp, wn, col, has_col) : col;

    float tw = (float)(1 << (r[0xB8] & 15)), th = (float)(1 << ((r[0xB8] >> 8) & 15));
    int mode = r[0xC0] & 3;
    if (mode == 1) {                                   /* texture matrix */
        float src[3] = { 0, 0, 0 }, t[3];
        int from = (r[0xC0] >> 8) & 3;
        if (from == 0) memcpy(src, p, sizeof src);
        else if (from == 1) { src[0] = uv[0]; src[1] = uv[1]; }
        else { memcpy(src, n, sizeof src); if (from == 2) normalize(src); }
        mul34(g->tgen, src, 1, t);
        float q = t[2] != 0 ? 1.0f / t[2] : 1.0f;
        o->u = t[0] * q * tw; o->v = t[1] * q * th;
    } else if (mode == 2) {                            /* environment map */
        int lu = r[0xC1] & 3, lv = (r[0xC1] >> 8) & 3;
        float a0[3] = { F(0x63 + lu * 3), F(0x64 + lu * 3), F(0x65 + lu * 3) };
        float a1[3] = { F(0x63 + lv * 3), F(0x64 + lv * 3), F(0x65 + lv * 3) };
        normalize(a0); normalize(a1);
        o->u = (dot(a0, wn) + 1) * 0.5f * tw; o->v = (dot(a1, wn) + 1) * 0.5f * th;
    } else {
        o->u = (uv[0] * F(0x48) + F(0x4A)) * tw;
        o->v = (uv[1] * F(0x49) + F(0x4B)) * th;
    }
    o->fog = (r[0x1F] & 1) ? (F(0xCD) + vp[2]) * F(0xCE) : 1.0f;
}

static void project(const ge_state *g, const cvert *c, int through, psp_vertex *o) {
    if (through) {
        o->x = c->x; o->y = c->y; o->z = c->z; o->rhw = 1;
    } else {
        float iw = 1.0f / c->w;
        o->x = c->x * iw * F(0x42) + F(0x45) - (float)(g->reg[0x4C] & 0xFFFF) / 16.0f;
        o->y = c->y * iw * F(0x43) + F(0x46) - (float)(g->reg[0x4D] & 0xFFFF) / 16.0f;
        o->z = c->z * iw * F(0x44) + F(0x47);
        o->rhw = iw;
    }
    o->u = c->u; o->v = c->v; o->fog = c->fog; o->rgba = c->rgba;
}

#define BATCH 192
typedef struct {
    const ge_state *g;
    psp_draw_state st;
    int prim, n;
    psp_vertex v[BATCH];
} batch;

static void flush(batch *b) {
    if (b->n) psp_render_current()->draw(&b->st, b->prim, b->v, b->n);
    b->n = 0;
}

static float plane(const cvert *v, int which) { return which ? v->z + v->w : v->w - 1e-5f; }

static void mix(const cvert *a, const cvert *b, float t, cvert *o) {
    o->x = a->x + (b->x - a->x) * t; o->y = a->y + (b->y - a->y) * t;
    o->z = a->z + (b->z - a->z) * t; o->w = a->w + (b->w - a->w) * t;
    o->u = a->u + (b->u - a->u) * t; o->v = a->v + (b->v - a->v) * t;
    o->fog = a->fog + (b->fog - a->fog) * t;
    uint32_t c = 0;
    for (int k = 0; k < 32; k += 8) {
        float x = (float)((a->rgba >> k) & 255), y = (float)((b->rgba >> k) & 255);
        c |= (uint32_t)(x + (y - x) * t + 0.5f) << k;
    }
    o->rgba = c;
}

/* `flip` marks the odd triangles of a strip, whose winding is reversed. */
static void triangle(batch *b, const cvert *a, const cvert *c1, const cvert *c2, int through, int flip) {
    const ge_state *g = b->g;
    cvert poly[8], tmp[8];
    int n = 3;
    poly[0] = *a; poly[1] = *c1; poly[2] = *c2;
    uint32_t flat = c2->rgba;
    if (!through) {
        for (int which = 0; which < 2; which++) {
            int m = 0;
            for (int i = 0; i < n; i++) {
                const cvert *p = &poly[i], *q = &poly[(i + 1) % n];
                float dp = plane(p, which), dq = plane(q, which);
                if (dp >= 0) tmp[m++] = *p;
                if ((dp >= 0) != (dq >= 0)) mix(p, q, dp / (dp - dq), &tmp[m++]);
            }
            n = m;
            if (n < 3) return;
            memcpy(poly, tmp, (size_t)n * sizeof *poly);
        }
    }
    psp_vertex s[8];
    for (int i = 0; i < n; i++) project(g, &poly[i], through, &s[i]);
    if (!(g->reg[0x50] & 1))
        for (int i = 0; i < n; i++) s[i].rgba = flat;

    if (!through && (g->reg[0x1D] & 1) && !(g->reg[0xD3] & 1)) {
        float area = 0;
        for (int i = 0; i < n; i++)
            area += s[i].x * s[(i + 1) % n].y - s[(i + 1) % n].x * s[i].y;
        if (flip) area = -area;
        int cw = area > 0;                    /* clockwise on screen (y down) */
        if ((g->reg[0x9B] & 1) ? !cw : cw) return;
    }
    for (int i = 1; i + 1 < n; i++) {
        if (b->n + 3 > BATCH) flush(b);
        b->v[b->n++] = s[0]; b->v[b->n++] = s[i]; b->v[b->n++] = s[i + 1];
    }
}

static void sprite(batch *b, const cvert *a, const cvert *c, int through) {
    if (!through && (a->w <= 1e-5f || c->w <= 1e-5f || c->z < -c->w)) return;
    if (b->n + 2 > BATCH) flush(b);
    project(b->g, a, through, &b->v[b->n]);
    project(b->g, c, through, &b->v[b->n + 1]);
    b->n += 2;
}

void ge_draw_prim(ge_state *g, int type, int count) {
    layout l;
    if (!g->vaddr || !make_layout(g->reg[0x12], &l)) { g->unsupported += (uint64_t)count; return; }
    static const int isz[4] = { 0, 1, 2, 4 };
    uint32_t vbase = g->vaddr, ibase = g->iaddr;

    batch b;
    b.g = g; b.n = 0;
    b.st.reg = g->reg; b.st.clut = g->clut; b.st.serial = g->serial;
    b.prim = type == PSP_PRIM_SPRITES ? PSP_PRIM_SPRITES : PSP_PRIM_TRIANGLES;

    cvert q[3];
    uint32_t top = 0;
    for (int i = 0; i < count; i++) {
        uint32_t k = (uint32_t)i;
        if (l.idx == 1)      k = psp_read8(ibase + (uint32_t)i);
        else if (l.idx == 2) k = psp_read16(ibase + (uint32_t)i * 2);
        else if (l.idx == 3) k = psp_read32(ibase + (uint32_t)i * 4);
        if (k + 1 > top) top = k + 1;
        cvert c;
        fetch(g, &l, vbase + k * (uint32_t)l.stride, &c);
        switch (type) {
        case PSP_PRIM_TRIANGLES:
            q[i % 3] = c;
            if (i % 3 == 2) triangle(&b, &q[0], &q[1], &q[2], l.through, 0);
            break;
        case PSP_PRIM_TRIANGLE_STRIP:
            q[i % 3] = c;
            if (i >= 2) triangle(&b, &q[(i - 2) % 3], &q[(i - 1) % 3], &q[i % 3], l.through, i & 1);
            break;
        case PSP_PRIM_TRIANGLE_FAN:
            if (i == 0) q[0] = c;
            else {
                if (i >= 2) triangle(&b, &q[0], &q[1], &c, l.through, 0);
                q[1] = c;
            }
            break;
        case PSP_PRIM_SPRITES:
            q[i & 1] = c;
            if (i & 1) sprite(&b, &q[0], &q[1], l.through);
            break;
        default:                                /* points and lines: not yet */
            break;
        }
    }
    flush(&b);
    if (l.idx) g->iaddr = ibase + (uint32_t)count * (uint32_t)isz[l.idx];
    else       g->vaddr = vbase + top * (uint32_t)l.stride;
}
