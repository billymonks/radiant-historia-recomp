/* CRI ADX decoder (4-bit ADPCM, header versions 3 and 4). Reads through a callback, so a track
 * can be streamed. Output is interleaved signed 16-bit PCM. */
#ifndef RH_AUDIO_ADX_H
#define RH_AUDIO_ADX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RH_ADX_MAX_CHANNELS 2
#define RH_ADX_MAX_FRAME 32 /* bytes per frame per channel we accept */

/* Read `size` bytes at absolute file `offset` into `buf`. Return bytes read. */
typedef size_t (*rh_adx_read_fn)(void *user, uint32_t offset, void *buf, size_t size);

typedef enum rh_adx_result {
    RH_ADX_OK = 0,
    RH_ADX_ERR_IO = -1,
    RH_ADX_ERR_FORMAT = -2,
    RH_ADX_ERR_UNSUPPORTED = -3
} rh_adx_result;

typedef struct rh_adx {
    rh_adx_read_fn read;
    void *user;

    /* Header fields. */
    uint32_t data_offset;   /* first frame */
    uint32_t channels;
    uint32_t frame_size;    /* bytes per channel per frame (18 for 4-bit) */
    uint32_t samples_per_frame;
    uint32_t sample_rate;
    uint32_t total_samples;
    uint32_t highpass;
    uint32_t version;
    int has_loop;
    uint32_t loop_start;    /* sample index */
    uint32_t loop_end;      /* sample index (exclusive) */

    int16_t coef1, coef2;   /* prediction, 4.12 fixed point */

    /* Playback state. */
    int loop_enabled;       /* honour the loop when has_loop is set */
    uint32_t pos;           /* next sample to output */
    uint32_t loop_count;    /* times the loop point has been taken */
    int32_t hist1[RH_ADX_MAX_CHANNELS];
    int32_t hist2[RH_ADX_MAX_CHANNELS];
    uint32_t cur_frame;     /* frame held in `pcm`, or UINT32_MAX */
    int16_t pcm[RH_ADX_MAX_CHANNELS * 64];
} rh_adx;

/* Parse the header. Looping is enabled by default when the file has a loop. */
rh_adx_result rh_adx_open(rh_adx *adx, rh_adx_read_fn read, void *user);

/* Decode up to `frames` sample frames into `out` (channels * frames values).
 * Returns the number of sample frames written; 0 means the stream ended. */
size_t rh_adx_decode(rh_adx *adx, int16_t *out, size_t frames);

/* Restart from the first sample. */
void rh_adx_rewind(rh_adx *adx);

/* Convenience reader for a file already in memory. */
typedef struct rh_adx_mem {
    const uint8_t *data;
    size_t size;
} rh_adx_mem;
size_t rh_adx_mem_read(void *user, uint32_t offset, void *buf, size_t size);

#ifdef __cplusplus
}
#endif

#endif
