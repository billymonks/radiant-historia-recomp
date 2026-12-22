# How the ports are put together

For people working on the code. To play, see the [guide](../port/README.md); to build,
[build_pc.md](build_pc.md) and [build_dreamcast.md](build_dreamcast.md).

`rh_pc` (PC) and the Dreamcast build run the game's machine code, translated to C from the
player's ROM ([pc_runtime.md](pc_runtime.md)), on a model of the DS hardware. The `port` folder
is everything but the translated code, which is generated and never committed.

## The `port` folder

```
port/
  rt/              the runtime: the two CPUs (translated code, an interpreter for the rest), the
                   memory map, I/O registers, the scheduler, boot, BIOS calls, save states, the
                   main loop (main.c); the game module's loader (module.c, docs/build_from_rom.md)
  hw/              the DS hardware: VRAM, the 2D and 3D engines, sound, SPI (touch, firmware,
                   power), RTC, the save chip
  tv/              the tv layout: one screen in place of the DS's two (docs/tv_layer.md)
  translate/       the translator in C++ (tools/recomp/recomp.py's twin), in a release's rh_pc
  frontend/        rh_pc's launcher, settings, pause menu and save states (Dear ImGui), and the
                   game module's build on the player's machine
  sdl2/            the PC backend: window, input, audio, and the OpenGL, Vulkan and Direct3D 11
                   renderers
  dc/              the Dreamcast backend and build (KallistiOS, the PowerVR renderer;
                   docs/dreamcast.md)
  core/            portable C99 (no OS or SDL headers): the compositor (screen layouts), frame
                   pacing, input, settings, the Data.bin file layer; also built for the Dreamcast
  include/port/    their headers: platform.h (what a backend provides), compositor.h, port.h
  include/         tv_port.h (the tv layer's port block) and the NitroSDK-style types the demo's
                   file and input code uses
  audio/           ADX and SDAT decoders and their tools (adx2wav, sdat2wav)
  demo/            rh_demo: Data.bin's backgrounds through the compositor, without the game
  tests/           compositor and Data.bin checks, and the tv layout's picture comparison
  third_party/     AMD FidelityFX (FSR 1, and the API headers for FSR 4 and 3.1)
```

## The launcher (rh_pc)

`rh_pc` started with no arguments opens a launcher: the title, **Start Game**, **Select ROM**,
**Settings** and **Exit**, usable with the mouse, the keyboard (arrows, Enter or Space, Esc) and a
gamepad. No game data is in the program (and, in a release, no game code:
[build_from_rom.md](build_from_rom.md)): on first start it asks for your Radiant Historia (USA)
`.nds` file (the system's file dialog). The file is checked by SHA-1
(`fa6d2b0e786ed196a911e9036e86d55027cf0fe2`, or one of the images
`game_data/variants.txt` covers); another dump with the game code `BRJE` can be used after a
warning, anything else is refused. The check runs on a thread of its own, with a progress
bar, and as it reads the file it copies it into the app's folder (`%LOCALAPPDATA%\RadiantHistoria`)
as `baserom.nds`; the
settings' `rom =` names the copy. It is checked again each time the launcher opens; **Change ROM**
picks another.

The launcher is skipped when `rh_pc` is given `--rom FILE`,
`RH_ROM`, `--no-launcher` (the ROM from `rh_port.ini`'s `rom =`, else `baserom.nds`), or any of a
scripted run's options (`--run-frames`, `--script`, `--bot`, `--fast`, `--record`,
`--load-state`, `--save-state-at`, `--shot`). Scripted runs also never pause when unfocused.

In the game, **Esc** (or the pad's Back+Start together) opens the pause menu: Resume, Save states,
Settings, Quit to launcher (the program starts again at the launcher) and Exit game. The game is stopped
while it is open. Settings change at once and are written to the settings file when the
settings screen is left.

## The settings file (`rh_port.ini`)

The settings file is `rh_port.ini` in the app's folder (`--config FILE` for another; `--help` shows
the path). The launcher rewrites the keys it knows and keeps every other line, comments included.
Command-line options take the same names with dashes.

The app's folder also holds the game's save (`rh.sav`), the screenshots (`screenshots/`) and the
save states (`states/`): the slots `slot_01.state` to `slot_10.state` and the autosaves
`auto_NNNNNN_battle.state` and `auto_NNNNNN_area.state`, each with its picture as a `.png` and an
autosave with its area's name as a `.txt`. A new build therefore finds them all. Files of these
kinds that an older build left in the working directory are copied there the first time. A
scripted run's save and state stay in the working directory.

| Key | Values | Meaning |
|---|---|---|
| `rom` | path | The ROM the launcher uses |
| `layout` | `tv`, `side`, `stacked`, `single` | Display mode (the launcher's default is `tv`; scripted runs keep `stacked`) |
| `main`, `inset` | `top`/`bottom`, 0/1 | Single screen: which screen is full size, the other as an inset |
| `resolution` | `1`, `2`, `3`, `auto` | TV mode: the screen rendered at 320×240 times this (`auto`: the largest that fits the window, up to 3; the launcher's default). `hires = 1` is the old name for `2` |
| `aspect` | `4:3`, `16:9`, `21:9`, `auto` | TV mode: the screen's shape. `4:3` (default) as the game was made; `16:9` (426×240), `21:9` (568×240, an ultrawide display) and `auto` (the window's shape, up to 574×240) show more of the world at the sides in the field, battles and on the world map, the HUD where it is in the middle; menus and the title stay 4:3 with black at their sides |
| `ui` | `standard`, `expanded` | With a wide `aspect`: `standard` (default) keeps the HUD on the 4:3 in the middle; `expanded` puts what stands at its left or right edge at the wide screen's (the battle menu and party panels left, the turn order and buttons right; the field's and world map's prompts at the edges). Menus shown 4:3 are the same either way |
| `downsample` | `1`, `2`, `4` | TV mode: rendered at the resolution times this and box-filtered down (limited to 4× 320×240 in all) |
| `msaa` | `0`, `2`, `4`, `8` | Hardware renderer: the 3D multisampled, this many samples a pixel (0: off) |
| `fxaa` | 0/1 | Hardware renderer: FXAA over the 3D picture (the 2D stays sharp) |
| `fsr` | `0`, `1`, `2` | Hardware renderer: the 3D rendered smaller and scaled up to the resolution with AMD FSR: `1` quality (1.5 times a side), `2` performance (2 times); for slower graphics chips, the 2D stays sharp. `0` (default): off |
| `fsr_version` | `auto`, `1` | `auto` (default): FSR 4 (the Radeon chips that have it) or FSR 3.1 (any other) with `api = vulkan` and AMD's FSR libraries beside the program (Windows), else FSR 1. `1`: FSR 1 |
| `api` | `opengl`, `vulkan`, `direct3d` | What `renderer = hardware` (the old name) draws with; `renderer` names it now |
| `integer_scale` | 0/1 | Scale the picture by whole multiples only |
| `linear` | 0/1 | Smooth (bilinear) scaling of the picture to the window |
| `texture_filter` | 0/1/2 | Bilinear filtering of the 3D textures: 0 off, 1 the world's repeating ones (default), as the Dreamcast build does, 2 every 3D texture (`hw_tex_filter`, [pc_runtime.md](pc_runtime.md)) |
| `ds_rounding` | 0/1 | 3D geometry rounded as the DS rounds it (matrices in 4.12, vertices on whole pixels); 0, the default: finer, so slow camera moves glide (`hw_precise_geom`, [pc_runtime.md](pc_runtime.md)) |
| `guard_band` | 0/1 | Hardware renderer: 1, the default, leaves the cut at the frame's sides to the renderer, so ground at the edges keeps still; 0 cuts as the DS does (`hw_guard_band`, [pc_runtime.md](pc_runtime.md)) |
| `frame_rate` | `0`, `60`, `120`, `144`... or `display` | Hardware renderer: frames shown a second, the 3D interpolated between the game's 30 (`display`: the display's refresh rate; 0: the game's own; the launcher's default is `display`, a scripted run's 0; with `vsync`, at most the display's rate). See [pc_runtime.md](pc_runtime.md#frame-rate) |
| `renderer` | `opengl`, `vulkan`, `direct3d`, `software` | What draws the 3D: OpenGL 3.3 (default), Vulkan 1.3, Direct3D 11 (Windows; feature level 10.0 or more) or the processor alone. One that cannot start gives way to the next of OpenGL, Direct3D and Vulkan, then to software |
| `language` | `auto`, `en`, `es` | The launcher's and menus' language. `auto` (default): Spanish if the system's first language is Spanish of any country, else English. The texts are in `port/frontend/lang.c` |
| `show_fps` | 0/1 | The pictures shown a second and the time each takes, at the top right while playing |
| `vsync`, `fullscreen` | 0/1 | |
| `scale` | N | Window size, × DS resolution |
| `background_input` | 0/1 | The gamepad keeps working while the window is in the background (the keyboard never does) |
| `pause_unfocused` | 0/1 | The game waits while the window is in the background |
| `fast_forward_toggle` | 0/1 | The fast-forward key switches it on and off instead of being held |
| `state_slot` | 1–10 | The quick save state's slot (F5/F7; F8/F9 change it) |
| `autosave` | 0/1 | A save state at the start of each battle and on entering an area other than the last (default 1) |
| `autosave_max` | 1–99 | Autosaves kept; past it each autosave deletes the oldest (default 10) |
| `volume`, `music_volume`, `sfx_volume` | 0–100 | Main, music and sound-effect volume |
| `xbox_buttons` | 0/1 | Xbox face-button layout and the game's X/Y labels to match (below); read when the ROM is loaded |
| `key_ACTION`, `pad_ACTION` | up to two names, comma-separated (`none`: unbound) | Bindings, below |

Actions: `a b x y l r start select up down left right` (the DS buttons) and the hotkeys
`menu save_state load_state fast_forward fullscreen screenshot screenshot_native next_layout toggle_inset
swap_screens resolution`. Keys are SDL scancode names (`X`, `Return`, `Right Shift`, `F5`); pad
inputs are SDL game controller names, by position on an Xbox pad (`a` bottom, `b` right, `x`
left, `y` top, `back`, `start`, `guide`, `leftshoulder`, `rightshoulder`, `leftstick`,
`rightstick`, `dpup`...), plus `lefttrigger` and `righttrigger`; a pad hotkey can be a chord
(`back+start`), whose buttons are kept from the game until released. The settings screen's
Controls page rebinds each one by pressing the key or button (right-click, Delete or the pad's
top face button clears one), resets the keyboard or the pad to the defaults, and picks
the button layout (also on the General page).

### The Xbox button layout

The Xbox layout is a setting (`xbox_buttons = 1`, or Button layout: Xbox / Dreamcast under Settings > General or Controls; `-DRH_XBOX_BUTTONS=ON` makes it the
default). It relabels what the game shows to match: the X badges (CAMP, the field's skip, the camp
menu's button chart) read Y, the field action's Y badge reads X, and the tutorial texts that
name the Y button name X (`rt/xbox_buttons.c`, which changes those bytes of the cartridge image
as it is loaded; the ROM file is not touched). In battle the pad's X and Y go by their
labels and the battle's badges stay as the game has them: Y auto battle, X help. The keyboard
keys stay as they are.

## The demo (rh_demo)

The compositor and the Data.bin layer without the game.

```powershell
build/port/Release/rh_demo.exe --data C:/path/to/files
```

`--data` is the ROM file root, the folder that holds `Data/` and `Snd/` (the `Data/` folder
itself also works). It can also come from `RH_DATA_DIR` or from `rh_port.ini` in the
working directory (`data_dir=...`, and its other options without the dashes). `--help` lists them.
Game data is never committed.

In the demo, the top screen is a world-map background and the D-pad scrolls it. The bottom screen
shows the field sub-screen background, a lit box for each held DS button, and a cursor
where the mouse touches.

`rh_demo --data ... --selftest DIR` cycles through every layout, saves a BMP of each to `DIR`, and exits.

## Tests

`-DRH_DATA_DIR=C:/path/to/extracted/files` (the folder that holds the ROM's `Data/`), given to
CMake, turns on the Data.bin test.

```powershell
ctest --test-dir build/port -C Release --output-on-failure
```

- `compositor`: layout math, hit-testing (mouse → touch), layout cycling.
- `databin_vs_python` (needs `RH_DATA_DIR`): `databin_list` walks `Data.ndx`, resolves every
  name through the C file layer, and `check_databin.py` compares each `(offset, size)` against
  `tools/databin.py`. Every name is also looked up again in upper case with backslashes.

## How the frame loop works

`rh_pc`'s main loop (`rt/main.c`) runs a frame of both CPUs: the scheduler steps them and the
hardware model between events, and raises the V-blank interrupt as the DS would. At the frame's
end the 2D engines' pictures (or the tv screen) go to the compositor, and `Port_VBlank()`:
1. lays out and presents the screens;
2. waits for the next frame (DS rate, 59.83 Hz; `--rate 60` for 60 Hz);
3. polls input, and maps the mouse to the bottom screen;
4. runs a V-blank handler set with `OS_SetIrqFunction` (`rh_demo`'s; `rh_pc` sets none).

## Adding a backend

Implement `include/port/platform.h` (about 12 functions) and link it in place of `sdl2/`.
Everything in `core/` is C99 and reads packed data byte by byte (`port/bytes.h`), so it is safe
on the SH-4, which faults on unaligned loads.
