/*
 * adx2wav: decode a CRI ADX stream to a 16-bit WAV.
 *
 *   adx2wav [options] in.adx out.wav
 *     --loops N    play the looped section N times in total (default 2)
 *     --fade S     fade out over S seconds after the last loop (default 8)
 *     --no-loop    ignore the loop and decode the file once
 *     --info       print the header and exit
 */
#include "rh_audio/adx.h"
#include "wav.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t file_read(void *user, uint32_t offset, void *buf, size_t size)
{
    FILE *f = (FILE *)user;
    if (fseek(f, (long)offset, SEEK_SET) != 0)
        return 0;
    return fread(buf, 1, size, f);
}

static void usage(void)
{
    fprintf(stderr, "usage: adx2wav [--loops N] [--fade S] [--no-loop] [--info] in.adx [out.wav]\n");
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL;
    int loops = 2, no_loop = 0, info = 0, i;
    double fade = 8.0;
    FILE *f;
    rh_adx adx;
    rh_adx_result r;
    wav_writer w;
    int16_t buf[1024 * RH_ADX_MAX_CHANNELS];
    uint64_t fade_len = 0, fade_pos = 0;
    int fading = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--loops") && i + 1 < argc)
            loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fade") && i + 1 < argc)
            fade = atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-loop"))
            no_loop = 1;
        else if (!strcmp(argv[i], "--info"))
            info = 1;
        else if (argv[i][0] == '-') {
            usage();
            return 2;
        } else if (!in)
            in = argv[i];
        else if (!out)
            out = argv[i];
    }
    if (!in || (!out && !info)) {
        usage();
        return 2;
    }

    f = fopen(in, "rb");
    if (!f) {
        fprintf(stderr, "adx2wav: cannot open %s\n", in);
        return 1;
    }
    r = rh_adx_open(&adx, file_read, f);
    if (r != RH_ADX_OK) {
        fprintf(stderr, "adx2wav: %s: not a supported ADX file (%d)\n", in, (int)r);
        fclose(f);
        return 1;
    }

    printf("%s: %u ch, %u Hz, %u samples (%.2f s), v%u, cutoff %u Hz", in, adx.channels,
           adx.sample_rate, adx.total_samples, (double)adx.total_samples / adx.sample_rate,
           adx.version, adx.highpass);
    if (adx.has_loop)
        printf(", loop %u-%u (%.2f-%.2f s)", adx.loop_start, adx.loop_end,
               (double)adx.loop_start / adx.sample_rate, (double)adx.loop_end / adx.sample_rate);
    printf("\n");
    if (info) {
        fclose(f);
        return 0;
    }

    if (no_loop || loops < 1)
        adx.loop_enabled = 0;
    if (wav_open(&w, out, adx.sample_rate, adx.channels) != 0) {
        fprintf(stderr, "adx2wav: cannot write %s\n", out);
        fclose(f);
        return 1;
    }
    if (adx.loop_enabled)
        fade_len = (uint64_t)(fade * adx.sample_rate);

    for (;;) {
        size_t n = rh_adx_decode(&adx, buf, 1024);
        size_t k;
        uint32_t c;
        if (n == 0)
            break;
        if (adx.loop_enabled) {
            /* `loops` passes through the looped section, then either stop at
             * the loop end or keep looping while fading out. */
            if (fade_len == 0 && adx.loop_count + 1 >= (uint32_t)loops)
                adx.loop_enabled = 0;
            else if (fade_len != 0 && adx.loop_count >= (uint32_t)loops)
                fading = 1;
        }
        if (fading && fade_len) {
            for (k = 0; k < n; k++, fade_pos++) {
                double g = fade_pos >= fade_len ? 0.0 : 1.0 - (double)fade_pos / (double)fade_len;
                for (c = 0; c < adx.channels; c++)
                    buf[k * adx.channels + c] = (int16_t)(buf[k * adx.channels + c] * g);
            }
        }
        wav_write(&w, buf, (uint32_t)n);
        if (fading && fade_len && fade_pos >= fade_len)
            break;
    }
    wav_close(&w);
    fclose(f);
    printf("wrote %s (%.2f s)\n", out, (double)w.frames / adx.sample_rate);
    return 0;
}
