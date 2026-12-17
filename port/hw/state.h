#ifndef PORT_HW_STATE_H
#define PORT_HW_STATE_H

/*
 * Save states (docs/pc_runtime.md, "Save states").
 *
 * One HwState either writes or reads, so each module has a single function for both:
 * hw_state_section() starts a block, hw_state_bytes() copies a value out or in. Never put a host
 * pointer in one. Blocks record their length, so a state from a build with other structs is
 * refused.
 */

#include <stddef.h>
#include <types.h>

typedef struct HwState {
    u8 *buf;
    void *file; /* load: read from this FILE instead of buf (hw_state_init_load_file) */
    size_t size, cap, pos;
    BOOL loading;
    BOOL error;
    char message[160];
    size_t sectionStart; /* save: offset of the open block's length word */
    size_t sectionEnd;   /* load: where the open block must end */
    BOOL inSection;
    char tag[8]; /* the open block's tag */
} HwState;

void hw_state_init_save(HwState *s);
void hw_state_init_load(HwState *s, const u8 *data, size_t size); /* copies data */
/* Reads straight from an open file of `size` bytes, without a copy in memory. The file must
 * stay open. */
void hw_state_init_load_file(HwState *s, void *file, size_t size);
void hw_state_free(HwState *s);
/* Starts a block (closing the open one). Tags are up to 8 characters. */
void hw_state_section(HwState *s, const char *tag);
/* Closes the open block; on load, checks it was read to its end. */
void hw_state_end(HwState *s);
void hw_state_bytes(HwState *s, void *p, size_t n);
/* n bytes that keep the format the same in a build without them: zeros on save, skipped on
 * load. */
void hw_state_pad(HwState *s, size_t n);
void hw_state_fail(HwState *s, const char *msg);
#define HW_STATE_VAL(s, v) hw_state_bytes((s), &(v), sizeof(v))

/* Per-module snapshot functions (save or load, as s->loading says). */
void vram_state(HwState *s);
void gpu2d_state(HwState *s);
void gpu3d_state(HwState *s);
void sound_state(HwState *s);
void spi_state(HwState *s);
void rtc_state(HwState *s);
void backup_state(HwState *s);

#endif /* PORT_HW_STATE_H */
