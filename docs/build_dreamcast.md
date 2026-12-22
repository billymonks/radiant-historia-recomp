# Make the Dreamcast disc
[![en](https://img.shields.io/badge/lang-en-red.svg)](build_dreamcast.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](build_dreamcast.es.md)

The disc contains the game, so you make it yourself from your own ROM. Please don't share it.

## What you need

- [Docker Desktop](https://www.docker.com/products/docker-desktop/), installed and running
- this repository, downloaded or cloned
- your own ROM of Radiant Historia (USA). One patched with the Tales-Tra Spanish translation (v1.1)
  works too, and the disc is then in Spanish

## Steps

1. Put your ROM in the repository's main folder and name it `baserom.nds`.

2. Open PowerShell in that folder and set up the build tools. You only do this once, and it
   takes a while:

   ```powershell
   docker build -t rhdc-toolchain port/dc/docker/toolchain
   ```

3. Make the disc:

   ```powershell
   powershell -ExecutionPolicy Bypass -File port\dc\dc.ps1
   ```

   On Linux or macOS, run `bash port/dc/dc.sh` instead.

Your disc is `build/dc/rh-dc.cdi`. Burn it to a CD-R with a program that supports `.cdi` files, or
copy it to your optical drive emulator's SD card.

To update later, get the new version of the repository and repeat step 3.

The controls are in the [player's guide](../port/README.md#dreamcast).

## If something goes wrong

- **"Docker is not running, or there is no toolchain image":** start Docker Desktop, then try
  again. If it still says so, repeat step 2.
- **The ROM is refused:** it has to be the USA version, with the SHA1
  `fa6d2b0e786ed196a911e9036e86d55027cf0fe2`, or an image of it that
  [game_data/variants.txt](../game_data/variants.txt) covers, such as the Spanish translation.
  The disc is in the language of whichever ROM is at `baserom.nds`; step 3 translates the game
  again after you swap it. A disc of another image is built differently, and is tuned on its own
  ([dreamcast.md](dreamcast.md), "Reading the disc" and "Code layout").
- **It doesn't run in an emulator:** the disc is made for a real console, and some emulators lack
  a feature it uses.

Build options and testing are covered in [dreamcast.md](dreamcast.md#building).
