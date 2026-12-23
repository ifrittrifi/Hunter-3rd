/* ATRAC3 / ATRAC3+ frame decoder backend. Switch: libavcodec (at3_codec_av.c).
 * PC test harness: ffmpeg command line (port/host/at3_codec_pc.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>

void *at3c_open(const uint8_t *riff, size_t riff_len, int plus, int block, int channels,
                const uint8_t *extra, int extra_len);
/* Decode frame k (block bytes at `frame`) to interleaved stereo; returns samples. */
int   at3c_frame(void *h, int k, const uint8_t *frame, int16_t *pcm);
void  at3c_close(void *h);
