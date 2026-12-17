/* DS sound engine: an SSEQ sequencer and a software model of the 16 hardware channels.
 *
 * Not thread safe. Call everything from one thread, or under your own lock. */
#ifndef RH_AUDIO_SND_H
#define RH_AUDIO_SND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RH_SND_CHANNELS 16
#define RH_SND_PLAYERS 16
#define RH_SND_TRACKS 32
#define RH_SND_TRACKS_PER_PLAYER 16
#define RH_SND_CALL_DEPTH 3

/* DS ARM7 bus clock and the sound driver's update period (2728 OS ticks of
 * 64 cycles each, about 5.2 ms). */
#define RH_SND_ARM7_CLOCK 33513982u
#define RH_SND_FRAME_CYCLES (2728u * 64u)

typedef struct rh_snd_blob {
    const uint8_t *data;
    uint32_t size;
} rh_snd_blob;

/* An SBNK file plus the (up to four) SWAR files it references. */
typedef struct rh_snd_bank {
    rh_snd_blob sbnk;
    rh_snd_blob swar[4];
} rh_snd_bank;

typedef struct rh_snd_lfo {
    uint8_t target; /* 0 pitch, 1 volume, 2 pan */
    uint8_t speed;
    uint8_t depth;
    uint8_t range;
    uint16_t delay;
} rh_snd_lfo;

typedef struct rh_snd_hw {
    uint8_t active;
    uint8_t format;   /* 0 PCM8, 1 PCM16, 2 ADPCM, 3 PSG, 4 noise */
    uint8_t repeat;   /* 1 loop, 2 one-shot */
    uint8_t vol;      /* 0..127 */
    uint8_t shift;    /* volume divider as a shift: 0, 1, 2 or 4 */
    uint8_t pan;      /* 0..127 */
    uint8_t duty;
    uint16_t timer;   /* period in 16.76 MHz ticks per sample */
    const uint8_t *data;
    uint32_t loop_start; /* in samples */
    uint32_t end;        /* in samples */
    uint32_t pos;        /* index of `cur` */
    uint32_t frac;       /* 16.16 phase between prev and cur */
    uint32_t step;       /* 16.16 source samples per output sample */
    int32_t prev, cur;
    int32_t adpcm_pred, adpcm_index;
    int32_t loop_pred, loop_index;
    uint8_t loop_saved;
    uint16_t lfsr;
} rh_snd_hw;

typedef struct rh_snd_channel {
    uint8_t id;
    uint8_t type; /* 0 PCM, 1 PSG, 2 noise */
    uint8_t active, start, auto_sweep, sync;
    uint8_t env_status, env_attack, env_sustain;
    uint16_t env_decay, env_release;
    int32_t env_atten;
    uint8_t priority, midi_key, root_key, velocity;
    int8_t init_pan, user_pan;
    uint8_t pan_range;
    int16_t user_decay, user_decay2, user_pitch;
    int16_t sweep_pitch;
    int32_t sweep_length, sweep_counter;
    int32_t length;
    rh_snd_lfo lfo;
    uint16_t lfo_counter, lfo_delay_counter;

    /* Wave parameters latched at note-on. */
    uint8_t wave_format, wave_loop;
    uint16_t wave_timer;
    uint32_t wave_loop_start; /* words, includes ADPCM header */
    uint32_t wave_loop_len;   /* words */
    const uint8_t *wave_data;
    uint32_t wave_avail;      /* bytes available at wave_data */
    uint8_t duty;

    /* Register values computed for the next update. */
    uint16_t volume; /* low byte volume, high byte divider */
    uint16_t timer;
    uint8_t pan;

    int8_t owner; /* track index, -1 when free */
    int8_t next;  /* next channel in the owner's list */

    rh_snd_hw hw;
} rh_snd_channel;

typedef struct rh_snd_track {
    uint8_t active;
    uint8_t note_wait, muted, tie, note_finish_wait, portamento, cmp, has_channel_mask;
    uint8_t failed;
    const uint8_t *base;
    uint32_t size;
    uint32_t cur;
    int has_cur;
    uint32_t call_stack[RH_SND_CALL_DEPTH];
    uint8_t loop_count[RH_SND_CALL_DEPTH];
    uint8_t depth;
    uint16_t program;
    uint8_t priority, volume, expression;
    int16_t ext_fader;
    int8_t pan, ext_pan, pitch_bend;
    int16_t ext_pitch;
    uint8_t env_attack, env_decay, env_sustain, env_release;
    uint8_t pan_range, bend_range, porta_key, porta_time;
    int16_t sweep_pitch;
    int8_t transpose;
    uint16_t channel_mask;
    rh_snd_lfo mod;
    int32_t wait;
    int8_t head; /* first channel, -1 when none */
    uint32_t loops; /* backward jumps taken, for loop detection */
} rh_snd_track;

typedef struct rh_snd_player {
    uint8_t active, prepared, paused;
    const rh_snd_bank *bank;
    uint16_t tempo, tempo_ratio;
    int32_t tempo_counter;
    uint8_t volume, prio;
    int16_t ext_fader;
    uint8_t tracks[RH_SND_TRACKS_PER_PLAYER];
    int16_t local_vars[16];
    uint32_t ticks;
} rh_snd_player;

typedef struct rh_snd {
    rh_snd_channel ch[RH_SND_CHANNELS];
    rh_snd_player players[RH_SND_PLAYERS];
    rh_snd_track tracks[RH_SND_TRACKS];
    int16_t global_vars[16];
    uint32_t random_state;
    uint32_t locked_mask, weak_locked_mask;
    uint32_t out_rate;
    uint64_t frame_acc;
    uint32_t frame_left; /* output samples until the next driver update */
    uint8_t master_volume;
    uint8_t interpolate; /* 1: linear, 0: sample-and-hold like the DS */
} rh_snd;

void rh_snd_init(rh_snd *s, uint32_t out_rate);

/* Start a sequence on `player`. `seq` is the sequence data block (SSEQ data
 * or the shared SSAR data) and `offset` the entry point within it.
 * Returns 0 on success. */
int rh_snd_start_seq(rh_snd *s, int player, const uint8_t *seq, uint32_t seq_size,
                     uint32_t offset, const rh_snd_bank *bank);
void rh_snd_stop_seq(rh_snd *s, int player);
int rh_snd_seq_active(const rh_snd *s, int player);

/* Player-level controls, as set by the archive player from INFO records. */
void rh_snd_set_player_volume(rh_snd *s, int player, int volume); /* 0..127 */
void rh_snd_set_player_prio(rh_snd *s, int player, int prio);
void rh_snd_set_player_channels(rh_snd *s, int player, uint16_t mask);
void rh_snd_set_tempo_ratio(rh_snd *s, int player, int ratio); /* 256 = normal */

/* Smallest backward-jump count over the player's live tracks; a sequence
 * that loops forever reaches 1 after its first full pass. */
uint32_t rh_snd_seq_loops(const rh_snd *s, int player);

/* Mix `frames` stereo frames (interleaved L, R) at the engine's rate. */
void rh_snd_render(rh_snd *s, int16_t *out, size_t frames);

#ifdef __cplusplus
}
#endif

#endif
