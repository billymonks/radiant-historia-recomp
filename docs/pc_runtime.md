# The PC runtime

The machine code of both DS processors is translated to C from the player's own ROM, and that C
runs on a model of the DS hardware. The Dreamcast build uses the same translated code and the
same model with another backend ([dreamcast.md](dreamcast.md)).

```
ROM          ---> tools/recomp/recomp.py ---> build/recomp/*.c   (generated, never committed)
game_data/   -----------^   function list, tv layer places, patched images covered

port/rt/                  CPU runtime, memory map, core I/O, scheduler, boot, BIOS calls
port/hw/                  VRAM, 2D engines, 3D engine, sound, SPI, real-time clock, save chip
port/tv/                  the single-screen layout, asked by the translated code
port/core/, port/sdl2/    window, screen layouts, input, audio output, GPU renderers
```

Source folders, the launcher, the settings file and the tests are described in
[port_internals.md](port_internals.md).

## Building for development

[build_pc.md](build_pc.md) has the normal build, which needs no ROM: the program translates and
compiles the game's code itself on first start ([build_from_rom.md](build_from_rom.md)).

For work on the translator or the runtime, link the translated code in instead. Put your ROM at
`baserom.nds` in the repository's root. The resulting program contains code from the game, so do
not pass it on.

```powershell
python tools/recomp/recomp.py
```
```powershell
cmake -S port -B build/port
```
```powershell
cmake --build build/port --config Release --target rh_pc --parallel
```
```powershell
build/port/Release/rh_pc.exe --rom baserom.nds
```

`--rom FILE` skips the launcher. `--save FILE` names the save file and `--help` lists the display
options.

## Translation

**Functions.** The ARM9's functions come from `game_data/funcs9.txt` (address, ARM or Thumb,
size). The ARM7's are found by following the code from its entry points, then by trying
pointer-like words that decode cleanly. Each guest function becomes one C function. Literal-pool
loads are folded to constants, and the compiler's switch tables are recognised.

**Patched images.** A ROM whose code is not the USA dump's is translated only if
`game_data/variants.txt` has a block for it. Its `range` lines name code outside a function's
[address, address + size) that belongs to it: a detour, which a patch branches to in free space
and back from. That code is translated into the same C function, so the function's labels, its tv
layer patches and its flags still hold. The rest is translated as the USA dump is.

**Control flow.** A translated function returns the address it finally branched to, and its
caller compares that with the return address it expects. If they differ, the caller looks for the
address among its own labels and the function table, and otherwise passes it to its own caller.
Returns, tail calls, computed jumps and thread switches all follow this one rule.

**Time.** Every basic block subtracts its instruction count from a budget. At loop back-edges and
function entries the code checks the budget and, when it has run out, gives control to the
scheduler, which may deliver an interrupt.

**Interpreter.** Code reached through a pointer that the analysis missed is interpreted
(`port/rt/interp.c`) and its address is appended to `rh_untranslated.txt`. `RH_INTERP=9` or
`RH_INTERP=7` runs a whole CPU that way as a test, much more slowly.

**Code not translated.** BIOS calls are C functions (`port/rt/cpu.c`). The ROM's copy-protection
overlay is encrypted, so its checks are replaced (`port/rt/hle.c`). For some busy routines the
runtime has its own version, a native, which the translated function asks first. The tv layer is
asked in the same way, at the places in `game_data/hooks.txt` ([tv_layer.md](tv_layer.md)).

## Scheduler and threads

`port/rt/sched.c` keeps one clock, in ARM7 cycles. The two CPUs take turns of up to 128 cycles,
the ARM9 at two instructions a cycle and the ARM7 at one. Display lines and timers advance with
the clock, and time in which both CPUs are halted is skipped. At the end of a frame the picture
goes to the screen and the host waits for the next one, at 59.83 Hz by default.

Each guest thread runs on its own host fiber. When the game's OS switches context, the runtime
switches to the fiber parked at the matching stack pointer, or makes one for a new thread.

## Memory

Main RAM is one 4 MB block, and the inline accessors in `port/rt/rt.h` handle it directly. VRAM,
palettes, WRAM and registers go through `port/rt/bus.c`, and registers on to `port/rt/io.c` or the
hardware model. The bus marks each VRAM page that is written, so that the renderers know which
textures to look at again.

Two address ranges exist only in the port: a small memory for the tv layer at `TV_MODULE_BASE`
and its registers at `TV_PORT_BASE` (`port/include/tv_port.h`).

## Sound

The mixer (`port/hw/sound.c`) models the DS's 16 channels. The game decodes its ADX music on the
ARM9 and plays it as 16-bit PCM on channels 4 to 7, while sound effects are ADPCM on the others.
The mixer sums the two groups separately, which is how music and effects get their own volumes.
[audio.md](audio.md) describes the formats.

## Renderers

The geometry engine (`port/hw/gpu3d.c`) is shared. It transforms, culls and clips as the DS does
and produces a polygon list, which one of these draws:

| `renderer` | Code | Notes |
|---|---|---|
| `opengl` | `port/sdl2/gl_gpu.c` | OpenGL 3.3, the default |
| `vulkan` | `vk_gpu.c` over `vk_core.c` | Vulkan 1.3 |
| `direct3d` | `vk_gpu.c` over `dx_core.cpp` | Direct3D 11, Windows, feature level 10.0 (10.1 for MSAA) |
| `software` | `port/hw/gpu3d.c` | The DS rasterizer on the CPU, one thread per core up to 16 |

If a renderer cannot start, the next of OpenGL, Direct3D and Vulkan is tried, then software. The
settings are listed in [port_internals.md](port_internals.md#the-settings-file-rh_portini); on the
command line they take the same names with dashes.

**Hardware renderers.** At line 214 of a frame the polygon list goes to the backend (`HwAccel`,
`port/hw/hw.h`), which draws it at an internal scale with the DS's rules for textures, alpha,
polygon IDs, toon shading, fog, edge marking and depth. The 2D engines still run on the CPU at the
DS's resolution. For each pixel they record its color without the 3D and how the 3D is to be
blended into it, and a compose shader applies those records to the 3D picture. The 2D therefore
stays pixel art, with the DS's own blending, over 3D at full resolution. Textures are decoded once
and looked at again only when their VRAM pages are written.

The Vulkan renderer uses the OpenGL one's shaders, compiled to SPIR-V by `tools/vk_shaders.py`,
which also turns them into Direct3D bytecode. Its output is kept in the repository, so a normal
build does not need the shader compilers. What the renderers share, such as batching and texture
decoding, is in `gpu_shared.c`.

**Precision.** By default the PC keeps the position and projection matrices in double precision
beside the DS's fixed-point ones and lets vertices fall between pixels, which removes the wobble
of slow camera moves (`hw_precise_geom`). The game still reads the DS's values. `ds_rounding = 1`
turns this off.

**Guard band.** A polygon cut at the sides of the view is drawn as a fan of triangles, which maps
the texture of a quad whose corners are not in one plane differently from the DS's scanlines. The
cut moves with the camera, so ground at the edge of the frame warps while it moves. A hardware
renderer cuts at the frame's edges anyway, so by default the sides are left to it
(`hw_guard_band`), as the Dreamcast leaves them to the PowerVR. Still cut by the engine: the near
and far planes, a viewport smaller than the frame, and polygons more than 2048 viewport pixels
outside. The software renderer always cuts. `guard_band = 0` turns this off.

**Texture filter.** `texture_filter = 1` filters only textures that the DS repeats in S or T, which
are floors, walls and ground. Sprites, portraits and text drawn as 3D are clamped and stay sharp.
The Dreamcast uses the same rule. `2` filters every 3D texture.

**Anti-aliasing.** MSAA draws the list into a multisampled target. The resolve pass gives each
pixel its color and a coverage, and the compose shader uses the coverage to lay the 3D's edges
over the 2D. FXAA runs on the resolved 3D picture.

**FSR.** The 3D is drawn at a smaller scale and enlarged, and the 2D is left alone. FSR 1 works
with every hardware renderer. With Vulkan on Windows and AMD's libraries beside the program,
`vk_fsr.cpp` uses FSR 4 or 3.1 instead, whichever the library picks for the graphics chip. Those
gather detail over several pictures, so they are given each pixel's motion, and they take the
place of MSAA and FXAA.

**Differences from the DS.** Shadow polygons are not drawn by the hardware renderers (the game
uses none), and the DS's own edge anti-aliasing is drawn by neither kind. Colors are interpolated
in floating point, so many 3D pixels differ from the software renderer's by one step. When the
game captures the 3D picture, it is read back from the GPU each frame. The events in Historia
capture too, but the single-screen picture does not show the result, so that capture is skipped.

## Frame rate

The game draws new 3D in every other DS frame. With `frame_rate` set, the hardware renderers draw
the 3D again in between, with each polygon part of the way from its place in the list before to
its place in the last one.

The geometry engine keeps the polygons of both lists as they were before projection. A polygon is
found again by its model-space vertices, texture and texture coordinates, which do not change
when a model moves. Matching goes object by object: polygons drawn under one matrix form an
object, and the objects of the two lists are paired by the nearest origin, so that the parts of
two identical enemies are not confused. A polygon that is not found, such as a sprite whose
animation changed, moves with its object. A new object is drawn where it is.

Some pictures are shown as the game made them: after a camera cut or scene change (few polygons
found, or most of them far away), when more than four DS frames lie between two lists, and when
the DS layouts show 3D on both screens in alternate frames.

Flat polygons without perspective, which menus use for panels and cursors under 2D text, are not
moved, or they would drift away from their text. In battle they are, because the battle draws its
characters that way. A piece of the battle's HUD that has the place of one of the same shape, such as a
row of the item list when the cursor moves, stays there.

The interpolated 3D lags the 2D by at most two DS frames. Above 60 a second, pictures are shown
between DS frames, at each refresh with vsync or at each tick of a clock without it
(`PresentBetween`, `port/core/port.c`). The game itself runs the same at any frame rate.
`port/tests/check_framerate.py` compares the pictures of a run with interpolation against the
game's own.

## Save states

A save state is the whole emulated machine between two frames. `--save-state-at FRAME FILE` saves
one (up to eight in a run) and `--load-state FILE` starts from one. The frame counter continues
from the saved frame, so input scripts and the other frame options keep their absolute numbers.
With the same script and `RH_FIXED_TIME`, a run from a state gives the same frames as the run that
saved it.

In the window, F5 saves and F7 loads the quick slot, and the pause menu has ten slots and the
autosaves (`port/frontend/states.c`). An autosave is made when the battle HUD has been up for 60
frames, or the field has shown a new map for 60 frames.

A state holds all memories, both 2D engines and the 3D engine with their last pictures, timers,
DMA, the card, sound channels, the clock, both CPUs, the guest threads and the save chip's
contents. It takes about 6 MB. Loading one replaces the save chip in memory; the save file itself
changes when the game next writes to it. The renderer and the tv layer's variables are not part of
a state. Each block records its size, and a state from a build with other structures is refused.
If loading fails, the machine is put back as it was.

A state loads only with the ROM that made it, told by the header checksum in the copy of the
header that main RAM holds. The menu marks the others, F5 does not save over them, and
`autosave_max` counts each ROM's autosaves on their own.

### Threads

A fiber's stack holds host addresses and cannot be written to a file. It does not need to be: a
translated function keeps all guest state in `Cpu` and guest memory, and the guest's own stack
says where every frame continues. A state therefore stores, for each thread, only the guest
address it continues at and what it was waiting for.

A state can be taken only while every thread is parked at such a point, and not inside an
interrupt handler, a BIOS callback or interpreted code. If one is, the request waits for the next
frame.

On loading, each fiber starts empty, finishes its wait and then returns into guest code. With no
host caller to return to, `resume_at()` (`port/rt/cpu.c`) calls the function that contains the
address and has it jump to the label there. The translator puts a label at every address where
the runtime may have had control.

`port/tests/check_savestate.py` checks this by comparing runs from saved states with the original
run. Configure with `-DRH_TEST_ROM=<ROM>` to have CTest run it as `savestate_replay`.

```powershell
python port/tests/check_savestate.py build/port/Release/rh_pc.exe baserom.nds
```

## The native check

The native check runs a native and the translated code it stands in for on the same call, and
compares the results (`port/rt/native_check.c`). It needs a build of its own, with the translated
code linked in:

```powershell
cmake -S port -B build/port_check -DRH_NATIVE_CHECK=ON
```
```powershell
cmake --build build/port_check --config Release --target rh_pc --parallel
```

`RH_NATIVE_CHECK` names the natives to check, or `all`. The names are those in `RT_NCHK_LIST` in
`port/rt/rt.h`. Without the variable the program runs as usual.

```powershell
$env:RH_NATIVE_CHECK = "rt_quad_draw,rt_glyph_draw"
build/port_check/Release/rh_pc.exe --rom baserom.nds --load-state scene1.state --run-frames 14300 --fast 1
```

For each call the check saves the registers, main RAM, the DTCM and the geometry engine. It runs
the translated code, records the outcome, restores the saved state and runs the native. The game
then continues from the translated code's result, so a faulty native does not disturb the rest
of the run. Both runs get a budget large enough not to be interrupted by the scheduler. A call
that switches threads anyway is counted as skipped.

Compared are the return address, r4 to r11 and sp, r0 if the function returns a value, main RAM
and the DTCM except for dead stack, and the geometry commands in order. Registers that a callee
may change (r1 to r3, r12, lr, flags) are counted separately as "scratch". I/O registers and
video memory are not compared.

| Variable | Effect |
|---|---|
| `RH_NATIVE_CHECK_EVERY=N` | Check one call in N |
| `RH_NATIVE_CHECK_SHOW=N` | Print the first N mismatches of each native (default 3) |
| `RH_NATIVE_CHECK_DUMP=PREFIX` | Write both command lists of a native's first mismatch to files |
| `RH_NATIVE_CHECK_STRICT=1` | Treat scratch differences as mismatches |

Two natives differ from the game's code on purpose and are reported: `rt_quad_draw` sends no
vertices for a quad outside the view, and `rt_native_g3d_sbc` skips a model that the tv layout has
hidden.

## Running without a player

| Option | Effect |
|---|---|
| `--run-frames N`, `--fast 1` | Stop at frame N; run without waiting between frames |
| `--script FILE` | Lines `FIRST LAST keys...` hold buttons (`a b x y l r start select up down left right`) or `touch X Y` between two frames |
| `--record FILE` | Write the run's inputs as such a script |
| `--shot PREFIX`, `--shot-every N`, `--shot-from F` | Save screenshots |
| `--bot SEED`, `--bot-from F`, `--bot-until F` | Play with random input, and attack in battle, between two frames; the script has the rest |
| `--bot-explore 1` | The bot heads for parts of a map it has not visited |

A run is reproducible if the clock is pinned with `RH_FIXED_TIME=<unix seconds>`, as the game
reads the real-time clock. `port/tests/scripts` has scripts for a new game, the first battle
(`first_battle_recorded.txt`, with `RH_FIXED_TIME=1764644400` and a fresh save) and a shop.

To check a change that should not alter the game, run it against the previous build with the same
script or bot seed, and compare the screenshots, the sound (`RH_SNDRAW`), main RAM (`RH_RAMDUMP`)
and the instruction counts printed by `RH_TRACE=1`.

## Debugging switches

These are environment variables. A fatal error writes `rh_crash.txt` in the current directory.

| Variable | Effect |
|---|---|
| `RH_TRACE=1`, `RH_PROF=1` | CPU and display state every 30 frames; with it, the time of each part |
| `RH_SVCLOG=N`, `RH_CTXLOG`, `RH_IRQLOG`, `RH_UNWINDLOG` | First N service points; thread switches; interrupts; unwinding |
| `RH_IOLOG`, `RH_IOMISS`, `RH_IPCLOG`, `RH_DMALOG`, `RH_CARDLOG` | Register accesses; registers with no model; CPU messages; DMA to VRAM; ROM reads |
| `RH_WATCH9=ADDR`, `RH_WATCH7=ADDR` | Log that CPU's 32-bit writes to an address (hex) |
| `RH_INTERPLOG` | Each call the interpreter runs |
| `RH_RAMDUMP=F1,F2,...` | Main RAM to `ram_FRAME.bin` at those frames |
| `RH_SNDRAW=FILE`, `RH_RAWAUDIO=FILE` | The mixer's output before resampling; what the host is given |
| `RH_POLYDUMP=N`, `RH_DUMP3D=N`, `RH_REJECTLOG=N` | The polygon list at frame N; the 3D picture; the polygons dropped from then on |
| `RH_PICK=x,y` | With `RH_POLYDUMP`, the polygon that drew a pixel |
| `RH_FORCEBG`, `RH_TV_SCALE=N`, `RH_TEX_FILTER=N`, `RH_3D_THREADS=N` | Show all layers; override the tv scale, the filter, the render threads |
| `RH_EVENTCAM=0` | Historia's camera in the game's own coarse steps |
| `RH_NOTOUCH=1` | No touch sampling, as on the Dreamcast |
| `RH_HOLDTEST=N` | The ARM9 runs in only N lines of each frame, to imitate a slow machine |
| `RH_KEYLOG`, `RH_AUTOLOG`, `RH_TVLOG` | Key reads; autosave triggers; how often each tv layer place was asked |
| `RH_GLSTAT`, `RH_GLTEXCHECK` | GPU renderer times and texture uploads; textures that changed unnoticed |
| `RH_IPLOG=N`, `RH_PRESENTLOG` | Interpolation matches every N lists; how evenly pictures are shown |
| `RH_VKDEBUG=1`, `RH_D3DDEBUG=1` | The graphics API's validation layer |
| `RH_WINDOW_HIDDEN=1`, `RH_WINDOW_SIZE=WxH`, `RH_PRIORITY=normal` | Hide the window; its size; process priority (`normal`, `above`, `high`) |
| `RH_KEY_AT=FRAME:Key,...`, `RH_RENDERER_TOGGLE=F1,...` | Press a key, or switch renderer, at given frames |
| `RH_UI_PAGE=PAGE`, `RH_UI_SHOT=FILE`, `RH_UI_KEYS=...`, `RH_UI_PAUSE_AT=F`, `RH_UI_EXIT=1` | Open, photograph and drive the menus |

Code translated with `RH_RECOMP_TRACE=1` calls the runtime at each function entry. Such a build
also has `RH_TRACEFN=lo-hi@frame` (log calls into an address range), `RH_RAMWATCH=lo-hi` (the
function entered after a range of RAM changed) and `RH_COVERAGE=FILE` (every function entered).

### Counters

`RH_GXSTAT=N` prints the geometry engine's input by kind every N frames, and the polygons kept and
dropped. `RH_FNPROF=FILE`, with `RH_INTERP=9` or `7`, counts that CPU's instructions by function;
`RH_FNPROF_FROM=FRAME` and `RH_FNPROF_PARITY=0|1` limit it. `RH_EPISODES=FILE` counts instructions
by what woke the CPU. `tools/dc_measure/fnprof.py` and `episodes.py` print the last two as tables.
