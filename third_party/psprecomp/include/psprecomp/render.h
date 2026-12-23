/* psprecomp - render backend interface.
 *
 * ge.c walks the display list and ge_xform.c turns vertices into screen space
 * (matrices, skinning, lighting, clipping, culling). A backend only fills
 * triangles and sprites, using the GE registers for texture and pixel state.
 */
#ifndef PSPRECOMP_RENDER_H
#define PSPRECOMP_RENDER_H

#include <stdint.h>

/* Screen space. z is the depth value (0..65535), rhw = 1/w (1 in through mode),
 * u/v are in texels, fog is 1 for "no fog". */
typedef struct {
    float    x, y, z, rhw;
    float    u, v, fog;
    uint32_t rgba;
} psp_vertex;

/* GE primitive types, from the PRIM argument's type field. */
enum {
    PSP_PRIM_POINTS = 0,
    PSP_PRIM_LINES,
    PSP_PRIM_LINE_STRIP,
    PSP_PRIM_TRIANGLES,
    PSP_PRIM_TRIANGLE_STRIP,
    PSP_PRIM_TRIANGLE_FAN,
    PSP_PRIM_SPRITES
};

typedef struct {
    const uint32_t *reg;      /* [256]: last argument of every GE command */
    const uint8_t  *clut;     /* 1024 bytes, as loaded by CLUTLOAD */
    uint32_t        serial;   /* changes when texture memory may have changed */
} psp_draw_state;

typedef struct {
    const char *name;
    int  (*init)(int width, int height);
    void (*shutdown)(void);
    /* `prim` is PSP_PRIM_TRIANGLES or PSP_PRIM_SPRITES. */
    void (*draw)(const psp_draw_state *st, int prim, const psp_vertex *v, int count);
} psp_render_backend;

/* The decoded texture of the current state, RGBA8, for a GPU backend. `gen`
 * changes whenever the pixels of cache slot `slot` (0..255) change. */
typedef struct {
    const uint32_t *px;
    int      w, h;
    uint32_t slot;
    uint64_t gen;
} psp_texture_info;
int  psp_render_texture(const psp_draw_state *st, psp_texture_info *out);
/* Install a backend that lives outside render.c. */
void psp_render_set_backend(const psp_render_backend *b);
/* Called by the GE before a block transfer reads `len` bytes at `addr`, and
 * after it wrote them, so a GPU backend can keep guest VRAM and its images in
 * step. NULL when drawing in software. */
extern void (*psp_render_before_read)(uint32_t addr, uint32_t len);
extern void (*psp_render_after_write)(uint32_t addr, uint32_t len);

/* Select a backend by name ("software", "null"). -1 if unknown. */
int psp_render_select(const char *name);
/* The active backend. Never NULL. */
const psp_render_backend *psp_render_current(void);

extern const psp_render_backend psp_render_software;
extern const psp_render_backend psp_render_null;

uint64_t psp_render_pixels(void);
void     psp_render_reset_pixels(void);

/* Internal resolution of the software renderer: 1 to 4 times 480x272. */
void psp_render_set_scale(int scale);
int  psp_render_scale(void);
/* The buffer on screen as opaque RGBA8 at 480*scale x 272*scale. */
int  psp_render_read_display(uint32_t *out, uint32_t base, uint32_t stride, int fmt);

#endif
