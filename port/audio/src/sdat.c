/*
 * SDAT archive reader. See docs/audio.md for the layout.
 */
#include "rh_audio/sdat.h"
#include "rh_audio/bytes.h"

#include <string.h>

static int in_range(uint32_t off, uint32_t len, uint32_t size)
{
    return off <= size && len <= size - off;
}

int rh_sdat_open(rh_sdat *s, const void *data, uint32_t size)
{
    const uint8_t *d = (const uint8_t *)data;
    uint32_t nblocks;

    memset(s, 0, sizeof(*s));
    if (size < 0x40 || memcmp(d, "SDAT", 4) != 0)
        return -1;
    s->data = d;
    s->size = size;
    nblocks = rh_rd16le(d + 0x0E);

    /* Block table at 0x10: SYMB, INFO, FAT, FILE as (offset, size) pairs.
     * Archives built without symbols carry three blocks and a zero SYMB. */
    s->symb_off = rh_rd32le(d + 0x10);
    s->symb_size = rh_rd32le(d + 0x14);
    s->info_off = rh_rd32le(d + 0x18);
    s->info_size = rh_rd32le(d + 0x1C);
    s->fat_off = rh_rd32le(d + 0x20);
    s->fat_size = rh_rd32le(d + 0x24);
    (void)nblocks;

    if (s->symb_off != 0) {
        if (!in_range(s->symb_off, s->symb_size, size) || s->symb_size < 0x28 ||
            memcmp(d + s->symb_off, "SYMB", 4) != 0)
            s->symb_off = 0;
    }
    if (!in_range(s->info_off, s->info_size, size) || s->info_size < 0x28 ||
        memcmp(d + s->info_off, "INFO", 4) != 0)
        return -1;
    if (!in_range(s->fat_off, s->fat_size, size) || s->fat_size < 12 ||
        memcmp(d + s->fat_off, "FAT ", 4) != 0)
        return -1;
    s->file_count = rh_rd32le(d + s->fat_off + 8);
    if (s->file_count > (s->fat_size - 12) / 16)
        return -1;
    return 0;
}

/* Offset (relative to INFO) of the record list for `kind`, or 0. */
static uint32_t info_record(const rh_sdat *s, rh_sdat_kind kind, uint32_t *count)
{
    uint32_t rec = rh_rd32le(s->data + s->info_off + 8 + 4 * (uint32_t)kind);
    uint32_t n;
    if (rec < 8 || !in_range(rec, 4, s->info_size))
        return 0;
    n = rh_rd32le(s->data + s->info_off + rec);
    if (n > (s->info_size - rec - 4) / 4)
        return 0;
    *count = n;
    return rec;
}

uint32_t rh_sdat_count(const rh_sdat *s, rh_sdat_kind kind)
{
    uint32_t n = 0;
    if (kind >= RH_SDAT_KIND_COUNT)
        return 0;
    if (!info_record(s, kind, &n))
        return 0;
    return n;
}

/* Pointer to an INFO entry of at least `len` bytes, or NULL. */
static const uint8_t *info_entry(const rh_sdat *s, rh_sdat_kind kind, uint32_t index, uint32_t len)
{
    uint32_t n = 0, rec, off;
    rec = info_record(s, kind, &n);
    if (!rec || index >= n)
        return NULL;
    off = rh_rd32le(s->data + s->info_off + rec + 4 + 4 * index);
    if (off == 0 || !in_range(off, len, s->info_size))
        return NULL;
    return s->data + s->info_off + off;
}

static const char *symb_string(const rh_sdat *s, uint32_t off)
{
    const uint8_t *p;
    uint32_t i;
    if (off == 0 || off >= s->symb_size)
        return NULL;
    p = s->data + s->symb_off + off;
    for (i = 0; off + i < s->symb_size; i++) {
        if (p[i] == 0)
            return (const char *)p;
    }
    return NULL;
}

/* Name-table offset for `kind` inside SYMB (with its count), or 0. */
static uint32_t symb_record(const rh_sdat *s, rh_sdat_kind kind, uint32_t *count)
{
    uint32_t rec, n;
    if (!s->symb_off)
        return 0;
    rec = rh_rd32le(s->data + s->symb_off + 8 + 4 * (uint32_t)kind);
    if (rec < 8 || !in_range(rec, 4, s->symb_size))
        return 0;
    n = rh_rd32le(s->data + s->symb_off + rec);
    *count = n;
    return rec;
}

const char *rh_sdat_name(const rh_sdat *s, rh_sdat_kind kind, uint32_t index)
{
    uint32_t n = 0, rec, stride;
    if (kind >= RH_SDAT_KIND_COUNT)
        return NULL;
    rec = symb_record(s, kind, &n);
    if (!rec || index >= n)
        return NULL;
    /* SEQARC entries are (name, sub-table) pairs; everything else is a name. */
    stride = (kind == RH_SDAT_SEQARC) ? 8 : 4;
    if (!in_range(rec + 4 + stride * index, 4, s->symb_size))
        return NULL;
    return symb_string(s, rh_rd32le(s->data + s->symb_off + rec + 4 + stride * index));
}

const char *rh_sdat_seqarc_name(const rh_sdat *s, uint32_t arc, uint32_t index)
{
    uint32_t n = 0, rec, sub, sn;
    rec = symb_record(s, RH_SDAT_SEQARC, &n);
    if (!rec || arc >= n || !in_range(rec + 4 + 8 * arc, 8, s->symb_size))
        return NULL;
    sub = rh_rd32le(s->data + s->symb_off + rec + 8 + 8 * arc);
    if (sub < 8 || !in_range(sub, 4, s->symb_size))
        return NULL;
    sn = rh_rd32le(s->data + s->symb_off + sub);
    if (index >= sn || !in_range(sub + 4 + 4 * index, 4, s->symb_size))
        return NULL;
    return symb_string(s, rh_rd32le(s->data + s->symb_off + sub + 4 + 4 * index));
}

int rh_sdat_seq_info_get(const rh_sdat *s, uint32_t index, rh_sdat_seq_info *out)
{
    const uint8_t *e = info_entry(s, RH_SDAT_SEQ, index, 12);
    if (!e)
        return -1;
    out->file_id = rh_rd16le(e);
    out->bank = rh_rd16le(e + 4);
    out->volume = e[6];
    out->channel_prio = e[7];
    out->player_prio = e[8];
    out->player = e[9];
    return 0;
}

int rh_sdat_seqarc_file(const rh_sdat *s, uint32_t index, uint32_t *file_id)
{
    const uint8_t *e = info_entry(s, RH_SDAT_SEQARC, index, 4);
    if (!e)
        return -1;
    *file_id = rh_rd16le(e);
    return 0;
}

int rh_sdat_bank_info_get(const rh_sdat *s, uint32_t index, rh_sdat_bank_info *out)
{
    const uint8_t *e = info_entry(s, RH_SDAT_BANK, index, 12);
    int i;
    if (!e)
        return -1;
    out->file_id = rh_rd16le(e);
    for (i = 0; i < 4; i++)
        out->wave_arc[i] = rh_rd16le(e + 4 + 2 * i);
    return 0;
}

int rh_sdat_wavearc_file(const rh_sdat *s, uint32_t index, uint32_t *file_id)
{
    const uint8_t *e = info_entry(s, RH_SDAT_WAVEARC, index, 4);
    if (!e)
        return -1;
    /* The top byte of this word holds load flags. */
    *file_id = rh_rd32le(e) & 0x00FFFFFFu;
    return 0;
}

int rh_sdat_player_info_get(const rh_sdat *s, uint32_t index, rh_sdat_player_info *out)
{
    const uint8_t *e = info_entry(s, RH_SDAT_PLAYER, index, 8);
    if (!e)
        return -1;
    out->max_seqs = e[0];
    out->channel_mask = rh_rd16le(e + 2);
    out->heap_size = rh_rd32le(e + 4);
    return 0;
}

int rh_sdat_file(const rh_sdat *s, uint32_t file_id, const uint8_t **ptr, uint32_t *size)
{
    const uint8_t *e;
    uint32_t off, len;
    if (file_id >= s->file_count)
        return -1;
    e = s->data + s->fat_off + 12 + 16 * file_id;
    off = rh_rd32le(e);
    len = rh_rd32le(e + 4);
    if (!in_range(off, len, s->size))
        return -1;
    *ptr = s->data + off;
    *size = len;
    return 0;
}

/* Every Nitro sound file starts with a 16-byte header followed by blocks. */
static int check_header(const uint8_t *file, uint32_t size, const char *magic, uint32_t min)
{
    return size >= min && memcmp(file, magic, 4) == 0 && memcmp(file + 0x10, "DATA", 4) == 0;
}

int rh_sseq_data(const uint8_t *file, uint32_t size, const uint8_t **data, uint32_t *data_size)
{
    uint32_t off;
    if (!check_header(file, size, "SSEQ", 0x1C))
        return -1;
    off = rh_rd32le(file + 0x18);
    if (off > size)
        return -1;
    *data = file + off;
    *data_size = size - off;
    return 0;
}

int rh_ssar_open(const uint8_t *file, uint32_t size, const uint8_t **data, uint32_t *data_size,
                 uint32_t *count)
{
    uint32_t off, n;
    if (!check_header(file, size, "SSAR", 0x20))
        return -1;
    off = rh_rd32le(file + 0x18);
    n = rh_rd32le(file + 0x1C);
    if (off > size || n > (size - 0x20) / 12)
        return -1;
    *data = file + off;
    *data_size = size - off;
    *count = n;
    return 0;
}

int rh_ssar_entry_get(const uint8_t *file, uint32_t size, uint32_t index, rh_ssar_entry *out)
{
    const uint8_t *data, *e;
    uint32_t data_size, n;
    if (rh_ssar_open(file, size, &data, &data_size, &n) != 0 || index >= n)
        return -1;
    e = file + 0x20 + 12 * index;
    out->offset = rh_rd32le(e);
    if (out->offset == 0xFFFFFFFFu || out->offset >= data_size)
        return -1;
    out->bank = rh_rd16le(e + 4);
    out->volume = e[6];
    out->channel_prio = e[7];
    out->player_prio = e[8];
    out->player = e[9];
    return 0;
}
