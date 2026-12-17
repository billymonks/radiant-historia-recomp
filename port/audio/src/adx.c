/*
 * CRI ADX decoder. See docs/audio.md for the format notes.
 */
#include "rh_audio/adx.h"
#include "rh_audio/bytes.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define NO_FRAME 0xFFFFFFFFu

size_t rh_adx_mem_read(void *user, uint32_t offset, void *buf, size_t size)
{
    const rh_adx_mem *m = (const rh_adx_mem *)user;
    if (offset >= m->size)
        return 0;
    if (size > m->size - offset)
        size = m->size - offset;
    memcpy(buf, m->data + offset, size);
    return size;
}

static void compute_coefs(rh_adx *adx)
{
    /* Second-order prediction derived from the header's high-pass cutoff. */
    double z = cos(2.0 * M_PI * (double)adx->highpass / (double)adx->sample_rate);
    double a = sqrt(2.0) - z;
    double b = sqrt(2.0) - 1.0;
    double c = (a - sqrt((a + b) * (a - b))) / b;
    adx->coef1 = (int16_t)floor(c * 8192.0 + 0.5);
    adx->coef2 = (int16_t)floor(c * c * -4096.0 + 0.5);
}

rh_adx_result rh_adx_open(rh_adx *adx, rh_adx_read_fn read, void *user)
{
    uint8_t h[0x40];
    size_t got;
    uint32_t copyright_off, header_end, loop_base;
    uint32_t encoding;

    memset(adx, 0, sizeof(*adx));
    adx->read = read;
    adx->user = user;

    memset(h, 0, sizeof(h));
    got = read(user, 0, h, sizeof(h));
    if (got < 0x14)
        return RH_ADX_ERR_IO;
    if (rh_rd16be(h) != 0x8000)
        return RH_ADX_ERR_FORMAT;

    copyright_off = rh_rd16be(h + 2);
    adx->data_offset = copyright_off + 4;
    header_end = adx->data_offset - 6; /* "(c)CRI" sits just before the data */
    encoding = h[4];
    adx->frame_size = h[5];
    adx->channels = h[7];
    adx->sample_rate = rh_rd32be(h + 8);
    adx->total_samples = rh_rd32be(h + 12);
    adx->highpass = rh_rd16be(h + 16);
    adx->version = h[18];

    if (h[6] != 4 || encoding != 3)
        return RH_ADX_ERR_UNSUPPORTED;
    if (h[19] != 0)
        return RH_ADX_ERR_UNSUPPORTED; /* encrypted */
    if (adx->channels == 0 || adx->channels > RH_ADX_MAX_CHANNELS)
        return RH_ADX_ERR_UNSUPPORTED;
    if (adx->frame_size < 3 || adx->frame_size > RH_ADX_MAX_FRAME || adx->sample_rate == 0)
        return RH_ADX_ERR_FORMAT;
    adx->samples_per_frame = (adx->frame_size - 2) * 2;

    /* Loop block: version 3 keeps it at 0x18, version 4 adds a 12-byte
     * history area in front of it. */
    loop_base = 0;
    if (adx->version == 3)
        loop_base = 0x18;
    else if (adx->version == 4)
        loop_base = 0x24;
    if (loop_base != 0 && header_end >= loop_base + 0x14 && got >= loop_base + 0x14) {
        uint32_t flag = rh_rd32be(h + loop_base);
        uint32_t start = rh_rd32be(h + loop_base + 4);
        uint32_t end = rh_rd32be(h + loop_base + 12);
        if (flag != 0 && start < end && end <= adx->total_samples) {
            adx->has_loop = 1;
            adx->loop_start = start;
            adx->loop_end = end;
        }
    }

    compute_coefs(adx);
    adx->loop_enabled = adx->has_loop;
    rh_adx_rewind(adx);
    return RH_ADX_OK;
}

void rh_adx_rewind(rh_adx *adx)
{
    uint32_t c;
    adx->pos = 0;
    adx->loop_count = 0;
    adx->cur_frame = NO_FRAME;
    for (c = 0; c < RH_ADX_MAX_CHANNELS; c++) {
        adx->hist1[c] = 0;
        adx->hist2[c] = 0;
    }
}

/* Decode frame `index` for all channels into adx->pcm, continuing from the
 * current prediction history. Returns 0 on success. */
static int decode_frame(rh_adx *adx, uint32_t index)
{
    uint8_t buf[RH_ADX_MAX_CHANNELS * RH_ADX_MAX_FRAME];
    uint32_t fs = adx->frame_size;
    uint32_t spf = adx->samples_per_frame;
    uint32_t bytes = fs * adx->channels;
    uint32_t off = adx->data_offset + index * bytes;
    uint32_t c, i;

    if (adx->read(adx->user, off, buf, bytes) != bytes)
        return -1;

    for (c = 0; c < adx->channels; c++) {
        const uint8_t *f = buf + c * fs;
        uint16_t raw = rh_rd16be(f);
        int32_t scale, h1 = adx->hist1[c], h2 = adx->hist2[c];
        if (raw & 0x8000)
            return -1; /* end-of-stream marker */
        scale = (int32_t)(raw & 0x1FFF);
        for (i = 0; i < spf; i++) {
            int32_t nib = f[2 + (i >> 1)];
            int32_t s;
            nib = (i & 1) ? (nib & 0xF) : (nib >> 4);
            if (nib & 8)
                nib -= 16;
            s = nib * scale + ((adx->coef1 * h1 + adx->coef2 * h2) >> 12);
            if (s > 32767)
                s = 32767;
            else if (s < -32768)
                s = -32768;
            h2 = h1;
            h1 = s;
            adx->pcm[i * adx->channels + c] = (int16_t)s;
        }
        adx->hist1[c] = h1;
        adx->hist2[c] = h2;
    }
    adx->cur_frame = index;
    return 0;
}

size_t rh_adx_decode(rh_adx *adx, int16_t *out, size_t frames)
{
    size_t done = 0;
    uint32_t ch = adx->channels;
    uint32_t spf = adx->samples_per_frame;

    while (done < frames) {
        uint32_t end = (adx->loop_enabled && adx->has_loop) ? adx->loop_end : adx->total_samples;
        uint32_t frame, in_frame, n;

        if (adx->pos >= end) {
            if (!(adx->loop_enabled && adx->has_loop))
                break;
            /* Jump back, keeping the prediction history as the hardware
             * player does; CRI aligns loop starts so this is seamless. */
            adx->pos = adx->loop_start;
            adx->loop_count++;
            adx->cur_frame = NO_FRAME;
            frame = adx->pos / spf;
            if (adx->pos % spf != 0) {
                if (decode_frame(adx, frame) != 0)
                    break;
            }
            continue;
        }

        frame = adx->pos / spf;
        if (adx->cur_frame != frame) {
            /* Frames are decoded strictly in order except right after a loop
             * jump, so a mismatch always means "the next frame". */
            if (decode_frame(adx, frame) != 0)
                break;
        }
        in_frame = adx->pos - frame * spf;
        n = spf - in_frame;
        if (n > end - adx->pos)
            n = end - adx->pos;
        if (n > frames - done)
            n = (uint32_t)(frames - done);
        memcpy(out + done * ch, adx->pcm + in_frame * ch, n * ch * sizeof(int16_t));
        done += n;
        adx->pos += n;
    }
    return done;
}
