/* Hunter-3rd: Switch host. GE drawn by the GPU through Vulkan (Mesa, MesaBO2-Switch).
 * SD files in sdmc:/switch/Hunter-3rd/: EBOOT.elf (your decrypted EBOOT), game.iso.
 * Optional config.ini lines: resolusi=1..4 (default 2), gpu=0 (CPU renderer).
 * Log: debug.log. Quit: + and - together. No movie picture yet. */
#include <switch.h>
#include <psprecomp/cpu.h>
#include <psprecomp/mem.h>
#include <psprecomp/hle.h>
#include <psprecomp/dispatch.h>
#include <psprecomp/overlay.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <psprecomp/render.h>
#include "vk_present.h"
#include "audio.h"

#define DIR "sdmc:/switch/Hunter-3rd/"
void psp_recomp_register(void);
void psp_mhp_register(void);
void psp_threadman_run(void);
void psp_set_vblank_hook(void (*fn)(void));

static int g_vk;
static PadState g_pad;
static unsigned g_vbl;

/* Show a text message and wait for +. Only before Vulkan owns the screen. */
static void fail_screen(const char *msg) {
    consoleInit(NULL);
    printf("Hunter-3rd\n\n%s\n\nPress + to exit.\n", msg);
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
}

static void quit(void) {
    fflush(stderr);
    exit(0);                                  /* vkp_shutdown runs via atexit */
}

static int config(const char *key, int def) {
    FILE *f = fopen(DIR "config.ini", "r");
    if (!f) return def;
    char line[128];
    const size_t n = strlen(key);
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, key, n) && line[n] == '=') def = atoi(line + n + 1);
    fclose(f);
    return def;
}

void psp_set_osk_hook(int (*fn)(char *text, int max));

/* The PSP on-screen keyboard is the Switch system keyboard here. */
static int keyboard(char *text, int max) {
    SwkbdConfig kbd;
    char out[64] = "";
    if (R_FAILED(swkbdCreate(&kbd, 0))) return 0;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetStringLenMax(&kbd, max);
    swkbdConfigSetInitialText(&kbd, text);
    const Result rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc) || !out[0]) return 0;
    int n = 0;                                    /* the game font is ASCII only */
    for (const char *s = out; *s && n < max; s++)
        if ((unsigned char)*s >= 32 && (unsigned char)*s < 127) text[n++] = *s;
    text[n] = 0;
    return n > 0;
}

static void on_vblank(void) {
    if (!appletMainLoop()) quit();
    padUpdate(&g_pad);
    const u64 k = padGetButtons(&g_pad);
    if ((k & HidNpadButton_Plus) && (k & HidNpadButton_Minus)) quit();
    static const struct { u64 nx; uint32_t psp; } MAP[] = {
        { HidNpadButton_A, 0x2000 },     { HidNpadButton_B, 0x4000 },
        { HidNpadButton_X, 0x1000 },     { HidNpadButton_Y, 0x8000 },
        { HidNpadButton_Plus, 0x0008 },  { HidNpadButton_Minus, 0x0001 },
        { HidNpadButton_Up, 0x0010 },    { HidNpadButton_Right, 0x0020 },
        { HidNpadButton_Down, 0x0040 },  { HidNpadButton_Left, 0x0080 },
        { HidNpadButton_StickRUp, 0x0010 },   { HidNpadButton_StickRRight, 0x0020 },
        { HidNpadButton_StickRDown, 0x0040 }, { HidNpadButton_StickRLeft, 0x0080 },
        { HidNpadButton_L | HidNpadButton_ZL, 0x0100 }, { HidNpadButton_R | HidNpadButton_ZR, 0x0200 },
    };
    uint32_t mask = 0;
    for (size_t i = 0; i < sizeof MAP / sizeof MAP[0]; i++) if (k & MAP[i].nx) mask |= MAP[i].psp;
    const HidAnalogStickState s = padGetStickPos(&g_pad, 0);
    int ax = 128 + s.x * 127 / 32767, ay = 128 - s.y * 127 / 32767;
    psp_ctrl_set(mask, (uint8_t)(ax < 0 ? 0 : ax > 255 ? 255 : ax), (uint8_t)(ay < 0 ? 0 : ay > 255 ? 255 : ay));
    if (++g_vbl % 2 == 0) vkp_present(0);
    if (g_vbl % 120 == 0) fflush(stderr);
}

void psp_unimplemented(uint32_t addr, const char *what) {
    fprintf(stderr, "UNIMPLEMENTED at 0x%08X: %s\n", addr, what);
    psp_hle_dump_recent(stderr);
    quit();
}
static void unknown_call(uint32_t a) { psp_unimplemented(a, "call to unknown address"); }

/* Copy the ELF's loadable segments into PSP memory. Returns the end address, 0 on failure. */
static uint32_t load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char *b = malloc(8u << 20);
    const size_t n = b ? fread(b, 1, 8u << 20, f) : 0;
    fclose(f);
    uint32_t end = 0, phoff = 0;
    if (n >= 52 && memcmp(b, "\x7f" "ELF", 4) == 0) {
        memcpy(&phoff, b + 28, 4);
        for (int i = 0; i < b[44]; i++) {
            uint32_t p[8];
            if ((size_t)phoff + 32 * (i + 1) > n) break;
            memcpy(p, b + phoff + 32 * i, 32);
            if (p[0] != 1) continue;
            if ((size_t)p[1] + p[4] > n || psp_mem_write_block(p[2], b + p[1], p[4])) { end = 0; break; }
            if (p[2] + p[5] > end) end = p[2] + p[5];
        }
    }
    free(b);
    return end;
}

int main(void) {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    mkdir("sdmc:/switch/Hunter-3rd", 0777);
    if (!freopen(DIR "debug.log", "w", stderr)) { fail_screen("Cannot write " DIR "debug.log"); return 0; }

    struct stat st;
    if (stat(DIR "game.iso", &st) != 0) { fail_screen("Missing " DIR "game.iso"); return 0; }
    if (psp_mem_init() != 0) { fail_screen("Not enough memory. Start through a game (hold R)."); return 0; }
    setenv("PES6_DISC_ISO", DIR "game.iso", 1);
    const uint32_t end = load_elf(DIR "EBOOT.elf");
    if (!end) { fail_screen("Missing or not a decrypted ELF: " DIR "EBOOT.elf"); return 0; }

    psp_hle_init();
    psp_mhp_register();
    psp_io_set_root("sdmc:/switch/Hunter-3rd");
    psp_sysmem_set_range((end + 0xFF) & ~0xFFu, 0);
    psp_cpu_reset();
    psp_cpu.r[26] = 0x087F0000; psp_cpu.r[27] = 0x087F1000;
    psp_recomp_register();
    psp_ovl_init(unknown_call);
    psp_cpu.r[28] = 0x08A23EC0;
    psp_cpu.r[29] = 0x09FFF000;
    psp_cpu.r[31] = 0;

    int scale = config("resolusi", 2);
    psp_render_set_scale(scale < 1 ? 1 : scale > 4 ? 4 : scale);
    if (vkp_init(config("gpu", 1), 0) != 0) {
        vkp_shutdown();
        fail_screen("Vulkan init failed. See debug.log.");
        return 0;
    }
    g_vk = 1;
    atexit(vkp_shutdown);
    psp_set_osk_hook(keyboard);
    audio_start();
    atexit(audio_stop);
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
    psp_set_vblank_hook(on_vblank);
    fprintf(stderr, "module_start, image end 0x%08X\n", end);
    psp_dispatch(0x088214C8);
    psp_threadman_set_realtime(1);
    psp_threadman_run();
    fprintf(stderr, "game stopped\n");
    psp_hle_dump_recent(stderr);
    fflush(stderr);
    while (g_vk && appletMainLoop()) {        /* dark red screen until + */
        padUpdate(&g_pad);
        if (padGetButtons(&g_pad) & HidNpadButton_Plus) break;
        vkp_present(1);
        svcSleepThread(16000000ull);
    }
    quit();
    return 0;
}
