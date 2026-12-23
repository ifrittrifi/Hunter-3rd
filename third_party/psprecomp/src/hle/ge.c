/* psprecomp — sceGe_user.
 *
 * The GE is the PSP's GPU. It is not driven by function calls: user code builds
 * a **display list** — an array of 32-bit words, each an 8-bit command and 24
 * bits of argument — and hands the GE a pointer plus a *stall address*. The GE
 * consumes commands up to the stall, and the CPU moves the stall forward as it
 * writes more. That producer/consumer arrangement is the whole API.
 *
 * So `sceGu*` (the list-building library) is ordinary user code and gets
 * recompiled like anything else. Only list *execution* is emulated, and that is
 * this file.
 *
 * Vertices go through ge_xform.c and pixels through src/render.c. Every
 * command's argument is kept in reg[], which is what those two read.
 */

#include "psprecomp/hle.h"
#include "psprecomp/render.h"
#include "../ge_xform.h"

#include <time.h>
#include <stdio.h>
#include <string.h>

/* Display-list opcodes. Only the ones the walk needs to be correct about are
 * named; everything else is counted rather than guessed at, because a
 * misidentified state command silently changes rendering. */
#define GE_NOP          0x00
#define GE_VADDR        0x01
#define GE_IADDR        0x02
#define GE_PRIM         0x04
#define GE_BEZIER       0x05
#define GE_SPLINE       0x06
#define GE_JUMP         0x08
#define GE_BJUMP        0x09
#define GE_CALL         0x0A
#define GE_RET          0x0B
#define GE_END          0x0C
#define GE_SIGNAL       0x0E
#define GE_FINISH       0x0F
#define GE_BASE         0x10
#define GE_VTYPE        0x12
#define GE_OFFSET_ADDR  0x13
#define GE_ORIGIN_ADDR  0x14
#define GE_FBP          0x9C
#define GE_FBW          0x9D

#define MAX_QUEUES 8
#define GE_STACK   8

/* Primitive types, from the PRIM argument's type field. */
static const char *const PRIM_NAME[8] = {
    "points", "lines", "line-strip", "triangles",
    "triangle-strip", "triangle-fan", "sprites", "?"
};

typedef struct {
    uint32_t id;
    uint32_t list;      /* current read pointer */
    uint32_t stall;     /* stop before this address; 0 means "no stall" */
    uint32_t base;      /* GE_BASE: high bits for addresses */
    uint32_t offset;    /* GE_OFFSET_ADDR / GE_ORIGIN_ADDR */
    int      used;
    int      done;
    int cbid, after_signal;
    uint32_t signal_word;   /* argument of the pending SIGNAL */
    int synced;             /* SIGNAL SYNC seen: the next FINISH/END goes on */
    int skip_end;
    uint32_t stack[GE_STACK];
    int sp;                 /* kept here: a CALL may span a stall */
} ge_queue;

static ge_queue g_queue[MAX_QUEUES];
static uint32_t g_next_id;

static ge_state g_st;
static uint32_t g_hist[256];      /* commands seen, for the console report */

/* Tracked state, and the counters that make the report worth reading. */
static struct {
    uint64_t commands;
    uint64_t prims[8];
    uint64_t vertices;
    uint64_t lists;
    uint64_t finishes;
} g_ge;

#define MAX_GE_CALLBACKS 16
static struct { uint32_t signal, signal_arg, finish, finish_arg; int used; } g_gecb[MAX_GE_CALLBACKS];

void psp_ge_reset(void) {
    memset(g_gecb, 0, sizeof g_gecb);
    memset(g_queue, 0, sizeof g_queue);
    memset(g_hist, 0, sizeof g_hist);
    memset(&g_ge, 0, sizeof g_ge);
    psp_render_reset_pixels();
    memset(&g_st, 0, sizeof g_st);
    g_st.reg[0xD2] = 3;                 /* 8888 until the list says otherwise */
    g_st.reg[0x55] = 0xFFFFFF; g_st.reg[0x56] = 0xFFFFFF;
    g_st.reg[0x58] = 0xFF;     g_st.reg[0x5D] = 0xFF;
    g_st.reg[0x48] = g_st.reg[0x49] = 0x3F8000;            /* 1.0f */
    g_st.serial = 1;
    g_next_id = 0x00080000u;
}

void psp_ge_init(void) { psp_ge_reset(); }

void psp_ge_dump_stats(FILE *out) {
    fprintf(out, "GE: %llu lists, %llu commands, %llu finishes\n",
            (unsigned long long)g_ge.lists,
            (unsigned long long)g_ge.commands,
            (unsigned long long)g_ge.finishes);
    fprintf(out, "    framebuffer 0x%08X stride %u, vertex type 0x%06X\n",
            g_st.reg[0x9C], g_st.reg[0x9D] & 0x7FF, g_st.reg[0x12]);
    fprintf(out, "    vertices submitted: %llu\n", (unsigned long long)g_ge.vertices);
    for (int i = 0; i < 8; i++)
        if (g_ge.prims[i])
            fprintf(out, "    %-15s %llu\n", PRIM_NAME[i], (unsigned long long)g_ge.prims[i]);
    fprintf(out, "    pixels written: %llu\n", (unsigned long long)psp_render_pixels());
    if (g_st.unsupported)
        fprintf(out, "    %llu vertices in an unsupported format\n",
                (unsigned long long)g_st.unsupported);
}

uint64_t psp_ge_command_count(void) { return g_ge.commands; }
uint64_t psp_ge_vertex_count(void)  { return g_ge.vertices; }

uint64_t psp_ge_pixels(void) { return psp_render_pixels(); }

/* Copy a rectangle between two buffers (sceGuCopyImage). */
static void block_transfer(uint32_t kick) {
    const uint32_t *r = g_st.reg;
    uint32_t src = (r[0xB2] & 0xFFFFF0) | ((r[0xB3] & 0xFF0000) << 8), sw = r[0xB3] & 0x7F8;
    uint32_t dst = (r[0xB4] & 0xFFFFF0) | ((r[0xB5] & 0xFF0000) << 8), dw = r[0xB5] & 0x7F8;
    uint32_t sx = r[0xEB] & 1023, sy = (r[0xEB] >> 10) & 1023;
    uint32_t dx = r[0xEC] & 1023, dy = (r[0xEC] >> 10) & 1023;
    uint32_t w = (r[0xEE] & 1023) + 1, h = ((r[0xEE] >> 10) & 1023) + 1;
    uint32_t bpp = (kick & 1) ? 4 : 2;
    if (psp_render_before_read)
        psp_render_before_read(src + (sy * sw + sx) * bpp, ((h - 1) * sw + w) * bpp);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t s = src + ((sy + y) * sw + sx) * bpp, d = dst + ((dy + y) * dw + dx) * bpp;
        for (uint32_t x = 0; x < w * bpp; x += 2) psp_write16(d + x, psp_read16(s + x));
    }
    if (psp_render_after_write)
        psp_render_after_write(dst + (dy * dw + dx) * bpp, ((h - 1) * dw + w) * bpp);
    g_st.serial++;
}

static uint32_t ge_addr(const ge_queue *q, uint32_t arg) {
    return ((q->base | arg) + q->offset) & 0x0FFFFFFF;
}

static void matrix_data(float *m, int size, int num_reg, uint32_t arg) {
    uint32_t i = g_st.reg[num_reg] & 0x7F;
    if (i < (uint32_t)size) { uint32_t b = arg << 8; memcpy(&m[i], &b, 4); }
    g_st.reg[num_reg] = i + 1;
}

/* Walk a list until END/FINISH, the stall address, or a step budget.
 *
 * The budget is not paranoia: a list whose JUMP forms a cycle is a normal
 * intermediate state while the CPU is still writing, and without a bound a
 * malformed or partially-written list hangs the host with no diagnostic. */
/* sceGeSetCallback: PspGeCallbackData { signal_func, signal_arg, finish_func, finish_arg } */
void psp_post_interrupt(uint32_t handler, uint32_t a0, uint32_t a1, uint32_t a2);

static void raise_callback(const ge_queue *q, int finish, uint32_t value) {
    if (q->cbid < 0 || q->cbid >= MAX_GE_CALLBACKS || !g_gecb[q->cbid].used) return;
    if (finish) psp_post_interrupt(g_gecb[q->cbid].finish, value, g_gecb[q->cbid].finish_arg, q->list);
    else        psp_post_interrupt(g_gecb[q->cbid].signal, value, g_gecb[q->cbid].signal_arg, q->list);
}


/* One summary line now and then, for reading off a console log. */
static void ge_report(void) {
    static int printed;
    if ((g_ge.lists & 511) != 0 || printed >= 40) return;
    printed++;
    fprintf(stderr, "ge: lists %llu call %u jump %u signal %u tex-on %u texaddr %u "
            "clut %u bezier %u spline %u unsupported %llu\n",
            (unsigned long long)g_ge.lists, g_hist[GE_CALL], g_hist[GE_JUMP], g_hist[GE_SIGNAL],
            g_hist[0x1E], g_hist[0xA0], g_hist[0xC4], g_hist[GE_BEZIER], g_hist[GE_SPLINE],
            (unsigned long long)g_st.unsupported);
    if (printed == 3 || printed == 8) {      /* who is waiting on what */
        psp_threadman_dump(stderr);
        psp_sas_report(stderr);
    }
}

static unsigned long long g_list_ns;      /* waktu CPU mengolah daftar gambar */

unsigned psp_ge_list_ms(void) {
    const unsigned ms = (unsigned)(g_list_ns / 1000000u);
    g_list_ns = 0;
    return ms;
}

static void run_list_inner(ge_queue *q);

static void run_list(ge_queue *q) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    run_list_inner(q);
    clock_gettime(CLOCK_MONOTONIC, &b);
    g_list_ns += (unsigned long long)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec));
}

static void run_list_inner(ge_queue *q) {
    uint64_t budget = 1u << 22;

    g_ge.lists++;
    g_st.serial++;
    ge_report();

    while (budget--) {
        /* 0x08.. (cached) dan 0x48.. (uncached) memori yang sama. */
        if (q->stall && !((q->list ^ q->stall) & PSP_ADDR_MASK)) break;   /* caught up to the CPU */

        uint32_t word = psp_read32(q->list);
        uint32_t cmd  = word >> 24;
        uint32_t arg  = word & 0x00FFFFFF;
        q->list += 4;
        g_ge.commands++;
        g_st.reg[cmd] = arg;
        if (cmd != GE_END && (cmd != 0x1E || (arg & 1))) g_hist[cmd]++;

        switch (cmd) {
        case GE_NOP:
            break;

        case GE_PRIM: {
            uint32_t type  = (arg >> 16) & 7;
            uint32_t count = arg & 0xFFFF;
            g_ge.prims[type]++;
            g_ge.vertices += count;
            ge_draw_prim(&g_st, (int)type, (int)count);
            break;
        }
        case GE_BEZIER:
        case GE_SPLINE:
            /* Patches are not expanded yet. */
            g_ge.prims[3]++;
            break;

        case GE_JUMP:
            q->list = ge_addr(q, arg & 0xFFFFFC);
            break;
        case GE_CALL:
            if (q->sp < GE_STACK) q->stack[q->sp++] = q->list;
            q->list = ge_addr(q, arg & 0xFFFFFC);
            break;
        case GE_RET:
            if (q->sp > 0) q->list = q->stack[--q->sp];
            break;
        case GE_BJUMP:
            /* Conditional on the bounding-box test; drawing the enclosed
             * commands is the conservative choice. */
            break;

        case GE_END:
            if (q->skip_end) { q->skip_end = 0; break; }   /* END of a sync FINISH */
            if (q->after_signal) {
                /* SIGNAL behaviours 0x10-0x12 are a jump, call and return
                 * (sceGuCallList uses them in call mode 1); the END carries
                 * the low half of the target. */
                const uint32_t how = (q->signal_word >> 16) & 0xFF;
                const uint32_t to = ((q->signal_word & 0xFFFF) << 16 | (arg & 0xFFFF)) & 0x0FFFFFFC;
                q->after_signal = 0;
                if (how == 0x11 && q->sp < GE_STACK) q->stack[q->sp++] = q->list;
                if (how == 0x10 || how == 0x11) q->list = to;
                else if (how == 0x12 && q->sp > 0) q->list = q->stack[--q->sp];
                break;
            }
            /* fall through */
        case GE_FINISH:
            /* SIGNAL SYNC, END, FINISH, END is a memory barrier: the list
             * goes on. sceGu's image copy queue uses it between copies, and
             * stopping there lost every copy after the first one. */
            if (cmd == GE_FINISH && q->synced) { q->synced = 0; q->skip_end = 1; break; }
            if (cmd == GE_FINISH) { g_ge.finishes++; raise_callback(q, 1, arg & 0xFFFF); }
            q->done = 1;
            return;

        case GE_SIGNAL:
            {
                const uint32_t how = (arg >> 16) & 0xFF;
                if (how == 0x08) q->synced = 1;        /* never calls user code */
                else if (how < 0x10 || how > 0x12) raise_callback(q, 0, arg & 0xFFFF);
            }
            q->signal_word = arg;
            /* END berikutnya milik sinyal ini, walau baru tiba setelah stall maju. */
            q->after_signal = 1;
            break;

        case GE_BASE:        q->base = (arg & 0x0F0000) << 8; break;
        case GE_ORIGIN_ADDR: q->offset = q->list - 4; break;
        case GE_OFFSET_ADDR: q->offset = arg << 8; break;
        case GE_VADDR:       g_st.vaddr = ge_addr(q, arg); break;
        case GE_IADDR:       g_st.iaddr = ge_addr(q, arg); break;

        case GE_FBP:
        case GE_FBW:
            g_st.serial++;              /* render-to-texture */
            break;

        case 0x2B: matrix_data(g_st.bone, 96, 0x2A, arg); break;
        case 0x3B: matrix_data(g_st.world, 12, 0x3A, arg); break;
        case 0x3D: matrix_data(g_st.view, 12, 0x3C, arg); break;
        case 0x3F: matrix_data(g_st.proj, 16, 0x3E, arg); break;
        case 0x41: matrix_data(g_st.tgen, 12, 0x40, arg); break;

        case 0xC4: {                    /* load CLUT, 32 bytes per unit */
            uint32_t src = (g_st.reg[0xB0] & 0xFFFFF0) | ((g_st.reg[0xB1] & 0x0F0000) << 8);
            uint32_t n = (arg & 0x3F) * 32;
            if (n > sizeof g_st.clut) n = sizeof g_st.clut;
            for (uint32_t k = 0; src && k < n; k++) g_st.clut[k] = psp_read8(src + k);
            break;
        }
        case 0xCB: case 0xCC: g_st.serial++; break;     /* texture flush/sync */
        case 0xEA: block_transfer(arg); break;

        default:                        /* plain state: already in reg[] */
            break;
        }
    }
}

/* ---- the calls ----------------------------------------------------------- */

static ge_queue *find_queue(uint32_t id) {
    for (int i = 0; i < MAX_QUEUES; i++)
        if (g_queue[i].used && g_queue[i].id == id) return &g_queue[i];
    return NULL;
}

static void enqueue(int head) {
    /* (list, stall, cbid, arg) */
    ge_queue *q = NULL;
    /* PES6PORT: a finished list's slot is free again. Without this the ninth
     * list ever enqueued was refused, and every one after it -- the game kept
     * running and nothing was drawn. A list still waiting at its stall
     * address stays allocated. */
    for (int i = 0; i < MAX_QUEUES; i++)
        if (!g_queue[i].used || g_queue[i].done) { q = &g_queue[i]; break; }
    if (!q) { psp_ret(SCE_KERNEL_ERROR_NO_MEMORY); return; }

    memset(q, 0, sizeof *q);
    q->id    = g_next_id++;
    q->list  = psp_arg(0) & ~3u;
    q->stall = psp_arg(1) & ~3u;
    q->used  = 1;
    (void)head;
    q->cbid  = (int)psp_arg(2);

    /* Hardware runs the list asynchronously. We run it here and finish before
     * returning, which is indistinguishable from the game's point of view
     * because every way it can observe progress -- ListSync, DrawSync -- then
     * reports completion. */
    run_list(q);
    psp_ret(q->id);
}

static void hle_ListEnQueue(void)     { enqueue(0); }
static void hle_ListEnQueueHead(void) { enqueue(1); }

static void hle_ListUpdateStallAddr(void) {
    ge_queue *q = find_queue(psp_arg(0));
    if (!q) { psp_ret(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    q->stall = psp_arg(1) & ~3u;
    if (!q->done) run_list(q);          /* the new stall released more commands */
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Lists are complete by the time they are enqueued, so every sync succeeds
 * immediately. */
static void hle_ListSync(void) { psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_DrawSync(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_Break(void)    { psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_Continue(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_SetCallback(void) {
    const uint32_t p = psp_arg(0);
    for (int i = 0; i < MAX_GE_CALLBACKS; i++) {
        if (g_gecb[i].used) continue;
        g_gecb[i].signal     = psp_read32(p);
        g_gecb[i].signal_arg = psp_read32(p + 4);
        g_gecb[i].finish     = psp_read32(p + 8);
        g_gecb[i].finish_arg = psp_read32(p + 12);
        g_gecb[i].used = 1;
        psp_ret(i);
        return;
    }
    psp_ret(SCE_KERNEL_ERROR_NO_MEMORY);
}
static void hle_UnsetCallback(void) {
    if (psp_arg(0) < MAX_GE_CALLBACKS) g_gecb[psp_arg(0)].used = 0;
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* eDRAM is the GPU-visible VRAM window: 2 MB at 0x04000000. */
static void hle_EdramGetAddr(void) { psp_ret(PSP_VRAM_BASE); }
static void hle_EdramGetSize(void) { psp_ret(PSP_VRAM_SIZE); }

void psp_ge_register(void) {
    psp_hle_register(0xAB49E76A, "sceGe_user", "sceGeListEnQueue",         hle_ListEnQueue);
    psp_hle_register(0x1C0D95A6, "sceGe_user", "sceGeListEnQueueHead",     hle_ListEnQueueHead);
    psp_hle_register(0xE0D68148, "sceGe_user", "sceGeListUpdateStallAddr", hle_ListUpdateStallAddr);
    psp_hle_register(0x03444EB4, "sceGe_user", "sceGeListSync",            hle_ListSync);
    psp_hle_register(0xB287BD61, "sceGe_user", "sceGeDrawSync",            hle_DrawSync);
    psp_hle_register(0xB448EC0D, "sceGe_user", "sceGeBreak",               hle_Break);
    psp_hle_register(0x4C06E472, "sceGe_user", "sceGeContinue",            hle_Continue);
    psp_hle_register(0xA4FC06A4, "sceGe_user", "sceGeSetCallback",         hle_SetCallback);
    psp_hle_register(0x05DB22CE, "sceGe_user", "sceGeUnsetCallback",       hle_UnsetCallback);
    psp_hle_register(0xE47E40E4, "sceGe_user", "sceGeEdramGetAddr",        hle_EdramGetAddr);
    psp_hle_register(0x1F6752AD, "sceGe_user", "sceGeEdramGetSize",        hle_EdramGetSize);
}
