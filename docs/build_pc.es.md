# Compilar la versión de PC
[![en](https://img.shields.io/badge/lang-en-red.svg)](build_pc.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](build_pc.es.md)

Así se obtiene el mismo programa que en una versión publicada: `rh_pc.exe` y los archivos que
necesita. Para compilar no hace falta ninguna ROM, y el resultado no contiene nada del juego. La
primera vez que se ejecuta, el programa pide tu propia copia del cartucho y traduce a partir de ella
el código del juego.

## Qué necesitas

- Windows 10 u 11, de 64 bits
- **Visual Studio** 2019 o posterior, con "Desarrollo para el escritorio con C++"
- **CMake** 3.16 o posterior, **Git** y **Python** 3.10 o posterior
- el [**SDK de Vulkan**](https://vulkan.lunarg.com/), 1.3 o posterior, para los renderizadores Vulkan
  y Direct3D. Sin él, el programa se compila igualmente, solo con OpenGL y software
- [**TinyCC**](https://bellard.org/tcc/) 0.9.27 para Windows de 64 bits: la carpeta con `tcc.exe`,
  `lib` e `include`. Se copia junto al programa, que compila con él el código traducido
- opcional: el SDK FidelityFX de AMD, para FSR 4 y 3.1. Sin él, el programa tiene FSR 1

La primera vez, CMake descarga SDL2, Dear ImGui y el código fuente de TinyCC (que se incluye en las
versiones publicadas).

## Compilar

Desde la raíz del repositorio, con la ruta de tu carpeta de TinyCC:

```powershell
cmake -S port -B build/release -DRH_GAME_MODULE=ON -DRH_TCC_DIR=C:/path/to/tcc
```
```powershell
cmake --build build/release --config Release --target dist --parallel
```

Para FSR 4 y 3.1, añade a la primera orden `-DRH_FSR_DIR=` y la carpeta `Kits/FidelityFX/signedbin`
del SDK.

El programa queda en `build/release/dist/`: `rh_pc.exe`, `SDL2.dll`, `game_build/` (y las bibliotecas
de AMD, con `RH_FSR_DIR`) y `licenses/`, que debe acompañarlo si lo compartes. Mantenlos juntos. Cada
compilación vacía antes esa carpeta, así que no guardes en ella nada tuyo.

Después de actualizar el repositorio, cierra `rh_pc` y ejecuta otra vez las dos órdenes.

## Ejecutar

```powershell
build/release/dist/rh_pc.exe
```

Elige tu ROM y pulsa **Iniciar juego**. Tus partidas y tu configuración están en
`%LOCALAPPDATA%\RadiantHistoria`, así que una compilación nueva las encuentra tal como estaban.

Los controles y la configuración están en la [guía del jugador](../port/README.es.md).

## Si algo sale mal

- **Vulkan o Direct3D no aparece en la configuración:** CMake no encontró el SDK de Vulkan. Instálalo,
  borra `build/release` y vuelve a compilar.
- **El juego se cierra por un error:** se crea `rh_crash.txt` en la carpeta desde la que se inició
  `rh_pc`. Inclúyelo al informar del error.
