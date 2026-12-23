/* Hunter-3rd: Switch host. Software renderer shown through a libnx framebuffer.
 * SD files in sdmc:/switch/Hunter-3rd/: EBOOT.elf (your decrypted EBOOT), game.iso.
 * Log: debug.log. Quit: + and - together. No sound, no movie picture yet. */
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

#define DIR "sdmc:/switch/Hunter-3rd/"
void psp_recomp_register(void);
void psp_mhp_register(void);
void psp_threadman_run(void);
void psp_set_vblank_hook(void (*fn)(void));

static Framebuffer g_fb;
static int g_fb_on;
static PadState g_pad;
static unsigned g_vbl;

/* Show a text message and wait for +. Only before the framebuffer exists. */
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
    if (g_fb_on) framebufferClose(&g_fb);
    exit(0);
}

static void present(void) {
    u32 stride_bytes;
    u8 *out = (u8 *)framebufferBegin(&g_fb, &stride_bytes);
    const uint32_t addr = psp_display_framebuffer(), stride = psp_display_stride();
    const int fmt = psp_display_format();
    static uint32_t line[480];
    int last = -1;
    for (int y = 0; y < 720; y++) {
        const int sy = y * 272 / 720;
        if (sy != last) {
            last = sy;
            for (int x = 0; x < 480; x++) {
                uint32_t c = 0;
                if (addr && fmt == 3) c = psp_read32(addr + (sy * stride + x) * 4);
                else if (addr) {
                    const uint32_t p = psp_read16(addr + (sy * stride + x) * 2);
                    uint32_t r, g, b;
                    if (fmt == 0)      { r = (p & 31) << 3; g = (p >> 5 & 63) << 2; b = (p >> 11) << 3; }
                    else if (fmt == 1) { r = (p & 31) << 3; g = (p >> 5 & 31) << 3; b = (p >> 10 & 31) << 3; }
                    else               { r = (p & 15) * 17; g = (p >> 4 & 15) * 17; b = (p >> 8 & 15) * 17; }
                    c = r | g << 8 | b << 16;
                }
                line[x] = c | 0xFF000000u;
            }
        }
        uint32_t *dst = (uint32_t *)(out + y * stride_bytes);
        for (int x = 0; x < 1280; x++) dst[x] = line[x * 3 / 8];
    }
    framebufferEnd(&g_fb);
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
    if (++g_vbl % 2 == 0) present();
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

    framebufferCreate(&g_fb, nwindowGetDefault(), 1280, 720, PIXEL_FORMAT_RGBA_8888, 2);
    framebufferMakeLinear(&g_fb);
    g_fb_on = 1;
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
    psp_set_vblank_hook(on_vblank);
    fprintf(stderr, "module_start, image end 0x%08X\n", end);
    psp_dispatch(0x088214C8);
    psp_threadman_set_realtime(1);
    psp_threadman_run();
    fprintf(stderr, "game stopped\n");
    psp_hle_dump_recent(stderr);
    quit();
    return 0;
}
