/* Adapted from the Danball-Senki port (GPL-3.0). */
/* Keluaran suara: campur semua channel PSP (44,1 kHz) ke audout (48 kHz). */
#include "audio.h"

#include <switch.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "psprecomp/hle.h"

#define CHANNELS 9                /* 0-7 sceAudio, 8 output2 */
#define RING     16384            /* frame per channel, pangkat dua */
#define FRAMES   1024
#define BUFFERS  3
#define BUFSIZE  0x1000           /* 1024 frame stereo 16-bit */
#define PRIME    3072             /* cadangan ~64 ms sebelum mulai diputar */

typedef struct {
    int16_t data[RING * 2];
    uint32_t rd, wr;
    int16_t prev[2];
    uint32_t phase;               /* 16.16 */
    int primed, waited;           /* tahan dulu sampai cadangan cukup */
} channel;

static channel g_ch[CHANNELS];
static Mutex g_lock;
static Thread g_thread;
static volatile int g_run;
static int g_started;
static AudioOutBuffer g_buf[BUFFERS];
static void *g_mem[BUFFERS];

static int16_t clamp16(int v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

/* Dipanggil thread game: ubah ke 48 kHz (interpolasi linear) dan antrekan. */
static void sink(int ch, const int16_t *pcm, int frames, int voll, int volr) {
    if (ch < 0 || ch >= CHANNELS) return;
    if (voll > 0xFFFF) voll = 0x8000;
    if (volr > 0xFFFF) volr = 0x8000;
    const uint32_t step = (uint32_t)((44100ull << 16) / 48000ull);
    channel *c = &g_ch[ch];
    mutexLock(&g_lock);
    for (int i = 0; i < frames; i++) {
        int l = (int)(((int64_t)pcm[i * 2] * voll) >> 15), r = (int)(((int64_t)pcm[i * 2 + 1] * volr) >> 15);
        int16_t cur[2] = { clamp16(l), clamp16(r) };
        while (c->phase < 0x10000) {
            if (c->wr - c->rd >= RING) c->rd++;          /* penuh: buang yang lama */
            uint32_t w = c->wr++ & (RING - 1);
            for (int k = 0; k < 2; k++)
                c->data[w * 2 + k] = (int16_t)(c->prev[k] + (((cur[k] - c->prev[k]) * (int)(c->phase >> 1)) >> 15));
            c->phase += step;
        }
        c->phase -= 0x10000;
        c->prev[0] = cur[0]; c->prev[1] = cur[1];
    }
    mutexUnlock(&g_lock);
}

static void mix(int16_t *out) {
    int acc[FRAMES * 2];
    memset(acc, 0, sizeof acc);
    mutexLock(&g_lock);
    for (int i = 0; i < CHANNELS; i++) {
        channel *c = &g_ch[i];
        uint32_t n = c->wr - c->rd;
        if (!c->primed) {
            /* Kehabisan data lalu lanjut sepotong-sepotong = bunyi kresek. */
            if (!n || (n < PRIME && ++c->waited < 5)) continue;
            c->primed = 1;
        }
        if (n < FRAMES) { c->primed = 0; c->waited = 0; }
        if (n > FRAMES) n = FRAMES;
        for (uint32_t f = 0; f < n; f++) {
            uint32_t r = c->rd++ & (RING - 1);
            acc[f * 2] += c->data[r * 2];
            acc[f * 2 + 1] += c->data[r * 2 + 1];
        }
    }
    mutexUnlock(&g_lock);
    for (int i = 0; i < FRAMES * 2; i++) out[i] = clamp16(acc[i]);
}

static void append(AudioOutBuffer *b) {
    mix((int16_t *)b->buffer);
    b->data_size = BUFSIZE;
    b->data_offset = 0;
    armDCacheFlush(b->buffer, BUFSIZE);
    audoutAppendAudioOutBuffer(b);
}

static void run(void *arg) {
    (void)arg;
    for (int i = 0; i < BUFFERS; i++) append(&g_buf[i]);
    while (g_run) {
        AudioOutBuffer *done = NULL;
        u32 n = 0;
        if (R_FAILED(audoutWaitPlayFinish(&done, &n, 100000000ull))) continue;
        while (done && n) {       /* bisa lebih dari satu buffer yang selesai */
            append(done);
            done = NULL; n = 0;
            if (R_FAILED(audoutGetReleasedAudioOutBuffer(&done, &n))) break;
        }
    }
}

void audio_start(void) {
    if (R_FAILED(audoutInitialize())) { fprintf(stderr, "audio: audoutInitialize gagal\n"); return; }
    for (int i = 0; i < BUFFERS; i++) {
        g_mem[i] = memalign(0x1000, BUFSIZE);
        if (!g_mem[i]) return;
        g_buf[i].next = NULL;
        g_buf[i].buffer = g_mem[i];
        g_buf[i].buffer_size = BUFSIZE;
    }
    mutexInit(&g_lock);
    g_run = 1;
    if (R_FAILED(audoutStartAudioOut()) ||
        R_FAILED(threadCreate(&g_thread, run, NULL, NULL, 0x8000, 0x2B, -2)) ||
        R_FAILED(threadStart(&g_thread))) {
        fprintf(stderr, "audio: tidak bisa mulai\n");
        return;
    }
    g_started = 1;
    psp_set_audio_sink(sink);
    fprintf(stderr, "audio: aktif\n");
}

void audio_stop(void) {
    if (!g_started) return;
    g_started = 0;
    psp_set_audio_sink(NULL);
    g_run = 0;
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    audoutStopAudioOut();
    audoutExit();
}
