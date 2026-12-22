# The PC release: the game's code built from your ROM

`rh_pc` runs the game's machine code translated to C ([pc_runtime.md](pc_runtime.md)). A
developer's build links that translated code into the program. A release does not: its
`rh_pc.exe` holds the runtime alone (the DS hardware model, the renderers, the launcher),
and the translated code is made on the player's machine from their own ROM, the first time
the game is started. Nothing translated from the game is in a release.

## What a release holds

```
rh_pc.exe          the runtime, launcher and menus, and the translator (about 1 MB)
SDL2.dll
game_build/
  src/             the runtime's headers a module is compiled against, and rt_module.c
  data/            what the translator needs beside the ROM: the addresses of the game's
                   functions, the tv layer's places in them, and the images covered
                   besides the USA dump (game_data/)
  stamp.txt        a hash of the above and of the translator: a module belongs to one release
  tcc/             TinyCC, the C compiler used by default
```

A player needs nothing else installed, and the program does not use the network.

`cmake --target dist` writes this with `-DRH_GAME_MODULE=ON` ([build_pc.md](build_pc.md)).

## What happens on first start

**Start Game** looks for the game module of the ROM in
`%LOCALAPPDATA%\RadiantHistoria\game\<code>-<release>\rh_game.dll`. If there is none, the "Preparing game"
screen builds it, with a progress bar (`port/frontend/gamebuild.c`):

1. **Checking the ROM.** The ARM9 and ARM7 programs are read from where the ROM's header says
   they are and their SHA-1 is compared with the USA dump's
   (`b3fa9c1e60ca67904dddcdf6d24513ad6735f480`) and with each `code` of `data/variants.txt`,
   the patched images covered. The function list fits those only, so any other is refused. (The
   launcher's own check of the whole file, which lets another `BRJE` dump through with a
   warning, comes before this; a dump that differs only outside its code builds.)
2. **Translating.** The program's translator (`port/translate`) decompresses the ARM9, takes
   the ITCM block from its autoload list, and translates both processors' code to C: the
   same output, byte for byte, as a developer's `recomp.py` gives. If the
   release recorded the SHA-1 of that output for this image (`data/expected_c.sha1`, a line
   per image), it is checked.
3. **Compiling** the C into the module, then loading it.

It takes about 9 seconds with TinyCC on a fast desktop and is done once. An update of `rh_pc`
that changes the translator or the runtime's headers has another stamp, so the first start
after it builds again and removes the old module. Saves, save states and settings do not depend
on the module.

`rh_pc --rom FILE` and scripted runs do the same with the progress on the console, and
`rh_pc --rom FILE --build-game` builds the module (again, if there is one) and stops.

## The compiler

TinyCC compiles the whole game in about a second. Its code runs at about half the speed of an
optimising compiler's, which is still several times faster than the game needs. To use another
compiler set `RH_CC` and build again:

```powershell
$env:RH_CC = "clang"; .\rh_pc.exe --build-game
```

`RH_CC` is the command (`clang`, `gcc`, `python -m ziglang cc -target x86_64-windows-gnu`);
it must make 64-bit code for the system `rh_pc` runs on. Compiling then takes most of a
minute across the machine's cores. Without a `tcc` folder in `game_build`, `cc` on
the PATH is used. `RH_KEEP_C` keeps the translated C (the module's folder, `c`).

## The translator

`port/translate` (`translate.cpp`, `armgen.inc`) is `tools/recomp` (`recomp.py`, `armgen.py`)
and `tools/blz.py` in C++, function by function, for the one case a release has: a ROM and
the release's `data`. The scripts remain the developer's translator, and the two must give
the same C: a change to one is a change to the other. `--target dist` with `RH_DIST_ROM`
records the SHA-1 of the scripts' output, which every player's translation is checked
against, so a release whose two translators differ refuses to build its module; run
`rh_pc --rom ROM --build-game` from `dist` before publishing one. `RH_DIST_ROM` takes a
`;`-separated list, one ROM per image covered, so that each is recorded. To compare the files
themselves, build `translate.cpp` alone with `-DRH_TRANSLATE_MAIN` (`rh_translate ROM
game_build/data OUT`) and compare `OUT` with `build/recomp`.

## The module's interface

`port/rt/rt_module.h`. The module exports one function, `rh_game_module`. The program hands
it the addresses of everything translated code calls or reads in the runtime (the names of
`rt_imports.h`: the bus, the interpreter's entry, the native replacements, main RAM), and
gets back the two function tables. In a module (`RT_GAME_MODULE`)
`rt_imports.h` turns each of those names into a pointer the module fills in, so the
translated C is the same text for a static build and a module. The sizes of `Cpu` and
`RtFunc` and the number of names are checked on loading; `RT_MODULE_ABI` is raised when the
interface changes, and the release's stamp keeps a module from being used by another
release at all.

By hand, from a checkout:

```
python tools/recomp/build_game.py bundle --out DIR [--tcc DIR] [--rom ROM]
python tools/recomp/build_game.py build --rom ROM --out OUT --bundle DIR [--cc COMPILER] [--keep-c]
```

(the second makes a module with the Python translator).

`RH_GAME_MODULE_FILE=OUT/rh_game.dll` makes `rh_pc` load that module as it is, and
`RH_GAME_BUILD_DIR` names a `game_build` folder elsewhere than beside the program.

The Dreamcast disc and a developer's PC build (`RH_GAME_MODULE` off, the default) link the
translated code in and use no module.
