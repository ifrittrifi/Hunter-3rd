/* libavcodec backend (devkitPro switch-ffmpeg). */
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include "at3_codec.h"

typedef struct { AVCodecContext *c; AVPacket *pkt; AVFrame *frame; int block, last; uint8_t *tmp; } dec;

void at3c_close(void *h) {
    dec *d = h;
    if (!d) return;
    avcodec_free_context(&d->c);
    av_packet_free(&d->pkt);
    av_frame_free(&d->frame);
    free(d->tmp);
    free(d);
}

void *at3c_open(const uint8_t *riff, size_t riff_len, int plus, int block, int channels,
                const uint8_t *extra, int extra_len) {
    (void)riff; (void)riff_len;
    const AVCodec *codec = avcodec_find_decoder(plus ? AV_CODEC_ID_ATRAC3P : AV_CODEC_ID_ATRAC3);
    dec *d = codec ? calloc(1, sizeof *d) : NULL;
    if (!d) return NULL;
    d->block = block;
    d->last = -2;
    d->c = avcodec_alloc_context3(codec);
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    d->tmp = calloc(1, (size_t)block + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!d->c || !d->pkt || !d->frame || !d->tmp) { at3c_close(d); return NULL; }
    d->c->sample_rate = 44100;
    d->c->block_align = block;
#if LIBAVCODEC_VERSION_MAJOR >= 60
    av_channel_layout_default(&d->c->ch_layout, channels);
#else
    d->c->channels = channels;
    d->c->channel_layout = channels == 2 ? AV_CH_LAYOUT_STEREO : AV_CH_LAYOUT_MONO;
#endif
    if (!plus && extra_len > 0) {                 /* ATRAC3 needs the fmt extradata */
        d->c->extradata = av_mallocz((size_t)extra_len + AV_INPUT_BUFFER_PADDING_SIZE);
        if (d->c->extradata) { memcpy(d->c->extradata, extra, (size_t)extra_len); d->c->extradata_size = extra_len; }
    }
    if (avcodec_open2(d->c, codec, NULL) < 0) { at3c_close(d); return NULL; }
    return d;
}

static int16_t s16(float v) {
    const int a = (int)(v * 32767.0f);
    return (int16_t)(a < -32768 ? -32768 : a > 32767 ? 32767 : a);
}

static int decode(dec *d, const uint8_t *frame, int16_t *pcm) {
    memcpy(d->tmp, frame, (size_t)d->block);
    d->pkt->data = d->tmp;
    d->pkt->size = d->block;
    if (avcodec_send_packet(d->c, d->pkt) < 0 || avcodec_receive_frame(d->c, d->frame) < 0) return 0;
    const float *l = (const float *)d->frame->data[0];
    const float *r = d->frame->data[1] ? (const float *)d->frame->data[1] : l;
    const int n = d->frame->nb_samples < 2048 ? d->frame->nb_samples : 2048;
    for (int i = 0; i < n; i++) { pcm[i * 2] = s16(l[i]); pcm[i * 2 + 1] = s16(r[i]); }
    return n;
}

int at3c_frame(void *h, int k, const uint8_t *frame, int16_t *pcm) {
    dec *d = h;
    if (k != d->last + 1) {                       /* seek or loop: prime with the frame before */
        avcodec_flush_buffers(d->c);
        if (k > 0) decode(d, frame - d->block, pcm);
    }
    d->last = k;
    return decode(d, frame, pcm);
}
