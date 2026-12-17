#ifndef PORT_INPUT_H
#define PORT_INPUT_H

#include <types.h>

/* DS buttons as PAD_Read() returns them (REG_KEYINPUT bits 0-9, plus X/Y and debug from the
 * ARM7). */
#define PORT_KEY_A 0x0001
#define PORT_KEY_B 0x0002
#define PORT_KEY_SELECT 0x0004
#define PORT_KEY_START 0x0008
#define PORT_KEY_RIGHT 0x0010
#define PORT_KEY_LEFT 0x0020
#define PORT_KEY_UP 0x0040
#define PORT_KEY_DOWN 0x0080
#define PORT_KEY_R 0x0100
#define PORT_KEY_L 0x0200
#define PORT_KEY_X 0x0400
#define PORT_KEY_Y 0x0800
#define PORT_KEY_DEBUG 0x2000

/* Port-only actions (not DS buttons). Edge-triggered: set on the frame they are pressed. */
#define PORT_HOTKEY_NEXT_LAYOUT 0x0001
#define PORT_HOTKEY_TOGGLE_OVERLAY 0x0002
#define PORT_HOTKEY_SWAP_SCREENS 0x0004
#define PORT_HOTKEY_FULLSCREEN 0x0008
#define PORT_HOTKEY_SCREENSHOT 0x0010
#define PORT_HOTKEY_SAVE_STATE 0x0020 /* rh_pc only */
#define PORT_HOTKEY_LOAD_STATE 0x0040 /* rh_pc only */
#define PORT_HOTKEY_TV_HIRES 0x0080   /* tv layout: 640x480 on/off (rh_pc; the PC cycles the resolutions) */
#define PORT_HOTKEY_MENU 0x0100       /* the pause menu (rh_pc; elsewhere Esc quits) */
#define PORT_HOTKEY_RENDERER 0x0200   /* hardware renderer / software renderer (rh_pc) */
#define PORT_HOTKEY_PREV_SLOT 0x0400  /* the quick save state's slot: the one before (rh_pc) */
#define PORT_HOTKEY_SCREENSHOT_NATIVE 0x1000 /* a screenshot at the screens' own resolution (rh_pc) */
#define PORT_HOTKEY_NEXT_SLOT 0x0800  /* the quick save state's slot: the one after (rh_pc) */

/*
 * Actions that can be bound (PC): the DS buttons, then the port's hotkeys. Each has PORT_BIND_SLOTS
 * keys and as many pad buttons, as SDL names: "X", "Return", "F5" for keys, "a", "back", "dpup" for
 * pad buttons, plus "lefttrigger", "righttrigger" and "name+name" for two pad buttons together
 * (hotkeys only). Empty = unbound. rh_port.ini has the same names (key_a = X).
 */
typedef enum PortAction {
    PORT_ACT_A = 0,
    PORT_ACT_B,
    PORT_ACT_X,
    PORT_ACT_Y,
    PORT_ACT_L,
    PORT_ACT_R,
    PORT_ACT_START,
    PORT_ACT_SELECT,
    PORT_ACT_UP,
    PORT_ACT_DOWN,
    PORT_ACT_LEFT,
    PORT_ACT_RIGHT,
    PORT_ACT_FIRST_HOTKEY,
    PORT_ACT_MENU = PORT_ACT_FIRST_HOTKEY,
    PORT_ACT_SAVE_STATE,
    PORT_ACT_LOAD_STATE,
    PORT_ACT_PREV_SLOT,
    PORT_ACT_NEXT_SLOT,
    PORT_ACT_FAST_FORWARD,
    PORT_ACT_FULLSCREEN,
    PORT_ACT_SCREENSHOT,
    PORT_ACT_NEXT_LAYOUT,
    PORT_ACT_TOGGLE_OVERLAY,
    PORT_ACT_SWAP_SCREENS,
    PORT_ACT_RESOLUTION,
    PORT_ACT_RENDERER,
    PORT_ACT_SCREENSHOT_NATIVE,
    PORT_ACT_COUNT
} PortAction;

#define PORT_BIND_SLOTS 2
#define PORT_BIND_NAME 32

typedef struct PortBindings {
    char key[PORT_ACT_COUNT][PORT_BIND_SLOTS][PORT_BIND_NAME];
    char pad[PORT_ACT_COUNT][PORT_BIND_SLOTS][PORT_BIND_NAME];
} PortBindings;

/* The DS key bit (PORT_KEY_*) or hotkey bit (PORT_HOTKEY_*, 0 for fast-forward) of an action */
u32 Port_ActionBit(PortAction a);
/* "a", "save_state"...: the ini's name for the action (key_<name>, pad_<name>) */
const char *Port_ActionName(PortAction a);
/* "A", "Save state"...: the settings screen's label */
const char *Port_ActionLabel(PortAction a);
/* Defaults; xbox: the pad's A and B by label (A at the bottom), else by position (A right). */
void Port_DefaultBindings(PortBindings *b, BOOL xbox);
/* The default pad face buttons for a layout (A, B, X, Y), leaving the rest as they are. */
void Port_DefaultFaceBindings(PortBindings *b, BOOL xbox);

/* What a backend reports each frame. */
typedef struct PortHostInput {
    u16 keys;         /* PORT_KEY_* held */
    BOOL lidClosed;   /* PAD_DetectFold */
    BOOL pointerDown; /* primary mouse button / touch held */
    int pointerX;     /* in output pixels (same space as CompositorFrame) */
    int pointerY;
    u32 hotkeys; /* PORT_HOTKEY_* pressed this frame */
    BOOL fastForward; /* held: run without frame pacing (Tab) */
    int stickX;       /* left analog stick, -128..127, right positive (0 without one) */
    int stickY;       /* down positive */
    BOOL quit;
} PortHostInput;

/* PORT_XBOX_BUTTONS: set during battles, where the pad's X and Y are the game's by label, as the
 * battle's badges say. Set each frame by port/rt/main.c, read by the backends. */
extern BOOL gPortXYByLabel;

/* Touch state the TP_ shim reports, already mapped to bottom-screen pixels. */
typedef struct PortTouch {
    BOOL down;
    int x, y; /* 0..255, 0..191 */
} PortTouch;

#endif /* PORT_INPUT_H */
