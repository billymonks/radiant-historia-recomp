# Radiant Historia recomp
[![en](https://img.shields.io/badge/lang-en-red.svg)](README.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](README.es.md)

Native single-screen ports of **Radiant Historia** to **PC** and **Dreamcast**.

The ports translate the game's machine code from your own ROM to C, ahead of time, and run it
on a model of the DS hardware written for each platform. The game is laid out for one screen:
the field, battles and the world map fill it, with their HUD over them, and the menus are
arranged to fit.

This repository holds the runtime, the translator and tools only: **no game assets, ROMs,
original binaries or game code**, translated or otherwise. The original game is required to
run it: your dump of the USA cartridge, SHA1 `fa6d2b0e786ed196a911e9036e86d55027cf0fe2`.

### Fan translations

A ROM patched with the Tales-Tra **Spanish** translation (v1.1, <http://rh.tales-tra.com>) runs
too, and the game is then in Spanish. Patch your own; nothing of the translation is here. The
launcher and the port's own menus have their own setting, English or Spanish.
[game_data/variants.txt](game_data/variants.txt) lists the images covered.

## Status

| | |
|---|---|
| PC (`rh_pc`) | 🟨 tested through the prologue into Chapter 1, later chapters untested |
| Dreamcast | 🟨 tested in Flycast and on real hardware, later chapters untested |

## Playing on PC

The PC version is released as `rh_pc.exe`, `SDL2.dll` and the folders `game_build` and `licenses`
(Windows).
Unzip them anywhere, keeping them together, and run `rh_pc.exe`. On first start it asks for
your ROM, and the first **Start Game** translates the game's program from it for your computer.
Esc opens the menu and its settings.

### Features

- **Single-screen UI:** menus and HUD redesigned to fit one display
- **High resolution and widescreen:** 3D drawn at your display's resolution, up to ultrawide, with
  FSR upscaling and MSAA and FXAA anti-aliasing
- **High frame rate:** smooth motion everywhere, up to your display's refresh rate
- **Modern renderer:** OpenGL, Vulkan or Direct3D, with a software fallback
- **Save anywhere:** quick saves and autosaves

### Settings and saves

The [player's guide](port/README.md) covers the controls and settings.

Your saves and settings are stored in `%LOCALAPPDATA%\RadiantHistoria`.

## Building

- [Build the PC version](docs/build_pc.md)
- [Build the Dreamcast version](docs/build_dreamcast.md): there is no Dreamcast download, because
  the disc contains the game. You make it yourself from your own ROM.

## Credits

- [SDL2](https://www.libsdl.org/) (zlib) and [Dear ImGui](https://github.com/ocornut/imgui)
  (MIT), downloaded by CMake.
- AMD FidelityFX FSR 1 (MIT) and the FidelityFX API headers (AMD's license,
  `port/third_party/ffx_api/LICENSE.md`), in `port/third_party`.
- [TinyCC](https://bellard.org/tcc/) (LGPL), shipped with a release to compile the translated
  code.
- [KallistiOS](https://github.com/KallistiOS/KallistiOS) and
  [Flycast](https://github.com/flyinghead/flycast) for the Dreamcast build and its testing.

## License

This project's own code is under the [MIT License](LICENSE). The license does not cover Radiant
Historia, code translated from its ROM, or the third-party code in `port/third_party`, which keeps
its own licenses.

## Legal

This is an independent, noncommercial software compatibility and preservation project. It is not affiliated with, sponsored by or endorsed by ATLUS, SEGA, Nintendo or any other rights holder.

Radiant Historia and its associated game content and trademarks belong to their respective rights holders.

This project does not distribute the original game's ROM, executable code, game source code or audiovisual assets. Game-specific executable code and assets are generated or extracted locally from a copy of the original game supplied by the user.

Users must provide their own lawfully obtained copy of the game.

Do not submit ROM images, extracted game assets, translated game code, proprietary BIOS images, proprietary compilers or other unauthorized copyrighted materials to this repository.

Copyright-related inquiries may be directed to the repository maintainer.
