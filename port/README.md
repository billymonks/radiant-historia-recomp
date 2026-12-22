# Player's guide
[![en](https://img.shields.io/badge/lang-en-red.svg)](README.md)
[![es](https://img.shields.io/badge/lang-es-yellow.svg)](README.es.md)

- [PC](#pc): [getting started](#getting-started), [controls](#controls), [saving](#saving),
  [settings](#settings)
- [Dreamcast](#dreamcast)

# PC

## Getting started

1. Run `rh_pc.exe` and choose your Radiant Historia (USA) ROM. It is copied, so you can move or
   delete the original afterwards. A ROM patched with the Tales-Tra Spanish translation works
   too, and the game is then in Spanish.
2. Press **Start Game**. The first time, it spends a moment preparing the game.

**Language** sets the menus to English or Spanish. It starts as your system's language, and does
not change the game's text, which comes from the ROM.

The picture matches your window and monitor from the start. To use the whole of a wide screen, set
**Aspect ratio** under **Settings > Graphics**.

Press **Esc** while playing, or **Back + Start** on a controller, for the pause menu: save
states, settings, and the way out.

## Controls

| Game | Keyboard | Controller |
|---|---|---|
| Move | Arrow keys | D-pad or left stick |
| A | X | Right button |
| B | Z | Bottom button |
| X | S | Top button |
| Y | A | Left button |
| L / R | Q / W | Shoulder buttons or triggers |
| Start | Enter | Start |
| Select | Right Shift or Backspace | Back |
| Touch screen | Left mouse button | |

With the left stick you can move in any direction, and walk by pushing it part of the way.

**Xbox controllers:** set **Button layout** to Xbox / Dreamcast. A is then the bottom button and
B the right one, and the game's X and Y labels change to match your controller the next time you start it.

| Shortcut | Keyboard | Controller |
|---|---|---|
| Pause menu | Esc | Back + Start |
| Quick save / quick load | F5 / F7 | |
| Previous / next quick slot | F8 / F9 | |
| Fast forward | Tab | |
| Fullscreen | F11 or Alt + Enter | |
| Screenshot | F12 | |
| Screenshot at the game's resolution | F10 | |
| Next display mode | F1 | Guide |
| Single screen: show or hide the other screen | F2 | Press the right stick |
| Single screen: swap screens | F3 | Press the left stick |
| Next resolution | F4 | |
| Next renderer | F6 | |

Everything except Alt + Enter can be changed under **Settings > Controls**.

## Saving

The game's own save points work as they always did. There are also save states, which work
anywhere. Find them in the pause menu under **Save states**:

- **Slots:** ten, each with a picture. One is the quick slot, which F5 and F7 use.
- **Autosaves:** made at the start of each battle and when you enter a new area. The last ten
  are kept, and you can change how many or turn them off.

Saves, settings and screenshots are in `%LOCALAPPDATA%\RadiantHistoria`.

## Settings

Changes take effect right away.

### General

| Setting | What it does |
|---|---|
| Button layout | Nintendo or Xbox / Dreamcast |
| Background gamepad input | The controller keeps working while you use another window |
| Pause when in background | The game waits while you use another window |
| Show FPS | Shows the frame rate while playing |
| Fast forward | Hold the key, or press it to switch on and off |

### Controls

Click a box, then press the key or button you want. Right-click a box to clear it.

### Graphics

| Setting | What it does |
|---|---|
| Renderer | OpenGL, Vulkan, Direct3D, or Software, which needs no graphics card |
| Display mode | **TV:** one redesigned screen. **Side by side**, **Stacked** and **Single screen** show the DS's two screens |
| Aspect ratio | 4:3, 16:9, 21:9, or Auto to match your window. Wider shows more of the field, battles and world map; menus stay 4:3 |
| UI | On a wide screen, keeps the HUD in the middle (Standard) or moves it to the edges (Expanded) |
| Resolution | Auto matches your window and is the sharpest. Original is the DS's |
| Downsampling | Draws larger and scales down for a smoother picture. Not used when Resolution is Auto |
| MSAA | Smooths the edges of 3D objects |
| FXAA | Smooths the whole 3D picture. Cheaper than MSAA, but softer |
| FSR | Draws the 3D smaller and scales it up, to run faster on slower graphics cards |
| FSR version | Auto uses the newest available. FSR 4 and 3.1 need the Vulkan renderer and AMD's files, which not every copy has; otherwise it is FSR 1 |
| Frame rate | Original is the game's own 30. Display matches your monitor for the smoothest motion |
| Screen scaling | How the picture fills the window: Integer and Point are sharp, Bilinear is smooth |
| Bilinear filtering | Smooths 3D textures. The recommended setting leaves characters and text sharp |
| DS vertex rounding | Makes the 3D wobble as it does on the DS |
| Vsync | Prevents tearing |
| Fullscreen | Fills the screen |

MSAA, FXAA, FSR and Frame rate do not work with the Software renderer.

### Sound

Separate volumes for everything, music and sound effects.

# Dreamcast

There is nothing to set up: the disc starts the game, on one redesigned screen, in 480p.

## Controls

| Controller | Game |
|---|---|
| D-pad or stick | Move; the stick moves in any direction |
| A | A |
| B | B |
| Y | Opens the camp menu |
| X | Swings the sword |
| Left / right trigger | L / R |
| Start | Start |
| Both triggers + X | Texture smoothing on or off |
| Both triggers + B | Performance display on or off |
| A + B + X + Y + Start | Back to the title screen; from there, the Dreamcast's menu |

The buttons the game shows are the ones on your controller. In battle, Y is auto battle and X is help.
There is no touch input.

## Saving

The game saves to a memory card (VMU). There are no save states.

## 240p

For a CRT television or a scaler, hold both triggers while the disc starts. Press B to switch to
240p, then A to play.
