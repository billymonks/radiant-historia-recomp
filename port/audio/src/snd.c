/* DS sound engine: sequencer, channels and mixer. See docs/audio.md.
 *
 * Volumes stay in the driver's units (tenths of a decibel) until the last step. */
#include "rh_audio/snd.h"
#include "rh_audio/bytes.h"

#include <math.h>
#include <string.h>

enum { ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };
enum { SYNC_START = 1, SYNC_STOP = 2, SYNC_TIMER = 4, SYNC_VOLUME = 8, SYNC_PAN = 16 };
enum { CH_PCM, CH_PSG, CH_NOISE };
enum { LFO_PITCH, LFO_VOLUME, LFO_PAN };
enum { INST_PCM = 1, INST_PSG = 2, INST_NOISE = 3, INST_DIRECTPCM = 4, INST_DUMMY = 5,
       INST_DRUMS = 16, INST_KEYSPLIT = 17 };
enum { VAL_U8, VAL_U16, VAL_VLV, VAL_RAN, VAL_VAR };

#define TIMER_RATE 240
#define VOL_DB_MIN (-723)
#define ENV_SILENT (-92544) /* VOL_DB_MIN << 7 */
#define HW_CLOCK (RH_SND_ARM7_CLOCK / 2u) /* channel timer clock */

/* ---------------------------------------------------------------------- */
/* Tables                                                                  */
/* ---------------------------------------------------------------------- */

/* Velocity/volume (0..127) to attenuation in 0.1 dB: 200*log10(x/127). */
static int16_t g_db_square[128];
/* Attenuation (VOL_DB_MIN..0) to the 7-bit channel volume before the
 * divider; see calc_channel_volume. */
static uint8_t g_volume[724];
/* 0x10000 * (2^(i/768) - 1): fractional semitone pitch steps. */
static uint16_t g_pitch[768];
static int g_tables_ready;

static const uint8_t k_alloc_order[RH_SND_CHANNELS] = {
    4, 5, 6, 7, 2, 0, 3, 1, 8, 9, 10, 11, 14, 12, 15, 13
};
/* Attack rates for the steepest 19 settings (attack 109..127). */
static const uint8_t k_attack[19] = {
    0, 1, 5, 14, 26, 38, 51, 63, 73, 84, 92, 100, 109, 116, 123, 127, 132, 137, 143
};
static const uint8_t k_div_shift[4] = { 0, 1, 2, 4 };
/* Quarter sine, 33 points, amplitude 127. */
static const int8_t k_lfo_sin[33] = {
    0, 6, 12, 19, 25, 31, 37, 43, 49, 54, 60, 65, 71, 76, 81, 85, 90,
    94, 98, 102, 106, 109, 112, 115, 117, 120, 122, 123, 125, 126, 126, 127, 127
};
static const int8_t k_ima_index[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static const uint16_t k_ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767
};

static void init_tables(void)
{
    int i;
    if (g_tables_ready)
        return;
    g_db_square[0] = -32768;
    for (i = 1; i < 128; i++)
        g_db_square[i] = (int16_t)floor(200.0 * log10(i / 127.0) + 0.5);
    for (i = 0; i < 724; i++) {
        int db = i + VOL_DB_MIN;
        double mult = db < -240 ? 16.0 : db < -120 ? 4.0 : db < -60 ? 2.0 : 1.0;
        double v = floor(127.0 * pow(10.0, db / 200.0) * mult + 0.5);
        g_volume[i] = (uint8_t)(v > 127.0 ? 127.0 : v);
    }
    for (i = 0; i < 768; i++)
        g_pitch[i] = (uint16_t)floor(65536.0 * (pow(2.0, i / 768.0) - 1.0));
    g_tables_ready = 1;
}

static uint16_t calc_channel_volume(int db)
{
    int div;
    if (db < VOL_DB_MIN)
        db = VOL_DB_MIN;
    else if (db > 0)
        db = 0;
    if (db < -240)
        div = 3;
    else if (db < -120)
        div = 2;
    else if (db < -60)
        div = 1;
    else
        div = 0;
    return (uint16_t)(g_volume[db - VOL_DB_MIN] | (div << 8));
}

/* Scale a channel timer by `pitch` (1/64 semitone units, positive = higher). */
static uint16_t calc_timer(int timer, int pitch)
{
    int octave = 0, p = -pitch, shift;
    uint64_t r;
    while (p < 0) {
        octave--;
        p += 768;
    }
    while (p >= 768) {
        octave++;
        p -= 768;
    }
    r = ((uint64_t)g_pitch[p] + 0x10000u) * (uint64_t)(uint32_t)timer;
    shift = octave - 16;
    if (shift <= 0) {
        r >>= -shift;
    } else if (shift < 32) {
        if (r & (~0ull << (32 - shift)))
            return 0xFFFF;
        r <<= shift;
    } else {
        return 0xFFFF;
    }
    if (r < 0x10)
        r = 0x10;
    else if (r > 0xFFFF)
        r = 0xFFFF;
    return (uint16_t)r;
}

static int lfo_sin(int x)
{
    if (x < 0x20)
        return k_lfo_sin[x];
    if (x < 0x40)
        return k_lfo_sin[0x40 - x];
    if (x < 0x60)
        return -k_lfo_sin[x - 0x40];
    return -k_lfo_sin[0x20 - (x - 0x60)];
}

static uint16_t calc_random(rh_snd *s)
{
    s->random_state = s->random_state * 1664525u + 1013904223u;
    return (uint16_t)(s->random_state >> 16);
}

/* ---------------------------------------------------------------------- */
/* Hardware channel model                                                  */
/* ---------------------------------------------------------------------- */

static void hw_update_step(rh_snd *s, rh_snd_hw *hw)
{
    /* The driver's timer is the period in clock ticks; the register itself
     * holds 0x10000 - period. */
    uint32_t period = hw->timer ? hw->timer : 1;
    hw->step = (uint32_t)(((uint64_t)HW_CLOCK << 16) / ((uint64_t)period * s->out_rate));
}

/* Decode the sample at hw->pos into hw->cur. ADPCM must be fed in order. */
static void hw_load(rh_snd_hw *hw)
{
    uint32_t p = hw->pos;
    switch (hw->format) {
    case 0:
        hw->cur = (int32_t)(int8_t)hw->data[p] * 256;
        break;
    case 1:
        hw->cur = (int16_t)rh_rd16le(hw->data + 2 * p);
        break;
    case 2: {
        int nib = hw->data[4 + (p >> 1)];
        int step = k_ima_step[hw->adpcm_index];
        int diff = step >> 3;
        if (p == hw->loop_start && !hw->loop_saved) {
            hw->loop_pred = hw->adpcm_pred;
            hw->loop_index = hw->adpcm_index;
            hw->loop_saved = 1;
        }
        nib = (p & 1) ? (nib >> 4) : (nib & 0xF);
        if (nib & 1)
            diff += step >> 2;
        if (nib & 2)
            diff += step >> 1;
        if (nib & 4)
            diff += step;
        if (nib & 8) {
            hw->adpcm_pred -= diff;
            if (hw->adpcm_pred < -0x7FFF)
                hw->adpcm_pred = -0x7FFF;
        } else {
            hw->adpcm_pred += diff;
            if (hw->adpcm_pred > 0x7FFF)
                hw->adpcm_pred = 0x7FFF;
        }
        hw->adpcm_index += k_ima_index[nib & 7];
        if (hw->adpcm_index < 0)
            hw->adpcm_index = 0;
        else if (hw->adpcm_index > 88)
            hw->adpcm_index = 88;
        hw->cur = hw->adpcm_pred;
        break;
    }
    case 3: /* PSG square: duty d is high for d+1 of 8 steps, 7 is silent */
        hw->cur = (hw->duty < 7 && (int)(p & 7) >= 7 - hw->duty) ? 0x7FFF : -0x7FFF;
        break;
    case 4: /* 15-bit LFSR noise */
        if (hw->lfsr & 1) {
            hw->lfsr = (uint16_t)((hw->lfsr >> 1) ^ 0x6000);
            hw->cur = -0x7FFF;
        } else {
            hw->lfsr >>= 1;
            hw->cur = 0x7FFF;
        }
        break;
    }
}

static void hw_advance(rh_snd_hw *hw)
{
    hw->prev = hw->cur;
    if (hw->format >= 3) {
        hw->pos++;
        hw_load(hw);
        return;
    }
    hw->pos++;
    if (hw->pos >= hw->end) {
        if (hw->repeat == 1 && hw->loop_start < hw->end) {
            hw->pos = hw->loop_start;
            if (hw->format == 2 && hw->loop_saved) {
                hw->adpcm_pred = hw->loop_pred;
                hw->adpcm_index = hw->loop_index;
            }
        } else {
            hw->active = 0;
            hw->cur = 0;
            return;
        }
    }
    hw_load(hw);
}

static void hw_stop(rh_snd_hw *hw)
{
    hw->active = 0;
    hw->prev = hw->cur = 0;
}

static void hw_set_volume(rh_snd_hw *hw, uint16_t volume)
{
    hw->vol = (uint8_t)(volume & 0x7F);
    hw->shift = k_div_shift[(volume >> 8) & 3];
}

static void hw_start(rh_snd *s, rh_snd_channel *c)
{
    rh_snd_hw *hw = &c->hw;
    memset(hw, 0, sizeof(*hw));
    hw_set_volume(hw, c->volume);
    hw->pan = c->pan;
    hw->timer = c->timer;
    hw_update_step(s, hw);
    switch (c->type) {
    case CH_PCM: {
        uint32_t spw, words = c->wave_loop_start + c->wave_loop_len;
        uint32_t avail_words = c->wave_avail / 4;
        hw->format = c->wave_format;
        hw->data = c->wave_data;
        hw->repeat = c->wave_loop ? 1 : 2;
        if (words > avail_words)
            words = avail_words;
        spw = hw->format == 0 ? 4 : hw->format == 1 ? 2 : 8;
        if (hw->format == 2) {
            /* First word is the ADPCM header: initial sample and index. */
            if (words < 2)
                return;
            hw->adpcm_pred = (int16_t)rh_rd16le(hw->data);
            hw->adpcm_index = hw->data[2] > 88 ? 88 : hw->data[2];
            hw->end = (words - 1) * spw;
            hw->loop_start = c->wave_loop_start ? (c->wave_loop_start - 1) * spw : 0;
        } else {
            hw->end = words * spw;
            hw->loop_start = c->wave_loop_start * spw;
        }
        if (hw->end == 0)
            return;
        break;
    }
    case CH_PSG:
        hw->format = 3;
        hw->duty = c->duty;
        break;
    case CH_NOISE:
        hw->format = 4;
        hw->lfsr = 0x7FFF;
        break;
    }
    hw->active = 1;
    hw->pos = 0;
    hw_load(hw);
    hw->prev = hw->cur;
}

/* ---------------------------------------------------------------------- */
/* Extended channels                                                       */
/* ---------------------------------------------------------------------- */

static void ch_set_attack(rh_snd_channel *c, int attack)
{
    c->env_attack = attack < 109 ? (uint8_t)(255 - attack) : k_attack[127 - attack];
}

static uint16_t decay_coeff(int v)
{
    if (v == 127)
        return 0xFFFF;
    if (v == 126)
        return 0x3C00;
    if (v < 50)
        return (uint16_t)(v * 2 + 1);
    return (uint16_t)(0x1E00 / (126 - v));
}

static void lfo_init(rh_snd_lfo *l)
{
    l->target = LFO_PITCH;
    l->depth = 0;
    l->range = 1;
    l->speed = 16;
    l->delay = 0;
}

static int update_envelope(rh_snd_channel *c, int step)
{
    if (step) {
        switch (c->env_status) {
        case ENV_ATTACK:
            c->env_atten = -((-c->env_atten * c->env_attack) >> 8);
            if (c->env_atten == 0)
                c->env_status = ENV_DECAY;
            break;
        case ENV_DECAY: {
            int32_t sustain = (int32_t)g_db_square[c->env_sustain & 0x7F] * 128;
            c->env_atten -= c->env_decay;
            if (c->env_atten <= sustain) {
                c->env_atten = sustain;
                c->env_status = ENV_SUSTAIN;
            }
            break;
        }
        case ENV_SUSTAIN:
            break;
        case ENV_RELEASE:
            c->env_atten -= c->env_release;
            break;
        }
    }
    return c->env_atten >> 7;
}

static int update_sweep(rh_snd_channel *c, int step)
{
    int64_t r;
    if (c->sweep_pitch == 0 || c->sweep_counter >= c->sweep_length)
        return 0;
    r = (int64_t)c->sweep_pitch * (c->sweep_length - c->sweep_counter) / c->sweep_length;
    if (step && c->auto_sweep)
        c->sweep_counter++;
    return (int)r;
}

static int update_lfo(rh_snd_channel *c, int step)
{
    int64_t r = 0;
    if (c->lfo.depth != 0 && c->lfo_delay_counter >= c->lfo.delay) {
        r = (int64_t)lfo_sin(c->lfo_counter >> 8) * c->lfo.depth * c->lfo.range;
        if (r != 0) {
            if (c->lfo.target == LFO_VOLUME)
                r *= 60;
            else
                r *= 64;
            r >>= 14;
        }
    }
    if (step) {
        if (c->lfo_delay_counter < c->lfo.delay) {
            c->lfo_delay_counter++;
        } else {
            uint32_t t = ((uint32_t)c->lfo_counter + ((uint32_t)c->lfo.speed << 6)) >> 8;
            while (t >= 0x80)
                t -= 0x80;
            c->lfo_counter = (uint16_t)((c->lfo_counter + (c->lfo.speed << 6)) & 0xFF);
            c->lfo_counter |= (uint16_t)(t << 8);
        }
    }
    return (int)r;
}

static void track_unlink_channel(rh_snd *s, rh_snd_channel *c);

/* Channel finished (status 1) or was taken by another note (status 0). */
static void channel_callback(rh_snd *s, rh_snd_channel *c, int status)
{
    if (c->owner < 0) {
        if (status == 1)
            c->priority = 0;
        return;
    }
    if (status == 1)
        c->priority = 0;
    track_unlink_channel(s, c);
    if (status == 1)
        c->owner = -1;
}

static void exchannel_main(rh_snd *s, int step)
{
    int i;
    for (i = 0; i < RH_SND_CHANNELS; i++) {
        rh_snd_channel *c = &s->ch[i];
        int vol = 0, pitch = 0, pan = 0, lfo;
        uint16_t timer;

        if (!c->active)
            continue;
        if (c->start) {
            c->sync |= SYNC_START;
            c->start = 0;
        } else if (!c->hw.active) {
            channel_callback(s, c, 1);
            c->volume = 0;
            c->active = 0;
            continue;
        }

        vol += g_db_square[c->velocity & 0x7F];
        pitch += (c->midi_key - c->root_key) * 0x40;
        vol += update_envelope(c, step);
        pitch += update_sweep(c, step);
        vol += c->user_decay;
        vol += c->user_decay2;
        pitch += c->user_pitch;

        lfo = update_lfo(c, step);
        switch (c->lfo.target) {
        case LFO_VOLUME:
            if (vol > -0x8000)
                vol += lfo;
            break;
        case LFO_PAN:
            pan += lfo;
            break;
        case LFO_PITCH:
            pitch += lfo;
            break;
        }

        pan += c->init_pan;
        if (c->pan_range != 127)
            pan = (pan * c->pan_range + 0x40) >> 7;
        pan += c->user_pan;

        if (c->env_status == ENV_RELEASE && vol <= VOL_DB_MIN) {
            c->sync = SYNC_STOP;
            channel_callback(s, c, 1);
            c->volume = 0;
            c->active = 0;
            continue;
        }

        {
            uint16_t v = calc_channel_volume(vol);
            timer = calc_timer(c->wave_timer, pitch);
            if (c->type == CH_PSG)
                timer &= 0xFFFC;
            pan += 0x40;
            if (pan < 0)
                pan = 0;
            else if (pan > 127)
                pan = 127;
            if (v != c->volume) {
                c->volume = v;
                c->sync |= SYNC_VOLUME;
            }
            if (timer != c->timer) {
                c->timer = timer;
                c->sync |= SYNC_TIMER;
            }
            if (pan != c->pan) {
                c->pan = (uint8_t)pan;
                c->sync |= SYNC_PAN;
            }
        }
    }
}

/* Push last update's register values to the hardware model. */
static void exchannel_sync(rh_snd *s)
{
    int i;
    for (i = 0; i < RH_SND_CHANNELS; i++) {
        rh_snd_channel *c = &s->ch[i];
        if (!c->sync)
            continue;
        if (c->sync & SYNC_STOP)
            hw_stop(&c->hw);
        if (c->sync & SYNC_START) {
            hw_start(s, c);
        } else {
            if (c->sync & SYNC_TIMER) {
                c->hw.timer = c->timer;
                hw_update_step(s, &c->hw);
            }
            if (c->sync & SYNC_VOLUME)
                hw_set_volume(&c->hw, c->volume);
            if (c->sync & SYNC_PAN)
                c->hw.pan = c->pan;
        }
        c->sync = 0;
    }
}

static int volume_cmp(const rh_snd_channel *a, const rh_snd_channel *b)
{
    int va = ((a->volume & 0xFF) << 4) >> k_div_shift[(a->volume >> 8) & 3];
    int vb = ((b->volume & 0xFF) << 4) >> k_div_shift[(b->volume >> 8) & 3];
    if (va != vb)
        return va < vb ? 1 : -1;
    return 0;
}

static void channel_setup(rh_snd_channel *c, int owner, int priority)
{
    c->next = -1;
    c->owner = (int8_t)owner;
    c->length = 0;
    c->priority = (uint8_t)priority;
    c->volume = 127;
    c->start = 0;
    c->auto_sweep = 1;
    c->midi_key = 60;
    c->root_key = 60;
    c->velocity = 127;
    c->init_pan = 0;
    c->user_decay = 0;
    c->user_decay2 = 0;
    c->user_pitch = 0;
    c->user_pan = 0;
    c->pan_range = 127;
    c->sweep_pitch = 0;
    c->sweep_length = 0;
    c->sweep_counter = 0;
    ch_set_attack(c, 127);
    c->env_decay = decay_coeff(127);
    c->env_sustain = 127;
    c->env_release = decay_coeff(127);
    lfo_init(&c->lfo);
}

static rh_snd_channel *alloc_channel(rh_snd *s, uint32_t mask, int priority, int strong,
                                     int owner)
{
    rh_snd_channel *best = NULL;
    int i;
    mask &= ~s->locked_mask;
    if (!strong)
        mask &= ~s->weak_locked_mask;
    for (i = 0; i < RH_SND_CHANNELS; i++) {
        int id = k_alloc_order[i];
        rh_snd_channel *c;
        if (!(mask & (1u << id)))
            continue;
        c = &s->ch[id];
        if (!best) {
            best = c;
            continue;
        }
        if (c->priority > best->priority)
            continue;
        if (c->priority != best->priority || volume_cmp(best, c) < 0)
            best = c;
    }
    if (!best || priority < best->priority)
        return NULL;
    channel_callback(s, best, 0);
    best->sync = SYNC_STOP;
    best->active = 0;
    channel_setup(best, owner, priority);
    return best;
}

static void channel_start(rh_snd_channel *c, int length)
{
    c->env_atten = ENV_SILENT;
    c->env_status = ENV_ATTACK;
    c->length = length;
    c->lfo_counter = 0;
    c->lfo_delay_counter = 0;
    c->start = 1;
    c->active = 1;
}

/* ---------------------------------------------------------------------- */
/* Banks                                                                   */
/* ---------------------------------------------------------------------- */

typedef struct inst_data {
    uint8_t type;
    uint16_t wave[2];
    uint8_t root_key, attack, decay, sustain, release, pan;
} inst_data;

static void read_inst_param(const uint8_t *p, inst_data *out)
{
    out->wave[0] = rh_rd16le(p);
    out->wave[1] = rh_rd16le(p + 2);
    out->root_key = p[4];
    out->attack = p[5];
    out->decay = p[6];
    out->sustain = p[7];
    out->release = p[8];
    out->pan = p[9];
}

static int read_inst(const rh_snd_bank *bank, int program, int key, inst_data *out)
{
    const uint8_t *b = bank->sbnk.data;
    uint32_t size = bank->sbnk.size, count, word, off;
    if (!b || size < 0x3C || program < 0)
        return 0;
    count = rh_rd32le(b + 0x38);
    if ((uint32_t)program >= count || 0x3C + 4 * (uint32_t)program + 4 > size)
        return 0;
    word = rh_rd32le(b + 0x3C + 4 * program);
    out->type = (uint8_t)word;
    off = word >> 8;
    switch (out->type) {
    case INST_PCM:
    case INST_PSG:
    case INST_NOISE:
    case INST_DIRECTPCM:
    case INST_DUMMY:
        if (off + 10 > size)
            return 0;
        read_inst_param(b + off, out);
        return 1;
    case INST_DRUMS: {
        int lo, hi;
        uint32_t e;
        if (off + 2 > size)
            return 0;
        lo = b[off];
        hi = b[off + 1];
        if (key < lo || key > hi)
            return 0;
        e = off + 2 + 12 * (uint32_t)(key - lo);
        if (e + 12 > size)
            return 0;
        out->type = b[e];
        read_inst_param(b + e + 2, out);
        return 1;
    }
    case INST_KEYSPLIT: {
        int i = 0;
        uint32_t e;
        if (off + 8 > size)
            return 0;
        while (key > b[off + i]) {
            if (++i >= 8)
                return 0;
        }
        e = off + 8 + 12 * (uint32_t)i;
        if (e + 12 > size)
            return 0;
        out->type = b[e];
        read_inst_param(b + e + 2, out);
        return 1;
    }
    default:
        return 0;
    }
}

/* Locate wave `wave` in wave archive slot `arc` of the bank. */
static int find_wave(const rh_snd_bank *bank, int arc, int wave, const uint8_t **param,
                     uint32_t *avail)
{
    const rh_snd_blob *w;
    uint32_t count, off;
    if (arc < 0 || arc > 3)
        return 0;
    w = &bank->swar[arc];
    if (!w->data || w->size < 0x3C)
        return 0;
    count = rh_rd32le(w->data + 0x38);
    if ((uint32_t)wave >= count || 0x3C + 4 * (uint32_t)wave + 4 > w->size)
        return 0;
    off = rh_rd32le(w->data + 0x3C + 4 * wave);
    if (off == 0 || off + 12 > w->size)
        return 0;
    *param = w->data + off;
    *avail = w->size - off - 12;
    return 1;
}

static int note_on(rh_snd_channel *c, int key, int velocity, int length,
                   const rh_snd_bank *bank, const inst_data *inst)
{
    int release = inst->release;
    if (release == 0xFF) {
        length = -1;
        release = 0;
    }
    switch (inst->type) {
    case INST_PCM: {
        const uint8_t *p;
        uint32_t avail;
        if (!find_wave(bank, inst->wave[1], inst->wave[0], &p, &avail))
            return 0;
        c->type = CH_PCM;
        c->wave_format = p[0];
        c->wave_loop = p[1];
        c->wave_timer = rh_rd16le(p + 4);
        c->wave_loop_start = rh_rd16le(p + 6);
        c->wave_loop_len = rh_rd32le(p + 8);
        c->wave_data = p + 12;
        c->wave_avail = avail;
        if (c->wave_format > 2)
            return 0;
        break;
    }
    case INST_PSG:
        if (c->id < 8 || c->id > 13)
            return 0;
        c->type = CH_PSG;
        c->duty = (uint8_t)(inst->wave[0] & 7);
        c->wave_timer = 8006;
        break;
    case INST_NOISE:
        if (c->id < 14)
            return 0;
        c->type = CH_NOISE;
        c->wave_timer = 8006;
        break;
    default:
        return 0;
    }
    channel_start(c, length);
    c->midi_key = (uint8_t)key;
    c->root_key = inst->root_key;
    c->velocity = (uint8_t)velocity;
    ch_set_attack(c, inst->attack & 0x7F);
    c->env_decay = decay_coeff(inst->decay & 0x7F);
    c->env_sustain = inst->sustain & 0x7F;
    c->env_release = decay_coeff(release & 0x7F);
    c->init_pan = (int8_t)(inst->pan - 0x40);
    return 1;
}

/* ---------------------------------------------------------------------- */
/* Sequencer                                                               */
/* ---------------------------------------------------------------------- */

static int track_index(const rh_snd *s, const rh_snd_track *t)
{
    return (int)(t - s->tracks);
}

static void track_unlink_channel(rh_snd *s, rh_snd_channel *c)
{
    rh_snd_track *t = &s->tracks[c->owner];
    int id = c->id;
    if (t->head == id) {
        t->head = c->next;
        return;
    }
    {
        int cur = t->head;
        while (cur >= 0 && s->ch[cur].next >= 0) {
            if (s->ch[cur].next == id) {
                s->ch[cur].next = c->next;
                return;
            }
            cur = s->ch[cur].next;
        }
    }
}

static uint8_t track_u8(rh_snd_track *t)
{
    if (t->cur >= t->size) {
        t->failed = 1;
        return 0xFF;
    }
    return t->base[t->cur++];
}

static uint16_t track_u16(rh_snd_track *t)
{
    uint16_t v = track_u8(t);
    v |= (uint16_t)(track_u8(t) << 8);
    return v;
}

static uint32_t track_u24(rh_snd_track *t)
{
    uint32_t v = track_u8(t);
    v |= (uint32_t)track_u8(t) << 8;
    v |= (uint32_t)track_u8(t) << 16;
    return v;
}

static int track_vlv(rh_snd_track *t)
{
    int v = 0, b, n = 0;
    do {
        b = track_u8(t);
        v = (v << 7) | (b & 0x7F);
    } while ((b & 0x80) && ++n < 4);
    return v;
}

static int16_t *var_ptr(rh_snd *s, rh_snd_player *p, int var)
{
    if (var < 16)
        return &p->local_vars[var];
    if (var < 32)
        return &s->global_vars[var - 16];
    return NULL;
}

static int track_value(rh_snd *s, rh_snd_track *t, rh_snd_player *p, int type)
{
    switch (type) {
    case VAL_U8:
        return track_u8(t);
    case VAL_U16:
        return track_u16(t);
    case VAL_VLV:
        return track_vlv(t);
    case VAL_VAR: {
        int16_t *v = var_ptr(s, p, track_u8(t));
        return v ? *v : 0;
    }
    case VAL_RAN: {
        int lo = (int16_t)track_u16(t);
        int hi = (int16_t)track_u16(t);
        int r = calc_random(s);
        return ((r * (hi - lo + 1)) >> 16) + lo;
    }
    }
    return 0;
}

static void track_init(rh_snd_track *t)
{
    uint8_t active = t->active;
    memset(t, 0, sizeof(*t));
    t->active = active;
    t->note_wait = 1;
    t->cmp = 1;
    t->priority = 64;
    t->volume = 127;
    t->expression = 127;
    t->env_attack = t->env_decay = t->env_sustain = t->env_release = 0xFF;
    t->pan_range = 127;
    t->bend_range = 2;
    t->porta_key = 60;
    t->channel_mask = 0xFFFF;
    lfo_init(&t->mod);
    t->head = -1;
}

static void track_start(rh_snd_track *t, const uint8_t *base, uint32_t size, uint32_t off)
{
    t->base = base;
    t->size = size;
    t->cur = off;
    t->has_cur = 1;
}

static rh_snd_track *player_track(rh_snd *s, rh_snd_player *p, int i)
{
    if (i < 0 || i >= RH_SND_TRACKS_PER_PLAYER || p->tracks[i] == 0xFF)
        return NULL;
    return &s->tracks[p->tracks[i]];
}

static void track_update_channels(rh_snd *s, rh_snd_track *t, rh_snd_player *p, int release)
{
    int vol, fader, pan, pitch, ci;
    vol = g_db_square[t->volume & 0x7F] + g_db_square[t->expression & 0x7F] +
          g_db_square[p->volume & 0x7F];
    fader = t->ext_fader + p->ext_fader;
    pitch = (t->pitch_bend * (t->bend_range * 64)) >> 7;
    pitch += t->ext_pitch;
    pan = t->pan;
    if (t->pan_range != 127)
        pan = (pan * t->pan_range + 0x40) >> 7;
    pan += t->ext_pan;
    if (vol < -0x8000)
        vol = -0x8000;
    if (fader < -0x8000)
        fader = -0x8000;
    if (pan < -128)
        pan = -128;
    else if (pan > 127)
        pan = 127;

    for (ci = t->head; ci >= 0; ci = s->ch[ci].next) {
        rh_snd_channel *c = &s->ch[ci];
        c->user_decay2 = (int16_t)fader;
        if (c->env_status == ENV_RELEASE)
            continue;
        c->user_decay = (int16_t)vol;
        c->user_pitch = (int16_t)pitch;
        c->user_pan = (int8_t)pan;
        c->pan_range = t->pan_range;
        c->lfo = t->mod;
        if (c->length == 0 && release) {
            c->priority = 1;
            c->env_status = ENV_RELEASE;
        }
    }
}

static void track_release_channels(rh_snd *s, rh_snd_track *t, rh_snd_player *p, int release)
{
    int ci;
    track_update_channels(s, t, p, 0);
    for (ci = t->head; ci >= 0; ci = s->ch[ci].next) {
        rh_snd_channel *c = &s->ch[ci];
        if (c->active) {
            if (release >= 0)
                c->env_release = decay_coeff(release & 0x7F);
            c->priority = 1;
            c->env_status = ENV_RELEASE;
        }
    }
}

static void track_free_channels(rh_snd *s, rh_snd_track *t)
{
    int ci = t->head;
    while (ci >= 0) {
        int next = s->ch[ci].next;
        s->ch[ci].owner = -1;
        ci = next;
    }
    t->head = -1;
}

static void track_stop(rh_snd *s, rh_snd_track *t, rh_snd_player *p)
{
    track_release_channels(s, t, p, -1);
    track_free_channels(s, t);
}

static void player_stop_track(rh_snd *s, rh_snd_player *p, int i)
{
    rh_snd_track *t = player_track(s, p, i);
    if (!t)
        return;
    track_stop(s, t, p);
    t->active = 0;
    p->tracks[i] = 0xFF;
}

static void player_stop(rh_snd *s, rh_snd_player *p)
{
    int i;
    for (i = 0; i < RH_SND_TRACKS_PER_PLAYER; i++)
        player_stop_track(s, p, i);
    p->active = 0;
}

static void track_mute(rh_snd *s, rh_snd_track *t, rh_snd_player *p, int mode)
{
    switch (mode) {
    case 0:
        t->muted = 0;
        break;
    case 1:
        t->muted = 1;
        break;
    case 2:
        t->muted = 1;
        track_release_channels(s, t, p, -1);
        break;
    case 3:
        t->muted = 1;
        track_release_channels(s, t, p, 127);
        track_free_channels(s, t);
        break;
    }
}

static void track_play_note(rh_snd *s, rh_snd_track *t, rh_snd_player *p, int key, int velocity,
                            int length)
{
    rh_snd_channel *c = NULL;
    if (t->tie && t->head >= 0) {
        c = &s->ch[t->head];
        c->midi_key = (uint8_t)key;
        c->velocity = (uint8_t)velocity;
    }
    if (!c) {
        inst_data inst;
        uint32_t allowed;
        if (!p->bank || !read_inst(p->bank, t->program, key, &inst))
            return;
        switch (inst.type) {
        case INST_PCM:
            allowed = 0xFFFF;
            break;
        case INST_PSG:
            allowed = 0x3F00;
            break;
        case INST_NOISE:
            allowed = 0xC000;
            break;
        default:
            return; /* DIRECTPCM needs a raw pointer; not used by archives */
        }
        allowed &= t->channel_mask;
        c = alloc_channel(s, allowed, p->prio + t->priority, t->has_channel_mask,
                          track_index(s, t));
        if (!c)
            return;
        if (!note_on(c, key, velocity, t->tie ? -1 : length, p->bank, &inst)) {
            c->priority = 0;
            c->owner = -1;
            return;
        }
        c->next = t->head;
        t->head = (int8_t)c->id;
    }
    if (t->env_attack != 0xFF)
        ch_set_attack(c, t->env_attack & 0x7F);
    if (t->env_decay != 0xFF)
        c->env_decay = decay_coeff(t->env_decay & 0x7F);
    if (t->env_sustain != 0xFF)
        c->env_sustain = t->env_sustain & 0x7F;
    if (t->env_release != 0xFF)
        c->env_release = decay_coeff(t->env_release & 0x7F);

    c->sweep_pitch = t->sweep_pitch;
    if (t->portamento)
        c->sweep_pitch = (int16_t)(c->sweep_pitch + (t->porta_key - key) * 64);
    if (t->porta_time == 0) {
        c->sweep_length = length;
        c->auto_sweep = 0;
    } else {
        int swp = t->porta_time * t->porta_time;
        swp *= c->sweep_pitch < 0 ? -c->sweep_pitch : c->sweep_pitch;
        c->sweep_length = swp >> 11;
    }
    c->sweep_counter = 0;
}

/* Run one tick of a track. Returns -1 when the track ends. */
static int track_step(rh_snd *s, rh_snd_track *t, rh_snd_player *p, int play)
{
    int ci;
    for (ci = t->head; ci >= 0; ci = s->ch[ci].next) {
        rh_snd_channel *c = &s->ch[ci];
        if (c->length > 0)
            c->length--;
        if (!c->auto_sweep && c->sweep_counter < c->sweep_length)
            c->sweep_counter++;
    }
    if (t->note_finish_wait) {
        if (t->head >= 0)
            return 0;
        t->note_finish_wait = 0;
    }
    if (t->wait > 0) {
        if (--t->wait > 0)
            return 0;
    }

    while (t->wait == 0 && !t->note_finish_wait) {
        int special = 0, run = 1, vtype = VAL_U8;
        int cmd;

        if (t->failed)
            return -1;
        cmd = track_u8(t);
        if (cmd == 0xA2) {
            cmd = track_u8(t);
            run = t->cmp;
        }
        if (cmd == 0xA0) {
            cmd = track_u8(t);
            vtype = VAL_RAN;
            special = 1;
        }
        if (cmd == 0xA1) {
            cmd = track_u8(t);
            vtype = VAL_VAR;
            special = 1;
        }
        if (t->failed)
            return -1;

        if (!(cmd & 0x80)) {
            int vel = track_u8(t);
            int len = track_value(s, t, p, special ? vtype : VAL_VLV);
            int key = cmd + t->transpose;
            if (!run)
                continue;
            if (key < 0)
                key = 0;
            else if (key > 127)
                key = 127;
            if (!t->muted && play)
                track_play_note(s, t, p, key, vel, len > 0 ? len : -1);
            t->porta_key = (uint8_t)key;
            if (t->note_wait) {
                t->wait = len;
                if (len == 0)
                    t->note_finish_wait = 1;
            }
            continue;
        }

        switch (cmd & 0xF0) {
        case 0x80: {
            int v = track_value(s, t, p, special ? vtype : VAL_VLV);
            if (!run)
                break;
            if (cmd == 0x80)
                t->wait = v;
            else if (cmd == 0x81 && v < 0x10000)
                t->program = (uint16_t)v;
            break;
        }
        case 0x90:
            if (cmd == 0x93) {
                int n = track_u8(t);
                uint32_t off = track_u24(t);
                rh_snd_track *nt;
                if (!run)
                    break;
                nt = player_track(s, p, n);
                if (nt && nt != t) {
                    track_stop(s, nt, p);
                    track_start(nt, t->base, t->size, off);
                }
            } else if (cmd == 0x94) {
                uint32_t off = track_u24(t);
                if (!run)
                    break;
                if (off < t->cur)
                    t->loops++;
                t->cur = off;
            } else if (cmd == 0x95) {
                uint32_t off = track_u24(t);
                if (!run)
                    break;
                if (t->depth < RH_SND_CALL_DEPTH) {
                    t->call_stack[t->depth++] = t->cur;
                    t->cur = off;
                }
            }
            break;
        case 0xC0:
        case 0xD0: {
            uint8_t v = (uint8_t)track_value(s, t, p, special ? vtype : VAL_U8);
            if (!run)
                break;
            switch (cmd) {
            case 0xC0: t->pan = (int8_t)(v - 0x40); break;
            case 0xC1: t->volume = v; break;
            case 0xC2: p->volume = v; break;
            case 0xC3: t->transpose = (int8_t)v; break;
            case 0xC4: t->pitch_bend = (int8_t)v; break;
            case 0xC5: t->bend_range = v; break;
            case 0xC6: t->priority = v; break;
            case 0xC7: t->note_wait = v; break;
            case 0xC8:
                t->tie = v;
                track_release_channels(s, t, p, -1);
                track_free_channels(s, t);
                break;
            case 0xC9:
                t->porta_key = (uint8_t)(v + t->transpose);
                t->portamento = 1;
                break;
            case 0xCA: t->mod.depth = v; break;
            case 0xCB: t->mod.speed = v; break;
            case 0xCC: t->mod.target = v; break;
            case 0xCD: t->mod.range = v; break;
            case 0xCE: t->portamento = v; break;
            case 0xCF: t->porta_time = v; break;
            case 0xD0: t->env_attack = v; break;
            case 0xD1: t->env_decay = v; break;
            case 0xD2: t->env_sustain = v; break;
            case 0xD3: t->env_release = v; break;
            case 0xD4:
                if (t->depth < RH_SND_CALL_DEPTH) {
                    t->call_stack[t->depth] = t->cur;
                    t->loop_count[t->depth] = v;
                    t->depth++;
                }
                break;
            case 0xD5: t->expression = v; break;
            case 0xD6: break; /* print variable (debug) */
            case 0xD7: track_mute(s, t, p, v); break;
            }
            break;
        }
        case 0xE0: {
            int16_t v = (int16_t)track_value(s, t, p, special ? vtype : VAL_U16);
            if (!run)
                break;
            if (cmd == 0xE0)
                t->mod.delay = (uint16_t)v;
            else if (cmd == 0xE1)
                p->tempo = (uint16_t)v;
            else if (cmd == 0xE3)
                t->sweep_pitch = v;
            break;
        }
        case 0xB0: {
            int n = track_u8(t);
            int16_t v = (int16_t)track_value(s, t, p, special ? vtype : VAL_U16);
            int16_t *var = var_ptr(s, p, n);
            if (!run || !var)
                break;
            switch (cmd) {
            case 0xB0: *var = v; break;
            case 0xB1: *var = (int16_t)(*var + v); break;
            case 0xB2: *var = (int16_t)(*var - v); break;
            case 0xB3: *var = (int16_t)(*var * v); break;
            case 0xB4:
                if (v != 0)
                    *var = (int16_t)(*var / v);
                break;
            case 0xB5:
                if (v >= 0)
                    *var = (int16_t)(*var * (1 << (v & 15)));
                else
                    *var = (int16_t)(*var >> -v);
                break;
            case 0xB6: {
                int neg = v < 0;
                int32_t r;
                if (neg)
                    v = (int16_t)-v;
                r = ((int32_t)calc_random(s) * (v + 1)) >> 16;
                *var = (int16_t)(neg ? -r : r);
                break;
            }
            case 0xB8: t->cmp = *var == v; break;
            case 0xB9: t->cmp = *var >= v; break;
            case 0xBA: t->cmp = *var > v; break;
            case 0xBB: t->cmp = *var <= v; break;
            case 0xBC: t->cmp = *var < v; break;
            case 0xBD: t->cmp = *var != v; break;
            }
            break;
        }
        case 0xF0:
            if (!run)
                break;
            if (cmd == 0xFD) {
                if (t->depth)
                    t->cur = t->call_stack[--t->depth];
            } else if (cmd == 0xFC) {
                uint8_t n;
                if (!t->depth)
                    break;
                n = t->loop_count[t->depth - 1];
                if (n != 0) {
                    if (--n == 0) {
                        t->depth--;
                        break;
                    }
                }
                t->loop_count[t->depth - 1] = n;
                t->cur = t->call_stack[t->depth - 1];
            } else if (cmd == 0xFF) {
                return -1;
            }
            break;
        default:
            /* Unknown command: stop rather than misparse what follows. */
            return -1;
        }
    }
    return 0;
}

static int player_step(rh_snd *s, rh_snd_player *p, int play)
{
    int i, playing = 0;
    for (i = 0; i < RH_SND_TRACKS_PER_PLAYER; i++) {
        rh_snd_track *t = player_track(s, p, i);
        if (t && t->has_cur) {
            if (track_step(s, t, p, play))
                player_stop_track(s, p, i);
            else
                playing = 1;
        }
    }
    return !playing;
}

static void player_seq_main(rh_snd *s, rh_snd_player *p)
{
    int ticks = 0, i;
    while (p->tempo_counter >= TIMER_RATE) {
        p->tempo_counter -= TIMER_RATE;
        ticks++;
    }
    for (i = 0; i < ticks; i++) {
        if (player_step(s, p, 1)) {
            player_stop(s, p);
            break;
        }
    }
    p->ticks += (uint32_t)i;
    p->tempo_counter += (p->tempo * p->tempo_ratio) >> 8;
}

static void seq_main(rh_snd *s, int step)
{
    int i, j;
    for (i = 0; i < RH_SND_PLAYERS; i++) {
        rh_snd_player *p = &s->players[i];
        if (!p->active || !p->prepared)
            continue;
        if (step && !p->paused)
            player_seq_main(s, p);
        if (!p->active)
            continue;
        for (j = 0; j < RH_SND_TRACKS_PER_PLAYER; j++) {
            rh_snd_track *t = player_track(s, p, j);
            if (t)
                track_update_channels(s, t, p, 1);
        }
    }
}

static int alloc_track(rh_snd *s)
{
    int i;
    for (i = 0; i < RH_SND_TRACKS; i++) {
        if (!s->tracks[i].active) {
            s->tracks[i].active = 1;
            return i;
        }
    }
    return -1;
}

/* ---------------------------------------------------------------------- */
/* Public API                                                              */
/* ---------------------------------------------------------------------- */

void rh_snd_init(rh_snd *s, uint32_t out_rate)
{
    int i;
    init_tables();
    memset(s, 0, sizeof(*s));
    s->out_rate = out_rate ? out_rate : 32768;
    s->random_state = 0x12345678u;
    s->master_volume = 127;
    s->interpolate = 1;
    for (i = 0; i < RH_SND_CHANNELS; i++) {
        s->ch[i].id = (uint8_t)i;
        s->ch[i].owner = -1;
        s->ch[i].next = -1;
    }
    for (i = 0; i < 16; i++)
        s->global_vars[i] = -1;
}

int rh_snd_start_seq(rh_snd *s, int player, const uint8_t *seq, uint32_t seq_size,
                     uint32_t offset, const rh_snd_bank *bank)
{
    rh_snd_player *p;
    rh_snd_track *t;
    int ti, i;
    if (player < 0 || player >= RH_SND_PLAYERS || !seq || offset >= seq_size)
        return -1;
    p = &s->players[player];
    if (p->active)
        player_stop(s, p);

    p->paused = 0;
    p->bank = bank;
    p->tempo = 120;
    p->tempo_ratio = 256;
    p->tempo_counter = TIMER_RATE;
    p->volume = 127;
    p->ext_fader = 0;
    p->prio = 64;
    p->ticks = 0;
    for (i = 0; i < RH_SND_TRACKS_PER_PLAYER; i++)
        p->tracks[i] = 0xFF;
    for (i = 0; i < 16; i++)
        p->local_vars[i] = -1;

    ti = alloc_track(s);
    if (ti < 0)
        return -1;
    t = &s->tracks[ti];
    track_init(t);
    track_start(t, seq, seq_size, offset);
    p->tracks[0] = (uint8_t)ti;

    /* An optional 0xFE header reserves the other tracks. */
    if (seq[offset] == 0xFE && offset + 3 <= seq_size) {
        uint32_t mask, n;
        t->cur++;
        mask = track_u16(t) >> 1;
        for (n = 1; mask; n++, mask >>= 1) {
            if (mask & 1) {
                int ni = alloc_track(s);
                if (ni < 0)
                    break;
                track_init(&s->tracks[ni]);
                p->tracks[n] = (uint8_t)ni;
            }
        }
    }
    p->active = 1;
    p->prepared = 1;
    return 0;
}

void rh_snd_stop_seq(rh_snd *s, int player)
{
    if (player >= 0 && player < RH_SND_PLAYERS && s->players[player].active)
        player_stop(s, &s->players[player]);
}

int rh_snd_seq_active(const rh_snd *s, int player)
{
    return player >= 0 && player < RH_SND_PLAYERS && s->players[player].active;
}

void rh_snd_set_player_volume(rh_snd *s, int player, int volume)
{
    if (player < 0 || player >= RH_SND_PLAYERS)
        return;
    if (volume < 0)
        volume = 0;
    if (volume > 127)
        volume = 127;
    s->players[player].ext_fader = g_db_square[volume];
}

void rh_snd_set_player_prio(rh_snd *s, int player, int prio)
{
    if (player >= 0 && player < RH_SND_PLAYERS)
        s->players[player].prio = (uint8_t)prio;
}

void rh_snd_set_player_channels(rh_snd *s, int player, uint16_t mask)
{
    rh_snd_player *p;
    int i;
    if (player < 0 || player >= RH_SND_PLAYERS)
        return;
    p = &s->players[player];
    for (i = 0; i < RH_SND_TRACKS_PER_PLAYER; i++) {
        rh_snd_track *t = player_track(s, p, i);
        if (t) {
            t->channel_mask = mask;
            t->has_channel_mask = 1;
        }
    }
}

void rh_snd_set_tempo_ratio(rh_snd *s, int player, int ratio)
{
    if (player >= 0 && player < RH_SND_PLAYERS)
        s->players[player].tempo_ratio = (uint16_t)ratio;
}

uint32_t rh_snd_seq_loops(const rh_snd *s, int player)
{
    const rh_snd_player *p;
    uint32_t best = 0xFFFFFFFFu;
    int i;
    if (player < 0 || player >= RH_SND_PLAYERS || !s->players[player].active)
        return 0;
    p = &s->players[player];
    for (i = 0; i < RH_SND_TRACKS_PER_PLAYER; i++) {
        const rh_snd_track *t;
        if (p->tracks[i] == 0xFF)
            continue;
        t = &s->tracks[p->tracks[i]];
        if (t->has_cur && t->loops < best)
            best = t->loops;
    }
    return best == 0xFFFFFFFFu ? 0 : best;
}

static void driver_frame(rh_snd *s)
{
    exchannel_sync(s);
    seq_main(s, 1);
    exchannel_main(s, 1);
    (void)calc_random(s);
}

static void mix(rh_snd *s, int16_t *out, uint32_t n)
{
    uint32_t i;
    int c;
    for (i = 0; i < n; i++) {
        int32_t l = 0, r = 0;
        for (c = 0; c < RH_SND_CHANNELS; c++) {
            rh_snd_hw *hw = &s->ch[c].hw;
            int32_t v;
            if (!hw->active)
                continue;
            if (s->interpolate)
                v = hw->prev + (int32_t)(((int64_t)(hw->cur - hw->prev) * hw->frac) >> 16);
            else
                v = hw->cur;
            v = (v * hw->vol) >> (7 + hw->shift);
            l += (v * (128 - hw->pan)) >> 7;
            r += (v * hw->pan) >> 7;

            hw->frac += hw->step;
            while (hw->frac >= 0x10000u && hw->active) {
                hw->frac -= 0x10000u;
                hw_advance(hw);
            }
        }
        l = (l * s->master_volume) >> 7;
        r = (r * s->master_volume) >> 7;
        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
        out[2 * i] = (int16_t)l;
        out[2 * i + 1] = (int16_t)r;
    }
}

void rh_snd_render(rh_snd *s, int16_t *out, size_t frames)
{
    /* Driver updates happen every FRAME_CYCLES of the ARM7 clock; keep the
     * remainder so the long-run rate is exact. */
    const uint64_t num = (uint64_t)RH_SND_FRAME_CYCLES * s->out_rate;
    while (frames > 0) {
        uint32_t n;
        if (s->frame_left == 0) {
            driver_frame(s);
            s->frame_acc += num;
            s->frame_left = (uint32_t)(s->frame_acc / RH_SND_ARM7_CLOCK);
            s->frame_acc %= RH_SND_ARM7_CLOCK;
            if (s->frame_left == 0)
                continue;
        }
        n = s->frame_left;
        if (n > frames)
            n = (uint32_t)frames;
        mix(s, out, n);
        out += 2 * n;
        frames -= n;
        s->frame_left -= n;
    }
}
