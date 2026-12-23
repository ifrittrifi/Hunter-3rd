/* psprecomp — sceSasCore.
 *
 * The PSP's hardware voice mixer: 32 voices, each playing 4-bit ADPCM (Sony's
 * VAG format) through an ADSR envelope, summed to a stereo buffer. A game sets
 * voices up, keys them on, and then calls __sceSasCore once per audio frame to
 * render `grain` samples.
 *
 * Unlike the GE, this one is worth implementing *properly* rather than
 * summarising, because it is small and self-contained: ADPCM decode is a
 * documented four-line recurrence, and audio either comes out sounding like
 * the game or it does not. There is no half-working state that misleads you.
 */

#include "psprecomp/hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAS_VOICES     32
#define SAS_MAX_GRAIN  2048

/* VAG ADPCM predictor coefficients. Each 16-byte block picks one of five
 * filters; the decoded sample is the shifted nibble plus a weighted sum of the
 * previous two outputs. The weights are /64. */
static const int VAG_F0[5] = { 0, 60, 115,  98, 122 };
static const int VAG_F1[5] = { 0,  0, -52, -55, -60 };

enum { ENV_OFF = 0, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };

typedef struct {
    uint32_t vag_addr;      /* guest address of the sample data */
    uint32_t vag_size;
    int      loop;
    int      pcm;           /* plain 16-bit mono (__sceSasSetVoicePCM), not VAG */
    int      len;           /* samples in decoded[]: 28 for VAG, 1 for PCM */
    uint32_t pos;           /* byte offset of the current 16-byte block */
    int      sample_idx;    /* 0..27 within the block */
    int      hist1, hist2;  /* ADPCM history */
    int16_t  decoded[28];
    int      decoded_valid;
    int32_t  prev;          /* sample before decoded[sample_idx], for interpolation */
    uint32_t loop_pos;      /* block marked as the loop start (flag 6) */
    int      loop_next;     /* the block just decoded ends the loop (flag 3) */

    uint32_t pitch;         /* 0x1000 == 1.0 */
    uint32_t frac;          /* resampling accumulator, 12-bit fraction */

    int32_t  vol_l, vol_r;  /* 0x1000 == unity */
    int      env_state;
    int32_t  env;           /* 0 .. 0x40000000 */
    int32_t  attack_rate, decay_rate, sustain_level, release_rate, sustain_rate;
    uint32_t attack_mode, decay_mode, sustain_mode, release_mode;   /* __sceSasSetADSRmode */

    int      playing;
    int      ended;
    int      paused;
} sas_voice;

static sas_voice g_voice[SAS_VOICES];
static uint32_t  g_grain = 256;
static uint32_t  g_max_voices = SAS_VOICES;
static uint32_t  g_output_mode;
static uint32_t  g_sample_rate = 44100;
static uint64_t  g_frames_rendered;
static uint64_t  g_samples_nonzero;

/* Envelope curve modes (__sceSasSetADSRmode, and what SetSimpleADSR implies). */
enum { ADSR_LINEAR_INC = 0, ADSR_LINEAR_DEC = 1, ADSR_LINEAR_BENT = 2, ADSR_EXP_DEC = 3, ADSR_EXP_INC = 4, ADSR_DIRECT = 5 };

void psp_sas_reset(void) {
    memset(g_voice, 0, sizeof g_voice);
    for (int i = 0; i < SAS_VOICES; i++) {
        g_voice[i].pitch = 0x1000;
        g_voice[i].vol_l = 0x1000;
        g_voice[i].vol_r = 0x1000;
        /* Until a game sets an envelope: on at once, held at full, released in ~6 ms. */
        g_voice[i].attack_rate = 0x40000000;
        g_voice[i].sustain_level = 0x40000000;
        g_voice[i].decay_mode = ADSR_EXP_DEC;
        g_voice[i].release_mode = ADSR_LINEAR_DEC;
        g_voice[i].release_rate = 0x40000000 / 256;
    }
    g_grain = 256;
    g_max_voices = SAS_VOICES;
    g_output_mode = 0;
    g_sample_rate = 44100;
    g_frames_rendered = 0;
    g_samples_nonzero = 0;
}

void psp_sas_init(void) { psp_sas_reset(); }

uint64_t psp_sas_frames(void)   { return g_frames_rendered; }

/* The voices that are not free, for the end-of-run report: a voice the game never sees end
 * (playing, or keyed off but still releasing) is one its sound driver cannot reuse. */
void psp_sas_report(FILE *out) {
    int n = 0;
    for (int i = 0; i < SAS_VOICES; i++) n += g_voice[i].playing;
    fprintf(out, "sas: %d of %d voices playing\n", n, SAS_VOICES);
    static const char *const ST[] = { "off", "attack", "decay", "sustain", "release" };
    for (int i = 0; i < SAS_VOICES; i++) {
        const sas_voice *v = &g_voice[i];
        if (!v->playing) continue;
        fprintf(out, "  voice %2d: %s env 0x%08X rates a %d d %d s 0x%X r %d modes %u/%u/%u/%u%s%s\n", i,
                ST[v->env_state], (unsigned)v->env, (int)v->attack_rate, (int)v->decay_rate,
                (unsigned)v->sustain_level, (int)v->release_rate, (unsigned)v->attack_mode,
                (unsigned)v->decay_mode, (unsigned)v->sustain_mode, (unsigned)v->release_mode,
                v->paused ? " paused" : "", v->vag_addr ? "" : " no-sample");
    }
}
uint64_t psp_sas_nonzero(void)  { return g_samples_nonzero; }

static int clamp16(int v) {
    if (v >  32767) return  32767;
    if (v < -32768) return -32768;
    return v;
}

/* Decode the 16-byte ADPCM block at the voice's current position into its
 * 28-sample buffer. Returns 0 when the voice has run off the end. */
static int decode_block(sas_voice *v) {
    if (v->pcm) {
        /* One sample at a time, read when it is played. A game streams through
         * a looping PCM voice and refills the half it has just heard: reading
         * ahead fetches the other half before it is written (a click at every
         * buffer). */
        if (v->pos >= v->vag_size && v->loop) v->pos = v->loop_pos;
        if (v->pos >= v->vag_size) return 0;
        v->decoded[0] = (int16_t)psp_read16(v->vag_addr + v->pos);
        v->pos += 2;
        v->len = 1;
        v->decoded_valid = 1;
        return 1;
    }
    /* PES6PORT: VAG block flags -- 6 marks the loop start, 3 the last block
     * of the loop, 7 the end of the data. A looping voice returns to the
     * marked block (not to the start), keeping its predictor history. */
    if (v->loop_next) {
        v->loop_next = 0;
        v->pos = v->loop_pos;
    }
    /* The data ends the voice even in loop mode: only the flag-3 block above
     * loops back. Restarting here replayed every one-shot sound for ever. */
    if (v->pos + 16 > v->vag_size) return 0;

    uint32_t at = v->vag_addr + v->pos;
    uint8_t hdr   = psp_read8(at);
    uint8_t flags = psp_read8(at + 1);

    int shift  = hdr & 0x0F;
    int filter = (hdr >> 4) & 0x0F;
    if (filter > 4) filter = 0;          /* out of range: treat as no prediction */

    /* Flag 7 marks the end of the sample. */
    if (flags == 7) return 0;
    if (flags == 6) v->loop_pos = v->pos;
    if (flags == 3 && v->loop) v->loop_next = 1;

    for (int i = 0; i < 28; i++) {
        uint8_t byte = psp_read8(at + 2 + (uint32_t)(i / 2));
        int nib = (i & 1) ? (byte >> 4) : (byte & 0x0F);

        /* Sign-extend the 4-bit sample into the top of a 16-bit word, then
         * shift down. Shifting the nibble directly loses the sign. */
        int s = (int)((int16_t)(nib << 12)) >> shift;
        s += (VAG_F0[filter] * v->hist1 + VAG_F1[filter] * v->hist2) >> 6;
        s = clamp16(s);

        v->decoded[i] = (int16_t)s;
        v->hist2 = v->hist1;
        v->hist1 = s;
    }

    v->pos += 16;
    v->len = 28;
    v->decoded_valid = 1;
    return 1;
}

/* A voice that has played its sample to the end: like the hardware, it is silent (envelope 0)
 * as well as ended. A game's sound driver may count a voice as busy while its envelope height
 * is not 0 (PES6's does, with the end flag); leaving it up made each finished one-shot sound
 * look busy for good, and after a few matches the driver had no voice left (PES6PORT docs/11 §9). */
static void voice_end(sas_voice *v) {
    v->playing = 0;
    v->ended = 1;
    v->env = 0;
    v->env_state = ENV_OFF;
}

/* Advance the envelope by one sample and return its current level, 0..0x40000000. */
#define ENV_MAX 0x40000000

/* One step of a curve: linear moves by `rate`; bent climbs at full rate to 3/4, then a quarter;
 * exponential moves by a share of the distance left (fast first, then slower). */
static int32_t env_curve(int32_t env, int32_t rate, uint32_t mode) {
    int64_t e = env;
    switch (mode) {
    case ADSR_LINEAR_DEC: e -= rate; break;
    case ADSR_LINEAR_BENT: e += e < (ENV_MAX / 4) * 3 ? rate : rate / 4; break;
    case ADSR_EXP_DEC: e -= ((e * (int64_t)(rate > 0 ? rate : 1)) >> 30) + 1; break;
    case ADSR_EXP_INC: e += (((ENV_MAX - e) * (int64_t)(rate > 0 ? rate : 1)) >> 30) + 1; break;
    case ADSR_DIRECT: e = rate; break;
    case ADSR_LINEAR_INC: default: e += rate; break;
    }
    return e < 0 ? 0 : e > ENV_MAX ? ENV_MAX : (int32_t)e;
}

static int32_t step_envelope(sas_voice *v) {
    switch (v->env_state) {
    case ENV_ATTACK:
        v->env = env_curve(v->env, v->attack_rate, v->attack_mode);
        if (v->env >= ENV_MAX) { v->env = ENV_MAX; v->env_state = ENV_DECAY; }
        break;
    case ENV_DECAY:
        if (v->env <= v->sustain_level) { v->env = v->sustain_level; v->env_state = ENV_SUSTAIN; break; }
        v->env = env_curve(v->env, v->decay_rate, v->decay_mode);
        if (v->env <= v->sustain_level) { v->env = v->sustain_level; v->env_state = ENV_SUSTAIN; }
        break;
    case ENV_SUSTAIN:
        if (v->sustain_rate) v->env = env_curve(v->env, v->sustain_rate, v->sustain_mode);
        break;
    case ENV_RELEASE:
        if (v->release_rate) v->env = env_curve(v->env, v->release_rate, v->release_mode);
        if (v->env <= 0) voice_end(v);
        break;
    default:
        break;
    }
    return v->env;
}

/* Render `samples` stereo frames, summing every active voice. */
static void render(int32_t *mix_l, int32_t *mix_r, uint32_t samples) {
    memset(mix_l, 0, samples * sizeof *mix_l);
    memset(mix_r, 0, samples * sizeof *mix_r);

    for (uint32_t vi = 0; vi < g_max_voices; vi++) {
        sas_voice *v = &g_voice[vi];
        if (!v->playing || v->paused || !v->vag_addr) continue;

        for (uint32_t i = 0; i < samples; i++) {
            if (!v->decoded_valid || v->sample_idx >= v->len) {
                v->sample_idx = 0;
                if (!decode_block(v)) { voice_end(v); break; }
            }

            /* PES6PORT: interpolate between source samples. Voices are often
             * recorded well below 44.1 kHz (crowd, speech at 11-22 kHz), and
             * repeating each sample instead turns them into a harsh, crushed
             * staircase. */
            const int32_t cur = v->decoded[v->sample_idx];
            int32_t s = v->prev + (((cur - v->prev) * (int32_t)v->frac) >> 12);
            int32_t env = step_envelope(v);
            /* Envelope is 30-bit; bring it down to a 12-bit multiplier before
             * applying, so the product stays inside 32 bits. */
            s = (s * (env >> 18)) >> 12;

            mix_l[i] += (s * v->vol_l) >> 12;
            mix_r[i] += (s * v->vol_r) >> 12;

            /* Pitch is a 12-bit fixed-point step: 0x1000 plays at the source
             * rate, 0x2000 an octave up. */
            v->frac += v->pitch;
            while (v->frac >= 0x1000) {
                v->frac -= 0x1000;
                v->prev = v->decoded[v->sample_idx];
                v->sample_idx++;
                /* PCM fetches the next sample only once it is needed. */
                if (v->sample_idx >= v->len && (!v->pcm || v->frac >= 0x1000)) {
                    v->sample_idx = 0;
                    if (!decode_block(v)) { voice_end(v); break; }
                }
            }
            if (!v->playing) break;
        }
    }
}

/* ---- the calls ----------------------------------------------------------- */

static sas_voice *voice_arg(void) {
    uint32_t i = psp_arg(1);
    return (i < SAS_VOICES) ? &g_voice[i] : NULL;
}

static void hle_Init(void) {
    /* (sasCore, grain, maxVoices, outputMode, sampleRate) */
    g_grain       = psp_arg(1);
    g_max_voices  = psp_arg(2);
    g_output_mode = psp_arg(3);
    g_sample_rate = psp_arg(4);
    if (!g_grain || g_grain > SAS_MAX_GRAIN) g_grain = 256;
    if (!g_max_voices || g_max_voices > SAS_VOICES) g_max_voices = SAS_VOICES;
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Games change the block length after init. Rendering the old, shorter length
 * leaves the rest of the game's buffer stale, and it is heard over and over. */
static void hle_SetGrain(void) {
    uint32_t n = psp_arg(1);
    if (n && n <= SAS_MAX_GRAIN) g_grain = n;
    fprintf(stderr, "sas: grain %u\n", n);
    psp_ret(SCE_KERNEL_ERROR_OK);
}
static void hle_GetGrain(void) { psp_ret(g_grain); }
static void hle_SetOutputmode(void) {
    g_output_mode = psp_arg(1);
    fprintf(stderr, "sas: output mode %u\n", g_output_mode);
    psp_ret(SCE_KERNEL_ERROR_OK);
}
static void hle_GetOutputmode(void) { psp_ret(g_output_mode); }

static void hle_SetVoice(void);
static void hle_SetVoicePCM(void) {
    /* (sasCore, voice, pcmAddr, samples, loopStartSample or -1) */
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    const uint32_t samples = psp_arg(3);
    const int32_t  loop = (int32_t)psp_arg(4);
    static int n;
    if (n < 40) {
        n++;
        fprintf(stderr, "sas: pcm voice %u at %08X, %u samples, loop %d\n", psp_arg(1), psp_arg(2), samples, loop);
    }
    hle_SetVoice();                      /* same reset of the play position */
    v->pcm = 1;
    v->vag_size = samples < 0x10000 ? samples * 2 : 0;
    v->loop = loop >= 0 && (uint32_t)loop < samples;
    v->loop_pos = v->loop ? (uint32_t)loop * 2 : 0;
}

static void hle_SetVoice(void) {
    /* (sasCore, voice, vagAddr, size, loopmode) */
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    v->vag_addr = psp_arg(2);
    v->vag_size = psp_arg(3);
    v->loop     = (int)psp_arg(4);
    v->pcm      = 0;
    v->pos = 0;
    v->sample_idx = 0;
    v->hist1 = v->hist2 = 0;
    v->prev = 0;
    v->loop_pos = 0;
    v->loop_next = 0;
    v->decoded_valid = 0;
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetPitch(void) {
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    v->pitch = psp_arg(2);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetVolume(void) {
    /* (sasCore, voice, l, r, el, er) -- the last two are the reverb sends. */
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    v->vol_l = (int32_t)psp_arg(2);
    v->vol_r = (int32_t)psp_arg(3);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetADSR(void) {
    /* (sasCore, voice, flags, attack, decay, sustain, release) */
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    uint32_t flags = psp_arg(2);
    if (flags & 1) v->attack_rate  = (int32_t)psp_arg(3);
    if (flags & 2) v->decay_rate   = (int32_t)psp_arg(4);
    if (flags & 4) v->sustain_level= (int32_t)psp_arg(5);
    if (flags & 8) v->release_rate = (int32_t)psp_arg(6);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* (sasCore, voice, flags, attack mode, decay mode, sustain mode, release mode) */
static void hle_SetADSRmode(void) {
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    uint32_t flags = psp_arg(2);
    if (flags & 1) v->attack_mode  = psp_arg(3);
    if (flags & 2) v->decay_mode   = psp_arg(4);
    if (flags & 4) v->sustain_mode = psp_arg(5);
    if (flags & 8) v->release_mode = psp_arg(6);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* __sceSasSetSimpleADSR(sasCore, voice, env1, env2): the PSP's packed envelope, decoded as the
 * SPU does (the formulas PPSSPP uses):
 *   env1: bit 15 attack bent (else linear), bits 8-14 attack rate, bits 4-7 decay rate
 *         (exponential), bits 0-3 sustain level ((n + 1) / 16 of the maximum);
 *   env2: bits 13-15 sustain mode (0 linear up, 2 linear down, 4 bent, 6 exponential down),
 *         bits 6-12 sustain rate, bit 5 release exponential (else linear), bits 0-4 release rate.
 * PES6 sets 0xFF with 0x1FCF, 0x1FCA or 0x1FC0 (docs/11 §11): an instant attack, the full level held,
 * and a linear release of ~3 s, ~90 ms or none. A fixed approximation here used to hold voices
 * at 3/4 and cut them in ~6 ms: abrupt ends and uneven levels in the crowd. */
static int32_t simple_rate(int n) {
    n &= 0x7F;
    if (n == 0x7F) return 0;
    const int32_t r = (int32_t)(((uint32_t)(7 - (n & 3)) << 26) >> (n >> 2));
    return r ? r : 1;
}

static void hle_SetSimpleADSR(void) {
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    const uint32_t e1 = psp_arg(2) & 0xFFFF, e2 = psp_arg(3) & 0xFFFF;
    v->attack_mode = (e1 & 0x8000) ? ADSR_LINEAR_BENT : ADSR_LINEAR_INC;
    v->attack_rate = simple_rate((int)(e1 >> 8));
    const int dn = (int)((e1 >> 4) & 0xF);
    v->decay_mode = ADSR_EXP_DEC;
    v->decay_rate = dn ? (int32_t)(0x80000000u >> (dn + 2)) : 0x7FFFFFFF;
    v->sustain_level = (int32_t)(((e1 & 0xF) + 1) << 26);
    static const uint32_t SMODE[8] = { ADSR_LINEAR_INC, ADSR_LINEAR_INC, ADSR_LINEAR_DEC, ADSR_LINEAR_DEC,
                                       ADSR_LINEAR_BENT, ADSR_LINEAR_BENT, ADSR_EXP_DEC, ADSR_EXP_DEC };
    v->sustain_mode = SMODE[(e2 >> 13) & 7];
    v->sustain_rate = simple_rate((int)(e2 >> 6));
    const int exp_release = (e2 & 0x20) != 0, rn = (int)(e2 & 0x1F);
    v->release_mode = exp_release ? ADSR_EXP_DEC : ADSR_LINEAR_DEC;
    if (rn == 31) v->release_rate = 0;
    else if (!exp_release) v->release_rate = rn == 30 ? 0x40000000 : rn == 29 ? 1 : (int32_t)(0x10000000u >> rn);
    else v->release_rate = rn ? (int32_t)(0x80000000u >> (rn + 2)) : 0x7FFFFFFF;
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetKeyOn(void) {
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    static int log = -1;      /* PSP_SAS_LOG=1: each sample started, to tell which sound is which */
    if (log < 0) { const char *e = getenv("PSP_SAS_LOG"); log = e && *e == '1'; }
    if (log)
        fprintf(stderr, "[sas] %.3f s voice %d keyon: sample 0x%08X, %u bytes, pitch 0x%X, loop %d, vol %d/%d\n",
                (double)psp_time_usec() / 1e6, (int)(v - g_voice), v->vag_addr, v->vag_size, v->pitch, v->loop,
                (int)v->vol_l, (int)v->vol_r);
    static int keys;
    if (keys < 60) {
        keys++;
        fprintf(stderr, "sas: keyon voice %d %s %08X %u bytes loop %d\n", (int)(v - g_voice),
                v->pcm ? "pcm" : "vag", v->vag_addr, v->vag_size, v->loop);
    }
    v->playing = 1;
    v->ended = 0;
    v->paused = 0;
    v->pos = 0;
    v->sample_idx = 0;
    v->frac = 0;
    v->hist1 = v->hist2 = 0;
    v->prev = 0;
    if (!v->pcm) v->loop_pos = 0;
    v->loop_next = 0;
    v->decoded_valid = 0;
    v->env = 0;
    v->env_state = ENV_ATTACK;
    if (!v->attack_rate) v->attack_rate = 0x40000000 / 64;
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetKeyOff(void) {
    sas_voice *v = voice_arg();
    if (!v) { psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    v->env_state = ENV_RELEASE;                 /* release rate 0 holds the voice (SPU semantics) */
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_SetPause(void) {
    /* (sasCore, voiceBitmask, pause) */
    uint32_t mask = psp_arg(1);
    int pause = (int)psp_arg(2);
    for (int i = 0; i < SAS_VOICES; i++)
        if (mask & (1u << i)) g_voice[i].paused = pause;
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_GetPauseFlag(void) {
    uint32_t f = 0;
    for (int i = 0; i < SAS_VOICES; i++) if (g_voice[i].paused) f |= 1u << i;
    psp_ret(f);
}

static void hle_GetEndFlag(void) {
    /* A game polls this to know when a sound has finished, and often will not
     * start the next one until a voice reports ended. Reporting "never ended"
     * is a common way to make audio appear to work and then stop. */
    uint32_t f = 0;
    for (int i = 0; i < SAS_VOICES; i++) if (!g_voice[i].playing) f |= 1u << i;
    psp_ret(f);
}

static void hle_GetEnvelopeHeight(void) {
    sas_voice *v = voice_arg();
    psp_ret(v && v->playing ? (uint32_t)v->env : 0);
}

static void mix_to_guest(uint32_t out_addr, int add) {
    static int32_t l[SAS_MAX_GRAIN], r[SAS_MAX_GRAIN];
    uint32_t n = g_grain;
    render(l, r, n);

    for (uint32_t i = 0; i < n; i++) {
        int32_t sl = clamp16(l[i]), sr = clamp16(r[i]);
        if (add) {
            sl = clamp16(sl + (int16_t)psp_read16(out_addr + i * 4));
            sr = clamp16(sr + (int16_t)psp_read16(out_addr + i * 4 + 2));
        }
        psp_write16(out_addr + i * 4,     (uint16_t)(int16_t)sl);
        psp_write16(out_addr + i * 4 + 2, (uint16_t)(int16_t)sr);
        if (sl || sr) g_samples_nonzero++;
    }
    g_frames_rendered++;
}

static void hle_Core(void) {
    /* (sasCore, sampleBuffer) */
    uint32_t out = psp_arg(1);
    if (out) mix_to_guest(out, 0);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

static void hle_CoreWithMix(void) {
    uint32_t out = psp_arg(1);
    if (out) mix_to_guest(out, 1);
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Reverb and noise: accepted and recorded so a game's setup sequence completes.
 * The dry mix is what carries the music and effects; reverb is a refinement. */
static void hle_accept(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

void psp_sas_register(void) {
    psp_hle_register(0x42778A9F, "sceSasCore", "__sceSasInit",              hle_Init);
    psp_hle_register(0xD1E0A01E, "sceSasCore", "__sceSasSetGrain",          hle_SetGrain);
    psp_hle_register(0xBD11B7C2, "sceSasCore", "__sceSasGetGrain",          hle_GetGrain);
    psp_hle_register(0xE855BF76, "sceSasCore", "__sceSasSetOutputmode",     hle_SetOutputmode);
    psp_hle_register(0xE175EF66, "sceSasCore", "__sceSasGetOutputmode",     hle_GetOutputmode);
    psp_hle_register(0xE1CD9561, "sceSasCore", "__sceSasSetVoicePCM",       hle_SetVoicePCM);
    psp_hle_register(0x99944089, "sceSasCore", "__sceSasSetVoice",          hle_SetVoice);
    psp_hle_register(0xAD84D37F, "sceSasCore", "__sceSasSetPitch",          hle_SetPitch);
    psp_hle_register(0x440CA7D8, "sceSasCore", "__sceSasSetVolume",         hle_SetVolume);
    psp_hle_register(0x019B25EB, "sceSasCore", "__sceSasSetADSR",           hle_SetADSR);
    psp_hle_register(0x9EC3676A, "sceSasCore", "__sceSasSetADSRmode",       hle_SetADSRmode);
    psp_hle_register(0xCBCD4F79, "sceSasCore", "__sceSasSetSimpleADSR",     hle_SetSimpleADSR);
    psp_hle_register(0x5F9529F6, "sceSasCore", "__sceSasSetSL",             hle_accept);
    psp_hle_register(0x76F01ACA, "sceSasCore", "__sceSasSetKeyOn",          hle_SetKeyOn);
    psp_hle_register(0xA0CF2FA4, "sceSasCore", "__sceSasSetKeyOff",         hle_SetKeyOff);
    psp_hle_register(0xA3589D81, "sceSasCore", "__sceSasCore",              hle_Core);
    psp_hle_register(0x50A14DFC, "sceSasCore", "__sceSasCoreWithMix",       hle_CoreWithMix);
    psp_hle_register(0x68A46B95, "sceSasCore", "__sceSasGetEndFlag",        hle_GetEndFlag);
    psp_hle_register(0x787D04D5, "sceSasCore", "__sceSasSetPause",          hle_SetPause);
    psp_hle_register(0x2C8E6AB3, "sceSasCore", "__sceSasGetPauseFlag",      hle_GetPauseFlag);
    psp_hle_register(0x74AE582A, "sceSasCore", "__sceSasGetEnvelopeHeight", hle_GetEnvelopeHeight);
    psp_hle_register(0xB7660A23, "sceSasCore", "__sceSasSetNoise",          hle_accept);
    psp_hle_register(0x33D4AB37, "sceSasCore", "__sceSasRevType",           hle_accept);
    psp_hle_register(0x267A6DD2, "sceSasCore", "__sceSasRevParam",          hle_accept);
    psp_hle_register(0xD5A229C9, "sceSasCore", "__sceSasRevEVOL",           hle_accept);
    psp_hle_register(0xF983B186, "sceSasCore", "__sceSasRevVON",            hle_accept);
}

/* PES6PORT: the mixer's state, for the rollback study's snapshot (docs/27 §5): copies it to or
 * from buf when it is not NULL and returns its size. */
size_t psp_sas_state(void *buf, int set) {
    const size_t n = sizeof g_voice + sizeof g_frames_rendered + sizeof g_samples_nonzero;
    if (!buf) return n;
    uint8_t *p = (uint8_t *)buf;
    if (set) {
        memcpy(g_voice, p, sizeof g_voice); p += sizeof g_voice;
        memcpy(&g_frames_rendered, p, 8); p += 8;
        memcpy(&g_samples_nonzero, p, 8);
    } else {
        memcpy(p, g_voice, sizeof g_voice); p += sizeof g_voice;
        memcpy(p, &g_frames_rendered, 8); p += 8;
        memcpy(p, &g_samples_nonzero, 8);
    }
    return n;
}
