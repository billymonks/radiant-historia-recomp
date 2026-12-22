# The Dreamcast port

The Dreamcast build runs the same translated game code and the same DS hardware model as the PC
version ([pc_runtime.md](pc_runtime.md)), under KallistiOS. What differs is the backend in
`port/dc`: the PowerVR draws the DS's 2D and 3D engines, the cartridge image stays on the disc,
and the SH-4's MMU puts the DS's main RAM at its own addresses. The game is shown in the tv
layout ([tv_layer.md](tv_layer.md)).

To build a disc, see [build_dreamcast.md](build_dreamcast.md); for the controls, the
[player's guide](../port/README.md#dreamcast).

| File in `port/dc` | What it does |
|---|---|
| `dc_main.c` | Entry point: finds the ROM, reads `rhdc_args.txt`, starts `port/rt/main.c` |
| `dc_platform.c` | Controller, sound stream, clock, video mode |
| `pvr_gpu.c` | The DS 2D and 3D engines on the PowerVR |
| `dc_mmu.c` | Main RAM and DTCM mapped at their DS addresses |
| `dc_flip.c` | When a finished picture goes on the screen |
| `dc_vmu.c` | The save and the settings on a memory card |
| `dc_menu.c`, `dc_hud.c`, `dc_testcard.c` | Boot menu, on-screen readout, PowerVR test card |
| `dc_sample.c` | Sampling profiler |
| `coverage.txt` | The game functions that are translated; the rest are interpreted |

## Building

`port/dc/dc.ps1` (`dc.sh` on Linux and macOS) runs a command in the toolchain container, by default
`make -f port/dc/Makefile -j16 cdi`. With `bash` as the command it opens a shell there. These go on
the `make` line:

| Option | Effect |
|---|---|
| `elf` in place of `cdi` | Build the program without a disc |
| `XBOX_BUTTONS=0` | Keep the DS's X and Y labels and positions |
| `BOOT_MENU=0` | Leave out the 240p menu |
| `RT_DIRECT=0` | Do not use the console's MMU (slower; see [Memory](#memory)) |
| `RHDC_ARGS="..."` | Put [switches](#switches) on the disc |
| `RHDC_FILES="..."` | Put more files on the disc |

`port/dc/flycast.ps1 60 10` runs the disc in Flycast for 60 seconds without a window, prints the
console's output and saves a picture every 10 seconds in `build/dc/screens`. It needs the image
`rhdc-flycast` (see [Measuring](#measuring)).

## Translated code

All of the game's code compiled for the SH-4 would not fit in 16 MB of RAM beside the DS's own
memory. `recomp.py --only port/dc/coverage.txt` therefore translates the functions the game has
been seen running, and the runtime interprets any other. An interpreted function works, but a
screen that leans on several of them is slow. The readout names the functions that were
interpreted.

To extend the list, make a trace build of `rh_pc` (`RH_RECOMP_TRACE=1` when translating), play
the part of the game in question with `RH_COVERAGE=FILE`, and add the new lines at the end of
`coverage.txt`. The order matters: the translated code is linked in the list's order, so a
function inserted in the middle moves everything after it in the instruction cache. Functions
with a tv layer hook or patch are always translated.

The code is compiled for size (`-Os`, `RT_SMALL`), as the SH-4's instruction cache is only 8 KB.
Some of the game's busiest functions have a replacement in the runtime, a "native", which the
translated function asks first. `NATIVE` in `tools/recomp/armgen.py` lists them. The library
routines are in `port/rt/natives_lib.c`, the 2D drawing in `natives_game.c` and the 3D model
commands in `g3d_interp.c`, which is active on the Dreamcast only. The PC's native check
([pc_runtime.md](pc_runtime.md#the-native-check)) compares each with the code it replaces.

## Memory

With `RT_DIRECT=1`, the default, `dc_mmu.c` maps 0x02000000 to 0x02FFFFFF (the DS's main RAM and
its mirrors, with the DTCM over it) at the same addresses. That takes about 46 of the 64 TLB
entries, all fixed, so there is no table to search. Translated ARM9 code then reads and writes
game memory with single SH-4 loads and stores and no test before them.

An access to anything else, such as a register, video memory or the ITCM, has no page there. It
raises an exception, and the handler decodes the instruction and has the normal bus accessor
make the access. Misaligned accesses go the same way. An exception costs several microseconds,
so the instructions known to reach such addresses are listed in `game_data/io_sites.txt` and
translated as accessor calls. A missing entry costs time, not correctness. On the
Dreamcast, `RH_MMULOG=1` prints each instruction that faulted. A PC build compiled with `RT_SITES`
from code translated under `RECOMP_SITES=1` records them in the file `RH_SITES` names, and
`tools/recomp/sites.py` merges that into the list. When a native is removed, record again: while
it stood in for the game's code, that code's accesses were never seen. The readout's `flt` should
stay at 0.

`RT_DIRECT=0` builds without this: every access goes through the accessors. An emulator that
does not raise the MMU's exceptions needs that build. At start the program makes two faulting
loads and prints how many were caught. Stock Flycast's recompiler catches one of the two, as it
does not fault on a misaligned load.

The Makefile also sets smaller limits than the PC's for the polygon lists, the tv layer's memory
and the software renderer's buffers, to leave room on the heap.

## Video

`port/hw` draws nothing in this build (`HW_GPU_EXTERNAL`). At the start of V-blank the 2D model
hands over the frame the DS would have shown, and later in the blanking period the geometry
engine hands over its polygon list. `pvr_gpu.c` converts both into PowerVR textures and
polygons:

- A text background is one paletted texture of its whole map, scrolled by texture coordinates.
  A sprite is a texture of its own. The PowerVR's palette memory holds the DS's four palettes.
- 3D textures become 16-bit textures, cached by their DS parameters. They are converted again
  only when a page of video memory they use has really changed, which is decided by a hash, as
  the game copies much of its video memory anew every frame.
- The layers are stacked by depth: those behind the 3D, the 3D itself, those in front.

The 3D is sorted by 1/w, which is what the PowerVR needs for correct perspective. The game also
draws name plates, speech balloons and battle panels as 3D polygons under an orthographic
projection, where 1/w says nothing. The geometry engine records the projection of each polygon,
and `list_depth` gives the orthographic ones the depth at which the world would have had their
DS depth. Flat polygons that share a depth are set one step apart (`depth_ties`), as the
PowerVR does not reliably find two such depths equal.

The geometry engine itself runs on the SH-4 in single precision, with a vertex transformed by
the `ftrv` instruction. Display lists that come again unchanged are replayed from their decoded
form, and runs of vertices whose bounding box lies outside the view are skipped. A frame that
would look like the last one is not sent to the PowerVR at all, and quads are trimmed to the
part of their texture that has something in it, to save fill.

A scene change can ask for several hundred thousand texels at once. They are then converted
over several frames with the last picture kept on the screen and the game waiting, so that the
music is served meanwhile. Textures drawn once before are recognised by their contents when a
load puts them in video memory again, and are converted ahead of the first picture.

The picture is 640x480 with the 3D projected at that size, or 320x240 if the player chooses 240p
in the boot menu. Textures the DS repeats (floors, walls) are filtered bilinearly; sprites, text
and 2D layers are not.

### Pacing

The game builds new 3D every second frame, with a long frame followed by a short one.
KallistiOS shows a picture at the first refresh after it is drawn, so the long frame's picture
would appear sometimes two refreshes after its frame began and sometimes three, and a steady
camera move would look uneven with no picture lost.

`dc_flip.c` takes the place of KallistiOS's V-blank handler and gives each picture a due
refresh: the one its frame began at plus a constant delay of one to three refreshes. A picture
ready earlier waits. The delay rises when two pictures within two seconds needed more, and falls
when for ten seconds none did. The frames themselves are timed by the display's refresh
(`PaceToRefresh`, `port/core/port.c`).

## Time

When a DS has too much to do, it shows a picture late but its sound hardware keeps time. The
governor in `port/rt/sched.c` gives the port the same behaviour. At each scanline it reads the
console's clock, and if the frame would end more than 25 ms after it is due, the ARM9 gets no
instructions for that line. The game slows down; the ARM7 and the mixer do not.

Two exceptions protect the music, which the game decodes on the ARM9: the ARM9 always gets at
least 3 ms of a frame, and it is not held while the decoder is overdue.

The two CPUs take turns of up to 2,048 cycles (`RT_SLICE`), where the PC uses 128, because each
turn costs two fiber switches.

## Reading the disc

The 128 MB cartridge image is read through a cache of 16 blocks of 32 KB (`port/rt/boot.c`). A
thread does the reading. In order of priority it fetches the block the game is waiting for, the
next two blocks of a stream such as the music, the second block of a file just opened, and then
a guess: `port/rt/rom_next.h` records which block tends to follow which, and the running game adds
to it. `tools/dc_romnext.py` makes that table from `RH_ROMTRACE` runs of the PC build.

A patched image is usually trimmed to the data it holds, and is read past its end as 0xFF, the
unwritten rest of the chip; `-DRT_ROM_TRIMMED` then masks an address to the chip and not to the
file. Its files sit elsewhere as well, so its table is `port/rt/rom_next_<code>.h`, which the
Makefile picks by the image's code. `dc_romnext.py --map USA.nds IMAGE.nds TRACE...` writes one
without playing the game through again, by mapping each block to whatever holds the same file or
`Data.bin` asset in the other image; traces of the image itself beat the mapping.

With that thread running, the game's does not block on the drive. A block that is not there makes the emulated card
look busy, so DS time goes on. `port/tv/system.c` checks larger reads before the game makes them
and lets the other threads, the music decoder above all, run until the data is there.

## Sound

The DS's 16 channels are mixed on the SH-4 at 32,768 Hz by the same mixer as on the PC
(`port/hw/sound.c`), and the AICA plays the result as one stereo stream at that rate. A thread of
its own feeds the stream, independently of the frame. The mixer's output is resampled by up to
0.5% to keep the queue at a constant level, as the DS's clock and the AICA's do not agree
exactly. The delay from mixer to speaker is about 120 ms.

## Saves

`dc_vmu.c` keeps the cartridge's 64 KB save chip as a run-length coded file, `RADHIST.SAV`, on a
memory card: 6 blocks for a new game, 131 at most. At boot the newest save on any card is read.
A thread writes the chip's contents back after the game has stopped changing them for about half a
second, and retries every few seconds if no card could take it. The texture filtering setting is
in a second file, `RADHIST.CFG` (2 blocks). There are no save states for the player.

## Code layout

Waiting for the caches takes a large part of every frame. They are small and direct mapped, so two
routines a multiple of 8 KB apart push each other out of the instruction cache each time they
alternate. The Makefile therefore writes its own linker script from KallistiOS's.

- Functions marked `RT_HOT` (`port/hw/hw.h`: memory accessors, the scheduler's turn, the
  geometry ports) share one section of at most 8 KB, so none of them can displace another. The
  build fails if the section grows past that.
- Variables marked `RT_HOTDATA` follow on a 16 KB boundary, clear of the hot code's constants in
  the data cache. The rest of the data also starts on such a boundary.
- Translated code comes first in the program, so that changing the runtime does not move it. The
  runtime starts at a fixed offset in the cache (`RH_RT_PAD`).
- Code for one kind of scene goes in a section after the rest (`RT_LATE`), and the sprite quads'
  at chosen offsets (`RT_SPRITE`; `RT_QUADB` and `RT_QUADC` in `port/hw/gpu3d.c`).

Two builds that differ by a few hundred bytes can differ by 0.3 ms a frame in one scene for this
reason alone. Treat a smaller gain than that as unproven until a second build shows it too. That
is why `-DRT_ROM_TRIMMED` is kept out of the USA build, which compiles the code it always has.
The Spanish translation's build is another layout, with an `RH_RT_PAD` of its own in the Makefile.

## Performance

A frame has 16.7 ms. These are the CPU's work in ms a frame (waits left out), measured in
the cache-timed Flycast described below:

| Scene | Work | Scene | Work |
|---|---|---|---|
| Field, indoors | 9.8 | Shop | 11.1 |
| Dialogue | 10.2 | Historia, gate | 11.8 |
| Town | 11.6 | Historia, people at the gate | 14.7 |
| Battle | 11.7 | Historia, node | 9.0 |
| Camp screen | 11.5 | Historia, story screen | 10.9 |
| World map | 13.3 | White Chronicle chart | 9.0 |

A console takes longer than this emulator: 12 to 18% in the three scenes compared on both (field,
town, battle), with a build from before direct memory access. The PowerVR's drawing runs beside
the CPU and is not in these figures.

## Measuring

Stock Flycast does not charge for cache misses, disc seeks or PowerVR fill, so its frame rates
are too high. The image in `port/dc/docker/flycast-cache` is Flycast 2.7 patched to time both
caches, with exact MMU behaviour. Build it once, on top of the stock image:

```
docker build -t rhdc-flycast port/dc/docker/flycast
docker build -t rhdc-flycast-cache port/dc/docker/flycast-cache
```

`bash port/dc/bench.sh LABEL SECONDS` builds the working tree, runs scenes side by side in that
emulator and prints a table with `tools/dc_bench.py`: frames a second, work, the long and the
short frames apart, and the time lost to each cache. It needs save states of `rh_pc` named
`build/dcscenes/scene1.state` and so on (`BENCH_SCENES="1 2 3"` picks them; make them with
`--save-state-at FRAME FILE`).
`BENCH_ARGS` adds switches. To compare the cost of two builds, pass `RH_GOV=0 RH_NODROP=1`, or
the governor hides part of it. `tools/dc_measure/bench_clean.sh` does the same on a clean
snapshot of a commit, with the `rhdc-toolchain` image.

Add `RH_SAMPLE=300,500 RH_MISSMAP=1` and run for 200 seconds to get a profile and a map of the
cache misses. `tools/dc_profile.py` names the functions in the first, `tools/dc_missmap.py` those
in the second, and `tools/dc_measure/parts.py` sums a profile by source file. Use the
`LABEL-syms.txt` written by the same run.

`tools/dc_flips.py LOG` reports how even the motion is, from a run with `RH_FLIPLOG=FRAME,COUNT`.
It compares, for each two pictures with new 3D, the refreshes between them with the game's frames
between them. Leave `RH_HUD_LOG` off for these runs, as its printing delays frames.

On a console, both triggers + B shows the readout, updated every 60 frames; pressing it again also
times the two CPUs, and a third time hides it.

| Line | Contents |
|---|---|
| `fps` | Frames a second, work, longest frame, wait for the next frame (`idle`), wait for the PowerVR |
| `hand-over` | Converting the 2D and the 3D, drawing, queueing sound |
| `pvr render` | The PowerVR's own time, 3D polygons, unchanged frames, the flip delay and the pictures later than it |
| `stall ms` | Time lost to instruction cache, data cache and branches; faults taken by the MMU handler |
| `disc` | Blocks read and their time, interpreted calls, free RAM and texture memory |
| `worst frame` | The longest frame by part |
| `silence` | Sound samples missing, cut or late, pictures dropped, lines the ARM9 was held, longest gap in the music decoder |
| `untranslated` | Addresses of interpreted functions, for `coverage.txt` |

## Switches

`RHDC_ARGS="..."` on the `make` line puts `rhdc_args.txt` on the disc. Words of the form
`NAME=VALUE` become environment variables; the rest are `rh_pc` options such as
`--script /cd/FILE` or `--run-frames N`. A disc without that file turns the serial console off, as
KallistiOS waits 87 microseconds for each character even with no cable attached.

| Switch | Effect |
|---|---|
| `RH_SCENE=N` | Start from `sceneN.state` on the disc |
| `RH_HUD=1`, `2` | Readout from the start; `2` times the CPUs |
| `RH_HUD_LOG=1`, `2` | Print the readout to the console; `2` adds the long and short frames |
| `RH_TRACE=1`, `2` | The renderer's counts every 30 frames, and how many screens' worth each list fills; `2` names the largest polygons |
| `RH_240P=1`, `RH_PVR_FILTER=0` | 320x240; texture filtering off |
| `RH_TESTCARD=1` | The PowerVR test card |
| `RH_GOV=0`, `RH_GOV=N` | Governor off, or its slack in ms |
| `RH_NODROP=1`, `RH_NOSKIP=1` | Send late pictures, or unchanged ones, all the same |
| `RH_FLIPGATE=0`, `RH_PACE=clock` | Show pictures as soon as they are ready; time frames by the clock |
| `RH_EVENTCAM=0` | Historia's camera in the game's own coarse steps |
| `RH_FILL=0` | Do not trim or fold polygons to save fill |
| `RH_SEEK=MS` | A delay for each disc read that does not follow the last, as a real drive seeks |
| `RH_NO_READAHEAD=1`, `RH_AHEAD2=0`, `RH_NEXT=0` | No reader thread; no second block; no guesses |
| `RH_WAITLOG=1`, `RH_AUDLOG=1`, `RH_TEXLOG=1` | Log waits for the disc and the music decoder; faults in the sound stream; large texture conversions |
| `RH_BURN_US=N` | Waste N microseconds every frame, to bring an emulator nearer a console |
| `RH_SAMPLE_OUT=FILE` | Write the profile to a file (`/sd/...`) and not the console |

Emulator runs from a saved scene skip the boot and the slow drive. Before giving out a disc, boot
it from the start, and check changes to loading or sound with `RH_SEEK=150 RH_WAITLOG=1`.

## Known limits

- These parts of the DS video hardware are not drawn: affine and extended backgrounds other than
  direct color bitmaps, windows (apart from cutting sprites), mosaic, display capture, display
  modes 2 and 3, and the 3D engine's shadow polygons, fog, edge marking, toon shading and clear
  image.
- There is no touch input. The DS's touch sampling is switched off.
- Screens whose functions are missing from `coverage.txt` run slowly.
- The scene before the first visit to Historia, with several hundred light effects, takes 15.7 ms
  a frame in the emulator, and Historia with people around takes 14.7 ms. A console is slower than
  the emulator, so both may drop below full speed there.
- Textures seen for the first time since power-on are converted when first drawn, so the first
  visit to a place holds its first picture a little longer than later visits.
