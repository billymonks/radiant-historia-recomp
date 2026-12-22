# Crear el disco de Dreamcast
[![en](https://img.shields.io/badge/lang-en-red.svg)](build_dreamcast.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](build_dreamcast.es.md)

El disco contiene el juego, así que lo creas tú a partir de tu propia ROM. Por favor, no lo compartas.

## Qué necesitas

- [Docker Desktop](https://www.docker.com/products/docker-desktop/), instalado y en marcha
- este repositorio, descargado o clonado
- tu propia ROM de Radiant Historia (USA). También sirve una parcheada con la traducción al español de
  Tales-Tra (v1.1), y entonces el disco está en español

## Pasos

1. Pon tu ROM en la carpeta principal del repositorio y llámala `baserom.nds`.

2. Abre PowerShell en esa carpeta y prepara las herramientas de compilación. Solo se hace una vez, y
   tarda un buen rato:

   ```powershell
   docker build -t rhdc-toolchain port/dc/docker/toolchain
   ```

3. Crea el disco:

   ```powershell
   powershell -ExecutionPolicy Bypass -File port\dc\dc.ps1
   ```

   En Linux o macOS, ejecuta en su lugar `bash port/dc/dc.sh`.

Tu disco es `build/dc/rh-dc.cdi`. Grábalo en un CD-R con un programa que admita archivos `.cdi`, o
cópialo a la tarjeta SD de tu emulador de unidad óptica (ODE).

Para actualizarlo más adelante, descarga la nueva versión del repositorio y repite el paso 3.

Los controles están en la [guía del jugador](../port/README.es.md#dreamcast).

## Si algo sale mal

- **"Docker is not running, or there is no toolchain image"** (Docker no está en marcha, o faltan las
  herramientas): inicia Docker Desktop y vuelve a intentarlo. Si sigue saliendo, repite el paso 2.
- **La ROM se rechaza:** tiene que ser la versión de EE. UU., con el SHA1
  `fa6d2b0e786ed196a911e9036e86d55027cf0fe2`, o una imagen de ella que
  [game_data/variants.txt](../game_data/variants.txt) admita, como la traducción al español. El disco
  está en el idioma de la ROM que haya en `baserom.nds`; si la cambias, el paso 3 vuelve a traducir el
  juego. El disco de otra imagen se compila de otra forma y se ajusta por separado
  ([dreamcast.md](dreamcast.md), en inglés, "Reading the disc" y "Code layout").
- **No funciona en un emulador:** el disco está hecho para una consola real, y a algunos emuladores les
  falta una función que usa.

Las opciones de compilación y las pruebas se explican en [dreamcast.md](dreamcast.md#building) (en
inglés).
