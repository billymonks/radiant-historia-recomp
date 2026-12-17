/* Nintendo DS sound archive (SDAT) reader, for an archive in memory. Every offset is
 * bounds-checked. */
#ifndef RH_AUDIO_SDAT_H
#define RH_AUDIO_SDAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum rh_sdat_kind {
    RH_SDAT_SEQ = 0,
    RH_SDAT_SEQARC = 1,
    RH_SDAT_BANK = 2,
    RH_SDAT_WAVEARC = 3,
    RH_SDAT_PLAYER = 4,
    RH_SDAT_GROUP = 5,
    RH_SDAT_PLAYER2 = 6,
    RH_SDAT_STRM = 7,
    RH_SDAT_KIND_COUNT = 8
} rh_sdat_kind;

typedef struct rh_sdat {
    const uint8_t *data;
    uint32_t size;
    uint32_t symb_off, symb_size; /* symb_off == 0 when absent */
    uint32_t info_off, info_size;
    uint32_t fat_off, fat_size;
    uint32_t file_count;
} rh_sdat;

typedef struct rh_sdat_seq_info {
    uint32_t file_id;
    uint32_t bank;
    uint32_t volume;
    uint32_t channel_prio;
    uint32_t player_prio;
    uint32_t player;
} rh_sdat_seq_info;

typedef struct rh_sdat_bank_info {
    uint32_t file_id;
    uint16_t wave_arc[4]; /* 0xFFFF = unused */
} rh_sdat_bank_info;

typedef struct rh_sdat_player_info {
    uint32_t max_seqs;
    uint32_t channel_mask;
    uint32_t heap_size;
} rh_sdat_player_info;

int rh_sdat_open(rh_sdat *s, const void *data, uint32_t size);

/* Number of INFO entries of a kind (some may be empty). */
uint32_t rh_sdat_count(const rh_sdat *s, rh_sdat_kind kind);

/* Symbol name, or NULL when the archive has no SYMB block or no name.
 * SEQARC sub-entries are named with rh_sdat_seqarc_name. */
const char *rh_sdat_name(const rh_sdat *s, rh_sdat_kind kind, uint32_t index);
const char *rh_sdat_seqarc_name(const rh_sdat *s, uint32_t arc, uint32_t index);

/* Return 0 on success, -1 when the entry is missing or malformed. */
int rh_sdat_seq_info_get(const rh_sdat *s, uint32_t index, rh_sdat_seq_info *out);
int rh_sdat_seqarc_file(const rh_sdat *s, uint32_t index, uint32_t *file_id);
int rh_sdat_bank_info_get(const rh_sdat *s, uint32_t index, rh_sdat_bank_info *out);
int rh_sdat_wavearc_file(const rh_sdat *s, uint32_t index, uint32_t *file_id);
int rh_sdat_player_info_get(const rh_sdat *s, uint32_t index, rh_sdat_player_info *out);
int rh_sdat_file(const rh_sdat *s, uint32_t file_id, const uint8_t **ptr, uint32_t *size);

/* SSEQ: locate the sequence data. */
int rh_sseq_data(const uint8_t *file, uint32_t size, const uint8_t **data, uint32_t *data_size);

/* SSAR: sequence archive. */
typedef struct rh_ssar_entry {
    uint32_t offset; /* into the shared sequence data */
    uint32_t bank;
    uint32_t volume;
    uint32_t channel_prio;
    uint32_t player_prio;
    uint32_t player;
} rh_ssar_entry;

int rh_ssar_open(const uint8_t *file, uint32_t size, const uint8_t **data, uint32_t *data_size,
                 uint32_t *count);
int rh_ssar_entry_get(const uint8_t *file, uint32_t size, uint32_t index, rh_ssar_entry *out);

#ifdef __cplusplus
}
#endif

#endif
