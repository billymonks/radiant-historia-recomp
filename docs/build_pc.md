# Building the PC version
[![en](https://img.shields.io/badge/lang-en-red.svg)](build_pc.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](build_pc.es.md)

This makes the same program as a release: `rh_pc.exe` and the files it needs. Building takes no
ROM, and nothing of the game is in the result. The program asks for your own dump of the
cartridge on first start and translates the game's code from it.

## What you need

- Windows 10 or 11, 64-bit
- **Visual Studio** 2019 or newer, with "Desktop development with C++"
- **CMake** 3.16 or newer, **Git** and **Python** 3.10 or newer
- the [**Vulkan SDK**](https://vulkan.lunarg.com/), 1.3 or newer, for the Vulkan and Direct3D
  renderers. Without it the program still builds, with OpenGL and software only
- [**TinyCC**](https://bellard.org/tcc/) 0.9.27 for 64-bit Windows: the folder with `tcc.exe`, `lib` and
  `include`. It is copied beside the program, which compiles the translated code with it
- optional: AMD's FidelityFX SDK, for FSR 4 and 3.1. Without it the program has FSR 1

CMake downloads SDL2, Dear ImGui and TinyCC's source (which a release includes) the first time.

## Build

From the repository root, with the path of your TinyCC folder:

```powershell
cmake -S port -B build/release -DRH_GAME_MODULE=ON -DRH_TCC_DIR=C:/path/to/tcc
```
```powershell
cmake --build build/release --config Release --target dist --parallel
```

For FSR 4 and 3.1, add `-DRH_FSR_DIR=` and the SDK's `Kits/FidelityFX/signedbin` folder to the
first command.

The program is then in `build/release/dist/`: `rh_pc.exe`, `SDL2.dll`, `game_build/` (and
AMD's libraries, with `RH_FSR_DIR`) and `licenses/`, which must go along when you share it. Keep
them together. Each build empties that folder
first, so keep nothing of your own in it.

After a pull, close `rh_pc` and run the two commands again.

## Run

```powershell
build/release/dist/rh_pc.exe
```

Choose your ROM, then **Start Game**. Your saves and settings are in
`%LOCALAPPDATA%\RadiantHistoria`, so a new build finds them as they were.

The controls and settings are in the [player's guide](../port/README.md).

## If something goes wrong

- **Vulkan or Direct3D is missing from the settings:** CMake did not find the Vulkan SDK. Install
  it, delete `build/release` and build again.
- **The game crashes:** `rh_crash.txt` is written in the folder `rh_pc` was started from. Include
  it in a bug report.
