/* Minimal 16-bit PCM WAV writer and whole-file loader for the audio CLIs. */
#ifndef RH_AUDIO_TOOLS_WAV_H
#define RH_AUDIO_TOOLS_WAV_H

#include <stdint.h>
#include <stdio.h>

typedef struct wav_writer {
    FILE *f;
    uint32_t rate;
    uint32_t channels;
    uint32_t frames;
} wav_writer;

int wav_open(wav_writer *w, const char *path, uint32_t rate, uint32_t channels);
int wav_write(wav_writer *w, const int16_t *samples, uint32_t frames);
int wav_close(wav_writer *w);

/* Read a whole file into a malloc'd buffer. Returns NULL on failure. */
uint8_t *load_file(const char *path, uint32_t *size);

#endif
