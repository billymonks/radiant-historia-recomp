#include "wav.h"
#include "rh_audio/bytes.h"

#include <stdlib.h>
#include <string.h>

static void header(uint8_t *h, uint32_t rate, uint32_t channels, uint32_t data_bytes)
{
    memcpy(h, "RIFF", 4);
    rh_wr32le(h + 4, 36 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    rh_wr32le(h + 16, 16);
    rh_wr16le(h + 20, 1);
    rh_wr16le(h + 22, (uint16_t)channels);
    rh_wr32le(h + 24, rate);
    rh_wr32le(h + 28, rate * channels * 2);
    rh_wr16le(h + 32, (uint16_t)(channels * 2));
    rh_wr16le(h + 34, 16);
    memcpy(h + 36, "data", 4);
    rh_wr32le(h + 40, data_bytes);
}

int wav_open(wav_writer *w, const char *path, uint32_t rate, uint32_t channels)
{
    uint8_t h[44];
    w->f = fopen(path, "wb");
    w->rate = rate;
    w->channels = channels;
    w->frames = 0;
    if (!w->f)
        return -1;
    header(h, rate, channels, 0);
    return fwrite(h, 1, 44, w->f) == 44 ? 0 : -1;
}

int wav_write(wav_writer *w, const int16_t *samples, uint32_t frames)
{
    uint8_t buf[4096];
    uint32_t total = frames * w->channels, i = 0;
    while (i < total) {
        uint32_t n = 0;
        while (i < total && n + 2 <= sizeof(buf)) {
            rh_wr16le(buf + n, (uint16_t)samples[i++]);
            n += 2;
        }
        if (fwrite(buf, 1, n, w->f) != n)
            return -1;
    }
    w->frames += frames;
    return 0;
}

int wav_close(wav_writer *w)
{
    uint8_t h[44];
    int ok;
    if (!w->f)
        return -1;
    header(h, w->rate, w->channels, w->frames * w->channels * 2);
    fseek(w->f, 0, SEEK_SET);
    ok = fwrite(h, 1, 44, w->f) == 44;
    ok = (fclose(w->f) == 0) && ok;
    w->f = NULL;
    return ok ? 0 : -1;
}

uint8_t *load_file(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    long len;
    uint8_t *buf;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (uint8_t *)malloc(len ? (size_t)len : 1);
    if (buf && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *size = (uint32_t)len;
    return buf;
}
