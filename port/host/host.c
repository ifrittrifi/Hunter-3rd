/* MHP3rd PC harness: load the decrypted EBOOT, run it, log and screenshot.
 * MHP_END=n vblanks then dump state; MHP_EVERY=n screenshot period;
 * MHP_KEYS="vblank:hexmask,..." */
#include <psprecomp/render.h>
#include <psprecomp/cpu.h>
#include <psprecomp/mem.h>
#include <psprecomp/hle.h>
#include <psprecomp/dispatch.h>
#include <psprecomp/overlay.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void psp_recomp_register(void);
void psp_threadman_run(void);
void psp_set_vblank_hook(void (*fn)(void));
void psp_threadman_dump(FILE *out);
void psp_ge_dump_stats(FILE *out);
int  psp_display_capture(const char *path);

static long g_vbl, g_end = 600, g_every = 60;
static void dump_ram(void);
/* save every code overlay (MWo3 header) seen in memory, once each */
static void capture_overlays(void) {
    for (uint32_t a = 0x09000000; a < 0x0A000000; a += 0x80) {
        if (psp_read32(a) != 0x336F574Du || psp_read32(a + 8) != a) continue;
        uint32_t n = psp_read32(a + 12) + psp_read32(a + 16) + 0x40;
        char name[33] = {0}, path[160];
        psp_mem_read_block(name, a + 32, 32);
        if (n > 0x400000 || strchr(name, '/')) continue;
        snprintf(path, sizeof path, "../work/ovl/%s@%08X", name, a);
        FILE *t = fopen(path, "rb");
        if (t) { fclose(t); continue; }
        unsigned char *m = malloc(n); psp_mem_read_block(m, a, n);
        FILE *w = fopen(path, "wb"); if (w) { fwrite(m, 1, n, w); fclose(w); fprintf(stderr, "captured overlay %s\n", name); }
        free(m);
    }
}
/* MHP_FIFO=path: the game pauses until a command arrives:
 *   "<mask-hex> <ax> <ay> <frames>"  hold input for that many vblanks
 *   "s <file.ppm>"  screenshot      "q" quit */
static FILE *g_fifo; static long g_left; static uint32_t g_mask; static int g_ax = 128, g_ay = 128;
static void fifo_step(void) {
    const char *path = getenv("MHP_FIFO");
    while (g_left <= 0) {
        char line[256];
        if (!g_fifo) g_fifo = fopen(path, "r");
        if (!g_fifo) exit(1);
        if (!fgets(line, sizeof line, g_fifo)) { fclose(g_fifo); g_fifo = NULL; continue; }
        if (line[0] == 't') { psp_threadman_dump(stderr); fflush(stderr); continue; }
        if (line[0] == 'q') { capture_overlays(); dump_ram(); exit(0); }
        if (line[0] == 's') {
            line[strcspn(line, "\n")] = 0;
            psp_display_capture(line + 2);
            fprintf(stderr, "ack shot vbl=%ld\n", g_vbl); fflush(stderr); continue;
        }
        if (sscanf(line, "%x %d %d %ld", &g_mask, &g_ax, &g_ay, &g_left) != 4) g_left = 0;
    }
    psp_ctrl_set(g_mask, g_ax, g_ay);
    --g_left;
}
static void on_vblank(void) {
    ++g_vbl;
    if (g_vbl % 4 == 0) capture_overlays();
    if (getenv("MHP_FIFO")) { fifo_step(); return; }
    const char *k = getenv("MHP_KEYS");
    if (k) {
        uint32_t mask = 0;
        while (*k) {
            char *e; long at = strtol(k, &e, 10);
            if (*e != ':') break;
            uint32_t m = (uint32_t)strtoul(e + 1, &e, 16);
            if (g_vbl >= at && g_vbl < at + 6) mask |= m;
            k = *e ? e + 1 : e;
        }
        psp_ctrl_set(mask, 128, 128);
    }
    if (g_vbl % g_every == 0) {
        char name[64]; snprintf(name, sizeof name, "shot_%05ld.ppm", g_vbl);
        psp_display_capture(name);
    }
    if (g_vbl == g_end) {
        dump_ram();
        psp_threadman_dump(stderr);
        psp_ge_dump_stats(stderr);
        psp_hle_dump_recent(stderr);
        exit(0);
    }
}
static void dump_ram(void) {
    static unsigned char r[0x1800000];
    FILE *w = fopen("ram.bin", "wb");
    if (!w) return;
    psp_mem_read_block(r, 0x08800000, sizeof r);
    fwrite(r, 1, sizeof r, w); fclose(w);
}
void psp_unimplemented(uint32_t addr, const char *what) {
    capture_overlays();
    dump_ram();
    fprintf(stderr, "UNIMPLEMENTED at 0x%08X: %s\n", addr, what);
    psp_hle_dump_recent(stderr);
    exit(3);
}
/* MHP_AUDIO=1: append every PSP audio channel to audio_chN.raw (s16 stereo 44.1 kHz). */
static void audio_dump(int ch, const int16_t *pcm, int frames, int voll, int volr) {
    static FILE *f[9];
    (void)voll; (void)volr;
    if (ch < 0 || ch > 8) return;
    if (!f[ch]) { char p[32]; snprintf(p, sizeof p, "audio_ch%d.raw", ch); f[ch] = fopen(p, "wb"); }
    if (f[ch]) { fwrite(pcm, 4, (size_t)frames, f[ch]); fflush(f[ch]); }
}
static void unknown_call(uint32_t a) { psp_unimplemented(a, "call to unknown address"); }
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb"); if (!f) return 1;
    static unsigned char b[8u << 20]; size_t n = fread(b, 1, sizeof b, f); fclose(f);
    if (n < 52 || psp_mem_init()) return 1;
    uint32_t phoff, end = 0; memcpy(&phoff, b + 28, 4);
    for (int i = 0; i < b[44]; i++) {
        uint32_t p[8]; memcpy(p, b + phoff + 32 * i, 32);
        if (p[0] != 1) continue;
        psp_mem_write_block(p[2], b + p[1], p[4]);
        if (p[2] + p[5] > end) end = p[2] + p[5];
    }
    psp_hle_init();
    { void psp_mhp_register(void); psp_mhp_register(); }
    psp_io_set_root("disc_root");
    psp_sysmem_set_range((end + 0xFF) & ~0xFFu, 0);
    psp_cpu_reset();
    psp_cpu.r[26] = 0x087F0000; psp_cpu.r[27] = 0x087F1000;
    psp_recomp_register();
    psp_ovl_init(unknown_call);
    psp_cpu.r[28] = 0x08A23EC0;
    psp_cpu.r[29] = 0x09FFF000;
    psp_cpu.r[31] = 0;
    if (getenv("MHP_END")) g_end = atol(getenv("MHP_END"));
    if (getenv("MHP_EVERY")) g_every = atol(getenv("MHP_EVERY"));
    psp_set_vblank_hook(on_vblank);
    if (getenv("MHP_AUDIO")) psp_set_audio_sink(audio_dump);
    fprintf(stderr, "module_start, end of image 0x%08X\n", end);
    psp_dispatch(0x088214C8);
    psp_threadman_run();
    fprintf(stderr, "stopped after %u dispatches, vblank %ld\n", psp_dispatch_count(), g_vbl);
    psp_hle_dump_recent(stderr);
    return 0;
}
