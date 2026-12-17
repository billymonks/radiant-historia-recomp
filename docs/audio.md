# Audio

The game has two kinds of sound. [`port/audio/`](../port/audio) is a standalone library that reads
both, with command-line tools that convert them to WAV:

| What | Files | DS library | Code |
|---|---|---|---|
| Music | `Snd/01.adx` – `Snd/24.adx` (streamed) | CRI ADX (ADXT 11.01.01) | `rh_adx` decoder |
| Sound effects | `Snd/sound_data.sdat` | NitroSDK SND + NNS sound archive | `rh_sdat` reader + `rh_snd` engine |

`rh_pc` and the Dreamcast build do not use this library. They run the game's own sound code,
translated, over a model of the DS's sound channels (`port/hw/sound.c`,
[pc_runtime.md](pc_runtime.md#sound)). This page describes the formats and the library.

The code is plain C99, with no platform headers in the core. Every multi-byte read goes through
`rh_audio/bytes.h`, so it never does an unaligned or host-endian load.

## Building

```sh
cmake -S port/audio -B build/audio
cmake --build build/audio --config Release
ctest --test-dir build/audio -C Release      # snd_selftest
```

The directory also works as a sub-project (`add_subdirectory(port/audio)`), which gives the
`rh_audio` static library. Set `RH_AUDIO_TOOLS=OFF` / `RH_AUDIO_TESTS=OFF` to skip the CLIs and the
test. Link `libm` (CMake does this for non-MSVC builds).

```sh
adx2wav [--loops N] [--fade S] [--no-loop] [--info] in.adx out.wav
sdat2wav sound_data.sdat --list
sdat2wav sound_data.sdat --ssar ARC:INDEX out.wav [--rate HZ] [--loops N] [--fade S] [--max S] [--hold]
sdat2wav sound_data.sdat --seq ID|NAME out.wav ...   # for archives with standalone SSEQs
```

Rendered audio is game data, so never commit it.

## CRI ADX (`Snd/*.adx`)

All 24 tracks share the same format: stereo, 16364 Hz, 4-bit ADX (encoding 3), 18-byte frames,
header version 4, high-pass cutoff 500 Hz, no encryption. Every track except `21.adx` loops. The
loop points fall on frame boundaries and often on round times (for example `01.adx` loops from
60.00 s to 138.00 s). `21.adx`, 265 s long, does not loop.

Header (big-endian):

| Off | Size | Field |
|---|---|---|
| 0x00 | 2 | `0x8000` |
| 0x02 | 2 | copyright offset; frame data starts at this value + 4, right after `(c)CRI` |
| 0x04 | 1 | encoding (3 = standard ADX) |
| 0x05 | 1 | frame size per channel (18) |
| 0x06 | 1 | bits per sample (4) |
| 0x07 | 1 | channels |
| 0x08 | 4 | sample rate |
| 0x0C | 4 | total samples |
| 0x10 | 2 | high-pass cutoff (Hz) |
| 0x12 | 1 | version (3 or 4) |
| 0x13 | 1 | flags (non-zero = encrypted; not used here) |
| v3 0x18 / v4 0x24 | 4 | loop enabled |
| +0x04 | 4 | loop start sample |
| +0x08 | 4 | loop start byte |
| +0x0C | 4 | loop end sample |
| +0x10 | 4 | loop end byte |

Version 4 inserts 12 bytes of history space before the loop block. Version 4 files without the
loop block are allowed (`21.adx`: the copyright string then starts at 0x22).

Frames are interleaved by channel. Each 18-byte frame is a 16-bit scale followed by 32 signed
nibbles (high nibble first). A scale with bit 15 set marks the end of the stream. Decoding:

```
c      = (sqrt2 - cos(2*pi*cutoff/rate)), solved as in adx.c
coef1  = round(c * 8192)          coef2 = round(-c*c * 4096)
sample = nibble * scale + ((coef1*hist1 + coef2*hist2) >> 12), clamped to 16 bits
```

All 24 tracks decode bit-exact against FFmpeg's ADX decoder, which pads the last frame where this
one stops at the header's sample count. A variant described elsewhere adds 1 to the scale and
truncates the coefficients; it does not match.

**Loops.** When playback reaches the loop end, the decoder jumps to the loop start and keeps the
prediction history. The output converges with a linear decode within one frame (32 samples), and the
step at the seam is smaller than if the history were reset.

**API.** `rh_adx_open()` takes a positional read callback, `read(user, offset, buf, size)`, so a
platform layer can stream from disc (GD-ROM on Dreamcast) without loading the whole track.
`rh_adx_decode()` returns interleaved `int16_t` sample frames. `loop_enabled` and `loop_count` let
the caller decide when to stop looping.

## SDAT (`Snd/sound_data.sdat`)

Contents, as listed by `sdat2wav --list`:

- no standalone sequences (SSEQ) and no streams (STRM), as all music is ADX;
- one sequence archive (SSAR), `SA_SE`, with 155 entries named `se001` to `se155`, where entry *n*
  uses bank *n*, volume 127, player 0;
- 155 banks (`BANK_*`) and 155 wave archives (`WAVE_SE001`...), one each per effect;
- one player, with at most 10 sequences and channel mask 0 (any channel).

Every wave is IMA-ADPCM, mostly at 22050 Hz (timer 759). Of the 154 single-sample banks, 128
samples are one-shot and 26 are looped. The remaining bank is a five-wave drum kit. The 155
entries share only 14 sequence bodies. Most entries are *play program 0 at key 60 and wait for the
note to end*, so the length of the effect is the length of its sample. Looped samples play until
the game stops them. A few entries are short jingles (for example se014, seven overlapping notes at
tempo 95) or self-looping patterns (se046, se154; se090 is a 10-note drum-kit loop at tempo 60).

### Container layout (little-endian)

Every Nitro sound file starts with a 16-byte header (magic, BOM `FF FE`, version, file size,
header size, block count) followed by blocks with an 8-byte header (magic, size).

**SDAT:** the block table at 0x10 holds (offset, size) pairs for SYMB, INFO, FAT and FILE.

**SYMB / INFO:** after the 8-byte block header come eight u32 offsets (relative to the block) for
SEQ, SEQARC, BANK, WAVEARC, PLAYER, GROUP, PLAYER2 and STRM. Each points to a `u32 count` followed
by `count` u32 offsets, with 0 meaning empty. In SYMB these offsets point to NUL-terminated names.
The SEQARC table holds (name, sub-table) pairs, and the sub-table names the archive's entries.

| INFO record | Layout |
|---|---|
| SEQ | u16 file, u16 –, u16 bank, u8 volume, u8 channel prio, u8 player prio, u8 player |
| SEQARC | u16 file, u16 – |
| BANK | u16 file, u16 –, u16 wave archive[4] (`0xFFFF` = unused) |
| WAVEARC | u32: low 24 bits file, top byte load flags |
| PLAYER | u8 max sequences, u8 –, u16 channel mask, u32 heap size |

**FAT:** `u32 count`, then 16-byte entries: u32 absolute offset, u32 size, 8 bytes reserved.

**SSEQ:** DATA block at 0x10. The u32 at 0x18 is the offset of the sequence data, and all jump
targets are relative to it.

**SSAR:** DATA block, u32 data offset at 0x18, u32 count at 0x1C, then 12-byte records:
u32 offset into the shared data (`0xFFFFFFFF` = empty), u16 bank, u8 volume, u8 channel prio,
u8 player prio, u8 player, 2 bytes padding.

**SBNK:** u32 instrument count at 0x38, then one u32 per program. The low byte of that u32 is
the type and the upper 24 bits are the offset from the file start. Types:

| Type | Meaning | Data |
|---|---|---|
| 1 | PCM | 10-byte note definition |
| 2 | PSG square | same; `wave[0]` = duty 0–7 |
| 3 | noise | same |
| 4 | direct PCM | raw pointer (only works on the DS; not used) |
| 16 | drum set | u8 low key, u8 high key, then 12-byte entries (u16 type + definition) per key |
| 17 | key split | u8 upper key[8], then one 12-byte entry per region in use |

Note definition: u16 wave, u16 wave-archive slot (0–3), u8 root key, u8 attack, u8 decay,
u8 sustain, u8 release, u8 pan.

**SWAR:** u32 wave count at 0x38, u32 offsets (from the file start) at 0x3C. Each wave is a 12-byte
header followed by its samples: u8 format (0 PCM8, 1 PCM16, 2 IMA-ADPCM), u8 loop, u16 rate,
u16 timer (= 16756991 / rate, the channel period), u16 loop start in words, u32 length after the
loop start in words. ADPCM data starts with a word holding the initial sample (s16) and step
index, and that word counts towards the loop start.

### Sequence commands

Notes `0x00–0x7F`: key, u8 velocity, varlen length. In note-wait mode (the default) the length is
also the wait, and length 0 waits until the note has finished. Others:

| Cmd | Args | | Cmd | Args | |
|---|---|---|---|---|---|
| 80 | varlen | wait | C9 | u8 | portamento from key |
| 81 | varlen | program | CA–CD | u8 | LFO depth / speed / target / range |
| 93 | u8, u24 | open track | CE / CF | u8 | portamento on / time |
| 94 / 95 | u24 | jump / call | D0–D3 | u8 | attack / decay / sustain / release override |
| A0 | cmd… | next arg is random (s16 min, s16 max) | D4 / FC | u8 / – | loop start (count) / end |
| A1 | cmd… | next arg is a variable | D5 | u8 | expression |
| A2 | cmd… | run only if the compare flag is set | D7 | u8 | mute mode |
| B0–BD | u8 var, s16 | set/add/sub/mul/div/shift/rand, compare | E0 | s16 | LFO delay |
| C0–C2 | u8 | pan / volume / player volume | E1 | u16 | tempo |
| C3 / C4 / C5 | s8/s8/u8 | transpose / bend / bend range | E3 | s16 | sweep pitch |
| C6 / C7 / C8 | u8 | priority / note-wait / tie | FD / FE / FF | – / u16 / – | return / track mask / end |

### Engine model (`rh_snd`)

The engine follows the timing of the DS sound driver, as envelope speeds, LFOs and channel
stealing are all tied to the driver's update rate.

| Part | Model |
|---|---|
| Update rate | Once every 2728 × 64 ARM7 cycles (about 5.2 ms, 191.97 Hz). Each update does the following, in order: push the previous update's register values to the channels, step the sequencers, then compute new channel volume, pitch and pan. So a note starts one update (about 115 output samples) after its command. |
| Tempo | Each update adds `tempo × ratio / 256` to a counter and runs one tick per 240. That works out to 48 ticks per beat. |
| Volume | Is kept in tenths of a dB. The sum of velocity, track volume, expression, player volume (all through the `200·log10(x/127)` table), envelope, fader and volume LFO becomes a 7-bit channel volume plus a divider (÷1, ÷2, ÷4, ÷16 below −6, −12 and −24 dB). |
| Envelope | Attack multiplies the attenuation by a rate each update. Decay and release subtract a rate down to the sustain level or to silence (−72.3 dB), and the channel stops when release reaches silence. |
| Pitch | Is in 1/64 semitones: `(key − root)·64` + bend·range + sweep/portamento + LFO. It scales the wave's timer through a 768-step-per-octave table. |
| Channels | 16. PSG square runs only on channels 8–13 and noise only on 14–15. Allocation follows the driver's order (4, 5, 6, 7, 2, 0, 3, 1, 8, …) and steals the lowest-priority, quietest channel. |
| Mixer | Each channel advances at `16756991 / timer` samples per second. PCM8 is `s8 << 8`, PCM16 is read as-is, ADPCM is the DS variant (clamped to ±0x7FFF, with predictor and index restored at the loop start), PSG is an 8-step duty wave, and noise is the 15-bit LFSR (taps `0x6000`). Each channel gets `vol/128 >> div`, then pan `(128−p)/128` and `p/128`, then master 127/128. `interpolate = 1` (the default) adds linear interpolation; `--hold` gives the DS's sample-and-hold. |

`snd_selftest` builds a synthetic bank and checks the pitch, peak level and release of the PCM16,
PCM8, PSG and noise channels. Single effects match an independent IMA-ADPCM decode bit for bit, and
all 155 entries render. The output has not been compared with a DS or an emulator.

The library has nothing from the layer above the driver: player heaps, fades, sound handles and
the limit of 10 sequences are left to the caller. Direct-PCM instruments (type 4) need a raw DS
pointer and are skipped; the archive has none. Right shifts of negative values are taken to be
arithmetic, as they are in GCC, Clang and MSVC.

### Using the engine

```c
rh_snd snd;                       /* about 7 KB, no heap allocation */
rh_snd_init(&snd, 48000);         /* output rate */
rh_snd_start_seq(&snd, player, data, size, entry.offset, &bank);
rh_snd_set_player_volume(&snd, player, entry.volume);
rh_snd_set_player_prio(&snd, player, entry.channel_prio);
/* audio callback: */
rh_snd_render(&snd, stereo_s16, frames);
```

`rh_snd_bank` points at the SBNK and up to four SWARs, which stay owned by the caller. Each of the
16 players can run one sequence. For several effects at once, use one player per voice. All calls
must come from one thread, or be made under the caller's lock.
