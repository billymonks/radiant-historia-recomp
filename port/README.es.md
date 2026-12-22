# Guía del jugador
[![en](https://img.shields.io/badge/lang-en-red.svg)](README.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](README.es.md)

- [PC](#pc): [primeros pasos](#primeros-pasos), [controles](#controles), [guardar](#guardar),
  [configuración](#configuración)
- [Dreamcast](#dreamcast)

# PC

## Primeros pasos

1. Ejecuta `rh_pc.exe` y elige tu ROM de Radiant Historia (USA). Se hace una copia, así que después
   puedes mover o borrar la original. También funciona una ROM parcheada con la traducción al
   español de Tales-Tra, y entonces el juego está en español.
2. Pulsa **Iniciar juego**. La primera vez tarda un momento en preparar el juego.

**Idioma** (**Language**) pone los menús en inglés o en español. Al principio sigue el idioma de tu
sistema, y no cambia el texto del juego, que viene de la ROM.

La imagen se adapta a tu ventana y a tu monitor desde el principio. Para aprovechar toda una pantalla
ancha, ajusta **Relación de aspecto** en **Configuración > Gráficos**.

Pulsa **Esc** mientras juegas, o **Back + Start** en un mando, para abrir el menú de pausa: estados
guardados, configuración y salida.

## Controles

| Juego | Teclado | Mando |
|---|---|---|
| Moverse | Flechas | Cruceta o stick izquierdo |
| A | X | Botón derecho |
| B | Z | Botón inferior |
| X | S | Botón superior |
| Y | A | Botón izquierdo |
| L / R | Q / W | Botones superiores o gatillos |
| Start | Intro | Start |
| Select | Mayús derecha o Retroceso | Back |
| Pantalla táctil | Botón izquierdo del ratón | |

Con el stick izquierdo puedes moverte en cualquier dirección, y caminar si lo inclinas solo un poco.

**Mandos de Xbox:** pon **Botones** en Xbox / Dreamcast. A pasa a ser el botón inferior y B el
derecho, y las etiquetas X e Y del juego cambian para coincidir con tu mando la próxima vez que lo
inicies.

| Atajo | Teclado | Mando |
|---|---|---|
| Menú de pausa | Esc | Back + Start |
| Guardado rápido / carga rápida | F5 / F7 | |
| Ranura rápida anterior / siguiente | F8 / F9 | |
| Avance rápido | Tab | |
| Pantalla completa | F11 o Alt + Intro | |
| Captura | F12 | |
| Captura a la resolución del juego | F10 | |
| Siguiente modo de pantalla | F1 | Guide |
| Pantalla única: mostrar u ocultar la otra pantalla | F2 | Pulsar el stick derecho |
| Pantalla única: intercambiar las pantallas | F3 | Pulsar el stick izquierdo |
| Siguiente resolución | F4 | |
| Siguiente renderizador | F6 | |

Todo salvo Alt + Intro se puede cambiar en **Configuración > Controles**.

## Guardar

Los puntos de guardado del juego funcionan como siempre. Además hay estados guardados, que funcionan
en cualquier lugar. Están en el menú de pausa, en **Estados guardados**:

- **Ranuras:** diez, cada una con una imagen. Una es la ranura rápida, la que usan F5 y F7.
- **Autoguardados:** se hacen al empezar cada combate y al entrar en una zona nueva. Se conservan los
  diez últimos, y puedes cambiar cuántos o desactivarlos.

Las partidas, la configuración y las capturas están en `%LOCALAPPDATA%\RadiantHistoria`.

## Configuración

Los cambios se aplican al momento.

### General

| Ajuste | Qué hace |
|---|---|
| Botones | Nintendo o Xbox / Dreamcast |
| Usar el mando en segundo plano | El mando sigue funcionando mientras usas otra ventana |
| Pausar en segundo plano | El juego espera mientras usas otra ventana |
| Mostrar FPS | Muestra los fotogramas por segundo durante el juego |
| Avance rápido | Mantener la tecla pulsada, o pulsarla para activarlo y desactivarlo |

### Controles

Haz clic en una casilla y pulsa la tecla o el botón que quieras. Haz clic derecho en una casilla para
borrarla.

### Gráficos

| Ajuste | Qué hace |
|---|---|
| Renderizador | OpenGL, Vulkan, Direct3D, o Software, que no necesita tarjeta gráfica |
| Modo de pantalla | **TV:** una sola pantalla rediseñada. **Lado a lado**, **Apiladas** y **Pantalla única** muestran las dos pantallas de la DS |
| Relación de aspecto | 4:3, 16:9, 21:9, o Auto para adaptarse a tu ventana. Cuanto más ancha, más se ve del campo, los combates y el mapamundi; los menús siguen en 4:3 |
| Interfaz | En una pantalla ancha, deja los indicadores en el centro (Estándar) o los lleva a los bordes (Ampliada) |
| Resolución | Auto se adapta a tu ventana y es la más nítida. Original es la de la DS |
| Submuestreo | Dibuja a mayor tamaño y reduce, para una imagen más suave. No se usa con la resolución en Auto |
| MSAA | Suaviza los bordes de los objetos 3D |
| FXAA | Suaviza toda la imagen 3D. Exige menos que MSAA, pero es menos nítido |
| FSR | Dibuja el 3D a menor tamaño y lo amplía, para ir más rápido en tarjetas gráficas lentas |
| Versión de FSR | Auto usa la más reciente disponible. FSR 4 y 3.1 necesitan el renderizador Vulkan y los archivos de AMD, que no todas las copias incluyen; si faltan, se usa FSR 1 |
| Fotogramas por segundo | Original son los 30 propios del juego. Pantalla sigue a tu monitor, para el movimiento más fluido |
| Escalado de pantalla | Cómo llena la ventana la imagen: Entero y Nítido son nítidos, Bilineal es suave |
| Filtrado bilineal | Suaviza las texturas 3D. La opción recomendada deja nítidos los personajes y el texto |
| Redondeo de vértices de DS | Hace que el 3D tiemble como en la DS |
| Sincronización vertical | Evita que la imagen se corte |
| Pantalla completa | Llena la pantalla |

MSAA, FXAA, FSR y Fotogramas por segundo no funcionan con el renderizador Software.

### Sonido

Volúmenes separados para todo, la música y los efectos de sonido.

# Dreamcast

No hay nada que configurar: el disco inicia el juego, en una sola pantalla rediseñada, a 480p.

## Controles

| Mando | Juego |
|---|---|
| Cruceta o stick | Moverse; con el stick, en cualquier dirección |
| A | A |
| B | B |
| Y | Abre el menú del juego |
| X | Da un golpe de espada |
| Gatillo izquierdo / derecho | L / R |
| Start | Start |
| Los dos gatillos + X | Activa o desactiva el suavizado de texturas |
| Los dos gatillos + B | Muestra u oculta los datos de rendimiento |
| A + B + X + Y + Start | Vuelve a la pantalla de título; desde ahí, al menú de la Dreamcast |

Los botones que muestra el juego son los de tu mando. En combate, Y es el combate automático y X es la
ayuda. No hay control táctil.

## Guardar

El juego guarda en una tarjeta de memoria (VMU). No hay estados guardados.

## 240p

Para un televisor CRT o un escalador, mantén pulsados los dos gatillos mientras arranca el disco. Pulsa
B para cambiar a 240p y luego A para jugar.
