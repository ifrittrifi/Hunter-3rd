/* Pembesaran tekstur 2x yang menjaga tepi (xBR tingkat 1, algoritma Hyllian; ditulis
 * ulang untuk port ini), supaya gambar 2D asli PSP tidak buram dan tidak bergerigi di
 * resolusi tinggi. Piksel RGBA8 (R di byte terendah). */
#ifndef PSP_TEXFILTER_H
#define PSP_TEXFILTER_H
#include <stdint.h>
#include <stdlib.h>

/* Jarak warna: terang dibobot paling berat. Piksel tembus pandang dianggap sama. */
static inline int tf_dist(uint32_t a, uint32_t b) {
    if (a == b) return 0;
    const int aa = (int)(a >> 24), ba = (int)(b >> 24);
    if (aa < 8 && ba < 8) return 0;
    const int r = (int)(a & 255) - (int)(b & 255);
    const int g = (int)(a >> 8 & 255) - (int)(b >> 8 & 255);
    const int bl = (int)(a >> 16 & 255) - (int)(b >> 16 & 255);
    return abs(r * 2 + g * 5 + bl) * 6 + abs(bl - g) * 7 + abs(r - g) * 6 + abs(aa - ba) * 48;
}

/* Rata-rata dengan bobot wa:wb. Warna dibobot alpha supaya tepi gambar tembus
 * pandang tidak berpinggiran gelap. */
static inline uint32_t tf_mix(uint32_t a, uint32_t b, unsigned wa, unsigned wb) {
    const unsigned pa = (a >> 24) * wa, pb = (b >> 24) * wb, sum = pa + pb;
    uint32_t out = (((a >> 24) * wa + (b >> 24) * wb) / (wa + wb)) << 24;
    if (!sum) return out | (a & 0xFFFFFF);
    for (int s = 0; s < 24; s += 8)
        out |= (((a >> s & 255) * pa + (b >> s & 255) * pb) / sum) << s;
    return out;
}

static inline uint32_t tf_at(const uint32_t *p, int w, int h, int x, int y) {
    x = x < 0 ? 0 : x >= w ? w - 1 : x;
    y = y < 0 ? 0 : y >= h ? h - 1 : y;
    return p[(size_t)y * (size_t)w + (size_t)x];
}

/* dst berukuran 2w x 2h. Tiap sudut piksel E diperiksa: bila ada garis miring yang
 * memotong sudut itu, sudutnya dicampur dengan warna di seberang garis. Ditulis untuk
 * sudut kanan bawah; sudut lain memakai tetangga yang sama setelah diputar. */
static void tf_scale2x_rows(const uint32_t *src, int w, int h, uint32_t *dst, int y0, int y1) {
    static const int corner[4] = { 3, 2, 0, 1 };      /* putaran 0..3 -> posisi keluaran */
    for (int y = y0; y < y1; y++) {
        for (int x = 0; x < w; x++) {
            const uint32_t e = src[(size_t)y * (size_t)w + (size_t)x];
            uint32_t q[4] = { e, e, e, e };
            const uint32_t l = tf_at(src, w, h, x - 1, y), rr = tf_at(src, w, h, x + 1, y);
            const uint32_t u = tf_at(src, w, h, x, y - 1), dn = tf_at(src, w, h, x, y + 1);
            if (l != e || rr != e || u != e || dn != e) {
                int ax = 1, ay = 0, bx = 0, by = 1;       /* sumbu "kanan" dan "bawah" */
                for (int k = 0; k < 4; k++) {
#define N(i, j) tf_at(src, w, h, x + (i) * ax + (j) * bx, y + (i) * ay + (j) * by)
                    const uint32_t f = N(1, 0), hh = N(0, 1);
                    if (tf_dist(e, f) && tf_dist(e, hh)) {
                        const uint32_t i = N(1, 1), c = N(1, -1), g = N(-1, 1);
                        const int edge = tf_dist(e, c) + tf_dist(e, g) + tf_dist(i, N(2, 0)) +
                                         tf_dist(i, N(0, 2)) + 4 * tf_dist(hh, f);
                        const int other = tf_dist(hh, N(-1, 0)) + tf_dist(hh, N(1, 2)) +
                                          tf_dist(f, N(2, 1)) + tf_dist(f, N(0, -1)) + 4 * tf_dist(e, i);
                        if (edge < other)
                            q[corner[k]] = tf_mix(e, tf_dist(e, f) <= tf_dist(e, hh) ? f : hh, 1, 3);
                    }
#undef N
                    const int tx = ax, ty = ay;            /* putar 90 derajat */
                    ax = bx; ay = by; bx = -tx; by = -ty;
                }
            }
            uint32_t *o = dst + (size_t)y * 4u * (size_t)w + 2u * (size_t)x;
            o[0] = q[0]; o[1] = q[1];
            o[2 * w] = q[2]; o[2 * w + 1] = q[3];
        }
    }
}
static inline void tf_scale2x(const uint32_t *src, int w, int h, uint32_t *dst) {
    tf_scale2x_rows(src, w, h, dst, 0, h);
}
#endif
