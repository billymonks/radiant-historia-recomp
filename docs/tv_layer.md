# The tv layout

The tv layout shows the game on one 320×240 screen (wider on a wide display) instead of the
DS's two: the field, battles and the world map on the whole screen, their HUD placed over it,
menus laid out for one screen. It is the Dreamcast's layout and one of the PC's (F1, or
`--layout tv`).

The game's own code draws everything. The port changes where and what, from outside the
game's code: the tv layer (`port/tv/`) is asked by the translated game code at a few hundred
places, and answers there.

## How the game's code asks

`game_data/hooks.txt` lists the places, by the game's addresses (USA):

    hook ADDR            at the entry of the function at ADDR
    patch ADDR [EXIT...] at the instruction at ADDR; the layer may go on at an EXIT

The translator (`tools/recomp/recomp.py`, and `port/translate` for a release) puts a call to
the layer at each: `rt_tv_hook(c, ADDR)` as the function's first statement,
`rt_tv_patch(c, ADDR)` before the instruction. The layer's answer is 0 to go on with the game's
code, or the address to go on at: the caller's (a hook that did the function's job,
`tv_return`), or one of the patch's exits (the translator makes each a label). Registers are
in `c->r[]` at every instruction, so a patch reads and changes them, and the game's memory,
as the game's code would.

`port/tv/tv_layer.c` looks each place up in the parts' tables (`port/tv/tv_parts.c`). An entry
says whether it is asked only in the tv layout (`rt_tv_on`) or in every layout (the analog
stick, the reset chord, the Dreamcast's disc waits, the texture blocks' places). Out of the tv
layout the game runs as retail. `RH_TVLOG=1` prints how often each place was asked, at exit.

## What a part does there

Most parts do one of these things:

- Move a panel, a window or a row of text to where the tv screen has room for it, by a geometry
  engine matrix push and translate before the game's draw call and a pop after it (`Tv_Push`,
  `Tv_Pop`). `Tv_PushFullScreen` stretches a fade or a dimmer over the whole screen.
- Change the registers or the stack just before a call, to widen a rectangle, move a position
  or clear a flag.
- Make a test in the game's place, such as a cull with its bounds widened to the tv screen, and go
  on at the branch the game would have taken.
- Go past a draw that has no place on the tv screen, such as the other DS screen's frame.
- Wrap a function: the hook sets something, such as a projection, calls the game's function
  (`tv_call_orig`), puts it back and returns.
- Draw something the DS has no place for, with the game's own textures and draw functions
  (`tv_call`) or with geometry commands: the area name plate, the world map's R MAP button and the
  chart's parchment past the DS screen.

The layer's variables are not in save states. They are reset at boot and when a state is loaded
(`tv_layer_reset`).

## The port block

What the layer tells the hardware model, and what the port tells the layer, goes through the
port block (`port/include/tv_port.h`, `TV_PORT_*`): the tv screen's size and side, the
player's options, the screen to show and its viewport (`Tv_SetScreen`, `Tv_SetViewport`),
the stick, a load's texture blocks (the Dreamcast), the disc's waits. `port/rt/tv.c` keeps it,
and the small piece of memory at `TV_MODULE_BASE` that the game's hardware can read (the area
name plate's texture is made there).

## Checking a change

`port/tests/tv_compare.py` plays the scene states (`build/dcscenes`) and input scripts from
boot, the states at 4:3, 16:9 with the wide HUD and 21:9 and the scripts at the first two. It
saves a screenshot every 30 or 100 frames and compares two recordings byte for byte:

```powershell
python -B port/tests/tv_compare.py record build/port/Release/rh_pc.exe baserom.nds build/tvtest
```
```powershell
python -B port/tests/tv_compare.py compare build/tvtest build/tvref
```

For the cost on the Dreamcast, use `port/dc/bench.sh` ([dreamcast.md](dreamcast.md#measuring)). A
part that sends the game down code it did not run before needs those functions in
`port/dc/coverage.txt`, or the Dreamcast interprets them. To find them, use a trace build
([dreamcast.md](dreamcast.md#translated-code)); with `RH_COVERAGE_EACH=1`, `tv_compare.py` writes
each case's list.
