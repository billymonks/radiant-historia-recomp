/*
 * sdat2wav: list the contents of an SDAT archive, or render a sequence to WAV.
 *
 *   sdat2wav ARCHIVE.sdat --list
 *   sdat2wav ARCHIVE.sdat --seq ID|NAME out.wav [options]
 *   sdat2wav ARCHIVE.sdat --ssar ARC:INDEX out.wav [options]
 *
 * Options:
 *   --rate HZ     output rate (default 32728, the DS mixer rate)
 *   --loops N     stop after the sequence has looped N times (default 2)
 *   --fade S      fade-out length after the last loop (default 6)
 *   --max S       hard limit on the output length (default 600)
 *   --hold        sample-and-hold like the DS instead of linear interpolation
 */
#include "rh_audio/sdat.h"
#include "rh_audio/snd.h"
#include "wav.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *kind_names[] = { "SEQ", "SEQARC", "BANK", "WAVEARC",
                                    "PLAYER", "GROUP", "PLAYER2", "STRM" };

static const char *name_or(const char *n)
{
    return n ? n : "-";
}

static void list(const rh_sdat *s)
{
    uint32_t k, i, j;
    for (k = 0; k < RH_SDAT_KIND_COUNT; k++)
        printf("%-8s %u\n", kind_names[k], rh_sdat_count(s, (rh_sdat_kind)k));
    printf("files    %u\n\nSequences:\n", s->file_count);
    for (i = 0; i < rh_sdat_count(s, RH_SDAT_SEQ); i++) {
        rh_sdat_seq_info si;
        if (rh_sdat_seq_info_get(s, i, &si) != 0)
            continue;
        printf("  %4u %-32s file %4u bank %3u vol %3u cpr %3u ppr %3u player %u\n", i,
               name_or(rh_sdat_name(s, RH_SDAT_SEQ, i)), si.file_id, si.bank, si.volume,
               si.channel_prio, si.player_prio, si.player);
    }
    printf("\nSequence archives:\n");
    for (i = 0; i < rh_sdat_count(s, RH_SDAT_SEQARC); i++) {
        uint32_t fid, size, n;
        const uint8_t *file, *data;
        uint32_t dsize;
        if (rh_sdat_seqarc_file(s, i, &fid) != 0 || rh_sdat_file(s, fid, &file, &size) != 0)
            continue;
        if (rh_ssar_open(file, size, &data, &dsize, &n) != 0)
            continue;
        printf("  %4u %-32s file %4u, %u entries\n", i,
               name_or(rh_sdat_name(s, RH_SDAT_SEQARC, i)), fid, n);
        for (j = 0; j < n; j++) {
            rh_ssar_entry e;
            if (rh_ssar_entry_get(file, size, j, &e) != 0)
                continue;
            printf("       %4u %-32s bank %3u vol %3u player %u\n", j,
                   name_or(rh_sdat_seqarc_name(s, i, j)), e.bank, e.volume, e.player);
        }
    }
    printf("\nBanks:\n");
    for (i = 0; i < rh_sdat_count(s, RH_SDAT_BANK); i++) {
        rh_sdat_bank_info bi;
        if (rh_sdat_bank_info_get(s, i, &bi) != 0)
            continue;
        printf("  %4u %-32s file %4u wave arcs %d %d %d %d\n", i,
               name_or(rh_sdat_name(s, RH_SDAT_BANK, i)), bi.file_id, (int16_t)bi.wave_arc[0],
               (int16_t)bi.wave_arc[1], (int16_t)bi.wave_arc[2], (int16_t)bi.wave_arc[3]);
    }
    printf("\nWave archives:\n");
    for (i = 0; i < rh_sdat_count(s, RH_SDAT_WAVEARC); i++) {
        uint32_t fid;
        if (rh_sdat_wavearc_file(s, i, &fid) != 0)
            continue;
        printf("  %4u %-32s file %4u\n", i, name_or(rh_sdat_name(s, RH_SDAT_WAVEARC, i)), fid);
    }
    printf("\nPlayers:\n");
    for (i = 0; i < rh_sdat_count(s, RH_SDAT_PLAYER); i++) {
        rh_sdat_player_info pi;
        if (rh_sdat_player_info_get(s, i, &pi) != 0)
            continue;
        printf("  %4u %-32s max seqs %u channels %04X heap %u\n", i,
               name_or(rh_sdat_name(s, RH_SDAT_PLAYER, i)), pi.max_seqs, pi.channel_mask,
               pi.heap_size);
    }
}

static int load_bank(const rh_sdat *s, uint32_t index, rh_snd_bank *bank)
{
    rh_sdat_bank_info bi;
    int i;
    memset(bank, 0, sizeof(*bank));
    if (rh_sdat_bank_info_get(s, index, &bi) != 0 ||
        rh_sdat_file(s, bi.file_id, &bank->sbnk.data, &bank->sbnk.size) != 0) {
        fprintf(stderr, "sdat2wav: bank %u missing\n", index);
        return -1;
    }
    for (i = 0; i < 4; i++) {
        uint32_t fid;
        if (bi.wave_arc[i] == 0xFFFF)
            continue;
        if (rh_sdat_wavearc_file(s, bi.wave_arc[i], &fid) != 0 ||
            rh_sdat_file(s, fid, &bank->swar[i].data, &bank->swar[i].size) != 0)
            fprintf(stderr, "sdat2wav: wave archive %u missing\n", bi.wave_arc[i]);
    }
    return 0;
}

static int find_seq(const rh_sdat *s, const char *arg, uint32_t *index)
{
    uint32_t i, n = rh_sdat_count(s, RH_SDAT_SEQ);
    char *end;
    unsigned long v = strtoul(arg, &end, 0);
    if (*arg && !*end) {
        *index = (uint32_t)v;
        return v < n ? 0 : -1;
    }
    for (i = 0; i < n; i++) {
        const char *nm = rh_sdat_name(s, RH_SDAT_SEQ, i);
        if (nm && !strcmp(nm, arg)) {
            *index = i;
            return 0;
        }
    }
    return -1;
}

int main(int argc, char **argv)
{
    const char *path = NULL, *seq_arg = NULL, *ssar_arg = NULL, *out = NULL;
    int do_list = 0, hold = 0, loops = 2, i;
    double fade = 6.0, max_s = 600.0;
    uint32_t rate = 32728, size;
    uint8_t *buf;
    rh_sdat sdat;
    const uint8_t *seq_data = NULL;
    uint32_t seq_size = 0, seq_off = 0, bank_id, volume, cpr, player_no;
    rh_snd_bank bank;
    rh_sdat_player_info pinfo;
    static rh_snd snd;
    wav_writer w;
    int16_t pcm[2 * 1024];
    uint64_t total = 0, max_frames, fade_len, fade_pos = 0, tail = 0;
    int fading = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--list"))
            do_list = 1;
        else if (!strcmp(argv[i], "--seq") && i + 1 < argc)
            seq_arg = argv[++i];
        else if (!strcmp(argv[i], "--ssar") && i + 1 < argc)
            ssar_arg = argv[++i];
        else if (!strcmp(argv[i], "--rate") && i + 1 < argc)
            rate = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--loops") && i + 1 < argc)
            loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fade") && i + 1 < argc)
            fade = atof(argv[++i]);
        else if (!strcmp(argv[i], "--max") && i + 1 < argc)
            max_s = atof(argv[++i]);
        else if (!strcmp(argv[i], "--hold"))
            hold = 1;
        else if (argv[i][0] == '-') {
            fprintf(stderr, "sdat2wav: unknown option %s\n", argv[i]);
            return 2;
        } else if (!path)
            path = argv[i];
        else if (!out)
            out = argv[i];
    }
    if (!path || (!do_list && (!out || (!seq_arg && !ssar_arg)))) {
        fprintf(stderr, "usage: sdat2wav ARCHIVE.sdat --list\n"
                        "       sdat2wav ARCHIVE.sdat --seq ID|NAME out.wav [options]\n"
                        "       sdat2wav ARCHIVE.sdat --ssar ARC:INDEX out.wav [options]\n");
        return 2;
    }

    buf = load_file(path, &size);
    if (!buf || rh_sdat_open(&sdat, buf, size) != 0) {
        fprintf(stderr, "sdat2wav: %s is not a readable SDAT\n", path);
        free(buf);
        return 1;
    }
    if (do_list) {
        list(&sdat);
        free(buf);
        return 0;
    }

    if (seq_arg) {
        uint32_t idx, fsize;
        const uint8_t *file;
        rh_sdat_seq_info si;
        if (find_seq(&sdat, seq_arg, &idx) != 0 || rh_sdat_seq_info_get(&sdat, idx, &si) != 0 ||
            rh_sdat_file(&sdat, si.file_id, &file, &fsize) != 0 ||
            rh_sseq_data(file, fsize, &seq_data, &seq_size) != 0) {
            fprintf(stderr, "sdat2wav: sequence %s not found\n", seq_arg);
            goto fail;
        }
        bank_id = si.bank;
        volume = si.volume;
        cpr = si.channel_prio;
        player_no = si.player;
        printf("SEQ %u %s: bank %u vol %u player %u\n", idx,
               name_or(rh_sdat_name(&sdat, RH_SDAT_SEQ, idx)), bank_id, volume, player_no);
    } else {
        unsigned arc = 0, ent = 0;
        uint32_t fid, fsize, n;
        const uint8_t *file;
        rh_ssar_entry e;
        if (sscanf(ssar_arg, "%u:%u", &arc, &ent) != 2 || rh_sdat_seqarc_file(&sdat, arc, &fid) != 0 ||
            rh_sdat_file(&sdat, fid, &file, &fsize) != 0 ||
            rh_ssar_open(file, fsize, &seq_data, &seq_size, &n) != 0 ||
            rh_ssar_entry_get(file, fsize, ent, &e) != 0) {
            fprintf(stderr, "sdat2wav: sequence archive entry %s not found\n", ssar_arg);
            goto fail;
        }
        seq_off = e.offset;
        bank_id = e.bank;
        volume = e.volume;
        cpr = e.channel_prio;
        player_no = e.player;
        printf("SSAR %u:%u %s: bank %u vol %u player %u\n", arc, ent,
               name_or(rh_sdat_seqarc_name(&sdat, arc, ent)), bank_id, volume, player_no);
    }

    if (load_bank(&sdat, bank_id, &bank) != 0)
        goto fail;
    rh_snd_init(&snd, rate);
    snd.interpolate = hold ? 0 : 1;
    if (rh_snd_start_seq(&snd, 0, seq_data, seq_size, seq_off, &bank) != 0) {
        fprintf(stderr, "sdat2wav: cannot start sequence\n");
        goto fail;
    }
    rh_snd_set_player_volume(&snd, 0, (int)volume);
    rh_snd_set_player_prio(&snd, 0, (int)cpr);
    if (rh_sdat_player_info_get(&sdat, player_no, &pinfo) == 0 && pinfo.channel_mask != 0)
        rh_snd_set_player_channels(&snd, 0, (uint16_t)pinfo.channel_mask);

    if (wav_open(&w, out, rate, 2) != 0) {
        fprintf(stderr, "sdat2wav: cannot write %s\n", out);
        goto fail;
    }
    max_frames = (uint64_t)(max_s * rate);
    fade_len = (uint64_t)(fade * rate);
    while (total < max_frames) {
        int k, any = 0;
        rh_snd_render(&snd, pcm, 1024);
        if (!fading && loops > 0 && rh_snd_seq_active(&snd, 0) &&
            rh_snd_seq_loops(&snd, 0) >= (uint32_t)loops) {
            fading = 1;
            if (fade_len == 0)
                break;
        }
        if (fading) {
            for (k = 0; k < 1024; k++, fade_pos++) {
                double g = fade_pos >= fade_len ? 0.0 : 1.0 - (double)fade_pos / (double)fade_len;
                pcm[2 * k] = (int16_t)(pcm[2 * k] * g);
                pcm[2 * k + 1] = (int16_t)(pcm[2 * k + 1] * g);
            }
        }
        wav_write(&w, pcm, 1024);
        total += 1024;
        if (fading && fade_pos >= fade_len)
            break;
        if (!rh_snd_seq_active(&snd, 0)) {
            /* Sequence ended: let releases ring out, up to two seconds. */
            for (k = 0; k < RH_SND_CHANNELS; k++)
                any |= snd.ch[k].hw.active;
            tail += 1024;
            if (!any || tail >= 2u * rate)
                break;
        }
    }
    wav_close(&w);
    printf("wrote %s (%.2f s)%s\n", out, (double)w.frames / rate,
           total >= max_frames ? " [hit --max]" : "");
    free(buf);
    return 0;

fail:
    free(buf);
    return 1;
}
