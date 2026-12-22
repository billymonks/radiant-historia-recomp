# Radiant Historia recomp
[![en](https://img.shields.io/badge/lang-en-red.svg)](README.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](README.es.md)

Ports nativos de **Radiant Historia** en una sola pantalla para **PC** y **Dreamcast**.

Los ports traducen de antemano a C el código máquina del juego, a partir de tu propia ROM, y lo
ejecutan sobre un modelo del hardware de la DS escrito para cada plataforma. El juego está
adaptado a una sola pantalla: el campo, los combates y el mapamundi la llenan, con su interfaz
encima, y los menús están reorganizados para que quepan.

Este repositorio contiene solo el entorno de ejecución, el traductor y las herramientas: **ningún
recurso, ROM, binario original ni código del juego**, traducido o no. Hace falta el juego original
para usarlo: tu propia copia del cartucho de EE. UU., SHA1
`fa6d2b0e786ed196a911e9036e86d55027cf0fe2`.

### Traducciones de fans

También funciona una ROM parcheada con la traducción al **español** de Tales-Tra (v1.1,
<http://rh.tales-tra.com>), y entonces el juego está en español. Parchea tu propia ROM; aquí no hay
nada de la traducción. El lanzador y los menús del port tienen su propio ajuste de idioma, inglés o
español. [game_data/variants.txt](game_data/variants.txt) indica las imágenes admitidas.

## Estado

| | |
|---|---|
| PC (`rh_pc`) | 🟨 probado desde el prólogo hasta entrar en el capítulo 1; los capítulos posteriores, sin probar |
| Dreamcast | 🟨 probado en Flycast y en hardware real; los capítulos posteriores, sin probar |

## Jugar en PC

La versión de PC se publica como `rh_pc.exe`, `SDL2.dll` y las carpetas `game_build` y `licenses`
(Windows).
Descomprímelos donde quieras, siempre juntos, y ejecuta `rh_pc.exe`. La primera vez te pide tu
ROM, y el primer **Iniciar juego** traduce el programa del juego a partir de ella para tu equipo.
Esc abre el menú y su configuración.

### Características

- **Interfaz en una sola pantalla:** menús e indicadores rediseñados para caber en una pantalla
- **Alta resolución y pantalla ancha:** 3D dibujado a la resolución de tu pantalla, hasta
  ultrapanorámica, con escalado FSR y antialiasing MSAA y FXAA
- **Muchos fotogramas por segundo:** movimiento fluido en todo el juego, hasta la frecuencia de tu
  pantalla
- **Renderizador moderno:** OpenGL, Vulkan o Direct3D, con uno por software como alternativa
- **Guardar en cualquier lugar:** guardado rápido y autoguardado

### Configuración y partidas

La [guía del jugador](port/README.es.md) explica los controles y la configuración.

Tus partidas y tu configuración se guardan en `%LOCALAPPDATA%\RadiantHistoria`.

## Compilar

- [Compilar la versión de PC](docs/build_pc.es.md)
- [Crear la versión de Dreamcast](docs/build_dreamcast.es.md): no hay descarga para Dreamcast,
  porque el disco contiene el juego. Lo creas tú a partir de tu propia ROM.

## Créditos

- [SDL2](https://www.libsdl.org/) (zlib) y [Dear ImGui](https://github.com/ocornut/imgui)
  (MIT), que CMake descarga.
- AMD FidelityFX FSR 1 (MIT) y las cabeceras de la API de FidelityFX (licencia de AMD,
  `port/third_party/ffx_api/LICENSE.md`), en `port/third_party`.
- [TinyCC](https://bellard.org/tcc/) (LGPL), incluido en cada versión publicada para compilar el
  código traducido.
- [KallistiOS](https://github.com/KallistiOS/KallistiOS) y
  [Flycast](https://github.com/flyinghead/flycast), para compilar y probar la versión de Dreamcast.

## Licencia

El código propio de este proyecto tiene la [licencia MIT](LICENSE). La licencia no cubre Radiant
Historia, el código traducido de su ROM ni el código de terceros de `port/third_party`, que conserva
sus propias licencias.

## Aviso legal

Este es un proyecto independiente y sin ánimo de lucro de compatibilidad y preservación de software. No está afiliado a ATLUS, SEGA, Nintendo ni a ningún otro titular de derechos, ni cuenta con su patrocinio o respaldo.

Radiant Historia, su contenido y sus marcas pertenecen a sus respectivos titulares.

Este proyecto no distribuye la ROM, el código ejecutable, el código fuente ni los recursos audiovisuales del juego original. El código ejecutable y los recursos propios del juego se generan o extraen localmente a partir de una copia del juego original que aporta el usuario.

Cada usuario debe aportar su propia copia del juego, obtenida legalmente.

No envíes a este repositorio imágenes de ROM, recursos extraídos del juego, código traducido del juego, imágenes de BIOS propietarias, compiladores propietarios ni otros materiales protegidos por derechos de autor sin autorización.

Las consultas sobre derechos de autor pueden dirigirse al responsable del repositorio.
