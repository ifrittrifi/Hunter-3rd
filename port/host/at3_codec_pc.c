/* Test harness backend: decode the whole file with the ffmpeg program. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../hle/at3_codec.h"

typedef struct { int16_t *pcm; long frames; int spf; } dec;

void *at3c_open(const uint8_t *riff, size_t riff_len, int plus, int block, int channels,
                const uint8_t *extra, int extra_len) {
    (void)block; (void)channels; (void)extra; (void)extra_len;
    char path[] = "/tmp/at3XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return NULL;
    FILE *w = fdopen(fd, "wb");
    fwrite(riff, 1, riff_len, w);
    fclose(w);
    char cmd[256];
    snprintf(cmd, sizeof cmd, "ffmpeg -v error -i %s -f s16le -ac 2 - ", path);
    FILE *r = popen(cmd, "r");
    dec *d = calloc(1, sizeof *d);
    d->spf = plus ? 2048 : 1024;
    size_t len = 0, cap = 0, n;
    char *buf = NULL, chunk[65536];
    while (r && (n = fread(chunk, 1, sizeof chunk, r)) > 0) {
        if (len + n > cap) buf = realloc(buf, cap = (len + n) * 2);
        memcpy(buf + len, chunk, n);
        len += n;
    }
    if (r) pclose(r);
    unlink(path);
    d->pcm = (int16_t *)buf;
    d->frames = (long)(len / 4);
    fprintf(stderr, "atrac: ffmpeg decoded %ld samples\n", d->frames);
    if (!d->frames) { free(buf); free(d); return NULL; }
    return d;
}

int at3c_frame(void *h, int k, const uint8_t *frame, int16_t *pcm) {
    dec *d = h;
    (void)frame;
    long at = (long)k * d->spf, n = d->frames - at;
    if (n > d->spf) n = d->spf;
    if (n <= 0) return 0;
    memcpy(pcm, d->pcm + at * 2, (size_t)n * 4);
    return (int)n;
}

void at3c_close(void *h) {
    dec *d = h;
    if (d) { free(d->pcm); free(d); }
}
