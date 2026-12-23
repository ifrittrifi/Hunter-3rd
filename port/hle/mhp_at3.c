/* sceAtrac3plus: the game loads a whole .at3 (RIFF) file into memory, then asks
 * for one frame of PCM at a time. */
#include <stdio.h>
#include <string.h>

#include "psprecomp/cpu.h"
#include "psprecomp/hle.h"
#include "psprecomp/mem.h"
#include "at3_codec.h"

#define IDS 6
#define ERR_NO_ID      0x80630003u
#define ERR_BAD_ID     0x80630005u
#define ERR_BAD_DATA   0x80630006u
#define ERR_DECODED    0x80630024u

typedef struct {
    int used, plus, block, channels, spf, skip, frames, kbps;
    int end, loop_start, loop_end;          /* output sample positions, inclusive */
    int pos, loops_left;
    uint32_t buf, size, data;
    void *codec;
} track;
static track g_t[IDS];

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

static int parse(track *t, const uint8_t *d, uint32_t size) {
    if (size < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return -1;
    const uint8_t *extra = NULL;
    int extra_len = 0, fact_n = -1, fact_off = 0, ls = -1, le = -1;
    uint32_t data_off = 0, data_len = 0;
    for (uint32_t p = 12; p + 8 <= size;) {
        const uint8_t *c = d + p + 8;
        uint32_t n = le32(d + p + 4), have = size - p - 8;
        if (!memcmp(d + p, "data", 4)) { data_off = p + 8; data_len = n < have ? n : have; }
        if (n > have) break;
        if (!memcmp(d + p, "fmt ", 4) && n >= 16) {
            const uint32_t tag = le16(c);
            if (tag != 0x270 && tag != 0xFFFE) return -1;
            t->plus = tag == 0xFFFE;
            t->channels = (int)le16(c + 2);
            t->kbps = (int)(le32(c + 8) * 8 / 1000);
            t->block = (int)le16(c + 12);
            if (n > 18) { extra = c + 18; extra_len = (int)n - 18; }
        } else if (!memcmp(d + p, "fact", 4) && n >= 4) {
            fact_n = (int)le32(c);
            if (n >= 8) fact_off = (int)le32(c + (n >= 12 ? 8 : 4));
        } else if (!memcmp(d + p, "smpl", 4) && n >= 60 && le32(c + 28)) {
            ls = (int)le32(c + 44);
            le = (int)le32(c + 48);
        }
        p += 8 + n + (n & 1);
    }
    if (!t->block || !data_off || data_len < (uint32_t)t->block || t->channels < 1 || t->channels > 2)
        return -1;
    t->spf = t->plus ? 2048 : 1024;
    t->skip = fact_off + (t->plus ? 368 : 69);
    t->frames = (int)(data_len / t->block);
    t->data = t->buf + data_off;
    t->end = (fact_n > 0 ? fact_n : t->frames * t->spf - t->skip) - 1;
    if (ls >= 0 && le > ls) {
        t->loop_start = ls > t->skip ? ls - t->skip : 0;
        t->loop_end = le - t->skip < t->end ? le - t->skip : t->end;
    } else t->loop_start = t->loop_end = -1;
    t->codec = at3c_open(d, size, t->plus, t->block, t->channels, extra, extra_len);
    return t->codec ? 0 : -1;
}

static track *get(void) {
    const uint32_t id = psp_arg(0);
    if (id >= IDS || !g_t[id].used) { psp_ret(ERR_BAD_ID); return NULL; }
    return &g_t[id];
}
static void put(uint32_t a, uint32_t v) { if (a) psp_write32(a, v); }

static void SetDataAndGetID(void) {
    int id = 0;
    while (id < IDS && g_t[id].used) id++;
    if (id == IDS) { psp_ret(ERR_NO_ID); return; }
    track *t = &g_t[id];
    memset(t, 0, sizeof *t);
    t->buf = psp_arg(0);
    t->size = psp_arg(1);
    const uint8_t *d = psp_mem_ptr(t->buf, t->size);
    if (!d || parse(t, d, t->size) != 0) {
        fprintf(stderr, "atrac: data not usable (%08X, %u bytes)\n", t->buf, t->size);
        psp_ret(ERR_BAD_DATA);
        return;
    }
    t->used = 1;
    fprintf(stderr, "atrac: id %d, ATRAC3%s, %u bytes, %d samples, loop %d-%d\n",
            id, t->plus ? "+" : "", t->size, t->end + 1, t->loop_start, t->loop_end);
    psp_ret((uint32_t)id);
}

static void Release(void) {
    track *t = get();
    if (!t) return;
    at3c_close(t->codec);
    t->used = 0;
    psp_ret(0);
}

/* (id, pcm, &samples, &finished, &remainingFrames) */
static void DecodeData(void) {
    static int16_t pcm[2048 * 2];
    track *t = get();
    if (!t) return;
    const uint32_t out = psp_arg(1), np = psp_arg(2), fin = psp_arg(3), rem = psp_arg(4);
    const int looping = t->loops_left != 0 && t->loop_end >= 0;
    if (!looping && t->pos > t->end) {
        put(np, 0); put(fin, 1); put(rem, 0);
        psp_ret(ERR_DECODED);
        return;
    }
    const int d = t->pos + t->skip, k = d / t->spf, at = d % t->spf;
    int n = t->spf - at;
    const int last = looping ? t->loop_end : t->end;
    if (t->pos + n > last + 1) n = last + 1 - t->pos;
    memset(pcm, 0, sizeof pcm);
    const uint8_t *f = k < t->frames ? psp_mem_ptr(t->data + (uint32_t)k * t->block, t->block) : NULL;
    if (f) at3c_frame(t->codec, k, f, pcm);
    if (out && n > 0) {
        void *dst = psp_mem_ptr(out, (uint32_t)n * 4);
        if (dst) memcpy(dst, pcm + at * 2, (size_t)n * 4);
    }
    t->pos += n;
    int finished = 0;
    if (t->pos > last) {
        if (looping) { t->pos = t->loop_start; if (t->loops_left > 0) t->loops_left--; }
        else finished = 1;
    }
    put(np, (uint32_t)n);
    put(fin, (uint32_t)finished);
    put(rem, 0xFFFFFFFFu);                       /* all data is in memory */
    psp_ret(0);
}

static void RemainFrame(void) { if (get()) { put(psp_arg(1), 0xFFFFFFFFu); psp_ret(0); } }
static void SoundSample(void) {
    track *t = get();
    if (!t) return;
    put(psp_arg(1), (uint32_t)t->end);
    put(psp_arg(2), (uint32_t)t->loop_start);
    put(psp_arg(3), (uint32_t)t->loop_end);
    psp_ret(0);
}
static void Bitrate(void) { track *t = get(); if (t) { put(psp_arg(1), (uint32_t)t->kbps); psp_ret(0); } }
static void LoopNum(void) { track *t = get(); if (t) { t->loops_left = (int)psp_arg(1); psp_ret(0); } }
static void LoopStatus(void) {
    track *t = get();
    if (!t) return;
    put(psp_arg(1), (uint32_t)t->loops_left);
    put(psp_arg(2), t->loop_end >= 0);
    psp_ret(0);
}
static void NextPosition(void) {
    track *t = get();
    if (!t) return;
    if (t->pos > t->end) { psp_ret(ERR_DECODED); return; }
    put(psp_arg(1), (uint32_t)t->pos);
    psp_ret(0);
}
static void ResetPosition(void) {
    track *t = get();
    if (!t) return;
    const int s = (int)psp_arg(1);
    t->pos = s < 0 ? 0 : s > t->end ? t->end : s;
    psp_ret(0);
}
static void StreamInfo(void) {
    track *t = get();
    if (!t) return;
    put(psp_arg(1), t->buf); put(psp_arg(2), 0); put(psp_arg(3), 0);
    psp_ret(0);
}
static void ResetInfo(void) {
    track *t = get();
    if (!t) return;
    void *p = psp_mem_ptr(psp_arg(2), 32);
    if (p) memset(p, 0, 32);
    psp_ret(0);
}

void psp_mhp_atrac_register(void) {
#define R(nid, name, fn) psp_hle_register(nid, "sceAtrac3plus", name, fn)
    R(0x7A20E7AF, "sceAtracSetDataAndGetID", SetDataAndGetID);
    R(0x61EB33F5, "sceAtracReleaseAtracID", Release);
    R(0x6A8C3CD5, "sceAtracDecodeData", DecodeData);
    R(0x9AE849A7, "sceAtracGetRemainFrame", RemainFrame);
    R(0xA2BBA8BE, "sceAtracGetSoundSample", SoundSample);
    R(0xA554A158, "sceAtracGetBitrate", Bitrate);
    R(0x868120B5, "sceAtracSetLoopNum", LoopNum);
    R(0xFAA4F89B, "sceAtracGetLoopStatus", LoopStatus);
    R(0xE23E3A35, "sceAtracGetNextDecodePosition", NextPosition);
    R(0x644E5607, "sceAtracResetPlayPosition", ResetPosition);
    R(0x5D268707, "sceAtracGetStreamDataInfo", StreamInfo);
    R(0x2DD3E298, "sceAtracGetBufferInfoForResetting", ResetInfo);
}
